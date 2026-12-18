#include "graph_traversal.h"

#include <algorithm>
#include <cmath>
#include <limits>
#include <queue>
#include <unordered_map>
#include <unordered_set>

namespace gemini_graph {

namespace {

bool NodeMatchesLabels(const NodeRecord& nr, const std::vector<SymId>& label_filter) noexcept {
  if (label_filter.empty()) return true;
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

  std::unordered_set<NodeId> visited_nodes;
  std::unordered_set<EdgeId> visited_edges;
  visited_nodes.reserve(std::min<uint32_t>(q.max_nodes, 256));
  visited_edges.reserve(std::min<uint32_t>(q.max_edges, 512));

  std::queue<std::pair<NodeId, uint32_t>> bfs;
  for (NodeId seed : q.seeds) {
    const NodeRecord* nr = g.GetNodeById(seed);
    if (!nr) continue;
    if (visited_nodes.contains(seed)) continue;
    if (res.nodes.size() >= q.max_nodes) {
      res.truncated = true;
      break;
    }
    visited_nodes.insert(seed);
    res.nodes.push_back(seed);
    bfs.push({seed, 0});
  }

  while (!bfs.empty()) {
    auto [u, depth] = bfs.front();
    bfs.pop();
    if (depth >= q.max_depth) continue;

    ForEachFilteredEdge(g, u, q.dir, q.type_filter, q.time_filter, [&](const AdjEntry& e, bool /*is_out*/) -> bool {
      const NodeRecord* v_rec = g.GetNodeById(e.neighbor);
      if (!v_rec) return true;
      if (!NodeMatchesLabels(*v_rec, q.label_filter)) return true;

      bool node_already = (visited_nodes.find(e.neighbor) != visited_nodes.end());
      bool edge_already = (visited_edges.find(e.edge_id) != visited_edges.end());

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
        visited_nodes.insert(e.neighbor);
        res.nodes.push_back(e.neighbor);
        if (depth + 1 < q.max_depth) {
          bfs.push({e.neighbor, depth + 1});
        }
      }

      if (!edge_already) {
        visited_edges.insert(e.edge_id);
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

  if (!q.weighted) {
    // Unweighted BFS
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

      ForEachFilteredEdge(g, u, q.dir, q.type_filter, q.time_filter,
                          [&](const AdjEntry& e, bool /*is_out*/) -> bool {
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

}  // namespace gemini_graph
