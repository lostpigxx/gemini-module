//! `gc-floor` subcommand: compute GMCD v2 CONTEXT intersection across all remaining sites
//! and issue `CRDT.GC key FLOOR <floor>` to reclaim tombstones waiting for a decommissioned site.

use std::collections::BTreeSet;
use std::sync::atomic::{AtomicU64, Ordering};
use std::sync::Arc;

use anyhow::Result;
use tokio::sync::Semaphore;
use tracing::warn;

use crate::config::{GcFloorArgs, RedisEndpoint};
use crate::gmcd::{decode_context, encode_context, intersect_contexts, DecodedContext};
use crate::tls::TlsFiles;
use crate::valkey::ValkeyClient;

pub async fn run_gc_floor(
    args: &GcFloorArgs,
    password_env: &str,
    tls: &TlsFiles,
) -> Result<()> {
    let mut clients = Vec::with_capacity(args.redis.len());
    for url in &args.redis {
        let ep = RedisEndpoint::parse(url, password_env)?;
        let c = ValkeyClient::connect(ep, args.cluster, tls).await?;
        clients.push(Arc::new(c));
    }

    let keys: Vec<Vec<u8>> = if args.all {
        let mut unique = BTreeSet::new();
        clients[0]
            .scan_crdt_batches(500, async |batch| {
                for k in batch {
                    unique.insert(k);
                }
            })
            .await?;
        unique.into_iter().collect()
    } else {
        args.key.iter().map(|k| k.as_bytes().to_vec()).collect()
    };

    let clients = Arc::new(clients);
    let total_collected = Arc::new(AtomicU64::new(0));
    let sem = Arc::new(Semaphore::new(args.concurrency.max(1)));
    let mut handles = Vec::with_capacity(keys.len());

    for key in keys.iter().cloned() {
        let permit = sem.clone().acquire_owned().await?;
        let cs = clients.clone();
        let total = total_collected.clone();
        handles.push(tokio::spawn(async move {
            let _permit = permit;
            let mut decoded = Vec::with_capacity(cs.len());
            for c in cs.iter() {
                let cmd = vec![b"CRDT.CONTEXT".to_vec(), key.clone()];
                match c.execute_keyed(&key, cmd).await {
                    Ok(v) => match v.into_bytes() {
                        Some(raw) => match decode_context(&raw) {
                            Ok(ctx) => decoded.push(ctx),
                            Err(e) => {
                                warn!(
                                    key = %String::from_utf8_lossy(&key),
                                    error = %e,
                                    "failed to decode GMCD v2 CONTEXT"
                                );
                                return;
                            }
                        },
                        None => decoded.push(DecodedContext::default()),
                    },
                    Err(e) => {
                        warn!(
                            key = %String::from_utf8_lossy(&key),
                            node = %c.seed_addr(),
                            error = %e,
                            "CRDT.CONTEXT failed"
                        );
                        return;
                    }
                }
            }

            let floor_entries = intersect_contexts(&decoded);
            if floor_entries.is_empty() {
                return;
            }
            let enc = encode_context(&DecodedContext {
                write_gen: 0,
                folded_gen: 0,
                entries: floor_entries,
            });

            for c in cs.iter() {
                let cmd = vec![
                    b"CRDT.GC".to_vec(),
                    key.clone(),
                    b"FLOOR".to_vec(),
                    enc.clone(),
                ];
                match c.execute_keyed(&key, cmd).await {
                    Ok(v) => {
                        if let Some(n) = v.as_i64() {
                            if n > 0 {
                                total.fetch_add(n as u64, Ordering::Relaxed);
                            }
                        }
                    }
                    Err(e) => {
                        warn!(
                            key = %String::from_utf8_lossy(&key),
                            node = %c.seed_addr(),
                            error = %e,
                            "CRDT.GC FLOOR failed"
                        );
                    }
                }
            }
        }));
    }

    for h in handles {
        let _ = h.await;
    }

    println!(
        "collected {} tombstone(s) on {} key(s)",
        total_collected.load(Ordering::Relaxed),
        keys.len()
    );
    Ok(())
}
