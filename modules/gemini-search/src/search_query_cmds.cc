#include "cluster_agg_reduce.h"
#include "cluster_coordinator.h"
#include "cluster_merger.h"
#include "cluster_topology.h"
#include "search_internal.h"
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
  if (root.type != QueryNode::Type::kTextMatch || root.is_phrase ||
      root.text_terms.size() != 1 || opts.withscores || opts.has_sortby ||
      opts.has_inkeys || !opts.numeric_filters.empty() || opts.has_geofilter ||
      entry.doc_store.HasExpiringDocs() || !opts.has_limit ||
      opts.limit_offset < 0 || opts.limit_count < 0) {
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

static void ReplyWithDocFields(ValkeyModuleCtx* ctx, const Document* doc,
                               const SearchOptions& opts,
                               const std::string* score_val,
                               const std::unordered_set<std::string>& query_terms,
                               const std::string& score_name = "__vec_score",
                               bool is_hybrid = false) {
  if (!doc) {
    ValkeyModule_ReplyWithEmptyArray(ctx);
    return;
  }

  std::vector<std::string> keys;
  if (opts.has_return) {
    keys = opts.return_fields;
  } else {
    keys.reserve(doc->fields.size());
    for (auto& [k, v] : doc->fields) {
      keys.push_back(gemini_search::ToStdString(k));
    }
    std::sort(keys.begin(), keys.end());
  }

  std::string projected;
  if (score_val) {
    projected = is_hybrid ? score_name : DistanceOutputName(opts, score_name);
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

  std::unordered_set<std::string> hl_set(opts.highlight_fields.begin(),
                                          opts.highlight_fields.end());
  std::unordered_set<std::string> sm_set(opts.summarize_fields.begin(),
                                          opts.summarize_fields.end());

  for (auto& k : keys) {
    auto ait = opts.return_aliases.find(k);
    const std::string& out_key = (ait != opts.return_aliases.end()) ? ait->second : k;
    ValkeyModule_ReplyWithStringBuffer(ctx, out_key.data(), out_key.size());
    auto fit = doc->fields.find(k);
    if (fit != doc->fields.end()) {
      std::string val = gemini_search::ToStdString(fit->second);
      bool do_hl = opts.has_highlight && (hl_set.empty() || hl_set.count(k));
      bool do_sm = opts.has_summarize && (sm_set.empty() || sm_set.count(k));
      if (do_sm && !query_terms.empty()) {
        val = ApplySummarize(val, query_terms, opts.summarize_frags,
                             opts.summarize_len, opts.summarize_separator);
      }
      if (do_hl && !query_terms.empty()) {
        val = ApplyHighlight(val, query_terms, opts.highlight_open, opts.highlight_close);
      }
      ValkeyModule_ReplyWithStringBuffer(ctx, val.data(), val.size());
    } else {
      ValkeyModule_ReplyWithCString(ctx, "");
    }
  }
}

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


  while (arg_i < argc) {
    auto kw = ArgView(argv[arg_i]);
    if (explain && !MatchArg(kw, "PARAMS") && !MatchArg(kw, "DIALECT")) return Error("ERR unknown explain option");

    if (MatchArg(kw, "PARAMS")) {
      arg_i++;
      if (arg_i >= argc) {
        return Error("ERR PARAMS requires count");
      }
      long long param_count = 0;
      bool valid = ValkeyModule_StringToLongLong(argv[arg_i], &param_count) == VALKEYMODULE_OK;
      arg_i++;
      if (!valid || param_count < 0 || param_count % 2 != 0) {
        return Error("ERR PARAMS count must be a non-negative even integer");
      }
      long pairs = param_count / 2;
      for (long p = 0; p < pairs; p++) {
        if (arg_i + 1 >= argc) {
          return Error("ERR not enough PARAMS values");
        }
        std::string pname(ArgView(argv[arg_i]));
        std::string pval = ArgStr(argv[arg_i + 1]);
        arg_i += 2;
        params[std::move(pname)] = std::move(pval);
      }
    } else if (MatchArg(kw, "RETURN")) {
      arg_i++;
      if (arg_i >= argc) {
        return Error("ERR RETURN requires count");
      }
      long long ret_count = 0;
      bool valid = ValkeyModule_StringToLongLong(argv[arg_i], &ret_count) == VALKEYMODULE_OK;
      arg_i++;
      if (!valid || ret_count < 0) {
        return Error("ERR RETURN count must be a non-negative integer");
      }
      opts.has_return = true;
      for (long r = 0; r < ret_count; ) {
        if (arg_i >= argc) {
          return Error("ERR not enough RETURN fields");
        }
        std::string fname(ArgView(argv[arg_i]));
        arg_i++;
        r++;
        if (r + 2 <= ret_count && arg_i + 1 < argc &&
            MatchArg(ArgView(argv[arg_i]), "AS")) {
          std::string alias(ArgView(argv[arg_i + 1]));
          opts.return_aliases[fname] = std::move(alias);
          arg_i += 2;
          r += 2;
        }
        opts.return_fields.push_back(std::move(fname));
      }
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
      arg_i++;
      if (arg_i + 1 >= argc) {
        return Error("ERR LIMIT requires offset and count");
      }
      long long off = 0, cnt = 0;
      if (ValkeyModule_StringToLongLong(argv[arg_i], &off) != VALKEYMODULE_OK ||
          ValkeyModule_StringToLongLong(argv[arg_i + 1], &cnt) != VALKEYMODULE_OK || off < 0 || cnt < 0) {
        return Error("ERR LIMIT offset and count must be non-negative integers");
      }
      opts.limit_offset = off;
      opts.limit_count = cnt;
      opts.has_limit = true;
      arg_i += 2;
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
      arg_i++;
      if (arg_i >= argc) {
        return Error("ERR TIMEOUT requires value");
      }
      long long tms = 0;
      bool valid = ValkeyModule_StringToLongLong(argv[arg_i], &tms) == VALKEYMODULE_OK;
      if (!valid || tms < 0) {
        return Error("ERR TIMEOUT must be a non-negative integer");
      }
      opts.timeout_ms = tms;
      arg_i++;
    } else if (MatchArg(kw, "DIALECT")) {
      arg_i++;
      if (arg_i >= argc)
        return Error("ERR DIALECT requires value");
      long long value = 0;
      if (ValkeyModule_StringToLongLong(argv[arg_i], &value) != VALKEYMODULE_OK || value < 1 || value > 4) {
        return Error("ERR DIALECT must be an integer in [1, 4]");
      }
      opts.dialect = static_cast<int>(value);
      opts.has_dialect = true;
      arg_i++;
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
      arg_i++;
      if (arg_i >= argc) {
        return Error("ERR SCORER requires a name");
      }
      auto sname = ArgView(argv[arg_i]);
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
        return Error("ERR unknown SCORER");
      }
      arg_i++;
    } else {
      return Error("ERR unknown search option");
    }
  }

  return true;
}

int FtSearchCommand(ValkeyModuleCtx* ctx, ValkeyModuleString** argv,
                           int argc) {
  if (argc < 3) return ValkeyModule_WrongArity(ctx);
  ValkeyModule_AutoMemory(ctx);

  std::string idx_str = ResolveAlias(std::string(ArgView(argv[1])));
  auto entry_ptr = GetIndexEntryShared(idx_str);
  if (!entry_ptr) {
    return ValkeyModule_ReplyWithError(ctx, "ERR index not found");
  }
  auto& entry = *entry_ptr;

  std::string query_str(ArgView(argv[2]));

  // Parse optional blocks: PARAMS, RETURN, SORTBY, LIMIT, etc.
  std::unordered_map<std::string, std::string> params;
  SearchOptions opts;
  if (!ParseSearchOptions(ctx, argv, 3, argc, opts, params)) return VALKEYMODULE_OK;

  // Build query options
  TouchIndex(entry);
  QueryOptions qopts;
  qopts.max_knn_k = GetMaxSearchResults();
  std::unordered_set<std::string> custom_dict_copy;
  bool has_custom_dict = false;
  {
    std::shared_lock<std::shared_mutex> idx_lk(entry.Mutex());
    qopts.nostopwords = opts.nostopwords || opts.verbatim;
    qopts.infields = opts.infields;
    qopts.slop = opts.slop;
    qopts.has_slop = opts.has_slop;
    qopts.inorder = opts.inorder;
    qopts.stem = !opts.verbatim;
    qopts.schema = entry.query_schema;
    qopts.language = opts.has_language ? opts.language : entry.spec.language;
    qopts.dialect = opts.has_dialect ? opts.dialect : GetDefaultDialect();
    qopts.scorer = opts.scorer;
    qopts.max_expansions = GetMaxExpansions();
    qopts.min_stem_len = GetMinStemLen();
    if (!entry.spec.custom_dict.empty()) {
      std::shared_lock<std::shared_mutex> dlk(GetTermDictsMutex());
      auto dit = GetTermDicts().find(entry.spec.custom_dict);
      if (dit != GetTermDicts().end()) {
        custom_dict_copy = dit->second.Terms();
        has_custom_dict = true;
        qopts.custom_dict = &custom_dict_copy;
      }
    }
    if (entry.spec.nohl || entry.spec.nooffsets) {
      opts.has_highlight = false;
    }
  }
  if (opts.timeout_ms > 0) {
    qopts.deadline_ms = SaturatingAddMs(NowMs(), static_cast<int64_t>(opts.timeout_ms));
  }
  entry.RecordQueryUse(qopts.dialect);

  qopts.params = &params;
  ParsedQuery parsed;
  std::string parse_error;
  if (!ParseQuery(query_str, parsed, parse_error, qopts)) {
    return ValkeyModule_ReplyWithError(ctx, parse_error.c_str());
  }
  qopts.params = nullptr;

  // Match RediSearch default pagination: FT.SEARCH defaults to LIMIT 0 10 when omitted
  if (parsed.has_knn) {
    std::shared_lock<std::shared_mutex> idx_lk(entry.Mutex());
    if (auto* err = AddKnnFilters(parsed, entry.spec, opts)) return ValkeyModule_ReplyWithError(ctx, err);
  }
  if (!opts.has_limit && !parsed.has_knn) {
    opts.has_limit = true;
    opts.limit_offset = 0;
    opts.limit_count = 10;
  }

  // Collect query terms for HIGHLIGHT/SUMMARIZE
  std::unordered_set<std::string> query_terms;
  if (opts.has_highlight || opts.has_summarize) {
    CollectQueryTerms(parsed.root, query_terms);
  }

  // Phase 68: Cluster Query-Then-Fetch Scatter-Gather path (non-blocking)
  if (gemini_search::ClusterManager::Instance().IsClusterScatterEnabled()) {
    // Upfront schema & option validation on Coordinator before scattering RPCs
    {
      std::shared_lock<std::shared_mutex> idx_lk(entry.Mutex());
      if (parsed.has_knn) {
        std::vector<float> qvec;
        if (const auto* err = DecodeKnnQuery(entry.spec, parsed, params, qvec)) {
          return ValkeyModule_ReplyWithError(ctx, err);
        }
      } else {
        for (const auto& nf : opts.numeric_filters) {
          const auto* nf_spec = entry.spec.FindField(nf.field);
          if (!nf_spec || nf_spec->type != FieldType::kNumeric) {
            return ValkeyModule_ReplyWithError(ctx, "ERR FILTER field is not a NUMERIC field");
          }
        }
        if (opts.has_geofilter) {
          const auto* gf_fspec = entry.spec.FindField(opts.geofilter_field);
          if (!gf_fspec || gf_fspec->type != FieldType::kGeo) {
            return ValkeyModule_ReplyWithError(ctx, "ERR GEOFILTER field is not a GEO field");
          }
        }
        if (opts.has_sortby && !entry.spec.FindField(opts.sortby_field)) {
          return ValkeyModule_ReplyWithError(ctx, "ERR SORTBY field not in schema");
        }
      }
    }

    bool count_only = (opts.has_limit && opts.limit_offset == 0 && opts.limit_count == 0);
    size_t max_scatter = GetClusterMaxScatterLimit();
    size_t max_sr = GetMaxSearchResults();
    size_t scatter_limit_k = 0;

    if (!count_only) {
      if (parsed.has_knn) {
        if (parsed.knn_k > max_scatter) {
          return ValkeyModule_ReplyWithError(
              ctx, "ERR KNN K exceeds CLUSTER_MAX_SCATTER_LIMIT");
        }
        scatter_limit_k = parsed.knn_k;
      } else if (opts.has_limit) {
        uint64_t off_u = static_cast<uint64_t>(opts.limit_offset);
        uint64_t cnt_u = static_cast<uint64_t>(opts.limit_count);
        if (off_u > max_scatter || cnt_u > max_scatter - off_u) {
          return ValkeyModule_ReplyWithError(
              ctx, "ERR LIMIT offset + count exceeds CLUSTER_MAX_SCATTER_LIMIT");
        }
        scatter_limit_k = off_u + std::min<uint64_t>(cnt_u, max_sr);
      } else {
        scatter_limit_k = std::min(max_sr, max_scatter);
      }
    }

    gemini_search::ClusterSearchPlan plan;
    plan.phase1_req.index_name = idx_str;
    plan.phase1_req.query_str = query_str;
    plan.phase1_req.params.reserve(params.size());
    for (const auto& [k, v] : params) plan.phase1_req.params.emplace_back(k, v);

    int64_t eff_timeout = static_cast<int64_t>(opts.timeout_ms);
    plan.timeout_ms = eff_timeout;
    plan.phase1_req.remaining_timeout_ms = eff_timeout;
    plan.phase1_req.limit_k = static_cast<uint64_t>(scatter_limit_k);
    plan.phase1_req.count_only = count_only;
    plan.phase1_req.withscores = opts.withscores;
    plan.phase1_req.verbatim = opts.verbatim;
    plan.phase1_req.nostopwords = opts.nostopwords;
    plan.phase1_req.inorder = opts.inorder;
    plan.phase1_req.slop = opts.slop;
    plan.phase1_req.has_slop = opts.has_slop;
    plan.phase1_req.dialect = qopts.dialect;
    plan.phase1_req.scorer = static_cast<uint8_t>(opts.scorer);
    plan.phase1_req.has_language = opts.has_language;
    plan.phase1_req.language = opts.language;
    plan.phase1_req.infields = opts.infields;
    plan.phase1_req.has_inkeys = opts.has_inkeys;
    plan.phase1_req.inkeys = opts.inkeys;
    plan.phase1_req.has_sortby = opts.has_sortby;
    plan.phase1_req.sortby_field = opts.sortby_field;
    plan.phase1_req.sortby_desc = opts.sortby_desc;
    plan.phase1_req.numeric_filters.reserve(opts.numeric_filters.size());
    for (const auto& nf : opts.numeric_filters) {
      plan.phase1_req.numeric_filters.push_back(
          {nf.field, nf.min, nf.max, nf.min_exclusive, nf.max_exclusive});
    }
    plan.phase1_req.has_geofilter = opts.has_geofilter;
    plan.phase1_req.geofilter_field = opts.geofilter_field;
    plan.phase1_req.geofilter_lon = opts.geofilter_lon;
    plan.phase1_req.geofilter_lat = opts.geofilter_lat;
    plan.phase1_req.geofilter_radius = opts.geofilter_radius;
    plan.phase1_req.geofilter_unit = static_cast<uint8_t>(opts.geofilter_unit);

    plan.fetch_template.index_name = idx_str;
    plan.fetch_template.nocontent = opts.nocontent;
    plan.fetch_template.withpayloads = opts.withpayloads;
    plan.fetch_template.has_return = opts.has_return;
    plan.fetch_template.return_fields = opts.return_fields;
    plan.fetch_template.return_aliases.reserve(opts.return_aliases.size());
    for (const auto& [k, v] : opts.return_aliases) {
      plan.fetch_template.return_aliases.emplace_back(k, v);
    }
    plan.fetch_template.has_highlight = opts.has_highlight;
    plan.fetch_template.highlight_fields = opts.highlight_fields;
    plan.fetch_template.highlight_open = opts.highlight_open;
    plan.fetch_template.highlight_close = opts.highlight_close;
    plan.fetch_template.has_summarize = opts.has_summarize;
    plan.fetch_template.summarize_fields = opts.summarize_fields;
    plan.fetch_template.summarize_frags = opts.summarize_frags;
    plan.fetch_template.summarize_len = opts.summarize_len;
    plan.fetch_template.summarize_separator = opts.summarize_separator;
    plan.fetch_template.query_terms.assign(query_terms.begin(), query_terms.end());

    plan.is_knn = parsed.has_knn;
    plan.knn_k = parsed.knn_k;
    plan.knn_score_alias = parsed.knn_score_alias.empty() ? "__vec_score" : parsed.knn_score_alias;
    plan.has_limit = opts.has_limit;
    plan.limit_offset = opts.has_limit ? static_cast<size_t>(opts.limit_offset) : 0;
    plan.limit_count = (opts.has_limit && opts.limit_count >= 0)
                           ? static_cast<size_t>(opts.limit_count)
                           : 0;
    plan.withscores = opts.withscores;
    plan.explainscore = opts.explainscore;
    plan.scorer_name = opts.scorer_name;
    plan.withsortkeys = opts.withsortkeys;
    plan.has_sortby = opts.has_sortby;
    plan.withpayloads = opts.withpayloads;
    plan.nocontent = opts.nocontent;

    return gemini_search::ExecuteClusterSearch(ctx, std::move(plan));
  }

  // KNN path
  if (parsed.has_knn) {
    std::vector<float> qvec;
    bool has_vidx = false;
    size_t doc_count = 0;
    {
      std::shared_lock<std::shared_mutex> idx_lk(entry.Mutex());
      if (const auto* err = DecodeKnnQuery(entry.spec, parsed, params, qvec)) {
        return ValkeyModule_ReplyWithError(ctx, err);
      }
      has_vidx = (entry.vector_indices.Get(parsed.knn_field) != nullptr);
      doc_count = entry.doc_store.Size();
    }

    // Phase 50: Non-blocking async KNN offload via BlockedClientRegistry
    size_t async_min = GetAsyncMinDocs();
    if (async_min > 0 && doc_count >= async_min && has_vidx) {
      struct AsyncKnnRow {
        std::string doc_id;
        bool has_payload = false;
        std::string payload;
        std::vector<std::pair<std::string, std::string>> fields;
      };
      struct AsyncKnnContext {
        std::mutex mu;
        ValkeyModuleBlockedClient* bc = nullptr;
        bool cancelled = false;
        std::string error;
        bool count_only = false;
        long long total_count = 0;
        SearchOptions opts;
        std::string score_field;
        std::vector<AsyncKnnRow> rows;
      };
      static BlockedClientRegistry<AsyncKnnContext> s_knn_reg;

      auto ReplyCb = [](ValkeyModuleCtx* c, ValkeyModuleString** /*av*/, int /*ac*/) -> int {
        auto* holder = static_cast<std::shared_ptr<AsyncKnnContext>*>(
            ValkeyModule_GetBlockedClientPrivateData(c));
        if (!holder || !(*holder)) {
          return ValkeyModule_ReplyWithError(c, "ERR async query internal error");
        }
        auto& r = *(*holder);
        if (!r.error.empty()) {
          if (IsOnTimeoutReturn() && r.error.find("timeout") != std::string::npos) {
            ValkeyModule_ReplyWithArray(c, 1);
            ValkeyModule_ReplyWithLongLong(c, 0);
            return VALKEYMODULE_OK;
          }
          return ValkeyModule_ReplyWithError(c, r.error.c_str());
        }
        if (r.count_only) {
          if (IsResp3Client(c)) {
            ValkeyModule_ReplyWithMap(c, 3);
            ValkeyModule_ReplyWithSimpleString(c, "total_results");
            ValkeyModule_ReplyWithLongLong(c, r.total_count);
            ValkeyModule_ReplyWithSimpleString(c, "results");
            ValkeyModule_ReplyWithArray(c, 0);
            ValkeyModule_ReplyWithSimpleString(c, "warning");
            ValkeyModule_ReplyWithArray(c, 0);
          } else {
            ValkeyModule_ReplyWithArray(c, 1);
            ValkeyModule_ReplyWithLongLong(c, r.total_count);
          }
          return VALKEYMODULE_OK;
        }
        long returned = static_cast<long>(r.rows.size());
        if (IsResp3Client(c)) {
          ValkeyModule_ReplyWithMap(c, 3);
          ValkeyModule_ReplyWithSimpleString(c, "total_results");
          ValkeyModule_ReplyWithLongLong(c, r.total_count);
          ValkeyModule_ReplyWithSimpleString(c, "results");
          ValkeyModule_ReplyWithArray(c, returned);
          for (const auto& row : r.rows) {
            long doc_pairs = 1 + (r.opts.withpayloads ? 1 : 0) + (r.opts.nocontent ? 0 : 1);
            ValkeyModule_ReplyWithMap(c, doc_pairs);
            ValkeyModule_ReplyWithSimpleString(c, "id");
            ValkeyModule_ReplyWithStringBuffer(c, row.doc_id.data(), row.doc_id.size());
            if (r.opts.withpayloads) {
              ValkeyModule_ReplyWithSimpleString(c, "payload");
              if (row.has_payload) {
                ValkeyModule_ReplyWithStringBuffer(c, row.payload.data(), row.payload.size());
              } else {
                ValkeyModule_ReplyWithNull(c);
              }
            }
            if (!r.opts.nocontent) {
              ValkeyModule_ReplyWithSimpleString(c, "extra_attributes");
              ValkeyModule_ReplyWithMap(c, static_cast<long>(row.fields.size()));
              for (const auto& [k, v] : row.fields) {
                ValkeyModule_ReplyWithStringBuffer(c, k.data(), k.size());
                ValkeyModule_ReplyWithStringBuffer(c, v.data(), v.size());
              }
            }
          }
          ValkeyModule_ReplyWithSimpleString(c, "warning");
          ValkeyModule_ReplyWithArray(c, 0);
          return VALKEYMODULE_OK;
        }
        long mult = 1 + (r.opts.withpayloads ? 1 : 0) + (r.opts.nocontent ? 0 : 1);
        ValkeyModule_ReplyWithArray(c, 1 + returned * mult);
        ValkeyModule_ReplyWithLongLong(c, r.total_count);
        for (const auto& row : r.rows) {
          ValkeyModule_ReplyWithStringBuffer(c, row.doc_id.data(), row.doc_id.size());
          if (r.opts.withpayloads) {
            if (row.has_payload) {
              ValkeyModule_ReplyWithStringBuffer(c, row.payload.data(), row.payload.size());
            } else {
              ValkeyModule_ReplyWithNull(c);
            }
          }
          if (!r.opts.nocontent) {
            ValkeyModule_ReplyWithArray(c, static_cast<long>(row.fields.size()) * 2);
            for (const auto& [k, v] : row.fields) {
              ValkeyModule_ReplyWithStringBuffer(c, k.data(), k.size());
              ValkeyModule_ReplyWithStringBuffer(c, v.data(), v.size());
            }
          }
        }
        return VALKEYMODULE_OK;
      };
      auto TimeoutCb = [](ValkeyModuleCtx* c, ValkeyModuleString** /*av*/, int /*ac*/) -> int {
        if (IsOnTimeoutReturn()) {
          ValkeyModule_ReplyWithArray(c, 1);
          ValkeyModule_ReplyWithLongLong(c, 0);
          return VALKEYMODULE_OK;
        }
        return ValkeyModule_ReplyWithError(c, "ERR query timed out");
      };
      auto FreeCb = [](ValkeyModuleCtx* /*c*/, void* priv) {
        delete static_cast<std::shared_ptr<AsyncKnnContext>*>(priv);
      };
      auto DiscCb = [](ValkeyModuleCtx* /*c*/, ValkeyModuleBlockedClient* bc) {
        s_knn_reg.OnDisconnect(bc);
      };

      // Pass timeout=0 so Redis does not race TimeoutCb/free against worker UnblockClient;
      // worker enforces opts.timeout_ms / qopts.deadline_ms.
      ValkeyModuleBlockedClient* bc =
          ValkeyModule_BlockClient(ctx, ReplyCb, TimeoutCb, FreeCb, 0);
      if (!bc) return ValkeyModule_ReplyWithError(ctx, "ERR failed to block client for async KNN");
      auto kctx = std::make_shared<AsyncKnnContext>();
      kctx->bc = bc;
      kctx->opts = opts;
      kctx->score_field = DistanceOutputName(opts, parsed.knn_score_alias.empty()
                                                      ? "__vec_score" : parsed.knn_score_alias);
      s_knn_reg.Register(bc, kctx);
      ValkeyModule_SetDisconnectCallback(bc, DiscCb);

      GetSearchExecutor().Submit(
          [kctx, bc, idx_str, entry_ptr, parsed = std::move(parsed), qvec = std::move(qvec),
           opts = std::move(opts), params = std::move(params),
           qopts = std::move(qopts), custom_dict_copy = std::move(custom_dict_copy),
           has_custom_dict]() mutable {
            if (has_custom_dict) qopts.custom_dict = &custom_dict_copy;
            else qopts.custom_dict = nullptr;
            {
              std::lock_guard<std::mutex> lk(kctx->mu);
              if (kctx->cancelled) return;
            }
            {
              if (!IsCurrentIndex(idx_str, entry_ptr)) {
                kctx->error = "ERR index changed during query";
              } else {
                const auto& e = *entry_ptr;
                gemini_search::ScopedQueryDeadline scoped_dl(qopts.deadline_ms);
                std::shared_lock<std::shared_mutex> idx_lk(e.Mutex());
                auto knn_res = RunKnnQuery(e, parsed, qopts, params, qvec, kctx->error,
                                            opts.has_inkeys ? &opts.inkeys : nullptr);
                if (kctx->error.empty() && qopts.deadline_ms > 0 && NowMs() >= qopts.deadline_ms) {
                  kctx->error = "ERR query timeout";
                }
                if (kctx->error.empty()) {
                  long long total_before = static_cast<long long>(knn_res.size());
                  kctx->total_count = total_before;
                  if (opts.has_limit && opts.limit_offset == 0 && opts.limit_count == 0) {
                    kctx->count_only = true;
                  } else {
                    if (opts.has_limit) {
                      SliceByLimit(knn_res, opts.limit_offset, opts.limit_count);
                    }
                    kctx->rows.reserve(knn_res.size());
                    for (const auto& kr : knn_res) {
                      AsyncKnnRow row;
                      row.doc_id = kr.doc_id;
                      const auto* doc = e.doc_store.Get(kr.doc_id);
                      if (doc) {
                        row.has_payload = doc->has_payload;
                        if (opts.withpayloads && doc->has_payload) row.payload = doc->payload;
                        if (!opts.nocontent) {
                          std::vector<std::string> keys;
                          if (opts.has_return) {
                            keys = opts.return_fields;
                          } else {
                            keys.reserve(doc->fields.size());
                            for (const auto& [k, v] : doc->fields) keys.push_back(gemini_search::ToStdString(k));
                            std::sort(keys.begin(), keys.end());
                          }
                          for (const auto& k : keys) {
                            auto ait = opts.return_aliases.find(k);
                            const std::string& out_k =
                                (ait != opts.return_aliases.end()) ? ait->second : k;
                            auto fit = doc->fields.find(k);
                            row.fields.emplace_back(
                                out_k, (fit != doc->fields.end()) ? gemini_search::ToStdString(fit->second) : "");
                          }
                        }
                      }
                      if (!opts.nocontent) {
                        ProjectDistance(row.fields, kctx->score_field, kr.score,
                                        opts.explainscore, opts.scorer_name);
                      }
                      kctx->rows.push_back(std::move(row));
                    }
                  }
                }
              }
            }
            s_knn_reg.Unblock(kctx, bc);
          });
      return VALKEYMODULE_OK;
    }

    gemini_search::ScopedQueryDeadline scoped_dl(qopts.deadline_ms);
    std::shared_lock<std::shared_mutex> idx_lk(entry.Mutex());
    std::string filter_error;
    auto knn_results = RunKnnQuery(entry, parsed, qopts, params, qvec, filter_error,
                                   opts.has_inkeys ? &opts.inkeys : nullptr);
    if (!filter_error.empty()) return ReplyQueryError(ctx, filter_error.c_str());

    // Use the same monotonic deadline as the worker path.
    if (qopts.deadline_ms > 0 && NowMs() >= qopts.deadline_ms) {
      if (IsOnTimeoutReturn()) {
        ValkeyModule_ReplyWithArray(ctx, 1);
        ValkeyModule_ReplyWithLongLong(ctx, 0);
        return VALKEYMODULE_OK;
      }
      return ValkeyModule_ReplyWithError(ctx, "ERR query timeout");
    }

    // Apply LIMIT to KNN results
    long long knn_total_before_limit = static_cast<long long>(knn_results.size());
    if (opts.has_limit && opts.limit_offset == 0 && opts.limit_count == 0) {
      if (IsResp3Client(ctx)) {
        ValkeyModule_ReplyWithMap(ctx, 3);
        ValkeyModule_ReplyWithSimpleString(ctx, "total_results");
        ValkeyModule_ReplyWithLongLong(ctx, knn_total_before_limit);
        ValkeyModule_ReplyWithSimpleString(ctx, "results");
        ValkeyModule_ReplyWithArray(ctx, 0);
        ValkeyModule_ReplyWithSimpleString(ctx, "warning");
        ValkeyModule_ReplyWithArray(ctx, 0);
      } else {
        ValkeyModule_ReplyWithArray(ctx, 1);
        ValkeyModule_ReplyWithLongLong(ctx, knn_total_before_limit);
      }
      return VALKEYMODULE_OK;
    }
    if (opts.has_limit) {
      SliceByLimit(knn_results, opts.limit_offset, opts.limit_count);
    }

    long returned = static_cast<long>(knn_results.size());
    const std::string score_field = parsed.knn_score_alias.empty()
                                  ? "__vec_score"
                                  : parsed.knn_score_alias;
    if (IsResp3Client(ctx)) {
      ValkeyModule_ReplyWithMap(ctx, 3);
      ValkeyModule_ReplyWithSimpleString(ctx, "total_results");
      ValkeyModule_ReplyWithLongLong(ctx, knn_total_before_limit);
      ValkeyModule_ReplyWithSimpleString(ctx, "results");
      ValkeyModule_ReplyWithArray(ctx, returned);
      for (auto& kr : knn_results) {
        const auto* doc = entry.doc_store.Get(kr.doc_id);
        long doc_pairs = 1 + (opts.withpayloads ? 1 : 0) + (opts.nocontent ? 0 : 1);
        ValkeyModule_ReplyWithMap(ctx, doc_pairs);
        ValkeyModule_ReplyWithSimpleString(ctx, "id");
        ValkeyModule_ReplyWithStringBuffer(ctx, kr.doc_id.data(), kr.doc_id.size());
        if (opts.withpayloads) {
          ValkeyModule_ReplyWithSimpleString(ctx, "payload");
          if (doc && doc->has_payload) {
            ValkeyModule_ReplyWithStringBuffer(ctx, doc->payload.data(), doc->payload.size());
          } else {
            ValkeyModule_ReplyWithNull(ctx);
          }
        }
        if (!opts.nocontent) {
          ValkeyModule_ReplyWithSimpleString(ctx, "extra_attributes");
          auto score_str = std::to_string(kr.score);
          ReplyWithDocFields(ctx, doc, opts, &score_str, {}, score_field);
        }
      }
      ValkeyModule_ReplyWithSimpleString(ctx, "warning");
      ValkeyModule_ReplyWithArray(ctx, 0);
      return VALKEYMODULE_OK;
    }
    long multiplier = 1 + (opts.withpayloads ? 1 : 0) + (opts.nocontent ? 0 : 1);
    ValkeyModule_ReplyWithArray(ctx, 1 + returned * multiplier);
    ValkeyModule_ReplyWithLongLong(ctx, knn_total_before_limit);
    for (auto& kr : knn_results) {
      ValkeyModule_ReplyWithStringBuffer(ctx, kr.doc_id.data(), kr.doc_id.size());
      const auto* doc = entry.doc_store.Get(kr.doc_id);
      if (opts.withpayloads) {
        if (doc && doc->has_payload) {
          ValkeyModule_ReplyWithStringBuffer(ctx, doc->payload.data(), doc->payload.size());
        } else {
          ValkeyModule_ReplyWithNull(ctx);
        }
      }
      if (!opts.nocontent) {
        auto score_str = std::to_string(kr.score);
        ReplyWithDocFields(ctx, doc, opts,
                           &score_str, query_terms, score_field);
      }
    }

    return VALKEYMODULE_OK;
  }

  // Phase 57: Non-blocking async offload for non-KNN FT.SEARCH (race-free BlockedClientRegistry)
  {
    size_t async_min = GetAsyncMinDocs();
    bool is_fast_sync = (async_min > 1 && !opts.has_sortby && !opts.has_inkeys && opts.numeric_filters.empty() &&
                         !opts.has_geofilter && opts.has_limit && !opts.has_highlight && !opts.has_summarize &&
                         ((!opts.withscores && parsed.root.type == QueryNode::Type::kTextMatch &&
                           !parsed.root.is_phrase && parsed.root.text_terms.size() == 1) ||
                          IsFastSyncAndQuery(parsed.root, /*require_tag_filter=*/opts.withscores)));
    size_t doc_count = 0;
    if (async_min > 0 && !is_fast_sync) {
      std::shared_lock<std::shared_mutex> idx_lk(entry.Mutex());
      doc_count = entry.doc_store.Size();
    }
    if (async_min > 0 && !is_fast_sync && doc_count >= async_min) {
      struct AsyncSearchRow {
        std::string doc_id;
        double score = 0;
        std::string sort_key;
        bool has_sort_key = false;
        bool has_payload = false;
        std::string payload;
        std::vector<std::pair<std::string, std::string>> fields;
      };
      struct AsyncSearchContext {
        std::mutex mu;
        ValkeyModuleBlockedClient* bc = nullptr;
        bool cancelled = false;
        std::string error;
        bool count_only = false;
        long long total_count = 0;
        SearchOptions opts;
        std::vector<AsyncSearchRow> rows;
      };
      static BlockedClientRegistry<AsyncSearchContext> s_search_reg;

      auto ReplyCb = [](ValkeyModuleCtx* c, ValkeyModuleString** /*av*/, int /*ac*/) -> int {
        auto* holder = static_cast<std::shared_ptr<AsyncSearchContext>*>(
            ValkeyModule_GetBlockedClientPrivateData(c));
        if (!holder || !(*holder)) {
          return ValkeyModule_ReplyWithError(c, "ERR async search internal error");
        }
        auto& r = *(*holder);
        if (!r.error.empty()) {
          if (IsOnTimeoutReturn() && r.error.find("timeout") != std::string::npos) {
            ValkeyModule_ReplyWithArray(c, 1);
            ValkeyModule_ReplyWithLongLong(c, 0);
            return VALKEYMODULE_OK;
          }
          return ValkeyModule_ReplyWithError(c, r.error.c_str());
        }
        if (r.count_only) {
          if (IsResp3Client(c)) {
            ValkeyModule_ReplyWithMap(c, 3);
            ValkeyModule_ReplyWithSimpleString(c, "total_results");
            ValkeyModule_ReplyWithLongLong(c, r.total_count);
            ValkeyModule_ReplyWithSimpleString(c, "results");
            ValkeyModule_ReplyWithArray(c, 0);
            ValkeyModule_ReplyWithSimpleString(c, "warning");
            ValkeyModule_ReplyWithArray(c, 0);
          } else {
            ValkeyModule_ReplyWithArray(c, 1);
            ValkeyModule_ReplyWithLongLong(c, r.total_count);
          }
          return VALKEYMODULE_OK;
        }
        long returned = static_cast<long>(r.rows.size());
        if (IsResp3Client(c)) {
          bool emit_sk = !r.opts.withscores && r.opts.withsortkeys && r.opts.has_sortby;
          ValkeyModule_ReplyWithMap(c, 3);
          ValkeyModule_ReplyWithSimpleString(c, "total_results");
          ValkeyModule_ReplyWithLongLong(c, r.total_count);
          ValkeyModule_ReplyWithSimpleString(c, "results");
          ValkeyModule_ReplyWithArray(c, returned);
          for (const auto& row : r.rows) {
            long doc_pairs = 1 + (r.opts.withscores ? 1 : 0) + (emit_sk ? 1 : 0) +
                             (r.opts.withpayloads ? 1 : 0) + (r.opts.nocontent ? 0 : 1);
            ValkeyModule_ReplyWithMap(c, doc_pairs);
            ValkeyModule_ReplyWithSimpleString(c, "id");
            ValkeyModule_ReplyWithStringBuffer(c, row.doc_id.data(), row.doc_id.size());
            if (r.opts.withscores) {
              ValkeyModule_ReplyWithSimpleString(c, "score");
              ValkeyModule_ReplyWithDouble(c, row.score);
            }
            if (emit_sk) {
              ValkeyModule_ReplyWithSimpleString(c, "sortkey");
              ValkeyModule_ReplyWithStringBuffer(c, row.sort_key.data(), row.sort_key.size());
            }
            if (r.opts.withpayloads) {
              ValkeyModule_ReplyWithSimpleString(c, "payload");
              if (row.has_payload) {
                ValkeyModule_ReplyWithStringBuffer(c, row.payload.data(), row.payload.size());
              } else {
                ValkeyModule_ReplyWithNull(c);
              }
            }
            if (!r.opts.nocontent) {
              ValkeyModule_ReplyWithSimpleString(c, "extra_attributes");
              ValkeyModule_ReplyWithMap(c, static_cast<long>(row.fields.size()));
              for (const auto& [k, v] : row.fields) {
                ValkeyModule_ReplyWithStringBuffer(c, k.data(), k.size());
                ValkeyModule_ReplyWithStringBuffer(c, v.data(), v.size());
              }
            }
          }
          ValkeyModule_ReplyWithSimpleString(c, "warning");
          ValkeyModule_ReplyWithArray(c, 0);
          return VALKEYMODULE_OK;
        }
        long mult = 1 + (r.opts.withscores ? 1 : 0) + (r.opts.withpayloads ? 1 : 0) +
                    ((!r.opts.withscores && r.opts.withsortkeys && r.opts.has_sortby) ? 1 : 0) +
                    (r.opts.nocontent ? 0 : 1);
        ValkeyModule_ReplyWithArray(c, 1 + returned * mult);
        ValkeyModule_ReplyWithLongLong(c, r.total_count);
        for (const auto& row : r.rows) {
          ValkeyModule_ReplyWithStringBuffer(c, row.doc_id.data(), row.doc_id.size());
          if (r.opts.withscores) {
            auto score_str = std::to_string(row.score);
            if (r.opts.explainscore) {
              ValkeyModule_ReplyWithArray(c, 2);
              ValkeyModule_ReplyWithCString(c, score_str.c_str());
              std::string expl = r.opts.scorer_name + "(score=" + score_str + ")";
              ValkeyModule_ReplyWithArray(c, 1);
              ValkeyModule_ReplyWithCString(c, expl.c_str());
            } else {
              ValkeyModule_ReplyWithCString(c, score_str.c_str());
            }
          }
          if (!r.opts.withscores && r.opts.withsortkeys && r.opts.has_sortby) {
            ValkeyModule_ReplyWithStringBuffer(c, row.sort_key.data(), row.sort_key.size());
          }
          if (r.opts.withpayloads) {
            if (row.has_payload) {
              ValkeyModule_ReplyWithStringBuffer(c, row.payload.data(), row.payload.size());
            } else {
              ValkeyModule_ReplyWithNull(c);
            }
          }
          if (!r.opts.nocontent) {
            ValkeyModule_ReplyWithArray(c, static_cast<long>(row.fields.size()) * 2);
            for (const auto& [k, v] : row.fields) {
              ValkeyModule_ReplyWithStringBuffer(c, k.data(), k.size());
              ValkeyModule_ReplyWithStringBuffer(c, v.data(), v.size());
            }
          }
        }
        return VALKEYMODULE_OK;
      };
      auto TimeoutCb = [](ValkeyModuleCtx* c, ValkeyModuleString** /*av*/, int /*ac*/) -> int {
        if (IsOnTimeoutReturn()) {
          ValkeyModule_ReplyWithArray(c, 1);
          ValkeyModule_ReplyWithLongLong(c, 0);
          return VALKEYMODULE_OK;
        }
        return ValkeyModule_ReplyWithError(c, "ERR query timed out");
      };
      auto FreeCb = [](ValkeyModuleCtx* /*c*/, void* priv) {
        delete static_cast<std::shared_ptr<AsyncSearchContext>*>(priv);
      };
      auto DiscCb = [](ValkeyModuleCtx* /*c*/, ValkeyModuleBlockedClient* bc) {
        s_search_reg.OnDisconnect(bc);
      };

      ValkeyModuleBlockedClient* bc =
          ValkeyModule_BlockClient(ctx, ReplyCb, TimeoutCb, FreeCb, 0);
      if (!bc) return ValkeyModule_ReplyWithError(ctx, "ERR failed to block client for async search");
      auto sctx = std::make_shared<AsyncSearchContext>();
      sctx->bc = bc;
      sctx->opts = opts;
      s_search_reg.Register(bc, sctx);
      ValkeyModule_SetDisconnectCallback(bc, DiscCb);

      GetSearchExecutor().Submit(
          [sctx, bc, idx_str, entry_ptr, parsed = std::move(parsed), opts = std::move(opts),
           params = std::move(params), qopts = std::move(qopts),
           query_terms = std::move(query_terms),
           custom_dict_copy = std::move(custom_dict_copy), has_custom_dict]() mutable {
            if (has_custom_dict) qopts.custom_dict = &custom_dict_copy;
            else qopts.custom_dict = nullptr;
            {
              std::lock_guard<std::mutex> lk(sctx->mu);
              if (sctx->cancelled) return;
            }
            {
              if (!IsCurrentIndex(idx_str, entry_ptr)) {
                sctx->error = "ERR index changed during query";
              } else {
                const auto& e = *entry_ptr;
                gemini_search::ScopedQueryDeadline scoped_dl(qopts.deadline_ms);
                std::shared_lock<std::shared_mutex> idx_lk(e.Mutex());
                std::vector<ScoredResult> scored_results;
                std::vector<std::string> result_ids;
                size_t wand_total = 0;
                bool used_wand = false;
                size_t sort_fast_total = 0;
                bool used_sort_fast = false;
                size_t slice_fast_total = 0;
                bool used_slice_fast = false;
                RangeDistances distances;
                if (!opts.nocontent) qopts.range_distances = &distances;
                if (opts.withscores) {
                  used_wand = TryEvaluateWandTopK(parsed.root, e, opts, qopts, scored_results,
                                                  &wand_total);
                  if (!used_wand) {
                    scored_results = EvaluateQueryScored(
                        parsed.root, e.spec, e.doc_store, e.tag_indices,
                        e.numeric_indices, e.text_indices, e.geo_indices,
                        sctx->error, qopts, &e.geoshape_indices, &params,
                        &e.vector_indices, &e.synonyms);
                  }
                } else {
                  used_slice_fast = TrySingleTermLimitFastPath(
                      parsed.root, e, opts, qopts, result_ids, slice_fast_total);
                  if (!used_slice_fast && !opts.has_sortby && !opts.has_inkeys && opts.numeric_filters.empty() &&
                      !opts.has_geofilter && opts.has_limit && opts.limit_offset >= 0 && opts.limit_count >= 0) {
                    used_slice_fast = TryEvaluateFastAndLimit(
                        parsed.root, e.spec, e.doc_store, e.tag_indices, e.numeric_indices, e.text_indices, qopts,
                        &e.synonyms, static_cast<size_t>(opts.limit_offset), static_cast<size_t>(opts.limit_count),
                        result_ids, slice_fast_total, sctx->error);
                  }
                  if (!used_slice_fast) {
                    used_sort_fast = TryMatchAllSortByFastPath(
                        parsed.root, e, opts, result_ids, sort_fast_total);
                  }
                  if (!used_slice_fast && !used_sort_fast) {
                    result_ids = EvaluateQuery(
                        parsed.root, e.spec, e.doc_store, e.tag_indices,
                        e.numeric_indices, e.text_indices, e.geo_indices,
                        sctx->error, qopts, &e.geoshape_indices, &params,
                        &e.vector_indices, &e.synonyms);
                  }
                }
                if (sctx->error.empty() && qopts.deadline_ms > 0 && NowMs() >= qopts.deadline_ms) {
                  sctx->error = "ERR query timeout";
                }
                if (sctx->error.empty() && opts.has_inkeys) {
                  std::unordered_set<std::string> allowed(opts.inkeys.begin(),
                                                          opts.inkeys.end());
                  if (opts.withscores) {
                    scored_results.erase(
                        std::remove_if(scored_results.begin(), scored_results.end(),
                                       [&](const ScoredResult& r) {
                                         return allowed.find(r.doc_id) == allowed.end();
                                       }),
                        scored_results.end());
                  } else {
                    result_ids.erase(
                        std::remove_if(result_ids.begin(), result_ids.end(),
                                       [&](const std::string& id) {
                                         return allowed.find(id) == allowed.end();
                                       }),
                        result_ids.end());
                  }
                }
                if (sctx->error.empty()) {
                  for (const auto& nf : opts.numeric_filters) {
                    const auto* nf_spec = e.spec.FindField(nf.field);
                    if (!nf_spec || nf_spec->type != FieldType::kNumeric) {
                      sctx->error = "ERR FILTER field is not a NUMERIC field";
                      break;
                    }
                    const auto* nidx = e.numeric_indices.Get(nf.field);
                    if (!nidx) {
                      scored_results.clear();
                      result_ids.clear();
                      break;
                    }
                    auto hits = nidx->RangeQuery(nf.min, nf.min_exclusive, nf.max,
                                                 nf.max_exclusive);
                    std::unordered_set<std::string> hit_set(hits.begin(), hits.end());
                    if (opts.withscores) {
                      scored_results.erase(
                          std::remove_if(scored_results.begin(), scored_results.end(),
                                         [&](const ScoredResult& r) {
                                           return hit_set.find(r.doc_id) == hit_set.end();
                                         }),
                          scored_results.end());
                    } else {
                      result_ids.erase(
                          std::remove_if(result_ids.begin(), result_ids.end(),
                                         [&](const std::string& id) {
                                           return hit_set.find(id) == hit_set.end();
                                         }),
                          result_ids.end());
                    }
                  }
                }
                if (sctx->error.empty() && opts.has_geofilter) {
                  const auto* gf_fspec = e.spec.FindField(opts.geofilter_field);
                  if (!gf_fspec || gf_fspec->type != FieldType::kGeo) {
                    sctx->error = "ERR GEOFILTER field is not a GEO field";
                  } else if (const auto* gidx = e.geo_indices.Get(opts.geofilter_field)) {
                    double radius_m =
                        opts.geofilter_radius * GeoUnitToMeters(opts.geofilter_unit);
                    auto geo_hits = gidx->RadiusQuery(opts.geofilter_lon,
                                                      opts.geofilter_lat, radius_m);
                    std::unordered_set<std::string> geo_set;
                    for (const auto& gr : geo_hits) geo_set.insert(gr.doc_id);
                    if (opts.withscores) {
                      scored_results.erase(
                          std::remove_if(scored_results.begin(), scored_results.end(),
                                         [&](const ScoredResult& r) {
                                           return geo_set.find(r.doc_id) == geo_set.end();
                                         }),
                          scored_results.end());
                    } else {
                      result_ids.erase(
                          std::remove_if(result_ids.begin(), result_ids.end(),
                                         [&](const std::string& id) {
                                           return geo_set.find(id) == geo_set.end();
                                         }),
                          result_ids.end());
                    }
                  } else {
                    scored_results.clear();
                    result_ids.clear();
                  }
                }

                auto FillRowFields = [&](const Document* doc, AsyncSearchRow& row) {
                  if (!doc) return;
                  row.has_payload = doc->has_payload;
                  if (opts.withpayloads && doc->has_payload) row.payload = doc->payload;
                  if (opts.nocontent) return;
                  std::vector<std::string> keys;
                  if (opts.has_return) {
                    keys = opts.return_fields;
                  } else {
                    keys.reserve(doc->fields.size());
                    for (const auto& [k, v] : doc->fields) keys.push_back(gemini_search::ToStdString(k));
                    std::sort(keys.begin(), keys.end());
                  }
                  for (const auto& k : keys) {
                    auto ait = opts.return_aliases.find(k);
                    const std::string& out_k =
                        (ait != opts.return_aliases.end()) ? ait->second : k;
                    auto fit = doc->fields.find(k);
                    std::string val = (fit != doc->fields.end()) ? gemini_search::ToStdString(fit->second) : "";
                    if (opts.has_summarize && !query_terms.empty()) {
                      bool do_sum = opts.summarize_fields.empty() ||
                                    std::find(opts.summarize_fields.begin(),
                                              opts.summarize_fields.end(),
                                              k) != opts.summarize_fields.end();
                      if (do_sum) {
                        val = ApplySummarize(val, query_terms, opts.summarize_frags,
                                             opts.summarize_len, opts.summarize_separator);
                      }
                    }
                    if (opts.has_highlight && !query_terms.empty()) {
                      bool do_hl = opts.highlight_fields.empty() ||
                                   std::find(opts.highlight_fields.begin(),
                                             opts.highlight_fields.end(),
                                             k) != opts.highlight_fields.end();
                      if (do_hl) {
                        val = ApplyHighlight(val, query_terms, opts.highlight_open,
                                             opts.highlight_close);
                      }
                    }
                    row.fields.emplace_back(out_k, std::move(val));
                  }
                  if (auto it = distances.values.find(row.doc_id); it != distances.values.end()) {
                    ProjectDistance(row.fields, DistanceOutputName(opts, distances.alias), it->second,
                                    opts.explainscore, opts.scorer_name);
                  }
                };

                if (sctx->error.empty() && opts.withscores) {
                  sctx->total_count = used_wand
                                          ? static_cast<long long>(wand_total)
                                          : static_cast<long long>(scored_results.size());
                  if (opts.has_limit && opts.limit_offset == 0 && opts.limit_count == 0) {
                    sctx->count_only = true;
                  } else {
                    if (opts.has_sortby) {
                      const auto* sort_fspec = e.spec.FindField(opts.sortby_field);
                      if (!sort_fspec) {
                        sctx->error = "ERR SORTBY field not in schema";
                      } else {
                        bool numeric_sort = (sort_fspec->type == FieldType::kNumeric);
                        bool desc = opts.sortby_desc;
                        std::sort(scored_results.begin(), scored_results.end(),
                                  [&](const ScoredResult& a, const ScoredResult& b) {
                                    const auto* da = e.doc_store.Get(a.doc_id);
                                    const auto* db = e.doc_store.Get(b.doc_id);
                                    std::string va, vb;
                                    if (da) {
                                      auto fa = da->fields.find(opts.sortby_field);
                                      if (fa != da->fields.end()) va = fa->second;
                                    }
                                    if (db) {
                                      auto fb = db->fields.find(opts.sortby_field);
                                      if (fb != db->fields.end()) vb = fb->second;
                                    }
                                    if (numeric_sort) {
                                      double na = ParseSortableDouble(va);
                                      double nb = ParseSortableDouble(vb);
                                      if (na != nb) return desc ? na > nb : na < nb;
                                      return a.doc_id < b.doc_id;
                                    }
                                    if (va != vb) return desc ? va > vb : va < vb;
                                    return a.doc_id < b.doc_id;
                                  });
                      }
                    } else {
                      auto score_cmp = [](const ScoredResult& a, const ScoredResult& b) {
                        if (a.score != b.score) return a.score > b.score;
                        return a.doc_id < b.doc_id;
                      };
                      size_t need = scored_results.size();
                      if (opts.has_limit && opts.limit_offset >= 0 && opts.limit_count >= 0) {
                        uint64_t off_u = static_cast<uint64_t>(opts.limit_offset);
                        uint64_t cnt_u = static_cast<uint64_t>(opts.limit_count);
                        if (cnt_u <= std::numeric_limits<uint64_t>::max() - off_u &&
                            off_u + cnt_u < static_cast<uint64_t>(need)) {
                          need = static_cast<size_t>(off_u + cnt_u);
                        }
                      }
                      if (need < scored_results.size()) {
                        std::partial_sort(scored_results.begin(), scored_results.begin() + static_cast<ptrdiff_t>(need),
                                          scored_results.end(), score_cmp);
                      } else {
                        std::sort(scored_results.begin(), scored_results.end(), score_cmp);
                      }
                    }
                    if (sctx->error.empty()) {
                      if (opts.has_limit) {
                        SliceByLimit(scored_results, opts.limit_offset, opts.limit_count);
                      }
                      size_t max_sr = GetMaxSearchResults();
                      if (scored_results.size() > max_sr) scored_results.resize(max_sr);
                      sctx->rows.reserve(scored_results.size());
                      for (const auto& sr : scored_results) {
                        AsyncSearchRow row;
                        row.doc_id = sr.doc_id;
                        row.score = sr.score;
                        FillRowFields(e.doc_store.Get(sr.doc_id), row);
                        sctx->rows.push_back(std::move(row));
                      }
                    }
                  }
                } else if (sctx->error.empty()) {
                  sctx->total_count = used_slice_fast
                                          ? static_cast<long long>(slice_fast_total)
                                          : (used_sort_fast
                                                 ? static_cast<long long>(sort_fast_total)
                                                 : static_cast<long long>(result_ids.size()));
                  if (opts.has_limit && opts.limit_offset == 0 && opts.limit_count == 0) {
                    sctx->count_only = true;
                  } else {
                    if (opts.has_sortby && !used_sort_fast) {
                      SortResultIdsByField(result_ids, e, opts, sctx->error);
                    }
                    if (sctx->error.empty()) {
                      if (opts.has_limit && !used_slice_fast) {
                        SliceByLimit(result_ids, opts.limit_offset, opts.limit_count);
                      }
                      size_t max_sr = GetMaxSearchResults();
                      if (result_ids.size() > max_sr) result_ids.resize(max_sr);
                      sctx->rows.reserve(result_ids.size());
                      for (const auto& doc_id : result_ids) {
                        AsyncSearchRow row;
                        row.doc_id = doc_id;
                        const auto* doc = e.doc_store.Get(doc_id);
                        if (opts.withsortkeys && opts.has_sortby && doc) {
                          auto sfit = doc->fields.find(opts.sortby_field);
                          if (sfit != doc->fields.end()) row.sort_key = sfit->second;
                        }
                        FillRowFields(doc, row);
                        sctx->rows.push_back(std::move(row));
                      }
                    }
                  }
                }
              }
            }
            s_search_reg.Unblock(sctx, bc);
          });
      return VALKEYMODULE_OK;
    }
  }

  // Non-KNN: evaluate query tree
  gemini_search::ScopedQueryDeadline scoped_dl(qopts.deadline_ms);
  std::shared_lock<std::shared_mutex> idx_lk(entry.Mutex());
  std::string eval_error;

  RangeDistances distances;
  if (!opts.nocontent) qopts.range_distances = &distances;
  // Use scored evaluation when WITHSCORES is requested
  std::vector<ScoredResult> scored_results;
  std::vector<std::string> result_ids;
  size_t wand_total = 0;
  bool used_wand = false;
  size_t sort_fast_total = 0;
  bool used_sort_fast = false;
  size_t slice_fast_total = 0;
  bool used_slice_fast = false;

  if (opts.withscores) {
    used_wand = TryEvaluateWandTopK(parsed.root, entry, opts, qopts, scored_results, &wand_total);
    if (!used_wand) {
      scored_results = EvaluateQueryScored(
          parsed.root, entry.spec, entry.doc_store,
          entry.tag_indices, entry.numeric_indices,
          entry.text_indices, entry.geo_indices, eval_error, qopts,
          &entry.geoshape_indices, &params, &entry.vector_indices, &entry.synonyms);
    }
    if (!eval_error.empty()) {
      if (IsOnTimeoutReturn() && eval_error.find("timeout") != std::string::npos) {
        ValkeyModule_ReplyWithArray(ctx, 1);
        ValkeyModule_ReplyWithLongLong(ctx, 0);
        return VALKEYMODULE_OK;
      }
      return ValkeyModule_ReplyWithError(ctx, eval_error.c_str());
    }
  } else {
    used_slice_fast = TrySingleTermLimitFastPath(
        parsed.root, entry, opts, qopts, result_ids, slice_fast_total);
    if (!used_slice_fast && !opts.has_sortby && !opts.has_inkeys && opts.numeric_filters.empty() &&
        !opts.has_geofilter && opts.has_limit && opts.limit_offset >= 0 && opts.limit_count >= 0) {
      used_slice_fast =
          TryEvaluateFastAndLimit(parsed.root, entry.spec, entry.doc_store, entry.tag_indices, entry.numeric_indices,
                                  entry.text_indices, qopts, &entry.synonyms, static_cast<size_t>(opts.limit_offset),
                                  static_cast<size_t>(opts.limit_count), result_ids, slice_fast_total, eval_error);
    }
    if (!used_slice_fast) {
      used_sort_fast = TryMatchAllSortByFastPath(
          parsed.root, entry, opts, result_ids, sort_fast_total);
    }
    if (!used_slice_fast && !used_sort_fast) {
      result_ids = EvaluateQuery(
          parsed.root, entry.spec, entry.doc_store,
          entry.tag_indices, entry.numeric_indices,
          entry.text_indices, entry.geo_indices, eval_error, qopts,
          &entry.geoshape_indices, &params, &entry.vector_indices, &entry.synonyms);
    }
    if (!eval_error.empty()) {
      if (IsOnTimeoutReturn() && eval_error.find("timeout") != std::string::npos) {
        ValkeyModule_ReplyWithArray(ctx, 1);
        ValkeyModule_ReplyWithLongLong(ctx, 0);
        return VALKEYMODULE_OK;
      }
      return ValkeyModule_ReplyWithError(ctx, eval_error.c_str());
    }
  }

  if (qopts.deadline_ms > 0 && NowMs() >= qopts.deadline_ms) {
    if (IsOnTimeoutReturn()) {
      ValkeyModule_ReplyWithArray(ctx, 1);
      ValkeyModule_ReplyWithLongLong(ctx, 0);
      return VALKEYMODULE_OK;
    }
    return ValkeyModule_ReplyWithError(ctx, "ERR query timeout");
  }

  // INKEYS filter
  if (opts.has_inkeys) {
    std::unordered_set<std::string> allowed(opts.inkeys.begin(), opts.inkeys.end());
    if (opts.withscores) {
      scored_results.erase(
          std::remove_if(scored_results.begin(), scored_results.end(),
                         [&](const ScoredResult& r) {
                           return allowed.find(r.doc_id) == allowed.end();
                         }),
          scored_results.end());
    } else {
      result_ids.erase(
          std::remove_if(result_ids.begin(), result_ids.end(),
                         [&](const std::string& id) {
                           return allowed.find(id) == allowed.end();
                         }),
          result_ids.end());
    }
  }

  // FILTER numeric options
  for (const auto& nf : opts.numeric_filters) {
    const auto* nf_spec = entry.spec.FindField(nf.field);
    if (!nf_spec || nf_spec->type != FieldType::kNumeric) {
      return ValkeyModule_ReplyWithError(ctx, "ERR FILTER field is not a NUMERIC field");
    }
    const auto* nidx = entry.numeric_indices.Get(nf.field);
    if (!nidx) {
      scored_results.clear();
      result_ids.clear();
      break;
    }
    auto hits = nidx->RangeQuery(nf.min, nf.min_exclusive, nf.max, nf.max_exclusive);
    std::unordered_set<std::string> hit_set(hits.begin(), hits.end());
    if (opts.withscores) {
      scored_results.erase(
          std::remove_if(scored_results.begin(), scored_results.end(),
                         [&](const ScoredResult& r) { return hit_set.find(r.doc_id) == hit_set.end(); }),
          scored_results.end());
    } else {
      result_ids.erase(
          std::remove_if(result_ids.begin(), result_ids.end(),
                         [&](const std::string& id) { return hit_set.find(id) == hit_set.end(); }),
          result_ids.end());
    }
  }

  // GEOFILTER (legacy option)
  if (opts.has_geofilter) {
    const auto* gf_fspec = entry.spec.FindField(opts.geofilter_field);
    if (!gf_fspec || gf_fspec->type != FieldType::kGeo) {
      return ValkeyModule_ReplyWithError(ctx, "ERR GEOFILTER field is not a GEO field");
    }
    const auto* gidx = entry.geo_indices.Get(opts.geofilter_field);
    if (gidx) {
      double radius_m = opts.geofilter_radius * GeoUnitToMeters(opts.geofilter_unit);
      auto geo_hits = gidx->RadiusQuery(opts.geofilter_lon, opts.geofilter_lat, radius_m);
      std::unordered_set<std::string> geo_set;
      for (auto& gr : geo_hits) geo_set.insert(gr.doc_id);
      if (opts.withscores) {
        scored_results.erase(
            std::remove_if(scored_results.begin(), scored_results.end(),
                           [&](const ScoredResult& r) {
                             return geo_set.find(r.doc_id) == geo_set.end();
                           }),
            scored_results.end());
      } else {
        result_ids.erase(
            std::remove_if(result_ids.begin(), result_ids.end(),
                           [&](const std::string& id) {
                             return geo_set.find(id) == geo_set.end();
                           }),
            result_ids.end());
      }
    } else {
      scored_results.clear();
      result_ids.clear();
    }
  }

  auto ReplyFields = [&](const Document* doc, const std::string& id) {
    auto it = distances.values.find(id);
    if (it == distances.values.end()) {
      ReplyWithDocFields(ctx, doc, opts, nullptr, query_terms);
    } else {
      auto distance = std::to_string(it->second);
      ReplyWithDocFields(ctx, doc, opts, &distance, query_terms, distances.alias);
    }
  };
  if (opts.withscores) {
    // Fast-path LIMIT 0 0: total count only without sorting or field loading
    if (opts.has_limit && opts.limit_offset == 0 && opts.limit_count == 0) {
      ValkeyModule_ReplyWithArray(ctx, 1);
      ValkeyModule_ReplyWithLongLong(ctx, static_cast<long long>(scored_results.size()));
      return VALKEYMODULE_OK;
    }
    // SORTBY overrides score-based ordering; otherwise sort by score desc
    if (opts.has_sortby) {
      const auto* sort_fspec = entry.spec.FindField(opts.sortby_field);
      if (!sort_fspec) {
        return ValkeyModule_ReplyWithError(ctx, "ERR SORTBY field not in schema");
      }
      bool numeric_sort = (sort_fspec->type == FieldType::kNumeric);
      bool desc = opts.sortby_desc;
      std::sort(scored_results.begin(), scored_results.end(),
                [&](const ScoredResult& a, const ScoredResult& b) {
                  const auto* da = entry.doc_store.Get(a.doc_id);
                  const auto* db = entry.doc_store.Get(b.doc_id);
                  std::string va, vb;
                  if (da) {
                    auto fa = da->fields.find(opts.sortby_field);
                    if (fa != da->fields.end()) va = fa->second;
                  }
                  if (db) {
                    auto fb = db->fields.find(opts.sortby_field);
                    if (fb != db->fields.end()) vb = fb->second;
                  }
                  if (numeric_sort) {
                    double na = ParseSortableDouble(va);
                    double nb = ParseSortableDouble(vb);
                    if (na != nb) return desc ? na > nb : na < nb;
                    return a.doc_id < b.doc_id;
                  }
                  if (va != vb) return desc ? va > vb : va < vb;
                  return a.doc_id < b.doc_id;
                });
    } else {
      auto score_cmp = [](const ScoredResult& a, const ScoredResult& b) {
        if (a.score != b.score) return a.score > b.score;
        return a.doc_id < b.doc_id;
      };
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
                          scored_results.end(), score_cmp);
      } else {
        std::sort(scored_results.begin(), scored_results.end(), score_cmp);
      }
    }

    long long total_hits = used_wand
                               ? static_cast<long long>(wand_total)
                               : static_cast<long long>(scored_results.size());
    // LIMIT
    if (opts.has_limit) {
      SliceByLimit(scored_results, opts.limit_offset, opts.limit_count);
    }

    // Enforce MAXSEARCHRESULTS cap
    size_t max_sr = GetMaxSearchResults();
    if (scored_results.size() > max_sr) scored_results.resize(max_sr);

    long returned = static_cast<long>(scored_results.size());
    if (IsResp3Client(ctx)) {
      ValkeyModule_ReplyWithMap(ctx, 3);
      ValkeyModule_ReplyWithSimpleString(ctx, "total_results");
      ValkeyModule_ReplyWithLongLong(ctx, total_hits);
      ValkeyModule_ReplyWithSimpleString(ctx, "results");
      ValkeyModule_ReplyWithArray(ctx, returned);
      for (auto& sr : scored_results) {
        const auto* doc = entry.doc_store.Get(sr.doc_id);
        long doc_pairs = 2 + (opts.withpayloads ? 1 : 0) + (opts.nocontent ? 0 : 1);
        ValkeyModule_ReplyWithMap(ctx, doc_pairs);
        ValkeyModule_ReplyWithSimpleString(ctx, "id");
        ValkeyModule_ReplyWithStringBuffer(ctx, sr.doc_id.data(), sr.doc_id.size());
        ValkeyModule_ReplyWithSimpleString(ctx, "score");
        ValkeyModule_ReplyWithDouble(ctx, sr.score);
        if (opts.withpayloads) {
          ValkeyModule_ReplyWithSimpleString(ctx, "payload");
          if (doc && doc->has_payload) {
            ValkeyModule_ReplyWithStringBuffer(ctx, doc->payload.data(), doc->payload.size());
          } else {
            ValkeyModule_ReplyWithNull(ctx);
          }
        }
        if (!opts.nocontent) {
          ValkeyModule_ReplyWithSimpleString(ctx, "extra_attributes");
          ReplyFields(doc, sr.doc_id);
        }
      }
      ValkeyModule_ReplyWithSimpleString(ctx, "warning");
      ValkeyModule_ReplyWithArray(ctx, 0);
      return VALKEYMODULE_OK;
    }
    long multiplier = 2 + (opts.withpayloads ? 1 : 0) + (opts.nocontent ? 0 : 1);
    ValkeyModule_ReplyWithArray(ctx, 1 + returned * multiplier);
    ValkeyModule_ReplyWithLongLong(ctx, total_hits);

    for (auto& sr : scored_results) {
      ValkeyModule_ReplyWithStringBuffer(ctx, sr.doc_id.data(), sr.doc_id.size());
      auto score_str = std::to_string(sr.score);
      if (opts.explainscore) {
        ValkeyModule_ReplyWithArray(ctx, 2);
        ValkeyModule_ReplyWithCString(ctx, score_str.c_str());
        std::string expl = opts.scorer_name + "(score=" + score_str + ")";
        ValkeyModule_ReplyWithArray(ctx, 1);
        ValkeyModule_ReplyWithCString(ctx, expl.c_str());
      } else {
        ValkeyModule_ReplyWithCString(ctx, score_str.c_str());
      }
      const auto* doc = entry.doc_store.Get(sr.doc_id);
      if (opts.withpayloads) {
        if (doc && doc->has_payload) {
          ValkeyModule_ReplyWithStringBuffer(ctx, doc->payload.data(), doc->payload.size());
        } else {
          ValkeyModule_ReplyWithNull(ctx);
        }
      }
      if (!opts.nocontent) {
        ReplyFields(doc, sr.doc_id);
      }
    }
  } else {
    // Fast-path LIMIT 0 0: total count only without sorting or field loading
    if (opts.has_limit && opts.limit_offset == 0 && opts.limit_count == 0) {
      long long cnt0 = used_slice_fast ? slice_fast_total : (used_sort_fast ? sort_fast_total : result_ids.size());
      if (IsResp3Client(ctx)) {
        ValkeyModule_ReplyWithMap(ctx, 3);
        ValkeyModule_ReplyWithSimpleString(ctx, "total_results");
        ValkeyModule_ReplyWithLongLong(ctx, cnt0);
        ValkeyModule_ReplyWithSimpleString(ctx, "results");
        ValkeyModule_ReplyWithArray(ctx, 0);
        ValkeyModule_ReplyWithSimpleString(ctx, "warning");
        ValkeyModule_ReplyWithArray(ctx, 0);
      } else {
        ValkeyModule_ReplyWithArray(ctx, 1);
        ValkeyModule_ReplyWithLongLong(ctx, cnt0);
      }
      return VALKEYMODULE_OK;
    }
    long long total_hits = used_slice_fast
                               ? static_cast<long long>(slice_fast_total)
                               : (used_sort_fast
                                      ? static_cast<long long>(sort_fast_total)
                                      : static_cast<long long>(result_ids.size()));
    // SORTBY
    if (opts.has_sortby && !used_sort_fast) {
      std::string sort_err;
      if (!SortResultIdsByField(result_ids, entry, opts, sort_err)) {
        return ValkeyModule_ReplyWithError(ctx, sort_err.c_str());
      }
    }

    // LIMIT
    if (opts.has_limit && !used_slice_fast) {
      SliceByLimit(result_ids, opts.limit_offset, opts.limit_count);
    }

    // Enforce MAXSEARCHRESULTS cap
    size_t max_sr = GetMaxSearchResults();
    if (result_ids.size() > max_sr) result_ids.resize(max_sr);

    long returned = static_cast<long>(result_ids.size());
    bool emit_sortkey = opts.withsortkeys && opts.has_sortby;
    if (IsResp3Client(ctx)) {
      ValkeyModule_ReplyWithMap(ctx, 3);
      ValkeyModule_ReplyWithSimpleString(ctx, "total_results");
      ValkeyModule_ReplyWithLongLong(ctx, total_hits);
      ValkeyModule_ReplyWithSimpleString(ctx, "results");
      ValkeyModule_ReplyWithArray(ctx, returned);
      for (auto& rid : result_ids) {
        const auto* doc = entry.doc_store.Get(rid);
        long doc_pairs = 1 + (emit_sortkey ? 1 : 0) + (opts.withpayloads ? 1 : 0) +
                         (opts.nocontent ? 0 : 1);
        ValkeyModule_ReplyWithMap(ctx, doc_pairs);
        ValkeyModule_ReplyWithSimpleString(ctx, "id");
        ValkeyModule_ReplyWithStringBuffer(ctx, rid.data(), rid.size());
        if (emit_sortkey) {
          ValkeyModule_ReplyWithSimpleString(ctx, "sortkey");
          std::string sk;
          if (doc) {
            auto sit = doc->fields.find(opts.sortby_field);
            if (sit != doc->fields.end()) sk = gemini_search::ToStdString(sit->second);
          }
          ValkeyModule_ReplyWithStringBuffer(ctx, sk.data(), sk.size());
        }
        if (opts.withpayloads) {
          ValkeyModule_ReplyWithSimpleString(ctx, "payload");
          if (doc && doc->has_payload) {
            ValkeyModule_ReplyWithStringBuffer(ctx, doc->payload.data(), doc->payload.size());
          } else {
            ValkeyModule_ReplyWithNull(ctx);
          }
        }
        if (!opts.nocontent) {
          ValkeyModule_ReplyWithSimpleString(ctx, "extra_attributes");
          ReplyFields(doc, rid);
        }
      }
      ValkeyModule_ReplyWithSimpleString(ctx, "warning");
      ValkeyModule_ReplyWithArray(ctx, 0);
      return VALKEYMODULE_OK;
    }
    long multiplier = 1 + (emit_sortkey ? 1 : 0) + (opts.withpayloads ? 1 : 0) +
                      (opts.nocontent ? 0 : 1);
    ValkeyModule_ReplyWithArray(ctx, 1 + returned * multiplier);
    ValkeyModule_ReplyWithLongLong(ctx, total_hits);

    for (auto& rid : result_ids) {
      ValkeyModule_ReplyWithStringBuffer(ctx, rid.data(), rid.size());
      const auto* doc = entry.doc_store.Get(rid);
      if (emit_sortkey) {
        std::string sk;
        if (doc) {
          auto sit = doc->fields.find(opts.sortby_field);
          if (sit != doc->fields.end()) sk = sit->second;
        }
        ValkeyModule_ReplyWithStringBuffer(ctx, sk.data(), sk.size());
      }
      if (opts.withpayloads) {
        if (doc && doc->has_payload) {
          ValkeyModule_ReplyWithStringBuffer(ctx, doc->payload.data(), doc->payload.size());
        } else {
          ValkeyModule_ReplyWithNull(ctx);
        }
      }
      if (!opts.nocontent) {
        ReplyFields(doc, rid);
      }
    }
  }

  return VALKEYMODULE_OK;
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

    if (!req.assigned_slots.empty() && !knn_res.empty()) {
      if (knn_res.size() <= 256 || req.assigned_slots.size() <= 8) {
        knn_res.erase(std::remove_if(knn_res.begin(), knn_res.end(),
                                     [&](const KnnResult& r) {
                                       return !SlotInRanges(gemini_search::ComputeClusterHashSlot(r.doc_id),
                                                            req.assigned_slots);
                                     }),
                      knn_res.end());
      } else {
        auto allowed = BuildAssignedSlotMask(req.assigned_slots);
        knn_res.erase(std::remove_if(knn_res.begin(), knn_res.end(),
                                     [&](const KnnResult& r) {
                                       return !allowed.test(gemini_search::ComputeClusterHashSlot(r.doc_id));
                                     }),
                      knn_res.end());
      }
    }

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

  // INKEYS filter
  if (req.has_inkeys) {
    std::unordered_set<std::string> allowed(req.inkeys.begin(), req.inkeys.end());
    if (req.withscores) {
      scored_results.erase(std::remove_if(scored_results.begin(), scored_results.end(),
                                          [&](const ScoredResult& r) {
                                            return allowed.find(r.doc_id) == allowed.end();
                                          }),
                           scored_results.end());
    } else {
      result_ids.erase(std::remove_if(result_ids.begin(), result_ids.end(),
                                      [&](const std::string& id) {
                                        return allowed.find(id) == allowed.end();
                                      }),
                       result_ids.end());
    }
  }

  // FILTER numeric options
  for (const auto& nf : req.numeric_filters) {
    const auto* nf_spec = entry.spec.FindField(nf.field);
    if (!nf_spec || nf_spec->type != FieldType::kNumeric) {
      resp.ok = false;
      resp.error_msg = "ERR FILTER field is not a NUMERIC field";
      return resp;
    }
    const auto* nidx = entry.numeric_indices.Get(nf.field);
    if (!nidx) {
      scored_results.clear();
      result_ids.clear();
      break;
    }
    auto hits = nidx->RangeQuery(nf.min, nf.min_exclusive, nf.max, nf.max_exclusive);
    std::unordered_set<std::string> hit_set(hits.begin(), hits.end());
    if (req.withscores) {
      scored_results.erase(std::remove_if(scored_results.begin(), scored_results.end(),
                                          [&](const ScoredResult& r) {
                                            return hit_set.find(r.doc_id) == hit_set.end();
                                          }),
                           scored_results.end());
    } else {
      result_ids.erase(std::remove_if(result_ids.begin(), result_ids.end(),
                                      [&](const std::string& id) {
                                        return hit_set.find(id) == hit_set.end();
                                      }),
                       result_ids.end());
    }
  }

  // GEOFILTER option
  if (req.has_geofilter) {
    const auto* gf_fspec = entry.spec.FindField(req.geofilter_field);
    if (!gf_fspec || gf_fspec->type != FieldType::kGeo) {
      resp.ok = false;
      resp.error_msg = "ERR GEOFILTER field is not a GEO field";
      return resp;
    }
    if (const auto* gidx = entry.geo_indices.Get(req.geofilter_field)) {
      double radius_m = req.geofilter_radius * GeoUnitToMeters(static_cast<GeoUnit>(req.geofilter_unit));
      auto geo_hits = gidx->RadiusQuery(req.geofilter_lon, req.geofilter_lat, radius_m);
      std::unordered_set<std::string> geo_set;
      for (const auto& gr : geo_hits) geo_set.insert(gr.doc_id);
      if (req.withscores) {
        scored_results.erase(std::remove_if(scored_results.begin(), scored_results.end(),
                                            [&](const ScoredResult& r) {
                                              return geo_set.find(r.doc_id) == geo_set.end();
                                            }),
                             scored_results.end());
      } else {
        result_ids.erase(std::remove_if(result_ids.begin(), result_ids.end(),
                                        [&](const std::string& id) {
                                          return geo_set.find(id) == geo_set.end();
                                        }),
                         result_ids.end());
      }
    } else {
      scored_results.clear();
      result_ids.clear();
    }
  }

  if (!req.assigned_slots.empty()) {
    size_t n_res = req.withscores ? scored_results.size() : result_ids.size();
    if (n_res > 0) {
      if (n_res <= 256 || req.assigned_slots.size() <= 8) {
        if (req.withscores) {
          scored_results.erase(std::remove_if(scored_results.begin(), scored_results.end(),
                                              [&](const ScoredResult& r) {
                                                return !SlotInRanges(gemini_search::ComputeClusterHashSlot(r.doc_id),
                                                                     req.assigned_slots);
                                              }),
                               scored_results.end());
        } else {
          result_ids.erase(std::remove_if(result_ids.begin(), result_ids.end(),
                                          [&](const std::string& id) {
                                            return !SlotInRanges(gemini_search::ComputeClusterHashSlot(id),
                                                                 req.assigned_slots);
                                          }),
                           result_ids.end());
        }
      } else {
        auto allowed = BuildAssignedSlotMask(req.assigned_slots);
        if (req.withscores) {
          scored_results.erase(std::remove_if(scored_results.begin(), scored_results.end(),
                                              [&](const ScoredResult& r) {
                                                return !allowed.test(gemini_search::ComputeClusterHashSlot(r.doc_id));
                                              }),
                               scored_results.end());
        } else {
          result_ids.erase(std::remove_if(result_ids.begin(), result_ids.end(),
                                          [&](const std::string& id) {
                                            return !allowed.test(gemini_search::ComputeClusterHashSlot(id));
                                          }),
                           result_ids.end());
        }
      }
    }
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

  if (!req.assigned_slots.empty() &&
      !gemini_search::ClusterManager::Instance().VerifyLocalOwnsSlotsWithRefresh(req.assigned_slots)) {
    resp.ok = true;
    resp.slot_moved = true;
    return resp;
  }

  auto entry_ptr = GetIndexEntryShared(req.index_name);
  if (!entry_ptr) {
    resp.ok = false;
    resp.error_msg = "ERR index not found";
    return resp;
  }
  if (entry_ptr->spec.skip_initial_scan &&
      IsIndexSkipSyncPendingForSlots(entry_ptr->spec.name, entry_ptr->spec.instance_id,
                                     req.assigned_slots)) {
    resp.ok = false;
    resp.error_msg = "ERR SKIPINITIALSCAN index membership sync pending after slot migration";
    return resp;
  }

  const auto& entry = *entry_ptr;
  TouchIndex(entry);
  std::shared_lock<std::shared_mutex> idx_lk(entry.Mutex());
  if (!req.assigned_slots.empty() &&
      !gemini_search::ClusterManager::Instance().FastLocalOwnsSlots(req.assigned_slots)) {
    resp.ok = true;
    resp.slot_moved = true;
    return resp;
  }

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

gemini_search::RpcHybridPhase1Response ExecuteLocalHybridPhase1(
    const gemini_search::RpcHybridPhase1Request& req) {
  gemini_search::RpcHybridPhase1Response resp;

  if (!req.assigned_slots.empty() &&
      !gemini_search::ClusterManager::Instance().VerifyLocalOwnsSlotsWithRefresh(req.assigned_slots)) {
    resp.ok = true;
    resp.slot_moved = true;
    return resp;
  }

  auto entry_ptr = GetIndexEntryShared(req.index_name);
  if (!entry_ptr) {
    resp.ok = false;
    resp.error_msg = "ERR index not found";
    return resp;
  }
  if (entry_ptr->spec.skip_initial_scan &&
      IsIndexSkipSyncPendingForSlots(entry_ptr->spec.name, entry_ptr->spec.instance_id,
                                     req.assigned_slots)) {
    resp.ok = false;
    resp.error_msg = "ERR SKIPINITIALSCAN index membership sync pending after slot migration";
    return resp;
  }

  const auto& entry = *entry_ptr;
  TouchIndex(entry);
  std::shared_lock<std::shared_mutex> idx_lk(entry.Mutex());
  if (!req.assigned_slots.empty() &&
      !gemini_search::ClusterManager::Instance().FastLocalOwnsSlots(req.assigned_slots)) {
    resp.ok = true;
    resp.slot_moved = true;
    return resp;
  }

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

  const auto* fspec = entry.spec.FindField(req.vec_field);
  if (!fspec) {
    resp.ok = false;
    resp.error_msg = "ERR VSIM field not in schema";
    return resp;
  }
  if (fspec->type != FieldType::kVector) {
    resp.ok = false;
    resp.error_msg = "ERR VSIM field is not a VECTOR field";
    return resp;
  }
  auto pit = params.find(req.vec_param);
  if (pit == params.end()) {
    resp.ok = false;
    resp.error_msg = "ERR VSIM param not found in PARAMS";
    return resp;
  }
  std::vector<float> qvec;
  if (!DecodeVectorBlob(pit->second, fspec->vector_params.dim, fspec->vector_params.data_type,
                        qvec)) {
    resp.ok = false;
    resp.error_msg = "ERR query vector dimension mismatch";
    return resp;
  }

  qopts.params = &params;
  // 1. Vector branch (local top-knn_k)
  std::vector<KnnResult> vec_hits;
  if (const auto* vidx = entry.vector_indices.Get(req.vec_field)) {
    if (!req.vec_filter_query.empty()) {
      ParsedQuery fpq;
      std::string ferr;
      if (!ParseQuery(req.vec_filter_query, fpq, ferr, qopts)) {
        resp.ok = false;
        resp.error_msg = std::move(ferr);
        return resp;
      }
      auto cands = EvaluateQuery(fpq.root, entry.spec, entry.doc_store, entry.tag_indices,
                                 entry.numeric_indices, entry.text_indices, entry.geo_indices,
                                 ferr, qopts, &entry.geoshape_indices, &params,
                                 &entry.vector_indices, &entry.synonyms);
      if (!ferr.empty()) {
        resp.ok = false;
        resp.error_msg = std::move(ferr);
        return resp;
      }
      vec_hits = vidx->KnnQueryFiltered(qvec.data(), static_cast<size_t>(req.knn_k), cands,
                                        static_cast<size_t>(req.ef_runtime),
                                        static_cast<size_t>(req.oversample));
    } else {
      vec_hits = KnnQueryUnfilteredLive(*vidx, entry.doc_store, qvec.data(),
                                        static_cast<size_t>(req.knn_k),
                                        static_cast<size_t>(req.ef_runtime),
                                        static_cast<size_t>(req.oversample));
    }
  }

  // 2. Text branch (local top-text_limit or all)
  ParsedQuery tpq;
  std::string terr;
  if (!ParseQuery(req.text_query, tpq, terr, qopts)) {
    resp.ok = false;
    resp.error_msg = std::move(terr);
    return resp;
  }
  auto text_hits = EvaluateQueryScored(
      tpq.root, entry.spec, entry.doc_store, entry.tag_indices, entry.numeric_indices,
      entry.text_indices, entry.geo_indices, terr, qopts, &entry.geoshape_indices, &params,
      &entry.vector_indices, &entry.synonyms);
  if (!terr.empty()) {
    resp.ok = false;
    resp.error_msg = std::move(terr);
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
  if (req.text_limit > 0 && static_cast<int64_t>(text_hits.size()) > req.text_limit) {
    std::sort(text_hits.begin(), text_hits.end(),
              [](const ScoredResult& a, const ScoredResult& b) {
                if (a.score != b.score) return a.score > b.score;
                return a.doc_id < b.doc_id;
              });
    text_hits.resize(static_cast<size_t>(req.text_limit));
  }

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
    size_t max_scatter = scatter ? GetClusterMaxScatterLimit() : SIZE_MAX;
    if (!sopts.has_limit && !parsed.has_knn) {
      sopts.has_limit = true;
      sopts.limit_count = 10;
    }
    size_t max_sr = GetMaxSearchResults();
    size_t scatter_limit_k = 0;
    bool count_only = (sopts.has_limit && sopts.limit_offset == 0 && sopts.limit_count == 0);
    if (!count_only) {
      if (parsed.has_knn) {
        if (parsed.knn_k > max_scatter) {
          return ValkeyModule_ReplyWithError(ctx, "ERR KNN K exceeds CLUSTER_MAX_SCATTER_LIMIT");
        }
        scatter_limit_k = parsed.knn_k;
      } else if (sopts.has_limit) {
        uint64_t off_u = static_cast<uint64_t>(sopts.limit_offset);
        uint64_t cnt_u = static_cast<uint64_t>(sopts.limit_count);
        if (off_u > max_scatter || cnt_u > max_scatter - off_u) {
          return ValkeyModule_ReplyWithError(
              ctx, "ERR LIMIT offset + count exceeds CLUSTER_MAX_SCATTER_LIMIT");
        }
        scatter_limit_k = off_u + std::min<uint64_t>(cnt_u, max_sr);
      } else {
        scatter_limit_k = std::min(max_sr, max_scatter);
      }
    }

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
    p1.params.reserve(params.size());
    for (const auto& [k, v] : params) p1.params.emplace_back(k, v);
    p1.remaining_timeout_ms = pplan.timeout_ms;
    p1.count_only = count_only;
    p1.withscores = sopts.withscores;
    p1.verbatim = sopts.verbatim;
    p1.nostopwords = sopts.nostopwords;
    p1.inorder = sopts.inorder;
    p1.slop = sopts.slop;
    p1.has_slop = sopts.has_slop;
    p1.dialect = qopts.dialect;
    p1.scorer = static_cast<uint8_t>(sopts.scorer);
    p1.has_language = sopts.has_language;
    p1.language = sopts.language;
    p1.infields = sopts.infields;
    p1.has_inkeys = sopts.has_inkeys;
    p1.inkeys = sopts.inkeys;
    p1.has_sortby = sopts.has_sortby;
    p1.sortby_field = sopts.sortby_field;
    p1.sortby_desc = sopts.sortby_desc;
    for (const auto& nf : sopts.numeric_filters) {
      p1.numeric_filters.push_back(
          {nf.field, nf.min, nf.max, nf.min_exclusive, nf.max_exclusive});
    }
    p1.has_geofilter = sopts.has_geofilter;
    p1.geofilter_field = sopts.geofilter_field;
    p1.geofilter_lon = sopts.geofilter_lon;
    p1.geofilter_lat = sopts.geofilter_lat;
    p1.geofilter_radius = sopts.geofilter_radius;
    p1.geofilter_unit = static_cast<uint8_t>(sopts.geofilter_unit);
    p1.limit_k = static_cast<uint64_t>(scatter_limit_k);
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

// FT.HYBRID <index>
//   SEARCH <text_query> [SCORER <scorer>] [TEXT_LIMIT <n>]
//   VSIM @<vec_field> $<param> [KNN <k>] [EF_RUNTIME <ef>] [FILTER <vec_filter_query>]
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
  auto& entry = *entry_ptr;

  bool has_search = false;
  std::string text_query;
  long long text_limit = -1;

  bool has_vsim = false;
  std::string vec_field;
  std::string vec_param;
  size_t knn_k = 10;
  size_t ef_runtime = 0;
  size_t oversample = 0;
  std::string vec_filter_query;

  HybridConfig hcfg;
  SearchOptions opts;
  opts.timeout_ms = GetQueryTimeoutMs(
      gemini_search::ClusterManager::Instance().IsClusterScatterEnabled());
  std::unordered_map<std::string, std::string> params;

  auto ParseLongArg = [](ValkeyModuleString* arg, long long& out) -> bool {
    return ValkeyModule_StringToLongLong(arg, &out) == VALKEYMODULE_OK;
  };
  auto ParseDoubleArg = [](ValkeyModuleString* arg, double& out) -> bool {
    return ValkeyModule_StringToDouble(arg, &out) == VALKEYMODULE_OK && std::isfinite(out);
  };

  int i = 2;
  while (i < argc) {
    auto kw = ArgView(argv[i]);
    if (MatchArg(kw, "SEARCH")) {
      if (i + 1 >= argc) {
        return ValkeyModule_ReplyWithError(ctx, "ERR SEARCH requires a query");
      }
      has_search = true;
      text_query = std::string(ArgView(argv[i + 1]));
      i += 2;
      while (i < argc) {
        auto sub = ArgView(argv[i]);
        if (MatchArg(sub, "SCORER")) {
          if (i + 1 >= argc) {
            return ValkeyModule_ReplyWithError(ctx, "ERR SCORER requires a name");
          }
          auto sname = ArgView(argv[i + 1]);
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
            return ValkeyModule_ReplyWithError(ctx, "ERR unknown SCORER");
          }
          i += 2;
        } else if (MatchArg(sub, "TEXT_LIMIT")) {
          if (i + 1 >= argc) {
            return ValkeyModule_ReplyWithError(ctx, "ERR TEXT_LIMIT requires a value");
          }
          long long tl = 0;
          if (!ParseLongArg(argv[i + 1], tl) || tl <= 0) {
            return ValkeyModule_ReplyWithError(ctx, "ERR TEXT_LIMIT must be a positive integer");
          }
          text_limit = tl;
          i += 2;
        } else {
          break;
        }
      }
    } else if (MatchArg(kw, "VSIM")) {
      if (i + 2 >= argc) {
        return ValkeyModule_ReplyWithError(ctx, "ERR VSIM requires @field $param");
      }
      std::string f(ArgView(argv[i + 1]));
      std::string p(ArgView(argv[i + 2]));
      if (!f.empty() && f[0] == '@') f = f.substr(1);
      if (f.empty() || p.size() < 2 || p[0] != '$') {
        return ValkeyModule_ReplyWithError(ctx, "ERR VSIM requires @field and $param");
      }
      has_vsim = true;
      vec_field = std::move(f);
      vec_param = p.substr(1);
      i += 3;
      while (i < argc) {
        auto sub = ArgView(argv[i]);
        if (MatchArg(sub, "KNN")) {
          if (i + 1 >= argc) return ValkeyModule_ReplyWithError(ctx, "ERR KNN requires k");
          long long k = 0;
          if (!ParseLongArg(argv[i + 1], k) || k <= 0) {
            return ValkeyModule_ReplyWithError(ctx, "ERR KNN k must be a positive integer");
          }
          knn_k = static_cast<size_t>(k);
          i += 2;
        } else if (MatchArg(sub, "EF_RUNTIME")) {
          if (i + 1 >= argc) {
            return ValkeyModule_ReplyWithError(ctx, "ERR EF_RUNTIME requires a value");
          }
          long long ef = 0;
          if (!ParseLongArg(argv[i + 1], ef) || ef <= 0) {
            return ValkeyModule_ReplyWithError(ctx, "ERR EF_RUNTIME must be a positive integer");
          }
          ef_runtime = static_cast<size_t>(ef);
          i += 2;
        } else if (MatchArg(sub, "OVERSAMPLE")) {
          if (i + 1 >= argc) {
            return ValkeyModule_ReplyWithError(ctx, "ERR OVERSAMPLE requires a value");
          }
          long long os = 0;
          if (!ParseLongArg(argv[i + 1], os) || os <= 0 || os > 1024) {
            return ValkeyModule_ReplyWithError(
                ctx, "ERR OVERSAMPLE must be a positive integer (<= 1024)");
          }
          oversample = static_cast<size_t>(os);
          i += 2;
        } else if (MatchArg(sub, "FILTER")) {
          if (i + 1 >= argc) {
            return ValkeyModule_ReplyWithError(ctx, "ERR VSIM FILTER requires a query");
          }
          vec_filter_query = std::string(ArgView(argv[i + 1]));
          i += 2;
        } else {
          break;
        }
      }
    } else if (MatchArg(kw, "COMBINE")) {
      if (i + 1 >= argc) {
        return ValkeyModule_ReplyWithError(ctx, "ERR COMBINE requires RRF or LINEAR");
      }
      auto method_s = ArgView(argv[i + 1]);
      i += 2;
      if (MatchArg(method_s, "RRF")) {
        hcfg.method = FusionMethod::kRrf;
        while (i < argc) {
          auto sub = ArgView(argv[i]);
          if (MatchArg(sub, "CONSTANT")) {
            if (i + 1 >= argc) {
              return ValkeyModule_ReplyWithError(ctx, "ERR CONSTANT requires a value");
            }
            double v = 0.0;
            if (!ParseDoubleArg(argv[i + 1], v) || v <= 0.0) {
              return ValkeyModule_ReplyWithError(ctx, "ERR CONSTANT must be a positive number");
            }
            hcfg.rrf_k = v;
            i += 2;
          } else if (MatchArg(sub, "TEXT_WEIGHT")) {
            if (i + 1 >= argc) {
              return ValkeyModule_ReplyWithError(ctx, "ERR TEXT_WEIGHT requires a value");
            }
            double v = 0.0;
            if (!ParseDoubleArg(argv[i + 1], v) || v < 0.0) {
              return ValkeyModule_ReplyWithError(ctx, "ERR TEXT_WEIGHT must be non-negative");
            }
            hcfg.text_weight = v;
            i += 2;
          } else if (MatchArg(sub, "VECTOR_WEIGHT")) {
            if (i + 1 >= argc) {
              return ValkeyModule_ReplyWithError(ctx, "ERR VECTOR_WEIGHT requires a value");
            }
            double v = 0.0;
            if (!ParseDoubleArg(argv[i + 1], v) || v < 0.0) {
              return ValkeyModule_ReplyWithError(ctx, "ERR VECTOR_WEIGHT must be non-negative");
            }
            hcfg.vector_weight = v;
            i += 2;
          } else {
            break;
          }
        }
      } else if (MatchArg(method_s, "LINEAR")) {
        hcfg.method = FusionMethod::kLinear;
        if (i < argc && MatchArg(ArgView(argv[i]), "ALPHA")) {
          if (i + 1 >= argc) {
            return ValkeyModule_ReplyWithError(ctx, "ERR ALPHA requires a value");
          }
          double a = 0.0;
          if (!ParseDoubleArg(argv[i + 1], a) || a < 0.0 || a > 1.0) {
            return ValkeyModule_ReplyWithError(ctx, "ERR ALPHA must be in [0, 1]");
          }
          hcfg.alpha = a;
          i += 2;
        }
      } else {
        return ValkeyModule_ReplyWithError(ctx, "ERR COMBINE expects RRF or LINEAR");
      }
    } else if (MatchArg(kw, "PARAMS")) {
      i++;
      if (i >= argc) return ValkeyModule_ReplyWithError(ctx, "ERR PARAMS requires count");
      long long pcount = 0;
      if (!ParseLongArg(argv[i++], pcount) || pcount < 0 || pcount % 2 != 0) {
        return ValkeyModule_ReplyWithError(ctx, "ERR PARAMS count must be a non-negative even integer");
      }
      for (long long p = 0; p < pcount / 2; p++) {
        if (i + 1 >= argc) {
          return ValkeyModule_ReplyWithError(ctx, "ERR not enough PARAMS values");
        }
        std::string pname(ArgView(argv[i]));
        std::string pval = ArgStr(argv[i + 1]);
        params[std::move(pname)] = std::move(pval);
        i += 2;
      }
    } else if (MatchArg(kw, "RETURN")) {
      i++;
      if (i >= argc) return ValkeyModule_ReplyWithError(ctx, "ERR RETURN requires count");
      long long rcount = 0;
      if (!ParseLongArg(argv[i++], rcount) || rcount < 0) {
        return ValkeyModule_ReplyWithError(ctx, "ERR RETURN count must be a non-negative integer");
      }
      opts.has_return = true;
      for (long long r = 0; r < rcount; ) {
        if (i >= argc) return ValkeyModule_ReplyWithError(ctx, "ERR not enough RETURN fields");
        std::string fname(ArgView(argv[i++]));
        r++;
        if (r + 2 <= rcount && i + 1 < argc && MatchArg(ArgView(argv[i]), "AS")) {
          opts.return_aliases[fname] = std::string(ArgView(argv[i + 1]));
          i += 2;
          r += 2;
        }
        opts.return_fields.push_back(std::move(fname));
      }
    } else if (MatchArg(kw, "LIMIT")) {
      if (i + 2 >= argc) {
        return ValkeyModule_ReplyWithError(ctx, "ERR LIMIT requires offset and count");
      }
      long long off = 0;
      long long cnt = 0;
      if (!ParseLongArg(argv[i + 1], off) || !ParseLongArg(argv[i + 2], cnt) || off < 0 || cnt < 0) {
        return ValkeyModule_ReplyWithError(ctx, "ERR LIMIT offset and count must be non-negative integers");
      }
      opts.limit_offset = off;
      opts.limit_count = cnt;
      opts.has_limit = true;
      i += 3;
    } else if (MatchArg(kw, "WITHSCORES")) {
      opts.withscores = true;
      i++;
    } else if (MatchArg(kw, "EXPLAINSCORE")) {
      opts.explainscore = true;
      i++;
    } else if (MatchArg(kw, "NOCONTENT")) {
      opts.nocontent = true;
      i++;
    } else if (MatchArg(kw, "WITHPAYLOADS")) {
      opts.withpayloads = true;
      i++;
    } else if (MatchArg(kw, "TIMEOUT")) {
      if (i + 1 >= argc) return ValkeyModule_ReplyWithError(ctx, "ERR TIMEOUT requires value");
      long long tms = 0;
      if (!ParseLongArg(argv[i + 1], tms) || tms < 0) {
        return ValkeyModule_ReplyWithError(ctx, "ERR TIMEOUT must be a non-negative integer");
      }
      opts.timeout_ms = tms;
      i += 2;
    } else if (MatchArg(kw, "DIALECT")) {
      if (i + 1 >= argc) return ValkeyModule_ReplyWithError(ctx, "ERR DIALECT requires value");
      long long dia = 2;
      if (!ParseLongArg(argv[i + 1], dia) || dia < 1 || dia > 4) {
        return ValkeyModule_ReplyWithError(ctx, "ERR DIALECT must be an integer between 1 and 4");
      }
      opts.dialect = static_cast<int>(dia);
      opts.has_dialect = true;
      i += 2;
    } else {
      return ValkeyModule_ReplyWithError(ctx, "ERR unknown FT.HYBRID option");
    }
  }

  if (knn_k > GetMaxSearchResults()) {
    return ValkeyModule_ReplyWithError(ctx, "ERR KNN k exceeds MAXSEARCHRESULTS");
  }
  if (!has_search || !has_vsim) {
    return ValkeyModule_ReplyWithError(ctx, "ERR FT.HYBRID requires both SEARCH and VSIM clauses");
  }

  TouchIndex(entry);
  QueryOptions qopts;
  qopts.max_knn_k = GetMaxSearchResults();
  std::unordered_set<std::string> custom_dict_copy;
  bool has_custom_dict = false;
  std::vector<float> qvec;
  size_t doc_count = 0;
  {
    std::shared_lock<std::shared_mutex> idx_lk(entry.Mutex());
    qopts.schema = entry.query_schema;
    qopts.language = entry.spec.language;
    qopts.dialect = opts.has_dialect ? opts.dialect : GetDefaultDialect();
    qopts.scorer = opts.scorer;
    qopts.max_expansions = GetMaxExpansions();
    qopts.min_stem_len = GetMinStemLen();
    if (!entry.spec.custom_dict.empty()) {
      std::shared_lock<std::shared_mutex> dlk(GetTermDictsMutex());
      auto dit = GetTermDicts().find(entry.spec.custom_dict);
      if (dit != GetTermDicts().end()) {
        custom_dict_copy = dit->second.Terms();
        has_custom_dict = true;
        qopts.custom_dict = &custom_dict_copy;
      }
    }

    // 1. Validate Vector branch upfront
    const auto* fspec = entry.spec.FindField(vec_field);
    if (!fspec) return ValkeyModule_ReplyWithError(ctx, "ERR VSIM field not in schema");
    if (fspec->type != FieldType::kVector) {
      return ValkeyModule_ReplyWithError(ctx, "ERR VSIM field is not a VECTOR field");
    }
    auto pit = params.find(vec_param);
    if (pit == params.end()) {
      return ValkeyModule_ReplyWithError(ctx, "ERR VSIM param not found in PARAMS");
    }
    if (!DecodeVectorBlob(pit->second, fspec->vector_params.dim,
                          fspec->vector_params.data_type, qvec)) {
      return ValkeyModule_ReplyWithError(ctx, "ERR query vector dimension mismatch");
    }
    doc_count = entry.doc_store.Size();
  }
  if (opts.timeout_ms > 0) {
    qopts.deadline_ms = SaturatingAddMs(NowMs(), static_cast<int64_t>(opts.timeout_ms));
  }
  entry.RecordQueryUse(qopts.dialect);

  qopts.params = &params;
  ParsedQuery fpq;
  bool has_vec_filter = !vec_filter_query.empty();
  if (has_vec_filter) {
    std::string ferr;
    if (!ParseQuery(vec_filter_query, fpq, ferr, qopts)) {
      return ValkeyModule_ReplyWithError(ctx, ferr.c_str());
    }
  }

  ParsedQuery tpq;
  std::string terr;
  if (!ParseQuery(text_query, tpq, terr, qopts)) {
    return ValkeyModule_ReplyWithError(ctx, terr.c_str());
  }
  qopts.params = nullptr;

  // Phase 69: Cluster Scatter-Gather + Global RRF/LINEAR Fusion for FT.HYBRID
  if (gemini_search::ClusterManager::Instance().IsClusterScatterEnabled()) {
    size_t max_scatter = GetClusterMaxScatterLimit();
    if (knn_k > max_scatter) {
      return ValkeyModule_ReplyWithError(
          ctx, "ERR VSIM KNN exceeds CLUSTER_MAX_SCATTER_LIMIT");
    }
    if (text_limit > 0 && static_cast<uint64_t>(text_limit) > max_scatter) {
      return ValkeyModule_ReplyWithError(
          ctx, "ERR TEXT_LIMIT exceeds CLUSTER_MAX_SCATTER_LIMIT");
    }
    if (opts.has_limit) {
      uint64_t off_u = static_cast<uint64_t>(opts.limit_offset);
      uint64_t cnt_u = static_cast<uint64_t>(opts.limit_count);
      if (off_u > max_scatter || cnt_u > max_scatter - off_u) {
        return ValkeyModule_ReplyWithError(
            ctx, "ERR LIMIT offset+count exceeds CLUSTER_MAX_SCATTER_LIMIT");
      }
    }

    int64_t cluster_timeout_ms =
        static_cast<int64_t>(opts.timeout_ms);

    gemini_search::ClusterHybridPlan hplan;
    hplan.hcfg = hcfg;
    hplan.has_limit = opts.has_limit;
    hplan.limit_offset = static_cast<size_t>(std::max<long long>(0, opts.limit_offset));
    hplan.limit_count = static_cast<size_t>(std::max<long long>(0, opts.limit_count));
    hplan.count_only = (opts.has_limit && opts.limit_offset == 0 && opts.limit_count == 0);
    hplan.withscores = opts.withscores;
    hplan.explainscore = opts.explainscore;
    hplan.withpayloads = opts.withpayloads;
    hplan.nocontent = opts.nocontent;
    hplan.timeout_ms = cluster_timeout_ms;

    auto& p1 = hplan.phase1_req;
    p1.index_name = idx_str;
    p1.text_query = text_query;
    p1.scorer = static_cast<uint8_t>(opts.scorer);
    p1.text_limit = static_cast<int64_t>(text_limit);
    p1.vec_field = vec_field;
    p1.vec_param = vec_param;
    p1.knn_k = static_cast<uint64_t>(knn_k);
    p1.ef_runtime = static_cast<uint64_t>(ef_runtime);
    p1.oversample = static_cast<uint64_t>(oversample);
    p1.vec_filter_query = vec_filter_query;
    p1.params.reserve(params.size());
    for (const auto& [k, v] : params) p1.params.emplace_back(k, v);
    p1.dialect = qopts.dialect;
    p1.remaining_timeout_ms = cluster_timeout_ms;

    auto& ft = hplan.fetch_template;
    ft.index_name = idx_str;
    ft.nocontent = opts.nocontent;
    ft.withpayloads = opts.withpayloads;
    ft.has_return = opts.has_return;
    ft.return_fields = opts.return_fields;
    for (const auto& [k, v] : opts.return_aliases) ft.return_aliases.emplace_back(k, v);

    return gemini_search::ExecuteClusterHybrid(ctx, std::move(hplan));
  }

  // Phase 53: Non-blocking async offload for FT.HYBRID (race-free BlockedClientRegistry)
  size_t async_min = GetAsyncMinDocs();
  if (async_min > 0 && doc_count >= async_min) {
    struct AsyncHybridRow {
      std::string doc_id;
      double score = 0.0;
      std::string score_str;
      std::string explanation;
      bool has_payload = false;
      std::string payload;
      std::vector<std::pair<std::string, std::string>> fields;
    };
    struct AsyncHybridContext {
      std::mutex mu;
      ValkeyModuleBlockedClient* bc = nullptr;
      bool cancelled = false;
      std::string error;
      bool count_only = false;
      long long total_count = 0;
      SearchOptions opts;
      std::vector<AsyncHybridRow> rows;
    };
    static BlockedClientRegistry<AsyncHybridContext> s_hybrid_reg;

    auto ReplyCb = [](ValkeyModuleCtx* c, ValkeyModuleString** /*av*/, int /*ac*/) -> int {
      auto* holder = static_cast<std::shared_ptr<AsyncHybridContext>*>(
          ValkeyModule_GetBlockedClientPrivateData(c));
      if (!holder || !(*holder)) {
        return ValkeyModule_ReplyWithError(c, "ERR async hybrid query internal error");
      }
      auto& r = *(*holder);
      if (!r.error.empty()) {
        if (IsOnTimeoutReturn() && r.error.find("timeout") != std::string::npos) {
          if (IsResp3Client(c)) {
            ValkeyModule_ReplyWithMap(c, 3);
            ValkeyModule_ReplyWithSimpleString(c, "total_results");
            ValkeyModule_ReplyWithLongLong(c, 0);
            ValkeyModule_ReplyWithSimpleString(c, "results");
            ValkeyModule_ReplyWithArray(c, 0);
            ValkeyModule_ReplyWithSimpleString(c, "warning");
            ValkeyModule_ReplyWithArray(c, 0);
          } else {
            ValkeyModule_ReplyWithArray(c, 1);
            ValkeyModule_ReplyWithLongLong(c, 0);
          }
          return VALKEYMODULE_OK;
        }
        return ValkeyModule_ReplyWithError(c, r.error.c_str());
      }
      if (r.count_only) {
        if (IsResp3Client(c)) {
          ValkeyModule_ReplyWithMap(c, 3);
          ValkeyModule_ReplyWithSimpleString(c, "total_results");
          ValkeyModule_ReplyWithLongLong(c, r.total_count);
          ValkeyModule_ReplyWithSimpleString(c, "results");
          ValkeyModule_ReplyWithArray(c, 0);
          ValkeyModule_ReplyWithSimpleString(c, "warning");
          ValkeyModule_ReplyWithArray(c, 0);
        } else {
          ValkeyModule_ReplyWithArray(c, 1);
          ValkeyModule_ReplyWithLongLong(c, r.total_count);
        }
        return VALKEYMODULE_OK;
      }
      long returned = static_cast<long>(r.rows.size());
      if (IsResp3Client(c)) {
        ValkeyModule_ReplyWithMap(c, 3);
        ValkeyModule_ReplyWithSimpleString(c, "total_results");
        ValkeyModule_ReplyWithLongLong(c, r.total_count);
        ValkeyModule_ReplyWithSimpleString(c, "results");
        ValkeyModule_ReplyWithArray(c, returned);
        for (const auto& row : r.rows) {
          long doc_pairs = 1 + (r.opts.withscores ? 1 : 0) + (r.opts.withpayloads ? 1 : 0) + (r.opts.nocontent ? 0 : 1);
          ValkeyModule_ReplyWithMap(c, doc_pairs);
          ValkeyModule_ReplyWithSimpleString(c, "id");
          ValkeyModule_ReplyWithStringBuffer(c, row.doc_id.data(), row.doc_id.size());
          if (r.opts.withscores) {
            ValkeyModule_ReplyWithSimpleString(c, "score");
            ValkeyModule_ReplyWithDouble(c, row.score);
          }
          if (r.opts.withpayloads) {
            ValkeyModule_ReplyWithSimpleString(c, "payload");
            if (row.has_payload) {
              ValkeyModule_ReplyWithStringBuffer(c, row.payload.data(), row.payload.size());
            } else {
              ValkeyModule_ReplyWithNull(c);
            }
          }
          if (!r.opts.nocontent) {
            long extra = r.opts.withscores ? (r.opts.explainscore ? 2 : 1) : 0;
            ValkeyModule_ReplyWithSimpleString(c, "extra_attributes");
            ValkeyModule_ReplyWithMap(c, static_cast<long>(row.fields.size()) + extra);
            if (r.opts.withscores) {
              ValkeyModule_ReplyWithCString(c, "__hybrid_score");
              ValkeyModule_ReplyWithCString(c, row.score_str.c_str());
              if (r.opts.explainscore) {
                ValkeyModule_ReplyWithCString(c, "__score_explanation");
                ValkeyModule_ReplyWithCString(c, row.explanation.c_str());
              }
            }
            for (const auto& [k, v] : row.fields) {
              ValkeyModule_ReplyWithStringBuffer(c, k.data(), k.size());
              ValkeyModule_ReplyWithStringBuffer(c, v.data(), v.size());
            }
          }
        }
        ValkeyModule_ReplyWithSimpleString(c, "warning");
        ValkeyModule_ReplyWithArray(c, 0);
        return VALKEYMODULE_OK;
      }
      bool emit_resp2_inline_score = r.opts.withscores && r.opts.nocontent;
      long mult = 1 + (emit_resp2_inline_score ? 1 : 0) + (r.opts.withpayloads ? 1 : 0) + (r.opts.nocontent ? 0 : 1);
      ValkeyModule_ReplyWithArray(c, 1 + returned * mult);
      ValkeyModule_ReplyWithLongLong(c, r.total_count);
      for (const auto& row : r.rows) {
        ValkeyModule_ReplyWithStringBuffer(c, row.doc_id.data(), row.doc_id.size());
        if (emit_resp2_inline_score) {
          ValkeyModule_ReplyWithStringBuffer(c, row.score_str.data(), row.score_str.size());
        }
        if (r.opts.withpayloads) {
          if (row.has_payload) {
            ValkeyModule_ReplyWithStringBuffer(c, row.payload.data(), row.payload.size());
          } else {
            ValkeyModule_ReplyWithNull(c);
          }
        }
        if (!r.opts.nocontent) {
          long extra = r.opts.withscores ? (r.opts.explainscore ? 4 : 2) : 0;
          ValkeyModule_ReplyWithArray(c, static_cast<long>(row.fields.size()) * 2 + extra);
          if (r.opts.withscores) {
            ValkeyModule_ReplyWithCString(c, "__hybrid_score");
            ValkeyModule_ReplyWithCString(c, row.score_str.c_str());
            if (r.opts.explainscore) {
              ValkeyModule_ReplyWithCString(c, "__score_explanation");
              ValkeyModule_ReplyWithCString(c, row.explanation.c_str());
            }
          }
          for (const auto& [k, v] : row.fields) {
            ValkeyModule_ReplyWithStringBuffer(c, k.data(), k.size());
            ValkeyModule_ReplyWithStringBuffer(c, v.data(), v.size());
          }
        }
      }
      return VALKEYMODULE_OK;
    };
    auto TimeoutCb = [](ValkeyModuleCtx* c, ValkeyModuleString** /*av*/, int /*ac*/) -> int {
      if (IsOnTimeoutReturn()) {
        if (IsResp3Client(c)) {
          ValkeyModule_ReplyWithMap(c, 3);
          ValkeyModule_ReplyWithSimpleString(c, "total_results");
          ValkeyModule_ReplyWithLongLong(c, 0);
          ValkeyModule_ReplyWithSimpleString(c, "results");
          ValkeyModule_ReplyWithArray(c, 0);
          ValkeyModule_ReplyWithSimpleString(c, "warning");
          ValkeyModule_ReplyWithArray(c, 0);
        } else {
          ValkeyModule_ReplyWithArray(c, 1);
          ValkeyModule_ReplyWithLongLong(c, 0);
        }
        return VALKEYMODULE_OK;
      }
      return ValkeyModule_ReplyWithError(c, "ERR query timed out");
    };
    auto FreeCb = [](ValkeyModuleCtx* /*c*/, void* priv) {
      delete static_cast<std::shared_ptr<AsyncHybridContext>*>(priv);
    };
    auto DiscCb = [](ValkeyModuleCtx* /*c*/, ValkeyModuleBlockedClient* bc) {
      s_hybrid_reg.OnDisconnect(bc);
    };

    ValkeyModuleBlockedClient* bc =
        ValkeyModule_BlockClient(ctx, ReplyCb, TimeoutCb, FreeCb, 0);
    if (!bc) return ValkeyModule_ReplyWithError(ctx, "ERR failed to block client for async hybrid");
    auto hctx = std::make_shared<AsyncHybridContext>();
    hctx->bc = bc;
    hctx->opts = opts;
    s_hybrid_reg.Register(bc, hctx);
    ValkeyModule_SetDisconnectCallback(bc, DiscCb);

    GetSearchExecutor().Submit(
        [hctx, bc, idx_str, entry_ptr, vec_field = std::move(vec_field), qvec = std::move(qvec),
         knn_k, ef_runtime, oversample, has_vec_filter, fpq = std::move(fpq),
         tpq = std::move(tpq), text_limit, hcfg, opts = std::move(opts),
         params = std::move(params), qopts = std::move(qopts),
         custom_dict_copy = std::move(custom_dict_copy), has_custom_dict]() mutable {
          if (has_custom_dict) qopts.custom_dict = &custom_dict_copy;
          else qopts.custom_dict = nullptr;
          {
            std::lock_guard<std::mutex> lk(hctx->mu);
            if (hctx->cancelled) return;
          }
          {
            if (!IsCurrentIndex(idx_str, entry_ptr)) {
              hctx->error = "ERR index changed during query";
            } else {
              const auto& e = *entry_ptr;
              std::shared_lock<std::shared_mutex> idx_lk(e.Mutex());
              std::vector<KnnResult> vec_hits;
              if (const auto* vi = e.vector_indices.Get(vec_field)) {
                if (has_vec_filter) {
                  std::string ferr;
                  auto cands = EvaluateQuery(
                      fpq.root, e.spec, e.doc_store, e.tag_indices,
                      e.numeric_indices, e.text_indices, e.geo_indices,
                      ferr, qopts, &e.geoshape_indices, &params,
                      &e.vector_indices, &e.synonyms);
                  if (!ferr.empty()) {
                    hctx->error = ferr;
                  } else {
                    vec_hits = vi->KnnQueryFiltered(qvec.data(), knn_k, cands,
                                                    ef_runtime, oversample);
                  }
                } else {
                  vec_hits = KnnQueryUnfilteredLive(*vi, e.doc_store, qvec.data(), knn_k,
                                                    ef_runtime, oversample);
                }
              }
              std::vector<ScoredResult> text_hits;
              if (hctx->error.empty()) {
                std::string err;
                text_hits = EvaluateQueryScored(
                    tpq.root, e.spec, e.doc_store, e.tag_indices,
                    e.numeric_indices, e.text_indices, e.geo_indices,
                    err, qopts, &e.geoshape_indices, &params,
                    &e.vector_indices, &e.synonyms);
                if (!err.empty()) hctx->error = err;
              }
              if (hctx->error.empty() && qopts.deadline_ms > 0 && NowMs() >= qopts.deadline_ms) {
                hctx->error = "ERR query timeout";
              }
              if (hctx->error.empty()) {
                if (text_limit > 0 &&
                    static_cast<long long>(text_hits.size()) > text_limit) {
                  size_t tl = static_cast<size_t>(text_limit);
                  std::partial_sort(text_hits.begin(),
                                    text_hits.begin() + static_cast<ptrdiff_t>(tl),
                                    text_hits.end(),
                                    [](const ScoredResult& a, const ScoredResult& b) {
                                      if (a.score != b.score) return a.score > b.score;
                                      return a.doc_id < b.doc_id;
                                    });
                  text_hits.resize(tl);
                }
                size_t fuse_top_k = 0;
                if (opts.has_limit && opts.limit_offset >= 0 && opts.limit_count >= 0) {
                  uint64_t off_u = static_cast<uint64_t>(opts.limit_offset);
                  uint64_t cnt_u = static_cast<uint64_t>(opts.limit_count);
                  if (cnt_u > 0 && cnt_u <= std::numeric_limits<uint64_t>::max() - off_u) {
                    fuse_top_k = static_cast<size_t>(off_u + cnt_u);
                  }
                }
                size_t total_fused = 0;
                auto fused = FuseHybridResults(text_hits, vec_hits, hcfg, fuse_top_k, &total_fused);
                hctx->total_count = static_cast<long long>(total_fused);
                if (opts.has_limit && opts.limit_offset == 0 && opts.limit_count == 0) {
                  hctx->count_only = true;
                } else {
                  if (opts.has_limit) {
                    SliceByLimit(fused, opts.limit_offset, opts.limit_count);
                  }
                  hctx->rows.reserve(fused.size());
                  for (const auto& h : fused) {
                    AsyncHybridRow row;
                    row.doc_id = h.doc_id;
                    if (opts.withscores) {
                      row.score = h.score;
                      row.score_str = std::to_string(h.score);
                      if (opts.explainscore) {
                        row.explanation =
                            (hcfg.method == FusionMethod::kRrf)
                                ? ("RRF(k=" + std::to_string(hcfg.rrf_k) +
                                   ",text_rank=" + std::to_string(h.text_rank) +
                                   ",vec_rank=" + std::to_string(h.vector_rank) + ")")
                                : ("LINEAR(alpha=" + std::to_string(hcfg.alpha) +
                                   ",text_score=" + std::to_string(h.text_score) +
                                   ",vec_dist=" + std::to_string(h.vector_distance) + ")");
                      }
                    }
                    const auto* doc = e.doc_store.Get(h.doc_id);
                    if (doc) {
                      row.has_payload = doc->has_payload;
                      if (opts.withpayloads && doc->has_payload) row.payload = doc->payload;
                      if (!opts.nocontent) {
                        std::vector<std::string> keys;
                        if (opts.has_return) {
                          keys = opts.return_fields;
                        } else {
                          keys.reserve(doc->fields.size());
                          for (const auto& [k, v] : doc->fields) keys.push_back(gemini_search::ToStdString(k));
                          std::sort(keys.begin(), keys.end());
                        }
                        for (const auto& k : keys) {
                          auto ait = opts.return_aliases.find(k);
                          const std::string& out_k =
                              (ait != opts.return_aliases.end()) ? ait->second : k;
                          auto fit = doc->fields.find(k);
                          row.fields.emplace_back(
                              out_k, (fit != doc->fields.end()) ? gemini_search::ToStdString(fit->second) : "");
                        }
                      }
                    }
                    hctx->rows.push_back(std::move(row));
                  }
                }
              }
            }
          }
          s_hybrid_reg.Unblock(hctx, bc);
        });
    return VALKEYMODULE_OK;
  }

  gemini_search::ScopedQueryDeadline scoped_dl(qopts.deadline_ms);
  std::shared_lock<std::shared_mutex> idx_lk(entry.Mutex());
  std::vector<KnnResult> vec_hits;
  if (const auto* vidx = entry.vector_indices.Get(vec_field)) {
    if (has_vec_filter) {
      std::string ferr;
      auto candidates = EvaluateQuery(
          fpq.root, entry.spec, entry.doc_store, entry.tag_indices,
          entry.numeric_indices, entry.text_indices, entry.geo_indices,
          ferr, qopts, &entry.geoshape_indices, &params, &entry.vector_indices,
          &entry.synonyms);
      if (!ferr.empty()) return ReplyQueryError(ctx, ferr.c_str());
      vec_hits = vidx->KnnQueryFiltered(qvec.data(), knn_k, candidates,
                                        ef_runtime, oversample);
    } else {
      vec_hits = KnnQueryUnfilteredLive(*vidx, entry.doc_store, qvec.data(), knn_k,
                                        ef_runtime, oversample);
    }
  }

  // 2. Execute Text branch
  auto text_hits = EvaluateQueryScored(
      tpq.root, entry.spec, entry.doc_store, entry.tag_indices,
      entry.numeric_indices, entry.text_indices, entry.geo_indices,
      terr, qopts, &entry.geoshape_indices, &params, &entry.vector_indices,
      &entry.synonyms);
  if (!terr.empty()) return ReplyQueryError(ctx, terr.c_str());

  if (text_limit > 0 && static_cast<long long>(text_hits.size()) > text_limit) {
    size_t tl = static_cast<size_t>(text_limit);
    std::partial_sort(text_hits.begin(),
                      text_hits.begin() + static_cast<ptrdiff_t>(tl),
                      text_hits.end(),
                      [](const ScoredResult& a, const ScoredResult& b) {
                        if (a.score != b.score) return a.score > b.score;
                        return a.doc_id < b.doc_id;
                      });
    text_hits.resize(tl);
  }

  if (qopts.deadline_ms > 0 && NowMs() >= qopts.deadline_ms) {
    return ReplyQueryError(ctx, "ERR query timeout");
  }

  // 3. Fuse results
  size_t fuse_top_k = 0;
  if (opts.has_limit && opts.limit_offset >= 0 && opts.limit_count >= 0) {
    uint64_t off_u = static_cast<uint64_t>(opts.limit_offset);
    uint64_t cnt_u = static_cast<uint64_t>(opts.limit_count);
    if (cnt_u > 0 && cnt_u <= std::numeric_limits<uint64_t>::max() - off_u) {
      fuse_top_k = static_cast<size_t>(off_u + cnt_u);
    }
  }
  size_t total_fused = 0;
  auto fused = FuseHybridResults(text_hits, vec_hits, hcfg, fuse_top_k, &total_fused);

  // LIMIT 0 0 fast path
  if (opts.has_limit && opts.limit_offset == 0 && opts.limit_count == 0) {
    if (IsResp3Client(ctx)) {
      ValkeyModule_ReplyWithMap(ctx, 3);
      ValkeyModule_ReplyWithSimpleString(ctx, "total_results");
      ValkeyModule_ReplyWithLongLong(ctx, static_cast<long long>(total_fused));
      ValkeyModule_ReplyWithSimpleString(ctx, "results");
      ValkeyModule_ReplyWithArray(ctx, 0);
      ValkeyModule_ReplyWithSimpleString(ctx, "warning");
      ValkeyModule_ReplyWithArray(ctx, 0);
    } else {
      ValkeyModule_ReplyWithArray(ctx, 1);
      ValkeyModule_ReplyWithLongLong(ctx, static_cast<long long>(total_fused));
    }
    return VALKEYMODULE_OK;
  }

  long long total_hits = static_cast<long long>(total_fused);
  if (opts.has_limit) {
    SliceByLimit(fused, opts.limit_offset, opts.limit_count);
  }

  // 4. Reply
  std::unordered_set<std::string> empty_terms;
  long returned = static_cast<long>(fused.size());
  if (IsResp3Client(ctx)) {
    ValkeyModule_ReplyWithMap(ctx, 3);
    ValkeyModule_ReplyWithSimpleString(ctx, "total_results");
    ValkeyModule_ReplyWithLongLong(ctx, total_hits);
    ValkeyModule_ReplyWithSimpleString(ctx, "results");
    ValkeyModule_ReplyWithArray(ctx, returned);
    for (const auto& h : fused) {
      long doc_pairs = 1 + (opts.withscores ? 1 : 0) + (opts.withpayloads ? 1 : 0) + (opts.nocontent ? 0 : 1);
      ValkeyModule_ReplyWithMap(ctx, doc_pairs);
      ValkeyModule_ReplyWithSimpleString(ctx, "id");
      ValkeyModule_ReplyWithStringBuffer(ctx, h.doc_id.data(), h.doc_id.size());
      if (opts.withscores) {
        ValkeyModule_ReplyWithSimpleString(ctx, "score");
        ValkeyModule_ReplyWithDouble(ctx, h.score);
      }
      const auto* doc = entry.doc_store.Get(h.doc_id);
      if (opts.withpayloads) {
        ValkeyModule_ReplyWithSimpleString(ctx, "payload");
        if (doc && doc->has_payload) {
          ValkeyModule_ReplyWithStringBuffer(ctx, doc->payload.data(), doc->payload.size());
        } else {
          ValkeyModule_ReplyWithNull(ctx);
        }
      }
      if (!opts.nocontent) {
        ValkeyModule_ReplyWithSimpleString(ctx, "extra_attributes");
        if (opts.withscores && opts.explainscore) {
          std::string score_str = std::to_string(h.score);
          std::vector<std::string> keys;
          if (opts.has_return) {
            keys = opts.return_fields;
          } else if (doc) {
            keys.reserve(doc->fields.size());
            for (const auto& [k, v] : doc->fields) keys.push_back(gemini_search::ToStdString(k));
            std::sort(keys.begin(), keys.end());
          }
          std::string expl =
              (hcfg.method == FusionMethod::kRrf)
                  ? ("RRF(k=" + std::to_string(hcfg.rrf_k) +
                     ",text_rank=" + std::to_string(h.text_rank) +
                     ",vec_rank=" + std::to_string(h.vector_rank) + ")")
                  : ("LINEAR(alpha=" + std::to_string(hcfg.alpha) +
                     ",text_score=" + std::to_string(h.text_score) +
                     ",vec_dist=" + std::to_string(h.vector_distance) + ")");
          ValkeyModule_ReplyWithMap(ctx, static_cast<long>(keys.size()) + 2);
          ValkeyModule_ReplyWithCString(ctx, "__hybrid_score");
          ValkeyModule_ReplyWithCString(ctx, score_str.c_str());
          ValkeyModule_ReplyWithCString(ctx, "__score_explanation");
          ValkeyModule_ReplyWithCString(ctx, expl.c_str());
          for (const auto& k : keys) {
            auto ait = opts.return_aliases.find(k);
            const std::string& out_key =
                (ait != opts.return_aliases.end()) ? ait->second : k;
            ValkeyModule_ReplyWithStringBuffer(ctx, out_key.data(), out_key.size());
            if (doc) {
              auto fit = doc->fields.find(k);
              if (fit != doc->fields.end()) {
                ValkeyModule_ReplyWithStringBuffer(ctx, fit->second.data(), fit->second.size());
              } else {
                ValkeyModule_ReplyWithCString(ctx, "");
              }
            } else {
              ValkeyModule_ReplyWithCString(ctx, "");
            }
          }
        } else if (opts.withscores) {
          std::string score_str = std::to_string(h.score);
          ReplyWithDocFields(ctx, doc, opts, &score_str, empty_terms, "__hybrid_score",
                             /*is_hybrid=*/true);
        } else {
          ReplyWithDocFields(ctx, doc, opts, nullptr, empty_terms);
        }
      }
    }
    ValkeyModule_ReplyWithSimpleString(ctx, "warning");
    ValkeyModule_ReplyWithArray(ctx, 0);
    return VALKEYMODULE_OK;
  }
  bool emit_resp2_inline_score = opts.withscores && opts.nocontent;
  long multiplier = 1 + (emit_resp2_inline_score ? 1 : 0) + (opts.withpayloads ? 1 : 0) + (opts.nocontent ? 0 : 1);
  ValkeyModule_ReplyWithArray(ctx, 1 + returned * multiplier);
  ValkeyModule_ReplyWithLongLong(ctx, total_hits);

  for (const auto& h : fused) {
    ValkeyModule_ReplyWithStringBuffer(ctx, h.doc_id.data(), h.doc_id.size());
    if (emit_resp2_inline_score) {
      std::string score_str = std::to_string(h.score);
      ValkeyModule_ReplyWithStringBuffer(ctx, score_str.data(), score_str.size());
    }
    const auto* doc = entry.doc_store.Get(h.doc_id);
    if (opts.withpayloads) {
      if (doc && doc->has_payload) {
        ValkeyModule_ReplyWithStringBuffer(ctx, doc->payload.data(), doc->payload.size());
      } else {
        ValkeyModule_ReplyWithNull(ctx);
      }
    }
    if (!opts.nocontent) {
      if (opts.withscores) {
        std::string score_str = std::to_string(h.score);
        if (opts.explainscore) {
          SearchOptions tmp_opts = opts;
          tmp_opts.explainscore = false;
          // Emit custom hybrid score + explanation + fields
          std::vector<std::string> keys;
          if (opts.has_return) {
            keys = opts.return_fields;
          } else if (doc) {
            keys.reserve(doc->fields.size());
            for (const auto& [k, v] : doc->fields) keys.push_back(gemini_search::ToStdString(k));
            std::sort(keys.begin(), keys.end());
          }
          std::string expl =
              (hcfg.method == FusionMethod::kRrf)
                  ? ("RRF(k=" + std::to_string(hcfg.rrf_k) +
                     ",text_rank=" + std::to_string(h.text_rank) +
                     ",vec_rank=" + std::to_string(h.vector_rank) + ")")
                  : ("LINEAR(alpha=" + std::to_string(hcfg.alpha) +
                     ",text_score=" + std::to_string(h.text_score) +
                     ",vec_dist=" + std::to_string(h.vector_distance) + ")");
          ValkeyModule_ReplyWithArray(ctx, static_cast<long>(keys.size()) * 2 + 4);
          ValkeyModule_ReplyWithCString(ctx, "__hybrid_score");
          ValkeyModule_ReplyWithCString(ctx, score_str.c_str());
          ValkeyModule_ReplyWithCString(ctx, "__score_explanation");
          ValkeyModule_ReplyWithCString(ctx, expl.c_str());
          for (const auto& k : keys) {
            auto ait = opts.return_aliases.find(k);
            const std::string& out_key =
                (ait != opts.return_aliases.end()) ? ait->second : k;
            ValkeyModule_ReplyWithStringBuffer(ctx, out_key.data(), out_key.size());
            if (doc) {
              auto fit = doc->fields.find(k);
              if (fit != doc->fields.end()) {
                ValkeyModule_ReplyWithStringBuffer(ctx, fit->second.data(), fit->second.size());
              } else {
                ValkeyModule_ReplyWithCString(ctx, "");
              }
            } else {
              ValkeyModule_ReplyWithCString(ctx, "");
            }
          }
        } else {
          ReplyWithDocFields(ctx, doc, opts, &score_str, empty_terms, "__hybrid_score",
                             /*is_hybrid=*/true);
        }
      } else {
        ReplyWithDocFields(ctx, doc, opts, nullptr, empty_terms);
      }
    }
  }
  return VALKEYMODULE_OK;
}

