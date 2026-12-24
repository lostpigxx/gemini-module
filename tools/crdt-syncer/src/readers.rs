//! Reconcile long-lived readers with a topology snapshot without disturbing
//! healthy siblings. The owner drops the JoinSet on shutdown or cancellation.

use std::collections::{HashMap, HashSet};
use std::future::Future;
use std::hash::Hash;
use std::time::Duration;

use tokio::task::{AbortHandle, JoinSet};
use tracing::warn;

pub struct Readers<K> {
    active: HashMap<K, AbortHandle>,
    tasks: JoinSet<()>,
}

impl<K: Eq + Hash> Readers<K> {
    pub fn new() -> Self {
        Self { active: HashMap::new(), tasks: JoinSet::new() }
    }

    /// Call periodically, even when the topology is unchanged. An exited
    /// reader reclaims just its own slot on the next tick.
    pub fn reconcile<F, Fut>(&mut self, keys: impl IntoIterator<Item = K>, start: F)
    where
        F: Fn(&K) -> Fut,
        Fut: Future<Output = ()> + Send + 'static,
    {
        while let Some(result) = self.tasks.try_join_next() {
            if let Err(e) = result {
                if !e.is_cancelled() {
                    warn!(error = %e, "reader failed");
                }
            }
        }
        let mut missing: HashSet<_> = keys.into_iter().collect();
        self.active.retain(|key, handle| {
            if handle.is_finished() {
                return false;
            }
            if missing.remove(key) {
                return true;
            }
            handle.abort();
            false
        });
        for key in missing {
            let handle = self.tasks.spawn(start(&key));
            self.active.insert(key, handle);
        }
    }

    /// Readers observe the same shutdown signal. Allow pending acknowledgements
    /// to finish before aborting any blocked network requests.
    pub async fn drain(&mut self) {
        let _ = tokio::time::timeout(Duration::from_secs(2), async {
            while self.tasks.join_next().await.is_some() {}
        }).await;
        self.tasks.shutdown().await;
        self.active.clear();
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[tokio::test]
    async fn restart_only_exited_readers_and_reconcile_growth_and_removal() {
        let mut readers = Readers::new();
        readers.reconcile([0, 1], |&key| async move {
            if key == 0 {
                std::future::pending::<()>().await;
            }
        });
        let first = readers.active[&0].id();
        let second = readers.active[&1].id();
        let exited = tokio::time::timeout(Duration::from_secs(1), readers.tasks.join_next())
            .await.unwrap().unwrap();
        assert!(exited.is_ok());
        readers.reconcile([0, 1, 2], |_| std::future::pending());
        assert_eq!(readers.active[&0].id(), first);
        assert_ne!(readers.active[&1].id(), second);
        let third = readers.active[&2].id();
        readers.reconcile([0, 2], |_| -> std::future::Pending<()> { panic!("healthy reader restarted") });
        assert_eq!(readers.active.len(), 2);
        assert_eq!(readers.active[&0].id(), first);
        assert_eq!(readers.active[&2].id(), third);
        readers.tasks.shutdown().await;
    }
}
