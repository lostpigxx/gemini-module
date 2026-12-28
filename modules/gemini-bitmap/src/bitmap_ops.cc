#include "bitmap_ops.h"

#include <algorithm>
#include <cstring>
#include <memory>
#include <new>
#include <queue>
#include <utility>

#include "gemini_alloc.h"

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

void BitmapAndInto(RoaringBitmap* dst, const RoaringBitmap& a, const RoaringBitmap& b) {
  if (!dst) return;
  if (dst == &a || dst == &b) {
    RoaringBitmap tmp;
    BitmapAndInto(&tmp, a, b);
    *dst = std::move(tmp);
    return;
  }
  if (a.Empty() || b.Empty()) {
    dst->Clear();
    return;
  }

  if (!a.LowShard().Empty() && !b.LowShard().Empty()) {
    dst->LowShard().AssignAnd(a.LowShard(), b.LowShard());
  } else {
    dst->LowShard().Clear();
  }

  if (dst->HighShardCount() > 0) dst->ClearHighShards();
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
      if (!s.Empty()) dst->AppendHighShard(ha, std::move(s));
      i++;
      j++;
    }
  }
  dst->RecomputeCardinality();
}

RoaringBitmap* BitmapAnd(const RoaringBitmap& a, const RoaringBitmap& b) {
  RoaringBitmap* out = AllocBitmap();
  BitmapAndInto(out, a, b);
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
  const uint32_t na = a.HighShardCount();
  const uint32_t nb = b.HighShardCount();
  if (na == 0 || nb == 0) return total;

  if (na > nb * 16ULL || nb > na * 16ULL) {
    const RoaringBitmap& small = (na <= nb) ? a : b;
    const RoaringBitmap& big = (na <= nb) ? b : a;
    const uint32_t ns = small.HighShardCount();
    const uint32_t nb_cnt = big.HighShardCount();
    uint32_t j = 0;
    for (uint32_t i = 0; i < ns && j < nb_cnt; i++) {
      uint32_t hs = small.HighShardAt(i).high32;
      j = GallopLowerBoundIndex(j, nb_cnt, hs, [&](uint32_t idx) { return big.HighShardAt(idx).high32; });
      if (j < nb_cnt && big.HighShardAt(j).high32 == hs) {
        total += Roaring32AndCard(*small.HighShardAt(i).shard, *big.HighShardAt(j).shard);
        j++;
      }
    }
    return total;
  }

  uint32_t i = 0;
  uint32_t j = 0;
  while (i < na && j < nb) {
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

namespace {

#ifdef GEMINI_TESTING
BitmapOpCardVisitStats g_last_opcard_visits;
#endif

bool AdvanceHighShardCursor(const RoaringBitmap& bm, uint32_t* pos, uint32_t target_hi) {
  const uint32_t n = bm.HighShardCount();
  uint32_t p = GallopLowerBoundIndex(*pos, n, target_hi,
                                     [&](uint32_t idx) { return bm.HighShardAt(idx).high32; });
  *pos = p;
  return p < n && bm.HighShardAt(p).high32 == target_hi;
}

bool AdvanceContainerCursor(const Roaring32& shard, uint32_t* pos, uint16_t target_key) {
  const uint32_t n = shard.NumContainers();
  uint32_t p = GallopLowerBoundIndex(*pos, n, target_key,
                                     [&](uint32_t idx) { return shard.KeyAt(idx); });
  *pos = p;
  return p < n && shard.KeyAt(p) == target_key;
}

uint32_t ContainerMultiAndCard(const std::vector<const Container*>& conts, uint64_t* words) {
  size_t best = 0;
  uint32_t min_card = conts[0]->Cardinality();
  for (size_t i = 1; i < conts.size(); i++) {
    uint32_t c = conts[i]->Cardinality();
    if (c < min_card) {
      min_card = c;
      best = i;
    }
  }
  if (min_card == 0) return 0;
  if (conts[best]->type == ContainerType::kArray) {
    const auto* ac = conts[best]->AsArray();
    uint32_t count = 0;
    for (uint16_t i = 0; i < ac->size; i++) {
      uint16_t v = ac->data[i];
      bool in_all = true;
      for (size_t k = 0; k < conts.size(); k++) {
        if (k != best && !conts[k]->Contains(v)) {
          in_all = false;
          break;
        }
      }
      if (in_all) count++;
    }
    return count;
  }
  std::memset(words, 0, kBitsetWords * sizeof(uint64_t));
  ContainerOrIntoBitset(*conts[best], words);
  for (size_t k = 0; k < conts.size(); k++) {
    if (k != best) ContainerAndIntoBitset(*conts[k], words);
  }
  return BitsetPopcnt(words);
}

uint32_t ContainerMultiOrCard(const std::vector<const Container*>& conts, uint64_t* words) {
  for (const auto* c : conts) {
    if (c->Cardinality() == kContainerMaxCard) return kContainerMaxCard;
  }
  std::memset(words, 0, kBitsetWords * sizeof(uint64_t));
  for (const auto* c : conts) {
    ContainerOrIntoBitset(*c, words);
  }
  return BitsetPopcnt(words);
}

uint32_t ContainerMultiXorCard(const std::vector<const Container*>& conts, uint64_t* words) {
  std::memset(words, 0, kBitsetWords * sizeof(uint64_t));
  for (const auto* c : conts) {
    ContainerXorIntoBitset(*c, words);
  }
  return BitsetPopcnt(words);
}

uint32_t ContainerMultiAndOrCard(const Container& lhs, const std::vector<const Container*>& rhs, uint64_t* words) {
  for (const auto* r : rhs) {
    if (r->Cardinality() == kContainerMaxCard) return lhs.Cardinality();
  }
  if (lhs.type == ContainerType::kArray && rhs.size() <= 8) {
    const auto* ac = lhs.AsArray();
    uint32_t count = 0;
    for (uint16_t i = 0; i < ac->size; i++) {
      uint16_t v = ac->data[i];
      for (const auto* r : rhs) {
        if (r->Contains(v)) {
          count++;
          break;
        }
      }
    }
    return count;
  }
  std::memset(words, 0, kBitsetWords * sizeof(uint64_t));
  for (const auto* r : rhs) {
    ContainerOrIntoBitset(*r, words);
  }
  return ContainerAndBitsetCard(lhs, words);
}

uint64_t Roaring32MultiAndCard(const std::vector<const Roaring32*>& shards, uint64_t* words) {
  if (shards.empty()) return 0;
  if (shards.size() == 1) return shards[0]->Cardinality();
  if (shards.size() == 2) return Roaring32AndCard(*shards[0], *shards[1]);

  size_t driver = 0;
  uint32_t min_cnt = shards[0]->NumContainers();
  for (size_t i = 1; i < shards.size(); i++) {
    if (shards[i]->NumContainers() < min_cnt) {
      min_cnt = shards[i]->NumContainers();
      driver = i;
    }
  }
  if (min_cnt == 0) return 0;

  std::vector<uint32_t> pos(shards.size(), 0);
  std::vector<const Container*> group;
  group.reserve(shards.size());
  uint64_t total = 0;
  const Roaring32& drv = *shards[driver];
  for (uint32_t i = 0; i < drv.NumContainers(); i++) {
    uint16_t key = drv.KeyAt(i);
    group.clear();
    group.push_back(&drv.ContainerAt(i));
    bool ok = true;
    for (size_t k = 0; k < shards.size(); k++) {
      if (k == driver) continue;
      if (!AdvanceContainerCursor(*shards[k], &pos[k], key)) {
        ok = false;
        break;
      }
      group.push_back(&shards[k]->ContainerAt(pos[k]));
      pos[k]++;
    }
    if (ok) {
      total += ContainerMultiAndCard(group, words);
    }
  }
  return total;
}

uint64_t Roaring32MultiOrXorCard(const std::vector<const Roaring32*>& shards, bool is_xor, uint64_t* words) {
  if (shards.empty()) return 0;
  if (shards.size() == 1) return shards[0]->Cardinality();
  if (shards.size() == 2) {
    return is_xor ? Roaring32XorCard(*shards[0], *shards[1]) : Roaring32OrCard(*shards[0], *shards[1]);
  }

  struct HeapItem {
    uint16_t key;
    size_t shard_idx;
    uint32_t cont_idx;
    bool operator>(const HeapItem& o) const { return key > o.key; }
  };
  std::priority_queue<HeapItem, std::vector<HeapItem>, std::greater<HeapItem>> pq;
  for (size_t i = 0; i < shards.size(); i++) {
    if (shards[i]->NumContainers() > 0) {
      pq.push(HeapItem{shards[i]->KeyAt(0), i, 0});
    }
  }
  std::vector<const Container*> group;
  group.reserve(shards.size());
  uint64_t total = 0;
  while (!pq.empty()) {
    uint16_t cur_key = pq.top().key;
    group.clear();
    while (!pq.empty() && pq.top().key == cur_key) {
      HeapItem it = pq.top();
      pq.pop();
      group.push_back(&shards[it.shard_idx]->ContainerAt(it.cont_idx));
      if (it.cont_idx + 1 < shards[it.shard_idx]->NumContainers()) {
        pq.push(HeapItem{shards[it.shard_idx]->KeyAt(it.cont_idx + 1), it.shard_idx, it.cont_idx + 1});
      }
    }
    if (group.size() == 1) {
      total += group[0]->Cardinality();
    } else if (group.size() == 2) {
      total += is_xor ? ContainerXorCard(*group[0], *group[1]) : ContainerOrCard(*group[0], *group[1]);
    } else {
      total += is_xor ? ContainerMultiXorCard(group, words) : ContainerMultiOrCard(group, words);
    }
  }
  return total;
}

uint64_t Roaring32MultiAndOrCard(const Roaring32& lhs, const std::vector<const Roaring32*>& rhs,
                                 uint64_t* words) {
  if (lhs.Empty() || rhs.empty()) return 0;
  if (rhs.size() == 1) return Roaring32AndCard(lhs, *rhs[0]);

  struct ContHeapItem {
    uint16_t key;
    size_t rhs_idx;
    uint32_t pos;
    bool operator>(const ContHeapItem& o) const { return key > o.key; }
  };
  std::priority_queue<ContHeapItem, std::vector<ContHeapItem>, std::greater<ContHeapItem>> pq;
  for (size_t k = 0; k < rhs.size(); k++) {
    if (rhs[k]->NumContainers() > 0) {
      pq.push(ContHeapItem{rhs[k]->KeyAt(0), k, 0});
    }
  }

  std::vector<const Container*> matching;
  matching.reserve(rhs.size());
  const uint32_t lhs_n = lhs.NumContainers();
  const uint64_t lhs_card = lhs.Cardinality();
  uint32_t lhs_pos = 0;
  uint64_t total = 0;

  while (!pq.empty() && lhs_pos < lhs_n && total < lhs_card) {
    uint16_t target = pq.top().key;
    lhs_pos = GallopLowerBoundIndex(lhs_pos, lhs_n, target, [&](uint32_t i) {
#ifdef GEMINI_TESTING
      g_last_opcard_visits.lhs_container_key_reads++;
#endif
      return lhs.KeyAt(i);
    });
    if (lhs_pos >= lhs_n) break;

#ifdef GEMINI_TESTING
    g_last_opcard_visits.lhs_container_key_reads++;
#endif
    uint16_t lk = lhs.KeyAt(lhs_pos);
    if (lk > target) {
      while (!pq.empty() && pq.top().key < lk) {
        ContHeapItem it = pq.top();
        pq.pop();
        const Roaring32& rs = *rhs[it.rhs_idx];
        uint32_t next_p = GallopLowerBoundIndex(it.pos + 1, rs.NumContainers(), lk,
                                                [&](uint32_t i) { return rs.KeyAt(i); });
        if (next_p < rs.NumContainers()) {
          pq.push(ContHeapItem{rs.KeyAt(next_p), it.rhs_idx, next_p});
        }
      }
      continue;
    }

    matching.clear();
    while (!pq.empty() && pq.top().key == lk) {
      ContHeapItem it = pq.top();
      pq.pop();
      const Roaring32& rs = *rhs[it.rhs_idx];
      matching.push_back(&rs.ContainerAt(it.pos));
      if (it.pos + 1 < rs.NumContainers()) {
        pq.push(ContHeapItem{rs.KeyAt(it.pos + 1), it.rhs_idx, it.pos + 1});
      }
    }
#ifdef GEMINI_TESTING
    g_last_opcard_visits.lhs_container_visits++;
#endif
    const Container& lc = lhs.ContainerAt(lhs_pos);
    if (matching.size() == 1) {
      total += ContainerAndCard(lc, *matching[0]);
    } else {
      total += ContainerMultiAndOrCard(lc, matching, words);
    }
    lhs_pos++;
  }
  return total;
}

}  // namespace

#ifdef GEMINI_TESTING
BitmapOpCardVisitStats GetLastOpCardVisitStats() { return g_last_opcard_visits; }
#endif

uint64_t BitmapMultiOpCard(BitmapOpType op, const std::vector<const RoaringBitmap*>& inputs) {
#ifdef GEMINI_TESTING
  g_last_opcard_visits = {};
#endif
  if (inputs.empty() || op == BitmapOpType::kNot) return 0;

  if (op == BitmapOpType::kAnd) {
    std::vector<const RoaringBitmap*> active;
    active.reserve(inputs.size());
    for (const auto* bm : inputs) {
      if (!bm || bm->Empty()) return 0;
      active.push_back(bm);
    }
    std::sort(active.begin(), active.end());
    active.erase(std::unique(active.begin(), active.end()), active.end());
    if (active.size() == 1) return active[0]->Cardinality();
    if (active.size() == 2) return BitmapAndCard(*active[0], *active[1]);

    auto words = std::make_unique<uint64_t[]>(kBitsetWords);
    uint64_t total = 0;

    bool all_low = true;
    for (const auto* bm : active) {
      if (bm->LowShard().Empty()) {
        all_low = false;
        break;
      }
    }
    if (all_low) {
      std::vector<const Roaring32*> low_shards;
      low_shards.reserve(active.size());
      for (const auto* bm : active) low_shards.push_back(&bm->LowShard());
      total += Roaring32MultiAndCard(low_shards, words.get());
    }

    size_t driver = 0;
    uint32_t min_high = active[0]->HighShardCount();
    for (size_t i = 1; i < active.size(); i++) {
      if (active[i]->HighShardCount() < min_high) {
        min_high = active[i]->HighShardCount();
        driver = i;
      }
    }
    if (min_high > 0) {
      std::vector<uint32_t> pos(active.size(), 0);
      std::vector<const Roaring32*> shards;
      shards.reserve(active.size());
      const RoaringBitmap& drv = *active[driver];
      for (uint32_t i = 0; i < drv.HighShardCount(); i++) {
        uint32_t hi = drv.HighShardAt(i).high32;
        shards.clear();
        shards.push_back(drv.HighShardAt(i).shard);
        bool ok = true;
        for (size_t k = 0; k < active.size(); k++) {
          if (k == driver) continue;
          if (!AdvanceHighShardCursor(*active[k], &pos[k], hi)) {
            ok = false;
            break;
          }
          shards.push_back(active[k]->HighShardAt(pos[k]).shard);
          pos[k]++;
        }
        if (ok) {
          total += Roaring32MultiAndCard(shards, words.get());
        }
      }
    }
    return total;
  }

  if (op == BitmapOpType::kOr || op == BitmapOpType::kXor || op == BitmapOpType::kSymDiff) {
    const bool is_xor = (op != BitmapOpType::kOr);
    std::vector<const RoaringBitmap*> active;
    active.reserve(inputs.size());
    for (const auto* bm : inputs) {
      if (bm && !bm->Empty()) active.push_back(bm);
    }
    if (active.empty()) return 0;

    std::sort(active.begin(), active.end());
    if (!is_xor) {
      active.erase(std::unique(active.begin(), active.end()), active.end());
    } else {
      size_t write = 0;
      for (size_t i = 0; i < active.size();) {
        size_t j = i + 1;
        while (j < active.size() && active[j] == active[i]) j++;
        if (((j - i) & 1U) != 0) active[write++] = active[i];
        i = j;
      }
      active.resize(write);
    }

    if (active.empty()) return 0;
    if (active.size() == 1) return active[0]->Cardinality();
    if (active.size() == 2) {
      return is_xor ? BitmapXorCard(*active[0], *active[1]) : BitmapOrCard(*active[0], *active[1]);
    }

    auto words = std::make_unique<uint64_t[]>(kBitsetWords);
    uint64_t total = 0;

    std::vector<const Roaring32*> low_shards;
    low_shards.reserve(active.size());
    for (const auto* bm : active) {
      if (!bm->LowShard().Empty()) low_shards.push_back(&bm->LowShard());
    }
    if (!low_shards.empty()) {
      total += Roaring32MultiOrXorCard(low_shards, is_xor, words.get());
    }

    struct ShardHeapItem {
      uint32_t high32;
      size_t bm_idx;
      uint32_t shard_idx;
      bool operator>(const ShardHeapItem& o) const { return high32 > o.high32; }
    };
    std::priority_queue<ShardHeapItem, std::vector<ShardHeapItem>, std::greater<ShardHeapItem>> pq;
    for (size_t i = 0; i < active.size(); i++) {
      if (active[i]->HighShardCount() > 0) {
        pq.push(ShardHeapItem{active[i]->HighShardAt(0).high32, i, 0});
      }
    }
    std::vector<const Roaring32*> group;
    group.reserve(active.size());
    while (!pq.empty()) {
      uint32_t cur_hi = pq.top().high32;
      group.clear();
      while (!pq.empty() && pq.top().high32 == cur_hi) {
        ShardHeapItem it = pq.top();
        pq.pop();
        group.push_back(active[it.bm_idx]->HighShardAt(it.shard_idx).shard);
        if (it.shard_idx + 1 < active[it.bm_idx]->HighShardCount()) {
          pq.push(ShardHeapItem{active[it.bm_idx]->HighShardAt(it.shard_idx + 1).high32,
                                it.bm_idx, it.shard_idx + 1});
        }
      }
      total += Roaring32MultiOrXorCard(group, is_xor, words.get());
    }
    return total;
  }

  if (op == BitmapOpType::kDiff || op == BitmapOpType::kAndOr) {
    const bool is_and_or = (op == BitmapOpType::kAndOr);
    if (!inputs[0] || inputs[0]->Empty()) return 0;
    if (is_and_or && inputs.size() < 2) return 0;
    const RoaringBitmap* lhs = inputs[0];

    std::vector<const RoaringBitmap*> rhs;
    rhs.reserve(inputs.size() - 1);
    for (size_t i = 1; i < inputs.size(); i++) {
      const auto* bm = inputs[i];
      if (!bm || bm->Empty()) continue;
      if (bm == lhs) return is_and_or ? lhs->Cardinality() : 0;
      rhs.push_back(bm);
    }
    std::sort(rhs.begin(), rhs.end());
    rhs.erase(std::unique(rhs.begin(), rhs.end()), rhs.end());

    if (rhs.empty()) return is_and_or ? 0 : lhs->Cardinality();
    if (rhs.size() == 1) {
      return is_and_or ? BitmapAndCard(*lhs, *rhs[0]) : BitmapAndNotCard(*lhs, *rhs[0]);
    }

    auto words = std::make_unique<uint64_t[]>(kBitsetWords);
    uint64_t and_or_total = 0;
    const uint64_t lhs_card = lhs->Cardinality();

    if (!lhs->LowShard().Empty()) {
      std::vector<const Roaring32*> rhs_low;
      rhs_low.reserve(rhs.size());
      for (const auto* bm : rhs) {
        if (!bm->LowShard().Empty()) rhs_low.push_back(&bm->LowShard());
      }
      if (!rhs_low.empty()) {
        and_or_total += Roaring32MultiAndOrCard(lhs->LowShard(), rhs_low, words.get());
      }
    }

    if (lhs->HighShardCount() > 0 && and_or_total < lhs_card) {
      struct HighHeapItem {
        uint32_t high32;
        size_t rhs_idx;
        uint32_t pos;
        bool operator>(const HighHeapItem& o) const { return high32 > o.high32; }
      };
      std::priority_queue<HighHeapItem, std::vector<HighHeapItem>, std::greater<HighHeapItem>> pq;
      for (size_t k = 0; k < rhs.size(); k++) {
        if (rhs[k]->HighShardCount() > 0) {
          pq.push(HighHeapItem{rhs[k]->HighShardAt(0).high32, k, 0});
        }
      }

      std::vector<const Roaring32*> matching;
      matching.reserve(rhs.size());
      const uint32_t lhs_n = lhs->HighShardCount();
      uint32_t lhs_pos = 0;

      while (!pq.empty() && lhs_pos < lhs_n && and_or_total < lhs_card) {
        uint32_t target = pq.top().high32;
        lhs_pos = GallopLowerBoundIndex(lhs_pos, lhs_n, target, [&](uint32_t i) {
#ifdef GEMINI_TESTING
          g_last_opcard_visits.lhs_shard_key_reads++;
#endif
          return lhs->HighShardAt(i).high32;
        });
        if (lhs_pos >= lhs_n) break;

#ifdef GEMINI_TESTING
        g_last_opcard_visits.lhs_shard_key_reads++;
#endif
        uint32_t lhi = lhs->HighShardAt(lhs_pos).high32;
        if (lhi > target) {
          while (!pq.empty() && pq.top().high32 < lhi) {
            HighHeapItem it = pq.top();
            pq.pop();
            const RoaringBitmap& rb = *rhs[it.rhs_idx];
            uint32_t next_p = GallopLowerBoundIndex(
                it.pos + 1, rb.HighShardCount(), lhi,
                [&](uint32_t i) { return rb.HighShardAt(i).high32; });
            if (next_p < rb.HighShardCount()) {
              pq.push(HighHeapItem{rb.HighShardAt(next_p).high32, it.rhs_idx, next_p});
            }
          }
          continue;
        }

        matching.clear();
        while (!pq.empty() && pq.top().high32 == lhi) {
          HighHeapItem it = pq.top();
          pq.pop();
          const RoaringBitmap& rb = *rhs[it.rhs_idx];
          matching.push_back(rb.HighShardAt(it.pos).shard);
          if (it.pos + 1 < rb.HighShardCount()) {
            pq.push(HighHeapItem{rb.HighShardAt(it.pos + 1).high32, it.rhs_idx, it.pos + 1});
          }
        }
#ifdef GEMINI_TESTING
        g_last_opcard_visits.lhs_shard_visits++;
#endif
        const Roaring32& ls = *lhs->HighShardAt(lhs_pos).shard;
        if (matching.size() == 1) {
          and_or_total += Roaring32AndCard(ls, *matching[0]);
        } else {
          and_or_total += Roaring32MultiAndOrCard(ls, matching, words.get());
        }
        lhs_pos++;
      }
    }
    return is_and_or ? and_or_total : (lhs_card - and_or_total);
  }

  return 0;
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
