#include "bitmap_ops.h"

#include <algorithm>
#include <new>
#include <queue>
#include <utility>

#include "rm_alloc.h"

namespace gemini_bitmap {

namespace {

RoaringBitmap* AllocBitmap() {
  void* mem = RMAlloc(sizeof(RoaringBitmap));
  return new (mem) RoaringBitmap();
}

}  // namespace

void DestroyBitmap(RoaringBitmap* bm) {
  if (!bm) return;
  bm->~RoaringBitmap();
  RMFree(bm);
}

RoaringBitmap* BitmapAnd(const RoaringBitmap& a, const RoaringBitmap& b) {
  RoaringBitmap* out = AllocBitmap();
  if (a.Empty() || b.Empty()) return out;

  if (!a.LowShard().Empty() && !b.LowShard().Empty()) {
    out->LowShard() = Roaring32And(a.LowShard(), b.LowShard());
  }
  uint32_t i = 0;
  uint32_t j = 0;
  while (i < a.HighShardCount() && j < b.HighShardCount()) {
    uint32_t ha = a.HighShardAt(i).high32;
    uint32_t hb = b.HighShardAt(j).high32;
    if (ha < hb) {
      i++;
    } else if (ha > hb) {
      j++;
    } else {
      Roaring32 s = Roaring32And(*a.HighShardAt(i).shard, *b.HighShardAt(j).shard);
      if (!s.Empty()) out->AppendHighShard(ha, std::move(s));
      i++;
      j++;
    }
  }
  out->RecomputeCardinality();
  return out;
}

RoaringBitmap* BitmapOr(const RoaringBitmap& a, const RoaringBitmap& b) {
  if (a.Empty()) return b.Clone();
  if (b.Empty()) return a.Clone();

  RoaringBitmap* out = AllocBitmap();
  out->LowShard() = Roaring32Or(a.LowShard(), b.LowShard());

  uint32_t i = 0;
  uint32_t j = 0;
  while (i < a.HighShardCount() && j < b.HighShardCount()) {
    uint32_t ha = a.HighShardAt(i).high32;
    uint32_t hb = b.HighShardAt(j).high32;
    if (ha < hb) {
      out->AppendHighShard(ha, a.HighShardAt(i).shard->Clone());
      i++;
    } else if (ha > hb) {
      out->AppendHighShard(hb, b.HighShardAt(j).shard->Clone());
      j++;
    } else {
      out->AppendHighShard(ha, Roaring32Or(*a.HighShardAt(i).shard, *b.HighShardAt(j).shard));
      i++;
      j++;
    }
  }
  while (i < a.HighShardCount()) {
    out->AppendHighShard(a.HighShardAt(i).high32, a.HighShardAt(i).shard->Clone());
    i++;
  }
  while (j < b.HighShardCount()) {
    out->AppendHighShard(b.HighShardAt(j).high32, b.HighShardAt(j).shard->Clone());
    j++;
  }
  out->RecomputeCardinality();
  return out;
}

RoaringBitmap* BitmapXor(const RoaringBitmap& a, const RoaringBitmap& b) {
  if (a.Empty()) return b.Clone();
  if (b.Empty()) return a.Clone();

  RoaringBitmap* out = AllocBitmap();
  out->LowShard() = Roaring32Xor(a.LowShard(), b.LowShard());

  uint32_t i = 0;
  uint32_t j = 0;
  while (i < a.HighShardCount() && j < b.HighShardCount()) {
    uint32_t ha = a.HighShardAt(i).high32;
    uint32_t hb = b.HighShardAt(j).high32;
    if (ha < hb) {
      out->AppendHighShard(ha, a.HighShardAt(i).shard->Clone());
      i++;
    } else if (ha > hb) {
      out->AppendHighShard(hb, b.HighShardAt(j).shard->Clone());
      j++;
    } else {
      Roaring32 s = Roaring32Xor(*a.HighShardAt(i).shard, *b.HighShardAt(j).shard);
      if (!s.Empty()) out->AppendHighShard(ha, std::move(s));
      i++;
      j++;
    }
  }
  while (i < a.HighShardCount()) {
    out->AppendHighShard(a.HighShardAt(i).high32, a.HighShardAt(i).shard->Clone());
    i++;
  }
  while (j < b.HighShardCount()) {
    out->AppendHighShard(b.HighShardAt(j).high32, b.HighShardAt(j).shard->Clone());
    j++;
  }
  out->RecomputeCardinality();
  return out;
}

RoaringBitmap* BitmapAndNot(const RoaringBitmap& a, const RoaringBitmap& b) {
  if (a.Empty()) return AllocBitmap();
  if (b.Empty()) return a.Clone();

  RoaringBitmap* out = AllocBitmap();
  out->LowShard() = Roaring32AndNot(a.LowShard(), b.LowShard());

  uint32_t i = 0;
  uint32_t j = 0;
  while (i < a.HighShardCount() && j < b.HighShardCount()) {
    uint32_t ha = a.HighShardAt(i).high32;
    uint32_t hb = b.HighShardAt(j).high32;
    if (ha < hb) {
      out->AppendHighShard(ha, a.HighShardAt(i).shard->Clone());
      i++;
    } else if (ha > hb) {
      j++;
    } else {
      Roaring32 s = Roaring32AndNot(*a.HighShardAt(i).shard, *b.HighShardAt(j).shard);
      if (!s.Empty()) out->AppendHighShard(ha, std::move(s));
      i++;
      j++;
    }
  }
  while (i < a.HighShardCount()) {
    out->AppendHighShard(a.HighShardAt(i).high32, a.HighShardAt(i).shard->Clone());
    i++;
  }
  out->RecomputeCardinality();
  return out;
}

RoaringBitmap* BitmapNot(const RoaringBitmap& a, uint64_t range_start, uint64_t range_end) {
  RoaringBitmap* out = AllocBitmap();
  if (range_start > range_end) return out;
  out->AddRange(range_start, range_end);
  if (a.Empty()) return out;
  RoaringBitmap* diff = BitmapAndNot(*out, a);
  DestroyBitmap(out);
  return diff;
}

RoaringBitmap* BitmapMultiOp(BitmapOpType op, const std::vector<const RoaringBitmap*>& inputs,
                             uint64_t not_start, uint64_t not_end) {
  if (inputs.empty()) return AllocBitmap();

  if (op == BitmapOpType::kNot) {
    if (!inputs[0]) {
      RoaringBitmap empty;
      return BitmapNot(empty, not_start, not_end);
    }
    return BitmapNot(*inputs[0], not_start, not_end);
  }

  if (op == BitmapOpType::kAnd) {
    std::vector<const RoaringBitmap*> sorted;
    sorted.reserve(inputs.size());
    for (const auto* bm : inputs) {
      if (!bm || bm->Empty()) return AllocBitmap();  // Short-circuit empty
      sorted.push_back(bm);
    }
    // Sort by cardinality ascending for early exit & minimal intermediate size.
    std::sort(sorted.begin(), sorted.end(), [](const RoaringBitmap* x, const RoaringBitmap* y) {
      return x->Cardinality() < y->Cardinality();
    });
    if (sorted.size() == 1) return sorted[0]->Clone();
    RoaringBitmap* acc = BitmapAnd(*sorted[0], *sorted[1]);
    for (size_t i = 2; i < sorted.size() && !acc->Empty(); i++) {
      RoaringBitmap* next = BitmapAnd(*acc, *sorted[i]);
      DestroyBitmap(acc);
      acc = next;
    }
    return acc;
  }

  if (op == BitmapOpType::kOr || op == BitmapOpType::kXor || op == BitmapOpType::kSymDiff) {
    struct MergeItem {
      const RoaringBitmap* bm;
      bool owned;
      uint64_t card;
      bool operator>(const MergeItem& o) const { return card > o.card; }
    };
    std::priority_queue<MergeItem, std::vector<MergeItem>, std::greater<MergeItem>> pq;
    for (const auto* bm : inputs) {
      if (bm && !bm->Empty()) {
        pq.push(MergeItem{bm, false, bm->Cardinality()});
      }
    }
    if (pq.empty()) return AllocBitmap();
    const bool is_or = (op == BitmapOpType::kOr);
    while (pq.size() > 1) {
      MergeItem a = pq.top();
      pq.pop();
      MergeItem b = pq.top();
      pq.pop();
      RoaringBitmap* merged = is_or ? BitmapOr(*a.bm, *b.bm) : BitmapXor(*a.bm, *b.bm);
      if (a.owned) DestroyBitmap(const_cast<RoaringBitmap*>(a.bm));
      if (b.owned) DestroyBitmap(const_cast<RoaringBitmap*>(b.bm));
      if (!merged->Empty()) {
        pq.push(MergeItem{merged, true, merged->Cardinality()});
      } else {
        DestroyBitmap(merged);
      }
    }
    if (pq.empty()) return AllocBitmap();
    MergeItem top = pq.top();
    return top.owned ? const_cast<RoaringBitmap*>(top.bm) : top.bm->Clone();
  }

  if (op == BitmapOpType::kDiff) {
    if (!inputs[0] || inputs[0]->Empty()) return AllocBitmap();
    RoaringBitmap* acc = inputs[0]->Clone();
    for (size_t i = 1; i < inputs.size() && !acc->Empty(); i++) {
      if (!inputs[i] || inputs[i]->Empty()) continue;
      RoaringBitmap* next = BitmapAndNot(*acc, *inputs[i]);
      DestroyBitmap(acc);
      acc = next;
    }
    return acc;
  }

  if (op == BitmapOpType::kAndOr) {
    if (!inputs[0] || inputs[0]->Empty() || inputs.size() < 2) return AllocBitmap();
    // Avoid materializing a huge RHS union when k1 is selective:
    // compute (k1 & k2) | (k1 & k3) | ... directly, with early exit if acc == k1.
    const RoaringBitmap& lhs = *inputs[0];
    uint64_t lhs_card = lhs.Cardinality();
    RoaringBitmap* acc = AllocBitmap();
    for (size_t i = 1; i < inputs.size() && acc->Cardinality() < lhs_card; i++) {
      if (!inputs[i] || inputs[i]->Empty()) continue;
      RoaringBitmap* part = BitmapAnd(lhs, *inputs[i]);
      if (!part->Empty()) {
        RoaringBitmap* next = BitmapOr(*acc, *part);
        DestroyBitmap(acc);
        acc = next;
      }
      DestroyBitmap(part);
    }
    return acc;
  }

  return AllocBitmap();
}

// ======================================================================
// Zero-materialization analytics
// ======================================================================

uint64_t BitmapAndCard(const RoaringBitmap& a, const RoaringBitmap& b) {
  if (a.Empty() || b.Empty()) return 0;
  uint64_t total = 0;
  if (!a.LowShard().Empty() && !b.LowShard().Empty()) {
    total += Roaring32AndCard(a.LowShard(), b.LowShard());
  }
  uint32_t i = 0;
  uint32_t j = 0;
  while (i < a.HighShardCount() && j < b.HighShardCount()) {
    uint32_t ha = a.HighShardAt(i).high32;
    uint32_t hb = b.HighShardAt(j).high32;
    if (ha < hb) i++;
    else if (ha > hb) j++;
    else {
      total += Roaring32AndCard(*a.HighShardAt(i).shard, *b.HighShardAt(j).shard);
      i++;
      j++;
    }
  }
  return total;
}

uint64_t BitmapOrCard(const RoaringBitmap& a, const RoaringBitmap& b) {
  uint64_t inter = BitmapAndCard(a, b);
  return (a.Cardinality() - inter) + b.Cardinality();
}

uint64_t BitmapXorCard(const RoaringBitmap& a, const RoaringBitmap& b) {
  uint64_t inter = BitmapAndCard(a, b);
  return (a.Cardinality() - inter) + (b.Cardinality() - inter);
}

uint64_t BitmapAndNotCard(const RoaringBitmap& a, const RoaringBitmap& b) {
  return a.Cardinality() - BitmapAndCard(a, b);
}

uint64_t BitmapMultiOpCard(BitmapOpType op, const std::vector<const RoaringBitmap*>& inputs) {
  if (inputs.empty()) return 0;

  // 2-way fast paths: 100% zero allocation!
  if (inputs.size() == 1) {
    if (op == BitmapOpType::kAndOr) return 0;
    return inputs[0] ? inputs[0]->Cardinality() : 0;
  }
  if (inputs.size() == 2) {
    const RoaringBitmap empty;
    const RoaringBitmap& a = inputs[0] ? *inputs[0] : empty;
    const RoaringBitmap& b = inputs[1] ? *inputs[1] : empty;
    switch (op) {
      case BitmapOpType::kAnd:
      case BitmapOpType::kAndOr:
        return BitmapAndCard(a, b);
      case BitmapOpType::kOr:
        return BitmapOrCard(a, b);
      case BitmapOpType::kXor:
      case BitmapOpType::kSymDiff:
        return BitmapXorCard(a, b);
      case BitmapOpType::kDiff:
        return BitmapAndNotCard(a, b);
      case BitmapOpType::kNot:
        return 0;
    }
  }

  // N-way (N >= 3):
  // For AND: sort ascending, compute intermediate up to N-2, then zero-alloc AndCard with last!
  if (op == BitmapOpType::kAnd) {
    std::vector<const RoaringBitmap*> sorted;
    sorted.reserve(inputs.size());
    for (const auto* bm : inputs) {
      if (!bm || bm->Empty()) return 0;
      sorted.push_back(bm);
    }
    std::sort(sorted.begin(), sorted.end(), [](const RoaringBitmap* x, const RoaringBitmap* y) {
      return x->Cardinality() < y->Cardinality();
    });
    RoaringBitmap* acc = BitmapAnd(*sorted[0], *sorted[1]);
    for (size_t i = 2; i + 1 < sorted.size() && !acc->Empty(); i++) {
      RoaringBitmap* next = BitmapAnd(*acc, *sorted[i]);
      DestroyBitmap(acc);
      acc = next;
    }
    uint64_t card = acc->Empty() ? 0 : BitmapAndCard(*acc, *sorted.back());
    DestroyBitmap(acc);
    return card;
  }

  RoaringBitmap* tmp = BitmapMultiOp(op, inputs);
  uint64_t card = tmp->Cardinality();
  DestroyBitmap(tmp);
  return card;
}

bool BitmapIntersects(const RoaringBitmap& a, const RoaringBitmap& b) {
  if (a.Empty() || b.Empty()) return false;
  if (!a.LowShard().Empty() && !b.LowShard().Empty()) {
    if (Roaring32Intersects(a.LowShard(), b.LowShard())) return true;
  }
  uint32_t i = 0;
  uint32_t j = 0;
  while (i < a.HighShardCount() && j < b.HighShardCount()) {
    uint32_t ha = a.HighShardAt(i).high32;
    uint32_t hb = b.HighShardAt(j).high32;
    if (ha < hb) i++;
    else if (ha > hb) j++;
    else {
      if (Roaring32Intersects(*a.HighShardAt(i).shard, *b.HighShardAt(j).shard)) return true;
      i++;
      j++;
    }
  }
  return false;
}

bool BitmapIsSubset(const RoaringBitmap& a, const RoaringBitmap& b) {
  if (a.Empty()) return true;
  if (a.Cardinality() > b.Cardinality()) return false;
  if (!a.LowShard().Empty()) {
    if (!Roaring32IsSubset(a.LowShard(), b.LowShard())) return false;
  }
  uint32_t i = 0;
  uint32_t j = 0;
  while (i < a.HighShardCount()) {
    if (j >= b.HighShardCount()) return false;
    uint32_t ha = a.HighShardAt(i).high32;
    uint32_t hb = b.HighShardAt(j).high32;
    if (ha < hb) return false;
    if (ha > hb) {
      j++;
    } else {
      if (!Roaring32IsSubset(*a.HighShardAt(i).shard, *b.HighShardAt(j).shard)) return false;
      i++;
      j++;
    }
  }
  return true;
}

double BitmapJaccard(const RoaringBitmap& a, const RoaringBitmap& b) {
  if (a.Empty() && b.Empty()) return 1.0;
  if (a.Empty() || b.Empty()) return 0.0;
  uint64_t inter = BitmapAndCard(a, b);
  uint64_t uni = (a.Cardinality() - inter) + b.Cardinality();
  if (uni == 0) return 1.0;
  return static_cast<double>(inter) / static_cast<double>(uni);
}

}  // namespace gemini_bitmap
