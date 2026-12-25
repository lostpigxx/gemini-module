//! HTTP/2 + zstd batch transport and HTTP/1.1 + HTTP/2 receiver (compatible with Python /v1/merge).

use std::collections::HashMap;
use std::future::Future;
use std::net::SocketAddr;
use std::pin::Pin;
use std::sync::atomic::{AtomicBool, Ordering};
use std::sync::Arc;
use std::time::Instant;

use anyhow::Result;
use axum::body::Bytes;
use axum::extract::{DefaultBodyLimit, Query, State};
use axum::http::{header, HeaderMap, StatusCode};
use axum::response::IntoResponse;
use axum::routing::post;
use axum::Router;
use base64::engine::general_purpose::URL_SAFE;
use base64::Engine;
use hyper::service::service_fn;
use hyper_util::rt::{TokioExecutor, TokioIo};
use hyper_util::server::conn::auto::Builder as AutoHttpBuilder;
use tokio::net::TcpListener;
use tokio::sync::watch;
use tokio_rustls::TlsAcceptor;
use tower::ServiceExt;
use tracing::{debug, info, warn};

use crate::metrics::{Metrics, PeerLabels};
use crate::resp::extract_merge_context;
use crate::tls::{build_reqwest_client, build_server_config, TlsFiles};
use crate::transport::{MergeBatchItem, MergeOutcome, Transport};
use crate::valkey::ValkeyClient;

const STATUS_OK: u8 = 0;
const STATUS_STALE: u8 = 1;
const STATUS_KEY_BINDING: u8 = 2;
const STATUS_TRANSIENT: u8 = 3;

/// Encode a batch of `(key, delta)` items into compact binary frame format:
/// `[u32_le(count), (u32_le(klen), key, u32_le(dlen), delta)*]`
pub fn encode_batch_request(items: &[MergeBatchItem]) -> Vec<u8> {
    let est: usize = 4 + items.iter().map(|i| 8 + i.key.len() + i.delta.len()).sum::<usize>();
    let mut out = Vec::with_capacity(est);
    out.extend_from_slice(&(items.len() as u32).to_le_bytes());
    for item in items {
        out.extend_from_slice(&(item.key.len() as u32).to_le_bytes());
        out.extend_from_slice(&item.key);
        out.extend_from_slice(&(item.delta.len() as u32).to_le_bytes());
        out.extend_from_slice(&item.delta);
    }
    out
}

pub fn decode_batch_request(data: &[u8]) -> Result<Vec<MergeBatchItem>, String> {
    if data.len() < 4 {
        return Err("truncated batch request header".into());
    }
    let count = u32::from_le_bytes(data[0..4].try_into().unwrap()) as usize;
    let mut pos = 4usize;
    let mut items = Vec::with_capacity(count.min(4096));
    for _ in 0..count {
        if pos + 4 > data.len() {
            return Err("truncated key length".into());
        }
        let klen = u32::from_le_bytes(data[pos..pos + 4].try_into().unwrap()) as usize;
        pos += 4;
        if pos + klen + 4 > data.len() {
            return Err("truncated key or delta length".into());
        }
        let key = data[pos..pos + klen].to_vec();
        pos += klen;
        let dlen = u32::from_le_bytes(data[pos..pos + 4].try_into().unwrap()) as usize;
        pos += 4;
        if pos + dlen > data.len() {
            return Err("truncated delta bytes".into());
        }
        let delta = data[pos..pos + dlen].to_vec();
        pos += dlen;
        items.push(MergeBatchItem { key, delta });
    }
    if pos != data.len() {
        return Err("trailing bytes in batch request".into());
    }
    Ok(items)
}

pub fn encode_batch_response(outcomes: &[MergeOutcome]) -> Vec<u8> {
    let mut out = Vec::with_capacity(4 + outcomes.len() * 48);
    out.extend_from_slice(&(outcomes.len() as u32).to_le_bytes());
    for o in outcomes {
        match o {
            MergeOutcome::Merged(ctx) => {
                out.push(STATUS_OK);
                let b = ctx.as_deref().unwrap_or(&[]);
                out.extend_from_slice(&(b.len() as u32).to_le_bytes());
                out.extend_from_slice(b);
            }
            MergeOutcome::Stale(ctx) => {
                out.push(STATUS_STALE);
                let b = ctx.as_deref().unwrap_or(&[]);
                out.extend_from_slice(&(b.len() as u32).to_le_bytes());
                out.extend_from_slice(b);
            }
            MergeOutcome::KeyBinding(msg) => {
                out.push(STATUS_KEY_BINDING);
                let b = msg.as_bytes();
                out.extend_from_slice(&(b.len() as u32).to_le_bytes());
                out.extend_from_slice(b);
            }
            MergeOutcome::TransientError(msg) => {
                out.push(STATUS_TRANSIENT);
                let b = msg.as_bytes();
                out.extend_from_slice(&(b.len() as u32).to_le_bytes());
                out.extend_from_slice(b);
            }
        }
    }
    out
}

pub fn decode_batch_response(data: &[u8]) -> Result<Vec<MergeOutcome>, String> {
    if data.len() < 4 {
        return Err("truncated batch response header".into());
    }
    let count = u32::from_le_bytes(data[0..4].try_into().unwrap()) as usize;
    let mut pos = 4usize;
    let mut out = Vec::with_capacity(count.min(4096));
    for _ in 0..count {
        if pos + 5 > data.len() {
            return Err("truncated response item header".into());
        }
        let status = data[pos];
        let len = u32::from_le_bytes(data[pos + 1..pos + 5].try_into().unwrap()) as usize;
        pos += 5;
        if pos + len > data.len() {
            return Err("truncated response item payload".into());
        }
        let payload = &data[pos..pos + len];
        pos += len;
        let outcome = match status {
            STATUS_OK => MergeOutcome::Merged(Some(payload.to_vec())),
            STATUS_STALE => MergeOutcome::Stale(if payload.is_empty() {
                None
            } else {
                Some(payload.to_vec())
            }),
            STATUS_KEY_BINDING => {
                MergeOutcome::KeyBinding(String::from_utf8_lossy(payload).into_owned())
            }
            _ => MergeOutcome::TransientError(String::from_utf8_lossy(payload).into_owned()),
        };
        out.push(outcome);
    }
    if pos != data.len() {
        return Err("trailing bytes in batch response".into());
    }
    Ok(out)
}

// ---------------------------------------------------------------------------
// HTTP Client Transport
// ---------------------------------------------------------------------------

// Keep frames compatible with older receivers. Allow headroom for one
// 16 MiB module value plus its metadata on the new receiver.
const FRAME_TARGET: usize = 2 * 1024 * 1024;
const BODY_LIMIT: usize = 32 * 1024 * 1024;

enum BatchError {
    Unsupported,
    Oversize,
    Other(String),
}

pub struct HttpTransport {
    peer_site: String,
    base_url: String,
    client: reqwest::Client,
    compress: bool,
    /// Set to `false` automatically if remote returns 404 for `/v1/merge-batch` (e.g. Python receiver).
    batch_supported: AtomicBool,
    metrics: Arc<Metrics>,
}

impl HttpTransport {
    pub fn new(
        peer_site: String,
        base_url: String,
        tls: &TlsFiles,
        compress: bool,
        metrics: Arc<Metrics>,
    ) -> Result<Self> {
        let client = build_reqwest_client(tls, 15)?;
        Ok(Self {
            peer_site,
            base_url: base_url.trim_end_matches('/').to_string(),
            client,
            compress,
            batch_supported: AtomicBool::new(true),
            metrics,
        })
    }

    async fn send_single(&self, item: &MergeBatchItem) -> MergeOutcome {
        let url = format!("{}/v1/merge?key={}", self.base_url, URL_SAFE.encode(&item.key));
        self.metrics
            .add_wire_bytes(&self.peer_site, "out", item.delta.len() as u64);
        let started = Instant::now();
        // CRDT.MERGE is idempotent: retry once if a pooled keep-alive connection was closed by the peer.
        let mut resp = None;
        for attempt in 0..2 {
            match self
                .client
                .post(&url)
                .header(header::CONTENT_TYPE, "application/octet-stream")
                .body(item.delta.clone())
                .send()
                .await
            {
                Ok(r) => {
                    resp = Some(r);
                    break;
                }
                Err(e) if attempt == 0 && !e.is_timeout() => {
                    debug!(peer = %self.peer_site, error = %e, "retrying idempotent /v1/merge after transport error");
                    continue;
                }
                Err(e) => return MergeOutcome::TransientError(format!("HTTP error: {e}")),
            }
        }
        let resp = resp.unwrap();
        self.metrics
            .merge_rtt_seconds
            .get_or_create(&PeerLabels {
                peer: self.peer_site.clone(),
            })
            .observe(started.elapsed().as_secs_f64());

        let status = resp.status();
        let body = match resp.bytes().await {
            Ok(b) => b.to_vec(),
            Err(e) => return MergeOutcome::TransientError(format!("HTTP read error: {e}")),
        };
        match status.as_u16() {
            200 => MergeOutcome::Merged(Some(body)),
            409 => MergeOutcome::Stale(if body.is_empty() { None } else { Some(body) }),
            423 => MergeOutcome::KeyBinding(String::from_utf8_lossy(&body).into_owned()),
            code => MergeOutcome::TransientError(format!(
                "HTTP {code}: {}",
                String::from_utf8_lossy(&body)
            )),
        }
    }

    async fn send_batch_endpoint(
        &self,
        items: &[MergeBatchItem],
    ) -> Result<Vec<MergeOutcome>, BatchError> {
        let raw = encode_batch_request(items);
        if raw.len() > BODY_LIMIT {
            return Err(BatchError::Oversize);
        }
        let (body, is_zstd) = if self.compress && raw.len() >= 256 {
            match zstd::bulk::compress(&raw, 1) {
                Ok(c) if c.len() < raw.len() => (c, true),
                _ => (raw, false),
            }
        } else {
            (raw, false)
        };

        self.metrics
            .add_wire_bytes(&self.peer_site, "out", body.len() as u64);

        let url = format!("{}/v1/merge-batch", self.base_url);
        let started = Instant::now();
        // CRDT.MERGE is idempotent: retry once on stale keep-alive connection reset.
        let mut resp = None;
        for attempt in 0..2 {
            let mut req = self
                .client
                .post(&url)
                .header(header::CONTENT_TYPE, "application/octet-stream")
                .header(header::ACCEPT_ENCODING, "zstd");
            if is_zstd {
                req = req.header(header::CONTENT_ENCODING, "zstd");
            }
            match req.body(body.clone()).send().await {
                Ok(r) => {
                    resp = Some(r);
                    break;
                }
                Err(e) if attempt == 0 && !e.is_timeout() => {
                    debug!(peer = %self.peer_site, error = %e, "retrying idempotent /v1/merge-batch after transport error");
                    continue;
                }
                Err(e) => return Err(BatchError::Other(format!("HTTP batch error: {e}"))),
            }
        }
        let resp = resp.unwrap();
        self.metrics
            .merge_rtt_seconds
            .get_or_create(&PeerLabels {
                peer: self.peer_site.clone(),
            })
            .observe(started.elapsed().as_secs_f64());

        let status = resp.status();
        if status == StatusCode::NOT_FOUND {
            // Remote does not implement /v1/merge-batch (e.g., Python example receiver).
            return Err(BatchError::Unsupported);
        }
        if status == StatusCode::PAYLOAD_TOO_LARGE {
            return Err(BatchError::Oversize);
        }
        let resp_zstd = resp
            .headers()
            .get(header::CONTENT_ENCODING)
            .and_then(|v| v.to_str().ok())
            .map(|s| s.eq_ignore_ascii_case("zstd"))
            .unwrap_or(false);

        let bytes = resp
            .bytes()
            .await
            .map_err(|e| BatchError::Other(format!("HTTP batch read error: {e}")))?;

        if status != StatusCode::OK {
            return Err(BatchError::Other(format!(
                "HTTP {} from batch endpoint: {}",
                status.as_u16(),
                String::from_utf8_lossy(&bytes)
            )));
        }

        let decoded_bytes = if resp_zstd {
            super::decompress_zstd_bounded(&bytes, BODY_LIMIT)
                .map_err(|e| BatchError::Other(format!("zstd decompress response failed: {e}")))?
        } else {
            bytes.to_vec()
        };

        let outcomes = decode_batch_response(&decoded_bytes).map_err(BatchError::Other)?;
        if outcomes.len() != items.len() {
            return Err(BatchError::Other(format!(
                "batch response count mismatch: expected {}, got {}",
                items.len(),
                outcomes.len()
            )));
        }
        Ok(outcomes)
    }
}

impl Transport for HttpTransport {
    fn send_batch<'a>(
        &'a self,
        items: &'a [MergeBatchItem],
    ) -> Pin<Box<dyn Future<Output = Vec<MergeOutcome>> + Send + 'a>> {
        Box::pin(super::send_sized(items, FRAME_TARGET, move |items| async move {
            if self.batch_supported.load(Ordering::Relaxed) {
                match self.send_batch_endpoint(items).await {
                    Ok(outcomes) => return Ok(outcomes),
                    Err(BatchError::Oversize) => return Err(super::TooLarge("HTTP 413".into())),
                    Err(BatchError::Unsupported) => {
                        debug!(
                            peer = %self.peer_site,
                            "remote does not support /v1/merge-batch; falling back to /v1/merge"
                        );
                        self.batch_supported.store(false, Ordering::Relaxed);
                    }
                    Err(BatchError::Other(msg)) => {
                        return Ok(vec![MergeOutcome::TransientError(msg); items.len()]);
                    }
                }
            }

            // Fallback: send items individually over persistent HTTP/1.1 or HTTP/2 pool.
            let mut out = Vec::with_capacity(items.len());
            for item in items {
                out.push(self.send_single(item).await);
            }
            Ok(out)
        }))
    }
}

// ---------------------------------------------------------------------------
// HTTP/1.1 + HTTP/2 Receiver Server (plain TCP or TLS/mTLS)
// ---------------------------------------------------------------------------

#[derive(Clone)]
struct ReceiverState {
    local: Arc<ValkeyClient>,
    metrics: Arc<Metrics>,
}

async fn handle_single_merge(
    State(st): State<ReceiverState>,
    Query(params): Query<HashMap<String, String>>,
    body: Bytes,
) -> impl IntoResponse {
    let Some(key_b64) = params.get("key") else {
        st.metrics.inc_http("/v1/merge", 404);
        return (StatusCode::NOT_FOUND, Vec::new());
    };
    let Ok(key) = URL_SAFE.decode(key_b64) else {
        st.metrics.inc_http("/v1/merge", 400);
        return (StatusCode::BAD_REQUEST, b"invalid base64 key".to_vec());
    };
    st.metrics.add_delta_bytes("inbound", "in", body.len() as u64);
    st.metrics.add_wire_bytes("inbound", "in", body.len() as u64);

    let cmd = vec![b"CRDT.MERGE".to_vec(), key.clone(), body.to_vec()];
    match st.local.execute_keyed(&key, cmd).await {
        Ok(reply) => match extract_merge_context(reply) {
            Ok(ctx) => {
                st.metrics.inc_http("/v1/merge", 200);
                (StatusCode::OK, ctx)
            }
            Err(e) => {
                st.metrics.inc_http("/v1/merge", 503);
                (StatusCode::SERVICE_UNAVAILABLE, e.to_string().into_bytes())
            }
        },
        Err(e) => match e.server_code() {
            Some("CRDTSTALE") => {
                let ctx_cmd = vec![b"CRDT.CONTEXT".to_vec(), key.clone()];
                match st.local.execute_keyed(&key, ctx_cmd).await {
                    Ok(v) => {
                        st.metrics.inc_http("/v1/merge", 409);
                        (StatusCode::CONFLICT, v.into_bytes().unwrap_or_default())
                    }
                    Err(e2) => {
                        st.metrics.inc_http("/v1/merge", 503);
                        (StatusCode::SERVICE_UNAVAILABLE, e2.to_string().into_bytes())
                    }
                }
            }
            Some("CRDTKEY") => {
                st.metrics.inc_http("/v1/merge", 423);
                (StatusCode::LOCKED, e.to_string().into_bytes())
            }
            Some("LOADING") | Some("BUSY") | Some("MASTERDOWN") | None => {
                st.metrics.inc_http("/v1/merge", 503);
                (StatusCode::SERVICE_UNAVAILABLE, e.to_string().into_bytes())
            }
            _ => {
                st.metrics.inc_http("/v1/merge", 400);
                (StatusCode::BAD_REQUEST, e.to_string().into_bytes())
            }
        },
    }
}

async fn handle_batch_merge(
    State(st): State<ReceiverState>,
    headers: HeaderMap,
    body: Bytes,
) -> impl IntoResponse {
    st.metrics.add_wire_bytes("inbound", "in", body.len() as u64);

    let is_zstd = headers
        .get(header::CONTENT_ENCODING)
        .and_then(|v| v.to_str().ok())
        .map(|s| s.eq_ignore_ascii_case("zstd"))
        .unwrap_or(false);

    let raw = if is_zstd {
        match super::decompress_zstd_bounded(&body, BODY_LIMIT) {
            Ok(d) => d,
            Err(e) => {
                st.metrics.inc_http("/v1/merge-batch", 400);
                return (
                    StatusCode::BAD_REQUEST,
                    HeaderMap::new(),
                    format!("invalid zstd body: {e}").into_bytes(),
                );
            }
        }
    } else {
        body.to_vec()
    };

    let items = match decode_batch_request(&raw) {
        Ok(i) => i,
        Err(msg) => {
            st.metrics.inc_http("/v1/merge-batch", 400);
            return (StatusCode::BAD_REQUEST, HeaderMap::new(), msg.into_bytes());
        }
    };

    let delta_bytes: u64 = items.iter().map(|i| i.delta.len() as u64).sum();
    st.metrics.add_delta_bytes("inbound", "in", delta_bytes);

    let cmds: Vec<(Vec<u8>, Vec<Vec<u8>>)> = items
        .iter()
        .map(|item| {
            (
                item.key.clone(),
                vec![b"CRDT.MERGE".to_vec(), item.key.clone(), item.delta.clone()],
            )
        })
        .collect();

    let replies = st.local.execute_keyed_batch(&cmds).await;
    let mut outcomes = Vec::with_capacity(items.len());
    let mut stale_indices = Vec::new();

    for (idx, reply) in replies.into_iter().enumerate() {
        match reply {
            Ok(val) => match extract_merge_context(val) {
                Ok(ctx) => outcomes.push(MergeOutcome::Merged(Some(ctx))),
                Err(e) => outcomes.push(MergeOutcome::TransientError(e.to_string())),
            },
            Err(e) => match e.server_code() {
                Some("CRDTSTALE") => {
                    stale_indices.push(idx);
                    outcomes.push(MergeOutcome::Stale(None));
                }
                Some("CRDTKEY") => outcomes.push(MergeOutcome::KeyBinding(e.to_string())),
                _ => outcomes.push(MergeOutcome::TransientError(e.to_string())),
            },
        }
    }

    if !stale_indices.is_empty() {
        let ctx_cmds: Vec<(Vec<u8>, Vec<Vec<u8>>)> = stale_indices
            .iter()
            .map(|&i| {
                let k = items[i].key.clone();
                (k.clone(), vec![b"CRDT.CONTEXT".to_vec(), k])
            })
            .collect();
        let ctx_replies = st.local.execute_keyed_batch(&ctx_cmds).await;
        for (idx, res) in stale_indices.into_iter().zip(ctx_replies.into_iter()) {
            outcomes[idx] = MergeOutcome::Stale(res.ok().and_then(|v| v.into_bytes()));
        }
    }

    let resp_raw = encode_batch_response(&outcomes);
    let wants_zstd = headers
        .get(header::ACCEPT_ENCODING)
        .and_then(|v| v.to_str().ok())
        .map(|s| s.contains("zstd"))
        .unwrap_or(false);

    let mut resp_headers = HeaderMap::new();
    resp_headers.insert(
        header::CONTENT_TYPE,
        "application/octet-stream".parse().unwrap(),
    );

    let resp_body = if wants_zstd && resp_raw.len() >= 256 {
        match zstd::bulk::compress(&resp_raw, 1) {
            Ok(c) if c.len() < resp_raw.len() => {
                resp_headers.insert(header::CONTENT_ENCODING, "zstd".parse().unwrap());
                c
            }
            _ => resp_raw,
        }
    } else {
        resp_raw
    };

    st.metrics.inc_http("/v1/merge-batch", 200);
    (StatusCode::OK, resp_headers, resp_body)
}

/// Start the HTTP/1.1 + HTTP/2 receiver on `listen_addr` (plain TCP or TLS/mTLS).
pub async fn start_http_receiver(
    listen_addr: &str,
    use_tls: bool,
    tls_files: &TlsFiles,
    local: Arc<ValkeyClient>,
    metrics: Arc<Metrics>,
    mut shutdown: watch::Receiver<bool>,
) -> Result<(SocketAddr, tokio::task::JoinHandle<()>)> {
    let listener = TcpListener::bind(listen_addr).await?;
    let bound = listener.local_addr()?;

    let tls_acceptor = if use_tls {
        let cfg = build_server_config(tls_files)?;
        Some(TlsAcceptor::from(cfg))
    } else {
        None
    };

    let router = Router::new()
        .route("/v1/merge", post(handle_single_merge))
        .route("/v1/merge-batch", post(handle_batch_merge))
        .layer(DefaultBodyLimit::max(BODY_LIMIT))
        .with_state(ReceiverState { local, metrics });

    info!(addr = %bound, tls = use_tls, "HTTP/2 CRDT receiver listening");

    let handle = tokio::spawn(async move {
        loop {
            tokio::select! {
                _ = shutdown.changed() => {
                    if *shutdown.borrow() {
                        break;
                    }
                }
                accept_res = listener.accept() => {
                    let (stream, _peer) = match accept_res {
                        Ok(pair) => pair,
                        Err(e) => {
                            warn!(error = %e, "HTTP receiver accept error");
                            continue;
                        }
                    };
                    let _ = stream.set_nodelay(true);
                    let app = router.clone();
                    let acceptor = tls_acceptor.clone();
                    tokio::spawn(async move {
                        let service = service_fn(move |req: hyper::Request<hyper::body::Incoming>| {
                            let app = app.clone();
                            async move { app.oneshot(req.map(axum::body::Body::new)).await }
                        });
                        let builder = AutoHttpBuilder::new(TokioExecutor::new());
                        if let Some(acc) = acceptor {
                            match acc.accept(stream).await {
                                Ok(tls_stream) => {
                                    let io = TokioIo::new(tls_stream);
                                    if let Err(e) = builder.serve_connection(io, service).await {
                                        debug!(error = %e, "HTTPS connection closed");
                                    }
                                }
                                Err(e) => {
                                    debug!(error = %e, "TLS handshake failed");
                                }
                            }
                        } else {
                            let io = TokioIo::new(stream);
                            if let Err(e) = builder.serve_connection(io, service).await {
                                debug!(error = %e, "HTTP connection closed");
                            }
                        }
                    });
                }
            }
        }
    });

    Ok((bound, handle))
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn batch_frame_roundtrip() {
        let req = vec![
            MergeBatchItem {
                key: b"k1".to_vec(),
                delta: b"delta1".to_vec(),
            },
            MergeBatchItem {
                key: b"k\x002".to_vec(),
                delta: vec![1, 2, 3, 4],
            },
        ];
        let enc = encode_batch_request(&req);
        let dec = decode_batch_request(&enc).unwrap();
        assert_eq!(dec.len(), 2);
        assert_eq!(dec[0].key, b"k1");
        assert_eq!(dec[1].key, b"k\x002");
        assert_eq!(dec[1].delta, vec![1, 2, 3, 4]);

        let resp = vec![
            MergeOutcome::Merged(Some(b"ctx1".to_vec())),
            MergeOutcome::Stale(Some(b"ctx2".to_vec())),
            MergeOutcome::KeyBinding("CRDTKEY bound".into()),
            MergeOutcome::TransientError("timeout".into()),
        ];
        let enc_r = encode_batch_response(&resp);
        let dec_r = decode_batch_response(&enc_r).unwrap();
        assert_eq!(dec_r.len(), 4);
        assert!(matches!(dec_r[0], MergeOutcome::Merged(Some(ref b)) if b == b"ctx1"));
        assert!(matches!(dec_r[1], MergeOutcome::Stale(Some(ref b)) if b == b"ctx2"));
        assert!(matches!(dec_r[2], MergeOutcome::KeyBinding(_)));
        assert!(matches!(dec_r[3], MergeOutcome::TransientError(_)));
    }
}
