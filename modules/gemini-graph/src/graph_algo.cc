#include "graph_algo.h"

#include <algorithm>
#include <cmath>
#include <limits>
#include <vector>

namespace gemini_graph {

namespace {

struct WeightedNeighbor {
  NodeId dst;
  double weight;
};

struct PprScratch {
  std::vector<double> seed_weights;
  std::vector<double> scores;
  std::vector<double> next_scores;
  std::vector<uint32_t> touched_epoch;
  uint32_t epoch = 0;

  std::vector<NodeId> seed_ids;
  std::vector<NodeId> active;
  std::vector<NodeId> next_active;
  std::vector<WeightedNeighbor> scratch_nbrs;
  std::vector<NodeId> scratch_unit_nbrs;

  void EnsureCapacity(size_t n, uint32_t iterations) {
    if (scores.size() < n) {
      seed_weights.resize(n, 0.0);
      scores.resize(n, 0.0);
      next_scores.resize(n, 0.0);
      touched_epoch.resize(n, 0);
    }
    if (epoch > std::numeric_limits<uint32_t>::max() - iterations - 2u) {
      std::fill(touched_epoch.begin(), touched_epoch.end(), 0u);
      epoch = 0;
    }
  }
};

}  // namespace

std::vector<PprResultItem> ComputePPR(const Graph& g, const PprQuery& q) {
  std::vector<PprResultItem> out;
  const size_t n = g.Nodes().size();
  if (n == 0 || q.seeds.empty() || q.top_k == 0 || q.iterations == 0) return out;
  if (q.alpha <= 0.0 || q.alpha >= 1.0) return out;

  // Reuse thread-local flat buffers to keep small-frontier queries O(active) even on large sparse graphs.
  thread_local PprScratch sc;
  sc.EnsureCapacity(n, q.iterations);
  auto& seed_weights = sc.seed_weights;
  auto& scores = sc.scores;
  auto& next_scores = sc.next_scores;
  auto& touched_epoch = sc.touched_epoch;
  auto& seed_ids = sc.seed_ids;
  auto& active = sc.active;
  auto& next_active = sc.next_active;
  auto& scratch_nbrs = sc.scratch_nbrs;
  auto& scratch_unit_nbrs = sc.scratch_unit_nbrs;

  seed_ids.clear();
  active.clear();
  next_active.clear();

  // Compact normalized personalization vector over valid seeds.
  double seed_w_sum = 0.0;
  for (const auto& [nid, w] : q.seeds) {
    if (nid >= n || !g.GetNodeById(nid) || !std::isfinite(w) || w <= 0.0) continue;
    if (seed_weights[nid] == 0.0) seed_ids.push_back(nid);
    seed_weights[nid] += w;
    seed_w_sum += w;
  }
  if (seed_ids.empty() || seed_w_sum <= 0.0) {
    for (NodeId sid : seed_ids) seed_weights[sid] = 0.0;
    return out;
  }
  for (NodeId sid : seed_ids) {
    seed_weights[sid] /= seed_w_sum;
    scores[sid] = seed_weights[sid];
    active.push_back(sid);
  }

  const bool unit_weight_fast = g.AllUnitWeight();

  auto AddNextScore = [&](NodeId dst, double delta) {
    if (touched_epoch[dst] != sc.epoch) {
      touched_epoch[dst] = sc.epoch;
      next_scores[dst] = delta;
      next_active.push_back(dst);
    } else {
      next_scores[dst] += delta;
    }
  };

  for (uint32_t iter = 0; iter < q.iterations; ++iter) {
    ++sc.epoch;
    next_active.clear();
    double dangling_mass = 0.0;

    for (NodeId u : active) {
      double prob = scores[u];
      scores[u] = 0.0;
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
      double w_sum = 0.0;

      if (q.dir == Direction::kOut || q.dir == Direction::kBoth) {
        for (const auto& e : nr->out_edges) {
          if (!g.EdgeMatchesFilter(e, q.type_filter, q.time_filter)) continue;
          const EdgeRecord* er = g.GetEdge(e.edge_id);
          double w = er ? er->weight : 0.0;
          if (w <= 0.0) continue;
          scratch_nbrs.push_back(WeightedNeighbor{e.neighbor, w});
          w_sum += w;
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
          w_sum += w;
        }
      }

      if (scratch_nbrs.empty() || w_sum <= 0.0) {
        dangling_mass += prob;
      } else {
        double scale = q.alpha * prob / w_sum;
        for (const auto& wn : scratch_nbrs) {
          AddNextScore(wn.dst, scale * wn.weight);
        }
      }
    }

    double teleport_scale = (1.0 - q.alpha) + q.alpha * dangling_mass;
    for (NodeId sid : seed_ids) {
      AddNextScore(sid, teleport_scale * seed_weights[sid]);
    }

    scores.swap(next_scores);
    active.swap(next_active);
  }

  out.reserve(active.size());
  for (NodeId nid : active) {
    double s = scores[nid];
    scores[nid] = 0.0;
    if (q.exclude_seeds && seed_weights[nid] > 0.0) continue;
    if (s > 0.0) {
      out.push_back(PprResultItem{nid, s});
    }
  }
  for (NodeId sid : seed_ids) {
    seed_weights[sid] = 0.0;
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
