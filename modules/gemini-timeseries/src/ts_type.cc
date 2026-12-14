#include "ts_type.h"

#include <cstring>
#include <string>
#include <vector>

#include "ts_codec.h"
#include "ts_label_index.h"
#include "ts_series.h"

namespace gemini_ts {

RedisModuleType* TsModuleType = nullptr;

TsModuleConfig& GetTsConfig() {
  static TsModuleConfig cfg;
  return cfg;
}

TsModuleMetrics& GetTsMetrics() {
  static TsModuleMetrics metrics;
  return metrics;
}

namespace {

bool HasIoError(RedisModuleIO* rdb) {
  return RedisModule_IsIOError && RedisModule_IsIOError(rdb) != 0;
}

bool LoadStdString(RedisModuleIO* rdb, std::string* out) {
  size_t len = 0;
  char* buf = RedisModule_LoadStringBuffer(rdb, &len);
  if (!buf || HasIoError(rdb)) {
    if (buf) RedisModule_Free(buf);
    return false;
  }
  out->assign(buf, len);
  RedisModule_Free(buf);
  return true;
}

void SaveStdString(RedisModuleIO* rdb, const std::string& s) {
  RedisModule_SaveStringBuffer(rdb, s.data(), s.size());
}

void SaveBucketAccumulator(RedisModuleIO* rdb, const BucketAccumulator& b) {
  RedisModule_SaveSigned(rdb, b.bucket_start);
  RedisModule_SaveSigned(rdb, b.bucket_end);
  RedisModule_SaveSigned(rdb, b.first_ts);
  RedisModule_SaveSigned(rdb, b.last_ts);
  RedisModule_SaveDouble(rdb, b.first_val);
  RedisModule_SaveDouble(rdb, b.last_val);
  RedisModule_SaveDouble(rdb, b.min_val);
  RedisModule_SaveDouble(rdb, b.max_val);
  RedisModule_SaveDouble(rdb, b.sum);
  RedisModule_SaveDouble(rdb, b.mean);
  RedisModule_SaveDouble(rdb, b.m2);
  RedisModule_SaveDouble(rdb, b.twa_area);
  RedisModule_SaveSigned(rdb, b.twa_start_ts);
  RedisModule_SaveSigned(rdb, b.twa_end_ts);
  RedisModule_SaveUnsigned(rdb, b.count);
  RedisModule_SaveUnsigned(rdb, b.has_nan ? 1 : 0);
}

bool LoadBucketAccumulator(RedisModuleIO* rdb, BucketAccumulator* b) {
  b->bucket_start = RedisModule_LoadSigned(rdb);
  b->bucket_end = RedisModule_LoadSigned(rdb);
  b->first_ts = RedisModule_LoadSigned(rdb);
  b->last_ts = RedisModule_LoadSigned(rdb);
  b->first_val = RedisModule_LoadDouble(rdb);
  b->last_val = RedisModule_LoadDouble(rdb);
  b->min_val = RedisModule_LoadDouble(rdb);
  b->max_val = RedisModule_LoadDouble(rdb);
  b->sum = RedisModule_LoadDouble(rdb);
  b->mean = RedisModule_LoadDouble(rdb);
  b->m2 = RedisModule_LoadDouble(rdb);
  b->twa_area = RedisModule_LoadDouble(rdb);
  b->twa_start_ts = RedisModule_LoadSigned(rdb);
  b->twa_end_ts = RedisModule_LoadSigned(rdb);
  b->count = RedisModule_LoadUnsigned(rdb);
  b->has_nan = (RedisModule_LoadUnsigned(rdb) != 0);
  return !HasIoError(rdb);
}

#ifndef REDIS_TIMESERIES_TESTING
void* DefragAllocCallback(void* ctx, void* ptr) {
  if (!RedisModule_DefragAlloc || !ptr) return nullptr;
  return RedisModule_DefragAlloc(static_cast<RedisModuleDefragCtx*>(ctx), ptr);
}
#endif

}  // namespace

void RdbSaveTimeSeries(RedisModuleIO* rdb, void* value) {
  GetTsMetrics().rdb_saves.fetch_add(1, std::memory_order_relaxed);
  const auto* ts = static_cast<const TimeSeries*>(value);

  // Metadata
  RedisModule_SaveUnsigned(rdb, ts->RetentionMs());
  RedisModule_SaveUnsigned(rdb, ts->ChunkSizeBytes());
  RedisModule_SaveUnsigned(rdb, static_cast<uint64_t>(ts->Encoding()));
  RedisModule_SaveUnsigned(rdb, static_cast<uint64_t>(ts->GetDuplicatePolicy()));
  RedisModule_SaveUnsigned(rdb, ts->IgnoreMaxTimeDiff());
  RedisModule_SaveDouble(rdb, ts->IgnoreMaxValDiff());
  SaveStdString(rdb, ts->SourceKey());

  // Labels
  const auto& labels = ts->Labels();
  RedisModule_SaveUnsigned(rdb, labels.size());
  for (const auto& l : labels) {
    SaveStdString(rdb, l.key);
    SaveStdString(rdb, l.value);
  }

  // Compaction Rules (including open bucket state)
  const auto& rules = ts->Rules();
  RedisModule_SaveUnsigned(rdb, rules.size());
  for (const auto& r : rules) {
    SaveStdString(rdb, r.dest_key);
    RedisModule_SaveUnsigned(rdb, static_cast<uint64_t>(r.agg_type));
    RedisModule_SaveSigned(rdb, r.bucket_duration);
    RedisModule_SaveSigned(rdb, r.align_ts);
    RedisModule_SaveUnsigned(rdb, r.has_open_bucket ? 1 : 0);
    if (r.has_open_bucket) {
      SaveBucketAccumulator(rdb, r.open_bucket);
    }
    RedisModule_SaveUnsigned(rdb, r.has_prev_bucket_last ? 1 : 0);
    if (r.has_prev_bucket_last) {
      RedisModule_SaveSigned(rdb, r.prev_bucket_last.ts);
      RedisModule_SaveDouble(rdb, r.prev_bucket_last.val);
    }
  }

  // Chunks
  RedisModule_SaveUnsigned(rdb, ts->ChunkCount());
  for (size_t i = 0; i < ts->ChunkCount(); i++) {
    const TsChunk* c = ts->ChunkAt(i);
    RedisModule_SaveUnsigned(rdb, static_cast<uint64_t>(c->Encoding()));
    RedisModule_SaveUnsigned(rdb, c->MaxBytes());
    RedisModule_SaveUnsigned(rdb, c->Count());
    if (c->Encoding() == ChunkEncoding::kCompressed) {
      const auto& gs = c->GorillaState();
      RedisModule_SaveUnsigned(rdb, gs.bit_pos);
      RedisModule_SaveStringBuffer(rdb, reinterpret_cast<const char*>(gs.data), gs.UsedBytes());
    } else {
      const Sample* raw = c->UncompressedData();
      RedisModule_SaveStringBuffer(rdb, reinterpret_cast<const char*>(raw),
                                   static_cast<size_t>(c->Count()) * sizeof(Sample));
    }
  }
}

void* RdbLoadTimeSeries(RedisModuleIO* rdb, int encver) {
  if (encver != kTsRdbEncVer) {
#ifndef REDIS_TIMESERIES_TESTING
    if (RedisModule_LogIOError) {
      RedisModule_LogIOError(rdb, "warning", "Unsupported GeminiTimeSeries RDB version %d", encver);
    }
#endif
    return nullptr;
  }

  TimeSeriesOptions opts;
  opts.retention_ms = RedisModule_LoadUnsigned(rdb);
  uint64_t chunk_sz = RedisModule_LoadUnsigned(rdb);
  uint64_t enc_u = RedisModule_LoadUnsigned(rdb);
  uint64_t dup_u = RedisModule_LoadUnsigned(rdb);
  opts.ignore_max_time_diff = RedisModule_LoadUnsigned(rdb);
  opts.ignore_max_val_diff = RedisModule_LoadDouble(rdb);
  std::string source_key;
  if (HasIoError(rdb) || !LoadStdString(rdb, &source_key)) return nullptr;

  if (chunk_sz < kMinChunkSizeBytes || chunk_sz > kMaxChunkSizeBytes ||
      enc_u > static_cast<uint64_t>(ChunkEncoding::kUncompressed) ||
      dup_u > static_cast<uint64_t>(DuplicatePolicy::kSum)) {
    return nullptr;
  }
  opts.chunk_size_bytes = static_cast<uint32_t>(chunk_sz);
  opts.encoding = static_cast<ChunkEncoding>(enc_u);
  opts.duplicate_policy = static_cast<DuplicatePolicy>(dup_u);

  // Labels
  uint64_t n_labels = RedisModule_LoadUnsigned(rdb);
  if (HasIoError(rdb) || n_labels > UINT32_MAX) return nullptr;
  // Grow only as complete records arrive. Older writers allowed large metadata lists.
  for (uint64_t i = 0; i < n_labels; i++) {
    Label l;
    if (!LoadStdString(rdb, &l.key) || !LoadStdString(rdb, &l.value)) return nullptr;
    opts.labels.push_back(std::move(l));
  }

  // Compaction Rules
  uint64_t n_rules = RedisModule_LoadUnsigned(rdb);
  if (HasIoError(rdb) || n_rules > UINT32_MAX) return nullptr;
  std::vector<CompactionRule> rules;
  for (uint64_t i = 0; i < n_rules; i++) {
    CompactionRule r;
    if (!LoadStdString(rdb, &r.dest_key)) return nullptr;
    uint64_t agg_u = RedisModule_LoadUnsigned(rdb);
    r.bucket_duration = RedisModule_LoadSigned(rdb);
    r.align_ts = RedisModule_LoadSigned(rdb);
    uint64_t has_open = RedisModule_LoadUnsigned(rdb);
    if (HasIoError(rdb) || agg_u == 0 || agg_u > static_cast<uint64_t>(AggType::kTwa) ||
        r.bucket_duration <= 0) {
      return nullptr;
    }
    r.agg_type = static_cast<AggType>(agg_u);
    r.has_open_bucket = (has_open != 0);
    if (r.has_open_bucket && !LoadBucketAccumulator(rdb, &r.open_bucket)) {
      return nullptr;
    }
    uint64_t has_prev = RedisModule_LoadUnsigned(rdb);
    if (HasIoError(rdb)) return nullptr;
    r.has_prev_bucket_last = (has_prev != 0);
    if (r.has_prev_bucket_last) {
      r.prev_bucket_last.ts = RedisModule_LoadSigned(rdb);
      r.prev_bucket_last.val = RedisModule_LoadDouble(rdb);
      if (HasIoError(rdb)) return nullptr;
    }
    rules.push_back(std::move(r));
  }

  TimeSeries* ts = TimeSeries::Create(opts);
  if (!ts) return nullptr;
  if (!source_key.empty()) ts->SetSourceKey(source_key);
  ts->MutableRules() = std::move(rules);

  // Chunks
  uint64_t n_chunks = RedisModule_LoadUnsigned(rdb);
  if (HasIoError(rdb) || n_chunks > 10000000ULL) {
    TimeSeries::Destroy(ts);
    return nullptr;
  }

  for (uint64_t i = 0; i < n_chunks; i++) {
    uint64_t c_enc = RedisModule_LoadUnsigned(rdb);
    uint64_t c_max = RedisModule_LoadUnsigned(rdb);
    uint64_t c_cnt = RedisModule_LoadUnsigned(rdb);
    if (HasIoError(rdb) || c_cnt == 0 || c_cnt > 10000000ULL ||
        c_max < kMinChunkSizeBytes || c_max > kMaxChunkSizeBytes) {
      TimeSeries::Destroy(ts);
      return nullptr;
    }

    TsChunk* chunk = nullptr;
    if (c_enc == static_cast<uint64_t>(ChunkEncoding::kCompressed)) {
      uint64_t bit_pos = RedisModule_LoadUnsigned(rdb);
      size_t blen = 0;
      char* buf = RedisModule_LoadStringBuffer(rdb, &blen);
      if (!buf || HasIoError(rdb) || blen > kMaxChunkSizeBytes * 2 ||
          bit_pos > static_cast<uint64_t>(blen) * 8ULL) {
        if (buf) RedisModule_Free(buf);
        TimeSeries::Destroy(ts);
        return nullptr;
      }
      chunk = TsChunk::RestoreCompressed(static_cast<uint32_t>(c_max), reinterpret_cast<const uint8_t*>(buf),
                                         static_cast<uint32_t>(blen), static_cast<uint32_t>(bit_pos),
                                         static_cast<uint32_t>(c_cnt));
      RedisModule_Free(buf);
    } else if (c_enc == static_cast<uint64_t>(ChunkEncoding::kUncompressed)) {
      size_t blen = 0;
      char* buf = RedisModule_LoadStringBuffer(rdb, &blen);
      if (!buf || HasIoError(rdb) || blen > kMaxChunkSizeBytes * 2 || blen != c_cnt * sizeof(Sample)) {
        if (buf) RedisModule_Free(buf);
        TimeSeries::Destroy(ts);
        return nullptr;
      }
      std::vector<Sample> tmp(c_cnt);
      std::memcpy(tmp.data(), buf, blen);
      RedisModule_Free(buf);
      chunk = TsChunk::RestoreUncompressed(static_cast<uint32_t>(c_max), tmp.data(), static_cast<uint32_t>(c_cnt));
    } else {
      TimeSeries::Destroy(ts);
      return nullptr;
    }

    if (!chunk || !ts->AppendRestoredChunk(chunk)) {
      TsChunk::Destroy(chunk);
      TimeSeries::Destroy(ts);
      return nullptr;
    }
  }

  // Index only after the server accepts the key (loaded/restore events).
  // A successfully decoded value may still be discarded due to its TTL.
  GetTsMetrics().rdb_loads.fetch_add(1, std::memory_order_relaxed);
  return ts;
}

void AofRewriteTimeSeries(RedisModuleIO* aof, RedisModuleString* key, void* value) {
  GetTsMetrics().aof_rewrites.fetch_add(1, std::memory_order_relaxed);
  const auto* ts = static_cast<const TimeSeries*>(value);
  size_t chunk_bytes = GetTsConfig().aof_chunk_bytes.load(std::memory_order_relaxed);
  if (chunk_bytes < 4096) chunk_bytes = kDefaultAofChunkBytes;
  auto chunks = EncodeTimeSeriesAofChunks(*ts, chunk_bytes);
  for (const auto& chunk : chunks) {
    RedisModule_EmitAOF(aof, "TS.LOADCHUNK", "sb", key, chunk.data(), chunk.size());
  }
}

void FreeTimeSeries(void* value) {
  // Runs potentially on a lazyfree background thread: NEVER touch LabelIndexManager here!
  TimeSeries::Destroy(static_cast<TimeSeries*>(value));
}

size_t TimeSeriesMemUsage2(RedisModuleKeyOptCtx* /*ctx*/, const void* value, size_t /*sample_size*/) {
  if (!value) return 0;
  return static_cast<const TimeSeries*>(value)->MemoryUsage();
}

void DigestTimeSeries(RedisModuleDigest* digest, void* value) {
  const auto* ts = static_cast<const TimeSeries*>(value);
  RedisModule_DigestAddLongLong(digest, static_cast<long long>(ts->RetentionMs()));
  RedisModule_DigestAddLongLong(digest, static_cast<long long>(ts->GetDuplicatePolicy()));
  RedisModule_DigestAddLongLong(digest, static_cast<long long>(ts->IgnoreMaxTimeDiff()));
  uint64_t ign_val_bits = 0;
  double ign_v = ts->IgnoreMaxValDiff();
  std::memcpy(&ign_val_bits, &ign_v, sizeof(ign_val_bits));
  RedisModule_DigestAddLongLong(digest, static_cast<long long>(ign_val_bits));
  RedisModule_DigestAddStringBuffer(digest, ts->SourceKey().data(), ts->SourceKey().size());

  // Labels (already sorted by key)
  RedisModule_DigestAddLongLong(digest, static_cast<long long>(ts->Labels().size()));
  for (const auto& l : ts->Labels()) {
    RedisModule_DigestAddStringBuffer(digest, l.key.data(), l.key.size());
    RedisModule_DigestAddStringBuffer(digest, l.value.data(), l.value.size());
  }

  // Rules (including open bucket state)
  RedisModule_DigestAddLongLong(digest, static_cast<long long>(ts->Rules().size()));
  for (const auto& r : ts->Rules()) {
    RedisModule_DigestAddStringBuffer(digest, r.dest_key.data(), r.dest_key.size());
    RedisModule_DigestAddLongLong(digest, static_cast<long long>(r.agg_type));
    RedisModule_DigestAddLongLong(digest, static_cast<long long>(r.bucket_duration));
    RedisModule_DigestAddLongLong(digest, static_cast<long long>(r.align_ts));
    RedisModule_DigestAddLongLong(digest, r.has_open_bucket ? 1 : 0);
    if (r.has_open_bucket) {
      RedisModule_DigestAddLongLong(digest, static_cast<long long>(r.open_bucket.bucket_start));
      RedisModule_DigestAddLongLong(digest, static_cast<long long>(r.open_bucket.count));
      uint64_t ob_bits = 0;
      std::memcpy(&ob_bits, &r.open_bucket.sum, sizeof(ob_bits));
      RedisModule_DigestAddLongLong(digest, static_cast<long long>(ob_bits));
    }
    RedisModule_DigestAddLongLong(digest, r.has_prev_bucket_last ? 1 : 0);
    if (r.has_prev_bucket_last) {
      RedisModule_DigestAddLongLong(digest, static_cast<long long>(r.prev_bucket_last.ts));
      uint64_t pv_bits = 0;
      std::memcpy(&pv_bits, &r.prev_bucket_last.val, sizeof(pv_bits));
      RedisModule_DigestAddLongLong(digest, static_cast<long long>(pv_bits));
    }
  }

  // Canonical logical sample stream (independent of compressed/uncompressed or chunk boundaries)
  RedisModule_DigestAddLongLong(digest, static_cast<long long>(ts->TotalSamples()));
  std::vector<Sample> buf;
  for (size_t i = 0; i < ts->ChunkCount(); i++) {
    const TsChunk* c = ts->ChunkAt(i);
    const Sample* raw = c->UncompressedData();
    size_t n = c->Count();
    if (!raw) {
      c->Decode(&buf);
      raw = buf.data();
      n = buf.size();
    }
    for (size_t j = 0; j < n; j++) {
      RedisModule_DigestAddLongLong(digest, static_cast<long long>(raw[j].ts));
      uint64_t vbits = 0;
      std::memcpy(&vbits, &raw[j].val, sizeof(vbits));
      RedisModule_DigestAddLongLong(digest, static_cast<long long>(vbits));
    }
  }
  RedisModule_DigestEndSequence(digest);
}

void* CopyTimeSeries2(RedisModuleKeyOptCtx* ctx, const void* value) {
  if (!value) return nullptr;
  TimeSeries* copy = static_cast<const TimeSeries*>(value)->Clone();
#ifndef REDIS_TIMESERIES_TESTING
  if (copy && ctx && RedisModule_GetToDbIdFromOptCtx && RedisModule_GetToKeyNameFromOptCtx) {
    int to_db = RedisModule_GetToDbIdFromOptCtx(ctx);
    const RedisModuleString* to_key = RedisModule_GetToKeyNameFromOptCtx(ctx);
    if (to_db >= 0 && to_key) {
      size_t klen = 0;
      const char* kptr = RedisModule_StringPtrLen(to_key, &klen);
      LabelIndexManager::Instance().GetDb(to_db).Upsert(std::string(kptr, klen), copy->Labels());
    }
  }
#else
  (void)ctx;
#endif
  return copy;
}

size_t FreeEffortTimeSeries2(RedisModuleKeyOptCtx* /*ctx*/, const void* value) {
  if (!value) return 1;
  return static_cast<const TimeSeries*>(value)->FreeEffort();
}

std::vector<RemovedSeries> removed_series;

void UnlinkTimeSeries2(RedisModuleKeyOptCtx* ctx, const void* value) {
#ifndef REDIS_TIMESERIES_TESTING
  if (ctx && RedisModule_GetDbIdFromOptCtx && RedisModule_GetKeyNameFromOptCtx) {
    int dbid = RedisModule_GetDbIdFromOptCtx(ctx);
    const RedisModuleString* kstr = RedisModule_GetKeyNameFromOptCtx(ctx);
    if (dbid >= 0 && kstr) {
      size_t klen = 0;
      const char* kptr = RedisModule_StringPtrLen(kstr, &klen);
      std::string name(kptr, klen);
      LabelIndexManager::Instance().GetDb(dbid).Remove(name);
      const auto* ts = static_cast<const TimeSeries*>(value);
      if (ts && (!ts->SourceKey().empty() || !ts->Rules().empty())) {
        removed_series.push_back({dbid, name, ts->SourceKey(), {}});
        for (const auto& rule : ts->Rules()) removed_series.back().destinations.push_back(rule.dest_key);
      }
    }
  }
#else
  (void)ctx;
  (void)value;
#endif
}

int DefragTimeSeries(RedisModuleDefragCtx* ctx, RedisModuleString* /*key*/, void** value) {
#ifndef REDIS_TIMESERIES_TESTING
  if (!value || !*value) return 0;
  auto* ts = static_cast<TimeSeries*>(*value);
  // Only defrag POD TsChunks and raw RMAlloc chunk buffers; never bitwise-relocate
  // the TimeSeries wrapper itself since it contains non-trivially-copyable STL members.
  ts->Defrag(&DefragAllocCallback, ctx);
#else
  (void)ctx;
  (void)value;
#endif
  return 0;
}

}  // namespace gemini_ts
