//! Shared message-queue binary envelope (`GMQE` v1 + JSON interop fallback)
//! and receiver-side CRDT.MERGE application logic used by NATS and Kafka transports.
//!
//! Binary layout (`GMQE` v1):
//! - Magic: `b"GMQE"` (4 bytes)
//! - Version: `1` (u8)
//! - Flags: `u8` (bit 0 = payload is zstd compressed)
//! - Origin site: `u16_le(len)` + UTF-8 site bytes
//! - Timestamp: `u64_le(sent_unix_ms)`
//! - Payload: `encode_batch_request(&items)` (optionally zstd compressed)
//!
//! JSON fallback (compatible with `examples/crdt_syncer/crdt_syncer.py` BroadcastTransport docstring):
//! `{"site": "<origin>", "key": "<base64>", "delta": "<base64>"}`

use std::time::Duration;

use base64::engine::general_purpose::{STANDARD, URL_SAFE};
use base64::Engine;
use serde::Deserialize;
use tracing::{debug, warn};

use crate::checkpoint::now_unix_ms;
use crate::metrics::Metrics;
use crate::transport::http::{decode_batch_request, encode_batch_request};
use crate::transport::MergeBatchItem;
use crate::valkey::ValkeyClient;

pub const GMQE_MAGIC: [u8; 4] = *b"GMQE";
pub const GMQE_VERSION: u8 = 1;
pub const FLAG_ZSTD: u8 = 1 << 0;
const MQ_MAX_DECOMPRESSED_BYTES: usize = 32 * 1024 * 1024;

#[derive(Debug, Clone, PartialEq, Eq)]
pub struct MqEnvelope {
    pub origin: String,
    pub sent_unix_ms: u64,
    pub items: Vec<MergeBatchItem>,
}

#[allow(dead_code)]
pub fn encode_mq_envelope(origin: &str, items: &[MergeBatchItem], compress: bool) -> Vec<u8> {
    let raw_payload = encode_batch_request(items);
    let (payload, flags) = if compress && raw_payload.len() >= 256 {
        match zstd::bulk::compress(&raw_payload, 1) {
            Ok(c) if c.len() < raw_payload.len() => (c, FLAG_ZSTD),
            _ => (raw_payload, 0),
        }
    } else {
        (raw_payload, 0)
    };

    let ob = origin.as_bytes();
    let olen = ob.len().min(u16::MAX as usize) as u16;
    let sent_ms = now_unix_ms();

    let mut out = Vec::with_capacity(16 + olen as usize + payload.len());
    out.extend_from_slice(&GMQE_MAGIC);
    out.push(GMQE_VERSION);
    out.push(flags);
    out.extend_from_slice(&olen.to_le_bytes());
    out.extend_from_slice(&ob[..olen as usize]);
    out.extend_from_slice(&sent_ms.to_le_bytes());
    out.extend_from_slice(&payload);
    out
}

#[derive(Deserialize)]
struct JsonSingleMessage {
    site: String,
    key: String,
    delta: String,
}

fn decode_b64_flex(s: &str) -> Result<Vec<u8>, String> {
    STANDARD
        .decode(s)
        .or_else(|_| URL_SAFE.decode(s))
        .map_err(|e| format!("invalid base64 in JSON MQ message: {e}"))
}

pub fn decode_mq_envelope(data: &[u8]) -> Result<MqEnvelope, String> {
    if data.starts_with(&GMQE_MAGIC) {
        if data.len() < 16 {
            return Err("truncated GMQE header".into());
        }
        let version = data[4];
        if version != GMQE_VERSION {
            return Err(format!("unsupported GMQE version {version}"));
        }
        let flags = data[5];
        if (flags & !FLAG_ZSTD) != 0 {
            return Err(format!("unsupported GMQE flags 0x{flags:02x}"));
        }
        let olen = u16::from_le_bytes([data[6], data[7]]) as usize;
        if data.len() < 16 + olen {
            return Err("truncated GMQE origin/timestamp".into());
        }
        let origin = String::from_utf8(data[8..8 + olen].to_vec())
            .map_err(|_| "non-UTF8 origin site in GMQE envelope".to_string())?;
        let ts_off = 8 + olen;
        let sent_unix_ms = u64::from_le_bytes(data[ts_off..ts_off + 8].try_into().unwrap());
        let payload_slice = &data[ts_off + 8..];

        let decoded_payload = if (flags & FLAG_ZSTD) != 0 {
            super::decompress_zstd_bounded(payload_slice, MQ_MAX_DECOMPRESSED_BYTES)
                .map_err(|e| format!("zstd decompress GMQE payload failed: {e}"))?
        } else {
            payload_slice.to_vec()
        };

        let items = decode_batch_request(&decoded_payload)?;
        return Ok(MqEnvelope {
            origin,
            sent_unix_ms,
            items,
        });
    }

    // Fallback: JSON single-key message for external producers.
    if data.first() == Some(&b'{') {
        let msg: JsonSingleMessage =
            serde_json::from_slice(data).map_err(|e| format!("invalid JSON MQ message: {e}"))?;
        let key = decode_b64_flex(&msg.key)?;
        let delta = decode_b64_flex(&msg.delta)?;
        return Ok(MqEnvelope {
            origin: msg.site,
            sent_unix_ms: 0,
            items: vec![MergeBatchItem { key, delta }],
        });
    }

    Err("unrecognized MQ message format (expected GMQE v1 or JSON)".into())
}

#[derive(Debug, thiserror::Error)]
pub enum ApplyError {
    #[error("{0}")]
    Transient(String),
    #[error("{0}")]
    Permanent(String),
}

fn permanent_merge_error(e: &crate::resp::RespError) -> bool {
    match e {
        crate::resp::RespError::Server { code, message } => {
            code == "WRONGTYPE" || matches!(message.as_str(),
                "ERR invalid CRDT payload" | "ERR unsupported CRDT encoding version"
                | "ERR CRDT member or field too long" | "ERR CRDT value too long"
                | "ERR CRDT counter overflow" | "ERR CRDT map field is not a counter"
                // A writer table at capacity or exhausted clock needs intervention on this key.
                | "ERR CRDT writer limit reached for this key"
                | "ERR CRDT clock exhausted")
        }
        _ => false,
    }
}

/// Apply an incoming MQ envelope to local Valkey using pipelined `CRDT.MERGE`.
///
/// Semantics (aligned with `doc/gemini-crdt/crdt-followups.md`):
/// - Self-originated messages on shared broadcast topics are skipped immediately.
/// - `CRDTSTALE` is counted and NOT retried (periodic anti-entropy / context push closes the gap).
/// - `CRDTKEY` is logged, counted, and skipped.
/// - Transient Valkey errors (e.g. local restart/loading/failover) are retried with bounded backoff;
///   if still unavailable after retries, returns `Err` so the caller avoids acking/advancing offset.
#[allow(dead_code)]
pub async fn apply_mq_message(
    backend: &str,
    local_site: Option<&str>,
    local: &ValkeyClient,
    metrics: &Metrics,
    raw: &[u8],
) -> Result<(), ApplyError> {
    metrics.add_wire_bytes(backend, "in", raw.len() as u64);

    let env = match decode_mq_envelope(raw) {
        Ok(e) => e,
        Err(msg) => {
            metrics.inc_mq(backend, "in", "decode_error", 1);
            return Err(ApplyError::Permanent(msg));
        }
    };

    if let Some(site) = local_site {
        if !site.is_empty() && env.origin == site {
            metrics.inc_mq(backend, "in", "skipped_self", env.items.len() as u64);
            return Ok(());
        }
    }

    if env.items.is_empty() {
        return Ok(());
    }

    let delta_bytes: u64 = env.items.iter().map(|i| i.delta.len() as u64).sum();
    metrics.add_delta_bytes(backend, "in", delta_bytes);

    // A mixed envelope must finish its transient retries before quarantine.
    // Replaying the original envelope is safe because MERGE is idempotent.
    let mut permanent = None;
    let mut pending = env.items;
    for attempt in 0..8 {
        let cmds: Vec<(Vec<u8>, Vec<Vec<u8>>)> = pending
            .iter()
            .map(|item| {
                (
                    item.key.clone(),
                    vec![b"CRDT.MERGE".to_vec(), item.key.clone(), item.delta.clone()],
                )
            })
            .collect();

        let replies = local.execute_keyed_batch(&cmds).await;
        let mut retry_items = Vec::new();
        let mut last_err = None;

        for (item, reply) in pending.into_iter().zip(replies.into_iter()) {
            match reply {
                Ok(_) => {
                    metrics.inc_mq(backend, "in", "merged", 1);
                }
                Err(e) => match e.server_code() {
                    Some("CRDTSTALE") => {
                        debug!(
                            backend,
                            origin = %env.origin,
                            key = %String::from_utf8_lossy(&item.key),
                            "MQ delta rejected as CRDTSTALE; skipping for anti-entropy"
                        );
                        metrics.inc_mq(backend, "in", "stale", 1);
                    }
                    Some("CRDTKEY") => {
                        warn!(
                            backend,
                            origin = %env.origin,
                            key = %String::from_utf8_lossy(&item.key),
                            error = %e,
                            "MQ delta rejected with CRDTKEY; skipped"
                        );
                        metrics.inc_mq(backend, "in", "key_binding", 1);
                    }
                    _ if permanent_merge_error(&e) => {
                        permanent = Some(ApplyError::Permanent(e.to_string()));
                    }
                    _ => {
                        last_err = Some(e.to_string());
                        retry_items.push(item);
                    }
                },
            }
        }

        if retry_items.is_empty() {
            return permanent.map_or(Ok(()), Err);
        }

        if attempt == 7 {
            metrics.inc_mq(backend, "in", "error", retry_items.len() as u64);
            return Err(ApplyError::Transient(last_err.unwrap_or_else(|| "local Valkey unreachable".into())));
        }

        pending = retry_items;
        local.clear_pools().await;
        tokio::time::sleep(Duration::from_millis(100 * (attempt as u64 + 1))).await;
    }

    Ok(())
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn quarantine_only_deterministic_record_errors() {
        use crate::resp::RespError;
        let server = |code: &str, message: &str| RespError::Server {
            code: code.into(), message: message.into(),
        };
        assert!(permanent_merge_error(&server("WRONGTYPE", "WRONGTYPE CRDT")));
        assert!(permanent_merge_error(&server("ERR", "ERR invalid CRDT payload")));
        assert!(permanent_merge_error(&server("ERR", "ERR CRDT writer limit reached for this key")));
        assert!(permanent_merge_error(&server("ERR", "ERR CRDT clock exhausted")));
        assert!(!permanent_merge_error(&server("LOADING", "LOADING")));
        assert!(!permanent_merge_error(&server("ERR", "ERR out of memory")));
        assert!(!permanent_merge_error(&RespError::Timeout));
    }

    #[test]
    fn gmqe_roundtrip_uncompressed_and_compressed() {
        let small = vec![MergeBatchItem {
            key: b"k:1".to_vec(),
            delta: b"abc".to_vec(),
        }];
        let enc_small = encode_mq_envelope("dc1", &small, true);
        assert_eq!(&enc_small[..4], &GMQE_MAGIC);
        assert_eq!(enc_small[5] & FLAG_ZSTD, 0);
        let dec_small = decode_mq_envelope(&enc_small).unwrap();
        assert_eq!(dec_small.origin, "dc1");
        assert_eq!(dec_small.items.len(), 1);
        assert_eq!(dec_small.items[0].key, b"k:1");
        assert_eq!(dec_small.items[0].delta, b"abc");

        // Repetitive payload triggers zstd compression.
        let big = vec![MergeBatchItem {
            key: b"big\x00key".to_vec(),
            delta: vec![b'A'; 1024],
        }];
        let enc_big = encode_mq_envelope("dc2", &big, true);
        assert_eq!(enc_big[5] & FLAG_ZSTD, FLAG_ZSTD);
        assert!(enc_big.len() < 128);
        let dec_big = decode_mq_envelope(&enc_big).unwrap();
        assert_eq!(dec_big.origin, "dc2");
        assert_eq!(dec_big.items[0].key, b"big\x00key");
        assert_eq!(dec_big.items[0].delta, vec![b'A'; 1024]);
    }

    #[test]
    fn decodes_json_broadcast_fallback() {
        let json = format!(
            r#"{{"site":"dc3","key":"{}","delta":"{}"}}"#,
            STANDARD.encode(b"cart:1"),
            STANDARD.encode(b"GMCD-delta")
        );
        let dec = decode_mq_envelope(json.as_bytes()).unwrap();
        assert_eq!(dec.origin, "dc3");
        assert_eq!(dec.items.len(), 1);
        assert_eq!(dec.items[0].key, b"cart:1");
        assert_eq!(dec.items[0].delta, b"GMCD-delta");
    }

    #[test]
    fn rejects_invalid_envelope() {
        assert!(decode_mq_envelope(b"BAD!").is_err());
        assert!(decode_mq_envelope(b"GMQE\x09\x00\x00\x00\x00\x00\x00\x00\x00\x00\x00\x00").is_err());
    }
}
