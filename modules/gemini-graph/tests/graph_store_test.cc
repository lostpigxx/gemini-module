#include <gtest/gtest.h>

#include <string>

#include "graph_store.h"
#include "graph_symbol.h"

using namespace gemini_graph;

TEST(GraphSymbolTest, PropValueSsoAndHeap) {
  PropValue v_null = PropValue::Null();
  EXPECT_EQ(v_null.Type(), PropType::kNull);

  PropValue v_bool = PropValue::Bool(true);
  EXPECT_EQ(v_bool.Type(), PropType::kBool);
  EXPECT_TRUE(v_bool.AsBool());

  PropValue v_int = PropValue::Int64(-42);
  EXPECT_EQ(v_int.AsInt64(), -42);

  PropValue v_dbl = PropValue::Double(3.14159);
  EXPECT_DOUBLE_EQ(v_dbl.AsDouble(), 3.14159);

  // SSO string (<= 15 bytes)
  PropValue v_sso = PropValue::String("short_str_15chr");
  EXPECT_EQ(v_sso.AsString(), "short_str_15chr");
  EXPECT_EQ(v_sso.HeapBytes(), 0u);

  // Heap string (> 15 bytes)
  std::string long_s(128, 'x');
  PropValue v_heap = PropValue::String(long_s);
  EXPECT_EQ(v_heap.AsString(), long_s);
  EXPECT_EQ(v_heap.HeapBytes(), 129u);

  PropValue copy = v_heap;
  EXPECT_EQ(copy, v_heap);
  PropValue moved = std::move(copy);
  EXPECT_EQ(moved, v_heap);
  EXPECT_EQ(copy.Type(), PropType::kNull);

  // Copy assignment, move assignment, self-assignment, ToDisplayString, equality & inequality
  PropValue assign_target = PropValue::String("initial_heap_string_over_15_bytes");
  assign_target = v_heap;
  EXPECT_EQ(assign_target, v_heap);
  assign_target = std::move(moved);
  EXPECT_EQ(assign_target, v_heap);
  EXPECT_EQ(moved.Type(), PropType::kNull);

  EXPECT_EQ(v_null.ToDisplayString(), "null");
  EXPECT_EQ(v_bool.ToDisplayString(), "true");
  EXPECT_EQ(PropValue::Bool(false).ToDisplayString(), "false");
  EXPECT_EQ(v_int.ToDisplayString(), "-42");
  EXPECT_EQ(PropValue::Double(2.5).ToDisplayString(), "2.5");
  EXPECT_EQ(v_sso.ToDisplayString(), "short_str_15chr");
  EXPECT_EQ(v_heap.ToDisplayString(), long_s);
  EXPECT_EQ(v_null.AsString(), "");
  EXPECT_EQ(PropValue::String("").AsString(), "");

  EXPECT_EQ(v_null, PropValue::Null());
  EXPECT_NE(v_null, v_bool);
  EXPECT_EQ(v_bool, PropValue::Bool(true));
  EXPECT_NE(v_bool, PropValue::Bool(false));
  EXPECT_EQ(v_int, PropValue::Int64(-42));
  EXPECT_NE(v_int, PropValue::Int64(0));
  EXPECT_EQ(v_dbl, PropValue::Double(3.14159));
  EXPECT_EQ(PropValue::Double(std::numeric_limits<double>::quiet_NaN()),
            PropValue::Double(std::numeric_limits<double>::quiet_NaN()));
  EXPECT_NE(v_sso, v_heap);

  // SymbolTable Clear, Find missing, Resolve out-of-range, Reserve
  SymbolTable sym;
  sym.Reserve(8);
  SymId s0 = sym.Intern("alpha");
  EXPECT_EQ(sym.Intern("alpha"), s0);
  EXPECT_EQ(sym.Find("alpha"), s0);
  EXPECT_EQ(sym.Find("missing"), kInvalidSymId);
  EXPECT_EQ(sym.Resolve(s0), "alpha");
  EXPECT_EQ(sym.Resolve(999), "");
  EXPECT_GT(sym.MemoryUsage(), 0u);
  sym.Clear();
  EXPECT_EQ(sym.Size(), 0u);
  EXPECT_EQ(sym.Find("alpha"), kInvalidSymId);
}

TEST(GraphStoreTest, NodeCrudAndLabelScan) {
  Graph g;
  bool created = false;
  NodeSetOptions opts;
  opts.labels = {"Person", "Engineer"};
  opts.props = {{"name", PropValue::String("Alice")}, {"age", PropValue::Int64(30)}};
  EXPECT_EQ(g.SetNode("alice", opts, &created), GraphErr::kOk);
  EXPECT_TRUE(created);

  // NX fails on existing
  NodeSetOptions nx_opts;
  nx_opts.nx = true;
  EXPECT_EQ(g.SetNode("alice", nx_opts, &created), GraphErr::kNodeAlreadyExists);

  // Upsert merges labels & props
  NodeSetOptions up_opts;
  up_opts.labels = {"Lead"};
  up_opts.props = {{"age", PropValue::Int64(31)}, {"team", PropValue::String("AI")}};
  EXPECT_EQ(g.SetNode("alice", up_opts, &created), GraphErr::kOk);
  EXPECT_FALSE(created);

  const NodeRecord* nr = g.GetNode("alice");
  ASSERT_NE(nr, nullptr);
  EXPECT_EQ(nr->labels.size(), 3u);
  EXPECT_EQ(nr->props.size(), 3u);

  // Scan by label
  NodeSetOptions bob_opts;
  bob_opts.labels = {"Person"};
  EXPECT_EQ(g.SetNode("bob", bob_opts), GraphErr::kOk);

  std::vector<std::string_view> scanned;
  uint64_t next = 0;
  g.ScanNodes("Person", 0, 10, &scanned, &next);
  EXPECT_EQ(scanned.size(), 2u);
  EXPECT_EQ(next, 0u);

  EXPECT_TRUE(g.DelNode("alice"));
  EXPECT_FALSE(g.NodeExists("alice"));
  EXPECT_EQ(g.GetStats().node_count, 1u);
}

TEST(GraphStoreTest, BiTemporalSupersedeAndCascadeDelete) {
  Graph g;
  EdgeAddOptions eopts;
  eopts.autocreate = true;
  eopts.weight = 1.0;
  eopts.temporal.valid_from_ms = 1000;
  eopts.temporal.created_ms = 1000;
  eopts.props = {{"plan", PropValue::String("free")}};

  EdgeId e0 = kInvalidEdgeId;
  EXPECT_EQ(g.AddEdge("user:1", "plan:free", "SUBSCRIBES", eopts, &e0), GraphErr::kOk);

  // Supersede at t = 2000 -> user upgrades to enterprise
  EdgeAddOptions sup_opts;
  sup_opts.autocreate = true;
  sup_opts.weight = 2.0;
  sup_opts.props = {{"plan", PropValue::String("enterprise")}};
  EdgeId e1 = kInvalidEdgeId;
  EXPECT_EQ(g.SupersedeEdge(e0, "user:1", "plan:ent", "SUBSCRIBES", 2000, sup_opts, &e1), GraphErr::kOk);

  const EdgeRecord* old_e = g.GetEdge(e0);
  ASSERT_NE(old_e, nullptr);
  EXPECT_EQ(old_e->temporal.valid_to_ms, 2000);
  EXPECT_EQ(old_e->superseded_by, e1);

  NodeId u1 = g.FindNodeId("user:1");
  std::vector<SymId> no_filter;
  // Current: only enterprise edge
  EXPECT_EQ(g.Degree(u1, Direction::kOut, no_filter, TimeFilter::Current()), 1u);
  // At t=1500: only free edge
  EXPECT_EQ(g.Degree(u1, Direction::kOut, no_filter, TimeFilter::At(1500)), 1u);
  // At t=2500: only enterprise edge
  EXPECT_EQ(g.Degree(u1, Direction::kOut, no_filter, TimeFilter::At(2500)), 1u);
  // All history: both edges
  EXPECT_EQ(g.Degree(u1, Direction::kOut, no_filter, TimeFilter::All()), 2u);

  auto st = g.GetStats();
  EXPECT_EQ(st.edge_count, 2u);
  EXPECT_EQ(st.active_edge_count, 1u);
  EXPECT_EQ(st.expired_edge_count, 1u);

  // Cascade delete user:1 removes both edges
  EXPECT_TRUE(g.DelNode("user:1"));
  EXPECT_EQ(g.GetStats().edge_count, 0u);
  EXPECT_EQ(g.GetEdge(e0), nullptr);
  EXPECT_EQ(g.GetEdge(e1), nullptr);
}

TEST(GraphStoreTest, ExpireMaxTsRejectedAndDeleteSupersededClearsBacklink) {
  Graph g;
  EdgeAddOptions eopts;
  eopts.autocreate = true;
  eopts.temporal.valid_from_ms = 1000;
  EdgeId e0 = kInvalidEdgeId;
  ASSERT_EQ(g.AddEdge("u", "a", "T", eopts, &e0), GraphErr::kOk);

  // Expire with kTimePosInf must be rejected.
  EXPECT_EQ(g.ExpireEdge(e0, kTimePosInf), GraphErr::kInvalidTemporalWindow);

  // Supersede e0 -> e1, then delete e1: e0.superseded_by must be cleared and not alias reused slot.
  EdgeId e1 = kInvalidEdgeId;
  ASSERT_EQ(g.SupersedeEdge(e0, "u", "b", "T", 2000, eopts, &e1), GraphErr::kOk);
  ASSERT_EQ(g.GetEdge(e0)->superseded_by, e1);

  EXPECT_TRUE(g.DelEdge(e1));
  EXPECT_EQ(g.GetEdge(e0)->superseded_by, kInvalidEdgeId);

  // Adding a new edge reuses slot e1; e0 must NOT point to it.
  EdgeId e_reused = kInvalidEdgeId;
  ASSERT_EQ(g.AddEdge("u", "c", "T", eopts, &e_reused), GraphErr::kOk);
  EXPECT_EQ(e_reused, e1);
  EXPECT_EQ(g.GetEdge(e0)->superseded_by, kInvalidEdgeId);
}

TEST(GraphStoreTest, EmptyLabelRejectedRepeatedSupersedeAndMinHeapEdgeId) {
  Graph g;
  NodeSetOptions bad_lbl;
  bad_lbl.labels = {"Valid", ""};
  EXPECT_EQ(g.SetNode("ghost", bad_lbl), GraphErr::kInvalidArgument);
  EXPECT_FALSE(g.NodeExists("ghost"));

  EdgeAddOptions eopts;
  eopts.autocreate = true;
  eopts.temporal.valid_from_ms = 1000;
  EdgeId e0 = kInvalidEdgeId, e1 = kInvalidEdgeId, e2 = kInvalidEdgeId;
  ASSERT_EQ(g.AddEdge("a", "b", "R", eopts, &e0), GraphErr::kOk);
  ASSERT_EQ(g.AddEdge("a", "c", "R", eopts, &e1), GraphErr::kOk);
  ASSERT_EQ(g.AddEdge("a", "d", "R", eopts, &e2), GraphErr::kOk);

  // A rejected supersede must keep the existing links and avoid autocreation.
  EdgeId rep1 = kInvalidEdgeId, rep2 = kInvalidEdgeId;
  ASSERT_EQ(g.SupersedeEdge(e0, "a", "x", "R", 2000, eopts, &rep1), GraphErr::kOk);
  EXPECT_EQ(g.GetEdge(rep1)->superseded_from, e0);
  ASSERT_EQ(g.SupersedeEdge(e0, "a", "y", "R", 2500, eopts, &rep2), GraphErr::kEdgeNotCurrent);
  EXPECT_EQ(g.GetEdge(e0)->superseded_by, rep1);
  EXPECT_EQ(g.GetEdge(rep1)->superseded_from, e0);
  EXPECT_EQ(g.GetEdge(e0)->temporal.valid_to_ms, 2000);
  EXPECT_FALSE(g.NodeExists("y"));
  ASSERT_EQ(g.ExpireEdge(e2, 1750), GraphErr::kOk);
  EXPECT_EQ(g.SupersedeEdge(e2, "a", "y", "R", 2500, eopts), GraphErr::kEdgeNotCurrent);
  EXPECT_EQ(g.GetEdge(e2)->temporal.valid_to_ms, 1750);

  // Out-of-order deletions must be reused in deterministic ascending order (min-heap).
  ASSERT_TRUE(g.DelEdge(e2));
  ASSERT_TRUE(g.DelEdge(e0));
  ASSERT_TRUE(g.DelEdge(e1));
  EdgeId n0 = kInvalidEdgeId, n1 = kInvalidEdgeId, n2 = kInvalidEdgeId;
  ASSERT_EQ(g.AddEdge("a", "b", "R", eopts, &n0), GraphErr::kOk);
  ASSERT_EQ(g.AddEdge("a", "c", "R", eopts, &n1), GraphErr::kOk);
  ASSERT_EQ(g.AddEdge("a", "d", "R", eopts, &n2), GraphErr::kOk);
  EXPECT_EQ(n0, 0u);
  EXPECT_EQ(n1, 1u);
  EXPECT_EQ(n2, 2u);
}

TEST(GraphStoreTest, TemporalCorrectionsRespectBothAdjacentWindows) {
  Graph g;
  EdgeAddOptions add;
  add.autocreate = true;
  add.temporal.valid_from_ms = 10;
  ASSERT_EQ(g.AddEdge("s", "a", "R", add), GraphErr::kOk);
  ASSERT_EQ(g.SupersedeEdge(0, "s", "b", "R", 20, add), GraphErr::kOk);
  ASSERT_EQ(g.SupersedeEdge(1, "s", "c", "R", 30, add), GraphErr::kOk);
  EdgeUpdateOptions edit;
  edit.weight = 2.0;
  edit.valid_to_ms = kTimePosInf;
  EXPECT_EQ(g.SetEdge(1, edit), GraphErr::kInvalidTemporalWindow);
  edit.valid_from_ms = 19;
  edit.valid_to_ms = 29;
  EXPECT_EQ(g.SetEdge(1, edit), GraphErr::kInvalidTemporalWindow);
  EXPECT_EQ(g.ExpireEdge(1, 31), GraphErr::kInvalidTemporalWindow);
  EXPECT_TRUE(g.AllUnitWeight());
  EXPECT_EQ(g.GetEdge(1)->temporal.valid_from_ms, 20);
  EXPECT_EQ(g.GetEdge(1)->temporal.valid_to_ms, 30);
  edit.valid_from_ms = 21;
  EXPECT_EQ(g.SetEdge(1, edit), GraphErr::kOk);
  EXPECT_EQ(g.Degree(0, Direction::kOut, {}, TimeFilter::At(20)), 0u);
  EXPECT_EQ(g.Degree(0, Direction::kOut, {}, TimeFilter::At(21)), 1u);
  EXPECT_EQ(g.Degree(0, Direction::kOut, {}, TimeFilter::At(29)), 0u);
  EXPECT_EQ(g.ExpireEdge(1, 30), GraphErr::kOk);
  EXPECT_EQ(g.GetStats().active_edge_count, 1u);
}

TEST(GraphStoreTest, ParallelCascadeClearsNeighborsAndIncidentLinksOnce) {
  Graph g;
  EdgeAddOptions add;
  add.autocreate = true;
  ASSERT_EQ(g.AddEdge("a", "b", "stay", add), GraphErr::kOk);
  ASSERT_EQ(g.AddEdge("b", "a", "stay", add), GraphErr::kOk);
  ASSERT_EQ(g.SupersedeEdge(0, "a", "hub", "R", 20, add), GraphErr::kOk);
  ASSERT_EQ(g.AddEdge("hub", "hub", "R", add), GraphErr::kOk);
  ASSERT_EQ(g.SupersedeEdge(3, "a", "b", "stay", 30, add), GraphErr::kOk);
  add.weight = 2;
  add.temporal.valid_to_ms = 40;
  for (int i = 0; i < 4000; ++i) {
    ASSERT_EQ(g.AddEdge("a", "hub", "R", add), GraphErr::kOk);
    ASSERT_EQ(g.AddEdge("hub", "a", "R", add), GraphErr::kOk);
  }
  ASSERT_TRUE(g.DelEdge(5));
  ASSERT_TRUE(g.DelNode("hub"));
  auto stats = g.GetStats();
  EXPECT_EQ(stats.active_edge_count, 2u);
  EXPECT_EQ(stats.expired_edge_count, 1u);
  EXPECT_EQ(stats.edge_type_count, 1u);
  EXPECT_EQ(stats.edge_count, 3u);
  EXPECT_TRUE(g.AllUnitWeight());
  EXPECT_EQ(g.GetEdge(0)->superseded_by, kInvalidEdgeId);
  EXPECT_EQ(g.GetEdge(4)->superseded_from, kInvalidEdgeId);
  EXPECT_EQ(g.Degree(g.FindNodeId("a"), Direction::kBoth, {}, TimeFilter::All()), 3u);
  EXPECT_EQ(g.Degree(g.FindNodeId("a"), Direction::kBoth, {}, TimeFilter::Current()), 2u);
  EXPECT_EQ(g.GetNode("a")->in_edges.size(), 1u);
  EXPECT_EQ(g.GetNode("a")->out_edges.size(), 2u);
  for (EdgeId expected : {2u, 3u, 5u, 6u}) {
    EdgeId id;
    ASSERT_EQ(g.AddEdge("a", "b", "R", {}, &id), GraphErr::kOk);
    EXPECT_EQ(id, expected);
  }
}

TEST(GraphStoreTest, MemoryIncludesNodeIdAndIndexKey) {
  Graph g;
  std::string name(1024 * 1024, 'x');
  const auto empty = g.MemoryUsage();
  ASSERT_EQ(g.SetNode(name, {}), GraphErr::kOk);
  EXPECT_GE(g.MemoryUsage(), empty + 2 * name.size());
  ASSERT_TRUE(g.DelNode(name));
  EXPECT_LT(g.MemoryUsage(), empty + name.size());
}
