//! CLI parsing (compatible with examples/crdt_syncer/crdt_syncer.py) and optional TOML config.

use std::path::PathBuf;

use anyhow::{bail, Context, Result};
use clap::{Args, Parser, Subcommand};
use serde::Deserialize;
use sha2::{Digest, Sha256};
use url::Url;

use crate::tls::TlsFiles;

#[derive(Debug, Parser)]
#[command(
    name = "gemini-crdt-syncer",
    version,
    about = "Production cross-datacenter sync daemon for gemini-crdt on Valkey 9.1.5+"
)]
pub struct Cli {
    /// Log level: TRACE, DEBUG, INFO, WARN/WARNING, ERROR
    #[arg(long, default_value = "INFO", global = true)]
    pub log_level: String,

    /// Emit JSON-formatted structured logs
    #[arg(long, default_value_t = false, global = true)]
    pub log_json: bool,

    /// Environment variable holding the Valkey server password (passwords in URLs are rejected)
    #[arg(long, global = true)]
    pub password_env: Option<String>,

    /// Optional TOML configuration file (CLI flags override file values)
    #[arg(long, global = true)]
    pub config: Option<PathBuf>,

    /// Path to CA certificate PEM for TLS/mTLS
    #[arg(long, global = true)]
    pub tls_ca: Option<String>,

    /// Path to client/server certificate PEM for TLS/mTLS
    #[arg(long, global = true)]
    pub tls_cert: Option<String>,

    /// Path to client/server private key PEM for TLS/mTLS
    #[arg(long, global = true)]
    pub tls_key: Option<String>,

    /// Optional OpenTelemetry OTLP/HTTP trace endpoint (requires `--features otel`),
    /// e.g. http://127.0.0.1:4318/v1/traces
    #[arg(long, global = true)]
    pub otlp_endpoint: Option<String>,

    #[command(subcommand)]
    pub command: Command,
}

#[derive(Debug, Subcommand)]
pub enum Command {
    /// Push local CRDT keys to remote peers (and optionally serve the HTTP receiver)
    Run(RunArgs),
    /// Run only the HTTP receiver that applies pushed deltas to the local primary
    Serve(ServeArgs),
    /// Collect tombstones waiting for a decommissioned site (CRDT.GC key FLOOR)
    GcFloor(GcFloorArgs),
    /// Inspect, prune, or compact a redb checkpoint file offline
    Checkpoint(CheckpointArgs),
}

#[derive(Debug, Args, Clone)]
pub struct RunArgs {
    /// Local site identifier (used for logs and metrics)
    #[arg(long)]
    pub site: Option<String>,

    /// Local primary URL: redis[s]://[user@]host:port[/db]
    #[arg(long)]
    pub redis: Option<String>,

    /// Local site is a Valkey/Redis Cluster
    #[arg(long, default_value_t = false)]
    pub cluster: bool,

    /// Remote peer spec: SITE=redis[s]://host:port, SITE=http[s]://host:port,
    /// SITE=nats[+tls]://host:4222[/subject], or SITE=kafka[+tls]://host:9092[/topic]
    #[arg(long)]
    pub peer: Vec<String>,

    /// Direct peers are Valkey/Redis Clusters
    #[arg(long, default_value_t = false)]
    pub peer_cluster: bool,

    /// Also run the HTTP/2 receiver on HOST:PORT
    #[arg(long)]
    pub listen: Option<String>,

    /// Enable TLS on the HTTP receiver (requires --tls-cert and --tls-key)
    #[arg(long, default_value_t = false)]
    pub listen_tls: bool,

    /// Subscribe to message-queue delta topics (repeatable): nats[+tls]://... or kafka[+tls]://...
    #[arg(long)]
    pub mq_listen: Vec<String>,

    /// Listen address for Prometheus /metrics, /healthz, /readyz (e.g. 0.0.0.0:9090)
    #[arg(long)]
    pub metrics_listen: Option<String>,

    /// Path to redb checkpoint file for crash/restart resume (in-memory only if omitted)
    #[arg(long)]
    pub checkpoint_path: Option<PathBuf>,

    /// Maximum entries kept in the checkpoint store
    #[arg(long)]
    pub checkpoint_max_entries: Option<usize>,

    /// Checkpoint background flush interval in milliseconds
    #[arg(long)]
    pub checkpoint_flush_ms: Option<u64>,

    /// Automatically prune checkpoint entries older than N seconds (0 = disabled)
    #[arg(long)]
    pub checkpoint_ttl_secs: Option<u64>,

    /// Per-peer outbound bandwidth limit in bytes/sec (0 = unlimited; hot-reloadable via SIGHUP)
    #[arg(long)]
    pub max_bytes_per_sec: Option<u64>,

    /// Per-peer outbound throughput limit in keys/sec (0 = unlimited; hot-reloadable via SIGHUP)
    #[arg(long)]
    pub max_keys_per_sec: Option<u64>,

    /// Subscribe to __keyevent@<db>__:crdt.* keyspace events for low-latency sync
    #[arg(long, default_value_t = false)]
    pub events: bool,

    /// Seconds between full SCAN passes
    #[arg(long)]
    pub scan_interval: Option<f64>,

    /// SCAN COUNT hint
    #[arg(long)]
    pub scan_count: Option<usize>,

    /// Seconds before pushing an unchanged key again (forwards peer progress)
    #[arg(long)]
    pub refresh_interval: Option<f64>,

    /// Seconds between periodic stats log lines
    #[arg(long)]
    pub report_interval: Option<f64>,

    /// Exit after N full scan passes (0 = run forever; useful for scripts and tests)
    #[arg(long, default_value_t = 0)]
    pub once: u64,

    /// Deadline for each --once pass (including discovery and drain), in seconds
    #[arg(long, default_value_t = 60)]
    pub once_timeout_secs: u64,

    /// Max concurrent batches inflight per peer
    #[arg(long)]
    pub concurrency: Option<usize>,

    /// Keys processed per pipeline / HTTP batch
    #[arg(long)]
    pub batch_size: Option<usize>,

    /// Hot-key coalescing window in milliseconds (0 = immediate flush)
    #[arg(long)]
    pub coalesce_ms: Option<u64>,

    /// Bounded dirty-key queue capacity per peer
    #[arg(long)]
    pub queue_capacity: Option<usize>,

    /// Compress HTTP batch payloads with zstd
    #[arg(long)]
    pub compress: Option<bool>,
}

#[derive(Debug, Args, Clone)]
pub struct ServeArgs {
    /// Local site identifier (optional; filters out self-originated messages on shared MQ topics)
    #[arg(long)]
    pub site: Option<String>,

    /// Local primary URL: redis[s]://[user@]host:port[/db]
    #[arg(long)]
    pub redis: String,

    /// Local site is a Valkey/Redis Cluster
    #[arg(long, default_value_t = false)]
    pub cluster: bool,

    /// HTTP receiver listen address (HOST:PORT); optional when using --mq-listen
    #[arg(long)]
    pub listen: Option<String>,

    /// Enable TLS on the HTTP receiver (requires --tls-cert and --tls-key)
    #[arg(long, default_value_t = false)]
    pub listen_tls: bool,

    /// Message-queue receiver URL(s) (repeatable): nats[+tls]://... or kafka[+tls]://...
    #[arg(long)]
    pub mq_listen: Vec<String>,

    /// Path to redb checkpoint file for MQ consumer offset resume
    #[arg(long)]
    pub checkpoint_path: Option<PathBuf>,

    /// Listen address for Prometheus /metrics, /healthz, /readyz
    #[arg(long)]
    pub metrics_listen: Option<String>,
}

#[derive(Debug, Args, Clone)]
pub struct GcFloorArgs {
    /// Primary URL of each remaining site (repeatable)
    #[arg(long, required = true)]
    pub redis: Vec<String>,

    /// Sites are Valkey/Redis Clusters
    #[arg(long, default_value_t = false)]
    pub cluster: bool,

    /// Specific key(s) to collect tombstones for
    #[arg(long)]
    pub key: Vec<String>,

    /// Collect tombstones for all CRDT keys discovered on the first site
    #[arg(long, default_value_t = false)]
    pub all: bool,

    /// Concurrency for gc-floor key processing
    #[arg(long, default_value_t = 16)]
    pub concurrency: usize,
}

#[derive(Debug, Args, Clone)]
pub struct CheckpointArgs {
    #[command(subcommand)]
    pub action: CheckpointAction,
}

#[derive(Debug, Subcommand, Clone)]
pub enum CheckpointAction {
    /// Display checkpoint entry counts, per-peer breakdown, MQ offsets, and sample keys
    Inspect {
        /// Path to redb checkpoint file
        #[arg(long)]
        path: PathBuf,
        /// Optional peer site filter
        #[arg(long)]
        peer: Option<String>,
        /// Max sample keys to print
        #[arg(long, default_value_t = 10)]
        limit: usize,
    },
    /// Remove stale entries older than a threshold and/or belonging to a retired peer
    Prune {
        /// Path to redb checkpoint file
        #[arg(long)]
        path: PathBuf,
        /// Remove entries with pushed_at older than N seconds
        #[arg(long)]
        older_than_secs: Option<u64>,
        /// Restrict pruning to a specific peer site
        #[arg(long)]
        peer: Option<String>,
        /// Show how many entries would be removed without modifying the file
        #[arg(long, default_value_t = false)]
        dry_run: bool,
    },
    /// Reclaim unused pages in the redb checkpoint file
    Compact {
        /// Path to redb checkpoint file
        #[arg(long)]
        path: PathBuf,
    },
}

/// Optional TOML file structure matching `RunArgs`.
#[derive(Debug, Default, Deserialize)]
pub struct FileConfig {
    pub site: Option<String>,
    pub redis: Option<String>,
    pub cluster: Option<bool>,
    pub peers: Option<Vec<String>>,
    pub peer_cluster: Option<bool>,
    pub listen: Option<String>,
    pub listen_tls: Option<bool>,
    pub mq_listen: Option<Vec<String>>,
    pub metrics_listen: Option<String>,
    pub checkpoint_path: Option<PathBuf>,
    pub checkpoint_max_entries: Option<usize>,
    pub checkpoint_flush_ms: Option<u64>,
    pub checkpoint_ttl_secs: Option<u64>,
    pub max_bytes_per_sec: Option<u64>,
    pub max_keys_per_sec: Option<u64>,
    pub otlp_endpoint: Option<String>,
    pub events: Option<bool>,
    pub scan_interval: Option<f64>,
    pub scan_count: Option<usize>,
    pub refresh_interval: Option<f64>,
    pub report_interval: Option<f64>,
    pub concurrency: Option<usize>,
    pub batch_size: Option<usize>,
    pub coalesce_ms: Option<u64>,
    pub queue_capacity: Option<usize>,
    pub compress: Option<bool>,
    pub password_env: Option<String>,
    pub tls_ca: Option<String>,
    pub tls_cert: Option<String>,
    pub tls_key: Option<String>,
}

#[derive(Debug, Clone)]
pub struct RedisEndpoint {
    pub host: String,
    pub port: u16,
    pub user: Option<String>,
    pub password: Option<String>,
    pub db: u32,
    pub tls: bool,
}

impl RedisEndpoint {
    pub fn parse(raw: &str, password_env: &str) -> Result<Self> {
        let normalized = if raw.contains("://") {
            raw.to_string()
        } else {
            format!("redis://{raw}")
        };
        let u = Url::parse(&normalized).with_context(|| format!("invalid redis URL: {raw}"))?;
        let tls = match u.scheme() {
            "redis" => false,
            "rediss" => true,
            other => bail!("unsupported URL scheme '{other}' in {raw}"),
        };
        if u.password().is_some() {
            bail!(
                "put passwords in the environment variable {password_env}, not in the URL"
            );
        }
        let host = u
            .host_str()
            .filter(|h| !h.is_empty())
            .unwrap_or("127.0.0.1")
            .trim_start_matches('[')
            .trim_end_matches(']')
            .to_string();
        let port = u.port().unwrap_or(6379);
        let user = if u.username().is_empty() {
            None
        } else {
            Some(u.username().to_string())
        };
        let db_str = u.path().trim_start_matches('/');
        let db = if db_str.is_empty() {
            0
        } else {
            db_str
                .parse::<u32>()
                .with_context(|| format!("invalid db index '{db_str}' in {raw}"))?
        };
        let password = if password_env.is_empty() {
            None
        } else {
            std::env::var(password_env).ok().filter(|s| !s.is_empty())
        };
        Ok(Self {
            host,
            port,
            user,
            password,
            db,
            tls,
        })
    }
}

#[derive(Debug, Clone)]
pub enum PeerKind {
    Direct(RedisEndpoint),
    Http(String),
    Nats(String),
    Kafka(String),
}

#[derive(Debug, Clone)]
pub struct PeerConfig {
    pub site: String,
    pub raw_url: String,
    pub kind: PeerKind,
}

// Keep the CLI peer name before the NUL for inspect/prune. The suffix is
// fixed-width so arbitrary URLs (including query strings) never go into redb.
const DESTINATION_TAG: &str = "\0v2:";
const DESTINATION_SUFFIX_LEN: usize = DESTINATION_TAG.len() + 64;

impl PeerConfig {
    pub fn checkpoint_id(&self, peer_cluster: bool) -> String {
        // Exact URL identity deliberately prefers a safe replay to skipping keys
        // after a route change. A draining worker keeps its original namespace.
        let mut digest = Sha256::new();
        digest.update([u8::from(peer_cluster && matches!(self.kind, PeerKind::Direct(_)))]);
        digest.update(self.raw_url.as_bytes());
        format!("{}{DESTINATION_TAG}{:x}", self.site, digest.finalize())
    }
}

pub fn parse_peer_spec(spec: &str, password_env: &str) -> Result<PeerConfig> {
    let (site, url) = spec
        .split_once('=')
        .ok_or_else(|| anyhow::anyhow!("--peer expects SITE=URL, got {spec:?}"))?;
    if site.is_empty() || url.is_empty() {
        bail!("--peer expects non-empty SITE=URL, got {spec:?}");
    }
    if site.contains('\0') || site.len() > u16::MAX as usize - DESTINATION_SUFFIX_LEN {
        bail!("peer name contains a NUL or is too long for the checkpoint key");
    }
    let kind = if url.starts_with("http://") || url.starts_with("https://") {
        Url::parse(url).context("invalid HTTP peer URL")?;
        PeerKind::Http(url.trim_end_matches('/').to_string())
    } else if url.starts_with("nats://") || url.starts_with("nats+tls://") {
        PeerKind::Nats(url.to_string())
    } else if url.starts_with("kafka://") || url.starts_with("kafka+tls://") {
        PeerKind::Kafka(url.to_string())
    } else {
        PeerKind::Direct(RedisEndpoint::parse(url, password_env)?)
    };
    Ok(PeerConfig {
        site: site.to_string(),
        raw_url: url.to_string(),
        kind,
    })
}

/// Hot-reloadable fields parsed from `--config` on `SIGHUP`.
#[derive(Debug, Clone)]
pub struct ReloadSnapshot {
    /// None preserves the live topology on reload. An explicit empty list removes all peers.
    pub peers: Option<Vec<PeerConfig>>,
    pub max_bytes_per_sec: u64,
    pub max_keys_per_sec: u64,
    pub checkpoint_ttl_secs: u64,
    pub refresh_interval: f64,
}

/// Resolved configuration for `run` subcommand after merging optional TOML file + CLI.
#[derive(Debug, Clone)]
pub struct ResolvedRunConfig {
    pub site: String,
    pub local: RedisEndpoint,
    pub cluster: bool,
    pub peers: Vec<PeerConfig>,
    pub peer_cluster: bool,
    pub listen: Option<String>,
    pub listen_tls: bool,
    pub mq_listen: Vec<String>,
    pub metrics_listen: Option<String>,
    pub checkpoint_path: Option<PathBuf>,
    pub checkpoint_max_entries: usize,
    pub checkpoint_flush_ms: u64,
    pub checkpoint_ttl_secs: u64,
    pub max_bytes_per_sec: u64,
    pub max_keys_per_sec: u64,
    pub otlp_endpoint: Option<String>,
    config_path: Option<PathBuf>,
    overrides: RunArgs,
    password_env: String,
    pub once_timeout_secs: u64,
    pub events: bool,
    pub scan_interval: f64,
    pub scan_count: usize,
    pub refresh_interval: f64,
    pub report_interval: f64,
    pub once: u64,
    pub concurrency: usize,
    pub batch_size: usize,
    pub coalesce_ms: u64,
    pub queue_capacity: usize,
    pub compress: bool,
    pub tls: TlsFiles,
}

impl ResolvedRunConfig {
    pub fn from_cli(cli: &Cli, args: &RunArgs) -> Result<Self> {
        let fc = if let Some(path) = &cli.config {
            let text = std::fs::read_to_string(path)
                .with_context(|| format!("failed to read config file {}", path.display()))?;
            toml::from_str::<FileConfig>(&text)
                .with_context(|| format!("failed to parse TOML config {}", path.display()))?
        } else {
            FileConfig::default()
        };

        let password_env = cli.password_env.clone().or_else(|| fc.password_env.clone())
            .unwrap_or_else(|| "CRDT_SYNCER_PASSWORD".to_string());
        let live = ReloadSnapshot::resolve(args, &fc, &password_env)?;

        let site = args
            .site
            .clone()
            .or(fc.site)
            .ok_or_else(|| anyhow::anyhow!("--site (or `site` in config) is required"))?;
        let redis_raw = args
            .redis
            .clone()
            .or(fc.redis)
            .ok_or_else(|| anyhow::anyhow!("--redis (or `redis` in config) is required"))?;

        let local = RedisEndpoint::parse(&redis_raw, &password_env)?;

        let tls = TlsFiles {
            ca_path: cli.tls_ca.clone().or(fc.tls_ca),
            cert_path: cli.tls_cert.clone().or(fc.tls_cert),
            key_path: cli.tls_key.clone().or(fc.tls_key),
        };

        Ok(Self {
            site,
            local,
            cluster: args.cluster || fc.cluster.unwrap_or(false),
            peers: live.peers.unwrap_or_default(),
            peer_cluster: args.peer_cluster || fc.peer_cluster.unwrap_or(false),
            listen: args.listen.clone().or(fc.listen),
            listen_tls: args.listen_tls || fc.listen_tls.unwrap_or(false),
            mq_listen: if !args.mq_listen.is_empty() {
                args.mq_listen.clone()
            } else {
                fc.mq_listen.unwrap_or_default()
            },
            metrics_listen: args.metrics_listen.clone().or(fc.metrics_listen),
            checkpoint_path: args.checkpoint_path.clone().or(fc.checkpoint_path),
            checkpoint_max_entries: args.checkpoint_max_entries.or(fc.checkpoint_max_entries)
                .unwrap_or(1_000_000).max(1024),
            checkpoint_flush_ms: args.checkpoint_flush_ms.or(fc.checkpoint_flush_ms).unwrap_or(500).max(50),
            checkpoint_ttl_secs: live.checkpoint_ttl_secs,
            max_bytes_per_sec: live.max_bytes_per_sec,
            max_keys_per_sec: live.max_keys_per_sec,
            otlp_endpoint: cli.otlp_endpoint.clone().or(fc.otlp_endpoint),
            config_path: cli.config.clone(),
            overrides: args.clone(),
            once_timeout_secs: args.once_timeout_secs,
            password_env,
            events: args.events || fc.events.unwrap_or(false),
            scan_interval: args.scan_interval.or(fc.scan_interval).unwrap_or(5.0),
            scan_count: args.scan_count.or(fc.scan_count).unwrap_or(500).max(1),
            refresh_interval: live.refresh_interval,
            report_interval: args.report_interval.or(fc.report_interval).unwrap_or(60.0),
            once: args.once,
            concurrency: args.concurrency.or(fc.concurrency).unwrap_or(16).max(1),
            batch_size: args.batch_size.or(fc.batch_size).unwrap_or(128).max(1),
            coalesce_ms: args.coalesce_ms.or(fc.coalesce_ms).unwrap_or(50),
            queue_capacity: args.queue_capacity.or(fc.queue_capacity).unwrap_or(65_536).max(64),
            compress: args.compress.or(fc.compress).unwrap_or(true),
            tls,
        })
    }

    /// Re-read the TOML config file referenced by `--config` for SIGHUP hot-reload.
    pub fn reload_from_config_file(&self) -> Result<ReloadSnapshot> {
        let path = self
            .config_path
            .as_deref()
            .ok_or_else(|| anyhow::anyhow!("SIGHUP reload requires starting with --config <file>"))?;
        let text = std::fs::read_to_string(path)
            .with_context(|| format!("failed to read config file {}", path.display()))?;
        let fc: FileConfig = toml::from_str(&text)
            .with_context(|| format!("failed to parse TOML config {}", path.display()))?;

        ReloadSnapshot::resolve(&self.overrides, &fc, &self.password_env)
    }
}

impl ReloadSnapshot {
    fn resolve(args: &RunArgs, fc: &FileConfig, password_env: &str) -> Result<Self> {
        let specs = if args.peer.is_empty() {
            fc.peers.as_deref()
        } else {
            Some(args.peer.as_slice())
        };
        let mut sites = std::collections::HashSet::new();
        let mut peers = Vec::new();
        for spec in specs.unwrap_or_default() {
            let peer = parse_peer_spec(spec, password_env)?;
            if !sites.insert(peer.site.clone()) {
                bail!("duplicate peer name '{}'", peer.site);
            }
            peers.push(peer);
        }
        Ok(Self {
            peers: specs.map(|_| peers),
            max_bytes_per_sec: args.max_bytes_per_sec.or(fc.max_bytes_per_sec).unwrap_or(0),
            max_keys_per_sec: args.max_keys_per_sec.or(fc.max_keys_per_sec).unwrap_or(0),
            checkpoint_ttl_secs: args.checkpoint_ttl_secs.or(fc.checkpoint_ttl_secs).unwrap_or(0),
            refresh_interval: args.refresh_interval.or(fc.refresh_interval).unwrap_or(60.0),
        })
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn explicit_cli_defaults_and_zero_survive_reload() {
        let tmp = tempfile::tempdir().unwrap();
        let path = tmp.path().join("run.toml");
        std::fs::write(&path, "batch_size=10\ncompress=true\nmax_keys_per_sec=55\nrefresh_interval=5.0").unwrap();
        let cli = Cli::parse_from([
            "test", "--config", path.to_str().unwrap(), "run", "--site", "a",
            "--redis", "redis://localhost", "--peer", "b=redis://remote",
            "--batch-size", "128", "--compress", "false", "--max-keys-per-sec", "0",
            "--max-bytes-per-sec", "10", "--checkpoint-ttl-secs", "15", "--refresh-interval", "60",
        ]);
        let Command::Run(args) = &cli.command else { unreachable!() };
        let cfg = ResolvedRunConfig::from_cli(&cli, args).unwrap();
        assert_eq!(cfg.batch_size, 128);
        assert!(!cfg.compress);
        assert_eq!(cfg.max_keys_per_sec, 0);
        for file in ["", "peers=[]\nmax_keys_per_sec=77\ncheckpoint_ttl_secs=1"] {
            std::fs::write(&path, file).unwrap();
            let live = cfg.reload_from_config_file().unwrap();
            assert_eq!(live.peers.unwrap()[0].site, "b");
            assert_eq!(live.max_keys_per_sec, 0);
            assert_eq!(live.max_bytes_per_sec, 10);
            assert_eq!(live.checkpoint_ttl_secs, 15);
            assert_eq!(live.refresh_interval, 60.0);
        }
    }

    #[test]
    fn distinguishes_omitted_peers_from_an_explicit_empty_list() {
        let cli = Cli::parse_from(["test", "run"]);
        let Command::Run(args) = &cli.command else { unreachable!() };
        let resolve = |file| ReloadSnapshot::resolve(args, &toml::from_str(file).unwrap(), "").unwrap();
        assert!(resolve("").peers.is_none());
        assert!(resolve("peers = []").peers.unwrap().is_empty());
        assert!(parse_peer_spec("b\0kafka=redis://remote", "").is_err());
    }

    #[test]
    fn rejects_password_in_url() {
        let err = RedisEndpoint::parse("redis://user:secret@127.0.0.1:6379/0", "CRDT_SYNCER_PASSWORD")
            .unwrap_err();
        assert!(err.to_string().contains("CRDT_SYNCER_PASSWORD"));
    }

    #[test]
    fn parses_rediss_and_db() {
        let ep = RedisEndpoint::parse("rediss://syncer@10.0.0.5:6380/2", "NON_EXISTENT_ENV_XYZ")
            .unwrap();
        assert!(ep.tls);
        assert_eq!(ep.host, "10.0.0.5");
        assert_eq!(ep.port, 6380);
        assert_eq!(ep.user.as_deref(), Some("syncer"));
        assert_eq!(ep.db, 2);

        let ep6 = RedisEndpoint::parse("redis://[::1]:6381/0", "NON_EXISTENT_ENV_XYZ").unwrap();
        assert_eq!(ep6.host, "::1");
        assert_eq!(ep6.port, 6381);
    }

    #[test]
    fn checkpoint_identity_tracks_the_destination_without_persisting_its_url() {
        let id = |url: &str, cluster| {
            parse_peer_spec(&format!("b={url}"), "").unwrap().checkpoint_id(cluster)
        };
        for (first, second) in [
            ("redis://one/0", "redis://two/0"),
            ("redis://one/0", "redis://one/1"),
            ("https://one/a", "https://one/b"),
            ("nats://one/a", "nats://one/b"),
            ("kafka://one/t", "kafka://two/t"),
            ("kafka://one/t?source=a", "kafka://one/t?source=b"),
        ] {
            let key = id(first, false);
            assert_eq!(key, id(first, false));
            assert_ne!(key, id(second, false));
            assert!(key.starts_with("b\0v2:"));
            assert!(!key.contains("one"));
        }
        assert_ne!(id("redis://one", false), id("redis://one", true));
    }

    #[test]
    fn parses_peer_specs() {
        let p1 = parse_peer_spec("dc2=redis://10.0.2.10:6379", "").unwrap();
        assert_eq!(p1.site, "dc2");
        assert!(matches!(p1.kind, PeerKind::Direct(_)));

        let p2 = parse_peer_spec("dc3=https://10.0.3.10:8443/", "").unwrap();
        assert_eq!(p2.site, "dc3");
        match p2.kind {
            PeerKind::Http(u) => assert_eq!(u, "https://10.0.3.10:8443"),
            _ => panic!("expected http"),
        }
    }
}
