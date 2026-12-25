//! Optional NATS (Core NATS + JetStream) sender and receiver transport (`--features nats`).
//!
//! URL format:
//!   `nats://host:4222[/subject][?jetstream=true&stream=CRDT_DELTAS&durable=dc1]`
//!   `nats+tls://host:4222[/subject][?...]`

use std::collections::HashMap;
use std::future::Future;
use std::pin::Pin;
use std::sync::Arc;
use std::time::{Duration, Instant};

use anyhow::{Context, Result};
use async_nats::jetstream;
use async_nats::ConnectOptions;
use futures_util::StreamExt;
use tokio::sync::{watch, Mutex};
use tracing::{debug, info, warn};
use url::Url;

use crate::metrics::{Metrics, PeerLabels};
use crate::tls::{build_client_config, TlsFiles};
use crate::transport::mq_wire::{apply_mq_message, encode_mq_envelope, ApplyError};
use crate::transport::{MergeBatchItem, MergeOutcome, Transport};
use crate::valkey::ValkeyClient;

const DEFAULT_SUBJECT: &str = "crdt.delta";
const DEFAULT_STREAM: &str = "CRDT_DELTAS";

#[derive(Debug, Clone)]
pub struct NatsEndpoint {
    pub server_url: String,
    pub subject: String,
    pub tls: bool,
    pub jetstream: bool,
    pub stream_name: String,
    pub durable: Option<String>,
}

impl NatsEndpoint {
    pub fn parse(raw: &str) -> Result<Self> {
        let u = Url::parse(raw).with_context(|| format!("invalid NATS URL: {raw}"))?;
        let tls = match u.scheme() {
            "nats" => false,
            "nats+tls" => true,
            other => anyhow::bail!("unsupported NATS URL scheme '{other}' in {raw}"),
        };
        let host = u.host_str().unwrap_or("127.0.0.1");
        let port = u.port().unwrap_or(4222);
        let server_url = format!("{host}:{port}");

        let path_sub = u.path().trim_matches('/');
        let query: HashMap<String, String> = u
            .query_pairs()
            .map(|(k, v)| (k.into_owned(), v.into_owned()))
            .collect();

        let subject = query
            .get("subject")
            .or_else(|| query.get("topic"))
            .cloned()
            .filter(|s| !s.is_empty())
            .unwrap_or_else(|| {
                if path_sub.is_empty() {
                    DEFAULT_SUBJECT.to_string()
                } else {
                    path_sub.to_string()
                }
            });

        let jetstream = query
            .get("jetstream")
            .map(|v| matches!(v.as_str(), "1" | "true" | "yes"))
            .unwrap_or(false);
        let stream_name = query
            .get("stream")
            .cloned()
            .filter(|s| !s.is_empty())
            .unwrap_or_else(|| DEFAULT_STREAM.to_string());
        let durable = query.get("durable").cloned().filter(|s| !s.is_empty());

        Ok(Self {
            server_url,
            subject,
            tls,
            jetstream,
            stream_name,
            durable,
        })
    }
}

async fn connect_nats(ep: &NatsEndpoint, tls_files: &TlsFiles) -> Result<async_nats::Client> {
    // Wait for INFO before returning a publisher. With retry_on_initial_connect
    // max_payload() initially reports a placeholder and Core flush cannot tell
    // us a server rejected the first frame. The outer loops own initial retries.
    let mut opts = ConnectOptions::new().connection_timeout(Duration::from_secs(5));

    if ep.tls {
        let tls_cfg = (*build_client_config(tls_files)?).clone();
        opts = opts.tls_client_config(tls_cfg).require_tls(true);
    }

    let client = opts
        .connect(&ep.server_url)
        .await
        .with_context(|| format!("failed to connect to NATS at {}", ep.server_url))?;
    Ok(client)
}

/// Match a concrete subject or filter against a NATS stream subject pattern
/// (`*` matches one token; trailing `>` matches one or more remaining tokens).
fn nats_subject_matches(pattern: &str, subject: &str) -> bool {
    if pattern.is_empty() || subject.is_empty() {
        return false;
    }
    if pattern == subject {
        return true;
    }
    let p_tokens: Vec<&str> = pattern.split('.').collect();
    let s_tokens: Vec<&str> = subject.split('.').collect();
    for (i, &pt) in p_tokens.iter().enumerate() {
        if pt == ">" {
            return i + 1 == p_tokens.len() && i < s_tokens.len();
        }
        let Some(&st) = s_tokens.get(i) else {
            return false;
        };
        if st == ">" || (pt != "*" && pt != st) {
            return false;
        }
    }
    p_tokens.len() == s_tokens.len()
}

async fn ensure_jetstream_stream(
    js: &jetstream::Context,
    stream_name: &str,
    subject: &str,
) -> Result<jetstream::stream::Stream> {
    let stream = js
        .get_or_create_stream(jetstream::stream::Config {
            name: stream_name.to_string(),
            subjects: vec![subject.to_string()],
            max_age: Duration::from_secs(3600),
            ..Default::default()
        })
        .await
        .with_context(|| format!("failed to get or create JetStream stream '{stream_name}'"))?;
    let mut cfg = stream.cached_info().config.clone();
    let covered = cfg
        .subjects
        .iter()
        .any(|p| nats_subject_matches(p, subject));
    if !covered {
        cfg.subjects.push(subject.to_string());
        js.update_stream(cfg).await.with_context(|| {
            format!("failed to add subject '{subject}' to JetStream stream '{stream_name}'")
        })?;
        return js
            .get_stream(stream_name)
            .await
            .with_context(|| format!("failed to reload JetStream stream '{stream_name}'"));
    }
    Ok(stream)
}

// ---------------------------------------------------------------------------
// Sender Transport
// ---------------------------------------------------------------------------

pub struct NatsTransport {
    peer_site: String,
    origin_site: String,
    endpoint: NatsEndpoint,
    tls: TlsFiles,
    compress: bool,
    metrics: Arc<Metrics>,
    client: Mutex<Option<async_nats::Client>>,
    js_ready: Mutex<bool>,
}

impl NatsTransport {
    pub fn new(
        peer_site: String,
        origin_site: String,
        raw_url: &str,
        tls: TlsFiles,
        compress: bool,
        metrics: Arc<Metrics>,
    ) -> Result<Self> {
        let endpoint = NatsEndpoint::parse(raw_url)?;
        Ok(Self {
            peer_site,
            origin_site,
            endpoint,
            tls,
            compress,
            metrics,
            client: Mutex::new(None),
            js_ready: Mutex::new(false),
        })
    }

    async fn get_client(&self) -> Result<async_nats::Client, String> {
        let mut guard = self.client.lock().await;
        if let Some(ref c) = *guard {
            return Ok(c.clone());
        }
        match connect_nats(&self.endpoint, &self.tls).await {
            Ok(c) => {
                *guard = Some(c.clone());
                Ok(c)
            }
            Err(e) => Err(e.to_string()),
        }
    }
}

impl Transport for NatsTransport {
    fn send_batch<'a>(
        &'a self,
        items: &'a [MergeBatchItem],
    ) -> Pin<Box<dyn Future<Output = Vec<MergeOutcome>> + Send + 'a>> {
        Box::pin(super::send_mq_sized(items, "nats", &self.metrics, move |items| async move {
            let client = match self.get_client().await {
                Ok(c) => c,
                Err(msg) => {
                    self.metrics.inc_mq("nats", "out", "error", items.len() as u64);
                    return Ok(vec![MergeOutcome::TransientError(msg); items.len()]);
                }
            };

            let envelope = encode_mq_envelope(&self.origin_site, items, self.compress);
            if client.connection_state() != async_nats::connection::State::Connected {
                self.metrics.inc_mq("nats", "out", "error", items.len() as u64);
                return Ok(vec![MergeOutcome::TransientError("NATS reconnecting".into()); items.len()]);
            }
            if envelope.len() > client.max_payload() {
                return Err(super::TooLarge(format!("NATS max_payload={}", client.max_payload())));
            }
            self.metrics
                .add_wire_bytes(&self.peer_site, "out", envelope.len() as u64);

            let started = Instant::now();
            let pub_res: Result<(), String> = if self.endpoint.jetstream {
                let js = jetstream::new(client.clone());
                {
                    let mut ready = self.js_ready.lock().await;
                    if !*ready {
                        if let Err(e) = ensure_jetstream_stream(
                            &js,
                            &self.endpoint.stream_name,
                            &self.endpoint.subject,
                        )
                        .await
                        {
                            self.metrics
                                .inc_mq("nats", "out", "error", items.len() as u64);
                            return Ok(vec![MergeOutcome::TransientError(e.to_string()); items.len()]);
                        }
                        *ready = true;
                    }
                }
                match js
                    .publish(self.endpoint.subject.clone(), envelope.into())
                    .await
                {
                    Ok(ack_fut) => ack_fut.await.map(|_| ()).map_err(|e| e.to_string()),
                    Err(e) => Err(e.to_string()),
                }
            } else {
                match client
                    .publish(self.endpoint.subject.clone(), envelope.into())
                    .await
                {
                    Ok(()) => client.flush().await.map_err(|e| e.to_string()),
                    Err(e) => Err(e.to_string()),
                }
            };

            self.metrics
                .merge_rtt_seconds
                .get_or_create(&PeerLabels {
                    peer: self.peer_site.clone(),
                })
                .observe(started.elapsed().as_secs_f64());

            Ok(match pub_res {
                Ok(()) => {
                    self.metrics
                        .inc_mq("nats", "out", "published", items.len() as u64);
                    vec![MergeOutcome::Merged(None); items.len()]
                }
                Err(msg) => {
                    self.metrics.inc_mq("nats", "out", "error", items.len() as u64);
                    if self.endpoint.jetstream {
                        *self.js_ready.lock().await = false;
                    }
                    vec![MergeOutcome::TransientError(msg); items.len()]
                }
            })
        }, move || async move {
            if self.endpoint.jetstream {
                *self.js_ready.lock().await = false;
            }
        }))
    }
}

// ---------------------------------------------------------------------------
// Receiver
// ---------------------------------------------------------------------------

pub async fn start_nats_receiver(
    raw_url: &str,
    local_site: Option<String>,
    tls_files: TlsFiles,
    local: Arc<ValkeyClient>,
    metrics: Arc<Metrics>,
    mut shutdown: watch::Receiver<bool>,
) -> Result<tokio::task::JoinHandle<()>> {
    let ep = NatsEndpoint::parse(raw_url)?;
    info!(
        server = %ep.server_url,
        subject = %ep.subject,
        jetstream = ep.jetstream,
        "starting NATS CRDT receiver"
    );

    let handle = tokio::spawn(async move {
        loop {
            if *shutdown.borrow() {
                return;
            }
            let client = match connect_nats(&ep, &tls_files).await {
                Ok(c) => c,
                Err(e) => {
                    warn!(server = %ep.server_url, error = %e, "NATS receiver connect failed; retrying");
                    tokio::select! {
                        _ = shutdown.changed() => if *shutdown.borrow() { return; },
                        _ = tokio::time::sleep(Duration::from_millis(500)) => {}
                    }
                    continue;
                }
            };

            if ep.jetstream {
                if let Err(e) = run_jetstream_loop(
                    &client,
                    &ep,
                    local_site.as_deref(),
                    &local,
                    &metrics,
                    &mut shutdown,
                )
                .await
                {
                    warn!(server = %ep.server_url, error = %e, "NATS JetStream receiver loop interrupted; reconnecting");
                }
            } else if let Err(e) = run_core_nats_loop(
                &client,
                &ep,
                local_site.as_deref(),
                &local,
                &metrics,
                &mut shutdown,
            )
            .await
            {
                warn!(server = %ep.server_url, error = %e, "NATS Core receiver loop interrupted; reconnecting");
            }

            if *shutdown.borrow() {
                return;
            }
            tokio::select! {
                _ = shutdown.changed() => if *shutdown.borrow() { return; },
                _ = tokio::time::sleep(Duration::from_millis(500)) => {}
            }
        }
    });

    Ok(handle)
}

async fn run_core_nats_loop(
    client: &async_nats::Client,
    ep: &NatsEndpoint,
    local_site: Option<&str>,
    local: &ValkeyClient,
    metrics: &Metrics,
    shutdown: &mut watch::Receiver<bool>,
) -> Result<()> {
    let mut sub = client
        .subscribe(ep.subject.clone())
        .await
        .with_context(|| format!("failed to subscribe to NATS subject '{}'", ep.subject))?;
    info!(subject = %ep.subject, "NATS Core receiver subscribed");

    loop {
        tokio::select! {
            _ = shutdown.changed() => {
                if *shutdown.borrow() {
                    let _ = sub.unsubscribe().await;
                    return Ok(());
                }
            }
            msg = sub.next() => {
                match msg {
                    Some(m) => {
                        match apply_mq_message("nats", local_site, local, metrics, &m.payload).await {
                            Ok(()) => {}
                            Err(ApplyError::Permanent(reason)) => {
                                warn!(
                                    subject = %ep.subject,
                                    error = %reason,
                                    "permanent CRDT error on NATS Core message; skipping"
                                );
                                metrics.inc_mq("nats", "in", "permanent_error", 1);
                            }
                            Err(ApplyError::Transient(e)) => {
                                warn!(error = %e, "failed to apply NATS Core delta to local Valkey");
                            }
                        }
                    }
                    None => anyhow::bail!("NATS subscription stream ended"),
                }
            }
        }
    }
}

async fn quarantine_jetstream(
    js: &jetstream::Context,
    ep: &NatsEndpoint,
    msg_subject: &str,
    site: Option<&str>,
    payload: bytes::Bytes,
    reason: &str,
) -> Result<()> {
    let dlq_subject = format!("{msg_subject}.dlq");
    let dlq_stream = format!("{}_DLQ", ep.stream_name);
    ensure_jetstream_stream(js, &dlq_stream, &dlq_subject).await?;
    let mut headers = async_nats::HeaderMap::new();
    headers.insert("crdt-site", site.unwrap_or_default());
    headers.insert("crdt-subject", msg_subject);
    headers.insert("crdt-reason", reason);
    let ack_fut = js
        .publish_with_headers(dlq_subject.clone(), headers, payload)
        .await
        .with_context(|| format!("failed to publish JetStream DLQ message to '{dlq_subject}'"))?;
    ack_fut
        .await
        .with_context(|| format!("JetStream DLQ publish ack failed for '{dlq_subject}'"))?;
    warn!(
        stream = %dlq_stream,
        subject = %dlq_subject,
        %reason,
        "NATS JetStream message quarantined for replay"
    );
    Ok(())
}

async fn run_jetstream_loop(
    client: &async_nats::Client,
    ep: &NatsEndpoint,
    local_site: Option<&str>,
    local: &ValkeyClient,
    metrics: &Metrics,
    shutdown: &mut watch::Receiver<bool>,
) -> Result<()> {
    let js = jetstream::new(client.clone());
    let stream = ensure_jetstream_stream(&js, &ep.stream_name, &ep.subject).await?;
    let durable_name = ep.durable.clone().unwrap_or_else(|| {
        let suffix = local_site.unwrap_or("receiver");
        format!("crdt_syncer_{}", suffix.replace(|c: char| !c.is_ascii_alphanumeric(), "_"))
    });

    let consumer = stream
        .get_or_create_consumer(
            &durable_name,
            jetstream::consumer::pull::Config {
                durable_name: Some(durable_name.clone()),
                filter_subject: ep.subject.clone(),
                ack_policy: jetstream::consumer::AckPolicy::Explicit,
                ..Default::default()
            },
        )
        .await
        .with_context(|| format!("failed to create JetStream consumer '{durable_name}'"))?;

    let mut messages = consumer.messages().await?;
    info!(
        stream = %ep.stream_name,
        subject = %ep.subject,
        durable = %durable_name,
        "NATS JetStream receiver consuming"
    );

    loop {
        tokio::select! {
            _ = shutdown.changed() => {
                if *shutdown.borrow() {
                    return Ok(());
                }
            }
            item = messages.next() => {
                match item {
                    Some(Ok(msg)) => {
                        match apply_mq_message("nats", local_site, local, metrics, &msg.payload).await {
                            Ok(()) => {
                                if let Ok(info) = msg.info() {
                                    metrics.set_mq_offset(
                                        "nats",
                                        &ep.stream_name,
                                        &ep.subject,
                                        0,
                                        info.stream_sequence as i64,
                                    );
                                }
                                if let Err(e) = msg.ack().await {
                                    debug!(error = %e, "JetStream ack failed");
                                }
                            }
                            Err(ApplyError::Permanent(reason)) => {
                                let msg_subject = msg.subject.as_str();
                                if msg_subject.ends_with(".dlq") || ep.subject.ends_with(".dlq") {
                                    warn!(
                                        subject = %msg_subject,
                                        %reason,
                                        "permanent error while replaying JetStream DLQ; leaving unacked"
                                    );
                                    metrics.inc_mq("nats", "in", "quarantine_error", 1);
                                    let _ = msg
                                        .ack_with(jetstream::AckKind::Nak(Some(Duration::from_secs(2))))
                                        .await;
                                } else {
                                    match quarantine_jetstream(
                                        &js,
                                        ep,
                                        msg_subject,
                                        local_site,
                                        msg.payload.clone(),
                                        &reason,
                                    )
                                    .await
                                    {
                                        Ok(()) => {
                                            metrics.inc_mq("nats", "in", "quarantined", 1);
                                            if let Ok(info) = msg.info() {
                                                metrics.set_mq_offset(
                                                    "nats",
                                                    &ep.stream_name,
                                                    &ep.subject,
                                                    0,
                                                    info.stream_sequence as i64,
                                                );
                                            }
                                            if let Err(e) = msg.ack().await {
                                                debug!(error = %e, "JetStream ack after quarantine failed");
                                            }
                                        }
                                        Err(e) => {
                                            warn!(
                                                subject = %msg_subject,
                                                error = %e,
                                                "failed to quarantine JetStream message; retrying"
                                            );
                                            metrics.inc_mq("nats", "in", "quarantine_error", 1);
                                            let _ = msg
                                                .ack_with(jetstream::AckKind::Nak(Some(Duration::from_millis(500))))
                                                .await;
                                        }
                                    }
                                }
                            }
                            Err(ApplyError::Transient(e)) => {
                                warn!(error = %e, "local Valkey unavailable; leaving JetStream message unacked");
                                let _ = msg.ack_with(jetstream::AckKind::Nak(Some(Duration::from_millis(500)))).await;
                            }
                        }
                    }
                    Some(Err(e)) => anyhow::bail!("JetStream consumer error: {e}"),
                    None => anyhow::bail!("JetStream consumer stream ended"),
                }
            }
        }
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn parses_nats_urls() {
        let ep = NatsEndpoint::parse("nats://10.0.0.1:4222/crdt.delta?jetstream=true&stream=S1&durable=dc1").unwrap();
        assert_eq!(ep.server_url, "10.0.0.1:4222");
        assert_eq!(ep.subject, "crdt.delta");
        assert!(!ep.tls);
        assert!(ep.jetstream);
        assert_eq!(ep.stream_name, "S1");
        assert_eq!(ep.durable.as_deref(), Some("dc1"));

        let ep2 = NatsEndpoint::parse("nats+tls://broker.local:4222").unwrap();
        assert!(ep2.tls);
        assert_eq!(ep2.subject, "crdt.delta");
        assert!(!ep2.jetstream);
    }

    #[test]
    fn nats_subject_wildcard_matching() {
        assert!(nats_subject_matches("crdt.delta", "crdt.delta"));
        assert!(!nats_subject_matches("crdt.delta", "crdt.other"));
        assert!(nats_subject_matches("crdt.*", "crdt.delta"));
        assert!(!nats_subject_matches("dc1.*", "crdt.delta"));
        assert!(!nats_subject_matches("crdt.*", "crdt.delta.dc1"));
        assert!(nats_subject_matches("crdt.>", "crdt.delta"));
        assert!(nats_subject_matches("crdt.>", "crdt.delta.dc1"));
        assert!(nats_subject_matches("crdt.>", "crdt.*"));
        assert!(!nats_subject_matches("crdt.*", "crdt.>"));
        assert!(!nats_subject_matches("*", ">"));
        assert!(!nats_subject_matches("orders.>", "crdt.delta"));
        assert!(!nats_subject_matches("crdt.>", "crdt"));
        assert!(!nats_subject_matches("crdt.>.extra", "crdt.delta.extra"));
        assert!(nats_subject_matches(">", "crdt.delta"));
        assert!(!nats_subject_matches("", "crdt.delta"));
    }
}
