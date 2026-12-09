#include <chrono>
#include <cstdio>
#include <random>
#include <string>
#include <vector>

#include "graph_algo.h"
#include "graph_codec.h"
#include "graph_store.h"
#include "graph_traversal.h"

using namespace gemini_graph;

namespace {

double ElapsedMs(std::chrono::steady_clock::time_point start) {
  auto end = std::chrono::steady_clock::now();
  return std::chrono::duration<double, std::milli>(end - start).count();
}

}  // namespace

int main() {
  constexpr int kNodes = 50000;
  constexpr int kEdges = 250000;

  Graph g;
  std::mt19937_64 rng(42);

  std::vector<std::string> names;
  names.reserve(kNodes);
  for (int i = 0; i < kNodes; ++i) {
    names.push_back("n:" + std::to_string(i));
  }

  auto t0 = std::chrono::steady_clock::now();
  NodeSetOptions nopts;
  nopts.labels = {"Entity"};
  for (int i = 0; i < kNodes; ++i) {
    g.SetNode(names[i], nopts);
  }
  double node_ms = ElapsedMs(t0);

  auto t1 = std::chrono::steady_clock::now();
  EdgeAddOptions eopts;
  eopts.weight = 1.0;
  const char* kTypes[4] = {"RELATES_TO", "DEPENDS_ON", "MENTIONS", "OWNS"};
  for (int i = 0; i < kEdges; ++i) {
    int u = static_cast<int>(rng() % kNodes);
    int v = static_cast<int>(rng() % kNodes);
    g.AddEdge(names[u], names[v], kTypes[i & 3], eopts);
  }
  double edge_ms = ElapsedMs(t1);

  // 1-hop neighbors benchmark
  constexpr int kNbrOps = 50000;
  auto t2 = std::chrono::steady_clock::now();
  size_t total_nbrs = 0;
  for (int i = 0; i < kNbrOps; ++i) {
    NeighborQuery q{static_cast<NodeId>(i % kNodes), Direction::kOut, {}, TimeFilter::Current(), 100};
    total_nbrs += QueryNeighbors(g, q).size();
  }
  double nbr_ms = ElapsedMs(t2);

  // 2-hop subgraph benchmark
  constexpr int kSubOps = 5000;
  auto t3 = std::chrono::steady_clock::now();
  size_t total_sub_nodes = 0;
  for (int i = 0; i < kSubOps; ++i) {
    SubgraphQuery q;
    q.seeds = {static_cast<NodeId>(i % kNodes)};
    q.max_depth = 2;
    q.max_nodes = 200;
    q.max_edges = 1000;
    total_sub_nodes += ExtractSubgraph(g, q).nodes.size();
  }
  double sub_ms = ElapsedMs(t3);

  // PPR benchmark (15 iterations, Top-10)
  constexpr int kPprOps = 200;
  auto t4 = std::chrono::steady_clock::now();
  double score_acc = 0.0;
  for (int i = 0; i < kPprOps; ++i) {
    PprQuery q;
    q.seeds = {{static_cast<NodeId>(i % kNodes), 1.0}};
    q.iterations = 15;
    q.top_k = 10;
    auto res = ComputePPR(g, q);
    if (!res.empty()) score_acc += res[0].score;
  }
  double ppr_ms = ElapsedMs(t4);

  // Codec encode/decode benchmark
  std::string encoded;
  auto t5 = std::chrono::steady_clock::now();
  EncodeGraph(g, &encoded);
  double enc_ms = ElapsedMs(t5);

  Graph g2;
  auto t6 = std::chrono::steady_clock::now();
  DecodeGraph(encoded, &g2);
  double dec_ms = ElapsedMs(t6);

  auto st = g.GetStats();
  std::printf("=== gemini-graph Microbenchmark (%d nodes, %d edges) ===\n", kNodes, kEdges);
  std::printf("Memory Usage     : %.2f MB (%.1f B/edge incl. nodes & both adj lists)\n",
              static_cast<double>(st.memory_bytes) / (1024.0 * 1024.0),
              static_cast<double>(st.memory_bytes) / static_cast<double>(kEdges));
  std::printf("Node Insert      : %.1f ms (%.0f ops/s)\n", node_ms, kNodes * 1000.0 / node_ms);
  std::printf("Edge Insert      : %.1f ms (%.0f ops/s)\n", edge_ms, kEdges * 1000.0 / edge_ms);
  std::printf("1-hop Neighbors  : %.1f ms (%.0f ops/s, avg %.1f nbrs)\n", nbr_ms, kNbrOps * 1000.0 / nbr_ms,
              static_cast<double>(total_nbrs) / kNbrOps);
  std::printf("2-hop Subgraph   : %.1f ms (%.0f ops/s, avg %.1f nodes)\n", sub_ms, kSubOps * 1000.0 / sub_ms,
              static_cast<double>(total_sub_nodes) / kSubOps);
  std::printf("PPR (15 iter)    : %.1f ms (%.2f ms/query, checksum=%.4f)\n", ppr_ms, ppr_ms / kPprOps, score_acc);
  std::printf("RDB Encode/Decode: %.1f ms / %.1f ms (payload %.2f MB)\n", enc_ms, dec_ms,
              static_cast<double>(encoded.size()) / (1024.0 * 1024.0));
  return 0;
}
