#pragma once

#include <cstddef>
#include <cstdint>
#include <utility>
#include <vector>

#include "graph_store.h"
#include "graph_types.h"

namespace gemini_graph {

struct PprQuery {
  // (NodeId, seed_weight) pairs; normalized internally to sum to 1.0.
  std::vector<std::pair<NodeId, double>> seeds;
  Direction dir = Direction::kOut;
  std::vector<SymId> type_filter;
  TimeFilter time_filter = TimeFilter::Current();
  double alpha = 0.85;       // Damping factor (teleport probability = 1 - alpha)
  uint32_t iterations = 20;  // Power iteration steps
  uint32_t top_k = 10;
  bool exclude_seeds = false;
  double prune_eps = 1e-9;   // Active frontier threshold
};

struct PprResultItem {
  NodeId node_id = kInvalidNodeId;
  double score = 0.0;
};

// Returns true when a warm PprPullCsr cache should be used directly instead of
// starting in PprWalk's Sparse Push frontier.
bool ShouldUseCachedPullPpr(size_t num_nodes, uint32_t iterations) noexcept;

std::vector<PprResultItem> ComputePPR(const Graph& g, const PprQuery& q);

}  // namespace gemini_graph
