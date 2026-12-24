//! Entry point for `gemini-crdt-syncer`.

mod checkpoint;
mod coalesce;
mod config;
mod gc_floor;
mod gmcd;
mod metrics;
mod otel;
mod ratelimit;
mod resp;
mod syncer;
mod tls;
mod transport;
mod valkey;

use std::collections::HashMap;
use std::sync::atomic::{AtomicU64, Ordering};
use std::sync::Arc;
use std::time::{Duration, Instant, SystemTime, UNIX_EPOCH};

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

    let mut next_peers: Vec<Arc<PeerWorker>> = Vec::with_capacity(snap.peers.len());
    let mut newly_spawned: Vec<Arc<PeerWorker>> = Vec::new();
    let mut desired_sites = std::collections::HashSet::with_capacity(snap.peers.len());

    for p in &snap.peers {
        desired_sites.insert(p.site.clone());
        match existing.get(&p.site) {
            Some(old) if old.spec_url == p.raw_url => {
                // Keep existing worker and update its rate limits live.
                old.rate_limiter
                    .update(snap.max_keys_per_sec, snap.max_bytes_per_sec);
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

    // Swap live peer list atomically.
    *peers_lock.write() = next_peers;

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
                    let _ = tokio::time::timeout(Duration::from_secs(10), old_h).await;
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

    // Optional SIGHUP hot-reload channel (Unix).
    let (reload_tx, mut reload_rx) = mpsc::channel::<()>(4);
    #[cfg(unix)]
    {
        use tokio::signal::unix::{signal, SignalKind};
        let mut sighup = signal(SignalKind::hangup()).expect("failed to register SIGHUP");
        let mut sd = shutdown_rx.clone();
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
    let _ = reload_tx;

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

    let Some(local) =
        connect_local_with_retry(&cfg.local, cfg.cluster, &cfg.tls, shutdown_rx.clone()).await?
    else {
        let _ = flusher_shutdown_tx.send(true);
        let _ = flusher_handle.await;
        return Ok(());
    };

    let admin_handle = if let Some(ref addr) = cfg.metrics_listen {
        let (_bound, h) =
            start_admin_server(addr, metrics.clone(), Some(local.clone()), shutdown_rx.clone())
                .await?;
        Some(h)
    } else {
        None
    };

    let receiver_handle = if let Some(ref addr) = cfg.listen {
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

    let mq_receiver_handles = start_mq_receivers(
        &cfg.mq_listen,
        Some(cfg.site.clone()),
        &cfg.tls,
        &local,
        &checkpoints,
        &metrics,
        &shutdown_rx,
    )
    .await?;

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

    let event_handle = if cfg.events {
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

    let reporter_handle = spawn_stats_reporter(
        cfg.site.clone(),
        metrics.clone(),
        checkpoints.clone(),
        Duration::from_secs_f64(cfg.report_interval.max(0.0)),
        shutdown_rx.clone(),
    );

    metrics.set_ready(true);

    // Main periodic SCAN + SIGHUP hot-reload loop.
    let scan_interval = Duration::from_secs_f64(cfg.scan_interval.max(0.01));
    let mut passes = 0u64;
    let mut next_scan = Instant::now();
    let mut sd_loop = shutdown_rx.clone();

    loop {
        if *sd_loop.borrow() {
            break;
        }
        // Check for pending SIGHUP reload non-blockingly before scanning.
        while reload_rx.try_recv().is_ok() {
            if apply_hot_reload(
                &cfg,
                &local,
                &peers_lock,
                &mut worker_handles,
                &checkpoints,
                &metrics,
                &ttl_secs,
                &refresh_interval_ms,
                coalesce_window,
            ) {
                // Immediately trigger a SCAN so newly added peers catch up right away.
                next_scan = Instant::now();
            }
        }

        let now = Instant::now();
        if now >= next_scan {
            let scan_res = local
                .scan_crdt_batches(cfg.scan_count, |batch| {
                    metrics.inc_event("scan", batch.len() as u64);
                    let snapshot = peers_lock.read().clone();
                    for p in &snapshot {
                        p.coalescer.push_batch(batch.clone());
                        metrics
                            .dirty_queue_depth
                            .get_or_create(&PeerLabels {
                                peer: p.site.clone(),
                            })
                            .set(p.coalescer.len() as i64);
                    }
                })
                .await;

            match scan_res {
                Ok(_count) => {
                    passes += 1;
                    let ts = SystemTime::now()
                        .duration_since(UNIX_EPOCH)
                        .map(|d| d.as_secs() as i64)
                        .unwrap_or(0);
                    metrics.last_scan_timestamp_seconds.set(ts);

                    if cfg.once > 0 {
                        let snapshot = peers_lock.read().clone();
                        wait_all_peers_idle(&snapshot, Duration::from_secs(60)).await;
                        if passes >= cfg.once {
                            break;
                        }
                        next_scan = Instant::now();
                    } else {
                        next_scan = Instant::now() + scan_interval;
                    }
                }
                Err(e) => {
                    warn!(error = %e, "local Valkey SCAN error; clearing pools and retrying");
                    local.clear_pools().await;
                    next_scan = Instant::now();
                    tokio::select! {
                        _ = sd_loop.changed() => {
                            if *sd_loop.borrow() {
                                break;
                            }
                        }
                        _ = tokio::time::sleep(Duration::from_millis(500)) => {}
                    }
                }
            }
        } else {
            let sleep_for = (next_scan - now).min(Duration::from_millis(200));
            tokio::select! {
                _ = sd_loop.changed() => {
                    if *sd_loop.borrow() {
                        break;
                    }
                }
                Some(()) = reload_rx.recv() => {
                    if apply_hot_reload(
                        &cfg,
                        &local,
                        &peers_lock,
                        &mut worker_handles,
                        &checkpoints,
                        &metrics,
                        &ttl_secs,
                        &refresh_interval_ms,
                        coalesce_window,
                    ) {
                        next_scan = Instant::now();
                    }
                }
                _ = tokio::time::sleep(sleep_for) => {}
            }
        }
    }

    // Graceful shutdown sequence: close coalescers -> drain workers -> stop servers -> flush redb.
    metrics.set_ready(false);
    let final_peers = peers_lock.read().clone();
    for p in &final_peers {
        p.coalescer.close();
    }
    let handles: Vec<_> = worker_handles.into_values().collect();
    let _ = tokio::time::timeout(Duration::from_secs(10), async {
        for h in handles {
            let _ = h.await;
        }
    })
    .await;

    let _ = shutdown_tx.send(true);
    if let Some(h) = event_handle {
        let _ = tokio::time::timeout(Duration::from_secs(2), h).await;
    }
    if let Some(h) = receiver_handle {
        let _ = tokio::time::timeout(Duration::from_secs(2), h).await;
    }
    for h in mq_receiver_handles {
        let _ = tokio::time::timeout(Duration::from_secs(3), h).await;
    }
    if let Some(h) = admin_handle {
        let _ = tokio::time::timeout(Duration::from_secs(2), h).await;
    }
    let _ = reporter_handle.await;
    // Flush checkpoints ONLY after all peer workers have drained inflight batches.
    let _ = flusher_shutdown_tx.send(true);
    let _ = flusher_handle.await;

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
    let _ = flusher_handle.await;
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

    let res = match &cli.command {
        Command::Run(_) => unreachable!(),
        Command::Serve(args) => cmd_serve(args, &cli.password_env, &tls).await,
        Command::GcFloor(args) => run_gc_floor(args, &cli.password_env, &tls).await,
        Command::Checkpoint(args) => cmd_checkpoint(args),
    };
    guard.shutdown();
    res
}
