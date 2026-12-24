//! Pluggable remote transport abstraction (Direct RESP, HTTP/2 Batch, NATS, and Kafka).

pub mod direct;
pub mod http;
#[cfg(feature = "kafka")]
pub mod kafka;
pub mod mq_wire;
#[cfg(feature = "nats")]
pub mod nats;

use std::future::Future;
use std::pin::Pin;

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
