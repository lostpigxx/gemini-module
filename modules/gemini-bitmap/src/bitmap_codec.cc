#include "bitmap_codec.h"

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

  bool GetBytes(void* dst, size_t n) {
    if (Remaining() < n) return false;
    std::memcpy(dst, data_ + pos_, n);
    pos_ += n;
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

std::string EncodeBitmap(const RoaringBitmap& bm) {
  std::string out;
  PutU32(&out, kBitmapWireMagic);
  PutU8(&out, kBitmapWireVersion);
  uint32_t num_shards = (bm.LowShard().Empty() ? 0 : 1) + bm.HighShardCount();
  PutU32(&out, num_shards);
  if (!bm.LowShard().Empty()) {
    EncodeShard(&out, 0, bm.LowShard());
  }
  for (uint32_t i = 0; i < bm.HighShardCount(); i++) {
    EncodeShard(&out, bm.HighShardAt(i).high32, *bm.HighShardAt(i).shard);
  }
  return out;
}

RoaringBitmap* DecodeBitmap(const char* data, size_t len) {
  Reader r(data, len);
  uint32_t magic = 0;
  uint8_t ver = 0;
  uint32_t num_shards = 0;
  if (!r.GetU32(&magic) || magic != kBitmapWireMagic) return nullptr;
  if (!r.GetU8(&ver) || ver != kBitmapWireVersion) return nullptr;
  if (!r.GetU32(&num_shards)) return nullptr;
  if (num_shards > 10000000U) return nullptr;

  void* mem = RMAlloc(sizeof(RoaringBitmap));
  auto* bm = new (mem) RoaringBitmap();

  uint32_t prev_high = 0;
  for (uint32_t s = 0; s < num_shards; s++) {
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
    if (n_containers == 0 || n_containers > 65536) {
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

std::vector<std::string> EncodeBitmapChunks(const RoaringBitmap& bm, size_t max_chunk_bytes) {
  std::vector<std::string> chunks;
  if (max_chunk_bytes < 16384) max_chunk_bytes = 16384;

  auto start_chunk = [&](bool reset) -> std::string {
    std::string buf;
    PutU32(&buf, kBitmapWireMagic);
    PutU8(&buf, kBitmapWireVersion);
    PutU8(&buf, reset ? kChunkFlagReset : 0);
    return buf;
  };

  std::string cur = start_chunk(true);
  bool has_records = false;

  auto emit_shard = [&](uint32_t high32, const Roaring32& shard) {
    for (uint32_t i = 0; i < shard.NumContainers(); i++) {
      const Container& c = shard.ContainerAt(i);
      size_t rec_size = 6 + EstimateContainerEncodedBytes(c);
      if (has_records && cur.size() + rec_size > max_chunk_bytes) {
        chunks.push_back(std::move(cur));
        cur = start_chunk(false);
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
  if (has_records || chunks.empty()) {
    chunks.push_back(std::move(cur));
  }
  return chunks;
}

bool ApplyBitmapChunk(RoaringBitmap* bm, const char* data, size_t len) {
  Reader r(data, len);
  uint32_t magic = 0;
  uint8_t ver = 0;
  uint8_t flags = 0;
  if (!r.GetU32(&magic) || magic != kBitmapWireMagic) return false;
  if (!r.GetU8(&ver) || ver != kBitmapWireVersion) return false;
  if (!r.GetU8(&flags)) return false;
  if ((flags & ~kChunkFlagReset) != 0) return false;

  // Stage and validate all records before mutating `bm` so malformed chunks
  // never partially overwrite or wipe an existing key.
  struct ChunkRecord {
    uint32_t high32;
    uint16_t key16;
    Container container;
  };
  std::vector<ChunkRecord> records;

  while (!r.AtEnd()) {
    uint32_t high32 = 0;
    uint16_t key16 = 0;
    if (!r.GetU32(&high32) || !r.GetU16(&key16)) return false;
    Container c;
    if (!DecodeContainer(&r, &c)) return false;
    records.push_back(ChunkRecord{high32, key16, std::move(c)});
  }

  if (flags & kChunkFlagReset) {
    bm->Clear();
  }

  for (auto& rec : records) {
    uint32_t high32 = rec.high32;
    uint16_t key16 = rec.key16;
    Container& c = rec.container;
    // Merge container into bm (strictly increasing in AOF rewrite, but safe for arbitrary order too).
    if (high32 == 0) {
      Roaring32& low = bm->LowShard();
      if (low.Empty() || key16 > low.KeyAt(low.NumContainers() - 1)) {
        low.AppendContainer(key16, std::move(c));
      } else {
        // Fallback merge via Roaring32Or for out-of-order chunks
        Roaring32 single;
        single.AppendContainer(key16, std::move(c));
        low = Roaring32Or(low, single);
      }
    } else {
      // Check if matches last high shard
      if (bm->HighShardCount() > 0 && bm->HighShardAt(bm->HighShardCount() - 1).high32 == high32) {
        Roaring32* shard = bm->HighShardAt(bm->HighShardCount() - 1).shard;
        if (shard->Empty() || key16 > shard->KeyAt(shard->NumContainers() - 1)) {
          shard->AppendContainer(key16, std::move(c));
        } else {
          Roaring32 single;
          single.AppendContainer(key16, std::move(c));
          *shard = Roaring32Or(*shard, single);
        }
      } else if (bm->HighShardCount() == 0 || high32 > bm->HighShardAt(bm->HighShardCount() - 1).high32) {
        Roaring32 shard;
        shard.AppendContainer(key16, std::move(c));
        bm->AppendHighShard(high32, std::move(shard));
      } else {
        // Out-of-order shard: ensure total_card_ is up-to-date before BitmapOr
        bm->RecomputeCardinality();
        RoaringBitmap single;
        Roaring32 shard;
        shard.AppendContainer(key16, std::move(c));
        single.AppendHighShard(high32, std::move(shard));
        single.RecomputeCardinality();
        RoaringBitmap* merged = BitmapOr(*bm, single);
        *bm = std::move(*merged);
        DestroyBitmap(merged);
      }
    }
  }
  bm->RecomputeCardinality();
  return true;
}

}  // namespace gemini_bitmap
