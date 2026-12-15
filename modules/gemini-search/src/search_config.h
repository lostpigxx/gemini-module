#pragma once

#include <charconv>
#include <string_view>

// Startup-only migration policy. Never persist it in AUX or inherit it
// from a primary: it describes the local AOF's writer, not the index.
inline int g_search_aof_partial_merge = 0;

struct SearchNumericOption {
  const char* native;
  const char* key;
  long long default_value;
  long long min;
  long long max;
  bool immutable;
};

inline constexpr SearchNumericOption kSearchNumericOptions[] = {
    {"default-dialect", "DEFAULT_DIALECT", 2, 1, 4, false},
    {"timeout", "TIMEOUT", 500, 0, 3600000, false},
    {"max-expansions", "MAXEXPANSIONS", 200, 1, 1000000, false},
    {"min-stem-len", "MINSTEMLEN", 3, 1, 64, false},
    {"max-search-results", "MAXSEARCHRESULTS", 1000000, 0, 100000000, false},
    {"async-min-docs", "ASYNC_MIN_DOCS", 5000, 0, 100000000, false},
    {"bg-index-min-keys", "BG_INDEX_MIN_KEYS", 1000, 0, 100000000, false},
    {"bg-index-batch-keys", "BG_INDEX_BATCH_KEYS", 128, 1, 100000, false},
    {"bg-index-tick-ms", "BG_INDEX_TICK_MS", 1, 0, 10000, false},
    {"cluster-rpc-port-offset", "CLUSTER_RPC_PORT_OFFSET", 20000, 0, 50000, true},
    {"cluster-query-timeout-ms", "CLUSTER_QUERY_TIMEOUT_MS", 5000, 1, 600000, false},
    {"cluster-max-scatter-limit", "CLUSTER_MAX_SCATTER_LIMIT", 10000, 1, 10000000, false},
    {"cluster-agg-max-groups", "CLUSTER_AGG_MAX_GROUPS", 100000, 1, 10000000, false},
};

// String and boolean options have their own validation paths.
inline bool SearchNumericValueInRange(std::string_view key, std::string_view text) {
  for (const auto& opt : kSearchNumericOptions) {
    if (key != opt.key) continue;
    long long value = 0;
    if (text.empty()) return false;
    auto end = text.data() + text.size();
    auto [ptr, ec] = std::from_chars(text.data(), end, value);
    return ec == std::errc{} && ptr == end && value >= opt.min && value <= opt.max;
  }
  return true;
}
