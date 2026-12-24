// Mutation fuzzing for gemini-search:
//   - Query parser (all dialects, field filters, KNN, VECTOR_RANGE, GEOSHAPE, PARAMS)
//   - Expression parser & evaluator (APPLY / FILTER)
//   - Cluster RPC frame + Bus Hello + all 32 RPC payload decoders
//   - Search RDB AUX decoder (AuxLoadSearch)
// Override defaults with SEARCH_FUZZ_SEED / SEARCH_FUZZ_ITERS.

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
#include <unordered_map>
#include <vector>

#include "cluster_codec.h"
#include "expr_engine.h"
#include "index_spec.h"
#include "query_parser.h"
#include "search_commands.h"
#include "search_internal.h"
#include "search_rdb.h"

namespace {

using namespace gemini_search;

class SearchFuzzEnv : public ::testing::Environment {
 public:
  void SetUp() override { InstallMockValkeyModuleIO(); }
};
auto* const g_search_fuzz_env [[maybe_unused]] = ::testing::AddGlobalTestEnvironment(new SearchFuzzEnv);

template <typename T, bool (*DecodeFn)(std::string_view, T&)>
void FuzzDecodePayload(std::string_view payload) {
  T out;
  (void)DecodeFn(payload, out);
}

std::string MutateBytes(std::mt19937_64& rng, const std::vector<std::string>& corpus,
                        const std::vector<std::string_view>& tokens, size_t max_len) {
  std::string s = corpus[rng() % corpus.size()];
  int ops = 1 + static_cast<int>(rng() % 5);
  for (int op = 0; op < ops; ++op) {
    switch (rng() % 7) {
      case 0:
        if (!s.empty()) s[rng() % s.size()] ^= static_cast<char>(1u << (rng() % 8));
        break;
      case 1:
        if (!s.empty()) s.resize(rng() % s.size());
        break;
      case 2:
        if (!s.empty()) {
          size_t pos = rng() % s.size();
          size_t del = 1 + (rng() % std::min<size_t>(16, s.size() - pos));
          s.erase(pos, del);
        }
        break;
      case 3:
        if (!tokens.empty() && s.size() < max_len) {
          size_t pos = s.empty() ? 0 : (rng() % (s.size() + 1));
          std::string_view tok = tokens[rng() % tokens.size()];
          s.insert(pos, tok.data(), tok.size());
        }
        break;
      case 4:
        if (s.size() < max_len) {
          size_t pos = s.empty() ? 0 : (rng() % (s.size() + 1));
          size_t cnt = 1 + (rng() % 8);
          std::string patch(cnt, '\0');
          for (char& ch : patch) ch = static_cast<char>(rng() & 0xFFu);
          s.insert(pos, patch);
        }
        break;
      case 5: {
        const std::string& other = corpus[rng() % corpus.size()];
        if (!other.empty() && s.size() < max_len) {
          size_t p1 = s.empty() ? 0 : (rng() % (s.size() + 1));
          size_t p2 = rng() % other.size();
          size_t len = 1 + (rng() % std::min<size_t>(32, other.size() - p2));
          s.insert(p1, other.data() + p2, len);
        }
        break;
      }
      case 6:
        if (!s.empty() && s.size() < max_len / 2) {
          size_t pos = rng() % s.size();
          size_t len = 1 + (rng() % std::min<size_t>(16, s.size() - pos));
          std::string sub = s.substr(pos, len);
          s.insert(pos, sub);
        }
        break;
    }
  }
  if (s.size() > max_len) s.resize(max_len);
  return s;
}

TEST(SearchFuzzTest, QueryParserDialectParamsMatrix) {
  const std::unordered_map<std::string, std::string> params = {
      {"q", "hello"},
      {"lo", "10"},
      {"hi", "200"},
      {"blob", std::string(16, '\x01')},
  };

  for (int dialect = 1; dialect <= 4; ++dialect) {
    for (bool with_params : {false, true}) {
      QueryOptions qopts;
      qopts.dialect = dialect;
      if (with_params) qopts.params = &params;

      {
        ParsedQuery parsed;
        std::string err;
        EXPECT_TRUE(ParseQuery("@title:hello @price:[10 200]", parsed, err, qopts))
            << "dialect=" << dialect << " with_params=" << with_params << " err=" << err;
      }
      {
        ParsedQuery parsed;
        std::string err;
        bool ok = ParseQuery("@price:[$lo $hi]", parsed, err, qopts);
        EXPECT_EQ(ok, with_params) << "dialect=" << dialect << " with_params=" << with_params << " err=" << err;
        if (!with_params) {
          EXPECT_FALSE(err.empty());
        }
      }
      {
        ParsedQuery parsed;
        std::string err;
        EXPECT_TRUE(ParseQuery("(*)=>[KNN 10 @vec $blob]", parsed, err, qopts))
            << "dialect=" << dialect << " with_params=" << with_params << " err=" << err;
      }
    }
  }
}

TEST(SearchFuzzTest, QueryParserAcrossDialects) {
  uint64_t seed = 0;
  uint64_t iters = 0;
  std::string env_err;
  ASSERT_TRUE(gemini::ReadEnvU64("SEARCH_FUZZ_SEED", 0x535243485F515259ULL, seed, env_err)) << env_err;
  ASSERT_TRUE(gemini::ReadEnvU64("SEARCH_FUZZ_ITERS", 3000, iters, env_err, 1)) << env_err;
  std::mt19937_64 rng(seed);

  const std::vector<std::string> corpus = {
      "*",
      "hello world",
      "\"exact phrase\" -excluded ~optional",
      "@title:(foo | bar) @price:[10 200]",
      "@price:[(10 +inf] -@price:[-inf 0)",
      "@tags:{electronics | books\\,new | *wild*}",
      "@loc:[-122.4 37.7 10 km]",
      "@shape:[WITHIN $poly]",
      "@vec:[VECTOR_RANGE 0.5 $blob]=>{$YIELD_DISTANCE_AS: dist}",
      "(*)=>[KNN 10 @vec $blob EF_RUNTIME 50 AS score]",
      "(@tag:{a} @price:[1 99])=>[KNN 5 @vec $blob]",
      "foo* *bar *mid* %fuzzy% %%fuzz2%%",
      "ismissing(@price) | isempty(@tags)",
      "((((a | b) c) -d) ~e)",
      "@title:$q @price:[$lo $hi]",
  };
  const std::vector<std::string_view> tokens = {
      "@",
      ":",
      "|",
      "-",
      "~",
      "(",
      ")",
      "[",
      "]",
      "{",
      "}",
      "\"",
      "\\",
      "*",
      "%",
      "$",
      "=>",
      "KNN",
      "VECTOR_RANGE",
      "WITHIN",
      "CONTAINS",
      "INTERSECTS",
      "DISJOINT",
      "EF_RUNTIME",
      "AS",
      "+inf",
      "-inf",
      "ismissing(",
      "isempty(",
      "km",
      "mi",
      "\x00",
  };

  const std::unordered_map<std::string, std::string> params = {
      {"q", "hello"},
      {"lo", "10"},
      {"hi", "200"},
      {"blob", std::string(16, '\x01')},
      {"poly", "POLYGON((0 0, 1 0, 1 1, 0 1, 0 0))"},
  };

  for (uint64_t i = 0; i < iters; ++i) {
    std::string q = MutateBytes(rng, corpus, tokens, 1024);
    ParsedQuery parsed;
    std::string err;
    QueryOptions qopts;
    qopts.dialect = 1 + static_cast<int>(i % 4);
    if ((i / 4) % 2 == 0) qopts.params = &params;
    (void)ParseQuery(q, parsed, err, qopts);
  }
}

TEST(SearchFuzzTest, ExprParserAndEvaluator) {
  uint64_t seed = 0;
  uint64_t iters = 0;
  std::string env_err;
  ASSERT_TRUE(gemini::ReadEnvU64("SEARCH_FUZZ_SEED", 0x535243485F455850ULL, seed, env_err)) << env_err;
  ASSERT_TRUE(gemini::ReadEnvU64("SEARCH_FUZZ_ITERS", 2500, iters, env_err, 1)) << env_err;
  std::mt19937_64 rng(seed);

  const std::vector<std::string> corpus = {
      "@a + @b * 2 - 1 / (@c + 1)",
      "sqrt(abs(@x)) + log(max(1, @y))",
      "lower(substr(@s, 0, 5))",
      "upper(trim(@s))",
      "strlen(@s) + contains(@s, \"abc\")",
      "startswith(@s, \"h\") && !endswith(@s, \"z\")",
      "replace(@s, \"a\", \"b\")",
      "split(@s, \",\")",
      "geodistance(@lon1, @lat1, @lon2, @lat2)",
      "if(@a > @b || @c == 0, \"hi\", \"lo\")",
      "year(@ts) + monthofyear(@ts) + day(@ts) + hour(@ts)",
      "timefmt(@ts, \"%Y-%m-%d\")",
      "format(\"%s=%s\", @s, @a)",
      "exists(@a) && (@a % 3 == 1)",
      "pow(@a, @b)",
  };
  const std::vector<std::string_view> tokens = {
      "@a",
      "@b",
      "@s",
      "+",
      "-",
      "*",
      "/",
      "%",
      "==",
      "!=",
      "<=",
      ">=",
      "&&",
      "||",
      "!",
      "(",
      ")",
      ",",
      "\"",
      "0",
      "-1",
      "1e308",
      "sqrt(",
      "log(",
      "substr(",
      "format(",
      "if(",
      "geodistance(",
      "exists(",
      "replace(",
  };

  const ExprRow row = {
      {"a", "42"},
      {"b", "-3.5"},
      {"c", "0"},
      {"x", "-16"},
      {"y", "100"},
      {"s", "hello,world"},
      {"lon1", "-122.4"},
      {"lat1", "37.7"},
      {"lon2", "-73.9"},
      {"lat2", "40.7"},
      {"ts", "1700000000"},
  };

  for (uint64_t i = 0; i < iters; ++i) {
    std::string input = MutateBytes(rng, corpus, tokens, 512);
    ExprNode node;
    std::string err;
    if (!ParseExpr(input, node, err)) continue;
    ExprValue val;
    std::string eval_err;
    (void)TryEvalExpr(node, row, 0, val, eval_err);
  }
}

TEST(SearchFuzzTest, ClusterRpcDecoders) {
  uint64_t seed = 0;
  uint64_t iters = 0;
  std::string env_err;
  ASSERT_TRUE(gemini::ReadEnvU64("SEARCH_FUZZ_SEED", 0x535243485F525043ULL, seed, env_err)) << env_err;
  ASSERT_TRUE(gemini::ReadEnvU64("SEARCH_FUZZ_ITERS", 3500, iters, env_err, 1)) << env_err;
  std::mt19937_64 rng(seed);

  // Build valid seed frames and payloads across multiple RPC message types.
  std::vector<std::string> payload_corpus;
  std::vector<std::string> frame_corpus;
  {
    std::string p;
    RpcPingPayload ping{"node-a", 12345, 7, 16379};
    EncodePingPayload(ping, p);
    payload_corpus.push_back(p);
    std::string f;
    EncodeRpcFrame(RpcOpCode::kRpcPing, kRpcFlagNone, 1, p, f);
    frame_corpus.push_back(f);

    RpcErrorPayload err{400, "bad request"};
    EncodeErrorPayload(err, p);
    payload_corpus.push_back(p);
    EncodeRpcFrame(RpcOpCode::kRpcPong, kRpcFlagResponse | kRpcFlagError, 2, p, f);
    frame_corpus.push_back(f);

    ClusterBusHello hello;
    hello.rpc_port = 16379;
    hello.schema_epoch = 5;
    EncodeClusterBusHello(hello, p);
    payload_corpus.push_back(p);
    frame_corpus.push_back(p);

    RpcSearchPhase1Request sreq;
    sreq.index_name = "idx";
    sreq.query_str = "@title:hello";
    sreq.limit_k = 10;
    EncodeSearchPhase1Request(sreq, p);
    payload_corpus.push_back(p);
    EncodeRpcFrame(RpcOpCode::kRpcSearchPhase1, kRpcFlagNone, 3, p, f);
    frame_corpus.push_back(f);

    RpcAggMapRequest areq;
    areq.index_name = "idx";
    areq.query_str = "*";
    EncodeAggMapRequest(areq, p);
    payload_corpus.push_back(p);

    RpcSlotSkipMembersRequest skreq;
    skreq.job_name = "job1";
    skreq.slot_ranges = {{0, 100}};
    EncodeSlotSkipMembersRequest(skreq, p);
    payload_corpus.push_back(p);
  }

  const std::vector<std::string_view> empty_tokens;
  for (uint64_t i = 0; i < iters; ++i) {
    // 1. Frame + Bus Hello decoders
    std::string fbytes = MutateBytes(rng, frame_corpus, empty_tokens, 2048);
    RpcFrame frame;
    size_t consumed = 0;
    (void)DecodeRpcFrame(reinterpret_cast<const uint8_t*>(fbytes.data()), fbytes.size(), frame, consumed);
    ClusterBusHello hello;
    (void)DecodeClusterBusHello(reinterpret_cast<const uint8_t*>(fbytes.data()), fbytes.size(), hello);

    // 2. Dispatch mutated payloads across every RPC payload decoder
    std::string pbytes = MutateBytes(rng, payload_corpus, empty_tokens, 1024);
    switch (i % 32) {
      case 0:
        FuzzDecodePayload<RpcErrorPayload, DecodeErrorPayload>(pbytes);
        break;
      case 1:
        FuzzDecodePayload<RpcPingPayload, DecodePingPayload>(pbytes);
        break;
      case 2:
        FuzzDecodePayload<RpcPongPayload, DecodePongPayload>(pbytes);
        break;
      case 3:
        FuzzDecodePayload<RpcDdlRequest, DecodeDdlRequest>(pbytes);
        break;
      case 4:
        FuzzDecodePayload<RpcDdlResponse, DecodeDdlResponse>(pbytes);
        break;
      case 5:
        FuzzDecodePayload<SchemaIndexSnapshot, DecodeSchemaIndexSnapshot>(pbytes);
        break;
      case 6:
        FuzzDecodePayload<RpcSchemaSyncRequest, DecodeSchemaSyncRequest>(pbytes);
        break;
      case 7:
        FuzzDecodePayload<RpcSchemaSyncResponse, DecodeSchemaSyncResponse>(pbytes);
        break;
      case 8:
        FuzzDecodePayload<RpcSearchPhase1Request, DecodeSearchPhase1Request>(pbytes);
        break;
      case 9:
        FuzzDecodePayload<RpcSearchPhase1Response, DecodeSearchPhase1Response>(pbytes);
        break;
      case 10:
        FuzzDecodePayload<RpcFetchDocsRequest, DecodeFetchDocsRequest>(pbytes);
        break;
      case 11:
        FuzzDecodePayload<RpcFetchDocsResponse, DecodeFetchDocsResponse>(pbytes);
        break;
      case 12:
        FuzzDecodePayload<RpcDfsTermStatsRequest, DecodeDfsTermStatsRequest>(pbytes);
        break;
      case 13:
        FuzzDecodePayload<RpcDfsTermStatsResponse, DecodeDfsTermStatsResponse>(pbytes);
        break;
      case 14:
        FuzzDecodePayload<RpcHybridPhase1Request, DecodeHybridPhase1Request>(pbytes);
        break;
      case 15:
        FuzzDecodePayload<RpcHybridPhase1Response, DecodeHybridPhase1Response>(pbytes);
        break;
      case 16:
        FuzzDecodePayload<RpcInfoStatsRequest, DecodeInfoStatsRequest>(pbytes);
        break;
      case 17:
        FuzzDecodePayload<RpcInfoStatsResponse, DecodeInfoStatsResponse>(pbytes);
        break;
      case 18:
        FuzzDecodePayload<RpcTagValsRequest, DecodeTagValsRequest>(pbytes);
        break;
      case 19:
        FuzzDecodePayload<RpcTagValsResponse, DecodeTagValsResponse>(pbytes);
        break;
      case 20:
        FuzzDecodePayload<RpcSpellCheckRequest, DecodeSpellCheckRequest>(pbytes);
        break;
      case 21:
        FuzzDecodePayload<RpcSpellCheckResponse, DecodeSpellCheckResponse>(pbytes);
        break;
      case 22:
        FuzzDecodePayload<RpcSuggestRequest, DecodeSuggestRequest>(pbytes);
        break;
      case 23:
        FuzzDecodePayload<RpcSuggestResponse, DecodeSuggestResponse>(pbytes);
        break;
      case 24:
        FuzzDecodePayload<RpcAggMapRequest, DecodeAggMapRequest>(pbytes);
        break;
      case 25:
        FuzzDecodePayload<RpcAggMapResponse, DecodeAggMapResponse>(pbytes);
        break;
      case 26:
        FuzzDecodePayload<RpcCursorRequest, DecodeCursorRequest>(pbytes);
        break;
      case 27:
        FuzzDecodePayload<RpcCursorResponse, DecodeCursorResponse>(pbytes);
        break;
      case 28:
        FuzzDecodePayload<RpcSlotSkipMembersRequest, DecodeSlotSkipMembersRequest>(pbytes);
        break;
      case 29:
        FuzzDecodePayload<RpcSlotSkipMembersResponse, DecodeSlotSkipMembersResponse>(pbytes);
        break;
      case 30:
        FuzzDecodePayload<RpcSlotSkipMembersAckRequest, DecodeSlotSkipMembersAckRequest>(pbytes);
        break;
      case 31:
        FuzzDecodePayload<RpcSlotSkipMembersAckResponse, DecodeSlotSkipMembersAckResponse>(pbytes);
        break;
    }
  }
}

TEST(SearchFuzzTest, AuxRdbLoadRejectsOrSafelyLoadsCorruptStreams) {
  uint64_t seed = 0;
  uint64_t iters = 0;
  std::string env_err;
  ASSERT_TRUE(gemini::ReadEnvU64("SEARCH_FUZZ_SEED", 0x535243485F524442ULL, seed, env_err)) << env_err;
  ASSERT_TRUE(gemini::ReadEnvU64("SEARCH_FUZZ_ITERS", 800, iters, env_err, 1)) << env_err;
  std::mt19937_64 rng(seed);

  // Build a real Search AUX RDB seed with Tag, Numeric, and Text fields.
  ClearAllGlobalState();
  {
    IndexEntry entry;
    entry.spec.name = "fuzzidx";
    FieldSpec f_title;
    f_title.name = "title";
    f_title.type = FieldType::kText;
    FieldSpec f_cat;
    f_cat.name = "cat";
    f_cat.type = FieldType::kTag;
    FieldSpec f_price;
    f_price.name = "price";
    f_price.type = FieldType::kNumeric;
    entry.spec.fields = {f_title, f_cat, f_price};
    entry.RefreshQuerySchema();
    entry.SetLastAccessMs(NowMs());
    std::unordered_map<std::string, std::string> fields = {
        {"title", "hello search fuzz"},
        {"cat", "books,tech"},
        {"price", "42.5"},
    };
    entry.doc_store.Add("doc:1", fields);
    AddDocToIndicesInternal(entry, "doc:1", fields);
    ASSERT_TRUE(CreateIndexEntry("fuzzidx", std::move(entry)));
  }

  MockRdbStream seed_stream;
  AuxSaveSearch(seed_stream.IO(), VALKEYMODULE_AUX_AFTER_RDB);
  ClearAllGlobalState();

  std::vector<std::string> rdb_corpus;
  rdb_corpus.emplace_back(reinterpret_cast<const char*>(seed_stream.buf.data()), seed_stream.buf.size());
  rdb_corpus.emplace_back(16, '\x00');

  const std::vector<std::string_view> empty_tokens;
  const int encvers[] = {0, 1, kSearchEncVer, 99};

  for (uint64_t i = 0; i < iters; ++i) {
    std::string mutated = MutateBytes(rng, rdb_corpus, empty_tokens, 2048);
    MockRdbStream stream;
    stream.buf.assign(reinterpret_cast<const uint8_t*>(mutated.data()),
                      reinterpret_cast<const uint8_t*>(mutated.data()) + mutated.size());
    int encver = encvers[rng() % (sizeof(encvers) / sizeof(encvers[0]))];
    (void)AuxLoadSearch(stream.IO(), encver, VALKEYMODULE_AUX_AFTER_RDB);
    ClearAllGlobalState();
  }
}

}  // namespace
