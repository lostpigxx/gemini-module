#include <gtest/gtest.h>
#include "query_parser.h"

#include <algorithm>
#include <cmath>
#include <limits>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

// =============================================================
// Set operations
// =============================================================

TEST(SetOpsTest, IntersectBasic) {
  auto r = SetIntersect({"a", "b", "c"}, {"b", "c", "d"});
  ASSERT_EQ(r.size(), 2u);
  EXPECT_EQ(r[0], "b");
  EXPECT_EQ(r[1], "c");
}

TEST(SetOpsTest, IntersectDisjoint) {
  auto r = SetIntersect({"a", "b"}, {"c", "d"});
  EXPECT_TRUE(r.empty());
}

TEST(SetOpsTest, IntersectEmpty) {
  auto r = SetIntersect({}, {"a", "b"});
  EXPECT_TRUE(r.empty());
}

TEST(SetOpsTest, UnionBasic) {
  auto r = SetUnion({"a", "c"}, {"b", "c"});
  ASSERT_EQ(r.size(), 3u);
  EXPECT_EQ(r[0], "a");
  EXPECT_EQ(r[1], "b");
  EXPECT_EQ(r[2], "c");
}

TEST(SetOpsTest, UnionEmpty) {
  auto r = SetUnion({}, {"a"});
  ASSERT_EQ(r.size(), 1u);
}

TEST(SetOpsTest, DifferenceBasic) {
  auto r = SetDifference({"a", "b", "c"}, {"b"});
  ASSERT_EQ(r.size(), 2u);
  EXPECT_EQ(r[0], "a");
  EXPECT_EQ(r[1], "c");
}

TEST(SetOpsTest, DifferenceEmpty) {
  auto r = SetDifference({"a", "b"}, {});
  ASSERT_EQ(r.size(), 2u);
}

TEST(SetOpsTest, DifferenceAll) {
  auto r = SetDifference({"a", "b"}, {"a", "b"});
  EXPECT_TRUE(r.empty());
}

// =============================================================
// Parser: leaf nodes
// =============================================================

TEST(QueryParserTest, MatchAll) {
  ParsedQuery q;
  std::string err;
  ASSERT_TRUE(ParseQuery("*", q, err)) << err;
  EXPECT_EQ(q.root.type, QueryNode::Type::kMatchAll);
  EXPECT_FALSE(q.has_knn);
}

TEST(QueryParserTest, MatchAllWhitespace) {
  ParsedQuery q;
  std::string err;
  ASSERT_TRUE(ParseQuery("  *  ", q, err));
  EXPECT_EQ(q.root.type, QueryNode::Type::kMatchAll);
}

TEST(QueryParserTest, TagSingleValue) {
  ParsedQuery q;
  std::string err;
  ASSERT_TRUE(ParseQuery("@status:{active}", q, err)) << err;
  EXPECT_EQ(q.root.type, QueryNode::Type::kTagMatch);
  EXPECT_EQ(q.root.field_name, "status");
  ASSERT_EQ(q.root.tag_values.size(), 1u);
  EXPECT_EQ(q.root.tag_values[0], "active");
}

TEST(QueryParserTest, TagMultiValue) {
  ParsedQuery q;
  std::string err;
  ASSERT_TRUE(ParseQuery("@color:{red|blue|green}", q, err));
  EXPECT_EQ(q.root.type, QueryNode::Type::kTagMatch);
  ASSERT_EQ(q.root.tag_values.size(), 3u);
}

TEST(QueryParserTest, NumericRange) {
  ParsedQuery q;
  std::string err;
  ASSERT_TRUE(ParseQuery("@price:[100 500]", q, err));
  EXPECT_EQ(q.root.type, QueryNode::Type::kNumericRange);
  EXPECT_EQ(q.root.field_name, "price");
  EXPECT_DOUBLE_EQ(q.root.range_min, 100.0);
  EXPECT_DOUBLE_EQ(q.root.range_max, 500.0);
  EXPECT_FALSE(q.root.min_exclusive);
  EXPECT_FALSE(q.root.max_exclusive);
}

TEST(QueryParserTest, NumericExclusive) {
  ParsedQuery q;
  std::string err;
  ASSERT_TRUE(ParseQuery("@price:[(100 (500]", q, err));
  EXPECT_TRUE(q.root.min_exclusive);
  EXPECT_TRUE(q.root.max_exclusive);
}

TEST(QueryParserTest, NumericInf) {
  ParsedQuery q;
  std::string err;
  ASSERT_TRUE(ParseQuery("@price:[-inf +inf]", q, err));
  EXPECT_EQ(q.root.range_min, -std::numeric_limits<double>::infinity());
  EXPECT_EQ(q.root.range_max, std::numeric_limits<double>::infinity());
}

// =============================================================
// Parser: boolean combinations
// =============================================================

TEST(QueryParserTest, AndTwoConditions) {
  ParsedQuery q;
  std::string err;
  ASSERT_TRUE(ParseQuery("@a:{x} @b:{y}", q, err)) << err;
  EXPECT_EQ(q.root.type, QueryNode::Type::kAnd);
  ASSERT_EQ(q.root.children.size(), 2u);
  EXPECT_EQ(q.root.children[0].type, QueryNode::Type::kTagMatch);
  EXPECT_EQ(q.root.children[0].field_name, "a");
  EXPECT_EQ(q.root.children[1].type, QueryNode::Type::kTagMatch);
  EXPECT_EQ(q.root.children[1].field_name, "b");
}

TEST(QueryParserTest, AndThreeConditions) {
  ParsedQuery q;
  std::string err;
  ASSERT_TRUE(ParseQuery("@a:{x} @b:{y} @c:{z}", q, err));
  EXPECT_EQ(q.root.type, QueryNode::Type::kAnd);
  EXPECT_EQ(q.root.children[0].type, QueryNode::Type::kAnd);
  EXPECT_EQ(q.root.children[1].field_name, "c");
}

TEST(QueryParserTest, OrTwoConditions) {
  ParsedQuery q;
  std::string err;
  ASSERT_TRUE(ParseQuery("@a:{x} | @b:{y}", q, err)) << err;
  EXPECT_EQ(q.root.type, QueryNode::Type::kOr);
  ASSERT_EQ(q.root.children.size(), 2u);
}

TEST(QueryParserTest, NotCondition) {
  ParsedQuery q;
  std::string err;
  ASSERT_TRUE(ParseQuery("-@a:{x}", q, err)) << err;
  EXPECT_EQ(q.root.type, QueryNode::Type::kNot);
  ASSERT_EQ(q.root.children.size(), 1u);
  EXPECT_EQ(q.root.children[0].type, QueryNode::Type::kTagMatch);
  EXPECT_EQ(q.root.children[0].field_name, "a");
}

TEST(QueryParserTest, PrecedenceAndOverOr) {
  // @a:{x} @b:{y} | @c:{z} → OR(AND(a,b), c)
  ParsedQuery q;
  std::string err;
  ASSERT_TRUE(ParseQuery("@a:{x} @b:{y} | @c:{z}", q, err)) << err;
  EXPECT_EQ(q.root.type, QueryNode::Type::kOr);
  EXPECT_EQ(q.root.children[0].type, QueryNode::Type::kAnd);
  EXPECT_EQ(q.root.children[1].field_name, "c");
}

TEST(QueryParserTest, ParenthesizedGrouping) {
  // (@a:{x} | @b:{y}) @c:[0 100]
  ParsedQuery q;
  std::string err;
  ASSERT_TRUE(ParseQuery("(@a:{x} | @b:{y}) @c:[0 100]", q, err)) << err;
  EXPECT_EQ(q.root.type, QueryNode::Type::kAnd);
  EXPECT_EQ(q.root.children[0].type, QueryNode::Type::kOr);
  EXPECT_EQ(q.root.children[1].type, QueryNode::Type::kNumericRange);
}

TEST(QueryParserTest, NotWithAnd) {
  // -@a:{x} @b:{y} → AND(NOT(a), b)
  ParsedQuery q;
  std::string err;
  ASSERT_TRUE(ParseQuery("-@a:{x} @b:{y}", q, err)) << err;
  EXPECT_EQ(q.root.type, QueryNode::Type::kAnd);
  EXPECT_EQ(q.root.children[0].type, QueryNode::Type::kNot);
  EXPECT_EQ(q.root.children[1].type, QueryNode::Type::kTagMatch);
}

TEST(QueryParserTest, MixedTagAndNumeric) {
  ParsedQuery q;
  std::string err;
  ASSERT_TRUE(ParseQuery("@status:{active} @price:[100 500]", q, err));
  EXPECT_EQ(q.root.type, QueryNode::Type::kAnd);
  EXPECT_EQ(q.root.children[0].type, QueryNode::Type::kTagMatch);
  EXPECT_EQ(q.root.children[1].type, QueryNode::Type::kNumericRange);
}

// =============================================================
// Parser: KNN
// =============================================================

TEST(QueryParserTest, KnnBasic) {
  ParsedQuery q;
  std::string err;
  ASSERT_TRUE(ParseQuery("*=>[KNN 5 @embedding $blob]", q, err)) << err;
  EXPECT_TRUE(q.has_knn);
  EXPECT_EQ(q.knn_k, 5u);
  EXPECT_EQ(q.knn_field, "embedding");
  EXPECT_EQ(q.knn_param_name, "blob");
  EXPECT_EQ(q.root.type, QueryNode::Type::kMatchAll);
}

TEST(QueryParserTest, KnnWithSpaces) {
  ParsedQuery q;
  std::string err;
  ASSERT_TRUE(ParseQuery("  * => [KNN 10 @vec $query_vec]  ", q, err));
  EXPECT_TRUE(q.has_knn);
  EXPECT_EQ(q.knn_k, 10u);
}

TEST(QueryParserTest, KnnOptionOrderCaseAndBounds) {
  ParsedQuery q;
  QueryOptions opts;
  opts.max_knn_k = 4;
  std::string error;
  ASSERT_TRUE(
      ParseQuery("@tag:{x} =>\t[ knn  004 @Vec $Query as first EF_RUNTIME 1 OVERsample 1 "
                 "ef_runtime +12 ovERSAMPLE 1024 As Dist ]",
                 q, error, opts))
      << error;
  EXPECT_EQ(q.root.type, QueryNode::Type::kTagMatch);
  EXPECT_EQ(q.knn_k, 4u);
  EXPECT_EQ(q.knn_field, "Vec");
  EXPECT_EQ(q.knn_param_name, "Query");
  EXPECT_EQ(q.knn_ef_runtime, 12u);
  EXPECT_EQ(q.knn_oversample, 1024u);
  EXPECT_EQ(q.knn_score_alias, "Dist");
}

TEST(QueryParserTest, InvalidKnnSuffixPreservesOutputAndReportsFirstError) {
  const std::pair<const char*, const char*> errors[] = {
      {"[KNN 0 @v $q", "KNN clause must be [KNN k @field $param]"},
      {"[KNN 0 wrong]", "expected [KNN k @field $param]"},
      {"[KnN 1 @v $q]", "expected [KNN k @field $param]"},
      {"[KNN\t1 @v $q]", "expected [KNN k @field $param]"},
      {"[KNN +1 wrong wrong]", "KNN k must be a positive integer"},
      {"[KNN 18446744073709551616 @v $q]", "KNN k must be a positive integer"},
      {"[KNN 3 v q]", "KNN field must start with @"},
      {"[KNN 3 @ q]", "empty KNN field name"},
      {"[KNN 3 @v q AS]", "KNN param must start with $"},
      {"[KNN 3 @v $ AS]", "empty KNN param name"},
      {"[KNN 3 @v $q EF_RUNTIME]", "unexpected token in KNN clause"},
      {"[KNN 3 @v $q AS]", "unexpected token in KNN clause"},
      {"[KNN 3 @v $q other 2]", "unexpected token in KNN clause"},
      {"[KNN 3 @v $q EF_RUNTIME 1x OVERSAMPLE 0]", "EF_RUNTIME must be a positive integer"},
      {"[KNN 3 @v $q AS new EF_RUNTIME 8 OVERSAMPLE 1025]", "OVERSAMPLE must be a positive integer (<= 1024)"},
  };
  ParsedQuery q;
  std::string error;
  ASSERT_TRUE(ParseQuery("@tag:{x}=>[KNN 1 @old $oldq EF_RUNTIME 9 OVERSAMPLE 7 AS prev]", q, error));
  QueryOptions opts;
  opts.max_knn_k = 2;
  for (const auto& [suffix, expected] : errors) {
    SCOPED_TRACE(suffix);
    // Suffix errors take precedence over the result cap and the missing pre-filter.
    EXPECT_FALSE(ParseQuery(std::string("=>") + suffix, q, error, opts));
    EXPECT_EQ(error, std::string("ERR syntax error: ") + expected);
    EXPECT_TRUE(q.has_knn);
    EXPECT_EQ(q.knn_k, 1u);
    EXPECT_EQ(q.knn_field, "old");
    EXPECT_EQ(q.knn_param_name, "oldq");
    EXPECT_EQ(q.knn_ef_runtime, 9u);
    EXPECT_EQ(q.knn_oversample, 7u);
    EXPECT_EQ(q.knn_score_alias, "prev");
    EXPECT_EQ(q.root.type, QueryNode::Type::kTagMatch);
  }
  // A valid suffix is published before the cap and pre-filter are checked.
  EXPECT_FALSE(ParseQuery("=>[KNN 3 @v $q]", q, error, opts));
  EXPECT_EQ(error, "ERR KNN k exceeds MAXSEARCHRESULTS");
  EXPECT_EQ(q.knn_k, 3u);
  EXPECT_EQ(q.knn_field, "v");
  EXPECT_EQ(q.knn_param_name, "q");
  EXPECT_EQ(q.knn_ef_runtime, 0u);
  EXPECT_EQ(q.knn_oversample, 0u);
  EXPECT_TRUE(q.knn_score_alias.empty());
  EXPECT_FALSE(ParseQuery("=>[KNN 2 @v $q AS score]", q, error, opts));
  EXPECT_EQ(error, "ERR syntax error: empty pre-filter before =>");
  EXPECT_EQ(q.knn_score_alias, "score");
}

// =============================================================
// Parser: error cases
// =============================================================

TEST(QueryParserTest, ErrorEmpty) {
  ParsedQuery q;
  std::string err;
  EXPECT_FALSE(ParseQuery("", q, err));
}

TEST(QueryParserTest, ErrorWhitespace) {
  ParsedQuery q;
  std::string err;
  EXPECT_FALSE(ParseQuery("   ", q, err));
}

TEST(QueryParserTest, ErrorUnmatchedParen) {
  ParsedQuery q;
  std::string err;
  EXPECT_FALSE(ParseQuery("(@a:{x}", q, err));
}

TEST(QueryParserTest, ErrorExtraParen) {
  ParsedQuery q;
  std::string err;
  EXPECT_FALSE(ParseQuery("@a:{x})", q, err));
}

TEST(QueryParserTest, ErrorEmptyTagValue) {
  ParsedQuery q;
  std::string err;
  EXPECT_FALSE(ParseQuery("@a:{}", q, err));
}

TEST(QueryParserTest, ErrorTrailingPipe) {
  ParsedQuery q;
  std::string err;
  EXPECT_FALSE(ParseQuery("@a:{x|}", q, err));
}

TEST(QueryParserTest, ErrorMissingClosingBrace) {
  ParsedQuery q;
  std::string err;
  EXPECT_FALSE(ParseQuery("@a:{x", q, err));
}

TEST(QueryParserTest, ErrorKnnZeroK) {
  ParsedQuery q;
  std::string err;
  EXPECT_FALSE(ParseQuery("*=>[KNN 0 @emb $blob]", q, err));
}

TEST(QueryParserTest, ErrorKnnMissingAt) {
  ParsedQuery q;
  std::string err;
  EXPECT_FALSE(ParseQuery("*=>[KNN 5 emb $blob]", q, err));
}

TEST(QueryParserTest, ErrorKnnMissingDollar) {
  ParsedQuery q;
  std::string err;
  EXPECT_FALSE(ParseQuery("*=>[KNN 5 @emb blob]", q, err));
}

// =============================================================
// Evaluation (integration with real indices)
// =============================================================

class QueryEvalTest : public ::testing::Test {
 protected:
  IndexSpec spec;
  DocumentStore doc_store;
  TagFieldIndices tag_indices;
  NumericFieldIndices numeric_indices;
  TextFieldIndices text_indices;
  GeoFieldIndices geo_indices;

  SynonymMap synonyms;

  FieldSpec& AddField(const std::string& name, FieldType type) {
    auto& field = spec.fields.emplace_back();
    field.name = name;
    field.type = type;
    return field;
  }

  void SetUp() override {
    spec.name = "test";
    AddField("category", FieldType::kTag);
    AddField("status", FieldType::kTag);
    AddField("price", FieldType::kNumeric);

    doc_store.Add("d1", {{"category", "shoes"}, {"status", "active"}, {"price", "100"}});
    doc_store.Add("d2", {{"category", "hat"}, {"status", "active"}, {"price", "50"}});
    doc_store.Add("d3", {{"category", "shoes"}, {"status", "inactive"}, {"price", "200"}});
    doc_store.Add("d4", {{"category", "boots"}, {"status", "active"}, {"price", "300"}});

    tag_indices.GetOrCreate("category").Add("shoes", "d1");
    tag_indices.GetOrCreate("category").Add("hat", "d2");
    tag_indices.GetOrCreate("category").Add("shoes", "d3");
    tag_indices.GetOrCreate("category").Add("boots", "d4");

    tag_indices.GetOrCreate("status").Add("active", "d1");
    tag_indices.GetOrCreate("status").Add("active", "d2");
    tag_indices.GetOrCreate("status").Add("inactive", "d3");
    tag_indices.GetOrCreate("status").Add("active", "d4");

    numeric_indices.GetOrCreate("price").Add(100, "d1");
    numeric_indices.GetOrCreate("price").Add(50, "d2");
    numeric_indices.GetOrCreate("price").Add(200, "d3");
    numeric_indices.GetOrCreate("price").Add(300, "d4");
  }

  std::vector<std::string> Eval(const std::string& query, const QueryOptions& options = {},
                                const std::string& expected_error = "") {
    SCOPED_TRACE(query);
    ParsedQuery parsed;
    std::string error;
    if (!ParseQuery(query, parsed, error, options)) {
      ADD_FAILURE() << error;
      return {};
    }
    auto ids = EvaluateQuery(parsed.root, spec, doc_store, tag_indices, numeric_indices, text_indices, geo_indices,
                             error, options, nullptr, nullptr, nullptr, synonyms.Size() ? &synonyms : nullptr);
    EXPECT_EQ(error, expected_error);
    return ids;
  }

  void CheckQuery(const std::string& query, const std::vector<std::string>& expected, const QueryOptions& options = {},
                  const std::string& expected_error = "") {
    SCOPED_TRACE(query);
    EXPECT_EQ(Eval(query, options, expected_error), expected);
  }

  void AddTextFields(double title_weight = 1.0) {
    AddField("title", FieldType::kText).weight = title_weight;
    AddField("body", FieldType::kText);
    auto& title = text_indices.GetOrCreate("title");
    title.Add("d3", "blue red");
    title.Add("d1", "red");
    title.Add("d2", "red blue");
    text_indices.GetOrCreate("body").Add("d1", "blue");
  }
};

class QueryTermStatsTest : public QueryEvalTest {
 protected:
  void CheckStats(const std::string& query, const std::vector<LocalFieldBm25Stats>& expected,
                  const QueryOptions& options = {}) {
    SCOPED_TRACE(query);
    ParsedQuery parsed;
    std::string error;
    ASSERT_TRUE(ParseQuery(query, parsed, error, options)) << error;
    auto actual = CollectQueryTermStats(parsed.root, spec, text_indices, options, &synonyms);
    ASSERT_EQ(actual.size(), expected.size());
    for (size_t i = 0; i < expected.size(); ++i) {
      EXPECT_EQ(actual[i].field_name, expected[i].field_name);
      EXPECT_EQ(actual[i].live_docs, expected[i].live_docs);
      EXPECT_EQ(actual[i].total_doc_len, expected[i].total_doc_len);
      EXPECT_EQ(actual[i].term_df, expected[i].term_df);
    }
  }
};

TEST_F(QueryTermStatsTest, ScopedTermsAndEmptyShards) {
  AddTextFields();
  AddField("empty", FieldType::kText);
  text_indices.GetOrCreate("body").Add("d2", "red red");
  QueryOptions options;
  options.infields = {"title", "empty", "price"};
  // Explicit fields override INFIELDS. Negated and optional leaves also contribute to DFS.
  CheckStats("blue | (-@body:red ~red @price:[50 100])",
             {{"body", 2, 3, {{"red", 1}}}, {"empty", 0, 0, {}}, {"title", 3, 5, {{"blue", 2}, {"red", 3}}}}, options);
  CheckStats("@body:missing", {{"body", 2, 3, {}}});
  CheckStats("@category:{shoes} | @price:[50 100]", {});
  CheckStats("@price:red @unknown:blue", {});
}

TEST_F(QueryTermStatsTest, WildcardsAndFuzzyExpandIndependently) {
  AddField("title", FieldType::kText);
  auto& title = text_indices.GetOrCreate("title");
  title.Add("d1", "red reed green blue");
  title.Add("d2", "red yellow");
  synonyms.Update("color", {"red", "yellow"});
  QueryOptions options;
  options.max_expansions = 1;
  CheckStats("@title:re*", {{"title", 2, 6, {{"red", 2}}}}, options);
  CheckStats("@title:%re*%", {{"title", 2, 6, {{"red", 2}, {"reed", 1}}}});
  CheckStats("@title:*ue", {{"title", 2, 6, {{"blue", 1}}}});
  CheckStats("@title:*ee*", {{"title", 2, 6, {{"green", 1}, {"reed", 1}}}});
  CheckStats("@title:%red%", {{"title", 2, 6, {{"red", 2}, {"reed", 1}}}});
}

TEST_F(QueryTermStatsTest, OnlyPlainTermsExpandSynonymsStemsAndPhonetics) {
  auto& field = AddField("name", FieldType::kText);
  field.phonetic = "dm:en";
  auto& names = text_indices.GetOrCreate("name");
  names.Add("d1", "john jon runners", true);
  names.Add("d2", "jon runner", true);
  synonyms.Update("names", {"john", "runner"});
  CheckStats("@name:john", {{"name", 2, 5, {{"john", 1}, {"jon", 2}, {"runner", 1}, {"runners", 1}}}});
  CheckStats(R"(@name:"john runner")", {{"name", 2, 5, {{"john", 1}, {"runner", 1}}}});
  field.nostem = true;
  CheckStats("@name:john", {{"name", 2, 5, {{"john", 1}, {"jon", 2}, {"runner", 1}}}});
  QueryOptions options;
  options.stem = false;
  CheckStats("@name:john", {{"name", 2, 5, {{"john", 1}}}}, options);
}

class ScoredQueryTest : public QueryEvalTest {
 protected:
  void SetUp() override {
    QueryEvalTest::SetUp();
    AddTextFields(3.0);
    text_indices.GetOrCreate("body").Add("d2", "blue red red");
  }

  std::vector<ScoredResult> Scores(const std::string& query, const QueryOptions& options = {},
                                   const std::string& expected_error = "") {
    SCOPED_TRACE(query);
    ParsedQuery parsed;
    std::string error;
    if (!ParseQuery(query, parsed, error, options)) {
      ADD_FAILURE() << error;
      return {};
    }
    auto hits =
        EvaluateQueryScored(parsed.root, spec, doc_store, tag_indices, numeric_indices, text_indices, geo_indices,
                            error, options, nullptr, nullptr, nullptr, synonyms.Size() ? &synonyms : nullptr);
    EXPECT_EQ(error, expected_error);
    return hits;
  }

  static void ExpectScores(const std::vector<ScoredResult>& actual, const std::vector<ScoredResult>& expected) {
    ASSERT_EQ(actual.size(), expected.size());
    for (size_t i = 0; i < expected.size(); ++i) {
      EXPECT_EQ(actual[i].doc_id, expected[i].doc_id);
      EXPECT_NEAR(actual[i].score, expected[i].score, 1e-10) << expected[i].doc_id;
    }
  }
};

TEST_F(ScoredQueryTest, FieldWeightsAndPhraseScope) {
  auto title = Scores("@title:blue");
  auto body = Scores("@body:blue");
  ASSERT_EQ(title.size(), 2u);
  ASSERT_EQ(body.size(), 2u);
  QueryOptions options;
  for (auto scorer : {ScorerType::kBm25, ScorerType::kTfIdf, ScorerType::kTfIdfDocNorm}) {
    options.scorer = scorer;
    ExpectScores(Scores("blue", options), {body[0], {"d2", title[0].score + body[1].score}, title[1]});
  }
  options.scorer = ScorerType::kDismax;
  ExpectScores(Scores("blue", options), {body[0], {"d2", std::max(title[0].score, body[1].score)}, title[1]});
  options.scorer = ScorerType::kDocScore;
  ExpectScores(Scores("blue", options), {{"d1", 1}, {"d2", 2}, {"d3", 1}});

  // Explicit phrases return the raw phrase score, even for DOCSCORE.
  auto raw = text_indices.Get("title")->PhraseSearch({"red", "blue"}, 0, true);
  ASSERT_EQ(raw.size(), 1u);
  ExpectScores(Scores(R"(@title:"red blue")", options), {{"d2", raw.front().score}});
  ExpectScores(Scores(R"("red blue")"), {{"d2", 3 * raw.front().score}});
}

TEST_F(ScoredQueryTest, CandidateAndMatchesRecursiveScoresWithGlobalStats) {
  std::unordered_map<std::string, GlobalBm25Stats> stats{{"title", {100, 4, {{"red", 10}, {"blue", 70}}}},
                                                         {"body", {200, 3, {{"red", 60}, {"blue", 8}}}}};
  QueryOptions opts;
  auto local = Scores("@title:red");
  opts.global_bm25_stats = &stats;
  auto global = Scores("@title:red", opts);
  ASSERT_EQ(global.size(), 3u);
  ASSERT_EQ(local.size(), global.size());
  EXPECT_NE(global.front().score, local.front().score);
  for (auto scorer : {ScorerType::kBm25, ScorerType::kDismax}) {
    opts.scorer = scorer;
    for (auto query :
         {"red blue", "red blue @status:{active} @price:[50 100]",
          "@title:red @body:blue @price:[(49 200] @price:[0 (101]", "red @status:{active} @category:{hat}"}) {
      SCOPED_TRACE(query);
      auto fast = Scores(query, opts);
      ASSERT_FALSE(fast.empty());
      // A nonempty synonym dictionary forces recursive scoring without expanding these terms.
      synonyms.Update("unrelated", {"bronze", "copper"});
      ExpectScores(fast, Scores(query, opts));
      synonyms.Clear();
    }
  }
}

TEST_F(ScoredQueryTest, TagBatchAndPerTermScoresAtMaskBoundary) {
  QueryOptions opts;
  opts.scorer = ScorerType::kDismax;
  auto red = Scores("red", opts);
  auto blue = Scores("blue", opts);
  ASSERT_EQ(red.size(), 3u);
  ASSERT_EQ(blue.size(), 3u);
  for (int n : {63, 64, 65}) {
    std::string prefix = "@status:{active} @price:[50 100]";
    for (int i = 1; i < n; ++i) prefix += " red";
    ExpectScores(Scores(prefix + " blue", opts), {{"d1", 2 + (n - 1) * red[0].score + blue[0].score},
                                                  {"d2", 2 + (n - 1) * red[1].score + blue[1].score}});
    EXPECT_TRUE(Scores(prefix + " cyan", opts).empty());
  }
}

TEST_F(ScoredQueryTest, ProximityAndExpansionKeepDistinctScoreRules) {
  QueryOptions opts;
  opts.infields = {"title"};
  auto red = Scores("red", opts);
  auto blue = Scores("blue", opts);
  ASSERT_EQ(red.size(), 3u);
  ASSERT_EQ(blue.size(), 2u);
  opts.has_slop = true;
  opts.inorder = true;
  ExpectScores(Scores("red blue", opts), {{"d2", red[1].score + blue[0].score}});
  synonyms.Update("color", {"red", "blue"});
  ExpectScores(Scores("red", opts),
               {red[0], {"d2", std::max(red[1].score, blue[0].score)}, {"d3", std::max(red[2].score, blue[1].score)}});
  opts.stem = false;
  ExpectScores(Scores("red", opts), red);
}

TEST_F(ScoredQueryTest, SynonymAndPhoneticHitsCompeteBeforeFieldWeight) {
  auto& field = AddField("name", FieldType::kText);
  field.phonetic = "dm:en";
  field.weight = 2.5;
  auto& names = text_indices.GetOrCreate("name");
  names.Add("d1", "john jon jack", true);
  names.Add("d2", "jon", true);
  names.Add("d3", "jack", true);
  synonyms.Update("names", {"john", "jack"});
  auto john = names.Search({"john"});
  auto jack = names.Search({"jack"});
  auto phonetic = names.PhoneticSearch("john");
  ASSERT_EQ(phonetic.size(), 2u);
  std::unordered_map<std::string, double> best;
  for (const auto* hits : {&john, &jack, &phonetic}) {
    for (const auto& hit : *hits) best[hit.doc_id] = std::max(best[hit.doc_id], hit.score);
  }
  ASSERT_EQ(best.size(), 3u);
  ExpectScores(Scores("@name:john"),
               {{"d1", 2.5 * best.at("d1")}, {"d2", 2.5 * best.at("d2")}, {"d3", 2.5 * best.at("d3")}});
}

TEST_F(ScoredQueryTest, BooleanFiltersOptionalAndExpiry) {
  doc_store.SetExpireAtMs("d3", 1);
  ExpectScores(Scores("@category:{shoes} | @status:{active}"), {{"d1", 2}, {"d2", 1}, {"d4", 1}});
  ExpectScores(Scores("-@category:{hat}"), {{"d1", 1}, {"d4", 1}});
  ExpectScores(Scores("~@category:{hat}"), {{"d1", 0}, {"d2", 1}, {"d4", 0}});
  ExpectScores(Scores("red @status:{inactive}"), {});
}

TEST_F(ScoredQueryTest, FilterShortCircuitAndErrors) {
  EXPECT_TRUE(Scores("@price:red", {}, "ERR field is not a TEXT field").empty());
  EXPECT_TRUE(Scores("red @category:[0 1] @price:{x}", {}, "ERR field is not a TAG field").empty());
  EXPECT_TRUE(Scores("red @status:{none} @unknown:[0 1]", {}, "ERR query field not in schema").empty());
  // Scoped text bypasses the TAG batch. The empty TAG stops evaluation before the invalid range.
  EXPECT_TRUE(Scores("@title:red @status:{none} @unknown:[0 1]").empty());
  QueryOptions expired;
  expired.deadline_ms = 1;
  EXPECT_TRUE(Scores("red blue", expired, "ERR query timeout").empty());
}

TEST_F(QueryEvalTest, MatchAll) {
  auto r = Eval("*");
  EXPECT_EQ(r.size(), 4u);
}

TEST_F(QueryEvalTest, SingleTag) {
  auto r = Eval("@category:{shoes}");
  ASSERT_EQ(r.size(), 2u);
  EXPECT_EQ(r[0], "d1");
  EXPECT_EQ(r[1], "d3");
}

TEST_F(QueryEvalTest, SingleNumeric) {
  auto r = Eval("@price:[50 150]");
  ASSERT_EQ(r.size(), 2u);
  EXPECT_EQ(r[0], "d1");
  EXPECT_EQ(r[1], "d2");
}

TEST_F(QueryEvalTest, AndTagTag) {
  auto r = Eval("@category:{shoes} @status:{active}");
  ASSERT_EQ(r.size(), 1u);
  EXPECT_EQ(r[0], "d1");
}

TEST_F(QueryEvalTest, AndTagNumeric) {
  auto r = Eval("@status:{active} @price:[0 100]");
  ASSERT_EQ(r.size(), 2u);
  EXPECT_EQ(r[0], "d1");
  EXPECT_EQ(r[1], "d2");
}

TEST_F(QueryEvalTest, OrTags) {
  auto r = Eval("@category:{shoes} | @category:{boots}");
  ASSERT_EQ(r.size(), 3u);
}

TEST_F(QueryEvalTest, NotTag) {
  auto r = Eval("-@category:{shoes}");
  ASSERT_EQ(r.size(), 2u);
  EXPECT_EQ(r[0], "d2");
  EXPECT_EQ(r[1], "d4");
}

TEST_F(QueryEvalTest, GroupedOrAndNumeric) {
  // (@category:{shoes} | @category:{boots}) @price:[100 300]
  auto r = Eval("(@category:{shoes} | @category:{boots}) @price:[100 300]");
  ASSERT_EQ(r.size(), 3u);
}

TEST_F(QueryEvalTest, NotAndAnd) {
  // -@status:{inactive} @price:[0 200]
  auto r = Eval("-@status:{inactive} @price:[0 200]");
  ASSERT_EQ(r.size(), 2u);
  EXPECT_EQ(r[0], "d1");
  EXPECT_EQ(r[1], "d2");
}

TEST_F(QueryEvalTest, EmptyResult) {
  auto r = Eval("@category:{nonexistent}");
  EXPECT_TRUE(r.empty());
}

TEST_F(QueryEvalTest, Dialect1NegatesFollowingAndClause) {
  QueryOptions q1;
  q1.dialect = 1;
  ParsedQuery pq;
  std::string err;
  ASSERT_TRUE(ParseQuery("-@status:{inactive} @price:[0 200]", pq, err, q1));
  EXPECT_EQ(pq.root.type, QueryNode::Type::kNot);
  ASSERT_EQ(pq.root.children.size(), 1u);
  EXPECT_EQ(pq.root.children[0].type, QueryNode::Type::kAnd);
}

TEST_F(QueryEvalTest, AndSeedAndProximityRespectFieldScope) {
  AddTextFields();
  QueryOptions options;
  CheckQuery("red blue", {"d1", "d2", "d3"});
  options.infields = {"title"};
  CheckQuery("red blue", {"d2", "d3"}, options);
  CheckQuery("red @body:blue", {"d1"}, options);
  options.has_slop = true;
  options.inorder = true;
  CheckQuery("red blue", {"d2"}, options);
  options.infields.clear();
  CheckQuery("red blue", {"d2"}, options);
}

TEST_F(QueryEvalTest, SynonymsRequireExpansionBeforeIntersectingTerms) {
  AddTextFields();
  synonyms.Update("color", {"crimson", "red"});
  QueryOptions options;
  options.infields = {"title"};
  CheckQuery("crimson blue", {"d2", "d3"}, options);
  CheckQuery("crimson @status:{active}", {"d1", "d2"}, options);
  options.stem = false;
  CheckQuery("crimson blue", {}, options);
  CheckQuery("crimson @status:{active}", {}, options);
}

TEST_F(QueryEvalTest, NumericFilterAndCrossFieldTermsAtMaskBoundary) {
  AddTextFields();
  // The last term can occur in another field, or be missing entirely.
  for (int count : {63, 64, 65}) {
    std::string prefix = "@price:[(50 200]";
    for (int i = 1; i < count; ++i) prefix += " red";
    CheckQuery(prefix + " blue", {"d1", "d3"});
    CheckQuery(prefix + " cyan", {});
  }
}

TEST_F(QueryEvalTest, FilterOrderAndExpiryControlShortCircuit) {
  AddTextFields();
  const std::string missing = "ERR query field not in schema";
  CheckQuery("red @status:{inactive} @unknown:{x}", {}, {}, missing);
  doc_store.SetExpireAtMs("d3", 1);
  CheckQuery("red @status:{inactive} @unknown:{x}", {});
  CheckQuery("red @unknown:{x} @status:{inactive}", {}, {}, missing);
  CheckQuery("red @category:{shoes}", {"d1"});
  CheckQuery("-@category:{shoes} | @status:{inactive}", {"d2", "d4"});
}

TEST_F(QueryEvalTest, NumericPushdownKeepsEndpointAndValidationOrder) {
  for (const auto& q : {"@category:{shoes} @price:[(100 200]", "@price:[(100 200] @category:{shoes}",
                        "@price:[(100 200] (@category:{shoes}|@category:{hat})"}) {
    CheckQuery(q, {"d3"});
  }
  // A TAG/NUMERIC pair validates TAG first regardless of operand order.
  CheckQuery("@category:[0 1] @price:{x}", {}, {}, "ERR field is not a TAG field");
  CheckQuery("@price:{x} @category:[0 1]", {}, {}, "ERR field is not a TAG field");
  CheckQuery("(@unknown:{x}|@status:{active}) @category:[0 1]", {}, {}, "ERR field is not a NUMERIC field");
}

TEST_F(QueryEvalTest, FirstVectorRangeOwnsDistancesEvenWithNoHits) {
  auto& emb = AddField("emb", FieldType::kVector);
  emb.vector_params.dim = 2;
  VectorFieldIndices vectors;
  const float value[] = {1, 0};
  vectors.GetOrCreate("emb", emb.vector_params).Add("d1", value);
  std::unordered_map<std::string, std::string> params{{"q", std::string(sizeof(value), 0)}};
  RangeDistances distances;
  QueryOptions options;
  options.range_distances = &distances;
  ParsedQuery parsed;
  std::string error;
  ASSERT_TRUE(
      ParseQuery("@emb:[VECTOR_RANGE 0.5 $q]=>{$YIELD_DISTANCE_AS: first} | "
                 "@emb:[VECTOR_RANGE 2 $q]=>{$YIELD_DISTANCE_AS: second}",
                 parsed, error, options))
      << error;
  auto ids = EvaluateQuery(parsed.root, spec, doc_store, tag_indices, numeric_indices, text_indices, geo_indices, error,
                           options, nullptr, &params, &vectors);
  ASSERT_TRUE(error.empty()) << error;
  EXPECT_EQ(ids, std::vector<std::string>{"d1"});
  EXPECT_EQ(distances.alias, "first");
  EXPECT_TRUE(distances.values.empty());
}

TEST_F(QueryEvalTest, CooperativeTimeoutAbortsPastDeadline) {
  QueryOptions q;
  q.deadline_ms = 1;  // already in the past (monotonic ms >> 1)
  ParsedQuery pq;
  std::string err;
  ASSERT_TRUE(ParseQuery("@category:{shoes}", pq, err, q));
  std::string eval_err;
  auto r = EvaluateQuery(pq.root, spec, doc_store, tag_indices, numeric_indices,
                         text_indices, geo_indices, eval_err, q);
  EXPECT_TRUE(r.empty());
  EXPECT_EQ(eval_err, "ERR query timeout");
}

TEST(VectorQueryParserTest, KnnEfRuntimeAndAlias) {
  ParsedQuery pq;
  std::string err;
  ASSERT_TRUE(ParseQuery("*=>[KNN 5 @emb $q EF_RUNTIME 100 AS my_dist]", pq, err));
  EXPECT_TRUE(pq.has_knn);
  EXPECT_EQ(pq.knn_k, 5u);
  EXPECT_EQ(pq.knn_field, "emb");
  EXPECT_EQ(pq.knn_param_name, "q");
  EXPECT_EQ(pq.knn_ef_runtime, 100u);
  EXPECT_EQ(pq.knn_score_alias, "my_dist");
}

TEST(VectorQueryParserTest, VectorRangeWithYieldDistanceAlias) {
  ParsedQuery pq;
  std::string err;
  ASSERT_TRUE(ParseQuery("@emb:[VECTOR_RANGE 0.5 $q]=>{$YIELD_DISTANCE_AS: vdist}", pq, err));
  EXPECT_FALSE(pq.has_knn);
  EXPECT_EQ(pq.root.type, QueryNode::Type::kVectorRange);
  EXPECT_EQ(pq.root.field_name, "emb");
  EXPECT_DOUBLE_EQ(pq.root.vec_radius, 0.5);
  EXPECT_EQ(pq.root.vec_param_name, "q");
  EXPECT_EQ(pq.root.vec_score_alias, "vdist");
}

TEST(QueryParserTest, ScopedTextSharesPhraseAndTermExpansionWithoutOverridingInnerFields) {
  std::unordered_map<std::string, std::string> params{{"words", "hel* ~%%*World*%%"}};
  QueryOptions opts;
  opts.params = &params;
  for (const std::string prefix : {"", "@title:"}) {
    SCOPED_TRACE(prefix);
    ParsedQuery pq;
    std::string err;
    ASSERT_TRUE(ParseQuery(prefix + R"(("the sky" | $words | @other:moon | @kind:{night}))", pq, err, opts)) << err;
    const auto& root = pq.root;
    ASSERT_EQ(root.type, QueryNode::Type::kOr);
    ASSERT_EQ(root.children.size(), 2u);
    EXPECT_EQ(root.children[1].type, QueryNode::Type::kTagMatch);
    EXPECT_EQ(root.children[1].field_name, "kind");
    const auto& group = root.children[0];
    ASSERT_EQ(group.children.size(), 2u);
    EXPECT_EQ(group.children[1].field_name, "other");
    const auto& inner = group.children[0];
    ASSERT_EQ(inner.children.size(), 2u);
    const std::string field = prefix.empty() ? "" : "title";
    EXPECT_TRUE(inner.children[0].is_phrase);
    EXPECT_EQ(inner.children[0].field_name, field);
    EXPECT_EQ(inner.children[0].text_terms, (std::vector<std::string>{"the", "sky"}));
    const auto& words = inner.children[1];
    ASSERT_EQ(words.type, QueryNode::Type::kAnd);
    ASSERT_EQ(words.children.size(), 2u);
    for (const auto& word : words.children) {
      EXPECT_EQ(word.field_name, field);
      ASSERT_EQ(word.text_term_mods.size(), 1u);
    }
    EXPECT_TRUE(words.children[0].text_term_mods[0].is_prefix);
    EXPECT_EQ(words.children[1].text_terms, (std::vector<std::string>{"world"}));
    const auto& modifier = words.children[1].text_term_mods[0];
    EXPECT_EQ(modifier.fuzzy_dist, 2);
    EXPECT_TRUE(modifier.is_optional);
    EXPECT_TRUE(modifier.is_infix);
  }
}

TEST(QueryParserTest, TextBoundariesDistinguishMatchAllFromWildcards) {
  ParsedQuery pq;
  std::string err;
  ASSERT_TRUE(ParseQuery("(*|*tail)\t@title:head*", pq, err)) << err;
  ASSERT_EQ(pq.root.children.size(), 2u);
  const auto& alternatives = pq.root.children[0];
  ASSERT_EQ(alternatives.children.size(), 2u);
  EXPECT_EQ(alternatives.children[0].type, QueryNode::Type::kMatchAll);
  ASSERT_EQ(alternatives.children[1].text_term_mods.size(), 1u);
  EXPECT_TRUE(alternatives.children[1].text_term_mods[0].is_suffix);
  ASSERT_EQ(pq.root.children[1].text_term_mods.size(), 1u);
  EXPECT_TRUE(pq.root.children[1].text_term_mods[0].is_prefix);

  for (const auto* prefix : {"*", "word", "@title:word"}) {
    ParsedQuery invalid;
    EXPECT_FALSE(ParseQuery(std::string(prefix) + '\0' + "extra", invalid, err));
    EXPECT_EQ(err, "ERR syntax error: unexpected input after query");
  }
}

TEST(QueryParserTest, FieldDelimitersKeepTagWhitespaceAndResolveOnlyParameterTokens) {
  std::unordered_map<std::string, std::string> params{{"tag", "one|two"}, {"lo", "10"}, {"hi", "+inf"}};
  QueryOptions opts;
  opts.params = &params;
  ParsedQuery pq;
  std::string err;
  ASSERT_TRUE(ParseQuery("@kind:{ a |b{c}| \t$tag |red\\,blue} @price:[ ($lo  $hi ]", pq, err, opts)) << err;
  ASSERT_EQ(pq.root.type, QueryNode::Type::kAnd);
  ASSERT_EQ(pq.root.children.size(), 2u);
  EXPECT_EQ(pq.root.children[0].tag_values, (std::vector<std::string>{" a ", "b{c}", "one|two", "red\\,blue"}));
  const auto& price = pq.root.children[1];
  EXPECT_EQ(price.type, QueryNode::Type::kNumericRange);
  EXPECT_EQ(price.field_name, "price");
  EXPECT_EQ(price.range_min, 10);
  EXPECT_TRUE(price.min_exclusive);
  EXPECT_EQ(price.range_max, std::numeric_limits<double>::infinity());
  EXPECT_FALSE(price.max_exclusive);
}

TEST(QueryParserTest, RangeArityChoosesGeoOrDeferredShapeAndVectorParameters) {
  std::unordered_map<std::string, std::string> params{{"r", "3.5"}, {"unit", "km"}};
  QueryOptions opts;
  opts.params = &params;
  std::string err;
  ParsedQuery pq;
  ASSERT_TRUE(ParseQuery("@loc:[-1 2 $r $unit] | @region:[InTeRsEcTs $polygon]", pq, err, opts)) << err;
  ASSERT_EQ(pq.root.children.size(), 2u);
  const auto& geo = pq.root.children[0];
  EXPECT_EQ(geo.type, QueryNode::Type::kGeoFilter);
  EXPECT_EQ(geo.geo_lon, -1);
  EXPECT_EQ(geo.geo_lat, 2);
  EXPECT_EQ(geo.geo_radius, 3.5);
  EXPECT_EQ(geo.geo_unit, GeoUnit::kKm);
  const auto& shape = pq.root.children[1];
  EXPECT_EQ(shape.type, QueryNode::Type::kGeoShapeQuery);
  EXPECT_EQ(shape.geoshape_op, GeoShapeOp::kIntersects);
  EXPECT_EQ(shape.geoshape_param_name, "polygon");

  for (const auto& [attr, alias] : std::vector<std::pair<std::string, std::string>>{
           {"", ""}, {" => {unknown: {nested}}", ""}, {"\t=>\t{ $yield_distance_as : distance }", "distance"}}) {
    ParsedQuery query;
    ASSERT_TRUE(ParseQuery("@emb:[Vector_Range $r $q]" + attr + " @tag:{x}=>[KNN 2 @v $k]", query, err, opts)) << err;
    EXPECT_TRUE(query.has_knn);
    EXPECT_EQ(query.knn_field, "v");
    ASSERT_EQ(query.root.children.size(), 2u);
    const auto& vec = query.root.children[0];
    EXPECT_EQ(vec.type, QueryNode::Type::kVectorRange);
    EXPECT_EQ(vec.vec_radius, 3.5);
    EXPECT_EQ(vec.vec_param_name, "q");
    EXPECT_EQ(vec.vec_score_alias, alias);
    EXPECT_EQ(query.root.children[1].field_name, "tag");
  }
}

TEST(QueryParserTest, FieldErrorsKeepSyntaxAndParameterPrecedence) {
  const std::string syntax = "ERR syntax error: ";
  const std::string missing = "ERR query param not found";
  const std::string arity = syntax + "expected numeric range [min max] or geo filter [lon lat radius unit]";
  for (const auto& [query, expected] : std::vector<std::pair<std::string, std::string>>{
           {"@field", syntax + "expected : after field name"},
           {"@:", syntax + "empty field name"},
           {"@t:", syntax + "unexpected end after :"},
           {"@t: foo", syntax + "expected {, [, or text term after field:"},
           {"@t:( )", syntax + "empty text query"},
           {"()", syntax + "expected @, *, (, or term"},
           {"@t:(foo", syntax + "expected closing )"},
           {"@t:\"foo", syntax + "unclosed quote"},
           {"@t:\"\"", syntax + "empty phrase"},
           {"@t:{$missing|", syntax + "expected closing }"},
           {"@t:{$missing|}", syntax + "trailing | in tag value list"},
           {"@t:{a||b}", syntax + "empty tag value in OR list"},
           {"@n:[$missing 2", syntax + "expected closing ]"},
           {"@n:[]", syntax + "empty range expression"},
           {"@n:[  ]", arity},
           {"@n:[1\t2]", arity},
           {"@n:[bad ($missing]", missing},
           {"@n:[WITHIN literal]", syntax + "invalid numeric min value"},
           {"@n:[0 nope]", syntax + "invalid numeric max value"},
           {"@n:[bad 1 2 $missing]", missing},
           {"@n:[1 2 -1 km]", syntax + "expected [lon lat radius m|km|mi|ft]"},
           {"@n:[1 2 3 km $missing]", arity},
           {"@v:[VECTOR_RANGE -1 literal]", arity},
           {"@v:[VECTOR_RANGE -1 $q]", syntax + "VECTOR_RANGE radius must be a non-negative number"},
           {"@v:[VECTOR_RANGE 1 $q] => {bad", syntax + "unexpected input after query"}}) {
    SCOPED_TRACE(query);
    ParsedQuery pq;
    std::string err;
    EXPECT_FALSE(ParseQuery(query, pq, err));
    EXPECT_EQ(err, expected);
  }
}

TEST(QueryParserTest, FieldGroupsAndWordExpansionShareDepthAndJoinLimits) {
  std::string nested = "orange";
  for (int i = 0; i < 63; ++i) nested = "@f:(" + nested + ")";
  std::string err;
  ParsedQuery ok, too_deep;
  ASSERT_TRUE(ParseQuery(nested, ok, err)) << err;
  EXPECT_FALSE(ParseQuery("(" + nested + ")", too_deep, err));
  EXPECT_EQ(err, "ERR query exceeds maximum nesting depth");

  std::unordered_map<std::string, std::string> params{{"terms", "red"}};
  for (int i = 1; i < 127; ++i) params["terms"] += " red";
  QueryOptions opts;
  opts.params = &params;
  for (const auto* query : {"@f:$terms | blue", "@f:($terms | blue)"}) {
    ParsedQuery accepted, rejected;
    ASSERT_TRUE(ParseQuery(query, accepted, err, opts)) << err;
    EXPECT_FALSE(ParseQuery(std::string(query) + " green", rejected, err, opts));
    EXPECT_EQ(err, "ERR query exceeds maximum of 128 terms");
  }
}

TEST(SecurityParserTest, BoundFlatChains) {
  for (const auto* separator : {" ", "|"}) {
    ParsedQuery pq;
    std::string err;
    std::string q = "term";
    for (int i = 1; i < 128; ++i) q += std::string(separator) + "term";
    EXPECT_TRUE(ParseQuery(q, pq, err)) << err;
    ParsedQuery rejected;
    EXPECT_FALSE(ParseQuery(q + separator + "term", rejected, err));
    EXPECT_NE(err.find("128 terms"), std::string::npos);
  }
}

TEST(SecurityParserTest, DeepParenNestingRejected) {
  std::string q(200, '(');
  q += "hello";
  q += std::string(200, ')');
  ParsedQuery pq;
  std::string err;
  EXPECT_FALSE(ParseQuery(q, pq, err));
  EXPECT_NE(err.find("depth"), std::string::npos);
}

TEST(SecurityParserTest, DeepNegationNestingRejected) {
  std::string q(200, '-');
  q += "hello";
  ParsedQuery pq;
  std::string err;
  EXPECT_FALSE(ParseQuery(q, pq, err));
  EXPECT_NE(err.find("depth"), std::string::npos);
}

TEST(QueryParserTest, IsMissingAndIsEmptyParseAndEvaluate) {
  IndexSpec spec;
  spec.name = "idx";
  FieldSpec f1;
  f1.name = "title";
  f1.type = FieldType::kText;
  f1.index_missing = true;
  f1.index_empty = true;
  FieldSpec f2;
  f2.name = "tag";
  f2.type = FieldType::kTag;
  spec.fields = {f1, f2};

  DocumentStore ds;
  ds.Add("d1", {{"title", "hello"}, {"tag", "a"}});
  ds.Add("d2", {{"tag", "b"}});               // title missing
  ds.Add("d3", {{"title", ""}, {"tag", "c"}}); // title empty

  TagFieldIndices tags;
  NumericFieldIndices nums;
  TextFieldIndices texts;
  GeoFieldIndices geos;

  ParsedQuery pq_miss;
  std::string err;
  ASSERT_TRUE(ParseQuery("ismissing(@title)", pq_miss, err));
  EXPECT_EQ(pq_miss.root.type, QueryNode::Type::kIsMissing);
  EXPECT_EQ(pq_miss.root.field_name, "title");
  auto r_miss = EvaluateQuery(pq_miss.root, spec, ds, tags, nums, texts, geos, err);
  EXPECT_TRUE(err.empty());
  ASSERT_EQ(r_miss.size(), 1u);
  EXPECT_EQ(r_miss[0], "d2");

  ParsedQuery pq_empty;
  ASSERT_TRUE(ParseQuery("isempty(@title)", pq_empty, err));
  EXPECT_EQ(pq_empty.root.type, QueryNode::Type::kIsEmpty);
  auto r_empty = EvaluateQuery(pq_empty.root, spec, ds, tags, nums, texts, geos, err);
  EXPECT_TRUE(err.empty());
  ASSERT_EQ(r_empty.size(), 1u);
  EXPECT_EQ(r_empty[0], "d3");

  // Field without INDEXMISSING should return an error
  ParsedQuery pq_bad;
  ASSERT_TRUE(ParseQuery("ismissing(@tag)", pq_bad, err));
  auto r_bad = EvaluateQuery(pq_bad.root, spec, ds, tags, nums, texts, geos, err);
  EXPECT_FALSE(err.empty());
}

TEST(QueryParserTest, FastAndLimitAndScoredTagTextParity) {
  IndexSpec spec;
  spec.name = "fast_and";
  FieldSpec f_title;
  f_title.name = "title";
  f_title.type = FieldType::kText;
  f_title.weight = 2.0;
  FieldSpec f_body;
  f_body.name = "body";
  f_body.type = FieldType::kText;
  FieldSpec f_cat;
  f_cat.name = "cat";
  f_cat.type = FieldType::kTag;
  FieldSpec f_price;
  f_price.name = "price";
  f_price.type = FieldType::kNumeric;
  spec.fields = {f_title, f_body, f_cat, f_price};

  DocumentStore ds;
  TagFieldIndices tags;
  NumericFieldIndices nums;
  TextFieldIndices texts;
  GeoFieldIndices geos;

  // Insert 600 docs spanning multiple 256-entry PostingList pages, then remove/re-add
  // to exercise non-aligned internal doc_ids between TagIndex and TextIndex.
  for (int i = 0; i < 600; i++) {
    std::string id = "d:" + std::to_string(i);
    std::string title = (i % 3 == 0) ? "redis search" : "other topic";
    std::string body = (i % 2 == 0) ? "distributed compression engine" : "plain content";
    std::string cat = (i % 4 == 0) ? "tech" : "news";
    double price = static_cast<double>(i);
    ds.Add(id, {{"title", title}, {"body", body}, {"cat", cat}, {"price", std::to_string(i)}});
    tags.GetOrCreate("cat").Add(cat, id);
    nums.GetOrCreate("price").Add(price, id);
    if (i != 5) texts.GetOrCreate("title").Add(id, title);  // offset title IDs vs tag IDs
    texts.GetOrCreate("body").Add(id, body);
  }
  // Churn a few docs so free_ids_ slot reuse is also exercised.
  for (int i : {12, 24, 300}) {
    std::string id = "d:" + std::to_string(i);
    tags.GetOrCreate("cat").Remove("tech", id);
    texts.GetOrCreate("title").Remove(id);
    texts.GetOrCreate("body").Remove(id);
    nums.GetOrCreate("price").Remove(static_cast<double>(i), id);
    ds.Remove(id);
  }

  QueryOptions qopts;
  std::string err;

  // 1. Multi-term unscoped TEXT + TAG: verify TryEvaluateFastAndLimit matches EvaluateQuery exactly.
  {
    ParsedQuery pq;
    ASSERT_TRUE(ParseQuery("redis compression @cat:{tech}", pq, err, qopts)) << err;
    EXPECT_TRUE(IsFastSyncAndQuery(pq.root, true));
    auto full = EvaluateQuery(pq.root, spec, ds, tags, nums, texts, geos, err, qopts);
    ASSERT_TRUE(err.empty());
    ASSERT_GT(full.size(), 20u);

    std::vector<std::string> fast_all;
    size_t fast_total = 0;
    ASSERT_TRUE(TryEvaluateFastAndLimit(pq.root, spec, ds, tags, nums, texts, qopts, nullptr, 0, 1000, fast_all,
                                        fast_total, err));
    ASSERT_TRUE(err.empty());
    EXPECT_EQ(fast_total, full.size());
    std::sort(fast_all.begin(), fast_all.end());
    EXPECT_EQ(fast_all, full);

    std::vector<std::string> page;
    size_t page_total = 0;
    ASSERT_TRUE(
        TryEvaluateFastAndLimit(pq.root, spec, ds, tags, nums, texts, qopts, nullptr, 5, 10, page, page_total, err));
    EXPECT_EQ(page_total, full.size());
    EXPECT_EQ(page.size(), 10u);

    // Scored BM25 & DISMAX parity: same doc set and positive scores.
    auto scored_bm25 = EvaluateQueryScored(pq.root, spec, ds, tags, nums, texts, geos, err, qopts);
    ASSERT_TRUE(err.empty());
    EXPECT_EQ(scored_bm25.size(), full.size());
    std::vector<std::string> scored_ids;
    for (const auto& sr : scored_bm25) {
      EXPECT_GT(sr.score, 1.0);
      scored_ids.push_back(sr.doc_id);
    }
    std::sort(scored_ids.begin(), scored_ids.end());
    EXPECT_EQ(scored_ids, full);

    QueryOptions dismax_opts = qopts;
    dismax_opts.scorer = ScorerType::kDismax;
    auto scored_dismax = EvaluateQueryScored(pq.root, spec, ds, tags, nums, texts, geos, err, dismax_opts);
    ASSERT_TRUE(err.empty());
    EXPECT_EQ(scored_dismax.size(), full.size());
  }

  // 2. TAG + NUMERIC + TEXT conjunction.
  {
    ParsedQuery pq;
    ASSERT_TRUE(ParseQuery("redis engine @cat:{tech} @price:[100 400]", pq, err, qopts)) << err;
    auto full = EvaluateQuery(pq.root, spec, ds, tags, nums, texts, geos, err, qopts);
    ASSERT_TRUE(err.empty());
    std::vector<std::string> fast_all;
    size_t fast_total = 0;
    ASSERT_TRUE(TryEvaluateFastAndLimit(pq.root, spec, ds, tags, nums, texts, qopts, nullptr, 0, 1000, fast_all,
                                        fast_total, err));
    EXPECT_EQ(fast_total, full.size());
    std::sort(fast_all.begin(), fast_all.end());
    EXPECT_EQ(fast_all, full);
  }

  // 3. Pure multi-term TEXT AND across multiple TEXT fields.
  {
    ParsedQuery pq;
    ASSERT_TRUE(ParseQuery("redis compression", pq, err, qopts)) << err;
    EXPECT_TRUE(IsFastSyncAndQuery(pq.root, false));
    EXPECT_FALSE(IsFastSyncAndQuery(pq.root, true));
    auto full = EvaluateQuery(pq.root, spec, ds, tags, nums, texts, geos, err, qopts);
    ASSERT_TRUE(err.empty());
    std::vector<std::string> fast_all;
    size_t fast_total = 0;
    ASSERT_TRUE(TryEvaluateFastAndLimit(pq.root, spec, ds, tags, nums, texts, qopts, nullptr, 0, 1000, fast_all,
                                        fast_total, err));
    EXPECT_EQ(fast_total, full.size());
    std::sort(fast_all.begin(), fast_all.end());
    EXPECT_EQ(fast_all, full);
  }
}
