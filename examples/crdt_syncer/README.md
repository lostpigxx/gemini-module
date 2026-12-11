# crdt_syncer

Example cross-site syncer for [`gemini-crdt`](../../modules/gemini-crdt/README.md) keys. One file, Python 3.9+
standard library only.

One syncer runs per site. It finds CRDT keys on the local primary and pushes each key to every remote site:

```text
local_ctx = CRDT.CONTEXT key                       (local)
delta     = CRDT.DELTA key [CONTEXT remote_ctx]    (local)
new_ctx   = CRDT.MERGE key delta                   (remote, directly or through HTTP)
```

The context returned by the remote merge is cached per key and peer, so later pushes carry only what the remote
site lacks. Merges are idempotent; the transport needs at-least-once delivery only.

## Usage

```bash
# Site dc1: direct connection to dc2, HTTP to dc3, keyspace events for low latency.
export CRDT_SYNCER_PASSWORD=...        # optional; never passed on the command line
python3 crdt_syncer.py run --site dc1 --redis redis://127.0.0.1:6379 \
    --peer dc2=redis://10.0.2.10:6379 --peer dc3=http://10.0.3.10:8080 --events

# Site dc3: receive HTTP pushes and push its own keys.
python3 crdt_syncer.py run --site dc3 --redis redis://127.0.0.1:6379 --listen 0.0.0.0:8080 \
    --peer dc1=redis://10.0.1.10:6379 --peer dc2=redis://10.0.2.10:6379 --events

# Decommissioned site: collect the tombstones that wait for it, on all remaining sites.
python3 crdt_syncer.py gc-floor --redis redis://dc1:6379 --redis redis://dc2:6379 --all
```

| Option | Meaning |
|---|---|
| `--redis URL` | Local primary, `redis://[user@]host:port[/db]`. Passwords in the URL are rejected; the password is read from the variable named by `--password-env` (default `CRDT_SYNCER_PASSWORD`). |
| `--cluster` / `--peer-cluster` | The local site / the direct peers are Redis or Valkey clusters (routing with `CLUSTER SLOTS`, `MOVED` and `ASK`). |
| `--peer SITE=URL` | Remote site; `redis://` merges directly on the remote primary, `http://` posts to a remote receiver. |
| `--listen HOST:PORT` | Also run the HTTP receiver (`POST /v1/merge?key=<base64>`). |
| `--events` | Subscribe to `__keyevent@<db>__:crdt.*` in addition to the periodic `SCAN ... TYPE GmCRDT---`. |
| `--scan-interval`, `--refresh-interval` | Seconds between full scans, and before a key whose local context has not changed is pushed again. |
| `--once N` | Exit after N full passes (for scripts and tests). |

## Behaviour

- **Stale base.** When the remote site returns `CRDTSTALE` (for example after the key was deleted and re-created
  there), the syncer fetches the remote context and retries, up to three times per push.
- **Key binding.** `CRDTKEY` from either side means the key was renamed, copied or restored under another name. The
  key is reported and skipped until its local context changes or the refresh interval passes.
- **Failures.** Connection errors back off exponentially per peer; the syncer reconnects to the local primary and
  re-subscribes to keyspace events after restarts and failovers.
- **HTTP receiver.** Replies `200` with the new context, `409` with the current context on `CRDTSTALE`, `423` on
  `CRDTKEY` and `503` while the local server is loading or unreachable.
- **Message queues.** `BroadcastTransport` documents a layout for Kafka or NATS; it is not implemented here.

## Access control

On Valkey 9 the syncer user can be restricted to the synchronization category:

```text
ACL SETUSER crdt-syncer on >syncer-password -@all +@crdt-sync +scan +ping +psubscribe +cluster|slots &__keyevent@0__:crdt.* ~*
```

On Redis 7.2 grant `+crdt.context +crdt.delta +crdt.merge +crdt.gc` instead of `+@crdt-sync`.

## Tests

`ci/crdt_cluster_test.py` (cluster routing and convergence) and `ci/crdt_soak_test.py` (three sites, concurrent
writers, AOF rewrites, restarts and a failover, with the syncer running as subprocesses) exercise this example.
