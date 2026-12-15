#pragma once

#ifndef REDISMODULE_API
#define REDISMODULE_API extern
#define _SEARCH_CMD_API_DEFINED
#endif

extern "C" {
#include "redismodule.h"
}

#ifdef _SEARCH_CMD_API_DEFINED
#undef REDISMODULE_API
#undef _SEARCH_CMD_API_DEFINED
#endif

#include "document_store.h"
#include "geo_index.h"
#include "geoshape_index.h"
#include "index_spec.h"
#include "numeric_index.h"
#include "sort_index.h"
#include "suggest_dict.h"
#include "tag_index.h"
#include "text_index.h"
#include "vector_index.h"

#include <atomic>
#include <cstdint>
#include <memory>
#include <shared_mutex>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

struct IndexStats {
  std::atomic<uint64_t> vector_errors{0};
  std::atomic<uint64_t> geo_errors{0};
  std::atomic<uint64_t> shape_errors{0};
  std::atomic<uint64_t> json_errors{0};
  std::atomic<uint64_t> number_of_uses{0};
  std::atomic<uint64_t> dialect_1{0};
  std::atomic<uint64_t> dialect_2{0};
  std::atomic<uint64_t> dialect_3{0};
  std::atomic<uint64_t> dialect_4{0};
  std::atomic<uint64_t> total_indexing_time_us{0};
};

struct IndexEntry {
  IndexSpec spec;
  std::shared_ptr<const QuerySchema> query_schema;

  void RefreshQuerySchema() {
    auto schema = std::make_shared<QuerySchema>();
    for (const auto& field : spec.fields) schema->fields.emplace(field.name, field.type);
    schema->custom = spec.has_custom_stopwords;
    schema->stopwords.reserve(spec.custom_stopwords.size());
    for (auto word : spec.custom_stopwords) {
      for (char& c : word) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
      schema->stopwords.insert(std::move(word));
    }
    query_schema = std::move(schema);
  }

  DocumentStore doc_store;
  TagFieldIndices tag_indices;
  NumericFieldIndices numeric_indices;
  VectorFieldIndices vector_indices;
  TextFieldIndices text_indices;
  GeoFieldIndices geo_indices;
  GeoShapeFieldIndices geoshape_indices;
  SortFieldIndices sort_indices;
  SynonymMap synonyms;
  std::unique_ptr<std::atomic<int64_t>> last_access_ms =
      std::make_unique<std::atomic<int64_t>>(0);
  std::unique_ptr<IndexStats> stats = std::make_unique<IndexStats>();
  uint64_t generation = 0;
  // Cluster SKIPINITIALSCAN membership waiting for a readable source
  // (notably JSON on a replica before promotion). Never expose it to DD.
  std::unordered_set<std::string> pending_members;
  bool bg_indexing = false;
  uint64_t bg_scanned_keys = 0;
  uint64_t bg_total_keys = 0;
  double percent_indexed = 1.0;
  std::unique_ptr<std::shared_mutex> rw_mutex = std::make_unique<std::shared_mutex>();

  std::shared_mutex& Mutex() const { return *rw_mutex; }
  int64_t LastAccessMs() const {
    return last_access_ms ? last_access_ms->load(std::memory_order_relaxed) : 0;
  }
  void SetLastAccessMs(int64_t ms) const {
    if (last_access_ms) last_access_ms->store(ms, std::memory_order_relaxed);
  }
  void RecordQueryUse(int dialect) const {
    if (!stats) return;
    stats->number_of_uses.fetch_add(1, std::memory_order_relaxed);
    switch (dialect) {
      case 1: stats->dialect_1.fetch_add(1, std::memory_order_relaxed); break;
      case 2: stats->dialect_2.fetch_add(1, std::memory_order_relaxed); break;
      case 3: stats->dialect_3.fetch_add(1, std::memory_order_relaxed); break;
      case 4: stats->dialect_4.fetch_add(1, std::memory_order_relaxed); break;
      default: break;
    }
  }
  void AddIndexingTimeUs(uint64_t us) const {
    if (stats) stats->total_indexing_time_us.fetch_add(us, std::memory_order_relaxed);
  }
};

int RegisterSearchCommands(RedisModuleCtx* ctx);

IndexEntry* GetIndexEntry(const std::string& name);
std::shared_ptr<IndexEntry> GetIndexEntryShared(const std::string& name);
bool CreateIndexEntry(const std::string& name, IndexEntry entry);
void EraseIndexEntry(const std::string& name);
bool CreateIndexFromRdb(
    const std::string& name, IndexSpec spec,
    const std::vector<
        std::pair<std::string, std::unordered_map<std::string, std::string>>>&
        docs,
    const std::unordered_map<std::string, std::string>* prebuilt_hnsw = nullptr);
void AddDocToIndicesInternal(
    IndexEntry& entry, const std::string& doc_id,
    const std::unordered_map<std::string, std::string>& fields,
    const std::unordered_set<std::string>* skip_vector_fields = nullptr,
    const std::unordered_set<std::string>* snapshot_dict = nullptr);

std::unordered_map<std::string, std::string>& GetAliases();
std::unordered_map<std::string, SuggestDict>& GetSuggestDicts();
std::unordered_map<std::string, TermDict>& GetTermDicts();
std::unordered_map<std::string, std::string>& GetConfig();
bool IsClusterRdbMode();
void SetClusterRdbMode(bool enabled);
bool IsInForkedChild();
void MarkForkedChild();
uint64_t GetPersistedSchemaEpoch();
void SetPersistedSchemaEpoch(uint64_t epoch);
std::vector<std::string>& GetPendingClusterRecoveries();
void ClearAllGlobalState();
