#include <gtest/gtest.h>

#include <cstring>
#include <string>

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

  // Malicious 20-byte header with num_nodes = 0xFFFFFFFF must be rejected without aborting.
  std::string evil(20, '\0');
  uint32_t magic = kGraphCodecMagic;
  uint32_t ver = kGraphCodecVersion;
  uint32_t syms = 0;
  uint32_t huge_nodes = 0xFFFFFFFFu;
  uint32_t edges = 0;
  std::memcpy(&evil[0], &magic, 4);
  std::memcpy(&evil[4], &ver, 4);
  std::memcpy(&evil[8], &syms, 4);
  std::memcpy(&evil[12], &huge_nodes, 4);
  std::memcpy(&evil[16], &edges, 4);
  EXPECT_EQ(DecodeGraph(evil, &bad), GraphErr::kCorruptData);
}
