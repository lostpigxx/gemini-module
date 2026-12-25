// Clang libFuzzer target for gemini-bloom LOADCHUNK & RDB decoders across all 5 structures
// (Bloom Filter, Cuckoo Filter, Count-Min Sketch, Top-K, T-Digest).
// Build: cmake -B build-fuzz -DCMAKE_CXX_COMPILER=clang++ -DENABLE_FUZZER=ON -DENABLE_ASAN=ON -DENABLE_UBSAN=ON
//        cmake --build build-fuzz --target bloom_codec_fuzzer

#define VALKEYMODULE_API
extern "C" {
#include "valkeymodule.h"
}

#include "mock_valkeymodule_io.h"

#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <string_view>
#include <vector>

#include "bloom_rdb.h"
#include "cf_chain.h"
#include "cf_rdb.h"
#include "cms_rdb.h"
#include "cms_sketch.h"
#include "gemini_alloc.h"
#include "sb_chain.h"
#include "tdigest_rdb.h"
#include "tdigest_sketch.h"
#include "topk_rdb.h"
#include "topk_sketch.h"

namespace {

// Cap per-input allocations at 16 MiB so valid tiny headers declaring multi-GiB
// layers cleanly exercise OOM unwind paths instead of hitting libFuzzer's RSS cap.
constexpr size_t kFuzzAllocBudgetBytes = 16u * 1024u * 1024u;

struct ScopedFuzzBudget {
  AllocationBudget budget{kFuzzAllocBudgetBytes, false, kFuzzAllocBudgetBytes};
  AllocationBudget* prev = nullptr;

  ScopedFuzzBudget() : prev(AllocationBudget::active) { AllocationBudget::active = &budget; }
  ~ScopedFuzzBudget() { AllocationBudget::active = prev; }
};

void EnsureMockIoInstalled() {
  static const bool kInstalled = []() {
    InstallMockValkeyModuleIO();
    return true;
  }();
  (void)kInstalled;
}

std::span<const std::byte> ProbeItem() {
  static constexpr char kProbe[] = "fuzz_probe_item";
  return AsBytes(kProbe, sizeof(kProbe) - 1);
}

void FuzzBloomHeader(const uint8_t* data, size_t size) {
  ScalingBloomFilter* bf = DeserializeHeader(data, size);
  if (!bf) return;

  size_t hdr_size = ComputeHeaderSize(*bf);
  std::vector<uint8_t> re(hdr_size);
  SerializeHeader(*bf, re.data());
  (void)bf->Contains(ProbeItem());
  FreeBloom(bf);

  if (re.size() == size && std::memcmp(re.data(), data, size) != 0) {
    // Re-serialize should deserialize cleanly under a fresh budget.
    ScopedFuzzBudget rt_guard;
    ScalingBloomFilter* rt = DeserializeHeader(re.data(), re.size());
    if (!rt && !rt_guard.budget.rejected) std::abort();
    if (rt) FreeBloom(rt);
  }
}

void FuzzCuckooHeader(const uint8_t* data, size_t size) {
  CuckooChain* cf = CfDeserializeHeader(data, size);
  if (!cf) return;

  std::vector<uint8_t> re(CfComputeHeaderSize(*cf));
  CfSerializeHeader(*cf, re.data());
  (void)cf->Contains(ProbeItem());
  (void)cf->Count(ProbeItem());
  FreeCuckoo(cf);
}

void FuzzCmsChunk(const uint8_t* data, size_t size) {
  CmsSketch* cms = CmsDeserializeChunk(data, size);
  if (!cms) return;

  std::vector<uint8_t> re(CmsComputeChunkSize(*cms));
  CmsSerializeChunk(*cms, re.data());
  if (re.size() != size || std::memcmp(re.data(), data, size) != 0) {
    FreeCms(cms);
    std::abort();
  }
  (void)cms->Query(ProbeItem());
  FreeCms(cms);
}

void FuzzCmsMultiChunk(const uint8_t* data, size_t size) {
  if (size < 16) return;
  CmsSketch* cms = CmsDeserializeHeaderOnly(data, 16);
  if (!cms) return;

  if (size > 16) {
    size_t offset = static_cast<size_t>(data[16]) * 4u;
    (void)CmsApplyCounterSlice(*cms, offset, data + 17, size - 17);
  }
  (void)cms->Query(ProbeItem());
  FreeCms(cms);
}

void FuzzTopkChunk(const uint8_t* data, size_t size) {
  TopkSketch* tk = TopkDeserializeChunk(data, size);
  if (!tk) return;

  std::vector<uint8_t> re(TopkComputeChunkSize(*tk));
  TopkSerializeChunk(*tk, re.data());
  if (re.size() != size || std::memcmp(re.data(), data, size) != 0) {
    FreeTopk(tk);
    std::abort();
  }
  (void)tk->Query(ProbeItem());
  (void)tk->List();
  FreeTopk(tk);
}

void FuzzTopkMultiChunk(const uint8_t* data, size_t size) {
  if (size < 2) return;
  uint16_t meta_len = static_cast<uint16_t>(data[0]) | (static_cast<uint16_t>(data[1]) << 8);
  if (meta_len > size - 2) return;
  TopkSketch* tk = TopkDeserializeMeta(data + 2, meta_len);
  if (!tk) return;

  const uint8_t* rest = data + 2 + meta_len;
  size_t rest_len = size - 2 - meta_len;
  if (rest_len > 1) {
    size_t offset = static_cast<size_t>(rest[0]) * sizeof(TopkSketch::Cell);
    (void)TopkApplyCellSlice(*tk, offset, rest + 1, rest_len - 1);
  }
  (void)tk->Query(ProbeItem());
  (void)tk->List();
  FreeTopk(tk);
}

void FuzzTdigestChunk(const uint8_t* data, size_t size) {
  TdigestSketch* td = TdigestDeserializeChunk(data, size);
  if (!td) return;

  std::vector<uint8_t> re(TdigestComputeChunkSize(*td));
  TdigestSerializeChunk(*td, re.data());
  if (re.size() != size) {
    FreeTdigest(td);
    std::abort();
  }
  (void)td->Min();
  (void)td->Max();
  (void)td->Quantile(0.5);
  (void)td->Cdf(0.0);
  (void)td->Rank(0.0);
  (void)td->TrimmedMean(0.1, 0.9);
  FreeTdigest(td);
}

void FuzzRdbStreams(uint8_t selector, const uint8_t* data, size_t size) {
  MockRdbStream stream;
  stream.WriteBytes(data, size);
  stream.Rewind();
  ValkeyModuleIO* io = stream.IO();

  switch (selector) {
    case 7:
      if (auto* p = static_cast<ScalingBloomFilter*>(RdbLoadBloom(io, kCurrentEncVer))) {
        (void)p->Contains(ProbeItem());
        FreeBloom(p);
      }
      break;
    case 8:
      if (auto* p = static_cast<ScalingBloomFilter*>(RdbLoadBloom(io, kEncVerWithFlags))) {
        (void)p->Contains(ProbeItem());
        FreeBloom(p);
      }
      break;
    case 9:
      if (auto* p = static_cast<CuckooChain*>(RdbLoadCuckoo(io, kCfEncVerCurrent))) {
        (void)p->Contains(ProbeItem());
        (void)p->Count(ProbeItem());
        FreeCuckoo(p);
      }
      break;
    case 10:
      if (auto* p = static_cast<CmsSketch*>(RdbLoadCms(io, kCmsEncVerCurrent))) {
        (void)p->Query(ProbeItem());
        FreeCms(p);
      }
      break;
    case 11:
      if (auto* p = static_cast<TopkSketch*>(RdbLoadTopk(io, kTopkEncVerCurrent))) {
        (void)p->Query(ProbeItem());
        (void)p->List();
        FreeTopk(p);
      }
      break;
    default:
      if (auto* p = static_cast<TdigestSketch*>(RdbLoadTdigest(io, kTdigestEncVerCurrent))) {
        (void)p->Quantile(0.5);
        (void)p->Min();
        (void)p->Max();
        FreeTdigest(p);
      }
      break;
  }
}

}  // namespace

extern "C" int LLVMFuzzerInitialize(int* /*argc*/, char*** /*argv*/) {
  EnsureMockIoInstalled();
  return 0;
}

extern "C" int LLVMFuzzerTestOneInput(const uint8_t* data, size_t size) {
  EnsureMockIoInstalled();
  if (size < 2) return 0;

  ScopedFuzzBudget guard;
  uint8_t selector = data[0] % 13u;
  const uint8_t* body = data + 1;
  size_t body_len = size - 1;

  switch (selector) {
    case 0:
      FuzzBloomHeader(body, body_len);
      break;
    case 1:
      FuzzCuckooHeader(body, body_len);
      break;
    case 2:
      FuzzCmsChunk(body, body_len);
      break;
    case 3:
      FuzzCmsMultiChunk(body, body_len);
      break;
    case 4:
      FuzzTopkChunk(body, body_len);
      break;
    case 5:
      FuzzTopkMultiChunk(body, body_len);
      break;
    case 6:
      FuzzTdigestChunk(body, body_len);
      break;
    default:
      FuzzRdbStreams(selector, body, body_len);
      break;
  }
  return 0;
}
