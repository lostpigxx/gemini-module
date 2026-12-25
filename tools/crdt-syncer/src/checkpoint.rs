//! In-memory + redb persistent checkpoint store for `(peer, key) -> remote_ctx` resume.
//!
//! Hot-path reads and writes hit a lock-sharded `DashMap`; mutations mark keys dirty and a
//! background flusher persists them in single-transaction batches to `redb`. On restart,
//! persisted `remote_ctx` values are preloaded so syncers resume with incremental deltas instead
//! of triggering full-state resync storms.

use std::collections::{BTreeMap, HashSet};
use std::path::Path;
use std::sync::atomic::{AtomicU64, Ordering};
use std::sync::Arc;
use std::time::{Duration, SystemTime, UNIX_EPOCH};

use anyhow::{Context, Result};
use dashmap::DashMap;
use parking_lot::Mutex;
use redb::{Database, ReadableTable, TableDefinition};
use tracing::{debug, info, warn};

const STATE_TABLE: TableDefinition<&[u8], &[u8]> = TableDefinition::new("peer_key_state_v1");
const MQ_OFFSETS_TABLE: TableDefinition<&str, u64> = TableDefinition::new("mq_offsets_v1");

#[derive(Debug, Clone, Default)]
pub struct KeyState {
    pub remote_ctx: Option<Vec<u8>>,
    pub local_ctx: Option<Vec<u8>>,
    /// Unix epoch milliseconds of the last successful push (persisted).
    pub pushed_at_ms: u64,
    pub blocked: bool,
    /// Ephemeral runtime-only fields (reset across restarts).
    pub stale_count: u32,
    pub failures: u32,
    pub retry_at_ms: u64,
}

pub fn now_unix_ms() -> u64 {
    SystemTime::now()
        .duration_since(UNIX_EPOCH)
        .map(|d| d.as_millis() as u64)
        .unwrap_or(0)
}

/// Composite key encoding: `[u16_be(peer_len), peer_bytes, key_bytes]`.
fn encode_composite_key(peer: &str, key: &[u8]) -> Vec<u8> {
    let pb = peer.as_bytes();
    let plen = pb.len().min(u16::MAX as usize) as u16;
    let mut out = Vec::with_capacity(2 + plen as usize + key.len());
    out.extend_from_slice(&plen.to_be_bytes());
    out.extend_from_slice(&pb[..plen as usize]);
    out.extend_from_slice(key);
    out
}

fn display_peer(peer: &str) -> &str {
    peer.split_once('\0').map_or(peer, |(site, _)| site)
}

fn decode_composite_key(raw: &[u8]) -> Option<(String, Vec<u8>)> {
    if raw.len() < 2 {
        return None;
    }
    let plen = u16::from_be_bytes([raw[0], raw[1]]) as usize;
    if raw.len() < 2 + plen {
        return None;
    }
    let peer = String::from_utf8(raw[2..2 + plen].to_vec()).ok()?;
    let key = raw[2 + plen..].to_vec();
    Some((peer, key))
}

/// Compact persisted value encoding:
/// `[u8(version=1), u8(flags), u64_le(pushed_at_ms), u32_le(remote_len), remote_bytes, u32_le(local_len), local_bytes]`
fn encode_persisted_state(st: &KeyState) -> Vec<u8> {
    let r = st.remote_ctx.as_deref().unwrap_or(&[]);
    let l = st.local_ctx.as_deref().unwrap_or(&[]);
    let mut flags = 0u8;
    if st.remote_ctx.is_some() {
        flags |= 1 << 0;
    }
    if st.local_ctx.is_some() {
        flags |= 1 << 1;
    }
    if st.blocked {
        flags |= 1 << 2;
    }
    let mut out = Vec::with_capacity(18 + r.len() + l.len());
    out.push(1u8);
    out.push(flags);
    out.extend_from_slice(&st.pushed_at_ms.to_le_bytes());
    out.extend_from_slice(&(r.len() as u32).to_le_bytes());
    out.extend_from_slice(r);
    out.extend_from_slice(&(l.len() as u32).to_le_bytes());
    out.extend_from_slice(l);
    out
}

fn decode_persisted_state(raw: &[u8]) -> Option<KeyState> {
    if raw.len() < 18 || raw[0] != 1 {
        return None;
    }
    let flags = raw[1];
    let pushed_at_ms = u64::from_le_bytes(raw[2..10].try_into().ok()?);
    let rlen = u32::from_le_bytes(raw[10..14].try_into().ok()?) as usize;
    let mut pos = 14;
    if raw.len() < pos + rlen + 4 {
        return None;
    }
    let remote_ctx = if (flags & (1 << 0)) != 0 {
        Some(raw[pos..pos + rlen].to_vec())
    } else {
        None
    };
    pos += rlen;
    let llen = u32::from_le_bytes(raw[pos..pos + 4].try_into().ok()?) as usize;
    pos += 4;
    if raw.len() < pos + llen {
        return None;
    }
    let local_ctx = if (flags & (1 << 1)) != 0 {
        Some(raw[pos..pos + llen].to_vec())
    } else {
        None
    };
    Some(KeyState {
        remote_ctx,
        local_ctx,
        pushed_at_ms,
        blocked: (flags & (1 << 2)) != 0,
        stale_count: 0,
        failures: 0,
        retry_at_ms: 0,
    })
}

pub struct CheckpointStore {
    states: DashMap<(String, Vec<u8>), KeyState>,
    dirty: Mutex<HashSet<(String, Vec<u8>)>>,
    mq_offsets: DashMap<String, u64>,
    dirty_offsets: Mutex<HashSet<String>>,
    db: Option<Arc<Database>>,
    max_entries: usize,
}

impl CheckpointStore {
    /// Open a persistent `redb` store (creating parent dirs if needed) and preload saved entries.
    pub fn open(path: &Path, max_entries: usize) -> Result<Self> {
        if let Some(parent) = path.parent() {
            if !parent.as_os_str().is_empty() {
                std::fs::create_dir_all(parent).with_context(|| {
                    format!("failed to create checkpoint directory {}", parent.display())
                })?;
            }
        }
        let db = Database::create(path)
            .with_context(|| format!("failed to open redb checkpoint {}", path.display()))?;

        // Ensure tables exist.
        {
            let write_txn = db.begin_write()?;
            {
                let _ = write_txn.open_table(STATE_TABLE)?;
                let _ = write_txn.open_table(MQ_OFFSETS_TABLE)?;
            }
            write_txn.commit()?;
        }

        let states = DashMap::new();
        let mq_offsets = DashMap::new();
        let read_txn = db.begin_read()?;
        let table = read_txn.open_table(STATE_TABLE)?;
        let mut loaded = 0usize;
        for item in table.iter()? {
            let (k, v) = item?;
            if let (Some(ck), Some(st)) = (
                decode_composite_key(k.value()),
                decode_persisted_state(v.value()),
            ) {
                states.insert(ck, st);
                loaded += 1;
                if loaded >= max_entries {
                    break;
                }
            }
        }
        let off_table = read_txn.open_table(MQ_OFFSETS_TABLE)?;
        let mut loaded_offsets = 0usize;
        for item in off_table.iter()? {
            let (k, v) = item?;
            mq_offsets.insert(k.value().to_string(), v.value());
            loaded_offsets += 1;
        }
        info!(
            path = %path.display(),
            loaded,
            loaded_offsets,
            "loaded CRDT checkpoint state from redb"
        );

        Ok(Self {
            states,
            dirty: Mutex::new(HashSet::new()),
            mq_offsets,
            dirty_offsets: Mutex::new(HashSet::new()),
            db: Some(Arc::new(db)),
            max_entries,
        })
    }

    /// Create an ephemeral in-memory checkpoint store (no disk persistence).
    pub fn in_memory(max_entries: usize) -> Self {
        Self {
            states: DashMap::new(),
            dirty: Mutex::new(HashSet::new()),
            mq_offsets: DashMap::new(),
            dirty_offsets: Mutex::new(HashSet::new()),
            db: None,
            max_entries,
        }
    }

    #[allow(dead_code)]
    pub fn get_mq_offset(&self, key: &str) -> Option<u64> {
        self.mq_offsets.get(key).map(|v| *v.value())
    }

    #[allow(dead_code)]
    pub fn set_mq_offset(&self, key: &str, offset: u64) {
        self.mq_offsets.insert(key.to_string(), offset);
        if self.db.is_some() {
            self.dirty_offsets.lock().insert(key.to_string());
        }
    }

    pub fn is_persistent(&self) -> bool {
        self.db.is_some()
    }

    pub fn len(&self) -> usize {
        self.states.len()
    }

    pub fn get(&self, peer: &str, key: &[u8]) -> KeyState {
        self.states
            .get(&(peer.to_string(), key.to_vec()))
            .map(|r| r.value().clone())
            .unwrap_or_default()
    }

    /// Update a key's state in memory; if `persist` is true, mark dirty for the next `redb` flush.
    pub fn update(&self, peer: &str, key: &[u8], st: KeyState, persist: bool) {
        let composite = (peer.to_string(), key.to_vec());
        if self.states.len() >= self.max_entries && !self.states.contains_key(&composite) {
            self.evict_oldest_batch((self.max_entries / 20).max(1));
        }
        self.states.insert(composite.clone(), st);
        if persist && self.db.is_some() {
            self.dirty.lock().insert(composite);
        }
    }

    fn evict_oldest_batch(&self, count: usize) {
        let mut sample: Vec<((String, Vec<u8>), u64)> = self
            .states
            .iter()
            .take(count.saturating_mul(8).min(8192))
            .map(|e| (e.key().clone(), e.value().pushed_at_ms))
            .collect();
        sample.sort_unstable_by_key(|(_, ts)| *ts);
        let mut dirty = self.dirty.lock();
        for (k, _) in sample.into_iter().take(count) {
            self.states.remove(&k);
            if self.db.is_some() {
                dirty.insert(k);
            }
        }
    }

    /// Prune in-memory entries whose `pushed_at_ms` is older than `ttl_secs`, scheduling their
    /// deletion from `redb` on the next flush. Returns number of entries pruned.
    pub fn prune_expired(&self, ttl_secs: u64) -> usize {
        if ttl_secs == 0 {
            return 0;
        }
        let cutoff = now_unix_ms().saturating_sub(ttl_secs.saturating_mul(1000));
        let expired: Vec<(String, Vec<u8>)> = self
            .states
            .iter()
            .filter(|e| e.value().pushed_at_ms > 0 && e.value().pushed_at_ms < cutoff)
            .map(|e| e.key().clone())
            .collect();
        if expired.is_empty() {
            return 0;
        }
        let mut dirty = self.dirty.lock();
        let mut removed = 0usize;
        for ck in expired {
            if self
                .states
                .remove_if(&ck, |_, v| v.pushed_at_ms > 0 && v.pushed_at_ms < cutoff)
                .is_some()
            {
                removed += 1;
                if self.db.is_some() {
                    dirty.insert(ck);
                }
            }
        }
        removed
    }

    pub fn dirty_len(&self) -> usize {
        self.dirty.lock().len() + self.dirty_offsets.lock().len()
    }

    /// Flush all dirty entries and MQ consumer offsets to `redb` in one ACID transaction.
    pub fn flush(&self) -> Result<usize> {
        let Some(ref db) = self.db else {
            return Ok(0);
        };
        let keys: Vec<(String, Vec<u8>)> = {
            let mut d = self.dirty.lock();
            d.drain().collect()
        };
        let offset_keys: Vec<String> = {
            let mut d = self.dirty_offsets.lock();
            d.drain().collect()
        };
        if keys.is_empty() && offset_keys.is_empty() {
            return Ok(0);
        }

        // New mutations mark their keys dirty independently while this snapshot
        // is in flight. On rollback, union the keys back, never restore old values.
        let result = self.write_batch(db, &keys, &offset_keys);
        if result.is_err() {
            self.dirty.lock().extend(keys);
            self.dirty_offsets.lock().extend(offset_keys);
        }
        result
    }

    fn write_batch(
        &self,
        db: &Database,
        keys: &[(String, Vec<u8>)],
        offset_keys: &[String],
    ) -> Result<usize> {
        let write_txn = db.begin_write()?;
        let mut written = 0usize;
        {
            let mut table = write_txn.open_table(STATE_TABLE)?;
            for ck in keys {
                let raw_key = encode_composite_key(&ck.0, &ck.1);
                if let Some(st) = self.states.get(ck) {
                    let raw_val = encode_persisted_state(st.value());
                    table.insert(raw_key.as_slice(), raw_val.as_slice())?;
                } else {
                    table.remove(raw_key.as_slice())?;
                }
                written += 1;
            }
            let mut off_table = write_txn.open_table(MQ_OFFSETS_TABLE)?;
            for ok in offset_keys {
                if let Some(off) = self.mq_offsets.get(ok) {
                    off_table.insert(ok.as_str(), *off.value())?;
                    written += 1;
                }
            }
        }
        write_txn.commit()?;
        debug!(written, "flushed checkpoint batch to redb");
        Ok(written)
    }
}

/// Spawn a periodic background flusher & optional TTL pruner for `CheckpointStore`.
pub fn spawn_checkpoint_flusher(
    store: Arc<CheckpointStore>,
    flush_interval: Duration,
    ttl_secs: Arc<AtomicU64>,
    mut shutdown: tokio::sync::watch::Receiver<bool>,
    on_flush: Arc<dyn Fn(bool) + Send + Sync>,
    on_prune: Arc<dyn Fn(u64) + Send + Sync>,
) -> tokio::task::JoinHandle<Result<()>> {
    tokio::spawn(async move {
        let mut tick = tokio::time::interval(flush_interval);
        tick.set_missed_tick_behavior(tokio::time::MissedTickBehavior::Skip);
        let mut tick_count: u64 = 0;
        loop {
            tokio::select! {
                _ = tick.tick() => {
                    tick_count = tick_count.wrapping_add(1);
                    let ttl = ttl_secs.load(Ordering::Relaxed);
                    // Run TTL sweep roughly every 10s (or every 20 ticks).
                    if ttl > 0 && tick_count % 20 == 0 {
                        let pruned = store.prune_expired(ttl);
                        if pruned > 0 {
                            info!(pruned, ttl_secs = ttl, "pruned expired checkpoint entries");
                            on_prune(pruned as u64);
                        }
                    }
                    if store.is_persistent() && store.dirty_len() > 0 {
                        let s = store.clone();
                        match tokio::task::spawn_blocking(move || s.flush()).await {
                            Ok(Ok(_)) => on_flush(true),
                            Ok(Err(e)) => {
                                warn!(error = %e, "checkpoint flush failed");
                                on_flush(false);
                            }
                            Err(_) => {
                                warn!("checkpoint flush task panicked");
                                on_flush(false);
                            }
                        }
                    }
                }
                _ = shutdown.changed() => {
                    if *shutdown.borrow() {
                        if store.is_persistent() {
                            let s = store.clone();
                            let result = tokio::task::spawn_blocking(move || s.flush())
                                .await.context("checkpoint flush task failed").and_then(|r| r);
                            on_flush(result.is_ok());
                            let n = result.context("final checkpoint flush failed")?;
                            info!(flushed = n, "final checkpoint flush completed");
                        }
                        return Ok(());
                    }
                }
            }
        }
    })
}

// ---------------------------------------------------------------------------
// Offline Checkpoint Inspection, Pruning, and Compaction CLI Helpers
// ---------------------------------------------------------------------------

#[derive(Debug)]
pub struct CheckpointInspectReport {
    pub file_bytes: u64,
    pub total_entries: usize,
    pub blocked_entries: usize,
    pub per_peer: BTreeMap<String, usize>,
    pub oldest_pushed_ms: Option<u64>,
    pub newest_pushed_ms: Option<u64>,
    pub mq_offsets: BTreeMap<String, u64>,
    pub sample_keys: Vec<(String, String, u64, bool)>,
}

pub fn inspect_checkpoint_file(
    path: &Path,
    peer_filter: Option<&str>,
    limit: usize,
) -> Result<CheckpointInspectReport> {
    let file_bytes = std::fs::metadata(path)
        .with_context(|| format!("failed to stat {}", path.display()))?
        .len();
    let db = Database::open(path)
        .with_context(|| format!("failed to open redb checkpoint {}", path.display()))?;
    let read_txn = db.begin_read()?;
    let table = read_txn.open_table(STATE_TABLE)?;

    let mut total_entries = 0usize;
    let mut blocked_entries = 0usize;
    let mut per_peer: BTreeMap<String, usize> = BTreeMap::new();
    let mut oldest: Option<u64> = None;
    let mut newest: Option<u64> = None;
    let mut sample_keys = Vec::new();

    for item in table.iter()? {
        let (k, v) = item?;
        let Some((peer, key)) = decode_composite_key(k.value()) else {
            continue;
        };
        let peer = display_peer(&peer).to_owned();
        if let Some(pf) = peer_filter {
            if peer != pf {
                continue;
            }
        }
        let Some(st) = decode_persisted_state(v.value()) else {
            continue;
        };
        total_entries += 1;
        if st.blocked {
            blocked_entries += 1;
        }
        *per_peer.entry(peer.clone()).or_default() += 1;
        if st.pushed_at_ms > 0 {
            oldest = Some(oldest.map_or(st.pushed_at_ms, |o| o.min(st.pushed_at_ms)));
            newest = Some(newest.map_or(st.pushed_at_ms, |n| n.max(st.pushed_at_ms)));
        }
        if sample_keys.len() < limit {
            sample_keys.push((
                peer,
                String::from_utf8_lossy(&key).into_owned(),
                st.pushed_at_ms,
                st.blocked,
            ));
        }
    }

    let mut mq_offsets = BTreeMap::new();
    if let Ok(off_table) = read_txn.open_table(MQ_OFFSETS_TABLE) {
        for item in off_table.iter()? {
            let (k, v) = item?;
            mq_offsets.insert(k.value().to_string(), v.value());
        }
    }

    Ok(CheckpointInspectReport {
        file_bytes,
        total_entries,
        blocked_entries,
        per_peer,
        oldest_pushed_ms: oldest,
        newest_pushed_ms: newest,
        mq_offsets,
        sample_keys,
    })
}

pub fn prune_checkpoint_file(
    path: &Path,
    older_than_secs: Option<u64>,
    peer_filter: Option<&str>,
    dry_run: bool,
) -> Result<(usize, usize)> {
    let db = Database::open(path)
        .with_context(|| format!("failed to open redb checkpoint {}", path.display()))?;
    let cutoff_ms = older_than_secs.map(|s| now_unix_ms().saturating_sub(s.saturating_mul(1000)));

    let mut to_remove: Vec<Vec<u8>> = Vec::new();
    let mut total = 0usize;
    {
        let read_txn = db.begin_read()?;
        let table = read_txn.open_table(STATE_TABLE)?;
        for item in table.iter()? {
            let (k, v) = item?;
            total += 1;
            let Some((peer, _)) = decode_composite_key(k.value()) else {
                continue;
            };
            let Some(st) = decode_persisted_state(v.value()) else {
                continue;
            };
            let peer_match = peer_filter.map(|pf| pf == display_peer(&peer)).unwrap_or(true);
            let age_match = cutoff_ms
                .map(|c| st.pushed_at_ms == 0 || st.pushed_at_ms < c)
                .unwrap_or(true);
            if peer_match && age_match {
                to_remove.push(k.value().to_vec());
            }
        }
    }

    let matched = to_remove.len();
    if !dry_run && matched > 0 {
        let write_txn = db.begin_write()?;
        {
            let mut table = write_txn.open_table(STATE_TABLE)?;
            for raw_k in &to_remove {
                table.remove(raw_k.as_slice())?;
            }
        }
        write_txn.commit()?;
    }

    Ok((matched, total))
}

pub fn compact_checkpoint_file(path: &Path) -> Result<(u64, u64)> {
    let before = std::fs::metadata(path)
        .with_context(|| format!("failed to stat {}", path.display()))?
        .len();
    let mut db = Database::open(path)
        .with_context(|| format!("failed to open redb checkpoint {}", path.display()))?;
    let _ = db.compact()?;
    drop(db);
    let after = std::fs::metadata(path)?.len();
    Ok((before, after))
}

#[cfg(test)]
mod tests {
    use super::*;
    use tempfile::tempdir;

    #[test]
    fn redb_roundtrip_and_resume() {
        let dir = tempdir().unwrap();
        let path = dir.path().join("syncer.redb");

        {
            let store = CheckpointStore::open(&path, 1000).unwrap();
            let st = KeyState {
                remote_ctx: Some(b"GMCD\x02\x02\x00\x00remote".to_vec()),
                local_ctx: Some(b"GMCD\x02\x02\x00\x00local".to_vec()),
                pushed_at_ms: 1_700_000_000_000,
                blocked: false,
                ..Default::default()
            };
            store.update("dc2", b"cart:42", st, true);
            store.set_mq_offset("kafka:crdt.delta:0", 12345);
            assert_eq!(store.flush().unwrap(), 2);
        }

        // Reopen and verify resumed state and MQ consumer offset.
        let reopened = CheckpointStore::open(&path, 1000).unwrap();
        assert_eq!(reopened.len(), 1);
        assert_eq!(reopened.get_mq_offset("kafka:crdt.delta:0"), Some(12345));
        let st = reopened.get("dc2", b"cart:42");
        assert_eq!(
            st.remote_ctx.as_deref(),
            Some(b"GMCD\x02\x02\x00\x00remote".as_slice())
        );
        assert_eq!(
            st.local_ctx.as_deref(),
            Some(b"GMCD\x02\x02\x00\x00local".as_slice())
        );
        assert_eq!(st.pushed_at_ms, 1_700_000_000_000);
        assert!(!st.blocked);

        // Verify offline inspect, prune, and compact helpers.
        drop(reopened);
        let report = inspect_checkpoint_file(&path, None, 10).unwrap();
        assert_eq!(report.total_entries, 1);
        assert_eq!(report.per_peer.get("dc2"), Some(&1));
        assert_eq!(report.mq_offsets.get("kafka:crdt.delta:0"), Some(&12345));

        let (matched, total) = prune_checkpoint_file(&path, Some(60), Some("dc2"), false).unwrap();
        assert_eq!((matched, total), (1, 1));
        let report_after = inspect_checkpoint_file(&path, None, 10).unwrap();
        assert_eq!(report_after.total_entries, 0);

        let (before, after) = compact_checkpoint_file(&path).unwrap();
        assert!(before > 0 && after > 0);
    }

    #[test]
    fn failed_transaction_requeues_both_tables_and_retries_latest_state() {
        let dir = tempdir().unwrap();
        let path = dir.path().join("retry.redb");
        let store = CheckpointStore::open(&path, 100).unwrap();
        let db = store.db.as_ref().unwrap();
        let wrong: TableDefinition<&str, &str> = TableDefinition::new("mq_offsets_v1");
        let tx = db.begin_write().unwrap();
        tx.delete_table(MQ_OFFSETS_TABLE).unwrap();
        drop(tx.open_table(wrong).unwrap());
        tx.commit().unwrap();
        store.update("b", b"key", KeyState { pushed_at_ms: 42, ..Default::default() }, true);
        store.set_mq_offset("source", 11);
        assert!(store.flush().is_err());
        assert_eq!(store.dirty_len(), 2);
        store.set_mq_offset("source", 12);

        let tx = db.begin_write().unwrap();
        tx.delete_table(wrong).unwrap();
        tx.commit().unwrap();
        assert_eq!(store.flush().unwrap(), 2);
        drop(store);
        let reopened = CheckpointStore::open(&path, 100).unwrap();
        assert_eq!(reopened.get("b", b"key").pushed_at_ms, 42);
        assert_eq!(reopened.get_mq_offset("source"), Some(12));
    }

    #[test]
    fn runtime_ttl_prunes_old_entries() {
        let store = CheckpointStore::in_memory(100);
        let now = now_unix_ms();
        store.update(
            "dc2",
            b"old",
            KeyState {
                pushed_at_ms: now.saturating_sub(120_000),
                ..Default::default()
            },
            false,
        );
        store.update(
            "dc2",
            b"fresh",
            KeyState {
                pushed_at_ms: now,
                ..Default::default()
            },
            false,
        );
        assert_eq!(store.prune_expired(60), 1);
        assert_eq!(store.len(), 1);
        assert_eq!(store.get("dc2", b"old").pushed_at_ms, 0);
        assert_eq!(store.get("dc2", b"fresh").pushed_at_ms, now);
    }
}
