extern "C" {
#include "valkeymodule.h"
}
#include "mock_valkeymodule_io.h"

#include <gtest/gtest.h>

#include "graph_store.h"
#include "graph_type.h"

using namespace gemini_graph;

class GraphRdbTest : public ::testing::Test {
 protected:
  void SetUp() override { InstallMockValkeyModuleIO(); }
};

TEST_F(GraphRdbTest, RdbSaveLoadCopyDigestAndMemUsage) {
  auto* g = new (RMAlloc(sizeof(Graph))) Graph();
  NodeSetOptions n1;
  n1.labels = {"Person", "Engineer"};
  n1.props = {{"name", PropValue::String("Alice")}, {"score", PropValue::Double(9.5)}};
  ASSERT_EQ(g->SetNode("alice", n1), GraphErr::kOk);

  EdgeAddOptions eopts;
  eopts.autocreate = true;
  eopts.weight = 1.5;
  eopts.temporal.valid_from_ms = 1000;
  eopts.temporal.created_ms = 1000;
  EdgeId e0 = kInvalidEdgeId;
  ASSERT_EQ(g->AddEdge("alice", "proj_a", "WORKS_ON", eopts, &e0), GraphErr::kOk);

  EdgeId e1 = kInvalidEdgeId;
  ASSERT_EQ(g->SupersedeEdge(e0, "alice", "proj_b", "WORKS_ON", 2000, eopts, &e1), GraphErr::kOk);

  // RDB Save & Load
  MockRdbStream stream;
  RdbSaveGraph(stream.IO(), g);
  stream.Rewind();

  void* raw = RdbLoadGraph(stream.IO(), kGraphRdbEncVer);
  ASSERT_NE(raw, nullptr);
  auto* loaded = static_cast<Graph*>(raw);

  EXPECT_EQ(loaded->NodeCount(), g->NodeCount());
  EXPECT_EQ(loaded->EdgeCount(), g->EdgeCount());
  EXPECT_GT(GraphMemUsage2(nullptr, loaded, 0), 0u);
  EXPECT_EQ(FreeEffortGraph2(nullptr, loaded), loaded->NodeCount() + loaded->EdgeCount() + 1);

  // Canonical Digest matches original & CopyGraph2
  MockDigest d1, d2, d3;
  DigestGraph(d1.Handle(), g);
  DigestGraph(d2.Handle(), loaded);
  EXPECT_TRUE(d1.ended);
  EXPECT_EQ(d1.bytes, d2.bytes);

  void* copied_raw = CopyGraph2(nullptr, g);
  ASSERT_NE(copied_raw, nullptr);
  DigestGraph(d3.Handle(), copied_raw);
  EXPECT_EQ(d1.bytes, d3.bytes);

  // Unsupported encver returns nullptr
  stream.Rewind();
  EXPECT_EQ(RdbLoadGraph(stream.IO(), kGraphRdbEncVer + 1), nullptr);

  // Null-pointer safety across module type callbacks
  EXPECT_EQ(GraphMemUsage2(nullptr, nullptr, 0), 0u);
  EXPECT_EQ(CopyGraph2(nullptr, nullptr), nullptr);
  EXPECT_EQ(FreeEffortGraph2(nullptr, nullptr), 1u);
  MockDigest d_null;
  DigestGraph(d_null.Handle(), nullptr);
  EXPECT_FALSE(d_null.ended);
  FreeGraph(nullptr);

  // DefragGraph relocates top-level Graph and internal buffers while preserving canonical digest
  void* defrag_val = g;
  EXPECT_EQ(DefragGraph(nullptr, nullptr, &defrag_val), 0);
  EXPECT_NE(defrag_val, static_cast<void*>(g));
  g = static_cast<Graph*>(defrag_val);
  MockDigest d_defrag;
  DigestGraph(d_defrag.Handle(), g);
  EXPECT_EQ(d1.bytes, d_defrag.bytes);
  // Null-pointer safety on DefragGraph
  EXPECT_EQ(DefragGraph(nullptr, nullptr, nullptr), 0);
  void* null_val = nullptr;
  EXPECT_EQ(DefragGraph(nullptr, nullptr, &null_val), 0);

  // AOF rewrite (single-chunk)
  MockAofStream aof_single;
  AofRewriteGraph(aof_single.IO(), nullptr, g);
  ASSERT_EQ(aof_single.commands.size(), 1u);
  EXPECT_EQ(aof_single.commands[0].cmdname, "G.LOADCHUNK");
  ASSERT_EQ(aof_single.commands[0].args.size(), 4u);
  EXPECT_EQ(aof_single.commands[0].args[1], "0");
  EXPECT_EQ(aof_single.commands[0].args[2], "1");

  // Corrupt RDB payload & truncated IO stream error handling
  MockRdbStream corrupt_stream;
  const char* bad_bytes = "not_a_valid_graph";
  Mock_SaveStringBuffer(corrupt_stream.IO(), bad_bytes, std::strlen(bad_bytes));
  corrupt_stream.Rewind();
  EXPECT_EQ(RdbLoadGraph(corrupt_stream.IO(), kGraphRdbEncVer), nullptr);

  MockRdbStream empty_stream;
  EXPECT_EQ(RdbLoadGraph(empty_stream.IO(), kGraphRdbEncVer), nullptr);

  FreeGraph(copied_raw);
  FreeGraph(loaded);
  FreeGraph(g);
}

TEST_F(GraphRdbTest, AofRewriteMultiChunk) {
  auto* g = new (RMAlloc(sizeof(Graph))) Graph();
  std::string big_val(256, 'A');
  for (int i = 0; i < 400; ++i) {
    NodeSetOptions opts;
    opts.labels = {"ChunkNode"};
    opts.props = {{"payload", PropValue::String(big_val)}};
    ASSERT_EQ(g->SetNode("n_" + std::to_string(i), opts), GraphErr::kOk);
  }

  MockAofStream aof;
  AofRewriteGraph(aof.IO(), nullptr, g);
  ASSERT_GT(aof.commands.size(), 1u);

  std::string reassembled;
  for (size_t i = 0; i < aof.commands.size(); ++i) {
    EXPECT_EQ(aof.commands[i].cmdname, "G.LOADCHUNK");
    ASSERT_EQ(aof.commands[i].args.size(), 4u);
    EXPECT_EQ(aof.commands[i].args[1], std::to_string(i));
    EXPECT_EQ(aof.commands[i].args[2], std::to_string(aof.commands.size()));
    reassembled.append(aof.commands[i].args[3]);
  }

  // Reassembled payload decodes cleanly via RdbLoadGraph
  MockRdbStream stream;
  Mock_SaveStringBuffer(stream.IO(), reassembled.data(), reassembled.size());
  stream.Rewind();
  void* raw = RdbLoadGraph(stream.IO(), kGraphRdbEncVer);
  ASSERT_NE(raw, nullptr);
  auto* loaded = static_cast<Graph*>(raw);
  EXPECT_EQ(loaded->NodeCount(), 400u);

  FreeGraph(loaded);
  FreeGraph(g);
}

TEST_F(GraphRdbTest, DefragStepIncrementalYieldAndMidMutation) {
  auto* g = new (RMAlloc(sizeof(Graph))) Graph();
  for (int i = 0; i < 600; ++i) {
    NodeSetOptions opts;
    opts.labels = {"YieldNode"};
    opts.props = {{"bio", PropValue::String("node_payload_exceeding_sso_threshold_" + std::to_string(i))}};
    ASSERT_EQ(g->SetNode("yield_node_long_ext_id_" + std::to_string(i), opts), GraphErr::kOk);
  }
  for (int i = 0; i < 599; ++i) {
    EdgeAddOptions eopts;
    eopts.weight = 1.0;
    eopts.props = {{"note", PropValue::String("edge_payload_exceeding_sso_threshold_" + std::to_string(i))}};
    EdgeId eid = 0;
    ASSERT_EQ(g->AddEdge("yield_node_long_ext_id_" + std::to_string(i),
                         "yield_node_long_ext_id_" + std::to_string(i + 1), "LINK", eopts, &eid),
              GraphErr::kOk);
  }

  MockDigest d_before;
  DigestGraph(d_before.Handle(), g);

  auto reloc = [](void*, void* ptr) -> void* { return Mock_DefragAlloc(nullptr, ptr); };
  auto always_stop = [](void* ctx) -> bool {
    ++(*static_cast<int*>(ctx));
    return true;
  };

  uint64_t cursor = 0;
  int checks = 0;
  int ticks = 0;
  while (true) {
    ++ticks;
    if (g->DefragStep(reloc, always_stop, &checks, &cursor)) break;
    ASSERT_LT(ticks, 1000);
  }
  EXPECT_EQ(cursor, 0u);
  EXPECT_GE(ticks, 6);  // phase 0 + ext_to_id_ + nodes_ + edges_ multiple 256-item slices

  MockDigest d_after;
  DigestGraph(d_after.Handle(), g);
  EXPECT_EQ(d_before.bytes, d_after.bytes);

  // Second incremental pass mutating the graph between ticks must stay safe.
  cursor = 0;
  ticks = 0;
  while (true) {
    ++ticks;
    bool done = g->DefragStep(reloc, always_stop, &checks, &cursor);
    if (ticks == 2) {
      for (int i = 0; i < 100; ++i) {
        ASSERT_TRUE(g->DelNode("yield_node_long_ext_id_" + std::to_string(i)));
      }
    }
    if (done) break;
    ASSERT_LT(ticks, 1000);
  }
  EXPECT_EQ(cursor, 0u);
  EXPECT_EQ(g->NodeCount(), 500u);

  FreeGraph(g);
}
