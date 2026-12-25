//! Pluggable remote transport abstraction (Direct RESP, HTTP/2 Batch, NATS, and Kafka).

pub mod direct;
pub mod http;
#[cfg(feature = "kafka")]
pub mod kafka;
pub mod mq_wire;
#[cfg(feature = "nats")]
pub mod nats;

use std::future::Future;
use std::io::Read;
use std::pin::Pin;

/// Decompress a zstd stream while enforcing a hard upper bound on decompressed bytes.
///
/// Works for both bulk frames (with content size) and streaming frames (without content size),
/// preventing memory exhaustion from zip-bomb payloads.
pub(crate) fn decompress_zstd_bounded(data: &[u8], max_bytes: usize) -> Result<Vec<u8>, String> {
    let decoder = zstd::stream::read::Decoder::new(data)
        .map_err(|e| format!("zstd decoder init failed: {e}"))?;
    let mut limited = decoder.take((max_bytes as u64).saturating_add(1));
    let mut out = Vec::new();
    limited
        .read_to_end(&mut out)
        .map_err(|e| format!("zstd decompress failed: {e}"))?;
    if out.len() > max_bytes {
        return Err(format!(
            "decompressed zstd payload exceeds {max_bytes} byte limit"
        ));
    }
    Ok(out)
}

/// One delta item to push to a remote site.
#[derive(Debug, Clone, PartialEq, Eq)]
pub struct MergeBatchItem {
    pub key: Vec<u8>,
    pub delta: Vec<u8>,
}

/// Per-key result returned by a remote transport.
#[derive(Debug, Clone)]
pub enum MergeOutcome {
    /// Merge succeeded; contains remote site's updated `CONTEXT` bytes (or `None` for async MQ).
    Merged(Option<Vec<u8>>),
    /// Remote rejected with `CRDTSTALE`; optionally carries remote's current `CONTEXT`.
    Stale(Option<Vec<u8>>),
    /// Remote rejected with `CRDTKEY` (key binding mismatch / read-only).
    KeyBinding(String),
    /// Transient network or server error; caller should back off and retry.
    TransientError(String),
}

/// Batch-capable transport for pushing deltas to a remote site.
///
/// Phase 2 message-queue transports (Kafka / NATS) implement this same trait, returning
/// `MergeOutcome::Merged(None)` after durable publish.
pub trait Transport: Send + Sync {
    fn send_batch<'a>(
        &'a self,
        items: &'a [MergeBatchItem],
    ) -> Pin<Box<dyn Future<Output = Vec<MergeOutcome>> + Send + 'a>>;
}

/// Preserve result order across bounded frames. Only split on definite size
/// rejections, never amplify a timeout or a broker outage into per-key retries.
pub struct TooLarge(pub String);

async fn send_sized<'a, F, Fut>(
    items: &'a [MergeBatchItem],
    limit: usize,
    send: F,
) -> Vec<MergeOutcome>
where
    F: Fn(&'a [MergeBatchItem]) -> Fut,
    Fut: Future<Output = Result<Vec<MergeOutcome>, TooLarge>>,
{
    let mut results = Vec::with_capacity(items.len());
    let mut pending = vec![items];
    while let Some(batch) = pending.pop() {
        if batch.is_empty() {
            continue;
        }
        let size = 4 + batch.iter().map(|i| 8 + i.key.len() + i.delta.len()).sum::<usize>();
        if size <= limit || batch.len() == 1 {
            match send(batch).await {
                Ok(out) => {
                    results.extend(out);
                    continue;
                }
                Err(TooLarge(reason)) if batch.len() == 1 => {
                    results.push(MergeOutcome::TransientError(format!(
                        "single delta exceeds transport limit ({size} bytes before compression): {reason}"
                    )));
                    continue;
                }
                Err(_) => {}
            }
        }
        let (left, right) = batch.split_at(batch.len() / 2);
        pending.push(right);
        pending.push(left);
    }
    results
}

/// Bound connect and publish attempts, including a broker client's internal
/// retries. The timeout applies per frame so earlier successes survive a later
/// timeout. Only definite size errors should cause subdivision.
#[cfg(any(feature = "kafka", feature = "nats"))]
async fn send_mq_sized<'a, F, Fut, T, TFut>(
    items: &'a [MergeBatchItem],
    backend: &'static str,
    metrics: &crate::metrics::Metrics,
    send: F,
    on_timeout: T,
) -> Vec<MergeOutcome>
where
    F: Fn(&'a [MergeBatchItem]) -> Fut,
    Fut: Future<Output = Result<Vec<MergeOutcome>, TooLarge>>,
    T: Fn() -> TFut,
    TFut: Future<Output = ()>,
{
    let deadline = std::time::Duration::from_secs(10);
    let on_timeout = &on_timeout;
    send_sized(items, 1_000_000, |batch| {
        let attempt = send(batch);
        async move {
            match tokio::time::timeout(deadline, attempt).await {
                Ok(result) => result,
                Err(_) => {
                    on_timeout().await;
                    metrics.inc_mq(backend, "out", "error", batch.len() as u64);
                    let msg = format!("{backend} publish timed out after {deadline:?}");
                    Ok(vec![MergeOutcome::TransientError(msg); batch.len()])
                }
            }
        }
    }).await
}

#[cfg(test)]
mod tests {
    use super::*;

    #[tokio::test]
    async fn splits_at_byte_budget_and_on_rejection_preserving_order() {
        let items: Vec<_> = (0..7).map(|i| MergeBatchItem {
            key: vec![i], delta: vec![0; 10],
        }).collect();
        let out = send_sized(&items, 80, |batch| async move {
            assert!(batch.len() <= 4);
            if batch.len() > 1 || batch[0].key == [3] {
                return Err(TooLarge("413".into()));
            }
            Ok(vec![MergeOutcome::Merged(Some(batch[0].key.clone()))])
        }).await;
        assert_eq!(out.len(), items.len());
        for (i, item) in out.iter().enumerate() {
            match item {
                MergeOutcome::Merged(Some(key)) => assert_eq!(key, &items[i].key),
                MergeOutcome::TransientError(reason) if i == 3 => assert!(reason.contains("413")),
                other => panic!("unexpected outcome {other:?}"),
            }
        }
    }

    #[test]
    fn bounded_zstd_rejects_oversized_and_accepts_streaming_frames() {
        use std::io::Write;
        // Streaming zstd frame (no content-size header) within limit succeeds.
        let mut enc = zstd::stream::write::Encoder::new(Vec::new(), 1).unwrap();
        enc.write_all(&vec![b'Z'; 4096]).unwrap();
        let streaming = enc.finish().unwrap();
        let dec = decompress_zstd_bounded(&streaming, 4096).unwrap();
        assert_eq!(dec.len(), 4096);

        // Highly compressible payload exceeding limit is rejected without unbounded growth.
        let bomb = zstd::bulk::compress(&vec![0u8; 256 * 1024], 3).unwrap();
        assert!(bomb.len() < 1024);
        let err = decompress_zstd_bounded(&bomb, 4096).unwrap_err();
        assert!(err.contains("exceeds 4096 byte limit"), "{err}");
    }
}
