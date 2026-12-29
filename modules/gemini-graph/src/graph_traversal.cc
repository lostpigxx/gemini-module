#include "graph_traversal.h"

#include <algorithm>
#include <cmath>
#include <limits>
#include <queue>
#include <unordered_map>

namespace gemini_graph {

namespace {

// Lightweight open-addressed uint32_t set (sentinel = UINT32_MAX) with a stack-inline
// 256-slot buffer that eliminates heap allocations for bounded BFS subgraph queries.
class FlatIdSet {
 public:
  explicit FlatIdSet(size_t expected) {
    size_t cap = 64;
    size_t target = std::min<size_t>(expected, 4096) * 2;
    while (cap < target) cap <<= 1;
    if (cap <= kInlineCap) {
      std::fill(inline_slots_, inline_slots_ + cap, kEmpty);
      data_ = inline_slots_;
      cap_ = cap;
    } else {
      heap_slots_.assign(cap, kEmpty);
      data_ = heap_slots_.data();
      cap_ = cap;
    }
    mask_ = cap_ - 1;
  }

  bool Contains(uint32_t id) const noexcept {
    size_t idx = Hash(id) & mask_;
    while (true) {
      uint32_t cur = data_[idx];
      if (cur == id) return true;
      if (cur == kEmpty) return false;
      idx = (idx + 1) & mask_;
    }
  }

  // Returns true if inserted (was not already present).
  bool Insert(uint32_t id) {
    if ((size_ + 1) * 2 > cap_) Rehash(cap_ * 2);
    size_t idx = Hash(id) & mask_;
    while (true) {
      uint32_t cur = data_[idx];
      if (cur == id) return false;
      if (cur == kEmpty) {
        data_[idx] = id;
        ++size_;
        return true;
      }
      idx = (idx + 1) & mask_;
    }
  }

 private:
  static constexpr uint32_t kEmpty = std::numeric_limits<uint32_t>::max();
  static constexpr size_t kInlineCap = 256;

  static uint32_t Hash(uint32_t x) noexcept {
    x = ((x >> 16) ^ x) * 0x45d9f3bu;
    x = ((x >> 16) ^ x) * 0x45d9f3bu;
    return (x >> 16) ^ x;
  }

  void Rehash(size_t new_cap) {
    std::vector<uint32_t> next(new_cap, kEmpty);
    size_t new_mask = new_cap - 1;
    for (size_t i = 0; i < cap_; ++i) {
      uint32_t v = data_[i];
      if (v == kEmpty) continue;
      size_t idx = Hash(v) & new_mask;
      while (next[idx] != kEmpty) idx = (idx + 1) & new_mask;
      next[idx] = v;
    }
    heap_slots_.swap(next);
    data_ = heap_slots_.data();
    cap_ = new_cap;
    mask_ = new_mask;
  }

  uint32_t inline_slots_[kInlineCap];
  std::vector<uint32_t> heap_slots_;
  uint32_t* data_ = nullptr;
  size_t cap_ = 0;
  size_t mask_ = 0;
  size_t size_ = 0;
};

bool NodeMatchesLabels(const NodeRecord& nr, const std::vector<SymId>& label_filter) noexcept {
  if (label_filter.empty()) return true;
  if (nr.labels.empty()) return false;
  for (SymId want : label_filter) {
    if (std::binary_search(nr.labels.begin(), nr.labels.end(), want)) {
      return true;
    }
  }
  return false;
}

template <typename Fn>
void ForEachFilteredEdge(const Graph& g, NodeId u, Direction dir, const std::vector<SymId>& type_filter,
                         const TimeFilter& tf, Fn&& fn) {
  const NodeRecord* nr = g.GetNodeById(u);
  if (!nr) return;
  if (dir == Direction::kOut || dir == Direction::kBoth) {
    for (const auto& e : nr->out_edges) {
      if (g.EdgeMatchesFilter(e, type_filter, tf)) {
        if (!fn(e, true)) return;
      }
    }
  }
  if (dir == Direction::kIn || dir == Direction::kBoth) {
    for (const auto& e : nr->in_edges) {
      if (g.EdgeMatchesFilter(e, type_filter, tf)) {
        if (!fn(e, false)) return;
      }
    }
  }
}

}  // namespace

std::vector<NeighborItem> QueryNeighbors(const Graph& g, const NeighborQuery& q) {
  std::vector<NeighborItem> out;
  if (q.node_id == kInvalidNodeId || q.limit == 0) return out;
  if (!g.GetNodeById(q.node_id)) return out;

  out.reserve(std::min<uint32_t>(q.limit, 64));
  ForEachFilteredEdge(g, q.node_id, q.dir, q.type_filter, q.time_filter,
                      [&](const AdjEntry& e, bool is_out) -> bool {
                        out.push_back(NeighborItem{e.neighbor, e.edge_id, is_out});
                        return out.size() < q.limit;
                      });
  return out;
}

SubgraphResult ExtractSubgraph(const Graph& g, const SubgraphQuery& q) {
  SubgraphResult res;
  if (q.seeds.empty()) return res;

  FlatIdSet visited_nodes(std::min<uint32_t>(q.max_nodes, 128));
  FlatIdSet visited_edges(std::min<uint32_t>(q.max_edges, 128));
  res.nodes.reserve(std::min<uint32_t>(q.max_nodes, 64));
  res.edges.reserve(std::min<uint32_t>(q.max_edges, 128));

  std::vector<std::pair<NodeId, uint32_t>> bfs;
  bfs.reserve(std::min<uint32_t>(q.max_nodes, 64));
  for (NodeId seed : q.seeds) {
    const NodeRecord* nr = g.GetNodeById(seed);
    if (!nr) continue;
    if (visited_nodes.Contains(seed)) continue;
    if (res.nodes.size() >= q.max_nodes) {
      res.truncated = true;
      break;
    }
    visited_nodes.Insert(seed);
    res.nodes.push_back(seed);
    bfs.emplace_back(seed, 0u);
  }

  size_t head = 0;
  while (head < bfs.size()) {
    auto [u, depth] = bfs[head++];
    if (depth >= q.max_depth) continue;

    ForEachFilteredEdge(g, u, q.dir, q.type_filter, q.time_filter, [&](const AdjEntry& e, bool /*is_out*/) -> bool {
      const NodeRecord* v_rec = g.GetNodeById(e.neighbor);
      if (!v_rec) return true;
      if (!NodeMatchesLabels(*v_rec, q.label_filter)) return true;

      bool node_already = visited_nodes.Contains(e.neighbor);
      bool edge_already = visited_edges.Contains(e.edge_id);

      // Check MAX_EDGES before adding a new node so edge truncation never leaves orphan nodes.
      if (!edge_already && res.edges.size() >= q.max_edges) {
        res.truncated = true;
        return false;
      }

      if (!node_already) {
        if (res.nodes.size() >= q.max_nodes) {
          res.truncated = true;
          // Continue scanning remaining edges of u that may connect to already-visited nodes.
          return true;
        }
        visited_nodes.Insert(e.neighbor);
        res.nodes.push_back(e.neighbor);
        if (depth + 1 < q.max_depth) {
          bfs.emplace_back(e.neighbor, depth + 1);
        }
      }

      if (!edge_already) {
        visited_edges.Insert(e.edge_id);
        res.edges.push_back(e.edge_id);
      }
      return true;
    });

    if (res.truncated && res.nodes.size() >= q.max_nodes && res.edges.size() >= q.max_edges) {
      break;
    }
  }

  return res;
}

namespace {

// Unweighted BFS shortest path within `q.max_depth`; sets `weight_overflow` if edge sum overflows.
ShortestPathResult FindShortestPathUnweighted(const Graph& g, const ShortestPathQuery& q) {
  ShortestPathResult res;
  struct ParentInfo {
    NodeId parent = kInvalidNodeId;
    EdgeId via_edge = kInvalidEdgeId;
    uint32_t depth = 0;
  };
  std::unordered_map<NodeId, ParentInfo> visited;
  visited.emplace(q.src_id, ParentInfo{kInvalidNodeId, kInvalidEdgeId, 0});

  std::queue<NodeId> bfs;
  bfs.push(q.src_id);

  bool found = false;
  while (!bfs.empty() && !found) {
    NodeId u = bfs.front();
    bfs.pop();
    uint32_t d = visited[u].depth;
    if (d >= q.max_depth) continue;

    ForEachFilteredEdge(g, u, q.dir, q.type_filter, q.time_filter, [&](const AdjEntry& e, bool /*is_out*/) -> bool {
      if (visited.find(e.neighbor) != visited.end()) return true;
      visited.emplace(e.neighbor, ParentInfo{u, e.edge_id, d + 1});
      if (e.neighbor == q.dst_id) {
        found = true;
        return false;
      }
      if (d + 1 < q.max_depth) {
        bfs.push(e.neighbor);
      }
      return true;
    });
  }

  if (!found) return res;
  res.found = true;
  NodeId cur = q.dst_id;
  double wsum = 0.0;
  while (cur != kInvalidNodeId) {
    res.nodes.push_back(cur);
    const auto& p = visited[cur];
    if (p.via_edge != kInvalidEdgeId) {
      res.edges.push_back(p.via_edge);
      if (const EdgeRecord* er = g.GetEdge(p.via_edge)) {
        wsum += er->weight;
      }
    }
    cur = p.parent;
  }
  std::reverse(res.nodes.begin(), res.nodes.end());
  std::reverse(res.edges.begin(), res.edges.end());
  res.length = static_cast<uint32_t>(res.edges.size());
  if (!std::isfinite(wsum)) {
    res = {};
    res.weight_overflow = true;
    return res;
  }
  res.total_weight = wsum;
  return res;
}

// Weighted Dijkstra with exact hop-constrained state (node, hops) to avoid pruning
// slightly heavier but shorter-hop paths that can reach dst within max_depth.
ShortestPathResult FindShortestPathWeighted(const Graph& g, const ShortestPathQuery& q) {
  ShortestPathResult res;
  struct State {
    double dist;
    uint32_t hops;
    NodeId node;
    bool operator>(const State& o) const noexcept {
      if (dist != o.dist) return dist > o.dist;
      return hops > o.hops;
    }
  };
  struct BestInfo {
    double dist = std::numeric_limits<double>::infinity();
    NodeId parent = kInvalidNodeId;
    uint32_t parent_hops = 0;
    EdgeId via_edge = kInvalidEdgeId;
  };

  auto StateKey = [](NodeId n, uint32_t h) -> uint64_t {
    return (static_cast<uint64_t>(n) << 32) | static_cast<uint64_t>(h);
  };

  std::unordered_map<uint64_t, BestInfo> best;
  std::unordered_map<NodeId, uint32_t> min_popped_hops;
  best.emplace(StateKey(q.src_id, 0), BestInfo{0.0, kInvalidNodeId, 0, kInvalidEdgeId});

  std::priority_queue<State, std::vector<State>, std::greater<State>> pq;
  pq.push(State{0.0, 0, q.src_id});

  while (!pq.empty()) {
    State cur = pq.top();
    pq.pop();

    uint64_t cur_key = StateKey(cur.node, cur.hops);
    auto bit = best.find(cur_key);
    if (bit == best.end() || cur.dist > bit->second.dist) continue;

    // Pareto dominance: since pq pops in non-decreasing dist order, any earlier popped state
    // for cur.node had <= cur.dist; if it also had <= cur.hops, cur is strictly dominated.
    auto mit = min_popped_hops.find(cur.node);
    if (mit != min_popped_hops.end() && mit->second <= cur.hops) {
      continue;
    }
    min_popped_hops[cur.node] = cur.hops;

    if (cur.node == q.dst_id) {
      // Infinity sorts after every representable candidate. Only error
      // once the destination itself is reached at an overflowing cost.
      if (!std::isfinite(cur.dist)) {
        res.weight_overflow = true;
        return res;
      }
      res.found = true;
      res.total_weight = cur.dist;
      NodeId p = q.dst_id;
      uint32_t ph = cur.hops;
      while (p != kInvalidNodeId) {
        res.nodes.push_back(p);
        const auto& info = best[StateKey(p, ph)];
        if (info.via_edge != kInvalidEdgeId) {
          res.edges.push_back(info.via_edge);
        }
        p = info.parent;
        ph = info.parent_hops;
      }
      std::reverse(res.nodes.begin(), res.nodes.end());
      std::reverse(res.edges.begin(), res.edges.end());
      res.length = static_cast<uint32_t>(res.edges.size());
      return res;
    }

    if (cur.hops >= q.max_depth) continue;

    ForEachFilteredEdge(g, cur.node, q.dir, q.type_filter, q.time_filter,
                        [&](const AdjEntry& e, bool /*is_out*/) -> bool {
                          const EdgeRecord* er = g.GetEdge(e.edge_id);
                          if (!er) return true;
                          uint32_t nh = cur.hops + 1;
                          auto nmit = min_popped_hops.find(e.neighbor);
                          if (nmit != min_popped_hops.end() && nmit->second <= nh) return true;
                          double nd = cur.dist + er->weight;
                          uint64_t nkey = StateKey(e.neighbor, nh);
                          auto nit = best.find(nkey);
                          if (nit == best.end() || nd < nit->second.dist) {
                            best[nkey] = BestInfo{nd, cur.node, cur.hops, e.edge_id};
                            pq.push(State{nd, nh, e.neighbor});
                          }
                          return true;
                        });
  }

  return res;
}

}  // namespace

ShortestPathResult FindShortestPath(const Graph& g, const ShortestPathQuery& q) {
  ShortestPathResult res;
  if (!g.GetNodeById(q.src_id) || !g.GetNodeById(q.dst_id)) return res;

  if (q.src_id == q.dst_id) {
    res.found = true;
    res.length = 0;
    res.total_weight = 0.0;
    res.nodes.push_back(q.src_id);
    return res;
  }

  if (q.max_depth == 0) return res;
  return q.weighted ? FindShortestPathWeighted(g, q) : FindShortestPathUnweighted(g, q);
}

}  // namespace gemini_graph
