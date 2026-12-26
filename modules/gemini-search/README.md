# gemini-search (`gemini_search.so`)

Clean-room full-text, vector, and hybrid search engine (`gemini_search.so`, `GeminiSearch`) for **Valkey 9.1.5+**, indexing Redis Hash (`ON HASH`) and JSON (`ON JSON`) documents in standalone and Redis Cluster deployments.

## Async Search pipelines

Use **Valkey 9.1.5** on every node, including replicas that can be promoted. Upgrade the server even if you already replaced `gemini_search.so`. On 9.1.0 and 9.1.1 a pipelined request split across reads can remain queued after an earlier blocking command completes. The [upstream fix in 9.1.2](https://github.com/valkey-io/valkey/blob/9.1.2/src/networking.c#L4248-L4269) resumes parsing buffered input.

The [pipeline regression](../../ci/search_p0_regression_test.py) sends 36 searches with 64 keys each, verifies the IDs and order of every reply and checks executor submissions. It also splits a request across reads under a controlled block, for both RESP2 and RESP3.

## Capabilities

- **Field Types**:
  - `TEXT`: BM25 + WAND Top-K pruning, TFIDF / DISMAX / DOCSCORE scoring, English/French/German/Spanish stemming, UTF-8 CJK bigram + custom dictionary FMM segmentation, Double Metaphone phonetic matching.
  - `TAG`: configurable `SEPARATOR` and `CASESENSITIVE`.
  - `NUMERIC`: range queries and pre-parsed `SORTABLE` columns.
  - `VECTOR`: `FLAT` and thread-safe `HNSW` (flattened contiguous Layer 0 adjacency list + direct RDB graph persistence), ARM NEON / AVX2 SIMD kernels, `FLOAT32`/`FLOAT64`/`FLOAT16`/`BFLOAT16`, optional `QUANTIZATION PQ` (4 or 8 bits per subspace) / `SQ8` / 1-bit `BQ` / zero-training 1-bit **`RABITQ`** (3-round FWHT orthogonal rotation + 4-bit asymmetric query bit-plane SIMD) with optional two-stage `RERANK` (`FP16`/`SQ8`) + `OVERSAMPLE`, and selectivity-aware Adaptive Filtered HNSW.
  - `GEO` (0.5° spatial grid) and `GEOSHAPE` (`FLAT`/`SPHERICAL`).
- **Query Engine**: `DIALECT 1/2`, boolean expressions, prefix/suffix/infix/fuzzy/optional terms, synonyms, exact phrase with `SLOP`/`INORDER`, `ismissing(@f)` / `isempty(@f)`, numeric ranges, `GEOFILTER`, KNN (`EF_RUNTIME`, `OVERSAMPLE`, `AS`), `VECTOR_RANGE`, **`FT.HYBRID`** (BM25 + Vector `RRF`/`LINEAR` fusion), `HIGHLIGHT` / `SUMMARIZE`, `SORTBY`, `RETURN AS`, `WITHPAYLOADS`, `WITHSORTKEYS`, `EXPLAINSCORE`.
- **Concurrency & Replication**: per-index `shared_mutex` with non-blocking async query offload (`ValkeyModule_BlockClient`), timer-driven background incremental indexing on `FT.CREATE`, and full Master-Replica `PSYNC` replication.
- **Redis Cluster**: automatic Cluster Bus topology discovery, binary TCP RPC with optional `CLUSTER_AUTH_TOKEN` HMAC-SHA256 mutual auth and inflight quotas, DDL prepare, commit and abort + `aux_save2` persistence & SchemaSync self-healing, distributed `FT.SEARCH` (Query-Then-Fetch + M-way merge), `FT.HYBRID` (global fusion + optional 2-phase BM25 DFS), two-phase Map-Reduce `FT.AGGREGATE` (all 12 reducers + cross-node `FT.CURSOR`), live `MIGRATE` deduplication, and failover handling.

## Commands

FT.INFO reports skipped VECTOR, GEO and GEOSHAPE field values in
`hash_indexing_failures` and breaks them down by type in `field_indexing_failures`.
This includes malformed JSON values, excluding missing paths and nulls. Cluster
coordinators sum the counters across shards. Use matching module versions on all
shards to receive the extended statistics.
Each failed decode during indexing or reindexing counts once. Valid fields
remain searchable. These are local, in-memory counters for the current index
instance. Reloads can recount bad values during an index rebuild.

DIALECT accepts integers 1–4. SLOP accepts 0–1,000,000. SUMMARIZE accepts
1–1,024 fragments and lengths of 1–1,000,000 words. RANDOM_SAMPLE accepts
1–1,000,000 items and QUANTILE accepts finite percentiles from 0 through 1.

### Index Management

For `TEMPORARY <seconds>`, the primary checks the idle time once a second.
Queries on the primary refresh the idle timer. Reads served by replicas do not extend
the primary's deadline. Expiration propagates `FT.DROPINDEX` without `DD` to replicas
and AOF, keeping the underlying document keys. In a cluster the lowest-ID slot-owning primary
decides idle expiry. Expiration pauses during DDL reservations, uncertain slot
ownership or unhealthy serving shards. Schema sync propagates removals, so
visibility on peers is eventual. Promotion restarts the idle interval.

| Command | Flags | Description |
|---|---|---|
| `FT.CREATE index [ON HASH \| JSON] [PREFIX ...] [FILTER expr] [STOPWORDS count ...] [SKIPINITIALSCAN] SCHEMA ...` | `write deny-oom` | Create an index in DB 0. Use `STOPWORDS 0` to disable the default stop list. |
| `FT.ALTER index SCHEMA ADD field ...` | `write deny-oom` | Add new fields to an existing index schema in DB 0. |
| `FT.DROPINDEX index [DD]` | `write` | Drop an index. `DD` requires DB 0 and write access to every indexed key. Use a single ACL selector for `DD`. Cluster-wide `DD` also requires a global write grant because the coordinator cannot check remote keys individually. |
| `FT.INFO index` | `readonly` | Return index schema, attributes, doc/term counts, memory usage (`inverted_sz_mb`, `vector_index_sz_mb`, `doc_table_size_mb`, `total_index_memory_sz_mb`), live stats (`number_of_uses`, `dialect_stats`, `total_indexing_time`), and indexing progress (`indexing`, `percent_indexed`). |
| `FT._LIST` | `readonly` | List all active index names. |
| `FT.ALIASADD alias index` | `write` | Create an alias pointing to an index. |
| `FT.ALIASUPDATE alias index` | `write` | Create or reassign an alias to an index. |
| `FT.ALIASDEL alias` | `write` | Delete an index alias. |
| `FT.TAGVALS index field` | `readonly` | Return all distinct tag values indexed in `field`. |

### Query, Hybrid & Aggregation

| Command | Flags | Description |
|---|---|---|
| `FT.SEARCH index query [NOCONTENT] [VERBATIM] [NOSTOPWORDS] [WITHSCORES] [WITHPAYLOADS] [WITHSORTKEYS] [FILTER ...] [GEOFILTER ...] [INKEYS ...] [INFIELDS ...] [RETURN ...] [SUMMARIZE ...] [HIGHLIGHT ...] [SLOP n] [INORDER] [LANGUAGE lang] [SCORER s] [EXPLAINSCORE] [SORTBY ...] [LIMIT ...] [PARAMS ...] [DIALECT n]` | `readonly` | Execute full-text, numeric, tag, geo, or vector KNN/range queries. |
| `FT.HYBRID index ...` | `readonly` | Combine full-text BM25 and vector search via `RRF` or `LINEAR` fusion (supports 2-phase DFS in Cluster). |
| `FT.AGGREGATE index query [LOAD ...] [GROUPBY ... REDUCE ...] [SORTBY ... MAX n] [APPLY expr AS alias] [LIMIT ...] [FILTER expr] [WITHCURSOR ...] [PARAMS ...] [DIALECT n]` | `readonly` | Run multi-stage aggregation pipelines (12 reducers, `APPLY` expressions, KNN, cursors). |
| `FT.CURSOR READ index cursor [COUNT n]` / `FT.CURSOR DEL index cursor` | `readonly` | Iterate or delete an aggregation cursor (standalone & cross-node Cluster). |
| `FT.EXPLAIN index query [PARAMS nargs name value ...] [DIALECT n]` | `readonly` | Return the parsed query execution plan as a string. |
| `FT.EXPLAINCLI index query [PARAMS nargs name value ...] [DIALECT n]` | `readonly` | Return the query execution plan as an array of lines. |
| `FT.PROFILE index SEARCH \| AGGREGATE [LIMITED] QUERY ...` | `readonly` | Profile query execution time and iterator statistics. |

### Legacy Document Commands

| Command | Flags | Description |
|---|---|---|
| `FT.ADD index doc_id score [REPLACE [PARTIAL]] [PAYLOAD payload] FIELDS field value [...]` | `write deny-oom` | `PARTIAL` preserves omitted fields and payload for manually indexed documents. In standalone mode, IDs matching an index source prefix must be updated with `HSET` or `JSON.SET`. Cluster mode only supports source keys. |
| `FT.DEL index doc_id [DD]` | `write` | In DB 0, remove a document and delete its key with the caller’s write permission (returns `1` if deleted, `0` otherwise). |

### Autocomplete, Spellcheck, Dictionaries & Synonyms

| Command | Flags | Description |
|---|---|---|
| `FT.SUGADD key string score [INCR] [PAYLOAD payload]` | `write deny-oom` | Add a suggestion string to an autocomplete dictionary. |
| `FT.SUGGET key prefix [FUZZY] [WITHSCORES] [WITHPAYLOADS] [MAX num]` | `readonly` | Retrieve completion suggestions matching `prefix`. |
| `FT.SUGDEL key string` | `write` | Remove a suggestion string. |
| `FT.SUGLEN key` | `readonly` | Return the number of entries in an autocomplete dictionary. |
| `FT.SPELLCHECK index query [DISTANCE d] [TERMS INCLUDE \| EXCLUDE dict]` | `readonly` | Return spelling suggestions for query terms. |
| `FT.DICTADD dict term [term ...]` | `write deny-oom` | Add terms to a custom dictionary (also used for CJK FMM segmentation). |
| `FT.DICTDEL dict term [term ...]` | `write` | Remove terms from a dictionary. |
| `FT.DICTDUMP dict` | `readonly` | Dump all terms in a dictionary. |
| `FT.SYNUPDATE index group_id [SKIPINITIALSCAN] term [term ...]` | `write` | Create or update a synonym group. SKIPINITIALSCAN is accepted and ignored because expansion happens at query time. |
| `FT.SYNDUMP index` | `readonly` | Dump all synonym groups for an index. |

### Configuration & Diagnostics

| Command | Flags | Description |
|---|---|---|
| `FT.CONFIG GET option` / `FT.CONFIG SET option value` | `readonly` | Inspect or update runtime options (`ON_TIMEOUT`, `MAXSEARCHRESULTS`, `ASYNC_MIN_DOCS`, `BG_INDEX_MIN_KEYS`, `CLUSTER_*`, etc.). |
| `FT._DEBUG CLUSTER [PING]` | `readonly` | Inspect Cluster topology, peer RPC connectivity, and diagnostic state. |

## Runtime Configuration (`CONFIG GET/SET` & `FT.CONFIG`)

The following runtime parameters use native Valkey 9.1.5+ module configs (`GeminiSearch.*`, supporting `CONFIG REWRITE`) and stay synchronized with `FT.CONFIG GET/SET`.

| Parameter (`GeminiSearch.*`) | `FT.CONFIG` Alias | Default | Description |
|---|---|---|---|
| `default-dialect` | `DEFAULT_DIALECT` | `2` | Default query dialect (`1..4`) |
| `default-scorer` | `DEFAULT_SCORER` | `BM25` | Default scorer (`BM25`/`TFIDF`/`TFIDF.DOCNORM`/`DISMAX`/`DOCSCORE`) |
| `timeout` | `TIMEOUT` | `500` | Local timeout in ms (`0..3600000`). Scatter queries default to `CLUSTER_QUERY_TIMEOUT_MS`. Explicit `TIMEOUT 0` disables evaluation deadlines while peer RPCs retain a transport timeout. |
| `on-timeout` | `ON_TIMEOUT` | `FAIL` | Behavior on timeout/partial shard failure (`FAIL` / `RETURN`) |
| `max-expansions` | `MAXEXPANSIONS` | `200` | Max prefix/fuzzy/suffix term expansions (`1..1000000`) |
| `min-stem-len` | `MINSTEMLEN` | `3` | Minimum token length for stemming (`1..64`) |
| `max-search-results` | `MAXSEARCHRESULTS` | `1000000` | Upper bound on `LIMIT` results (`0..100000000`) |
| `async-min-docs` | `ASYNC_MIN_DOCS` | `5000` | Minimum indexed docs before offloading queries to `SearchExecutor` |
| `bg-index-min-keys` / `bg-index-batch-keys` / `bg-index-tick-ms` | `BG_INDEX_*` | `1000` / `128` / `1` | Background incremental indexing threshold, batch size, and timer interval (ms) |
| `cluster-enabled` / `cluster-bm25-dfs` | `CLUSTER_ENABLED` / `CLUSTER_BM25_DFS` | `yes` / `no` | Enable Cluster scatter-gather and optional 2-phase BM25 DFS |
| `cluster-rpc-port-offset` | `CLUSTER_RPC_PORT_OFFSET` | `20000` | Immutable TCP RPC port offset above Redis port (`0..50000`) |
| `cluster-query-timeout-ms` / `cluster-max-scatter-limit` / `cluster-agg-max-groups` | `CLUSTER_*` | `5000` / `10000` / `100000` | Cluster RPC timeout, per-shard scatter limit, and aggregate group quota |
| `cluster-auth-token` | `CLUSTER_AUTH_TOKEN` | `""` | Sensitive HMAC-SHA256 shared secret for Cluster RPC mutual auth |
| `cluster-tls-enabled` / `cluster-tls-cert-file` / `cluster-tls-key-file` / `cluster-tls-ca-file` / `cluster-tls-auth-clients` | `CLUSTER_TLS_*` | `no` / `""` / `""` / `""` / `yes` | Immutable OpenSSL TLS 1.2+ / mTLS settings for Cluster RPC |

`INFO GeminiSearch` reports `GeminiSearch_executor_submitted` and `GeminiSearch_executor_completed`.
These count tasks accepted and finished by the executor since module startup. A single query can generate multiple tasks.

### Cluster RPC deployment

The RPC port is separate from the Redis client port. Redis `requirepass` and command ACLs do not
authenticate RPC. Without a shared token or mutual TLS, the listener is restricted to loopback,
even if `CLUSTER_RPC_BIND` requests a wildcard. Only trusted local processes should share that host.

For a multi-host deployment, configure the same `cluster-auth-token` on every node or enable
TLS with client authentication and a trusted CA **before starting the nodes**. Changing the token
does not rebind a running listener. A non-loopback listener requires mutual TLS to clear its token.
Each TLS server certificate must include the node's advertised IP address as an IP subject
alternative name. A matching common name alone is insufficient.

The peer list starts empty and denies connections until topology discovery supplies peer IPs.
If the advertised IP is unavailable locally, set `CLUSTER_RPC_BIND` to a local interface.
Port fallback keeps the same bind address. The startup log reports the actual listener address.

## Examples

```bash
# Create an index over JSON documents with TEXT, NUMERIC, and HNSW VECTOR fields
redis-cli FT.CREATE items ON JSON PREFIX 1 item: SCHEMA \
  '$.title' AS title TEXT \
  '$.price' AS price NUMERIC SORTABLE \
  '$.vec' AS vec VECTOR HNSW 6 TYPE FLOAT32 DIM 4 DISTANCE_METRIC COSINE

# Index a document via gemini-json
redis-cli JSON.SET item:1 '$' '{"title":"Mechanical Keyboard","price":129,"vec":[0.1,0.2,0.3,0.4]}'

# Full-text + numeric filter
redis-cli FT.SEARCH items '@title:keyboard @price:[50 200]'

# Aggregation
redis-cli FT.AGGREGATE items '*' GROUPBY 0 REDUCE AVG 1 @price AS avg_price
```

If deletions disconnect the HNSW graph and an unfiltered search finds fewer than the requested number of available vectors, Search scans the live vectors to fill the result. This can take longer than a graph traversal. The query timeout still applies.

### Vector Quantization (`QUANTIZATION`, Optional — Default `NONE`)

`VECTOR` fields default to `QUANTIZATION NONE` (`FP32`) for full RediSearch / Valkey Search compatibility. For memory-sensitive or multi-million-vector deployments, specify `QUANTIZATION` on either `FLAT` or `HNSW` fields:

| Option | Compression (768D) | Rerank Support | Best For |
|---|---:|---|---|
| `NONE` *(default)* | 1× (3,072 B/vec) | — | Maximum raw precision, small/medium datasets |
| `SQ8` | 4× (776 B/vec) | — | Drop-in 4× memory savings with minimal recall loss |
| `BQ` | 32× (96 B/vec) | `FP16` / `SQ8` | Ultra-fast Hamming scan on isotropic embeddings |
| `RABITQ` | 22.6× (136 B/vec) | `FP16` / `SQ8` | High-dimensional / skewed LLM embeddings; zero-training, deterministic PSYNC/RDB, +0.19–0.26 Recall@10 over `BQ` |
| `PQ` | 64× (48 B of codes at the default 768D split) | `FP16` / `SQ8` | Large collections with enough samples to train a codebook |

```bash
# PQ4 with 96 subspaces, 8 dimensions per subspace
valkey-cli FT.CREATE emb_pq ON HASH PREFIX 1 doc: SCHEMA \
  vec VECTOR FLAT TYPE FLOAT32 DIM 768 DISTANCE_METRIC COSINE \
  QUANTIZATION PQ PQ_NBITS 4 PQ_M 96 PQ_TRAIN_SIZE 1024

# Pure 1-bit RaBitQ (~0.30 GB per 1M x 768D vectors including flattened HNSW Layer 0 graph)
redis-cli FT.CREATE emb_rq ON HASH PREFIX 1 doc: SCHEMA \
  vec VECTOR HNSW TYPE FLOAT32 DIM 768 DISTANCE_METRIC COSINE \
  M 16 EF_CONSTRUCTION 200 QUANTIZATION RABITQ

# RaBitQ + FP16 two-stage rerank (highest Recall@10, supports per-query OVERSAMPLE override)
redis-cli FT.CREATE emb_rq_fp16 ON HASH PREFIX 1 doc: SCHEMA \
  vec VECTOR HNSW TYPE FLOAT32 DIM 768 DISTANCE_METRIC COSINE \
  M 16 EF_CONSTRUCTION 200 QUANTIZATION RABITQ RERANK FP16 OVERSAMPLE 16
```

#### Product quantization on FLAT and HNSW

`PQ_NBITS` defaults to 8. Set `PQ_M` to a positive divisor of `DIM`, or omit it for automatic selection. The code uses `ceil(PQ_M × PQ_NBITS / 8)` bytes per vector. At 768 dimensions the default splits are 96 subspaces for PQ4 and 48 for PQ8. Both use 48 bytes. COSINE adds two bytes per vector. Allow additional space for the shared codebook, document IDs, HNSW edges and any reranking data.

`PQ_ROTATE ON` (default) applies an orthogonal rotation before encoding. `PQ_TRAIN_SIZE` defaults to 1,024 for PQ4 and 4,096 for PQ8. Its minimum is 16 for PQ4 or 256 for PQ8, and the maximum is 1,000,000. Only usable vectors count toward the threshold. For COSINE, zero vectors do not count. Search skips a PQ field if its values become non-finite when converted to FP32.

Each shard's primary trains its own codebook. Check the vector field's `pq_state` in `FT.INFO` on each node. Queries use FP32 during `warmup` and `training`, then use the codebook in `trained`. Replicas stay in `warmup` until they receive the primary's codebook or take over training on promotion.

For a second scoring pass, specify `RERANK FP16` or `RERANK SQ8`. `OVERSAMPLE` controls how many candidates KNN retains per requested neighbor and defaults to 4.

## Operational Notes

### Recovery and replication

- Standalone and cluster snapshots use Search AUX v8, `IndexSpec` v2 and HNSW graph format v3. Index definitions, synonyms, dictionaries, aliases and configuration live outside the keyspace. Single-key `RESTORE` cannot import an index.
- Snapshots preserve the frozen PQ training sample or the trained codebook, including for cluster `SKIPINITIALSCAN` indexes. Keep `aof-use-rdb-preamble yes` for AOF rewrites. The primary also writes each newly committed codebook to the replication stream and incremental AOF.
- Standalone snapshots store documents, payloads, pending JSON keys and an indicator for unfinished scans. Recovery retries pending JSON writes against the final keyspace, including for `SKIPINITIALSCAN` indexes. Cluster shards rebuild ordinary indexes from local keys. For `SKIPINITIALSCAN`, each shard saves the exact member IDs and refreshes only those keys.
- During live slot migration the importing primary can receive a JSON key before it owns the slot. If routing rejects the indexer's `JSON.GET`, Search reads the local key from the notification through GeminiJSON's shared API. This keeps migrated documents searchable as soon as the slot changes hands. Deploy the matching JSON and Search modules together. Without the shared API, Search falls back to asynchronous retries. JSONPath and reply limits still apply.
- `FT.DROPINDEX ... DD` propagates the actual key deletions and a separate index drop so replay is independent of scan progress. `FT.ADD ... PARTIAL` propagates the complete merged document and payload. Run `FT.ALTER` in DB 0.
- All cluster nodes, including replicas, must use the same module build. Search RPC requires protocol v2.

### Query and runtime behavior

- `WITHSCORES` and vector distance fields are independent. When using `RETURN`, include the requested distance field explicitly, for example `RETURN 3 dist AS distance` for a query using `AS dist`.
- For KNN queries, `INKEYS` restricts the candidate set before ranking. The `LIMIT` window applies after ranking. `MAXSEARCHRESULTS` caps the page size, and cluster requests must also fit the configured scatter limit.

- **Memory Accounting & Eviction**: All core index structures are allocated via `ValkeyModule_Alloc` and tracked in Valkey `used_memory` / `maxmemory`. Index metadata is persisted via `aux_save2` (no bare DB keys), so `allkeys-lru` / `volatile-lru` evictions cleanly remove evicted documents via keyspace callbacks without evicting index metadata, and `noeviction` safely rejects writes via `deny-oom`.
- **AOF Rewrite (`BGREWRITEAOF`)**: Keep Valkey's default `aof-use-rdb-preamble yes` when using `BGREWRITEAOF` so the rewritten AOF preserves `aux_save2` index metadata and HNSW graphs.
- **Replication (`repl-diskless-sync`)**: Valkey defaults to `repl-diskless-sync-delay 5` (5 seconds before sending the initial RDB snapshot to a newly connected replica). Wait for `master_link_status:up` (or `WAIT 1 <timeout>`) before querying `FT._LIST` / `FT.SEARCH` on a newly attached replica.
- **Default Pagination & Scorer**: `FT.SEARCH` defaults to `LIMIT 0 10` when `LIMIT` is omitted; default scorer (`BM25`) and dialect (`2`) can be configured via `FT.CONFIG SET DEFAULT_SCORER <BM25|TFIDF|TFIDF.DOCNORM|DISMAX|DOCSCORE>` and `FT.CONFIG SET DEFAULT_DIALECT <1|2>`.
- **Quoted Phrase vs `SLOP`**: Quoted phrases (`"alpha beta"`) match exact adjacent terms (`slop=0, inorder=true`, ignoring outer `SLOP`, matching RediSearch); use `@field:(alpha beta) SLOP n` or unquoted `alpha beta SLOP n` for proximity matching.

## Testing & Further Reading

```bash
# Unit tests
cmake --build build --target search_test

# Integration tests (TCL)
tclsh modules/gemini-search/tests/tcl/search_test.tcl ./build/gemini_search.so

# Cluster integration test
python3 ci/cluster_test.py ./build/gemini_bloom.so ./build/gemini_json.so ./build/gemini_search.so
```

- Architecture & internals: [DESIGN.md](DESIGN.md)
- Cluster Scatter-Gather RFC: [doc/gemini-search/cluster-scatter-gather-design.md](../../doc/gemini-search/cluster-scatter-gather-design.md)
- Project roadmap & plans: [doc/roadmap.md](../../doc/roadmap.md) · [doc/v1.1-development-plan.md](../../doc/v1.1-development-plan.md)
