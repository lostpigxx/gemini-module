//! Entry point for `gemini-crdt-syncer`.

mod checkpoint;
mod coalesce;
mod config;
mod gc_floor;
mod gmcd;
mod metrics;
mod otel;
mod ratelimit;
mod readers;
mod resp;
mod syncer;
mod tls;
mod transport;
mod valkey;

use std::collections::HashMap;
use std::sync::atomic::{AtomicU64, Ordering};
use std::sync::Arc;
use std::time::{Duration, SystemTime, UNIX_EPOCH};

use anyhow::Result;
use clap::Parser;
use parking_lot::RwLock;
use tokio::sync::{mpsc, watch};
use tracing::{error, info, warn};

use crate::checkpoint::{
    compact_checkpoint_file, inspect_checkpoint_file, prune_checkpoint_file,
    spawn_checkpoint_flusher, CheckpointStore,
};
use crate::config::{
    CheckpointAction, CheckpointArgs, Cli, Command, RedisEndpoint, ResolvedRunConfig, ServeArgs,
};
use crate::gc_floor::run_gc_floor;
use crate::metrics::{start_admin_server, Metrics, PeerLabels, ResultLabels};
use crate::otel::init_telemetry;
use crate::syncer::{
    spawn_peer_dispatcher, spawn_stats_reporter, wait_all_peers_idle, PeerWorker,
};
use crate::tls::TlsFiles;
use crate::transport::http::start_http_receiver;
use crate::valkey::{spawn_keyspace_listener, ValkeyClient};

async fn wait_shutdown_signal() {
    #[cfg(unix)]
    {
        use tokio::signal::unix::{signal, SignalKind};
        let mut sigterm = signal(SignalKind::terminate()).expect("failed to register SIGTERM");
        tokio::select! {
            _ = tokio::signal::ctrl_c() => {}
            _ = sigterm.recv() => {}
        }
    }
    #[cfg(not(unix))]
    {
        let _ = tokio::signal::ctrl_c().await;
    }
}

async fn connect_local_with_retry(
    ep: &RedisEndpoint,
    cluster: bool,
    tls: &TlsFiles,
    mut shutdown: watch::Receiver<bool>,
) -> Result<Option<Arc<ValkeyClient>>> {
    loop {
        if *shutdown.borrow() {
            return Ok(None);
        }
        match ValkeyClient::connect(ep.clone(), cluster, tls).await {
            Ok(c) => return Ok(Some(Arc::new(c))),
            Err(e) => {
                warn!(host = %ep.host, port = ep.port, error = %e, "waiting for local Valkey");
                tokio::select! {
                    _ = shutdown.changed() => {
                        if *shutdown.borrow() {
                            return Ok(None);
                        }
                    }
                    _ = tokio::time::sleep(Duration::from_millis(500)) => {}
                }
            }
        }
    }
}

async fn start_mq_receivers(
    urls: &[String],
    local_site: Option<String>,
    tls: &TlsFiles,
    local: &Arc<ValkeyClient>,
    checkpoints: &Arc<CheckpointStore>,
    metrics: &Arc<Metrics>,
    shutdown: &watch::Receiver<bool>,
) -> Result<Vec<tokio::task::JoinHandle<()>>> {
    #[allow(unused_mut)]
    let mut handles = Vec::with_capacity(urls.len());
    for url in urls {
        if url.starts_with("nats://") || url.starts_with("nats+tls://") {
            #[cfg(feature = "nats")]
            {
                let h = crate::transport::nats::start_nats_receiver(
                    url,
                    local_site.clone(),
                    tls.clone(),
                    local.clone(),
                    metrics.clone(),
                    shutdown.clone(),
                )
                .await?;
                handles.push(h);
            }
            #[cfg(not(feature = "nats"))]
            {
                let _ = (local_site, tls, local, checkpoints, metrics, shutdown);
                anyhow::bail!(
                    "--mq-listen {url} requires compiling gemini-crdt-syncer with `--features nats`"
                );
            }
        } else if url.starts_with("kafka://") || url.starts_with("kafka+tls://") {
            #[cfg(feature = "kafka")]
            {
                let h = crate::transport::kafka::start_kafka_receiver(
                    url,
                    local_site.clone(),
                    tls.clone(),
                    local.clone(),
                    checkpoints.clone(),
                    metrics.clone(),
                    shutdown.clone(),
                )
                .await?;
                handles.push(h);
            }
            #[cfg(not(feature = "kafka"))]
            {
                let _ = (local_site, tls, local, checkpoints, metrics, shutdown);
                anyhow::bail!(
                    "--mq-listen {url} requires compiling gemini-crdt-syncer with `--features kafka`"
                );
            }
        } else {
            anyhow::bail!("unsupported --mq-listen URL scheme: {url} (expected nats:// or kafka://)");
        }
    }
    Ok(handles)
}

#[allow(clippy::too_many_arguments)]
fn apply_hot_reload(
    cfg: &ResolvedRunConfig,
    local: &Arc<ValkeyClient>,
    peers_lock: &Arc<RwLock<Vec<Arc<PeerWorker>>>>,
    worker_handles: &mut HashMap<String, tokio::task::JoinHandle<()>>,
    checkpoints: &Arc<CheckpointStore>,
    metrics: &Arc<Metrics>,
    ttl_secs: &Arc<AtomicU64>,
    refresh_interval_ms: &Arc<AtomicU64>,
    coalesce_window: Duration,
) -> bool {
    let snap = match cfg.reload_from_config_file() {
        Ok(s) => s,
        Err(e) => {
            error!(error = %e, "SIGHUP config reload failed; keeping existing topology");
            metrics.inc_config_reload(false);
            return false;
        }
    };

    // Build any newly added or URL-changed peer workers before mutating the live registry.
    let existing: HashMap<String, Arc<PeerWorker>> = {
        let g = peers_lock.read();
        g.iter().map(|w| (w.site.clone(), w.clone())).collect()
    };

    let mut next_cfg = cfg.clone();
    next_cfg.max_bytes_per_sec = snap.max_bytes_per_sec;
    next_cfg.max_keys_per_sec = snap.max_keys_per_sec;

    let mut next_peers = match &snap.peers {
        Some(peers) => Vec::with_capacity(peers.len()),
        None => peers_lock.read().clone(),
    };
    let mut newly_spawned: Vec<Arc<PeerWorker>> = Vec::new();

    for p in snap.peers.as_deref().unwrap_or_default() {
        match existing.get(&p.site) {
            Some(old) if old.spec_url == p.raw_url => {
                next_peers.push(old.clone());
            }
            _ => match PeerWorker::build_one(p, &next_cfg, metrics) {
                Ok(w) => {
                    newly_spawned.push(w.clone());
                    next_peers.push(w);
                }
                Err(e) => {
                    error!(peer = %p.site, error = %e, "failed to construct reloaded peer; aborting reload");
                    metrics.inc_config_reload(false);
                    return false;
                }
            },
        }
    }

    let desired_sites: std::collections::HashSet<_> =
        next_peers.iter().map(|peer| peer.site.clone()).collect();

    // All fallible work must precede changes to shared workers or metrics.
    {
        let mut peers = peers_lock.write();
        for peer in &next_peers {
            peer.rate_limiter.update(snap.max_keys_per_sec, snap.max_bytes_per_sec);
        }
        for peer in &newly_spawned {
            metrics.set_peer_up(&peer.site, true);
        }
        *peers = next_peers;
    }

    // Retire removed or replaced peer workers cleanly in the background.
    let mut removed_count = 0usize;
    let mut replaced_count = 0usize;
    for (site, old_worker) in &existing {
        let was_replaced = newly_spawned.iter().any(|w| w.site == *site);
        let was_removed = !desired_sites.contains(site);
        if was_removed || was_replaced {
            old_worker.coalescer.close();
            if was_removed {
                removed_count += 1;
                metrics.set_peer_up(site, false);
            } else {
                replaced_count += 1;
            }
            if let Some(old_h) = worker_handles.remove(site) {
                tokio::spawn(async move {
                    let mut old_h = old_h;
                    if tokio::time::timeout(Duration::from_secs(10), &mut old_h).await.is_err() {
                        old_h.abort();
                    }
                });
            }
        }
    }

    // Spawn dispatchers for newly added / replaced peers.
    let added_count = newly_spawned.len().saturating_sub(replaced_count);
    for w in newly_spawned {
        let h = spawn_peer_dispatcher(
            local.clone(),
            w.clone(),
            checkpoints.clone(),
            metrics.clone(),
            cfg.batch_size,
            coalesce_window,
            refresh_interval_ms.clone(),
        );
        worker_handles.insert(w.site.clone(), h);
    }

    ttl_secs.store(snap.checkpoint_ttl_secs, Ordering::Relaxed);
    refresh_interval_ms.store(
        (snap.refresh_interval.max(0.0) * 1000.0) as u64,
        Ordering::Relaxed,
    );
    metrics.inc_config_reload(true);
    info!(
        added = added_count,
        replaced = replaced_count,
        removed = removed_count,
        max_bytes_per_sec = snap.max_bytes_per_sec,
        max_keys_per_sec = snap.max_keys_per_sec,
        checkpoint_ttl_secs = snap.checkpoint_ttl_secs,
        "SIGHUP config reload applied"
    );
    true
}

// A scan can block on a full queue. Give each peer its own cursor and at
// most one pending page so a stalled destination cannot hold up any other
// peer, including on subsequent pages or daemon passes. Dropping this future
// aborts the owned scanners on reload, shutdown, or the finite-run deadline.
async fn scan_peers(
    local: &Arc<ValkeyClient>,
    peers: &[Arc<PeerWorker>],
    metrics: &Arc<Metrics>,
    count: usize,
    interval: Duration,
    finite: bool,
) -> Result<()> {
    let mut scans = tokio::task::JoinSet::new();
    for peer in peers {
        let local = local.clone();
        let peer = peer.clone();
        let metrics = metrics.clone();
        scans.spawn(async move {
            let labels = PeerLabels { peer: peer.site.clone() };
            let (peer, metrics, labels) = (&peer, &metrics, &labels);
            loop {
                let result = local.scan_crdt_batches(count, |batch| async move {
                    metrics.inc_event("scan", batch.len() as u64);
                    peer.coalescer.push_page(&batch).await;
                    metrics.dirty_queue_depth.get_or_create(labels)
                        .set(peer.coalescer.len() as i64);
                }).await;
                match result {
                    Ok(_) => {
                        let ts = SystemTime::now().duration_since(UNIX_EPOCH).unwrap_or_default();
                        metrics.last_scan_timestamp_seconds.set(ts.as_secs() as i64);
                        if finite {
                            return Ok::<(), anyhow::Error>(());
                        }
                        tokio::time::sleep(interval).await;
                    }
                    Err(e) if finite => anyhow::bail!("peer {}: {e}", peer.site),
                    Err(e) => {
                        warn!(peer = %peer.site, error = %e, "SCAN failed; retrying");
                        local.clear_pools().await;
                        tokio::time::sleep(Duration::from_millis(500)).await;
                    }
                }
            }
        });
    }
    while let Some(result) = scans.join_next().await {
        result??;
    }
    if finite {
        wait_all_peers_idle(peers).await;
    } else {
        // A receiver-only daemon can acquire peers on a later SIGHUP.
        std::future::pending::<()>().await;
    }
    Ok(())
}

fn spawn_reload_listener(shutdown_rx: watch::Receiver<bool>) -> mpsc::Receiver<()> {
    let (reload_tx, reload_rx) = mpsc::channel::<()>(4);
    #[cfg(unix)]
    {
        use tokio::signal::unix::{signal, SignalKind};
        let mut sighup = signal(SignalKind::hangup()).expect("failed to register SIGHUP");
        let mut sd = shutdown_rx;
        tokio::spawn(async move {
            loop {
                tokio::select! {
                    _ = sd.changed() => if *sd.borrow() { return; },
                    res = sighup.recv() => {
                        if res.is_none() { return; }
                        let _ = reload_tx.try_send(());
                    }
                }
            }
        });
    }
    #[cfg(not(unix))]
    let _ = (reload_tx, shutdown_rx);
    reload_rx
}

async fn connect_local_client(
    cfg: &ResolvedRunConfig,
    deadline: Duration,
    shutdown_rx: watch::Receiver<bool>,
) -> Result<Option<Arc<ValkeyClient>>> {
    if cfg.once > 0 {
        let client = tokio::time::timeout(
            deadline,
            ValkeyClient::connect(cfg.local.clone(), cfg.cluster, &cfg.tls),
        )
        .await
        .map_err(|_| anyhow::anyhow!("--once local connection timed out"))?
        .map(Arc::new)?;
        Ok(Some(client))
    } else {
        connect_local_with_retry(&cfg.local, cfg.cluster, &cfg.tls, shutdown_rx).await
    }
}

#[allow(clippy::too_many_arguments)]
async fn run_scan_loop(
    cfg: &ResolvedRunConfig,
    local: &Arc<ValkeyClient>,
    peers_lock: &Arc<RwLock<Vec<Arc<PeerWorker>>>>,
    worker_handles: &mut HashMap<String, tokio::task::JoinHandle<()>>,
    checkpoints: &Arc<CheckpointStore>,
    metrics: &Arc<Metrics>,
    ttl_secs: &Arc<AtomicU64>,
    refresh_interval_ms: &Arc<AtomicU64>,
    coalesce_window: Duration,
    deadline: Duration,
    mut sd_loop: watch::Receiver<bool>,
    reload_rx: &mut mpsc::Receiver<()>,
) -> (u64, Vec<String>) {
    let scan_interval = Duration::from_secs_f64(cfg.scan_interval.max(0.01));
    let mut passes = 0u64;
    let mut failures = Vec::new();

    loop {
        if *sd_loop.borrow() {
            break;
        }
        let snapshot = peers_lock.read().clone();
        let scan = scan_peers(
            local,
            &snapshot,
            metrics,
            cfg.scan_count,
            scan_interval,
            cfg.once > 0,
        );

        // A reload or shutdown must also interrupt a scan blocked on capacity.
        tokio::select! {
            _ = sd_loop.changed() => break,
            Some(()) = reload_rx.recv(), if cfg.once == 0 => {
                apply_hot_reload(
                    cfg, local, peers_lock, worker_handles, checkpoints,
                    metrics, ttl_secs, refresh_interval_ms, coalesce_window,
                );
            }
            _ = tokio::time::sleep(deadline), if cfg.once > 0 => {
                failures.push(format!("--once pass {} timed out after {deadline:?}", passes + 1));
                break;
            }
            result = scan => match result {
                Ok(()) => {
                    passes += 1;
                    if passes >= cfg.once {
                        break;
                    }
                }
                Err(e) => {
                    failures.push(format!("SCAN failed: {e}"));
                    break;
                }
            }
        }
    }
    (passes, failures)
}

async fn drain_workers_and_check(
    cfg: &ResolvedRunConfig,
    peers_lock: &Arc<RwLock<Vec<Arc<PeerWorker>>>>,
    worker_handles: HashMap<String, tokio::task::JoinHandle<()>>,
    passes: u64,
    failures: &mut Vec<String>,
) {
    let final_peers = peers_lock.read().clone();
    for p in &final_peers {
        p.coalescer.close();
    }
    let interrupted = cfg.once > 0 && passes < cfg.once;
    if interrupted && failures.is_empty() {
        failures.push("--once interrupted before completing all passes".into());
    }
    let drain_until = tokio::time::Instant::now() + Duration::from_secs(10);
    for (site, mut handle) in worker_handles {
        if interrupted {
            handle.abort();
            let _ = handle.await;
            continue;
        }
        match tokio::time::timeout_at(drain_until, &mut handle).await {
            Ok(Ok(())) => {}
            Ok(Err(e)) => failures.push(format!("peer {site} worker failed: {e}")),
            Err(_) => {
                handle.abort();
                let _ = handle.await;
                if cfg.once > 0 {
                    failures.push(format!("peer {site} drain timed out"));
                } else {
                    warn!(peer = %site, "peer worker drain timed out on daemon shutdown; aborting");
                }
            }
        }
    }
    if cfg.once > 0 {
        for p in final_peers {
            let failed = p.failed_keys();
            let pending = p.coalescer.len() + p.coalescer.inflight();
            if failed > 0 || pending > 0 {
                failures.push(format!(
                    "peer {}: {failed} failed keys, {pending} unfinished",
                    p.site
                ));
            }
        }
    } else {
        for p in final_peers {
            let pending = p.coalescer.len() + p.coalescer.inflight();
            if pending > 0 {
                warn!(peer = %p.site, pending, "daemon stopping with unsent keys (will resume on next start)");
            }
        }
    }
}

struct InboundServerHandles {
    admin: Option<tokio::task::JoinHandle<()>>,
    receiver: Option<tokio::task::JoinHandle<()>>,
    mq_receivers: Vec<tokio::task::JoinHandle<()>>,
}

struct ObserverHandles {
    event: Option<tokio::task::JoinHandle<()>>,
    reporter: tokio::task::JoinHandle<()>,
}

async fn start_inbound_servers(
    cfg: &ResolvedRunConfig,
    local: &Arc<ValkeyClient>,
    checkpoints: &Arc<CheckpointStore>,
    metrics: &Arc<Metrics>,
    shutdown_rx: &watch::Receiver<bool>,
) -> Result<InboundServerHandles> {
    let admin = if let Some(ref addr) = cfg.metrics_listen {
        let (_bound, h) =
            start_admin_server(addr, metrics.clone(), Some(local.clone()), shutdown_rx.clone())
                .await?;
        Some(h)
    } else {
        None
    };

    let receiver = if let Some(ref addr) = cfg.listen {
        let (_bound, h) = start_http_receiver(
            addr,
            cfg.listen_tls,
            &cfg.tls,
            local.clone(),
            metrics.clone(),
            shutdown_rx.clone(),
        )
        .await?;
        Some(h)
    } else {
        None
    };

    let mq_receivers = start_mq_receivers(
        &cfg.mq_listen,
        Some(cfg.site.clone()),
        &cfg.tls,
        local,
        checkpoints,
        metrics,
        shutdown_rx,
    )
    .await?;

    Ok(InboundServerHandles {
        admin,
        receiver,
        mq_receivers,
    })
}

fn spawn_background_observers(
    cfg: &ResolvedRunConfig,
    local: &Arc<ValkeyClient>,
    checkpoints: &Arc<CheckpointStore>,
    metrics: &Arc<Metrics>,
    peers_lock: &Arc<RwLock<Vec<Arc<PeerWorker>>>>,
    shutdown_rx: &watch::Receiver<bool>,
) -> ObserverHandles {
    let event = if cfg.events {
        let peers_ev = peers_lock.clone();
        let metrics_ev = metrics.clone();
        Some(spawn_keyspace_listener(
            local.clone(),
            shutdown_rx.clone(),
            Arc::new(move |key: Vec<u8>| {
                metrics_ev.inc_event("keyspace", 1);
                let snapshot = peers_ev.read().clone();
                for p in &snapshot {
                    p.coalescer.push(key.clone());
                    metrics_ev
                        .dirty_queue_depth
                        .get_or_create(&PeerLabels {
                            peer: p.site.clone(),
                        })
                        .set(p.coalescer.len() as i64);
                }
            }),
        ))
    } else {
        None
    };

    let reporter = spawn_stats_reporter(
        cfg.site.clone(),
        metrics.clone(),
        checkpoints.clone(),
        Duration::from_secs_f64(cfg.report_interval.max(0.0)),
        shutdown_rx.clone(),
    );

    ObserverHandles { event, reporter }
}

async fn stop_runtime_services(inbound: InboundServerHandles, observers: ObserverHandles) {
    if let Some(h) = observers.event {
        let _ = tokio::time::timeout(Duration::from_secs(2), h).await;
    }
    if let Some(h) = inbound.receiver {
        let _ = tokio::time::timeout(Duration::from_secs(2), h).await;
    }
    for h in inbound.mq_receivers {
        let _ = tokio::time::timeout(Duration::from_secs(3), h).await;
    }
    if let Some(h) = inbound.admin {
        let _ = tokio::time::timeout(Duration::from_secs(2), h).await;
    }
    let _ = observers.reporter.await;
}

async fn cmd_run(cfg: ResolvedRunConfig) -> Result<()> {
    let metrics = Metrics::new();
    let (shutdown_tx, shutdown_rx) = watch::channel(false);
    let (flusher_shutdown_tx, flusher_shutdown_rx) = watch::channel(false);

    let sig_tx = shutdown_tx.clone();
    tokio::spawn(async move {
        wait_shutdown_signal().await;
        info!("shutdown signal received; draining inflight batches and flushing checkpoints");
        let _ = sig_tx.send(true);
    });

    let mut reload_rx = spawn_reload_listener(shutdown_rx.clone());

    let checkpoints = Arc::new(match &cfg.checkpoint_path {
        Some(path) => CheckpointStore::open(path, cfg.checkpoint_max_entries)?,
        None => CheckpointStore::in_memory(cfg.checkpoint_max_entries),
    });
    metrics.checkpoint_entries.set(checkpoints.len() as i64);

    let ttl_secs = Arc::new(AtomicU64::new(cfg.checkpoint_ttl_secs));
    let m_flush = metrics.clone();
    let m_prune = metrics.clone();
    let cp_for_prune = checkpoints.clone();
    let flusher_handle = spawn_checkpoint_flusher(
        checkpoints.clone(),
        Duration::from_millis(cfg.checkpoint_flush_ms),
        ttl_secs.clone(),
        flusher_shutdown_rx,
        Arc::new(move |ok| {
            m_flush
                .checkpoint_flushes_total
                .get_or_create(&ResultLabels {
                    result: if ok { "ok" } else { "error" }.to_string(),
                })
                .inc();
        }),
        Arc::new(move |pruned| {
            m_prune.checkpoint_pruned_total.inc_by(pruned);
            m_prune.checkpoint_entries.set(cp_for_prune.len() as i64);
        }),
    );

    let deadline = Duration::from_secs(cfg.once_timeout_secs);
    let Some(local) = connect_local_client(&cfg, deadline, shutdown_rx.clone()).await? else {
        let _ = flusher_shutdown_tx.send(true);
        flusher_handle.await??;
        return Ok(());
    };

    let inbound = start_inbound_servers(&cfg, &local, &checkpoints, &metrics, &shutdown_rx).await?;

    let initial_peers = PeerWorker::build_all(&cfg, &metrics)?;
    let peer_names: Vec<&str> = initial_peers.iter().map(|p| p.site.as_str()).collect();
    info!(
        site = %cfg.site,
        peers = %peer_names.join(", "),
        cluster = cfg.cluster,
        events = cfg.events,
        batch_size = cfg.batch_size,
        concurrency = cfg.concurrency,
        max_bytes_per_sec = cfg.max_bytes_per_sec,
        max_keys_per_sec = cfg.max_keys_per_sec,
        checkpoint = ?cfg.checkpoint_path,
        checkpoint_ttl_secs = cfg.checkpoint_ttl_secs,
        "gemini-crdt-syncer started"
    );

    let coalesce_window = Duration::from_millis(if cfg.once > 0 { 0 } else { cfg.coalesce_ms });
    let refresh_interval_ms = Arc::new(AtomicU64::new(
        (cfg.refresh_interval.max(0.0) * 1000.0) as u64,
    ));

    let mut worker_handles: HashMap<String, tokio::task::JoinHandle<()>> =
        HashMap::with_capacity(initial_peers.len());
    for p in &initial_peers {
        metrics.set_peer_up(&p.site, true);
        let h = spawn_peer_dispatcher(
            local.clone(),
            p.clone(),
            checkpoints.clone(),
            metrics.clone(),
            cfg.batch_size,
            coalesce_window,
            refresh_interval_ms.clone(),
        );
        worker_handles.insert(p.site.clone(), h);
    }

    let peers_lock: Arc<RwLock<Vec<Arc<PeerWorker>>>> = Arc::new(RwLock::new(initial_peers));
    let observers =
        spawn_background_observers(&cfg, &local, &checkpoints, &metrics, &peers_lock, &shutdown_rx);

    metrics.set_ready(true);

    let (passes, mut failures) = run_scan_loop(
        &cfg,
        &local,
        &peers_lock,
        &mut worker_handles,
        &checkpoints,
        &metrics,
        &ttl_secs,
        &refresh_interval_ms,
        coalesce_window,
        deadline,
        shutdown_rx.clone(),
        &mut reload_rx,
    )
    .await;

    // Graceful shutdown sequence: close coalescers -> drain workers -> stop servers -> flush redb.
    metrics.set_ready(false);
    drain_workers_and_check(&cfg, &peers_lock, worker_handles, passes, &mut failures).await;

    let _ = shutdown_tx.send(true);
    stop_runtime_services(inbound, observers).await;
    // Flush checkpoints ONLY after all peer workers have drained inflight batches.
    let _ = flusher_shutdown_tx.send(true);
    flusher_handle.await??;

    anyhow::ensure!(failures.is_empty(), "{}", failures.join(", "));
    info!(site = %cfg.site, checkpoint_entries = checkpoints.len(), "gemini-crdt-syncer stopped");
    Ok(())
}

async fn cmd_serve(args: &ServeArgs, password_env: &str, tls: &TlsFiles) -> Result<()> {
    if args.listen.is_none() && args.mq_listen.is_empty() {
        anyhow::bail!("serve requires --listen and/or --mq-listen");
    }

    let metrics = Metrics::new();
    let (shutdown_tx, shutdown_rx) = watch::channel(false);
    let (flusher_shutdown_tx, flusher_shutdown_rx) = watch::channel(false);

    let checkpoints = Arc::new(match &args.checkpoint_path {
        Some(path) => CheckpointStore::open(path, 1_000_000)?,
        None => CheckpointStore::in_memory(1_000_000),
    });
    let m_flush = metrics.clone();
    let flusher_handle = spawn_checkpoint_flusher(
        checkpoints.clone(),
        Duration::from_millis(500),
        Arc::new(AtomicU64::new(0)),
        flusher_shutdown_rx,
        Arc::new(move |ok| {
            m_flush
                .checkpoint_flushes_total
                .get_or_create(&ResultLabels {
                    result: if ok { "ok" } else { "error" }.to_string(),
                })
                .inc();
        }),
        Arc::new(|_| {}),
    );

    let ep = RedisEndpoint::parse(&args.redis, password_env)?;
    let local = Arc::new(ValkeyClient::connect(ep, args.cluster, tls).await?);

    let admin_handle = if let Some(ref addr) = args.metrics_listen {
        let (_bound, h) =
            start_admin_server(addr, metrics.clone(), Some(local.clone()), shutdown_rx.clone())
                .await?;
        Some(h)
    } else {
        None
    };

    let rx_handle = if let Some(ref addr) = args.listen {
        let (_bound, h) = start_http_receiver(
            addr,
            args.listen_tls,
            tls,
            local.clone(),
            metrics.clone(),
            shutdown_rx.clone(),
        )
        .await?;
        Some(h)
    } else {
        None
    };

    let mq_handles = start_mq_receivers(
        &args.mq_listen,
        args.site.clone(),
        tls,
        &local,
        &checkpoints,
        &metrics,
        &shutdown_rx,
    )
    .await?;

    metrics.set_ready(true);
    wait_shutdown_signal().await;
    info!("shutdown signal received; stopping receiver(s)");
    metrics.set_ready(false);
    let _ = shutdown_tx.send(true);
    if let Some(h) = rx_handle {
        let _ = tokio::time::timeout(Duration::from_secs(5), h).await;
    }
    for h in mq_handles {
        let _ = tokio::time::timeout(Duration::from_secs(5), h).await;
    }
    if let Some(h) = admin_handle {
        let _ = tokio::time::timeout(Duration::from_secs(2), h).await;
    }
    let _ = flusher_shutdown_tx.send(true);
    flusher_handle.await??;
    Ok(())
}

fn cmd_checkpoint(args: &CheckpointArgs) -> Result<()> {
    match &args.action {
        CheckpointAction::Inspect { path, peer, limit } => {
            let r = inspect_checkpoint_file(path, peer.as_deref(), *limit)?;
            println!("checkpoint file: {}", path.display());
            println!("file_bytes:      {}", r.file_bytes);
            println!("total_entries:   {}", r.total_entries);
            println!("blocked_entries: {}", r.blocked_entries);
            if let Some(o) = r.oldest_pushed_ms {
                println!("oldest_pushed_ms: {o}");
            }
            if let Some(n) = r.newest_pushed_ms {
                println!("newest_pushed_ms: {n}");
            }
            if !r.per_peer.is_empty() {
                println!("per_peer:");
                for (p, cnt) in &r.per_peer {
                    println!("  {p}: {cnt}");
                }
            }
            if !r.mq_offsets.is_empty() {
                println!("mq_offsets:");
                for (k, off) in &r.mq_offsets {
                    println!("  {k} = {off}");
                }
            }
            if !r.sample_keys.is_empty() {
                println!("sample_keys (up to {}):", r.sample_keys.len());
                for (p, k, ts, blocked) in &r.sample_keys {
                    println!("  [{p}] {k} pushed_at_ms={ts} blocked={blocked}");
                }
            }
            Ok(())
        }
        CheckpointAction::Prune {
            path,
            older_than_secs,
            peer,
            dry_run,
        } => {
            if older_than_secs.is_none() && peer.is_none() {
                anyhow::bail!("checkpoint prune requires --older-than-secs and/or --peer");
            }
            let (matched, total) =
                prune_checkpoint_file(path, *older_than_secs, peer.as_deref(), *dry_run)?;
            if *dry_run {
                println!("dry-run: would prune {matched} of {total} entry(ies)");
            } else {
                println!("pruned {matched} of {total} entry(ies)");
            }
            Ok(())
        }
        CheckpointAction::Compact { path } => {
            let (before, after) = compact_checkpoint_file(path)?;
            println!("compacted {}: {} -> {} bytes", path.display(), before, after);
            Ok(())
        }
    }
}

#[tokio::main]
async fn main() -> Result<()> {
    // Install aws-lc-rs crypto provider for rustls 0.23.
    let _ = rustls::crypto::aws_lc_rs::default_provider().install_default();

    let cli = Cli::parse();

    let (service_name, otlp_ep) = match &cli.command {
        Command::Run(args) => {
            let cfg = ResolvedRunConfig::from_cli(&cli, args)?;
            let guard = init_telemetry(
                &cli.log_level,
                cli.log_json,
                &format!("gemini-crdt-syncer-{}", cfg.site),
                cfg.otlp_endpoint.as_deref(),
            )?;
            let res = cmd_run(cfg).await;
            guard.shutdown();
            return res;
        }
        Command::Serve(args) => (
            format!(
                "gemini-crdt-syncer-{}",
                args.site.as_deref().unwrap_or("serve")
            ),
            cli.otlp_endpoint.clone(),
        ),
        _ => ("gemini-crdt-syncer".to_string(), cli.otlp_endpoint.clone()),
    };

    let guard = init_telemetry(
        &cli.log_level,
        cli.log_json,
        &service_name,
        otlp_ep.as_deref(),
    )?;

    let tls = TlsFiles {
        ca_path: cli.tls_ca.clone(),
        cert_path: cli.tls_cert.clone(),
        key_path: cli.tls_key.clone(),
    };

    let password_env = cli.password_env.as_deref().unwrap_or("CRDT_SYNCER_PASSWORD");
    let res = match &cli.command {
        Command::Run(_) => unreachable!(),
        Command::Serve(args) => cmd_serve(args, password_env, &tls).await,
        Command::GcFloor(args) => run_gc_floor(args, password_env, &tls).await,
        Command::Checkpoint(args) => cmd_checkpoint(args),
    };
    guard.shutdown();
    res
}
