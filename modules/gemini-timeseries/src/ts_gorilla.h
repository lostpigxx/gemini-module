#pragma once

#include <bit>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <type_traits>
#include <utility>
#include <vector>

#include "ts_types.h"

namespace gemini_ts {

// Incremental Gorilla encoder state (stored inside TsChunk for O(1) appends).
struct GorillaEncoderState {
  uint8_t* data = nullptr;
  uint32_t cap_bytes = 0;
  uint32_t bit_pos = 0;
  uint32_t count = 0;
  int64_t prev_ts = 0;
  uint64_t prev_delta = 0;
  uint64_t prev_val_bits = 0;
  uint8_t prev_leading = 0xFF;
  uint8_t prev_trailing = 0;

  uint32_t UsedBytes() const { return (bit_pos + 7) / 8; }
};

inline double GorillaBitsToDouble(uint64_t bits) {
  double v = 0.0;
  std::memcpy(&v, &bits, sizeof(bits));
  return v;
}

// 64-bit MSB-first buffered bit reader for high-throughput Gorilla decoding.
class GorillaBitReader {
 public:
  GorillaBitReader(const uint8_t* data, uint32_t total_bits)
      : ptr_(data), end_(data + ((total_bits + 7U) >> 3)), total_bits_(total_bits) {
    Refill();
  }

  inline void Refill() {
    if (avail_ <= 56U && ptr_ + 8 <= end_) {
      uint64_t word = 0;
      std::memcpy(&word, ptr_, 8);
#if !defined(__BYTE_ORDER__) || __BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__
      word = __builtin_bswap64(word);
#endif
      uint32_t bytes_consumed = (64U - avail_) >> 3;
      uint32_t keep_bits = bytes_consumed << 3;
      if (keep_bits < 64U) {
        word &= (~0ULL << (64U - keep_bits));
      }
      buf_ |= (word >> avail_);
      ptr_ += bytes_consumed;
      avail_ += keep_bits;
      return;
    }
    while (avail_ <= 56U && ptr_ < end_) {
      buf_ |= static_cast<uint64_t>(*ptr_++) << (56U - avail_);
      avail_ += 8U;
    }
  }

  inline void EnsureBits(uint8_t n) {
    if (avail_ < n) Refill();
  }

  inline uint64_t Peek64() const { return buf_; }
  inline uint32_t RemainingBits() const { return total_bits_ - pos_; }

  inline void Consume(uint8_t n) {
    buf_ <<= n;
    avail_ -= n;
    pos_ += n;
  }

  inline bool ReadBit(uint32_t* out) {
    if (pos_ >= total_bits_) return false;
    if (avail_ == 0U) Refill();
    *out = static_cast<uint32_t>(buf_ >> 63);
    buf_ <<= 1;
    avail_--;
    pos_++;
    return true;
  }

  inline bool ReadBits(uint8_t nbits, uint64_t* out) {
    if (nbits == 0U) {
      *out = 0;
      return true;
    }
    if (nbits > total_bits_ - pos_) return false;
    if (nbits <= 56U) {
      if (avail_ < nbits) Refill();
      *out = buf_ >> (64U - nbits);
      buf_ <<= nbits;
      avail_ -= nbits;
      pos_ += nbits;
      return true;
    }
    uint64_t hi = 0;
    uint64_t lo = 0;
    uint8_t lo_bits = static_cast<uint8_t>(nbits - 32U);
    if (!ReadBits(32U, &hi) || !ReadBits(lo_bits, &lo)) return false;
    *out = (hi << lo_bits) | lo;
    return true;
  }

  uint32_t Pos() const { return pos_; }

 private:
  const uint8_t* ptr_;
  const uint8_t* end_;
  uint64_t buf_ = 0;
  uint32_t avail_ = 0;
  uint32_t total_bits_;
  uint32_t pos_ = 0;
};

struct GorillaDecodeCursor {
  int64_t prev_ts = 0;
  uint64_t prev_delta = 0;
  uint64_t prev_val_bits = 0;
  uint8_t prev_leading = 0xFF;
  uint8_t prev_trailing = 0;
};

inline bool GorillaDecodeFirstDelta(GorillaBitReader* br, uint64_t* out_delta) {
  if (br->RemainingBits() == 0U) return false;
  br->EnsureBits(34U);
  uint64_t w = br->Peek64();
  if ((w >> 63) == 0U) {
    if (br->RemainingBits() < 15U) return false;
    *out_delta = (w >> (64U - 15U)) & 0x3FFFULL;
    br->Consume(15U);
    return true;
  }
  if (br->RemainingBits() < 2U) return false;
  if (((w >> 62) & 1U) == 0U) {
    if (br->RemainingBits() < 34U) return false;
    *out_delta = (w >> (64U - 34U)) & 0xFFFFFFFFULL;
    br->Consume(34U);
    return true;
  }
  br->Consume(2U);
  return br->ReadBits(64U, out_delta);
}

inline bool GorillaDecodeDoD(GorillaBitReader* br, uint64_t* out_dod) {
  const uint32_t rem = br->RemainingBits();
  if (rem == 0U) return false;
  br->EnsureBits(5U);
  const uint64_t w = br->Peek64();
  const int ones = std::countl_one(w);
  if (ones == 0) {
    br->Consume(1U);
    *out_dod = 0;
    return true;
  }
  if (ones == 1) {
    if (rem < 9U) return false;
    br->EnsureBits(9U);
    uint64_t v = (br->Peek64() >> (64U - 9U)) & 0x7FULL;
    br->Consume(9U);
    *out_dod = static_cast<uint64_t>(static_cast<int64_t>(v) - 63);
    return true;
  }
  if (ones == 2) {
    if (rem < 12U) return false;
    br->EnsureBits(12U);
    uint64_t v = (br->Peek64() >> (64U - 12U)) & 0x1FFULL;
    br->Consume(12U);
    *out_dod = static_cast<uint64_t>(static_cast<int64_t>(v) - 255);
    return true;
  }
  if (ones == 3) {
    if (rem < 16U) return false;
    br->EnsureBits(16U);
    uint64_t v = (br->Peek64() >> (64U - 16U)) & 0xFFFULL;
    br->Consume(16U);
    *out_dod = static_cast<uint64_t>(static_cast<int64_t>(v) - 2047);
    return true;
  }
  if (ones == 4) {
    if (rem < 37U) return false;
    br->EnsureBits(37U);
    uint64_t v = (br->Peek64() >> (64U - 37U)) & 0xFFFFFFFFULL;
    br->Consume(37U);
    *out_dod = static_cast<uint64_t>(static_cast<int64_t>(v) - 2147483647LL);
    return true;
  }
  if (rem < 5U) return false;
  br->Consume(5U);
  return br->ReadBits(64U, out_dod);
}

inline bool GorillaDecodeValue(GorillaBitReader* br, GorillaDecodeCursor* cur, uint64_t* out_val_bits) {
  const uint32_t rem = br->RemainingBits();
  if (rem == 0U) return false;
  br->EnsureBits(2U);
  const uint64_t w = br->Peek64();
  if ((w >> 63) == 0U) {
    br->Consume(1U);
    *out_val_bits = cur->prev_val_bits;
    return true;
  }
  if (rem < 2U) return false;
  if (((w >> 62) & 1U) == 0U) {
    if (cur->prev_leading == 0xFF) return false;
    br->Consume(2U);
    uint8_t sig_bits = static_cast<uint8_t>(64U - cur->prev_leading - cur->prev_trailing);
    uint64_t sig = 0;
    if (!br->ReadBits(sig_bits, &sig)) return false;
    *out_val_bits = cur->prev_val_bits ^ (sig << cur->prev_trailing);
    return true;
  }
  if (rem < 13U) return false;
  br->EnsureBits(13U);
  uint64_t hdr = (br->Peek64() >> (64U - 13U)) & 0x7FFULL;
  br->Consume(13U);
  uint64_t lead = hdr >> 6;
  uint8_t sig_bits = static_cast<uint8_t>((hdr & 0x3FU) + 1U);
  if (lead + sig_bits > 64U) return false;
  uint8_t trailing = static_cast<uint8_t>(64U - lead - sig_bits);
  uint64_t sig = 0;
  if (!br->ReadBits(sig_bits, &sig)) return false;
  *out_val_bits = cur->prev_val_bits ^ (sig << trailing);
  cur->prev_leading = static_cast<uint8_t>(lead);
  cur->prev_trailing = trailing;
  return true;
}

// Streaming Gorilla decoder. `on_sample(int64_t ts, double val)` may return `void`
// or `bool` (returning `false` stops decoding early and returns `true`).
template <typename OnSample>
inline bool GorillaDecodeStream(GorillaBitReader* br, uint32_t count, bool check_strict_monotonic,
                                OnSample&& on_sample, GorillaDecodeCursor* out_cursor) {
  if (count == 0) return true;
  uint64_t ts_u = 0;
  uint64_t val_bits = 0;
  if (!br->ReadBits(64, &ts_u) || !br->ReadBits(64, &val_bits)) return false;

  GorillaDecodeCursor cur;
  cur.prev_ts = static_cast<int64_t>(ts_u);
  cur.prev_val_bits = val_bits;

  using RetType = decltype(on_sample(cur.prev_ts, GorillaBitsToDouble(val_bits)));
  if constexpr (std::is_same_v<RetType, bool>) {
    if (!on_sample(cur.prev_ts, GorillaBitsToDouble(val_bits))) {
      if (out_cursor) *out_cursor = cur;
      return true;
    }
  } else {
    on_sample(cur.prev_ts, GorillaBitsToDouble(val_bits));
  }

  for (uint32_t i = 1; i < count; i++) {
    uint64_t delta = 0;
    if (i == 1) {
      if (!GorillaDecodeFirstDelta(br, &delta)) return false;
    } else {
      uint64_t dod_u = 0;
      if (!GorillaDecodeDoD(br, &dod_u)) return false;
      delta = cur.prev_delta + dod_u;
    }

    int64_t cur_ts = static_cast<int64_t>(static_cast<uint64_t>(cur.prev_ts) + delta);
    if (check_strict_monotonic && cur_ts <= cur.prev_ts) return false;

    uint64_t cur_val_bits = 0;
    if (!GorillaDecodeValue(br, &cur, &cur_val_bits)) return false;

    cur.prev_ts = cur_ts;
    cur.prev_delta = delta;
    cur.prev_val_bits = cur_val_bits;

    if constexpr (std::is_same_v<RetType, bool>) {
      if (!on_sample(cur_ts, GorillaBitsToDouble(cur_val_bits))) {
        if (out_cursor) *out_cursor = cur;
        return true;
      }
    } else {
      on_sample(cur_ts, GorillaBitsToDouble(cur_val_bits));
    }
  }

  if (out_cursor) *out_cursor = cur;
  return true;
}

void GorillaInit(GorillaEncoderState* st, uint32_t initial_cap_bytes);
void GorillaDestroy(GorillaEncoderState* st);
void GorillaShrinkToFit(GorillaEncoderState* st);
bool GorillaClone(const GorillaEncoderState& src, GorillaEncoderState* dst);
void GorillaDefrag(GorillaEncoderState* st, DefragAllocFn fn, void* ctx);

// Appends a sample with ts > prev_ts (for count > 0).
// Optional `max_bytes` caps exponential growth to avoid over-allocating past chunk boundary.
// Returns false on allocation failure.
bool GorillaAppend(GorillaEncoderState* st, int64_t ts, double val, uint32_t max_bytes = 0);

// Decodes all `count` samples from raw compressed buffer into `out`.
// Returns false if bitstream is truncated or malformed.
bool GorillaDecodeAll(const uint8_t* data, uint32_t byte_len, uint32_t count, std::vector<Sample>* out);

// Rebuilds encoder state from an existing validated bitstream (used by RDB/AOF load).
// Decodes the bitstream to recover prev_ts / prev_delta / prev_val_bits / prev_leading / prev_trailing
// and optionally populates ChunkSummary.
bool GorillaRestoreState(const uint8_t* data, uint32_t byte_len, uint32_t bit_pos, uint32_t count,
                         GorillaEncoderState* out_state, ChunkSummary* out_summary);

}  // namespace gemini_ts
