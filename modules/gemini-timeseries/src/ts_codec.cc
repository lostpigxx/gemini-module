#include "ts_codec.h"

#include <algorithm>
#include <cstring>

namespace gemini_ts {

namespace {

static constexpr uint8_t kCodecMagic[4] = {'G', 'M', 'T', 'S'};
static constexpr uint8_t kCodecVersionV1 = 1;
static constexpr uint8_t kCodecVersion = 2;
static constexpr uint8_t kKindHeader = 0;
static constexpr uint8_t kKindData = 1;
static constexpr uint8_t kKindMetaAppend = 2;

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
  WriteDouble(out, b.m2_scale);
  WriteDouble(out, b.twa_area);
  WriteI64(out, b.twa_start_ts);
  WriteI64(out, b.twa_end_ts);
  WriteU64(out, b.count);
  WriteU8(out, b.has_nan ? 1 : 0);
}

void SerializeRule(std::string* out, const CompactionRule& r) {
  WriteString(out, r.dest_key);
  WriteU8(out, static_cast<uint8_t>(r.agg_type));
  WriteI64(out, r.bucket_duration);
  WriteI64(out, r.align_ts);
  WriteU8(out, r.has_open_bucket ? 1 : 0);
  if (r.has_open_bucket) {
    SerializeBucketAccumulator(out, r.open_bucket);
  }
  WriteU8(out, r.has_prev_bucket_last ? 1 : 0);
  if (r.has_prev_bucket_last) {
    WriteI64(out, r.prev_bucket_last.ts);
    WriteDouble(out, r.prev_bucket_last.val);
  }
}

size_t SerializedLabelBytes(const Label& l) { return 4 + l.key.size() + 4 + l.value.size(); }

size_t SerializedRuleBytes(const CompactionRule& r) {
  size_t sz = 4 + r.dest_key.size() + 1 + 8 + 8 + 1;
  if (r.has_open_bucket) sz += 129;  // 4*8 (ts) + 9*8 (doubles incl. m2_scale) + 2*8 (twa ts) + 8 (cnt) + 1 (has_nan)
  sz += 1;
  if (r.has_prev_bucket_last) sz += 16;
  return sz;
}

size_t SerializedChunkBytes(const TsChunk* c) {
  if (c->Encoding() == ChunkEncoding::kCompressed) {
    return 1 + 4 + 4 + 4 + 4 + c->GorillaState().UsedBytes();
  }
  return 1 + 4 + 4 + 4 + static_cast<size_t>(c->Count()) * sizeof(Sample);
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

void SerializeUncompressedSlice(std::string* out, uint32_t max_bytes, const Sample* samples, uint32_t count) {
  WriteU8(out, static_cast<uint8_t>(ChunkEncoding::kUncompressed));
  WriteU32(out, max_bytes);
  WriteU32(out, count);
  uint32_t bytes = count * static_cast<uint32_t>(sizeof(Sample));
  WriteU32(out, bytes);
  if (bytes > 0) {
    out->append(reinterpret_cast<const char*>(samples), bytes);
  }
}

void SerializeCompressedSubChunk(std::string* out, uint32_t orig_max_bytes, const TsChunk* sub) {
  WriteU8(out, static_cast<uint8_t>(ChunkEncoding::kCompressed));
  WriteU32(out, orig_max_bytes);
  WriteU32(out, sub->Count());
  const auto& gs = sub->GorillaState();
  WriteU32(out, gs.bit_pos);
  uint32_t used = gs.UsedBytes();
  WriteU32(out, used);
  if (used > 0) {
    out->append(reinterpret_cast<const char*>(gs.data), used);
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

bool DeserializeBucketAccumulator(BufReader* br, uint8_t ver, BucketAccumulator* b) {
  uint8_t has_nan = 0;
  if (!br->ReadI64(&b->bucket_start) || !br->ReadI64(&b->bucket_end) || !br->ReadI64(&b->first_ts) ||
      !br->ReadI64(&b->last_ts) || !br->ReadDouble(&b->first_val) || !br->ReadDouble(&b->last_val) ||
      !br->ReadDouble(&b->min_val) || !br->ReadDouble(&b->max_val) || !br->ReadDouble(&b->sum) ||
      !br->ReadDouble(&b->mean) || !br->ReadDouble(&b->m2)) {
    return false;
  }
  if (ver >= kCodecVersion) {
    if (!br->ReadDouble(&b->m2_scale) || !(b->m2_scale >= 1.0) || !std::isfinite(b->m2_scale)) return false;
  } else {
    b->m2_scale = 1.0;
  }
  if (!br->ReadDouble(&b->twa_area) || !br->ReadI64(&b->twa_start_ts) || !br->ReadI64(&b->twa_end_ts) ||
      !br->ReadU64(&b->count) || !br->ReadU8(&has_nan)) {
    return false;
  }
  if (ver < kCodecVersion && b->twa_end_ts > b->twa_start_ts) {
    double dt = static_cast<double>(static_cast<uint64_t>(b->twa_end_ts) - static_cast<uint64_t>(b->twa_start_ts));
    b->twa_area = b->twa_area / dt;
  }
  b->has_nan = (has_nan != 0);
  return true;
}

bool DeserializeRule(BufReader* br, uint8_t ver, CompactionRule* r) {
  uint8_t agg_u8 = 0, has_open = 0;
  if (!br->ReadString(&r->dest_key) || !br->ReadU8(&agg_u8) || !br->ReadI64(&r->bucket_duration) ||
      !br->ReadI64(&r->align_ts) || !br->ReadU8(&has_open)) {
    return false;
  }
  if (agg_u8 == 0 || agg_u8 > static_cast<uint8_t>(AggType::kTwa) || r->bucket_duration <= 0) {
    return false;
  }
  r->agg_type = static_cast<AggType>(agg_u8);
  r->has_open_bucket = (has_open != 0);
  if (r->has_open_bucket && !DeserializeBucketAccumulator(br, ver, &r->open_bucket)) {
    return false;
  }
  uint8_t has_prev = 0;
  if (!br->ReadU8(&has_prev)) return false;
  r->has_prev_bucket_last = (has_prev != 0);
  if (r->has_prev_bucket_last) {
    if (!br->ReadI64(&r->prev_bucket_last.ts) || !br->ReadDouble(&r->prev_bucket_last.val)) {
      return false;
    }
  }
  return true;
}

}  // namespace

void StreamTimeSeriesAofChunks(const TimeSeries& ts, size_t max_chunk_bytes, const AofChunkEmitFn& emit) {
  if (max_chunk_bytes < 4096) max_chunk_bytes = 4096;

  std::string pkt;
  pkt.reserve(std::min<size_t>(max_chunk_bytes, 65536));

  // Chunk 0: Metadata + SourceKey + as many Labels & Rules as fit within max_chunk_bytes.
  WriteHeaderPrefix(&pkt, kKindHeader);
  WriteU64(&pkt, ts.RetentionMs());
  WriteU32(&pkt, ts.ChunkSizeBytes());
  WriteU8(&pkt, static_cast<uint8_t>(ts.Encoding()));
  WriteU8(&pkt, static_cast<uint8_t>(ts.GetDuplicatePolicy()));
  WriteU64(&pkt, ts.IgnoreMaxTimeDiff());
  WriteDouble(&pkt, ts.IgnoreMaxValDiff());
  WriteU8(&pkt, ts.HasSourceKey() ? 1 : 0);
  if (ts.HasSourceKey()) {
    WriteString(&pkt, ts.SourceKey());
  }

  const auto& labels = ts.Labels();
  const auto& rules = ts.Rules();
  size_t label_idx = 0;
  size_t rule_idx = 0;

  // Reserve 9 bytes for has_more_meta (1) + n_labels (4) + n_rules (4)
  size_t hdr_budget = (pkt.size() + 9 <= max_chunk_bytes) ? (max_chunk_bytes - pkt.size() - 9) : 0;
  size_t hdr_labels = 0;
  size_t used = 0;
  while (label_idx < labels.size()) {
    size_t need = SerializedLabelBytes(labels[label_idx]);
    if (used + need > hdr_budget) break;
    used += need;
    hdr_labels++;
    label_idx++;
  }
  size_t hdr_rules = 0;
  if (label_idx == labels.size()) {
    while (rule_idx < rules.size()) {
      size_t need = SerializedRuleBytes(rules[rule_idx]);
      if (used + need > hdr_budget) break;
      used += need;
      hdr_rules++;
      rule_idx++;
    }
  }

  const bool hdr_has_more_meta = (label_idx < labels.size() || rule_idx < rules.size());
  WriteU8(&pkt, hdr_has_more_meta ? 1 : 0);
  WriteU32(&pkt, static_cast<uint32_t>(hdr_labels));
  for (size_t j = 0; j < hdr_labels; j++) {
    WriteString(&pkt, labels[j].key);
    WriteString(&pkt, labels[j].value);
  }
  WriteU32(&pkt, static_cast<uint32_t>(hdr_rules));
  for (size_t j = 0; j < hdr_rules; j++) {
    SerializeRule(&pkt, rules[j]);
  }
  emit(pkt.data(), pkt.size());

  // Emit any remaining labels/rules via kKindMetaAppend packets bounded by max_chunk_bytes.
  while (label_idx < labels.size() || rule_idx < rules.size()) {
    pkt.clear();
    WriteHeaderPrefix(&pkt, kKindMetaAppend);
    // Overhead: 6 (prefix) + 1 (has_more_meta) + 4 (n_labels) + 4 (n_rules) = 15
    size_t avail = max_chunk_bytes > 15 ? (max_chunk_bytes - 15) : 0;
    size_t batch_labels = 0;
    size_t batch_rules = 0;
    size_t batch_bytes = 0;

    size_t li = label_idx;
    while (li < labels.size()) {
      size_t need = SerializedLabelBytes(labels[li]);
      if ((batch_labels > 0 || batch_rules > 0) && batch_bytes + need > avail) break;
      batch_bytes += need;
      batch_labels++;
      li++;
      if (batch_bytes >= avail) break;
    }
    size_t ri = rule_idx;
    if (li == labels.size()) {
      while (ri < rules.size()) {
        size_t need = SerializedRuleBytes(rules[ri]);
        if ((batch_labels > 0 || batch_rules > 0) && batch_bytes + need > avail) break;
        batch_bytes += need;
        batch_rules++;
        ri++;
        if (batch_bytes >= avail) break;
      }
    }

    const bool more_meta = (li < labels.size() || ri < rules.size());
    WriteU8(&pkt, more_meta ? 1 : 0);
    WriteU32(&pkt, static_cast<uint32_t>(batch_labels));
    for (size_t j = 0; j < batch_labels; j++) {
      WriteString(&pkt, labels[label_idx + j].key);
      WriteString(&pkt, labels[label_idx + j].value);
    }
    WriteU32(&pkt, static_cast<uint32_t>(batch_rules));
    for (size_t j = 0; j < batch_rules; j++) {
      SerializeRule(&pkt, rules[rule_idx + j]);
    }
    label_idx = li;
    rule_idx = ri;
    emit(pkt.data(), pkt.size());
  }

  // Stream data chunks: pack TsChunks up to max_chunk_bytes, splitting oversized chunks so
  // every data packet stays <= max_chunk_bytes.
  pkt.clear();
  uint32_t packed = 0;
  auto flush_data_pkt = [&]() {
    if (packed == 0) return;
    // Patch packed count at byte offset 6 (right after 6-byte header prefix).
    std::memcpy(&pkt[6], &packed, sizeof(packed));
    emit(pkt.data(), pkt.size());
    pkt.clear();
    packed = 0;
  };
  auto begin_data_pkt = [&]() {
    pkt.clear();
    WriteHeaderPrefix(&pkt, kKindData);
    WriteU32(&pkt, 0);  // placeholder for packed count
    packed = 0;
  };

  constexpr size_t kDataPktHeader = 10;  // 6 prefix + 4 count
  std::vector<Sample> decode_buf;

  for (size_t i = 0; i < ts.ChunkCount(); i++) {
    const TsChunk* c = ts.ChunkAt(i);
    const size_t c_bytes = SerializedChunkBytes(c);

    if (kDataPktHeader + c_bytes <= max_chunk_bytes) {
      if (packed > 0 && pkt.size() + c_bytes > max_chunk_bytes) {
        flush_data_pkt();
      }
      if (packed == 0) begin_data_pkt();
      SerializeSingleChunk(&pkt, c);
      packed++;
      continue;
    }

    // Single TsChunk exceeds max_chunk_bytes: flush current packet and split into sub-chunks.
    flush_data_pkt();
    if (c->Encoding() == ChunkEncoding::kUncompressed) {
      const Sample* raw = c->UncompressedData();
      const uint32_t total = c->Count();
      // Header per uncompressed sub-chunk: 10 (pkt) + 13 (chunk hdr) = 23 bytes
      const uint32_t max_per_pkt =
          static_cast<uint32_t>(std::max<size_t>(1, (max_chunk_bytes - 23) / sizeof(Sample)));
      uint32_t offset = 0;
      while (offset < total) {
        uint32_t take = std::min<uint32_t>(max_per_pkt, total - offset);
        begin_data_pkt();
        SerializeUncompressedSlice(&pkt, c->MaxBytes(), raw + offset, take);
        packed = 1;
        flush_data_pkt();
        offset += take;
      }
    } else {
      // Compressed chunk exceeds max_chunk_bytes: decode and re-encode into bounded sub-chunks.
      if (!c->Decode(&decode_buf) || decode_buf.empty()) {
        begin_data_pkt();
        SerializeSingleChunk(&pkt, c);
        packed = 1;
        flush_data_pkt();
        continue;
      }
      // Header per compressed sub-chunk: 10 (pkt) + 17 (chunk hdr) = 27 bytes.
      // Leave margin for Gorilla max-sample worst case (~20 bytes).
      const uint32_t payload_budget = static_cast<uint32_t>(
          std::min<size_t>(max_chunk_bytes - 27, static_cast<size_t>(kMaxChunkSizeBytes)));
      const uint32_t sub_max = std::clamp<uint32_t>(
          payload_budget > 32 ? (payload_budget - 32) : kMinChunkSizeBytes, kMinChunkSizeBytes, c->MaxBytes());
      size_t pos = 0;
      while (pos < decode_buf.size()) {
        TsChunk* sub = TsChunk::Create(ChunkEncoding::kCompressed, sub_max);
        if (!sub) break;
        while (pos < decode_buf.size()) {
          if (!sub->Empty() && (sub->IsFull() || sub->PayloadBytes() + 24 > payload_budget)) break;
          if (!sub->Append(decode_buf[pos].ts, decode_buf[pos].val)) break;
          pos++;
        }
        if (sub->Empty()) {
          TsChunk::Destroy(sub);
          break;
        }
        begin_data_pkt();
        SerializeCompressedSubChunk(&pkt, c->MaxBytes(), sub);
        packed = 1;
        flush_data_pkt();
        TsChunk::Destroy(sub);
      }
    }
  }
  flush_data_pkt();
}

std::vector<std::string> EncodeTimeSeriesAofChunks(const TimeSeries& ts, size_t max_chunk_bytes) {
  std::vector<std::string> result;
  StreamTimeSeriesAofChunks(ts, max_chunk_bytes,
                            [&](const char* data, size_t len) { result.emplace_back(data, len); });
  return result;
}

bool ApplyTimeSeriesAofChunk(const uint8_t* data, size_t len, TimeSeries** ts_ptr, bool destroy_existing,
                             bool* out_meta_complete) {
  if (out_meta_complete) *out_meta_complete = true;
  if (!data || len < 6 || !ts_ptr) return false;
  if (std::memcmp(data, kCodecMagic, 4) != 0) return false;

  BufReader br(data + 4, len - 4);
  uint8_t ver = 0, kind = 0;
  if (!br.ReadU8(&ver) || !br.ReadU8(&kind) || (ver != kCodecVersionV1 && ver != kCodecVersion)) return false;

  if (kind == kKindHeader) {
    TimeSeriesOptions opts;
    uint8_t enc_u8 = 0, dup_u8 = 0;
    bool has_source_key = false;
    bool has_more_meta = false;
    std::string source_key;
    if (!br.ReadU64(&opts.retention_ms) || !br.ReadU32(&opts.chunk_size_bytes) ||
        !br.ReadU8(&enc_u8) || !br.ReadU8(&dup_u8) || !br.ReadU64(&opts.ignore_max_time_diff) ||
        !br.ReadDouble(&opts.ignore_max_val_diff)) {
      return false;
    }
    if (ver >= kCodecVersion) {
      uint8_t has_src = 0;
      if (!br.ReadU8(&has_src) || has_src > 1) return false;
      has_source_key = (has_src != 0);
      if (has_source_key && !br.ReadString(&source_key)) return false;
      uint8_t more = 0;
      if (!br.ReadU8(&more) || more > 1) return false;
      has_more_meta = (more != 0);
    } else {
      if (!br.ReadString(&source_key)) return false;
      has_source_key = !source_key.empty();
    }
    if (opts.chunk_size_bytes < kMinChunkSizeBytes || opts.chunk_size_bytes > kMaxChunkSizeBytes) return false;
    if (enc_u8 > static_cast<uint8_t>(ChunkEncoding::kUncompressed)) return false;
    if (dup_u8 > static_cast<uint8_t>(DuplicatePolicy::kSum)) return false;
    opts.encoding = static_cast<ChunkEncoding>(enc_u8);
    opts.duplicate_policy = static_cast<DuplicatePolicy>(dup_u8);

    uint32_t n_labels = 0;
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
      if (!DeserializeRule(&br, ver, &r)) return false;
      rules.push_back(std::move(r));
    }
    if (!br.AtEnd()) return false;

    TimeSeries* ts = TimeSeries::Create(opts);
    if (!ts) return false;
    if (has_source_key) ts->SetSourceKey(source_key);
    ts->MutableRules() = std::move(rules);

    if (destroy_existing && *ts_ptr) TimeSeries::Destroy(*ts_ptr);
    *ts_ptr = ts;
    if (out_meta_complete) *out_meta_complete = !has_more_meta;
    return true;
  }

  if (kind == kKindMetaAppend) {
    if (ver < kCodecVersion || !*ts_ptr) return false;
    uint8_t more = 0;
    if (!br.ReadU8(&more) || more > 1) return false;
    uint32_t n_labels = 0;
    if (!br.ReadU32(&n_labels) || n_labels > br.Remaining() / 8) return false;
    std::vector<Label> extra_labels;
    for (uint32_t i = 0; i < n_labels; i++) {
      Label l;
      if (!br.ReadString(&l.key) || !br.ReadString(&l.value)) return false;
      extra_labels.push_back(std::move(l));
    }

    uint32_t n_rules = 0;
    if (!br.ReadU32(&n_rules) || n_rules > br.Remaining() / 23) return false;
    std::vector<CompactionRule> extra_rules;
    for (uint32_t i = 0; i < n_rules; i++) {
      CompactionRule r;
      if (!DeserializeRule(&br, ver, &r)) return false;
      extra_rules.push_back(std::move(r));
    }
    if (!br.AtEnd()) return false;

    if (!extra_labels.empty()) {
      std::vector<Label> merged = (*ts_ptr)->Labels();
      merged.insert(merged.end(), std::make_move_iterator(extra_labels.begin()),
                    std::make_move_iterator(extra_labels.end()));
      (*ts_ptr)->SetLabels(merged);
    }
    if (!extra_rules.empty()) {
      auto& dst_rules = (*ts_ptr)->MutableRules();
      for (auto& r : extra_rules) {
        if (!(*ts_ptr)->HasRuleTo(r.dest_key)) {
          dst_rules.push_back(std::move(r));
        }
      }
    }
    if (out_meta_complete) *out_meta_complete = (more == 0);
    return true;
  }

  if (kind == kKindData) {
    if (!*ts_ptr) return false;
    uint32_t n_chunks = 0;
    // Each chunk header needs at least 1 (enc) + 4 (max) + 4 (cnt) + 4 (len) = 13 bytes.
    if (!br.ReadU32(&n_chunks) || n_chunks > br.Remaining() / 13) return false;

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
