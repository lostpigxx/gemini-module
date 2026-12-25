//! Optional pure-Rust Kafka sender and receiver transport (`--features kafka`, backed by `rskafka`).
//!
//! URL format:
//!   `kafka://host1:9092[,host2:9092][/topic][?partitions=1&source=west]`
//!   `kafka+tls://host1:9092[/topic][?...]`
//!
//! Consumer offsets are persisted in `CheckpointStore` (`redb` table `mq_offsets_v1`) under
//! a source-scoped key. Unscoped legacy positions cannot safely identify a cluster.

use std::collections::{BTreeMap, BTreeSet, HashMap};
use std::future::Future;
use std::pin::Pin;
use std::sync::atomic::{AtomicUsize, Ordering};
use std::sync::Arc;
use std::time::{Duration, Instant};

use anyhow::{Context, Result};
use chrono::Utc;
use rskafka::client::error::{Error as RskafkaError, ProtocolError};
use rskafka::client::partition::{Compression, OffsetAt, PartitionClient, UnknownTopicHandling};
use rskafka::client::{Client, ClientBuilder};
use rskafka::record::Record;
use tokio::sync::{watch, Mutex};
use tracing::{debug, info, warn};
use url::Url;

use crate::checkpoint::CheckpointStore;
use crate::metrics::{Metrics, PeerLabels};
use crate::readers::Readers;
use crate::tls::{build_client_config, TlsFiles};
use crate::transport::mq_wire::{apply_mq_message, encode_mq_envelope, ApplyError};
use crate::transport::{MergeBatchItem, MergeOutcome, Transport};
use crate::valkey::ValkeyClient;

const DEFAULT_TOPIC: &str = "crdt.delta";

#[derive(Debug, Clone)]
pub struct KafkaEndpoint {
    pub brokers: Vec<String>,
    pub source: String,
    pub topic: String,
    pub tls: bool,
    pub default_partitions: i32,
}

impl KafkaEndpoint {
    pub fn parse(raw: &str) -> Result<Self> {
        let (tls, rest) = if let Some(r) = raw.strip_prefix("kafka+tls://") {
            (true, r)
        } else if let Some(r) = raw.strip_prefix("kafka://") {
            (false, r)
        } else {
            anyhow::bail!("unsupported Kafka URL scheme in {raw}");
        };

        // Split host list from optional /path?query before Url::parse (which rejects comma-separated hosts).
        let (hosts_part, tail) = match rest.find(['/', '?']) {
            Some(idx) => (&rest[..idx], &rest[idx..]),
            None => (rest, ""),
        };

        let brokers: Vec<String> = hosts_part
            .split(',')
            .map(str::trim)
            .filter(|s| !s.is_empty())
            .map(|h| {
                if h.starts_with('[') {
                    if h.ends_with(']') {
                        format!("{h}:9092")
                    } else {
                        h.to_string()
                    }
                } else if h.contains(':') {
                    h.to_string()
                } else {
                    format!("{h}:9092")
                }
            })
            .collect();
        if brokers.is_empty() {
            anyhow::bail!("Kafka URL has no broker addresses: {raw}");
        }

        let synthetic = format!("http://placeholder{tail}");
        let u = Url::parse(&synthetic).with_context(|| format!("invalid Kafka URL path/query: {raw}"))?;
        let path_topic = u.path().trim_matches('/');
        let query: HashMap<String, String> = u
            .query_pairs()
            .map(|(k, v)| (k.into_owned(), v.into_owned()))
            .collect();

        let topic = query
            .get("topic")
            .cloned()
            .filter(|s| !s.is_empty())
            .unwrap_or_else(|| {
                if path_topic.is_empty() {
                    DEFAULT_TOPIC.to_string()
                } else {
                    path_topic.to_string()
                }
            });

        let default_partitions = query
            .get("partitions")
            .and_then(|s| s.parse::<i32>().ok())
            .unwrap_or(1)
            .max(1);

        // A stable ID can be supplied if seed addresses change. Sort and
        // deduplicate the fallback so discovery order cannot change identity.
        let source = if let Some(id) = query.get("source") {
            anyhow::ensure!(!id.trim().is_empty(), "empty Kafka source ID");
            format!("id:{id}")
        } else {
            let mut seeds = brokers.clone();
            seeds.sort();
            seeds.dedup();
            format!("seeds:{}", seeds.join(","))
        };
        Ok(Self {
            source,
            brokers,
            topic,
            tls,
            default_partitions,
        })
    }

    fn offset_key(&self, partition: i32) -> String {
        format!("kafka:v2:{}:{}:{}:{partition}", self.source.len(), self.source, self.topic)
    }
}

async fn connect_kafka(ep: &KafkaEndpoint, tls_files: &TlsFiles) -> Result<Arc<Client>> {
    let mut builder = ClientBuilder::new(ep.brokers.clone());
    if ep.tls {
        let tls_cfg = build_client_config(tls_files)?;
        builder = builder.tls_config(tls_cfg);
    }
    let client = builder
        .build()
        .await
        .with_context(|| format!("failed to connect to Kafka brokers {:?}", ep.brokers))?;
    Ok(Arc::new(client))
}

async fn ensure_topic(client: &Client, topic: &str, partitions: i32) -> Result<i32> {
    let topics = client.list_topics().await?;
    if let Some(t) = topics.into_iter().find(|t| t.name == topic) {
        return Ok(t.partitions.len().max(1) as i32);
    }
    let controller = client.controller_client()?;
    match controller
        .create_topic(topic, partitions, 1, 5_000)
        .await
    {
        Ok(()) => Ok(partitions),
        Err(e) => {
            // Race with another site creating the topic concurrently: re-list to check.
            debug!(topic, error = %e, "create_topic returned error; checking if topic exists");
            let topics = client.list_topics().await?;
            if let Some(t) = topics.into_iter().find(|t| t.name == topic) {
                Ok(t.partitions.len().max(1) as i32)
            } else {
                Err(e.into())
            }
        }
    }
}

// ---------------------------------------------------------------------------
// Sender Transport
// ---------------------------------------------------------------------------

struct KafkaProducerState {
    _client: Arc<Client>,
    partitions: Vec<Arc<PartitionClient>>,
}

pub struct KafkaTransport {
    peer_site: String,
    origin_site: String,
    endpoint: KafkaEndpoint,
    tls: TlsFiles,
    compress: bool,
    metrics: Arc<Metrics>,
    state: Mutex<Option<KafkaProducerState>>,
    rr: AtomicUsize,
}

impl KafkaTransport {
    pub fn new(
        peer_site: String,
        origin_site: String,
        raw_url: &str,
        tls: TlsFiles,
        compress: bool,
        metrics: Arc<Metrics>,
    ) -> Result<Self> {
        let endpoint = KafkaEndpoint::parse(raw_url)?;
        Ok(Self {
            peer_site,
            origin_site,
            endpoint,
            tls,
            compress,
            metrics,
            state: Mutex::new(None),
            rr: AtomicUsize::new(0),
        })
    }

    async fn get_partition_client(&self) -> Result<Arc<PartitionClient>, String> {
        let mut guard = self.state.lock().await;
        if let Some(ref st) = *guard {
            let idx = self.rr.fetch_add(1, Ordering::Relaxed) % st.partitions.len();
            return Ok(st.partitions[idx].clone());
        }

        let client = connect_kafka(&self.endpoint, &self.tls)
            .await
            .map_err(|e| e.to_string())?;
        let nparts = ensure_topic(&client, &self.endpoint.topic, self.endpoint.default_partitions)
            .await
            .map_err(|e| e.to_string())?;

        let mut partitions = Vec::with_capacity(nparts as usize);
        for p in 0..nparts {
            let pc = client
                .partition_client(&self.endpoint.topic, p, UnknownTopicHandling::Retry)
                .await
                .map_err(|e| e.to_string())?;
            partitions.push(Arc::new(pc));
        }
        let chosen = partitions[0].clone();
        *guard = Some(KafkaProducerState { _client: client, partitions });
        Ok(chosen)
    }

    async fn reset_client(&self) {
        let mut guard = self.state.lock().await;
        *guard = None;
    }
}

impl Transport for KafkaTransport {
    fn send_batch<'a>(
        &'a self,
        items: &'a [MergeBatchItem],
    ) -> Pin<Box<dyn Future<Output = Vec<MergeOutcome>> + Send + 'a>> {
        Box::pin(super::send_mq_sized(items, "kafka", &self.metrics, move |items| async move {
            let pc = match self.get_partition_client().await {
                Ok(c) => c,
                Err(msg) => {
                    self.metrics
                        .inc_mq("kafka", "out", "error", items.len() as u64);
                    return Ok(vec![MergeOutcome::TransientError(msg); items.len()]);
                }
            };

            let envelope = encode_mq_envelope(&self.origin_site, items, self.compress);
            self.metrics
                .add_wire_bytes(&self.peer_site, "out", envelope.len() as u64);

            let record = Record {
                key: Some(self.origin_site.as_bytes().to_vec()),
                value: Some(envelope),
                headers: BTreeMap::new(),
                timestamp: Utc::now(),
            };

            let started = Instant::now();
            // Envelope is already zstd-compressed when beneficial; avoid double compression.
            let res = pc.produce(vec![record], Compression::NoCompression).await;
            self.metrics
                .merge_rtt_seconds
                .get_or_create(&PeerLabels {
                    peer: self.peer_site.clone(),
                })
                .observe(started.elapsed().as_secs_f64());

            Ok(match res {
                Ok(_) => {
                    self.metrics
                        .inc_mq("kafka", "out", "published", items.len() as u64);
                    vec![MergeOutcome::Merged(None); items.len()]
                }
                Err(RskafkaError::ServerError {
                    protocol_error: ProtocolError::MessageTooLarge | ProtocolError::RecordListTooLarge,
                    ..
                }) => return Err(super::TooLarge("Kafka record too large".into())),
                Err(e) => {
                    self.reset_client().await;
                    self.metrics
                        .inc_mq("kafka", "out", "error", items.len() as u64);
                    vec![MergeOutcome::TransientError(e.to_string()); items.len()]
                }
            })
        }, move || async move {
            self.reset_client().await;
        }))
    }
}

// ---------------------------------------------------------------------------
// Receiver with redb consumer-offset resume
// ---------------------------------------------------------------------------

pub async fn start_kafka_receiver(
    raw_url: &str,
    local_site: Option<String>,
    tls_files: TlsFiles,
    local: Arc<ValkeyClient>,
    checkpoints: Arc<CheckpointStore>,
    metrics: Arc<Metrics>,
    shutdown: watch::Receiver<bool>,
) -> Result<tokio::task::JoinHandle<()>> {
    let ep = Arc::new(KafkaEndpoint::parse(raw_url)?);
    info!(
        brokers = ?ep.brokers,
        topic = %ep.topic,
        "starting Kafka CRDT receiver"
    );

    let handle = tokio::spawn(async move {
        let mut readers = Readers::new();
        let mut stop = shutdown.clone();
        let mut client: Option<Arc<Client>> = None;
        let mut initialized = false;
        let supervise = async {
            while !*shutdown.borrow() {
                // list_topics fetches fresh metadata. Readers that never fail
                // must still discover partitions added by a live expansion.
                let discover = async {
                    let c = match &client {
                        Some(c) => c.clone(),
                        None => connect_kafka(&ep, &tls_files).await?,
                    };
                    let partitions: BTreeSet<i32> = if initialized {
                        // Never recreate a topic solely because a refresh did
                        // not return its metadata.
                        c.list_topics().await?.into_iter()
                            .find(|t| t.name == ep.topic && !t.partitions.is_empty())
                            .context("Kafka topic metadata unavailable")?
                            .partitions
                    } else {
                        let count = ensure_topic(&c, &ep.topic, ep.default_partitions).await?;
                        (0..count).collect()
                    };
                    Ok::<_, anyhow::Error>((c, partitions))
                };
                let result = tokio::time::timeout(Duration::from_secs(5), discover)
                    .await.context("Kafka discovery timed out").and_then(|r| r);
                match result {
                    Ok((c, partitions)) => {
                        initialized = true;
                        readers.reconcile(partitions, |&partition| {
                            run_partition_loop(
                                c.clone(), ep.clone(), partition, local_site.clone(),
                                local.clone(), checkpoints.clone(), metrics.clone(), shutdown.clone(),
                            )
                        });
                        client = Some(c);
                    }
                    Err(e) => {
                        // Never cancel healthy readers on a metadata outage.
                        warn!(topic = %ep.topic, error = %e, "Kafka discovery failed; retrying");
                        client = None;
                    }
                }
                let delay = if client.is_some() { 2000 } else { 500 };
                tokio::time::sleep(Duration::from_millis(delay)).await;
            }
        };
        tokio::select! {
            _ = stop.changed() => {}
            _ = supervise => {}
        }
        readers.drain().await;
    });
    Ok(handle)
}

/// Publish the original record for replay. Never commit the source offset
/// until the broker has acknowledged the dead-letter record.
async fn quarantine(
    client: &Client,
    ep: &KafkaEndpoint,
    site: Option<&str>,
    partition: i32,
    offset: i64,
    mut record: Record,
    reason: &str,
) -> Result<()> {
    let topic = format!("{}.dlq", ep.topic);
    ensure_topic(client, &topic, 1).await?;
    let target = client.partition_client(&topic, 0, UnknownTopicHandling::Retry).await?;
    record.timestamp = Utc::now();
    for (name, value) in [
        ("source", ep.source.clone()),
        ("site", site.unwrap_or_default().to_owned()),
        ("topic", ep.topic.clone()),
        ("partition", partition.to_string()),
        ("offset", offset.to_string()),
        ("reason", reason.to_owned()),
    ] {
        record.headers.insert(format!("crdt-{name}"), value.into_bytes());
    }
    target.produce(vec![record], Compression::NoCompression).await?;
    warn!(source = %ep.source, source_topic = %ep.topic, partition, offset, %topic, %reason,
          "Kafka record quarantined for replay");
    Ok(())
}

async fn run_partition_loop(
    client: Arc<Client>,
    ep: Arc<KafkaEndpoint>,
    partition: i32,
    local_site: Option<String>,
    local: Arc<ValkeyClient>,
    checkpoints: Arc<CheckpointStore>,
    metrics: Arc<Metrics>,
    mut shutdown: watch::Receiver<bool>,
) {
    let topic = ep.topic.as_str();
    let pc = match client
        .partition_client(topic, partition, UnknownTopicHandling::Retry)
        .await
    {
        Ok(pc) => pc,
        Err(e) => {
            warn!(topic = %topic, partition, error = %e, "failed to open Kafka partition client");
            return;
        }
    };

    let offset_key = ep.offset_key(partition);
    let mut next_offset: i64 = match checkpoints.get_mq_offset(&offset_key) {
        Some(saved) => {
            info!(topic = %topic, partition, offset = saved, "resuming Kafka consumer from redb checkpoint");
            saved as i64
        }
        None => match pc.get_offset(OffsetAt::Earliest).await {
            Ok(off) => off,
            Err(e) => {
                warn!(topic = %topic, partition, error = %e, "failed to query Kafka earliest offset");
                return;
            }
        },
    };
    metrics.set_mq_offset("kafka", &ep.source, topic, partition, next_offset);

    info!(topic = %topic, partition, next_offset, "Kafka partition receiver consuming");

    loop {
        if *shutdown.borrow() {
            return;
        }

        let fetch_res = tokio::select! {
            _ = shutdown.changed() => {
                if *shutdown.borrow() {
                    return;
                }
                continue;
            }
            r = pc.fetch_records(next_offset, 1..1_048_576, 300) => r,
        };

        match fetch_res {
            Ok((records, _high_watermark)) => {
                for rec_and_off in records {
                    let applied_offset = rec_and_off.offset + 1;
                    if let Some(payload) = rec_and_off.record.value.as_deref() {
                        let result = apply_mq_message(
                            "kafka", local_site.as_deref(), &local, &metrics, payload,
                        ).await;
                        let handled = match result {
                            Ok(()) => Ok(()),
                            Err(ApplyError::Permanent(reason)) => {
                                if ep.topic.ends_with(".dlq") {
                                    warn!(
                                        %topic,
                                        partition,
                                        offset = rec_and_off.offset,
                                        %reason,
                                        "permanent error while replaying Kafka DLQ; holding offset"
                                    );
                                    metrics.inc_mq("kafka", "in", "quarantine_error", 1);
                                    Err(anyhow::anyhow!("DLQ replay hit permanent error: {reason}"))
                                } else {
                                    let result = quarantine(
                                        &client, &ep, local_site.as_deref(), partition,
                                        rec_and_off.offset, rec_and_off.record, &reason,
                                    ).await;
                                    let outcome = if result.is_ok() { "quarantined" } else { "quarantine_error" };
                                    metrics.inc_mq("kafka", "in", outcome, 1);
                                    result
                                }
                            }
                            Err(ApplyError::Transient(e)) => Err(anyhow::anyhow!(e)),
                        };
                        if let Err(e) = handled {
                            warn!(%topic, partition, offset = rec_and_off.offset, error = %e,
                                  "Kafka record not durably handled; retrying same offset");
                            tokio::time::sleep(Duration::from_millis(500)).await;
                            break;
                        }
                    }
                    next_offset = applied_offset;
                    checkpoints.set_mq_offset(&offset_key, next_offset as u64);
                    metrics.set_mq_offset("kafka", &ep.source, topic, partition, next_offset);
                }
            }
            Err(RskafkaError::ServerError { protocol_error: ProtocolError::OffsetOutOfRange, .. }) => {
                if let Ok(earliest) = pc.get_offset(OffsetAt::Earliest).await {
                    warn!(
                        topic = %topic,
                        partition,
                        old_offset = next_offset,
                        new_offset = earliest,
                        "Kafka offset out of range; resetting to earliest"
                    );
                    next_offset = earliest;
                    checkpoints.set_mq_offset(&offset_key, next_offset as u64);
                    metrics.set_mq_offset("kafka", &ep.source, topic, partition, next_offset);
                } else {
                    return;
                }
            }
            Err(e) => {
                warn!(topic = %topic, partition, error = %e, "Kafka fetch failed; reconnecting");
                return;
            }
        }
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn offsets_are_scoped_to_source_and_ignore_ambiguous_legacy_keys() {
        let key = |url| KafkaEndpoint::parse(url).unwrap().offset_key(0);
        let a = key("kafka://a,b/events");
        let b = key("kafka://c/events");
        assert_eq!(a, key("kafka://b:9092,a,a/events"));
        assert_ne!(a, b);
        assert_eq!(key("kafka://a/events?source=east"), key("kafka://b/events?source=east"));
        let cp = CheckpointStore::in_memory(10);
        cp.set_mq_offset("kafka:events:0", 99);
        assert_eq!(cp.get_mq_offset(&a), None);
        cp.set_mq_offset(&a, 7);
        assert_eq!(cp.get_mq_offset(&b), None);
    }

    #[test]
    fn parses_kafka_urls() {
        let ep = KafkaEndpoint::parse("kafka://10.0.0.1:9092,10.0.0.2/crdt.delta?partitions=3").unwrap();
        assert_eq!(ep.brokers, vec!["10.0.0.1:9092", "10.0.0.2:9092"]);
        assert_eq!(ep.topic, "crdt.delta");
        assert!(!ep.tls);
        assert_eq!(ep.default_partitions, 3);

        let ep2 = KafkaEndpoint::parse("kafka+tls://broker.local:9093").unwrap();
        assert!(ep2.tls);
        assert_eq!(ep2.brokers, vec!["broker.local:9093"]);
        assert_eq!(ep2.topic, "crdt.delta");

        let ep6_default = KafkaEndpoint::parse("kafka://[::1]/crdt.delta").unwrap();
        let ep6_explicit = KafkaEndpoint::parse("kafka://[::1]:9092/crdt.delta").unwrap();
        assert_eq!(ep6_default.brokers, vec!["[::1]:9092"]);
        assert_eq!(ep6_default.brokers, ep6_explicit.brokers);
        assert_eq!(ep6_default.offset_key(0), ep6_explicit.offset_key(0));
    }
}
