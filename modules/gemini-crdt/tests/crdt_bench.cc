// Micro-benchmark of the gemini-crdt core: local writes (including the encoding of the replicated
// event delta), merging event deltas received from another site, delta extraction against a
// lagging context, and STATE encoding / decoding as used by RDB save and load.
//
// Usage: crdt_bench [ops]   (default 200000)

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <vector>

#include "crdt_test_util.h"

using namespace gemini_crdt;
using namespace gemini_crdt::testutil;

namespace {

using Clock = std::chrono::steady_clock;

double Seconds(Clock::time_point t0) { return std::chrono::duration<double>(Clock::now() - t0).count(); }

void Report(const char* name, size_t ops, double sec) {
  std::printf("%-44s %8zu ops in %7.3f s (%8.3f M ops/sec, %9.1f ns/op)\n", name, ops, sec, (ops / sec) / 1e6,
              (sec * 1e9) / static_cast<double>(ops));
}

std::string Member(size_t i) {
  char buf[32];
  std::snprintf(buf, sizeof(buf), "member-%08zu", i);
  return buf;
}

// Local write the way the command layer runs it: apply the event and encode the replicated delta.
template <typename Fn>
void LocalWrite(Node& n, Fn&& fn, std::string* enc) {
  Delta d;
  LocalResult r;
  if (!n.obj) n.obj = std::make_unique<CrdtObject>(n.type);
  CrdtErr e = fn(*n.obj, n.Env(), &d, &r);
  if (e != CrdtErr::kOk) {
    std::fprintf(stderr, "local write failed: %d\n", static_cast<int>(e));
    std::exit(1);
  }
  n.now_ms++;
  enc->clear();
  EncodeDelta(d, enc);
}

}  // namespace

int main(int argc, char** argv) {
  const size_t ops = argc > 1 ? std::strtoull(argv[1], nullptr, 10) : 200000;

  // 1. CRDT.SET.ADD with a new member per command.
  std::vector<std::string> events;
  events.reserve(ops);
  {
    Node a("dc1", CrdtType::kSet, 1);
    std::string enc;
    std::vector<std::string> names;
    names.reserve(ops);
    for (size_t i = 0; i < ops; ++i) names.push_back(Member(i));
    auto t0 = Clock::now();
    for (size_t i = 0; i < ops; ++i) {
      std::vector<std::string_view> m = {names[i]};
      LocalWrite(a, [&](CrdtObject& o, const LocalEnv& env, Delta* d, LocalResult* r) {
        return o.SetAdd(env, m, d, r);
      }, &enc);
      events.push_back(enc);
    }
    Report("SET.ADD (new member, delta encoded)", ops, Seconds(t0));
  }

  // 2. CRDT.COUNTER.INCRBY on one key.
  {
    Node a("dc1", CrdtType::kCounter, 2);
    std::string enc;
    auto t0 = Clock::now();
    for (size_t i = 0; i < ops; ++i) {
      LocalWrite(a, [&](CrdtObject& o, const LocalEnv& env, Delta* d, LocalResult* r) {
        return o.CounterIncr(env, 1, 0, d, r);
      }, &enc);
    }
    Report("COUNTER.INCRBY (delta encoded)", ops, Seconds(t0));
  }

  // 3. CRDT.MERGE of the event deltas produced in step 1 at another site (decode + merge).
  CrdtObject merged(CrdtType::kSet);
  {
    auto t0 = Clock::now();
    for (const auto& e : events) {
      Delta d;
      MergeStats st;
      if (DecodeDelta(e, &d) != CrdtErr::kOk || merged.Merge(d, &st) != CrdtErr::kOk) {
        std::fprintf(stderr, "merge failed\n");
        return 1;
      }
    }
    Report("MERGE of single-event deltas", events.size(), Seconds(t0));
  }

  // 4. CRDT.DELTA against a context that misses the last 100 events, on a set of `ops` members.
  {
    CrdtObject lag(CrdtType::kSet);
    for (size_t i = 0; i + 100 < events.size(); ++i) {
      Delta d;
      MergeStats st;
      (void)DecodeDelta(events[i], &d);
      (void)lag.Merge(d, &st);
    }
    ContextMsg cq = ContextOf(lag);
    const size_t rounds = 2000;
    std::string enc;
    auto t0 = Clock::now();
    for (size_t i = 0; i < rounds; ++i) {
      Delta out;
      (void)merged.ExtractDelta(&cq, "dc2", &out);
      enc.clear();
      EncodeDelta(out, &enc);
    }
    Report("DELTA (100 missing events, encoded)", rounds, Seconds(t0));
    std::printf("%-44s %8zu bytes\n", "  delta size", enc.size());
  }

  // 5. STATE encode / decode (RDB save / load) of the merged set.
  {
    std::string enc;
    const size_t rounds = 20;
    auto t0 = Clock::now();
    for (size_t i = 0; i < rounds; ++i) {
      enc.clear();
      EncodeState(merged, &enc);
    }
    double sec = Seconds(t0);
    Report("STATE encode (whole set)", rounds, sec);
    std::printf("%-44s %8zu bytes, %zu members, %.1f ns/member\n", "  state size", enc.size(), merged.SetCard(),
                sec * 1e9 / static_cast<double>(rounds * merged.SetCard()));
    t0 = Clock::now();
    for (size_t i = 0; i < rounds; ++i) {
      CrdtObject back;
      if (DecodeState(enc, &back) != CrdtErr::kOk) {
        std::fprintf(stderr, "decode failed\n");
        return 1;
      }
    }
    sec = Seconds(t0);
    Report("STATE decode (whole set)", rounds, sec);
    std::printf("%-44s %.1f ns/member\n", "  per member", sec * 1e9 / static_cast<double>(rounds * merged.SetCard()));
    std::printf("%-44s %zu bytes\n", "  MemoryUsage", merged.MemoryUsage());
  }
  return 0;
}
