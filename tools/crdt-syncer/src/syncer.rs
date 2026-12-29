//! Per-peer concurrent CRDT sync engine with two-stage local pipelining,
//! CRDTSTALE retry, CRDTKEY circuit-breaking, and exponential backoff with jitter.

use std::sync::atomic::{AtomicU64, Ordering};
use std::sync::Arc;
use std::time::{Duration, Instant};

use rand::Rng;
use tokio::sync::{watch, Semaphore};
use tracing::{debug, error, info, info_span, warn, Instrument};

use crate::checkpoint::{now_unix_ms, CheckpointStore, KeyState};
use crate::coalesce::KeyCoalescer;
use crate::config::{PeerConfig, PeerKind, ResolvedRunConfig};
use crate::gmcd::{context_includes, decode_context};
use crate::metrics::{Metrics, PeerLabels};
use crate::ratelimit::PeerRateLimiter;
use crate::transport::direct::DirectTransport;
use crate::transport::http::HttpTransport;
use crate::transport::{MergeBatchItem, MergeOutcome, Transport};
use crate::valkey::ValkeyClient;

const MAX_BACKOFF_SECS: f64 = 60.0;

pub struct PeerWorker {
    pub site: String,
    pub spec_url: String,
    pub transport: Arc<dyn Transport>,
    pub coalescer: KeyCoalescer,
    checkpoint_peer: String,
    broadcast: bool,
    // Only finite runs retain failed keys, to report unresolved work on exit.
    failures: Option<parking_lot::Mutex<std::collections::HashSet<Vec<u8>>>>,
    pub semaphore: Arc<Semaphore>,
    pub rate_limiter: PeerRateLimiter,
}

impl PeerWorker {
    pub fn build_one(
        p: &PeerConfig,
        cfg: &ResolvedRunConfig,
        metrics: &Arc<Metrics>,
    ) -> anyhow::Result<Arc<Self>> {
        let transport: Arc<dyn Transport> = match &p.kind {
            PeerKind::Direct(ep) => Arc::new(DirectTransport::new(
                p.site.clone(),
                ep.clone(),
                cfg.peer_cluster,
                cfg.tls.clone(),
                metrics.clone(),
            )),
            PeerKind::Http(url) => Arc::new(HttpTransport::new(
                p.site.clone(),
                url.clone(),
                &cfg.tls,
                cfg.compress,
                metrics.clone(),
            )?),
            PeerKind::Nats(url) => {
                #[cfg(feature = "nats")]
                {
                    Arc::new(crate::transport::nats::NatsTransport::new(
                        p.site.clone(),
                        cfg.site.clone(),
                        url,
                        cfg.tls.clone(),
                        cfg.compress,
                        metrics.clone(),
                    )?)
                }
                #[cfg(not(feature = "nats"))]
                {
                    let _ = url;
                    anyhow::bail!(
                        "peer '{}' uses NATS transport, but this binary was built without `--features nats`",
                        p.site
                    );
                }
            }
            PeerKind::Kafka(url) => {
                #[cfg(feature = "kafka")]
                {
                    Arc::new(crate::transport::kafka::KafkaTransport::new(
                        p.site.clone(),
                        cfg.site.clone(),
                        url,
                        cfg.tls.clone(),
                        cfg.compress,
                        metrics.clone(),
                    )?)
                }
                #[cfg(not(feature = "kafka"))]
                {
                    let _ = url;
                    anyhow::bail!(
                        "peer '{}' uses Kafka transport, but this binary was built without `--features kafka`",
                        p.site
                    );
                }
            }
        };
        Ok(Arc::new(Self {
            site: p.site.clone(),
            spec_url: p.raw_url.clone(),
            transport,
            coalescer: KeyCoalescer::new(cfg.queue_capacity),
            checkpoint_peer: p.checkpoint_id(cfg.peer_cluster),
            broadcast: matches!(p.kind, PeerKind::Nats(_) | PeerKind::Kafka(_)),
            failures: (cfg.once > 0).then(Default::default),
            semaphore: Arc::new(Semaphore::new(cfg.concurrency)),
            rate_limiter: PeerRateLimiter::new(cfg.max_keys_per_sec, cfg.max_bytes_per_sec),
        }))
    }

    pub fn build_all(cfg: &ResolvedRunConfig, metrics: &Arc<Metrics>) -> anyhow::Result<Vec<Arc<Self>>> {
        cfg.peers
            .iter()
            .map(|p| Self::build_one(p, cfg, metrics))
            .collect()
    }

    fn record(&self, key: &[u8], success: bool) {
        if let Some(failures) = &self.failures {
            if success {
                failures.lock().remove(key);
            } else {
                failures.lock().insert(key.to_vec());
            }
        }
    }

    pub fn failed_keys(&self) -> usize {
        self.failures.as_ref().map_or(0, |keys| keys.lock().len())
    }
}

fn apply_backoff(st: &mut KeyState, now_ms: u64) {
    st.failures = st.failures.saturating_add(1);
    let exp = st.failures.min(10);
    let base_secs = (0.1 * (1u64 << exp) as f64).min(MAX_BACKOFF_SECS);
    let jitter: f64 = 0.5 + rand::thread_rng().gen::<f64>() * 0.5;
    let delay_ms = (base_secs * jitter * 1000.0) as u64;
    st.retry_at_ms = now_ms.saturating_add(delay_ms);
}

struct PendingKey {
    key: Vec<u8>,
    local_ctx: Vec<u8>,
    state: KeyState,
}

// Stage 0: load checkpoint state and drop keys still inside backoff (for daemon peers).
fn collect_active_keys(
    peer: &PeerWorker,
    checkpoints: &CheckpointStore,
    keys: Vec<Vec<u8>>,
    now_ms: u64,
) -> Vec<(Vec<u8>, KeyState)> {
    let mut active = Vec::with_capacity(keys.len());
    for key in keys {
        let mut st = checkpoints.get(&peer.checkpoint_peer, &key);
        if peer.broadcast {
            st.remote_ctx = None;
        }
        if peer.failures.is_none() && now_ms < st.retry_at_ms {
            continue;
        }
        active.push((key, st));
    }
    active
}

// Stage 1: pipeline `CRDT.CONTEXT` on local Valkey and skip keys that are missing, blocked,
// unchanged within refresh window, or already covered by the cached remote context.
async fn filter_keys_to_push(
    local: &ValkeyClient,
    peer: &PeerWorker,
    checkpoints: &CheckpointStore,
    metrics: &Metrics,
    active: Vec<(Vec<u8>, KeyState)>,
    now_ms: u64,
    refresh_interval_ms: u64,
) -> Vec<PendingKey> {
    let ctx_cmds: Vec<(Vec<u8>, Vec<Vec<u8>>)> = active
        .iter()
        .map(|(k, _)| (k.clone(), vec![b"CRDT.CONTEXT".to_vec(), k.clone()]))
        .collect();
    let ctx_replies = local.execute_keyed_batch(&ctx_cmds).await;

    let mut to_push: Vec<PendingKey> = Vec::with_capacity(active.len());
    for ((key, mut st), reply) in active.into_iter().zip(ctx_replies.into_iter()) {
        let local_ctx = match reply {
            Ok(v) => match v.into_bytes() {
                Some(b) => b,
                None => {
                    peer.record(&key, true);
                    metrics.inc_push(&peer.site, "missing");
                    continue;
                }
            },
            Err(e) => match e.server_code() {
                Some("CRDTKEY") => {
                    peer.record(&key, false);
                    metrics.inc_push(&peer.site, "key_binding");
                    continue;
                }
                Some("WRONGTYPE") => {
                    peer.record(&key, true);
                    continue;
                }
                _ => {
                    debug!(peer = %peer.site, error = %e, "local CRDT.CONTEXT failed");
                    peer.record(&key, false);
                    metrics.inc_push(&peer.site, "local_error");
                    continue;
                }
            },
        };

        let within_refresh = now_ms.saturating_sub(st.pushed_at_ms) < refresh_interval_ms;
        if st.blocked {
            if st.local_ctx.as_deref() == Some(local_ctx.as_slice()) && within_refresh {
                peer.record(&key, false);
                metrics.inc_push(&peer.site, "key_binding");
                continue;
            }
            st.blocked = false;
        }

        if st.local_ctx.as_deref() == Some(local_ctx.as_slice()) && within_refresh {
            peer.record(&key, true);
            metrics.inc_push(&peer.site, "unchanged");
            continue;
        }

        if let Some(ref remote_bytes) = st.remote_ctx {
            if within_refresh {
                if let (Ok(r_dec), Ok(l_dec)) =
                    (decode_context(remote_bytes), decode_context(&local_ctx))
                {
                    if context_includes(&r_dec, &l_dec) {
                        st.local_ctx = Some(local_ctx);
                        checkpoints.update(&peer.checkpoint_peer, &key, st, true);
                        peer.record(&key, true);
                        metrics.inc_push(&peer.site, "already_covered");
                        continue;
                    }
                }
            }
        }

        to_push.push(PendingKey {
            key,
            local_ctx,
            state: st,
        });
    }
    to_push
}

// Stage 2a: pipeline `CRDT.DELTA` on local Valkey and collect keys ready for remote dispatch.
async fn extract_batch_deltas(
    local: &ValkeyClient,
    peer: &PeerWorker,
    metrics: &Metrics,
    round_keys: Vec<PendingKey>,
) -> (Vec<PendingKey>, Vec<MergeBatchItem>) {
    let delta_cmds: Vec<(Vec<u8>, Vec<Vec<u8>>)> = round_keys
        .iter()
        .map(|p| {
            let cmd = match &p.state.remote_ctx {
                Some(rc) => vec![
                    b"CRDT.DELTA".to_vec(),
                    p.key.clone(),
                    b"CONTEXT".to_vec(),
                    rc.clone(),
                ],
                None => vec![b"CRDT.DELTA".to_vec(), p.key.clone()],
            };
            (p.key.clone(), cmd)
        })
        .collect();

    let delta_replies = local.execute_keyed_batch(&delta_cmds).await;

    let mut dispatch_pending = Vec::with_capacity(round_keys.len());
    let mut dispatch_items = Vec::with_capacity(round_keys.len());

    for (p, reply) in round_keys.into_iter().zip(delta_replies.into_iter()) {
        match reply {
            Ok(v) => match v.into_bytes() {
                Some(delta) => {
                    metrics.add_delta_bytes(&peer.site, "out", delta.len() as u64);
                    dispatch_items.push(MergeBatchItem {
                        key: p.key.clone(),
                        delta,
                    });
                    dispatch_pending.push(p);
                }
                None => {
                    peer.record(&p.key, true);
                    metrics.inc_push(&peer.site, "missing");
                }
            },
            Err(e) => match e.server_code() {
                Some("CRDTKEY") => {
                    peer.record(&p.key, false);
                    metrics.inc_push(&peer.site, "key_binding");
                }
                _ => {
                    debug!(peer = %peer.site, error = %e, "local CRDT.DELTA failed");
                    peer.record(&p.key, false);
                    metrics.inc_push(&peer.site, "local_error");
                }
            },
        }
    }
    (dispatch_pending, dispatch_items)
}

// Stage 2b: apply remote merge outcomes to checkpoints, metrics, and peer health; returns any
// `CRDTSTALE` keys eligible for another retry attempt.
fn apply_merge_outcomes(
    peer: &PeerWorker,
    checkpoints: &CheckpointStore,
    metrics: &Metrics,
    attempt: usize,
    dispatch_pending: Vec<PendingKey>,
    outcomes: Vec<MergeOutcome>,
    finish_ms: u64,
) -> Vec<PendingKey> {
    let mut next_round: Vec<PendingKey> = Vec::new();
    let mut any_success = false;
    let mut any_transient_error = false;

    for (mut p, outcome) in dispatch_pending.into_iter().zip(outcomes.into_iter()) {
        match outcome {
            MergeOutcome::Merged(new_ctx) => {
                any_success = true;
                p.state.remote_ctx = new_ctx;
                p.state.local_ctx = Some(p.local_ctx);
                p.state.pushed_at_ms = finish_ms;
                p.state.stale_count = 0;
                p.state.failures = 0;
                p.state.retry_at_ms = 0;
                p.state.blocked = false;
                checkpoints.update(&peer.checkpoint_peer, &p.key, p.state, true);
                peer.record(&p.key, true);
                metrics.inc_push(&peer.site, "pushed");
            }
            MergeOutcome::Stale(remote_ctx) => {
                metrics.inc_push(&peer.site, "stale");
                if attempt < 2 {
                    p.state.remote_ctx = remote_ctx;
                    next_round.push(p);
                } else {
                    p.state.stale_count = p.state.stale_count.saturating_add(1);
                    p.state.remote_ctx = None;
                    apply_backoff(&mut p.state, finish_ms);
                    checkpoints.update(&peer.checkpoint_peer, &p.key, p.state, false);
                    peer.record(&p.key, false);
                    metrics.inc_push(&peer.site, "stale_deferred");
                    error!(
                        peer = %peer.site,
                        key = %String::from_utf8_lossy(&p.key),
                        "key rejected as CRDTSTALE three times in a row; deferred"
                    );
                }
            }
            MergeOutcome::KeyBinding(msg) => {
                warn!(
                    peer = %peer.site,
                    key = %String::from_utf8_lossy(&p.key),
                    error = %msg,
                    "key is read-only on remote (CRDTKEY); skipped until binding restored"
                );
                p.state.blocked = true;
                p.state.local_ctx = Some(p.local_ctx);
                p.state.pushed_at_ms = finish_ms;
                checkpoints.update(&peer.checkpoint_peer, &p.key, p.state, true);
                peer.record(&p.key, false);
                metrics.inc_push(&peer.site, "key_binding");
            }
            MergeOutcome::TransientError(msg) => {
                any_transient_error = true;
                warn!(
                    peer = %peer.site,
                    key = %String::from_utf8_lossy(&p.key),
                    error = %msg,
                    "push failed; backing off"
                );
                apply_backoff(&mut p.state, finish_ms);
                checkpoints.update(&peer.checkpoint_peer, &p.key, p.state, false);
                peer.record(&p.key, false);
                metrics.inc_push(&peer.site, "error");
            }
        }
    }

    if any_success {
        metrics.set_peer_up(&peer.site, true);
    } else if any_transient_error {
        metrics.set_peer_up(&peer.site, false);
    }
    next_round
}

/// Process a batch of candidate keys for a single peer using two-stage local pipelining
/// (`CRDT.CONTEXT` -> filter -> `CRDT.DELTA` -> batched remote merge + up to 3 `CRDTSTALE` retries).
pub async fn process_peer_batch(
    local: &ValkeyClient,
    peer: &PeerWorker,
    checkpoints: &CheckpointStore,
    metrics: &Metrics,
    keys: Vec<Vec<u8>>,
    refresh_interval_ms: u64,
) {
    if keys.is_empty() {
        return;
    }

    let started = Instant::now();
    let now_ms = now_unix_ms();

    let active = collect_active_keys(peer, checkpoints, keys, now_ms);
    if active.is_empty() {
        return;
    }

    let mut round_keys = filter_keys_to_push(
        local,
        peer,
        checkpoints,
        metrics,
        active,
        now_ms,
        refresh_interval_ms,
    )
    .await;
    if round_keys.is_empty() {
        return;
    }

    // Stage 2: Extract deltas and push in batch, retrying only CRDTSTALE keys up to 3 attempts.
    for attempt in 0..3 {
        if round_keys.is_empty() {
            break;
        }

        let (dispatch_pending, dispatch_items) =
            extract_batch_deltas(local, peer, metrics, round_keys).await;
        if dispatch_items.is_empty() {
            break;
        }

        // Enforce per-peer QPS (keys/sec) and bandwidth (bytes/sec) token buckets before transmit.
        let batch_key_count = dispatch_items.len() as u64;
        let batch_bytes: u64 = dispatch_items
            .iter()
            .map(|i| (i.key.len() + i.delta.len()) as u64)
            .sum();

        let key_wait = peer.rate_limiter.keys.acquire(batch_key_count).await;
        if !key_wait.is_zero() {
            metrics.observe_rate_limit(&peer.site, "keys", key_wait.as_secs_f64());
        }
        let byte_wait = peer.rate_limiter.bytes.acquire(batch_bytes).await;
        if !byte_wait.is_zero() {
            metrics.observe_rate_limit(&peer.site, "bytes", byte_wait.as_secs_f64());
        }

        metrics
            .batch_size
            .get_or_create(&PeerLabels {
                peer: peer.site.clone(),
            })
            .observe(dispatch_items.len() as f64);

        let outcomes = peer.transport.send_batch(&dispatch_items).await;
        let finish_ms = now_unix_ms();
        round_keys = apply_merge_outcomes(
            peer,
            checkpoints,
            metrics,
            attempt,
            dispatch_pending,
            outcomes,
            finish_ms,
        );
    }

    metrics.checkpoint_entries.set(checkpoints.len() as i64);
    metrics
        .push_duration_seconds
        .get_or_create(&PeerLabels {
            peer: peer.site.clone(),
        })
        .observe(started.elapsed().as_secs_f64());
}

/// Spawn the dispatch loop for one peer worker. Exits cleanly once the coalescer is closed
/// and all spawned inflight batch tasks have finished.
pub fn spawn_peer_dispatcher(
    local: Arc<ValkeyClient>,
    peer: Arc<PeerWorker>,
    checkpoints: Arc<CheckpointStore>,
    metrics: Arc<Metrics>,
    batch_size: usize,
    coalesce_window: Duration,
    refresh_interval_ms: Arc<AtomicU64>,
) -> tokio::task::JoinHandle<()> {
    tokio::spawn(async move {
        let mut tasks = tokio::task::JoinSet::new();
        while let Some(batch) = peer.coalescer.next_batch(batch_size, coalesce_window).await {
            metrics
                .dirty_queue_depth
                .get_or_create(&PeerLabels {
                    peer: peer.site.clone(),
                })
                .set(peer.coalescer.len() as i64);

            let permit = match peer.semaphore.clone().acquire_owned().await {
                Ok(p) => p,
                Err(_) => break,
            };

            let count = batch.len();
            metrics
                .inflight_keys
                .get_or_create(&PeerLabels {
                    peer: peer.site.clone(),
                })
                .set(peer.coalescer.inflight() as i64);

            let local_c = local.clone();
            let peer_c = peer.clone();
            let cp_c = checkpoints.clone();
            let m_c = metrics.clone();
            let refresh_ms = refresh_interval_ms.load(Ordering::Relaxed);
            let span = info_span!("sync_batch", peer = %peer_c.site, keys = count);

            tasks.spawn(
                async move {
                    let _permit = permit;
                    process_peer_batch(&local_c, &peer_c, &cp_c, &m_c, batch, refresh_ms).await;
                    let rem = peer_c.coalescer.complete(count);
                    m_c.inflight_keys
                        .get_or_create(&PeerLabels {
                            peer: peer_c.site.clone(),
                        })
                        .set(rem as i64);
                }
                .instrument(span),
            );

            while let Some(result) = tasks.try_join_next() {
                result.expect("batch task failed");
            }
        }

        while let Some(result) = tasks.join_next().await {
            result.expect("batch task failed");
        }
        info!(peer = %peer.site, "peer worker drained cleanly");
    })
}

/// Wait until all peers have drained their queues and inflight batches (used by `--once` and shutdown).
pub async fn wait_all_peers_idle(peers: &[Arc<PeerWorker>]) {
    while !peers.iter().all(|p| p.coalescer.is_idle()) {
        tokio::time::sleep(Duration::from_millis(10)).await;
    }
}

/// Spawn periodic summary logger matching `crdt_syncer.py`'s `--report-interval`.
pub fn spawn_stats_reporter(
    site: String,
    metrics: Arc<Metrics>,
    checkpoints: Arc<CheckpointStore>,
    interval: Duration,
    mut shutdown: watch::Receiver<bool>,
) -> tokio::task::JoinHandle<()> {
    tokio::spawn(async move {
        if interval.is_zero() {
            let _ = shutdown.changed().await;
            return;
        }
        let mut tick = tokio::time::interval(interval);
        tick.set_missed_tick_behavior(tokio::time::MissedTickBehavior::Skip);
        tick.tick().await; // skip immediate tick
        loop {
            tokio::select! {
                _ = tick.tick() => {
                    info!(
                        site = %site,
                        checkpoint_entries = checkpoints.len(),
                        ready = metrics.is_ready(),
                        "syncer heartbeat"
                    );
                }
                _ = shutdown.changed() => {
                    if *shutdown.borrow() {
                        return;
                    }
                }
            }
        }
    })
}
