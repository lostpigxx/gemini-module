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

static bool CollectSimpleAndTerms(const QueryNode& node, std::string& field_name,
                                  bool& has_field, std::vector<std::string>& terms) {
  if (node.type == QueryNode::Type::kAnd) {
    if (node.children.size() != 2) return false;
    return CollectSimpleAndTerms(node.children[0], field_name, has_field, terms) &&
           CollectSimpleAndTerms(node.children[1], field_name, has_field, terms);
  }
  if (node.type != QueryNode::Type::kTextMatch || node.is_phrase ||
      node.text_terms.size() != 1) {
    return false;
  }
  if (!node.text_term_mods.empty()) {
    const auto& m = node.text_term_mods[0];
    if (m.is_prefix || m.is_suffix || m.is_infix || m.fuzzy_dist > 0 || m.is_optional) {
      return false;
    }
  }
  if (!has_field) {
    field_name = node.field_name;
    has_field = true;
  } else if (field_name != node.field_name) {
    return false;
  }
  terms.push_back(node.text_terms[0]);
  return true;
}

static std::vector<std::string> LookupProximityMatches(
    const std::string& field_name, const std::vector<std::string>& terms,
    const IndexSpec& spec, const TextFieldIndices& text_indices,
    const QueryOptions& qopts) {
  int eff_slop = qopts.has_slop ? qopts.slop : (std::numeric_limits<int>::max() / 2);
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

// =============================================================
// Query evaluation
// =============================================================

static std::vector<std::string> EvaluateQueryImpl(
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
  gemini_search::ScopedQueryDeadline scoped_dl(qopts.deadline_ms);
  if (qopts.deadline_ms > 0 && QueryMonotonicMs() > qopts.deadline_ms) {
    error_msg = "ERR query timeout";
    return {};
  }
  switch (node.type) {
    case QueryNode::Type::kMatchAll:
      return doc_store.AllIds();

    case QueryNode::Type::kTagMatch: {
      const auto* fspec = spec.FindField(node.field_name);
      if (!fspec) {
        error_msg = "ERR query field not in schema";
        return {};
      }
      if (fspec->type != FieldType::kTag) {
        error_msg = "ERR field is not a TAG field";
        return {};
      }
      const auto* idx = tag_indices.Get(node.field_name);
      if (!idx) return {};
      return idx->LookupOr(node.tag_values, fspec->case_sensitive);
    }

    case QueryNode::Type::kNumericRange: {
      const auto* fspec = spec.FindField(node.field_name);
      if (!fspec) {
        error_msg = "ERR query field not in schema";
        return {};
      }
      if (fspec->type != FieldType::kNumeric) {
        error_msg = "ERR field is not a NUMERIC field";
        return {};
      }
      const auto* idx = numeric_indices.Get(node.field_name);
      if (!idx) return {};
      return idx->RangeQuery(node.range_min, node.min_exclusive,
                              node.range_max, node.max_exclusive);
    }

    case QueryNode::Type::kTextMatch: {
      auto LookupWithMod = [&qopts, synonyms](const TextIndex* idx, const std::string& term,
                                     const TextTermModifier& mod,
                                     bool nostem, bool phonetic) -> std::vector<std::string> {
        if (mod.is_infix) return idx->InfixLookup(term, qopts.max_expansions);
        if (mod.is_suffix) return idx->SuffixLookup(term, qopts.max_expansions);
        if (mod.is_prefix) return idx->PrefixLookup(term, qopts.max_expansions);
        if (mod.fuzzy_dist > 0) return idx->FuzzyLookup(term, mod.fuzzy_dist, qopts.max_expansions);
        auto LookupOne = [&](const std::string& t) {
          return (qopts.stem && !nostem && IsSupportedStemLanguage(qopts.language))
                     ? idx->StemLookup(t, qopts.language, qopts.min_stem_len)
                     : idx->Lookup(t);
        };
        std::vector<std::string> base = LookupOne(term);
        if (synonyms && qopts.stem) {
          for (const auto& syn : synonyms->Expand(term)) {
            auto sids = LookupOne(syn);
            if (!sids.empty()) base = SetUnion(base, sids);
          }
        }
        if (phonetic && qopts.stem) {
          auto ph = idx->PhoneticLookup(term);
          if (!ph.empty()) base = SetUnion(base, ph);
        }
        return base;
      };

      TextTermModifier default_mod;
      if (!node.field_name.empty()) {
        const auto* fspec = spec.FindField(node.field_name);
        if (!fspec) {
          error_msg = "ERR query field not in schema";
          return {};
        }
        if (fspec->type != FieldType::kText) {
          error_msg = "ERR field is not a TEXT field";
          return {};
        }
        const auto* idx = text_indices.Get(node.field_name);
        if (!idx) return {};
        if (node.is_phrase) {
          return idx->PhraseLookup(node.text_terms, 0, true);
        }
        if (node.text_terms.size() == 1) {
          const auto& mod = node.text_term_mods.empty() ? default_mod : node.text_term_mods[0];
          return LookupWithMod(idx, node.text_terms[0], mod, fspec->nostem,
                               !fspec->phonetic.empty());
        }
        std::vector<std::string> acc;
        for (size_t i = 0; i < node.text_terms.size(); i++) {
          const auto& mod = (i < node.text_term_mods.size()) ? node.text_term_mods[i] : default_mod;
          auto ids = LookupWithMod(idx, node.text_terms[i], mod, fspec->nostem,
                                   !fspec->phonetic.empty());
          acc = acc.empty() ? std::move(ids) : SetUnion(acc, ids);
        }
        return acc;
      }
      std::vector<std::string> acc;
      std::unordered_set<std::string> infield_set(qopts.infields.begin(), qopts.infields.end());
      for (auto& f : spec.fields) {
        if (f.type != FieldType::kText) continue;
        if (!infield_set.empty() && infield_set.find(f.name) == infield_set.end()) continue;
        const auto* idx = text_indices.Get(f.name);
        if (!idx) continue;
        if (node.is_phrase) {
          auto ids = idx->PhraseLookup(node.text_terms, 0, true);
          acc = acc.empty() ? std::move(ids) : SetUnion(acc, ids);
        } else {
          for (size_t i = 0; i < node.text_terms.size(); i++) {
            const auto& mod = (i < node.text_term_mods.size()) ? node.text_term_mods[i] : default_mod;
            auto ids = LookupWithMod(idx, node.text_terms[i], mod, f.nostem,
                                     !f.phonetic.empty());
            acc = acc.empty() ? std::move(ids) : SetUnion(acc, ids);
          }
        }
      }
      return acc;
    }

    case QueryNode::Type::kGeoFilter: {
      const auto* fspec = spec.FindField(node.field_name);
      if (!fspec) {
        error_msg = "ERR query field not in schema";
        return {};
      }
      if (fspec->type != FieldType::kGeo) {
        error_msg = "ERR field is not a GEO field";
        return {};
      }
      const auto* idx = geo_indices.Get(node.field_name);
      if (!idx) return {};
      double radius_m = node.geo_radius * GeoUnitToMeters(node.geo_unit);
      auto geo_results = idx->RadiusQuery(node.geo_lon, node.geo_lat, radius_m);
      std::vector<std::string> ids;
      ids.reserve(geo_results.size());
      for (auto& gr : geo_results) ids.push_back(gr.doc_id);
      std::sort(ids.begin(), ids.end());
      return ids;
    }

    case QueryNode::Type::kGeoShapeQuery: {
      const auto* fspec = spec.FindField(node.field_name);
      if (!fspec) { error_msg = "ERR query field not in schema"; return {}; }
      if (fspec->type != FieldType::kGeoShape) { error_msg = "ERR field is not a GEOSHAPE field"; return {}; }
      if (!geoshape_indices) return {};
      const auto* idx = geoshape_indices->Get(node.field_name);
      if (!idx) return {};
      if (!params || node.geoshape_param_name.empty()) { error_msg = "ERR GEOSHAPE query requires $param"; return {}; }
      auto pit = params->find(node.geoshape_param_name);
      if (pit == params->end()) { error_msg = "ERR GEOSHAPE param not found"; return {}; }
      GeoShape query_shape;
      if (!ParseWkt(pit->second, query_shape)) { error_msg = "ERR invalid WKT in GEOSHAPE param"; return {}; }
      return idx->Query(node.geoshape_op, query_shape);
    }

    case QueryNode::Type::kVectorRange: {
      const auto* fspec = spec.FindField(node.field_name);
      if (!fspec) { error_msg = "ERR query field not in schema"; return {}; }
      if (fspec->type != FieldType::kVector) { error_msg = "ERR field is not a VECTOR field"; return {}; }
      if (!vector_indices) return {};
      const auto* vidx = vector_indices->Get(node.field_name);
      if (!vidx) return {};
      if (!params || node.vec_param_name.empty()) { error_msg = "ERR VECTOR_RANGE requires $param"; return {}; }
      auto pit = params->find(node.vec_param_name);
      if (pit == params->end()) { error_msg = "ERR VECTOR_RANGE param not found"; return {}; }
      std::vector<float> qvec;
      if (!DecodeVectorBlob(pit->second, fspec->vector_params.dim,
                            fspec->vector_params.data_type, qvec)) {
        error_msg = "ERR query vector dimension mismatch";
        return {};
      }
      auto hits = vidx->RangeQuery(qvec.data(), static_cast<float>(node.vec_radius));
      std::vector<std::string> ids;
      ids.reserve(hits.size());
      auto* distances = qopts.range_distances;
      if (distances && distances->alias.empty() && !node.vec_score_alias.empty()) {
        distances->alias = node.vec_score_alias;
        distances->values.reserve(hits.size());
        for (const auto& hit : hits) distances->values.emplace(hit.doc_id, hit.score);
      }
      for (const auto& h : hits) ids.push_back(h.doc_id);
      std::sort(ids.begin(), ids.end());
      return ids;
    }

    case QueryNode::Type::kIsMissing: {
      const auto* fspec = spec.FindField(node.field_name);
      if (!fspec) { error_msg = "ERR query field not in schema"; return {}; }
      if (!fspec->index_missing) {
        error_msg = "ERR field is not indexed with INDEXMISSING";
        return {};
      }
      // Keyspace documents omit raw vectors. Their index is authoritative
      // for valid values and is maintained on replacement, expiry and load.
      const auto* vectors = fspec->type == FieldType::kVector && vector_indices
                                ? vector_indices->Get(node.field_name) : nullptr;
      std::vector<std::string> ids;
      for (const auto& doc_id : doc_store.AllIds()) {
        const auto* doc = doc_store.Get(doc_id);
        if (doc && !doc->fields.count(node.field_name) && !(vectors && vectors->Contains(doc_id))) {
          ids.push_back(doc_id);
        }
      }
      return ids;
    }

    case QueryNode::Type::kIsEmpty: {
      const auto* fspec = spec.FindField(node.field_name);
      if (!fspec) { error_msg = "ERR query field not in schema"; return {}; }
      if (!fspec->index_empty) {
        error_msg = "ERR field is not indexed with INDEXEMPTY";
        return {};
      }
      std::vector<std::string> ids;
      for (const auto& doc_id : doc_store.AllIds()) {
        const auto* doc = doc_store.Get(doc_id);
        if (doc) {
          auto fit = doc->fields.find(node.field_name);
          if (fit != doc->fields.end() && fit->second.empty()) {
            ids.push_back(doc_id);
          }
        }
      }
      return ids;
    }

    case QueryNode::Type::kOptional:
      return doc_store.AllIds();

    case QueryNode::Type::kAnd: {
      if (node.children.size() != 2) {
        error_msg = "ERR internal: AND requires 2 children";
        return {};
      }
      // Fast path: single-field multi-term text AND in uint32_t posting space
      {
        std::string field_name;
        bool has_field = false;
        std::vector<std::string> terms;
        if (CollectSimpleAndTerms(node, field_name, has_field, terms) && terms.size() >= 2) {
          const FieldSpec* fspec = nullptr;
          bool single_target = false;
          if (!field_name.empty()) {
            fspec = spec.FindField(field_name);
            single_target = (fspec != nullptr && fspec->type == FieldType::kText);
          } else {
            std::unordered_set<std::string> infield_set(qopts.infields.begin(), qopts.infields.end());
            int count = 0;
            for (const auto& f : spec.fields) {
              if (f.type != FieldType::kText) continue;
              if (!infield_set.empty() && infield_set.find(f.name) == infield_set.end()) continue;
              fspec = &f;
              count++;
            }
            single_target = (count == 1);
          }
          if (single_target && fspec && fspec->phonetic.empty()) {
            const auto* idx = text_indices.Get(fspec->name);
            if (!idx) return {};
            bool can_fast = true;
            bool check_stem = qopts.stem && !fspec->nostem && IsSupportedStemLanguage(qopts.language);
            for (const auto& t : terms) {
              if (qopts.stem && synonyms && !synonyms->Expand(t).empty()) {
                can_fast = false;
                break;
              }
              if (check_stem && t.size() >= qopts.min_stem_len &&
                  idx->HasStemExpansion(t, qopts.language)) {
                can_fast = false;
                break;
              }
            }
            if (can_fast) {
              if (qopts.has_slop || qopts.inorder) {
                int eff_slop = qopts.has_slop ? qopts.slop : (std::numeric_limits<int>::max() / 2);
                return idx->PhraseLookup(terms, eff_slop, qopts.inorder);
              }
              return idx->LookupAnd(terms);
            }
          }
        }
      }
      if (!(qopts.has_slop || qopts.inorder)) {
        // Phase 78: Flatten AND chains and run candidate-driven filtering for simple TEXT conjuncts.
        // Evaluates selective filter conjuncts (TAG/NUMERIC/GEO/VECTOR) first, then filters
        // candidates in-place via TextIndex::MarkCandidatesMatchingTerm without materializing
        // or sorting large multi-field string posting lists.
        std::vector<const QueryNode*> flat;
        std::function<void(const QueryNode*)> flatten_and = [&](const QueryNode* n) {
          if (n->type == QueryNode::Type::kAnd && n->children.size() == 2) {
            flatten_and(&n->children[0]);
            flatten_and(&n->children[1]);
          } else {
            flat.push_back(n);
          }
        };
        flatten_and(&node);

        auto is_simple_text = [&](const QueryNode* n) -> bool {
          if (n->type != QueryNode::Type::kTextMatch || n->is_phrase ||
              n->text_terms.size() != 1) {
            return false;
          }
          if (!n->text_term_mods.empty()) {
            const auto& m = n->text_term_mods[0];
            if (m.is_prefix || m.is_suffix || m.is_infix || m.fuzzy_dist > 0 || m.is_optional) {
              return false;
            }
          }
          const std::string& term = n->text_terms[0];
          if (synonyms && qopts.stem && !synonyms->Expand(term).empty()) return false;
          if (!n->field_name.empty()) {
            const auto* fspec = spec.FindField(n->field_name);
            if (!fspec || fspec->type != FieldType::kText || !fspec->phonetic.empty()) return false;
          } else {
            for (const auto& f : spec.fields) {
              if (f.type == FieldType::kText && !f.phonetic.empty()) return false;
            }
          }
          return true;
        };

        std::vector<const QueryNode*> filter_nodes;
        std::vector<const QueryNode*> simple_texts;
        std::vector<const QueryNode*> other_nodes;
        for (const QueryNode* cn : flat) {
          if (cn->type == QueryNode::Type::kTagMatch ||
              cn->type == QueryNode::Type::kNumericRange ||
              cn->type == QueryNode::Type::kGeoFilter ||
              cn->type == QueryNode::Type::kGeoShapeQuery ||
              cn->type == QueryNode::Type::kVectorRange) {
            filter_nodes.push_back(cn);
          } else if (is_simple_text(cn)) {
            simple_texts.push_back(cn);
          } else {
            other_nodes.push_back(cn);
          }
        }

        if (!simple_texts.empty() && (!filter_nodes.empty() || simple_texts.size() >= 2)) {
          std::vector<std::string> cands;
          bool have_cands = false;
          bool cands_unsorted = false;
          auto intersect_eval = [&](const QueryNode* cn) -> bool {
            auto ids = EvaluateQuery(*cn, spec, doc_store, tag_indices, numeric_indices,
                                     text_indices, geo_indices, error_msg, qopts,
                                     geoshape_indices, params, vector_indices, synonyms);
            if (!error_msg.empty()) return false;
            cands = have_cands ? SetIntersect(cands, ids) : std::move(ids);
            have_cands = true;
            return true;
          };

          // Fast seed: single TAG filter without other non-text filters — collect zero-copy
          // DocCandRef in ascending tag_did order, avoiding copying all TAG strings before
          // text pruning and enabling O(1) hint_did + monotonic cursor lookup in TextIndex.
          if (filter_nodes.size() == 1 && other_nodes.empty() && filter_nodes[0]->type == QueryNode::Type::kTagMatch &&
              simple_texts.size() <= 64) {
            const QueryNode* tn = filter_nodes[0];
            const auto* tf = spec.FindField(tn->field_name);
            if (!tf) {
              error_msg = "ERR query field not in schema";
              return {};
            }
            if (tf->type != FieldType::kTag) {
              error_msg = "ERR field is not a TAG field";
              return {};
            }
            const auto* tidx = tag_indices.Get(tn->field_name);
            if (!tidx) return {};
            std::vector<DocCandRef> cand_refs;
            cand_refs.reserve(tidx->EstimateCountOr(tn->tag_values, tf->case_sensitive));
            tidx->ForEachDocOrWithId(tn->tag_values, tf->case_sensitive, [&](uint32_t did, const std::string& doc_id) {
              cand_refs.push_back({&doc_id, did});
            });
            if (cand_refs.empty()) return {};

            std::unordered_set<std::string> infield_set(qopts.infields.begin(), qopts.infields.end());
            const size_t nt = simple_texts.size();
            const uint64_t all_mask = (nt == 64) ? ~0ULL : ((1ULL << nt) - 1ULL);
            std::vector<uint64_t> hit_mask(cand_refs.size(), 0ULL);

            bool all_unscoped = true;
            for (const QueryNode* st : simple_texts) {
              if (!st->field_name.empty()) {
                all_unscoped = false;
                break;
              }
            }
            if (all_unscoped) {
              std::vector<std::string> batch_terms;
              batch_terms.reserve(nt);
              for (const QueryNode* st : simple_texts) batch_terms.push_back(st->text_terms[0]);
              for (const auto& f : spec.fields) {
                if (f.type != FieldType::kText) continue;
                if (!infield_set.empty() && infield_set.find(f.name) == infield_set.end()) continue;
                const auto* idx = text_indices.Get(f.name);
                if (!idx) continue;
                bool use_stem = qopts.stem && !f.nostem && IsSupportedStemLanguage(qopts.language);
                idx->MarkCandidatesMatchingMultiTerms(cand_refs, batch_terms, use_stem, qopts.language,
                                                      qopts.min_stem_len, all_mask, hit_mask);
              }
            } else {
              std::vector<uint8_t> matched;
              for (size_t ti_idx = 0; ti_idx < nt; ti_idx++) {
                const QueryNode* st = simple_texts[ti_idx];
                const std::string& term = st->text_terms[0];
                matched.assign(cand_refs.size(), 0);
                if (!st->field_name.empty()) {
                  const auto* fspec = spec.FindField(st->field_name);
                  const auto* idx = text_indices.Get(st->field_name);
                  if (fspec && idx) {
                    bool use_stem = qopts.stem && !fspec->nostem && IsSupportedStemLanguage(qopts.language);
                    idx->MarkCandidatesMatchingTerm(cand_refs, term, use_stem, qopts.language, qopts.min_stem_len,
                                                    matched);
                  }
                } else {
                  for (const auto& f : spec.fields) {
                    if (f.type != FieldType::kText) continue;
                    if (!infield_set.empty() && infield_set.find(f.name) == infield_set.end()) continue;
                    const auto* idx = text_indices.Get(f.name);
                    if (!idx) continue;
                    bool use_stem = qopts.stem && !f.nostem && IsSupportedStemLanguage(qopts.language);
                    idx->MarkCandidatesMatchingTerm(cand_refs, term, use_stem, qopts.language, qopts.min_stem_len,
                                                    matched);
                  }
                }
                uint64_t bit = 1ULL << ti_idx;
                for (size_t i = 0; i < cand_refs.size(); i++) {
                  if (matched[i]) hit_mask[i] |= bit;
                }
              }
            }

            std::vector<std::string> out;
            for (size_t i = 0; i < cand_refs.size(); i++) {
              if (hit_mask[i] == all_mask) {
                out.push_back(*cand_refs[i].doc_id);
              }
            }
            if (!out.empty()) std::sort(out.begin(), out.end());
            return out;
          }
          for (const QueryNode* cn : filter_nodes) {
            if (!intersect_eval(cn)) return {};
            if (cands.empty()) return {};
          }
          for (const QueryNode* cn : other_nodes) {
            if (!intersect_eval(cn)) return {};
            if (cands.empty()) return {};
          }

          std::unordered_set<std::string> infield_set(qopts.infields.begin(), qopts.infields.end());
          size_t start_text_idx = 0;
          if (!have_cands) {
            // Seed with the text conjunct that has the smallest estimated DF across target fields
            size_t best_i = 0;
            uint64_t best_df = std::numeric_limits<uint64_t>::max();
            for (size_t i = 0; i < simple_texts.size(); i++) {
              const QueryNode* tn = simple_texts[i];
              uint64_t df = 0;
              if (!tn->field_name.empty()) {
                if (const auto* ti = text_indices.Get(tn->field_name)) {
                  df = ti->TermDocFreq(tn->text_terms[0]);
                }
              } else {
                for (const auto& f : spec.fields) {
                  if (f.type != FieldType::kText) continue;
                  if (!infield_set.empty() && infield_set.find(f.name) == infield_set.end()) continue;
                  if (const auto* ti = text_indices.Get(f.name)) {
                    df += ti->TermDocFreq(tn->text_terms[0]);
                  }
                }
              }
              if (df < best_df) {
                best_df = df;
                best_i = i;
              }
            }
            if (best_i != 0) std::swap(simple_texts[0], simple_texts[best_i]);
            if (!intersect_eval(simple_texts[0])) return {};
            if (cands.empty()) return {};
            start_text_idx = 1;
          }

          // Batched multi-term path when all remaining simple_texts are unscoped (bare terms)
          // and count <= 64: looks up each doc_id once per TEXT field instead of once per term.
          bool all_unscoped = (simple_texts.size() - start_text_idx >= 2 &&
                               simple_texts.size() - start_text_idx <= 64);
          if (all_unscoped) {
            for (size_t ti_idx = start_text_idx; ti_idx < simple_texts.size(); ti_idx++) {
              if (!simple_texts[ti_idx]->field_name.empty()) {
                all_unscoped = false;
                break;
              }
            }
          }

          if (all_unscoped) {
            std::vector<std::string> batch_terms;
            batch_terms.reserve(simple_texts.size() - start_text_idx);
            for (size_t ti_idx = start_text_idx; ti_idx < simple_texts.size(); ti_idx++) {
              batch_terms.push_back(simple_texts[ti_idx]->text_terms[0]);
            }
            const size_t nt = batch_terms.size();
            const uint64_t all_mask = (nt == 64) ? ~0ULL : ((1ULL << nt) - 1ULL);
            std::vector<uint64_t> hit_mask(cands.size(), 0ULL);
            for (const auto& f : spec.fields) {
              if (f.type != FieldType::kText) continue;
              if (!infield_set.empty() && infield_set.find(f.name) == infield_set.end()) continue;
              const auto* idx = text_indices.Get(f.name);
              if (!idx) continue;
              bool use_stem = qopts.stem && !f.nostem &&
                              IsSupportedStemLanguage(qopts.language);
              idx->MarkCandidatesMatchingMultiTerms(cands, batch_terms, use_stem,
                                                    qopts.language, qopts.min_stem_len,
                                                    all_mask, hit_mask);
            }
            size_t w = 0;
            for (size_t i = 0; i < cands.size(); i++) {
              if (hit_mask[i] == all_mask) {
                if (w != i) cands[w] = std::move(cands[i]);
                w++;
              }
            }
            cands.resize(w);
            if (cands_unsorted && !cands.empty()) {
              std::sort(cands.begin(), cands.end());
            }
            return cands;
          }

          std::vector<uint8_t> matched;
          for (size_t ti_idx = start_text_idx; ti_idx < simple_texts.size(); ti_idx++) {
            const QueryNode* tn = simple_texts[ti_idx];
            const std::string& term = tn->text_terms[0];
            matched.assign(cands.size(), 0);
            if (!tn->field_name.empty()) {
              const auto* fspec = spec.FindField(tn->field_name);
              const auto* idx = text_indices.Get(tn->field_name);
              if (fspec && idx) {
                bool use_stem = qopts.stem && !fspec->nostem &&
                                IsSupportedStemLanguage(qopts.language);
                idx->MarkCandidatesMatchingTerm(cands, term, use_stem, qopts.language,
                                                qopts.min_stem_len, matched);
              }
            } else {
              for (const auto& f : spec.fields) {
                if (f.type != FieldType::kText) continue;
                if (!infield_set.empty() && infield_set.find(f.name) == infield_set.end()) continue;
                const auto* idx = text_indices.Get(f.name);
                if (!idx) continue;
                bool use_stem = qopts.stem && !f.nostem &&
                                IsSupportedStemLanguage(qopts.language);
                idx->MarkCandidatesMatchingTerm(cands, term, use_stem, qopts.language,
                                                qopts.min_stem_len, matched);
              }
            }
            size_t w = 0;
            for (size_t i = 0; i < cands.size(); i++) {
              if (matched[i]) {
                if (w != i) cands[w] = std::move(cands[i]);
                w++;
              }
            }
            cands.resize(w);
            if (cands.empty()) return {};
          }
          if (cands_unsorted && !cands.empty()) {
            std::sort(cands.begin(), cands.end());
          }
          return cands;
        }
      }

      // Fast-path: TAG + NUMERIC conjunction — stream TAG posting list directly through
      // O(1) NumericIndex::MatchesDoc without materializing or sorting the numeric range.
      {
        const QueryNode& c0 = node.children[0];
        const QueryNode& c1 = node.children[1];
        const QueryNode* tag_n = nullptr;
        const QueryNode* num_n = nullptr;
        if (c0.type == QueryNode::Type::kTagMatch && c1.type == QueryNode::Type::kNumericRange) {
          tag_n = &c0;
          num_n = &c1;
        } else if (c0.type == QueryNode::Type::kNumericRange && c1.type == QueryNode::Type::kTagMatch) {
          num_n = &c0;
          tag_n = &c1;
        }
        if (tag_n && num_n) {
          const auto* tf = spec.FindField(tag_n->field_name);
          if (!tf) {
            error_msg = "ERR query field not in schema";
            return {};
          }
          if (tf->type != FieldType::kTag) {
            error_msg = "ERR field is not a TAG field";
            return {};
          }
          const auto* nf = spec.FindField(num_n->field_name);
          if (!nf) {
            error_msg = "ERR query field not in schema";
            return {};
          }
          if (nf->type != FieldType::kNumeric) {
            error_msg = "ERR field is not a NUMERIC field";
            return {};
          }
          const auto* tidx = tag_indices.Get(tag_n->field_name);
          const auto* nidx = numeric_indices.Get(num_n->field_name);
          if (!tidx || !nidx) return {};
          std::vector<std::string> out;
          tidx->ForEachDocOr(tag_n->tag_values, tf->case_sensitive,
                             [&](const std::string& doc_id) {
                               if (nidx->MatchesDoc(doc_id, num_n->range_min,
                                                    num_n->min_exclusive, num_n->range_max,
                                                    num_n->max_exclusive)) {
                                 out.push_back(doc_id);
                               }
                             });
          std::sort(out.begin(), out.end());
          return out;
        }

        // General NUMERIC pushdown: if one side is kNumericRange and the other is not,
        // evaluate the non-numeric side first and filter in-place via O(1) MatchesDoc.
        const QueryNode* other_n = nullptr;
        if (c0.type == QueryNode::Type::kNumericRange && c1.type != QueryNode::Type::kNumericRange) {
          num_n = &c0;
          other_n = &c1;
        } else if (c1.type == QueryNode::Type::kNumericRange && c0.type != QueryNode::Type::kNumericRange) {
          num_n = &c1;
          other_n = &c0;
        }
        if (num_n && other_n) {
          const auto* nf = spec.FindField(num_n->field_name);
          if (!nf) {
            error_msg = "ERR query field not in schema";
            return {};
          }
          if (nf->type != FieldType::kNumeric) {
            error_msg = "ERR field is not a NUMERIC field";
            return {};
          }
          auto cands = EvaluateQuery(*other_n, spec, doc_store,
                                     tag_indices, numeric_indices, text_indices,
                                     geo_indices, error_msg, qopts, geoshape_indices, params,
                                     vector_indices, synonyms);
          if (!error_msg.empty() || cands.empty()) return {};
          const auto* nidx = numeric_indices.Get(num_n->field_name);
          if (!nidx) return {};
          size_t w = 0;
          for (size_t i = 0; i < cands.size(); i++) {
            if (nidx->MatchesDoc(cands[i], num_n->range_min, num_n->min_exclusive,
                                 num_n->range_max, num_n->max_exclusive)) {
              if (w != i) cands[w] = std::move(cands[i]);
              w++;
            }
          }
          cands.resize(w);
          return cands;
        }
      }

      auto left = EvaluateQuery(node.children[0], spec, doc_store,
                                 tag_indices, numeric_indices, text_indices,
                                 geo_indices, error_msg, qopts, geoshape_indices, params,
                                 vector_indices, synonyms);
      if (!error_msg.empty()) return {};
      auto right = EvaluateQuery(node.children[1], spec, doc_store,
                                  tag_indices, numeric_indices, text_indices,
                                  geo_indices, error_msg, qopts, geoshape_indices, params,
                                 vector_indices, synonyms);
      if (!error_msg.empty()) return {};
      auto merged = SetIntersect(left, right);
      if ((qopts.has_slop || qopts.inorder) && !merged.empty()) {
        std::string field_name;
        bool has_field = false;
        std::vector<std::string> terms;
        if (CollectSimpleAndTerms(node, field_name, has_field, terms) && terms.size() >= 2) {
          auto prox = LookupProximityMatches(field_name, terms, spec, text_indices, qopts);
          merged = SetIntersect(merged, prox);
        }
      }
      return merged;
    }

    case QueryNode::Type::kOr: {
      if (node.children.size() != 2) {
        error_msg = "ERR internal: OR requires 2 children";
        return {};
      }
      auto left = EvaluateQuery(node.children[0], spec, doc_store,
                                 tag_indices, numeric_indices, text_indices,
                                 geo_indices, error_msg, qopts, geoshape_indices, params,
                                 vector_indices, synonyms);
      if (!error_msg.empty()) return {};
      auto right = EvaluateQuery(node.children[1], spec, doc_store,
                                  tag_indices, numeric_indices, text_indices,
                                  geo_indices, error_msg, qopts, geoshape_indices, params,
                                 vector_indices, synonyms);
      if (!error_msg.empty()) return {};
      return SetUnion(left, right);
    }

    case QueryNode::Type::kNot: {
      if (node.children.size() != 1) {
        error_msg = "ERR internal: NOT requires 1 child";
        return {};
      }
      auto all = doc_store.AllIds();
      auto child = EvaluateQuery(node.children[0], spec, doc_store,
                                  tag_indices, numeric_indices, text_indices,
                                  geo_indices, error_msg, qopts, geoshape_indices, params,
                                 vector_indices, synonyms);
      if (!error_msg.empty()) return {};
      return SetDifference(all, child);
    }
  }
  error_msg = "ERR internal: unknown query node type";
  return {};
}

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
  auto res = EvaluateQueryImpl(node, spec, doc_store, tag_indices,
                               numeric_indices, text_indices, geo_indices,
                               error_msg, qopts, geoshape_indices, params,
                               vector_indices, synonyms);
  if (error_msg.empty() && !res.empty() && doc_store.HasExpiringDocs()) {
    int64_t now_ms = DocumentStore::CurrentEpochMs();
    res.erase(std::remove_if(res.begin(), res.end(),
                             [&](const std::string& id) {
                               return doc_store.IsExpired(id, now_ms);
                             }),
              res.end());
  }
  return res;
}

bool IsFastSyncAndQuery(const QueryNode& root, bool require_tag_filter) {
  if (root.type != QueryNode::Type::kAnd) return false;
  std::vector<const QueryNode*> stack = {&root};
  size_t tag_cnt = 0;
  size_t text_cnt = 0;
  while (!stack.empty()) {
    const QueryNode* n = stack.back();
    stack.pop_back();
    if (n->type == QueryNode::Type::kAnd && n->children.size() == 2) {
      stack.push_back(&n->children[0]);
      stack.push_back(&n->children[1]);
      continue;
    }
    if (n->type == QueryNode::Type::kTagMatch) {
      if (++tag_cnt > 1) return false;
      continue;
    }
    if (n->type == QueryNode::Type::kNumericRange) {
      continue;
    }
    if (n->type == QueryNode::Type::kTextMatch && !n->is_phrase && n->text_terms.size() == 1) {
      if (!n->text_term_mods.empty()) {
        const auto& m = n->text_term_mods[0];
        if (m.is_prefix || m.is_suffix || m.is_infix || m.fuzzy_dist > 0 || m.is_optional) {
          return false;
        }
      }
      if (++text_cnt > 64) return false;
      continue;
    }
    return false;
  }
  if (require_tag_filter) return tag_cnt == 1 && text_cnt >= 1;
  return (tag_cnt == 1 && text_cnt >= 1) || (tag_cnt == 0 && text_cnt >= 2);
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

  std::vector<const QueryNode*> flat;
  std::function<void(const QueryNode*)> flatten = [&](const QueryNode* n) {
    if (n->type == QueryNode::Type::kAnd && n->children.size() == 2) {
      flatten(&n->children[0]);
      flatten(&n->children[1]);
    } else {
      flat.push_back(n);
    }
  };
  flatten(&node);

  std::vector<const QueryNode*> tag_nodes;
  std::vector<const QueryNode*> num_nodes;
  std::vector<const QueryNode*> simple_texts;
  for (const QueryNode* cn : flat) {
    if (cn->type == QueryNode::Type::kTagMatch) {
      tag_nodes.push_back(cn);
    } else if (cn->type == QueryNode::Type::kNumericRange) {
      num_nodes.push_back(cn);
    } else if (cn->type == QueryNode::Type::kTextMatch && !cn->is_phrase && cn->text_terms.size() == 1) {
      if (!cn->text_term_mods.empty()) {
        const auto& m = cn->text_term_mods[0];
        if (m.is_prefix || m.is_suffix || m.is_infix || m.fuzzy_dist > 0 || m.is_optional) {
          return false;
        }
      }
      if (synonyms && qopts.stem && !synonyms->Expand(cn->text_terms[0]).empty()) return false;
      simple_texts.push_back(cn);
    } else {
      return false;
    }
  }

  if (simple_texts.empty() || simple_texts.size() > 64 || tag_nodes.size() > 1) return false;
  if (tag_nodes.empty() && (!num_nodes.empty() || simple_texts.size() < 2)) return false;

  // Validate fields & ensure no phonetic expansion is required.
  std::unordered_set<std::string> infield_set(qopts.infields.begin(), qopts.infields.end());
  for (const QueryNode* tn : tag_nodes) {
    const auto* fspec = spec.FindField(tn->field_name);
    if (!fspec) {
      error_msg = "ERR query field not in schema";
      return true;
    }
    if (fspec->type != FieldType::kTag) {
      error_msg = "ERR field is not a TAG field";
      return true;
    }
  }
  for (const QueryNode* nn : num_nodes) {
    const auto* fspec = spec.FindField(nn->field_name);
    if (!fspec) {
      error_msg = "ERR query field not in schema";
      return true;
    }
    if (fspec->type != FieldType::kNumeric) {
      error_msg = "ERR field is not a NUMERIC field";
      return true;
    }
  }
  for (const QueryNode* st : simple_texts) {
    if (!st->field_name.empty()) {
      const auto* fspec = spec.FindField(st->field_name);
      if (!fspec) {
        error_msg = "ERR query field not in schema";
        return true;
      }
      if (fspec->type != FieldType::kText) {
        error_msg = "ERR field is not a TEXT field";
        return true;
      }
      if (!fspec->phonetic.empty()) return false;
    } else {
      for (const auto& f : spec.fields) {
        if (f.type != FieldType::kText) continue;
        if (!infield_set.empty() && infield_set.find(f.name) == infield_set.end()) continue;
        if (!f.phonetic.empty()) return false;
      }
    }
  }

  // Helper: evaluate `terms_nodes` over `cand_refs` using zero-copy cursor filtering and
  // append hits in [offset, offset + count) directly to `out_ids`.
  auto filter_and_slice = [&](const std::vector<DocCandRef>& cand_refs,
                              const std::vector<const QueryNode*>& text_conjuncts, size_t& running_hits) {
    if (cand_refs.empty()) return;
    const size_t nt = text_conjuncts.size();
    const uint64_t all_mask = (nt == 64) ? ~0ULL : ((1ULL << nt) - 1ULL);
    std::vector<uint64_t> hit_mask(cand_refs.size(), 0ULL);

    bool all_unscoped = true;
    for (const QueryNode* st : text_conjuncts) {
      if (!st->field_name.empty()) {
        all_unscoped = false;
        break;
      }
    }

    if (all_unscoped) {
      std::vector<std::string> batch_terms;
      batch_terms.reserve(nt);
      for (const QueryNode* st : text_conjuncts) batch_terms.push_back(st->text_terms[0]);
      for (const auto& f : spec.fields) {
        if (f.type != FieldType::kText) continue;
        if (!infield_set.empty() && infield_set.find(f.name) == infield_set.end()) continue;
        const auto* idx = text_indices.Get(f.name);
        if (!idx) continue;
        bool use_stem = qopts.stem && !f.nostem && IsSupportedStemLanguage(qopts.language);
        idx->MarkCandidatesMatchingMultiTerms(cand_refs, batch_terms, use_stem, qopts.language, qopts.min_stem_len,
                                              all_mask, hit_mask);
      }
    } else {
      std::vector<uint8_t> matched;
      for (size_t ti = 0; ti < nt; ti++) {
        const QueryNode* st = text_conjuncts[ti];
        const std::string& term = st->text_terms[0];
        matched.assign(cand_refs.size(), 0);
        if (!st->field_name.empty()) {
          const auto* fspec = spec.FindField(st->field_name);
          const auto* idx = text_indices.Get(st->field_name);
          if (fspec && idx) {
            bool use_stem = qopts.stem && !fspec->nostem && IsSupportedStemLanguage(qopts.language);
            idx->MarkCandidatesMatchingTerm(cand_refs, term, use_stem, qopts.language, qopts.min_stem_len, matched);
          }
        } else {
          for (const auto& f : spec.fields) {
            if (f.type != FieldType::kText) continue;
            if (!infield_set.empty() && infield_set.find(f.name) == infield_set.end()) continue;
            const auto* idx = text_indices.Get(f.name);
            if (!idx) continue;
            bool use_stem = qopts.stem && !f.nostem && IsSupportedStemLanguage(qopts.language);
            idx->MarkCandidatesMatchingTerm(cand_refs, term, use_stem, qopts.language, qopts.min_stem_len, matched);
          }
        }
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
  };

  out_ids.clear();
  out_ids.reserve(std::min<size_t>(count, 1024));
  total_hits_out = 0;

  if (tag_nodes.size() == 1) {
    const QueryNode* tn = tag_nodes[0];
    const auto* tf = spec.FindField(tn->field_name);
    const auto* tidx = tag_indices.Get(tn->field_name);
    if (!tidx) return true;

    std::vector<DocCandRef> cand_refs;
    cand_refs.reserve(tidx->EstimateCountOr(tn->tag_values, tf->case_sensitive));
    tidx->ForEachDocOrWithId(tn->tag_values, tf->case_sensitive,
                             [&](uint32_t did, const std::string& doc_id) { cand_refs.push_back({&doc_id, did}); });
    if (cand_refs.empty()) return true;

    for (const QueryNode* nn : num_nodes) {
      const auto* nidx = numeric_indices.Get(nn->field_name);
      if (!nidx) return true;
      size_t w = 0;
      for (size_t i = 0; i < cand_refs.size(); i++) {
        if (nidx->MatchesDoc(*cand_refs[i].doc_id, nn->range_min, nn->min_exclusive, nn->range_max,
                             nn->max_exclusive)) {
          if (w != i) cand_refs[w] = cand_refs[i];
          w++;
        }
      }
      cand_refs.resize(w);
      if (cand_refs.empty()) return true;
    }

    filter_and_slice(cand_refs, simple_texts, total_hits_out);
    return true;
  }

  // Pure multi-term TEXT AND: pick smallest-DF term to drive disjoint per-field DocCandRef streams.
  size_t best_i = 0;
  uint64_t best_df = std::numeric_limits<uint64_t>::max();
  for (size_t i = 0; i < simple_texts.size(); i++) {
    const QueryNode* st = simple_texts[i];
    uint64_t df = 0;
    if (!st->field_name.empty()) {
      if (const auto* ti = text_indices.Get(st->field_name)) {
        df = ti->TermDocFreq(st->text_terms[0]);
      }
    } else {
      for (const auto& f : spec.fields) {
        if (f.type != FieldType::kText) continue;
        if (!infield_set.empty() && infield_set.find(f.name) == infield_set.end()) continue;
        if (const auto* ti = text_indices.Get(f.name)) {
          df += ti->TermDocFreq(st->text_terms[0]);
        }
      }
    }
    if (df < best_df) {
      best_df = df;
      best_i = i;
    }
  }
  if (best_i != 0) std::swap(simple_texts[0], simple_texts[best_i]);

  const QueryNode* seed_node = simple_texts[0];
  const std::string& seed_term = seed_node->text_terms[0];
  std::vector<const QueryNode*> rem_texts(simple_texts.begin() + 1, simple_texts.end());

  struct SeedField {
    const FieldSpec* fspec;
    const TextIndex* idx;
    uint64_t df;
  };
  std::vector<SeedField> seed_fields;
  if (!seed_node->field_name.empty()) {
    const auto* fspec = spec.FindField(seed_node->field_name);
    const auto* idx = text_indices.Get(seed_node->field_name);
    if (fspec && idx) seed_fields.push_back({fspec, idx, idx->TermDocFreq(seed_term)});
  } else {
    for (const auto& f : spec.fields) {
      if (f.type != FieldType::kText) continue;
      if (!infield_set.empty() && infield_set.find(f.name) == infield_set.end()) continue;
      const auto* idx = text_indices.Get(f.name);
      if (idx) seed_fields.push_back({&f, idx, idx->TermDocFreq(seed_term)});
    }
  }
  if (seed_fields.empty()) return true;

  // Order largest DF first so deduplication checks smaller secondary fields against larger ones.
  std::sort(seed_fields.begin(), seed_fields.end(), [](const SeedField& a, const SeedField& b) { return a.df > b.df; });

  std::vector<DocCandRef> refs;
  std::vector<uint8_t> dup_mask;
  for (size_t fi = 0; fi < seed_fields.size(); fi++) {
    refs.clear();
    bool use_stem = qopts.stem && !seed_fields[fi].fspec->nostem && IsSupportedStemLanguage(qopts.language);
    seed_fields[fi].idx->CollectDocRefsForTerm(seed_term, use_stem, qopts.language, qopts.min_stem_len, refs);
    if (refs.empty()) continue;

    if (fi > 0) {
      dup_mask.assign(refs.size(), 0);
      for (size_t prev = 0; prev < fi; prev++) {
        bool prev_stem = qopts.stem && !seed_fields[prev].fspec->nostem && IsSupportedStemLanguage(qopts.language);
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

    filter_and_slice(refs, rem_texts, total_hits_out);
  }
  return true;
}

// =============================================================
// Score-aware query evaluation (for WITHSCORES)
// =============================================================

static std::vector<ScoredResult> ScoredIntersect(
    const std::vector<ScoredResult>& a, const std::vector<ScoredResult>& b) {
  std::unordered_map<std::string, double> b_map;
  for (auto& r : b) b_map[r.doc_id] = r.score;
  std::vector<ScoredResult> out;
  for (auto& r : a) {
    auto it = b_map.find(r.doc_id);
    if (it != b_map.end()) {
      out.push_back({r.doc_id, r.score + it->second});
    }
  }
  std::sort(out.begin(), out.end(),
            [](const ScoredResult& x, const ScoredResult& y) {
              return x.doc_id < y.doc_id;
            });
  return out;
}

static std::vector<ScoredResult> ScoredUnion(
    const std::vector<ScoredResult>& a, const std::vector<ScoredResult>& b) {
  std::unordered_map<std::string, double> merged;
  for (auto& r : a) merged[r.doc_id] += r.score;
  for (auto& r : b) merged[r.doc_id] += r.score;
  std::vector<ScoredResult> out;
  out.reserve(merged.size());
  for (auto& [id, sc] : merged) out.push_back({id, sc});
  std::sort(out.begin(), out.end(),
            [](const ScoredResult& x, const ScoredResult& y) {
              return x.doc_id < y.doc_id;
            });
  return out;
}

static std::vector<ScoredResult> ScoredDifference(
    const std::vector<ScoredResult>& a, const std::vector<ScoredResult>& b) {
  std::unordered_set<std::string> b_set;
  for (auto& r : b) b_set.insert(r.doc_id);
  std::vector<ScoredResult> out;
  for (auto& r : a) {
    if (b_set.find(r.doc_id) == b_set.end()) out.push_back(r);
  }
  return out;
}

static std::vector<ScoredResult> EvaluateQueryScoredImpl(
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
  gemini_search::ScopedQueryDeadline scoped_dl(qopts.deadline_ms);
  if (qopts.deadline_ms > 0 && QueryMonotonicMs() > qopts.deadline_ms) {
    error_msg = "ERR query timeout";
    return {};
  }
  switch (node.type) {
    case QueryNode::Type::kMatchAll: {
      auto ids = doc_store.AllIds();
      std::vector<ScoredResult> out;
      out.reserve(ids.size());
      for (auto& id : ids) out.push_back({id, 1.0});
      return out;
    }

    case QueryNode::Type::kTagMatch: {
      auto ids = EvaluateQuery(node, spec, doc_store, tag_indices,
                               numeric_indices, text_indices, geo_indices,
                               error_msg, qopts);
      if (!error_msg.empty()) return {};
      std::vector<ScoredResult> out;
      out.reserve(ids.size());
      for (auto& id : ids) out.push_back({id, 1.0});
      return out;
    }

    case QueryNode::Type::kNumericRange: {
      auto ids = EvaluateQuery(node, spec, doc_store, tag_indices,
                               numeric_indices, text_indices, geo_indices,
                               error_msg, qopts);
      if (!error_msg.empty()) return {};
      std::vector<ScoredResult> out;
      out.reserve(ids.size());
      for (auto& id : ids) out.push_back({id, 1.0});
      return out;
    }

    case QueryNode::Type::kTextMatch: {
      auto LookupGlobalStats = [&qopts](const std::string& fname) -> const GlobalBm25Stats* {
        if (!qopts.global_bm25_stats) return nullptr;
        auto git = qopts.global_bm25_stats->find(fname);
        return (git != qopts.global_bm25_stats->end()) ? &git->second : nullptr;
      };
      auto SearchWithMod = [&qopts, synonyms](const TextIndex* idx, const std::string& term,
                                     const TextTermModifier& mod,
                                     bool nostem, bool phonetic,
                                     const GlobalBm25Stats* gstats) -> std::vector<TextSearchResult> {
        if (mod.is_infix) return idx->InfixSearch(term, qopts.max_expansions, gstats);
        if (mod.is_suffix) return idx->SuffixSearch(term, qopts.max_expansions, gstats);
        if (mod.is_prefix) return idx->PrefixSearch(term, qopts.max_expansions, gstats);
        if (mod.fuzzy_dist > 0) return idx->FuzzySearch(term, mod.fuzzy_dist, qopts.max_expansions, gstats);
        auto SearchOne = [&](const std::string& t) {
          return (qopts.stem && !nostem && IsSupportedStemLanguage(qopts.language))
                     ? idx->StemSearch(t, qopts.language, qopts.min_stem_len, gstats)
                     : idx->Search({t}, gstats);
        };
        std::vector<TextSearchResult> base = SearchOne(term);
        if (synonyms && qopts.stem) {
          auto syns = synonyms->Expand(term);
          if (!syns.empty()) {
            std::unordered_map<std::string, double> sc;
            for (const auto& r : base) sc[r.doc_id] = std::max(sc[r.doc_id], r.score);
            for (const auto& syn : syns) {
              for (const auto& r : SearchOne(syn)) sc[r.doc_id] = std::max(sc[r.doc_id], r.score);
            }
            base.clear();
            base.reserve(sc.size());
            for (const auto& [id, s] : sc) base.push_back({id, s});
          }
        }
        if (phonetic && qopts.stem) {
          auto ph = idx->PhoneticSearch(term, gstats);
          if (!ph.empty()) {
            std::unordered_map<std::string, double> sc;
            for (const auto& r : base) sc[r.doc_id] = std::max(sc[r.doc_id], r.score);
            for (const auto& r : ph) sc[r.doc_id] = std::max(sc[r.doc_id], r.score);
            base.clear();
            base.reserve(sc.size());
            for (const auto& [id, s] : sc) base.push_back({id, s});
          }
        }
        return base;
      };

      TextTermModifier default_mod;
      if (!node.field_name.empty()) {
        const auto* fspec = spec.FindField(node.field_name);
        if (!fspec) {
          error_msg = "ERR query field not in schema";
          return {};
        }
        if (fspec->type != FieldType::kText) {
          error_msg = "ERR field is not a TEXT field";
          return {};
        }
        const auto* idx = text_indices.Get(node.field_name);
        if (!idx) return {};
        const GlobalBm25Stats* gstats = LookupGlobalStats(node.field_name);
        if (node.is_phrase) {
          auto results = idx->PhraseSearch(node.text_terms, 0, true, gstats);
          std::vector<ScoredResult> out;
          out.reserve(results.size());
          for (auto& r : results) out.push_back({r.doc_id, r.score});
          std::sort(out.begin(), out.end(),
                    [](const ScoredResult& x, const ScoredResult& y) {
                      return x.doc_id < y.doc_id;
                    });
          return out;
        }
        std::unordered_map<std::string, double> score_map;
        double field_w = fspec->weight;
        for (size_t i = 0; i < node.text_terms.size(); i++) {
          const auto& mod = (i < node.text_term_mods.size()) ? node.text_term_mods[i] : default_mod;
          auto results = SearchWithMod(idx, node.text_terms[i], mod, fspec->nostem,
                                       !fspec->phonetic.empty(), gstats);
          for (auto& r : results) {
            double contrib = (qopts.scorer == ScorerType::kDocScore) ? 1.0 : (r.score * field_w);
            if (qopts.scorer == ScorerType::kDismax) {
              score_map[r.doc_id] = std::max(score_map[r.doc_id], contrib);
            } else {
              score_map[r.doc_id] += contrib;
            }
          }
        }
        std::vector<ScoredResult> out;
        out.reserve(score_map.size());
        for (auto& [id, sc] : score_map) out.push_back({id, sc});
        std::sort(out.begin(), out.end(),
                  [](const ScoredResult& x, const ScoredResult& y) {
                    return x.doc_id < y.doc_id;
                  });
        return out;
      }
      std::unordered_map<std::string, double> merged;
      std::unordered_set<std::string> infield_set(qopts.infields.begin(), qopts.infields.end());
      for (auto& f : spec.fields) {
        if (f.type != FieldType::kText) continue;
        if (!infield_set.empty() && infield_set.find(f.name) == infield_set.end()) continue;
        const auto* idx = text_indices.Get(f.name);
        if (!idx) continue;
        const GlobalBm25Stats* gstats = LookupGlobalStats(f.name);
        if (node.is_phrase) {
          auto results = idx->PhraseSearch(node.text_terms, 0, true, gstats);
          for (auto& r : results) {
            double contrib = (qopts.scorer == ScorerType::kDocScore) ? 1.0 : (r.score * f.weight);
            if (qopts.scorer == ScorerType::kDismax) {
              merged[r.doc_id] = std::max(merged[r.doc_id], contrib);
            } else {
              merged[r.doc_id] += contrib;
            }
          }
        } else {
          for (size_t i = 0; i < node.text_terms.size(); i++) {
            const auto& mod = (i < node.text_term_mods.size()) ? node.text_term_mods[i] : default_mod;
            auto results = SearchWithMod(idx, node.text_terms[i], mod, f.nostem,
                                         !f.phonetic.empty(), gstats);
            for (auto& r : results) {
              double contrib = (qopts.scorer == ScorerType::kDocScore) ? 1.0 : (r.score * f.weight);
              if (qopts.scorer == ScorerType::kDismax) {
                merged[r.doc_id] = std::max(merged[r.doc_id], contrib);
              } else {
                merged[r.doc_id] += contrib;
              }
            }
          }
        }
      }
      std::vector<ScoredResult> out;
      out.reserve(merged.size());
      for (auto& [id, sc] : merged) out.push_back({id, sc});
      std::sort(out.begin(), out.end(),
                [](const ScoredResult& x, const ScoredResult& y) {
                  return x.doc_id < y.doc_id;
                });
      return out;
    }

    case QueryNode::Type::kGeoFilter: {
      auto ids = EvaluateQuery(node, spec, doc_store, tag_indices,
                               numeric_indices, text_indices, geo_indices,
                               error_msg, qopts, geoshape_indices, params, vector_indices,
                               synonyms);
      if (!error_msg.empty()) return {};
      std::vector<ScoredResult> out;
      out.reserve(ids.size());
      for (auto& id : ids) out.push_back({id, 1.0});
      return out;
    }

    case QueryNode::Type::kGeoShapeQuery:
    case QueryNode::Type::kVectorRange:
    case QueryNode::Type::kIsMissing:
    case QueryNode::Type::kIsEmpty: {
      auto ids = EvaluateQuery(node, spec, doc_store, tag_indices,
                               numeric_indices, text_indices, geo_indices,
                               error_msg, qopts, geoshape_indices, params,
                               vector_indices);
      if (!error_msg.empty()) return {};
      std::vector<ScoredResult> out;
      out.reserve(ids.size());
      for (auto& id : ids) out.push_back({id, 1.0});
      return out;
    }

    case QueryNode::Type::kOptional: {
      if (node.children.size() != 1) {
        error_msg = "ERR internal: OPTIONAL requires 1 child";
        return {};
      }
      auto child = EvaluateQueryScored(node.children[0], spec, doc_store,
                                        tag_indices, numeric_indices,
                                        text_indices, geo_indices,
                                        error_msg, qopts, geoshape_indices, params, vector_indices,
                               synonyms);
      if (!error_msg.empty()) return {};
      auto all_ids = doc_store.AllIds();
      std::unordered_map<std::string, double> score_map;
      for (auto& r : child) score_map[r.doc_id] = r.score;
      std::vector<ScoredResult> out;
      out.reserve(all_ids.size());
      for (auto& id : all_ids) {
        auto it = score_map.find(id);
        out.push_back({id, it != score_map.end() ? it->second : 0.0});
      }
      std::sort(out.begin(), out.end(),
                [](const ScoredResult& x, const ScoredResult& y) {
                  return x.doc_id < y.doc_id;
                });
      return out;
    }

    case QueryNode::Type::kAnd: {
      if (node.children.size() != 2) {
        error_msg = "ERR internal: AND requires 2 children";
        return {};
      }

      // Candidate-driven BM25/DISMAX fast-path for AND conjunctions combining
      // simple text terms with selective filters (e.g. "term1 term2 @cat:{tag}").
      if (!qopts.has_slop && !qopts.inorder &&
          (qopts.scorer == ScorerType::kBm25 || qopts.scorer == ScorerType::kDismax) &&
          (!synonyms || synonyms->Size() == 0)) {
        std::vector<const QueryNode*> flat;
        std::function<void(const QueryNode&)> flatten = [&](const QueryNode& n) {
          if (n.type == QueryNode::Type::kAnd && n.children.size() == 2) {
            flatten(n.children[0]);
            flatten(n.children[1]);
          } else {
            flat.push_back(&n);
          }
        };
        flatten(node);

        std::vector<const QueryNode*> simple_texts;
        std::vector<const QueryNode*> filter_nodes;
        bool ok_for_fast = true;
        for (const QueryNode* cn : flat) {
          if (cn->type == QueryNode::Type::kTextMatch && !cn->is_phrase &&
              cn->text_terms.size() == 1) {
            TextTermModifier mod = cn->text_term_mods.empty() ? TextTermModifier{}
                                                              : cn->text_term_mods[0];
            if (!mod.is_prefix && !mod.is_suffix && !mod.is_infix &&
                mod.fuzzy_dist == 0 && !mod.is_optional) {
              simple_texts.push_back(cn);
              continue;
            }
            ok_for_fast = false;
            break;
          }
          if (cn->type == QueryNode::Type::kTagMatch ||
              cn->type == QueryNode::Type::kNumericRange ||
              cn->type == QueryNode::Type::kGeoFilter ||
              cn->type == QueryNode::Type::kGeoShapeQuery) {
            filter_nodes.push_back(cn);
          } else {
            ok_for_fast = false;
            break;
          }
        }

        // Verify no referenced TEXT field has phonetic enabled (which needs phonetic expansion).
        // Applies both to text+filter conjunctions and multi-term pure-text AND conjunctions.
        if (ok_for_fast && !simple_texts.empty() &&
            (!filter_nodes.empty() || simple_texts.size() >= 2)) {
          std::unordered_set<std::string> infield_set(qopts.infields.begin(), qopts.infields.end());
          for (const QueryNode* tn : simple_texts) {
            if (!tn->field_name.empty()) {
              const auto* fspec = spec.FindField(tn->field_name);
              if (!fspec || fspec->type != FieldType::kText || !fspec->phonetic.empty()) {
                ok_for_fast = false;
                break;
              }
            } else {
              for (const auto& f : spec.fields) {
                if (f.type != FieldType::kText) continue;
                if (!infield_set.empty() && infield_set.find(f.name) == infield_set.end()) continue;
                if (!f.phonetic.empty()) {
                  ok_for_fast = false;
                  break;
                }
              }
              if (!ok_for_fast) break;
            }
          }

          if (ok_for_fast) {
            // Evaluate selective filter nodes first (TAG before NUMERIC so we can push down).
            std::vector<const QueryNode*> non_num_filters;
            std::vector<const QueryNode*> num_filters;
            for (const QueryNode* fn : filter_nodes) {
              if (fn->type == QueryNode::Type::kNumericRange) {
                num_filters.push_back(fn);
              } else {
                non_num_filters.push_back(fn);
              }
            }

            const bool is_dismax = (qopts.scorer == ScorerType::kDismax);
            auto lookup_gstats = [&qopts](const std::string& fname) -> const GlobalBm25Stats* {
              if (!qopts.global_bm25_stats) return nullptr;
              auto git = qopts.global_bm25_stats->find(fname);
              return (git != qopts.global_bm25_stats->end()) ? &git->second : nullptr;
            };

            // Zero-copy monotonic fast path: single TAG filter (+ optional NUMERIC filters)
            // + up to 64 unscoped simple text terms.
            bool all_unscoped_texts = (simple_texts.size() <= 64);
            for (const QueryNode* tn : simple_texts) {
              if (!tn->field_name.empty()) {
                all_unscoped_texts = false;
                break;
              }
            }
            if (all_unscoped_texts && non_num_filters.size() == 1 &&
                non_num_filters[0]->type == QueryNode::Type::kTagMatch) {
              const QueryNode* tag_fn = non_num_filters[0];
              const auto* tf = spec.FindField(tag_fn->field_name);
              if (!tf) {
                error_msg = "ERR query field not in schema";
                return {};
              }
              if (tf->type != FieldType::kTag) {
                error_msg = "ERR field is not a TAG field";
                return {};
              }
              for (const QueryNode* nf_node : num_filters) {
                const auto* nf = spec.FindField(nf_node->field_name);
                if (!nf) {
                  error_msg = "ERR query field not in schema";
                  return {};
                }
                if (nf->type != FieldType::kNumeric) {
                  error_msg = "ERR field is not a NUMERIC field";
                  return {};
                }
              }
              const auto* tidx = tag_indices.Get(tag_fn->field_name);
              if (!tidx) return {};
              std::vector<DocCandRef> cand_refs;
              cand_refs.reserve(tidx->EstimateCountOr(tag_fn->tag_values, tf->case_sensitive));
              tidx->ForEachDocOrWithId(
                  tag_fn->tag_values, tf->case_sensitive,
                  [&](uint32_t did, const std::string& doc_id) { cand_refs.push_back({&doc_id, did}); });
              if (cand_refs.empty()) return {};

              for (const QueryNode* nf_node : num_filters) {
                const auto* nidx = numeric_indices.Get(nf_node->field_name);
                if (!nidx) return {};
                size_t w = 0;
                for (size_t i = 0; i < cand_refs.size(); i++) {
                  if (nidx->MatchesDoc(*cand_refs[i].doc_id, nf_node->range_min, nf_node->min_exclusive,
                                       nf_node->range_max, nf_node->max_exclusive)) {
                    if (w != i) cand_refs[w] = cand_refs[i];
                    w++;
                  }
                }
                cand_refs.resize(w);
                if (cand_refs.empty()) return {};
              }

              const size_t nt = simple_texts.size();
              const uint64_t all_mask = (nt == 64) ? ~0ULL : ((1ULL << nt) - 1ULL);
              std::vector<std::string> batch_terms;
              batch_terms.reserve(nt);
              for (const QueryNode* tn : simple_texts) batch_terms.push_back(tn->text_terms[0]);

              std::vector<uint64_t> hit_mask(cand_refs.size(), 0ULL);
              std::vector<double> total_scores(cand_refs.size(), static_cast<double>(filter_nodes.size()));
              std::vector<double> term_dismax;
              if (is_dismax) term_dismax.assign(cand_refs.size() * nt, 0.0);

              for (const auto& f : spec.fields) {
                if (f.type != FieldType::kText) continue;
                if (!infield_set.empty() && infield_set.find(f.name) == infield_set.end()) continue;
                const auto* idx = text_indices.Get(f.name);
                if (!idx) continue;
                bool use_stem = qopts.stem && !f.nostem && IsSupportedStemLanguage(qopts.language);
                idx->ScoreCandidatesForMultiTerms(cand_refs, batch_terms, use_stem, qopts.language, qopts.min_stem_len,
                                                  f.weight, is_dismax, lookup_gstats(f.name), hit_mask, total_scores,
                                                  is_dismax ? &term_dismax : nullptr);
              }

              std::vector<ScoredResult> out;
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

            std::vector<std::string> cands;
            bool have_cands = false;
            for (const QueryNode* fn : non_num_filters) {
              auto ids = EvaluateQuery(*fn, spec, doc_store, tag_indices, numeric_indices,
                                       text_indices, geo_indices, error_msg, qopts,
                                       geoshape_indices, params, vector_indices, synonyms);
              if (!error_msg.empty()) return {};
              cands = have_cands ? SetIntersect(cands, ids) : std::move(ids);
              have_cands = true;
              if (cands.empty()) return {};
            }
            for (const QueryNode* fn : num_filters) {
              const auto* nf = spec.FindField(fn->field_name);
              if (!nf) {
                error_msg = "ERR query field not in schema";
                return {};
              }
              if (nf->type != FieldType::kNumeric) {
                error_msg = "ERR field is not a NUMERIC field";
                return {};
              }
              if (have_cands) {
                const auto* nidx = numeric_indices.Get(fn->field_name);
                if (!nidx) return {};
                size_t w = 0;
                for (size_t i = 0; i < cands.size(); i++) {
                  if (nidx->MatchesDoc(cands[i], fn->range_min, fn->min_exclusive,
                                       fn->range_max, fn->max_exclusive)) {
                    if (w != i) cands[w] = std::move(cands[i]);
                    w++;
                  }
                }
                cands.resize(w);
                if (cands.empty()) return {};
              } else {
                auto ids = EvaluateQuery(*fn, spec, doc_store, tag_indices, numeric_indices,
                                         text_indices, geo_indices, error_msg, qopts,
                                         geoshape_indices, params, vector_indices, synonyms);
                if (!error_msg.empty()) return {};
                cands = std::move(ids);
                have_cands = true;
                if (cands.empty()) return {};
              }
            }

            std::vector<double> total_scores;
            size_t text_start_idx = 0;

            if (have_cands) {
              total_scores.assign(cands.size(), static_cast<double>(filter_nodes.size()));
            } else {
              // Pure multi-term text AND: seed candidates from the first term, then filter/score
              // remaining terms in-place via ScoreCandidatesForTerm (avoids N-1 hash-map merges).
              auto first_hits = EvaluateQueryScored(
                  *simple_texts[0], spec, doc_store, tag_indices, numeric_indices,
                  text_indices, geo_indices, error_msg, qopts, geoshape_indices,
                  params, vector_indices, synonyms);
              if (!error_msg.empty() || first_hits.empty()) return {};
              cands.reserve(first_hits.size());
              total_scores.reserve(first_hits.size());
              for (auto& h : first_hits) {
                cands.push_back(std::move(h.doc_id));
                total_scores.push_back(h.score);
              }
              text_start_idx = 1;
            }
            std::vector<double> term_scores;
            std::vector<uint8_t> matched;

            for (size_t ti = text_start_idx; ti < simple_texts.size(); ti++) {
              const QueryNode* tn = simple_texts[ti];
              const std::string& term = tn->text_terms[0];
              matched.assign(cands.size(), 0);
              term_scores.assign(cands.size(), 0.0);
              if (!tn->field_name.empty()) {
                const auto* fspec = spec.FindField(tn->field_name);
                const auto* idx = text_indices.Get(tn->field_name);
                if (fspec && idx) {
                  bool use_stem = qopts.stem && !fspec->nostem &&
                                  IsSupportedStemLanguage(qopts.language);
                  idx->ScoreCandidatesForTerm(cands, term, use_stem, qopts.language,
                                              qopts.min_stem_len, fspec->weight, is_dismax,
                                              lookup_gstats(tn->field_name),
                                              term_scores, matched);
                }
              } else {
                for (const auto& f : spec.fields) {
                  if (f.type != FieldType::kText) continue;
                  if (!infield_set.empty() && infield_set.find(f.name) == infield_set.end()) continue;
                  const auto* idx = text_indices.Get(f.name);
                  if (!idx) continue;
                  bool use_stem = qopts.stem && !f.nostem &&
                                  IsSupportedStemLanguage(qopts.language);
                  idx->ScoreCandidatesForTerm(cands, term, use_stem, qopts.language,
                                              qopts.min_stem_len, f.weight, is_dismax,
                                              lookup_gstats(f.name),
                                              term_scores, matched);
                }
              }
              size_t w = 0;
              for (size_t i = 0; i < cands.size(); i++) {
                if (matched[i]) {
                  if (w != i) cands[w] = std::move(cands[i]);
                  total_scores[w] = total_scores[i] + term_scores[i];
                  w++;
                }
              }
              cands.resize(w);
              total_scores.resize(w);
              if (cands.empty()) return {};
            }

            std::vector<ScoredResult> out;
            out.reserve(cands.size());
            for (size_t i = 0; i < cands.size(); i++) {
              out.push_back({std::move(cands[i]), total_scores[i]});
            }
            return out;
          }
        }
      }

      auto left = EvaluateQueryScored(node.children[0], spec, doc_store,
                                       tag_indices, numeric_indices,
                                       text_indices, geo_indices,
                                       error_msg, qopts, geoshape_indices, params, vector_indices,
                               synonyms);
      if (!error_msg.empty()) return {};
      auto right = EvaluateQueryScored(node.children[1], spec, doc_store,
                                        tag_indices, numeric_indices,
                                        text_indices, geo_indices,
                                        error_msg, qopts, geoshape_indices, params, vector_indices,
                               synonyms);
      if (!error_msg.empty()) return {};
      auto merged = ScoredIntersect(left, right);
      if ((qopts.has_slop || qopts.inorder) && !merged.empty()) {
        std::string field_name;
        bool has_field = false;
        std::vector<std::string> terms;
        if (CollectSimpleAndTerms(node, field_name, has_field, terms) && terms.size() >= 2) {
          auto prox = LookupProximityMatches(field_name, terms, spec, text_indices, qopts);
          std::unordered_set<std::string> prox_set(prox.begin(), prox.end());
          merged.erase(std::remove_if(merged.begin(), merged.end(),
                                      [&](const ScoredResult& r) {
                                        return prox_set.find(r.doc_id) == prox_set.end();
                                      }),
                       merged.end());
        }
      }
      return merged;
    }

    case QueryNode::Type::kOr: {
      if (node.children.size() != 2) {
        error_msg = "ERR internal: OR requires 2 children";
        return {};
      }
      auto left = EvaluateQueryScored(node.children[0], spec, doc_store,
                                       tag_indices, numeric_indices,
                                       text_indices, geo_indices,
                                       error_msg, qopts, geoshape_indices, params, vector_indices,
                               synonyms);
      if (!error_msg.empty()) return {};
      auto right = EvaluateQueryScored(node.children[1], spec, doc_store,
                                        tag_indices, numeric_indices,
                                        text_indices, geo_indices,
                                        error_msg, qopts, geoshape_indices, params, vector_indices,
                               synonyms);
      if (!error_msg.empty()) return {};
      return ScoredUnion(left, right);
    }

    case QueryNode::Type::kNot: {
      if (node.children.size() != 1) {
        error_msg = "ERR internal: NOT requires 1 child";
        return {};
      }
      auto all_ids = doc_store.AllIds();
      std::vector<ScoredResult> all;
      all.reserve(all_ids.size());
      for (auto& id : all_ids) all.push_back({id, 1.0});
      auto child = EvaluateQueryScored(node.children[0], spec, doc_store,
                                        tag_indices, numeric_indices,
                                        text_indices, geo_indices,
                                        error_msg, qopts, geoshape_indices, params, vector_indices,
                               synonyms);
      if (!error_msg.empty()) return {};
      return ScoredDifference(all, child);
    }
  }
  error_msg = "ERR internal: unknown query node type";
  return {};
}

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
  auto res = EvaluateQueryScoredImpl(node, spec, doc_store, tag_indices,
                                     numeric_indices, text_indices, geo_indices,
                                     error_msg, qopts, geoshape_indices, params,
                                     vector_indices, synonyms);
  if (error_msg.empty() && !res.empty() && doc_store.HasExpiringDocs()) {
    int64_t now_ms = DocumentStore::CurrentEpochMs();
    res.erase(std::remove_if(res.begin(), res.end(),
                             [&](const ScoredResult& sr) {
                               return doc_store.IsExpired(sr.doc_id, now_ms);
                             }),
              res.end());
  }
  return res;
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
