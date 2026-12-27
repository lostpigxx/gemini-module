#include "cluster_agg_reduce.h"
#include "cluster_coordinator.h"
#include "cluster_merger.h"
#include "cluster_topology.h"
#include "search_internal.h"
#include "search_shard_read.h"
#include "hybrid_fusion.h"
#include "query_parser.h"
#include "stemmer.h"

#include <algorithm>
#include <bitset>
#include <cmath>
#include <cstddef>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <limits>
#include <memory>
#include <optional>
#include <set>
#include <shared_mutex>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace {

template <typename T>
void SliceByLimit(std::vector<T>& vec, long long offset, long long count) {
  if (count == 0) {
    vec.clear();
    return;
  }
  size_t total = vec.size();
  if (offset < 0) offset = 0;
  size_t off = static_cast<size_t>(offset);
  if (off >= total) {
    vec.clear();
    return;
  }
  size_t avail = total - off;
  size_t take = avail;
  if (count > 0) {
    size_t cnt = static_cast<size_t>(count);
    if (cnt < take) take = cnt;
  }
  if (off == 0 && take == total) return;
  vec.erase(vec.begin() + static_cast<ptrdiff_t>(off + take), vec.end());
  if (off > 0) vec.erase(vec.begin(), vec.begin() + static_cast<ptrdiff_t>(off));
}

double ParseSortableDouble(const std::string& s) {
  double v = 0.0;
  if (!TryParseDouble(s, v) || !std::isfinite(v)) return 0.0;
  return v;
}

}  // namespace


struct SearchOptions {
  std::vector<std::string> return_fields;
  std::unordered_map<std::string, std::string> return_aliases;
  bool has_return = false;
  bool withsortkeys = false;
  bool withpayloads = false;
  bool explainscore = false;
  ScorerType scorer = ScorerType::kBm25;
  std::string scorer_name = "BM25";
  std::string sortby_field;
  bool sortby_desc = false;
  bool has_sortby = false;
  long long limit_offset = 0;
  long long limit_count = -1;
  bool has_limit = false;
  bool nocontent = false;
  bool withscores = false;
  bool verbatim = false;
  bool nostopwords = false;
  std::vector<std::string> infields;
  bool has_infields = false;
  std::vector<std::string> inkeys;
  bool has_inkeys = false;
  long long timeout_ms = 0;
  int slop = 0;
  bool has_slop = false;
  bool inorder = false;
  std::string language;
  bool has_language = false;
  std::string geofilter_field;
  double geofilter_lon = 0;
  double geofilter_lat = 0;
  double geofilter_radius = 0;
  GeoUnit geofilter_unit = GeoUnit::kKm;
  bool has_geofilter = false;
  bool has_highlight = false;
  std::vector<std::string> highlight_fields;
  std::string highlight_open = "<b>";
  std::string highlight_close = "</b>";
  bool has_summarize = false;
  std::vector<std::string> summarize_fields;
  int summarize_frags = 3;
  int summarize_len = 20;
  std::string summarize_separator = "...";
  int dialect = 0;
  bool has_dialect = false;
  struct NumericFilterOpt {
    std::string field;
    double min = 0;
    double max = 0;
    bool min_exclusive = false;
    bool max_exclusive = false;
  };
  std::vector<NumericFilterOpt> numeric_filters;
};

// Integrate legacy option filters into the candidate query before local
// top-k selection. Shards reconstruct the same tree from the RPC options.
template <typename Options>
static const char* AddKnnFilters(ParsedQuery& query, const IndexSpec& spec, const Options& opts) {
  if (!query.has_knn || (opts.numeric_filters.empty() && !opts.has_geofilter)) return nullptr;
  std::vector<QueryNode> filters;
  for (const auto& nf : opts.numeric_filters) {
    const auto* field = spec.FindField(nf.field);
    if (!field || field->type != FieldType::kNumeric) return "ERR FILTER field is not a NUMERIC field";
    auto& node = filters.emplace_back();
    node.type = QueryNode::Type::kNumericRange;
    node.field_name = nf.field;
    node.range_min = nf.min;
    node.range_max = nf.max;
    node.min_exclusive = nf.min_exclusive;
    node.max_exclusive = nf.max_exclusive;
  }
  if (opts.has_geofilter) {
    const auto* field = spec.FindField(opts.geofilter_field);
    if (!field || field->type != FieldType::kGeo) return "ERR GEOFILTER field is not a GEO field";
    auto& node = filters.emplace_back();
    node.type = QueryNode::Type::kGeoFilter;
    node.field_name = opts.geofilter_field;
    node.geo_lon = opts.geofilter_lon;
    node.geo_lat = opts.geofilter_lat;
    node.geo_radius = opts.geofilter_radius;
    node.geo_unit = static_cast<GeoUnit>(opts.geofilter_unit);
  }
  if (query.root.type != QueryNode::Type::kMatchAll) filters.push_back(std::move(query.root));
  // Pairwise reduction keeps repeated FILTER options logarithmic in depth.
  while (filters.size() > 1) {
    std::vector<QueryNode> next;
    next.reserve((filters.size() + 1) / 2);
    for (size_t i = 0; i < filters.size(); i += 2) {
      if (i + 1 == filters.size()) {
        next.push_back(std::move(filters[i]));
        break;
      }
      auto& node = next.emplace_back();
      node.type = QueryNode::Type::kAnd;
      node.children.push_back(std::move(filters[i]));
      node.children.push_back(std::move(filters[i + 1]));
    }
    filters = std::move(next);
  }
  query.root = std::move(filters.front());
  return nullptr;
}

// Pre-extracts sort keys once (O(N)) using sort_indices or doc_store and uses
// std::partial_sort when LIMIT bounds the needed prefix to top_k < N.
// Fast path for single-term / prefix queries with LIMIT and no SORTBY/WITHSCORES:
// slices directly from uint32_t postings without converting or sorting all hits.
static bool TrySingleTermLimitFastPath(const QueryNode& root, const IndexEntry& entry,
                                       const SearchOptions& opts,
                                       const QueryOptions& qopts,
                                       std::vector<std::string>& out_ids,
                                       size_t& total_hits_out) {
  if (root.type != QueryNode::Type::kTextMatch || root.is_phrase || root.text_terms.size() != 1 || opts.withscores ||
      entry.doc_store.HasExpiringDocs()) {
    return false;
  }
  const FieldSpec* fspec = nullptr;
  if (!root.field_name.empty()) {
    fspec = entry.spec.FindField(root.field_name);
    if (!fspec || fspec->type != FieldType::kText) return false;
  } else {
    std::unordered_set<std::string> infield_set(qopts.infields.begin(), qopts.infields.end());
    for (const auto& f : entry.spec.fields) {
      if (f.type != FieldType::kText) continue;
      if (!infield_set.empty() && infield_set.find(f.name) == infield_set.end()) continue;
      if (fspec) return false;  // Multiple target TEXT fields
      fspec = &f;
    }
    if (!fspec) return false;
  }
  if (!fspec->phonetic.empty()) return false;

  TextTermModifier mod;
  if (!root.text_term_mods.empty()) mod = root.text_term_mods[0];
  if (mod.is_suffix || mod.is_infix || mod.fuzzy_dist > 0 || mod.is_optional) {
    return false;
  }

  const auto* tidx = entry.text_indices.Get(fspec->name);
  if (!tidx) {
    out_ids.clear();
    total_hits_out = 0;
    return true;
  }

  const std::string& term = root.text_terms[0];
  size_t off = static_cast<size_t>(opts.limit_offset);
  size_t cnt = static_cast<size_t>(opts.limit_count);
  if (mod.is_prefix) {
    out_ids = tidx->PrefixLookupSlice(term, off, cnt, qopts.max_expansions, total_hits_out);
    return true;
  }

  // Exact single term: verify no synonym/stem expansion would alter the result set
  if (qopts.stem && !entry.synonyms.Expand(term).empty()) return false;
  if (qopts.stem && !fspec->nostem && IsSupportedStemLanguage(qopts.language) &&
      term.size() >= qopts.min_stem_len && tidx->HasStemExpansion(term, qopts.language)) {
    return false;
  }
  out_ids = tidx->LookupSlice(term, off, cnt, total_hits_out);
  return true;
}

// Fast path for MatchAll (*) + SORTBY + LIMIT without post-filters:
// scans SortableColumn directly without materializing/sorting all doc_id strings.
static bool TryMatchAllSortByFastPath(const QueryNode& root, const IndexEntry& entry,
                                      const SearchOptions& opts,
                                      std::vector<std::string>& out_ids,
                                      size_t& total_hits_out) {
  if (root.type != QueryNode::Type::kMatchAll || !opts.has_sortby || opts.withscores ||
      opts.has_inkeys || !opts.numeric_filters.empty() || opts.has_geofilter ||
      entry.doc_store.HasExpiringDocs()) {
    return false;
  }
  const auto* sort_fspec = entry.spec.FindField(opts.sortby_field);
  if (!sort_fspec || !sort_fspec->sortable) return false;
  const auto* sort_col = entry.sort_indices.Get(opts.sortby_field);
  size_t doc_cnt = entry.doc_store.Size();
  if (!sort_col || sort_col->Size() != doc_cnt) return false;

  total_hits_out = doc_cnt;
  if (doc_cnt == 0) {
    out_ids.clear();
    return true;
  }
  size_t need = doc_cnt;
  if (opts.has_limit && opts.limit_offset >= 0 && opts.limit_count >= 0) {
    uint64_t off_u = static_cast<uint64_t>(opts.limit_offset);
    uint64_t cnt_u = static_cast<uint64_t>(opts.limit_count);
    if (cnt_u <= std::numeric_limits<uint64_t>::max() - off_u) {
      uint64_t sum_u = off_u + cnt_u;
      if (sum_u < static_cast<uint64_t>(need)) need = static_cast<size_t>(sum_u);
    }
  }
  if (need == 0) {
    out_ids.clear();
    return true;
  }

  bool desc = opts.sortby_desc;
  if (sort_fspec->type == FieldType::kNumeric) {
    const auto& mp = sort_col->NumericMap();
    if (mp.size() != doc_cnt) return false;
    std::vector<std::pair<double, const std::string*>> keyed;
    keyed.reserve(doc_cnt);
    for (const auto& [k, v] : mp) keyed.emplace_back(v, &k);
    auto cmp = [desc](const auto& a, const auto& b) {
      if (a.first != b.first) return desc ? (a.first > b.first) : (a.first < b.first);
      return *a.second < *b.second;
    };
    if (need < keyed.size()) {
      std::partial_sort(keyed.begin(), keyed.begin() + static_cast<ptrdiff_t>(need),
                        keyed.end(), cmp);
    } else {
      std::sort(keyed.begin(), keyed.end(), cmp);
    }
    out_ids.clear();
    out_ids.reserve(need);
    for (size_t i = 0; i < need; i++) out_ids.push_back(*keyed[i].second);
    return true;
  }
  const auto& mp = sort_col->StringDictMap();
  if (mp.size() != doc_cnt) return false;
  std::vector<std::pair<std::string_view, const std::string*>> keyed;
  keyed.reserve(doc_cnt);
  for (const auto& [k, did] : mp) keyed.emplace_back(sort_col->DictValue(did), &k);
  auto cmp = [desc](const auto& a, const auto& b) {
    if (a.first != b.first) return desc ? (a.first > b.first) : (a.first < b.first);
    return *a.second < *b.second;
  };
  if (need < keyed.size()) {
    std::partial_sort(keyed.begin(), keyed.begin() + static_cast<ptrdiff_t>(need),
                      keyed.end(), cmp);
  } else {
    std::sort(keyed.begin(), keyed.end(), cmp);
  }
  out_ids.clear();
  out_ids.reserve(need);
  for (size_t i = 0; i < need; i++) out_ids.push_back(*keyed[i].second);
  return true;
}

static bool SortResultIdsByField(std::vector<std::string>& result_ids,
                                 const IndexEntry& entry,
                                 const SearchOptions& opts,
                                 std::string& err_out) {
  const auto* sort_fspec = entry.spec.FindField(opts.sortby_field);
  if (!sort_fspec) {
    err_out = "ERR SORTBY field not in schema";
    return false;
  }
  if (result_ids.size() <= 1) return true;

  bool numeric_sort = (sort_fspec->type == FieldType::kNumeric);
  bool desc = opts.sortby_desc;
  const auto* sort_col =
      sort_fspec->sortable ? entry.sort_indices.Get(opts.sortby_field) : nullptr;

  size_t need = result_ids.size();
  if (opts.has_limit && opts.limit_offset >= 0 && opts.limit_count >= 0) {
    uint64_t off_u = static_cast<uint64_t>(opts.limit_offset);
    uint64_t cnt_u = static_cast<uint64_t>(opts.limit_count);
    if (cnt_u <= std::numeric_limits<uint64_t>::max() - off_u) {
      uint64_t sum_u = off_u + cnt_u;
      if (sum_u < static_cast<uint64_t>(need)) need = static_cast<size_t>(sum_u);
    }
  }
  if (need == 0) return true;

  if (numeric_sort) {
    std::vector<std::pair<double, size_t>> keyed;
    keyed.reserve(result_ids.size());
    if (sort_col) {
      for (size_t i = 0; i < result_ids.size(); i++) {
        if ((i & 1023) == 1023 && gemini_search::IsQueryTimedOut()) {
          err_out = "ERR query timeout";
          return false;
        }
        keyed.emplace_back(sort_col->GetNumeric(result_ids[i]), i);
      }
    } else {
      for (size_t i = 0; i < result_ids.size(); i++) {
        if ((i & 1023) == 1023 && gemini_search::IsQueryTimedOut()) {
          err_out = "ERR query timeout";
          return false;
        }
        double nv = 0.0;
        if (const auto* d = entry.doc_store.Get(result_ids[i])) {
          auto fit = d->fields.find(opts.sortby_field);
          if (fit != d->fields.end()) nv = ParseSortableDouble(gemini_search::ToStdString(fit->second));
        }
        keyed.emplace_back(nv, i);
      }
    }
    auto cmp = [&](const std::pair<double, size_t>& a, const std::pair<double, size_t>& b) {
      if (a.first != b.first) return desc ? (a.first > b.first) : (a.first < b.first);
      return result_ids[a.second] < result_ids[b.second];
    };
    if (need < keyed.size()) {
      std::partial_sort(keyed.begin(), keyed.begin() + static_cast<ptrdiff_t>(need),
                        keyed.end(), cmp);
    } else {
      std::sort(keyed.begin(), keyed.end(), cmp);
    }
    std::vector<std::string> sorted;
    sorted.reserve(need);
    for (size_t i = 0; i < need; i++) sorted.push_back(std::move(result_ids[keyed[i].second]));
    result_ids = std::move(sorted);
  } else {
    std::vector<std::pair<std::string_view, size_t>> keyed;
    keyed.reserve(result_ids.size());
    if (sort_col) {
      for (size_t i = 0; i < result_ids.size(); i++) {
        keyed.emplace_back(sort_col->GetString(result_ids[i]), i);
      }
    } else {
      for (size_t i = 0; i < result_ids.size(); i++) {
        std::string_view sv;
        if (const auto* d = entry.doc_store.Get(result_ids[i])) {
          auto fit = d->fields.find(opts.sortby_field);
          if (fit != d->fields.end()) sv = fit->second;
        }
        keyed.emplace_back(sv, i);
      }
    }
    auto cmp = [&](const std::pair<std::string_view, size_t>& a,
                   const std::pair<std::string_view, size_t>& b) {
      if (a.first != b.first) return desc ? (a.first > b.first) : (a.first < b.first);
      return result_ids[a.second] < result_ids[b.second];
    };
    if (need < keyed.size()) {
      std::partial_sort(keyed.begin(), keyed.begin() + static_cast<ptrdiff_t>(need),
                        keyed.end(), cmp);
    } else {
      std::sort(keyed.begin(), keyed.end(), cmp);
    }
    std::vector<std::string> sorted;
    sorted.reserve(need);
    for (size_t i = 0; i < need; i++) sorted.push_back(std::move(result_ids[keyed[i].second]));
    result_ids = std::move(sorted);
  }
  return true;
}

static void CollectQueryTerms(const QueryNode& node,
                              std::unordered_set<std::string>& terms) {
  if (node.type == QueryNode::Type::kTextMatch) {
    for (auto& t : node.text_terms) terms.insert(t);
  }
  for (auto& child : node.children) CollectQueryTerms(child, terms);
}

// Phase 60: WAND Top-K fast-path for simple single-field BM25 queries with LIMIT.
// Returns true and fills `out` (already sorted by score DESC) when WAND is exact.
static bool ExtractWandTerms(const QueryNode& node, std::string& field_name,
                             bool& has_field, std::vector<std::string>& terms) {
  if (node.type == QueryNode::Type::kOr) {
    if (node.children.size() != 2) return false;
    return ExtractWandTerms(node.children[0], field_name, has_field, terms) &&
           ExtractWandTerms(node.children[1], field_name, has_field, terms);
  }
  if (node.type != QueryNode::Type::kTextMatch || node.is_phrase || node.text_terms.empty()) {
    return false;
  }
  if (!has_field) {
    field_name = node.field_name;
    has_field = true;
  } else if (field_name != node.field_name) {
    return false;
  }
  for (size_t i = 0; i < node.text_terms.size(); i++) {
    if (i < node.text_term_mods.size()) {
      const auto& m = node.text_term_mods[i];
      if (m.is_prefix || m.is_suffix || m.is_infix || m.fuzzy_dist > 0 || m.is_optional) {
        return false;
      }
    }
    terms.push_back(node.text_terms[i]);
  }
  return true;
}

static bool TryEvaluateWandTopK(const QueryNode& root, const IndexEntry& entry,
                                const SearchOptions& opts, const QueryOptions& qopts,
                                std::vector<ScoredResult>& out,
                                size_t* total_hits_out = nullptr) {
  if (entry.doc_store.HasExpiringDocs()) return false;
  if (!opts.withscores || opts.has_sortby || opts.has_inkeys ||
      !opts.numeric_filters.empty() || opts.has_geofilter ||
      qopts.scorer != ScorerType::kBm25 || !opts.has_limit ||
      opts.limit_offset < 0 || opts.limit_count <= 0) {
    return false;
  }
  std::string field_name;
  bool has_field = false;
  std::vector<std::string> terms;
  if (!ExtractWandTerms(root, field_name, has_field, terms) || terms.empty()) {
    return false;
  }

  const FieldSpec* fspec = nullptr;
  if (!field_name.empty()) {
    fspec = entry.spec.FindField(field_name);
    if (!fspec || fspec->type != FieldType::kText) return false;
  } else {
    std::unordered_set<std::string> infield_set(qopts.infields.begin(), qopts.infields.end());
    for (const auto& f : entry.spec.fields) {
      if (f.type != FieldType::kText) continue;
      if (!infield_set.empty() && infield_set.find(f.name) == infield_set.end()) continue;
      if (fspec) return false;  // More than one target TEXT field
      fspec = &f;
    }
    if (!fspec) return false;
  }

  // Require exact term lookup (no stem/phonetic/synonym expansion)
  if (!fspec->phonetic.empty()) return false;
  if (qopts.stem && !fspec->nostem && IsSupportedStemLanguage(qopts.language)) return false;
  if (qopts.stem) {
    for (const auto& t : terms) {
      if (!entry.synonyms.Expand(t).empty()) return false;
    }
  }

  const auto* tidx = entry.text_indices.Get(fspec->name);
  if (!tidx) {
    out.clear();
    if (total_hits_out) *total_hits_out = 0;
    return true;
  }
  uint64_t off_u = static_cast<uint64_t>(opts.limit_offset);
  uint64_t cnt_u = static_cast<uint64_t>(opts.limit_count);
  size_t doc_cap = entry.doc_store.Size();
  if (doc_cap == 0) {
    out.clear();
    if (total_hits_out) *total_hits_out = 0;
    return true;
  }
  size_t top_k = doc_cap;
  if (cnt_u <= std::numeric_limits<uint64_t>::max() - off_u) {
    uint64_t sum_u = off_u + cnt_u;
    if (sum_u < static_cast<uint64_t>(doc_cap)) {
      top_k = static_cast<size_t>(sum_u);
    }
  }
  auto top = tidx->SearchTopK(terms, top_k, total_hits_out);
  out.clear();
  out.reserve(top.size());
  for (auto& r : top) {
    out.push_back({std::move(r.doc_id), r.score * fspec->weight});
  }
  return true;
}

static std::string ApplyHighlight(const std::string& text,
                                  const std::unordered_set<std::string>& terms,
                                  const std::string& open_tag,
                                  const std::string& close_tag) {
  std::string result;
  for (size_t i = 0; i < text.size(); ) {
    unsigned char ch = static_cast<unsigned char>(text[i]);
    if (ch < 0x80 && std::isalnum(ch)) {
      size_t start = i;
      while (i < text.size() &&
             static_cast<unsigned char>(text[i]) < 0x80 &&
             std::isalnum(static_cast<unsigned char>(text[i]))) i++;
      std::string word = text.substr(start, i - start);
      std::string lower = word;
      for (auto& c : lower)
        c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
      if (terms.count(lower)) {
        result += open_tag + word + close_tag;
      } else {
        result += word;
      }
    } else if (ch >= 0x80) {
      // Try matching any UTF-8 query term starting at i (longest match first)
      size_t best_len = 0;
      for (const auto& t : terms) {
        if (t.size() > best_len && i + t.size() <= text.size() &&
            text.compare(i, t.size(), t) == 0) {
          best_len = t.size();
        }
      }
      if (best_len > 0) {
        result += open_tag + text.substr(i, best_len) + close_tag;
        i += best_len;
      } else {
        result += text[i];
        i++;
      }
    } else {
      result += text[i];
      i++;
    }
  }
  return result;
}

static std::string ApplySummarize(const std::string& text,
                                  const std::unordered_set<std::string>& terms,
                                  int max_frags, int frag_len,
                                  const std::string& separator) {
  // Tokenize into words preserving their positions
  std::vector<std::string> words;
  std::vector<bool> is_match;
  size_t i = 0;
  while (i < text.size()) {
    while (i < text.size() && !std::isalnum(static_cast<unsigned char>(text[i]))) i++;
    if (i >= text.size()) break;
    size_t start = i;
    while (i < text.size() && std::isalnum(static_cast<unsigned char>(text[i]))) i++;
    std::string word = text.substr(start, i - start);
    std::string lower = word;
    for (auto& c : lower)
      c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    words.push_back(word);
    is_match.push_back(terms.count(lower) > 0);
  }

  if (words.empty()) return text;

  // Find match positions, extract fragments around them
  std::vector<std::string> fragments;
  std::set<int> used_positions;

  for (int wi = 0; wi < static_cast<int>(words.size()) && static_cast<int>(fragments.size()) < max_frags; wi++) {
    if (!is_match[wi] || used_positions.count(wi)) continue;

    int half = frag_len / 2;
    int frag_start = std::max(0, wi - half);
    int frag_end = std::min(static_cast<int>(words.size()), frag_start + frag_len);
    if (frag_end - frag_start < frag_len && frag_end == static_cast<int>(words.size()))
      frag_start = std::max(0, frag_end - frag_len);

    std::string frag;
    for (int fi = frag_start; fi < frag_end; fi++) {
      if (fi > frag_start) frag += " ";
      frag += words[fi];
      used_positions.insert(fi);
    }
    fragments.push_back(std::move(frag));
  }

  if (fragments.empty()) {
    // No matches found — return first frag_len words
    std::string frag;
    int limit = std::min(frag_len, static_cast<int>(words.size()));
    for (int fi = 0; fi < limit; fi++) {
      if (fi > 0) frag += " ";
      frag += words[fi];
    }
    return frag + separator;
  }

  std::string result;
  for (size_t fi = 0; fi < fragments.size(); fi++) {
    if (fi > 0) result += separator;
    result += fragments[fi];
  }
  return result;
}

static std::vector<std::string> SearchFieldNames(const Document& doc, const SearchOptions& opts) {
  if (opts.has_return) return opts.return_fields;
  std::vector<std::string> keys;
  keys.reserve(doc.fields.size());
  for (const auto& [key, value] : doc.fields) keys.push_back(gemini_search::ToStdString(key));
  std::sort(keys.begin(), keys.end());
  return keys;
}

// Text formatting uses the source field before RETURN AS renames it.
static void FormatSearchText(std::string& value, const std::string& key, const SearchOptions& opts,
                             const std::unordered_set<std::string>& terms) {
  if (terms.empty()) return;
  auto selected = [&](const auto& fields) {
    return fields.empty() || std::find(fields.begin(), fields.end(), key) != fields.end();
  };
  if (opts.has_summarize && selected(opts.summarize_fields)) {
    value = ApplySummarize(value, terms, opts.summarize_frags, opts.summarize_len, opts.summarize_separator);
  }
  if (opts.has_highlight && selected(opts.highlight_fields)) {
    value = ApplyHighlight(value, terms, opts.highlight_open, opts.highlight_close);
  }
}

static void ReplyWithDocFields(ValkeyModuleCtx* ctx, const Document* doc, const SearchOptions& opts,
                               const std::string* score_val, const std::unordered_set<std::string>& query_terms,
                               const std::string& score_name = "__vec_score") {
  if (!doc) {
    ValkeyModule_ReplyWithEmptyArray(ctx);
    return;
  }

  auto keys = SearchFieldNames(*doc, opts);
  std::string projected;
  if (score_val) {
    projected = DistanceOutputName(opts, score_name);
    if (projected.empty()) score_val = nullptr;
    else std::erase_if(keys, [&](const auto& key) {
      auto it = opts.return_aliases.find(key);
      const auto& output = it == opts.return_aliases.end() ? key : it->second;
      return output == projected || (opts.explainscore && output == "__score_explanation");
    });
  }
  long count = static_cast<long>(keys.size()) * 2;
  if (score_val) count += 2;
  if (score_val && opts.explainscore) count += 2;

  ReplyWithMapOrArray(ctx, count / 2);
  if (score_val) {
    ValkeyModule_ReplyWithStringBuffer(ctx, projected.data(), projected.size());
    ValkeyModule_ReplyWithCString(ctx, score_val->c_str());
    if (opts.explainscore) {
      std::string expl = opts.scorer_name + "(score=" + *score_val + ")";
      ValkeyModule_ReplyWithCString(ctx, "__score_explanation");
      ValkeyModule_ReplyWithCString(ctx, expl.c_str());
    }
  }

  for (auto& k : keys) {
    auto ait = opts.return_aliases.find(k);
    const std::string& out_key = (ait != opts.return_aliases.end()) ? ait->second : k;
    ValkeyModule_ReplyWithStringBuffer(ctx, out_key.data(), out_key.size());
    auto fit = doc->fields.find(k);
    if (fit != doc->fields.end()) {
      std::string val = gemini_search::ToStdString(fit->second);
      FormatSearchText(val, k, opts, query_terms);
      ValkeyModule_ReplyWithStringBuffer(ctx, val.data(), val.size());
    } else {
      ValkeyModule_ReplyWithCString(ctx, "");
    }
  }
}

namespace {
using SearchParams = std::unordered_map<std::string, std::string>;

// Borrow argv on the command thread only. The caller consumes the keyword,
// then the reader consumes its values. Discard the request on the first error.
struct SearchArguments {
  ValkeyModuleString** argv;
  int argc;
  int& pos;

  bool Has(int count = 1) const { return argc - pos >= count; }
  std::string_view Next() { return ArgView(argv[pos++]); }
  bool Take(const char* keyword) {
    if (!Has() || !MatchArg(ArgView(argv[pos]), keyword)) return false;
    ++pos;
    return true;
  }
  bool Integer(long long& value) {
    return Has() && ValkeyModule_StringToLongLong(argv[pos++], &value) == VALKEYMODULE_OK;
  }
  bool Number(double& value) {
    return Has() && ValkeyModule_StringToDouble(argv[pos++], &value) == VALKEYMODULE_OK && std::isfinite(value);
  }

  const char* Params(SearchParams& params) {
    if (!Has()) return "ERR PARAMS requires count";
    long long count = 0;
    if (!Integer(count) || count < 0 || count % 2) return "ERR PARAMS count must be a non-negative even integer";
    if (count > argc - pos) return "ERR not enough PARAMS values";
    for (; count > 0; count -= 2) {
      std::string name(Next());
      params[std::move(name)] = ArgStr(argv[pos++]);
    }
    return nullptr;
  }

  const char* ReturnFields(SearchOptions& opts) {
    if (!Has()) return "ERR RETURN requires count";
    long long count = 0;
    if (!Integer(count) || count < 0) return "ERR RETURN count must be a non-negative integer";
    if (count > argc - pos) return "ERR not enough RETURN fields";
    opts.has_return = true;
    while (count > 0) {
      std::string name(Next());
      --count;
      if (count >= 2 && Take("AS")) {
        opts.return_aliases[name] = Next();
        count -= 2;
      }
      opts.return_fields.push_back(std::move(name));
    }
    return nullptr;
  }

  const char* Limit(SearchOptions& opts) {
    if (!Has(2)) return "ERR LIMIT requires offset and count";
    if (!Integer(opts.limit_offset) || !Integer(opts.limit_count) || opts.limit_offset < 0 || opts.limit_count < 0)
      return "ERR LIMIT offset and count must be non-negative integers";
    opts.has_limit = true;
    return nullptr;
  }

  const char* Timeout(SearchOptions& opts) {
    if (!Has()) return "ERR TIMEOUT requires value";
    if (!Integer(opts.timeout_ms) || opts.timeout_ms < 0) return "ERR TIMEOUT must be a non-negative integer";
    return nullptr;
  }

  const char* Dialect(SearchOptions& opts, const char* invalid) {
    if (!Has()) return "ERR DIALECT requires value";
    long long value = 0;
    if (!Integer(value) || value < 1 || value > 4) return invalid;
    opts.dialect = static_cast<int>(value);
    opts.has_dialect = true;
    return nullptr;
  }

  const char* Scorer(SearchOptions& opts) {
    if (!Has()) return "ERR SCORER requires a name";
    auto sname = Next();
    if (MatchArg(sname, "BM25") || MatchArg(sname, "BM25STD")) {
      opts.scorer = ScorerType::kBm25;
      opts.scorer_name = "BM25";
    } else if (MatchArg(sname, "TFIDF")) {
      opts.scorer = ScorerType::kTfIdf;
      opts.scorer_name = "TFIDF";
    } else if (MatchArg(sname, "TFIDF.DOCNORM")) {
      opts.scorer = ScorerType::kTfIdfDocNorm;
      opts.scorer_name = "TFIDF.DOCNORM";
    } else if (MatchArg(sname, "DISMAX")) {
      opts.scorer = ScorerType::kDismax;
      opts.scorer_name = "DISMAX";
    } else if (MatchArg(sname, "DOCSCORE")) {
      opts.scorer = ScorerType::kDocScore;
      opts.scorer_name = "DOCSCORE";
    } else {
      return "ERR unknown SCORER";
    }
    return nullptr;
  }
};
}  // namespace

// FT.SEARCH <index> <query> [PARAMS ...] [RETURN ...] [SORTBY ...] [LIMIT ...]
static bool ParseSearchOptions(ValkeyModuleCtx* ctx, ValkeyModuleString** argv, int arg_i, int argc,
                               SearchOptions& opts, std::unordered_map<std::string, std::string>& params,
                               bool explain = false) {
  auto Error = [&](const char* msg) {
    ValkeyModule_ReplyWithError(ctx, msg);
    return false;
  };
  opts.timeout_ms = GetQueryTimeoutMs(
      gemini_search::ClusterManager::Instance().IsClusterScatterEnabled());
  opts.scorer_name = GetDefaultScorerName();
  if (opts.scorer_name == "TFIDF") opts.scorer = ScorerType::kTfIdf;
  else if (opts.scorer_name == "TFIDF.DOCNORM") opts.scorer = ScorerType::kTfIdfDocNorm;
  else if (opts.scorer_name == "DISMAX") opts.scorer = ScorerType::kDismax;
  else if (opts.scorer_name == "DOCSCORE") opts.scorer = ScorerType::kDocScore;
  else opts.scorer = ScorerType::kBm25;

  SearchArguments args{argv, argc, arg_i};
  while (arg_i < argc) {
    auto kw = ArgView(argv[arg_i]);
    if (explain && !MatchArg(kw, "PARAMS") && !MatchArg(kw, "DIALECT")) return Error("ERR unknown explain option");

    if (MatchArg(kw, "PARAMS")) {
      ++arg_i;
      if (const char* error = args.Params(params)) return Error(error);
    } else if (MatchArg(kw, "RETURN")) {
      ++arg_i;
      if (const char* error = args.ReturnFields(opts)) return Error(error);
    } else if (MatchArg(kw, "SORTBY")) {
      arg_i++;
      if (arg_i >= argc) {
        return Error("ERR SORTBY requires field");
      }
      opts.sortby_field = std::string(ArgView(argv[arg_i]));
      opts.has_sortby = true;
      arg_i++;
      if (arg_i < argc) {
        auto dir = ArgView(argv[arg_i]);
        if (MatchArg(dir, "ASC")) {
          opts.sortby_desc = false;
          arg_i++;
        } else if (MatchArg(dir, "DESC")) {
          opts.sortby_desc = true;
          arg_i++;
        }
      }
    } else if (MatchArg(kw, "LIMIT")) {
      ++arg_i;
      if (const char* error = args.Limit(opts)) return Error(error);
    } else if (MatchArg(kw, "NOCONTENT")) {
      opts.nocontent = true;
      arg_i++;
    } else if (MatchArg(kw, "WITHSCORES")) {
      opts.withscores = true;
      arg_i++;
    } else if (MatchArg(kw, "VERBATIM")) {
      opts.verbatim = true;
      arg_i++;
    } else if (MatchArg(kw, "NOSTOPWORDS")) {
      opts.nostopwords = true;
      arg_i++;
    } else if (MatchArg(kw, "INFIELDS")) {
      arg_i++;
      if (arg_i >= argc) {
        return Error("ERR INFIELDS requires count");
      }
      long long inf_count = 0;
      bool valid = ValkeyModule_StringToLongLong(argv[arg_i], &inf_count) == VALKEYMODULE_OK;
      arg_i++;
      if (!valid || inf_count < 0) {
        return Error("ERR INFIELDS count must be a non-negative integer");
      }
      opts.has_infields = true;
      for (long f = 0; f < inf_count; f++) {
        if (arg_i >= argc) {
          return Error("ERR not enough INFIELDS fields");
        }
        opts.infields.emplace_back(ArgView(argv[arg_i]));
        arg_i++;
      }
    } else if (MatchArg(kw, "INKEYS")) {
      arg_i++;
      if (arg_i >= argc) {
        return Error("ERR INKEYS requires count");
      }
      long long ink_count = 0;
      bool valid = ValkeyModule_StringToLongLong(argv[arg_i], &ink_count) == VALKEYMODULE_OK;
      arg_i++;
      if (!valid || ink_count < 0) {
        return Error("ERR INKEYS count must be a non-negative integer");
      }
      opts.has_inkeys = true;
      for (long k = 0; k < ink_count; k++) {
        if (arg_i >= argc) {
          return Error("ERR not enough INKEYS keys");
        }
        opts.inkeys.emplace_back(ArgView(argv[arg_i]));
        arg_i++;
      }
    } else if (MatchArg(kw, "SLOP")) {
      arg_i++;
      if (arg_i >= argc) {
        return Error("ERR SLOP requires value");
      }
      long long slop_val = 0;
      if (ValkeyModule_StringToLongLong(argv[arg_i], &slop_val) != VALKEYMODULE_OK ||
          slop_val < 0 || slop_val > 1000000) {
        return Error("ERR SLOP must be an integer in [0, 1000000]");
      }
      opts.slop = static_cast<int>(slop_val);
      opts.has_slop = true;
      arg_i++;
    } else if (MatchArg(kw, "INORDER")) {
      opts.inorder = true;
      arg_i++;
    } else if (MatchArg(kw, "LANGUAGE")) {
      arg_i++;
      if (arg_i >= argc) {
        return Error("ERR LANGUAGE requires value");
      }
      opts.language = std::string(ArgView(argv[arg_i]));
      opts.has_language = true;
      arg_i++;
    } else if (MatchArg(kw, "TIMEOUT")) {
      ++arg_i;
      if (const char* error = args.Timeout(opts)) return Error(error);
    } else if (MatchArg(kw, "DIALECT")) {
      ++arg_i;
      if (const char* error = args.Dialect(opts, "ERR DIALECT must be an integer in [1, 4]")) return Error(error);
    } else if (MatchArg(kw, "HIGHLIGHT")) {
      opts.has_highlight = true;
      arg_i++;
      if (arg_i < argc && MatchArg(ArgView(argv[arg_i]), "FIELDS")) {
        arg_i++;
        if (arg_i >= argc) return Error("ERR HIGHLIGHT FIELDS requires count");
        long long hf_count = 0;
        bool valid = ValkeyModule_StringToLongLong(argv[arg_i], &hf_count) == VALKEYMODULE_OK;
        arg_i++;
        if (!valid || hf_count < 0)
          return Error("ERR HIGHLIGHT FIELDS count must be non-negative");
        for (long hf = 0; hf < hf_count; hf++) {
          if (arg_i >= argc) return Error("ERR not enough HIGHLIGHT FIELDS");
          opts.highlight_fields.emplace_back(ArgView(argv[arg_i]));
          arg_i++;
        }
      }
      if (arg_i < argc && MatchArg(ArgView(argv[arg_i]), "TAGS")) {
        arg_i++;
        if (arg_i + 1 >= argc)
          return Error("ERR HIGHLIGHT TAGS requires open and close tags");
        opts.highlight_open = std::string(ArgView(argv[arg_i]));
        arg_i++;
        opts.highlight_close = std::string(ArgView(argv[arg_i]));
        arg_i++;
      }
    } else if (MatchArg(kw, "SUMMARIZE")) {
      opts.has_summarize = true;
      arg_i++;
      if (arg_i < argc && MatchArg(ArgView(argv[arg_i]), "FIELDS")) {
        arg_i++;
        if (arg_i >= argc) return Error("ERR SUMMARIZE FIELDS requires count");
        long long sf_count = 0;
        bool valid = ValkeyModule_StringToLongLong(argv[arg_i], &sf_count) == VALKEYMODULE_OK;
        arg_i++;
        if (!valid || sf_count < 0)
          return Error("ERR SUMMARIZE FIELDS count must be non-negative");
        for (long sf = 0; sf < sf_count; sf++) {
          if (arg_i >= argc) return Error("ERR not enough SUMMARIZE FIELDS");
          opts.summarize_fields.emplace_back(ArgView(argv[arg_i]));
          arg_i++;
        }
      }
      while (arg_i < argc) {
        auto sub = ArgView(argv[arg_i]);
        if (MatchArg(sub, "FRAGS")) {
          arg_i++;
          if (arg_i >= argc) return Error("ERR SUMMARIZE FRAGS requires value");
          long long value = 0;
          if (ValkeyModule_StringToLongLong(argv[arg_i], &value) != VALKEYMODULE_OK || value < 1 || value > 1024) {
            return Error("ERR SUMMARIZE FRAGS must be an integer in [1, 1024]");
          }
          opts.summarize_frags = static_cast<int>(value);
          arg_i++;
        } else if (MatchArg(sub, "LEN")) {
          arg_i++;
          if (arg_i >= argc) return Error("ERR SUMMARIZE LEN requires value");
          long long value = 0;
          if (ValkeyModule_StringToLongLong(argv[arg_i], &value) != VALKEYMODULE_OK || value < 1 || value > 1000000) {
            return Error("ERR SUMMARIZE LEN must be an integer in [1, 1000000]");
          }
          opts.summarize_len = static_cast<int>(value);
          arg_i++;
        } else if (MatchArg(sub, "SEPARATOR")) {
          arg_i++;
          if (arg_i >= argc) return Error("ERR SUMMARIZE SEPARATOR requires value");
          opts.summarize_separator = std::string(ArgView(argv[arg_i]));
          arg_i++;
        } else {
          break;
        }
      }
    } else if (MatchArg(kw, "GEOFILTER")) {
      arg_i++;
      if (arg_i + 4 >= argc) {
        return Error("ERR GEOFILTER requires field lon lat radius unit");
      }
      opts.geofilter_field = std::string(ArgView(argv[arg_i]));
      arg_i++;
      char* ep1 = nullptr;
      char* ep2 = nullptr;
      char* ep3 = nullptr;
      std::string lon_s(ArgView(argv[arg_i]));
      opts.geofilter_lon = std::strtod(lon_s.c_str(), &ep1);
      arg_i++;
      std::string lat_s(ArgView(argv[arg_i]));
      opts.geofilter_lat = std::strtod(lat_s.c_str(), &ep2);
      arg_i++;
      std::string rad_s(ArgView(argv[arg_i]));
      opts.geofilter_radius = std::strtod(rad_s.c_str(), &ep3);
      arg_i++;
      if (*ep1 != '\0' || *ep2 != '\0' || *ep3 != '\0' ||
          !std::isfinite(opts.geofilter_lon) || !std::isfinite(opts.geofilter_lat) ||
          !std::isfinite(opts.geofilter_radius) ||
          opts.geofilter_lon < -180.0 || opts.geofilter_lon > 180.0 ||
          opts.geofilter_lat < -90.0 || opts.geofilter_lat > 90.0 ||
          opts.geofilter_radius < 0) {
        return Error("ERR GEOFILTER invalid numeric values");
      }
      std::string unit_s(ArgView(argv[arg_i]));
      if (!ParseGeoUnit(unit_s, opts.geofilter_unit)) {
        return Error("ERR GEOFILTER unknown unit, expected m|km|mi|ft");
      }
      opts.has_geofilter = true;
      arg_i++;
    } else if (MatchArg(kw, "FILTER")) {
      arg_i++;
      if (arg_i + 2 >= argc) {
        return Error("ERR FILTER requires field min max");
      }
      SearchOptions::NumericFilterOpt nf;
      nf.field = std::string(ArgView(argv[arg_i++]));
      auto ParseBound = [](std::string_view sv, double& val, bool& excl) -> bool {
        std::string s(sv);
        if (!s.empty() && s[0] == '(') {
          excl = true;
          s = s.substr(1);
        }
        if (s == "-inf") { val = -std::numeric_limits<double>::infinity(); return true; }
        if (s == "+inf" || s == "inf") { val = std::numeric_limits<double>::infinity(); return true; }
        char* ep = nullptr;
        val = std::strtod(s.c_str(), &ep);
        return ep != s.c_str() && *ep == '\0' && !std::isnan(val);
      };
      if (!ParseBound(ArgView(argv[arg_i++]), nf.min, nf.min_exclusive) ||
          !ParseBound(ArgView(argv[arg_i++]), nf.max, nf.max_exclusive)) {
        return Error("ERR FILTER invalid numeric bounds");
      }
      opts.numeric_filters.push_back(std::move(nf));
    } else if (MatchArg(kw, "WITHSORTKEYS")) {
      opts.withsortkeys = true;
      arg_i++;
    } else if (MatchArg(kw, "WITHPAYLOADS")) {
      opts.withpayloads = true;
      arg_i++;
    } else if (MatchArg(kw, "EXPLAINSCORE")) {
      opts.explainscore = true;
      arg_i++;
    } else if (MatchArg(kw, "SCORER")) {
      ++arg_i;
      if (const char* error = args.Scorer(opts)) return Error(error);
    } else {
      return Error("ERR unknown search option");
    }
  }

  return true;
}

// Non-owning view of one query's results. Filtering preserves order and scores.
struct SearchMatches {
  std::vector<std::string>& ids;
  std::vector<ScoredResult>& scores;
  bool withscores;

  void KeepOnly(const std::unordered_set<std::string>& allowed) {
    if (withscores) {
      std::erase_if(scores, [&](const ScoredResult& hit) { return !allowed.contains(hit.doc_id); });
    } else {
      std::erase_if(ids, [&](const std::string& id) { return !allowed.contains(id); });
    }
  }

  void Clear() {
    scores.clear();
    ids.clear();
  }
};

template <typename Options>
static const char* ApplyNumericFilters(const IndexEntry& entry, const Options& opts, SearchMatches& matches) {
  for (const auto& nf : opts.numeric_filters) {
    const auto* field = entry.spec.FindField(nf.field);
    if (!field || field->type != FieldType::kNumeric) return "ERR FILTER field is not a NUMERIC field";
    const auto* index = entry.numeric_indices.Get(nf.field);
    if (!index) {
      matches.Clear();
      break;
    }
    auto hits = index->RangeQuery(nf.min, nf.min_exclusive, nf.max, nf.max_exclusive);
    matches.KeepOnly(std::unordered_set<std::string>(hits.begin(), hits.end()));
  }
  return nullptr;
}

// Apply ordinary query options before sorting, pagination or slot filtering.
// Discard partially filtered results on error. KNN filters candidates separately.
template <typename Options>
static const char* ApplySearchFilters(const IndexEntry& entry, const Options& opts, std::vector<std::string>& ids,
                                      std::vector<ScoredResult>& scores) {
  SearchMatches matches{ids, scores, opts.withscores};
  if (opts.has_inkeys) {
    matches.KeepOnly(std::unordered_set<std::string>(opts.inkeys.begin(), opts.inkeys.end()));
  }
  if (const char* error = ApplyNumericFilters(entry, opts, matches)) return error;
  if (!opts.has_geofilter) return nullptr;

  const auto* field = entry.spec.FindField(opts.geofilter_field);
  if (!field || field->type != FieldType::kGeo) return "ERR GEOFILTER field is not a GEO field";
  const auto* index = entry.geo_indices.Get(opts.geofilter_field);
  if (!index) {
    matches.Clear();
    return nullptr;
  }
  const double meters = opts.geofilter_radius * GeoUnitToMeters(static_cast<GeoUnit>(opts.geofilter_unit));
  auto hits = index->RadiusQuery(opts.geofilter_lon, opts.geofilter_lat, meters);
  std::unordered_set<std::string> allowed;
  allowed.reserve(hits.size());
  for (const auto& hit : hits) allowed.insert(hit.doc_id);
  matches.KeepOnly(allowed);
  return nullptr;
}

static bool CanSliceSearch(const SearchOptions& opts) {
  return !opts.has_sortby && !opts.has_inkeys && opts.numeric_filters.empty() && !opts.has_geofilter &&
         opts.has_limit && opts.limit_offset >= 0 && opts.limit_count >= 0;
}

static bool ShouldOffloadSearch(const QueryNode& root, const IndexEntry& entry, const SearchOptions& opts) {
  size_t threshold = GetAsyncMinDocs();
  if (!threshold) return false;
  if (threshold > 1 && CanSliceSearch(opts) && !opts.has_highlight && !opts.has_summarize) {
    if (!opts.withscores && root.type == QueryNode::Type::kTextMatch && !root.is_phrase && root.text_terms.size() == 1)
      return false;
    if (IsFastSyncAndQuery(root, opts.withscores)) return false;
  }
  std::shared_lock<std::shared_mutex> lock(entry.Mutex());
  return entry.doc_store.Size() >= threshold;
}

static bool TrySearchSlice(const QueryNode& root, const IndexEntry& e, const SearchOptions& opts,
                           const QueryOptions& qopts, std::vector<std::string>& ids, size_t& total,
                           std::string& error) {
  if (!CanSliceSearch(opts)) return false;
  if (TrySingleTermLimitFastPath(root, e, opts, qopts, ids, total)) return true;
  return TryEvaluateFastAndLimit(root, e.spec, e.doc_store, e.tag_indices, e.numeric_indices, e.text_indices, qopts,
                                 &e.synonyms, static_cast<size_t>(opts.limit_offset),
                                 static_cast<size_t>(opts.limit_count), ids, total, error);
}

struct HigherScoreFirst {
  bool operator()(const ScoredResult& a, const ScoredResult& b) const {
    return a.score != b.score ? a.score > b.score : a.doc_id < b.doc_id;
  }
};

static void SortScorePage(std::vector<ScoredResult>& scored_results, const SearchOptions& opts) {
  size_t need = scored_results.size();
  if (opts.has_limit && opts.limit_offset >= 0 && opts.limit_count >= 0) {
    uint64_t off_u = static_cast<uint64_t>(opts.limit_offset);
    uint64_t cnt_u = static_cast<uint64_t>(opts.limit_count);
    if (cnt_u <= std::numeric_limits<uint64_t>::max() - off_u && off_u + cnt_u < static_cast<uint64_t>(need)) {
      need = static_cast<size_t>(off_u + cnt_u);
    }
  }
  if (need < scored_results.size()) {
    std::partial_sort(scored_results.begin(), scored_results.begin() + static_cast<ptrdiff_t>(need),
                      scored_results.end(), HigherScoreFirst{});
  } else {
    std::sort(scored_results.begin(), scored_results.end(), HigherScoreFirst{});
  }
}

// LIMIT 0 0 has no rows to encode, even when score or payload flags are set.
static int ReplySearchCount(ValkeyModuleCtx* ctx, long long total) {
  if (IsResp3Client(ctx)) {
    ValkeyModule_ReplyWithMap(ctx, 3);
    ValkeyModule_ReplyWithSimpleString(ctx, "total_results");
    ValkeyModule_ReplyWithLongLong(ctx, total);
    ValkeyModule_ReplyWithSimpleString(ctx, "results");
    ValkeyModule_ReplyWithArray(ctx, 0);
    ValkeyModule_ReplyWithSimpleString(ctx, "warning");
    ValkeyModule_ReplyWithArray(ctx, 0);
  } else {
    ValkeyModule_ReplyWithArray(ctx, 1);
    ValkeyModule_ReplyWithLongLong(ctx, total);
  }
  return VALKEYMODULE_OK;
}

// A worker reports "timeout", while the blocked-client callback uses "timed out".
// ON_TIMEOUT RETURN sends the same one-element array on both protocols.
static int ReplySearchTimeout(ValkeyModuleCtx* ctx, const char* error) {
  if (!IsOnTimeoutReturn()) return ValkeyModule_ReplyWithError(ctx, error);
  ValkeyModule_ReplyWithArray(ctx, 1);
  ValkeyModule_ReplyWithLongLong(ctx, 0);
  return VALKEYMODULE_OK;
}

static int AsyncSearchTimeoutCb(ValkeyModuleCtx* ctx, ValkeyModuleString**, int) {
  return ReplySearchTimeout(ctx, "ERR query timed out");
}

namespace {

using SearchTerms = std::unordered_set<std::string>;

// Own all input needed after dispatch. Bind QueryOptions' borrowed pointers
// only while parsing or evaluating, never across a move into a worker.
struct SearchRequest {
  SearchOptions opts;
  SearchParams params;
  QueryOptions query;
  ParsedQuery parsed;
  SearchTerms terms;
  std::optional<SearchTerms> dictionary;
  std::vector<float> query_vector;
};

void SetDefaultSearchLimit(SearchOptions& opts, const ParsedQuery& parsed) {
  if (opts.has_limit || parsed.has_knn) return;
  opts.has_limit = true;
  opts.limit_offset = 0;
  opts.limit_count = 10;
}

bool CountOnly(const SearchOptions& opts) {
  return opts.has_limit && opts.limit_offset == 0 && opts.limit_count == 0;
}

// Caller holds the index read lock. Keep the dictionary snapshot owned by
// the request and bind its address only during parsing or evaluation.
std::optional<SearchTerms> CopyDictionaryLocked(const IndexEntry& entry) {
  if (entry.spec.custom_dict.empty()) return std::nullopt;
  std::shared_lock lock(GetTermDictsMutex());
  auto it = GetTermDicts().find(entry.spec.custom_dict);
  if (it == GetTermDicts().end()) return std::nullopt;
  return it->second.Terms();
}

void ConfigureQueryLocked(const IndexEntry& entry, const SearchOptions& opts, QueryOptions& qopts,
                          std::optional<SearchTerms>& dictionary) {
  qopts.schema = entry.query_schema;
  qopts.language = opts.has_language ? opts.language : entry.spec.language;
  qopts.dialect = opts.has_dialect ? opts.dialect : GetDefaultDialect();
  qopts.scorer = opts.scorer;
  qopts.max_expansions = GetMaxExpansions();
  qopts.min_stem_len = GetMinStemLen();
  dictionary = CopyDictionaryLocked(entry);
}

void ConfigureSearch(const IndexEntry& entry, SearchRequest& request) {
  auto& opts = request.opts;
  auto& qopts = request.query;
  qopts.max_knn_k = GetMaxSearchResults();
  {
    std::shared_lock<std::shared_mutex> idx_lk(entry.Mutex());
    qopts.nostopwords = opts.nostopwords || opts.verbatim;
    qopts.infields = opts.infields;
    qopts.slop = opts.slop;
    qopts.has_slop = opts.has_slop;
    qopts.inorder = opts.inorder;
    qopts.stem = !opts.verbatim;
    ConfigureQueryLocked(entry, opts, qopts, request.dictionary);
    if (entry.spec.nohl || entry.spec.nooffsets) {
      opts.has_highlight = false;
    }
  }
  if (opts.timeout_ms > 0) {
    qopts.deadline_ms = SaturatingAddMs(NowMs(), static_cast<int64_t>(opts.timeout_ms));
  }
  entry.RecordQueryUse(qopts.dialect);
}

// Both the coordinator and FT.PROFILE use the same first-phase request.
// The caller supplies the scatter cap (unbounded for standalone PROFILE).
const char* BuildSearchPhase1(gemini_search::RpcSearchPhase1Request& phase, const ParsedQuery& parsed,
                              const SearchOptions& opts, const SearchParams& params, int dialect, size_t max_scatter) {
  phase.count_only = CountOnly(opts);
  if (phase.count_only) {
    phase.limit_k = 0;
  } else if (parsed.has_knn) {
    if (parsed.knn_k > max_scatter) return "ERR KNN K exceeds CLUSTER_MAX_SCATTER_LIMIT";
    phase.limit_k = parsed.knn_k;
  } else {
    const auto offset = static_cast<uint64_t>(opts.limit_offset);
    const auto count = static_cast<uint64_t>(opts.limit_count);
    if (offset > max_scatter || count > max_scatter - offset) {
      return "ERR LIMIT offset + count exceeds CLUSTER_MAX_SCATTER_LIMIT";
    }
    phase.limit_k = offset + std::min<uint64_t>(count, GetMaxSearchResults());
  }
  phase.params.reserve(params.size());
  for (const auto& [key, value] : params) phase.params.emplace_back(key, value);
  phase.remaining_timeout_ms = static_cast<int64_t>(opts.timeout_ms);
  phase.withscores = opts.withscores;
  phase.verbatim = opts.verbatim;
  phase.nostopwords = opts.nostopwords;
  phase.inorder = opts.inorder;
  phase.slop = opts.slop;
  phase.has_slop = opts.has_slop;
  phase.dialect = dialect;
  phase.scorer = static_cast<uint8_t>(opts.scorer);
  phase.has_language = opts.has_language;
  phase.language = opts.language;
  phase.infields = opts.infields;
  phase.has_inkeys = opts.has_inkeys;
  phase.inkeys = opts.inkeys;
  phase.has_sortby = opts.has_sortby;
  phase.sortby_field = opts.sortby_field;
  phase.sortby_desc = opts.sortby_desc;
  phase.numeric_filters.reserve(opts.numeric_filters.size());
  for (const auto& nf : opts.numeric_filters) {
    phase.numeric_filters.push_back({nf.field, nf.min, nf.max, nf.min_exclusive, nf.max_exclusive});
  }
  phase.has_geofilter = opts.has_geofilter;
  phase.geofilter_field = opts.geofilter_field;
  phase.geofilter_lon = opts.geofilter_lon;
  phase.geofilter_lat = opts.geofilter_lat;
  phase.geofilter_radius = opts.geofilter_radius;
  phase.geofilter_unit = static_cast<uint8_t>(opts.geofilter_unit);

  return nullptr;
}

// Check the local schema under the read lock before sending any RPCs.
const char* ValidateClusterSearch(const IndexEntry& entry, const SearchRequest& request) {
  std::shared_lock lock(entry.Mutex());
  if (request.parsed.has_knn) {
    std::vector<float> query_vector;
    return DecodeKnnQuery(entry.spec, request.parsed, request.params, query_vector);
  }
  const auto& opts = request.opts;
  for (const auto& filter : opts.numeric_filters) {
    const auto* field = entry.spec.FindField(filter.field);
    if (!field || field->type != FieldType::kNumeric) return "ERR FILTER field is not a NUMERIC field";
  }
  if (opts.has_geofilter) {
    const auto* field = entry.spec.FindField(opts.geofilter_field);
    if (!field || field->type != FieldType::kGeo) return "ERR GEOFILTER field is not a GEO field";
  }
  if (opts.has_sortby && !entry.spec.FindField(opts.sortby_field)) return "ERR SORTBY field not in schema";
  return nullptr;
}

void ConfigureFetch(gemini_search::RpcFetchDocsRequest& fetch, const std::string& index_name,
                    const SearchOptions& opts) {
  fetch.index_name = index_name;
  fetch.nocontent = opts.nocontent;
  fetch.withpayloads = opts.withpayloads;
  fetch.has_return = opts.has_return;
  fetch.return_fields = opts.return_fields;
  fetch.return_aliases.reserve(opts.return_aliases.size());
  for (const auto& [k, v] : opts.return_aliases) {
    fetch.return_aliases.emplace_back(k, v);
  }
}

int DispatchClusterSearch(ValkeyModuleCtx* ctx, const std::string& index_name, const std::string& query,
                          const SearchRequest& request) {
  const auto& parsed = request.parsed;
  const auto& opts = request.opts;
  gemini_search::ClusterSearchPlan plan;
  plan.phase1_req.index_name = index_name;
  plan.phase1_req.query_str = query;
  if (const char* error = BuildSearchPhase1(plan.phase1_req, parsed, opts, request.params, request.query.dialect,
                                            GetClusterMaxScatterLimit())) {
    return ValkeyModule_ReplyWithError(ctx, error);
  }
  plan.timeout_ms = plan.phase1_req.remaining_timeout_ms;
  ConfigureFetch(plan.fetch_template, index_name, opts);
  plan.fetch_template.has_highlight = opts.has_highlight;
  plan.fetch_template.highlight_fields = opts.highlight_fields;
  plan.fetch_template.highlight_open = opts.highlight_open;
  plan.fetch_template.highlight_close = opts.highlight_close;
  plan.fetch_template.has_summarize = opts.has_summarize;
  plan.fetch_template.summarize_fields = opts.summarize_fields;
  plan.fetch_template.summarize_frags = opts.summarize_frags;
  plan.fetch_template.summarize_len = opts.summarize_len;
  plan.fetch_template.summarize_separator = opts.summarize_separator;
  plan.fetch_template.query_terms.assign(request.terms.begin(), request.terms.end());

  plan.is_knn = parsed.has_knn;
  plan.knn_k = parsed.knn_k;
  plan.knn_score_alias = parsed.knn_score_alias.empty() ? "__vec_score" : parsed.knn_score_alias;
  plan.has_limit = opts.has_limit;
  plan.limit_offset = opts.has_limit ? static_cast<size_t>(opts.limit_offset) : 0;
  plan.limit_count = (opts.has_limit && opts.limit_count >= 0) ? static_cast<size_t>(opts.limit_count) : 0;
  plan.withscores = opts.withscores;
  plan.explainscore = opts.explainscore;
  plan.scorer_name = opts.scorer_name;
  plan.withsortkeys = opts.withsortkeys;
  plan.has_sortby = opts.has_sortby;
  plan.withpayloads = opts.withpayloads;
  plan.nocontent = opts.nocontent;

  return gemini_search::ExecuteClusterSearch(ctx, std::move(plan));
}

// A slice is already paginated. WAND and the SORTABLE index return prefixes,
// with the full hit count supplied separately. Only full sets need recounting.
enum class SearchSelection { kFull, kSlice, kSortedPrefix, kWand };

struct SearchPage {
  std::vector<std::string> ids;
  std::vector<ScoredResult> scores;
  std::vector<KnnResult> nearest;
  RangeDistances distances;
  size_t total = 0;
  SearchSelection selection = SearchSelection::kFull;

  size_t Size() const { return ids.size() + scores.size() + nearest.size(); }
};

SearchSelection SelectMatches(const IndexEntry& entry, const QueryNode& root, const SearchOptions& opts,
                              const QueryOptions& query, const SearchParams& params, SearchPage& page,
                              std::string& error) {
  if (opts.withscores) {
    if (TryEvaluateWandTopK(root, entry, opts, query, page.scores, &page.total)) return SearchSelection::kWand;
    page.scores = EvaluateQueryScored(root, entry.spec, entry.doc_store, entry.tag_indices, entry.numeric_indices,
                                      entry.text_indices, entry.geo_indices, error, query, &entry.geoshape_indices,
                                      &params, &entry.vector_indices, &entry.synonyms);
  } else if (TrySearchSlice(root, entry, opts, query, page.ids, page.total, error)) {
    return SearchSelection::kSlice;
  } else if (TryMatchAllSortByFastPath(root, entry, opts, page.ids, page.total)) {
    return SearchSelection::kSortedPrefix;
  } else {
    page.ids = EvaluateQuery(root, entry.spec, entry.doc_store, entry.tag_indices, entry.numeric_indices,
                             entry.text_indices, entry.geo_indices, error, query, &entry.geoshape_indices, &params,
                             &entry.vector_indices, &entry.synonyms);
  }
  return SearchSelection::kFull;
}

// Caller holds the index read lock through projection. Consume query options
// here so that all evaluation-only pointers expire before the page is returned.
// On error, discard the page without sorting or returning partial matches.
std::string EvaluateSearchPage(const IndexEntry& entry, SearchRequest& request, SearchPage& page) {
  const auto& opts = request.opts;
  auto query = std::move(request.query);
  if (request.dictionary) query.custom_dict = &*request.dictionary;
  std::string error;
  if (request.parsed.has_knn) {
    page.nearest = RunKnnQuery(entry, request.parsed, query, request.params, request.query_vector, error,
                               opts.has_inkeys ? &opts.inkeys : nullptr);
  } else {
    if (!opts.nocontent) query.range_distances = &page.distances;
    page.selection = SelectMatches(entry, request.parsed.root, opts, query, request.params, page, error);
  }
  if (!error.empty()) return error;
  if (query.deadline_ms > 0 && NowMs() >= query.deadline_ms) return "ERR query timeout";
  if (!request.parsed.has_knn) {
    if (const char* filter_error = ApplySearchFilters(entry, opts, page.ids, page.scores)) return filter_error;
  }
  if (page.selection == SearchSelection::kFull) page.total = page.Size();
  return {};
}

std::string SearchSortKey(const Document* doc, const std::string& field) {
  if (doc) {
    auto it = doc->fields.find(field);
    if (it != doc->fields.end()) return gemini_search::ToStdString(it->second);
  }
  return {};
}

const char* SortScoredMatches(std::vector<ScoredResult>& scores, const IndexEntry& entry, const SearchOptions& opts) {
  if (!opts.has_sortby) {
    SortScorePage(scores, opts);
    return nullptr;
  }
  const auto* field = entry.spec.FindField(opts.sortby_field);
  if (!field) return "ERR SORTBY field not in schema";
  const bool numeric = field->type == FieldType::kNumeric;
  std::sort(scores.begin(), scores.end(), [&](const ScoredResult& a, const ScoredResult& b) {
    const auto va = SearchSortKey(entry.doc_store.Get(a.doc_id), opts.sortby_field);
    const auto vb = SearchSortKey(entry.doc_store.Get(b.doc_id), opts.sortby_field);
    if (numeric) {
      const double na = ParseSortableDouble(va);
      const double nb = ParseSortableDouble(vb);
      if (na != nb) return opts.sortby_desc ? na > nb : na < nb;
    } else if (va != vb) {
      return opts.sortby_desc ? va > vb : va < vb;
    }
    return a.doc_id < b.doc_id;
  });
  return nullptr;
}

// Count-only callers stop before SORTBY validation. KNN has already applied
// its own candidate cap and must not inherit the ordinary result cap.
std::string PaginateSearch(const IndexEntry& entry, const SearchRequest& request, SearchPage& page) {
  const auto& opts = request.opts;
  if (request.parsed.has_knn) {
    if (opts.has_limit) SliceByLimit(page.nearest, opts.limit_offset, opts.limit_count);
    return {};
  }
  if (opts.withscores) {
    if (const char* error = SortScoredMatches(page.scores, entry, opts)) return error;
  } else if (opts.has_sortby && page.selection != SearchSelection::kSortedPrefix) {
    std::string error;
    if (!SortResultIdsByField(page.ids, entry, opts, error)) return error;
  }
  auto limit = [&](auto& rows) {
    if (opts.has_limit && page.selection != SearchSelection::kSlice) {
      SliceByLimit(rows, opts.limit_offset, opts.limit_count);
    }
    const size_t cap = GetMaxSearchResults();
    if (rows.size() > cap) rows.resize(cap);
  };
  if (opts.withscores) {
    limit(page.scores);
  } else {
    limit(page.ids);
  }
  return {};
}

void ReplySearchScore(ValkeyModuleCtx* ctx, const SearchOptions& opts, double score, bool resp3) {
  if (resp3) {
    ValkeyModule_ReplyWithSimpleString(ctx, "score");
    ValkeyModule_ReplyWithDouble(ctx, score);
    return;
  }
  const auto value = std::to_string(score);
  if (opts.explainscore) ValkeyModule_ReplyWithArray(ctx, 2);
  ValkeyModule_ReplyWithCString(ctx, value.c_str());
  if (opts.explainscore) {
    const std::string explanation = opts.scorer_name + "(score=" + value + ")";
    ValkeyModule_ReplyWithArray(ctx, 1);
    ValkeyModule_ReplyWithCString(ctx, explanation.c_str());
  }
}

bool EmitSearchSortKey(const SearchOptions& opts, bool knn) {
  return !knn && !opts.withscores && opts.withsortkeys && opts.has_sortby;
}

// Both reply paths write the same row envelope. Synchronous fields are read
// under the index lock. Worker fields are owned by the blocked-client holder.
class SearchReply {
 public:
  SearchReply(ValkeyModuleCtx* ctx, const SearchOptions& opts, bool knn, long long total, long returned)
      : ctx_(ctx),
        opts_(opts),
        resp3_(IsResp3Client(ctx)),
        scores_(!knn && opts.withscores),
        sortkeys_(EmitSearchSortKey(opts, knn)),
        width_(1 + scores_ + sortkeys_ + opts.withpayloads + !opts.nocontent) {
    if (resp3_) {
      ValkeyModule_ReplyWithMap(ctx_, 3);
      ValkeyModule_ReplyWithSimpleString(ctx_, "total_results");
      ValkeyModule_ReplyWithLongLong(ctx_, total);
      ValkeyModule_ReplyWithSimpleString(ctx_, "results");
      ValkeyModule_ReplyWithArray(ctx_, returned);
    } else {
      ValkeyModule_ReplyWithArray(ctx_, 1 + returned * width_);
      ValkeyModule_ReplyWithLongLong(ctx_, total);
    }
  }

  bool IsResp3() const { return resp3_; }

  void BeginRow(const std::string& id, double score, const std::string& sort_key, bool has_payload,
                std::string_view payload) const {
    if (resp3_) {
      ValkeyModule_ReplyWithMap(ctx_, width_);
      ValkeyModule_ReplyWithSimpleString(ctx_, "id");
    }
    ValkeyModule_ReplyWithStringBuffer(ctx_, id.data(), id.size());
    if (scores_) ReplySearchScore(ctx_, opts_, score, resp3_);
    if (sortkeys_) {
      if (resp3_) ValkeyModule_ReplyWithSimpleString(ctx_, "sortkey");
      ValkeyModule_ReplyWithStringBuffer(ctx_, sort_key.data(), sort_key.size());
    }
    if (opts_.withpayloads) {
      if (resp3_) ValkeyModule_ReplyWithSimpleString(ctx_, "payload");
      if (has_payload)
        ValkeyModule_ReplyWithStringBuffer(ctx_, payload.data(), payload.size());
      else
        ValkeyModule_ReplyWithNull(ctx_);
    }
    if (resp3_ && !opts_.nocontent) ValkeyModule_ReplyWithSimpleString(ctx_, "extra_attributes");
  }

  int Finish() const {
    if (resp3_) {
      ValkeyModule_ReplyWithSimpleString(ctx_, "warning");
      ValkeyModule_ReplyWithArray(ctx_, 0);
    }
    return VALKEYMODULE_OK;
  }

 private:
  ValkeyModuleCtx* ctx_;
  const SearchOptions& opts_;
  bool resp3_;
  bool scores_;
  bool sortkeys_;
  long width_;
};

// Borrow the matching distance only while visiting a row. KNN always supplies
// one, whereas a vector range can be just one branch of a larger expression.
template <class Visitor>
void VisitSearchPage(const IndexEntry& entry, const SearchRequest& request, const SearchPage& page, Visitor visit) {
  const auto& opts = request.opts;
  const bool sortkeys = EmitSearchSortKey(opts, request.parsed.has_knn);
  const bool need_doc = !opts.nocontent || opts.withpayloads || sortkeys;
  auto emit = [&](const std::string& id, double score, const float* distance) {
    const auto* doc = need_doc ? entry.doc_store.Get(id) : nullptr;
    visit(id, score, distance, doc, sortkeys ? SearchSortKey(doc, opts.sortby_field) : std::string{});
  };
  auto distance = [&](const std::string& id) -> const float* {
    const auto& values = page.distances.values;
    if (values.empty()) return nullptr;
    auto it = values.find(id);
    return it == values.end() ? nullptr : &it->second;
  };
  for (const auto& hit : page.nearest) emit(hit.doc_id, 0.0, &hit.score);
  for (const auto& hit : page.scores) emit(hit.doc_id, hit.score, distance(hit.doc_id));
  for (const auto& id : page.ids) emit(id, 0.0, distance(id));
}

std::string SearchDistanceName(const ParsedQuery& parsed, const SearchPage& page) {
  if (!parsed.has_knn) return page.distances.alias;
  return parsed.knn_score_alias.empty() ? "__vec_score" : parsed.knn_score_alias;
}

int ReplyLocalPage(ValkeyModuleCtx* ctx, const IndexEntry& entry, const SearchRequest& request,
                   const SearchPage& page) {
  const auto& opts = request.opts;
  const bool knn = request.parsed.has_knn;
  SearchReply reply(ctx, opts, knn, static_cast<long long>(page.total), static_cast<long>(page.Size()));
  const auto distance_name = SearchDistanceName(request.parsed, page);
  // Preserve legacy KNN highlighting: only synchronous RESP2 uses query terms.
  const SearchTerms empty;
  const auto& terms = knn && reply.IsResp3() ? empty : request.terms;
  VisitSearchPage(
      entry, request, page,
      [&](const std::string& id, double score, const float* distance, const Document* doc, const std::string& key) {
        reply.BeginRow(id, score, key, doc && doc->has_payload,
                       doc ? std::string_view(doc->payload) : std::string_view{});
        if (opts.nocontent) return;
        if (distance) {
          const auto value = std::to_string(*distance);
          ReplyWithDocFields(ctx, doc, opts, &value, terms, distance_name);
        } else {
          ReplyWithDocFields(ctx, doc, opts, nullptr, terms);
        }
      });
  return reply.Finish();
}

int ReplySearchError(ValkeyModuleCtx* ctx, const std::string& error) {
  if (error.find("timeout") != std::string::npos) return ReplySearchTimeout(ctx, error.c_str());
  return ValkeyModule_ReplyWithError(ctx, error.c_str());
}

int RunSynchronousSearch(ValkeyModuleCtx* ctx, const IndexEntry& entry, SearchRequest& request) {
  gemini_search::ScopedQueryDeadline deadline(request.query.deadline_ms);
  std::shared_lock lock(entry.Mutex());
  SearchPage page;
  auto error = EvaluateSearchPage(entry, request, page);
  if (!error.empty()) {
    if (request.parsed.has_knn) return ReplyQueryError(ctx, error.c_str());
    return ReplySearchError(ctx, error);
  }
  if (CountOnly(request.opts)) {
    const auto total = static_cast<long long>(page.total);
    if (!request.parsed.has_knn && request.opts.withscores) {
      // Historically a single-element array even for a synchronous RESP3 client.
      ValkeyModule_ReplyWithArray(ctx, 1);
      ValkeyModule_ReplyWithLongLong(ctx, total);
      return VALKEYMODULE_OK;
    }
    return ReplySearchCount(ctx, total);
  }
  error = PaginateSearch(entry, request, page);
  if (!error.empty()) return ValkeyModule_ReplyWithError(ctx, error.c_str());
  return ReplyLocalPage(ctx, entry, request, page);
}

struct AsyncSearchRow {
  std::string doc_id;
  double score = 0;
  std::string sort_key;
  bool has_payload = false;
  std::string payload;
  std::vector<std::pair<std::string, std::string>> fields;
};

struct AsyncSearchContext {
  std::mutex mu;
  ValkeyModuleBlockedClient* bc = nullptr;
  bool cancelled = false;
  bool knn = false;
  std::string error;
  long long total_count = 0;
  SearchOptions opts;
  std::vector<AsyncSearchRow> rows;
};

void StoreSearchPage(const IndexEntry& entry, const SearchRequest& request, const SearchPage& page,
                     AsyncSearchContext& result) {
  const auto& opts = request.opts;
  const auto distance_name = DistanceOutputName(opts, SearchDistanceName(request.parsed, page));
  result.rows.reserve(page.Size());
  VisitSearchPage(
      entry, request, page,
      [&](const std::string& id, double score, const float* distance, const Document* doc, std::string sort_key) {
        auto& row = result.rows.emplace_back();
        row.doc_id = id;
        row.score = score;
        row.sort_key = std::move(sort_key);
        if (doc && opts.withpayloads && doc->has_payload) {
          row.has_payload = true;
          row.payload = doc->payload;
        }
        if (opts.nocontent) return;
        if (doc) {
          auto keys = SearchFieldNames(*doc, opts);
          row.fields.reserve(keys.size());
          for (const auto& key : keys) {
            const auto alias = opts.return_aliases.find(key);
            const auto& name = alias == opts.return_aliases.end() ? key : alias->second;
            auto it = doc->fields.find(key);
            std::string value = it == doc->fields.end() ? "" : gemini_search::ToStdString(it->second);
            if (!result.knn) FormatSearchText(value, key, opts, request.terms);
            row.fields.emplace_back(name, std::move(value));
          }
        }
        if (distance && (doc || result.knn)) {
          ProjectDistance(row.fields, distance_name, *distance, opts.explainscore, opts.scorer_name);
        }
      });
}

int ReplyAsyncSearch(ValkeyModuleCtx* ctx, const AsyncSearchContext& result) {
  if (!result.error.empty()) return ReplySearchError(ctx, result.error);
  if (CountOnly(result.opts)) return ReplySearchCount(ctx, result.total_count);
  SearchReply reply(ctx, result.opts, result.knn, result.total_count, static_cast<long>(result.rows.size()));
  for (const auto& row : result.rows) {
    reply.BeginRow(row.doc_id, row.score, row.sort_key, row.has_payload, row.payload);
    if (result.opts.nocontent) continue;
    ReplyWithMapOrArray(ctx, static_cast<long>(row.fields.size()));
    for (const auto& [key, value] : row.fields) {
      ValkeyModule_ReplyWithStringBuffer(ctx, key.data(), key.size());
      ValkeyModule_ReplyWithStringBuffer(ctx, value.data(), value.size());
    }
  }
  return reply.Finish();
}

// Only owned result data survives this function. Release the index lock and
// deadline before unblocking the client, including on every error path.
void RunSearchWorker(const std::string& name, const std::shared_ptr<IndexEntry>& entry, SearchRequest& request,
                     AsyncSearchContext& result) {
  if (!IsCurrentIndex(name, entry)) {
    result.error = "ERR index changed during query";
    return;
  }
  gemini_search::ScopedQueryDeadline deadline(request.query.deadline_ms);
  std::shared_lock lock(entry->Mutex());
  SearchPage page;
  result.error = EvaluateSearchPage(*entry, request, page);
  if (!result.error.empty()) return;
  result.total_count = static_cast<long long>(page.total);
  if (CountOnly(request.opts)) return;
  result.error = PaginateSearch(*entry, request, page);
  if (result.error.empty()) StoreSearchPage(*entry, request, page, result);
}

// Keep separate registries for KNN and ordinary queries, including their
// original callback errors when a blocked client has no private data.
enum class SearchKind { kKnn, kRegular };

template <SearchKind Kind>
int SubmitSearch(ValkeyModuleCtx* ctx, const std::string& name, const std::shared_ptr<IndexEntry>& entry,
                 SearchRequest&& request) {
  constexpr bool knn = Kind == SearchKind::kKnn;
  static BlockedClientRegistry<AsyncSearchContext> registry;
  using Holder = std::shared_ptr<AsyncSearchContext>;
  auto reply = [](ValkeyModuleCtx* client, ValkeyModuleString**, int) {
    auto* holder = static_cast<Holder*>(ValkeyModule_GetBlockedClientPrivateData(client));
    if (!holder || !*holder) {
      return ValkeyModule_ReplyWithError(client,
                                         knn ? "ERR async query internal error" : "ERR async search internal error");
    }
    return ReplyAsyncSearch(client, **holder);
  };
  auto release = [](ValkeyModuleCtx*, void* priv) { delete static_cast<Holder*>(priv); };
  auto disconnect = [](ValkeyModuleCtx*, ValkeyModuleBlockedClient* client) { registry.OnDisconnect(client); };

  // Only the worker enforces the deadline. A module timer could race UnblockClient.
  auto* bc = ValkeyModule_BlockClient(ctx, reply, AsyncSearchTimeoutCb, release, 0);
  if (!bc) {
    return ValkeyModule_ReplyWithError(
        ctx, knn ? "ERR failed to block client for async KNN" : "ERR failed to block client for async search");
  }
  auto result = std::make_shared<AsyncSearchContext>();
  result->bc = bc;
  result->knn = knn;
  registry.Register(bc, result);
  ValkeyModule_SetDisconnectCallback(bc, disconnect);
  GetSearchExecutor().Submit([result, bc, name, entry, request = std::move(request)]() mutable {
    {
      std::lock_guard lock(result->mu);
      if (result->cancelled) return;
    }
    RunSearchWorker(name, entry, request, *result);
    result->opts = std::move(request.opts);
    registry.Unblock(result, bc);
  });
  return VALKEYMODULE_OK;
}

}  // namespace

int FtSearchCommand(ValkeyModuleCtx* ctx, ValkeyModuleString** argv, int argc) {
  if (argc < 3) return ValkeyModule_WrongArity(ctx);
  ValkeyModule_AutoMemory(ctx);
  const auto name = ResolveAlias(std::string(ArgView(argv[1])));
  auto entry = GetIndexEntryShared(name);
  if (!entry) return ValkeyModule_ReplyWithError(ctx, "ERR index not found");

  const std::string query(ArgView(argv[2]));
  SearchRequest request;
  auto& opts = request.opts;
  if (!ParseSearchOptions(ctx, argv, 3, argc, opts, request.params)) return VALKEYMODULE_OK;
  TouchIndex(*entry);
  ConfigureSearch(*entry, request);
  auto& parsed = request.parsed;
  auto& qopts = request.query;
  qopts.params = &request.params;
  if (request.dictionary) qopts.custom_dict = &*request.dictionary;
  std::string error;
  if (!ParseQuery(query, parsed, error, qopts)) return ValkeyModule_ReplyWithError(ctx, error.c_str());
  qopts.params = nullptr;
  qopts.custom_dict = nullptr;
  if (parsed.has_knn) {
    std::shared_lock lock(entry->Mutex());
    if (const char* err = AddKnnFilters(parsed, entry->spec, opts)) return ValkeyModule_ReplyWithError(ctx, err);
  }
  SetDefaultSearchLimit(opts, parsed);
  if (opts.has_highlight || opts.has_summarize) CollectQueryTerms(parsed.root, request.terms);

  if (gemini_search::ClusterManager::Instance().IsClusterScatterEnabled()) {
    if (const char* err = ValidateClusterSearch(*entry, request)) return ValkeyModule_ReplyWithError(ctx, err);
    return DispatchClusterSearch(ctx, name, query, request);
  }

  bool offload;
  if (parsed.has_knn) {
    std::shared_lock lock(entry->Mutex());
    if (const char* err = DecodeKnnQuery(entry->spec, parsed, request.params, request.query_vector)) {
      return ValkeyModule_ReplyWithError(ctx, err);
    }
    const size_t threshold = GetAsyncMinDocs();
    offload = threshold > 0 && entry->doc_store.Size() >= threshold && entry->vector_indices.Get(parsed.knn_field);
  } else {
    offload = ShouldOffloadSearch(parsed.root, *entry, opts);
  }
  if (offload) {
    if (parsed.has_knn) return SubmitSearch<SearchKind::kKnn>(ctx, name, entry, std::move(request));
    return SubmitSearch<SearchKind::kRegular>(ctx, name, entry, std::move(request));
  }
  return RunSynchronousSearch(ctx, *entry, request);
}

// ============================================================================
// Phase 68: Lock-only Shard Search Phase 1 & FetchDocs helpers (zero Redis GIL)
// ============================================================================

static std::bitset<16384> BuildAssignedSlotMask(
    const std::vector<std::pair<uint16_t, uint16_t>>& assigned_slots) {
  std::bitset<16384> mask;
  for (const auto& [lo, hi] : assigned_slots) {
    uint16_t end = std::min<uint16_t>(hi, 16383);
    for (uint16_t s = lo; s <= end; ++s) mask.set(s);
  }
  return mask;
}

template <class T, class DocId>
static void FilterAssignedSlots(std::vector<T>& rows, const std::vector<std::pair<uint16_t, uint16_t>>& slots,
                                DocId id) {
  if (slots.empty() || rows.empty()) return;
  if (rows.size() <= 256 || slots.size() <= 8) {
    std::erase_if(rows, [&](const T& r) { return !SlotInRanges(gemini_search::ComputeClusterHashSlot(id(r)), slots); });
    return;
  }
  const auto allowed = BuildAssignedSlotMask(slots);
  std::erase_if(rows, [&](const T& r) { return !allowed.test(gemini_search::ComputeClusterHashSlot(id(r))); });
}

static gemini_search::RpcSearchPhase1Response ExecuteParsedSearchPhase1(
    const gemini_search::RpcSearchPhase1Request& req, const IndexEntry& entry, QueryOptions qopts,
    ParsedQuery& parsed, std::unordered_map<std::string, std::string>& params) {
  gemini_search::RpcSearchPhase1Response resp;
  // ── KNN / Filtered HNSW path ──
  if (parsed.has_knn) {
    if (auto* err = AddKnnFilters(parsed, entry.spec, req)) {
      resp.ok = false;
      resp.error_msg = err;
      return resp;
    }
    std::vector<float> qvec;
    if (const auto* err = DecodeKnnQuery(entry.spec, parsed, params, qvec)) {
      resp.ok = false;
      resp.error_msg = err;
      return resp;
    }
    auto knn_res = RunKnnQuery(entry, parsed, qopts, params, qvec, resp.error_msg,
                               req.has_inkeys ? &req.inkeys : nullptr);
    if (!resp.error_msg.empty()) {
      resp.ok = false;
      return resp;
    }

    FilterAssignedSlots(knn_res, req.assigned_slots, [](const KnnResult& r) -> std::string_view { return r.doc_id; });

    std::sort(knn_res.begin(), knn_res.end(), [](const KnnResult& a, const KnnResult& b) {
      if (a.score != b.score) return a.score < b.score;
      return a.doc_id < b.doc_id;
    });

    resp.ok = true;
    resp.is_knn = true;
    resp.sort_mode = static_cast<uint8_t>(gemini_search::MergeSortMode::kDistanceAsc);
    resp.score_alias = parsed.knn_score_alias.empty() ? "__vec_score" : parsed.knn_score_alias;
    resp.total_hits = static_cast<uint64_t>(knn_res.size());
    resp.items.reserve(knn_res.size());
    for (auto& kr : knn_res) {
      gemini_search::RpcSearchPhase1Item item;
      item.doc_id = std::move(kr.doc_id);
      item.score = static_cast<double>(kr.score);
      resp.items.push_back(std::move(item));
    }
    return resp;
  }

  // ── Non-KNN path ──
  std::string eval_err;
  std::vector<ScoredResult> scored_results;
  std::vector<std::string> result_ids;

  RangeDistances distances;
  if (!req.count_only) qopts.range_distances = &distances;
  bool used_wand = false;
  size_t wand_total = 0;
  if (req.withscores) {
    if (req.assigned_slots.empty() && !req.count_only && !req.has_sortby && !req.has_inkeys &&
        req.numeric_filters.empty() && !req.has_geofilter && req.limit_k > 0 &&
        qopts.global_bm25_stats == nullptr) {
      SearchOptions wand_opts;
      wand_opts.withscores = true;
      wand_opts.has_limit = true;
      wand_opts.limit_offset = 0;
      wand_opts.limit_count = static_cast<long long>(req.limit_k);
      used_wand = TryEvaluateWandTopK(parsed.root, entry, wand_opts, qopts, scored_results, &wand_total);
    }
    if (!used_wand) {
      scored_results = EvaluateQueryScored(
          parsed.root, entry.spec, entry.doc_store, entry.tag_indices, entry.numeric_indices,
          entry.text_indices, entry.geo_indices, eval_err, qopts, &entry.geoshape_indices, &params,
          &entry.vector_indices, &entry.synonyms);
    }
  } else {
    result_ids = EvaluateQuery(
        parsed.root, entry.spec, entry.doc_store, entry.tag_indices, entry.numeric_indices,
        entry.text_indices, entry.geo_indices, eval_err, qopts, &entry.geoshape_indices, &params,
        &entry.vector_indices, &entry.synonyms);
  }

  if (!eval_err.empty()) {
    resp.ok = false;
    resp.error_msg = std::move(eval_err);
    return resp;
  }

  if (const char* error = ApplySearchFilters(entry, req, result_ids, scored_results)) {
    resp.ok = false;
    resp.error_msg = error;
    return resp;
  }

  if (req.withscores) {
    FilterAssignedSlots(scored_results, req.assigned_slots,
                        [](const ScoredResult& r) -> std::string_view { return r.doc_id; });
  } else {
    FilterAssignedSlots(result_ids, req.assigned_slots, [](const std::string& id) -> std::string_view { return id; });
  }

  resp.ok = true;
  resp.is_knn = false;
  resp.total_hits = used_wand ? wand_total : (req.withscores ? scored_results.size() : result_ids.size());

  // Fast-path LIMIT 0 0: return total_hits only, skip sorting & doc serialization
  if (req.count_only) {
    resp.sort_mode = static_cast<uint8_t>(gemini_search::MergeSortMode::kDocIdAsc);
    return resp;
  }

  resp.score_alias = distances.alias;

  // Determine sort mode & extract sort keys
  gemini_search::MergeSortMode sort_mode =
      req.withscores ? gemini_search::MergeSortMode::kScoreDesc
                     : gemini_search::MergeSortMode::kDocIdAsc;
  bool numeric_sort = false;
  const SortableColumn* sort_col = nullptr;
  if (req.has_sortby) {
    const auto* sort_fspec = entry.spec.FindField(req.sortby_field);
    if (!sort_fspec) {
      resp.ok = false;
      resp.error_msg = "ERR SORTBY field not in schema";
      return resp;
    }
    numeric_sort = (sort_fspec->type == FieldType::kNumeric);
    if (numeric_sort) {
      sort_mode = req.sortby_desc ? gemini_search::MergeSortMode::kSortNumDesc
                                  : gemini_search::MergeSortMode::kSortNumAsc;
    } else {
      sort_mode = req.sortby_desc ? gemini_search::MergeSortMode::kSortStrDesc
                                  : gemini_search::MergeSortMode::kSortStrAsc;
    }
    if (sort_fspec->sortable) {
      sort_col = entry.sort_indices.Get(req.sortby_field);
    }
  }
  resp.sort_mode = static_cast<uint8_t>(sort_mode);

  auto FillSortKey = [&](const std::string& doc_id, gemini_search::RpcSearchPhase1Item& item) {
    if (!req.has_sortby) return;
    if (const auto* doc = entry.doc_store.Get(doc_id)) {
      auto fit = doc->fields.find(req.sortby_field);
      if (fit != doc->fields.end()) item.sort_str = fit->second;
    }
    if (numeric_sort) {
      if (sort_col) {
        item.sort_num = sort_col->GetNumeric(doc_id);
      } else {
        double nv = 0.0;
        TryParseDouble(item.sort_str, nv);
        item.sort_num = nv;
      }
    }
  };

  std::vector<gemini_search::RpcSearchPhase1Item> items;
  if (req.withscores) {
    items.reserve(scored_results.size());
    for (auto& sr : scored_results) {
      gemini_search::RpcSearchPhase1Item item;
      item.doc_id = std::move(sr.doc_id);
      item.score = sr.score;
      if (auto it = distances.values.find(item.doc_id); it != distances.values.end()) {
        item.has_yield_dist = true;
        item.yield_dist = it->second;
      }
      FillSortKey(item.doc_id, item);
      items.push_back(std::move(item));
    }
  } else {
    items.reserve(result_ids.size());
    for (auto& id : result_ids) {
      gemini_search::RpcSearchPhase1Item item;
      item.doc_id = std::move(id);
      auto dit = distances.values.find(item.doc_id);
      if (dit != distances.values.end()) {
        item.score = dit->second;
        item.yield_dist = dit->second;
        item.has_yield_dist = true;
      }
      FillSortKey(item.doc_id, item);
      items.push_back(std::move(item));
    }
  }

  auto item_cmp = [sort_mode](const gemini_search::RpcSearchPhase1Item& a,
                              const gemini_search::RpcSearchPhase1Item& b) {
    switch (sort_mode) {
      case gemini_search::MergeSortMode::kDocIdAsc:
        return a.doc_id < b.doc_id;
      case gemini_search::MergeSortMode::kScoreDesc:
        if (a.score != b.score) return a.score > b.score;
        return a.doc_id < b.doc_id;
      case gemini_search::MergeSortMode::kDistanceAsc:
        if (a.score != b.score) return a.score < b.score;
        return a.doc_id < b.doc_id;
      case gemini_search::MergeSortMode::kSortNumAsc:
        if (a.sort_num != b.sort_num) return a.sort_num < b.sort_num;
        return a.doc_id < b.doc_id;
      case gemini_search::MergeSortMode::kSortNumDesc:
        if (a.sort_num != b.sort_num) return a.sort_num > b.sort_num;
        return a.doc_id < b.doc_id;
      case gemini_search::MergeSortMode::kSortStrAsc:
        if (a.sort_str != b.sort_str) return a.sort_str < b.sort_str;
        return a.doc_id < b.doc_id;
      case gemini_search::MergeSortMode::kSortStrDesc:
        if (a.sort_str != b.sort_str) return a.sort_str > b.sort_str;
        return a.doc_id < b.doc_id;
    }
    return a.doc_id < b.doc_id;
  };

  size_t k = static_cast<size_t>(req.limit_k);
  if (k > 0 && items.size() > k) {
    std::partial_sort(items.begin(), items.begin() + static_cast<ptrdiff_t>(k), items.end(),
                      item_cmp);
    items.resize(k);
  } else {
    std::sort(items.begin(), items.end(), item_cmp);
  }

  resp.items = std::move(items);
  return resp;
}

gemini_search::RpcSearchPhase1Response ExecuteLocalSearchPhase1(
    const gemini_search::RpcSearchPhase1Request& req) {
  gemini_search::RpcSearchPhase1Response resp;

  const ShardIndexRead read(req, resp);
  if (!read) return resp;
  const auto& entry = *read;

  std::unordered_map<std::string, std::string> params;
  params.reserve(req.params.size());
  for (const auto& [k, v] : req.params) params[k] = v;

  QueryOptions qopts;
  qopts.max_knn_k = GetMaxSearchResults();
  qopts.nostopwords = req.nostopwords || req.verbatim;
  qopts.infields = req.infields;
  qopts.slop = req.slop;
  qopts.has_slop = req.has_slop;
  qopts.inorder = req.inorder;
  qopts.stem = !req.verbatim;
  qopts.schema = entry.query_schema;
  qopts.language = req.has_language ? req.language : entry.spec.language;
  qopts.dialect = req.dialect;
  qopts.scorer = static_cast<ScorerType>(req.scorer);
  qopts.max_expansions = GetMaxExpansions();
  qopts.min_stem_len = GetMinStemLen();

  std::unordered_set<std::string> custom_dict_copy;
  if (!entry.spec.custom_dict.empty()) {
    std::shared_lock<std::shared_mutex> dlk(GetTermDictsMutex());
    auto dit = GetTermDicts().find(entry.spec.custom_dict);
    if (dit != GetTermDicts().end()) {
      custom_dict_copy = dit->second.Terms();
      qopts.custom_dict = &custom_dict_copy;
    }
  }
  if (req.remaining_timeout_ms > 0) {
    qopts.deadline_ms = SaturatingAddMs(NowMs(), req.remaining_timeout_ms);
  }

  std::unordered_map<std::string, GlobalBm25Stats> global_bm25_map;
  if (!req.global_bm25_stats.empty()) {
    for (const auto& fs : req.global_bm25_stats) {
      GlobalBm25Stats g;
      g.total_docs = fs.live_docs;
      g.avg_doc_len = (fs.live_docs > 0)
                          ? (static_cast<double>(fs.total_doc_len) / static_cast<double>(fs.live_docs))
                          : 0.0;
      for (const auto& [term, df] : fs.term_df) {
        g.term_df[term] = df;
      }
      global_bm25_map[fs.field_name] = std::move(g);
    }
    qopts.global_bm25_stats = &global_bm25_map;
  }

  qopts.params = &params;
  ParsedQuery parsed;
  std::string parse_err;
  if (!ParseQuery(req.query_str, parsed, parse_err, qopts)) {
    resp.ok = false;
    resp.error_msg = std::move(parse_err);
    return resp;
  }
  qopts.params = nullptr;

  return ExecuteParsedSearchPhase1(req, entry, std::move(qopts), parsed, params);
}

gemini_search::RpcFetchDocsResponse ExecuteLocalFetchDocs(
    const gemini_search::RpcFetchDocsRequest& req) {
  gemini_search::RpcFetchDocsResponse resp;

  auto entry_ptr = GetIndexEntryShared(req.index_name);
  if (!entry_ptr) {
    resp.ok = false;
    resp.error_msg = "ERR index not found";
    return resp;
  }

  const auto& entry = *entry_ptr;
  TouchIndex(entry);
  std::shared_lock<std::shared_mutex> idx_lk(entry.Mutex());

  bool allow_hl = req.has_highlight && !entry.spec.nohl && !entry.spec.nooffsets;
  std::unordered_map<std::string, std::string> aliases;
  aliases.reserve(req.return_aliases.size());
  for (const auto& [k, v] : req.return_aliases) aliases[k] = v;

  std::unordered_set<std::string> qterms(req.query_terms.begin(), req.query_terms.end());
  std::unordered_set<std::string> hl_set(req.highlight_fields.begin(), req.highlight_fields.end());
  std::unordered_set<std::string> sm_set(req.summarize_fields.begin(), req.summarize_fields.end());

  resp.ok = true;
  resp.docs.reserve(req.doc_ids.size());
  for (const auto& doc_id : req.doc_ids) {
    gemini_search::RpcFetchedDoc out_doc;
    out_doc.doc_id = doc_id;
    const auto* doc = entry.doc_store.Get(doc_id);
    if (!doc) {
      out_doc.found = false;
      resp.docs.push_back(std::move(out_doc));
      continue;
    }
    out_doc.found = true;
    out_doc.has_payload = doc->has_payload;
    if (req.withpayloads && doc->has_payload) {
      out_doc.payload = gemini_search::ToStdString(doc->payload);
    }
    if (!req.nocontent) {
      std::vector<std::string> keys;
      if (req.has_return) {
        keys = req.return_fields;
      } else {
        keys.reserve(doc->fields.size());
        for (const auto& [k, v] : doc->fields) keys.push_back(gemini_search::ToStdString(k));
        std::sort(keys.begin(), keys.end());
      }
      out_doc.fields.reserve(keys.size());
      for (const auto& k : keys) {
        auto ait = aliases.find(k);
        const std::string& out_k = (ait != aliases.end()) ? ait->second : k;
        auto fit = doc->fields.find(k);
        std::string val = (fit != doc->fields.end()) ? gemini_search::ToStdString(fit->second) : "";
        if (req.has_summarize && !qterms.empty() && (sm_set.empty() || sm_set.count(k) > 0)) {
          val = ApplySummarize(val, qterms, req.summarize_frags, req.summarize_len,
                               req.summarize_separator);
        }
        if (allow_hl && !qterms.empty() && (hl_set.empty() || hl_set.count(k) > 0)) {
          val = ApplyHighlight(val, qterms, req.highlight_open, req.highlight_close);
        }
        out_doc.fields.emplace_back(out_k, std::move(val));
      }
    }
    resp.docs.push_back(std::move(out_doc));
  }
  return resp;
}

// ============================================================================
// Phase 69: Lock-only Shard DFS Term Stats & Hybrid Phase 1 helpers
// ============================================================================

gemini_search::RpcDfsTermStatsResponse ExecuteLocalDfsTermStats(
    const gemini_search::RpcDfsTermStatsRequest& req) {
  gemini_search::RpcDfsTermStatsResponse resp;

  auto entry_ptr = GetIndexEntryShared(req.index_name);
  if (!entry_ptr) {
    resp.ok = false;
    resp.error_msg = "ERR index not found";
    return resp;
  }

  const auto& entry = *entry_ptr;
  TouchIndex(entry);
  std::shared_lock<std::shared_mutex> idx_lk(entry.Mutex());

  QueryOptions qopts;
  qopts.max_knn_k = GetMaxSearchResults();
  qopts.nostopwords = req.nostopwords || req.verbatim;
  qopts.infields = req.infields;
  qopts.stem = !req.verbatim;
  qopts.schema = entry.query_schema;
  qopts.language = req.has_language ? req.language : entry.spec.language;
  qopts.dialect = req.dialect;
  qopts.max_expansions = GetMaxExpansions();
  qopts.min_stem_len = GetMinStemLen();

  std::unordered_set<std::string> custom_dict_copy;
  if (!entry.spec.custom_dict.empty()) {
    std::shared_lock<std::shared_mutex> dlk(GetTermDictsMutex());
    auto dit = GetTermDicts().find(entry.spec.custom_dict);
    if (dit != GetTermDicts().end()) {
      custom_dict_copy = dit->second.Terms();
      qopts.custom_dict = &custom_dict_copy;
    }
  }

  ParsedQuery parsed;
  std::string parse_err;
  if (!ParseQuery(req.query_str, parsed, parse_err, qopts)) {
    resp.ok = false;
    resp.error_msg = std::move(parse_err);
    return resp;
  }

  auto local_stats =
      CollectQueryTermStats(parsed.root, entry.spec, entry.text_indices, qopts, &entry.synonyms);
  resp.ok = true;
  resp.fields.reserve(local_stats.size());
  for (auto& ls : local_stats) {
    gemini_search::RpcFieldBm25Stats fs;
    fs.field_name = std::move(ls.field_name);
    fs.live_docs = ls.live_docs;
    fs.total_doc_len = ls.total_doc_len;
    fs.term_df.reserve(ls.term_df.size());
    for (const auto& [term, df] : ls.term_df) {
      fs.term_df.emplace_back(term, df);
    }
    std::sort(fs.term_df.begin(), fs.term_df.end(),
              [](const auto& a, const auto& b) { return a.first < b.first; });
    resp.fields.push_back(std::move(fs));
  }
  return resp;
}

namespace {
// Both the initial validation and the shard read use the schema under the
// index lock. Decode before parsing the filter to preserve error priority.
const char* DecodeHybridVector(const IndexSpec& spec, const gemini_search::RpcHybridPhase1Request& phase,
                               const SearchParams& params, std::vector<float>& vector) {
  const auto* field = spec.FindField(phase.vec_field);
  if (!field) return "ERR VSIM field not in schema";
  if (field->type != FieldType::kVector) return "ERR VSIM field is not a VECTOR field";
  auto it = params.find(phase.vec_param);
  if (it == params.end()) return "ERR VSIM param not found in PARAMS";
  const auto& format = field->vector_params;
  if (!DecodeVectorBlob(it->second, format.dim, format.data_type, vector)) return "ERR query vector dimension mismatch";
  return nullptr;
}

// All references live only during a single locked read. Keep shard slot
// filtering and local fusion outside these two branch evaluations.
struct HybridBranches {
  const IndexEntry& entry;
  const QueryOptions& query;
  const SearchParams& params;

  std::vector<KnnResult> Vector(const gemini_search::RpcHybridPhase1Request& phase, const std::vector<float>& vector,
                                const QueryNode* filter, std::string& error) const {
    const auto* index = entry.vector_indices.Get(phase.vec_field);
    if (!index) return {};
    if (!filter)
      return KnnQueryUnfilteredLive(*index, entry.doc_store, vector.data(), phase.knn_k, phase.ef_runtime,
                                    phase.oversample);
    auto candidates = EvaluateQuery(*filter, entry.spec, entry.doc_store, entry.tag_indices, entry.numeric_indices,
                                    entry.text_indices, entry.geo_indices, error, query, &entry.geoshape_indices,
                                    &params, &entry.vector_indices, &entry.synonyms);
    if (!error.empty()) return {};
    return index->KnnQueryFiltered(vector.data(), phase.knn_k, candidates, phase.ef_runtime, phase.oversample);
  }

  std::vector<ScoredResult> Text(const QueryNode& root, std::string& error) const {
    return EvaluateQueryScored(root, entry.spec, entry.doc_store, entry.tag_indices, entry.numeric_indices,
                               entry.text_indices, entry.geo_indices, error, query, &entry.geoshape_indices, &params,
                               &entry.vector_indices, &entry.synonyms);
  }
};

void LimitHybridText(std::vector<ScoredResult>& hits, int64_t limit) {
  if (limit <= 0 || static_cast<uint64_t>(limit) >= hits.size()) return;
  std::partial_sort(hits.begin(), hits.begin() + static_cast<ptrdiff_t>(limit), hits.end(), HigherScoreFirst{});
  hits.resize(static_cast<size_t>(limit));
}
}  // namespace

gemini_search::RpcHybridPhase1Response ExecuteLocalHybridPhase1(
    const gemini_search::RpcHybridPhase1Request& req) {
  gemini_search::RpcHybridPhase1Response resp;

  const ShardIndexRead read(req, resp);
  if (!read) return resp;
  const auto& entry = *read;

  std::unordered_map<std::string, std::string> params;
  params.reserve(req.params.size());
  for (const auto& [k, v] : req.params) params[k] = v;

  QueryOptions qopts;
  qopts.max_knn_k = GetMaxSearchResults();
  qopts.schema = entry.query_schema;
  qopts.language = entry.spec.language;
  qopts.dialect = req.dialect;
  qopts.scorer = static_cast<ScorerType>(req.scorer);
  qopts.max_expansions = GetMaxExpansions();
  qopts.min_stem_len = GetMinStemLen();

  const auto dictionary = CopyDictionaryLocked(entry);
  if (dictionary) qopts.custom_dict = &*dictionary;
  if (req.remaining_timeout_ms > 0) {
    qopts.deadline_ms = SaturatingAddMs(NowMs(), req.remaining_timeout_ms);
  }

  std::unordered_map<std::string, GlobalBm25Stats> global_bm25_map;
  if (!req.global_bm25_stats.empty()) {
    for (const auto& fs : req.global_bm25_stats) {
      GlobalBm25Stats g;
      g.total_docs = fs.live_docs;
      g.avg_doc_len = (fs.live_docs > 0)
                          ? (static_cast<double>(fs.total_doc_len) / static_cast<double>(fs.live_docs))
                          : 0.0;
      for (const auto& [term, df] : fs.term_df) {
        g.term_df[term] = df;
      }
      global_bm25_map[fs.field_name] = std::move(g);
    }
    qopts.global_bm25_stats = &global_bm25_map;
  }

  std::vector<float> vector;
  if (const char* error = DecodeHybridVector(entry.spec, req, params, vector)) {
    resp.ok = false;
    resp.error_msg = error;
    return resp;
  }
  qopts.params = &params;
  const HybridBranches branches{entry, qopts, params};
  ParsedQuery filter;
  const bool filtered = !req.vec_filter_query.empty() && entry.vector_indices.Get(req.vec_field);
  if (filtered && !ParseQuery(req.vec_filter_query, filter, resp.error_msg, qopts)) {
    resp.ok = false;
    return resp;
  }
  auto vec_hits = branches.Vector(req, vector, filtered ? &filter.root : nullptr, resp.error_msg);
  if (!resp.error_msg.empty()) {
    resp.ok = false;
    return resp;
  }
  ParsedQuery text;
  if (!ParseQuery(req.text_query, text, resp.error_msg, qopts)) {
    resp.ok = false;
    return resp;
  }
  auto text_hits = branches.Text(text.root, resp.error_msg);
  if (!resp.error_msg.empty()) {
    resp.ok = false;
    return resp;
  }
  if (!req.assigned_slots.empty()) {
    auto allowed = BuildAssignedSlotMask(req.assigned_slots);
    vec_hits.erase(std::remove_if(vec_hits.begin(), vec_hits.end(),
                                  [&](const KnnResult& r) {
                                    return !allowed.test(gemini_search::ComputeClusterHashSlot(r.doc_id));
                                  }),
                   vec_hits.end());
    text_hits.erase(std::remove_if(text_hits.begin(), text_hits.end(),
                                   [&](const ScoredResult& r) {
                                     return !allowed.test(gemini_search::ComputeClusterHashSlot(r.doc_id));
                                   }),
                    text_hits.end());
  }
  LimitHybridText(text_hits, req.text_limit);

  resp.ok = true;
  resp.text_hits.reserve(text_hits.size());
  for (auto& th : text_hits) resp.text_hits.emplace_back(std::move(th.doc_id), th.score);
  resp.vec_hits.reserve(vec_hits.size());
  for (auto& vh : vec_hits) resp.vec_hits.emplace_back(std::move(vh.doc_id), vh.score);
  return resp;
}

// Query tree serializer for EXPLAIN
static void ExplainNode(const QueryNode& node, int indent, std::string& result) {
  std::string pad(static_cast<size_t>(indent * 2), ' ');

  switch (node.type) {
    case QueryNode::Type::kMatchAll:
      result += pad + "*\n";
      break;
    case QueryNode::Type::kTagMatch:
      result += pad + "TAG @" + node.field_name + ":{";
      for (size_t i = 0; i < node.tag_values.size(); i++) {
        if (i > 0) result += " | ";
        result += node.tag_values[i];
      }
      result += "}\n";
      break;
    case QueryNode::Type::kNumericRange:
      result += pad + "NUMERIC @" + node.field_name + ":[" +
               (node.min_exclusive ? "(" : "") + std::to_string(node.range_min) +
               " " +
               (node.max_exclusive ? "(" : "") + std::to_string(node.range_max) +
               "]\n";
      break;
    case QueryNode::Type::kTextMatch:
      result += pad + "TEXT";
      if (!node.field_name.empty()) result += " @" + node.field_name;
      if (node.is_phrase) result += " PHRASE";
      result += ":";
      for (size_t i = 0; i < node.text_terms.size(); i++) {
        result += " " + node.text_terms[i];
      }
      result += "\n";
      break;
    case QueryNode::Type::kGeoFilter:
      result += pad + "GEO @" + node.field_name + ":[" +
               std::to_string(node.geo_lon) + " " +
               std::to_string(node.geo_lat) + " " +
               std::to_string(node.geo_radius) + "]\n";
      break;
    case QueryNode::Type::kGeoShapeQuery: {
      const char* op_name = "WITHIN";
      if (node.geoshape_op == GeoShapeOp::kContains) op_name = "CONTAINS";
      else if (node.geoshape_op == GeoShapeOp::kIntersects) op_name = "INTERSECTS";
      else if (node.geoshape_op == GeoShapeOp::kDisjoint) op_name = "DISJOINT";
      result += pad + "GEOSHAPE @" + node.field_name + ":[" +
               op_name + " $" + node.geoshape_param_name + "]\n";
      break;
    }
    case QueryNode::Type::kVectorRange:
      result += pad + "VECTOR_RANGE @" + node.field_name + ":[" +
               std::to_string(node.vec_radius) + " $" + node.vec_param_name + "]\n";
      break;
    case QueryNode::Type::kIsMissing:
      result += pad + "ISMISSING @" + node.field_name + "\n";
      break;
    case QueryNode::Type::kIsEmpty:
      result += pad + "ISEMPTY @" + node.field_name + "\n";
      break;
    case QueryNode::Type::kAnd:
      result += pad + "AND\n";
      for (auto& c : node.children) ExplainNode(c, indent + 1, result);
      break;
    case QueryNode::Type::kOr:
      result += pad + "OR\n";
      for (auto& c : node.children) ExplainNode(c, indent + 1, result);
      break;
    case QueryNode::Type::kNot:
      result += pad + "NOT\n";
      for (auto& c : node.children) ExplainNode(c, indent + 1, result);
      break;
    case QueryNode::Type::kOptional:
      result += pad + "OPTIONAL\n";
      for (auto& c : node.children) ExplainNode(c, indent + 1, result);
      break;
  }
}

static bool ParseExplain(ValkeyModuleCtx* ctx, ValkeyModuleString** argv, int argc, ParsedQuery& parsed) {
  auto entry = GetIndexEntryShared(ResolveAlias(std::string(ArgView(argv[1]))));
  if (!entry) {
    ValkeyModule_ReplyWithError(ctx, "ERR index not found");
    return false;
  }
  SearchOptions opts;
  std::unordered_map<std::string, std::string> params;
  if (!ParseSearchOptions(ctx, argv, 3, argc, opts, params, true)) return false;
  std::shared_lock<std::shared_mutex> lock(entry->Mutex());
  QueryOptions qopts;
  qopts.dialect = opts.has_dialect ? opts.dialect : GetDefaultDialect();
  qopts.schema = entry->query_schema;
  qopts.language = entry->spec.language;
  qopts.max_knn_k = GetMaxSearchResults();
  qopts.max_expansions = GetMaxExpansions();
  qopts.min_stem_len = GetMinStemLen();
  qopts.params = &params;
  std::unordered_set<std::string> dict;
  if (!entry->spec.custom_dict.empty()) {
    std::shared_lock<std::shared_mutex> dlk(GetTermDictsMutex());
    auto it = GetTermDicts().find(entry->spec.custom_dict);
    if (it != GetTermDicts().end()) {
      dict = it->second.Terms();
      qopts.custom_dict = &dict;
    }
  }
  std::string error;
  if (ParseQuery(std::string(ArgView(argv[2])), parsed, error, qopts)) return true;
  ValkeyModule_ReplyWithError(ctx, error.c_str());
  return false;
}

// FT.EXPLAIN <index> <query>
int FtExplainCommand(ValkeyModuleCtx* ctx, ValkeyModuleString** argv,
                            int argc) {
  if (argc < 3) return ValkeyModule_WrongArity(ctx);
  ValkeyModule_AutoMemory(ctx);

  ParsedQuery parsed;
  if (!ParseExplain(ctx, argv, argc, parsed)) return VALKEYMODULE_OK;

  std::string plan;
  ExplainNode(parsed.root, 0, plan);
  if (parsed.has_knn) {
    plan += "KNN k=" + std::to_string(parsed.knn_k) +
            " @" + parsed.knn_field +
            " $" + parsed.knn_param_name + "\n";
  }

  // Remove trailing newline
  while (!plan.empty() && plan.back() == '\n') plan.pop_back();

  return ValkeyModule_ReplyWithCString(ctx, plan.c_str());
}

// FT.EXPLAINCLI <index> <query>
int FtExplainCliCommand(ValkeyModuleCtx* ctx, ValkeyModuleString** argv,
                               int argc) {
  if (argc < 3) return ValkeyModule_WrongArity(ctx);
  ValkeyModule_AutoMemory(ctx);

  ParsedQuery parsed;
  if (!ParseExplain(ctx, argv, argc, parsed)) return VALKEYMODULE_OK;

  std::string plan;
  ExplainNode(parsed.root, 0, plan);
  if (parsed.has_knn) {
    plan += "KNN k=" + std::to_string(parsed.knn_k) +
            " @" + parsed.knn_field +
            " $" + parsed.knn_param_name + "\n";
  }

  // Split into lines and reply as array
  std::vector<std::string> lines;
  size_t pos = 0;
  while (pos < plan.size()) {
    size_t nl = plan.find('\n', pos);
    if (nl == std::string::npos) nl = plan.size();
    if (nl > pos) lines.push_back(plan.substr(pos, nl - pos));
    pos = nl + 1;
  }

  ValkeyModule_ReplyWithArray(ctx, static_cast<long>(lines.size()));
  for (auto& line : lines) {
    ValkeyModule_ReplyWithCString(ctx, line.c_str());
  }
  return VALKEYMODULE_OK;
}


// FT.PROFILE <index> SEARCH|AGGREGATE [LIMITED] [QUERY] <query> [options...]
int FtProfileCommand(ValkeyModuleCtx* ctx, ValkeyModuleString** argv,
                            int argc) {
  if (argc < 4) return ValkeyModule_WrongArity(ctx);
  ValkeyModule_AutoMemory(ctx);

  std::string idx_str = ResolveAlias(std::string(ArgView(argv[1])));
  auto entry_ptr = GetIndexEntryShared(idx_str);
  if (!entry_ptr) {
    return ValkeyModule_ReplyWithError(ctx, "ERR index not found");
  }
  auto& entry = *entry_ptr;
  TouchIndex(entry);

  auto mode = ArgView(argv[2]);
  bool is_search = MatchArg(mode, "SEARCH");
  bool is_aggregate = MatchArg(mode, "AGGREGATE");
  if (!is_search && !is_aggregate) {
    return ValkeyModule_ReplyWithError(ctx, "ERR FT.PROFILE requires SEARCH or AGGREGATE");
  }

  int qidx = 3;
  if (qidx < argc && MatchArg(ArgView(argv[qidx]), "LIMITED")) qidx++;
  if (qidx < argc && MatchArg(ArgView(argv[qidx]), "QUERY")) qidx++;
  if (qidx >= argc) return ValkeyModule_WrongArity(ctx);
  std::string query_str(ArgView(argv[qidx]));
  int opt_start = qidx + 1;

  QueryOptions qopts;
  qopts.max_knn_k = GetMaxSearchResults();
  std::unordered_set<std::string> custom_dict_copy;
  {
    std::shared_lock<std::shared_mutex> idx_lk(entry.Mutex());
    qopts.schema = entry.query_schema;
    qopts.language = entry.spec.language;
    qopts.dialect = GetDefaultDialect();
    qopts.max_expansions = GetMaxExpansions();
    qopts.min_stem_len = GetMinStemLen();
    if (!entry.spec.custom_dict.empty()) {
      std::shared_lock<std::shared_mutex> dlk(GetTermDictsMutex());
      auto dit = GetTermDicts().find(entry.spec.custom_dict);
      if (dit != GetTermDicts().end()) {
        custom_dict_copy = dit->second.Terms();
        qopts.custom_dict = &custom_dict_copy;
      }
    }
  }

  std::unordered_map<std::string, std::string> params;
  SearchOptions sopts;
  sopts.timeout_ms = GetQueryTimeoutMs(
      gemini_search::ClusterManager::Instance().IsClusterScatterEnabled());
  std::vector<gemini_search::PipelineStage> agg_stages;
  long long agg_timeout_ms = 0;

  if (is_search) {
    if (!ParseSearchOptions(ctx, argv, opt_start, argc, sopts, params)) return VALKEYMODULE_OK;
    qopts.nostopwords = sopts.nostopwords || sopts.verbatim;
    qopts.infields = sopts.infields;
    qopts.slop = sopts.slop;
    qopts.has_slop = sopts.has_slop;
    qopts.inorder = sopts.inorder;
    qopts.stem = !sopts.verbatim;
    if (sopts.has_language) qopts.language = sopts.language;
    if (sopts.has_dialect) qopts.dialect = sopts.dialect;
    qopts.scorer = sopts.scorer;
    if (sopts.timeout_ms > 0) qopts.deadline_ms = SaturatingAddMs(NowMs(), sopts.timeout_ms);
  } else if (is_aggregate) {
    std::string agg_opt_err;
    if (!ParseAggArgsForProfile(argv, opt_start, argc, agg_stages, params,
                                qopts.dialect, agg_timeout_ms, qopts.nostopwords, agg_opt_err)) {
      return ValkeyModule_ReplyWithError(ctx, agg_opt_err.c_str());
    }
    qopts.stem = !qopts.nostopwords;
    if (agg_timeout_ms > 0) {
      qopts.deadline_ms = SaturatingAddMs(NowMs(), static_cast<int64_t>(agg_timeout_ms));
    }
  }

  struct timespec t_start, t_parse, t_eval, t_pipe, t_end;
  clock_gettime(CLOCK_MONOTONIC, &t_start);

  qopts.params = &params;
  ParsedQuery parsed;
  std::string parse_error;
  if (!ParseQuery(query_str, parsed, parse_error, qopts)) {
    return ValkeyModule_ReplyWithError(ctx, parse_error.c_str());
  }
  qopts.params = nullptr;
  clock_gettime(CLOCK_MONOTONIC, &t_parse);

  auto ElapsedUs = [](const struct timespec& a, const struct timespec& b) -> double {
    return static_cast<double>((b.tv_sec - a.tv_sec) * 1000000LL +
                               (b.tv_nsec - a.tv_nsec) / 1000LL);
  };

  // Phase 69: Cluster FT.PROFILE <idx> SEARCH path with Coordinator + per-shard breakdown
  std::vector<std::string> result_ids;
  if (is_search) {
    bool scatter = gemini_search::ClusterManager::Instance().IsClusterScatterEnabled();
    const size_t max_scatter = scatter ? GetClusterMaxScatterLimit() : SIZE_MAX;
    SetDefaultSearchLimit(sopts, parsed);
    gemini_search::ClusterProfileSearchPlan pplan;
    pplan.knn_k = parsed.has_knn ? parsed.knn_k : 0;
    pplan.parse_time_us = ElapsedUs(t_start, t_parse);
    pplan.timeout_ms = static_cast<int64_t>(sopts.timeout_ms);
    pplan.has_limit = sopts.has_limit;
    pplan.limit_offset = sopts.has_limit ? static_cast<size_t>(sopts.limit_offset) : 0;
    pplan.limit_count = (sopts.has_limit && sopts.limit_count >= 0)
                            ? static_cast<size_t>(sopts.limit_count)
                            : 0;

    auto& p1 = pplan.phase1_req;
    p1.index_name = idx_str;
    p1.query_str = query_str;
    if (const char* error = BuildSearchPhase1(p1, parsed, sopts, params, qopts.dialect, max_scatter)) {
      return ValkeyModule_ReplyWithError(ctx, error);
    }
    if (scatter) return gemini_search::ExecuteClusterProfileSearch(ctx, std::move(pplan));
    gemini_search::ScopedQueryDeadline deadline(qopts.deadline_ms);
    std::shared_lock<std::shared_mutex> lock(entry.Mutex());
    auto response = ExecuteParsedSearchPhase1(p1, entry, qopts, parsed, params);
    if (!response.ok) return ValkeyModule_ReplyWithError(ctx, response.error_msg.c_str());
    if (qopts.deadline_ms > 0 && NowMs() >= qopts.deadline_ms) {
      return ValkeyModule_ReplyWithError(ctx, "ERR query timeout");
    }
    for (auto& hit : response.items) result_ids.push_back(std::move(hit.doc_id));
    clock_gettime(CLOCK_MONOTONIC, &t_eval);
  }

  // Cluster FT.PROFILE <idx> AGGREGATE path with Coordinator + per-shard breakdown
  if (is_aggregate && gemini_search::ClusterManager::Instance().IsClusterScatterEnabled()) {
    int64_t cluster_timeout_ms =
        static_cast<int64_t>(agg_timeout_ms);
    auto split = gemini_search::SplitAggPipeline(agg_stages, parsed.has_knn);

    gemini_search::ClusterProfileAggPlan pplan;
    pplan.parse_time_us = ElapsedUs(t_start, t_parse);
    pplan.timeout_ms = cluster_timeout_ms;
    pplan.list_fields = gemini_search::ListOutputFields(agg_stages);
    pplan.is_knn = parsed.has_knn;
    pplan.knn_k = parsed.knn_k;
    pplan.reduce_stages = std::move(split.reduce_stages);

    auto& mreq = pplan.map_req;
    mreq.index_name = idx_str;
    mreq.query_str = query_str;
    mreq.params.reserve(params.size());
    for (const auto& [k, v] : params) mreq.params.emplace_back(k, v);
    mreq.dialect = qopts.dialect;
    mreq.verbatim = qopts.nostopwords;
    mreq.remaining_timeout_ms = cluster_timeout_ms;
    mreq.mode = (split.mode == gemini_search::ClusterAggPlanSplit::Mode::kMapReduceGroupby) ? 1 : 0;
    mreq.map_stages = std::move(split.map_stages);
    mreq.groupby_stage = std::move(split.groupby_stage);
    mreq.max_groups = static_cast<uint64_t>(GetClusterAggMaxGroups());
    mreq.raw_shard_limit = static_cast<uint64_t>(split.raw_shard_limit);
    mreq.raw_zero_limit = split.raw_zero_limit;
    mreq.raw_has_sortby = split.raw_has_sortby;
    mreq.raw_sortby_keys = std::move(split.raw_sortby_keys);
    return gemini_search::ExecuteClusterProfileAggregate(ctx, std::move(pplan));
  }

  gemini_search::ScopedQueryDeadline scoped_dl(qopts.deadline_ms);
  std::shared_lock<std::shared_mutex> idx_lk(entry.Mutex());
  if (is_aggregate) {
    std::string eval_error;
    std::vector<KnnResult> hits;
    if (parsed.has_knn) {
      std::vector<float> qvec;
      if (const auto* err = DecodeKnnQuery(entry.spec, parsed, params, qvec)) {
        return ValkeyModule_ReplyWithError(ctx, err);
      }
      hits = RunKnnQuery(entry, parsed, qopts, params, qvec, eval_error);
      for (const auto& h : hits) result_ids.push_back(h.doc_id);
    } else {
      result_ids = EvaluateQuery(
          parsed.root, entry.spec, entry.doc_store, entry.tag_indices, entry.numeric_indices,
          entry.text_indices, entry.geo_indices, eval_error, qopts, &entry.geoshape_indices,
          &params, &entry.vector_indices, &entry.synonyms);
    }
    if (!eval_error.empty()) {
      return ValkeyModule_ReplyWithError(ctx, eval_error.c_str());
    }
    if (qopts.deadline_ms > 0 && NowMs() >= qopts.deadline_ms) {
      return ValkeyModule_ReplyWithError(ctx, "ERR query timeout");
    }
    clock_gettime(CLOCK_MONOTONIC, &t_eval);
    std::vector<std::unordered_map<std::string, std::string>> rows;
    std::string agg_error;
    rows.reserve(result_ids.size());
    const auto score_field = parsed.knn_score_alias.empty() ? "__vec_score" : parsed.knn_score_alias;
    for (size_t i = 0; i < result_ids.size(); ++i) {
      if (const auto* doc = entry.doc_store.Get(result_ids[i])) {
        rows.push_back(doc->FieldsCopy());
        if (parsed.has_knn) rows.back()[score_field] = std::to_string(hits[i].score);
      }
    }
    if (!gemini_search::ExecuteAggPipelineStages(rows, agg_stages, qopts.deadline_ms, agg_error)) {
      return ValkeyModule_ReplyWithError(ctx, agg_error.c_str());
    }
    clock_gettime(CLOCK_MONOTONIC, &t_pipe);
    clock_gettime(CLOCK_MONOTONIC, &t_end);

    double parse_us = ElapsedUs(t_start, t_parse);
    double eval_us = ElapsedUs(t_parse, t_eval);
    double pipe_us = ElapsedUs(t_eval, t_pipe);
    double total_us = ElapsedUs(t_start, t_end);

    ValkeyModule_ReplyWithArray(ctx, 2);
    ValkeyModule_ReplyWithArray(ctx, static_cast<long>(rows.size()));
    auto list_fields = gemini_search::ListOutputFields(agg_stages);
    for (const auto& row : rows) {
      std::vector<std::string> keys;
      keys.reserve(row.size());
      for (const auto& [k, v] : row) keys.push_back(k);
      std::sort(keys.begin(), keys.end());
      ValkeyModule_ReplyWithArray(ctx, static_cast<long>(keys.size()) * 2);
      for (const auto& k : keys) {
        ValkeyModule_ReplyWithStringBuffer(ctx, k.data(), k.size());
        ReplyAggFieldValue(ctx, row.at(k), list_fields.count(k));
      }
    }

    ValkeyModule_ReplyWithArray(ctx, 12);
    ValkeyModule_ReplyWithSimpleString(ctx, "parse_time_us");
    ValkeyModule_ReplyWithCString(ctx, std::to_string(parse_us).c_str());
    ValkeyModule_ReplyWithSimpleString(ctx, "eval_time_us");
    ValkeyModule_ReplyWithCString(ctx, std::to_string(eval_us).c_str());
    ValkeyModule_ReplyWithSimpleString(ctx, "pipeline_time_us");
    ValkeyModule_ReplyWithCString(ctx, std::to_string(pipe_us).c_str());
    ValkeyModule_ReplyWithSimpleString(ctx, "total_time_us");
    ValkeyModule_ReplyWithCString(ctx, std::to_string(total_us).c_str());
    ValkeyModule_ReplyWithSimpleString(ctx, "total_docs");
    ValkeyModule_ReplyWithLongLong(ctx, static_cast<long long>(entry.doc_store.Size()));
    ValkeyModule_ReplyWithSimpleString(ctx, "result_count");
    ValkeyModule_ReplyWithLongLong(ctx, static_cast<long long>(rows.size()));
    return VALKEYMODULE_OK;
  }

  if (sopts.has_limit) {
    SliceByLimit(result_ids, sopts.limit_offset, sopts.limit_count);
  }
  clock_gettime(CLOCK_MONOTONIC, &t_end);

  double parse_us = ElapsedUs(t_start, t_parse);
  double eval_us = ElapsedUs(t_parse, t_eval);
  double total_us = ElapsedUs(t_start, t_end);

  // Reply: [results, profile_info]
  ValkeyModule_ReplyWithArray(ctx, 2);

  // Results
  ValkeyModule_ReplyWithArray(ctx, static_cast<long>(result_ids.size()));
  for (auto& rid : result_ids) {
    ValkeyModule_ReplyWithStringBuffer(ctx, rid.data(), rid.size());
  }

  // Profile info
  ValkeyModule_ReplyWithArray(ctx, 10);
  ValkeyModule_ReplyWithSimpleString(ctx, "parse_time_us");
  ValkeyModule_ReplyWithCString(ctx, std::to_string(parse_us).c_str());
  ValkeyModule_ReplyWithSimpleString(ctx, "eval_time_us");
  ValkeyModule_ReplyWithCString(ctx, std::to_string(eval_us).c_str());
  ValkeyModule_ReplyWithSimpleString(ctx, "total_time_us");
  ValkeyModule_ReplyWithCString(ctx, std::to_string(total_us).c_str());
  ValkeyModule_ReplyWithSimpleString(ctx, "total_docs");
  ValkeyModule_ReplyWithLongLong(ctx, static_cast<long long>(entry.doc_store.Size()));
  ValkeyModule_ReplyWithSimpleString(ctx, "result_count");
  ValkeyModule_ReplyWithLongLong(ctx, static_cast<long long>(result_ids.size()));

  return VALKEYMODULE_OK;
}

namespace {
// Own the parsed trees, dictionary and parameter blobs across async dispatch.
// The wire request holds the clauses common to local and distributed execution.
// Only the cluster path serializes params or fills coordinator-only fields.
struct HybridRequest {
  gemini_search::RpcHybridPhase1Request phase;
  HybridConfig config;
  SearchOptions opts;
  SearchParams params;
  QueryOptions query;
  std::optional<SearchTerms> dictionary;
  std::vector<float> vector;
  ParsedQuery text;
  std::optional<ParsedQuery> filter;
};

struct HybridParser {
  SearchArguments args;
  HybridRequest& request;

  const char* Search() {
    if (!args.Has()) return "ERR SEARCH requires a query";
    request.phase.text_query = args.Next();
    while (args.Has()) {
      if (args.Take("SCORER")) {
        if (const char* error = args.Scorer(request.opts)) return error;
      } else if (args.Take("TEXT_LIMIT")) {
        if (!args.Has()) return "ERR TEXT_LIMIT requires a value";
        long long limit = 0;
        if (!args.Integer(limit) || limit <= 0) return "ERR TEXT_LIMIT must be a positive integer";
        request.phase.text_limit = limit;
      } else {
        break;
      }
    }
    return nullptr;
  }

  const char* Positive(uint64_t& value, const char* missing, const char* invalid,
                       long long maximum = std::numeric_limits<long long>::max()) {
    if (!args.Has()) return missing;
    long long n = 0;
    if (!args.Integer(n) || n <= 0 || n > maximum) return invalid;
    value = static_cast<uint64_t>(n);
    return nullptr;
  }

  const char* Vector() {
    if (!args.Has(2)) return "ERR VSIM requires @field $param";
    auto field = args.Next();
    auto param = args.Next();
    if (field.starts_with('@')) field.remove_prefix(1);
    if (field.empty() || param.size() < 2 || param.front() != '$') return "ERR VSIM requires @field and $param";
    auto& phase = request.phase;
    phase.vec_field = field;
    phase.vec_param = param.substr(1);
    while (args.Has()) {
      const char* error = nullptr;
      if (args.Take("KNN")) {
        error = Positive(phase.knn_k, "ERR KNN requires k", "ERR KNN k must be a positive integer");
      } else if (args.Take("EF_RUNTIME")) {
        error =
            Positive(phase.ef_runtime, "ERR EF_RUNTIME requires a value", "ERR EF_RUNTIME must be a positive integer");
      } else if (args.Take("OVERSAMPLE")) {
        error = Positive(phase.oversample, "ERR OVERSAMPLE requires a value",
                         "ERR OVERSAMPLE must be a positive integer (<= 1024)", 1024);
      } else if (args.Take("FILTER")) {
        if (!args.Has()) return "ERR VSIM FILTER requires a query";
        phase.vec_filter_query = args.Next();
      } else {
        break;
      }
      if (error) return error;
    }
    return nullptr;
  }

  const char* Rrf() {
    auto& config = request.config;
    config.method = FusionMethod::kRrf;
    while (args.Has()) {
      if (args.Take("CONSTANT")) {
        if (!args.Has()) return "ERR CONSTANT requires a value";
        if (!args.Number(config.rrf_k) || config.rrf_k <= 0) return "ERR CONSTANT must be a positive number";
      } else if (args.Take("TEXT_WEIGHT")) {
        if (!args.Has()) return "ERR TEXT_WEIGHT requires a value";
        if (!args.Number(config.text_weight) || config.text_weight < 0) return "ERR TEXT_WEIGHT must be non-negative";
      } else if (args.Take("VECTOR_WEIGHT")) {
        if (!args.Has()) return "ERR VECTOR_WEIGHT requires a value";
        if (!args.Number(config.vector_weight) || config.vector_weight < 0)
          return "ERR VECTOR_WEIGHT must be non-negative";
      } else {
        break;
      }
    }
    return nullptr;
  }

  const char* Combine() {
    if (!args.Has()) return "ERR COMBINE requires RRF or LINEAR";
    if (args.Take("RRF")) return Rrf();
    if (!args.Take("LINEAR")) return "ERR COMBINE expects RRF or LINEAR";
    request.config.method = FusionMethod::kLinear;
    if (!args.Take("ALPHA")) return nullptr;
    if (!args.Has()) return "ERR ALPHA requires a value";
    double& alpha = request.config.alpha;
    if (!args.Number(alpha) || alpha < 0 || alpha > 1) return "ERR ALPHA must be in [0, 1]";
    return nullptr;
  }

  const char* Option(std::string_view keyword) {
    auto& opts = request.opts;
    if (MatchArg(keyword, "COMBINE")) return Combine();
    if (MatchArg(keyword, "PARAMS")) return args.Params(request.params);
    if (MatchArg(keyword, "RETURN")) return args.ReturnFields(opts);
    if (MatchArg(keyword, "LIMIT")) return args.Limit(opts);
    if (MatchArg(keyword, "TIMEOUT")) return args.Timeout(opts);
    if (MatchArg(keyword, "DIALECT")) return args.Dialect(opts, "ERR DIALECT must be an integer between 1 and 4");
    if (MatchArg(keyword, "WITHSCORES"))
      opts.withscores = true;
    else if (MatchArg(keyword, "EXPLAINSCORE"))
      opts.explainscore = true;
    else if (MatchArg(keyword, "NOCONTENT"))
      opts.nocontent = true;
    else if (MatchArg(keyword, "WITHPAYLOADS"))
      opts.withpayloads = true;
    else
      return "ERR unknown FT.HYBRID option";
    return nullptr;
  }

  const char* Parse() {
    bool has_search = false;
    bool has_vsim = false;
    while (args.Has()) {
      auto keyword = args.Next();
      const char* error;
      if (MatchArg(keyword, "SEARCH")) {
        has_search = true;
        error = Search();
      } else if (MatchArg(keyword, "VSIM")) {
        has_vsim = true;
        error = Vector();
      } else {
        error = Option(keyword);
      }
      if (error) return error;
    }
    if (request.phase.knn_k > GetMaxSearchResults()) return "ERR KNN k exceeds MAXSEARCHRESULTS";
    if (!has_search || !has_vsim) return "ERR FT.HYBRID requires both SEARCH and VSIM clauses";
    return nullptr;
  }
};

std::string PrepareHybrid(const IndexEntry& entry, HybridRequest& request, size_t& doc_count) {
  auto& query = request.query;
  query.max_knn_k = GetMaxSearchResults();
  {
    std::shared_lock lock(entry.Mutex());
    ConfigureQueryLocked(entry, request.opts, query, request.dictionary);
    if (const char* error = DecodeHybridVector(entry.spec, request.phase, request.params, request.vector)) return error;
    doc_count = entry.doc_store.Size();
  }
  if (request.opts.timeout_ms > 0) query.deadline_ms = SaturatingAddMs(NowMs(), request.opts.timeout_ms);
  entry.RecordQueryUse(query.dialect);

  auto parsing = query;
  parsing.params = &request.params;
  if (request.dictionary) parsing.custom_dict = &*request.dictionary;
  std::string error;
  if (!request.phase.vec_filter_query.empty()) {
    request.filter.emplace();
    if (!ParseQuery(request.phase.vec_filter_query, *request.filter, error, parsing)) return error;
  }
  if (!ParseQuery(request.phase.text_query, request.text, error, parsing)) return error;
  return {};
}

int DispatchClusterHybrid(ValkeyModuleCtx* ctx, const std::string& name, HybridRequest&& request) {
  const auto& opts = request.opts;
  const auto cap = GetClusterMaxScatterLimit();
  auto& phase = request.phase;
  if (phase.knn_k > cap) return ValkeyModule_ReplyWithError(ctx, "ERR VSIM KNN exceeds CLUSTER_MAX_SCATTER_LIMIT");
  if (phase.text_limit > 0 && static_cast<uint64_t>(phase.text_limit) > cap)
    return ValkeyModule_ReplyWithError(ctx, "ERR TEXT_LIMIT exceeds CLUSTER_MAX_SCATTER_LIMIT");

  gemini_search::ClusterHybridPlan plan;
  plan.hcfg = request.config;
  plan.has_limit = opts.has_limit;
  if (opts.has_limit) {
    plan.limit_offset = static_cast<size_t>(opts.limit_offset);
    plan.limit_count = static_cast<size_t>(opts.limit_count);
    if (plan.limit_offset > cap || plan.limit_count > cap - plan.limit_offset)
      return ValkeyModule_ReplyWithError(ctx, "ERR LIMIT offset+count exceeds CLUSTER_MAX_SCATTER_LIMIT");
  }
  plan.count_only = CountOnly(opts);
  plan.withscores = opts.withscores;
  plan.explainscore = opts.explainscore;
  plan.withpayloads = opts.withpayloads;
  plan.nocontent = opts.nocontent;
  plan.timeout_ms = opts.timeout_ms;
  phase.index_name = name;
  phase.scorer = static_cast<uint8_t>(opts.scorer);
  phase.dialect = request.query.dialect;
  phase.remaining_timeout_ms = opts.timeout_ms;
  phase.params.reserve(request.params.size());
  for (auto& [key, value] : request.params) phase.params.emplace_back(key, std::move(value));
  plan.phase1_req = std::move(phase);
  ConfigureFetch(plan.fetch_template, name, opts);
  return gemini_search::ExecuteClusterHybrid(ctx, std::move(plan));
}

struct HybridPage {
  size_t total = 0;
  std::vector<HybridHit> hits;
};

enum class HybridExecution { kSynchronous, kWorker };

// Both local paths hold the index lock through evaluation and projection.
// Preserve when the deadline is sampled relative to the text partial sort.
std::string EvaluateHybridPage(const IndexEntry& entry, const HybridRequest& request, HybridExecution execution,
                               HybridPage& page) {
  auto query = request.query;
  if (request.dictionary) query.custom_dict = &*request.dictionary;
  HybridBranches branches{entry, query, request.params};
  std::string error;
  auto vectors =
      branches.Vector(request.phase, request.vector, request.filter ? &request.filter->root : nullptr, error);
  if (!error.empty()) return error;
  auto text = branches.Text(request.text.root, error);
  if (!error.empty()) return error;
  if (execution == HybridExecution::kSynchronous) LimitHybridText(text, request.phase.text_limit);
  if (query.deadline_ms > 0 && NowMs() >= query.deadline_ms) return "ERR query timeout";
  if (execution == HybridExecution::kWorker) LimitHybridText(text, request.phase.text_limit);

  const auto& opts = request.opts;
  // Both values were validated as non-negative signed integers. Add in
  // unsigned space and keep the full union count before slicing the page.
  size_t top_k = 0;
  if (opts.has_limit && opts.limit_count > 0)
    top_k = static_cast<size_t>(opts.limit_offset) + static_cast<size_t>(opts.limit_count);
  page.hits = FuseHybridResults(text, vectors, request.config, top_k, &page.total);
  if (opts.has_limit) SliceByLimit(page.hits, opts.limit_offset, opts.limit_count);
  return {};
}

const std::string& HybridFieldName(const SearchOptions& opts, const std::string& key) {
  auto alias = opts.return_aliases.find(key);
  return alias == opts.return_aliases.end() ? key : alias->second;
}

// Synchronous rows borrow field bytes until the reply returns under the lock.
// Worker rows copy the same projection into FetchedHybridRow before unlocking.
struct HybridRowView {
  const HybridHit& hit;
  bool has_payload = false;
  std::string_view payload;
  std::vector<std::pair<std::string_view, std::string_view>> fields;
  bool empty_array = false;
};

template <class Row>
void ProjectHybridRow(Row& row, const Document& doc, const SearchOptions& opts, HybridExecution execution) {
  if (opts.withpayloads && doc.has_payload) {
    row.has_payload = true;
    row.payload = std::string_view(doc.payload.data(), doc.payload.size());
  }
  if (opts.nocontent) return;
  // Historically only the direct, non-explained score projection suppresses
  // a stored field or alias colliding with the computed score attribute.
  const bool hide_score = execution == HybridExecution::kSynchronous && opts.withscores && !opts.explainscore;
  auto add = [&](std::string_view key, std::string_view value) {
    if (!hide_score || key != "__hybrid_score") row.fields.emplace_back(key, value);
  };
  if (opts.has_return) {
    row.fields.reserve(opts.return_fields.size());
    for (const auto& name : opts.return_fields) {
      auto it = doc.fields.find(name);
      add(HybridFieldName(opts, name),
          it == doc.fields.end() ? std::string_view("") : std::string_view(it->second.data(), it->second.size()));
    }
  } else {
    row.fields.reserve(doc.fields.size());
    for (const auto& [key, value] : doc.fields) add({key.data(), key.size()}, {value.data(), value.size()});
    std::sort(row.fields.begin(), row.fields.end(), [](const auto& a, const auto& b) { return a.first < b.first; });
  }
}

// The direct reader historically returns an empty array for a missing
// document unless an explained score supplies the attribute list itself.
HybridRowView ViewHybridRow(const HybridHit& hit, const DocumentStore& store, const SearchOptions& opts) {
  HybridRowView row{hit, false, {}, {}};
  if (opts.nocontent && !opts.withpayloads) return row;
  if (const auto* doc = store.Get(hit.doc_id)) {
    ProjectHybridRow(row, *doc, opts, HybridExecution::kSynchronous);
  } else if (opts.withscores && opts.explainscore) {
    for (const auto& field : opts.return_fields) {
      row.fields.emplace_back(HybridFieldName(opts, field), "");
    }
  } else {
    row.empty_array = true;
  }
  return row;
}

int ReplyLocalHybrid(ValkeyModuleCtx* ctx, const IndexEntry& entry, const HybridRequest& request) {
  gemini_search::ScopedQueryDeadline deadline(request.query.deadline_ms);
  std::shared_lock lock(entry.Mutex());
  HybridPage page;
  auto error = EvaluateHybridPage(entry, request, HybridExecution::kSynchronous, page);
  if (!error.empty()) return ReplyQueryError(ctx, error.c_str());
  return ReplyHybridRows(ctx, request.opts, request.config, static_cast<long long>(page.total), page.hits,
                         [&](const HybridHit& hit) { return ViewHybridRow(hit, entry.doc_store, request.opts); });
}

struct AsyncHybridContext {
  std::mutex mu;
  ValkeyModuleBlockedClient* bc = nullptr;
  bool cancelled = false;
  std::string error;
  HybridConfig config;
  long long total_count = 0;
  SearchOptions opts;
  std::vector<FetchedHybridRow> rows;
};

int ReplyHybridTimeout(ValkeyModuleCtx* ctx, const char* message) {
  if (IsOnTimeoutReturn()) return ReplySearchCount(ctx, 0);
  return ValkeyModule_ReplyWithError(ctx, message);
}

int ReplyAsyncHybrid(ValkeyModuleCtx* ctx, const AsyncHybridContext& result) {
  if (result.error.find("timeout") != std::string::npos) return ReplyHybridTimeout(ctx, result.error.c_str());
  if (!result.error.empty()) return ValkeyModule_ReplyWithError(ctx, result.error.c_str());
  return ReplyFetchedHybrid(ctx, result.opts, result.config, result.total_count, result.rows);
}

void RunHybridWorker(const std::string& name, const std::shared_ptr<IndexEntry>& entry, const HybridRequest& request,
                     AsyncHybridContext& result) {
  if (!IsCurrentIndex(name, entry)) {
    result.error = "ERR index changed during query";
    return;
  }
  std::shared_lock lock(entry->Mutex());
  HybridPage page;
  result.error = EvaluateHybridPage(*entry, request, HybridExecution::kWorker, page);
  if (!result.error.empty()) return;
  result.total_count = static_cast<long long>(page.total);
  result.rows.reserve(page.hits.size());
  for (auto& hit : page.hits) {
    auto& row = result.rows.emplace_back();
    row.hit = std::move(hit);
    if (request.opts.nocontent && !request.opts.withpayloads) continue;
    if (const auto* doc = entry->doc_store.Get(row.hit.doc_id))
      ProjectHybridRow(row, *doc, request.opts, HybridExecution::kWorker);
  }
}

int SubmitHybrid(ValkeyModuleCtx* ctx, const std::string& name, const std::shared_ptr<IndexEntry>& entry,
                 HybridRequest&& request) {
  static BlockedClientRegistry<AsyncHybridContext> registry;
  using Holder = std::shared_ptr<AsyncHybridContext>;
  auto reply = [](ValkeyModuleCtx* client, ValkeyModuleString**, int) {
    auto* holder = static_cast<Holder*>(ValkeyModule_GetBlockedClientPrivateData(client));
    if (!holder || !*holder) return ValkeyModule_ReplyWithError(client, "ERR async hybrid query internal error");
    return ReplyAsyncHybrid(client, **holder);
  };
  auto timeout = [](ValkeyModuleCtx* client, ValkeyModuleString**, int) {
    return ReplyHybridTimeout(client, "ERR query timed out");
  };
  auto release = [](ValkeyModuleCtx*, void* priv) { delete static_cast<Holder*>(priv); };
  auto disconnect = [](ValkeyModuleCtx*, ValkeyModuleBlockedClient* client) { registry.OnDisconnect(client); };

  auto* bc = ValkeyModule_BlockClient(ctx, reply, timeout, release, 0);
  if (!bc) return ValkeyModule_ReplyWithError(ctx, "ERR failed to block client for async hybrid");
  auto result = std::make_shared<AsyncHybridContext>();
  result->bc = bc;
  registry.Register(bc, result);
  ValkeyModule_SetDisconnectCallback(bc, disconnect);
  GetSearchExecutor().Submit([result, bc, name, entry, request = std::move(request)]() mutable {
    {
      std::lock_guard lock(result->mu);
      if (result->cancelled) return;
    }
    RunHybridWorker(name, entry, request, *result);
    result->opts = std::move(request.opts);
    result->config = request.config;
    registry.Unblock(result, bc);
  });
  return VALKEYMODULE_OK;
}
}  // namespace

// FT.HYBRID <index>
//   SEARCH <text_query> [SCORER <scorer>] [TEXT_LIMIT <n>]
//   VSIM @<vec_field> $<param> [KNN <k>] [EF_RUNTIME <ef>] [OVERSAMPLE <n>] [FILTER <vec_filter_query>]
//   [COMBINE RRF [CONSTANT <k>] [TEXT_WEIGHT <w>] [VECTOR_WEIGHT <w>]
//          | LINEAR [ALPHA <alpha>]]
//   [PARAMS <count> <name> <val> ...]
//   [RETURN <count> <field> [AS <alias>] ...]
//   [LIMIT <offset> <num>]
//   [WITHSCORES] [EXPLAINSCORE] [NOCONTENT] [WITHPAYLOADS]
//   [TIMEOUT <ms>] [DIALECT <d>]
int FtHybridCommand(ValkeyModuleCtx* ctx, ValkeyModuleString** argv, int argc) {
  if (argc < 5) return ValkeyModule_WrongArity(ctx);
  ValkeyModule_AutoMemory(ctx);

  std::string idx_str = ResolveAlias(std::string(ArgView(argv[1])));
  auto entry_ptr = GetIndexEntryShared(idx_str);
  if (!entry_ptr) {
    return ValkeyModule_ReplyWithError(ctx, "ERR index not found");
  }
  HybridRequest request;
  const bool scatter = gemini_search::ClusterManager::Instance().IsClusterScatterEnabled();
  request.opts.timeout_ms = GetQueryTimeoutMs(scatter);
  int pos = 2;
  HybridParser parser{{argv, argc, pos}, request};
  if (const char* error = parser.Parse()) return ValkeyModule_ReplyWithError(ctx, error);

  TouchIndex(*entry_ptr);
  size_t doc_count = 0;
  auto error = PrepareHybrid(*entry_ptr, request, doc_count);
  if (!error.empty()) return ValkeyModule_ReplyWithError(ctx, error.c_str());
  if (scatter) return DispatchClusterHybrid(ctx, idx_str, std::move(request));

  const size_t threshold = GetAsyncMinDocs();
  if (threshold > 0 && doc_count >= threshold) return SubmitHybrid(ctx, idx_str, entry_ptr, std::move(request));
  return ReplyLocalHybrid(ctx, *entry_ptr, request);
}
