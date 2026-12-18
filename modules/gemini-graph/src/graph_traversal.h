#pragma once

#include <cstdint>
#include <vector>

#include "graph_store.h"
#include "graph_types.h"

namespace gemini_graph {

struct NeighborItem {
  NodeId neighbor_id = kInvalidNodeId;
  EdgeId edge_id = kInvalidEdgeId;
  bool is_outgoing = true;
};

struct NeighborQuery {
  NodeId node_id = kInvalidNodeId;
  Direction dir = Direction::kOut;
  std::vector<SymId> type_filter;
  TimeFilter time_filter = TimeFilter::Current();
  uint32_t limit = 100;
};

struct SubgraphQuery {
  std::vector<NodeId> seeds;
  uint32_t max_depth = 2;
  Direction dir = Direction::kOut;
  std::vector<SymId> type_filter;
  std::vector<SymId> label_filter;
  TimeFilter time_filter = TimeFilter::Current();
  uint32_t max_nodes = 1000;
  uint32_t max_edges = 5000;
};

struct SubgraphResult {
  std::vector<NodeId> nodes;
  std::vector<EdgeId> edges;
  bool truncated = false;
};

struct ShortestPathQuery {
  NodeId src_id = kInvalidNodeId;
  NodeId dst_id = kInvalidNodeId;
  Direction dir = Direction::kOut;
  std::vector<SymId> type_filter;
  TimeFilter time_filter = TimeFilter::Current();
  uint32_t max_depth = 10;
  bool weighted = false;
};

struct ShortestPathResult {
  bool found = false;
  bool weight_overflow = false;
  uint32_t length = 0;
  double total_weight = 0.0;
  std::vector<NodeId> nodes;
  std::vector<EdgeId> edges;
};

std::vector<NeighborItem> QueryNeighbors(const Graph& g, const NeighborQuery& q);
SubgraphResult ExtractSubgraph(const Graph& g, const SubgraphQuery& q);
ShortestPathResult FindShortestPath(const Graph& g, const ShortestPathQuery& q);

}  // namespace gemini_graph
