//! Async token-bucket rate limiter for per-peer bandwidth (bytes/sec) and throughput (keys/sec).
//!
//! Supports bypass when disabled (`rate == 0`) and live rate updates via
//! SIGHUP config hot-reload without interrupting inflight sync batches.

use std::sync::Arc;
use std::time::Duration;
use tokio::sync::{Mutex as AsyncMutex, Notify};
use tokio::time::Instant;

use parking_lot::Mutex;

struct BucketState {
    rate_per_sec: f64,
    capacity: f64,
    tokens: f64,
    last_refill: Instant,
}

/// Thread-safe async token bucket with dynamic rate reconfiguration.
#[derive(Clone)]
pub struct TokenBucket {
    state: Arc<Mutex<BucketState>>,
    turn: Arc<AsyncMutex<()>>,
    changed: Arc<Notify>,
}

impl TokenBucket {
    /// Create a token bucket allowing `rate_per_sec` units per second (`0` = unlimited).
    pub fn new(rate_per_sec: u64) -> Self {
        let rate = rate_per_sec as f64;
        Self {
            turn: Arc::new(AsyncMutex::new(())),
            changed: Arc::new(Notify::new()),
            state: Arc::new(Mutex::new(BucketState {
                rate_per_sec: rate,
                capacity: rate,
                tokens: rate,
                last_refill: Instant::now(),
            })),
        }
    }

    /// Dynamically update the rate limit (used by SIGHUP hot-reload).
    pub fn set_rate(&self, rate_per_sec: u64) {
        let mut g = self.state.lock();
        let now = Instant::now();
        Self::refill_locked(&mut g, now);
        let rate = rate_per_sec as f64;
        if g.rate_per_sec == rate {
            return;
        }
        if g.rate_per_sec == 0.0 {
            g.tokens = rate;
        }
        g.last_refill = now;
        g.rate_per_sec = rate;
        g.capacity = rate;
        if g.tokens > g.capacity {
            g.tokens = g.capacity;
        }
        drop(g);
        self.changed.notify_waiters();
    }

    #[cfg(test)]
    pub fn rate_per_sec(&self) -> u64 {
        self.state.lock().rate_per_sec as u64
    }

    fn refill_locked(g: &mut BucketState, now: Instant) {
        if g.rate_per_sec <= 0.0 {
            return;
        }
        let elapsed = now.saturating_duration_since(g.last_refill).as_secs_f64();
        if elapsed > 0.0 {
            g.tokens = (g.tokens + elapsed * g.rate_per_sec).min(g.capacity);
            g.last_refill = now;
        }
    }

    /// Charge an entire batch, in capacity-sized installments. Serialize waiters
    /// so competing batches cannot spend the same refill or starve a large batch.
    pub async fn acquire(&self, amount: u64) -> Duration {
        if amount == 0 || self.state.lock().rate_per_sec == 0.0 {
            return Duration::ZERO;
        }
        let started = Instant::now();
        let mut waited = false;
        let _turn = match self.turn.try_lock() {
            Ok(guard) => guard,
            Err(_) => {
                waited = true;
                self.turn.lock().await
            }
        };
        let mut remaining = amount as f64;
        loop {
            let changed = self.changed.notified();
            let delay = {
                let mut g = self.state.lock();
                if g.rate_per_sec == 0.0 {
                    break;
                }
                Self::refill_locked(&mut g, Instant::now());
                let spent = remaining.min(g.tokens);
                remaining -= spent;
                g.tokens -= spent;
                if remaining == 0.0 {
                    break;
                }
                Duration::from_secs_f64(remaining.min(g.capacity) / g.rate_per_sec)
            };
            waited = true;
            tokio::select! {
                _ = tokio::time::sleep(delay) => {}
                _ = changed => {}
            }
        }
        if waited { started.elapsed() } else { Duration::ZERO }
    }
}

/// Pair of per-peer rate limiters: outbound keys/sec and outbound bytes/sec.
#[derive(Clone)]
pub struct PeerRateLimiter {
    pub keys: TokenBucket,
    pub bytes: TokenBucket,
}

impl PeerRateLimiter {
    pub fn new(max_keys_per_sec: u64, max_bytes_per_sec: u64) -> Self {
        Self {
            keys: TokenBucket::new(max_keys_per_sec),
            bytes: TokenBucket::new(max_bytes_per_sec),
        }
    }

    pub fn update(&self, max_keys_per_sec: u64, max_bytes_per_sec: u64) {
        self.keys.set_rate(max_keys_per_sec);
        self.bytes.set_rate(max_bytes_per_sec);
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[tokio::test(start_paused = true)]
    async fn large_concurrent_batches_pay_the_full_cost() {
        let bucket = TokenBucket::new(2);
        let start = Instant::now();
        tokio::join!(bucket.acquire(16), bucket.acquire(8));
        assert!(start.elapsed() >= Duration::from_secs(11));

        let future = bucket.acquire(1_000_000);
        let disable = async {
            tokio::time::sleep(Duration::from_millis(50)).await;
            bucket.set_rate(0);
        };
        let (elapsed, ()) = tokio::join!(future, disable);
        assert!(elapsed < Duration::from_millis(100));
    }

    #[tokio::test]
    async fn unlimited_bucket_does_not_wait() {
        let b = TokenBucket::new(0);
        let waited = b.acquire(1_000_000).await;
        assert_eq!(waited, Duration::ZERO);
    }

    #[tokio::test]
    async fn enforces_rate_and_supports_live_update() {
        let b = TokenBucket::new(100);
        // Initial burst of 100 is immediate.
        assert_eq!(b.acquire(100).await, Duration::ZERO);
        // Next 25 tokens should wait ~0.25s.
        let t0 = Instant::now();
        let waited = b.acquire(25).await;
        assert!(waited >= Duration::from_millis(180));
        assert!(t0.elapsed() >= Duration::from_millis(180));

        // Disabling live via set_rate(0) immediately unblocks.
        b.set_rate(0);
        assert_eq!(b.rate_per_sec(), 0);
        assert_eq!(b.acquire(500).await, Duration::ZERO);
    }
}
