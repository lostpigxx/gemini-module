//! Binary-safe async RESP2 client over plain TCP or rustls TLS/mTLS with true pipelining.

use std::io;
use std::pin::Pin;
use std::sync::Arc;
use std::task::{Context, Poll};
use std::time::Duration;

use rustls::pki_types::ServerName;
use thiserror::Error;
use tokio::io::{AsyncBufReadExt, AsyncRead, AsyncReadExt, AsyncWrite, AsyncWriteExt, BufReader, BufWriter, ReadBuf};
use tokio::net::TcpStream;
use tokio::time::timeout;
use tokio_rustls::client::TlsStream;
use tokio_rustls::TlsConnector;

#[derive(Debug, Error)]
pub enum RespError {
    #[error("{message}")]
    Server { code: String, message: String },
    #[error("I/O error: {0}")]
    Io(#[from] io::Error),
    #[error("connection closed by peer")]
    Closed,
    #[error("connection timed out")]
    Timeout,
    #[error("RESP protocol error: {0}")]
    Protocol(String),
}

impl RespError {
    pub fn server_code(&self) -> Option<&str> {
        match self {
            RespError::Server { code, .. } => Some(code.as_str()),
            _ => None,
        }
    }

    pub fn is_connection_fatal(&self) -> bool {
        !matches!(self, RespError::Server { .. })
    }
}

#[derive(Debug, Clone, PartialEq, Eq)]
pub enum RespValue {
    Simple(String),
    Integer(i64),
    Bulk(Option<Vec<u8>>),
    Array(Option<Vec<RespValue>>),
}

impl RespValue {
    pub fn into_bytes(self) -> Option<Vec<u8>> {
        match self {
            RespValue::Bulk(b) => b,
            RespValue::Simple(s) => Some(s.into_bytes()),
            _ => None,
        }
    }

    pub fn as_bytes(&self) -> Option<&[u8]> {
        match self {
            RespValue::Bulk(Some(b)) => Some(b.as_slice()),
            RespValue::Simple(s) => Some(s.as_bytes()),
            _ => None,
        }
    }

    pub fn as_i64(&self) -> Option<i64> {
        match self {
            RespValue::Integer(n) => Some(*n),
            _ => None,
        }
    }
}

/// Extract the `"context"` field from a `CRDT.MERGE` RESP2 flat key-value array reply.
pub fn extract_merge_context(reply: RespValue) -> Result<Vec<u8>, RespError> {
    let items = match reply {
        RespValue::Array(Some(items)) => items,
        other => {
            return Err(RespError::Protocol(format!(
                "expected array from CRDT.MERGE, got {other:?}"
            )));
        }
    };
    let mut iter = items.into_iter();
    while let (Some(k), Some(v)) = (iter.next(), iter.next()) {
        if k.as_bytes() == Some(b"context") {
            return v
                .into_bytes()
                .ok_or_else(|| RespError::Protocol("CRDT.MERGE context was nil".into()));
        }
    }
    Err(RespError::Protocol(
        "CRDT.MERGE reply missing 'context' field".into(),
    ))
}

enum MaybeTlsStream {
    Plain(TcpStream),
    Tls(Box<TlsStream<TcpStream>>),
}

impl AsyncRead for MaybeTlsStream {
    fn poll_read(
        self: Pin<&mut Self>,
        cx: &mut Context<'_>,
        buf: &mut ReadBuf<'_>,
    ) -> Poll<io::Result<()>> {
        match self.get_mut() {
            MaybeTlsStream::Plain(s) => Pin::new(s).poll_read(cx, buf),
            MaybeTlsStream::Tls(s) => Pin::new(s.as_mut()).poll_read(cx, buf),
        }
    }
}

impl AsyncWrite for MaybeTlsStream {
    fn poll_write(
        self: Pin<&mut Self>,
        cx: &mut Context<'_>,
        buf: &[u8],
    ) -> Poll<io::Result<usize>> {
        match self.get_mut() {
            MaybeTlsStream::Plain(s) => Pin::new(s).poll_write(cx, buf),
            MaybeTlsStream::Tls(s) => Pin::new(s.as_mut()).poll_write(cx, buf),
        }
    }

    fn poll_flush(self: Pin<&mut Self>, cx: &mut Context<'_>) -> Poll<io::Result<()>> {
        match self.get_mut() {
            MaybeTlsStream::Plain(s) => Pin::new(s).poll_flush(cx),
            MaybeTlsStream::Tls(s) => Pin::new(s.as_mut()).poll_flush(cx),
        }
    }

    fn poll_shutdown(self: Pin<&mut Self>, cx: &mut Context<'_>) -> Poll<io::Result<()>> {
        match self.get_mut() {
            MaybeTlsStream::Plain(s) => Pin::new(s).poll_shutdown(cx),
            MaybeTlsStream::Tls(s) => Pin::new(s.as_mut()).poll_shutdown(cx),
        }
    }
}

pub struct RespConn {
    reader: BufReader<tokio::io::ReadHalf<MaybeTlsStream>>,
    writer: BufWriter<tokio::io::WriteHalf<MaybeTlsStream>>,
    io_timeout: Option<Duration>,
}

impl RespConn {
    pub async fn connect(
        host: &str,
        port: u16,
        user: Option<&str>,
        password: Option<&str>,
        db: u32,
        tls: Option<Arc<rustls::ClientConfig>>,
        io_timeout: Option<Duration>,
    ) -> Result<Self, RespError> {
        let connect_dur = io_timeout.unwrap_or(Duration::from_secs(10));
        let tcp = timeout(connect_dur, TcpStream::connect((host, port)))
            .await
            .map_err(|_| RespError::Timeout)??;
        let _ = tcp.set_nodelay(true);

        let stream = if let Some(tls_cfg) = tls {
            let connector = TlsConnector::from(tls_cfg);
            let server_name = ServerName::try_from(host.to_string())
                .map_err(|_| RespError::Protocol(format!("invalid TLS server name: {host}")))?;
            let tls_stream = timeout(connect_dur, connector.connect(server_name, tcp))
                .await
                .map_err(|_| RespError::Timeout)??;
            MaybeTlsStream::Tls(Box::new(tls_stream))
        } else {
            MaybeTlsStream::Plain(tcp)
        };

        let (rd, wr) = tokio::io::split(stream);
        let mut conn = Self {
            reader: BufReader::with_capacity(64 * 1024, rd),
            writer: BufWriter::with_capacity(64 * 1024, wr),
            io_timeout,
        };

        if let Some(pass) = password {
            let cmd: Vec<Vec<u8>> = if let Some(u) = user {
                vec![b"AUTH".to_vec(), u.as_bytes().to_vec(), pass.as_bytes().to_vec()]
            } else {
                vec![b"AUTH".to_vec(), pass.as_bytes().to_vec()]
            };
            conn.execute(&cmd).await?;
        }
        if db > 0 {
            let cmd = vec![b"SELECT".to_vec(), db.to_string().into_bytes()];
            conn.execute(&cmd).await?;
        }
        Ok(conn)
    }

    pub fn set_io_timeout(&mut self, dur: Option<Duration>) {
        self.io_timeout = dur;
    }

    fn encode_cmd(buf: &mut Vec<u8>, args: &[Vec<u8>]) {
        buf.extend_from_slice(format!("*{}\r\n", args.len()).as_bytes());
        for arg in args {
            buf.extend_from_slice(format!("${}\r\n", arg.len()).as_bytes());
            buf.extend_from_slice(arg);
            buf.extend_from_slice(b"\r\n");
        }
    }

    pub async fn execute(&mut self, args: &[Vec<u8>]) -> Result<RespValue, RespError> {
        let mut out = Vec::with_capacity(64 + args.iter().map(|a| a.len() + 12).sum::<usize>());
        Self::encode_cmd(&mut out, args);
        self.write_all_flushed(&out).await?;
        self.read_reply().await
    }

    /// Execute a batch of commands in a single network flush.
    ///
    /// Server-level RESP errors (`-ERR`, `-CRDTSTALE`, `-MOVED`, etc.) are captured per-command
    /// in the returned vector without aborting the pipeline. Transport/protocol errors abort
    /// the whole batch.
    pub async fn execute_pipeline(
        &mut self,
        cmds: &[Vec<Vec<u8>>],
    ) -> Result<Vec<Result<RespValue, RespError>>, RespError> {
        if cmds.is_empty() {
            return Ok(Vec::new());
        }
        let est: usize = cmds
            .iter()
            .map(|c| 16 + c.iter().map(|a| a.len() + 12).sum::<usize>())
            .sum();
        let mut out = Vec::with_capacity(est);
        for cmd in cmds {
            Self::encode_cmd(&mut out, cmd);
        }
        self.write_all_flushed(&out).await?;

        let mut results = Vec::with_capacity(cmds.len());
        for _ in 0..cmds.len() {
            match self.read_reply().await {
                Ok(v) => results.push(Ok(v)),
                Err(e @ RespError::Server { .. }) => results.push(Err(e)),
                Err(fatal) => return Err(fatal),
            }
        }
        Ok(results)
    }

    async fn write_all_flushed(&mut self, data: &[u8]) -> Result<(), RespError> {
        let fut = async {
            self.writer.write_all(data).await?;
            self.writer.flush().await?;
            Ok::<(), io::Error>(())
        };
        match self.io_timeout {
            Some(dur) => timeout(dur, fut).await.map_err(|_| RespError::Timeout)??,
            None => fut.await?,
        }
        Ok(())
    }

    pub async fn read_reply(&mut self) -> Result<RespValue, RespError> {
        match self.io_timeout {
            Some(dur) => timeout(dur, self.read_reply_inner())
                .await
                .map_err(|_| RespError::Timeout)?,
            None => self.read_reply_inner().await,
        }
    }

    fn read_reply_inner<'a>(
        &'a mut self,
    ) -> Pin<Box<dyn std::future::Future<Output = Result<RespValue, RespError>> + Send + 'a>> {
        Box::pin(async move {
            let line = self.read_line().await?;
            if line.is_empty() {
                return Err(RespError::Protocol("empty RESP line".into()));
            }
            let kind = line[0];
            let payload = &line[1..];
            match kind {
                b'+' => Ok(RespValue::Simple(
                    String::from_utf8_lossy(payload).into_owned(),
                )),
                b'-' => {
                    let message = String::from_utf8_lossy(payload).into_owned();
                    let code = message
                        .split_whitespace()
                        .next()
                        .unwrap_or("")
                        .to_string();
                    Err(RespError::Server { code, message })
                }
                b':' => {
                    let s = std::str::from_utf8(payload)
                        .map_err(|_| RespError::Protocol("non-utf8 integer reply".into()))?;
                    let n = s
                        .parse::<i64>()
                        .map_err(|_| RespError::Protocol(format!("invalid integer reply: {s}")))?;
                    Ok(RespValue::Integer(n))
                }
                b'$' => {
                    let s = std::str::from_utf8(payload)
                        .map_err(|_| RespError::Protocol("non-utf8 bulk length".into()))?;
                    let n = s
                        .parse::<i64>()
                        .map_err(|_| RespError::Protocol(format!("invalid bulk length: {s}")))?;
                    if n < 0 {
                        return Ok(RespValue::Bulk(None));
                    }
                    let n = n as usize;
                    let mut buf = vec![0u8; n + 2];
                    self.reader.read_exact(&mut buf).await.map_err(|e| {
                        if e.kind() == io::ErrorKind::UnexpectedEof {
                            RespError::Closed
                        } else {
                            RespError::Io(e)
                        }
                    })?;
                    buf.truncate(n);
                    Ok(RespValue::Bulk(Some(buf)))
                }
                b'*' => {
                    let s = std::str::from_utf8(payload)
                        .map_err(|_| RespError::Protocol("non-utf8 array length".into()))?;
                    let n = s
                        .parse::<i64>()
                        .map_err(|_| RespError::Protocol(format!("invalid array length: {s}")))?;
                    if n < 0 {
                        return Ok(RespValue::Array(None));
                    }
                    let mut items = Vec::with_capacity((n as usize).min(4096));
                    for _ in 0..n {
                        items.push(self.read_reply_inner().await?);
                    }
                    Ok(RespValue::Array(Some(items)))
                }
                other => Err(RespError::Protocol(format!(
                    "unexpected RESP reply prefix: 0x{other:02x}"
                ))),
            }
        })
    }

    async fn read_line(&mut self) -> Result<Vec<u8>, RespError> {
        let mut line = Vec::with_capacity(64);
        loop {
            let n = self.reader.read_until(b'\n', &mut line).await?;
            if n == 0 {
                return Err(RespError::Closed);
            }
            if line.ends_with(b"\r\n") {
                line.truncate(line.len() - 2);
                return Ok(line);
            }
        }
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn extracts_context_from_merge_reply() {
        let reply = RespValue::Array(Some(vec![
            RespValue::Bulk(Some(b"changed".to_vec())),
            RespValue::Integer(1),
            RespValue::Bulk(Some(b"context".to_vec())),
            RespValue::Bulk(Some(b"GMCD\x02\x02\x00\x00".to_vec())),
        ]));
        assert_eq!(
            extract_merge_context(reply).unwrap(),
            b"GMCD\x02\x02\x00\x00".to_vec()
        );
    }
}
