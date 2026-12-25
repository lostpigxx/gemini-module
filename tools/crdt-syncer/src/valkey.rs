//! Standalone & Cluster Valkey client with connection pooling, per-shard pipelining,
//! SCAN across primaries, and multi-primary keyspace event subscription.

use std::collections::{BTreeSet, HashMap};
use std::sync::Arc;
use std::time::Duration;

use dashmap::DashMap;
use parking_lot::RwLock;
use tokio::sync::Mutex;
use tracing::{debug, warn};

use crate::config::RedisEndpoint;
use crate::readers::Readers;
use crate::resp::{RespConn, RespError, RespValue};
use crate::tls::{build_client_config, TlsFiles};

pub const CRDT_TYPE: &[u8] = b"GmCRDT---";
const MAX_POOL_IDLE_PER_NODE: usize = 32;
const DEFAULT_IO_TIMEOUT: Duration = Duration::from_secs(10);

#[derive(Debug, Clone, PartialEq, Eq, PartialOrd, Ord, Hash)]
pub struct NodeAddr {
    pub host: String,
    pub port: u16,
}

impl std::fmt::Display for NodeAddr {
    fn fmt(&self, f: &mut std::fmt::Formatter<'_>) -> std::fmt::Result {
        if self.host.contains(':') {
            write!(f, "[{}]:{}", self.host, self.port)
        } else {
            write!(f, "{}:{}", self.host, self.port)
        }
    }
}

/// CRC16-CCITT (XMODEM, poly 0x1021) used by Redis/Valkey Cluster slot calculation.
pub fn crc16(data: &[u8]) -> u16 {
    let mut crc: u16 = 0;
    for &b in data {
        crc ^= (b as u16) << 8;
        for _ in 0..8 {
            if (crc & 0x8000) != 0 {
                crc = (crc << 1) ^ 0x1021;
            } else {
                crc <<= 1;
            }
        }
    }
    crc
}

/// Compute the Valkey/Redis Cluster hash slot `[0..16384)` honoring `{hash_tag}`.
pub fn key_slot(key: &[u8]) -> usize {
    let slice = if let Some(s) = key.iter().position(|&b| b == b'{') {
        if let Some(rel_e) = key[s + 1..].iter().position(|&b| b == b'}') {
            if rel_e > 0 {
                &key[s + 1..s + 1 + rel_e]
            } else {
                key
            }
        } else {
            key
        }
    } else {
        key
    };
    (crc16(slice) % 16384) as usize
}

struct NodePool {
    idle: Mutex<Vec<RespConn>>,
}

impl NodePool {
    fn new() -> Self {
        Self {
            idle: Mutex::new(Vec::new()),
        }
    }

    async fn pop(&self) -> Option<RespConn> {
        self.idle.lock().await.pop()
    }

    async fn push(&self, conn: RespConn) {
        let mut guard = self.idle.lock().await;
        if guard.len() < MAX_POOL_IDLE_PER_NODE {
            guard.push(conn);
        }
    }

    async fn clear(&self) {
        self.idle.lock().await.clear();
    }
}

pub struct ValkeyClient {
    endpoint: RedisEndpoint,
    cluster: bool,
    tls_config: Option<Arc<rustls::ClientConfig>>,
    slots: RwLock<Vec<Option<NodeAddr>>>,
    pools: DashMap<NodeAddr, Arc<NodePool>>,
}

impl ValkeyClient {
    pub async fn connect(
        endpoint: RedisEndpoint,
        cluster: bool,
        tls_files: &TlsFiles,
    ) -> anyhow::Result<Self> {
        let tls_config = if endpoint.tls {
            Some(build_client_config(tls_files)?)
        } else {
            None
        };
        let client = Self {
            endpoint,
            cluster,
            tls_config,
            slots: RwLock::new(vec![None; 16384]),
            pools: DashMap::new(),
        };
        if cluster {
            client.refresh_slots().await?;
        } else {
            // Validate connectivity eagerly on startup.
            let seed = client.seed_addr();
            let conn = client.checkout(&seed).await?;
            client.checkin(&seed, conn).await;
        }
        Ok(client)
    }

    pub fn endpoint(&self) -> &RedisEndpoint {
        &self.endpoint
    }

    pub fn is_cluster(&self) -> bool {
        self.cluster
    }

    pub fn seed_addr(&self) -> NodeAddr {
        NodeAddr {
            host: self.endpoint.host.clone(),
            port: self.endpoint.port,
        }
    }

    fn pool_for(&self, addr: &NodeAddr) -> Arc<NodePool> {
        self.pools
            .entry(addr.clone())
            .or_insert_with(|| Arc::new(NodePool::new()))
            .clone()
    }

    async fn open_conn(&self, addr: &NodeAddr, io_timeout: Option<Duration>) -> Result<RespConn, RespError> {
        let db = if self.cluster { 0 } else { self.endpoint.db };
        RespConn::connect(
            &addr.host,
            addr.port,
            self.endpoint.user.as_deref(),
            self.endpoint.password.as_deref(),
            db,
            self.tls_config.clone(),
            io_timeout,
        )
        .await
    }

    async fn checkout(&self, addr: &NodeAddr) -> Result<RespConn, RespError> {
        let pool = self.pool_for(addr);
        if let Some(conn) = pool.pop().await {
            return Ok(conn);
        }
        self.open_conn(addr, Some(DEFAULT_IO_TIMEOUT)).await
    }

    async fn checkin(&self, addr: &NodeAddr, conn: RespConn) {
        let pool = self.pool_for(addr);
        pool.push(conn).await;
    }

    pub async fn clear_pools(&self) {
        let pools: Vec<Arc<NodePool>> = self.pools.iter().map(|e| e.value().clone()).collect();
        for p in pools {
            p.clear().await;
        }
    }

    /// Refresh cluster slot table from seed or any known primary.
    pub async fn refresh_slots(&self) -> Result<(), RespError> {
        if !self.cluster {
            return Ok(());
        }
        let mut candidates: Vec<NodeAddr> = self.primaries();
        let seed = self.seed_addr();
        if !candidates.contains(&seed) {
            candidates.insert(0, seed);
        }

        let mut last_err = None;
        for addr in candidates {
            match self.fetch_slots_from(&addr).await {
                Ok(new_slots) => {
                    *self.slots.write() = new_slots;
                    return Ok(());
                }
                Err(e) => {
                    debug!(node = %addr, error = %e, "CLUSTER SLOTS failed, trying next candidate");
                    last_err = Some(e);
                }
            }
        }
        Err(last_err.unwrap_or(RespError::Closed))
    }

    async fn fetch_slots_from(&self, addr: &NodeAddr) -> Result<Vec<Option<NodeAddr>>, RespError> {
        let mut conn = self.open_conn(addr, Some(DEFAULT_IO_TIMEOUT)).await?;
        let reply = conn.execute(&[b"CLUSTER".to_vec(), b"SLOTS".to_vec()]).await?;
        self.checkin(addr, conn).await;

        let entries = match reply {
            RespValue::Array(Some(e)) => e,
            _ => return Err(RespError::Protocol("unexpected CLUSTER SLOTS reply".into())),
        };
        let mut table = vec![None; 16384];
        let mut assigned = false;
        for entry in entries {
            let parts = match entry {
                RespValue::Array(Some(p)) if p.len() >= 3 => p,
                _ => continue,
            };
            let lo = parts[0].as_i64().unwrap_or(0).clamp(0, 16383) as usize;
            let hi = parts[1].as_i64().unwrap_or(0).clamp(0, 16383) as usize;
            let primary = match &parts[2] {
                RespValue::Array(Some(p)) if p.len() >= 2 => p,
                _ => continue,
            };
            let host_bytes = primary[0].as_bytes().unwrap_or(&[]);
            let host = if host_bytes.is_empty() {
                self.endpoint.host.clone()
            } else {
                String::from_utf8_lossy(host_bytes).into_owned()
            };
            let port = primary[1].as_i64().unwrap_or(0) as u16;
            if port == 0 {
                continue;
            }
            let node = NodeAddr { host, port };
            for slot in table.iter_mut().take(hi + 1).skip(lo) {
                *slot = Some(node.clone());
                assigned = true;
            }
        }
        if !assigned {
            return Err(RespError::Protocol("empty CLUSTER SLOTS reply".into()));
        }
        Ok(table)
    }

    pub fn primaries(&self) -> Vec<NodeAddr> {
        if !self.cluster {
            return vec![self.seed_addr()];
        }
        let guard = self.slots.read();
        let set: BTreeSet<NodeAddr> = guard.iter().filter_map(|o| o.clone()).collect();
        if set.is_empty() {
            vec![self.seed_addr()]
        } else {
            set.into_iter().collect()
        }
    }

    fn route_for_key(&self, key: &[u8]) -> NodeAddr {
        if !self.cluster {
            return self.seed_addr();
        }
        let slot = key_slot(key);
        self.slots.read()[slot]
            .clone()
            .unwrap_or_else(|| self.seed_addr())
    }

    fn parse_redirect(&self, msg: &str) -> Option<NodeAddr> {
        let target = msg.split_whitespace().nth(2)?;
        let (raw_host, port_str) = target.rsplit_once(':')?;
        let port = port_str.parse::<u16>().ok()?;
        let stripped = raw_host.trim_start_matches('[').trim_end_matches(']');
        let host = if stripped.is_empty() {
            self.endpoint.host.clone()
        } else {
            stripped.to_string()
        };
        Some(NodeAddr { host, port })
    }

    /// Execute a single keyed command with automatic Cluster MOVED / ASK / TRYAGAIN handling
    /// and one transparent reconnect retry on stale pooled connections.
    pub async fn execute_keyed(&self, key: &[u8], cmd: Vec<Vec<u8>>) -> Result<RespValue, RespError> {
        let mut addr = self.route_for_key(key);
        let mut asking = false;
        let mut reconnected = false;

        for attempt in 0..6 {
            let mut conn = match self.checkout(&addr).await {
                Ok(c) => c,
                Err(e) => {
                    if self.cluster && attempt < 3 {
                        let _ = self.refresh_slots().await;
                        addr = self.route_for_key(key);
                        continue;
                    }
                    return Err(e);
                }
            };

            let res = if asking {
                match conn
                    .execute_pipeline(&[vec![b"ASKING".to_vec()], cmd.clone()])
                    .await
                {
                    Ok(mut replies) if replies.len() == 2 => {
                        let _ = replies.remove(0);
                        replies.remove(0)
                    }
                    Ok(_) => Err(RespError::Protocol("unexpected ASKING pipeline reply".into())),
                    Err(e) => Err(e),
                }
            } else {
                conn.execute(&cmd).await
            };

            match res {
                Ok(v) => {
                    self.checkin(&addr, conn).await;
                    return Ok(v);
                }
                Err(e @ RespError::Server { .. }) => {
                    self.checkin(&addr, conn).await;
                    let code = e.server_code().unwrap_or("");
                    if self.cluster && (code == "MOVED" || code == "ASK") {
                        if let RespError::Server { ref message, .. } = e {
                            if let Some(target) = self.parse_redirect(message) {
                                addr = target;
                                asking = code == "ASK";
                                if code == "MOVED" {
                                    let _ = self.refresh_slots().await;
                                }
                                continue;
                            }
                        }
                    } else if code == "TRYAGAIN" && attempt < 5 {
                        tokio::time::sleep(Duration::from_millis(50 * (attempt as u64 + 1))).await;
                        continue;
                    }
                    return Err(e);
                }
                Err(fatal) => {
                    // Drop broken connection; retry once on fresh connection.
                    if !reconnected {
                        reconnected = true;
                        if self.cluster {
                            let _ = self.refresh_slots().await;
                            addr = self.route_for_key(key);
                        }
                        continue;
                    }
                    return Err(fatal);
                }
            }
        }
        Err(RespError::Protocol("too many cluster redirections".into()))
    }

    /// Execute a batch of keyed commands using per-shard pipelining.
    ///
    /// Preserves result ordering matching `items`. Individual `MOVED`/`ASK`/`TRYAGAIN`
    /// replies are transparently retried via `execute_keyed`.
    pub async fn execute_keyed_batch(
        &self,
        items: &[(Vec<u8>, Vec<Vec<u8>>)],
    ) -> Vec<Result<RespValue, RespError>> {
        if items.is_empty() {
            return Vec::new();
        }
        if items.len() == 1 {
            return vec![self.execute_keyed(&items[0].0, items[0].1.clone()).await];
        }

        // Group indices by destination node.
        let mut by_node: HashMap<NodeAddr, Vec<usize>> = HashMap::new();
        for (idx, (key, _)) in items.iter().enumerate() {
            by_node.entry(self.route_for_key(key)).or_default().push(idx);
        }

        let mut results: Vec<Option<Result<RespValue, RespError>>> =
            (0..items.len()).map(|_| None).collect();
        let mut redirect_retry: Vec<usize> = Vec::new();
        let mut node_fail_retry: Vec<(usize, NodeAddr)> = Vec::new();
        let mut failed_nodes: HashMap<NodeAddr, String> = HashMap::new();
        let mut need_slot_refresh = false;

        for (addr, indices) in by_node {
            let cmds: Vec<Vec<Vec<u8>>> = indices.iter().map(|&i| items[i].1.clone()).collect();
            let batch_res = match self.checkout(&addr).await {
                Ok(mut conn) => match conn.execute_pipeline(&cmds).await {
                    Ok(r) => {
                        self.checkin(&addr, conn).await;
                        Ok(r)
                    }
                    Err(e) => {
                        // Retry once on a fresh connection if a pooled socket went stale.
                        match self.open_conn(&addr, Some(DEFAULT_IO_TIMEOUT)).await {
                            Ok(mut fresh) => match fresh.execute_pipeline(&cmds).await {
                                Ok(r) => {
                                    self.checkin(&addr, fresh).await;
                                    Ok(r)
                                }
                                Err(e2) => Err(e2),
                            },
                            Err(_) => Err(e),
                        }
                    }
                },
                Err(e) => Err(e),
            };

            match batch_res {
                Ok(replies) => {
                    for (idx, reply) in indices.into_iter().zip(replies.into_iter()) {
                        if let Err(ref e) = reply {
                            if let Some(code) = e.server_code() {
                                if self.cluster && matches!(code, "MOVED" | "ASK" | "TRYAGAIN") {
                                    if code == "MOVED" {
                                        need_slot_refresh = true;
                                    }
                                    redirect_retry.push(idx);
                                    continue;
                                }
                            }
                        }
                        results[idx] = Some(reply);
                    }
                }
                Err(fatal) => {
                    let msg = fatal.to_string();
                    if self.cluster {
                        need_slot_refresh = true;
                        failed_nodes.insert(addr.clone(), msg);
                        for idx in indices {
                            node_fail_retry.push((idx, addr.clone()));
                        }
                    } else {
                        for idx in indices {
                            results[idx] = Some(Err(RespError::Protocol(msg.clone())));
                        }
                    }
                }
            }
        }

        if need_slot_refresh {
            let _ = self.refresh_slots().await;
        }
        for idx in redirect_retry {
            let (ref key, ref cmd) = items[idx];
            results[idx] = Some(self.execute_keyed(key, cmd.clone()).await);
        }
        for (idx, failed_addr) in node_fail_retry {
            let (ref key, ref cmd) = items[idx];
            let current = self.route_for_key(key);
            if current != failed_addr && !failed_nodes.contains_key(&current) {
                results[idx] = Some(self.execute_keyed(key, cmd.clone()).await);
            } else {
                let msg = failed_nodes
                    .get(&failed_addr)
                    .cloned()
                    .unwrap_or_else(|| "cluster primary unavailable".into());
                results[idx] = Some(Err(RespError::Protocol(msg)));
            }
        }

        results
            .into_iter()
            .map(|r| r.unwrap_or_else(|| Err(RespError::Protocol("missing batch result".into()))))
            .collect()
    }

    async fn ping_node(&self, addr: &NodeAddr) -> Result<(), RespError> {
        let first_err = match self.checkout(addr).await {
            Ok(mut conn) => match conn.execute(&[b"PING".to_vec()]).await {
                Ok(_) => {
                    self.checkin(addr, conn).await;
                    return Ok(());
                }
                Err(e) => {
                    if !e.is_connection_fatal() {
                        self.checkin(addr, conn).await;
                        return Err(e);
                    }
                    e
                }
            },
            Err(e) => return Err(e),
        };
        // Retry once on a fresh connection when a pooled idle socket went stale.
        let mut fresh = match self.open_conn(addr, Some(DEFAULT_IO_TIMEOUT)).await {
            Ok(c) => c,
            Err(_) => return Err(first_err),
        };
        match fresh.execute(&[b"PING".to_vec()]).await {
            Ok(_) => {
                if let Some(pool) = self.pools.get(addr).map(|e| e.value().clone()) {
                    pool.clear().await;
                }
                self.checkin(addr, fresh).await;
                Ok(())
            }
            Err(e) => {
                if !e.is_connection_fatal() {
                    self.checkin(addr, fresh).await;
                }
                Err(e)
            }
        }
    }

    async fn ping_all_primaries(&self) -> Result<(), RespError> {
        for addr in self.primaries() {
            self.ping_node(&addr).await?;
        }
        Ok(())
    }

    /// Ping all known primaries (or standalone server) for readiness probes.
    pub async fn ping(&self) -> Result<(), RespError> {
        match self.ping_all_primaries().await {
            Ok(()) => Ok(()),
            Err(e) if self.cluster => {
                if self.refresh_slots().await.is_ok() {
                    self.ping_all_primaries().await
                } else {
                    Err(e)
                }
            }
            Err(e) => Err(e),
        }
    }

    /// Scan all CRDT keys across every primary, invoking `on_batch` for each SCAN page.
    pub async fn scan_crdt_batches<F, Fut>(
        &self,
        count: usize,
        mut on_batch: F,
    ) -> Result<usize, RespError>
    where
        F: FnMut(Vec<Vec<u8>>) -> Fut,
        Fut: std::future::Future<Output = ()>,
    {
        if self.cluster {
            let _ = self.refresh_slots().await;
        }
        let primaries = self.primaries();
        let count_bytes = count.to_string().into_bytes();
        let mut total = 0usize;
        let mut first_err: Option<RespError> = None;

        for addr in primaries {
            let mut conn = match self.checkout(&addr).await {
                Ok(c) => c,
                Err(e) => {
                    warn!(node = %addr, error = %e, "SCAN checkout failed on primary; continuing remaining primaries");
                    first_err.get_or_insert(e);
                    continue;
                }
            };
            let mut cursor = b"0".to_vec();
            let keep_conn = loop {
                let cmd = vec![
                    b"SCAN".to_vec(),
                    cursor.clone(),
                    b"COUNT".to_vec(),
                    count_bytes.clone(),
                    b"TYPE".to_vec(),
                    CRDT_TYPE.to_vec(),
                ];
                let reply = match conn.execute(&cmd).await {
                    Ok(r) => r,
                    Err(e) => {
                        let keep = !e.is_connection_fatal();
                        warn!(node = %addr, error = %e, "SCAN failed on primary; continuing remaining primaries");
                        first_err.get_or_insert(e);
                        break keep;
                    }
                };
                let (next_cursor, keys) = match parse_scan_reply(reply) {
                    Ok(parsed) => parsed,
                    Err(e) => {
                        first_err.get_or_insert(e);
                        break true;
                    }
                };
                if !keys.is_empty() {
                    total += keys.len();
                    on_batch(keys).await;
                }
                if next_cursor == b"0" {
                    break true;
                }
                cursor = next_cursor;
            };
            if keep_conn {
                self.checkin(&addr, conn).await;
            }
        }
        if let Some(e) = first_err {
            return Err(e);
        }
        Ok(total)
    }
}

fn parse_scan_reply(reply: RespValue) -> Result<(Vec<u8>, Vec<Vec<u8>>), RespError> {
    let mut parts = match reply {
        RespValue::Array(Some(p)) if p.len() == 2 => p.into_iter(),
        _ => return Err(RespError::Protocol("unexpected SCAN reply".into())),
    };
    let cursor = parts
        .next()
        .and_then(|v| v.into_bytes())
        .ok_or_else(|| RespError::Protocol("invalid SCAN cursor".into()))?;
    let keys = match parts.next() {
        Some(RespValue::Array(Some(arr))) => arr
            .into_iter()
            .filter_map(|v| v.into_bytes())
            .collect::<Vec<_>>(),
        Some(RespValue::Array(None)) => Vec::new(),
        _ => return Err(RespError::Protocol("invalid SCAN keys array".into())),
    };
    Ok((cursor, keys))
}

async fn listen_primary<F>(
    client: Arc<ValkeyClient>,
    addr: NodeAddr,
    pattern: Vec<u8>,
    on_key: Arc<F>,
    mut shutdown: tokio::sync::watch::Receiver<bool>,
) -> Result<(), RespError>
where
    F: Fn(Vec<u8>) + Send + Sync,
{
    // Keep the handshake bounded. A quiet subscribed socket can then wait
    // indefinitely for the next event.
    let mut conn = client.open_conn(&addr, Some(DEFAULT_IO_TIMEOUT)).await?;
    conn.execute(&[b"PSUBSCRIBE".to_vec(), pattern]).await?;
    conn.set_io_timeout(None);
    debug!(node = %addr, "subscribed to CRDT keyspace events");
    loop {
        let reply = tokio::select! {
            _ = shutdown.changed() => return Ok(()),
            reply = conn.read_reply() => reply?,
        };
        if let RespValue::Array(Some(mut parts)) = reply {
            if parts.len() == 4 && parts[0].as_bytes() == Some(b"pmessage") {
                if parts[2].as_bytes().is_some_and(|ch| ch.ends_with(b":crdt.gc")) {
                    continue;
                }
                if let Some(key) = parts.swap_remove(3).into_bytes() {
                    on_key(key);
                }
            }
        }
    }
}

/// Spawn a background keyspace event listener across all primaries, invoking `on_key` for every
/// CRDT mutation (excluding `crdt.gc`, which does not change causal context).
pub fn spawn_keyspace_listener<F>(
    client: Arc<ValkeyClient>,
    shutdown: tokio::sync::watch::Receiver<bool>,
    on_key: Arc<F>,
) -> tokio::task::JoinHandle<()>
where
    F: Fn(Vec<u8>) + Send + Sync + 'static,
{
    let db = if client.is_cluster() {
        0
    } else {
        client.endpoint().db
    };
    let pattern = format!("__keyevent@{db}__:crdt.*").into_bytes();
    tokio::spawn(async move {
        let mut stop = shutdown.clone();
        let mut readers = Readers::new();
        let mut tick = tokio::time::interval(Duration::from_secs(1));
        tick.set_missed_tick_behavior(tokio::time::MissedTickBehavior::Skip);
        let mut refresh_at = tokio::time::Instant::now() + Duration::from_secs(5);
        // The initial connection and regular SCANs also refresh the slot map.
        // A failed PSUBSCRIBE never tears down the other primaries.
        let supervise = async {
            while !*shutdown.borrow() {
                tick.tick().await;
                if client.is_cluster() && tokio::time::Instant::now() >= refresh_at {
                    let _ = client.refresh_slots().await;
                    refresh_at = tokio::time::Instant::now() + Duration::from_secs(5);
                }
                readers.reconcile(client.primaries(), |addr: &NodeAddr| {
                    let addr = addr.clone();
                    let reader = listen_primary(
                        client.clone(), addr.clone(), pattern.clone(), on_key.clone(), shutdown.clone(),
                    );
                    async move {
                        if let Err(e) = reader.await {
                            warn!(node = %addr, error = %e, "keyspace listener disconnected; retrying");
                        }
                    }
                });
            }
        };
        tokio::select! {
            _ = stop.changed() => {}
            _ = supervise => {}
        }
        readers.drain().await;
    })
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn key_slot_matches_redis_spec() {
        assert_eq!(key_slot(b"123456789"), crc16(b"123456789") as usize % 16384);
        assert_eq!(crc16(b"123456789"), 0x31C3);
        assert_eq!(key_slot(b"user:{42}:cart"), key_slot(b"order:{42}:sum"));
        assert_eq!(key_slot(b"{}:empty"), key_slot(b"{}:empty"));
    }

    #[test]
    fn node_addr_formats_ipv6_with_brackets() {
        let v4 = NodeAddr { host: "127.0.0.1".into(), port: 6379 };
        let v6 = NodeAddr { host: "::1".into(), port: 6379 };
        assert_eq!(v4.to_string(), "127.0.0.1:6379");
        assert_eq!(v6.to_string(), "[::1]:6379");
    }
}
