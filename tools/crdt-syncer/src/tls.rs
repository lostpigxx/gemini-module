//! Shared rustls TLS / mTLS configuration helpers for Valkey and HTTP transports.

use std::fs::File;
use std::io::BufReader;
use std::path::Path;
use std::sync::Arc;

use anyhow::{Context, Result};
use rustls::pki_types::{CertificateDer, PrivateKeyDer};
use rustls::server::WebPkiClientVerifier;
use rustls::{ClientConfig, RootCertStore, ServerConfig};

#[derive(Debug, Clone, Default)]
pub struct TlsFiles {
    pub ca_path: Option<String>,
    pub cert_path: Option<String>,
    pub key_path: Option<String>,
}

impl TlsFiles {
    pub fn is_configured(&self) -> bool {
        self.ca_path.is_some() || self.cert_path.is_some() || self.key_path.is_some()
    }
}

fn load_certs(path: &Path) -> Result<Vec<CertificateDer<'static>>> {
    let file = File::open(path).with_context(|| format!("failed to open certificate file {}", path.display()))?;
    let mut reader = BufReader::new(file);
    let certs = rustls_pemfile::certs(&mut reader)
        .collect::<std::result::Result<Vec<_>, _>>()
        .with_context(|| format!("failed to parse PEM certificates in {}", path.display()))?;
    if certs.is_empty() {
        anyhow::bail!("no PEM certificates found in {}", path.display());
    }
    Ok(certs)
}

fn load_private_key(path: &Path) -> Result<PrivateKeyDer<'static>> {
    let file = File::open(path).with_context(|| format!("failed to open private key file {}", path.display()))?;
    let mut reader = BufReader::new(file);
    rustls_pemfile::private_key(&mut reader)
        .with_context(|| format!("failed to parse private key in {}", path.display()))?
        .ok_or_else(|| anyhow::anyhow!("no private key found in {}", path.display()))
}

fn build_root_store(ca_path: Option<&str>) -> Result<RootCertStore> {
    let mut roots = RootCertStore::empty();
    if let Some(path) = ca_path {
        let certs = load_certs(Path::new(path))?;
        for cert in certs {
            roots.add(cert).context("failed to add CA certificate to root store")?;
        }
    } else {
        roots.extend(webpki_roots::TLS_SERVER_ROOTS.iter().cloned());
    }
    Ok(roots)
}

/// Build a rustls `ClientConfig` supporting optional custom CA and mTLS client identity.
pub fn build_client_config(files: &TlsFiles) -> Result<Arc<ClientConfig>> {
    let provider = Arc::new(rustls::crypto::aws_lc_rs::default_provider());
    let roots = build_root_store(files.ca_path.as_deref())?;
    let builder = ClientConfig::builder_with_provider(provider)
        .with_safe_default_protocol_versions()
        .context("failed to select TLS protocol versions")?
        .with_root_certificates(roots);
    let cfg = match (&files.cert_path, &files.key_path) {
        (Some(cert), Some(key)) => {
            let certs = load_certs(Path::new(cert))?;
            let key = load_private_key(Path::new(key))?;
            builder
                .with_client_auth_cert(certs, key)
                .context("failed to configure mTLS client certificate")?
        }
        (None, None) => builder.with_no_client_auth(),
        _ => anyhow::bail!("both --tls-cert and --tls-key must be specified together"),
    };
    Ok(Arc::new(cfg))
}

/// Build a rustls `ServerConfig` for HTTPS/mTLS receiver (supports HTTP/2 + HTTP/1.1 ALPN).
pub fn build_server_config(files: &TlsFiles) -> Result<Arc<ServerConfig>> {
    let cert_path = files
        .cert_path
        .as_deref()
        .ok_or_else(|| anyhow::anyhow!("TLS server requires --tls-cert"))?;
    let key_path = files
        .key_path
        .as_deref()
        .ok_or_else(|| anyhow::anyhow!("TLS server requires --tls-key"))?;

    let certs = load_certs(Path::new(cert_path))?;
    let key = load_private_key(Path::new(key_path))?;

    let provider = Arc::new(rustls::crypto::aws_lc_rs::default_provider());
    let mut cfg = if let Some(ca_path) = files.ca_path.as_deref() {
        let roots = build_root_store(Some(ca_path))?;
        let verifier = WebPkiClientVerifier::builder_with_provider(Arc::new(roots), provider.clone())
            .build()
            .context("failed to build mTLS client verifier")?;
        ServerConfig::builder_with_provider(provider)
            .with_safe_default_protocol_versions()
            .context("failed to select TLS protocol versions")?
            .with_client_cert_verifier(verifier)
            .with_single_cert(certs, key)
            .context("failed to configure TLS server cert")?
    } else {
        ServerConfig::builder_with_provider(provider)
            .with_safe_default_protocol_versions()
            .context("failed to select TLS protocol versions")?
            .with_no_client_auth()
            .with_single_cert(certs, key)
            .context("failed to configure TLS server cert")?
    };

    cfg.alpn_protocols = vec![b"h2".to_vec(), b"http/1.1".to_vec()];
    Ok(Arc::new(cfg))
}

/// Build a `reqwest::Client` configured with HTTP/2, rustls, optional custom CA and mTLS.
pub fn build_reqwest_client(files: &TlsFiles, timeout_secs: u64) -> Result<reqwest::Client> {
    let mut builder = reqwest::Client::builder()
        .timeout(std::time::Duration::from_secs(timeout_secs))
        .pool_idle_timeout(std::time::Duration::from_secs(90))
        .pool_max_idle_per_host(16);

    if files.is_configured() {
        let mut tls = (*build_client_config(files)?).clone();
        tls.alpn_protocols = vec![b"h2".to_vec(), b"http/1.1".to_vec()];
        builder = builder.use_preconfigured_tls(tls);
    }

    builder.build().context("failed to build HTTP client")
}
