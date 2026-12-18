#include "graph_algo.h"

#include <algorithm>
#include <cmath>
#include <unordered_map>
#include <vector>

namespace gemini_graph {

namespace {

struct WeightedNeighbor {
  NodeId dst;
  double weight;
};

struct PprCell {
  double seed = 0;
  double scores[2] = {};
  uint32_t epoch = 0;
  bool is_seed = false;
};

struct PprScratch {
  RmVector<PprCell> dense;
  std::unordered_map<NodeId, PprCell, std::hash<NodeId>, std::equal_to<NodeId>,
                     RmAllocator<std::pair<const NodeId, PprCell>>> sparse;

  explicit PprScratch(size_t n) {
    // Bound up-front initialization to 512 KiB. Larger graphs pay per visited node.
    if (n <= 524288 / sizeof(PprCell)) dense.resize(n);
  }

  PprCell& operator[](NodeId id) { return dense.empty() ? sparse[id] : dense[id]; }
};

}  // namespace

std::vector<PprResultItem> ComputePPR(const Graph& g, const PprQuery& q) {
  std::vector<PprResultItem> out;
  const size_t n = g.Nodes().size();
  if (n == 0 || q.seeds.empty() || q.top_k == 0 || q.iterations == 0) return out;
  if (q.alpha <= 0.0 || q.alpha >= 1.0) return out;

  // Charge temporary storage to the server and release it on every return.
  PprScratch sc(n);
  uint32_t epoch = 0;
  unsigned current = 0;
  RmVector<NodeId> seed_ids, active, next_active, scratch_unit_nbrs;
  RmVector<WeightedNeighbor> scratch_nbrs;

  // Compact normalized personalization vector over valid seeds.
  // Scaling by the maximum positive weight keeps the sum in [1, count]
  // even for subnormal weights or multiple weights near DBL_MAX.
  double max_seed = 0.0;
  for (const auto& [nid, w] : q.seeds) {
    if (g.GetNodeById(nid) && std::isfinite(w)) max_seed = std::max(max_seed, w);
  }
  if (max_seed <= 0.0) return out;
  double seed_w_sum = 0.0;
  for (const auto& [nid, w] : q.seeds) {
    if (nid >= n || !g.GetNodeById(nid) || !std::isfinite(w) || w <= 0.0) continue;
    auto& cell = sc[nid];
    if (!cell.is_seed) seed_ids.push_back(nid);
    cell.is_seed = true;
    const double scaled = w / max_seed;
    cell.seed += scaled;
    seed_w_sum += scaled;
  }
  for (NodeId sid : seed_ids) {
    sc[sid].seed /= seed_w_sum;
    sc[sid].scores[current] = sc[sid].seed;
    active.push_back(sid);
  }

  const bool unit_weight_fast = g.AllUnitWeight();

  auto AddNextScore = [&](NodeId dst, double delta) {
    auto& cell = sc[dst];
    if (cell.epoch != epoch) {
      cell.epoch = epoch;
      cell.scores[1 - current] = delta;
      next_active.push_back(dst);
    } else {
      cell.scores[1 - current] += delta;
    }
  };

  for (uint32_t iter = 0; iter < q.iterations; ++iter) {
    ++epoch;
    next_active.clear();
    double dangling_mass = 0.0;

    for (NodeId u : active) {
      double prob = sc[u].scores[current];
      sc[u].scores[current] = 0.0;
      if (prob < q.prune_eps) {
        dangling_mass += prob;
        continue;
      }

      const NodeRecord* nr = g.GetNodeById(u);
      if (!nr) continue;

      if (unit_weight_fast) {
        // Cache-local fast path: zero EdgeStore lookups when all edges have weight == 1.0.
        scratch_unit_nbrs.clear();
        if (q.dir == Direction::kOut || q.dir == Direction::kBoth) {
          for (const auto& e : nr->out_edges) {
            if (g.EdgeMatchesFilter(e, q.type_filter, q.time_filter)) {
              scratch_unit_nbrs.push_back(e.neighbor);
            }
          }
        }
        if (q.dir == Direction::kIn || q.dir == Direction::kBoth) {
          for (const auto& e : nr->in_edges) {
            if (q.dir == Direction::kBoth && e.neighbor == u) continue;
            if (g.EdgeMatchesFilter(e, q.type_filter, q.time_filter)) {
              scratch_unit_nbrs.push_back(e.neighbor);
            }
          }
        }
        if (scratch_unit_nbrs.empty()) {
          dangling_mass += prob;
        } else {
          double delta = q.alpha * prob / static_cast<double>(scratch_unit_nbrs.size());
          for (NodeId dst : scratch_unit_nbrs) {
            AddNextScore(dst, delta);
          }
        }
        continue;
      }

      scratch_nbrs.clear();
      double max_weight = 0.0;

      if (q.dir == Direction::kOut || q.dir == Direction::kBoth) {
        for (const auto& e : nr->out_edges) {
          if (!g.EdgeMatchesFilter(e, q.type_filter, q.time_filter)) continue;
          const EdgeRecord* er = g.GetEdge(e.edge_id);
          double w = er ? er->weight : 0.0;
          if (w <= 0.0) continue;
          scratch_nbrs.push_back(WeightedNeighbor{e.neighbor, w});
          max_weight = std::max(max_weight, w);
        }
      }
      if (q.dir == Direction::kIn || q.dir == Direction::kBoth) {
        for (const auto& e : nr->in_edges) {
          if (q.dir == Direction::kBoth && e.neighbor == u) continue;  // Avoid double-counting self-loops.
          if (!g.EdgeMatchesFilter(e, q.type_filter, q.time_filter)) continue;
          const EdgeRecord* er = g.GetEdge(e.edge_id);
          double w = er ? er->weight : 0.0;
          if (w <= 0.0) continue;
          scratch_nbrs.push_back(WeightedNeighbor{e.neighbor, w});
          max_weight = std::max(max_weight, w);
        }
      }

      if (scratch_nbrs.empty()) {
        dangling_mass += prob;
      } else {
        double w_sum = 0.0;
        for (auto& wn : scratch_nbrs) {
          wn.weight /= max_weight;
          w_sum += wn.weight;
        }
        double scale = q.alpha * prob / w_sum;
        for (const auto& wn : scratch_nbrs) {
          AddNextScore(wn.dst, scale * wn.weight);
        }
      }
    }

    double teleport_scale = (1.0 - q.alpha) + q.alpha * dangling_mass;
    for (NodeId sid : seed_ids) {
      AddNextScore(sid, teleport_scale * sc[sid].seed);
    }

    current = 1 - current;
    active.swap(next_active);
  }

  out.reserve(active.size());
  for (NodeId nid : active) {
    double s = sc[nid].scores[current];
    sc[nid].scores[current] = 0.0;
    if (q.exclude_seeds && sc[nid].is_seed) continue;
    if (s > 0.0) {
      out.push_back(PprResultItem{nid, s});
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
