#include "search_internal.h"
#include "expr_engine.h"
#include "hnsw_index.h"
#include "query_parser.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

static std::unordered_map<std::string, std::shared_ptr<IndexEntry>> g_indices;
static std::shared_mutex g_indices_mutex;
static std::shared_mutex g_aliases_mutex;
static std::shared_mutex g_config_mutex;
static std::shared_mutex g_term_dicts_mutex;
static std::shared_mutex g_suggest_dicts_mutex;
static std::mutex g_cursors_mutex;
static size_t ResolveSearchExecutorThreads() {
  if (const char* env = std::getenv("GEMINI_SEARCH_THREADS")) {
    char* ep = nullptr;
    long v = std::strtol(env, &ep, 10);
    if (ep != env && *ep == '\0' && v >= 1 && v <= 64) {
      return static_cast<size_t>(v);
    }
  }
  unsigned int hc = std::thread::hardware_concurrency();
  size_t threads = hc / 2;
  if (threads < 2) threads = 2;
  if (threads > 8) threads = 8;
  return threads;
}
static SearchExecutor g_executor(ResolveSearchExecutorThreads());
static std::unordered_map<std::string, std::string> g_aliases;
static std::unordered_map<uint64_t, AggCursor> g_cursors;
static uint64_t g_next_cursor_id = 1;
static uint64_t g_cursors_created = 0;
static uint64_t g_cursors_expired = 0;
static std::unordered_map<std::string, SuggestDict> g_suggest_dicts;
static std::unordered_map<std::string, TermDict> g_term_dicts;
static uint64_t g_next_index_generation = 1;
static bool g_cluster_rdb_mode = false;
static bool g_in_forked_child = false;
static uint64_t g_persisted_schema_epoch = 0;
static std::vector<std::string> g_pending_cluster_recoveries;
static std::unordered_map<std::string, std::string> g_config = {
    {"DEFAULT_DIALECT", "2"},
    {"DEFAULT_SCORER", "BM25"},
    {"TIMEOUT", "500"},
    {"MAXEXPANSIONS", "200"},
    {"MINSTEMLEN", "3"},
    {"ON_TIMEOUT", "FAIL"},
    {"MAXSEARCHRESULTS", "1000000"},
    {"ASYNC_MIN_DOCS", "5000"},
    {"BG_INDEX_MIN_KEYS", "1000"},
    {"BG_INDEX_BATCH_KEYS", "128"},
    {"BG_INDEX_TICK_MS", "1"},
    {"CLUSTER_ENABLED", "1"},
    {"CLUSTER_RPC_PORT_OFFSET", "20000"},
    {"CLUSTER_QUERY_TIMEOUT_MS", "5000"},
    {"CLUSTER_MAX_SCATTER_LIMIT", "10000"},
    {"CLUSTER_BM25_DFS", "0"},
    {"CLUSTER_AGG_MAX_GROUPS", "100000"},
};

std::unordered_map<std::string, std::shared_ptr<IndexEntry>>& GetIndices() { return g_indices; }
std::shared_mutex& GetIndicesMutex() { return g_indices_mutex; }
std::shared_mutex& GetAliasesMutex() { return g_aliases_mutex; }
std::shared_mutex& GetConfigMutex() { return g_config_mutex; }
std::shared_mutex& GetTermDictsMutex() { return g_term_dicts_mutex; }
std::shared_mutex& GetSuggestDictsMutex() { return g_suggest_dicts_mutex; }
std::mutex& GetCursorsMutex() { return g_cursors_mutex; }
SearchExecutor& GetSearchExecutor() { return g_executor; }
std::unordered_map<uint64_t, AggCursor>& GetCursors() { return g_cursors; }
uint64_t NextCursorId() {
  g_cursors_created++;
  return g_next_cursor_id++;
}
uint64_t GetTotalCursorsCreated() { return g_cursors_created; }
uint64_t GetTotalCursorsExpired() { return g_cursors_expired; }

int64_t NowMs() {
  struct timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return static_cast<int64_t>(ts.tv_sec) * 1000LL +
         static_cast<int64_t>(ts.tv_nsec) / 1000000LL;
}

void TouchIndex(const IndexEntry& entry) { entry.SetLastAccessMs(NowMs()); }

static bool ReadConfigValue(const char* key, std::string& out) {
  std::shared_lock<std::shared_mutex> lk(g_config_mutex);
  auto it = g_config.find(key);
  if (it == g_config.end()) return false;
  out = it->second;
  return true;
}

int GetDefaultDialect() {
  std::string val;
  if (ReadConfigValue("DEFAULT_DIALECT", val)) {
    char* ep = nullptr;
    long v = std::strtol(val.c_str(), &ep, 10);
    if (*ep == '\0' && v >= 1) return static_cast<int>(v);
  }
  return 2;
}

std::string GetDefaultScorerName() {
  std::string val;
  if (ReadConfigValue("DEFAULT_SCORER", val) && !val.empty()) {
    for (char& c : val) c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
    return val;
  }
  return "BM25";
}

size_t GetMaxExpansions() {
  std::string val;
  if (ReadConfigValue("MAXEXPANSIONS", val)) {
    char* ep = nullptr;
    long v = std::strtol(val.c_str(), &ep, 10);
    if (*ep == '\0' && v > 0) return static_cast<size_t>(v);
  }
  return 200;
}

size_t GetMinStemLen() {
  std::string val;
  if (ReadConfigValue("MINSTEMLEN", val)) {
    char* ep = nullptr;
    long v = std::strtol(val.c_str(), &ep, 10);
    if (*ep == '\0' && v >= 1) return static_cast<size_t>(v);
  }
  return 3;
}

size_t GetMaxSearchResults() {
  std::string val;
  if (ReadConfigValue("MAXSEARCHRESULTS", val)) {
    char* ep = nullptr;
    long long v = std::strtoll(val.c_str(), &ep, 10);
    if (*ep == '\0' && v >= 0) return static_cast<size_t>(v);
  }
  return 1000000;
}

size_t GetAsyncMinDocs() {
  std::string val;
  if (ReadConfigValue("ASYNC_MIN_DOCS", val)) {
    char* ep = nullptr;
    long long v = std::strtoll(val.c_str(), &ep, 10);
    if (*ep == '\0' && v >= 0) return static_cast<size_t>(v);
  }
  return 0;
}

size_t GetBgIndexMinKeys() {
  std::string val;
  if (ReadConfigValue("BG_INDEX_MIN_KEYS", val)) {
    char* ep = nullptr;
    long long v = std::strtoll(val.c_str(), &ep, 10);
    if (*ep == '\0' && v >= 0) return static_cast<size_t>(v);
  }
  return 1000;
}

size_t GetBgIndexBatchKeys() {
  std::string val;
  if (ReadConfigValue("BG_INDEX_BATCH_KEYS", val)) {
    char* ep = nullptr;
    long long v = std::strtoll(val.c_str(), &ep, 10);
    if (*ep == '\0' && v >= 1) return static_cast<size_t>(v);
  }
  return 128;
}

uint64_t GetBgIndexTickMs() {
  std::string val;
  if (ReadConfigValue("BG_INDEX_TICK_MS", val)) {
    char* ep = nullptr;
    long long v = std::strtoll(val.c_str(), &ep, 10);
    if (*ep == '\0' && v >= 0 && v <= 10000) return static_cast<uint64_t>(v);
  }
  return 1;
}

bool GetClusterEnabledConfig() {
  std::string val;
  if (ReadConfigValue("CLUSTER_ENABLED", val)) {
    return val != "0" && !MatchArg(val, "FALSE") && !MatchArg(val, "NO");
  }
  return true;
}

int GetClusterRpcPortOffset() {
  std::string val;
  if (ReadConfigValue("CLUSTER_RPC_PORT_OFFSET", val)) {
    char* ep = nullptr;
    long v = std::strtol(val.c_str(), &ep, 10);
    if (*ep == '\0' && v >= 0 && v <= 50000) return static_cast<int>(v);
  }
  return 20000;
}

long long GetQueryTimeoutMs(bool scatter) {
  if (scatter) {
    return static_cast<long long>(GetClusterQueryTimeoutMs());
  }
  std::string val;
  if (ReadConfigValue("TIMEOUT", val)) {
    char* end = nullptr;
    long long ms = std::strtoll(val.c_str(), &end, 10);
    if (end != val.c_str() && *end == '\0' && ms >= 0) return ms;
  }
  return 500;
}

uint64_t GetClusterQueryTimeoutMs() {
  std::string val;
  if (ReadConfigValue("CLUSTER_QUERY_TIMEOUT_MS", val)) {
    char* ep = nullptr;
    long long v = std::strtoll(val.c_str(), &ep, 10);
    if (*ep == '\0' && v > 0) return static_cast<uint64_t>(v);
  }
  return 5000;
}

size_t GetClusterMaxScatterLimit() {
  std::string val;
  if (ReadConfigValue("CLUSTER_MAX_SCATTER_LIMIT", val)) {
    char* ep = nullptr;
    long long v = std::strtoll(val.c_str(), &ep, 10);
    if (*ep == '\0' && v > 0) return static_cast<size_t>(v);
  }
  return 10000;
}

bool GetClusterBm25Dfs() {
  std::string val;
  if (ReadConfigValue("CLUSTER_BM25_DFS", val)) {
    return val == "1" || MatchArg(val, "TRUE") || MatchArg(val, "YES");
  }
  return false;
}

size_t GetClusterAggMaxGroups() {
  std::string val;
  if (ReadConfigValue("CLUSTER_AGG_MAX_GROUPS", val)) {
    char* ep = nullptr;
    long long v = std::strtoll(val.c_str(), &ep, 10);
    if (*ep == '\0' && v > 0) return static_cast<size_t>(v);
  }
  return 100000;
}

uint64_t NextIndexGeneration() { return g_next_index_generation++; }

bool IsOnTimeoutReturn() {
  std::string val;
  if (ReadConfigValue("ON_TIMEOUT", val)) {
    return MatchArg(val, "RETURN");
  }
  return false;
}

int ReplyQueryError(ValkeyModuleCtx* ctx, const char* error) {
  if (std::strcmp(error, "ERR query timeout") == 0 && IsOnTimeoutReturn()) {
    ValkeyModule_ReplyWithArray(ctx, 1);
    return ValkeyModule_ReplyWithLongLong(ctx, 0);
  }
  return ValkeyModule_ReplyWithError(ctx, error);
}

void RemoveIndexCursors(const std::string& name) {
  std::lock_guard<std::mutex> lk(g_cursors_mutex);
  std::erase_if(g_cursors, [&](const auto& item) { return item.second.index_name == name; });
}

void PurgeExpiredCursorsLocked(int64_t now_ms) {
  for (auto it = g_cursors.begin(); it != g_cursors.end(); ) {
    if (it->second.max_idle_ms > 0 && it->second.last_access_ms > 0 &&
        now_ms - it->second.last_access_ms >= it->second.max_idle_ms) {
      it = g_cursors.erase(it);
      g_cursors_expired++;
    } else {
      ++it;
    }
  }
}

void PurgeExpiredCursors(int64_t now_ms) {
  std::lock_guard<std::mutex> lk(g_cursors_mutex);
  PurgeExpiredCursorsLocked(now_ms);
}

std::string ResolveAlias(const std::string& name) {
  std::shared_lock<std::shared_mutex> lk(g_aliases_mutex, std::defer_lock);
  if (!g_in_forked_child) lk.lock();
  auto it = g_aliases.find(name);
  if (it != g_aliases.end()) return it->second;
  return name;
}

IndexEntry* GetIndexEntry(const std::string& name) {
  auto resolved = ResolveAlias(name);
  std::shared_lock<std::shared_mutex> lk(g_indices_mutex, std::defer_lock);
  if (!g_in_forked_child) lk.lock();
  auto it = g_indices.find(resolved);
  if (it == g_indices.end() || !it->second) return nullptr;
  return it->second.get();
}

std::shared_ptr<IndexEntry> GetIndexEntryShared(const std::string& name) {
  auto resolved = ResolveAlias(name);
  std::shared_lock<std::shared_mutex> lk(g_indices_mutex, std::defer_lock);
  if (!g_in_forked_child) lk.lock();
  auto it = g_indices.find(resolved);
  if (it == g_indices.end()) return nullptr;
  return it->second;
}

bool CreateIndexEntry(const std::string& name, IndexEntry entry) {
  std::unique_lock<std::shared_mutex> lk(g_indices_mutex);
  if (entry.generation == 0) entry.generation = g_next_index_generation++;
  auto ptr = std::make_shared<IndexEntry>(std::move(entry));
  auto [it, inserted] = g_indices.try_emplace(name, std::move(ptr));
  return inserted;
}

void EraseIndexEntry(const std::string& name) {
  std::unique_lock<std::shared_mutex> lk(g_indices_mutex);
  g_indices.erase(name);
}

std::unordered_map<std::string, std::string>& GetAliases() { return g_aliases; }
std::unordered_map<std::string, SuggestDict>& GetSuggestDicts() { return g_suggest_dicts; }
std::unordered_map<std::string, TermDict>& GetTermDicts() { return g_term_dicts; }
std::unordered_map<std::string, std::string>& GetConfig() { return g_config; }
bool IsClusterRdbMode() { return g_cluster_rdb_mode; }
void SetClusterRdbMode(bool enabled) { g_cluster_rdb_mode = enabled; }
bool IsInForkedChild() { return g_in_forked_child; }
void MarkForkedChild() { g_in_forked_child = true; }
uint64_t GetPersistedSchemaEpoch() { return g_persisted_schema_epoch; }
void SetPersistedSchemaEpoch(uint64_t epoch) { g_persisted_schema_epoch = epoch; }
std::vector<std::string>& GetPendingClusterRecoveries() { return g_pending_cluster_recoveries; }

void ClearAllGlobalState() {
  {
    std::unique_lock<std::shared_mutex> lk(g_indices_mutex);
    g_indices.clear();
  }
  {
    std::unique_lock<std::shared_mutex> lk(g_aliases_mutex);
    g_aliases.clear();
  }
  {
    std::lock_guard<std::mutex> lk(g_cursors_mutex);
    g_cursors.clear();
    g_next_cursor_id = 1;
    g_cursors_created = 0;
    g_cursors_expired = 0;
  }
  {
    std::unique_lock<std::shared_mutex> lk(g_suggest_dicts_mutex);
    g_suggest_dicts.clear();
  }
  {
    std::unique_lock<std::shared_mutex> lk(g_term_dicts_mutex);
    g_term_dicts.clear();
  }
  g_cluster_rdb_mode = false;
  g_persisted_schema_epoch = 0;
  g_pending_cluster_recoveries.clear();
  {
    std::lock_guard<std::mutex> lk(GetAsmSkipSyncMutex());
    GetPersistedPendingSkipJobs().clear();
    GetPersistedExportSkipSnapshots().clear();
    RecomputeAsmSkipSyncIncompleteSlotsLocked();
  }
  {
    std::unique_lock<std::shared_mutex> lk(g_config_mutex);
    g_config = {
        {"DEFAULT_DIALECT", "2"},
    {"DEFAULT_SCORER", "BM25"},
        {"TIMEOUT", "500"},
        {"MAXEXPANSIONS", "200"},
        {"MINSTEMLEN", "3"},
        {"ON_TIMEOUT", "FAIL"},
        {"MAXSEARCHRESULTS", "1000000"},
        {"ASYNC_MIN_DOCS", "5000"},
        {"BG_INDEX_MIN_KEYS", "1000"},
        {"BG_INDEX_BATCH_KEYS", "128"},
        {"BG_INDEX_TICK_MS", "1"},
        {"CLUSTER_ENABLED", "1"},
        {"CLUSTER_RPC_PORT_OFFSET", "20000"},
        {"CLUSTER_QUERY_TIMEOUT_MS", "5000"},
        {"CLUSTER_MAX_SCATTER_LIMIT", "10000"},
        {"CLUSTER_BM25_DFS", "0"},
        {"CLUSTER_AGG_MAX_GROUPS", "100000"},
    };
  }
}

const char* DecodeKnnQuery(const IndexSpec& spec, const ParsedQuery& parsed,
                           const std::unordered_map<std::string, std::string>& params,
                           std::vector<float>& qvec) {
  const auto* field = spec.FindField(parsed.knn_field);
  if (!field) return "ERR KNN field not in schema";
  if (field->type != FieldType::kVector) return "ERR KNN field is not a VECTOR field";
  auto pit = params.find(parsed.knn_param_name);
  if (pit == params.end()) return "ERR KNN param not found in PARAMS";
  if (!DecodeVectorBlob(pit->second, field->vector_params.dim, field->vector_params.data_type, qvec)) {
    return "ERR query vector dimension mismatch";
  }
  return nullptr;
}

// Caller holds the index read lock. All restrictions must be applied before
// selecting the nearest neighbors, including when the filter is just INKEYS.
std::vector<KnnResult> RunKnnQuery(
    const IndexEntry& entry, const ParsedQuery& parsed, const QueryOptions& qopts,
    const std::unordered_map<std::string, std::string>& params,
    const std::vector<float>& qvec, std::string& error, const std::vector<std::string>* inkeys) {
  const auto* index = entry.vector_indices.Get(parsed.knn_field);
  if (!index) return {};
  std::vector<std::string> candidates;
  if (parsed.root.type != QueryNode::Type::kMatchAll) {
    candidates = EvaluateQuery(parsed.root, entry.spec, entry.doc_store, entry.tag_indices,
                               entry.numeric_indices, entry.text_indices, entry.geo_indices, error,
                               qopts, &entry.geoshape_indices, &params, &entry.vector_indices, &entry.synonyms);
    if (!error.empty()) return {};
    if (inkeys) {
      std::unordered_set<std::string> allowed(inkeys->begin(), inkeys->end());
      std::erase_if(candidates, [&](const auto& id) { return !allowed.count(id); });
    }
  } else if (inkeys) {
    const auto now = DocumentStore::CurrentEpochMs();
    std::unordered_set<std::string> seen;
    for (const auto& id : *inkeys) {
      if (entry.doc_store.Contains(id) && !entry.doc_store.IsExpired(id, now) && seen.insert(id).second) {
        candidates.push_back(id);
      }
    }
  } else {
    return KnnQueryUnfilteredLive(*index, entry.doc_store, qvec.data(), parsed.knn_k,
                                  parsed.knn_ef_runtime, parsed.knn_oversample);
  }
  if (candidates.empty()) return {};
  return index->KnnQueryFiltered(qvec.data(), parsed.knn_k, candidates,
                                 parsed.knn_ef_runtime, parsed.knn_oversample);
}

void AppendFieldSpecArgs(const FieldSpec& f, std::vector<std::string>& out) {
  if (!f.json_path.empty()) {
    out.push_back(f.json_path);
    out.push_back("AS");
  }
  out.push_back(f.name);
  out.push_back(FieldTypeName(f.type));
  if (f.type == FieldType::kVector) {
    out.push_back(VectorAlgorithmName(f.vector_params.algorithm));
    if (f.vector_params.data_type != VectorDataType::kFloat32) {
      out.push_back("TYPE");
      out.push_back(VectorDataTypeName(f.vector_params.data_type));
    }
    if (f.vector_params.quantization != VectorQuantization::kNone) {
      out.push_back("QUANTIZATION");
      out.push_back(VectorQuantizationName(f.vector_params.quantization));
    }
    if (f.vector_params.rerank != VectorRerankType::kNone) {
      out.push_back("RERANK");
      out.push_back(VectorRerankTypeName(f.vector_params.rerank));
      out.push_back("OVERSAMPLE");
      out.push_back(std::to_string(f.vector_params.bq_oversample));
    }
    out.push_back("DIM");
    out.push_back(std::to_string(f.vector_params.dim));
    out.push_back("DISTANCE_METRIC");
    out.push_back(DistanceMetricName(f.vector_params.metric));
    if (f.vector_params.algorithm == VectorAlgorithm::kHnsw) {
      out.push_back("M");
      out.push_back(std::to_string(f.vector_params.m));
      out.push_back("EF_CONSTRUCTION");
      out.push_back(std::to_string(f.vector_params.ef_construction));
    }
  } else if (f.type == FieldType::kGeoShape) {
    out.push_back(f.geoshape_coord == GeoShapeCoord::kFlat ? "FLAT" : "SPHERICAL");
  }
  if (f.nostem) out.push_back("NOSTEM");
  if (!f.phonetic.empty()) {
    out.push_back("PHONETIC");
    out.push_back(f.phonetic);
  }
  if (f.type == FieldType::kTag && f.tag_separator != ',') {
    out.push_back("SEPARATOR");
    out.emplace_back(1, f.tag_separator);
  }
  if (f.type == FieldType::kTag && f.case_sensitive) {
    out.push_back("CASESENSITIVE");
  }
  if (f.sortable) out.push_back("SORTABLE");
  if (f.noindex) out.push_back("NOINDEX");
  if (f.index_missing) out.push_back("INDEXMISSING");
  if (f.index_empty) out.push_back("INDEXEMPTY");
  if (f.weight != 1.0) {
    out.push_back("WEIGHT");
    out.push_back(std::to_string(f.weight));
  }
}

std::vector<std::string> BuildFtCreateArgs(const IndexSpec& spec) {
  std::vector<std::string> args;
  args.push_back(spec.name);
  if (!spec.prefixes.empty()) {
    args.push_back("ON");
    args.push_back(spec.source_type == IndexSourceType::kJson ? "JSON" : "HASH");
    args.push_back("PREFIX");
    args.push_back(std::to_string(spec.prefixes.size()));
    for (const auto& p : spec.prefixes) args.push_back(p);
  }
  if (!spec.language.empty() && spec.language != "english") {
    args.push_back("LANGUAGE");
    args.push_back(spec.language);
  }
  if (spec.has_custom_stopwords) {
    args.push_back("STOPWORDS");
    args.push_back(std::to_string(spec.custom_stopwords.size()));
    for (const auto& sw : spec.custom_stopwords) args.push_back(sw);
  }
  if (spec.nofreqs) args.push_back("NOFREQS");
  if (spec.nooffsets) args.push_back("NOOFFSETS");
  if (spec.nohl) args.push_back("NOHL");
  if (spec.skip_initial_scan) args.push_back("SKIPINITIALSCAN");
  if (spec.temporary_ttl > 0) {
    args.push_back("TEMPORARY");
    args.push_back(std::to_string(spec.temporary_ttl));
  }
  if (!spec.filter_expr.empty()) {
    args.push_back("FILTER");
    args.push_back(spec.filter_expr);
  }
  if (!spec.language_field.empty()) {
    args.push_back("LANGUAGE_FIELD");
    args.push_back(spec.language_field);
  }
  if (!spec.custom_dict.empty()) {
    args.push_back("DICT");
    args.push_back(spec.custom_dict);
  }
  args.push_back("SCHEMA");
  for (const auto& f : spec.fields) {
    AppendFieldSpecArgs(f, args);
  }
  return args;
}

bool TryParseDouble(const std::string& s, double& out) {
  char* endptr = nullptr;
  out = std::strtod(s.c_str(), &endptr);
  return endptr != s.c_str() && *endptr == '\0' && !std::isnan(out) &&
         !std::isinf(out);
}

std::string_view ArgView(ValkeyModuleString* s) {
  size_t len;
  const char* data = ValkeyModule_StringPtrLen(s, &len);
  return {data, len};
}

std::string ArgStr(ValkeyModuleString* s) {
  size_t len;
  const char* data = ValkeyModule_StringPtrLen(s, &len);
  return {data, len};
}

bool MatchArg(std::string_view arg, const char* target) {
  if (arg.size() != strlen(target)) return false;
  return strncasecmp(arg.data(), target, arg.size()) == 0;
}

template <typename Fn>
static void ForEachNumericValue(const std::string& fval, Fn&& fn) {
  double num = 0;
  if (TryParseDouble(fval, num)) {
    fn(num);
    return;
  }
  if (fval.find(',') == std::string::npos) return;
  size_t pos = 0;
  while (pos < fval.size()) {
    size_t comma = fval.find(',', pos);
    if (comma == std::string::npos) comma = fval.size();
    std::string tok = fval.substr(pos, comma - pos);
    if (TryParseDouble(tok, num)) fn(num);
    pos = comma + 1;
  }
}

void RemoveDocFromIndices(IndexEntry& entry,
                                 const std::string& doc_id) {
  const auto* doc = entry.doc_store.Get(doc_id);
  if (!doc) return;
  for (auto& [rm_fname, rm_fval] : doc->fields) {
    std::string fname = gemini_search::ToStdString(rm_fname);
    std::string fval = gemini_search::ToStdString(rm_fval);
    const auto* fspec = entry.spec.FindField(fname);
    if (!fspec || fspec->noindex) continue;
    if (fspec->sortable) {
      entry.sort_indices.GetOrCreate(fname).Remove(doc_id);
    }
    if (fspec->type == FieldType::kTag) {
      char sep = (entry.spec.source_type == IndexSourceType::kJson && fspec->tag_separator == ',')
                     ? '\x1F'
                     : fspec->tag_separator;
      entry.tag_indices.GetOrCreate(fname).RemoveMulti(
          fval, doc_id, sep, fspec->case_sensitive);
    } else if (fspec->type == FieldType::kNumeric) {
      auto& nidx = entry.numeric_indices.GetOrCreate(fname);
      ForEachNumericValue(fval, [&](double num) { nidx.Remove(num, doc_id); });
    } else if (fspec->type == FieldType::kVector) {
      // Handled below via entry.spec.fields so keyspace-backed indices that omit
      // redundant VECTOR blobs from DocumentStore still remove vectors cleanly.
    } else if (fspec->type == FieldType::kText) {
      entry.text_indices.GetOrCreate(fname).Remove(doc_id);
    } else if (fspec->type == FieldType::kGeo) {
      entry.geo_indices.GetOrCreate(fname).Remove(doc_id);
    } else if (fspec->type == FieldType::kGeoShape) {
      entry.geoshape_indices.GetOrCreate(fname).Remove(doc_id);
    }
  }
  for (const auto& fspec : entry.spec.fields) {
    if (fspec.noindex || fspec.type != FieldType::kVector) continue;
    if (auto* vidx = entry.vector_indices.GetMutable(fspec.name)) {
      vidx->Remove(doc_id);
    }
  }
}

void AddDocToIndicesInternal(
    IndexEntry& entry, const std::string& doc_id,
    const std::unordered_map<std::string, std::string>& fields,
    const std::unordered_set<std::string>* skip_vector_fields,
    const std::unordered_set<std::string>* snapshot_dict) {
  auto t0 = std::chrono::steady_clock::now();
  for (auto& [fname, fval] : fields) {
    const auto* fspec = entry.spec.FindField(fname);
    if (!fspec || fspec->noindex) continue;
    if (fspec->type == FieldType::kNumeric) {
      auto& nidx = entry.numeric_indices.GetOrCreate(fname);
      bool sort_set = false;
      ForEachNumericValue(fval, [&](double num) {
        nidx.Add(num, doc_id);
        if (fspec->sortable && !sort_set) {
          entry.sort_indices.GetOrCreate(fname).SetNumeric(doc_id, num);
          sort_set = true;
        }
      });
    } else if (fspec->sortable && fspec->type != FieldType::kVector) {
      entry.sort_indices.GetOrCreate(fname).SetString(doc_id, fval);
    }
    if (fspec->type == FieldType::kTag) {
      char sep = (entry.spec.source_type == IndexSourceType::kJson && fspec->tag_separator == ',')
                     ? '\x1F'
                     : fspec->tag_separator;
      entry.tag_indices.GetOrCreate(fname).AddMulti(
          fval, doc_id, sep, fspec->case_sensitive);
    } else if (fspec->type == FieldType::kNumeric) {
      // already indexed above
    } else if (fspec->type == FieldType::kVector) {
      if (skip_vector_fields && skip_vector_fields->count(fname) > 0) {
        continue;
      }
      std::vector<float> vec;
      if (DecodeVectorBlob(fval, fspec->vector_params.dim,
                           fspec->vector_params.data_type, vec)) {
        auto& vidx = entry.vector_indices.GetOrCreate(fname, fspec->vector_params);
        vidx.Add(doc_id, vec.data());
      } else if (entry.stats) {
        entry.stats->vector_errors.fetch_add(1, std::memory_order_relaxed);
      }
    } else if (fspec->type == FieldType::kText) {
      std::string doc_lang = entry.spec.language;
      if (!entry.spec.language_field.empty()) {
        auto lit = fields.find(entry.spec.language_field);
        if (lit != fields.end() && !lit->second.empty()) {
          doc_lang = lit->second;
        }
      }
      std::unordered_set<std::string> cdict_copy;
      const auto* cdict = snapshot_dict;
      if (!cdict && !entry.spec.custom_dict.empty()) {
        std::shared_lock<std::shared_mutex> dlk(g_term_dicts_mutex);
        auto dit = g_term_dicts.find(entry.spec.custom_dict);
        if (dit != g_term_dicts.end()) {
          cdict_copy = dit->second.Terms();
          cdict = &cdict_copy;
        }
      }
      entry.text_indices.GetOrCreate(fname).Add(
          doc_id, fval, !fspec->phonetic.empty(), doc_lang,
          entry.spec.nofreqs, entry.spec.nooffsets, cdict);
    } else if (fspec->type == FieldType::kGeo) {
      GeoCoord coord;
      if (ParseGeoCoord(fval, coord)) {
        entry.geo_indices.GetOrCreate(fname).Add(doc_id, coord.lon, coord.lat);
      } else if (entry.stats) {
        entry.stats->geo_errors.fetch_add(1, std::memory_order_relaxed);
      }
    } else if (fspec->type == FieldType::kGeoShape) {
      GeoShape shape;
      if (ParseWkt(fval, shape)) {
        entry.geoshape_indices.GetOrCreate(fname).Add(doc_id, shape);
      } else if (entry.stats) {
        entry.stats->shape_errors.fetch_add(1, std::memory_order_relaxed);
      }
    }
  }
  auto dt_us = std::chrono::duration_cast<std::chrono::microseconds>(
                   std::chrono::steady_clock::now() - t0)
                   .count();
  if (dt_us > 0) entry.AddIndexingTimeUs(static_cast<uint64_t>(dt_us));
}

void AddDocToIndices(
    IndexEntry& entry, const std::string& doc_id,
    const std::unordered_map<std::string, std::string>& fields) {
  AddDocToIndicesInternal(entry, doc_id, fields, nullptr);
}

void AddDocToIndicesSkippingExistingHnsw(
    IndexEntry& entry, const std::string& doc_id,
    const std::unordered_map<std::string, std::string>& fields) {
  std::unordered_set<std::string> skip_fields;
  for (const auto& f : entry.spec.fields) {
    if (f.type == FieldType::kVector &&
        f.vector_params.algorithm == VectorAlgorithm::kHnsw) {
      if (const auto* vidx = entry.vector_indices.Get(f.name)) {
        if (const auto* hnsw = dynamic_cast<const HnswIndex*>(vidx)) {
          if (hnsw->Contains(doc_id)) {
            skip_fields.insert(f.name);
          }
        }
      }
    }
  }
  AddDocToIndicesInternal(entry, doc_id, fields,
                          skip_fields.empty() ? nullptr : &skip_fields);
}

bool PassesIndexFilter(const IndexSpec& spec,
                       const std::unordered_map<std::string, std::string>& fields) {
  if (spec.filter_expr.empty()) return true;
  ExprNode expr;
  std::string err;
  if (!ParseExpr(spec.filter_expr, expr, err)) return false;
  return EvalExpr(expr, fields).Truthy();
}

std::vector<std::pair<uint16_t, uint16_t>> NormalizeSlotRanges(
    std::vector<std::pair<uint16_t, uint16_t>> ranges) {
  std::vector<std::pair<uint16_t, uint16_t>> valid;
  valid.reserve(ranges.size());
  for (auto [lo, hi] : ranges) {
    if (lo > 16383) continue;
    if (hi > 16383) hi = 16383;
    if (lo <= hi) valid.emplace_back(lo, hi);
  }
  if (valid.empty()) return valid;
  std::sort(valid.begin(), valid.end());
  std::vector<std::pair<uint16_t, uint16_t>> out;
  out.reserve(valid.size());
  out.push_back(valid[0]);
  for (size_t i = 1; i < valid.size(); ++i) {
    auto& back = out.back();
    if (static_cast<uint32_t>(valid[i].first) <= static_cast<uint32_t>(back.second) + 1U) {
      if (valid[i].second > back.second) back.second = valid[i].second;
    } else {
      out.push_back(valid[i]);
    }
  }
  return out;
}

std::vector<std::pair<uint16_t, uint16_t>> UnionSlotRanges(
    const std::vector<std::pair<uint16_t, uint16_t>>& a,
    const std::vector<std::pair<uint16_t, uint16_t>>& b) {
  std::vector<std::pair<uint16_t, uint16_t>> combined;
  combined.reserve(a.size() + b.size());
  combined.insert(combined.end(), a.begin(), a.end());
  combined.insert(combined.end(), b.begin(), b.end());
  return NormalizeSlotRanges(std::move(combined));
}

std::vector<std::pair<uint16_t, uint16_t>> IntersectSlotRanges(
    const std::vector<std::pair<uint16_t, uint16_t>>& a_in,
    const std::vector<std::pair<uint16_t, uint16_t>>& b_in) {
  auto a = NormalizeSlotRanges(a_in);
  auto b = NormalizeSlotRanges(b_in);
  std::vector<std::pair<uint16_t, uint16_t>> out;
  size_t i = 0, j = 0;
  while (i < a.size() && j < b.size()) {
    uint16_t lo = std::max(a[i].first, b[j].first);
    uint16_t hi = std::min(a[i].second, b[j].second);
    if (lo <= hi) out.emplace_back(lo, hi);
    if (a[i].second < b[j].second) ++i;
    else ++j;
  }
  return out;
}

std::vector<std::pair<uint16_t, uint16_t>> SubtractSlotRanges(
    const std::vector<std::pair<uint16_t, uint16_t>>& a_in,
    const std::vector<std::pair<uint16_t, uint16_t>>& b_in) {
  auto a = NormalizeSlotRanges(a_in);
  auto b = NormalizeSlotRanges(b_in);
  if (a.empty() || b.empty()) return a;
  std::vector<std::pair<uint16_t, uint16_t>> out;
  size_t j = 0;
  for (const auto& [alo, ahi] : a) {
    uint32_t cur = alo;
    while (j < b.size() && b[j].second < cur) ++j;
    size_t k = j;
    while (k < b.size() && b[k].first <= ahi) {
      if (b[k].first > cur) {
        out.emplace_back(static_cast<uint16_t>(cur), static_cast<uint16_t>(b[k].first - 1));
      }
      if (static_cast<uint32_t>(b[k].second) + 1U > cur) {
        cur = static_cast<uint32_t>(b[k].second) + 1U;
      }
      if (cur > ahi) break;
      ++k;
    }
    if (cur <= ahi) {
      out.emplace_back(static_cast<uint16_t>(cur), ahi);
    }
  }
  return out;
}

bool SlotInRanges(uint16_t slot, const std::vector<std::pair<uint16_t, uint16_t>>& ranges) {
  for (const auto& [lo, hi] : ranges) {
    if (slot >= lo && slot <= hi) return true;
  }
  return false;
}

bool SlotRangesOverlap(const std::vector<std::pair<uint16_t, uint16_t>>& a,
                       const std::vector<std::pair<uint16_t, uint16_t>>& b) {
  for (const auto& [alo, ahi] : a) {
    for (const auto& [blo, bhi] : b) {
      if (alo <= bhi && blo <= ahi) return true;
    }
  }
  return false;
}

std::mutex& GetAsmSkipSyncMutex() {
  static std::mutex mu;
  return mu;
}

std::unordered_map<std::string, PersistedPendingSkipJob>& GetPersistedPendingSkipJobs() {
  static std::unordered_map<std::string, PersistedPendingSkipJob> jobs;
  return jobs;
}

std::unordered_map<std::string, PersistedExportSkipSnapshot>& GetPersistedExportSkipSnapshots() {
  static std::unordered_map<std::string, PersistedExportSkipSnapshot> snaps;
  return snaps;
}

std::array<std::atomic<uint16_t>, 16384>& GetAsmSkipSyncIncompleteSlots() {
  static std::array<std::atomic<uint16_t>, 16384> slots{};
  return slots;
}

void RecomputeAsmSkipSyncIncompleteSlotsLocked() {
  std::array<uint16_t, 16384> counts{};
  for (const auto& [jname, job] : GetPersistedPendingSkipJobs()) {
    for (const auto& [lo, hi] : job.slot_ranges) {
      uint16_t end = std::min<uint16_t>(hi, 16383);
      for (uint16_t s = lo; s <= end; ++s) {
        if (counts[s] < UINT16_MAX) counts[s]++;
      }
    }
  }
  auto& atomic_slots = GetAsmSkipSyncIncompleteSlots();
  for (size_t s = 0; s < 16384; ++s) {
    atomic_slots[s].store(counts[s], std::memory_order_release);
  }
}

