#include "query_parser.h"
#include "stemmer.h"

#include <algorithm>
#include <cctype>
#include <charconv>
#include <cmath>
#include <cstddef>
#include <cstdlib>
#include <ctime>
#include <functional>
#include <iterator>
#include <limits>
#include <set>
#include <span>
#include <unordered_set>

static int64_t QueryMonotonicMs() {
  struct timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return static_cast<int64_t>(ts.tv_sec) * 1000LL +
         static_cast<int64_t>(ts.tv_nsec) / 1000000LL;
}

// =============================================================
// Set operations on sorted vectors
// =============================================================

std::vector<std::string> SetIntersect(const std::vector<std::string>& a,
                                       const std::vector<std::string>& b) {
  std::vector<std::string> out;
  std::set_intersection(a.begin(), a.end(), b.begin(), b.end(),
                        std::back_inserter(out));
  return out;
}

std::vector<std::string> SetUnion(const std::vector<std::string>& a,
                                   const std::vector<std::string>& b) {
  std::vector<std::string> out;
  std::set_union(a.begin(), a.end(), b.begin(), b.end(),
                 std::back_inserter(out));
  return out;
}

std::vector<std::string> SetDifference(const std::vector<std::string>& a,
                                        const std::vector<std::string>& b) {
  std::vector<std::string> out;
  std::set_difference(a.begin(), a.end(), b.begin(), b.end(),
                      std::back_inserter(out));
  return out;
}

namespace {
using AndNodes = std::vector<const QueryNode*>;

bool SimpleTerm(const QueryNode& node) {
  if (node.type != QueryNode::Type::kTextMatch || node.is_phrase || node.text_terms.size() != 1) return false;
  if (node.text_term_mods.empty()) return true;
  const auto& m = node.text_term_mods.front();
  return !m.is_prefix && !m.is_suffix && !m.is_infix && m.fuzzy_dist == 0 && !m.is_optional;
}

static bool CollectSimpleAndTerms(const QueryNode& node, std::string& field_name,
                                  bool& has_field, std::vector<std::string>& terms) {
  if (node.type == QueryNode::Type::kAnd) {
    if (node.children.size() != 2) return false;
    return CollectSimpleAndTerms(node.children[0], field_name, has_field, terms) &&
           CollectSimpleAndTerms(node.children[1], field_name, has_field, terms);
  }
  if (!SimpleTerm(node)) return false;
  if (!has_field) {
    field_name = node.field_name;
    has_field = true;
  } else if (field_name != node.field_name) {
    return false;
  }
  terms.push_back(node.text_terms[0]);
  return true;
}

int EffectiveSlop(const QueryOptions& qopts) {
  return qopts.has_slop ? qopts.slop : (std::numeric_limits<int>::max() / 2);
}

static std::vector<std::string> LookupProximityMatches(
    const std::string& field_name, const std::vector<std::string>& terms,
    const IndexSpec& spec, const TextFieldIndices& text_indices,
    const QueryOptions& qopts) {
  int eff_slop = EffectiveSlop(qopts);
  if (!field_name.empty()) {
    const auto* idx = text_indices.Get(field_name);
    if (!idx) return {};
    return idx->PhraseLookup(terms, eff_slop, qopts.inorder);
  }
  std::set<std::string> merged;
  std::unordered_set<std::string> infield_set(qopts.infields.begin(), qopts.infields.end());
  for (const auto& f : spec.fields) {
    if (f.type != FieldType::kText) continue;
    if (!infield_set.empty() && infield_set.find(f.name) == infield_set.end()) continue;
    const auto* idx = text_indices.Get(f.name);
    if (!idx) continue;
    auto ids = idx->PhraseLookup(terms, eff_slop, qopts.inorder);
    merged.insert(ids.begin(), ids.end());
  }
  return {merged.begin(), merged.end()};
}

// The paged fast path accepts only a single TAG, numeric filters and up to 64 simple terms.
struct AndPlan {
  const QueryNode* tag = nullptr;
  AndNodes numbers;
  AndNodes terms;

  bool Collect(const QueryNode& node) {
    if (node.type == QueryNode::Type::kAnd && node.children.size() == 2)
      return Collect(node.children[0]) && Collect(node.children[1]);
    if (node.type == QueryNode::Type::kTagMatch && !tag)
      tag = &node;
    else if (node.type == QueryNode::Type::kNumericRange)
      numbers.push_back(&node);
    else if (SimpleTerm(node) && terms.size() < 64)
      terms.push_back(&node);
    else
      return false;
    return true;
  }

  bool Eligible(bool require_tag) const {
    return tag ? !terms.empty() : !require_tag && numbers.empty() && terms.size() >= 2;
  }
};

using DocIds = std::vector<std::string>;
using TermSpan = std::span<const QueryNode* const>;

// A missing index yields no hits. A field absent from the schema or of the
// wrong type is a query error even when the corresponding index is empty.
const FieldSpec* RequireField(const IndexSpec& spec, const QueryNode& node, std::string& error_msg,
                              std::optional<FieldType> expected = std::nullopt) {
  const auto* field = spec.FindField(node.field_name);
  if (!field) {
    error_msg = "ERR query field not in schema";
    return nullptr;
  }
  if (expected && field->type != *expected) {
    error_msg = std::string("ERR field is not a ") + FieldTypeName(*expected) + " field";
    return nullptr;
  }
  return field;
}

bool MatchesRange(const NumericIndex& index, const QueryNode& range, const std::string& id) {
  return index.MatchesDoc(id, range.range_min, range.min_exclusive, range.range_max, range.max_exclusive);
}

// Resolve each TAG hit once. Numeric predicates narrow this same stream for
// scored, ordinary and paged conjunctions without copying document keys.
std::vector<DocCandRef> TagCandidates(const QueryNode& tag, const AndNodes& numbers, const IndexSpec& spec,
                                      const TagFieldIndices& tags, const NumericFieldIndices& numeric,
                                      std::string& error_msg) {
  const auto* tf = RequireField(spec, tag, error_msg, FieldType::kTag);
  if (!tf) return {};
  for (const auto* range : numbers) {
    if (!RequireField(spec, *range, error_msg, FieldType::kNumeric)) return {};
  }
  const auto* tidx = tags.Get(tag.field_name);
  if (!tidx) return {};
  std::vector<DocCandRef> cand_refs;
  cand_refs.reserve(tidx->EstimateCountOr(tag.tag_values, tf->case_sensitive));
  tidx->ForEachDocOrWithId(tag.tag_values, tf->case_sensitive,
                           [&](uint32_t did, const std::string& doc_id) { cand_refs.push_back({&doc_id, did}); });
  if (cand_refs.empty()) return {};

  for (const QueryNode* nf_node : numbers) {
    const auto* nidx = numeric.Get(nf_node->field_name);
    if (!nidx) return {};
    std::erase_if(cand_refs, [&](const DocCandRef& ref) { return !MatchesRange(*nidx, *nf_node, *ref.doc_id); });
    if (cand_refs.empty()) return {};
  }

  return cand_refs;
}

struct TextCandidates {
  const IndexSpec& spec;
  const TextFieldIndices& text_indices;
  const QueryOptions& qopts;
  std::unordered_set<std::string> infield_set{qopts.infields.begin(), qopts.infields.end()};

  bool Selected(const FieldSpec& field) const {
    return field.type == FieldType::kText && (infield_set.empty() || infield_set.contains(field.name));
  }

  template <class Fn>
  void ForFields(const std::string& field, Fn visit) const {
    if (!field.empty()) {
      auto* f = spec.FindField(field);
      const auto* idx = text_indices.Get(field);
      if (f && idx) visit(*f, *idx);
      return;
    }
    for (const auto& f : spec.fields) {
      if (!Selected(f)) continue;
      if (const auto* idx = text_indices.Get(f.name)) visit(f, *idx);
    }
  }

  // The full AND plan conservatively checks every TEXT field for unscoped
  // terms. LIMIT and scored AND only need to check selected fields.
  bool SupportsTerm(const QueryNode& term, const SynonymMap* synonyms, bool selected_only) const {
    if (synonyms && qopts.stem && !synonyms->Expand(term.text_terms.front()).empty()) return false;
    if (!term.field_name.empty()) {
      const auto* field = spec.FindField(term.field_name);
      return field && field->type == FieldType::kText && field->phonetic.empty();
    }
    for (const auto& f : spec.fields) {
      if (f.type != FieldType::kText || f.phonetic.empty()) continue;
      if (!selected_only || Selected(f)) return false;
    }
    return true;
  }

  bool CanMatch(const AndNodes& terms, const SynonymMap* synonyms) const {
    return std::all_of(terms.begin(), terms.end(),
                       [&](const auto* term) { return SupportsTerm(*term, synonyms, true); });
  }

  bool Stem(const FieldSpec& f) const { return qopts.stem && !f.nostem && IsSupportedStemLanguage(qopts.language); }

  template <class Candidates>
  void MarkTerm(const Candidates& candidates, const QueryNode& term, std::vector<uint8_t>& matches) const {
    matches.assign(candidates.size(), 0);
    ForFields(term.field_name, [&](const FieldSpec& f, const TextIndex& idx) {
      idx.MarkCandidatesMatchingTerm(candidates, term.text_terms.front(), Stem(f), qopts.language, qopts.min_stem_len,
                                     matches);
    });
  }

  static bool Unscoped(TermSpan terms) {
    return std::all_of(terms.begin(), terms.end(), [](const auto* term) { return term->field_name.empty(); });
  }

  // Both the borrowed TAG references and the owned candidate IDs use the
  // same bit per term across fields. Callers limit batches to 64 terms.
  static uint64_t AllMask(size_t count) { return count == 64 ? ~0ULL : (1ULL << count) - 1; }

  static std::vector<std::string> BatchTerms(TermSpan terms) {
    std::vector<std::string> batch;
    batch.reserve(terms.size());
    for (const auto* term : terms) batch.push_back(term->text_terms.front());
    return batch;
  }

  template <class Candidates>
  void MarkBatch(const Candidates& candidates, TermSpan terms, std::vector<uint64_t>& hits) const {
    auto batch = BatchTerms(terms);
    ForFields({}, [&](const FieldSpec& f, const TextIndex& idx) {
      idx.MarkCandidatesMatchingMultiTerms(candidates, batch, Stem(f), qopts.language, qopts.min_stem_len,
                                           AllMask(terms.size()), hits);
    });
  }

  // Compact in place without changing the order required by set operations.
  template <class Mask>
  static void Retain(DocIds& ids, const std::vector<Mask>& matches, Mask required) {
    size_t kept = 0;
    for (size_t i = 0; i < ids.size(); ++i) {
      if (matches[i] != required) continue;
      if (kept != i) ids[kept] = std::move(ids[i]);
      ++kept;
    }
    ids.resize(kept);
  }

  void Filter(DocIds& ids, TermSpan terms) const {
    if (terms.size() >= 2 && terms.size() <= 64 && Unscoped(terms)) {
      std::vector<uint64_t> hits(ids.size(), 0);
      MarkBatch(ids, terms, hits);
      Retain(ids, hits, AllMask(terms.size()));
      return;
    }
    std::vector<uint8_t> matches;
    for (const auto* term : terms) {
      MarkTerm(ids, *term, matches);
      Retain(ids, matches, uint8_t{1});
      if (ids.empty()) return;
    }
  }

  void Append(const std::vector<DocCandRef>& cand_refs, const AndNodes& text_conjuncts, size_t offset, size_t count,
              std::vector<std::string>& out_ids, size_t& running_hits) const {
    if (cand_refs.empty()) return;
    const size_t nt = text_conjuncts.size();
    const uint64_t all_mask = AllMask(nt);
    std::vector<uint64_t> hit_mask(cand_refs.size(), 0ULL);
    if (Unscoped(text_conjuncts)) {
      MarkBatch(cand_refs, text_conjuncts, hit_mask);
    } else {
      std::vector<uint8_t> matched;
      for (size_t ti = 0; ti < nt; ti++) {
        MarkTerm(cand_refs, *text_conjuncts[ti], matched);
        uint64_t bit = 1ULL << ti;
        for (size_t i = 0; i < cand_refs.size(); i++) {
          if (matched[i]) hit_mask[i] |= bit;
        }
      }
    }

    for (size_t i = 0; i < cand_refs.size(); i++) {
      if (hit_mask[i] == all_mask) {
        if (running_hits >= offset && out_ids.size() < count) {
          out_ids.push_back(*cand_refs[i].doc_id);
        }
        running_hits++;
      }
    }
  }

  uint64_t DocumentFrequency(const QueryNode& node) const {
    uint64_t freq = 0;
    ForFields(node.field_name,
              [&](const FieldSpec&, const TextIndex& idx) { freq += idx.TermDocFreq(node.text_terms[0]); });
    return freq;
  }

  // Move the rarest term to the front. Keep the first one in case of ties.
  void SelectSeed(AndNodes& simple_texts) const {
    size_t best_i = 0;
    uint64_t best_df = std::numeric_limits<uint64_t>::max();
    for (size_t i = 0; i < simple_texts.size(); i++) {
      const QueryNode* st = simple_texts[i];
      auto df = DocumentFrequency(*st);
      if (df < best_df) {
        best_df = df;
        best_i = i;
      }
    }
    if (best_i != 0) std::swap(simple_texts[0], simple_texts[best_i]);
  }

  void PageText(AndNodes& simple_texts, size_t offset, size_t count, std::vector<std::string>& out_ids,
                size_t& total_hits_out) const {
    // Pure multi-term TEXT AND: pick smallest-DF term to drive disjoint per-field DocCandRef streams.
    SelectSeed(simple_texts);
    const QueryNode* seed_node = simple_texts[0];
    const std::string& seed_term = seed_node->text_terms[0];
    std::vector<const QueryNode*> rem_texts(simple_texts.begin() + 1, simple_texts.end());

    struct SeedField {
      const FieldSpec* fspec;
      const TextIndex* idx;
      uint64_t df;
    };
    std::vector<SeedField> seed_fields;

    ForFields(seed_node->field_name, [&](const FieldSpec& f, const TextIndex& idx) {
      seed_fields.push_back({&f, &idx, idx.TermDocFreq(seed_term)});
    });
    // Order largest DF first so deduplication checks smaller secondary fields against larger ones.
    std::sort(seed_fields.begin(), seed_fields.end(),
              [](const SeedField& a, const SeedField& b) { return a.df > b.df; });

    std::vector<DocCandRef> refs;
    std::vector<uint8_t> dup_mask;
    for (size_t fi = 0; fi < seed_fields.size(); fi++) {
      refs.clear();
      bool use_stem = Stem(*seed_fields[fi].fspec);
      seed_fields[fi].idx->CollectDocRefsForTerm(seed_term, use_stem, qopts.language, qopts.min_stem_len, refs);
      if (refs.empty()) continue;

      if (fi > 0) {
        dup_mask.assign(refs.size(), 0);
        for (size_t prev = 0; prev < fi; prev++) {
          bool prev_stem = Stem(*seed_fields[prev].fspec);
          seed_fields[prev].idx->MarkCandidatesMatchingTerm(refs, seed_term, prev_stem, qopts.language,
                                                            qopts.min_stem_len, dup_mask);
        }
        size_t w = 0;
        for (size_t i = 0; i < refs.size(); i++) {
          if (!dup_mask[i]) {
            if (w != i) refs[w] = refs[i];
            w++;
          }
        }
        refs.resize(w);
        if (refs.empty()) continue;
      }

      Append(refs, rem_texts, offset, count, out_ids, total_hits_out);
    }
  }
};

// Only borrow nodes for the duration of the enclosing AND. Preserve left to
// right order within each group, including the order of errors and distances.
struct CandidatePlan {
  AndNodes filters;
  AndNodes terms;
  AndNodes others;

  void Collect(const QueryNode& node, const TextCandidates& text, const SynonymMap* synonyms) {
    using Type = QueryNode::Type;
    if (node.type == Type::kAnd && node.children.size() == 2) {
      Collect(node.children[0], text, synonyms);
      Collect(node.children[1], text, synonyms);
    } else if (node.type == Type::kTagMatch || node.type == Type::kNumericRange || node.type == Type::kGeoFilter ||
               node.type == Type::kGeoShapeQuery || node.type == Type::kVectorRange) {
      filters.push_back(&node);
    } else if (SimpleTerm(node) && text.SupportsTerm(node, synonyms, false)) {
      terms.push_back(&node);
    } else {
      others.push_back(&node);
    }
  }

  bool Eligible() const { return !terms.empty() && (!filters.empty() || terms.size() >= 2); }

  bool CanSeedFromTag() const {
    return filters.size() == 1 && filters.front()->type == QueryNode::Type::kTagMatch && others.empty() &&
           terms.size() <= 64;
  }
};

template <class Hits>
DocIds SortedIds(const Hits& hits) {
  DocIds ids;
  ids.reserve(hits.size());
  for (const auto& hit : hits) ids.push_back(hit.doc_id);
  std::sort(ids.begin(), ids.end());
  return ids;
}

// One evaluator per query. Indices, options, error and optional distance
// output belong to the caller. Every recursive result owns its sorted IDs.
struct QueryEvaluator {
  using Type = QueryNode::Type;
  const IndexSpec& spec;
  const DocumentStore& doc_store;
  const TagFieldIndices& tag_indices;
  const NumericFieldIndices& numeric_indices;
  const TextFieldIndices& text_indices;
  const GeoFieldIndices& geo_indices;
  std::string& error_msg;
  const QueryOptions& qopts;
  const GeoShapeFieldIndices* geoshape_indices;
  const std::unordered_map<std::string, std::string>* params;
  const VectorFieldIndices* vector_indices;
  const SynonymMap* synonyms;
  TextCandidates text{spec, text_indices, qopts};

  // Filter at every recursion boundary. A child with only expired hits can
  // stop candidate evaluation before a later predicate reports an error.
  template <class Hits, class Key>
  void RemoveExpired(Hits& hits, Key key) const {
    if (!error_msg.empty() || hits.empty() || !doc_store.HasExpiringDocs()) return;
    const int64_t now = DocumentStore::CurrentEpochMs();
    std::erase_if(hits, [&](const auto& hit) { return doc_store.IsExpired(key(hit), now); });
  }

  bool TimedOut() const {
    if (qopts.deadline_ms <= 0 || QueryMonotonicMs() <= qopts.deadline_ms) return false;
    error_msg = "ERR query timeout";
    return true;
  }

  DocIds Evaluate(const QueryNode& node) const {
    auto ids = EvaluateQueryImpl(node);
    RemoveExpired(ids, std::identity{});
    return ids;
  }

  DocIds EvaluateQueryImpl(const QueryNode& node) const {
    gemini_search::ScopedQueryDeadline scoped_dl(qopts.deadline_ms);
    if (TimedOut()) return {};
    switch (node.type) {
      case Type::kMatchAll:
      case Type::kOptional:
        return doc_store.AllIds();
      case Type::kTagMatch:
        return Tag(node);
      case Type::kNumericRange:
        return Numeric(node);
      case Type::kTextMatch:
        return Text(node);
      case Type::kGeoFilter:
        return Geo(node);
      case Type::kGeoShapeQuery:
        return Shape(node);
      case Type::kVectorRange:
        return VectorRange(node);
      case Type::kIsMissing:
        return Missing(node);
      case Type::kIsEmpty:
        return Empty(node);
      case Type::kAnd:
        return And(node);
      case Type::kOr:
        return Or(node);
      case Type::kNot:
        return Not(node);
    }
    error_msg = "ERR internal: unknown query node type";
    return {};
  }

  DocIds Tag(const QueryNode& node) const {
    const auto* field = RequireField(spec, node, error_msg, FieldType::kTag);
    if (!field) return {};
    const auto* idx = tag_indices.Get(node.field_name);
    if (!idx) return {};
    return idx->LookupOr(node.tag_values, field->case_sensitive);
  }

  DocIds Numeric(const QueryNode& node) const {
    if (!RequireField(spec, node, error_msg, FieldType::kNumeric)) return {};
    const auto* idx = numeric_indices.Get(node.field_name);
    if (!idx) return {};
    return idx->RangeQuery(node.range_min, node.min_exclusive, node.range_max, node.max_exclusive);
  }

  DocIds LookupTerm(const FieldSpec& field, const TextIndex& idx, const std::string& term,
                    const TextTermModifier& mod) const {
    if (mod.is_infix) return idx.InfixLookup(term, qopts.max_expansions);
    if (mod.is_suffix) return idx.SuffixLookup(term, qopts.max_expansions);
    if (mod.is_prefix) return idx.PrefixLookup(term, qopts.max_expansions);
    if (mod.fuzzy_dist > 0) return idx.FuzzyLookup(term, mod.fuzzy_dist, qopts.max_expansions);
    const bool stem = text.Stem(field);
    auto lookup = [&](const std::string& t) {
      return stem ? idx.StemLookup(t, qopts.language, qopts.min_stem_len) : idx.Lookup(t);
    };
    auto ids = lookup(term);
    if (synonyms && qopts.stem) {
      for (const auto& syn : synonyms->Expand(term)) {
        auto matches = lookup(syn);
        if (!matches.empty()) ids = SetUnion(ids, matches);
      }
    }
    if (!field.phonetic.empty() && qopts.stem) {
      auto matches = idx.PhoneticLookup(term);
      if (!matches.empty()) ids = SetUnion(ids, matches);
    }
    return ids;
  }

  DocIds Text(const QueryNode& node) const {
    if (!node.field_name.empty() && !RequireField(spec, node, error_msg, FieldType::kText)) return {};
    DocIds ids;
    auto merge = [&](DocIds matches) {
      if (ids.empty())
        ids = std::move(matches);
      else if (!matches.empty())
        ids = SetUnion(ids, matches);
    };
    text.ForFields(node.field_name, [&](const FieldSpec& field, const TextIndex& idx) {
      if (node.is_phrase) {
        merge(idx.PhraseLookup(node.text_terms, 0, true));
        return;
      }
      TextTermModifier plain;
      for (size_t i = 0; i < node.text_terms.size(); ++i) {
        const auto& mod = i < node.text_term_mods.size() ? node.text_term_mods[i] : plain;
        merge(LookupTerm(field, idx, node.text_terms[i], mod));
      }
    });
    return ids;
  }

  DocIds Geo(const QueryNode& node) const {
    if (!RequireField(spec, node, error_msg, FieldType::kGeo)) return {};
    const auto* idx = geo_indices.Get(node.field_name);
    if (!idx) return {};
    double radius_m = node.geo_radius * GeoUnitToMeters(node.geo_unit);
    return SortedIds(idx->RadiusQuery(node.geo_lon, node.geo_lat, radius_m));
  }

  DocIds Shape(const QueryNode& node) const {
    if (!RequireField(spec, node, error_msg, FieldType::kGeoShape) || !geoshape_indices) return {};
    const auto* idx = geoshape_indices->Get(node.field_name);
    if (!idx) return {};
    if (!params || node.geoshape_param_name.empty()) {
      error_msg = "ERR GEOSHAPE query requires $param";
      return {};
    }
    auto pit = params->find(node.geoshape_param_name);
    if (pit == params->end()) {
      error_msg = "ERR GEOSHAPE param not found";
      return {};
    }
    GeoShape query_shape;
    if (!ParseWkt(pit->second, query_shape)) {
      error_msg = "ERR invalid WKT in GEOSHAPE param";
      return {};
    }
    return idx->Query(node.geoshape_op, query_shape);
  }

  DocIds VectorRange(const QueryNode& node) const {
    const auto* fspec = RequireField(spec, node, error_msg, FieldType::kVector);
    if (!fspec || !vector_indices) return {};
    const auto* vidx = vector_indices->Get(node.field_name);
    if (!vidx) return {};
    if (!params || node.vec_param_name.empty()) {
      error_msg = "ERR VECTOR_RANGE requires $param";
      return {};
    }
    auto pit = params->find(node.vec_param_name);
    if (pit == params->end()) {
      error_msg = "ERR VECTOR_RANGE param not found";
      return {};
    }
    std::vector<float> qvec;
    if (!DecodeVectorBlob(pit->second, fspec->vector_params.dim, fspec->vector_params.data_type, qvec)) {
      error_msg = "ERR query vector dimension mismatch";
      return {};
    }
    auto hits = vidx->RangeQuery(qvec.data(), static_cast<float>(node.vec_radius));
    auto* distances = qopts.range_distances;
    if (distances && distances->alias.empty() && !node.vec_score_alias.empty()) {
      distances->alias = node.vec_score_alias;
      distances->values.reserve(hits.size());
      for (const auto& hit : hits) distances->values.emplace(hit.doc_id, hit.score);
    }
    return SortedIds(hits);
  }

  DocIds Missing(const QueryNode& node) const {
    const auto* fspec = RequireField(spec, node, error_msg);
    if (!fspec) return {};
    if (!fspec->index_missing) {
      error_msg = "ERR field is not indexed with INDEXMISSING";
      return {};
    }
    // Keyspace documents omit raw vectors. Their index is authoritative
    // for valid values and is maintained on replacement, expiry and load.
    const auto* vectors =
        fspec->type == FieldType::kVector && vector_indices ? vector_indices->Get(node.field_name) : nullptr;
    DocIds ids;
    for (const auto& doc_id : doc_store.AllIds()) {
      const auto* doc = doc_store.Get(doc_id);
      if (doc && !doc->fields.count(node.field_name) && !(vectors && vectors->Contains(doc_id))) {
        ids.push_back(doc_id);
      }
    }
    return ids;
  }

  DocIds Empty(const QueryNode& node) const {
    const auto* fspec = RequireField(spec, node, error_msg);
    if (!fspec) return {};
    if (!fspec->index_empty) {
      error_msg = "ERR field is not indexed with INDEXEMPTY";
      return {};
    }
    DocIds ids;
    for (const auto& id : doc_store.AllIds()) {
      const auto* doc = doc_store.Get(id);
      if (!doc) continue;
      auto it = doc->fields.find(node.field_name);
      if (it != doc->fields.end() && it->second.empty()) ids.push_back(id);
    }
    return ids;
  }

  const FieldSpec* SingleTextField(const std::string& name) const {
    if (!name.empty()) {
      const auto* f = spec.FindField(name);
      return f && f->type == FieldType::kText ? f : nullptr;
    }
    const FieldSpec* single = nullptr;
    for (const auto& f : spec.fields) {
      if (!text.Selected(f)) continue;
      if (single) return nullptr;
      single = &f;
    }
    return single;
  }

  // No value means expansion or multiple fields require the general plan.
  // An engaged empty result is a completed lookup with no hits.
  std::optional<DocIds> TryPostingIntersection(const std::string& field_name,
                                               const std::vector<std::string>& terms) const {
    const auto* field = SingleTextField(field_name);
    if (!field || !field->phonetic.empty()) return std::nullopt;
    const auto* idx = text_indices.Get(field->name);
    if (!idx) return DocIds{};
    bool stem = text.Stem(*field);
    for (const auto& term : terms) {
      if (qopts.stem && synonyms && !synonyms->Expand(term).empty()) return std::nullopt;
      if (stem && term.size() >= qopts.min_stem_len && idx->HasStemExpansion(term, qopts.language)) return std::nullopt;
    }
    if (qopts.has_slop || qopts.inorder) return idx->PhraseLookup(terms, EffectiveSlop(qopts), qopts.inorder);
    return idx->LookupAnd(terms);
  }

  // A filter miss ends the query before later nodes can emit errors or
  // record vector distances. Evaluate non-indexable predicates last.
  DocIds IntersectFilters(const AndNodes& filters, const AndNodes& others = {}) const {
    DocIds ids;
    for (const auto* group : {&filters, &others}) {
      for (const auto* child : *group) {
        auto next = Evaluate(*child);
        if (!error_msg.empty() || next.empty()) return {};
        if (ids.empty()) {
          ids = std::move(next);
        } else {
          ids = SetIntersect(ids, next);
          if (ids.empty()) return {};
        }
      }
    }
    return ids;
  }

  DocIds EvaluateCandidates(CandidatePlan& plan) const {
    DocIds ids;
    if (plan.CanSeedFromTag()) {
      auto refs = TagCandidates(*plan.filters.front(), {}, spec, tag_indices, numeric_indices, error_msg);
      size_t hits = 0;
      text.Append(refs, plan.terms, 0, refs.size(), ids, hits);
      std::sort(ids.begin(), ids.end());
      return ids;
    }

    size_t first = 0;
    if (plan.filters.empty() && plan.others.empty()) {
      text.SelectSeed(plan.terms);
      ids = Evaluate(*plan.terms.front());
      first = 1;
    } else {
      ids = IntersectFilters(plan.filters, plan.others);
    }
    if (!error_msg.empty() || ids.empty()) return {};
    text.Filter(ids, TermSpan(plan.terms).subspan(first));
    return ids;
  }

  // Stream TAG postings without allocating a full numeric result. When
  // both operands are invalid the TAG error takes priority in either order.
  DocIds TagRange(const QueryNode& tag, const QueryNode& range) const {
    const auto* field = RequireField(spec, tag, error_msg, FieldType::kTag);
    if (!field || !RequireField(spec, range, error_msg, FieldType::kNumeric)) return {};
    const auto* tags = tag_indices.Get(tag.field_name);
    const auto* numbers = numeric_indices.Get(range.field_name);
    if (!tags || !numbers) return {};
    DocIds ids;
    tags->ForEachDocOr(tag.tag_values, field->case_sensitive, [&](const std::string& id) {
      if (MatchesRange(*numbers, range, id)) ids.push_back(id);
    });
    std::sort(ids.begin(), ids.end());
    return ids;
  }

  DocIds FilterRange(const QueryNode& range, const QueryNode& other) const {
    if (other.type == Type::kTagMatch) return TagRange(other, range);
    if (!RequireField(spec, range, error_msg, FieldType::kNumeric)) return {};
    auto ids = Evaluate(other);
    if (!error_msg.empty() || ids.empty()) return {};
    return ApplyRange(range, std::move(ids));
  }

  // The caller has validated the field. Consume owned candidates in ID order.
  DocIds ApplyRange(const QueryNode& range, DocIds ids) const {
    const auto* numbers = numeric_indices.Get(range.field_name);
    if (!numbers) return {};
    std::erase_if(ids, [&](const auto& id) { return !MatchesRange(*numbers, range, id); });
    return ids;
  }

  DocIds And(const QueryNode& node) const {
    if (node.children.size() != 2) {
      error_msg = "ERR internal: AND requires 2 children";
      return {};
    }
    std::string field;
    bool has_field = false;
    std::vector<std::string> terms;
    const bool same_field = CollectSimpleAndTerms(node, field, has_field, terms) && terms.size() >= 2;
    if (same_field) {
      if (auto hits = TryPostingIntersection(field, terms)) return std::move(*hits);
    }
    const bool proximity = qopts.has_slop || qopts.inorder;
    if (!proximity) {
      CandidatePlan plan;
      plan.Collect(node, text, synonyms);
      if (plan.Eligible()) return EvaluateCandidates(plan);
    }

    const auto& lhs = node.children[0];
    const auto& rhs = node.children[1];
    if ((lhs.type == Type::kNumericRange) != (rhs.type == Type::kNumericRange))
      return lhs.type == Type::kNumericRange ? FilterRange(lhs, rhs) : FilterRange(rhs, lhs);

    auto left = Evaluate(lhs);
    if (!error_msg.empty()) return {};
    auto right = Evaluate(rhs);
    if (!error_msg.empty()) return {};
    auto ids = SetIntersect(left, right);
    if (proximity && same_field && !ids.empty())
      return SetIntersect(ids, LookupProximityMatches(field, terms, spec, text_indices, qopts));
    return ids;
  }

  DocIds Or(const QueryNode& node) const {
    if (node.children.size() != 2) {
      error_msg = "ERR internal: OR requires 2 children";
      return {};
    }
    auto left = Evaluate(node.children[0]);
    if (!error_msg.empty()) return {};
    auto right = Evaluate(node.children[1]);
    if (!error_msg.empty()) return {};
    return SetUnion(left, right);
  }

  DocIds Not(const QueryNode& node) const {
    if (node.children.size() != 1) {
      error_msg = "ERR internal: NOT requires 1 child";
      return {};
    }
    auto all = doc_store.AllIds();
    auto child = Evaluate(node.children.front());
    if (!error_msg.empty()) return {};
    return SetDifference(all, child);
  }
};
}  // namespace

std::vector<std::string> EvaluateQuery(
    const QueryNode& node, const IndexSpec& spec,
    const DocumentStore& doc_store, const TagFieldIndices& tag_indices,
    const NumericFieldIndices& numeric_indices,
    const TextFieldIndices& text_indices,
    const GeoFieldIndices& geo_indices, std::string& error_msg,
    const QueryOptions& qopts,
    const GeoShapeFieldIndices* geoshape_indices,
    const std::unordered_map<std::string, std::string>* params,
    const VectorFieldIndices* vector_indices,
    const SynonymMap* synonyms) {
  QueryEvaluator evaluator{spec,      doc_store, tag_indices,      numeric_indices, text_indices,   geo_indices,
                           error_msg, qopts,     geoshape_indices, params,          vector_indices, synonyms};
  return evaluator.Evaluate(node);
}

bool IsFastSyncAndQuery(const QueryNode& root, bool require_tag_filter) {
  AndPlan plan;
  return root.type == QueryNode::Type::kAnd && plan.Collect(root) && plan.Eligible(require_tag_filter);
}
bool TryEvaluateFastAndLimit(const QueryNode& node, const IndexSpec& spec, const DocumentStore& doc_store,
                             const TagFieldIndices& tag_indices, const NumericFieldIndices& numeric_indices,
                             const TextFieldIndices& text_indices, const QueryOptions& qopts,
                             const SynonymMap* synonyms, size_t offset, size_t count, std::vector<std::string>& out_ids,
                             size_t& total_hits_out, std::string& error_msg) {
  if (node.type != QueryNode::Type::kAnd || qopts.has_slop || qopts.inorder || doc_store.HasExpiringDocs()) {
    return false;
  }
  if (qopts.deadline_ms > 0 && QueryMonotonicMs() > qopts.deadline_ms) {
    error_msg = "ERR query timeout";
    return true;
  }

  AndPlan plan;
  if (!plan.Collect(node) || !plan.Eligible(false)) return false;
  TextCandidates matcher{spec, text_indices, qopts};
  if (!matcher.CanMatch(plan.terms, synonyms)) return false;
  out_ids.clear();
  out_ids.reserve(std::min<size_t>(count, 1024));
  total_hits_out = 0;

  if (plan.tag) {
    auto refs = TagCandidates(*plan.tag, plan.numbers, spec, tag_indices, numeric_indices, error_msg);
    matcher.Append(refs, plan.terms, offset, count, out_ids, total_hits_out);
  } else {
    matcher.PageText(plan.terms, offset, count, out_ids, total_hits_out);
  }
  return true;
}

// =============================================================
// Score-aware query evaluation (for WITHSCORES)
// =============================================================

namespace {
using Scores = std::vector<ScoredResult>;
using ScoreMap = std::unordered_map<std::string, double>;
using TextHits = std::vector<TextSearchResult>;

const GlobalBm25Stats* GlobalStats(const QueryOptions& options, const std::string& field) {
  if (!options.global_bm25_stats) return nullptr;
  auto it = options.global_bm25_stats->find(field);
  return it == options.global_bm25_stats->end() ? nullptr : &it->second;
}

Scores UnitScores(DocIds ids) {
  Scores out;
  out.reserve(ids.size());
  for (auto& id : ids) out.push_back({std::move(id), 1.0});
  return out;
}

void SortById(Scores& hits) {
  std::sort(hits.begin(), hits.end(), [](const auto& a, const auto& b) { return a.doc_id < b.doc_id; });
}

Scores SortedScores(const ScoreMap& scores) {
  Scores out;
  out.reserve(scores.size());
  for (const auto& [id, score] : scores) out.push_back({id, score});
  SortById(out);
  return out;
}

Scores ScoredIntersect(const Scores& left, const Scores& right) {
  ScoreMap by_id;
  for (const auto& hit : right) by_id[hit.doc_id] = hit.score;
  Scores out;
  for (const auto& hit : left) {
    auto it = by_id.find(hit.doc_id);
    if (it != by_id.end()) out.push_back({hit.doc_id, hit.score + it->second});
  }
  SortById(out);
  return out;
}

Scores ScoredUnion(const Scores& left, const Scores& right) {
  ScoreMap merged;
  for (const auto& hit : left) merged[hit.doc_id] += hit.score;
  for (const auto& hit : right) merged[hit.doc_id] += hit.score;
  return SortedScores(merged);
}

// Alternatives for one word compete before applying field weight. They do
// not add to the score when several spellings match the same document.
void KeepBest(ScoreMap& best, const TextHits& hits) {
  for (const auto& hit : hits) {
    auto& score = best[hit.doc_id];
    score = std::max(score, hit.score);
  }
}

struct TextScorer {
  const TextCandidates& text;
  const SynonymMap* synonyms;

  TextHits SearchTerm(const FieldSpec& field, const TextIndex& index, const std::string& term,
                      const TextTermModifier& mod, const GlobalBm25Stats* stats) const {
    const auto& opts = text.qopts;
    if (mod.is_infix) return index.InfixSearch(term, opts.max_expansions, stats);
    if (mod.is_suffix) return index.SuffixSearch(term, opts.max_expansions, stats);
    if (mod.is_prefix) return index.PrefixSearch(term, opts.max_expansions, stats);
    if (mod.fuzzy_dist > 0) return index.FuzzySearch(term, mod.fuzzy_dist, opts.max_expansions, stats);

    const bool stem = text.Stem(field);
    auto search = [&](const std::string& word) {
      return stem ? index.StemSearch(word, opts.language, opts.min_stem_len, stats) : index.Search({word}, stats);
    };
    auto hits = search(term);
    if (!opts.stem) return hits;
    auto alternatives = synonyms ? synonyms->Expand(term) : std::vector<std::string>{};
    if (alternatives.empty() && field.phonetic.empty()) return hits;

    ScoreMap best;
    KeepBest(best, hits);
    for (const auto& alternative : alternatives) KeepBest(best, search(alternative));
    if (!field.phonetic.empty()) {
      auto phonetic = index.PhoneticSearch(term, stats);
      if (alternatives.empty() && phonetic.empty()) return hits;
      KeepBest(best, phonetic);
    }
    hits.clear();
    hits.reserve(best.size());
    for (const auto& [id, score] : best) hits.push_back({id, score});
    return hits;
  }

  void Accumulate(ScoreMap& scores, const TextHits& hits, double weight) const {
    const auto scorer = text.qopts.scorer;
    for (const auto& hit : hits) {
      double contribution = scorer == ScorerType::kDocScore ? 1.0 : hit.score * weight;
      auto& score = scores[hit.doc_id];
      if (scorer == ScorerType::kDismax)
        score = std::max(score, contribution);
      else
        score += contribution;
    }
  }

  // An explicitly scoped phrase returns the index's original phrase score,
  // including for DOCSCORE. Unscoped phrases participate in field weighting.
  Scores ScopedPhrase(const QueryNode& node) const {
    const auto* idx = text.text_indices.Get(node.field_name);
    if (!idx) return {};
    auto hits = idx->PhraseSearch(node.text_terms, 0, true, GlobalStats(text.qopts, node.field_name));
    Scores out;
    out.reserve(hits.size());
    for (auto& hit : hits) out.push_back({std::move(hit.doc_id), hit.score});
    SortById(out);
    return out;
  }

  Scores Evaluate(const QueryNode& node, std::string& error) const {
    if (!node.field_name.empty()) {
      if (!RequireField(text.spec, node, error, FieldType::kText)) return {};
      if (node.is_phrase) return ScopedPhrase(node);
    }
    ScoreMap scores;
    text.ForFields(node.field_name, [&](const FieldSpec& field, const TextIndex& index) {
      const auto* stats = GlobalStats(text.qopts, field.name);
      if (node.is_phrase) {
        Accumulate(scores, index.PhraseSearch(node.text_terms, 0, true, stats), field.weight);
        return;
      }
      TextTermModifier plain;
      for (size_t i = 0; i < node.text_terms.size(); ++i) {
        const auto& mod = i < node.text_term_mods.size() ? node.text_term_mods[i] : plain;
        Accumulate(scores, SearchTerm(field, index, node.text_terms[i], mod, stats), field.weight);
      }
    });
    return SortedScores(scores);
  }
};

// Scored AND only optimizes complete conjunctions. Keep numeric filters
// separate for pushdown, and preserve the original order within each group.
struct ScoredAndPlan {
  AndNodes filters;
  AndNodes numbers;
  AndNodes terms;

  bool Collect(const QueryNode& node) {
    using Type = QueryNode::Type;
    if (node.type == Type::kAnd && node.children.size() == 2)
      return Collect(node.children[0]) && Collect(node.children[1]);
    if (SimpleTerm(node))
      terms.push_back(&node);
    else if (node.type == Type::kNumericRange)
      numbers.push_back(&node);
    else if (node.type == Type::kTagMatch || node.type == Type::kGeoFilter || node.type == Type::kGeoShapeQuery)
      filters.push_back(&node);
    else
      return false;
    return true;
  }

  size_t FilterCount() const { return filters.size() + numbers.size(); }

  bool Build(const QueryNode& node, const QueryEvaluator& query) {
    const auto& opts = query.qopts;
    if (opts.has_slop || opts.inorder || (query.synonyms && query.synonyms->Size() != 0)) return false;
    if (opts.scorer != ScorerType::kBm25 && opts.scorer != ScorerType::kDismax) return false;
    if (!Collect(node) || terms.empty() || (FilterCount() == 0 && terms.size() < 2)) return false;
    return query.text.CanMatch(terms, nullptr);
  }

  bool BatchTag() const {
    return filters.size() == 1 && filters.front()->type == QueryNode::Type::kTagMatch && terms.size() <= 64 &&
           TextCandidates::Unscoped(terms);
  }
};

Scores ScoreTagConjunction(const TextCandidates& matcher, const AndNodes& simple_texts,
                           const std::vector<DocCandRef>& cand_refs, size_t filter_count) {
  const auto& qopts = matcher.qopts;
  const bool is_dismax = qopts.scorer == ScorerType::kDismax;
  const size_t nt = simple_texts.size();
  const uint64_t all_mask = TextCandidates::AllMask(nt);
  auto batch_terms = TextCandidates::BatchTerms(simple_texts);

  std::vector<uint64_t> hit_mask(cand_refs.size(), 0ULL);
  std::vector<double> total_scores(cand_refs.size(), static_cast<double>(filter_count));
  std::vector<double> term_dismax;
  if (is_dismax) term_dismax.assign(cand_refs.size() * nt, 0.0);

  matcher.ForFields({}, [&](const FieldSpec& f, const TextIndex& idx) {
    idx.ScoreCandidatesForMultiTerms(cand_refs, batch_terms, matcher.Stem(f), qopts.language, qopts.min_stem_len,
                                     f.weight, is_dismax, GlobalStats(qopts, f.name), hit_mask, total_scores,
                                     is_dismax ? &term_dismax : nullptr);
  });
  Scores out;
  for (size_t i = 0; i < cand_refs.size(); i++) {
    if (hit_mask[i] == all_mask) {
      double sc = total_scores[i];
      if (is_dismax) {
        for (size_t ti = 0; ti < nt; ti++) sc += term_dismax[i * nt + ti];
      }
      out.push_back({*cand_refs[i].doc_id, sc});
    }
  }
  return out;
}

// IDs and totals have identical positions. Remove misses and add each
// term's contribution together to keep the remaining scores aligned.
struct ScoredCandidates {
  DocIds ids;
  std::vector<double> totals;

  void Seed(Scores hits) {
    ids.reserve(hits.size());
    totals.reserve(hits.size());
    for (auto& hit : hits) {
      ids.push_back(std::move(hit.doc_id));
      totals.push_back(hit.score);
    }
  }

  void Retain(const std::vector<uint8_t>& matched, const std::vector<double>& scores) {
    size_t kept = 0;
    for (size_t i = 0; i < ids.size(); ++i) {
      if (!matched[i]) continue;
      if (kept != i) ids[kept] = std::move(ids[i]);
      totals[kept] = totals[i] + scores[i];
      ++kept;
    }
    ids.resize(kept);
    totals.resize(kept);
  }

  Scores Finish(const TextCandidates& text, TermSpan terms) && {
    const auto& opts = text.qopts;
    std::vector<double> scores;
    std::vector<uint8_t> matched;
    for (const auto* term : terms) {
      matched.assign(ids.size(), 0);
      scores.assign(ids.size(), 0.0);
      text.ForFields(term->field_name, [&](const FieldSpec& field, const TextIndex& index) {
        index.ScoreCandidatesForTerm(ids, term->text_terms.front(), text.Stem(field), opts.language, opts.min_stem_len,
                                     field.weight, opts.scorer == ScorerType::kDismax, GlobalStats(opts, field.name),
                                     scores, matched);
      });
      Retain(matched, scores);
      if (ids.empty()) return {};
    }

    Scores out;
    out.reserve(ids.size());
    for (size_t i = 0; i < ids.size(); ++i) out.push_back({std::move(ids[i]), totals[i]});
    return out;
  }
};

// Borrow the same evaluator for the entire tree, including unscored
// predicates. The caller owns output parameters. Failed nodes return no hits.
struct ScoredEvaluator {
  using Type = QueryNode::Type;
  const QueryEvaluator& query;

  Scores Evaluate(const QueryNode& node) const {
    Scores hits = EvaluateQueryScoredImpl(node);
    query.RemoveExpired(hits, [](const auto& hit) -> const std::string& { return hit.doc_id; });
    return hits;
  }

  Scores EvaluateQueryScoredImpl(const QueryNode& node) const {
    gemini_search::ScopedQueryDeadline scoped_dl(query.qopts.deadline_ms);
    if (query.TimedOut()) return {};
    switch (node.type) {
      case Type::kMatchAll:
        return UnitScores(query.doc_store.AllIds());
      case Type::kTextMatch:
        return TextScorer{query.text, query.synonyms}.Evaluate(node, query.error_msg);
      case Type::kOptional:
      case Type::kNot:
        return Unary(node);
      case Type::kAnd:
      case Type::kOr:
        return Binary(node);
      case Type::kTagMatch:
      case Type::kNumericRange:
      case Type::kGeoFilter:
      case Type::kGeoShapeQuery:
      case Type::kVectorRange:
      case Type::kIsMissing:
      case Type::kIsEmpty: {
        auto ids = query.Evaluate(node);
        if (!query.error_msg.empty()) return {};
        return UnitScores(std::move(ids));
      }
    }
    query.error_msg = "ERR internal: unknown query node type";
    return {};
  }

  Scores Unary(const QueryNode& node) const {
    const bool optional = node.type == Type::kOptional;
    if (node.children.size() != 1) {
      query.error_msg = optional ? "ERR internal: OPTIONAL requires 1 child" : "ERR internal: NOT requires 1 child";
      return {};
    }
    // NOT snapshots the universe before the child deadline check.
    DocIds all;
    if (!optional) all = query.doc_store.AllIds();
    auto child = Evaluate(node.children.front());
    if (!query.error_msg.empty()) return {};
    if (optional) all = query.doc_store.AllIds();
    ScoreMap matches;
    for (const auto& hit : child) matches[hit.doc_id] = hit.score;
    Scores out;
    out.reserve(all.size());
    for (auto& id : all) {
      auto it = matches.find(id);
      if (optional) {
        out.push_back({std::move(id), it == matches.end() ? 0.0 : it->second});
      } else if (it == matches.end()) {
        out.push_back({std::move(id), 1.0});
      }
    }
    return out;
  }

  DocIds FilterCandidates(const ScoredAndPlan& plan) const {
    auto ids = query.IntersectFilters(plan.filters);
    if (!plan.filters.empty() && ids.empty()) return {};
    for (const auto* range : plan.numbers) {
      if (!RequireField(query.spec, *range, query.error_msg, FieldType::kNumeric)) return {};
      ids = ids.empty() ? query.Evaluate(*range) : query.ApplyRange(*range, std::move(ids));
      if (!query.error_msg.empty() || ids.empty()) return {};
    }
    return ids;
  }

  Scores ScorePlan(const ScoredAndPlan& plan) const {
    if (plan.BatchTag()) {
      auto refs = TagCandidates(*plan.filters.front(), plan.numbers, query.spec, query.tag_indices,
                                query.numeric_indices, query.error_msg);
      if (refs.empty()) return {};
      return ScoreTagConjunction(query.text, plan.terms, refs, plan.FilterCount());
    }

    TermSpan terms = plan.terms;
    ScoredCandidates candidates;
    if (plan.FilterCount() == 0) {
      // Seed from the first term to preserve floating-point addition order.
      candidates.Seed(Evaluate(*terms.front()));
      terms = terms.subspan(1);
    } else {
      candidates.ids = FilterCandidates(plan);
      candidates.totals.assign(candidates.ids.size(), static_cast<double>(plan.FilterCount()));
    }
    if (!query.error_msg.empty() || candidates.ids.empty()) return {};
    return std::move(candidates).Finish(query.text, terms);
  }

  void ApplyProximity(const QueryNode& node, Scores& hits) const {
    if (hits.empty() || !(query.qopts.has_slop || query.qopts.inorder)) return;
    std::string field;
    bool has_field = false;
    std::vector<std::string> terms;
    if (!CollectSimpleAndTerms(node, field, has_field, terms) || terms.size() < 2) return;
    auto ids = LookupProximityMatches(field, terms, query.spec, query.text_indices, query.qopts);
    std::unordered_set<std::string> nearby(ids.begin(), ids.end());
    std::erase_if(hits, [&](const auto& hit) { return !nearby.contains(hit.doc_id); });
  }

  Scores Binary(const QueryNode& node) const {
    const bool conjunction = node.type == Type::kAnd;
    if (node.children.size() != 2) {
      query.error_msg = conjunction ? "ERR internal: AND requires 2 children" : "ERR internal: OR requires 2 children";
      return {};
    }
    if (conjunction) {
      ScoredAndPlan plan;
      if (plan.Build(node, query)) return ScorePlan(plan);
    }
    auto left = Evaluate(node.children[0]);
    if (!query.error_msg.empty()) return {};
    auto right = Evaluate(node.children[1]);
    if (!query.error_msg.empty()) return {};
    if (!conjunction) return ScoredUnion(left, right);
    auto hits = ScoredIntersect(left, right);
    ApplyProximity(node, hits);
    return hits;
  }
};
}  // namespace

std::vector<ScoredResult> EvaluateQueryScored(
    const QueryNode& node, const IndexSpec& spec,
    const DocumentStore& doc_store, const TagFieldIndices& tag_indices,
    const NumericFieldIndices& numeric_indices,
    const TextFieldIndices& text_indices,
    const GeoFieldIndices& geo_indices, std::string& error_msg,
    const QueryOptions& qopts,
    const GeoShapeFieldIndices* geoshape_indices,
    const std::unordered_map<std::string, std::string>* params,
    const VectorFieldIndices* vector_indices,
    const SynonymMap* synonyms) {
  QueryEvaluator evaluator{spec,      doc_store, tag_indices,      numeric_indices, text_indices,   geo_indices,
                           error_msg, qopts,     geoshape_indices, params,          vector_indices, synonyms};
  return ScoredEvaluator{evaluator}.Evaluate(node);
}

std::vector<LocalFieldBm25Stats> CollectQueryTermStats(
    const QueryNode& node, const IndexSpec& spec, const TextFieldIndices& text_indices,
    const QueryOptions& qopts, const SynonymMap* synonyms) {
  std::unordered_map<std::string, std::unordered_set<std::string>> field_terms;
  std::unordered_set<std::string> infield_set(qopts.infields.begin(), qopts.infields.end());

  auto CollectField = [&](const FieldSpec& fspec, const QueryNode& qn) {
    const auto* idx = text_indices.Get(fspec.name);
    auto& tset = field_terms[fspec.name];
    if (!idx) return;
    if (qn.is_phrase) {
      for (const auto& t : qn.text_terms) tset.insert(t);
      return;
    }
    TextTermModifier default_mod;
    for (size_t i = 0; i < qn.text_terms.size(); i++) {
      const auto& term = qn.text_terms[i];
      const auto& mod = (i < qn.text_term_mods.size()) ? qn.text_term_mods[i] : default_mod;
      if (mod.is_infix) {
        for (const auto& t : idx->ExpandInfixTerms(term, qopts.max_expansions)) tset.insert(t);
      } else if (mod.is_suffix) {
        for (const auto& t : idx->ExpandSuffixTerms(term, qopts.max_expansions)) tset.insert(t);
      } else if (mod.is_prefix) {
        for (const auto& t : idx->ExpandPrefixTerms(term, qopts.max_expansions)) tset.insert(t);
      } else if (mod.fuzzy_dist > 0) {
        for (const auto& t : idx->ExpandFuzzyTerms(term, mod.fuzzy_dist, qopts.max_expansions)) {
          tset.insert(t);
        }
      } else {
        auto ExpandOne = [&](const std::string& t) {
          if (qopts.stem && !fspec.nostem && IsSupportedStemLanguage(qopts.language)) {
            for (const auto& et : idx->ExpandStemTerms(t, qopts.language, qopts.min_stem_len)) {
              tset.insert(et);
            }
          } else {
            tset.insert(t);
          }
        };
        ExpandOne(term);
        if (synonyms && qopts.stem) {
          for (const auto& syn : synonyms->Expand(term)) ExpandOne(syn);
        }
        if (!fspec.phonetic.empty() && qopts.stem) {
          for (const auto& pt : idx->ExpandPhoneticTerms(term)) tset.insert(pt);
        }
      }
    }
  };

  auto Walk = [&](auto& self, const QueryNode& cur) -> void {
    if (cur.type == QueryNode::Type::kTextMatch) {
      if (!cur.field_name.empty()) {
        const auto* fspec = spec.FindField(cur.field_name);
        if (fspec && fspec->type == FieldType::kText) {
          CollectField(*fspec, cur);
        }
      } else {
        for (const auto& f : spec.fields) {
          if (f.type != FieldType::kText) continue;
          if (!infield_set.empty() && infield_set.find(f.name) == infield_set.end()) continue;
          CollectField(f, cur);
        }
      }
      return;
    }
    for (const auto& ch : cur.children) self(self, ch);
  };

  Walk(Walk, node);

  std::vector<LocalFieldBm25Stats> result;
  result.reserve(field_terms.size());
  for (const auto& [fname, terms] : field_terms) {
    LocalFieldBm25Stats st;
    st.field_name = fname;
    if (const auto* idx = text_indices.Get(fname)) {
      st.live_docs = static_cast<uint64_t>(idx->NumDocs());
      st.total_doc_len = idx->TotalDocLen();
      for (const auto& t : terms) {
        uint64_t df = idx->TermDocFreq(t);
        if (df > 0) st.term_df[t] = df;
      }
    }
    result.push_back(std::move(st));
  }
  std::sort(result.begin(), result.end(),
            [](const LocalFieldBm25Stats& a, const LocalFieldBm25Stats& b) {
              return a.field_name < b.field_name;
            });
  return result;
}

// =============================================================
// Recursive descent parser
// =============================================================

static bool ParseNumericBound(const std::string& token, double& value,
                              bool& exclusive) {
  std::string s = token;
  exclusive = false;
  if (!s.empty() && s[0] == '(') {
    exclusive = true;
    s = s.substr(1);
  }
  if (s == "inf" || s == "+inf") {
    value = std::numeric_limits<double>::infinity();
    return true;
  }
  if (s == "-inf") {
    value = -std::numeric_limits<double>::infinity();
    return true;
  }
  char* endptr = nullptr;
  value = std::strtod(s.c_str(), &endptr);
  return endptr != s.c_str() && *endptr == '\0' && !std::isnan(value);
}

struct Parser {
  static constexpr int kMaxDepth = 64;
  const std::string& input;
  size_t pos = 0;
  std::string& error_msg;
  bool nostopwords = false;
  int dialect = 2;
  int depth = 0;
  size_t joins = 0;

  // Shared across groups and token expansion. Binary trees are also walked
  // during evaluation, explain, copying and destruction.
  bool AllowJoin() {
    if (++joins <= 127) return true;
    error_msg = "ERR query exceeds maximum of 128 terms";
    return false;
  }
  const std::unordered_set<std::string>* custom_dict = nullptr;
  const std::unordered_map<std::string, std::string>* params = nullptr;
  const QuerySchema* schema;

  Parser(const std::string& s, std::string& err, const QueryOptions& opts)
      : input(s),
        error_msg(err),
        nostopwords(opts.nostopwords),
        dialect(opts.dialect),
        custom_dict(opts.custom_dict),
        params(opts.params),
        schema(opts.schema.get()) {}

  bool ResolveParam(const std::string& tok, std::string& resolved) {
    if (tok.size() >= 2 && tok[0] == '$') {
      if (!params) {
        error_msg = "ERR query param not found";
        return false;
      }
      auto it = params->find(tok.substr(1));
      if (it == params->end()) {
        error_msg = "ERR query param not found";
        return false;
      }
      resolved = it->second;
      return true;
    }
    resolved = tok;
    return true;
  }

  char Peek() const {
    if (pos >= input.size()) return '\0';
    return input[pos];
  }

  void SkipSpaces() {
    while (pos < input.size() && (input[pos] == ' ' || input[pos] == '\t')) {
      pos++;
    }
  }

  // Find matching closing bracket/brace, respecting nesting
  size_t FindClosing(char open, char close, size_t start) const {
    int depth = 1;
    for (size_t i = start; i < input.size(); i++) {
      if (input[i] == open) depth++;
      if (input[i] == close) {
        depth--;
        if (depth == 0) return i;
      }
    }
    return std::string::npos;
  }

  // Detect and strip prefix/fuzzy/optional modifiers from a raw token.
  // Returns the cleaned base term and fills the modifier.
  static std::string StripModifiers(const std::string& raw, TextTermModifier& mod) {
    std::string s = raw;
    mod = {};

    // Optional: leading ~
    if (!s.empty() && s[0] == '~') {
      mod.is_optional = true;
      s = s.substr(1);
    }

    // Fuzzy: wrapped in % pairs (1-3 deep)
    int pct = 0;
    while (s.size() >= 2 && s[0] == '%' && s.back() == '%') {
      pct++;
      s = s.substr(1, s.size() - 2);
      if (pct >= 3) break;
    }
    if (pct > 0) mod.fuzzy_dist = pct;

    // Wildcards: *infix*, *suffix, prefix*
    bool lead_star = (!s.empty() && s.front() == '*');
    bool trail_star = (s.size() >= 2 && s.back() == '*');
    if (lead_star && trail_star) {
      mod.is_infix = true;
      s = s.substr(1, s.size() - 2);
    } else if (lead_star) {
      mod.is_suffix = true;
      s = s.substr(1);
    } else if (!s.empty() && s.back() == '*') {
      mod.is_prefix = true;
      s.pop_back();
    }

    // Lowercase the base
    for (auto& c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return s;
  }

  // Parse a text body (possibly multi-word) into terms with modifiers.
  // Used for @field:(term1 %term2% hel*) and bare terms.
  bool ParseTextTermsWithModifiers(const std::string& body,
                                    std::vector<std::string>& terms,
                                    std::vector<TextTermModifier>& mods) {
    terms.clear();
    mods.clear();
    bool removed_stopword = false;
    size_t i = 0;
    while (i < body.size()) {
      while (i < body.size() && (body[i] == ' ' || body[i] == '\t')) i++;
      if (i >= body.size()) break;
      size_t start = i;
      while (i < body.size() && body[i] != ' ' && body[i] != '\t') i++;
      std::string raw = body.substr(start, i - start);
      TextTermModifier mod;
      std::string base = StripModifiers(raw, mod);
      if (base.empty()) continue;
      if (!mod.is_prefix && !mod.is_suffix && !mod.is_infix &&
          !mod.fuzzy_dist && !mod.is_optional) {
        // Plain term: apply stop word filter unless nostopwords
        auto filtered = (custom_dict && !custom_dict->empty())
                            ? TextIndex::TokenizeWithDict(base, *custom_dict, false)
                            : TextIndex::TokenizeRaw(base);
        for (auto& t : filtered) {
          if (!nostopwords && (schema && schema->custom ? schema->stopwords.count(t) : TextIndex::IsStopword(t))) {
            removed_stopword = true;
            continue;
          }
          terms.push_back(std::move(t));
          mods.push_back(mod);
        }
      } else {
        // Modified term: don't filter (prefix/fuzzy/optional always kept)
        terms.push_back(std::move(base));
        mods.push_back(mod);
      }
    }
    return removed_stopword && terms.empty();
  }

  // Parse a @field:{...} or @field:[...] leaf, starting at '@'
  bool ParseFieldExpr(QueryNode& out) {
    if (Peek() != '@') {
      error_msg = "ERR syntax error: expected @";
      return false;
    }
    pos++;

    size_t field_start = pos;
    while (pos < input.size() && input[pos] != ':') {
      pos++;
    }
    if (pos >= input.size() || input[pos] != ':') {
      error_msg = "ERR syntax error: expected : after field name";
      return false;
    }
    std::string field_name = input.substr(field_start, pos - field_start);
    if (field_name.empty()) {
      error_msg = "ERR syntax error: empty field name";
      return false;
    }
    pos++;  // skip ':'

    if (pos >= input.size()) {
      error_msg = "ERR syntax error: unexpected end after :";
      return false;
    }

    if (input[pos] == '{') {
      // TAG match
      size_t close = FindClosing('{', '}', pos + 1);
      if (close == std::string::npos) {
        error_msg = "ERR syntax error: expected closing }";
        return false;
      }
      std::string body = input.substr(pos + 1, close - pos - 1);
      pos = close + 1;

      if (body.empty()) {
        error_msg = "ERR syntax error: empty tag value";
        return false;
      }
      if (body.back() == '|') {
        error_msg = "ERR syntax error: trailing | in tag value list";
        return false;
      }

      std::vector<std::string> values;
      size_t vp = 0;
      while (vp < body.size()) {
        size_t pipe = body.find('|', vp);
        if (pipe == std::string::npos) pipe = body.size();
        std::string val = body.substr(vp, pipe - vp);
        if (val.empty()) {
          error_msg = "ERR syntax error: empty tag value in OR list";
          return false;
        }
        size_t ts = val.find_first_not_of(" \t");
        size_t te = val.find_last_not_of(" \t");
        if (ts != std::string::npos && val[ts] == '$') {
          std::string param_tok = val.substr(ts, te - ts + 1);
          std::string resolved;
          if (!ResolveParam(param_tok, resolved)) return false;
          val = std::move(resolved);
        }
        values.push_back(std::move(val));
        vp = pipe + 1;
      }

      out.type = QueryNode::Type::kTagMatch;
      out.field_name = std::move(field_name);
      out.tag_values = std::move(values);
      return true;
    }

    if (input[pos] == '[') {
      // Numeric range or GEO filter
      size_t close = FindClosing('[', ']', pos + 1);
      if (close == std::string::npos) {
        error_msg = "ERR syntax error: expected closing ]";
        return false;
      }
      std::string body = input.substr(pos + 1, close - pos - 1);
      pos = close + 1;

      if (body.empty()) {
        error_msg = "ERR syntax error: empty range expression";
        return false;
      }

      // Tokenize by spaces to distinguish numeric (2 tokens) from geo (4 tokens)
      std::vector<std::string> tokens;
      {
        size_t ti = 0;
        while (ti < body.size()) {
          while (ti < body.size() && body[ti] == ' ') ti++;
          if (ti >= body.size()) break;
          size_t ts = ti;
          while (ti < body.size() && body[ti] != ' ') ti++;
          tokens.push_back(body.substr(ts, ti - ts));
        }
      }

      if (tokens.size() == 4) {
        // GEO filter: @field:[lon lat radius unit]
        std::string t0, t1, t2, t3;
        if (!ResolveParam(tokens[0], t0) || !ResolveParam(tokens[1], t1) ||
            !ResolveParam(tokens[2], t2) || !ResolveParam(tokens[3], t3)) {
          return false;
        }
        char* ep1 = nullptr;
        char* ep2 = nullptr;
        char* ep3 = nullptr;
        double lon = std::strtod(t0.c_str(), &ep1);
        double lat = std::strtod(t1.c_str(), &ep2);
        double radius = std::strtod(t2.c_str(), &ep3);
        GeoUnit unit;
        if (*ep1 != '\0' || *ep2 != '\0' || *ep3 != '\0' ||
            std::isnan(lon) || std::isnan(lat) || std::isnan(radius) ||
            radius < 0 || !ParseGeoUnit(t3, unit)) {
          error_msg = "ERR syntax error: expected [lon lat radius m|km|mi|ft]";
          return false;
        }
        out.type = QueryNode::Type::kGeoFilter;
        out.field_name = std::move(field_name);
        out.geo_lon = lon;
        out.geo_lat = lat;
        out.geo_radius = radius;
        out.geo_unit = unit;
        return true;
      }

      if (tokens.size() == 3) {
        std::string op_upper = tokens[0];
        for (auto& c : op_upper) c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
        if (op_upper == "VECTOR_RANGE" && !tokens[2].empty() && tokens[2][0] == '$') {
          std::string rad_str;
          if (!ResolveParam(tokens[1], rad_str)) return false;
          char* ep = nullptr;
          double radius = std::strtod(rad_str.c_str(), &ep);
          if (*ep != '\0' || std::isnan(radius) || radius < 0) {
            error_msg = "ERR syntax error: VECTOR_RANGE radius must be a non-negative number";
            return false;
          }
          out.type = QueryNode::Type::kVectorRange;
          out.field_name = std::move(field_name);
          out.vec_radius = radius;
          out.vec_param_name = tokens[2].substr(1);
          // Optional =>{$YIELD_DISTANCE_AS: alias}
          size_t save_pos = pos;
          SkipSpaces();
          if (pos + 2 < input.size() && input[pos] == '=' && input[pos + 1] == '>') {
            size_t p2 = pos + 2;
            while (p2 < input.size() && (input[p2] == ' ' || input[p2] == '\t')) p2++;
            if (p2 < input.size() && input[p2] == '{') {
              size_t c2 = FindClosing('{', '}', p2 + 1);
              if (c2 != std::string::npos) {
                std::string attrs = input.substr(p2 + 1, c2 - p2 - 1);
                size_t colon = attrs.find(':');
                if (colon != std::string::npos) {
                  std::string k = attrs.substr(0, colon);
                  std::string v = attrs.substr(colon + 1);
                  auto Trim = [](std::string& s) {
                    size_t a = s.find_first_not_of(" \t");
                    if (a == std::string::npos) { s.clear(); return; }
                    size_t b = s.find_last_not_of(" \t");
                    s = s.substr(a, b - a + 1);
                  };
                  Trim(k);
                  Trim(v);
                  std::string ku = k;
                  for (auto& ch : ku) ch = static_cast<char>(std::toupper(static_cast<unsigned char>(ch)));
                  if (ku == "$YIELD_DISTANCE_AS" && !v.empty()) {
                    out.vec_score_alias = v;
                  }
                }
                pos = c2 + 1;
              } else {
                pos = save_pos;
              }
            } else {
              pos = save_pos;
            }
          } else {
            pos = save_pos;
          }
          return true;
        }
      }

      if (tokens.size() == 2) {
        // Check for GEOSHAPE query: @field:[WITHIN|CONTAINS|INTERSECTS|DISJOINT $param]
        std::string op_upper = tokens[0];
        for (auto& c : op_upper) c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
        if ((op_upper == "WITHIN" || op_upper == "CONTAINS" ||
             op_upper == "INTERSECTS" || op_upper == "DISJOINT") &&
            !tokens[1].empty() && tokens[1][0] == '$') {
          GeoShapeOp gs_op;
          if (op_upper == "WITHIN") gs_op = GeoShapeOp::kWithin;
          else if (op_upper == "CONTAINS") gs_op = GeoShapeOp::kContains;
          else if (op_upper == "INTERSECTS") gs_op = GeoShapeOp::kIntersects;
          else gs_op = GeoShapeOp::kDisjoint;
          out.type = QueryNode::Type::kGeoShapeQuery;
          out.field_name = std::move(field_name);
          out.geoshape_op = gs_op;
          out.geoshape_param_name = tokens[1].substr(1);
          return true;
        }
      }

      if (tokens.size() != 2) {
        error_msg = "ERR syntax error: expected numeric range [min max] or geo filter [lon lat radius unit]";
        return false;
      }

      // Numeric range (2 tokens), supporting $param and ($param
      auto ResolveNumericTok = [&](const std::string& tok, std::string& resolved) -> bool {
        if (tok.size() >= 3 && tok[0] == '(' && tok[1] == '$') {
          std::string inner;
          if (!ResolveParam(tok.substr(1), inner)) return false;
          resolved = "(" + inner;
          return true;
        }
        return ResolveParam(tok, resolved);
      };
      std::string min_tok, max_tok;
      if (!ResolveNumericTok(tokens[0], min_tok) || !ResolveNumericTok(tokens[1], max_tok)) {
        return false;
      }
      double min_val, max_val;
      bool min_excl, max_excl;
      if (!ParseNumericBound(min_tok, min_val, min_excl)) {
        error_msg = "ERR syntax error: invalid numeric min value";
        return false;
      }
      if (!ParseNumericBound(max_tok, max_val, max_excl)) {
        error_msg = "ERR syntax error: invalid numeric max value";
        return false;
      }

      out.type = QueryNode::Type::kNumericRange;
      out.field_name = std::move(field_name);
      out.range_min = min_val;
      out.range_max = max_val;
      out.min_exclusive = min_excl;
      out.max_exclusive = max_excl;
      return true;
    }

    // TEXT phrase match: @field:"phrase"
    if (input[pos] == '"') {
      pos++;
      size_t start = pos;
      while (pos < input.size() && input[pos] != '"') pos++;
      if (pos >= input.size()) {
        error_msg = "ERR syntax error: unclosed quote";
        return false;
      }
      std::string body = input.substr(start, pos - start);
      pos++;
      auto terms = (custom_dict && !custom_dict->empty())
                       ? TextIndex::TokenizeWithDict(body, *custom_dict, false)
                       : TextIndex::TokenizeRaw(body);
      if (terms.empty()) {
        error_msg = "ERR syntax error: empty phrase";
        return false;
      }
      out.type = QueryNode::Type::kTextMatch;
      out.field_name = std::move(field_name);
      out.text_terms = std::move(terms);
      out.is_phrase = true;
      return true;
    }

    // TEXT match: @field:(expr) — parse full boolean expression and scope unscoped text leaves to field_name
    if (input[pos] == '(') {
      pos++;  // skip '('
      SkipSpaces();
      if (Peek() == ')') {
        error_msg = "ERR syntax error: empty text query";
        return false;
      }
      depth++;
      bool ok = ParseOr(out);
      depth--;
      if (!ok) return false;
      SkipSpaces();
      if (Peek() != ')') {
        error_msg = "ERR syntax error: expected closing )";
        return false;
      }
      pos++;  // skip ')'
      auto ApplyFieldScope = [&](auto& self, QueryNode& node) -> void {
        if (node.type == QueryNode::Type::kTextMatch && node.field_name.empty()) {
          node.field_name = field_name;
        }
        for (auto& ch : node.children) {
          self(self, ch);
        }
      };
      ApplyFieldScope(ApplyFieldScope, out);
      return true;
    }

    {
      size_t term_start = pos;
      while (pos < input.size() && input[pos] != ' ' && input[pos] != '\t' &&
             input[pos] != ')' && input[pos] != '|' && input[pos] != '=' &&
             input[pos] != '\0') {
        pos++;
      }
      if (pos == term_start) {
        error_msg = "ERR syntax error: expected {, [, or text term after field:";
        return false;
      }
      std::string raw = input.substr(term_start, pos - term_start);
      if (!ResolveParam(raw, raw)) return false;
      std::vector<std::string> terms;
      std::vector<TextTermModifier> mods;
      out.stopword_only = ParseTextTermsWithModifiers(raw, terms, mods);
      if (terms.size() <= 1) {
        out.type = QueryNode::Type::kTextMatch;
        out.field_name = std::move(field_name);
        out.text_terms = std::move(terms);
        out.text_term_mods = std::move(mods);
        return true;
      }
      QueryNode acc;
      acc.type = QueryNode::Type::kTextMatch;
      acc.field_name = field_name;
      acc.text_terms = {std::move(terms[0])};
      acc.text_term_mods = {mods[0]};
      for (size_t ti = 1; ti < terms.size(); ti++) {
        QueryNode rhs;
        rhs.type = QueryNode::Type::kTextMatch;
        rhs.field_name = field_name;
        rhs.text_terms = {std::move(terms[ti])};
        rhs.text_term_mods = {mods[ti]};
        if (!AllowJoin()) return false;
        QueryNode combined;
        combined.type = QueryNode::Type::kAnd;
        combined.children.push_back(std::move(acc));
        combined.children.push_back(std::move(rhs));
        acc = std::move(combined);
      }
      out = std::move(acc);
      return true;
    }
  }

  // Primary: '(' expr ')', '*', '@field:...'
  bool ParsePrimary(QueryNode& out) {
    if (depth >= kMaxDepth) {
      error_msg = "ERR query exceeds maximum nesting depth";
      return false;
    }
    SkipSpaces();
    if (Peek() == '(') {
      pos++;
      depth++;
      bool ok = ParseOr(out);
      depth--;
      if (!ok) return false;
      SkipSpaces();
      if (Peek() != ')') {
        error_msg = "ERR syntax error: expected closing )";
        return false;
      }
      pos++;
      return true;
    }
    if (Peek() == '*' && (pos + 1 >= input.size() || input[pos + 1] == ' ' ||
                          input[pos + 1] == '\t' || input[pos + 1] == ')' ||
                          input[pos + 1] == '|' || input[pos + 1] == '=')) {
      pos++;
      out.type = QueryNode::Type::kMatchAll;
      return true;
    }
    if (Peek() == '@') {
      return ParseFieldExpr(out);
    }
    // Quoted phrase: "hello world"
    if (Peek() == '"') {
      pos++;
      size_t start = pos;
      while (pos < input.size() && input[pos] != '"') pos++;
      if (pos >= input.size()) {
        error_msg = "ERR syntax error: unclosed quote";
        return false;
      }
      std::string body = input.substr(start, pos - start);
      pos++;
      auto terms = (custom_dict && !custom_dict->empty())
                       ? TextIndex::TokenizeWithDict(body, *custom_dict, false)
                       : TextIndex::TokenizeRaw(body);
      if (terms.empty()) {
        error_msg = "ERR syntax error: empty phrase";
        return false;
      }
      out.type = QueryNode::Type::kTextMatch;
      out.field_name = "";
      out.text_terms = std::move(terms);
      out.is_phrase = true;
      return true;
    }
    // Predicate functions: ismissing(@field), isempty(@field)
    if (std::isalpha(static_cast<unsigned char>(Peek()))) {
      size_t fn_start = pos;
      size_t p = pos;
      while (p < input.size() && std::isalpha(static_cast<unsigned char>(input[p]))) p++;
      if (p < input.size() && input[p] == '(') {
        std::string fn = input.substr(fn_start, p - fn_start);
        for (auto& c : fn) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        if (fn == "ismissing" || fn == "isempty") {
          size_t close = FindClosing('(', ')', p + 1);
          if (close == std::string::npos) {
            error_msg = "ERR syntax error: expected closing )";
            return false;
          }
          std::string arg = input.substr(p + 1, close - p - 1);
          size_t a = arg.find_first_not_of(" \t");
          size_t b = arg.find_last_not_of(" \t");
          if (a == std::string::npos || arg[a] != '@' || b <= a) {
            error_msg = "ERR syntax error: " + fn + " requires @field";
            return false;
          }
          std::string fname = arg.substr(a + 1, b - a);
          pos = close + 1;
          out.type = (fn == "ismissing") ? QueryNode::Type::kIsMissing
                                         : QueryNode::Type::kIsEmpty;
          out.field_name = std::move(fname);
          return true;
        }
      }
    }
    // Bare term (including $param, prefix hel*, suffix *ing, infix *earc*, fuzzy %hello%, UTF-8 CJK)
    if (std::isalnum(static_cast<unsigned char>(Peek())) || Peek() == '%' ||
        Peek() == '*' || Peek() == '$' || static_cast<unsigned char>(Peek()) >= 0x80) {
      size_t term_start = pos;
      while (pos < input.size() && input[pos] != ' ' && input[pos] != '\t' &&
             input[pos] != ')' && input[pos] != '|' && input[pos] != '=' &&
             input[pos] != '\0') {
        pos++;
      }
      std::string raw = input.substr(term_start, pos - term_start);
      if (!ResolveParam(raw, raw)) return false;
      std::vector<std::string> terms;
      std::vector<TextTermModifier> mods;
      out.stopword_only = ParseTextTermsWithModifiers(raw, terms, mods);
      if (terms.size() <= 1) {
        out.type = QueryNode::Type::kTextMatch;
        out.field_name = "";
        out.text_terms = std::move(terms);
        out.text_term_mods = std::move(mods);
        return true;
      }
      // Multiple tokens produced from a single bare token (e.g. CJK bigrams): AND them
      QueryNode acc;
      acc.type = QueryNode::Type::kTextMatch;
      acc.field_name = "";
      acc.text_terms = {std::move(terms[0])};
      acc.text_term_mods = {mods[0]};
      for (size_t ti = 1; ti < terms.size(); ti++) {
        QueryNode rhs;
        rhs.type = QueryNode::Type::kTextMatch;
        rhs.field_name = "";
        rhs.text_terms = {std::move(terms[ti])};
        rhs.text_term_mods = {mods[ti]};
        if (!AllowJoin()) return false;
        QueryNode combined;
        combined.type = QueryNode::Type::kAnd;
        combined.children.push_back(std::move(acc));
        combined.children.push_back(std::move(rhs));
        acc = std::move(combined);
      }
      out = std::move(acc);
      return true;
    }
    error_msg = "ERR syntax error: expected @, *, (, or term";
    return false;
  }

  // Unary: '-' unary | '~' unary | primary
  bool ParseUnary(QueryNode& out) {
    if (depth >= kMaxDepth) {
      error_msg = "ERR query exceeds maximum nesting depth";
      return false;
    }
    SkipSpaces();
    if (Peek() == '-') {
      pos++;
      QueryNode child;
      depth++;
      // Dialect 1: negation applies to the entire following AND clause (-a b => -(a AND b)).
      // Dialect 2+: negation binds tightly to the next unary atom (-a b => (-a) AND b).
      bool ok = (dialect == 1) ? ParseAnd(child) : ParseUnary(child);
      depth--;
      if (!ok) return false;
      out.type = QueryNode::Type::kNot;
      out.children.push_back(std::move(child));
      return true;
    }
    if (Peek() == '~') {
      pos++;
      QueryNode child;
      if (!ParsePrimary(child)) return false;
      out.type = QueryNode::Type::kOptional;
      out.children.push_back(std::move(child));
      return true;
    }
    return ParsePrimary(out);
  }

  // And: unary (space unary)*
  // Implicit AND: two expressions separated by space (no explicit operator)
  bool ParseAnd(QueryNode& out) {
    if (!ParseUnary(out)) return false;

    while (true) {
      SkipSpaces();
      char c = Peek();
      // Stop at OR operator, closing paren, end of input, or KNN arrow
      if (c == '|' || c == ')' || c == '\0') break;
      // Check for '=>' (KNN suffix) — stop AND parsing
      if (c == '=' && pos + 1 < input.size() && input[pos + 1] == '>') break;

      QueryNode right;
      if (!ParseUnary(right)) return false;

      // A filtered term contributes no constraint. Keep one empty leaf
      // when the entire clause consists of stopwords, so it matches nothing.
      // The evaluator will never see a discarded field-scoped term.
      const auto& removed = right.stopword_only ? right : out;
      if (removed.stopword_only && schema && !removed.field_name.empty()) {
        auto field = schema->fields.find(removed.field_name);
        if (field == schema->fields.end() || field->second != FieldType::kText) {
          error_msg = field == schema->fields.end() ? "ERR query field not in schema"
                                                    : "ERR field is not a TEXT field";
          return false;
        }
      }
      if (right.stopword_only) continue;
      if (out.stopword_only) {
        out = std::move(right);
        continue;
      }
      if (!AllowJoin()) return false;
      QueryNode combined;
      combined.type = QueryNode::Type::kAnd;
      combined.children.push_back(std::move(out));
      combined.children.push_back(std::move(right));
      out = std::move(combined);
    }
    return true;
  }

  // Or: and ('|' and)*
  bool ParseOr(QueryNode& out) {
    if (!ParseAnd(out)) return false;

    while (true) {
      SkipSpaces();
      if (Peek() != '|') break;
      pos++;  // skip '|'

      QueryNode right;
      if (!ParseAnd(right)) return false;

      if (!AllowJoin()) return false;
      QueryNode combined;
      combined.type = QueryNode::Type::kOr;
      combined.children.push_back(std::move(out));
      combined.children.push_back(std::move(right));
      out = std::move(combined);
    }
    return true;
  }
};

// Parse KNN suffix: [KNN k @field $param]
static bool ParseKnnSuffix(const std::string& knn_str, ParsedQuery& out,
                           std::string& error_msg) {
  std::string s = knn_str;
  // Trim
  size_t ks = s.find_first_not_of(" \t");
  if (ks != std::string::npos) s = s.substr(ks);
  size_t ke = s.find_last_not_of(" \t");
  if (ke != std::string::npos) s = s.substr(0, ke + 1);

  if (s.empty() || s.front() != '[' || s.back() != ']') {
    error_msg = "ERR syntax error: KNN clause must be [KNN k @field $param]";
    return false;
  }
  std::string body = s.substr(1, s.size() - 2);

  std::vector<std::string> tokens;
  size_t tp = 0;
  while (tp < body.size()) {
    size_t sp = body.find(' ', tp);
    if (sp == std::string::npos) sp = body.size();
    if (sp > tp) tokens.push_back(body.substr(tp, sp - tp));
    tp = sp + 1;
  }

  if (tokens.size() < 4 || (tokens[0] != "KNN" && tokens[0] != "knn")) {
    error_msg = "ERR syntax error: expected [KNN k @field $param]";
    return false;
  }

  size_t k_val = 0;
  const char* end = tokens[1].data() + tokens[1].size();
  const auto [ptr, ec] = std::from_chars(tokens[1].data(), end, k_val);
  if (ec != std::errc{} || ptr != end || k_val == 0) {
    error_msg = "ERR syntax error: KNN k must be a positive integer";
    return false;
  }

  if (tokens[2].empty() || tokens[2][0] != '@') {
    error_msg = "ERR syntax error: KNN field must start with @";
    return false;
  }
  std::string knn_field = tokens[2].substr(1);
  if (knn_field.empty()) {
    error_msg = "ERR syntax error: empty KNN field name";
    return false;
  }

  if (tokens[3].empty() || tokens[3][0] != '$') {
    error_msg = "ERR syntax error: KNN param must start with $";
    return false;
  }
  std::string knn_param = tokens[3].substr(1);
  if (knn_param.empty()) {
    error_msg = "ERR syntax error: empty KNN param name";
    return false;
  }

  size_t ef_runtime = 0;
  size_t oversample = 0;
  std::string score_alias;
  for (size_t ti = 4; ti < tokens.size(); ) {
    std::string kw = tokens[ti];
    for (auto& ch : kw) ch = static_cast<char>(std::toupper(static_cast<unsigned char>(ch)));
    if (kw == "EF_RUNTIME" && ti + 1 < tokens.size()) {
      char* ep = nullptr;
      long ef = std::strtol(tokens[ti + 1].c_str(), &ep, 10);
      if (*ep != '\0' || ef <= 0) {
        error_msg = "ERR syntax error: EF_RUNTIME must be a positive integer";
        return false;
      }
      ef_runtime = static_cast<size_t>(ef);
      ti += 2;
    } else if (kw == "OVERSAMPLE" && ti + 1 < tokens.size()) {
      char* ep = nullptr;
      long os = std::strtol(tokens[ti + 1].c_str(), &ep, 10);
      if (*ep != '\0' || os <= 0 || os > 1024) {
        error_msg = "ERR syntax error: OVERSAMPLE must be a positive integer (<= 1024)";
        return false;
      }
      oversample = static_cast<size_t>(os);
      ti += 2;
    } else if (kw == "AS" && ti + 1 < tokens.size()) {
      score_alias = tokens[ti + 1];
      ti += 2;
    } else {
      error_msg = "ERR syntax error: unexpected token in KNN clause";
      return false;
    }
  }

  out.has_knn = true;
  out.knn_k = k_val;
  out.knn_field = std::move(knn_field);
  out.knn_param_name = std::move(knn_param);
  out.knn_ef_runtime = ef_runtime;
  out.knn_oversample = oversample;
  out.knn_score_alias = std::move(score_alias);
  return true;
}

bool ParseQuery(const std::string& input, ParsedQuery& out,
                std::string& error_msg, const QueryOptions& qopts) {
  // Trim
  size_t start = input.find_first_not_of(" \t\r\n");
  if (start == std::string::npos) {
    error_msg = "ERR empty query";
    return false;
  }
  size_t end = input.find_last_not_of(" \t\r\n");
  std::string trimmed = input.substr(start, end - start + 1);

  // Check for =>[KNN ...] suffix (distinguish from =>{$YIELD_DISTANCE_AS:...})
  size_t arrow = std::string::npos;
  for (size_t search_pos = 0; ; ) {
    size_t found = trimmed.find("=>", search_pos);
    if (found == std::string::npos) break;
    size_t after = trimmed.find_first_not_of(" \t", found + 2);
    if (after != std::string::npos && trimmed[after] == '[') {
      arrow = found;
      break;
    }
    search_pos = found + 2;
  }
  if (arrow != std::string::npos) {
    std::string filter_part = trimmed.substr(0, arrow);
    std::string knn_part = trimmed.substr(arrow + 2);

    if (!ParseKnnSuffix(knn_part, out, error_msg)) return false;

    if (out.knn_k > qopts.max_knn_k) {
      error_msg = "ERR KNN k exceeds MAXSEARCHRESULTS";
      return false;
    }

    // Parse filter part as query tree
    size_t fs = filter_part.find_first_not_of(" \t");
    if (fs == std::string::npos) {
      error_msg = "ERR syntax error: empty pre-filter before =>";
      return false;
    }
    size_t fe = filter_part.find_last_not_of(" \t");
    filter_part = filter_part.substr(fs, fe - fs + 1);

    Parser parser(filter_part, error_msg, qopts);
    if (!parser.ParseOr(out.root)) return false;
    parser.SkipSpaces();
    if (parser.pos != filter_part.size()) {
      error_msg = "ERR syntax error: unexpected input after query";
      return false;
    }
    return true;
  }

  // No KNN — parse as regular query tree
  Parser parser(trimmed, error_msg, qopts);
  if (!parser.ParseOr(out.root)) return false;
  parser.SkipSpaces();
  if (parser.pos != trimmed.size()) {
    error_msg = "ERR syntax error: unexpected input after query";
    return false;
  }
  return true;
}
