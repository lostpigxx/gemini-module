// Clang libFuzzer target for gemini-ratelimit GMRL binary codec (RDB & RL.LOADCHUNK).
// Build: cmake -B build-fuzz -DCMAKE_CXX_COMPILER=clang++ -DENABLE_FUZZER=ON -DENABLE_ASAN=ON -DENABLE_UBSAN=ON
//        cmake --build build-fuzz --target ratelimit_codec_fuzzer

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <string>
#include <string_view>

#include "rl_codec.h"
#include "rl_engine.h"

namespace {

using namespace gemini_ratelimit;

void VerifyLimiterInvariants(const QuotaLimiter& lim) {
  for (const auto& rule : lim.Rules()) {
    if (rule.config.type != RuleType::kConcurrency) continue;
    int64_t expected_slots = 0;
    for (const auto& [id, rec] : lim.Leases()) {
      (void)id;
      for (const auto& e : rec.entries) {
        if (e.is_concurrency && e.rule_name == rule.config.name) {
          expected_slots += e.reserved_cost;
        }
      }
    }
    if (rule.state.active_slots != expected_slots || rule.state.active_slots < 0) {
      std::abort();
    }
  }
}

RlErr StreamDecodeWithChunkSize(std::string_view input, size_t chunk_size, QuotaLimiter* out) {
  LimiterDecoder dec;
  size_t off = 0;
  while (off < input.size()) {
    size_t n = std::min(chunk_size, input.size() - off);
    RlErr err = dec.Feed(input.substr(off, n));
    if (err != RlErr::kOk) return err;
    off += n;
  }
  return dec.Finish(out);
}

}  // namespace

extern "C" int LLVMFuzzerTestOneInput(const uint8_t* data, size_t size) {
  std::string_view input(reinterpret_cast<const char*>(data), size);

  QuotaLimiter lim;
  RlErr one_shot_err = DecodeLimiter(input, &lim);

  // Streaming decoder must agree with one-shot decoder across arbitrary chunk boundaries.
  QuotaLimiter streamed;
  size_t split = (size > 0) ? (1 + (static_cast<size_t>(data[0]) % 17)) : 1;
  RlErr stream_err = StreamDecodeWithChunkSize(input, split, &streamed);
  if ((one_shot_err == RlErr::kOk) != (stream_err == RlErr::kOk)) {
    std::abort();
  }

  if (one_shot_err != RlErr::kOk) return 0;

  VerifyLimiterInvariants(lim);
  VerifyLimiterInvariants(streamed);

  uint8_t d1[16];
  uint8_t d2[16];
  ComputeCanonicalDigest(lim, d1);
  ComputeCanonicalDigest(streamed, d2);
  if (std::memcmp(d1, d2, sizeof(d1)) != 0) std::abort();

  // Round-trip re-encode and decode.
  std::string reencoded;
  EncodeLimiter(lim, &reencoded);
  QuotaLimiter rt;
  if (DecodeLimiter(reencoded, &rt) != RlErr::kOk) std::abort();
  uint8_t d3[16];
  ComputeCanonicalDigest(rt, d3);
  if (std::memcmp(d1, d3, sizeof(d1)) != 0) std::abort();

  // Exercise post-decode operations safely.
  (void)lim.Inspect(1000000);
  (void)lim.EvictExpiredLeases(1000000);
  VerifyLimiterInvariants(lim);
  return 0;
}
