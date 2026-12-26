// Clang libFuzzer target for gemini-queue GMQU binary codec (RDB & Q.LOADCHUNK).
// Build: cmake -B build-fuzz -DCMAKE_CXX_COMPILER=clang++ -DENABLE_FUZZER=ON -DENABLE_ASAN=ON -DENABLE_UBSAN=ON
//        cmake --build build-fuzz --target queue_codec_fuzzer

#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <string>
#include <string_view>

#include "q_codec.h"
#include "q_engine.h"

namespace {

using namespace gemini_queue;

void VerifyQueueInvariants(const QueueEngine& q) {
  uint32_t pending = 0;
  uint32_t delayed = 0;
  uint32_t ready = 0;
  uint32_t active = 0;
  uint32_t completed = 0;
  uint32_t dead = 0;
  uint32_t cancelled = 0;

  q.ForEachOccupiedJob([&](const JobRecord& j) {
    switch (j.state) {
      case JobState::kPending:
        ++pending;
        if (j.PendingDeps() == 0) std::abort();
        break;
      case JobState::kDelayed:
        ++delayed;
        break;
      case JobState::kReady:
        ++ready;
        break;
      case JobState::kActive:
        ++active;
        if (j.lease_id == 0) std::abort();
        break;
      case JobState::kCompleted:
        ++completed;
        break;
      case JobState::kDead:
        ++dead;
        break;
      case JobState::kCancelled:
        ++cancelled;
        break;
    }
  });

  const StateCounts& c = q.Counts();
  if (c.pending != pending || c.delayed != delayed || c.ready != ready || c.active != active ||
      c.completed != completed || c.dead != dead || c.cancelled != cancelled) {
    std::abort();
  }
}

}  // namespace

extern "C" int LLVMFuzzerTestOneInput(const uint8_t* data, size_t size) {
  std::string_view input(reinterpret_cast<const char*>(data), size);

  QueueEngine q;
  if (DecodeQueue(input, &q) != QErr::kOk) return 0;

  VerifyQueueInvariants(q);

  std::string reencoded;
  EncodeQueue(q, &reencoded);

  QueueEngine roundtrip;
  if (DecodeQueue(reencoded, &roundtrip) != QErr::kOk) std::abort();
  VerifyQueueInvariants(roundtrip);

  uint8_t d1[16];
  uint8_t d2[16];
  ComputeCanonicalDigest(q, d1);
  ComputeCanonicalDigest(roundtrip, d2);
  if (std::memcmp(d1, d2, sizeof(d1)) != 0) std::abort();

  // Exercise post-decode runtime operations on the decoded queue to catch
  // latent heap/index inconsistencies.
  QueueLimits limits;
  (void)q.GetInfo();
  (void)q.NextWakeMs();
  (void)q.Tick(1000000, 16, limits);
  (void)q.Dequeue(4, "fuzz-worker", 0, 1000000, limits);
  VerifyQueueInvariants(q);
  return 0;
}
