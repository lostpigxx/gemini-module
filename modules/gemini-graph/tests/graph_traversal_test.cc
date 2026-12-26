#include <gtest/gtest.h>

#include <limits>
#include <memory>

#include "graph_algo.h"
#include "graph_store.h"
#include "graph_traversal.h"

using namespace gemini_graph;

namespace {

void BuildSampleAgentGraph(Graph* g) {
  // alice -> proj_a (WORKS_ON, expired at 2000)
  // alice -> proj_b (WORKS_ON, valid from 2000)
  // proj_b -> svc_auth (DEPENDS_ON, weight 1.0)
  // svc_auth -> db_pg (DEPENDS_ON, weight 2.0)
  // proj_b -> db_pg (DEPENDS_ON, weight 10.0)  // longer weighted path, shorter unweighted path
  EdgeAddOptions o;
  o.autocreate = true;
  o.temporal.valid_from_ms = 1000;
  o.temporal.created_ms = 1000;
  EdgeId e_old = kInvalidEdgeId;
  ASSERT_EQ(g->AddEdge("alice", "proj_a", "WORKS_ON", o, &e_old), GraphErr::kOk);

  EdgeAddOptions sup;
  sup.autocreate = true;
  sup.weight = 1.0;
  ASSERT_EQ(g->SupersedeEdge(e_old, "alice", "proj_b", "WORKS_ON", 2000, sup), GraphErr::kOk);

  EdgeAddOptions d1;
  d1.autocreate = true;
  d1.weight = 1.0;
  ASSERT_EQ(g->AddEdge("proj_b", "svc_auth", "DEPENDS_ON", d1), GraphErr::kOk);

  EdgeAddOptions d2;
  d2.autocreate = true;
  d2.weight = 2.0;
  ASSERT_EQ(g->AddEdge("svc_auth", "db_pg", "DEPENDS_ON", d2), GraphErr::kOk);

  EdgeAddOptions d3;
  d3.autocreate = true;
  d3.weight = 10.0;
  ASSERT_EQ(g->AddEdge("proj_b", "db_pg", "DEPENDS_ON", d3), GraphErr::kOk);
}

}  // namespace

TEST(GraphTraversalTest, SparsePprMatchesDenseFrontier) {
  Graph g;
  BuildSampleAgentGraph(&g);
  PprQuery q;
  q.seeds = {{g.FindNodeId("alice"), 1.0}};
  auto expected = ComputePPR(g, q);
  ASSERT_FALSE(expected.empty());
  for (int i = 0; i < 20000; ++i) ASSERT_EQ(g.SetNode(std::to_string(i), {}), GraphErr::kOk);
  auto actual = ComputePPR(g, q);
  ASSERT_EQ(actual.size(), expected.size());
  for (size_t i = 0; i < actual.size(); ++i) {
    EXPECT_EQ(actual[i].node_id, expected[i].node_id);
    EXPECT_DOUBLE_EQ(actual[i].score, expected[i].score);
  }
}

TEST(GraphTraversalTest, SubgraphAndTemporalSlicing) {
  Graph g;
  BuildSampleAgentGraph(&g);

  // Current 2-hop subgraph from alice should see proj_b, svc_auth, db_pg (NOT proj_a)
  SubgraphQuery q;
  q.seeds = {g.FindNodeId("alice")};
  q.max_depth = 2;
  q.dir = Direction::kOut;
  q.time_filter = TimeFilter::Current();
  auto res = ExtractSubgraph(g, q);
  EXPECT_FALSE(res.truncated);
  EXPECT_EQ(res.nodes.size(), 4u);  // alice, proj_b, svc_auth, db_pg

  // Historical subgraph at t=1500 should only see alice -> proj_a
  q.time_filter = TimeFilter::At(1500);
  auto hist = ExtractSubgraph(g, q);
  EXPECT_EQ(hist.nodes.size(), 2u);  // alice, proj_a
  EXPECT_EQ(hist.edges.size(), 1u);
}

TEST(GraphTraversalTest, ShortestPathUnweightedVsWeighted) {
  Graph g;
  BuildSampleAgentGraph(&g);

  ShortestPathQuery q;
  q.src_id = g.FindNodeId("proj_b");
  q.dst_id = g.FindNodeId("db_pg");
  q.dir = Direction::kOut;

  // Unweighted: direct edge proj_b -> db_pg (1 hop, weight 10)
  q.weighted = false;
  auto uw = FindShortestPath(g, q);
  ASSERT_TRUE(uw.found);
  EXPECT_EQ(uw.length, 1u);
  EXPECT_DOUBLE_EQ(uw.total_weight, 10.0);

  // Weighted: proj_b -> svc_auth -> db_pg (2 hops, weight 3.0)
  q.weighted = true;
  auto w = FindShortestPath(g, q);
  ASSERT_TRUE(w.found);
  EXPECT_EQ(w.length, 2u);
  EXPECT_DOUBLE_EQ(w.total_weight, 3.0);
  ASSERT_EQ(w.nodes.size(), 3u);
  EXPECT_EQ(g.GetNodeById(w.nodes[1])->ext_id, "svc_auth");
}

TEST(GraphAlgoTest, PersonalizedPageRankRanking) {
  Graph g;
  BuildSampleAgentGraph(&g);

  PprQuery q;
  q.seeds = {{g.FindNodeId("alice"), 1.0}};
  q.dir = Direction::kOut;
  q.alpha = 0.85;
  q.iterations = 25;
  q.top_k = 10;
  q.exclude_seeds = true;

  auto ranked = ComputePPR(g, q);
  ASSERT_EQ(ranked.size(), 3u);  // proj_b, svc_auth, db_pg (proj_a excluded because expired)
  EXPECT_EQ(g.GetNodeById(ranked[0].node_id)->ext_id, "proj_b");
  EXPECT_GT(ranked[0].score, ranked[1].score);
}

TEST(GraphTraversalTest, WeightedShortestPathRespectsMaxDepthHopTradeoff) {
  Graph g;
  EdgeAddOptions o;
  o.autocreate = true;
  // S -> A (1) -> B (1): total weight 2, hops 2
  o.weight = 1.0;
  ASSERT_EQ(g.AddEdge("S", "A", "E", o), GraphErr::kOk);
  ASSERT_EQ(g.AddEdge("A", "B", "E", o), GraphErr::kOk);
  // S -> B (5): total weight 5, hops 1
  o.weight = 5.0;
  ASSERT_EQ(g.AddEdge("S", "B", "E", o), GraphErr::kOk);
  // B -> T (1): total weight 1, hops 1
  o.weight = 1.0;
  ASSERT_EQ(g.AddEdge("B", "T", "E", o), GraphErr::kOk);

  // With max_depth = 2, S -> A -> B -> T (3 hops) is too deep, but S -> B -> T (2 hops, weight 6) is valid!
  ShortestPathQuery q;
  q.src_id = g.FindNodeId("S");
  q.dst_id = g.FindNodeId("T");
  q.weighted = true;
  q.max_depth = 2;
  auto res = FindShortestPath(g, q);
  ASSERT_TRUE(res.found);
  EXPECT_EQ(res.length, 2u);
  EXPECT_DOUBLE_EQ(res.total_weight, 6.0);
  EXPECT_EQ(g.GetNodeById(res.nodes[1])->ext_id, "B");
}

TEST(GraphTraversalTest, SubgraphMaxEdgesDoesNotLeaveOrphanNodes) {
  Graph g;
  EdgeAddOptions o;
  o.autocreate = true;
  ASSERT_EQ(g.AddEdge("s", "n1", "E", o), GraphErr::kOk);
  ASSERT_EQ(g.AddEdge("s", "n2", "E", o), GraphErr::kOk);
  ASSERT_EQ(g.AddEdge("s", "n3", "E", o), GraphErr::kOk);

  SubgraphQuery q;
  q.seeds = {g.FindNodeId("s")};
  q.max_depth = 1;
  q.max_nodes = 100;
  q.max_edges = 2;
  auto res = ExtractSubgraph(g, q);
  EXPECT_TRUE(res.truncated);
  EXPECT_EQ(res.edges.size(), 2u);
  EXPECT_EQ(res.nodes.size(), 3u);  // seed + 2 connected neighbors, no orphan 3rd neighbor
}

TEST(GraphAlgoTest, PprZeroWeightAndSelfLoop) {
  Graph g;
  EdgeAddOptions o;
  o.autocreate = true;
  o.weight = 0.0;
  ASSERT_EQ(g.AddEdge("a", "zero_nbr", "E", o), GraphErr::kOk);
  o.weight = 1.0;
  ASSERT_EQ(g.AddEdge("a", "a", "E", o), GraphErr::kOk);
  ASSERT_EQ(g.AddEdge("a", "b", "E", o), GraphErr::kOk);

  PprQuery q;
  q.seeds = {{g.FindNodeId("a"), 1.0}};
  q.dir = Direction::kBoth;
  q.iterations = 15;
  q.top_k = 10;
  auto res = ComputePPR(g, q);
  // zero_nbr should receive zero probability mass and not appear.
  for (const auto& item : res) {
    EXPECT_NE(g.GetNodeById(item.node_id)->ext_id, "zero_nbr");
  }
}

TEST(GraphTraversalTest, NeighborsSubgraphShortestPathAndPprEdgeCases) {
  Graph g;
  NodeSetOptions n_person;
  n_person.labels = {"Person"};
  NodeSetOptions n_svc;
  n_svc.labels = {"Service"};
  ASSERT_EQ(g.SetNode("a", n_person), GraphErr::kOk);
  ASSERT_EQ(g.SetNode("b", n_svc), GraphErr::kOk);
  ASSERT_EQ(g.SetNode("c", n_person), GraphErr::kOk);
  ASSERT_EQ(g.SetNode("isolated", n_person), GraphErr::kOk);

  EdgeAddOptions o;
  o.weight = 2.0;
  o.temporal.valid_from_ms = 100;
  o.temporal.valid_to_ms = 500;
  ASSERT_EQ(g.AddEdge("a", "b", "CALLS", o), GraphErr::kOk);
  o.temporal.valid_to_ms = kTimePosInf;
  o.weight = 1.0;
  ASSERT_EQ(g.AddEdge("a", "b", "OWNS", o), GraphErr::kOk);
  ASSERT_EQ(g.AddEdge("b", "c", "OWNS", o), GraphErr::kOk);

  // QueryNeighbors with Direction::kIn, kBoth, limit, type filter, time filter
  NeighborQuery nq;
  nq.node_id = g.FindNodeId("b");
  nq.dir = Direction::kIn;
  nq.time_filter = TimeFilter::All();
  nq.limit = 1;
  auto nbrs = QueryNeighbors(g, nq);
  EXPECT_EQ(nbrs.size(), 1u);

  nq.dir = Direction::kBoth;
  nq.limit = 10;
  nq.time_filter = TimeFilter::At(200);
  nbrs = QueryNeighbors(g, nq);
  EXPECT_EQ(nbrs.size(), 3u);

  // ExtractSubgraph with label_filter, type_filter, max_nodes truncation, invalid seed
  SubgraphQuery sq;
  sq.seeds = {g.FindNodeId("a"), kInvalidNodeId};
  sq.max_depth = 2;
  sq.dir = Direction::kOut;
  sq.label_filter = {g.Symbols().Find("Person")};
  sq.type_filter = {g.Symbols().Find("OWNS")};
  auto sub_lbl = ExtractSubgraph(g, sq);
  // b is Service so filtered out; only seed a remains
  EXPECT_EQ(sub_lbl.nodes.size(), 1u);

  sq.label_filter.clear();
  sq.max_nodes = 2;
  auto sub_trunc = ExtractSubgraph(g, sq);
  EXPECT_TRUE(sub_trunc.truncated);
  EXPECT_EQ(sub_trunc.nodes.size(), 2u);

  // ShortestPath: same src==dst, unreachable dst, invalid node, Direction::kIn/kBoth
  ShortestPathQuery sp;
  sp.src_id = g.FindNodeId("a");
  sp.dst_id = g.FindNodeId("a");
  auto sp_same = FindShortestPath(g, sp);
  EXPECT_TRUE(sp_same.found);
  EXPECT_EQ(sp_same.length, 0u);

  sp.dst_id = g.FindNodeId("isolated");
  EXPECT_FALSE(FindShortestPath(g, sp).found);
  sp.weighted = true;
  EXPECT_FALSE(FindShortestPath(g, sp).found);

  sp.src_id = g.FindNodeId("c");
  sp.dst_id = g.FindNodeId("a");
  sp.dir = Direction::kIn;
  sp.weighted = false;
  auto sp_in = FindShortestPath(g, sp);
  EXPECT_TRUE(sp_in.found);
  EXPECT_EQ(sp_in.length, 2u);

  // PPR with dangling node (isolated), Direction::kIn, top_k=0, empty seeds
  PprQuery pq;
  pq.seeds = {{g.FindNodeId("isolated"), 1.0}};
  pq.iterations = 5;
  pq.top_k = 5;
  auto ppr_iso = ComputePPR(g, pq);
  EXPECT_EQ(ppr_iso.size(), 1u);

  pq.seeds = {{g.FindNodeId("c"), 1.0}};
  pq.dir = Direction::kIn;
  pq.time_filter = TimeFilter::All();
  pq.type_filter = {g.Symbols().Find("OWNS")};
  auto ppr_in = ComputePPR(g, pq);
  EXPECT_GE(ppr_in.size(), 2u);

  pq.seeds.clear();
  EXPECT_TRUE(ComputePPR(g, pq).empty());
}

TEST(GraphTraversalTest, TruncatedSubgraphNeverRefersToAnExcludedSeed) {
  Graph g;
  EdgeAddOptions add;
  add.autocreate = true;
  ASSERT_EQ(g.AddEdge("a", "b", "T", add), GraphErr::kOk);
  ASSERT_EQ(g.AddEdge("a", "a", "T", add), GraphErr::kOk);
  SubgraphQuery q;
  q.seeds = {0, 0, 1};
  q.dir = Direction::kBoth;
  q.max_nodes = 1;
  auto one = ExtractSubgraph(g, q);
  EXPECT_TRUE(one.truncated);
  EXPECT_EQ(one.nodes, std::vector<NodeId>{0});
  EXPECT_EQ(one.edges, std::vector<EdgeId>{1});
  q.max_nodes = 0;
  auto none = ExtractSubgraph(g, q);
  EXPECT_TRUE(none.truncated);
  EXPECT_TRUE(none.nodes.empty());
  EXPECT_TRUE(none.edges.empty());
  q.seeds = {kInvalidNodeId};
  EXPECT_FALSE(ExtractSubgraph(g, q).truncated);
}

TEST(GraphAlgoTest, PprExtremeFiniteWeightsPreserveScoreAndRank) {
  for (double w : {1.0, 1e308, std::numeric_limits<double>::denorm_min()}) {
    Graph g;
    EdgeAddOptions add;
    add.autocreate = true;
    add.weight = w;
    ASSERT_EQ(g.AddEdge("a", "b", "T", add), GraphErr::kOk);
    ASSERT_EQ(g.AddEdge("a", "c", "T", add), GraphErr::kOk);
    ASSERT_EQ(g.AddEdge("b", "c", "T", add), GraphErr::kOk);
    PprQuery q;
    q.seeds = {{0, w}, {1, w}};
    q.iterations = 1;
    q.alpha = 0.8;
    auto rows = ComputePPR(g, q);
    ASSERT_EQ(rows.size(), 3u);
    EXPECT_EQ(rows[0].node_id, 2u);
    EXPECT_NEAR(rows[0].score, 0.6, 1e-12);
    EXPECT_EQ(rows[1].node_id, 1u);
    EXPECT_NEAR(rows[1].score, 0.3, 1e-12);
    EXPECT_EQ(rows[2].node_id, 0u);
    EXPECT_NEAR(rows[2].score, 0.1, 1e-12);
    EXPECT_NEAR(rows[0].score + rows[1].score + rows[2].score, 1.0, 1e-12);

    // A valid tiny seed can have a scaled mass of zero, but is still a seed.
    q.exclude_seeds = true;
    q.seeds = {{0, 1e308}, {1, 1e-300}, {1, 1e-300}};
    rows = ComputePPR(g, q);
    ASSERT_EQ(rows.size(), 1u);
    EXPECT_EQ(rows[0].node_id, 2u);
  }
}

TEST(GraphTraversalTest, PathOverflowOnlyFailsWhenNoFinitePathCanWin) {
  Graph g;
  EdgeAddOptions add;
  add.autocreate = true;
  add.weight = 1e308;
  ASSERT_EQ(g.AddEdge("s", "a", "R", add), GraphErr::kOk);
  ASSERT_EQ(g.AddEdge("a", "t", "R", add), GraphErr::kOk);
  ShortestPathQuery q;
  q.src_id = 0;
  q.dst_id = 2;
  EXPECT_TRUE(FindShortestPath(g, q).weight_overflow);
  q.weighted = true;
  auto overflow = FindShortestPath(g, q);
  EXPECT_FALSE(overflow.found);
  EXPECT_TRUE(overflow.weight_overflow);
  add.weight = 5e307;
  ASSERT_EQ(g.AddEdge("s", "b", "R", add), GraphErr::kOk);
  ASSERT_EQ(g.AddEdge("b", "c", "R", add), GraphErr::kOk);
  ASSERT_EQ(g.AddEdge("c", "t", "R", add), GraphErr::kOk);
  auto finite = FindShortestPath(g, q);
  EXPECT_FALSE(finite.weight_overflow);
  EXPECT_TRUE(finite.found);
  EXPECT_EQ(finite.length, 3u);
  EXPECT_DOUBLE_EQ(finite.total_weight, 1.5e308);
  q.max_depth = 2;
  EXPECT_TRUE(FindShortestPath(g, q).weight_overflow);
  q.max_depth = 1;
  EXPECT_FALSE(FindShortestPath(g, q).weight_overflow);
}

TEST(GraphAlgoTest, WeightedPprDenseMatchesSparseAndConvergesAccurately) {
  Graph g;
  EdgeAddOptions add;
  add.autocreate = true;
  // Build a non-unit weighted cyclic graph with expired edges mixed in.
  add.weight = 1.5;
  ASSERT_EQ(g.AddEdge("n0", "n1", "R", add), GraphErr::kOk);
  add.weight = 3.0;
  ASSERT_EQ(g.AddEdge("n0", "n2", "R", add), GraphErr::kOk);
  add.weight = 0.75;
  ASSERT_EQ(g.AddEdge("n1", "n2", "R", add), GraphErr::kOk);
  add.weight = 2.25;
  ASSERT_EQ(g.AddEdge("n2", "n0", "R", add), GraphErr::kOk);
  add.weight = 0.5;
  ASSERT_EQ(g.AddEdge("n2", "n3", "R", add), GraphErr::kOk);
  // Expired edge should be ignored in CURRENT mode.
  add.weight = 100.0;
  add.temporal.valid_from_ms = 100;
  add.temporal.valid_to_ms = 200;
  ASSERT_EQ(g.AddEdge("n0", "n3", "R", add), GraphErr::kOk);

  PprQuery q;
  q.seeds = {{g.FindNodeId("n0"), 0.7}, {g.FindNodeId("n1"), 0.3}};
  q.alpha = 0.85;
  q.iterations = 50;
  q.top_k = 10;

  auto dense_res = ComputePPR(g, q);
  ASSERT_EQ(dense_res.size(), 4u);
  double sum = 0.0;
  for (const auto& item : dense_res) sum += item.score;
  EXPECT_NEAR(sum, 1.0, 1e-6);

  // Add >16384 isolated nodes to force sparse mode without promotion and verify exact parity.
  for (int i = 0; i < 20000; ++i) {
    ASSERT_EQ(g.SetNode("iso_" + std::to_string(i), {}), GraphErr::kOk);
  }
  auto sparse_res = ComputePPR(g, q);
  ASSERT_EQ(sparse_res.size(), dense_res.size());
  for (size_t i = 0; i < dense_res.size(); ++i) {
    EXPECT_EQ(sparse_res[i].node_id, dense_res[i].node_id);
    EXPECT_DOUBLE_EQ(sparse_res[i].score, dense_res[i].score);
  }
}

TEST(GraphAlgoTest, HybridPullPprMatchesSparsePushOnUnitAndWeightedGraphs) {
  auto verify_graph = [](bool weighted) {
    Graph g;
    constexpr int kNodes = 160;
    for (int i = 0; i < kNodes; ++i) {
      ASSERT_EQ(g.SetNode("v" + std::to_string(i), {}), GraphErr::kOk);
    }
    EdgeAddOptions o;
    for (int i = 0; i < kNodes; ++i) {
      if (i == 159) continue;  // Leave one dangling node.
      for (int step = 1; step <= 4; ++step) {
        int dst = (i * 7 + step * 13) % kNodes;
        o.weight = weighted ? (0.5 + static_cast<double>((i + step) % 5) * 0.4) : 1.0;
        ASSERT_EQ(g.AddEdge("v" + std::to_string(i), "v" + std::to_string(dst), "REL", o), GraphErr::kOk);
      }
    }
    for (Direction dir : {Direction::kOut, Direction::kIn, Direction::kBoth}) {
      PprQuery q;
      q.seeds = {{g.FindNodeId("v0"), 0.6}, {g.FindNodeId("v5"), 0.3}, {g.FindNodeId("v11"), 0.1}};
      q.dir = dir;
      q.alpha = 0.85;
      q.iterations = 20;
      q.top_k = 20;
      q.exclude_seeds = (dir == Direction::kBoth);

      // Triggers full-dense Pull CSR path (kNodes >= 64, active >= n/4) and populates cache.
      auto pull_res = ComputePPR(g, q);
      ASSERT_FALSE(pull_res.empty());
      ASSERT_NE(g.GetPprCache(), nullptr);

      // Second query hits the cached Pull CSR with different alpha/seeds parity check.
      auto cached_res = ComputePPR(g, q);
      ASSERT_EQ(cached_res.size(), pull_res.size());
      for (size_t i = 0; i < pull_res.size(); ++i) {
        EXPECT_EQ(cached_res[i].node_id, pull_res[i].node_id);
        EXPECT_NEAR(cached_res[i].score, pull_res[i].score, 1e-13);
      }

      // Clone and add 20,000 isolated nodes so the query stays strictly in Sparse Push mode
      // (slot_node.size() <= 160 < (20160 / 16)), providing an exact reference baseline.
      std::unique_ptr<Graph, void (*)(Graph*)> ref(g.Clone(), [](Graph* p) {
        p->~Graph();
        RMFree(p);
      });
      EXPECT_EQ(ref->GetPprCache(), nullptr);
      for (int i = 0; i < 20000; ++i) {
        ASSERT_EQ(ref->SetNode("pad_" + std::to_string(i), {}), GraphErr::kOk);
      }
      PprQuery ref_q = q;
      ref_q.seeds = {
          {ref->FindNodeId("v0"), 0.6}, {ref->FindNodeId("v5"), 0.3}, {ref->FindNodeId("v11"), 0.1}};
      auto push_res = ComputePPR(*ref, ref_q);
      ASSERT_EQ(pull_res.size(), push_res.size());
      for (size_t i = 0; i < pull_res.size(); ++i) {
        EXPECT_EQ(g.GetNodeById(pull_res[i].node_id)->ext_id, ref->GetNodeById(push_res[i].node_id)->ext_id);
        EXPECT_NEAR(pull_res[i].score, push_res[i].score, 1e-13);
      }
    }
  };
  verify_graph(false);
  verify_graph(true);
}

TEST(GraphAlgoTest, PprPullCsrCacheInvalidatesOnMutations) {
  Graph g;
  for (int i = 0; i < 100; ++i) ASSERT_EQ(g.SetNode("n" + std::to_string(i), {}), GraphErr::kOk);
  EdgeAddOptions o;
  EdgeId sample_edge = kInvalidEdgeId;
  for (int i = 0; i < 100; ++i) {
    for (int step = 1; step <= 4; ++step) {
      EdgeId eid = kInvalidEdgeId;
      ASSERT_EQ(g.AddEdge("n" + std::to_string(i), "n" + std::to_string((i + step * 7) % 100), "E", o, &eid),
                GraphErr::kOk);
      if (i == 0 && step == 1) sample_edge = eid;
    }
  }
  PprQuery q;
  q.seeds = {{g.FindNodeId("n0"), 1.0}};
  q.iterations = 15;
  q.top_k = 10;

  auto r1 = ComputePPR(g, q);
  ASSERT_NE(g.GetPprCache(), nullptr);
  size_t mem_with_cache = g.MemoryUsage();

  // Weight update invalidates cache and changes PPR scores.
  EdgeUpdateOptions up;
  up.weight = 100.0;
  ASSERT_EQ(g.SetEdge(sample_edge, up), GraphErr::kOk);
  EXPECT_EQ(g.GetPprCache(), nullptr);
  EXPECT_LT(g.MemoryUsage(), mem_with_cache);

  auto r2 = ComputePPR(g, q);
  ASSERT_NE(g.GetPprCache(), nullptr);
  EXPECT_GT(r2[0].score, 0.0);
  // Target of heavily weighted edge (n7) should now outrank its unweighted score.
  auto score_of = [&](const std::vector<PprResultItem>& rows, const char* name) {
    NodeId id = g.FindNodeId(name);
    for (const auto& r : rows) {
      if (r.node_id == id) return r.score;
    }
    return 0.0;
  };
  EXPECT_GT(score_of(r2, "n7"), score_of(r1, "n7"));

  // Edge deletion invalidates cache.
  ASSERT_TRUE(g.DelEdge(sample_edge));
  EXPECT_EQ(g.GetPprCache(), nullptr);

  // Re-warm then test new node creation invalidation.
  (void)ComputePPR(g, q);
  ASSERT_NE(g.GetPprCache(), nullptr);
  ASSERT_EQ(g.SetNode("n_extra", {}), GraphErr::kOk);
  EXPECT_EQ(g.GetPprCache(), nullptr);

  // Re-warm then test node deletion invalidation.
  (void)ComputePPR(g, q);
  ASSERT_NE(g.GetPprCache(), nullptr);
  ASSERT_TRUE(g.DelNode("n_extra"));
  EXPECT_EQ(g.GetPprCache(), nullptr);
}

TEST(GraphTraversalTest, SubgraphFlatIdSetRehashBeyondInlineCap) {
  Graph g;
  EdgeAddOptions o;
  o.autocreate = true;
  // Exceed FlatIdSet's 256-slot inline buffer (>128 nodes and edges) to exercise heap promotion.
  for (int i = 0; i < 200; ++i) {
    ASSERT_EQ(g.AddEdge("hub", "leaf_" + std::to_string(i), "E", o), GraphErr::kOk);
  }
  SubgraphQuery q;
  q.seeds = {g.FindNodeId("hub")};
  q.max_depth = 1;
  q.max_nodes = 300;
  q.max_edges = 300;
  auto res = ExtractSubgraph(g, q);
  EXPECT_FALSE(res.truncated);
  EXPECT_EQ(res.nodes.size(), 201u);
  EXPECT_EQ(res.edges.size(), 200u);
}

TEST(GraphStoreTest, EdgeRecordLazyPropsLifecycleAndSize) {
  static_assert(sizeof(EdgeRecord) == 64);
  Graph g;
  EdgeAddOptions o;
  o.autocreate = true;
  EdgeId e_empty = kInvalidEdgeId;
  ASSERT_EQ(g.AddEdge("a", "b", "R", o, &e_empty), GraphErr::kOk);
  ASSERT_NE(g.GetEdge(e_empty), nullptr);
  EXPECT_TRUE(g.GetEdge(e_empty)->props.empty());
  EXPECT_EQ(g.GetEdge(e_empty)->props.HeapBytes(), 0u);

  EdgeUpdateOptions up;
  up.props = {{"tag", PropValue::String("long_property_value_exceeding_sso_limit")}};
  bool mod = false;
  ASSERT_EQ(g.SetEdge(e_empty, up, &mod), GraphErr::kOk);
  EXPECT_TRUE(mod);
  EXPECT_EQ(g.GetEdge(e_empty)->props.size(), 1u);
  EXPECT_GT(g.GetEdge(e_empty)->props.HeapBytes(), 0u);

  // Replace with empty props releases the lazy allocation cleanly.
  EdgeUpdateOptions clr;
  clr.replace_props = true;
  ASSERT_EQ(g.SetEdge(e_empty, clr, &mod), GraphErr::kOk);
  EXPECT_TRUE(mod);
  EXPECT_TRUE(g.GetEdge(e_empty)->props.empty());
  EXPECT_EQ(g.GetEdge(e_empty)->props.HeapBytes(), 0u);

  // Repeating replace_props on already-empty props reports no modification.
  ASSERT_EQ(g.SetEdge(e_empty, clr, &mod), GraphErr::kOk);
  EXPECT_FALSE(mod);
}
