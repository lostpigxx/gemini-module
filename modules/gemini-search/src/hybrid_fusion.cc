#include "hybrid_fusion.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <limits>
#include <numeric>
#include <string_view>
#include <unordered_map>

std::vector<HybridHit> FuseHybridResults(
    const std::vector<ScoredResult>& text_hits,
    const std::vector<KnnResult>& vec_hits,
    const HybridConfig& cfg,
    size_t top_k,
    size_t* total_out) {
  const size_t n_text = text_hits.size();
  const size_t n_vec = vec_hits.size();

  auto text_better = [&](uint32_t a, uint32_t b) {
    if (text_hits[a].score != text_hits[b].score) {
      return text_hits[a].score > text_hits[b].score;
    }
    return text_hits[a].doc_id < text_hits[b].doc_id;
  };
  auto vec_better = [&](uint32_t a, uint32_t b) {
    if (vec_hits[a].score != vec_hits[b].score) {
      return vec_hits[a].score < vec_hits[b].score;
    }
    return vec_hits[a].doc_id < vec_hits[b].doc_id;
  };
  auto hit_better = [](const HybridHit& a, const HybridHit& b) {
    if (a.score != b.score) return a.score > b.score;
    return a.doc_id < b.doc_id;
  };

  // Sort vector hits by index (avoids copying std::string doc_ids).
  std::vector<uint32_t> vec_ord(n_vec);
  std::iota(vec_ord.begin(), vec_ord.end(), 0u);
  std::sort(vec_ord.begin(), vec_ord.end(), vec_better);

  // Fast exact Top-K path for RRF when text_hits >> top_k + n_vec.
  // Requires tw > 0 so text-only scores strictly decrease with rank (when tw == 0,
  // all text-only docs tie at 0.0 and break ties lexicographically across all hits).
  // Overflow-safe check avoids wrap-around when top_k is near UINT64_MAX.
  const double rrf_tw = (std::isfinite(cfg.text_weight) && cfg.text_weight >= 0.0)
                            ? cfg.text_weight
                            : 1.0;
  const bool use_rrf_topk =
      (cfg.method == FusionMethod::kRrf && top_k > 0 && rrf_tw > 0.0 &&
       top_k < n_text && n_vec < n_text - top_k);
  if (use_rrf_topk) {
    const size_t keep = top_k + n_vec;
    const double k = (std::isfinite(cfg.rrf_k) && cfg.rrf_k > 0.0) ? cfg.rrf_k : 60.0;
    const double tw = rrf_tw;
    const double vw = (std::isfinite(cfg.vector_weight) && cfg.vector_weight >= 0.0)
                          ? cfg.vector_weight
                          : 1.0;

    // Build tiny string_view map over vec_hits only (typically K <= 100).
    std::unordered_map<std::string_view, uint32_t> vec_pos;
    vec_pos.reserve(n_vec * 2 + 1);
    std::vector<HybridHit> out;
    out.reserve(n_vec + keep);
    for (size_t i = 0; i < n_vec; i++) {
      const auto& vh = vec_hits[vec_ord[i]];
      auto [it, inserted] = vec_pos.emplace(vh.doc_id, static_cast<uint32_t>(out.size()));
      if (inserted) {
        HybridHit h;
        h.doc_id = vh.doc_id;
        h.vector_distance = static_cast<double>(vh.score);
        h.vector_rank = static_cast<int>(i + 1);
        out.push_back(std::move(h));
      } else {
        auto& h = out[it->second];
        h.vector_distance = static_cast<double>(vh.score);
        h.vector_rank = static_cast<int>(i + 1);
      }
    }

    // Select top `keep` text indices in O(n_text) via nth_element, then sort only `keep`.
    std::vector<uint32_t> text_ord(n_text);
    std::iota(text_ord.begin(), text_ord.end(), 0u);
    std::nth_element(text_ord.begin(),
                     text_ord.begin() + static_cast<ptrdiff_t>(keep),
                     text_ord.end(), text_better);
    std::sort(text_ord.begin(),
              text_ord.begin() + static_cast<ptrdiff_t>(keep),
              text_better);

    size_t overlap = 0;
    for (size_t i = 0; i < keep; i++) {
      const auto& th = text_hits[text_ord[i]];
      auto it = vec_pos.find(th.doc_id);
      if (it != vec_pos.end()) {
        auto& h = out[it->second];
        if (h.text_rank == 0) overlap++;
        h.text_score = th.score;
        h.text_rank = static_cast<int>(i + 1);
      } else {
        HybridHit h;
        h.doc_id = th.doc_id;
        h.text_score = th.score;
        h.text_rank = static_cast<int>(i + 1);
        out.push_back(std::move(h));
      }
    }

    // Check if any vec_hit appears in the tail [keep, n_text) of text_hits.
    std::vector<std::pair<uint32_t, uint32_t>> tail_vec_matches;  // (out_idx, text_idx)
    if (!vec_pos.empty()) {
      for (size_t i = keep; i < n_text; i++) {
        uint32_t tidx = text_ord[i];
        auto it = vec_pos.find(text_hits[tidx].doc_id);
        if (it != vec_pos.end()) {
          auto& h = out[it->second];
          if (h.text_rank == 0) overlap++;
          h.text_score = text_hits[tidx].score;
          tail_vec_matches.emplace_back(it->second, tidx);
        }
      }
      // Compute exact 1-based text_rank for each tail vec_hit in O(|tail_vec_matches| * tail).
      for (const auto& [out_idx, tidx] : tail_vec_matches) {
        size_t ahead = keep;
        for (size_t i = keep; i < n_text; i++) {
          uint32_t other = text_ord[i];
          if (other != tidx && text_better(other, tidx)) {
            ahead++;
          }
        }
        out[out_idx].text_rank = static_cast<int>(ahead + 1);
      }
    }

    if (total_out) {
      *total_out = n_text + vec_pos.size() - overlap;
    }

    for (auto& h : out) {
      double s = 0.0;
      if (h.text_rank > 0) s += tw / (k + static_cast<double>(h.text_rank));
      if (h.vector_rank > 0) s += vw / (k + static_cast<double>(h.vector_rank));
      h.score = s;
    }

    const size_t ret_n = std::min(top_k, out.size());
    if (ret_n < out.size()) {
      std::partial_sort(out.begin(), out.begin() + static_cast<ptrdiff_t>(ret_n),
                        out.end(), hit_better);
      out.resize(ret_n);
    } else {
      std::sort(out.begin(), out.end(), hit_better);
    }
    return out;
  }

  // General path (LINEAR or full result set): index-sort + string_view map (zero extra string copies).
  std::vector<uint32_t> text_ord(n_text);
  std::iota(text_ord.begin(), text_ord.end(), 0u);
  std::sort(text_ord.begin(), text_ord.end(), text_better);

  std::unordered_map<std::string_view, size_t> pos_map;
  pos_map.reserve((n_text + n_vec) * 2 + 1);
  std::vector<HybridHit> out;
  out.reserve(n_text + n_vec);

  for (size_t i = 0; i < n_text; i++) {
    const auto& th = text_hits[text_ord[i]];
    auto [it, inserted] = pos_map.emplace(th.doc_id, out.size());
    if (inserted) {
      HybridHit h;
      h.doc_id = th.doc_id;
      h.text_score = th.score;
      h.text_rank = static_cast<int>(i + 1);
      out.push_back(std::move(h));
    } else {
      auto& h = out[it->second];
      h.text_score = th.score;
      h.text_rank = static_cast<int>(i + 1);
    }
  }
  for (size_t i = 0; i < n_vec; i++) {
    const auto& vh = vec_hits[vec_ord[i]];
    auto [it, inserted] = pos_map.emplace(vh.doc_id, out.size());
    if (inserted) {
      HybridHit h;
      h.doc_id = vh.doc_id;
      h.vector_distance = static_cast<double>(vh.score);
      h.vector_rank = static_cast<int>(i + 1);
      out.push_back(std::move(h));
    } else {
      auto& h = out[it->second];
      h.vector_distance = static_cast<double>(vh.score);
      h.vector_rank = static_cast<int>(i + 1);
    }
  }

  if (total_out) *total_out = out.size();

  if (cfg.method == FusionMethod::kRrf) {
    const double k = (std::isfinite(cfg.rrf_k) && cfg.rrf_k > 0.0) ? cfg.rrf_k : 60.0;
    const double tw = (std::isfinite(cfg.text_weight) && cfg.text_weight >= 0.0)
                          ? cfg.text_weight
                          : 1.0;
    const double vw = (std::isfinite(cfg.vector_weight) && cfg.vector_weight >= 0.0)
                          ? cfg.vector_weight
                          : 1.0;
    for (auto& h : out) {
      double s = 0.0;
      if (h.text_rank > 0) s += tw / (k + static_cast<double>(h.text_rank));
      if (h.vector_rank > 0) s += vw / (k + static_cast<double>(h.vector_rank));
      h.score = s;
    }
  } else {
    // LINEAR: min-max normalize text scores (higher = better) and vector distances (lower = better)
    const double alpha = std::isfinite(cfg.alpha)
                             ? std::clamp(cfg.alpha, 0.0, 1.0)
                             : 0.5;
    double t_min = std::numeric_limits<double>::infinity();
    double t_max = -std::numeric_limits<double>::infinity();
    if (n_text > 0) {
      t_max = text_hits[text_ord.front()].score;
      t_min = text_hits[text_ord.back()].score;
    }
    double v_min = std::numeric_limits<double>::infinity();
    double v_max = -std::numeric_limits<double>::infinity();
    if (n_vec > 0) {
      v_min = static_cast<double>(vec_hits[vec_ord.front()].score);
      v_max = static_cast<double>(vec_hits[vec_ord.back()].score);
    }

    for (auto& h : out) {
      double t_norm = 0.0;
      if (h.text_rank > 0) {
        t_norm = (t_max > t_min) ? ((h.text_score - t_min) / (t_max - t_min)) : 1.0;
      }
      double v_norm = 0.0;
      if (h.vector_rank > 0) {
        v_norm = (v_max > v_min) ? ((v_max - h.vector_distance) / (v_max - v_min)) : 1.0;
      }
      h.score = alpha * t_norm + (1.0 - alpha) * v_norm;
    }
  }

  if (top_k > 0 && top_k < out.size()) {
    std::partial_sort(out.begin(), out.begin() + static_cast<ptrdiff_t>(top_k),
                      out.end(), hit_better);
    out.resize(top_k);
  } else {
    std::sort(out.begin(), out.end(), hit_better);
  }
  return out;
}
