#include "ts_chunk.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <limits>
#include <new>

#include "rm_alloc.h"

namespace gemini_ts {

TsChunk::TsChunk(ChunkEncoding enc, uint32_t max_bytes, bool alloc_initial)
    : encoding_(enc), max_bytes_(max_bytes) {
  if (alloc_initial && encoding_ == ChunkEncoding::kCompressed) {
    uint32_t init_cap = std::min<uint32_t>(max_bytes, 64);
    if (init_cap < 32) init_cap = 32;
    GorillaInit(&gorilla_, init_cap);
  }
}

TsChunk::~TsChunk() {
  if (encoding_ == ChunkEncoding::kCompressed) {
    GorillaDestroy(&gorilla_);
  } else if (uncomp_data_) {
    RMFree(uncomp_data_);
    uncomp_data_ = nullptr;
  }
}

TsChunk* TsChunk::Create(ChunkEncoding enc, uint32_t max_bytes) {
  void* mem = RMAlloc(sizeof(TsChunk));
  if (!mem) return nullptr;
  return new (mem) TsChunk(enc, max_bytes);
}

void TsChunk::Destroy(TsChunk* chunk) {
  if (!chunk) return;
  chunk->~TsChunk();
  RMFree(chunk);
}

TsChunk* TsChunk::Clone() const {
  void* mem = RMAlloc(sizeof(TsChunk));
  if (!mem) return nullptr;
  auto* copy = new (mem) TsChunk(encoding_, max_bytes_, false);
  copy->summary_ = summary_;
  if (encoding_ == ChunkEncoding::kCompressed) {
    if (!GorillaClone(gorilla_, &copy->gorilla_)) {
      Destroy(copy);
      return nullptr;
    }
  } else if (uncomp_count_ > 0 && uncomp_data_) {
    copy->uncomp_data_ = static_cast<Sample*>(RMAlloc(static_cast<size_t>(uncomp_count_) * sizeof(Sample)));
    if (!copy->uncomp_data_) {
      Destroy(copy);
      return nullptr;
    }
    std::memcpy(copy->uncomp_data_, uncomp_data_, static_cast<size_t>(uncomp_count_) * sizeof(Sample));
    copy->uncomp_cap_ = uncomp_count_;
    copy->uncomp_count_ = uncomp_count_;
  }
  return copy;
}

void TsChunk::Defrag(DefragAllocFn fn, void* ctx) {
  if (!fn) return;
  if (encoding_ == ChunkEncoding::kCompressed) {
    GorillaDefrag(&gorilla_, fn, ctx);
  } else if (uncomp_data_) {
    if (void* np = fn(ctx, uncomp_data_)) {
      uncomp_data_ = static_cast<Sample*>(np);
    }
  }
}

uint32_t TsChunk::PayloadBytes() const {
  if (encoding_ == ChunkEncoding::kCompressed) {
    return gorilla_.UsedBytes();
  }
  return uncomp_count_ * static_cast<uint32_t>(sizeof(Sample));
}

size_t TsChunk::MemoryUsage() const {
  size_t total = sizeof(TsChunk);
  if (encoding_ == ChunkEncoding::kCompressed) {
    total += gorilla_.cap_bytes;
  } else {
    total += static_cast<size_t>(uncomp_cap_) * sizeof(Sample);
  }
  return total;
}

void TsChunk::UpdateSummarySample(ChunkSummary* s, int64_t ts, double val) {
  if (s->count == 0) {
    s->first_ts = ts;
    s->first_val = val;
    s->min_val = val;
    s->max_val = val;
    s->sum = val;
    s->mean = val;
    s->m2 = 0.0;
    s->has_nan = std::isnan(val);
  } else {
    if (std::isnan(val) || s->has_nan) {
      s->has_nan = true;
      s->sum = std::numeric_limits<double>::quiet_NaN();
      s->mean = std::numeric_limits<double>::quiet_NaN();
      s->m2 = std::numeric_limits<double>::quiet_NaN();
    } else {
      if (val < s->min_val) s->min_val = val;
      if (val > s->max_val) s->max_val = val;
      s->sum += val;
      double d1 = val - s->mean;
      s->mean += d1 / static_cast<double>(s->count + 1);
      double d2 = val - s->mean;
      s->m2 += d1 * d2;
    }
  }
  s->last_ts = ts;
  s->last_val = val;
  s->count++;
}

bool TsChunk::Append(int64_t ts, double val) {
  if (encoding_ == ChunkEncoding::kCompressed) {
    if (!GorillaAppend(&gorilla_, ts, val)) return false;
  } else {
    if (uncomp_count_ >= uncomp_cap_) {
      uint32_t max_elems = std::max<uint32_t>(1, max_bytes_ / static_cast<uint32_t>(sizeof(Sample)));
      uint32_t new_cap = uncomp_cap_ ? std::min<uint32_t>(uncomp_cap_ * 2, std::max(max_elems, uncomp_cap_ + 1)) : 8;
      if (new_cap <= uncomp_count_) new_cap = uncomp_count_ + 1;
      Sample* nb = static_cast<Sample*>(RMRealloc(uncomp_data_, static_cast<size_t>(new_cap) * sizeof(Sample)));
      if (!nb) return false;
      uncomp_data_ = nb;
      uncomp_cap_ = new_cap;
    }
    uncomp_data_[uncomp_count_++] = Sample{ts, val};
  }
  UpdateSummarySample(&summary_, ts, val);
  return true;
}

bool TsChunk::Decode(std::vector<Sample>* out) const {
  if (encoding_ == ChunkEncoding::kCompressed) {
    return GorillaDecodeAll(gorilla_.data, gorilla_.UsedBytes(), gorilla_.count, out);
  }
  out->assign(uncomp_data_, uncomp_data_ + uncomp_count_);
  return true;
}

bool TsChunk::RebuildFromSamples(const Sample* samples, size_t n) {
  ChunkSummary new_summary{};
  if (encoding_ == ChunkEncoding::kCompressed) {
    // Non-destructive OOM-safe rebuild: construct into temp state and swap only on success.
    GorillaEncoderState tmp{};
    uint32_t init_cap = std::min<uint32_t>(max_bytes_, std::max<uint32_t>(64, static_cast<uint32_t>(n * 4)));
    GorillaInit(&tmp, init_cap);
    for (size_t i = 0; i < n; i++) {
      if (!GorillaAppend(&tmp, samples[i].ts, samples[i].val)) {
        GorillaDestroy(&tmp);
        return false;
      }
      UpdateSummarySample(&new_summary, samples[i].ts, samples[i].val);
    }
    GorillaDestroy(&gorilla_);
    gorilla_ = tmp;
    summary_ = new_summary;
  } else {
    Sample* new_buf = nullptr;
    if (n > 0) {
      new_buf = static_cast<Sample*>(RMAlloc(n * sizeof(Sample)));
      if (!new_buf) return false;
      std::memcpy(new_buf, samples, n * sizeof(Sample));
      for (size_t i = 0; i < n; i++) {
        UpdateSummarySample(&new_summary, samples[i].ts, samples[i].val);
      }
    }
    if (uncomp_data_) RMFree(uncomp_data_);
    uncomp_data_ = new_buf;
    uncomp_cap_ = static_cast<uint32_t>(n);
    uncomp_count_ = static_cast<uint32_t>(n);
    summary_ = new_summary;
  }
  return true;
}

TsChunk* TsChunk::RestoreCompressed(uint32_t max_bytes, const uint8_t* data, uint32_t byte_len, uint32_t bit_pos,
                                    uint32_t count) {
  void* mem = RMAlloc(sizeof(TsChunk));
  if (!mem) return nullptr;
  auto* chunk = new (mem) TsChunk(ChunkEncoding::kCompressed, max_bytes, false);
  if (!GorillaRestoreState(data, byte_len, bit_pos, count, &chunk->gorilla_, &chunk->summary_)) {
    Destroy(chunk);
    return nullptr;
  }
  return chunk;
}

TsChunk* TsChunk::RestoreUncompressed(uint32_t max_bytes, const Sample* samples, uint32_t count) {
  for (uint32_t i = 1; i < count; i++) {
    if (samples[i].ts <= samples[i - 1].ts) return nullptr;
  }
  TsChunk* chunk = Create(ChunkEncoding::kUncompressed, max_bytes);
  if (!chunk) return nullptr;
  if (!chunk->RebuildFromSamples(samples, count)) {
    Destroy(chunk);
    return nullptr;
  }
  return chunk;
}

}  // namespace gemini_ts
