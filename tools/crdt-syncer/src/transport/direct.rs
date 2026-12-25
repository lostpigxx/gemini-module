//! Direct RESP transport connecting straight to a remote Valkey primary or Cluster.

use std::future::Future;
use std::pin::Pin;
use std::sync::Arc;
use std::time::Instant;

use tokio::sync::Mutex;

use crate::config::RedisEndpoint;
use crate::metrics::{Metrics, PeerLabels};
use crate::resp::extract_merge_context;
use crate::tls::TlsFiles;
use crate::transport::{MergeBatchItem, MergeOutcome, Transport};
use crate::valkey::ValkeyClient;

pub struct DirectTransport {
    peer_site: String,
    endpoint: RedisEndpoint,
    cluster: bool,
    tls: TlsFiles,
    metrics: Arc<Metrics>,
    client: Mutex<Option<Arc<ValkeyClient>>>,
}

impl DirectTransport {
    pub fn new(
        peer_site: String,
        endpoint: RedisEndpoint,
        cluster: bool,
        tls: TlsFiles,
        metrics: Arc<Metrics>,
    ) -> Self {
        Self {
            peer_site,
            endpoint,
            cluster,
            tls,
            metrics,
            client: Mutex::new(None),
        }
    }

    async fn get_client(&self) -> Result<Arc<ValkeyClient>, String> {
        let mut guard = self.client.lock().await;
        if let Some(ref c) = *guard {
            return Ok(c.clone());
        }
        match ValkeyClient::connect(self.endpoint.clone(), self.cluster, &self.tls).await {
            Ok(c) => {
                let arc = Arc::new(c);
                *guard = Some(arc.clone());
                Ok(arc)
            }
            Err(e) => Err(e.to_string()),
        }
    }
}

impl Transport for DirectTransport {
    fn send_batch<'a>(
        &'a self,
        items: &'a [MergeBatchItem],
    ) -> Pin<Box<dyn Future<Output = Vec<MergeOutcome>> + Send + 'a>> {
        Box::pin(async move {
            if items.is_empty() {
                return Vec::new();
            }
            let client = match self.get_client().await {
                Ok(c) => c,
                Err(msg) => {
                    return vec![MergeOutcome::TransientError(msg); items.len()];
                }
            };

            let wire_bytes: u64 = items.iter().map(|i| (i.key.len() + i.delta.len()) as u64).sum();
            self.metrics.add_wire_bytes(&self.peer_site, "out", wire_bytes);

            let cmds: Vec<(Vec<u8>, Vec<Vec<u8>>)> = items
                .iter()
                .map(|item| {
                    (
                        item.key.clone(),
                        vec![b"CRDT.MERGE".to_vec(), item.key.clone(), item.delta.clone()],
                    )
                })
                .collect();

            let started = Instant::now();
            let replies = client.execute_keyed_batch(&cmds).await;
            self.metrics
                .merge_rtt_seconds
                .get_or_create(&PeerLabels {
                    peer: self.peer_site.clone(),
                })
                .observe(started.elapsed().as_secs_f64());

            let mut outcomes = Vec::with_capacity(items.len());
            let mut stale_indices = Vec::new();
            let mut had_fatal = false;

            for (idx, reply) in replies.into_iter().enumerate() {
                match reply {
                    Ok(val) => match extract_merge_context(val) {
                        Ok(ctx) => outcomes.push(MergeOutcome::Merged(Some(ctx))),
                        Err(e) => outcomes.push(MergeOutcome::TransientError(e.to_string())),
                    },
                    Err(e) => {
                        if e.is_connection_fatal() {
                            had_fatal = true;
                        }
                        match e.server_code() {
                            Some("CRDTSTALE") => {
                                stale_indices.push(idx);
                                outcomes.push(MergeOutcome::Stale(None));
                            }
                            Some("CRDTKEY") => {
                                outcomes.push(MergeOutcome::KeyBinding(e.to_string()));
                            }
                            _ => {
                                outcomes.push(MergeOutcome::TransientError(e.to_string()));
                            }
                        }
                    }
                }
            }

            if had_fatal && !self.cluster {
                // Keep the learned Cluster slot map intact across single-shard outages;
                // ValkeyClient already drops dead sockets and refreshes slots internally.
                client.clear_pools().await;
            }
            if !stale_indices.is_empty() {
                // Batch-fetch current remote CONTEXT for all CRDTSTALE keys in one extra RTT.
                let ctx_cmds: Vec<(Vec<u8>, Vec<Vec<u8>>)> = stale_indices
                    .iter()
                    .map(|&i| {
                        let k = items[i].key.clone();
                        (k.clone(), vec![b"CRDT.CONTEXT".to_vec(), k])
                    })
                    .collect();
                let ctx_replies = client.execute_keyed_batch(&ctx_cmds).await;
                for (idx, ctx_res) in stale_indices.into_iter().zip(ctx_replies.into_iter()) {
                    let remote_ctx = ctx_res.ok().and_then(|v| v.into_bytes());
                    outcomes[idx] = MergeOutcome::Stale(remote_ctx);
                }
            }

            outcomes
        })
    }
}
