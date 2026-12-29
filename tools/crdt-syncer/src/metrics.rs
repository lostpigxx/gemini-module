//! Prometheus metrics registry and `/metrics`, `/healthz`, `/readyz` HTTP server.

use std::net::SocketAddr;
use std::sync::atomic::{AtomicBool, AtomicI64, Ordering};
use std::sync::Arc;

use anyhow::Result;
use axum::extract::State;
use axum::http::{header, StatusCode};
use axum::response::IntoResponse;
use axum::routing::get;
use axum::Router;
use prometheus_client::encoding::text::encode;
use prometheus_client::encoding::EncodeLabelSet;
use prometheus_client::metrics::counter::Counter;
use prometheus_client::metrics::family::Family;
use prometheus_client::metrics::gauge::Gauge;
use prometheus_client::metrics::histogram::{exponential_buckets, Histogram};
use prometheus_client::registry::{Metric, Registry};
use tokio::net::TcpListener;
use tokio::sync::watch;
use tracing::{info, warn};

use crate::valkey::ValkeyClient;

#[derive(Clone, Debug, Hash, PartialEq, Eq, EncodeLabelSet)]
pub struct PeerOutcomeLabels {
    pub peer: String,
    pub outcome: String,
}

#[derive(Clone, Debug, Hash, PartialEq, Eq, EncodeLabelSet)]
pub struct PeerDirLabels {
    pub peer: String,
    pub direction: String,
}

#[derive(Clone, Debug, Hash, PartialEq, Eq, EncodeLabelSet)]
pub struct PeerLabels {
    pub peer: String,
}

#[derive(Clone, Debug, Hash, PartialEq, Eq, EncodeLabelSet)]
pub struct SourceLabels {
    pub source: String,
}

#[derive(Clone, Debug, Hash, PartialEq, Eq, EncodeLabelSet)]
pub struct ResultLabels {
    pub result: String,
}

#[derive(Clone, Debug, Hash, PartialEq, Eq, EncodeLabelSet)]
pub struct HttpLabels {
    pub endpoint: String,
    pub status: u16,
}

#[derive(Clone, Debug, Hash, PartialEq, Eq, EncodeLabelSet)]
pub struct MqMessageLabels {
    pub backend: String,
    pub direction: String,
    pub outcome: String,
}

#[derive(Clone, Debug, Hash, PartialEq, Eq, EncodeLabelSet)]
pub struct MqOffsetLabels {
    pub source: String,
    pub backend: String,
    pub topic: String,
    pub partition: i32,
}

#[derive(Clone, Debug, Hash, PartialEq, Eq, EncodeLabelSet)]
pub struct PeerKindLabels {
    pub peer: String,
    pub kind: String,
}

pub struct Metrics {
    registry: Registry,
    pub pushes_total: Family<PeerOutcomeLabels, Counter>,
    pub delta_bytes_total: Family<PeerDirLabels, Counter>,
    pub wire_bytes_total: Family<PeerDirLabels, Counter>,
    pub push_duration_seconds: Family<PeerLabels, Histogram>,
    pub merge_rtt_seconds: Family<PeerLabels, Histogram>,
    pub batch_size: Family<PeerLabels, Histogram>,
    pub inflight_keys: Family<PeerLabels, Gauge<i64, AtomicI64>>,
    pub dirty_queue_depth: Family<PeerLabels, Gauge<i64, AtomicI64>>,
    pub peer_up: Family<PeerLabels, Gauge<i64, AtomicI64>>,
    pub events_received_total: Family<SourceLabels, Counter>,
    pub checkpoint_entries: Gauge<i64, AtomicI64>,
    pub checkpoint_flushes_total: Family<ResultLabels, Counter>,
    pub http_requests_total: Family<HttpLabels, Counter>,
    #[allow(dead_code)]
    pub mq_messages_total: Family<MqMessageLabels, Counter>,
    #[allow(dead_code)]
    pub mq_consumer_offset: Family<MqOffsetLabels, Gauge<i64, AtomicI64>>,
    pub config_reloads_total: Family<ResultLabels, Counter>,
    pub rate_limited_total: Family<PeerKindLabels, Counter>,
    pub rate_limit_wait_seconds: Family<PeerKindLabels, Histogram>,
    pub checkpoint_pruned_total: Counter,
    pub last_scan_timestamp_seconds: Gauge<i64, AtomicI64>,
    ready: AtomicBool,
}

type HistogramCtor = fn() -> Histogram;

fn reg<M: Clone + Metric>(registry: &mut Registry, name: &str, help: &str, metric: M) -> M {
    registry.register(name, help, metric.clone());
    metric
}

fn reg_hist<L>(
    registry: &mut Registry,
    name: &str,
    help: &str,
    ctor: HistogramCtor,
) -> Family<L, Histogram>
where
    L: Clone + Eq + std::hash::Hash + std::fmt::Debug + EncodeLabelSet + Send + Sync + 'static,
{
    reg(registry, name, help, Family::new_with_constructor(ctor))
}

fn latency_histogram() -> Histogram {
    Histogram::new(exponential_buckets(0.0005, 2.0, 14))
}

fn batch_size_histogram() -> Histogram {
    Histogram::new(exponential_buckets(1.0, 2.0, 10))
}

fn rate_limit_histogram() -> Histogram {
    Histogram::new(exponential_buckets(0.001, 2.0, 13))
}

impl Metrics {
    pub fn new() -> Arc<Self> {
        let mut r = Registry::default();
        let m = Self {
            pushes_total: reg(
                &mut r,
                "crdt_syncer_pushes",
                "Total CRDT key sync push outcomes per peer",
                Family::default(),
            ),
            delta_bytes_total: reg(
                &mut r,
                "crdt_syncer_delta_bytes",
                "Total uncompressed CRDT delta bytes transferred",
                Family::default(),
            ),
            wire_bytes_total: reg(
                &mut r,
                "crdt_syncer_wire_bytes",
                "Total wire bytes transferred after optional compression",
                Family::default(),
            ),
            push_duration_seconds: reg_hist(
                &mut r,
                "crdt_syncer_push_duration_seconds",
                "End-to-end batch sync duration in seconds",
                latency_histogram,
            ),
            merge_rtt_seconds: reg_hist(
                &mut r,
                "crdt_syncer_merge_rtt_seconds",
                "Remote merge round-trip latency in seconds",
                latency_histogram,
            ),
            batch_size: reg_hist(
                &mut r,
                "crdt_syncer_batch_size",
                "Number of keys dispatched per merge batch",
                batch_size_histogram,
            ),
            inflight_keys: reg(
                &mut r,
                "crdt_syncer_inflight_keys",
                "Current number of keys inflight to a peer",
                Family::default(),
            ),
            dirty_queue_depth: reg(
                &mut r,
                "crdt_syncer_dirty_queue_depth",
                "Current dirty key queue depth waiting to sync to a peer",
                Family::default(),
            ),
            peer_up: reg(
                &mut r,
                "crdt_syncer_peer_up",
                "Remote peer health (1 = healthy, 0 = failing)",
                Family::default(),
            ),
            events_received_total: reg(
                &mut r,
                "crdt_syncer_events_received",
                "Total CRDT key notifications received from keyspace events or SCAN",
                Family::default(),
            ),
            checkpoint_entries: reg(
                &mut r,
                "crdt_syncer_checkpoint_entries",
                "Current number of persisted (peer, key) checkpoint entries",
                Gauge::default(),
            ),
            checkpoint_flushes_total: reg(
                &mut r,
                "crdt_syncer_checkpoint_flushes",
                "Total checkpoint batch flush attempts to redb",
                Family::default(),
            ),
            http_requests_total: reg(
                &mut r,
                "crdt_syncer_http_requests",
                "Total HTTP receiver requests handled",
                Family::default(),
            ),
            mq_messages_total: reg(
                &mut r,
                "crdt_syncer_mq_messages",
                "Total message-queue delta items published or consumed",
                Family::default(),
            ),
            mq_consumer_offset: reg(
                &mut r,
                "crdt_syncer_mq_consumer_offset",
                "Latest applied message-queue consumer offset per topic and partition",
                Family::default(),
            ),
            config_reloads_total: reg(
                &mut r,
                "crdt_syncer_config_reloads",
                "Total SIGHUP dynamic configuration reload attempts",
                Family::default(),
            ),
            rate_limited_total: reg(
                &mut r,
                "crdt_syncer_rate_limited",
                "Total batches throttled by per-peer rate limiters",
                Family::default(),
            ),
            rate_limit_wait_seconds: reg_hist(
                &mut r,
                "crdt_syncer_rate_limit_wait_seconds",
                "Time spent waiting on per-peer token bucket rate limiters in seconds",
                rate_limit_histogram,
            ),
            checkpoint_pruned_total: reg(
                &mut r,
                "crdt_syncer_checkpoint_pruned",
                "Total expired checkpoint entries pruned by runtime TTL",
                Counter::default(),
            ),
            last_scan_timestamp_seconds: reg(
                &mut r,
                "crdt_syncer_last_scan_timestamp_seconds",
                "Unix timestamp of the last completed full SCAN pass",
                Gauge::default(),
            ),
            registry: r,
            ready: AtomicBool::new(false),
        };
        Arc::new(m)
    }

    pub fn set_ready(&self, ready: bool) {
        self.ready.store(ready, Ordering::Relaxed);
    }

    pub fn is_ready(&self) -> bool {
        self.ready.load(Ordering::Relaxed)
    }

    pub fn inc_push(&self, peer: &str, outcome: &str) {
        self.pushes_total
            .get_or_create(&PeerOutcomeLabels {
                peer: peer.to_string(),
                outcome: outcome.to_string(),
            })
            .inc();
    }

    pub fn add_delta_bytes(&self, peer: &str, direction: &str, n: u64) {
        self.delta_bytes_total
            .get_or_create(&PeerDirLabels {
                peer: peer.to_string(),
                direction: direction.to_string(),
            })
            .inc_by(n);
    }

    pub fn add_wire_bytes(&self, peer: &str, direction: &str, n: u64) {
        self.wire_bytes_total
            .get_or_create(&PeerDirLabels {
                peer: peer.to_string(),
                direction: direction.to_string(),
            })
            .inc_by(n);
    }

    pub fn set_peer_up(&self, peer: &str, up: bool) {
        self.peer_up
            .get_or_create(&PeerLabels {
                peer: peer.to_string(),
            })
            .set(if up { 1 } else { 0 });
    }

    pub fn inc_event(&self, source: &str, n: u64) {
        self.events_received_total
            .get_or_create(&SourceLabels {
                source: source.to_string(),
            })
            .inc_by(n);
    }

    pub fn inc_http(&self, endpoint: &str, status: u16) {
        self.http_requests_total
            .get_or_create(&HttpLabels {
                endpoint: endpoint.to_string(),
                status,
            })
            .inc();
    }

    #[allow(dead_code)]
    pub fn inc_mq(&self, backend: &str, direction: &str, outcome: &str, n: u64) {
        self.mq_messages_total
            .get_or_create(&MqMessageLabels {
                backend: backend.to_string(),
                direction: direction.to_string(),
                outcome: outcome.to_string(),
            })
            .inc_by(n);
    }

    #[allow(dead_code)]
    pub fn set_mq_offset(&self, backend: &str, source: &str, topic: &str, partition: i32, offset: i64) {
        self.mq_consumer_offset
            .get_or_create(&MqOffsetLabels {
                source: source.to_string(),
                backend: backend.to_string(),
                topic: topic.to_string(),
                partition,
            })
            .set(offset);
    }

    pub fn inc_config_reload(&self, ok: bool) {
        self.config_reloads_total
            .get_or_create(&ResultLabels {
                result: if ok { "ok" } else { "error" }.to_string(),
            })
            .inc();
    }

    pub fn observe_rate_limit(&self, peer: &str, kind: &str, waited_secs: f64) {
        let labels = PeerKindLabels {
            peer: peer.to_string(),
            kind: kind.to_string(),
        };
        self.rate_limited_total.get_or_create(&labels).inc();
        self.rate_limit_wait_seconds
            .get_or_create(&labels)
            .observe(waited_secs);
    }

    pub fn encode_text(&self) -> String {
        let mut buf = String::new();
        let _ = encode(&mut buf, &self.registry);
        buf
    }
}

#[derive(Clone)]
struct AdminState {
    metrics: Arc<Metrics>,
    local: Option<Arc<ValkeyClient>>,
}

async fn handle_metrics(State(st): State<AdminState>) -> impl IntoResponse {
    (
        StatusCode::OK,
        [(
            header::CONTENT_TYPE,
            "application/openmetrics-text; version=1.0.0; charset=utf-8",
        )],
        st.metrics.encode_text(),
    )
}

async fn handle_healthz() -> impl IntoResponse {
    (StatusCode::OK, "ok\n")
}

async fn handle_readyz(State(st): State<AdminState>) -> impl IntoResponse {
    if !st.metrics.is_ready() {
        return (StatusCode::SERVICE_UNAVAILABLE, "not ready\n");
    }
    if let Some(ref client) = st.local {
        if client.ping().await.is_err() {
            return (StatusCode::SERVICE_UNAVAILABLE, "local valkey unreachable\n");
        }
    }
    (StatusCode::OK, "ready\n")
}

/// Start the Prometheus & health HTTP server on `listen_addr`.
pub async fn start_admin_server(
    listen_addr: &str,
    metrics: Arc<Metrics>,
    local: Option<Arc<ValkeyClient>>,
    mut shutdown: watch::Receiver<bool>,
) -> Result<(SocketAddr, tokio::task::JoinHandle<()>)> {
    let listener = TcpListener::bind(listen_addr).await?;
    let bound = listener.local_addr()?;
    let app = Router::new()
        .route("/metrics", get(handle_metrics))
        .route("/healthz", get(handle_healthz))
        .route("/readyz", get(handle_readyz))
        .with_state(AdminState { metrics, local });

    info!(addr = %bound, "Prometheus metrics & health server listening");

    let handle = tokio::spawn(async move {
        let server = axum::serve(listener, app).with_graceful_shutdown(async move {
            loop {
                if *shutdown.borrow() {
                    break;
                }
                if shutdown.changed().await.is_err() {
                    break;
                }
            }
        });
        if let Err(e) = server.await {
            warn!(error = %e, "metrics server exited with error");
        }
    });

    Ok((bound, handle))
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn encodes_valid_prometheus_text() {
        let m = Metrics::new();
        m.inc_push("dc2", "pushed");
        m.set_peer_up("dc2", true);
        m.checkpoint_entries.set(42);
        let text = m.encode_text();
        assert!(text.contains("crdt_syncer_pushes_total"));
        assert!(text.contains("crdt_syncer_peer_up"));
        assert!(text.contains("crdt_syncer_checkpoint_entries 42"));
        assert!(text.ends_with("# EOF\n"));
    }
}
