#include "bitmap_codec.h"

#include <algorithm>
#include <cstring>
#include <new>
#include <utility>

#include "bitmap_ops.h"
#include "rm_alloc.h"

namespace gemini_bitmap {

namespace {

constexpr uint8_t kChunkFlagReset = 0x01;

inline void PutU8(std::string* out, uint8_t v) {
  out->push_back(static_cast<char>(v));
}

inline void PutU16(std::string* out, uint16_t v) {
  char buf[2];
  buf[0] = static_cast<char>(v & 0xFFU);
  buf[1] = static_cast<char>((v >> 8) & 0xFFU);
  out->append(buf, 2);
}

inline void PutU32(std::string* out, uint32_t v) {
  char buf[4];
  buf[0] = static_cast<char>(v & 0xFFU);
  buf[1] = static_cast<char>((v >> 8) & 0xFFU);
  buf[2] = static_cast<char>((v >> 16) & 0xFFU);
  buf[3] = static_cast<char>((v >> 24) & 0xFFU);
  out->append(buf, 4);
}

inline void PutU64(std::string* out, uint64_t v) {
  PutU32(out, static_cast<uint32_t>(v & 0xFFFFFFFFULL));
  PutU32(out, static_cast<uint32_t>(v >> 32));
}

class Reader {
 public:
  Reader(const char* data, size_t len) : data_(data), len_(len), pos_(0) {}

  size_t Remaining() const { return len_ - pos_; }
  bool AtEnd() const { return pos_ == len_; }

  bool GetU8(uint8_t* v) {
    if (Remaining() < 1) return false;
    *v = static_cast<uint8_t>(data_[pos_++]);
    return true;
  }

  bool GetU16(uint16_t* v) {
    if (Remaining() < 2) return false;
    uint16_t b0 = static_cast<uint8_t>(data_[pos_]);
    uint16_t b1 = static_cast<uint8_t>(data_[pos_ + 1]);
    pos_ += 2;
    *v = static_cast<uint16_t>(b0 | (b1 << 8));
    return true;
  }

  bool GetU32(uint32_t* v) {
    if (Remaining() < 4) return false;
    uint32_t b0 = static_cast<uint8_t>(data_[pos_]);
    uint32_t b1 = static_cast<uint8_t>(data_[pos_ + 1]);
    uint32_t b2 = static_cast<uint8_t>(data_[pos_ + 2]);
    uint32_t b3 = static_cast<uint8_t>(data_[pos_ + 3]);
    pos_ += 4;
    *v = b0 | (b1 << 8) | (b2 << 16) | (b3 << 24);
    return true;
  }

  bool GetU64(uint64_t* v) {
    uint32_t lo = 0;
    uint32_t hi = 0;
    if (!GetU32(&lo) || !GetU32(&hi)) return false;
    *v = static_cast<uint64_t>(lo) | (static_cast<uint64_t>(hi) << 32);
    return true;
  }

 private:
  const char* data_;
  size_t len_;
  size_t pos_;
};

void EncodeContainer(std::string* out, const Container& c) {
  PutU8(out, static_cast<uint8_t>(c.type));
  switch (c.type) {
    case ContainerType::kArray: {
      const auto* ac = c.AsArray();
      PutU16(out, static_cast<uint16_t>(ac->size - 1));
      for (uint16_t i = 0; i < ac->size; i++) PutU16(out, ac->data[i]);
      break;
    }
    case ContainerType::kBitset: {
      const auto* bc = c.AsBitset();
      PutU16(out, static_cast<uint16_t>(bc->card - 1));
      for (size_t i = 0; i < kBitsetWords; i++) PutU64(out, bc->words[i]);
      break;
    }
    case ContainerType::kRun: {
      const auto* rc = c.AsRun();
      PutU16(out, static_cast<uint16_t>(rc->n_runs - 1));
      for (uint16_t i = 0; i < rc->n_runs; i++) {
        PutU16(out, rc->runs[i].start);
        PutU16(out, rc->runs[i].length);
      }
      break;
    }
  }
}

bool DecodeContainer(Reader* r, Container* out) {
  uint8_t tag = 0;
  if (!r->GetU8(&tag)) return false;
  if (tag == static_cast<uint8_t>(ContainerType::kArray)) {
    uint16_t cnt_m1 = 0;
    if (!r->GetU16(&cnt_m1)) return false;
    uint32_t count = static_cast<uint32_t>(cnt_m1) + 1;
    if (count > kArrayMaxSize || r->Remaining() < count * 2) return false;
    std::vector<uint16_t> vals(count);
    for (uint32_t i = 0; i < count; i++) {
      if (!r->GetU16(&vals[i])) return false;
      if (i > 0 && vals[i] <= vals[i - 1]) return false;  // Must be strictly sorted
    }
    *out = Container::MakeArrayFromSorted(vals.data(), count);
    return true;
  }
  if (tag == static_cast<uint8_t>(ContainerType::kBitset)) {
    uint16_t card_m1 = 0;
    if (!r->GetU16(&card_m1)) return false;
    if (r->Remaining() < kBitsetWords * 8) return false;
    uint64_t words[kBitsetWords];
    for (size_t i = 0; i < kBitsetWords; i++) {
      if (!r->GetU64(&words[i])) return false;
    }
    uint32_t actual_card = BitsetPopcnt(words);
    if (actual_card == 0 || actual_card != static_cast<uint32_t>(card_m1) + 1) return false;
    *out = Container::MakeBitsetFromWords(words, actual_card);
    out->Normalize();
    return true;
  }
  if (tag == static_cast<uint8_t>(ContainerType::kRun)) {
    uint16_t n_runs_m1 = 0;
    if (!r->GetU16(&n_runs_m1)) return false;
    uint32_t n_runs = static_cast<uint32_t>(n_runs_m1) + 1;
    if (n_runs > 32768 || r->Remaining() < n_runs * 4) return false;
    std::vector<Run16> runs(n_runs);
    uint32_t card = 0;
    for (uint32_t i = 0; i < n_runs; i++) {
      if (!r->GetU16(&runs[i].start) || !r->GetU16(&runs[i].length)) return false;
      if (runs[i].End() > 65535) return false;
      if (i > 0 && runs[i].start <= runs[i - 1].End() + 1) return false;
      card += runs[i].Card();
    }
    *out = Container::MakeRunFromRuns(runs.data(), static_cast<uint16_t>(n_runs), card);
    out->Normalize();
    return true;
  }
  return false;
}

void EncodeShard(std::string* out, uint32_t high32, const Roaring32& shard) {
  PutU32(out, high32);
  PutU32(out, shard.NumContainers());
  for (uint32_t i = 0; i < shard.NumContainers(); i++) {
    PutU16(out, shard.KeyAt(i));
    EncodeContainer(out, shard.ContainerAt(i));
  }
}

size_t EstimateContainerEncodedBytes(const Container& c) {
  switch (c.type) {
    case ContainerType::kArray:
      return 3 + static_cast<size_t>(c.AsArray()->size) * 2;
    case ContainerType::kBitset:
      return 3 + kBitsetWords * 8;
    case ContainerType::kRun:
      return 3 + static_cast<size_t>(c.AsRun()->n_runs) * 4;
  }
  return 3;
}

}  // namespace

bool EncodeBitmapHeader(std::string* out, uint64_t num_shards) {
  if (!out || num_shards > kMaxBitmapShards) return false;
  PutU32(out, kBitmapWireMagic);
  if (num_shards <= UINT32_MAX) {
    PutU8(out, kBitmapWireVersion);
    PutU32(out, static_cast<uint32_t>(num_shards));
  } else {
    PutU8(out, kBitmapWireVersionV2);
    PutU64(out, num_shards);
  }
  return true;
}

bool DecodeBitmapHeader(const char* data, size_t len, uint8_t* out_ver,
                        uint64_t* out_num_shards, size_t* out_header_bytes) {
  Reader r(data, len);
  uint32_t magic = 0;
  uint8_t ver = 0;
  if (!r.GetU32(&magic) || magic != kBitmapWireMagic) return false;
  if (!r.GetU8(&ver)) return false;

  uint64_t num_shards = 0;
  size_t header_bytes = 0;
  if (ver == kBitmapWireVersion) {
    uint32_t ns32 = 0;
    if (!r.GetU32(&ns32)) return false;
    num_shards = ns32;
    header_bytes = 9;
  } else if (ver == kBitmapWireVersionV2) {
    if (!r.GetU64(&num_shards)) return false;
    if (num_shards > kMaxBitmapShards) return false;
    header_bytes = 13;
  } else {
    return false;
  }

  if (out_ver) *out_ver = ver;
  if (out_num_shards) *out_num_shards = num_shards;
  if (out_header_bytes) *out_header_bytes = header_bytes;
  return true;
}

std::string EncodeBitmap(const RoaringBitmap& bm) {
  std::string out;
  uint64_t num_shards = ComputeTotalShardCount(!bm.LowShard().Empty(), bm.HighShardCount());
  EncodeBitmapHeader(&out, num_shards);
  if (!bm.LowShard().Empty()) {
    EncodeShard(&out, 0, bm.LowShard());
  }
  for (uint32_t i = 0; i < bm.HighShardCount(); i++) {
    EncodeShard(&out, bm.HighShardAt(i).high32, *bm.HighShardAt(i).shard);
  }
  return out;
}

RoaringBitmap* DecodeBitmap(const char* data, size_t len) {
  uint8_t ver = 0;
  uint64_t num_shards = 0;
  size_t header_bytes = 0;
  if (!DecodeBitmapHeader(data, len, &ver, &num_shards, &header_bytes)) return nullptr;

  Reader r(data + header_bytes, len - header_bytes);
  // Minimum valid encoded shard: high32(4) + n_containers(4) + key16(2) +
  // tag(1) + cnt_m1(2) + 1*uint16(2) = 15 bytes.
  constexpr size_t kMinEncodedShardBytes = 15;
  constexpr size_t kMinEncodedContainerBytes = 7;  // key16(2) + tag(1) + cnt_m1(2) + 1*uint16(2)
  if (r.Remaining() / kMinEncodedShardBytes < num_shards) return nullptr;

  void* mem = RMAlloc(sizeof(RoaringBitmap));
  auto* bm = new (mem) RoaringBitmap();

  uint32_t prev_high = 0;
  for (uint64_t s = 0; s < num_shards; s++) {
    uint32_t high32 = 0;
    uint32_t n_containers = 0;
    if (!r.GetU32(&high32) || !r.GetU32(&n_containers)) {
      DestroyBitmap(bm);
      return nullptr;
    }
    if (s > 0 && high32 <= prev_high) {
      DestroyBitmap(bm);
      return nullptr;
    }
    prev_high = high32;
    if (n_containers == 0 || n_containers > 65536 ||
        r.Remaining() / kMinEncodedContainerBytes < n_containers) {
      DestroyBitmap(bm);
      return nullptr;
    }
    Roaring32 shard;
    uint16_t prev_key = 0;
    for (uint32_t c = 0; c < n_containers; c++) {
      uint16_t key16 = 0;
      if (!r.GetU16(&key16)) {
        DestroyBitmap(bm);
        return nullptr;
      }
      if (c > 0 && key16 <= prev_key) {
        DestroyBitmap(bm);
        return nullptr;
      }
      prev_key = key16;
      Container cont;
      if (!DecodeContainer(&r, &cont)) {
        DestroyBitmap(bm);
        return nullptr;
      }
      shard.AppendContainer(key16, std::move(cont));
    }
    if (high32 == 0) {
      bm->LowShard() = std::move(shard);
    } else {
      bm->AppendHighShard(high32, std::move(shard));
    }
  }
  if (!r.AtEnd()) {
    DestroyBitmap(bm);
    return nullptr;
  }
  bm->RecomputeCardinality();
  return bm;
}

void EncodeBitmapChunksStream(const RoaringBitmap& bm, size_t max_chunk_bytes,
                              ChunkEmitFn emit_fn, void* user_data) {
  if (!emit_fn) return;
  if (max_chunk_bytes < 16384) max_chunk_bytes = 16384;

  std::string cur;
  auto reset_chunk = [&](bool reset_flag) {
    cur.clear();
    PutU32(&cur, kBitmapWireMagic);
    PutU8(&cur, kBitmapWireVersion);
    PutU8(&cur, reset_flag ? kChunkFlagReset : 0);
  };

  reset_chunk(true);
  bool has_records = false;
  bool emitted_any = false;

  auto emit_shard = [&](uint32_t high32, const Roaring32& shard) {
    for (uint32_t i = 0; i < shard.NumContainers(); i++) {
      const Container& c = shard.ContainerAt(i);
      size_t rec_size = 6 + EstimateContainerEncodedBytes(c);
      if (has_records && cur.size() + rec_size > max_chunk_bytes) {
        emit_fn(cur.data(), cur.size(), user_data);
        emitted_any = true;
        reset_chunk(false);
        has_records = false;
      }
      PutU32(&cur, high32);
      PutU16(&cur, shard.KeyAt(i));
      EncodeContainer(&cur, c);
      has_records = true;
    }
  };

  if (!bm.LowShard().Empty()) emit_shard(0, bm.LowShard());
  for (uint32_t s = 0; s < bm.HighShardCount(); s++) {
    emit_shard(bm.HighShardAt(s).high32, *bm.HighShardAt(s).shard);
  }
  if (has_records || !emitted_any) {
    emit_fn(cur.data(), cur.size(), user_data);
  }
}

std::vector<std::string> EncodeBitmapChunks(const RoaringBitmap& bm, size_t max_chunk_bytes) {
  std::vector<std::string> chunks;
  EncodeBitmapChunksStream(
      bm, max_chunk_bytes,
      [](const char* data, size_t len, void* ud) {
        static_cast<std::vector<std::string>*>(ud)->emplace_back(data, len);
      },
      &chunks);
  return chunks;
}

bool DecodeBitmapChunk(const char* data, size_t len, DecodedBitmapChunk* out) {
  out->reset = false;
  out->records.clear();

  Reader r(data, len);
  uint32_t magic = 0;
  uint8_t ver = 0;
  uint8_t flags = 0;
  if (!r.GetU32(&magic) || magic != kBitmapWireMagic) return false;
  if (!r.GetU8(&ver) || ver != kBitmapWireVersion) return false;
  if (!r.GetU8(&flags)) return false;
  if ((flags & ~kChunkFlagReset) != 0) return false;

  std::vector<DecodedBitmapChunkRecord> records;
  while (!r.AtEnd()) {
    uint32_t high32 = 0;
    uint16_t key16 = 0;
    if (!r.GetU32(&high32) || !r.GetU16(&key16)) return false;
    Container c;
    if (!DecodeContainer(&r, &c)) return false;
    records.push_back(DecodedBitmapChunkRecord{high32, key16, std::move(c)});
  }

  out->reset = (flags & kChunkFlagReset) != 0;
  out->records = std::move(records);
  return true;
}

bool ApplyDecodedBitmapChunk(RoaringBitmap* bm, DecodedBitmapChunk* chunk) {
  auto& records = chunk->records;
  const bool had_data = !bm->LowShard().Empty() || bm->HighShardCount() > 0;
  if (chunk->reset) {
    bm->Clear();
  }
  if (records.empty()) {
    return chunk->reset && had_data;
  }

  const bool bm_has_data = !bm->LowShard().Empty() || bm->HighShardCount() > 0;
  auto is_strictly_after_bm = [&](uint32_t high32, uint16_t key16) -> bool {
    if (!bm_has_data) return true;
    if (bm->HighShardCount() > 0) {
      const auto& last_hs = bm->HighShardAt(bm->HighShardCount() - 1);
      if (high32 > last_hs.high32) return true;
      if (high32 == last_hs.high32) {
        return last_hs.shard->Empty() ||
               key16 > last_hs.shard->KeyAt(last_hs.shard->NumContainers() - 1);
      }
      return false;
    }
    if (high32 > 0) return true;
    return key16 > bm->LowShard().KeyAt(bm->LowShard().NumContainers() - 1);
  };

  bool fast_append = is_strictly_after_bm(records[0].high32, records[0].key16);
  for (size_t i = 1; fast_append && i < records.size(); i++) {
    if (records[i].high32 < records[i - 1].high32 ||
        (records[i].high32 == records[i - 1].high32 && records[i].key16 <= records[i - 1].key16)) {
      fast_append = false;
    }
  }

  auto append_sorted_unique = [](RoaringBitmap* target, std::vector<DecodedBitmapChunkRecord>* recs) {
    for (auto& rec : *recs) {
      target->AppendSortedContainer(rec.high32, rec.key16, std::move(rec.container));
    }
  };

  if (fast_append) {
    append_sorted_unique(bm, &records);
    return true;
  }

  // Out-of-order or overlapping chunk: sort by (high32, key16), coalesce
  // duplicate keys, build a sorted bitmap in O(n), and merge once in O(n log n).
  std::sort(records.begin(), records.end(),
            [](const DecodedBitmapChunkRecord& a, const DecodedBitmapChunkRecord& b) {
              if (a.high32 != b.high32) return a.high32 < b.high32;
              return a.key16 < b.key16;
            });

  std::vector<DecodedBitmapChunkRecord> merged_recs;
  merged_recs.reserve(records.size());
  for (auto& rec : records) {
    if (!merged_recs.empty() && merged_recs.back().high32 == rec.high32 &&
        merged_recs.back().key16 == rec.key16) {
      Container combined = ContainerOr(merged_recs.back().container, rec.container);
      combined.Normalize();
      merged_recs.back().container = std::move(combined);
    } else {
      merged_recs.push_back(std::move(rec));
    }
  }

  RoaringBitmap chunk_bm;
  append_sorted_unique(&chunk_bm, &merged_recs);

  if (!bm_has_data) {
    *bm = std::move(chunk_bm);
    return !bm->Empty() || (chunk->reset && had_data);
  }
  if (!chunk->reset && BitmapIsSubset(chunk_bm, *bm)) {
    return false;
  }
  RoaringBitmap* merged = BitmapOr(*bm, chunk_bm);
  *bm = std::move(*merged);
  DestroyBitmap(merged);
  return true;
}

bool ApplyBitmapChunk(RoaringBitmap* bm, const char* data, size_t len) {
  DecodedBitmapChunk chunk;
  if (!DecodeBitmapChunk(data, len, &chunk)) return false;
  ApplyDecodedBitmapChunk(bm, &chunk);
  return true;
}

}  // namespace gemini_bitmap
