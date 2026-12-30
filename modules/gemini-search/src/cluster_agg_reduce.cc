#include "cluster_agg_reduce.h"

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <ctime>
#include <iterator>
#include <limits>
#include <random>
#include <string_view>
#include <unordered_set>

namespace gemini_search {

namespace {

int64_t AggMonotonicMs() {
  struct timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return static_cast<int64_t>(ts.tv_sec) * 1000LL + static_cast<int64_t>(ts.tv_nsec) / 1000000LL;
}

// Fast 64-bit hash (FNV-1a 64-bit + SplitMix64 finalizer for uniform HLL bits)
uint64_t Hash64(const std::string& s) {
  uint64_t h = 14695981039346656037ULL;
  for (unsigned char c : s) {
    h ^= static_cast<uint64_t>(c);
    h *= 1099511628211ULL;
  }
  h ^= h >> 30;
  h *= 0xbf58476d1ce4e5b9ULL;
  h ^= h >> 27;
  h *= 0x94d049bb133111ebULL;
  h ^= h >> 31;
  return h;
}

uint8_t LeadingZerosPlusOne(uint64_t w, int bits) {
  uint8_t rho = 1;
  uint64_t mask = 1ULL << (bits - 1);
  while (rho <= bits && (w & mask) == 0) {
    rho++;
    mask >>= 1;
  }
  return rho;
}

void CompressCentroids(std::vector<std::pair<double, double>>& centroids, size_t max_centroids) {
  if (centroids.size() <= max_centroids) return;
  std::sort(centroids.begin(), centroids.end(),
            [](const auto& a, const auto& b) { return a.first < b.first; });

  double total_weight = 0.0;
  for (const auto& [m, w] : centroids) total_weight += w;
  if (total_weight <= 0.0) return;

  // T-Digest k1 scaling: finer resolution near tails (q -> 0 and q -> 1), coarser in middle
  std::vector<std::pair<double, double>> merged;
  merged.reserve(max_centroids);

  double delta = static_cast<double>(max_centroids);
  double cum_w = 0.0;
  double cur_mean = centroids[0].first;
  double cur_w = centroids[0].second;
  constexpr double kPi = 3.14159265358979323846;

  auto KScale = [delta](double q) -> double {
    double clamped = std::clamp(q, 0.0, 1.0);
    return (delta / (2.0 * kPi)) * std::asin(2.0 * clamped - 1.0);
  };

  double k_limit = KScale(0.0) + 1.0;

  for (size_t i = 1; i < centroids.size(); i++) {
    double next_w = centroids[i].second;
    double q_after = (cum_w + cur_w + next_w) / total_weight;
    if (KScale(q_after) <= k_limit) {
      double new_w = cur_w + next_w;
      cur_mean = (cur_mean * cur_w + centroids[i].first * next_w) / new_w;
      cur_w = new_w;
    } else {
      merged.emplace_back(cur_mean, cur_w);
      cum_w += cur_w;
      k_limit = KScale(cum_w / total_weight) + 1.0;
      cur_mean = centroids[i].first;
      cur_w = next_w;
    }
  }
  merged.emplace_back(cur_mean, cur_w);
  centroids = std::move(merged);
}

std::string MakeGroupKey(const AggRow& row, const std::vector<std::string>& gb_fields) {
  std::string key;
  for (const auto& gf : gb_fields) {
    auto fit = row.find(gf);
    std::string_view val = (fit != row.end()) ? std::string_view(fit->second) : std::string_view{};
    AppendGroupKeyPart(key, val);
  }
  return key;
}

}  // namespace

// ============================================================================
// HyperLogLog Sketch (14-bit, 16,384 registers)
// ============================================================================

void HllSketch::Add(const std::string& val) {
  uint64_t h = Hash64(val);
  uint16_t idx = static_cast<uint16_t>(h >> (64 - kPrecision));
  uint64_t rem = h & ((1ULL << (64 - kPrecision)) - 1ULL);
  uint8_t rho = LeadingZerosPlusOne(rem, 64 - static_cast<int>(kPrecision));

  if (is_dense) {
    if (rho > dense[idx]) dense[idx] = rho;
    return;
  }

  sparse.emplace_back(idx, rho);
  if (sparse.size() > kSparseThreshold * 2) {
    Compact();
  }
}

void HllSketch::Compact() {
  if (is_dense || sparse.empty()) return;
  std::sort(sparse.begin(), sparse.end(), [](const auto& a, const auto& b) {
    if (a.first != b.first) return a.first < b.first;
    return a.second > b.second;
  });
  size_t out = 0;
  for (size_t i = 0; i < sparse.size(); i++) {
    if (out == 0 || sparse[i].first != sparse[out - 1].first) {
      sparse[out++] = sparse[i];
    }
  }
  sparse.resize(out);

  if (sparse.size() > kSparseThreshold) {
    dense.assign(kNumRegs, 0);
    for (const auto& [idx, rho] : sparse) {
      if (idx < kNumRegs && rho > dense[idx]) dense[idx] = rho;
    }
    sparse.clear();
    sparse.shrink_to_fit();
    is_dense = true;
  }
}

void HllSketch::Merge(const HllSketch& other) {
  if (other.is_dense) {
    if (!is_dense) {
      dense.assign(kNumRegs, 0);
      for (const auto& [idx, rho] : sparse) {
        if (idx < kNumRegs && rho > dense[idx]) dense[idx] = rho;
      }
      sparse.clear();
      is_dense = true;
    }
    if (other.dense.size() == kNumRegs) {
      for (size_t i = 0; i < kNumRegs; i++) {
        if (other.dense[i] > dense[i]) dense[i] = other.dense[i];
      }
    }
    return;
  }

  if (is_dense) {
    for (const auto& [idx, rho] : other.sparse) {
      if (idx < kNumRegs && rho > dense[idx]) dense[idx] = rho;
    }
    return;
  }

  sparse.insert(sparse.end(), other.sparse.begin(), other.sparse.end());
  if (sparse.size() > kSparseThreshold) {
    Compact();
  }
}

double HllSketch::Estimate() const {
  double m = static_cast<double>(kNumRegs);
  double alpha_m = 0.7213 / (1.0 + 1.079 / m);

  double inv_sum = 0.0;
  size_t zero_regs = 0;

  if (is_dense && dense.size() == kNumRegs) {
    for (size_t i = 0; i < kNumRegs; i++) {
      uint8_t r = dense[i];
      if (r == 0) zero_regs++;
      inv_sum += std::ldexp(1.0, -static_cast<int>(r));
    }
  } else {
    // Deduplicate sparse on-the-fly into a temp map if not compacted
    std::unordered_map<uint16_t, uint8_t> regs;
    regs.reserve(sparse.size());
    for (const auto& [idx, rho] : sparse) {
      if (idx >= kNumRegs || rho == 0) continue;
      auto it = regs.find(idx);
      if (it == regs.end() || rho > it->second) regs[idx] = rho;
    }
    zero_regs = kNumRegs - regs.size();
    inv_sum = static_cast<double>(zero_regs);
    for (const auto& [idx, rho] : regs) {
      inv_sum += std::ldexp(1.0, -static_cast<int>(rho));
    }
  }

  double raw_est = alpha_m * m * m / inv_sum;
  // Small range correction (Linear Counting)
  if (raw_est <= 2.5 * m && zero_regs > 0) {
    return m * std::log(m / static_cast<double>(zero_regs));
  }
  return raw_est;
}

// ============================================================================
// Quantile Sketch (Exact <= 4096, T-Digest Centroids > 4096)
// ============================================================================

void QuantileSketch::Add(double v) {
  if (!std::isfinite(v)) return;
  if (!is_compressed) {
    exact_vals.push_back(v);
    if (exact_vals.size() > kExactLimit) {
      centroids.reserve(exact_vals.size());
      for (double x : exact_vals) centroids.emplace_back(x, 1.0);
      exact_vals.clear();
      exact_vals.shrink_to_fit();
      is_compressed = true;
      CompressCentroids(centroids, kMaxCentroids);
    }
  } else {
    centroids.emplace_back(v, 1.0);
    if (centroids.size() > kMaxCentroids * 4) {
      CompressCentroids(centroids, kMaxCentroids);
    }
  }
}

void QuantileSketch::FinalizeMap() {
  if (!is_compressed) {
    std::sort(exact_vals.begin(), exact_vals.end());
  } else {
    CompressCentroids(centroids, kMaxCentroids);
  }
}

void QuantileSketch::Merge(const QuantileSketch& other) {
  if (other.Empty()) return;
  if (!is_compressed && !other.is_compressed &&
      exact_vals.size() + other.exact_vals.size() <= kExactLimit) {
    exact_vals.insert(exact_vals.end(), other.exact_vals.begin(), other.exact_vals.end());
    return;
  }

  // Promote to centroid representation
  if (!is_compressed) {
    centroids.reserve(exact_vals.size() + other.exact_vals.size() + other.centroids.size());
    for (double x : exact_vals) centroids.emplace_back(x, 1.0);
    exact_vals.clear();
    is_compressed = true;
  }
  if (!other.is_compressed) {
    for (double x : other.exact_vals) centroids.emplace_back(x, 1.0);
  } else {
    centroids.insert(centroids.end(), other.centroids.begin(), other.centroids.end());
  }
  CompressCentroids(centroids, kMaxCentroids);
}

double QuantileSketch::Quantile(double pct) const {
  double q = std::clamp(pct, 0.0, 1.0);
  if (!is_compressed) {
    if (exact_vals.empty()) return 0.0;
    std::vector<double> sorted = exact_vals;
    std::sort(sorted.begin(), sorted.end());
    size_t idx = static_cast<size_t>(q * static_cast<double>(sorted.size() - 1));
    if (idx >= sorted.size()) idx = sorted.size() - 1;
    return sorted[idx];
  }
  if (centroids.empty()) return 0.0;
  std::vector<std::pair<double, double>> sorted = centroids;
  std::sort(sorted.begin(), sorted.end(),
            [](const auto& a, const auto& b) { return a.first < b.first; });
  double total_w = 0.0;
  for (const auto& [m, w] : sorted) total_w += w;
  if (total_w <= 0.0) return sorted.front().first;

  double target = q * total_w;
  if (target <= sorted.front().second * 0.5) return sorted.front().first;
  if (target >= total_w - sorted.back().second * 0.5) return sorted.back().first;

  double cum = sorted[0].second * 0.5;
  for (size_t i = 0; i + 1 < sorted.size(); i++) {
    double step = (sorted[i].second + sorted[i + 1].second) * 0.5;
    if (cum + step >= target) {
      double frac = (step > 0.0) ? ((target - cum) / step) : 0.0;
      return sorted[i].first + frac * (sorted[i + 1].first - sorted[i].first);
    }
    cum += step;
  }
  return sorted.back().first;
}

// ============================================================================
// Pure C++ Pipeline Primitives (shared by standalone & Cluster Coordinator)
// ============================================================================

bool TryParseAggDouble(const std::string& s, double& out) {
  if (s.empty()) return false;
  char* ep = nullptr;
  out = std::strtod(s.c_str(), &ep);
  return ep != s.c_str() && *ep == '\0' && std::isfinite(out);
}

void ApplyAggLimit(std::vector<AggRow>& rows, long long offset, long long count) {
  if (offset < 0) offset = 0;
  if (count == 0) {
    rows.clear();
    return;
  }
  size_t total = rows.size();
  size_t off = static_cast<size_t>(offset);
  if (off >= total) {
    rows.clear();
    return;
  }
  size_t end_idx = total;
  if (count > 0) {
    size_t cnt = static_cast<size_t>(count);
    if (cnt < total - off) {
      end_idx = off + cnt;
    }
  }
  if (off == 0 && end_idx == total) return;
  rows = std::vector<AggRow>(std::make_move_iterator(rows.begin() + static_cast<ptrdiff_t>(off)),
                             std::make_move_iterator(rows.begin() + static_cast<ptrdiff_t>(end_idx)));
}

void ApplyAggSortby(std::vector<AggRow>& rows,
                    const std::vector<std::pair<std::string, bool>>& keys, long long max_rows) {
  if (keys.empty()) return;
  static const std::string kEmptyStr;
  // Strict weak ordering across mixed empty / numeric / non-numeric string values:
  // rank 0 = empty, rank 1 = finite numeric (sorted numerically), rank 2 = non-numeric string.
  auto cmp = [&](const AggRow& a, const AggRow& b) {
    for (const auto& [field, desc] : keys) {
      auto ait = a.find(field);
      auto bit = b.find(field);
      const std::string& va = (ait != a.end()) ? ait->second : kEmptyStr;
      const std::string& vb = (bit != b.end()) ? bit->second : kEmptyStr;
      if (va == vb) continue;

      double na = 0.0, nb = 0.0;
      int rank_a = va.empty() ? 0 : (TryParseAggDouble(va, na) ? 1 : 2);
      int rank_b = vb.empty() ? 0 : (TryParseAggDouble(vb, nb) ? 1 : 2);
      if (rank_a != rank_b) {
        return desc ? (rank_a > rank_b) : (rank_a < rank_b);
      }
      if (rank_a == 1) {
        if (na == nb) continue;
        return desc ? (na > nb) : (na < nb);
      }
      return desc ? (va > vb) : (va < vb);
    }
    return false;
  };
  if (max_rows > 0 && static_cast<size_t>(max_rows) < rows.size()) {
    std::partial_sort(rows.begin(), rows.begin() + static_cast<ptrdiff_t>(max_rows), rows.end(),
                      cmp);
    rows.resize(static_cast<size_t>(max_rows));
  } else {
    std::sort(rows.begin(), rows.end(), cmp);
  }
}

bool ApplyAggGroupby(std::vector<AggRow>& rows, const std::vector<std::string>& gb_fields,
                     const std::vector<ReduceOp>& reducers, std::string& error_out) {
  std::vector<PartialGroup> partial;
  if (!BuildPartialGroups(rows, gb_fields, reducers, AggGroupLimits{}, partial, error_out)) {
    return false;
  }

  std::vector<AggRow> out;
  out.reserve(partial.size());
  for (auto& pg : partial) {
    AggRow row;
    for (const auto& [k, v] : pg.key_fields) row[k] = v;
    for (size_t ri = 0; ri < reducers.size() && ri < pg.reducers.size(); ri++) {
      row[reducers[ri].alias] = FinalizeReducerState(pg.reducers[ri], reducers[ri]);
    }
    out.push_back(std::move(row));
  }
  rows = std::move(out);
  return true;
}

void ApplyAggGroupby(std::vector<AggRow>& rows, const std::vector<std::string>& gb_fields,
                     const std::vector<ReduceOp>& reducers) {
  std::string ignored_err;
  (void)ApplyAggGroupby(rows, gb_fields, reducers, ignored_err);
}

namespace {

bool ExecuteApplyStage(std::vector<AggRow>& rows, const PipelineStage& stage, int64_t deadline_ms,
                       std::string& error_out) {
  ExprNode expr;
  if (!ParseExpr(stage.apply_expr, expr, error_out)) return false;
  for (size_t i = 0; i < rows.size(); i++) {
    if (deadline_ms > 0 && (i & 1023) == 1023 && AggMonotonicMs() > deadline_ms) {
      error_out = "ERR query timeout";
      return false;
    }
    ExprValue val;
    if (!TryEvalExpr(expr, rows[i], deadline_ms, val, error_out)) return false;
    rows[i][stage.apply_alias] = val.AsString();
  }
  return true;
}

bool ExecuteFilterStage(std::vector<AggRow>& rows, const PipelineStage& stage, int64_t deadline_ms,
                        std::string& error_out) {
  ExprNode expr;
  if (!ParseExpr(stage.filter_expr, expr, error_out)) return false;
  std::vector<AggRow> kept;
  kept.reserve(rows.size());
  for (size_t i = 0; i < rows.size(); i++) {
    if (deadline_ms > 0 && (i & 1023) == 1023 && AggMonotonicMs() > deadline_ms) {
      error_out = "ERR query timeout";
      return false;
    }
    ExprValue val;
    if (!TryEvalExpr(expr, rows[i], deadline_ms, val, error_out)) return false;
    if (val.Truthy()) kept.push_back(std::move(rows[i]));
  }
  rows = std::move(kept);
  return true;
}

}  // namespace

bool ExecuteAggPipelineStages(std::vector<AggRow>& rows, std::span<const PipelineStage> stages, int64_t deadline_ms,
                              std::string& error_out) {
  for (const auto& stage : stages) {
    if (deadline_ms > 0 && AggMonotonicMs() > deadline_ms) {
      error_out = "ERR query timeout";
      return false;
    }
    switch (stage.type) {
      case PipelineStageType::kLoad:
        break;
      case PipelineStageType::kApply:
        if (!ExecuteApplyStage(rows, stage, deadline_ms, error_out)) return false;
        break;
      case PipelineStageType::kFilter:
        if (!ExecuteFilterStage(rows, stage, deadline_ms, error_out)) return false;
        break;
      case PipelineStageType::kGroupby:
        if (stage.groupby_fields.empty() && stage.reducers.empty()) break;
        if (!ApplyAggGroupby(rows, stage.groupby_fields, stage.reducers, error_out)) return false;
        break;
      case PipelineStageType::kSortby:
        ApplyAggSortby(rows, stage.sortby_keys, stage.sortby_max);
        break;
      case PipelineStageType::kLimit:
        ApplyAggLimit(rows, stage.limit_offset, stage.limit_count);
        break;
    }
  }
  return true;
}

namespace {

bool CollectExprRefsInto(const std::string& expr_str, const std::unordered_set<std::string>& produced,
                         std::unordered_set<std::string>& needed) {
  ExprNode node;
  std::string parse_err;
  if (!ParseExpr(expr_str, node, parse_err)) return false;
  std::unordered_set<std::string> refs;
  CollectExprFieldRefs(node, refs);
  for (const auto& ref : refs) {
    if (!produced.count(ref)) needed.insert(ref);
  }
  return true;
}

bool CollectStageInputRefs(const PipelineStage& stage, std::unordered_set<std::string>& produced,
                           std::unordered_set<std::string>& needed) {
  switch (stage.type) {
    case PipelineStageType::kApply:
      if (!CollectExprRefsInto(stage.apply_expr, produced, needed)) return false;
      produced.insert(stage.apply_alias);
      return true;
    case PipelineStageType::kFilter:
      return CollectExprRefsInto(stage.filter_expr, produced, needed);
    case PipelineStageType::kSortby:
      for (const auto& [key, desc] : stage.sortby_keys) {
        (void)desc;
        if (!produced.count(key)) needed.insert(key);
      }
      return true;
    case PipelineStageType::kLoad:
    case PipelineStageType::kLimit:
    case PipelineStageType::kGroupby:
      return true;
  }
  return true;
}

void PopulateRawGroupbyProjection(const std::vector<PipelineStage>& stages, ClusterAggPlanSplit& split) {
  constexpr size_t kMaxWireProjectedFields = 4096;
  constexpr size_t kMaxWireFieldNameBytes = 4096;
  for (size_t i = 0; i < stages.size(); ++i) {
    if (stages[i].type != PipelineStageType::kGroupby) continue;
    if (stages[i].groupby_fields.empty() && stages[i].reducers.empty()) continue;
    auto projected = CollectRequiredFieldsBeforeGroupby(std::span<const PipelineStage>(stages.data(), i), stages[i]);
    if (!projected || projected->size() > kMaxWireProjectedFields) return;
    for (const auto& f : *projected) {
      if (f.size() > kMaxWireFieldNameBytes) return;
    }
    split.raw_has_projection = true;
    split.raw_projected_fields = std::move(*projected);
    return;
  }
}

bool UpdateNumericReducer(PartialReducerState& st, const ReduceOp& op, const std::string& fval) {
  double val = 0.0;
  if (!TryParseAggDouble(fval, val)) return true;
  if (op.func == ReduceFunc::kSum) {
    st.sum += val;
    st.has_val = true;
  } else if (op.func == ReduceFunc::kAvg) {
    st.sum += val;
    st.count++;
  } else if (op.func == ReduceFunc::kMin) {
    if (!st.has_val || val < st.min_val) {
      st.min_val = val;
      st.has_val = true;
    }
  } else if (op.func == ReduceFunc::kMax) {
    if (!st.has_val || val > st.max_val) {
      st.max_val = val;
      st.has_val = true;
    }
  } else if (op.func == ReduceFunc::kStddev) {
    st.count++;
    double delta = val - st.mean;
    st.mean += delta / static_cast<double>(st.count);
    double delta2 = val - st.mean;
    st.m2 += delta * delta2;
  } else if (op.func == ReduceFunc::kQuantile) {
    st.quantile.Add(val);
  }
  return true;
}

void UpdateFirstValueReducer(PartialReducerState& st, const ReduceOp& op, const AggRow& row, const std::string& fval) {
  if (!op.first_value_by.empty()) {
    double sv = 0.0;
    auto sit = row.find(op.first_value_by);
    if (sit != row.end()) TryParseAggDouble(sit->second, sv);
    if (!st.has_val || (op.first_value_desc ? (sv > st.first_sort_val) : (sv < st.first_sort_val)) ||
        (sv == st.first_sort_val && fval < st.first_val)) {
      st.has_val = true;
      st.first_val = fval;
      st.first_sort_val = sv;
    }
  } else if (!st.has_val) {
    st.has_val = true;
    st.first_val = fval;
  }
}

void UpdateRandomSampleReducer(PartialReducerState& st, const ReduceOp& op, const std::string& fval,
                               std::mt19937_64& rng) {
  size_t k = (op.random_sample_count > 0) ? static_cast<size_t>(op.random_sample_count) : 0;
  st.count++;
  if (k == 0) return;
  if (st.str_vals.size() < k) {
    st.str_vals.push_back(fval);
    return;
  }
  uint64_t j = rng() % st.count;
  if (j < k) st.str_vals[static_cast<size_t>(j)] = fval;
}

bool UpdatePartialReducer(PartialReducerState& st, const ReduceOp& op, const AggRow& row,
                          std::unordered_set<std::string>& dset, std::mt19937_64& rng, const AggGroupLimits& limits,
                          std::string& error_out) {
  if (op.func == ReduceFunc::kCount) {
    st.count++;
    return true;
  }
  auto fit = row.find(op.field);
  if (fit == row.end()) return true;
  const std::string& fval = fit->second;

  switch (op.func) {
    case ReduceFunc::kCount:
      return true;
    case ReduceFunc::kCountDistinct:
      if (dset.find(fval) != dset.end()) return true;
      if (limits.max_distinct_per_group > 0 && dset.size() >= limits.max_distinct_per_group) {
        error_out =
            "ERR aggregate exceeded COUNT_DISTINCT per-group limit (use COUNT_DISTINCTISH for high cardinality)";
        return false;
      }
      dset.insert(fval);
      st.str_vals.push_back(fval);
      return true;
    case ReduceFunc::kCountDistinctish:
      st.hll.Add(fval);
      return true;
    case ReduceFunc::kTolist:
      if (limits.max_list_per_group > 0 && st.str_vals.size() >= limits.max_list_per_group) {
        error_out = "ERR aggregate exceeded TOLIST per-group limit";
        return false;
      }
      st.str_vals.push_back(fval);
      return true;
    case ReduceFunc::kFirstValue:
      UpdateFirstValueReducer(st, op, row, fval);
      return true;
    case ReduceFunc::kRandomSample:
      UpdateRandomSampleReducer(st, op, fval, rng);
      return true;
    case ReduceFunc::kSum:
    case ReduceFunc::kAvg:
    case ReduceFunc::kMin:
    case ReduceFunc::kMax:
    case ReduceFunc::kStddev:
    case ReduceFunc::kQuantile:
      return UpdateNumericReducer(st, op, fval);
  }
  return true;
}

bool MergeGroupReducerWithLimits(PartialReducerState& dst, const PartialReducerState& src, const ReduceOp& op,
                                 std::unordered_set<std::string>& dset, const AggGroupLimits& limits,
                                 std::string& error_out) {
  if (op.func == ReduceFunc::kCountDistinct) {
    const size_t max_merged = limits.max_distinct_per_group == 0
                                  ? 0
                                  : (limits.max_distinct_per_group > std::numeric_limits<size_t>::max() / 2
                                         ? std::numeric_limits<size_t>::max()
                                         : limits.max_distinct_per_group * 2);
    for (const auto& v : src.str_vals) {
      if (dset.find(v) != dset.end()) continue;
      if (max_merged > 0 && dset.size() >= max_merged) {
        error_out =
            "ERR cluster aggregate exceeded COUNT_DISTINCT per-group limit "
            "(use COUNT_DISTINCTISH for high cardinality)";
        return false;
      }
      dset.insert(v);
    }
    return true;
  }
  if (op.func == ReduceFunc::kTolist) {
    if (limits.max_list_per_group > 0 && (dst.str_vals.size() > limits.max_list_per_group ||
                                          src.str_vals.size() > limits.max_list_per_group - dst.str_vals.size())) {
      error_out = "ERR cluster aggregate exceeded TOLIST per-group limit";
      return false;
    }
    dst.str_vals.insert(dst.str_vals.end(), src.str_vals.begin(), src.str_vals.end());
    return true;
  }
  MergeReducerState(dst, src, op);
  return true;
}

}  // namespace

std::optional<std::vector<std::string>> CollectRequiredFieldsBeforeGroupby(std::span<const PipelineStage> pre_stages,
                                                                           const PipelineStage& groupby_stage) {
  std::unordered_set<std::string> produced;
  std::unordered_set<std::string> needed;
  for (const auto& stage : pre_stages) {
    if (!CollectStageInputRefs(stage, produced, needed)) return std::nullopt;
  }
  for (const auto& gf : groupby_stage.groupby_fields) {
    if (!produced.count(gf)) needed.insert(gf);
  }
  for (const auto& op : groupby_stage.reducers) {
    if (op.func != ReduceFunc::kCount && !produced.count(op.field)) needed.insert(op.field);
    if (op.func == ReduceFunc::kFirstValue && !op.first_value_by.empty() && !produced.count(op.first_value_by)) {
      needed.insert(op.first_value_by);
    }
  }
  std::vector<std::string> out(needed.begin(), needed.end());
  std::sort(out.begin(), out.end());
  return out;
}

// ============================================================================
// ClusterAggPlanner: Pipeline Split (Map Pushdown vs Coordinator Reduce)
// ============================================================================

ClusterAggPlanSplit SplitAggPipeline(const std::vector<PipelineStage>& stages, bool has_knn) {
  ClusterAggPlanSplit split;

  // For KNN queries inside FT.AGGREGATE, global top-K selection must occur before any
  // GROUPBY/APPLY/FILTER/SORTBY/LIMIT, so shards return local KNN rows and Coordinator runs pipeline.
  if (has_knn) {
    split.mode = ClusterAggPlanSplit::Mode::kRawRows;
    split.reduce_stages = stages;
    PopulateRawGroupbyProjection(stages, split);
    return split;
  }

  // Locate first GROUPBY stage, checking if any LIMIT, SORTBY ... MAX, or order-sensitive SORTBY precedes it
  size_t first_gb = stages.size();
  bool blocking_stage_before_gb = false;
  bool sortby_before_gb = false;
  for (size_t i = 0; i < stages.size(); i++) {
    if (stages[i].type == PipelineStageType::kLimit) {
      blocking_stage_before_gb = true;
    } else if (stages[i].type == PipelineStageType::kSortby) {
      sortby_before_gb = true;
      if (stages[i].sortby_max > 0) {
        // SORTBY ... MAX N truncates global dataset before grouping; cannot push down GROUPBY.
        blocking_stage_before_gb = true;
      }
    }
    if (stages[i].type == PipelineStageType::kGroupby &&
        (!stages[i].groupby_fields.empty() || !stages[i].reducers.empty())) {
      first_gb = i;
      break;
    }
  }

  // If SORTBY precedes GROUPBY and GROUPBY contains FIRST_VALUE without BY, global ordering matters.
  if (first_gb < stages.size() && sortby_before_gb) {
    for (const auto& op : stages[first_gb].reducers) {
      if (op.func == ReduceFunc::kFirstValue && op.first_value_by.empty()) {
        blocking_stage_before_gb = true;
        break;
      }
    }
  }

  if (first_gb < stages.size() && !blocking_stage_before_gb) {
    // Two-phase Map-Reduce:
    //   Map (shard): pre-GROUPBY LOAD/APPLY/FILTER + Partial Reduce of first GROUPBY
    //   Reduce (Coordinator): Merge partial groups + post-GROUPBY APPLY/FILTER/SORTBY/LIMIT/GROUPBY
    split.mode = ClusterAggPlanSplit::Mode::kMapReduceGroupby;
    for (size_t i = 0; i < first_gb; i++) {
      split.map_stages.push_back(stages[i]);
    }
    split.groupby_stage = stages[first_gb];
    for (size_t i = first_gb + 1; i < stages.size(); i++) {
      split.reduce_stages.push_back(stages[i]);
    }
    return split;
  }

  // No eligible GROUPBY: pure projection / filter / sort / limit mode
  // Push down leading LOAD, APPLY, FILTER stages to shards; optionally push down first SORTBY+LIMIT cap
  split.mode = ClusterAggPlanSplit::Mode::kRawRows;
  size_t cut = 0;
  while (cut < stages.size() &&
         (stages[cut].type == PipelineStageType::kLoad ||
          stages[cut].type == PipelineStageType::kApply ||
          stages[cut].type == PipelineStageType::kFilter)) {
    split.map_stages.push_back(stages[cut]);
    cut++;
  }

  auto ComputeSafeLimitCap = [](long long offset, long long count, size_t& cap_out,
                                bool& is_zero_out) -> bool {
    is_zero_out = false;
    if (count == 0) {
      cap_out = 0;
      is_zero_out = true;
      return true;
    }
    if (count < 0) return false;
    uint64_t off = (offset > 0) ? static_cast<uint64_t>(offset) : 0ULL;
    uint64_t cnt = static_cast<uint64_t>(count);
    if (off > static_cast<uint64_t>(std::numeric_limits<size_t>::max()) - cnt) {
      return false;
    }
    cap_out = static_cast<size_t>(off + cnt);
    return true;
  };

  // Check if next stage is SORTBY (possibly followed by LIMIT) for per-shard top-K pushdown
  if (cut < stages.size() && stages[cut].type == PipelineStageType::kSortby) {
    split.raw_has_sortby = true;
    split.raw_sortby_keys = stages[cut].sortby_keys;
    bool has_cap = false;
    size_t cap = 0;
    if (stages[cut].sortby_max > 0) {
      cap = static_cast<size_t>(stages[cut].sortby_max);
      has_cap = true;
    }
    if (cut + 1 < stages.size() && stages[cut + 1].type == PipelineStageType::kLimit) {
      size_t lim_cap = 0;
      bool lim_zero = false;
      if (ComputeSafeLimitCap(stages[cut + 1].limit_offset, stages[cut + 1].limit_count, lim_cap,
                              lim_zero)) {
        if (lim_zero) {
          split.raw_zero_limit = true;
          cap = 0;
          has_cap = true;
        } else {
          cap = has_cap ? std::min(cap, lim_cap) : lim_cap;
          has_cap = true;
        }
      }
    }
    split.raw_shard_limit = has_cap ? cap : 0;
  } else if (cut < stages.size() && stages[cut].type == PipelineStageType::kLimit &&
             cut + 1 == stages.size()) {
    size_t lim_cap = 0;
    bool lim_zero = false;
    if (ComputeSafeLimitCap(stages[cut].limit_offset, stages[cut].limit_count, lim_cap, lim_zero)) {
      if (lim_zero) {
        split.raw_zero_limit = true;
        split.raw_shard_limit = 0;
      } else {
        split.raw_shard_limit = lim_cap;
      }
    }
  }

  for (size_t i = cut; i < stages.size(); i++) {
    split.reduce_stages.push_back(stages[i]);
  }
  PopulateRawGroupbyProjection(stages, split);
  return split;
}

// ============================================================================
// Map & Reduce for All 12 Reducers
// ============================================================================

bool BuildPartialGroups(const std::vector<AggRow>& rows, const std::vector<std::string>& gb_fields,
                        const std::vector<ReduceOp>& reducers, const AggGroupLimits& limits,
                        std::vector<PartialGroup>& out_groups, std::string& error_out) {
  out_groups.clear();

  // Map group_key -> index in out_groups
  std::unordered_map<std::string, size_t> group_idx;
  // Auxiliary distinct sets for O(1) dedup per (group, reducer) during Map
  std::vector<std::vector<std::unordered_set<std::string>>> distinct_sets;
  // Deterministic per-Map RNG for Reservoir Sampling (RANDOM_SAMPLE)
  std::mt19937_64 rng(0x517CC1B727220A95ULL ^ static_cast<uint64_t>(rows.size()));

  for (const auto& row : rows) {
    std::string gk = MakeGroupKey(row, gb_fields);
    auto git = group_idx.find(gk);
    size_t gi = 0;
    if (git == group_idx.end()) {
      if (limits.max_groups > 0 && out_groups.size() >= limits.max_groups) {
        error_out = "ERR cluster aggregate exceeded CLUSTER_AGG_MAX_GROUPS limit";
        return false;
      }
      gi = out_groups.size();
      group_idx.emplace(gk, gi);

      PartialGroup pg;
      pg.group_key = std::move(gk);
      pg.key_fields.reserve(gb_fields.size());
      for (const auto& gf : gb_fields) {
        auto fit = row.find(gf);
        pg.key_fields.emplace_back(gf, (fit != row.end()) ? fit->second : "");
      }
      pg.reducers.resize(reducers.size());
      for (size_t ri = 0; ri < reducers.size(); ri++) {
        pg.reducers[ri].func = reducers[ri].func;
      }
      out_groups.push_back(std::move(pg));
      distinct_sets.emplace_back(reducers.size());
    } else {
      gi = git->second;
    }

    auto& pg = out_groups[gi];
    for (size_t ri = 0; ri < reducers.size(); ri++) {
      if (!UpdatePartialReducer(pg.reducers[ri], reducers[ri], row, distinct_sets[gi][ri], rng, limits, error_out)) {
        out_groups.clear();
        return false;
      }
    }
  }

  for (auto& pg : out_groups) {
    for (auto& st : pg.reducers) {
      if (st.func == ReduceFunc::kCountDistinctish) {
        st.hll.Compact();
      } else if (st.func == ReduceFunc::kQuantile) {
        st.quantile.FinalizeMap();
      }
    }
  }
  return true;
}

bool BuildPartialGroups(const std::vector<AggRow>& rows, const std::vector<std::string>& gb_fields,
                        const std::vector<ReduceOp>& reducers, size_t max_groups, std::vector<PartialGroup>& out_groups,
                        std::string& error_out) {
  AggGroupLimits limits;
  limits.max_groups = max_groups;
  return BuildPartialGroups(rows, gb_fields, reducers, limits, out_groups, error_out);
}

void MergeReducerState(PartialReducerState& dst, const PartialReducerState& src,
                       const ReduceOp& op) {
  switch (op.func) {
    case ReduceFunc::kCount:
      dst.count += src.count;
      break;
    case ReduceFunc::kSum:
      if (src.has_val) {
        dst.sum += src.sum;
        dst.has_val = true;
      }
      break;
    case ReduceFunc::kAvg:
      dst.sum += src.sum;
      dst.count += src.count;
      break;
    case ReduceFunc::kMin:
      if (src.has_val && (!dst.has_val || src.min_val < dst.min_val)) {
        dst.min_val = src.min_val;
        dst.has_val = true;
      }
      break;
    case ReduceFunc::kMax:
      if (src.has_val && (!dst.has_val || src.max_val > dst.max_val)) {
        dst.max_val = src.max_val;
        dst.has_val = true;
      }
      break;
    case ReduceFunc::kStddev: {
      // Chan's parallel variance merge algorithm (numerically stable)
      if (src.count == 0) break;
      if (dst.count == 0) {
        dst.count = src.count;
        dst.mean = src.mean;
        dst.m2 = src.m2;
        break;
      }
      double na = static_cast<double>(dst.count);
      double nb = static_cast<double>(src.count);
      double n = na + nb;
      double delta = src.mean - dst.mean;
      dst.mean = dst.mean + delta * (nb / n);
      dst.m2 = dst.m2 + src.m2 + delta * delta * (na * nb / n);
      dst.count += src.count;
      break;
    }
    case ReduceFunc::kCountDistinct: {
      // Uncapped direct merge for callers invoking MergeReducerState directly;
      // MergeAndFinalizeGroups enforces explicit per-group limits before returning.
      std::unordered_set<std::string> seen(dst.str_vals.begin(), dst.str_vals.end());
      for (const auto& v : src.str_vals) {
        if (seen.insert(v).second) dst.str_vals.push_back(v);
      }
      break;
    }
    case ReduceFunc::kCountDistinctish: {
      dst.hll.Merge(src.hll);
      break;
    }
    case ReduceFunc::kTolist: {
      dst.str_vals.insert(dst.str_vals.end(), src.str_vals.begin(), src.str_vals.end());
      break;
    }
    case ReduceFunc::kFirstValue: {
      if (!src.has_val) break;
      if (!op.first_value_by.empty()) {
        if (!dst.has_val ||
            (op.first_value_desc ? (src.first_sort_val > dst.first_sort_val)
                                 : (src.first_sort_val < dst.first_sort_val)) ||
            (src.first_sort_val == dst.first_sort_val && src.first_val < dst.first_val)) {
          dst.has_val = true;
          dst.first_val = src.first_val;
          dst.first_sort_val = src.first_sort_val;
        }
      } else if (!dst.has_val) {
        dst.has_val = true;
        dst.first_val = src.first_val;
      }
      break;
    }
    case ReduceFunc::kQuantile: {
      dst.quantile.Merge(src.quantile);
      break;
    }
    case ReduceFunc::kRandomSample: {
      if (src.count == 0) break;
      size_t k = (op.random_sample_count > 0) ? static_cast<size_t>(op.random_sample_count) : 0;
      if (k == 0) {
        dst.count += src.count;
        break;
      }
      if (dst.count == 0) {
        dst.count = src.count;
        dst.str_vals = src.str_vals;
        if (dst.str_vals.size() > k) dst.str_vals.resize(k);
        break;
      }
      uint64_t total_n = dst.count + src.count;
      if (dst.str_vals.size() + src.str_vals.size() <= k) {
        dst.str_vals.insert(dst.str_vals.end(), src.str_vals.begin(), src.str_vals.end());
        dst.count = total_n;
        break;
      }
      // Statistically unbiased weighted merge of two reservoir samples of populations dst.count & src.count:
      // draw k items without replacement choosing from dst with prob rem_a / (rem_a + rem_b)
      std::mt19937_64 rng(0x9E3779B97F4A7C15ULL ^ (dst.count * 1315423911ULL) ^ src.count);
      std::vector<std::string> pool_a = dst.str_vals;
      std::vector<std::string> pool_b = src.str_vals;
      std::shuffle(pool_a.begin(), pool_a.end(), rng);
      std::shuffle(pool_b.begin(), pool_b.end(), rng);
      uint64_t rem_a = dst.count;
      uint64_t rem_b = src.count;
      size_t ia = 0, ib = 0;
      std::vector<std::string> merged;
      merged.reserve(k);
      while (merged.size() < k && (ia < pool_a.size() || ib < pool_b.size())) {
        if (ia >= pool_a.size()) {
          merged.push_back(std::move(pool_b[ib++]));
          if (rem_b > 0) rem_b--;
        } else if (ib >= pool_b.size()) {
          merged.push_back(std::move(pool_a[ia++]));
          if (rem_a > 0) rem_a--;
        } else {
          uint64_t tot = rem_a + rem_b;
          uint64_t pick = (tot > 0) ? (rng() % tot) : 0;
          if (pick < rem_a) {
            merged.push_back(std::move(pool_a[ia++]));
            if (rem_a > 0) rem_a--;
          } else {
            merged.push_back(std::move(pool_b[ib++]));
            if (rem_b > 0) rem_b--;
          }
        }
      }
      dst.str_vals = std::move(merged);
      dst.count = total_n;
      break;
    }
  }
}

std::string FormatAggDouble(double v) {
  if (std::isnan(v) || std::isinf(v) || v == 0.0) return "0";
  double intpart = 0.0;
  if (std::modf(v, &intpart) == 0.0 && std::fabs(v) < 1e15) {
    return std::to_string(static_cast<long long>(v));
  }
  char buf[64];
  std::snprintf(buf, sizeof(buf), "%.12g", v);
  return std::string(buf);
}

// Types come from the pipeline, never from a byte in user data.
AggListFields ListOutputFields(const std::vector<PipelineStage>& stages) {
  AggListFields lists;
  for (const auto& stage : stages) {
    if (stage.type == PipelineStageType::kApply) lists.erase(stage.apply_alias);
    if (stage.type != PipelineStageType::kGroupby ||
        (stage.groupby_fields.empty() && stage.reducers.empty())) continue;
    AggListFields next;
    for (const auto& key : stage.groupby_fields) {
      if (lists.count(key)) next.insert(key);
    }
    for (const auto& op : stage.reducers) {
      if (op.func == ReduceFunc::kTolist || op.func == ReduceFunc::kRandomSample ||
          (op.func == ReduceFunc::kFirstValue && lists.count(op.field))) {
        next.insert(op.alias);
      } else {
        next.erase(op.alias);
      }
    }
    lists.swap(next);
  }
  return lists;
}

static std::string EncodeAggListValue(const std::vector<std::string>& elems) {
  std::string out;
  for (const auto& elem : elems) AppendGroupKeyPart(out, elem);
  return out;
}

bool DecodeAggList(std::string_view data, std::vector<std::string_view>& out) {
  out.clear();
  while (!data.empty()) {
    if (data.size() < 4 || out.size() >= kMaxPartialListPerGroup) return false;
    uint32_t len = 0;
    for (unsigned i = 0; i < 4; ++i) {
      len |= static_cast<uint32_t>(static_cast<unsigned char>(data[i])) << (8 * i);
    }
    data.remove_prefix(4);
    if (len > data.size()) return false;
    out.push_back(data.substr(0, len));
    data.remove_prefix(len);
  }
  return true;
}

std::string FinalizeReducerState(PartialReducerState& st, const ReduceOp& op) {
  switch (op.func) {
    case ReduceFunc::kCount:
      return std::to_string(st.count);
    case ReduceFunc::kSum:
      return st.has_val ? FormatAggDouble(st.sum) : "0";
    case ReduceFunc::kAvg:
      return (st.count > 0) ? FormatAggDouble(st.sum / static_cast<double>(st.count)) : "0";
    case ReduceFunc::kMin:
      return st.has_val ? FormatAggDouble(st.min_val) : "0";
    case ReduceFunc::kMax:
      return st.has_val ? FormatAggDouble(st.max_val) : "0";
    case ReduceFunc::kStddev: {
      if (st.count > 1) {
        double variance = st.m2 / static_cast<double>(st.count);
        if (variance < 0.0) variance = 0.0;
        return FormatAggDouble(std::sqrt(variance));
      }
      return "0";
    }
    case ReduceFunc::kCountDistinct: {
      std::unordered_set<std::string> uniq(st.str_vals.begin(), st.str_vals.end());
      return std::to_string(static_cast<long long>(uniq.size()));
    }
    case ReduceFunc::kCountDistinctish: {
      long long est = static_cast<long long>(std::llround(st.hll.Estimate()));
      return std::to_string(est);
    }
    case ReduceFunc::kTolist:
      return EncodeAggListValue(st.str_vals);
    case ReduceFunc::kFirstValue:
      return st.has_val ? st.first_val : "";
    case ReduceFunc::kQuantile:
      return st.quantile.Empty() ? "0" : FormatAggDouble(st.quantile.Quantile(op.quantile_pct));
    case ReduceFunc::kRandomSample:
      return EncodeAggListValue(st.str_vals);
  }
  return "0";
}

bool MergeAndFinalizeGroups(const std::vector<std::vector<PartialGroup>>& shard_groups,
                            const std::vector<ReduceOp>& reducers, const AggGroupLimits& limits,
                            std::vector<AggRow>& out_rows, std::string& error_out) {
  out_rows.clear();
  std::vector<PartialGroup> merged;
  std::unordered_map<std::string, size_t> group_idx;
  // O(1) incremental dedup for kCountDistinct across all shards so duplicates never consume quota
  std::vector<std::vector<std::unordered_set<std::string>>> distinct_sets;

  for (const auto& sgroups : shard_groups) {
    for (const auto& sg : sgroups) {
      auto git = group_idx.find(sg.group_key);
      size_t gi = 0;
      if (git == group_idx.end()) {
        if (limits.max_groups > 0 && merged.size() >= limits.max_groups) {
          error_out = "ERR cluster aggregate exceeded CLUSTER_AGG_MAX_GROUPS limit";
          return false;
        }
        gi = merged.size();
        group_idx.emplace(sg.group_key, gi);
        PartialGroup copy;
        copy.group_key = sg.group_key;
        copy.key_fields = sg.key_fields;
        copy.reducers.resize(reducers.size());
        for (size_t ri = 0; ri < reducers.size(); ri++) {
          copy.reducers[ri].func = reducers[ri].func;
        }
        merged.push_back(std::move(copy));
        distinct_sets.emplace_back(reducers.size());
      } else {
        gi = git->second;
      }

      auto& dst = merged[gi];
      for (size_t ri = 0; ri < reducers.size() && ri < sg.reducers.size(); ri++) {
        if (!MergeGroupReducerWithLimits(dst.reducers[ri], sg.reducers[ri], reducers[ri], distinct_sets[gi][ri], limits,
                                         error_out)) {
          return false;
        }
      }
    }
  }

  out_rows.reserve(merged.size());
  for (size_t gi = 0; gi < merged.size(); gi++) {
    auto& pg = merged[gi];
    AggRow row;
    for (const auto& [k, v] : pg.key_fields) row[k] = v;
    for (size_t ri = 0; ri < reducers.size() && ri < pg.reducers.size(); ri++) {
      if (reducers[ri].func == ReduceFunc::kCountDistinct) {
        row[reducers[ri].alias] = std::to_string(static_cast<long long>(distinct_sets[gi][ri].size()));
      } else {
        row[reducers[ri].alias] = FinalizeReducerState(pg.reducers[ri], reducers[ri]);
      }
    }
    out_rows.push_back(std::move(row));
  }
  return true;
}

bool MergeAndFinalizeGroups(const std::vector<std::vector<PartialGroup>>& shard_groups,
                            const std::vector<ReduceOp>& reducers, size_t max_groups, std::vector<AggRow>& out_rows,
                            std::string& error_out) {
  AggGroupLimits limits;
  limits.max_groups = max_groups;
  return MergeAndFinalizeGroups(shard_groups, reducers, limits, out_rows, error_out);
}

}  // namespace gemini_search
