#include "cluster_agg_reduce.h"
#include "cluster_codec.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <cmath>
#include <random>
#include <set>
#include <sstream>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

using namespace gemini_search;

namespace {

std::vector<std::string> SortedList(const std::string& s) {
  std::vector<std::string_view> items;
  EXPECT_TRUE(DecodeAggList(s, items));
  std::vector<std::string> out(items.begin(), items.end());
  std::sort(out.begin(), out.end());
  return out;
}

}  // namespace

TEST(ClusterAggReduceTest, All12ReducersRandomShardSplitParityAcross1_3_5_8Shards) {
  std::mt19937 rng(707070);
  std::uniform_real_distribution<double> price_dist(10.0, 5000.0);
  std::uniform_int_distribution<int> user_dist(0, 149);

  const std::vector<std::string> cats = {"electronics", "books", "home", "sports", "toys"};
  std::vector<AggRow> all_rows;
  all_rows.reserve(2000);
  for (int i = 0; i < 2000; i++) {
    AggRow r;
    r["cat"] = cats[static_cast<size_t>(i % cats.size())];
    r["price"] = std::to_string(std::round(price_dist(rng) * 100.0) / 100.0);
    r["user"] = "u_" + std::to_string(user_dist(rng));
    r["sku"] = "sku_" + std::to_string(i);
    r["rank"] = std::to_string((i * 37) % 10000);
    all_rows.push_back(std::move(r));
  }

  std::vector<ReduceOp> reducers;
  {
    ReduceOp r;
    r.func = ReduceFunc::kCount;
    r.alias = "cnt";
    reducers.push_back(r);
  }
  {
    ReduceOp r;
    r.func = ReduceFunc::kSum;
    r.field = "price";
    r.alias = "sum_p";
    reducers.push_back(r);
  }
  {
    ReduceOp r;
    r.func = ReduceFunc::kAvg;
    r.field = "price";
    r.alias = "avg_p";
    reducers.push_back(r);
  }
  {
    ReduceOp r;
    r.func = ReduceFunc::kMin;
    r.field = "price";
    r.alias = "min_p";
    reducers.push_back(r);
  }
  {
    ReduceOp r;
    r.func = ReduceFunc::kMax;
    r.field = "price";
    r.alias = "max_p";
    reducers.push_back(r);
  }
  {
    ReduceOp r;
    r.func = ReduceFunc::kStddev;
    r.field = "price";
    r.alias = "std_p";
    reducers.push_back(r);
  }
  {
    ReduceOp r;
    r.func = ReduceFunc::kCountDistinct;
    r.field = "user";
    r.alias = "cd_u";
    reducers.push_back(r);
  }
  {
    ReduceOp r;
    r.func = ReduceFunc::kCountDistinctish;
    r.field = "user";
    r.alias = "cdi_u";
    reducers.push_back(r);
  }
  {
    ReduceOp r;
    r.func = ReduceFunc::kTolist;
    r.field = "sku";
    r.alias = "skus";
    reducers.push_back(r);
  }
  {
    ReduceOp r;
    r.func = ReduceFunc::kFirstValue;
    r.field = "sku";
    r.first_value_by = "rank";
    r.first_value_desc = true;
    r.alias = "top_sku";
    reducers.push_back(r);
  }
  {
    ReduceOp r;
    r.func = ReduceFunc::kFirstValue;
    r.field = "sku";
    r.first_value_by = "rank";
    r.first_value_desc = false;
    r.alias = "bot_sku";
    reducers.push_back(r);
  }
  {
    ReduceOp r;
    r.func = ReduceFunc::kQuantile;
    r.field = "price";
    r.quantile_pct = 0.90;
    r.alias = "p90";
    reducers.push_back(r);
  }
  {
    ReduceOp r;
    r.func = ReduceFunc::kRandomSample;
    r.field = "sku";
    r.random_sample_count = 7;
    r.alias = "samp";
    reducers.push_back(r);
  }

  // Standalone single-node baseline
  std::vector<AggRow> ref_rows = all_rows;
  ApplyAggGroupby(ref_rows, {"cat"}, reducers);
  ApplyAggSortby(ref_rows, {{"cat", false}});
  ASSERT_EQ(ref_rows.size(), cats.size());

  std::unordered_map<std::string, AggRow> ref_by_cat;
  for (const auto& r : ref_rows) ref_by_cat[r.at("cat")] = r;

  for (size_t num_shards : {size_t{1}, size_t{3}, size_t{5}, size_t{8}}) {
    std::vector<std::vector<AggRow>> shard_rows(num_shards);
    for (const auto& r : all_rows) {
      size_t s = rng() % num_shards;
      shard_rows[s].push_back(r);
    }

    // Run Map + binary wire serialization round-trip per shard
    std::vector<std::vector<PartialGroup>> decoded_shard_groups(num_shards);
    for (size_t s = 0; s < num_shards; s++) {
      RpcAggMapResponse resp;
      resp.ok = true;
      resp.mode = 1;
      std::string err;
      ASSERT_TRUE(BuildPartialGroups(shard_rows[s], {"cat"}, reducers, 100000, resp.partial_groups,
                                     err))
          << err;
      std::string wire;
      EncodeAggMapResponse(resp, wire);
      RpcAggMapResponse decoded;
      ASSERT_TRUE(DecodeAggMapResponse(wire, decoded));
      decoded_shard_groups[s] = std::move(decoded.partial_groups);
    }

    std::vector<AggRow> merged_rows;
    std::string err;
    ASSERT_TRUE(MergeAndFinalizeGroups(decoded_shard_groups, reducers, 100000, merged_rows, err))
        << err;
    ApplyAggSortby(merged_rows, {{"cat", false}});
    ASSERT_EQ(merged_rows.size(), cats.size());

    for (const auto& r : merged_rows) {
      const auto& ref = ref_by_cat.at(r.at("cat"));
      EXPECT_EQ(r.at("cnt"), ref.at("cnt"));
      EXPECT_NEAR(std::stod(r.at("sum_p")), std::stod(ref.at("sum_p")), 1e-4);
      EXPECT_NEAR(std::stod(r.at("avg_p")), std::stod(ref.at("avg_p")), 1e-5);
      EXPECT_NEAR(std::stod(r.at("min_p")), std::stod(ref.at("min_p")), 1e-6);
      EXPECT_NEAR(std::stod(r.at("max_p")), std::stod(ref.at("max_p")), 1e-6);
      EXPECT_NEAR(std::stod(r.at("std_p")), std::stod(ref.at("std_p")), 1e-4);
      EXPECT_EQ(r.at("cd_u"), ref.at("cd_u"));
      // HLL 14-bit is exact/within ~3% for ~150 distinct users
      double exact_cd = std::stod(ref.at("cd_u"));
      double hll_cd = std::stod(r.at("cdi_u"));
      EXPECT_NEAR(hll_cd, exact_cd, std::max(5.0, exact_cd * 0.04));
      EXPECT_EQ(SortedList(r.at("skus")), SortedList(ref.at("skus")));
      EXPECT_EQ(r.at("top_sku"), ref.at("top_sku"));
      EXPECT_EQ(r.at("bot_sku"), ref.at("bot_sku"));
      EXPECT_NEAR(std::stod(r.at("p90")), std::stod(ref.at("p90")), 1e-6);

      // RANDOM_SAMPLE returns exactly 7 valid SKUs from this category
      auto sampled = SortedList(r.at("samp"));
      auto all_skus_vec = SortedList(ref.at("skus"));
      std::unordered_set<std::string> sku_set(all_skus_vec.begin(), all_skus_vec.end());
      EXPECT_EQ(sampled.size(), 7u);
      for (const auto& sv : sampled) {
        EXPECT_TRUE(sku_set.count(sv) > 0);
      }
    }
  }
}

TEST(ClusterAggReduceTest, ChanStddevNumericalStabilityAndLargeScaleHllAndQuantile) {
  // 1. Chan parallel variance merge stability on huge-offset values (1e9 + x)
  std::vector<double> vals;
  vals.reserve(3000);
  for (int i = 0; i < 3000; i++) vals.push_back(1e9 + static_cast<double>(i % 100));

  double mean = 0.0;
  for (double v : vals) mean += v;
  mean /= static_cast<double>(vals.size());
  double var_sum = 0.0;
  for (double v : vals) var_sum += (v - mean) * (v - mean);
  double true_std = std::sqrt(var_sum / static_cast<double>(vals.size()));

  ReduceOp std_op;
  std_op.func = ReduceFunc::kStddev;
  std_op.field = "v";
  std_op.alias = "s";

  std::vector<std::vector<PartialGroup>> sgroups(3);
  for (size_t s = 0; s < 3; s++) {
    std::vector<AggRow> rows;
    for (size_t i = s; i < vals.size(); i += 3) {
      char buf[64];
      std::snprintf(buf, sizeof(buf), "%.6f", vals[i]);
      rows.push_back({{"g", "all"}, {"v", buf}});
    }
    std::string err;
    ASSERT_TRUE(BuildPartialGroups(rows, {"g"}, {std_op}, 100, sgroups[s], err));
  }
  std::vector<AggRow> out;
  std::string err;
  ASSERT_TRUE(MergeAndFinalizeGroups(sgroups, {std_op}, 100, out, err));
  ASSERT_EQ(out.size(), 1u);
  EXPECT_NEAR(std::stod(out[0]["s"]), true_std, 1e-4);

  // 2. Large-scale HLL (20,000 distinct items split across 5 shards -> dense 16KB merge, < 3% err)
  std::vector<HllSketch> hlls(5);
  for (int i = 0; i < 20000; i++) {
    hlls[static_cast<size_t>(i % 5)].Add("item_key_" + std::to_string(i));
  }
  HllSketch merged_hll;
  for (auto& h : hlls) {
    h.Compact();
    merged_hll.Merge(h);
  }
  double est = merged_hll.Estimate();
  EXPECT_NEAR(est, 20000.0, 20000.0 * 0.03);

  // 3. Large-scale Quantile centroid compression (20,000 uniform values across 4 shards -> < 1% tail err)
  std::vector<QuantileSketch> qsk(4);
  for (int i = 0; i < 20000; i++) {
    qsk[static_cast<size_t>(i % 4)].Add(static_cast<double>(i));
  }
  QuantileSketch merged_q;
  for (auto& q : qsk) {
    q.FinalizeMap();
    merged_q.Merge(q);
  }
  EXPECT_TRUE(merged_q.is_compressed);
  EXPECT_NEAR(merged_q.Quantile(0.50), 10000.0, 200.0);
  EXPECT_NEAR(merged_q.Quantile(0.95), 19000.0, 200.0);
  EXPECT_NEAR(merged_q.Quantile(0.99), 19800.0, 200.0);
}

TEST(ClusterAggReduceTest, PlannerSplitAndMaxGroupsProtection) {
  // 1. Pre-APPLY -> Pre-FILTER -> GROUPBY -> Post-APPLY -> SORTBY -> LIMIT
  std::vector<PipelineStage> pipe;
  {
    PipelineStage s;
    s.type = PipelineStageType::kApply;
    s.apply_expr = "@price * 2";
    s.apply_alias = "p2";
    pipe.push_back(s);
  }
  {
    PipelineStage s;
    s.type = PipelineStageType::kFilter;
    s.filter_expr = "@p2 > 10";
    pipe.push_back(s);
  }
  {
    PipelineStage s;
    s.type = PipelineStageType::kGroupby;
    s.groupby_fields = {"cat"};
    ReduceOp r;
    r.func = ReduceFunc::kCount;
    r.alias = "cnt";
    s.reducers = {r};
    pipe.push_back(s);
  }
  {
    PipelineStage s;
    s.type = PipelineStageType::kSortby;
    s.sortby_keys = {{"cnt", true}};
    pipe.push_back(s);
  }
  {
    PipelineStage s;
    s.type = PipelineStageType::kLimit;
    s.limit_offset = 0;
    s.limit_count = 5;
    pipe.push_back(s);
  }

  auto split = SplitAggPipeline(pipe, /*has_knn=*/false);
  EXPECT_EQ(split.mode, ClusterAggPlanSplit::Mode::kMapReduceGroupby);
  EXPECT_EQ(split.map_stages.size(), 2u);
  EXPECT_EQ(split.groupby_stage.groupby_fields, (std::vector<std::string>{"cat"}));
  EXPECT_EQ(split.reduce_stages.size(), 2u);

  // KNN forces kRawRows so global top-K happens before GROUPBY
  auto knn_split = SplitAggPipeline(pipe, /*has_knn=*/true);
  EXPECT_EQ(knn_split.mode, ClusterAggPlanSplit::Mode::kRawRows);
  EXPECT_EQ(knn_split.reduce_stages.size(), pipe.size());

  // Pure SORTBY + LIMIT without GROUPBY pushes down SORTBY and shard cap
  std::vector<PipelineStage> raw_pipe;
  {
    PipelineStage s;
    s.type = PipelineStageType::kSortby;
    s.sortby_keys = {{"price", true}};
    raw_pipe.push_back(s);
  }
  {
    PipelineStage s;
    s.type = PipelineStageType::kLimit;
    s.limit_offset = 10;
    s.limit_count = 20;
    raw_pipe.push_back(s);
  }
  auto raw_split = SplitAggPipeline(raw_pipe, /*has_knn=*/false);
  EXPECT_EQ(raw_split.mode, ClusterAggPlanSplit::Mode::kRawRows);
  EXPECT_TRUE(raw_split.raw_has_sortby);
  EXPECT_EQ(raw_split.raw_shard_limit, 30u);

  // CLUSTER_AGG_MAX_GROUPS quota rejection on Map
  std::vector<AggRow> many_groups;
  for (int i = 0; i < 50; i++) many_groups.push_back({{"k", "g_" + std::to_string(i)}});
  std::vector<PartialGroup> out_g;
  std::string err;
  EXPECT_FALSE(BuildPartialGroups(many_groups, {"k"}, {}, /*max_groups=*/10, out_g, err));
  EXPECT_NE(err.find("CLUSTER_AGG_MAX_GROUPS"), std::string::npos);
}

TEST(ClusterAggReduceTest, SortbyStrictWeakOrderingMixedTypes) {
  std::vector<std::string> vals = {
      "", "2", "10", "1a", "1.0", "1", "NaN", "inf", "-inf", "-5", "0", "abc", "2b", "100", ""};
  std::vector<AggRow> rows;
  for (int rep = 0; rep < 4; rep++) {
    for (const auto& v : vals) rows.push_back({{"k", v}});
  }

  // ASC full sort: rank 0 (empty) < rank 1 (finite numeric) < rank 2 (non-numeric)
  std::vector<AggRow> asc = rows;
  ApplyAggSortby(asc, {{"k", false}});
  ASSERT_EQ(asc.size(), rows.size());
  EXPECT_EQ(asc.front().at("k"), "");
  // First non-empty must be -5 (smallest finite numeric)
  size_t idx = 0;
  while (idx < asc.size() && asc[idx].at("k").empty()) idx++;
  ASSERT_LT(idx, asc.size());
  EXPECT_EQ(asc[idx].at("k"), "-5");
  // Verify numeric monotonicity before non-numeric tail
  bool in_non_numeric = false;
  double prev_num = -std::numeric_limits<double>::infinity();
  std::string prev_str;
  for (size_t i = idx; i < asc.size(); i++) {
    const std::string& s = asc[i].at("k");
    char* ep = nullptr;
    double d = std::strtod(s.c_str(), &ep);
    bool is_num = (!s.empty() && ep != s.c_str() && *ep == '\0' && std::isfinite(d));
    if (!in_non_numeric && !is_num) {
      in_non_numeric = true;
      prev_str = s;
    } else if (!in_non_numeric) {
      EXPECT_LE(prev_num, d);
      prev_num = d;
    } else {
      EXPECT_FALSE(is_num);
      EXPECT_LE(prev_str, s);
      prev_str = s;
    }
  }

  // DESC partial_sort with max_rows
  std::vector<AggRow> desc = rows;
  ApplyAggSortby(desc, {{"k", true}}, /*max_rows=*/10);
  ASSERT_EQ(desc.size(), 10u);
  EXPECT_EQ(desc.front().at("k"), "inf");
}

TEST(ClusterAggReduceTest, LimitOverflowAndSplitPipelineEdgeCases) {
  std::vector<AggRow> rows = {{{"id", "0"}}, {{"id", "1"}}, {{"id", "2"}}, {{"id", "3"}}};

  // Negative offset clamped to 0
  auto r1 = rows;
  ApplyAggLimit(r1, -5, 2);
  ASSERT_EQ(r1.size(), 2u);
  EXPECT_EQ(r1[0]["id"], "0");
  EXPECT_EQ(r1[1]["id"], "1");

  // count == 0 clears
  auto r2 = rows;
  ApplyAggLimit(r2, 1, 0);
  EXPECT_TRUE(r2.empty());

  // Signed overflow in offset + count
  auto r3 = rows;
  ApplyAggLimit(r3, 2, std::numeric_limits<int64_t>::max());
  ASSERT_EQ(r3.size(), 2u);
  EXPECT_EQ(r3[0]["id"], "2");
  EXPECT_EQ(r3[1]["id"], "3");

  auto r4 = rows;
  ApplyAggLimit(r4, std::numeric_limits<int64_t>::max(), 10);
  EXPECT_TRUE(r4.empty());

  // SplitAggPipeline with LIMIT 0 0 sets raw_zero_limit = true
  PipelineStage lim_zero;
  lim_zero.type = PipelineStageType::kLimit;
  lim_zero.limit_offset = 0;
  lim_zero.limit_count = 0;
  auto split_zero = SplitAggPipeline({lim_zero}, false);
  EXPECT_EQ(split_zero.mode, ClusterAggPlanSplit::Mode::kRawRows);
  EXPECT_TRUE(split_zero.raw_zero_limit);

  // SplitAggPipeline with signed-int64-overflowing LIMIT computes exact uint64 sum without UB
  PipelineStage lim_ovf;
  lim_ovf.type = PipelineStageType::kLimit;
  lim_ovf.limit_offset = std::numeric_limits<int64_t>::max();
  lim_ovf.limit_count = 10;
  auto split_ovf = SplitAggPipeline({lim_ovf}, false);
  EXPECT_EQ(split_ovf.raw_shard_limit,
            static_cast<size_t>(std::numeric_limits<int64_t>::max()) + 10u);
  EXPECT_FALSE(split_ovf.raw_zero_limit);

  // SORTBY ... MAX N before GROUPBY blocks Map-Reduce pushdown
  PipelineStage sort_max;
  sort_max.type = PipelineStageType::kSortby;
  sort_max.sortby_keys = {{"price", true}};
  sort_max.sortby_max = 5;
  PipelineStage gb_count;
  gb_count.type = PipelineStageType::kGroupby;
  gb_count.groupby_fields = {"cat"};
  ReduceOp cnt_op;
  cnt_op.func = ReduceFunc::kCount;
  cnt_op.alias = "c";
  gb_count.reducers = {cnt_op};
  auto split_smax = SplitAggPipeline({sort_max, gb_count}, false);
  EXPECT_EQ(split_smax.mode, ClusterAggPlanSplit::Mode::kRawRows);

  // SORTBY (without MAX) before GROUPBY with FIRST_VALUE lacking BY blocks pushdown
  PipelineStage sort_nomax;
  sort_nomax.type = PipelineStageType::kSortby;
  sort_nomax.sortby_keys = {{"price", true}};
  PipelineStage gb_fv;
  gb_fv.type = PipelineStageType::kGroupby;
  gb_fv.groupby_fields = {"cat"};
  ReduceOp fv_op;
  fv_op.func = ReduceFunc::kFirstValue;
  fv_op.field = "sku";
  fv_op.alias = "fv";
  gb_fv.reducers = {fv_op};
  auto split_fv = SplitAggPipeline({sort_nomax, gb_fv}, false);
  EXPECT_EQ(split_fv.mode, ClusterAggPlanSplit::Mode::kRawRows);

  // FIRST_VALUE WITH BY field is safe to push down
  fv_op.first_value_by = "price";
  gb_fv.reducers = {fv_op};
  auto split_fv_by = SplitAggPipeline({sort_nomax, gb_fv}, false);
  EXPECT_EQ(split_fv_by.mode, ClusterAggPlanSplit::Mode::kMapReduceGroupby);
}

TEST(ClusterAggReduceTest, GroupKeyNoCollisionAndCountDistinctDedup) {
  // Verify multi-field group keys cannot collide on values containing '\x01'
  ReduceOp cnt_op;
  cnt_op.func = ReduceFunc::kCount;
  cnt_op.alias = "c";
  std::vector<AggRow> rows = {
      {{"a", "x\x01y"}, {"b", "z"}},
      {{"a", "x"}, {"b", "y\x01z"}},
  };
  std::vector<PartialGroup> pgs;
  std::string err;
  ASSERT_TRUE(BuildPartialGroups(rows, {"a", "b"}, {cnt_op}, 100, pgs, err));
  ASSERT_EQ(pgs.size(), 2u);
  std::vector<AggRow> merged_keys;
  ASSERT_TRUE(MergeAndFinalizeGroups({pgs}, {cnt_op}, 100, merged_keys, err));
  EXPECT_EQ(merged_keys.size(), 2u);

  // COUNT_DISTINCT across many shards with heavy duplicate overlap must dedup before capping
  ReduceOp cd_op;
  cd_op.func = ReduceFunc::kCountDistinct;
  cd_op.field = "u";
  cd_op.alias = "cd";

  std::vector<std::vector<PartialGroup>> shard_groups(5);
  for (size_t s = 0; s < 5; s++) {
    std::vector<AggRow> srows;
    // All 5 shards contain the same 50 users + 10 unique-per-shard users -> 100 total distinct
    for (int u = 0; u < 50; u++) srows.push_back({{"g", "all"}, {"u", "shared_" + std::to_string(u)}});
    for (int u = 0; u < 10; u++) {
      srows.push_back({{"g", "all"}, {"u", "s" + std::to_string(s) + "_" + std::to_string(u)}});
    }
    ASSERT_TRUE(BuildPartialGroups(srows, {"g"}, {cd_op}, 100, shard_groups[s], err));
  }
  std::vector<AggRow> merged;
  ASSERT_TRUE(MergeAndFinalizeGroups(shard_groups, {cd_op}, 100, merged, err));
  ASSERT_EQ(merged.size(), 1u);
  EXPECT_EQ(merged[0]["cd"], "100");

  // HLL defensive estimate with corrupted rho == 0 entry does not produce NaN/Inf
  HllSketch hll;
  hll.sparse.push_back({42, 0});
  hll.sparse.push_back({43, 1});
  double est = hll.Estimate();
  EXPECT_TRUE(std::isfinite(est));
  EXPECT_GE(est, 0.0);
}

TEST(ClusterAggReduceTest, ProjectionPushdownBeforeGroupbyAndRawGroupby) {
  // Pre-APPLY + Pre-FILTER + GROUPBY should require only source fields (excluding produced aliases)
  std::vector<PipelineStage> pre;
  {
    PipelineStage s;
    s.type = PipelineStageType::kApply;
    s.apply_expr = "@price * @qty";
    s.apply_alias = "rev";
    pre.push_back(s);
  }
  {
    PipelineStage s;
    s.type = PipelineStageType::kFilter;
    s.filter_expr = "@rev > 10 && exists(@tag)";
    pre.push_back(s);
  }
  PipelineStage gb;
  gb.type = PipelineStageType::kGroupby;
  gb.groupby_fields = {"cat"};
  {
    ReduceOp r;
    r.func = ReduceFunc::kSum;
    r.field = "rev";
    r.alias = "total_rev";
    gb.reducers.push_back(r);
  }
  {
    ReduceOp r;
    r.func = ReduceFunc::kFirstValue;
    r.field = "sku";
    r.first_value_by = "rank";
    r.first_value_desc = true;
    r.alias = "top_sku";
    gb.reducers.push_back(r);
  }

  auto projected = CollectRequiredFieldsBeforeGroupby(pre, gb);
  ASSERT_TRUE(projected.has_value());
  EXPECT_EQ(*projected, (std::vector<std::string>{"cat", "price", "qty", "rank", "sku", "tag"}));

  // Malformed pre-stage expression returns std::nullopt so caller falls back and preserves parse errors
  std::vector<PipelineStage> bad_pre = pre;
  bad_pre[0].apply_expr = "@price +";
  EXPECT_FALSE(CollectRequiredFieldsBeforeGroupby(bad_pre, gb).has_value());

  // KNN + GROUPBY (kRawRows) populates raw_has_projection with only source fields needed before GROUPBY
  std::vector<PipelineStage> knn_pipe = {gb};
  auto knn_split = SplitAggPipeline(knn_pipe, /*has_knn=*/true);
  EXPECT_EQ(knn_split.mode, ClusterAggPlanSplit::Mode::kRawRows);
  EXPECT_TRUE(knn_split.raw_has_projection);
  EXPECT_EQ(knn_split.raw_projected_fields, (std::vector<std::string>{"cat", "rank", "rev", "sku"}));

  // SORTBY ... MAX N + GROUPBY (kRawRows) also projects only fields needed before GROUPBY
  PipelineStage sort_max;
  sort_max.type = PipelineStageType::kSortby;
  sort_max.sortby_keys = {{"price", true}};
  sort_max.sortby_max = 10;
  auto smax_split = SplitAggPipeline({sort_max, gb}, /*has_knn=*/false);
  EXPECT_EQ(smax_split.mode, ClusterAggPlanSplit::Mode::kRawRows);
  EXPECT_TRUE(smax_split.raw_has_projection);
  EXPECT_EQ(smax_split.raw_projected_fields, (std::vector<std::string>{"cat", "price", "rank", "rev", "sku"}));

  // Pure kRawRows without GROUPBY keeps raw_has_projection == false (full document fields)
  auto pure_raw = SplitAggPipeline({sort_max}, /*has_knn=*/false);
  EXPECT_EQ(pure_raw.mode, ClusterAggPlanSplit::Mode::kRawRows);
  EXPECT_FALSE(pure_raw.raw_has_projection);

  // APPLY shadowing source field + chained APPLY + SORTBY MAX + GROUPBY
  PipelineStage shadow_apply;
  shadow_apply.type = PipelineStageType::kApply;
  shadow_apply.apply_expr = "@price * 2";
  shadow_apply.apply_alias = "price";
  PipelineStage chain_apply;
  chain_apply.type = PipelineStageType::kApply;
  chain_apply.apply_expr = "@price + 1";
  chain_apply.apply_alias = "p_adj";
  PipelineStage gb_shadow;
  gb_shadow.type = PipelineStageType::kGroupby;
  gb_shadow.groupby_fields = {"cat"};
  {
    ReduceOp r;
    r.func = ReduceFunc::kSum;
    r.field = "p_adj";
    r.alias = "s";
    gb_shadow.reducers.push_back(r);
  }
  auto shadow_split = SplitAggPipeline({shadow_apply, chain_apply, sort_max, gb_shadow}, /*has_knn=*/false);
  EXPECT_EQ(shadow_split.mode, ClusterAggPlanSplit::Mode::kRawRows);
  EXPECT_TRUE(shadow_split.raw_has_projection);
  EXPECT_EQ(shadow_split.raw_projected_fields, (std::vector<std::string>{"cat", "price"}));

  // Oversized projected field name (> 4096 wire limit) safely falls back to unprojected rows
  PipelineStage huge_gb;
  huge_gb.type = PipelineStageType::kGroupby;
  huge_gb.groupby_fields = {std::string(5000, 'x')};
  auto huge_split = SplitAggPipeline({huge_gb}, /*has_knn=*/true);
  EXPECT_EQ(huge_split.mode, ClusterAggPlanSplit::Mode::kRawRows);
  EXPECT_FALSE(huge_split.raw_has_projection);

  // Empty-named Hash field ("") referenced in GROUPBY / REDUCE / SORTBY must be preserved in projections
  PipelineStage filter_n;
  filter_n.type = PipelineStageType::kFilter;
  filter_n.filter_expr = "@n >= 0";
  PipelineStage gb_empty_key;
  gb_empty_key.type = PipelineStageType::kGroupby;
  gb_empty_key.groupby_fields = {""};
  {
    ReduceOp cnt;
    cnt.func = ReduceFunc::kCount;
    cnt.alias = "c";
    gb_empty_key.reducers.push_back(cnt);
  }
  auto empty_key_proj = CollectRequiredFieldsBeforeGroupby(std::span<const PipelineStage>(&filter_n, 1), gb_empty_key);
  ASSERT_TRUE(empty_key_proj.has_value());
  EXPECT_EQ(*empty_key_proj, (std::vector<std::string>{"", "n"}));

  PipelineStage gb_empty_sum;
  gb_empty_sum.type = PipelineStageType::kGroupby;
  {
    ReduceOp sum_empty;
    sum_empty.func = ReduceFunc::kSum;
    sum_empty.field = "";
    sum_empty.alias = "s";
    gb_empty_sum.reducers.push_back(sum_empty);
  }
  PipelineStage lim_pre;
  lim_pre.type = PipelineStageType::kLimit;
  lim_pre.limit_offset = 0;
  lim_pre.limit_count = 3;
  auto empty_raw_split = SplitAggPipeline({lim_pre, gb_empty_sum}, /*has_knn=*/false);
  EXPECT_EQ(empty_raw_split.mode, ClusterAggPlanSplit::Mode::kRawRows);
  EXPECT_TRUE(empty_raw_split.raw_has_projection);
  EXPECT_EQ(empty_raw_split.raw_projected_fields, (std::vector<std::string>{""}));
}

TEST(ClusterAggReduceTest, MergeHasValFalseWithNegativeNumbers) {
  std::vector<ReduceOp> reducers;
  {
    ReduceOp r;
    r.func = ReduceFunc::kSum;
    r.field = "v";
    r.alias = "s";
    reducers.push_back(r);
  }
  {
    ReduceOp r;
    r.func = ReduceFunc::kMin;
    r.field = "v";
    r.alias = "mn";
    reducers.push_back(r);
  }
  {
    ReduceOp r;
    r.func = ReduceFunc::kMax;
    r.field = "v";
    r.alias = "mx";
    reducers.push_back(r);
  }

  // Shard A has matching docs in group "g" that all omit "v" (has_val == false);
  // Shard B has only negative values for "v". Merging must preserve -10 / -20, not 0.
  std::vector<PartialGroup> shard_a, shard_b;
  std::string err;
  ASSERT_TRUE(BuildPartialGroups({{{"g", "k1"}}}, {"g"}, reducers, 100, shard_a, err)) << err;
  ASSERT_TRUE(BuildPartialGroups({{{"g", "k1"}, {"v", "-10"}}, {{"g", "k1"}, {"v", "-20"}}},
                                 {"g"}, reducers, 100, shard_b, err))
      << err;
  std::vector<AggRow> merged;
  ASSERT_TRUE(MergeAndFinalizeGroups({shard_a, shard_b}, reducers, 100, merged, err)) << err;
  ASSERT_EQ(merged.size(), 1u);
  EXPECT_EQ(merged[0]["s"], "-30");
  EXPECT_EQ(merged[0]["mn"], "-20");
  EXPECT_EQ(merged[0]["mx"], "-10");
}

TEST(ClusterAggReduceTest, ExplicitErrorOnDistinctAndListCapOverflow) {
  AggGroupLimits small_limits;
  small_limits.max_groups = 100;
  small_limits.max_distinct_per_group = 3;
  small_limits.max_list_per_group = 4;

  // 1. COUNT_DISTINCT Map cap: 3 unique values (+ duplicates) succeed; 4th unique fails explicitly
  ReduceOp cd_op;
  cd_op.func = ReduceFunc::kCountDistinct;
  cd_op.field = "u";
  cd_op.alias = "cd";

  std::vector<AggRow> ok_cd_rows = {
      {{"g", "a"}, {"u", "u1"}},
      {{"g", "a"}, {"u", "u2"}},
      {{"g", "a"}, {"u", "u1"}},
      {{"g", "a"}, {"u", "u3"}},
  };
  std::vector<PartialGroup> pgs;
  std::string err;
  ASSERT_TRUE(BuildPartialGroups(ok_cd_rows, {"g"}, {cd_op}, small_limits, pgs, err)) << err;
  ASSERT_EQ(pgs.size(), 1u);
  EXPECT_EQ(pgs[0].reducers[0].str_vals.size(), 3u);

  auto overflow_cd_rows = ok_cd_rows;
  overflow_cd_rows.push_back({{"g", "a"}, {"u", "u4"}});
  EXPECT_FALSE(BuildPartialGroups(overflow_cd_rows, {"g"}, {cd_op}, small_limits, pgs, err));
  EXPECT_NE(err.find("COUNT_DISTINCT"), std::string::npos);

  // 2. COUNT_DISTINCT Merge cap (max_distinct_per_group * 2 = 6):
  //    two shards with 3+3 disjoint (total 6) + duplicates succeed; adding a 7th unique fails explicitly
  std::vector<PartialGroup> shard_a, shard_b, shard_c;
  ASSERT_TRUE(BuildPartialGroups(ok_cd_rows, {"g"}, {cd_op}, small_limits, shard_a, err));
  std::vector<AggRow> b_rows = {
      {{"g", "a"}, {"u", "u4"}},
      {{"g", "a"}, {"u", "u5"}},
      {{"g", "a"}, {"u", "u6"}},
  };
  ASSERT_TRUE(BuildPartialGroups(b_rows, {"g"}, {cd_op}, small_limits, shard_b, err));
  std::vector<AggRow> merged;
  ASSERT_TRUE(MergeAndFinalizeGroups({shard_a, shard_b}, {cd_op}, small_limits, merged, err)) << err;
  ASSERT_EQ(merged.size(), 1u);
  EXPECT_EQ(merged[0]["cd"], "6");

  std::vector<AggRow> c_rows = {{{"g", "a"}, {"u", "u7"}}};
  ASSERT_TRUE(BuildPartialGroups(c_rows, {"g"}, {cd_op}, small_limits, shard_c, err));
  EXPECT_FALSE(MergeAndFinalizeGroups({shard_a, shard_b, shard_c}, {cd_op}, small_limits, merged, err));
  EXPECT_NE(err.find("COUNT_DISTINCT"), std::string::npos);

  // 3. TOLIST Map & Merge caps (max_list_per_group = 4)
  ReduceOp tl_op;
  tl_op.func = ReduceFunc::kTolist;
  tl_op.field = "u";
  tl_op.alias = "lst";

  ASSERT_TRUE(BuildPartialGroups(ok_cd_rows, {"g"}, {tl_op}, small_limits, pgs, err)) << err;
  EXPECT_EQ(pgs[0].reducers[0].str_vals.size(), 4u);
  EXPECT_FALSE(BuildPartialGroups(overflow_cd_rows, {"g"}, {tl_op}, small_limits, pgs, err));
  EXPECT_NE(err.find("TOLIST"), std::string::npos);

  // Merge two shards of 2 + 2 items == 4 (exact boundary) succeeds, while 3 + 2 > 4 fails explicitly
  std::vector<PartialGroup> tl_a, tl_b;
  ASSERT_TRUE(BuildPartialGroups(b_rows, {"g"}, {tl_op}, small_limits, tl_a, err));
  std::vector<AggRow> two_rows = {{{"g", "a"}, {"u", "x1"}}, {{"g", "a"}, {"u", "x2"}}};
  ASSERT_TRUE(BuildPartialGroups(two_rows, {"g"}, {tl_op}, small_limits, tl_b, err));
  ASSERT_TRUE(MergeAndFinalizeGroups({tl_b, tl_b}, {tl_op}, small_limits, merged, err)) << err;
  ASSERT_EQ(merged.size(), 1u);
  EXPECT_EQ(SortedList(merged[0]["lst"]).size(), 4u);
  EXPECT_FALSE(MergeAndFinalizeGroups({tl_a, tl_b}, {tl_op}, small_limits, merged, err));
  EXPECT_NE(err.find("TOLIST"), std::string::npos);
}
