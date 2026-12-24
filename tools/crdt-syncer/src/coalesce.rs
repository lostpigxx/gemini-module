//! Bounded hot-key coalescer with time-window deduplication and batch draining.

use std::collections::{HashSet, VecDeque};
use std::sync::Arc;
use std::time::Duration;

use parking_lot::Mutex;
use tokio::sync::Notify;

struct Inner {
    queue: VecDeque<Vec<u8>>,
    present: HashSet<Vec<u8>>,
    closed: bool,
}

/// Deduplicates dirty keys per peer, coalescing rapid mutations on hot keys into batches.
#[derive(Clone)]
pub struct KeyCoalescer {
    inner: Arc<Mutex<Inner>>,
    notify: Arc<Notify>,
    capacity: usize,
}

impl KeyCoalescer {
    pub fn new(capacity: usize) -> Self {
        Self {
            inner: Arc::new(Mutex::new(Inner {
                queue: VecDeque::with_capacity(capacity.min(4096)),
                present: HashSet::with_capacity(capacity.min(4096)),
                closed: false,
            })),
            notify: Arc::new(Notify::new()),
            capacity: capacity.max(1),
        }
    }

    /// Push a single dirty key. Returns `true` if newly enqueued, `false` if deduplicated or full.
    pub fn push(&self, key: Vec<u8>) -> bool {
        let mut g = self.inner.lock();
        if g.closed || g.present.contains(&key) {
            return false;
        }
        if g.queue.len() >= self.capacity {
            // Bounded backpressure: periodic full SCAN will pick up any dropped event key.
            return false;
        }
        g.present.insert(key.clone());
        g.queue.push_back(key);
        drop(g);
        self.notify.notify_one();
        true
    }

    /// Push a batch of keys (e.g. from a SCAN page). Returns count newly enqueued.
    pub fn push_batch(&self, keys: Vec<Vec<u8>>) -> usize {
        let mut g = self.inner.lock();
        if g.closed {
            return 0;
        }
        let mut added = 0;
        for key in keys {
            if g.present.contains(&key) {
                continue;
            }
            if g.queue.len() >= self.capacity {
                break;
            }
            g.present.insert(key.clone());
            g.queue.push_back(key);
            added += 1;
        }
        drop(g);
        if added > 0 {
            self.notify.notify_one();
        }
        added
    }

    pub fn len(&self) -> usize {
        self.inner.lock().queue.len()
    }

    pub fn is_empty(&self) -> bool {
        self.len() == 0
    }

    pub fn close(&self) {
        self.inner.lock().closed = true;
        self.notify.notify_waiters();
    }

    fn drain_now(&self, max_batch: usize) -> (Vec<Vec<u8>>, bool) {
        let mut g = self.inner.lock();
        let n = g.queue.len().min(max_batch);
        let mut batch = Vec::with_capacity(n);
        for _ in 0..n {
            if let Some(k) = g.queue.pop_front() {
                g.present.remove(&k);
                batch.push(k);
            }
        }
        (batch, g.closed)
    }

    /// Wait until at least one key is available, optionally coalesce for `coalesce_window`
    /// (unless `max_batch` is already reached), then drain up to `max_batch` keys.
    ///
    /// Returns `None` when closed and empty.
    pub async fn next_batch(&self, max_batch: usize, coalesce_window: Duration) -> Option<Vec<u8_key>> {
        enum Action {
            DrainNow,
            WaitCoalesce,
            WaitNotify,
            Closed,
        }
        loop {
            let action = {
                let g = self.inner.lock();
                if g.queue.len() >= max_batch || (g.closed && !g.queue.is_empty()) {
                    Action::DrainNow
                } else if g.closed {
                    Action::Closed
                } else if !g.queue.is_empty() {
                    if coalesce_window.is_zero() {
                        Action::DrainNow
                    } else {
                        Action::WaitCoalesce
                    }
                } else {
                    Action::WaitNotify
                }
            };

            match action {
                Action::Closed => return None,
                Action::WaitNotify => {
                    self.notify.notified().await;
                }
                Action::WaitCoalesce => {
                    tokio::time::sleep(coalesce_window).await;
                    let (batch, closed) = self.drain_now(max_batch);
                    if !batch.is_empty() {
                        return Some(batch);
                    }
                    if closed {
                        return None;
                    }
                }
                Action::DrainNow => {
                    let (batch, closed) = self.drain_now(max_batch);
                    if !batch.is_empty() {
                        return Some(batch);
                    }
                    if closed {
                        return None;
                    }
                }
            }
        }
    }
}

#[allow(non_camel_case_types)]
type u8_key = Vec<u8>;

#[cfg(test)]
mod tests {
    use super::*;

    #[tokio::test]
    async fn deduplicates_hot_keys_and_drains_batches() {
        let c = KeyCoalescer::new(100);
        assert!(c.push(b"k1".to_vec()));
        assert!(!c.push(b"k1".to_vec()));
        assert!(c.push(b"k2".to_vec()));
        assert_eq!(c.len(), 2);

        let b = c.next_batch(10, Duration::from_millis(5)).await.unwrap();
        assert_eq!(b, vec![b"k1".to_vec(), b"k2".to_vec()]);
        assert_eq!(c.len(), 0);

        c.close();
        assert!(c.next_batch(10, Duration::from_millis(5)).await.is_none());
    }

    #[test]
    fn enforces_capacity_bound() {
        let c = KeyCoalescer::new(2);
        assert!(c.push(b"a".to_vec()));
        assert!(c.push(b"b".to_vec()));
        assert!(!c.push(b"c".to_vec()));
        assert_eq!(c.len(), 2);
    }
}
