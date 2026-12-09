#define REDISMODULE_EXPERIMENTAL_API
extern "C" {
#include "redismodule.h"
}
#include "mock_redismodule_io.h"

#include <gtest/gtest.h>

#include "graph_store.h"
#include "graph_type.h"

using namespace gemini_graph;

class GraphRdbTest : public ::testing::Test {
 protected:
  void SetUp() override { InstallMockRedisModuleIO(); }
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

  FreeGraph(copied_raw);
  FreeGraph(loaded);
  FreeGraph(g);
}
