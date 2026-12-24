// Mutation fuzzing for gemini-json:
//   - JSON parser & serializer round-trip stability
//   - RFC 9535 & legacy JSONPath parser + evaluator
//   - Binary (encver 2) and Compat text (encver 3) RDB decoders
// Override defaults with JSON_FUZZ_SEED / JSON_FUZZ_ITERS.

#define VALKEYMODULE_API
extern "C" {
#include "valkeymodule.h"
}

#include "gemini_fuzz_env.h"
#include "mock_valkeymodule_io.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <cstdint>
#include <random>
#include <string>
#include <string_view>
#include <vector>

#include "json_parse.h"
#include "json_path.h"
#include "json_serialize.h"
#include "json_type.h"
#include "json_value.h"

namespace {

class JsonFuzzEnv : public ::testing::Environment {
 public:
  void SetUp() override { InstallMockValkeyModuleIO(); }
};
auto* const g_json_fuzz_env [[maybe_unused]] = ::testing::AddGlobalTestEnvironment(new JsonFuzzEnv);

std::string MutateBytes(std::mt19937_64& rng, const std::vector<std::string>& corpus,
                        const std::vector<std::string_view>& tokens, size_t max_len) {
  std::string s = corpus[rng() % corpus.size()];
  int ops = 1 + static_cast<int>(rng() % 5);
  for (int op = 0; op < ops; ++op) {
    switch (rng() % 7) {
      case 0: {  // Bit flip
        if (!s.empty()) {
          size_t idx = rng() % s.size();
          s[idx] ^= static_cast<char>(1u << (rng() % 8));
        }
        break;
      }
      case 1: {  // Truncate
        if (!s.empty()) s.resize(rng() % s.size());
        break;
      }
      case 2: {  // Delete slice
        if (!s.empty()) {
          size_t pos = rng() % s.size();
          size_t del = 1 + (rng() % std::min<size_t>(16, s.size() - pos));
          s.erase(pos, del);
        }
        break;
      }
      case 3: {  // Insert grammar token
        if (!tokens.empty() && s.size() < max_len) {
          size_t pos = s.empty() ? 0 : (rng() % (s.size() + 1));
          std::string_view tok = tokens[rng() % tokens.size()];
          s.insert(pos, tok.data(), tok.size());
        }
        break;
      }
      case 4: {  // Insert random bytes
        if (s.size() < max_len) {
          size_t pos = s.empty() ? 0 : (rng() % (s.size() + 1));
          size_t cnt = 1 + (rng() % 8);
          std::string patch(cnt, '\0');
          for (char& ch : patch) ch = static_cast<char>(rng() & 0xFFu);
          s.insert(pos, patch);
        }
        break;
      }
      case 5: {  // Splice with another corpus entry
        const std::string& other = corpus[rng() % corpus.size()];
        if (!other.empty() && s.size() < max_len) {
          size_t p1 = s.empty() ? 0 : (rng() % (s.size() + 1));
          size_t p2 = rng() % other.size();
          size_t len = 1 + (rng() % std::min<size_t>(32, other.size() - p2));
          s.insert(p1, other.data() + p2, len);
        }
        break;
      }
      case 6: {  // Duplicate substring (stress nesting/length bounds)
        if (!s.empty() && s.size() < max_len / 2) {
          size_t pos = rng() % s.size();
          size_t len = 1 + (rng() % std::min<size_t>(16, s.size() - pos));
          std::string sub = s.substr(pos, len);
          s.insert(pos, sub);
        }
        break;
      }
    }
  }
  if (s.size() > max_len) s.resize(max_len);
  return s;
}

TEST(JsonFuzzTest, JsonParseAndSerializeRoundTrip) {
  uint64_t seed = 0;
  uint64_t iters = 0;
  std::string env_err;
  ASSERT_TRUE(gemini::ReadEnvU64("JSON_FUZZ_SEED", 0x4A534F4E5F504152ULL, seed, env_err)) << env_err;
  ASSERT_TRUE(gemini::ReadEnvU64("JSON_FUZZ_ITERS", 3000, iters, env_err, 1)) << env_err;
  std::mt19937_64 rng(seed);

  const std::vector<std::string> corpus = {
      "null",
      "true",
      "false",
      "0",
      "-0",
      "-9223372036854775808",
      "9223372036854775807",
      "18446744073709551615",
      "18446744073709551616",
      "1e309",
      "-1e-309",
      "3.141592653589793",
      R"("")",
      R"("hello\n\t\r\"\\\/\b\f\u0000\uD83D\uDE00")",
      "[]",
      "[1,2,3,4,5,6,7,8]",
      "[1.5,2.5,3.5,4.5]",
      R"([1, "two", true, null, {"nested": [1, 2.5, false]}])",
      "{}",
      R"({"a":1,"b":"short","long_heap_key_name_123456":true,"d":[null,{"e":-42}]})",
      R"([[[[[[[[[[0]]]]]]]]]])",
  };
  const std::vector<std::string_view> tokens = {
      "{",
      "}",
      "[",
      "]",
      ":",
      ",",
      "\"",
      "\\",
      "\\u0000",
      "\\uD800",
      "\\uDC00",
      "null",
      "true",
      "false",
      "-",
      "e+",
      "99999999999999999999",
      "\x00",
  };

  for (uint64_t i = 0; i < iters; ++i) {
    std::string input = MutateBytes(rng, corpus, tokens, 4096);
    ParseResult pr = JsonParse(input);
    if (!pr.value) {
      EXPECT_NE(pr.error, nullptr);
      continue;
    }

    // Any accepted JSON value must serialize cleanly and preserve value equality across re-parse.
    std::string serialized = JsonSerialize(pr.value);
    ASSERT_FALSE(serialized.empty()) << "seed=" << seed << " iter=" << i;
    ParseResult re = JsonParse(serialized);
    ASSERT_NE(re.value, nullptr) << "re-parse failed seed=" << seed << " iter=" << i << " serialized=" << serialized;
    EXPECT_TRUE(pr.value->DeepEqual(re.value))
        << "round-trip mismatch seed=" << seed << " iter=" << i << " serialized=" << serialized;
    JsonValue::Destroy(re.value);
    JsonValue::Destroy(pr.value);
  }
}

TEST(JsonFuzzTest, JsonPathParseAndEvaluate) {
  uint64_t seed = 0;
  uint64_t iters = 0;
  std::string env_err;
  ASSERT_TRUE(gemini::ReadEnvU64("JSON_FUZZ_SEED", 0x4A534F4E5F504154ULL, seed, env_err)) << env_err;
  ASSERT_TRUE(gemini::ReadEnvU64("JSON_FUZZ_ITERS", 2500, iters, env_err, 1)) << env_err;
  std::mt19937_64 rng(seed);

  ParseResult doc_res = JsonParse(R"({
    "store": {
      "book": [
        {"category": "reference", "author": "Nigel", "price": 8.95, "tags": ["a", "b"], "n": 1},
        {"category": "fiction", "author": "Tolkien", "price": 22.99, "tags": [], "n": 18446744073709551615}
      ],
      "nums": [1, 2, 3, 4, 5],
      "floats": [1.5, 2.5, 3.5],
      "mixed": [null, true, false, -5, 3.14, "hello\u0000world", {"k": "v"}]
    },
    "empty": {},
    "arr": [[1, 2], [3, 4]]
  })");
  ASSERT_NE(doc_res.value, nullptr);

  const std::vector<std::string> corpus = {
      "$",
      ".",
      "$.store.book[*].author",
      "$..price",
      "$..*..author",
      "$.store.nums[0:4:2]",
      "$.store.nums[-3:-1]",
      "$.store.book[0,1,-1]",
      R"($.store.book[?(@.price < 15 && @.category == "reference")])",
      R"($.store.book[?(!(@.price >= 20) || @.n > 0)])",
      R"($.store.book[?match(@.author, "^[A-Z][a-z]+$")])",
      R"($.store.book[?search(@.author, "olk")])",
      R"($.store.book[?length(@.tags) >= 1 && count(@.tags[*]) == 2])",
      R"($.store.book[?(@.author =~ "(?i)nigel")])",
      R"($["store"]["mixed"][0,2:5,'k'])",
      ".store.book[0].price",
  };
  const std::vector<std::string_view> tokens = {
      "$",
      "@",
      "..",
      ".*",
      "[*]",
      "[?(",
      ")]",
      "[",
      "]",
      ":",
      ",",
      "&&",
      "||",
      "!",
      "==",
      "!=",
      "<=",
      ">=",
      "=~",
      "match(",
      "search(",
      "length(",
      "count(",
      "'",
      "\"",
      "\\",
      "(",
      ")",
      "-1",
      "0",
      "999999999999",
  };

  for (uint64_t i = 0; i < iters; ++i) {
    std::string expr = MutateBytes(rng, corpus, tokens, 1024);
    PathParseResult pr = ParsePath(expr);
    if (pr.error != nullptr) continue;

    EvalBudget budget;
    budget.steps = 50000;
    budget.matches = 4096;
    budget.read_only = (i % 2 == 0);
    auto matches = EvaluatePath(pr.path, doc_res.value, budget);
    if (!budget.exhausted && !matches.empty()) {
      std::string out = JsonSerialize(matches[0].value);
      EXPECT_FALSE(out.empty());
    }
  }

  JsonValue::Destroy(doc_res.value);
}

TEST(JsonFuzzTest, RdbLoadRejectsOrSafelyLoadsCorruptStreams) {
  uint64_t seed = 0;
  uint64_t iters = 0;
  std::string env_err;
  ASSERT_TRUE(gemini::ReadEnvU64("JSON_FUZZ_SEED", 0x4A534F4E5F524442ULL, seed, env_err)) << env_err;
  ASSERT_TRUE(gemini::ReadEnvU64("JSON_FUZZ_ITERS", 1500, iters, env_err, 1)) << env_err;
  std::mt19937_64 rng(seed);

  std::vector<std::string> rdb_corpus;
  const char* seed_docs[] = {
      "null",
      "true",
      "-42",
      "18446744073709551615",
      "3.14159",
      R"("short_str")",
      R"("a_much_longer_heap_allocated_string_0123456789")",
      "[1,2,3,4,5]",
      "[1.25,2.5,3.75]",
      R"({"a":1,"b":[true,null,{"c":"nested"}]})",
  };
  for (const char* doc : seed_docs) {
    ParseResult pr = JsonParse(doc);
    ASSERT_NE(pr.value, nullptr);
    for (bool compat : {false, true}) {
      JsonCompatMode = compat;
      MockRdbStream stream;
      RdbSaveJson(stream.IO(), pr.value);
      rdb_corpus.emplace_back(reinterpret_cast<const char*>(stream.buf.data()), stream.buf.size());
    }
    JsonValue::Destroy(pr.value);
  }
  JsonCompatMode = false;

  const std::vector<std::string_view> empty_tokens;
  const int encvers[] = {0, 1, kJsonEncVerBinary, kJsonEncVerCompat, 99};

  for (uint64_t i = 0; i < iters; ++i) {
    std::string mutated = MutateBytes(rng, rdb_corpus, empty_tokens, 2048);
    MockRdbStream stream;
    stream.buf.assign(reinterpret_cast<const uint8_t*>(mutated.data()),
                      reinterpret_cast<const uint8_t*>(mutated.data()) + mutated.size());
    int encver = encvers[rng() % (sizeof(encvers) / sizeof(encvers[0]))];
    void* loaded = RdbLoadJson(stream.IO(), encver);
    if (loaded) {
      auto* v = static_cast<JsonValue*>(loaded);
      std::string out = JsonSerialize(v);
      EXPECT_FALSE(out.empty());
      FreeJson(loaded);
    }
  }
}

}  // namespace
