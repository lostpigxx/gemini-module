#pragma once

#include <cstdint>
#include <vector>

#include "roaring_bitmap.h"

namespace gemini_bitmap {

enum class BitmapOpType : uint8_t {
  kAnd = 0,
  kOr = 1,
  kXor = 2,
  kDiff = 3,     // k1 \ (k2 | k3 | ...)
  kSymDiff = 4,  // alias for XOR
  kAndOr = 5,    // k1 & (k2 | k3 | ...)
  kNot = 6,      // ~k1 within [min, max]
};

// Binary operations returning newly RMAlloc'd RoaringBitmap*.
RoaringBitmap* BitmapAnd(const RoaringBitmap& a, const RoaringBitmap& b);
// In-place non-aliased intersection `dst = a & b` reusing existing container buffers.
void BitmapAndInto(RoaringBitmap* dst, const RoaringBitmap& a, const RoaringBitmap& b);
RoaringBitmap* BitmapOr(const RoaringBitmap& a, const RoaringBitmap& b);
RoaringBitmap* BitmapXor(const RoaringBitmap& a, const RoaringBitmap& b);
RoaringBitmap* BitmapAndNot(const RoaringBitmap& a, const RoaringBitmap& b);
RoaringBitmap* BitmapNot(const RoaringBitmap& a, uint64_t range_start, uint64_t range_end);

// Multi-way materialized set operation (returns newly RMAlloc'd RoaringBitmap*).
// Null pointers in `inputs` are treated as empty bitmaps.
RoaringBitmap* BitmapMultiOp(BitmapOpType op, const std::vector<const RoaringBitmap*>& inputs,
                             uint64_t not_start = 0, uint64_t not_end = 0);

// Zero-materialization set cardinality.
uint64_t BitmapAndCard(const RoaringBitmap& a, const RoaringBitmap& b);
uint64_t BitmapOrCard(const RoaringBitmap& a, const RoaringBitmap& b);
uint64_t BitmapXorCard(const RoaringBitmap& a, const RoaringBitmap& b);
uint64_t BitmapAndNotCard(const RoaringBitmap& a, const RoaringBitmap& b);
uint64_t BitmapMultiOpCard(BitmapOpType op, const std::vector<const RoaringBitmap*>& inputs);

// Fast predicates & similarity metrics.
bool BitmapIntersects(const RoaringBitmap& a, const RoaringBitmap& b);
bool BitmapIsSubset(const RoaringBitmap& a, const RoaringBitmap& b);
double BitmapJaccard(const RoaringBitmap& a, const RoaringBitmap& b);

// Helper to free a RoaringBitmap* allocated via RMAlloc.
void DestroyBitmap(RoaringBitmap* bm);

#ifdef GEMINI_TESTING
struct BitmapOpCardVisitStats {
  uint64_t lhs_shard_visits = 0;
  uint64_t lhs_container_visits = 0;
  uint64_t lhs_shard_key_reads = 0;
  uint64_t lhs_container_key_reads = 0;
};
BitmapOpCardVisitStats GetLastOpCardVisitStats();
#endif

}  // namespace gemini_bitmap
