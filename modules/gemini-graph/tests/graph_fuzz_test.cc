#include <gtest/gtest.h>

#include <cstring>
#include <random>
#include <string>
#include <vector>

#include "graph_algo.h"
#include "graph_codec.h"
#include "graph_store.h"
#include "graph_traversal.h"

using namespace gemini_graph;

TEST(GraphFuzzTest, RandomizedCrudSupersedeCodecDigestInvariants) {
  Graph g;
  std::mt19937_64 rng(20261209ULL);

  constexpr int kMaxNodes = 120;
  std::vector<std::string> node_names;
  node_names.reserve(kMaxNodes);
  for (int i = 0; i < kMaxNodes; ++i) {
    node_names.push_back("n" + std::to_string(i));
  }

  const char* kLabels[5] = {"Person", "Project", "Service", "Doc", "Tool"};
  const char* kTypes[4] = {"WORKS_ON", "DEPENDS_ON", "MENTIONS", "USES"};
  std::vector<EdgeId> known_edges;

  int64_t ts = 1000;
  for (int step = 0; step < 3000; ++step) {
    ts += 10;
    int op = static_cast<int>(rng() % 10);

    if (op <= 2) {
      // SetNode (upsert)
      NodeSetOptions opts;
      opts.labels.push_back(kLabels[rng() % 5]);
      if (rng() % 2 == 0) {
        opts.props.emplace_back("k", PropValue::Int64(static_cast<int64_t>(rng() % 1000)));
      } else {
        opts.props.emplace_back("desc", PropValue::String("payload_" + std::to_string(rng() % 9999999999ULL)));
      }
      opts.replace_props = (rng() % 5 == 0);
      g.SetNode(node_names[rng() % kMaxNodes], opts);
    } else if (op <= 5) {
      // AddEdge
      EdgeAddOptions opts;
      opts.autocreate = true;
      opts.weight = static_cast<double>(rng() % 100) / 10.0;
      opts.temporal.valid_from_ms = ts;
      opts.temporal.created_ms = ts;
      opts.props.emplace_back("w", PropValue::Double(opts.weight));
      EdgeId eid = kInvalidEdgeId;
      if (g.AddEdge(node_names[rng() % kMaxNodes], node_names[rng() % kMaxNodes], kTypes[rng() % 4], opts, &eid) ==
          GraphErr::kOk) {
        known_edges.push_back(eid);
      }
    } else if (op == 6 && !known_edges.empty()) {
      // SupersedeEdge
      EdgeId old_id = known_edges[rng() % known_edges.size()];
      EdgeAddOptions opts;
      opts.autocreate = true;
      opts.weight = 1.0 + static_cast<double>(rng() % 20);
      EdgeId new_id = kInvalidEdgeId;
      if (g.SupersedeEdge(old_id, node_names[rng() % kMaxNodes], node_names[rng() % kMaxNodes], kTypes[rng() % 4], ts,
                          opts, &new_id) == GraphErr::kOk) {
        known_edges.push_back(new_id);
      }
    } else if (op == 7 && !known_edges.empty()) {
      // ExpireEdge
      EdgeId eid = known_edges[rng() % known_edges.size()];
      g.ExpireEdge(eid, ts);
    } else if (op == 8 && !known_edges.empty()) {
      // DelEdge
      EdgeId eid = known_edges[rng() % known_edges.size()];
      g.DelEdge(eid);
    } else {
      // DelNode
      g.DelNode(node_names[rng() % kMaxNodes]);
    }

    // Periodic invariant checks
    if (step % 500 == 499) {
      auto st = g.GetStats();
      EXPECT_EQ(st.edge_count, st.active_edge_count + st.expired_edge_count);

      std::string encoded;
      EncodeGraph(g, &encoded);
      Graph restored;
      ASSERT_EQ(DecodeGraph(encoded, &restored), GraphErr::kOk);

      uint8_t d1[16], d2[16], d3[16];
      ComputeCanonicalDigest(g, d1);
      ComputeCanonicalDigest(restored, d2);
      EXPECT_EQ(std::memcmp(d1, d2, 16), 0);

      Graph* cloned = g.Clone();
      ComputeCanonicalDigest(*cloned, d3);
      EXPECT_EQ(std::memcmp(d1, d3, 16), 0);
      cloned->~Graph();
      RMFree(cloned);

      // Run traversal & PPR on live graph to ensure zero crashes/UB
      NodeId seed = g.FindNodeId(node_names[rng() % kMaxNodes]);
      if (seed != kInvalidNodeId) {
        SubgraphQuery sq;
        sq.seeds = {seed};
        sq.max_depth = 3;
        sq.max_nodes = 40;
        sq.max_edges = 80;
        sq.dir = Direction::kBoth;
        (void)ExtractSubgraph(g, sq);

        PprQuery pq;
        pq.seeds = {{seed, 1.0}};
        pq.dir = Direction::kBoth;
        pq.iterations = 10;
        pq.top_k = 10;
        (void)ComputePPR(g, pq);
      }
    }
  }
}

TEST(GraphFuzzTest, RandomCorruptedPayloadsNeverCrash) {
  std::mt19937_64 rng(99991ULL);
  for (int i = 0; i < 500; ++i) {
    size_t len = rng() % 128;
    std::string buf(len, '\0');
    for (size_t j = 0; j < len; ++j) {
      buf[j] = static_cast<char>(rng() & 0xFF);
    }
    if (len >= 8 && (i % 2 == 0)) {
      // Inject valid magic + version to exercise deeper decode validation.
      uint32_t magic = kGraphCodecMagic;
      uint32_t ver = kGraphCodecVersion;
      std::memcpy(&buf[0], &magic, 4);
      std::memcpy(&buf[4], &ver, 4);
    }
    Graph g;
    (void)DecodeGraph(buf, &g);
  }
}
