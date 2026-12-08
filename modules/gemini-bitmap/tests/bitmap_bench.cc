#include <chrono>
#include <cstdio>
#include <cstdint>
#include <random>
#include <vector>

#include "bitmap_ops.h"
#include "roaring_bitmap.h"

using namespace gemini_bitmap;

namespace {

double ElapsedMs(std::chrono::steady_clock::time_point t0) {
  auto t1 = std::chrono::steady_clock::now();
  return std::chrono::duration<double, std::milli>(t1 - t0).count();
}

}  // namespace

int main() {
  std::printf("=== gemini-bitmap Microbenchmark ===\n");

  // 1. Dense Bitset AND vs zero-materialization AndCard (1M bits across 16 containers)
  {
    RoaringBitmap a, b;
    std::mt19937_64 rng(42);
    for (uint64_t i = 0; i < 1000000; i++) {
      if ((rng() & 3) == 0) a.Add(i);
      if ((rng() & 3) == 0) b.Add(i);
    }
    const int iters = 2000;

    auto t0 = std::chrono::steady_clock::now();
    volatile uint64_t sink = 0;
    for (int i = 0; i < iters; i++) {
      sink += BitmapAndCard(a, b);
    }
    double ms_card = ElapsedMs(t0);

    t0 = std::chrono::steady_clock::now();
    for (int i = 0; i < iters; i++) {
      RoaringBitmap* r = BitmapAnd(a, b);
      sink += r->Cardinality();
      DestroyBitmap(r);
    }
    double ms_mat = ElapsedMs(t0);

    std::printf("[Dense 1M]  AndCard (SIMD fused): %.2f us/op | Materialized And: %.2f us/op (%.2fx faster)\n",
                (ms_card * 1000.0) / iters, (ms_mat * 1000.0) / iters, ms_mat / ms_card);
    std::printf("            Memory A: %zu bytes (vs native 125,000 bytes)\n", a.MemoryUsage());
    (void)sink;
  }

  // 2. Sparse 64-bit memory & lookup
  {
    RoaringBitmap s;
    for (uint64_t i = 0; i < 10000; i++) {
      s.Add((i * 1000000000ULL) + 7);  // spans up to 10^13
    }
    auto t0 = std::chrono::steady_clock::now();
    volatile uint64_t hits = 0;
    const int lookups = 1000000;
    for (int i = 0; i < lookups; i++) {
      uint64_t idx = static_cast<uint64_t>(i % 10000);
      hits += s.Contains((idx * 1000000000ULL) + 7) ? 1 : 0;
    }
    double ms = ElapsedMs(t0);
    std::printf("[Sparse 64b] 10k bits up to 10^13: Memory=%zu bytes | Contains=%.1f ns/op\n",
                s.MemoryUsage(), (ms * 1e6) / lookups);
    (void)hits;
  }

  // 3. Contiguous Range (RunContainer RLE)
  {
    RoaringBitmap r;
    auto t0 = std::chrono::steady_clock::now();
    r.AddRange(0, 9999999);  // 10 million bits
    double ms = ElapsedMs(t0);
    std::printf("[Range 10M] AddRange(0..9,999,999): %.3f ms | Memory=%zu bytes (vs native 1,250,000 bytes, %.0fx smaller)\n",
                ms, r.MemoryUsage(), 1250000.0 / static_cast<double>(r.MemoryUsage()));
  }

  return 0;
}
