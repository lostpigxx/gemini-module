#include "ts_codec.h"

#include <cstring>

namespace gemini_ts {

namespace {

static constexpr uint8_t kCodecMagic[4] = {'G', 'M', 'T', 'S'};
static constexpr uint8_t kCodecVersion = 1;
static constexpr uint8_t kKindHeader = 0;
static constexpr uint8_t kKindData = 1;

void WriteU8(std::string* out, uint8_t v) { out->push_back(static_cast<char>(v)); }

void WriteU32(std::string* out, uint32_t v) {
  char buf[4];
  std::memcpy(buf, &v, 4);
  out->append(buf, 4);
}

void WriteU64(std::string* out, uint64_t v) {
  char buf[8];
  std::memcpy(buf, &v, 8);
  out->append(buf, 8);
}

void WriteI64(std::string* out, int64_t v) {
  char buf[8];
  std::memcpy(buf, &v, 8);
  out->append(buf, 8);
}

void WriteDouble(std::string* out, double v) {
  char buf[8];
  std::memcpy(buf, &v, 8);
  out->append(buf, 8);
}

void WriteString(std::string* out, const std::string& s) {
  WriteU32(out, static_cast<uint32_t>(s.size()));
  out->append(s.data(), s.size());
}

void WriteHeaderPrefix(std::string* out, uint8_t kind) {
  out->append(reinterpret_cast<const char*>(kCodecMagic), 4);
  WriteU8(out, kCodecVersion);
  WriteU8(out, kind);
}

void SerializeBucketAccumulator(std::string* out, const BucketAccumulator& b) {
  WriteI64(out, b.bucket_start);
  WriteI64(out, b.bucket_end);
  WriteI64(out, b.first_ts);
  WriteI64(out, b.last_ts);
  WriteDouble(out, b.first_val);
  WriteDouble(out, b.last_val);
  WriteDouble(out, b.min_val);
  WriteDouble(out, b.max_val);
  WriteDouble(out, b.sum);
  WriteDouble(out, b.mean);
  WriteDouble(out, b.m2);
  WriteDouble(out, b.twa_area);
  WriteI64(out, b.twa_start_ts);
  WriteI64(out, b.twa_end_ts);
  WriteU64(out, b.count);
  WriteU8(out, b.has_nan ? 1 : 0);
}

void SerializeSingleChunk(std::string* out, const TsChunk* c) {
  WriteU8(out, static_cast<uint8_t>(c->Encoding()));
  WriteU32(out, c->MaxBytes());
  WriteU32(out, c->Count());
  if (c->Encoding() == ChunkEncoding::kCompressed) {
    const auto& gs = c->GorillaState();
    WriteU32(out, gs.bit_pos);
    uint32_t used = gs.UsedBytes();
    WriteU32(out, used);
    if (used > 0) {
      out->append(reinterpret_cast<const char*>(gs.data), used);
    }
  } else {
    const Sample* raw = c->UncompressedData();
    uint32_t bytes = c->Count() * static_cast<uint32_t>(sizeof(Sample));
    WriteU32(out, bytes);
    if (bytes > 0) {
      out->append(reinterpret_cast<const char*>(raw), bytes);
    }
  }
}

class BufReader {
 public:
  BufReader(const uint8_t* data, size_t len) : data_(data), len_(len) {}

  bool ReadU8(uint8_t* out) {
    if (pos_ + 1 > len_) return false;
    *out = data_[pos_++];
    return true;
  }

  bool ReadU32(uint32_t* out) {
    if (pos_ + 4 > len_) return false;
    std::memcpy(out, data_ + pos_, 4);
    pos_ += 4;
    return true;
  }

  bool ReadU64(uint64_t* out) {
    if (pos_ + 8 > len_) return false;
    std::memcpy(out, data_ + pos_, 8);
    pos_ += 8;
    return true;
  }

  bool ReadI64(int64_t* out) {
    if (pos_ + 8 > len_) return false;
    std::memcpy(out, data_ + pos_, 8);
    pos_ += 8;
    return true;
  }

  bool ReadDouble(double* out) {
    if (pos_ + 8 > len_) return false;
    std::memcpy(out, data_ + pos_, 8);
    pos_ += 8;
    return true;
  }

  bool ReadString(std::string* out) {
    uint32_t n = 0;
    if (!ReadU32(&n) || pos_ + n > len_) return false;
    out->assign(reinterpret_cast<const char*>(data_ + pos_), n);
    pos_ += n;
    return true;
  }

  bool ReadBytes(size_t n, const uint8_t** out_ptr) {
    if (pos_ + n > len_) return false;
    *out_ptr = data_ + pos_;
    pos_ += n;
    return true;
  }

  size_t Remaining() const { return len_ - pos_; }
  bool AtEnd() const { return pos_ == len_; }

 private:
  const uint8_t* data_;
  size_t len_;
  size_t pos_ = 0;
};

bool DeserializeBucketAccumulator(BufReader* br, BucketAccumulator* b) {
  uint8_t has_nan = 0;
  if (!br->ReadI64(&b->bucket_start) || !br->ReadI64(&b->bucket_end) || !br->ReadI64(&b->first_ts) ||
      !br->ReadI64(&b->last_ts) || !br->ReadDouble(&b->first_val) || !br->ReadDouble(&b->last_val) ||
      !br->ReadDouble(&b->min_val) || !br->ReadDouble(&b->max_val) || !br->ReadDouble(&b->sum) ||
      !br->ReadDouble(&b->mean) || !br->ReadDouble(&b->m2) || !br->ReadDouble(&b->twa_area) ||
      !br->ReadI64(&b->twa_start_ts) || !br->ReadI64(&b->twa_end_ts) || !br->ReadU64(&b->count) ||
      !br->ReadU8(&has_nan)) {
    return false;
  }
  b->has_nan = (has_nan != 0);
  return true;
}

}  // namespace

std::vector<std::string> EncodeTimeSeriesAofChunks(const TimeSeries& ts, size_t max_chunk_bytes) {
  if (max_chunk_bytes < 4096) max_chunk_bytes = 4096;
  std::vector<std::string> result;

  // Chunk 0: Metadata + Labels + Rules + SourceKey
  std::string hdr;
  WriteHeaderPrefix(&hdr, kKindHeader);
  WriteU64(&hdr, ts.RetentionMs());
  WriteU32(&hdr, ts.ChunkSizeBytes());
  WriteU8(&hdr, static_cast<uint8_t>(ts.Encoding()));
  WriteU8(&hdr, static_cast<uint8_t>(ts.GetDuplicatePolicy()));
  WriteU64(&hdr, ts.IgnoreMaxTimeDiff());
  WriteDouble(&hdr, ts.IgnoreMaxValDiff());
  WriteString(&hdr, ts.SourceKey());

  const auto& labels = ts.Labels();
  WriteU32(&hdr, static_cast<uint32_t>(labels.size()));
  for (const auto& l : labels) {
    WriteString(&hdr, l.key);
    WriteString(&hdr, l.value);
  }

  const auto& rules = ts.Rules();
  WriteU32(&hdr, static_cast<uint32_t>(rules.size()));
  for (const auto& r : rules) {
    WriteString(&hdr, r.dest_key);
    WriteU8(&hdr, static_cast<uint8_t>(r.agg_type));
    WriteI64(&hdr, r.bucket_duration);
    WriteI64(&hdr, r.align_ts);
    WriteU8(&hdr, r.has_open_bucket ? 1 : 0);
    if (r.has_open_bucket) {
      SerializeBucketAccumulator(&hdr, r.open_bucket);
    }
    WriteU8(&hdr, r.has_prev_bucket_last ? 1 : 0);
    if (r.has_prev_bucket_last) {
      WriteI64(&hdr, r.prev_bucket_last.ts);
      WriteDouble(&hdr, r.prev_bucket_last.val);
    }
  }
  result.push_back(std::move(hdr));

  // Data chunks: pack TsChunks up to max_chunk_bytes
  size_t i = 0;
  while (i < ts.ChunkCount()) {
    std::string body;
    uint32_t packed = 0;
    while (i < ts.ChunkCount()) {
      std::string one;
      SerializeSingleChunk(&one, ts.ChunkAt(i));
      if (packed > 0 && body.size() + one.size() + 10 > max_chunk_bytes) {
        break;
      }
      body.append(one);
      packed++;
      i++;
    }
    std::string pkt;
    pkt.reserve(10 + body.size());
    WriteHeaderPrefix(&pkt, kKindData);
    WriteU32(&pkt, packed);
    pkt.append(body);
    result.push_back(std::move(pkt));
  }

  return result;
}

bool ApplyTimeSeriesAofChunk(const uint8_t* data, size_t len, TimeSeries** ts_ptr, bool destroy_existing) {
  if (!data || len < 6 || !ts_ptr) return false;
  if (std::memcmp(data, kCodecMagic, 4) != 0) return false;

  BufReader br(data + 4, len - 4);
  uint8_t ver = 0, kind = 0;
  if (!br.ReadU8(&ver) || !br.ReadU8(&kind) || ver != kCodecVersion) return false;

  if (kind == kKindHeader) {
    TimeSeriesOptions opts;
    uint8_t enc_u8 = 0, dup_u8 = 0;
    std::string source_key;
    if (!br.ReadU64(&opts.retention_ms) || !br.ReadU32(&opts.chunk_size_bytes) ||
        !br.ReadU8(&enc_u8) || !br.ReadU8(&dup_u8) || !br.ReadU64(&opts.ignore_max_time_diff) ||
        !br.ReadDouble(&opts.ignore_max_val_diff) || !br.ReadString(&source_key)) {
      return false;
    }
    if (opts.chunk_size_bytes < kMinChunkSizeBytes || opts.chunk_size_bytes > kMaxChunkSizeBytes) return false;
    if (enc_u8 > static_cast<uint8_t>(ChunkEncoding::kUncompressed)) return false;
    if (dup_u8 > static_cast<uint8_t>(DuplicatePolicy::kSum)) return false;
    opts.encoding = static_cast<ChunkEncoding>(enc_u8);
    opts.duplicate_policy = static_cast<DuplicatePolicy>(dup_u8);

    uint32_t n_labels = 0;
    // Each label has two length prefixes. Each rule has at least a string
    // prefix, an aggregation byte, two int64 fields and two presence flags.
    if (!br.ReadU32(&n_labels) || n_labels > br.Remaining() / 8) return false;
    for (uint32_t i = 0; i < n_labels; i++) {
      Label l;
      if (!br.ReadString(&l.key) || !br.ReadString(&l.value)) return false;
      opts.labels.push_back(std::move(l));
    }

    uint32_t n_rules = 0;
    if (!br.ReadU32(&n_rules) || n_rules > br.Remaining() / 23) return false;
    std::vector<CompactionRule> rules;
    for (uint32_t i = 0; i < n_rules; i++) {
      CompactionRule r;
      uint8_t agg_u8 = 0, has_open = 0;
      if (!br.ReadString(&r.dest_key) || !br.ReadU8(&agg_u8) || !br.ReadI64(&r.bucket_duration) ||
          !br.ReadI64(&r.align_ts) || !br.ReadU8(&has_open)) {
        return false;
      }
      if (agg_u8 == 0 || agg_u8 > static_cast<uint8_t>(AggType::kTwa) || r.bucket_duration <= 0) {
        return false;
      }
      r.agg_type = static_cast<AggType>(agg_u8);
      r.has_open_bucket = (has_open != 0);
      if (r.has_open_bucket && !DeserializeBucketAccumulator(&br, &r.open_bucket)) {
        return false;
      }
      uint8_t has_prev = 0;
      if (!br.ReadU8(&has_prev)) return false;
      r.has_prev_bucket_last = (has_prev != 0);
      if (r.has_prev_bucket_last) {
        if (!br.ReadI64(&r.prev_bucket_last.ts) || !br.ReadDouble(&r.prev_bucket_last.val)) {
          return false;
        }
      }
      rules.push_back(std::move(r));
    }
    if (!br.AtEnd()) return false;

    TimeSeries* ts = TimeSeries::Create(opts);
    if (!ts) return false;
    if (!source_key.empty()) ts->SetSourceKey(source_key);
    ts->MutableRules() = std::move(rules);

    if (destroy_existing && *ts_ptr) TimeSeries::Destroy(*ts_ptr);
    *ts_ptr = ts;
    return true;
  }

  if (kind == kKindData) {
    if (!*ts_ptr) return false;
    uint32_t n_chunks = 0;
    if (!br.ReadU32(&n_chunks) || n_chunks > 1000000) return false;

    // Stage and validate all chunks before mutating `*ts_ptr` (atomic on error).
    std::vector<TsChunk*> staged;
    staged.reserve(n_chunks);
    auto cleanup = [&]() {
      for (TsChunk* c : staged) TsChunk::Destroy(c);
      staged.clear();
    };

    bool has_prev = !(*ts_ptr)->Empty();
    int64_t prev_last_ts = has_prev ? (*ts_ptr)->LastTimestamp() : 0;

    for (uint32_t i = 0; i < n_chunks; i++) {
      uint8_t enc_u8 = 0;
      uint32_t max_bytes = 0, count = 0;
      if (!br.ReadU8(&enc_u8) || !br.ReadU32(&max_bytes) || !br.ReadU32(&count) || count == 0 ||
          max_bytes < kMinChunkSizeBytes || max_bytes > kMaxChunkSizeBytes) {
        cleanup();
        return false;
      }
      TsChunk* chunk = nullptr;
      if (enc_u8 == static_cast<uint8_t>(ChunkEncoding::kCompressed)) {
        uint32_t bit_pos = 0, byte_len = 0;
        const uint8_t* ptr = nullptr;
        if (!br.ReadU32(&bit_pos) || !br.ReadU32(&byte_len) || byte_len > kMaxChunkSizeBytes * 2 ||
            static_cast<uint64_t>(bit_pos) > static_cast<uint64_t>(byte_len) * 8ULL ||
            !br.ReadBytes(byte_len, &ptr)) {
          cleanup();
          return false;
        }
        chunk = TsChunk::RestoreCompressed(max_bytes, ptr, byte_len, bit_pos, count);
      } else if (enc_u8 == static_cast<uint8_t>(ChunkEncoding::kUncompressed)) {
        uint32_t byte_len = 0;
        const uint8_t* ptr = nullptr;
        if (!br.ReadU32(&byte_len) ||
            static_cast<uint64_t>(byte_len) != static_cast<uint64_t>(count) * sizeof(Sample) ||
            byte_len > kMaxChunkSizeBytes * 2 || !br.ReadBytes(byte_len, &ptr)) {
          cleanup();
          return false;
        }
        std::vector<Sample> tmp(count);
        std::memcpy(tmp.data(), ptr, byte_len);
        chunk = TsChunk::RestoreUncompressed(max_bytes, tmp.data(), count);
      } else {
        cleanup();
        return false;
      }
      if (!chunk || chunk->Empty() || (has_prev && chunk->FirstTs() <= prev_last_ts)) {
        TsChunk::Destroy(chunk);
        cleanup();
        return false;
      }
      prev_last_ts = chunk->LastTs();
      has_prev = true;
      staged.push_back(chunk);
    }

    if (!br.AtEnd()) {
      cleanup();
      return false;
    }

    for (size_t i = 0; i < staged.size(); i++) {
      if (!(*ts_ptr)->AppendRestoredChunk(staged[i])) {
        for (size_t j = i; j < staged.size(); j++) TsChunk::Destroy(staged[j]);
        return false;
      }
    }
    return true;
  }

  return false;
}

}  // namespace gemini_ts
