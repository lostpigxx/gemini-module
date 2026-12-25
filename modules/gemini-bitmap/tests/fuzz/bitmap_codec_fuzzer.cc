// Clang libFuzzer target for gemini-bitmap GMBM binary export/import & RB.LOADCHUNK decoders.
// Build: cmake -B build-fuzz -DCMAKE_CXX_COMPILER=clang++ -DENABLE_FUZZER=ON -DENABLE_ASAN=ON -DENABLE_UBSAN=ON
//        cmake --build build-fuzz --target bitmap_codec_fuzzer

#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

#include "bitmap_codec.h"
#include "bitmap_ops.h"
#include "roaring_bitmap.h"

namespace {

using namespace gemini_bitmap;

void ExerciseBitmap(RoaringBitmap* bm) {
  uint64_t card = bm->Cardinality();
  uint64_t mn = 0;
  uint64_t mx = 0;
  bool has_min = bm->Min(&mn);
  bool has_max = bm->Max(&mx);
  if ((card == 0) != (!has_min) || has_min != has_max) std::abort();
  if (has_min && mn > mx) std::abort();

  if (has_min) {
    if (bm->Rank(mx) != card) std::abort();
    uint64_t sel = 0;
    if (!bm->Select(0, &sel) || sel != mn) std::abort();
  }

  bm->Optimize();

  std::string reencoded = EncodeBitmap(*bm);
  RoaringBitmap* rt = DecodeBitmap(reencoded.data(), reencoded.size());
  if (!rt) std::abort();
  if (BitmapXorCard(*bm, *rt) != 0) {
    DestroyBitmap(rt);
    std::abort();
  }
  DestroyBitmap(rt);
}

void FuzzSinglePayload(const char* raw, size_t size) {
  // 1) Whole-bitmap wire format (RB.IMPORT / RDB).
  if (RoaringBitmap* bm = DecodeBitmap(raw, size)) {
    ExerciseBitmap(bm);
    DestroyBitmap(bm);
  }

  // 2) Single LOADCHUNK payload (RB.LOADCHUNK): verify failure leaves target untouched.
  RoaringBitmap target;
  target.Add(999);
  bool ok = ApplyBitmapChunk(&target, raw, size);
  if (!ok) {
    if (target.Cardinality() != 1u || !target.Contains(999)) std::abort();
  } else {
    ExerciseBitmap(&target);
  }
}

void FuzzMultiChunkSequence(const uint8_t* data, size_t size) {
  RoaringBitmap target;
  size_t pos = 0;
  int applied = 0;
  while (pos + 2 <= size && applied < 32) {
    uint16_t chunk_len = static_cast<uint16_t>(data[pos]) | (static_cast<uint16_t>(data[pos + 1]) << 8);
    pos += 2;
    if (chunk_len > size - pos) break;
    (void)ApplyBitmapChunk(&target, reinterpret_cast<const char*>(data + pos), chunk_len);
    pos += chunk_len;
    ++applied;
  }
  ExerciseBitmap(&target);
}

}  // namespace

extern "C" int LLVMFuzzerTestOneInput(const uint8_t* data, size_t size) {
  if (size == 0) return 0;

  // Raw GMBM payloads work directly as corpus files for both DecodeBitmap and ApplyBitmapChunk.
  if (size >= 4 && std::memcmp(data, "GMBM", 4) == 0) {
    FuzzSinglePayload(reinterpret_cast<const char*>(data), size);
    return 0;
  }

  // Also test raw bytes directly plus length-prefixed multi-chunk replay sequences.
  FuzzSinglePayload(reinterpret_cast<const char*>(data), size);
  if (size >= 3) {
    FuzzMultiChunkSequence(data, size);
  }
  return 0;
}
