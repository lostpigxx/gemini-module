#include <gtest/gtest.h>

#include <cstring>
#include <string>

#include "gemini_binary.h"
#include "graph_codec.h"
#include "graph_store.h"

using namespace gemini_graph;

TEST(GraphCodecTest, RoundTripAndCanonicalDigest) {
  Graph g1;
  NodeSetOptions n1;
  n1.labels = {"Entity", "User"};
  n1.props = {{"name", PropValue::String("Alice")}, {"score", PropValue::Double(9.5)}};
  ASSERT_EQ(g1.SetNode("alice", n1), GraphErr::kOk);

  NodeSetOptions n2;
  n2.labels = {"Project"};
  n2.props = {{"long_desc", PropValue::String("A very long project description exceeding SSO threshold")}};
  ASSERT_EQ(g1.SetNode("proj_x", n2), GraphErr::kOk);

  EdgeAddOptions eopts;
  eopts.weight = 1.5;
  eopts.temporal.valid_from_ms = 100;
  eopts.temporal.created_ms = 100;
  eopts.props = {{"role", PropValue::String("owner")}};
  EdgeId e0 = kInvalidEdgeId;
  ASSERT_EQ(g1.AddEdge("alice", "proj_x", "OWNS", eopts, &e0), GraphErr::kOk);

  // Add a dummy node & delete it so internal NodeId slots have holes.
  ASSERT_EQ(g1.SetNode("temp_node", NodeSetOptions{}), GraphErr::kOk);
  ASSERT_TRUE(g1.DelNode("temp_node"));

  std::string encoded;
  EncodeGraph(g1, &encoded);
  ASSERT_GT(encoded.size(), 20u);

  Graph g2;
  ASSERT_EQ(DecodeGraph(encoded, &g2), GraphErr::kOk);

  uint8_t d1[16], d2[16];
  ComputeCanonicalDigest(g1, d1);
  ComputeCanonicalDigest(g2, d2);
  EXPECT_EQ(std::memcmp(d1, d2, 16), 0);

  // Clone must also produce identical canonical digest.
  Graph* cloned = g1.Clone();
  uint8_t d3[16];
  ComputeCanonicalDigest(*cloned, d3);
  EXPECT_EQ(std::memcmp(d1, d3, 16), 0);
  cloned->~Graph();
  RMFree(cloned);

  // Corrupted payload must fail gracefully.
  Graph bad;
  EXPECT_EQ(DecodeGraph(encoded.substr(0, 10), &bad), GraphErr::kCorruptData);

  // Malicious 24-byte headers with huge num_nodes or huge edge_slot_count must be rejected without aborting.
  std::string evil(24, '\0');
  uint32_t magic = kGraphCodecMagic;
  uint32_t ver = kGraphCodecVersion;
  uint32_t syms = 0;
  uint32_t huge_nodes = 0xFFFFFFFFu;
  uint32_t edges = 0;
  uint32_t edge_slots = 0;
  std::memcpy(&evil[0], &magic, 4);
  std::memcpy(&evil[4], &ver, 4);
  std::memcpy(&evil[8], &syms, 4);
  std::memcpy(&evil[12], &huge_nodes, 4);
  std::memcpy(&evil[16], &edges, 4);
  std::memcpy(&evil[20], &edge_slots, 4);
  EXPECT_EQ(DecodeGraph(evil, &bad), GraphErr::kCorruptData);

  // Non-zero edge_slot_count when num_edges == 0 must be rejected.
  uint32_t zero_nodes = 0;
  uint32_t huge_slots = 0xFFFFFFFFu;
  std::memcpy(&evil[12], &zero_nodes, 4);
  std::memcpy(&evil[20], &huge_slots, 4);
  EXPECT_EQ(DecodeGraph(evil, &bad), GraphErr::kCorruptData);
}

TEST(GraphCodecTest, PreservesEdgeIdsAndFreeSlotsAcrossCodecAndClone) {
  Graph g;
  EdgeAddOptions eopts;
  eopts.autocreate = true;
  eopts.temporal.valid_from_ms = 1000;
  EdgeId e0 = kInvalidEdgeId, e1 = kInvalidEdgeId, e2 = kInvalidEdgeId, e3 = kInvalidEdgeId;
  ASSERT_EQ(g.AddEdge("a", "b", "R", eopts, &e0), GraphErr::kOk);
  ASSERT_EQ(g.AddEdge("a", "c", "R", eopts, &e1), GraphErr::kOk);
  ASSERT_EQ(g.AddEdge("a", "d", "R", eopts, &e2), GraphErr::kOk);
  ASSERT_EQ(g.SupersedeEdge(e2, "a", "e", "R", 2000, eopts, &e3), GraphErr::kOk);

  // Delete e1 then e0 to create holes before e2/e3.
  ASSERT_TRUE(g.DelEdge(e1));
  ASSERT_TRUE(g.DelEdge(e0));

  std::string encoded;
  EncodeGraph(g, &encoded);
  Graph restored;
  ASSERT_EQ(DecodeGraph(encoded, &restored), GraphErr::kOk);

  Graph* cloned = g.Clone();

  // Original EdgeIds e2 and e3 (and superseded_by link) must be preserved identically.
  ASSERT_NE(restored.GetEdge(e2), nullptr);
  ASSERT_NE(restored.GetEdge(e3), nullptr);
  EXPECT_EQ(restored.GetEdge(e0), nullptr);
  EXPECT_EQ(restored.GetEdge(e1), nullptr);
  EXPECT_EQ(restored.GetEdge(e2)->superseded_by, e3);
  EXPECT_EQ(cloned->GetEdge(e2)->superseded_by, e3);

  // Subsequent AddEdge must allocate identical deterministic EdgeIds across live, restored, and cloned graphs.
  EdgeId next_live = kInvalidEdgeId, next_restored = kInvalidEdgeId, next_cloned = kInvalidEdgeId;
  ASSERT_EQ(g.AddEdge("a", "f", "R", eopts, &next_live), GraphErr::kOk);
  ASSERT_EQ(restored.AddEdge("a", "f", "R", eopts, &next_restored), GraphErr::kOk);
  ASSERT_EQ(cloned->AddEdge("a", "f", "R", eopts, &next_cloned), GraphErr::kOk);
  EXPECT_EQ(next_live, 0u);
  EXPECT_EQ(next_restored, next_live);
  EXPECT_EQ(next_cloned, next_live);

  cloned->~Graph();
  RMFree(cloned);
}

TEST(GraphCodecTest, RejectsDuplicateSymbolsInPayload) {
  std::string payload;
  auto push_u32 = [&](uint32_t v) {
    char b[4];
    std::memcpy(b, &v, 4);
    payload.append(b, 4);
  };
  push_u32(kGraphCodecMagic);
  push_u32(kGraphCodecVersion);
  push_u32(2);  // num_syms = 2
  push_u32(0);  // num_nodes = 0
  push_u32(0);  // num_edges = 0
  push_u32(0);  // edge_slot_count = 0
  // Two identical symbols "dup"
  push_u32(3);
  payload.append("dup");
  push_u32(3);
  payload.append("dup");

  Graph out;
  EXPECT_EQ(DecodeGraph(payload, &out), GraphErr::kCorruptData);
}

TEST(GraphCodecTest, RestoreDoesNotMaterializeMissingEdges) {
  Graph graph;
  graph.RestoreBegin(1, 2);
  auto type = graph.Symbols().Intern("R");
  ASSERT_EQ(graph.RestoreNode("a", {}, {}), GraphErr::kOk);
  ASSERT_EQ(graph.RestoreNode("b", {}, {}), GraphErr::kOk);
  ASSERT_EQ(graph.RestoreEdge(70000, 0, 1, type, 1, {}, kInvalidEdgeId, {}), GraphErr::kOk);
  graph.FinalizeRestore();
  std::string bytes;
  EncodeGraph(graph, &bytes);
  Graph loaded;
  ASSERT_EQ(DecodeGraph(bytes, &loaded), GraphErr::kOk);
  EXPECT_LT(loaded.MemoryUsage(), 65536u);
  EXPECT_NE(loaded.GetEdge(70000), nullptr);
  EXPECT_EQ(loaded.GetEdge(69999), nullptr);
  EdgeId first = kInvalidEdgeId;
  ASSERT_EQ(loaded.AddEdge("a", "b", "R", {}, &first), GraphErr::kOk);
  EXPECT_EQ(first, 0u);
  bytes.pop_back();
  Graph truncated;
  EXPECT_EQ(DecodeGraph(bytes, &truncated), GraphErr::kCorruptData);
  EXPECT_LT(truncated.MemoryUsage(), 65536u);
}

TEST(GraphCodecTest, SparseExtentBeyondFormerLimitPreservesFreeIdOrdering) {
  Graph g;
  g.RestoreBegin(1, 2);
  auto type = g.Symbols().Intern("R");
  ASSERT_EQ(g.RestoreNode("a", {}, {}), GraphErr::kOk);
  ASSERT_EQ(g.RestoreNode("b", {}, {}), GraphErr::kOk);
  for (EdgeId id : {1u, 3u, 20000000u}) {
    ASSERT_EQ(g.RestoreEdge(id, 0, 1, type, 1, {}, kInvalidEdgeId, {}), GraphErr::kOk);
  }
  g.FinalizeRestore();
  std::string data;
  EncodeGraph(g, &data);
  Graph loaded;
  ASSERT_EQ(DecodeGraph(data, &loaded), GraphErr::kOk);
  EXPECT_TRUE(loaded.DelEdge(3));
  for (EdgeId expected : {0u, 2u, 3u, 4u}) {
    EdgeId id = kInvalidEdgeId;
    ASSERT_EQ(loaded.AddEdge("a", "b", "R", {}, &id), GraphErr::kOk);
    EXPECT_EQ(id, expected);
  }
  EXPECT_NE(loaded.GetEdge(20000000), nullptr);
  EXPECT_LT(loaded.MemoryUsage(), 65536u);
}

TEST(GraphCodecTest, DropUnusedSymbolsAcrossReload) {
  Graph source;
  ASSERT_EQ(source.SetNode("keep", {}), GraphErr::kOk);
  for (int i = 0; i < 2000; ++i) {
    std::string label = "old" + std::to_string(i);
    NodeSetOptions opts;
    opts.labels = {label};
    ASSERT_EQ(source.SetNode("temp", opts), GraphErr::kOk);
    ASSERT_TRUE(source.DelNode("temp"));
  }
  NodeSetOptions node;
  node.labels = {"live"};
  node.props = {{"name", PropValue::String("Alice")}};
  ASSERT_EQ(source.SetNode("alice", node), GraphErr::kOk);
  EdgeAddOptions edge;
  edge.props = {{"cost", PropValue::Int64(10)}};
  EdgeId id;
  ASSERT_EQ(source.AddEdge("alice", "keep", "LIKES", edge, &id), GraphErr::kOk);
  std::string encoded;
  EncodeGraph(source, &encoded);
  EXPECT_LT(encoded.size(), 512u);
  Graph restored;
  ASSERT_EQ(DecodeGraph(encoded, &restored), GraphErr::kOk);
  EXPECT_EQ(restored.Symbols().Size(), 4u);
  EXPECT_LT(restored.MemoryUsage(), source.MemoryUsage());
  uint8_t a[16], b[16];
  ComputeCanonicalDigest(source, a);
  Graph* copy = source.Clone();
  EXPECT_EQ(copy->Symbols().Size(), 4u);
  ComputeCanonicalDigest(*copy, b);
  EXPECT_EQ(std::memcmp(a, b, 16), 0);
  copy->~Graph();
  RMFree(copy);
  ComputeCanonicalDigest(restored, b);
  EXPECT_EQ(std::memcmp(a, b, 16), 0);
}

TEST(GraphCodecTest, DigestIncludesSuccessorChainsButIgnoresStorageOrder) {
  auto build = [](Graph& g, bool reorder, bool swap) {
    EdgeAddOptions add;
    add.autocreate = true;
    ASSERT_EQ(g.AddEdge("s", reorder ? "b" : "a", "R", add), GraphErr::kOk);
    ASSERT_EQ(g.AddEdge("s", reorder ? "a" : "b", "R", add), GraphErr::kOk);
    ASSERT_EQ(g.SupersedeEdge(reorder ? 1 : 0, "s", swap ? "y" : "x", "R", 10, add), GraphErr::kOk);
    ASSERT_EQ(g.SupersedeEdge(reorder ? 0 : 1, "s", swap ? "x" : "y", "R", 10, add), GraphErr::kOk);
    ASSERT_EQ(g.SupersedeEdge(2, "s", swap ? "v" : "u", "R", 20, add), GraphErr::kOk);
    ASSERT_EQ(g.SupersedeEdge(3, "s", swap ? "u" : "v", "R", 20, add), GraphErr::kOk);
  };
  Graph original, reordered, swapped;
  build(original, false, false);
  build(reordered, true, false);
  build(swapped, false, true);
  uint8_t a[16], b[16], c[16];
  ComputeCanonicalDigest(original, a);
  ComputeCanonicalDigest(reordered, b);
  ComputeCanonicalDigest(swapped, c);
  EXPECT_EQ(std::memcmp(a, b, sizeof(a)), 0);
  EXPECT_NE(std::memcmp(a, c, sizeof(a)), 0);
}

TEST(GraphCodecTest, RestoreRequiresDisjointSuccessorChains) {
  for (auto successors : {std::vector<EdgeId>{1, 0}, {2, 2, kInvalidEdgeId}, {1}}) {
    Graph g;
    g.RestoreBegin(1, 1);
    SymId type = g.Symbols().Intern("R");
    ASSERT_EQ(g.RestoreNode("a", {}, {}), GraphErr::kOk);
    for (EdgeId id = 0; id < successors.size(); ++id) {
      ASSERT_EQ(g.RestoreEdge(id, 0, 0, type, 1, {}, successors[id], {}), GraphErr::kOk);
    }
    EXPECT_EQ(g.FinalizeRestore(), GraphErr::kCorruptData);
  }
}

TEST(GraphCodecTest, FillingGapDoesNotRelocateDensePrefixOrSparseTail) {
  for (EdgeId gap : {0u, 1024u}) {
    Graph g;
    g.RestoreBegin(1, 1);
    SymId type = g.Symbols().Intern("R");
    ASSERT_EQ(g.RestoreNode("a", {}, {}), GraphErr::kOk);
    for (EdgeId id = 0; id < 2048; ++id) {
      if (id == gap) continue;
      ASSERT_EQ(g.RestoreEdge(id, 0, 0, type, 1, {}, kInvalidEdgeId, {}), GraphErr::kOk);
    }
    ASSERT_EQ(g.FinalizeRestore(), GraphErr::kOk);
    const auto* dense_sample = gap > 0 ? g.GetEdge(1) : nullptr;
    const auto* last = g.GetEdge(2047);
    EdgeId id;
    ASSERT_EQ(g.AddEdge("a", "a", "R", {}, &id), GraphErr::kOk);
    EXPECT_EQ(id, gap);
    if (dense_sample) EXPECT_EQ(g.GetEdge(1), dense_sample);
    EXPECT_EQ(g.GetEdge(2047), last);
    ASSERT_EQ(g.AddEdge("a", "a", "R", {}, &id), GraphErr::kOk);
    EXPECT_EQ(id, 2048u);
    std::string bytes;
    EncodeGraph(g, &bytes);
    Graph restored;
    ASSERT_EQ(DecodeGraph(bytes, &restored), GraphErr::kOk);
    EXPECT_EQ(restored.EdgeCount(), 2049u);
  }
}

TEST(GraphCodecTest, DecodeGraphRejectsMalformedHeaderSymbolsNodesEdgesAndTrailingBytes) {
  auto encode_header = [](std::string* buf, uint32_t magic, uint32_t ver, uint32_t nsyms, uint32_t nnodes,
                          uint32_t nedges, uint32_t slots) {
    gemini::BinWriter w(buf);
    w.WriteU32(magic);
    w.WriteU32(ver);
    w.WriteU32(nsyms);
    w.WriteU32(nnodes);
    w.WriteU32(nedges);
    w.WriteU32(slots);
  };

  // Bad magic & bad version.
  {
    std::string bad;
    encode_header(&bad, kGraphCodecMagic ^ 1u, kGraphCodecVersion, 0, 0, 0, 0);
    Graph g;
    EXPECT_EQ(DecodeGraph(bad, &g), GraphErr::kCorruptData);
  }
  {
    std::string bad;
    encode_header(&bad, kGraphCodecMagic, kGraphCodecVersion + 1, 0, 0, 0, 0);
    Graph g;
    EXPECT_EQ(DecodeGraph(bad, &g), GraphErr::kCorruptData);
  }

  // Non-zero edge_slot_count with 0 edges.
  {
    std::string bad;
    encode_header(&bad, kGraphCodecMagic, kGraphCodecVersion, 0, 0, 0, 1);
    Graph g;
    EXPECT_EQ(DecodeGraph(bad, &g), GraphErr::kCorruptData);
  }

  // Duplicate symbol shrinks SymbolTable below num_syms.
  {
    std::string bad;
    encode_header(&bad, kGraphCodecMagic, kGraphCodecVersion, 2, 0, 0, 0);
    gemini::BinWriter w(&bad);
    w.WriteBytes("dup");
    w.WriteBytes("dup");
    Graph g;
    EXPECT_EQ(DecodeGraph(bad, &g), GraphErr::kCorruptData);
  }

  // Unsorted / duplicate node labels rejected.
  {
    std::string bad;
    encode_header(&bad, kGraphCodecMagic, kGraphCodecVersion, 2, 1, 0, 0);
    gemini::BinWriter w(&bad);
    w.WriteBytes("L0");
    w.WriteBytes("L1");
    w.WriteBytes("n0");
    w.WriteU32(2);  // label_cnt
    w.WriteU32(1);
    w.WriteU32(0);  // descending
    w.WriteU32(0);  // prop_cnt
    Graph g;
    EXPECT_EQ(DecodeGraph(bad, &g), GraphErr::kCorruptData);
  }

  // Self-superseding edge (sup == eid) and trailing-extent mismatch (prev_eid + 1 != edge_slot_count).
  auto build_single_edge = [&](EdgeId eid, EdgeId sup, uint32_t slot_count) {
    std::string buf;
    encode_header(&buf, kGraphCodecMagic, kGraphCodecVersion, 1, 1, 1, slot_count);
    gemini::BinWriter w(&buf);
    w.WriteBytes("R");
    w.WriteBytes("n0");
    w.WriteU32(0);  // label_cnt
    w.WriteU32(0);  // prop_cnt
    w.WriteU32(eid);
    w.WriteU32(0);  // src
    w.WriteU32(0);  // dst
    w.WriteU32(0);  // type_id
    w.WriteDouble(1.0);
    w.WriteI64(0);
    w.WriteI64(TemporalSpan{}.valid_to_ms);
    w.WriteI64(0);
    w.WriteU32(sup);
    w.WriteU32(0);  // prop_cnt
    return buf;
  };
  {
    Graph g;
    EXPECT_EQ(DecodeGraph(build_single_edge(0, 0, 1), &g), GraphErr::kCorruptData);
  }
  {
    Graph g;
    EXPECT_EQ(DecodeGraph(build_single_edge(0, kInvalidEdgeId, 2), &g), GraphErr::kCorruptData);
  }

  // Trailing bytes after valid payload rejected.
  {
    std::string valid = build_single_edge(0, kInvalidEdgeId, 1);
    Graph ok_g;
    ASSERT_EQ(DecodeGraph(valid, &ok_g), GraphErr::kOk);
    valid.push_back('\x01');
    Graph bad_g;
    EXPECT_EQ(DecodeGraph(valid, &bad_g), GraphErr::kCorruptData);
  }
}
