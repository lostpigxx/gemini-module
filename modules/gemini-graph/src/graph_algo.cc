#include "graph_algo.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <limits>
#include <utility>
#include <vector>

namespace gemini_graph {

namespace {

constexpr uint32_t kPprBitSeed = 1u << 31;
constexpr uint32_t kPprBitCached = 1u << 30;
constexpr uint32_t kPprLenMask = 0x3FFFFFFFu;
constexpr uint32_t kEmptySlot = std::numeric_limits<uint32_t>::max();
constexpr size_t kDirectDenseMaxNodes = 16384;
constexpr size_t kPromoteDenseMaxNodes = 2000000;
constexpr size_t kFullDenseMinNodes = 64;
constexpr double kConvergeL1Eps = 1e-6;

inline uint32_t HashNodeId(uint32_t x) noexcept {
  x = ((x >> 16) ^ x) * 0x45d9f3bu;
  x = ((x >> 16) ^ x) * 0x45d9f3bu;
  return (x >> 16) ^ x;
}

inline bool TypeMatches(const std::vector<SymId>& filter, SymId type_id) noexcept {
  if (filter.empty()) return true;
  for (SymId s : filter) {
    if (s == type_id) return true;
  }
  return false;
}

struct PprState {
  bool is_dense = false;

  // Dense SoA storage (indexed directly by NodeId).
  // During the hot scatter loop, only scores[next] (8 bytes/node) is touched.
  RmVector<double> scores[2];
  RmVector<uint32_t> cache_off;
  RmVector<uint32_t> cache_meta;

  // Sparse storage: flat open-addressed hash table (NodeId -> slot index) + compact SoA.
  RmVector<uint32_t> ht_keys;
  RmVector<uint32_t> ht_vals;
  size_t ht_mask = 0;
  RmVector<NodeId> slot_node;
  RmVector<double> slot_scores[2];
  RmVector<uint32_t> slot_cache_off;
  RmVector<uint32_t> slot_cache_meta;

  explicit PprState(size_t n) {
    if (n <= kDirectDenseMaxNodes) {
      is_dense = true;
      scores[0].resize(n, 0.0);
      scores[1].resize(n, 0.0);
      cache_off.resize(n, 0u);
      cache_meta.resize(n, 0u);
    } else {
      is_dense = false;
      constexpr size_t kInitCap = 64;
      ht_keys.resize(kInitCap, kEmptySlot);
      ht_vals.resize(kInitCap, 0u);
      ht_mask = kInitCap - 1;
    }
  }

  void RehashSparse(size_t new_cap) {
    RmVector<uint32_t> new_keys;
    new_keys.resize(new_cap, kEmptySlot);
    RmVector<uint32_t> new_vals;
    new_vals.resize(new_cap, 0u);
    const size_t new_mask = new_cap - 1;
    for (size_t i = 0; i < ht_keys.size(); ++i) {
      uint32_t k = ht_keys[i];
      if (k == kEmptySlot) continue;
      size_t idx = HashNodeId(k) & new_mask;
      while (new_keys[idx] != kEmptySlot) idx = (idx + 1) & new_mask;
      new_keys[idx] = k;
      new_vals[idx] = ht_vals[i];
    }
    ht_keys.swap(new_keys);
    ht_vals.swap(new_vals);
    ht_mask = new_mask;
  }

  uint32_t FindOrInsertSlot(NodeId id) {
    if ((slot_node.size() + 1) * 2 > ht_keys.size()) {
      RehashSparse(ht_keys.size() * 2);
    }
    size_t idx = HashNodeId(id) & ht_mask;
    while (true) {
      uint32_t cur = ht_keys[idx];
      if (cur == id) return ht_vals[idx];
      if (cur == kEmptySlot) {
        uint32_t slot = static_cast<uint32_t>(slot_node.size());
        ht_keys[idx] = id;
        ht_vals[idx] = slot;
        slot_node.push_back(id);
        slot_scores[0].push_back(0.0);
        slot_scores[1].push_back(0.0);
        slot_cache_off.push_back(0u);
        slot_cache_meta.push_back(0u);
        return slot;
      }
      idx = (idx + 1) & ht_mask;
    }
  }

  void PromoteToDense(size_t n, unsigned current, RmVector<uint32_t>& active) {
    scores[0].resize(n, 0.0);
    scores[1].resize(n, 0.0);
    cache_off.resize(n, 0u);
    cache_meta.resize(n, 0u);

    for (size_t s = 0; s < slot_node.size(); ++s) {
      NodeId nid = slot_node[s];
      scores[current][nid] = slot_scores[current][s];
      cache_off[nid] = slot_cache_off[s];
      cache_meta[nid] = slot_cache_meta[s];
    }
    for (uint32_t& entry : active) {
      entry = slot_node[entry];
    }

    RmVector<uint32_t>().swap(ht_keys);
    RmVector<uint32_t>().swap(ht_vals);
    RmVector<NodeId>().swap(slot_node);
    RmVector<double>().swap(slot_scores[0]);
    RmVector<double>().swap(slot_scores[1]);
    RmVector<uint32_t>().swap(slot_cache_off);
    RmVector<uint32_t>().swap(slot_cache_meta);
    ht_mask = 0;
    is_dense = true;
  }
};

// Lazily populate filtered & normalized outgoing transitions for node `u` once across all iterations.
void PopulateNodeCache(const Graph& g, const PprQuery& q, bool unit_weight_fast, NodeId u, const NodeRecord& nr,
                       RmVector<NodeId>& cached_dsts, RmVector<double>& cached_weights, uint32_t* out_off,
                       uint32_t* out_len) {
  const uint32_t start = static_cast<uint32_t>(cached_dsts.size());

  if (unit_weight_fast) {
    if (q.dir == Direction::kOut || q.dir == Direction::kBoth) {
      for (const auto& e : nr.out_edges) {
        if (g.EdgeMatchesFilter(e, q.type_filter, q.time_filter)) {
          cached_dsts.push_back(e.neighbor);
        }
      }
    }
    if (q.dir == Direction::kIn || q.dir == Direction::kBoth) {
      for (const auto& e : nr.in_edges) {
        if (q.dir == Direction::kBoth && e.neighbor == u) continue;
        if (g.EdgeMatchesFilter(e, q.type_filter, q.time_filter)) {
          cached_dsts.push_back(e.neighbor);
        }
      }
    }
    *out_off = start;
    *out_len = static_cast<uint32_t>(cached_dsts.size()) - start;
    return;
  }

  double max_weight = 0.0;
  double w_sum = 0.0;
  auto CollectWeighted = [&](const RmVector<AdjEntry>& adj, bool skip_self) {
    for (const auto& e : adj) {
      if (skip_self && e.neighbor == u) continue;
      if (e.IsDeleted()) continue;
      if (!TypeMatches(q.type_filter, e.type_id)) continue;
      if (q.time_filter.mode == TimeFilterMode::kCurrent && e.IsExpired()) continue;
      const EdgeRecord* er = g.GetEdge(e.edge_id);
      if (!er) continue;
      if (q.time_filter.mode == TimeFilterMode::kAt && !er->temporal.IsActiveAt(q.time_filter.ts_ms)) continue;
      const double w = er->weight;
      if (w <= 0.0) continue;
      cached_dsts.push_back(e.neighbor);
      cached_weights.push_back(w);
      w_sum += w;
      if (w > max_weight) max_weight = w;
    }
  };

  if (q.dir == Direction::kOut || q.dir == Direction::kBoth) {
    CollectWeighted(nr.out_edges, false);
  }
  if (q.dir == Direction::kIn || q.dir == Direction::kBoth) {
    CollectWeighted(nr.in_edges, q.dir == Direction::kBoth);
  }

  const uint32_t len = static_cast<uint32_t>(cached_dsts.size()) - start;
  if (len > 0) {
    double* wptr = cached_weights.data() + start;
    if (std::isfinite(w_sum) && max_weight >= 1e-150 && max_weight <= 1e150) {
      const double inv_w_sum = 1.0 / w_sum;
      for (uint32_t k = 0; k < len; ++k) {
        wptr[k] *= inv_w_sum;
      }
    } else {
      // Extreme subnormal or near-DBL_MAX weights: divide directly by max_weight to avoid overflow/underflow.
      double scaled_sum = 0.0;
      for (uint32_t k = 0; k < len; ++k) {
        const double scaled = wptr[k] / max_weight;
        wptr[k] = scaled;
        scaled_sum += scaled;
      }
      const double inv_w_sum = 1.0 / scaled_sum;
      for (uint32_t k = 0; k < len; ++k) {
        wptr[k] *= inv_w_sum;
      }
    }
  }
  *out_off = start;
  *out_len = len;
}

}  // namespace

std::vector<PprResultItem> ComputePPR(const Graph& g, const PprQuery& q) {
  std::vector<PprResultItem> out;
  const size_t n = g.Nodes().size();
  if (n == 0 || q.seeds.empty() || q.top_k == 0 || q.iterations == 0) return out;
  if (q.alpha <= 0.0 || q.alpha >= 1.0) return out;

  // Scale by maximum positive seed weight so sums stay in [1, count] even for subnormal / DBL_MAX weights.
  double max_seed = 0.0;
  for (const auto& [nid, w] : q.seeds) {
    if (g.GetNodeById(nid) && std::isfinite(w)) max_seed = std::max(max_seed, w);
  }
  if (max_seed <= 0.0) return out;

  // Charge temporary storage to the server allocator and release on return.
  PprState st(n);
  unsigned current = 0;
  RmVector<std::pair<NodeId, double>> normalized_seeds;
  RmVector<uint32_t> active;
  RmVector<uint32_t> next_active;
  RmVector<NodeId> cached_dsts;
  RmVector<double> cached_weights;

  double seed_w_sum = 0.0;
  for (const auto& [nid, w] : q.seeds) {
    if (nid >= n || !g.GetNodeById(nid) || !std::isfinite(w) || w <= 0.0) continue;
    const double scaled = w / max_seed;
    seed_w_sum += scaled;
    if (st.is_dense) {
      if ((st.cache_meta[nid] & kPprBitSeed) == 0) {
        st.cache_meta[nid] |= kPprBitSeed;
        normalized_seeds.emplace_back(nid, scaled);
      } else {
        for (auto& [sid, sw] : normalized_seeds) {
          if (sid == nid) {
            sw += scaled;
            break;
          }
        }
      }
    } else {
      uint32_t slot = st.FindOrInsertSlot(nid);
      if ((st.slot_cache_meta[slot] & kPprBitSeed) == 0) {
        st.slot_cache_meta[slot] |= kPprBitSeed;
        normalized_seeds.emplace_back(nid, scaled);
      } else {
        for (auto& [sid, sw] : normalized_seeds) {
          if (sid == nid) {
            sw += scaled;
            break;
          }
        }
      }
    }
  }
  if (normalized_seeds.empty() || seed_w_sum <= 0.0) return out;

  for (auto& [sid, sw] : normalized_seeds) {
    sw /= seed_w_sum;
    if (sw > 0.0) {
      if (st.is_dense) {
        st.scores[current][sid] = sw;
        active.push_back(sid);
      } else {
        uint32_t slot = st.FindOrInsertSlot(sid);
        st.slot_scores[current][slot] = sw;
        active.push_back(slot);
      }
    }
  }

  const bool unit_weight_fast = g.AllUnitWeight();
  bool full_dense = false;

  if (st.is_dense && n >= kFullDenseMinNodes) {
    const size_t est_edges = std::min<size_t>(g.EdgeCount(), 65536u);
    cached_dsts.reserve(est_edges);
    if (!unit_weight_fast) cached_weights.reserve(est_edges);
    active.reserve(std::min<size_t>(n, 4096u));
    next_active.reserve(std::min<size_t>(n, 4096u));
  }

  for (uint32_t iter = 0; iter < q.iterations; ++iter) {
    const unsigned next = 1 - current;
    double dangling_mass = 0.0;

    if (full_dense) {
      double* cur_scores = st.scores[current].data();
      double* next_scores = st.scores[next].data();
      uint32_t* cache_off = st.cache_off.data();
      uint32_t* cache_meta = st.cache_meta.data();

      for (uint32_t u = 0; u < static_cast<uint32_t>(n); ++u) {
        const double prob = cur_scores[u];
        if (prob == 0.0) continue;
        if (prob < q.prune_eps) {
          dangling_mass += prob;
          continue;
        }

        uint32_t meta = cache_meta[u];
        uint32_t off = cache_off[u];
        uint32_t len = meta & kPprLenMask;
        if ((meta & kPprBitCached) == 0) {
          const NodeRecord* nr = g.GetNodeById(u);
          if (!nr) continue;
          PopulateNodeCache(g, q, unit_weight_fast, u, *nr, cached_dsts, cached_weights, &off, &len);
          cache_off[u] = off;
          cache_meta[u] = (meta & kPprBitSeed) | kPprBitCached | (len & kPprLenMask);
        }

        if (len == 0) {
          dangling_mass += prob;
          continue;
        }

        const NodeId* dst_ptr = cached_dsts.data() + off;
        if (unit_weight_fast) {
          const double delta = q.alpha * prob / static_cast<double>(len);
          for (uint32_t k = 0; k < len; ++k) {
            next_scores[dst_ptr[k]] += delta;
          }
        } else {
          const double alpha_prob = q.alpha * prob;
          const double* w_ptr = cached_weights.data() + off;
          for (uint32_t k = 0; k < len; ++k) {
            next_scores[dst_ptr[k]] += alpha_prob * w_ptr[k];
          }
        }
      }

      const double teleport_scale = (1.0 - q.alpha) + q.alpha * dangling_mass;
      for (const auto& [sid, sw] : normalized_seeds) {
        next_scores[sid] += teleport_scale * sw;
      }

      if (iter + 1 < q.iterations) {
        double l1_diff = 0.0;
        for (size_t i = 0; i < n; ++i) {
          l1_diff += std::abs(next_scores[i] - cur_scores[i]);
          cur_scores[i] = 0.0;
        }
        current = next;
        if (l1_diff < kConvergeL1Eps) break;
      } else {
        current = next;
      }
      continue;
    }

    next_active.clear();
    if (st.is_dense) {
      double* cur_scores = st.scores[current].data();
      double* next_scores = st.scores[next].data();
      uint32_t* cache_off = st.cache_off.data();
      uint32_t* cache_meta = st.cache_meta.data();

      for (uint32_t u : active) {
        const double prob = cur_scores[u];
        if (prob < q.prune_eps) {
          dangling_mass += prob;
          continue;
        }

        uint32_t meta = cache_meta[u];
        uint32_t off = cache_off[u];
        uint32_t len = meta & kPprLenMask;
        if ((meta & kPprBitCached) == 0) {
          const NodeRecord* nr = g.GetNodeById(u);
          if (!nr) continue;
          PopulateNodeCache(g, q, unit_weight_fast, u, *nr, cached_dsts, cached_weights, &off, &len);
          cache_off[u] = off;
          cache_meta[u] = (meta & kPprBitSeed) | kPprBitCached | (len & kPprLenMask);
        }

        if (len == 0) {
          dangling_mass += prob;
          continue;
        }

        const NodeId* dst_ptr = cached_dsts.data() + off;
        if (unit_weight_fast) {
          const double delta = q.alpha * prob / static_cast<double>(len);
          if (delta > 0.0) {
            for (uint32_t k = 0; k < len; ++k) {
              const NodeId dst = dst_ptr[k];
              double& slot = next_scores[dst];
              if (slot == 0.0) next_active.push_back(dst);
              slot += delta;
            }
          }
        } else {
          const double alpha_prob = q.alpha * prob;
          const double* w_ptr = cached_weights.data() + off;
          for (uint32_t k = 0; k < len; ++k) {
            const double delta = alpha_prob * w_ptr[k];
            if (delta > 0.0) {
              const NodeId dst = dst_ptr[k];
              double& slot = next_scores[dst];
              if (slot == 0.0) next_active.push_back(dst);
              slot += delta;
            }
          }
        }
      }

      const double teleport_scale = (1.0 - q.alpha) + q.alpha * dangling_mass;
      for (const auto& [sid, sw] : normalized_seeds) {
        const double delta = teleport_scale * sw;
        if (delta > 0.0) {
          double& slot = next_scores[sid];
          if (slot == 0.0) next_active.push_back(sid);
          slot += delta;
        }
      }

      if (iter + 1 < q.iterations) {
        double l1_diff = 0.0;
        for (uint32_t v : next_active) {
          l1_diff += std::abs(next_scores[v] - cur_scores[v]);
          cur_scores[v] = 0.0;
        }
        for (uint32_t u : active) {
          const double old_v = cur_scores[u];
          if (old_v != 0.0) {
            l1_diff += old_v;
            cur_scores[u] = 0.0;
          }
        }
        current = next;
        active.swap(next_active);
        if (l1_diff < kConvergeL1Eps) break;
        if (n >= kFullDenseMinNodes && active.size() * 4 >= n) {
          full_dense = true;
          const size_t est_edges = std::min<size_t>(g.EdgeCount(), 524288u);
          if (cached_dsts.capacity() < est_edges) cached_dsts.reserve(est_edges);
          if (!unit_weight_fast && cached_weights.capacity() < est_edges) cached_weights.reserve(est_edges);
        }
      } else {
        current = next;
        active.swap(next_active);
      }
    } else {
      for (uint32_t u_slot : active) {
        const double prob = st.slot_scores[current][u_slot];
        if (prob < q.prune_eps) {
          dangling_mass += prob;
          continue;
        }

        uint32_t meta = st.slot_cache_meta[u_slot];
        uint32_t off = st.slot_cache_off[u_slot];
        uint32_t len = meta & kPprLenMask;
        if ((meta & kPprBitCached) == 0) {
          const NodeId u = st.slot_node[u_slot];
          const NodeRecord* nr = g.GetNodeById(u);
          if (!nr) continue;
          PopulateNodeCache(g, q, unit_weight_fast, u, *nr, cached_dsts, cached_weights, &off, &len);
          st.slot_cache_off[u_slot] = off;
          st.slot_cache_meta[u_slot] = (meta & kPprBitSeed) | kPprBitCached | (len & kPprLenMask);
        }

        if (len == 0) {
          dangling_mass += prob;
          continue;
        }

        const NodeId* dst_ptr = cached_dsts.data() + off;
        if (unit_weight_fast) {
          const double delta = q.alpha * prob / static_cast<double>(len);
          if (delta > 0.0) {
            for (uint32_t k = 0; k < len; ++k) {
              uint32_t dst_slot = st.FindOrInsertSlot(dst_ptr[k]);
              double& val = st.slot_scores[next][dst_slot];
              if (val == 0.0) next_active.push_back(dst_slot);
              val += delta;
            }
          }
        } else {
          const double alpha_prob = q.alpha * prob;
          const double* w_ptr = cached_weights.data() + off;
          for (uint32_t k = 0; k < len; ++k) {
            const double delta = alpha_prob * w_ptr[k];
            if (delta > 0.0) {
              uint32_t dst_slot = st.FindOrInsertSlot(dst_ptr[k]);
              double& val = st.slot_scores[next][dst_slot];
              if (val == 0.0) next_active.push_back(dst_slot);
              val += delta;
            }
          }
        }
      }

      const double teleport_scale = (1.0 - q.alpha) + q.alpha * dangling_mass;
      for (const auto& [sid, sw] : normalized_seeds) {
        const double delta = teleport_scale * sw;
        if (delta > 0.0) {
          uint32_t sid_slot = st.FindOrInsertSlot(sid);
          double& val = st.slot_scores[next][sid_slot];
          if (val == 0.0) next_active.push_back(sid_slot);
          val += delta;
        }
      }

      if (iter + 1 < q.iterations) {
        double l1_diff = 0.0;
        double* cur_s = st.slot_scores[current].data();
        const double* next_s = st.slot_scores[next].data();
        for (uint32_t v_slot : next_active) {
          l1_diff += std::abs(next_s[v_slot] - cur_s[v_slot]);
          cur_s[v_slot] = 0.0;
        }
        for (uint32_t u_slot : active) {
          const double old_v = cur_s[u_slot];
          if (old_v != 0.0) {
            l1_diff += old_v;
            cur_s[u_slot] = 0.0;
          }
        }
        current = next;
        active.swap(next_active);
        if (l1_diff < kConvergeL1Eps) break;
        if (n <= kPromoteDenseMaxNodes && st.slot_node.size() * 16 >= n) {
          st.PromoteToDense(n, current, active);
          const size_t est_edges = std::min<size_t>(g.EdgeCount(), 524288u);
          if (cached_dsts.capacity() < est_edges) cached_dsts.reserve(est_edges);
          if (!unit_weight_fast && cached_weights.capacity() < est_edges) cached_weights.reserve(est_edges);
          if (n >= kFullDenseMinNodes && active.size() * 4 >= n) {
            full_dense = true;
          }
        }
      } else {
        current = next;
        active.swap(next_active);
      }
    }
  }

  if (full_dense) {
    out.reserve(std::min<size_t>(n, static_cast<size_t>(q.top_k) * 4 + 64));
    const double* cur_scores = st.scores[current].data();
    const uint32_t* cache_meta = st.cache_meta.data();
    for (uint32_t nid = 0; nid < static_cast<uint32_t>(n); ++nid) {
      const double s = cur_scores[nid];
      if (s <= 0.0) continue;
      if (q.exclude_seeds && (cache_meta[nid] & kPprBitSeed) != 0) continue;
      out.push_back(PprResultItem{nid, s});
    }
  } else if (st.is_dense) {
    out.reserve(active.size());
    const double* cur_scores = st.scores[current].data();
    const uint32_t* cache_meta = st.cache_meta.data();
    for (uint32_t nid : active) {
      const double s = cur_scores[nid];
      if (q.exclude_seeds && (cache_meta[nid] & kPprBitSeed) != 0) continue;
      if (s > 0.0) {
        out.push_back(PprResultItem{nid, s});
      }
    }
  } else {
    out.reserve(active.size());
    const double* cur_scores = st.slot_scores[current].data();
    const uint32_t* cache_meta = st.slot_cache_meta.data();
    for (uint32_t slot : active) {
      const double s = cur_scores[slot];
      if (q.exclude_seeds && (cache_meta[slot] & kPprBitSeed) != 0) continue;
      if (s > 0.0) {
        out.push_back(PprResultItem{st.slot_node[slot], s});
      }
    }
  }

  auto cmp = [&](const PprResultItem& a, const PprResultItem& b) {
    if (a.score != b.score) return a.score > b.score;
    const NodeRecord* na = g.GetNodeById(a.node_id);
    const NodeRecord* nb = g.GetNodeById(b.node_id);
    if (na && nb) return na->ext_id < nb->ext_id;
    return a.node_id < b.node_id;
  };

  if (out.size() > q.top_k) {
    std::partial_sort(out.begin(), out.begin() + static_cast<ptrdiff_t>(q.top_k), out.end(), cmp);
    out.resize(q.top_k);
  } else {
    std::sort(out.begin(), out.end(), cmp);
  }
  return out;
}

}  // namespace gemini_graph
