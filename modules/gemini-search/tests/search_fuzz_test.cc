// Mutation fuzzing for gemini-search:
//   - Query parser (all dialects, field filters, KNN, VECTOR_RANGE, GEOSHAPE, PARAMS)
//   - Expression parser & evaluator (APPLY / FILTER)
//   - Cluster RPC frame + Bus Hello + all 28 RPC payload decoders
//   - Search RDB AUX decoder (AuxLoadSearch)
// Override defaults with SEARCH_FUZZ_SEED / SEARCH_FUZZ_ITERS.

#define VALKEYMODULE_API
extern "C" {
#include "valkeymodule.h"
}

#include "mock_valkeymodule_io.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <cstdint>
#include <cstdlib>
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

uint64_t EnvU64(const char* name, uint64_t def) {
  const char* v = std::getenv(name);
  if (!v || !*v) return def;
  return std::strtoull(v, nullptr, 10);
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

TEST(SearchFuzzTest, QueryParserAcrossDialects) {
  const uint64_t seed = EnvU64("SEARCH_FUZZ_SEED", 0x535243485F515259ULL);
  const uint64_t iters = EnvU64("SEARCH_FUZZ_ITERS", 3000);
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
      "@", ":", "|", "-", "~", "(", ")", "[", "]", "{", "}", "\"", "\\", "*", "%", "$", "=>", "KNN", "VECTOR_RANGE",
      "WITHIN", "CONTAINS", "INTERSECTS", "DISJOINT", "EF_RUNTIME", "AS", "+inf", "-inf", "ismissing(", "isempty(",
      "km", "mi", "\x00",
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
    if (i % 2 == 0) qopts.params = &params;
    (void)ParseQuery(q, parsed, err, qopts);
  }
}

TEST(SearchFuzzTest, ExprParserAndEvaluator) {
  const uint64_t seed = EnvU64("SEARCH_FUZZ_SEED", 0x535243485F455850ULL);
  const uint64_t iters = EnvU64("SEARCH_FUZZ_ITERS", 2500);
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
      "@a", "@b", "@s", "+", "-", "*", "/", "%", "==", "!=", "<=", ">=", "&&", "||", "!", "(", ")", ",", "\"", "0",
      "-1", "1e308", "sqrt(", "log(", "substr(", "format(", "if(", "geodistance(", "exists(", "replace(",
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
  const uint64_t seed = EnvU64("SEARCH_FUZZ_SEED", 0x535243485F525043ULL);
  const uint64_t iters = EnvU64("SEARCH_FUZZ_ITERS", 3500);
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
    switch (i % 27) {
      case 0: { RpcErrorPayload o; (void)DecodeErrorPayload(pbytes, o); break; }
      case 1: { RpcPingPayload o; (void)DecodePingPayload(pbytes, o); break; }
      case 2: { RpcPongPayload o; (void)DecodePongPayload(pbytes, o); break; }
      case 3: { RpcDdlRequest o; (void)DecodeDdlRequest(pbytes, o); break; }
      case 4: { RpcDdlResponse o; (void)DecodeDdlResponse(pbytes, o); break; }
      case 5: { SchemaIndexSnapshot o; (void)DecodeSchemaIndexSnapshot(pbytes, o); break; }
      case 6: { RpcSchemaSyncRequest o; (void)DecodeSchemaSyncRequest(pbytes, o); break; }
      case 7: { RpcSchemaSyncResponse o; (void)DecodeSchemaSyncResponse(pbytes, o); break; }
      case 8: { RpcSearchPhase1Request o; (void)DecodeSearchPhase1Request(pbytes, o); break; }
      case 9: { RpcSearchPhase1Response o; (void)DecodeSearchPhase1Response(pbytes, o); break; }
      case 10: { RpcFetchDocsRequest o; (void)DecodeFetchDocsRequest(pbytes, o); break; }
      case 11: { RpcFetchDocsResponse o; (void)DecodeFetchDocsResponse(pbytes, o); break; }
      case 12: { RpcDfsTermStatsRequest o; (void)DecodeDfsTermStatsRequest(pbytes, o); break; }
      case 13: { RpcDfsTermStatsResponse o; (void)DecodeDfsTermStatsResponse(pbytes, o); break; }
      case 14: { RpcHybridPhase1Request o; (void)DecodeHybridPhase1Request(pbytes, o); break; }
      case 15: { RpcHybridPhase1Response o; (void)DecodeHybridPhase1Response(pbytes, o); break; }
      case 16: { RpcInfoStatsRequest o; (void)DecodeInfoStatsRequest(pbytes, o); break; }
      case 17: { RpcInfoStatsResponse o; (void)DecodeInfoStatsResponse(pbytes, o); break; }
      case 18: { RpcTagValsRequest o; (void)DecodeTagValsRequest(pbytes, o); break; }
      case 19: { RpcTagValsResponse o; (void)DecodeTagValsResponse(pbytes, o); break; }
      case 20: { RpcSpellCheckRequest o; (void)DecodeSpellCheckRequest(pbytes, o); break; }
      case 21: { RpcSpellCheckResponse o; (void)DecodeSpellCheckResponse(pbytes, o); break; }
      case 22: { RpcSuggestRequest o; (void)DecodeSuggestRequest(pbytes, o); break; }
      case 23: { RpcSuggestResponse o; (void)DecodeSuggestResponse(pbytes, o); break; }
      case 24: { RpcAggMapRequest o; (void)DecodeAggMapRequest(pbytes, o); break; }
      case 25: { RpcAggMapResponse o; (void)DecodeAggMapResponse(pbytes, o); break; }
      case 26: {
        RpcCursorRequest cr; (void)DecodeCursorRequest(pbytes, cr);
        RpcCursorResponse cresp; (void)DecodeCursorResponse(pbytes, cresp);
        RpcSlotSkipMembersRequest sr; (void)DecodeSlotSkipMembersRequest(pbytes, sr);
        RpcSlotSkipMembersResponse sresp; (void)DecodeSlotSkipMembersResponse(pbytes, sresp);
        RpcSlotSkipMembersAckRequest ar; (void)DecodeSlotSkipMembersAckRequest(pbytes, ar);
        RpcSlotSkipMembersAckResponse aresp; (void)DecodeSlotSkipMembersAckResponse(pbytes, aresp);
        break;
      }
    }
  }
}

TEST(SearchFuzzTest, AuxRdbLoadRejectsOrSafelyLoadsCorruptStreams) {
  const uint64_t seed = EnvU64("SEARCH_FUZZ_SEED", 0x535243485F524442ULL);
  const uint64_t iters = EnvU64("SEARCH_FUZZ_ITERS", 800);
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
