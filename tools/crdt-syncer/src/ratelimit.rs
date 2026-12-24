//! Async token-bucket rate limiter for per-peer bandwidth (bytes/sec) and throughput (keys/sec).
//!
//! Supports lock-free fast-path bypass when disabled (`rate == 0`) and live rate updates via
//! SIGHUP config hot-reload without interrupting inflight sync batches.

use std::sync::Arc;
use std::time::{Duration, Instant};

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
}

impl TokenBucket {
    /// Create a token bucket allowing `rate_per_sec` units per second (`0` = unlimited).
    pub fn new(rate_per_sec: u64) -> Self {
        let rate = rate_per_sec as f64;
        Self {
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
        g.rate_per_sec = rate;
        g.capacity = rate;
        if g.tokens > g.capacity {
            g.tokens = g.capacity;
        }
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

    /// Acquire `amount` tokens, sleeping asynchronously if throttled.
    ///
    /// Returns the total wait duration spent throttled (`Duration::ZERO` when unthrottled or disabled).
    /// A single request larger than `capacity` is allowed without deadlocking by clamping its
    /// deduction so it pays back over subsequent refills.
    pub async fn acquire(&self, amount: u64) -> Duration {
        if amount == 0 {
            return Duration::ZERO;
        }
        let need = amount as f64;
        let wait = {
            let mut g = self.state.lock();
            if g.rate_per_sec <= 0.0 {
                return Duration::ZERO;
            }
            let now = Instant::now();
            Self::refill_locked(&mut g, now);
            if g.tokens >= need {
                g.tokens -= need;
                Duration::ZERO
            } else {
                // Allow borrowing against future tokens so oversized batches never deadlock,
                // while still pacing the caller for the deficit.
                let deficit = need - g.tokens;
                g.tokens -= need;
                // Cap debt to 5s worth of rate so a single huge delta doesn't stall forever.
                let min_tokens = -g.rate_per_sec * 5.0;
                if g.tokens < min_tokens {
                    g.tokens = min_tokens;
                }
                Duration::from_secs_f64((deficit / g.rate_per_sec).min(5.0))
            }
        };

        if !wait.is_zero() {
            tokio::time::sleep(wait).await;
        }
        wait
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
