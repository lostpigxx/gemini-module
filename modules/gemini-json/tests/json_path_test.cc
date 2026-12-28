#include <gtest/gtest.h>
#include "json_path.h"
#include "json_parse.h"
#include "json_value.h"

#include <string>

static JsonValue* Parse(const char* input) {
  return JsonParse(input).value;
}

static JsonValue* MakeTestDoc() {
  return Parse(R"({
    "store": {
      "book": [
        {"category": "reference", "author": "Nigel", "title": "Sayings", "price": 8.95},
        {"category": "fiction", "author": "Evelyn", "title": "Sword", "price": 12.99},
        {"category": "fiction", "author": "Herman", "title": "Moby", "price": 8.99},
        {"category": "fiction", "author": "Tolkien", "title": "LOTR", "price": 22.99}
      ],
      "bicycle": {"color": "red", "price": 19.95}
    },
    "expensive": 10
  })");
}

// --- Path Parsing ---

TEST(PathParseTest, RootDollar) {
  auto r = ParsePath("$");
  EXPECT_EQ(r.error, nullptr);
  EXPECT_EQ(r.path.segments.size(), 1u);
  EXPECT_EQ(r.path.segments[0].type, PathSegType::kRoot);
  EXPECT_FALSE(r.path.is_legacy);
}

TEST(PathParseTest, RootDot) {
  auto r = ParsePath(".");
  EXPECT_EQ(r.error, nullptr);
  EXPECT_TRUE(r.path.is_legacy);
}

TEST(PathParseTest, EmptyPath) {
  auto r = ParsePath("");
  EXPECT_NE(r.error, nullptr);
}

TEST(PathParseTest, DotKey) {
  auto r = ParsePath("$.store");
  EXPECT_EQ(r.error, nullptr);
  EXPECT_EQ(r.path.segments.size(), 2u);
  EXPECT_EQ(r.path.segments[1].type, PathSegType::kKey);
  EXPECT_EQ(r.path.segments[1].key, "store");
}

TEST(PathParseTest, NestedDotKey) {
  auto r = ParsePath("$.store.book");
  EXPECT_EQ(r.error, nullptr);
  EXPECT_EQ(r.path.segments.size(), 3u);
  EXPECT_EQ(r.path.segments[1].key, "store");
  EXPECT_EQ(r.path.segments[2].key, "book");
}

TEST(PathParseTest, BracketKey) {
  auto r = ParsePath("$[\"store\"]");
  EXPECT_EQ(r.error, nullptr);
  EXPECT_EQ(r.path.segments.size(), 2u);
  EXPECT_EQ(r.path.segments[1].type, PathSegType::kKey);
  EXPECT_EQ(r.path.segments[1].key, "store");
}

TEST(PathParseTest, ArrayIndex) {
  auto r = ParsePath("$.arr[0]");
  EXPECT_EQ(r.error, nullptr);
  EXPECT_EQ(r.path.segments.size(), 3u);
  EXPECT_EQ(r.path.segments[2].type, PathSegType::kIndex);
  EXPECT_EQ(r.path.segments[2].index, 0);
}

TEST(PathParseTest, NegativeIndex) {
  auto r = ParsePath("$.arr[-1]");
  EXPECT_EQ(r.error, nullptr);
  EXPECT_EQ(r.path.segments[2].index, -1);
}

TEST(PathParseTest, Wildcard) {
  auto r = ParsePath("$.store.*");
  EXPECT_EQ(r.error, nullptr);
  EXPECT_EQ(r.path.segments.back().type, PathSegType::kWildcard);
}

TEST(PathParseTest, BracketWildcard) {
  auto r = ParsePath("$.arr[*]");
  EXPECT_EQ(r.error, nullptr);
  EXPECT_EQ(r.path.segments.back().type, PathSegType::kWildcard);
}

TEST(PathParseTest, RecursiveDescent) {
  auto r = ParsePath("$..price");
  EXPECT_EQ(r.error, nullptr);
  EXPECT_GE(r.path.segments.size(), 3u);
  bool found_recursive = false;
  for (auto& seg : r.path.segments) {
    if (seg.type == PathSegType::kRecursive) found_recursive = true;
  }
  EXPECT_TRUE(found_recursive);
}

TEST(PathParseTest, Slice) {
  auto r = ParsePath("$.arr[0:3]");
  EXPECT_EQ(r.error, nullptr);
  auto& seg = r.path.segments.back();
  EXPECT_EQ(seg.type, PathSegType::kSlice);
  EXPECT_EQ(seg.slice.start, 0);
  EXPECT_EQ(seg.slice.stop, 3);
  EXPECT_TRUE(seg.slice.start_set);
  EXPECT_TRUE(seg.slice.stop_set);
}

TEST(PathParseTest, SliceWithStep) {
  auto r = ParsePath("$.arr[0:10:2]");
  EXPECT_EQ(r.error, nullptr);
  EXPECT_EQ(r.path.segments.back().slice.step, 2);
}

TEST(PathParseTest, LegacyPath) {
  auto r = ParsePath(".store.book[0].title");
  EXPECT_EQ(r.error, nullptr);
  EXPECT_TRUE(r.path.is_legacy);
  EXPECT_GE(r.path.segments.size(), 4u);
}

// --- Path Evaluation ---

TEST(PathEvalTest, Root) {
  auto* doc = MakeTestDoc();
  auto pr = ParsePath("$");
  auto matches = EvaluatePath(pr.path, doc);
  EXPECT_EQ(matches.size(), 1u);
  EXPECT_EQ(matches[0].value, doc);
  JsonValue::Destroy(doc);
}

TEST(PathEvalTest, SimpleKey) {
  auto* doc = MakeTestDoc();
  auto pr = ParsePath("$.expensive");
  auto matches = EvaluatePath(pr.path, doc);
  ASSERT_EQ(matches.size(), 1u);
  EXPECT_EQ(matches[0].value->GetInteger(), 10);
  JsonValue::Destroy(doc);
}

TEST(PathEvalTest, NestedKey) {
  auto* doc = MakeTestDoc();
  auto pr = ParsePath("$.store.bicycle.color");
  auto matches = EvaluatePath(pr.path, doc);
  ASSERT_EQ(matches.size(), 1u);
  EXPECT_EQ(matches[0].value->GetString(), "red");
  JsonValue::Destroy(doc);
}

TEST(PathEvalTest, ArrayIndex) {
  auto* doc = MakeTestDoc();
  auto pr = ParsePath("$.store.book[0].author");
  auto matches = EvaluatePath(pr.path, doc);
  ASSERT_EQ(matches.size(), 1u);
  EXPECT_EQ(matches[0].value->GetString(), "Nigel");
  JsonValue::Destroy(doc);
}

TEST(PathEvalTest, NegativeIndex) {
  auto* doc = MakeTestDoc();
  auto pr = ParsePath("$.store.book[-1].author");
  auto matches = EvaluatePath(pr.path, doc);
  ASSERT_EQ(matches.size(), 1u);
  EXPECT_EQ(matches[0].value->GetString(), "Tolkien");
  JsonValue::Destroy(doc);
}

TEST(PathEvalTest, Wildcard) {
  auto* doc = MakeTestDoc();
  auto pr = ParsePath("$.store.book[*].author");
  auto matches = EvaluatePath(pr.path, doc);
  EXPECT_EQ(matches.size(), 4u);
  EXPECT_EQ(matches[0].value->GetString(), "Nigel");
  EXPECT_EQ(matches[3].value->GetString(), "Tolkien");
  JsonValue::Destroy(doc);
}

TEST(PathEvalTest, RecursiveDescent) {
  auto* doc = MakeTestDoc();
  auto pr = ParsePath("$..price");
  auto matches = EvaluatePath(pr.path, doc);
  EXPECT_EQ(matches.size(), 5u);
  JsonValue::Destroy(doc);
}

TEST(PathEvalTest, Slice) {
  auto* doc = MakeTestDoc();
  auto pr = ParsePath("$.store.book[0:2]");
  auto matches = EvaluatePath(pr.path, doc);
  EXPECT_EQ(matches.size(), 2u);
  JsonValue::Destroy(doc);
}

TEST(PathEvalTest, NonexistentKey) {
  auto* doc = MakeTestDoc();
  auto pr = ParsePath("$.missing");
  auto matches = EvaluatePath(pr.path, doc);
  EXPECT_EQ(matches.size(), 0u);
  JsonValue::Destroy(doc);
}

TEST(PathEvalTest, WildcardOnObject) {
  auto* doc = MakeTestDoc();
  auto pr = ParsePath("$.store.*");
  auto matches = EvaluatePath(pr.path, doc);
  EXPECT_EQ(matches.size(), 2u); // book and bicycle
  JsonValue::Destroy(doc);
}

TEST(PathEvalTest, ParentTracking) {
  auto* doc = MakeTestDoc();
  auto pr = ParsePath("$.store.bicycle.color");
  auto matches = EvaluatePath(pr.path, doc);
  ASSERT_EQ(matches.size(), 1u);
  EXPECT_NE(matches[0].parent, nullptr);
  EXPECT_TRUE(matches[0].parent->IsObject());
  EXPECT_EQ(matches[0].object_key, "color");
  JsonValue::Destroy(doc);
}

TEST(PathEvalTest, ArrayParentTracking) {
  auto* doc = MakeTestDoc();
  auto pr = ParsePath("$.store.book[0]");
  auto matches = EvaluatePath(pr.path, doc);
  ASSERT_EQ(matches.size(), 1u);
  EXPECT_NE(matches[0].parent, nullptr);
  EXPECT_TRUE(matches[0].parent->IsArray());
  EXPECT_EQ(matches[0].array_index, 0);
  JsonValue::Destroy(doc);
}

TEST(PathEvalTest, LegacyPathSingleResult) {
  auto* doc = MakeTestDoc();
  auto pr = ParsePath(".store.book[0].title");
  auto matches = EvaluatePath(pr.path, doc);
  EXPECT_EQ(matches.size(), 1u);
  EXPECT_EQ(matches[0].value->GetString(), "Sayings");
  JsonValue::Destroy(doc);
}

TEST(PathEvalTest, RecursiveWithWildcard) {
  auto* doc = Parse("[1, [2, [3, [4]]]]");
  auto pr = ParsePath("$..[*]");
  auto matches = EvaluatePath(pr.path, doc);
  EXPECT_GE(matches.size(), 4u);
  JsonValue::Destroy(doc);
}

TEST(PathEvalTest, SliceWithNegativeIndices) {
  auto* doc = Parse("[0,1,2,3,4,5]");
  auto pr = ParsePath("$[-3:-1]");
  auto matches = EvaluatePath(pr.path, doc);
  EXPECT_EQ(matches.size(), 2u);
  EXPECT_EQ(matches[0].value->GetInteger(), 3);
  EXPECT_EQ(matches[1].value->GetInteger(), 4);
  JsonValue::Destroy(doc);
}

TEST(PathEvalTest, EmptyResult) {
  auto* doc = Parse("{\"a\": 1}");
  auto pr = ParsePath("$.b");
  auto matches = EvaluatePath(pr.path, doc);
  EXPECT_EQ(matches.size(), 0u);
  JsonValue::Destroy(doc);
}

// --- Union Parsing ---

TEST(PathParseTest, UnionIndices) {
  auto r = ParsePath("$.arr[0,2]");
  EXPECT_EQ(r.error, nullptr);
  auto& seg = r.path.segments.back();
  EXPECT_EQ(seg.type, PathSegType::kUnion);
  ASSERT_EQ(seg.union_params.members.size(), 2u);
  EXPECT_EQ(seg.union_params.members[0].kind, UnionMember::Kind::kIndex);
  EXPECT_EQ(seg.union_params.members[0].index, 0);
  EXPECT_EQ(seg.union_params.members[1].kind, UnionMember::Kind::kIndex);
  EXPECT_EQ(seg.union_params.members[1].index, 2);
}

TEST(PathParseTest, UnionKeys) {
  auto r = ParsePath("$['name','age']");
  EXPECT_EQ(r.error, nullptr);
  auto& seg = r.path.segments.back();
  EXPECT_EQ(seg.type, PathSegType::kUnion);
  ASSERT_EQ(seg.union_params.members.size(), 2u);
  EXPECT_EQ(seg.union_params.members[0].kind, UnionMember::Kind::kKey);
  EXPECT_EQ(seg.union_params.members[0].key, "name");
  EXPECT_EQ(seg.union_params.members[1].key, "age");
}

TEST(PathParseTest, UnionMultipleIndices) {
  auto r = ParsePath("$[0,1,3]");
  EXPECT_EQ(r.error, nullptr);
  EXPECT_EQ(r.path.segments.back().union_params.members.size(), 3u);
}

TEST(PathParseTest, UnionNegativeIndex) {
  auto r = ParsePath("$[0,-1]");
  EXPECT_EQ(r.error, nullptr);
  auto& members = r.path.segments.back().union_params.members;
  ASSERT_EQ(members.size(), 2u);
  EXPECT_EQ(members[1].index, -1);
}

// --- Union Evaluation ---

TEST(PathEvalTest, UnionIndices) {
  auto* doc = Parse("[10,20,30,40,50]");
  auto pr = ParsePath("$[0,2,4]");
  auto matches = EvaluatePath(pr.path, doc);
  ASSERT_EQ(matches.size(), 3u);
  EXPECT_EQ(matches[0].value->GetInteger(), 10);
  EXPECT_EQ(matches[1].value->GetInteger(), 30);
  EXPECT_EQ(matches[2].value->GetInteger(), 50);
  JsonValue::Destroy(doc);
}

TEST(PathEvalTest, UnionKeys) {
  auto* doc = Parse(R"({"a":1,"b":2,"c":3})");
  auto pr = ParsePath("$['a','c']");
  auto matches = EvaluatePath(pr.path, doc);
  ASSERT_EQ(matches.size(), 2u);
  EXPECT_EQ(matches[0].value->GetInteger(), 1);
  EXPECT_EQ(matches[1].value->GetInteger(), 3);
  JsonValue::Destroy(doc);
}

TEST(PathEvalTest, UnionNegativeIndex) {
  auto* doc = Parse("[10,20,30]");
  auto pr = ParsePath("$[0,-1]");
  auto matches = EvaluatePath(pr.path, doc);
  ASSERT_EQ(matches.size(), 2u);
  EXPECT_EQ(matches[0].value->GetInteger(), 10);
  EXPECT_EQ(matches[1].value->GetInteger(), 30);
  JsonValue::Destroy(doc);
}

TEST(PathEvalTest, UnionMissingKey) {
  auto* doc = Parse(R"({"a":1,"b":2})");
  auto pr = ParsePath("$['a','z']");
  auto matches = EvaluatePath(pr.path, doc);
  ASSERT_EQ(matches.size(), 1u);
  EXPECT_EQ(matches[0].value->GetInteger(), 1);
  JsonValue::Destroy(doc);
}

TEST(PathEvalTest, UnionInChain) {
  auto* doc = MakeTestDoc();
  auto pr = ParsePath("$.store.book[0,2].title");
  auto matches = EvaluatePath(pr.path, doc);
  ASSERT_EQ(matches.size(), 2u);
  EXPECT_EQ(matches[0].value->GetString(), "Sayings");
  EXPECT_EQ(matches[1].value->GetString(), "Moby");
  JsonValue::Destroy(doc);
}

// --- Filter Parsing ---

TEST(PathParseTest, FilterExistence) {
  auto r = ParsePath("$.store.book[?(@.isbn)]");
  ASSERT_EQ(r.error, nullptr);
  auto& seg = r.path.segments.back();
  ASSERT_EQ(seg.type, PathSegType::kFilter);
  const auto& node = seg.filter.nodes.at(seg.filter.root);
  ASSERT_EQ(node.lhs.steps.size(), 1u);
  EXPECT_EQ(node.lhs.steps[0].key, "isbn");
  EXPECT_EQ(node.op, FilterOp::kExists);
}

TEST(PathParseTest, FilterEquality) {
  auto r = ParsePath("$.store.book[?(@.category == 'fiction')]");
  ASSERT_EQ(r.error, nullptr);
  auto& seg = r.path.segments.back();
  ASSERT_EQ(seg.type, PathSegType::kFilter);
  const auto& node = seg.filter.nodes.at(seg.filter.root);
  EXPECT_EQ(node.op, FilterOp::kEq);
  EXPECT_EQ(node.rhs.literal.kind, FilterValue::Kind::kString);
  EXPECT_EQ(node.rhs.literal.str_val, "fiction");
}

TEST(PathParseTest, FilterGreaterThan) {
  auto r = ParsePath("$.store.book[?(@.price > 10)]");
  ASSERT_EQ(r.error, nullptr);
  const auto& filter = r.path.segments.back().filter;
  const auto& node = filter.nodes.at(filter.root);
  EXPECT_EQ(node.op, FilterOp::kGt);
  EXPECT_EQ(node.rhs.literal.kind, FilterValue::Kind::kInteger);
  EXPECT_EQ(node.rhs.literal.int_val, 10);
}

TEST(PathParseTest, FilterLessThanEqual) {
  auto r = ParsePath("$.store.book[?(@.price <= 8.99)]");
  ASSERT_EQ(r.error, nullptr);
  const auto& filter = r.path.segments.back().filter;
  const auto& node = filter.nodes.at(filter.root);
  EXPECT_EQ(node.op, FilterOp::kLe);
  EXPECT_EQ(node.rhs.literal.kind, FilterValue::Kind::kNumber);
  EXPECT_DOUBLE_EQ(node.rhs.literal.num_val, 8.99);
}

TEST(PathParseTest, FilterNotEqual) {
  auto r = ParsePath("$.arr[?(@.x != 5)]");
  ASSERT_EQ(r.error, nullptr);
  const auto& filter = r.path.segments.back().filter;
  const auto& node = filter.nodes.at(filter.root);
  EXPECT_EQ(node.op, FilterOp::kNe);
}

TEST(PathParseTest, FilterNestedField) {
  auto r = ParsePath("$[?(@.a.b == 1)]");
  ASSERT_EQ(r.error, nullptr);
  const auto& filter = r.path.segments.back().filter;
  const auto& node = filter.nodes.at(filter.root);
  auto& fp = node.lhs.steps;
  ASSERT_EQ(fp.size(), 2u);
  EXPECT_EQ(fp[0].key, "a");
  EXPECT_EQ(fp[1].key, "b");
}

TEST(PathParseTest, FilterBoolValue) {
  auto r = ParsePath("$[?(@.active == true)]");
  ASSERT_EQ(r.error, nullptr);
  const auto& filter = r.path.segments.back().filter;
  const auto& node = filter.nodes.at(filter.root);
  EXPECT_EQ(node.rhs.literal.kind, FilterValue::Kind::kBool);
  EXPECT_TRUE(node.rhs.literal.bool_val);
}

TEST(PathParseTest, FilterNullValue) {
  auto r = ParsePath("$[?(@.x == null)]");
  ASSERT_EQ(r.error, nullptr);
  const auto& filter = r.path.segments.back().filter;
  const auto& node = filter.nodes.at(filter.root);
  EXPECT_EQ(node.rhs.literal.kind, FilterValue::Kind::kNull);
}

// --- Filter Evaluation ---

TEST(PathEvalTest, FilterExistence) {
  auto* doc = MakeTestDoc();
  auto pr = ParsePath("$.store.book[?(@.category)]");
  auto matches = EvaluatePath(pr.path, doc);
  EXPECT_EQ(matches.size(), 4u);
  JsonValue::Destroy(doc);
}

TEST(PathEvalTest, FilterEqString) {
  auto* doc = MakeTestDoc();
  auto pr = ParsePath("$.store.book[?(@.category == 'fiction')]");
  auto matches = EvaluatePath(pr.path, doc);
  EXPECT_EQ(matches.size(), 3u);
  JsonValue::Destroy(doc);
}

TEST(PathEvalTest, FilterGtNumber) {
  auto* doc = MakeTestDoc();
  auto pr = ParsePath("$.store.book[?(@.price > 10)]");
  auto matches = EvaluatePath(pr.path, doc);
  EXPECT_EQ(matches.size(), 2u);
  JsonValue::Destroy(doc);
}

TEST(PathEvalTest, FilterLeNumber) {
  auto* doc = MakeTestDoc();
  auto pr = ParsePath("$.store.book[?(@.price <= 8.99)]");
  auto matches = EvaluatePath(pr.path, doc);
  EXPECT_EQ(matches.size(), 2u);
  JsonValue::Destroy(doc);
}

TEST(PathEvalTest, FilterNoMatch) {
  auto* doc = MakeTestDoc();
  auto pr = ParsePath("$.store.book[?(@.price > 100)]");
  auto matches = EvaluatePath(pr.path, doc);
  EXPECT_EQ(matches.size(), 0u);
  JsonValue::Destroy(doc);
}

TEST(PathEvalTest, FilterWithRecursive) {
  auto* doc = MakeTestDoc();
  auto pr = ParsePath("$..book[?(@.price < 10)]");
  auto matches = EvaluatePath(pr.path, doc);
  EXPECT_EQ(matches.size(), 2u);
  JsonValue::Destroy(doc);
}

TEST(PathEvalTest, FilterNestedField) {
  auto* doc = Parse(R"([{"a":{"b":1}},{"a":{"b":2}},{"a":{"b":3}}])");
  auto pr = ParsePath("$[?(@.a.b == 2)]");
  auto matches = EvaluatePath(pr.path, doc);
  ASSERT_EQ(matches.size(), 1u);
  JsonValue::Destroy(doc);
}

TEST(PathEvalTest, FilterBoolValue) {
  auto* doc = Parse(R"([{"active":true},{"active":false},{"active":true}])");
  auto pr = ParsePath("$[?(@.active == true)]");
  auto matches = EvaluatePath(pr.path, doc);
  EXPECT_EQ(matches.size(), 2u);
  JsonValue::Destroy(doc);
}

TEST(PathEvalTest, FilterExistencePartial) {
  auto* doc = Parse(R"([{"name":"a","stock":5},{"name":"b"},{"name":"c","stock":0}])");
  auto pr = ParsePath("$[?(@.stock)]");
  auto matches = EvaluatePath(pr.path, doc);
  EXPECT_EQ(matches.size(), 2u);
  JsonValue::Destroy(doc);
}

TEST(PathParseTest, NumberKindsMatchDocumentsEvenWithPaddedFilterLiterals) {
  using Kind = FilterValue::Kind;
  struct Literal {
    const char* digits;
    Kind kind;
  };
  const Literal cases[] = {
      {"-0", Kind::kInteger},
      {"-9223372036854775808", Kind::kInteger},
      {"9223372036854775807", Kind::kInteger},
      {"9223372036854775808", Kind::kUnsigned},
      {"18446744073709551615", Kind::kUnsigned},
      {"18446744073709551616", Kind::kNumber},
      {"-9223372036854775809", Kind::kNumber},
      {"1.25E-2", Kind::kNumber},
  };
  for (const auto& test : cases) {
    SCOPED_TRACE(test.digits);
    const std::string input = test.digits;
    auto* value = Parse(test.digits);
    ASSERT_NE(value, nullptr);
    const auto array = JsonParse("[" + input + "," + input + "]");
    ASSERT_NE(array.value, nullptr);
    EXPECT_EQ(array.value->IsIntArray(), test.kind == Kind::kInteger);
    EXPECT_EQ(array.value->IsDoubleArray(), test.kind == Kind::kNumber);
    std::string padded = input;
    padded.insert(input.front() == '-' ? 1 : 0, 80, '0');
    const auto rejected = JsonParse(padded);
    EXPECT_STREQ(rejected.error, "leading zeros not allowed");
    JsonValue::Destroy(rejected.value);
    for (const auto& text : {input, padded}) {
      auto result = ParsePath("$[?(@ == " + text + ")]");
      ASSERT_EQ(result.error, nullptr);
      const auto& filter = result.path.segments.back().filter;
      const auto& literal = filter.nodes.at(filter.root).rhs.literal;
      EXPECT_EQ(literal.kind, test.kind);
      if (test.kind == Kind::kInteger) {
        EXPECT_TRUE(value->IsInteger() && !value->IsUnsigned());
        EXPECT_EQ(literal.int_val, value->GetInteger());
      } else if (test.kind == Kind::kUnsigned) {
        EXPECT_TRUE(value->IsUnsigned());
        EXPECT_EQ(literal.uint_val, value->GetUnsigned());
      } else {
        EXPECT_EQ(value->Type(), JsonType::kNumber);
        EXPECT_EQ(literal.num_val, value->GetNumber());
      }
    }
    JsonValue::Destroy(array.value);
    JsonValue::Destroy(value);
  }
}

TEST(PathParseTest, FilterNumbersRejectMissingDigitsAndRangeErrors) {
  for (const std::string input : {"-", "12.", "1.2e+", "1e9999", "1e-310"}) {
    SCOPED_TRACE(input);
    EXPECT_STREQ(ParsePath("$[?(@ == " + input + ")]").error, "invalid number in filter");
  }
  // Documents accept a representable subnormal. Filters still reject strtod's ERANGE.
  auto* tiny = Parse("1e-310");
  ASSERT_NE(tiny, nullptr);
  EXPECT_GT(tiny->GetNumber(), 0);
  JsonValue::Destroy(tiny);
}

TEST(PathParseTest, FilterNumberNonNullTerminatedBuffer) {
  // Buffer has trailing digits outside string_view; ParseDouble must not read past end.
  std::string raw = "$[?(@.x == 12)]99999999";
  std::string_view sv(raw.data(), 15);  // "$[?(@.x == 12)]"
  auto r = ParsePath(sv);
  ASSERT_EQ(r.error, nullptr);
  const auto& filter = r.path.segments.back().filter;
  const auto& node = filter.nodes.at(filter.root);
  EXPECT_EQ(node.rhs.literal.kind, FilterValue::Kind::kInteger);
  EXPECT_EQ(node.rhs.literal.int_val, 12);
}

TEST(PathEvalTest, EmptyObjectKeyMatch) {
  auto* doc = Parse(R"({"": 42, "a": 1})");
  auto pr = ParsePath(R"($[""])");
  ASSERT_EQ(pr.error, nullptr);
  auto matches = EvaluatePath(pr.path, doc);
  ASSERT_EQ(matches.size(), 1u);
  EXPECT_TRUE(matches[0].has_object_key);
  EXPECT_EQ(matches[0].object_key, "");
  EXPECT_EQ(matches[0].value->GetInteger(), 42);
  JsonValue::Destroy(doc);
}

// --- Phase 4: Rich Filters, Quoted Punctuation, Mixed Union, Slice, Cache ---

TEST(PathEvalTest, QuotedKeyWithCommaAndColon) {
  auto* doc = Parse(R"({"a,b": 1, "c:d": 2, "e\nf": 3})");
  auto r1 = ParsePath(R"($["a,b"])");
  ASSERT_EQ(r1.error, nullptr);
  auto m1 = EvaluatePath(r1.path, doc);
  ASSERT_EQ(m1.size(), 1u);
  EXPECT_EQ(m1[0].value->GetInteger(), 1);

  auto r2 = ParsePath(R"($["c:d"])");
  ASSERT_EQ(r2.error, nullptr);
  auto m2 = EvaluatePath(r2.path, doc);
  ASSERT_EQ(m2.size(), 1u);
  EXPECT_EQ(m2[0].value->GetInteger(), 2);

  auto r3 = ParsePath(R"($["e\nf"])");
  ASSERT_EQ(r3.error, nullptr);
  auto m3 = EvaluatePath(r3.path, doc);
  ASSERT_EQ(m3.size(), 1u);
  EXPECT_EQ(m3[0].value->GetInteger(), 3);

  JsonValue::Destroy(doc);
}

TEST(PathEvalTest, SliceStepZeroAndNegativeStep) {
  auto* doc = Parse("[0,1,2,3,4]");
  auto r0 = ParsePath("$[0:5:0]");
  ASSERT_EQ(r0.error, nullptr);
  EXPECT_EQ(EvaluatePath(r0.path, doc).size(), 0u);

  auto rrev = ParsePath("$[4:0:-2]");
  ASSERT_EQ(rrev.error, nullptr);
  auto m = EvaluatePath(rrev.path, doc);
  ASSERT_EQ(m.size(), 2u);
  EXPECT_EQ(m[0].value->GetInteger(), 4);
  EXPECT_EQ(m[1].value->GetInteger(), 2);
  JsonValue::Destroy(doc);
}

TEST(PathEvalTest, MixedUnionAndWhitespace) {
  auto* doc = Parse("[10, 20, 30, 40, 50]");
  auto r = ParsePath("$[ 0 , 2:4 , -1 ]");
  ASSERT_EQ(r.error, nullptr);
  auto m = EvaluatePath(r.path, doc);
  ASSERT_EQ(m.size(), 4u);
  EXPECT_EQ(m[0].value->GetInteger(), 10);
  EXPECT_EQ(m[1].value->GetInteger(), 30);
  EXPECT_EQ(m[2].value->GetInteger(), 40);
  EXPECT_EQ(m[3].value->GetInteger(), 50);
  JsonValue::Destroy(doc);
}

TEST(PathEvalTest, FilterCompoundBooleanAndNot) {
  auto* doc = MakeTestDoc();
  auto r1 = ParsePath("$.store.book[?(@.category == 'fiction' && @.price < 15)]");
  ASSERT_EQ(r1.error, nullptr);
  auto m1 = EvaluatePath(r1.path, doc);
  EXPECT_EQ(m1.size(), 2u);

  auto r2 = ParsePath("$.store.book[?(@.category == 'reference' || @.price > 20)]");
  ASSERT_EQ(r2.error, nullptr);
  auto m2 = EvaluatePath(r2.path, doc);
  EXPECT_EQ(m2.size(), 2u);

  auto r3 = ParsePath("$.store.book[?(!(@.category == 'fiction'))]");
  ASSERT_EQ(r3.error, nullptr);
  auto m3 = EvaluatePath(r3.path, doc);
  ASSERT_EQ(m3.size(), 1u);
  EXPECT_EQ(m3[0].value->ObjectGet("title")->GetString(), "Sayings");

  JsonValue::Destroy(doc);
}

TEST(PathEvalTest, FilterSelfScalarAndNestedIndexAndRootRef) {
  auto* arr = Parse("[1, 5, 10, 15, 20]");
  auto r1 = ParsePath("$[?(@ > 5 && @ <= 15)]");
  ASSERT_EQ(r1.error, nullptr);
  auto m1 = EvaluatePath(r1.path, arr);
  ASSERT_EQ(m1.size(), 2u);
  EXPECT_EQ(m1[0].value->GetInteger(), 10);
  EXPECT_EQ(m1[1].value->GetInteger(), 15);
  JsonValue::Destroy(arr);

  auto* doc = Parse(R"({"limit": 12, "items": [{"a": 5, "b": 10, "tags": ["hot"]}, {"a": 15, "b": 10, "tags": ["cold"]}]})");
  auto r2 = ParsePath("$.items[?(@.a < @.b && @.tags[0] == 'hot')]");
  ASSERT_EQ(r2.error, nullptr);
  auto m2 = EvaluatePath(r2.path, doc);
  ASSERT_EQ(m2.size(), 1u);
  EXPECT_EQ(m2[0].value->ObjectGet("a")->GetInteger(), 5);

  auto r3 = ParsePath("$.items[?(@.a > $.limit)]");
  ASSERT_EQ(r3.error, nullptr);
  auto m3 = EvaluatePath(r3.path, doc);
  ASSERT_EQ(m3.size(), 1u);
  EXPECT_EQ(m3[0].value->ObjectGet("a")->GetInteger(), 15);
  JsonValue::Destroy(doc);
}

TEST(PathEvalTest, WildcardExistenceRequiresANonemptyNodeList) {
  auto* doc = Parse(R"([{"a":1},{"":5},{},[null],[],[{"k":false}],0])");
  for (auto path : {"$[?(@.*)]", "$[?(@[*])]", "$[?(count(@.*) > 0)]"}) {
    auto parsed = ParsePath(path);
    ASSERT_EQ(parsed.error, nullptr);
    EXPECT_EQ(EvaluatePath(parsed.path, doc).size(), 4u);
  }
  EXPECT_EQ(EvaluatePath(ParsePath("$[?(@[*].k)]").path, doc).size(), 1u);
  EXPECT_EQ(EvaluatePath(ParsePath("$[?(@[''] == 5)]").path, doc).size(), 1u);
  for (auto path : {"$[?(@.* == 5)]", "$[?(5 == @[*])]", "$[?(@[*] =~ /x/)]", "$[?(length(@.*) == 1)]"}) {
    EXPECT_NE(ParsePath(path).error, nullptr);
  }
  JsonValue::Destroy(doc);
}

TEST(PathEvalTest, RegexAdmissionAndAccounting) {
  size_t count = JsonRegexCount();
  size_t bytes = JsonRegexBytesEstimate();
  EXPECT_NE(ParsePath(R"($[?(@.name =~ /(abc)\1/)])").error, nullptr);
  EXPECT_NE(ParsePath("$[?(match(@.name,'(a{2}){2}'))]").error, nullptr);
  EXPECT_NE(ParsePath("$[?(search(@.name,'a{65}'))]").error, nullptr);
  std::string path = "$[?(@.name =~ /[a-z]{2,4}/)]";
  for (int i = 0; i < 3; ++i) path += "[?(search(@.name,'abc'))]";
  EXPECT_NE(ParsePath(path + "[?(match(@.name,'abc'))]").error, nullptr);
  {
    auto ok = ParsePath(path);
    ASSERT_EQ(ok.error, nullptr);
    EXPECT_EQ(JsonRegexCount(), count + 4);
    EXPECT_GT(JsonRegexBytesEstimate(), bytes);
  }
  EXPECT_EQ(JsonRegexCount(), count);
  EXPECT_EQ(JsonRegexBytesEstimate(), bytes);
}

TEST(PathEvalTest, FilterRegexAndLargeIntPrecision) {
  auto* doc = MakeTestDoc();
  auto r1 = ParsePath("$.store.book[?(@.author =~ /^tolk/i)]");
  ASSERT_EQ(r1.error, nullptr);
  auto m1 = EvaluatePath(r1.path, doc);
  ASSERT_EQ(m1.size(), 1u);
  EXPECT_EQ(m1[0].value->ObjectGet("author")->GetString(), "Tolkien");

  auto r2 = ParsePath("$.store.book[?(@.title =~ '(?i)moby')]");
  ASSERT_EQ(r2.error, nullptr);
  EXPECT_EQ(EvaluatePath(r2.path, doc).size(), 1u);

  auto rbad = ParsePath("$.store.book[?(@.title =~ /[invalid/)]");
  EXPECT_NE(rbad.error, nullptr);
  JsonValue::Destroy(doc);

  auto* bigs = Parse("[9007199254740992, 9007199254740993]");
  auto rbig = ParsePath("$[?(@ == 9007199254740993)]");
  ASSERT_EQ(rbig.error, nullptr);
  auto mbig = EvaluatePath(rbig.path, bigs);
  ASSERT_EQ(mbig.size(), 1u);
  EXPECT_EQ(mbig[0].value->GetInteger(), 9007199254740993LL);
  JsonValue::Destroy(bigs);
}

TEST(PathEvalTest, MultiRecursiveMultiplicityAndLruCache) {
  auto* doc = Parse(R"({"a":{"a":{"b":1},"b":2}})");
  auto r = ParsePath("$..a..b");
  ASSERT_EQ(r.error, nullptr);
  auto m = EvaluatePath(r.path, doc);
  ASSERT_EQ(m.size(), 3u);
  EXPECT_EQ(m[0].value->GetInteger(), 2);
  EXPECT_EQ(m[1].value->GetInteger(), 1);
  EXPECT_EQ(m[2].value->GetInteger(), 1);
  JsonValue::Destroy(doc);

  // Exercise LRU cache beyond 128 entries
  for (int i = 0; i < 200; i++) {
    std::string p = "$.k_" + std::to_string(i);
    const char* err = nullptr;
    const JsonPath* cached = ParsePathCached(p, &err);
    ASSERT_NE(cached, nullptr);
    EXPECT_EQ(err, nullptr);
    EXPECT_TRUE(cached->is_simple);
  }
}

TEST(PathEvalTest, FilterRegexPrecompiledLargeArray) {
  auto* arr = JsonValue::CreateArray();
  for (int i = 0; i < 1000; i++) {
    auto* obj = JsonValue::CreateObject();
    std::string name = (i % 10 == 0) ? ("TargetItem_" + std::to_string(i))
                                     : ("other_" + std::to_string(i));
    obj->ObjectSet("name", 4, JsonValue::CreateString(name.data(), static_cast<uint32_t>(name.size())));
    arr->ArrayAppend(obj);
  }

  const char* err = nullptr;
  const JsonPath* p = ParsePathCached("$[?(@.name =~ /^targetitem_[0-9]+$/i)]", &err);
  ASSERT_NE(p, nullptr);
  EXPECT_EQ(err, nullptr);

  auto m1 = EvaluatePath(*p, arr);
  auto m2 = EvaluatePath(*p, arr);
  EXPECT_EQ(m1.size(), 100u);
  EXPECT_EQ(m2.size(), 100u);

  JsonValue::Destroy(arr);
}

TEST(PathEvalTest, Rfc9535FilterFunctionsLengthCountMatchSearch) {
  auto* doc = Parse(R"([
    {"name": "世界", "tags": ["a", "b", "c"], "meta": {"x": 1, "y": 2}},
    {"name": "hello redis", "tags": ["a"], "meta": {}},
    {"name": "redis", "tags": [], "meta": {"x": 1}}
  ])");
  ASSERT_NE(doc, nullptr);

  // length() on UTF-8 string (2 Unicode scalars), array, object
  auto r_len_str = ParsePath("$[?(length(@.name) == 2)]");
  ASSERT_EQ(r_len_str.error, nullptr);
  EXPECT_EQ(EvaluatePath(r_len_str.path, doc).size(), 1u);

  auto r_len_arr = ParsePath("$[?(length(@.tags) >= 2)]");
  ASSERT_EQ(r_len_arr.error, nullptr);
  EXPECT_EQ(EvaluatePath(r_len_arr.path, doc).size(), 1u);

  auto r_len_obj = ParsePath("$[?(length(@.meta) == 0)]");
  ASSERT_EQ(r_len_obj.error, nullptr);
  EXPECT_EQ(EvaluatePath(r_len_obj.path, doc).size(), 1u);

  // count() with wildcard
  auto r_cnt = ParsePath("$[?(count(@.tags[*]) == 3)]");
  ASSERT_EQ(r_cnt.error, nullptr);
  EXPECT_EQ(EvaluatePath(r_cnt.path, doc).size(), 1u);

  // match() full string vs search() substring
  auto r_match = ParsePath("$[?(match(@.name, 'redis'))]");
  ASSERT_EQ(r_match.error, nullptr);
  EXPECT_EQ(EvaluatePath(r_match.path, doc).size(), 1u);

  auto r_search = ParsePath("$[?(search(@.name, 'redis'))]");
  ASSERT_EQ(r_search.error, nullptr);
  EXPECT_EQ(EvaluatePath(r_search.path, doc).size(), 2u);

  // Combined with && and !
  auto r_combo = ParsePath("$[?(search(@.name, '(?i)REDIS') && !match(@.name, 'redis'))]");
  ASSERT_EQ(r_combo.error, nullptr);
  auto mc = EvaluatePath(r_combo.path, doc);
  ASSERT_EQ(mc.size(), 1u);
  EXPECT_EQ(mc[0].value->ObjectGet("name")->GetString(), "hello redis");

  // Unknown function / invalid args rejected
  EXPECT_NE(ParsePath("$[?(unknown_fn(@.a) == 1)]").error, nullptr);
  EXPECT_NE(ParsePath("$[?(count(123) == 1)]").error, nullptr);
  EXPECT_NE(ParsePath("$[?(match(@.name, 123))]").error, nullptr);

  JsonValue::Destroy(doc);
}

TEST(PathEvalTest, FilterGroupedOrBareAndUnterminatedRegex) {
  auto* doc = Parse(R"([{"a":1,"b":0},{"a":0,"b":2},{"a":0,"b":0}])");
  ASSERT_NE(doc, nullptr);

  // Grouped OR without outer parens (RFC 9535)
  auto r1 = ParsePath("$[?(@.a == 1) || (@.b == 2)]");
  ASSERT_EQ(r1.error, nullptr);
  EXPECT_EQ(EvaluatePath(r1.path, doc).size(), 2u);

  // Bare filter without outer parens
  auto r2 = ParsePath("$[?@.a == 1]");
  ASSERT_EQ(r2.error, nullptr);
  EXPECT_EQ(EvaluatePath(r2.path, doc).size(), 1u);

  // Double negation and missing field comparison
  auto r3 = ParsePath("$[?(!!(@.a == 1))]");
  ASSERT_EQ(r3.error, nullptr);
  EXPECT_EQ(EvaluatePath(r3.path, doc).size(), 1u);

  // RFC 9535: Nothing != 1 is true (because Nothing == 1 is false)
  auto r4 = ParsePath("$[?(@.missing != 1)]");
  ASSERT_EQ(r4.error, nullptr);
  EXPECT_EQ(EvaluatePath(r4.path, doc).size(), 3u);

  // Unterminated regex literal must be rejected
  auto rbad = ParsePath("$[?(@.a =~ /unterminated)]");
  EXPECT_NE(rbad.error, nullptr);

  JsonValue::Destroy(doc);
}

TEST(PathEvalTest, MatchDepthTrackingSimpleAndRecursive) {
  auto* doc = Parse(R"({"a":{"b":[{"c":42}]}})");
  ASSERT_NE(doc, nullptr);

  auto rs = ParsePath("$.a.b[0].c");
  ASSERT_EQ(rs.error, nullptr);
  auto ms = EvaluatePath(rs.path, doc);
  ASSERT_EQ(ms.size(), 1u);
  EXPECT_EQ(ms[0].depth, 4);

  auto rr = ParsePath("$..c");
  ASSERT_EQ(rr.error, nullptr);
  auto mr = EvaluatePath(rr.path, doc);
  ASSERT_EQ(mr.size(), 1u);
  EXPECT_EQ(mr[0].depth, 4);

  JsonValue::Destroy(doc);
}

TEST(PathEvalTest, ExactUint64FilterComparisons) {
  auto* doc = Parse(
      R"([{"id":9223372036854775807,"other":9223372036854775808},)"
      R"({"id":9223372036854775808,"other":9223372036854775808},)"
      R"({"id":9223372036854775809,"other":9223372036854775808},)"
      R"({"id":18446744073709551614,"other":18446744073709551615},)"
      R"({"id":18446744073709551615,"other":18446744073709551615}])");
  ASSERT_NE(doc, nullptr);

  // Exact equality on adjacent uint64 values near 2^63 and 2^64-1
  auto r_eq1 = ParsePath("$[?(@.id == 9223372036854775809)]");
  ASSERT_EQ(r_eq1.error, nullptr);
  auto m_eq1 = EvaluatePath(r_eq1.path, doc);
  ASSERT_EQ(m_eq1.size(), 1u);
  EXPECT_EQ(m_eq1[0].value->ObjectGet("id")->GetUnsigned(), 9223372036854775809ULL);

  auto r_eq2 = ParsePath("$[?(@.id == 18446744073709551615)]");
  ASSERT_EQ(r_eq2.error, nullptr);
  auto m_eq2 = EvaluatePath(r_eq2.path, doc);
  ASSERT_EQ(m_eq2.size(), 1u);
  EXPECT_EQ(m_eq2[0].value->ObjectGet("id")->GetUnsigned(), 18446744073709551615ULL);

  // Ordering across signed INT64_MAX and unsigned 2^63 / 2^63+1
  auto r_gt = ParsePath("$[?(@.id > 9223372036854775808)]");
  ASSERT_EQ(r_gt.error, nullptr);
  EXPECT_EQ(EvaluatePath(r_gt.path, doc).size(), 3u);

  auto r_lt = ParsePath("$[?(@.id < 9223372036854775809)]");
  ASSERT_EQ(r_lt.error, nullptr);
  EXPECT_EQ(EvaluatePath(r_lt.path, doc).size(), 2u);

  // Field-to-field exact uint64 equality
  auto r_f2f = ParsePath("$[?(@.id == @.other)]");
  ASSERT_EQ(r_f2f.error, nullptr);
  EXPECT_EQ(EvaluatePath(r_f2f.path, doc).size(), 2u);

  // Unsigned vs exact double 2^63 (9223372036854775808.0): only 2^63 matches, not 2^63+1
  auto r_dbl = ParsePath("$[?(@.id == 9223372036854775808.0)]");
  ASSERT_EQ(r_dbl.error, nullptr);
  auto m_dbl = EvaluatePath(r_dbl.path, doc);
  ASSERT_EQ(m_dbl.size(), 1u);
  EXPECT_EQ(m_dbl[0].value->ObjectGet("id")->GetUnsigned(), 9223372036854775808ULL);

  // Unsigned vs negative / out-of-range double
  auto r_neg = ParsePath("$[?(@.id > -1.5)]");
  ASSERT_EQ(r_neg.error, nullptr);
  EXPECT_EQ(EvaluatePath(r_neg.path, doc).size(), 5u);

  auto r_big_d = ParsePath("$[?(@.id < 18446744073709551616.0)]");
  ASSERT_EQ(r_big_d.error, nullptr);
  EXPECT_EQ(EvaluatePath(r_big_d.path, doc).size(), 5u);

  JsonValue::Destroy(doc);
}

TEST(PathEvalTest, RegexHandlesEmbeddedNullShortAndLongStrings) {
  auto* arr = JsonValue::CreateArray();
  std::string s_a("a");
  std::string s_nul("a\0b", 3);
  std::string s_b("b");
  std::string s_long_prefix(300, 'x');
  std::string s_long = s_long_prefix + std::string("\0needle", 7);

  arr->ArrayAppend(JsonValue::CreateString(s_a.data(), static_cast<uint32_t>(s_a.size())));
  arr->ArrayAppend(JsonValue::CreateString(s_nul.data(), static_cast<uint32_t>(s_nul.size())));
  arr->ArrayAppend(JsonValue::CreateString(s_b.data(), static_cast<uint32_t>(s_b.size())));
  arr->ArrayAppend(JsonValue::CreateString(s_long.data(), static_cast<uint32_t>(s_long.size())));

  // match(@, "a") must match only "a", NOT "a\0b"
  auto r_m = ParsePath("$[?(match(@, 'a'))]");
  ASSERT_EQ(r_m.error, nullptr);
  auto m_m = EvaluatePath(r_m.path, arr);
  ASSERT_EQ(m_m.size(), 1u);
  EXPECT_EQ(m_m[0].value->GetString(), "a");

  // search(@, "b") must match both "a\0b" and "b"
  auto r_s = ParsePath("$[?(search(@, 'b'))]");
  ASSERT_EQ(r_s.error, nullptr);
  auto m_s = EvaluatePath(r_s.path, arr);
  ASSERT_EQ(m_s.size(), 2u);
  EXPECT_EQ(m_s[0].value->GetString(), s_nul);
  EXPECT_EQ(m_s[1].value->GetString(), "b");

  // =~ /a$/ must match only "a", NOT "a\0b"
  auto r_end = ParsePath("$[?(@ =~ /a$/)]");
  ASSERT_EQ(r_end.error, nullptr);
  auto m_end = EvaluatePath(r_end.path, arr);
  ASSERT_EQ(m_end.size(), 1u);
  EXPECT_EQ(m_end[0].value->GetString(), "a");

  // match(@, "a.b") matches "a\0b" ('.' matches U+0000)
  auto r_dot = ParsePath("$[?(match(@, 'a.b'))]");
  ASSERT_EQ(r_dot.error, nullptr);
  auto m_dot = EvaluatePath(r_dot.path, arr);
  ASSERT_EQ(m_dot.size(), 1u);
  EXPECT_EQ(m_dot[0].value->GetString(), s_nul);

  // Long string (> 256 bytes) with embedded NUL before "needle"
  auto r_long = ParsePath("$[?(search(@, 'needle'))]");
  ASSERT_EQ(r_long.error, nullptr);
  auto m_long = EvaluatePath(r_long.path, arr);
  ASSERT_EQ(m_long.size(), 1u);
  EXPECT_EQ(m_long[0].value->GetString(), s_long);

  auto r_long_re = ParsePath("$[?(@ =~ /^x+.*needle$/)]");
  ASSERT_EQ(r_long_re.error, nullptr);
  EXPECT_EQ(EvaluatePath(r_long_re.path, arr).size(), 1u);

  JsonValue::Destroy(arr);
}

TEST(PathEvalTest, SimplePathChargesEvalBudget) {
  auto* doc = Parse(R"({"a":{"b":{"x":1}}})");
  ASSERT_NE(doc, nullptr);

  auto p_hit = ParsePath("$.a.b.x");
  auto p_miss = ParsePath("$.a.b.none");
  auto p_wild = ParsePath("$.a.b.*");
  ASSERT_EQ(p_hit.error, nullptr);
  ASSERT_EQ(p_miss.error, nullptr);
  ASSERT_EQ(p_wild.error, nullptr);

  // Small budget (steps=1) must exhaust on both hit and miss simple paths
  {
    EvalBudget b;
    b.steps = 1;
    b.read_only = true;
    auto m = EvaluatePath(p_hit.path, doc, b);
    EXPECT_TRUE(m.empty());
    EXPECT_TRUE(b.exhausted);
    EXPECT_EQ(b.steps, 0u);
  }
  {
    EvalBudget b;
    b.steps = 1;
    b.read_only = true;
    auto m = EvaluatePath(p_miss.path, doc, b);
    EXPECT_TRUE(m.empty());
    EXPECT_TRUE(b.exhausted);
    EXPECT_EQ(b.steps, 0u);
  }
  {
    EvalBudget b;
    b.steps = 1;
    b.read_only = true;
    auto m = EvaluatePath(p_wild.path, doc, b);
    EXPECT_TRUE(m.empty());
    EXPECT_TRUE(b.exhausted);
    EXPECT_EQ(b.steps, 0u);
  }

  // Cumulative budget across multiple simple path evaluations
  {
    EvalBudget b;
    b.steps = 10;
    b.read_only = true;
    auto m1 = EvaluatePath(p_hit.path, doc, b);  // 4 segments: $, a, b, x
    EXPECT_EQ(m1.size(), 1u);
    EXPECT_FALSE(b.exhausted);
    EXPECT_EQ(b.steps, 6u);

    auto m2 = EvaluatePath(p_miss.path, doc, b);  // 4 segments: $, a, b, none
    EXPECT_TRUE(m2.empty());
    EXPECT_FALSE(b.exhausted);
    EXPECT_EQ(b.steps, 2u);

    auto m3 = EvaluatePath(p_hit.path, doc, b);  // needs 4 steps, only 2 left
    EXPECT_TRUE(m3.empty());
    EXPECT_TRUE(b.exhausted);
  }

  JsonValue::Destroy(doc);
}

TEST(PathEvalTest, Rfc9535MissingAndNonNumericComparisons) {
  auto* objs = Parse(R"([{},{"a":1},{"a":null},{"a":4}])");
  ASSERT_NE(objs, nullptr);

  auto r_ne = ParsePath("$[?(@.a != 1)]");
  ASSERT_EQ(r_ne.error, nullptr);
  EXPECT_EQ(EvaluatePath(r_ne.path, objs).size(), 3u);  // {}, {"a":null}, {"a":4}

  auto r_mm = ParsePath("$[?(@.a == @.b)]");
  ASSERT_EQ(r_mm.error, nullptr);
  EXPECT_EQ(EvaluatePath(r_mm.path, objs).size(), 1u);  // {} only (Nothing == Nothing, null != Nothing)

  auto r_mn = ParsePath("$[?(@.a == null)]");
  ASSERT_EQ(r_mn.error, nullptr);
  EXPECT_EQ(EvaluatePath(r_mn.path, objs).size(), 1u);  // {"a":null} only

  auto r_le_mm = ParsePath("$[?(@.a <= @.b)]");
  ASSERT_EQ(r_le_mm.error, nullptr);
  EXPECT_EQ(EvaluatePath(r_le_mm.path, objs).size(), 1u);  // {} via Nothing == Nothing

  JsonValue::Destroy(objs);

  auto* prims = Parse(R"([true,false,null,[1,2],{"k":"v"}])");
  ASSERT_NE(prims, nullptr);

  auto r_le = ParsePath("$[?(@ <= @)]");
  ASSERT_EQ(r_le.error, nullptr);
  EXPECT_EQ(EvaluatePath(r_le.path, prims).size(), 5u);

  auto r_ge = ParsePath("$[?(@ >= @)]");
  ASSERT_EQ(r_ge.error, nullptr);
  EXPECT_EQ(EvaluatePath(r_ge.path, prims).size(), 5u);

  auto r_lt = ParsePath("$[?(@ < @)]");
  ASSERT_EQ(r_lt.error, nullptr);
  EXPECT_EQ(EvaluatePath(r_lt.path, prims).size(), 0u);

  auto r_tf = ParsePath("$[?(true <= false)]");
  ASSERT_EQ(r_tf.error, nullptr);
  EXPECT_EQ(EvaluatePath(r_tf.path, prims).size(), 0u);

  JsonValue::Destroy(prims);
}

TEST(PathEvalTest, Depth128LeafAddressableAnd129Rejected) {
  auto make_nested = [](int depth) {
    std::string s(static_cast<size_t>(depth), '[');
    s += "1";
    s.append(static_cast<size_t>(depth), ']');
    return s;
  };
  auto make_path = [](int depth) {
    std::string p = "$";
    for (int i = 0; i < depth; i++) p += "[0]";
    return p;
  };

  for (int d : {127, 128}) {
    auto* doc = Parse(make_nested(d).c_str());
    ASSERT_NE(doc, nullptr);
    auto r = ParsePath(make_path(d));
    ASSERT_EQ(r.error, nullptr) << "depth=" << d;
    auto m = EvaluatePath(r.path, doc);
    ASSERT_EQ(m.size(), 1u) << "depth=" << d;
    EXPECT_EQ(m[0].value->GetInteger(), 1);
    EXPECT_EQ(m[0].depth, d);
    JsonValue::Destroy(doc);
  }

  auto r129 = ParsePath(make_path(129));
  EXPECT_NE(r129.error, nullptr);

  // Double-segment '..a' must not bypass the 128-selector cap either
  std::string rec_over = "$";
  for (int i = 0; i < 65; i++) rec_over += "..a";  // 130 non-root segments
  EXPECT_NE(ParsePath(rec_over).error, nullptr);
}

TEST(PathEvalTest, StandardFunctionsFollowIRegexpWhileTildeKeepsAnchors) {
  auto* arr = Parse(R"(["book","$5","USD","^caret"])");
  ASSERT_NE(arr, nullptr);

  // RFC 9485 I-Regexp: '$' and '^' are ordinary literal characters in search()/match()
  auto r_dollar = ParsePath(R"($[?(search(@, "$"))])");
  ASSERT_EQ(r_dollar.error, nullptr);
  auto m_dollar = EvaluatePath(r_dollar.path, arr);
  ASSERT_EQ(m_dollar.size(), 1u);
  EXPECT_EQ(m_dollar[0].value->GetString(), "$5");

  auto r_caret = ParsePath(R"($[?(search(@, "^"))])");
  ASSERT_EQ(r_caret.error, nullptr);
  auto m_caret = EvaluatePath(r_caret.path, arr);
  ASSERT_EQ(m_caret.size(), 1u);
  EXPECT_EQ(m_caret[0].value->GetString(), "^caret");

  // Extended =~ keeps ERE anchors (^ / $)
  auto r_tilde_end = ParsePath(R"($[?(@ =~ /5$/)])");
  ASSERT_EQ(r_tilde_end.error, nullptr);
  auto m_tilde_end = EvaluatePath(r_tilde_end.path, arr);
  ASSERT_EQ(m_tilde_end.size(), 1u);
  EXPECT_EQ(m_tilde_end[0].value->GetString(), "$5");

  auto r_tilde_start = ParsePath(R"($[?(@ =~ /^USD$/)])");
  ASSERT_EQ(r_tilde_start.error, nullptr);
  auto m_tilde_start = EvaluatePath(r_tilde_start.path, arr);
  ASSERT_EQ(m_tilde_start.size(), 1u);
  EXPECT_EQ(m_tilde_start[0].value->GetString(), "USD");

  JsonValue::Destroy(arr);

  // RFC 9485 Section 5.3: I-Regexp '.' excludes LF (\n) and CR (\r), still matches U+0000
  auto* dots = JsonValue::CreateArray();
  dots->ArrayAppend(JsonValue::CreateString("axb", 3));
  dots->ArrayAppend(JsonValue::CreateString("a\0b", 3));
  dots->ArrayAppend(JsonValue::CreateString("a\nb", 3));
  dots->ArrayAppend(JsonValue::CreateString("a\rb", 3));

  auto r_dot = ParsePath(R"($[?(match(@, "a.b"))])");
  ASSERT_EQ(r_dot.error, nullptr);
  auto m_dot = EvaluatePath(r_dot.path, dots);
  ASSERT_EQ(m_dot.size(), 2u);
  EXPECT_EQ(m_dot[0].value->GetString(), "axb");
  EXPECT_EQ(m_dot[1].value->GetString(), std::string("a\0b", 3));

  JsonValue::Destroy(dots);
}
