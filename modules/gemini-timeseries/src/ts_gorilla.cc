#include "ts_gorilla.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <limits>

#include "rm_alloc.h"

namespace gemini_ts {

namespace {

inline uint64_t DoubleToBits(double v) {
  uint64_t bits = 0;
  std::memcpy(&bits, &v, sizeof(bits));
  return bits;
}

inline double BitsToDouble(uint64_t bits) {
  double v = 0.0;
  std::memcpy(&v, &bits, sizeof(v));
  return v;
}

inline bool EnsureBitCapacity(GorillaEncoderState* st, uint32_t extra_bits) {
  uint32_t needed_bytes = (st->bit_pos + extra_bits + 7) / 8;
  if (needed_bytes <= st->cap_bytes) return true;
  uint32_t new_cap = st->cap_bytes ? st->cap_bytes * 2 : 64;
  while (new_cap < needed_bytes) new_cap *= 2;
  uint8_t* nb = static_cast<uint8_t*>(RMRealloc(st->data, new_cap));
  if (!nb) return false;
  std::memset(nb + st->cap_bytes, 0, new_cap - st->cap_bytes);
  st->data = nb;
  st->cap_bytes = new_cap;
  return true;
}

inline void WriteBit(GorillaEncoderState* st, uint32_t bit) {
  uint32_t byte_idx = st->bit_pos >> 3;
  uint32_t bit_in_byte = 7 - (st->bit_pos & 7);
  if (bit) {
    st->data[byte_idx] |= static_cast<uint8_t>(1U << bit_in_byte);
  } else {
    st->data[byte_idx] &= static_cast<uint8_t>(~(1U << bit_in_byte));
  }
  st->bit_pos++;
}

inline void WriteBits(GorillaEncoderState* st, uint64_t val, uint8_t nbits) {
  if (nbits == 0) return;
  uint8_t rem = nbits;
  while (rem > 0) {
    uint32_t byte_idx = st->bit_pos >> 3;
    uint32_t bit_offset = st->bit_pos & 7;
    uint8_t avail = static_cast<uint8_t>(8 - bit_offset);
    uint8_t take = rem < avail ? rem : avail;
    uint8_t shift = static_cast<uint8_t>(rem - take);
    uint8_t mask = static_cast<uint8_t>((1U << take) - 1U);
    uint8_t chunk = static_cast<uint8_t>((val >> shift) & mask);
    uint8_t dst_shift = static_cast<uint8_t>(avail - take);
    st->data[byte_idx] &= static_cast<uint8_t>(~(mask << dst_shift));
    st->data[byte_idx] |= static_cast<uint8_t>(chunk << dst_shift);
    st->bit_pos += take;
    rem = static_cast<uint8_t>(rem - take);
  }
}

class BitReader {
 public:
  BitReader(const uint8_t* data, uint32_t total_bits) : data_(data), total_bits_(total_bits) {}

  bool ReadBit(uint32_t* out) {
    if (pos_ >= total_bits_) return false;
    uint32_t byte_idx = pos_ >> 3;
    uint32_t bit_in_byte = 7 - (pos_ & 7);
    *out = (data_[byte_idx] >> bit_in_byte) & 1U;
    pos_++;
    return true;
  }

  bool ReadBits(uint8_t nbits, uint64_t* out) {
    if (nbits == 0) {
      *out = 0;
      return true;
    }
    if (nbits > total_bits_ - pos_) return false;
    uint64_t res = 0;
    uint8_t rem = nbits;
    while (rem > 0) {
      uint32_t byte_idx = pos_ >> 3;
      uint32_t bit_offset = pos_ & 7;
      uint8_t avail = static_cast<uint8_t>(8 - bit_offset);
      uint8_t take = rem < avail ? rem : avail;
      uint8_t shift = static_cast<uint8_t>(avail - take);
      uint8_t mask = static_cast<uint8_t>((1U << take) - 1U);
      uint8_t chunk = static_cast<uint8_t>((data_[byte_idx] >> shift) & mask);
      res = (res << take) | chunk;
      pos_ += take;
      rem = static_cast<uint8_t>(rem - take);
    }
    *out = res;
    return true;
  }

  uint32_t Pos() const { return pos_; }

 private:
  const uint8_t* data_;
  uint32_t total_bits_;
  uint32_t pos_ = 0;
};

inline void UpdateSummarySample(ChunkSummary* s, int64_t ts, double val) {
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

}  // namespace

void GorillaInit(GorillaEncoderState* st, uint32_t initial_cap_bytes) {
  *st = GorillaEncoderState{};
  if (initial_cap_bytes > 0) {
    st->data = static_cast<uint8_t*>(RMCalloc(1, initial_cap_bytes));
    if (st->data) {
      st->cap_bytes = initial_cap_bytes;
    }
  }
}

void GorillaDestroy(GorillaEncoderState* st) {
  if (st->data) {
    RMFree(st->data);
    st->data = nullptr;
  }
  st->cap_bytes = 0;
  st->bit_pos = 0;
  st->count = 0;
}

bool GorillaClone(const GorillaEncoderState& src, GorillaEncoderState* dst) {
  *dst = src;
  dst->data = nullptr;
  if (src.cap_bytes > 0 && src.data) {
    uint32_t used = src.UsedBytes();
    uint32_t alloc_bytes = std::max<uint32_t>(used, 32);
    dst->data = static_cast<uint8_t*>(RMCalloc(1, alloc_bytes));
    if (!dst->data) {
      dst->cap_bytes = 0;
      return false;
    }
    if (used > 0) std::memcpy(dst->data, src.data, used);
    dst->cap_bytes = alloc_bytes;
  }
  return true;
}

void GorillaDefrag(GorillaEncoderState* st, DefragAllocFn fn, void* ctx) {
  if (!st || !st->data || !fn) return;
  if (void* np = fn(ctx, st->data)) {
    st->data = static_cast<uint8_t*>(np);
  }
}

bool GorillaAppend(GorillaEncoderState* st, int64_t ts, double val) {
  // Worst-case bits per sample: 5 + 64 (ts) + 1 + 1 + 5 + 6 + 64 (val) = 146 bits.
  if (!EnsureBitCapacity(st, 160)) return false;

  uint64_t val_bits = DoubleToBits(val);

  if (st->count == 0) {
    WriteBits(st, static_cast<uint64_t>(ts), 64);
    WriteBits(st, val_bits, 64);
    st->prev_ts = ts;
    st->prev_delta = 0;
    st->prev_val_bits = val_bits;
    st->prev_leading = 0xFF;
    st->prev_trailing = 0;
    st->count = 1;
    return true;
  }

  // Encode timestamp
  uint64_t delta = static_cast<uint64_t>(ts) - static_cast<uint64_t>(st->prev_ts);
  if (st->count == 1) {
    if (delta < (1ULL << 14)) {
      WriteBit(st, 0);
      WriteBits(st, delta, 14);
    } else if (delta < (1ULL << 32)) {
      WriteBits(st, 0b10, 2);
      WriteBits(st, delta, 32);
    } else {
      WriteBits(st, 0b11, 2);
      WriteBits(st, delta, 64);
    }
  } else {
    uint64_t dod_u = delta - st->prev_delta;
    int64_t dod_s = static_cast<int64_t>(dod_u);
    if (dod_s == 0) {
      WriteBit(st, 0);
    } else if (dod_s >= -63 && dod_s <= 64) {
      WriteBits(st, 0b10, 2);
      WriteBits(st, static_cast<uint64_t>(dod_s + 63), 7);
    } else if (dod_s >= -255 && dod_s <= 256) {
      WriteBits(st, 0b110, 3);
      WriteBits(st, static_cast<uint64_t>(dod_s + 255), 9);
    } else if (dod_s >= -2047 && dod_s <= 2048) {
      WriteBits(st, 0b1110, 4);
      WriteBits(st, static_cast<uint64_t>(dod_s + 2047), 12);
    } else if (dod_s >= -2147483647LL && dod_s <= 2147483648LL) {
      WriteBits(st, 0b11110, 5);
      WriteBits(st, static_cast<uint64_t>(dod_s + 2147483647LL), 32);
    } else {
      WriteBits(st, 0b11111, 5);
      WriteBits(st, dod_u, 64);
    }
  }

  // Encode value (XOR)
  uint64_t x = val_bits ^ st->prev_val_bits;
  if (x == 0) {
    WriteBit(st, 0);
  } else {
    WriteBit(st, 1);
    uint8_t leading = static_cast<uint8_t>(__builtin_clzll(x));
    uint8_t trailing = static_cast<uint8_t>(__builtin_ctzll(x));
    if (leading > 31) leading = 31;

    if (st->prev_leading != 0xFF && leading >= st->prev_leading && trailing >= st->prev_trailing) {
      WriteBit(st, 0);
      uint8_t sig_bits = static_cast<uint8_t>(64 - st->prev_leading - st->prev_trailing);
      WriteBits(st, x >> st->prev_trailing, sig_bits);
    } else {
      WriteBit(st, 1);
      uint8_t sig_bits = static_cast<uint8_t>(64 - leading - trailing);
      WriteBits(st, leading, 5);
      WriteBits(st, static_cast<uint8_t>(sig_bits - 1), 6);
      WriteBits(st, x >> trailing, sig_bits);
      st->prev_leading = leading;
      st->prev_trailing = trailing;
    }
  }

  st->prev_ts = ts;
  st->prev_delta = delta;
  st->prev_val_bits = val_bits;
  st->count++;
  return true;
}

bool GorillaDecodeAll(const uint8_t* data, uint32_t byte_len, uint32_t count, std::vector<Sample>* out) {
  out->clear();
  if (count == 0) return true;
  if (!data || byte_len == 0 || byte_len > (UINT32_MAX / 8)) return false;

  out->reserve(count);
  BitReader br(data, byte_len * 8);

  uint64_t ts_u = 0;
  uint64_t val_bits = 0;
  if (!br.ReadBits(64, &ts_u) || !br.ReadBits(64, &val_bits)) return false;

  int64_t prev_ts = static_cast<int64_t>(ts_u);
  uint64_t prev_delta = 0;
  uint64_t prev_val_bits = val_bits;
  uint8_t prev_leading = 0xFF;
  uint8_t prev_trailing = 0;
  out->push_back(Sample{prev_ts, BitsToDouble(val_bits)});

  for (uint32_t i = 1; i < count; i++) {
    uint64_t delta = 0;
    if (i == 1) {
      uint32_t b0 = 0;
      if (!br.ReadBit(&b0)) return false;
      if (b0 == 0) {
        if (!br.ReadBits(14, &delta)) return false;
      } else {
        uint32_t b1 = 0;
        if (!br.ReadBit(&b1)) return false;
        if (b1 == 0) {
          if (!br.ReadBits(32, &delta)) return false;
        } else {
          if (!br.ReadBits(64, &delta)) return false;
        }
      }
    } else {
      uint32_t b = 0;
      if (!br.ReadBit(&b)) return false;
      uint64_t dod_u = 0;
      if (b == 0) {
        dod_u = 0;
      } else {
        if (!br.ReadBit(&b)) return false;
        if (b == 0) {
          uint64_t v = 0;
          if (!br.ReadBits(7, &v)) return false;
          dod_u = static_cast<uint64_t>(static_cast<int64_t>(v) - 63);
        } else {
          if (!br.ReadBit(&b)) return false;
          if (b == 0) {
            uint64_t v = 0;
            if (!br.ReadBits(9, &v)) return false;
            dod_u = static_cast<uint64_t>(static_cast<int64_t>(v) - 255);
          } else {
            if (!br.ReadBit(&b)) return false;
            if (b == 0) {
              uint64_t v = 0;
              if (!br.ReadBits(12, &v)) return false;
              dod_u = static_cast<uint64_t>(static_cast<int64_t>(v) - 2047);
            } else {
              if (!br.ReadBit(&b)) return false;
              if (b == 0) {
                uint64_t v = 0;
                if (!br.ReadBits(32, &v)) return false;
                dod_u = static_cast<uint64_t>(static_cast<int64_t>(v) - 2147483647LL);
              } else {
                if (!br.ReadBits(64, &dod_u)) return false;
              }
            }
          }
        }
      }
      delta = prev_delta + dod_u;
    }

    int64_t cur_ts = static_cast<int64_t>(static_cast<uint64_t>(prev_ts) + delta);

    uint32_t vbit = 0;
    if (!br.ReadBit(&vbit)) return false;
    uint64_t cur_val_bits = prev_val_bits;
    if (vbit == 1) {
      uint32_t ctrl = 0;
      if (!br.ReadBit(&ctrl)) return false;
      if (ctrl == 0) {
        if (prev_leading == 0xFF) return false;
        uint8_t sig_bits = static_cast<uint8_t>(64 - prev_leading - prev_trailing);
        uint64_t sig = 0;
        if (!br.ReadBits(sig_bits, &sig)) return false;
        cur_val_bits = prev_val_bits ^ (sig << prev_trailing);
      } else {
        uint64_t lead = 0, sig_m1 = 0;
        if (!br.ReadBits(5, &lead) || !br.ReadBits(6, &sig_m1)) return false;
        uint8_t sig_bits = static_cast<uint8_t>(sig_m1 + 1);
        if (lead + sig_bits > 64) return false;
        uint8_t trailing = static_cast<uint8_t>(64 - lead - sig_bits);
        uint64_t sig = 0;
        if (!br.ReadBits(sig_bits, &sig)) return false;
        cur_val_bits = prev_val_bits ^ (sig << trailing);
        prev_leading = static_cast<uint8_t>(lead);
        prev_trailing = trailing;
      }
    }

    out->push_back(Sample{cur_ts, BitsToDouble(cur_val_bits)});
    prev_ts = cur_ts;
    prev_delta = delta;
    prev_val_bits = cur_val_bits;
  }

  return true;
}

bool GorillaRestoreState(const uint8_t* data, uint32_t byte_len, uint32_t bit_pos, uint32_t count,
                         GorillaEncoderState* out_state, ChunkSummary* out_summary) {
  *out_state = GorillaEncoderState{};
  if (out_summary) *out_summary = ChunkSummary{};
  if (count == 0) return bit_pos == 0;
  if (!data || byte_len == 0 || byte_len > (UINT32_MAX / 8) || bit_pos > byte_len * 8) return false;

  BitReader br(data, bit_pos);
  uint64_t ts_u = 0, val_bits = 0;
  if (!br.ReadBits(64, &ts_u) || !br.ReadBits(64, &val_bits)) return false;

  int64_t prev_ts = static_cast<int64_t>(ts_u);
  uint64_t prev_delta = 0;
  uint64_t prev_val_bits = val_bits;
  uint8_t prev_leading = 0xFF;
  uint8_t prev_trailing = 0;

  if (out_summary) UpdateSummarySample(out_summary, prev_ts, BitsToDouble(val_bits));

  for (uint32_t i = 1; i < count; i++) {
    uint64_t delta = 0;
    if (i == 1) {
      uint32_t b0 = 0;
      if (!br.ReadBit(&b0)) return false;
      if (b0 == 0) {
        if (!br.ReadBits(14, &delta)) return false;
      } else {
        uint32_t b1 = 0;
        if (!br.ReadBit(&b1)) return false;
        if (b1 == 0) {
          if (!br.ReadBits(32, &delta)) return false;
        } else {
          if (!br.ReadBits(64, &delta)) return false;
        }
      }
    } else {
      uint32_t b = 0;
      if (!br.ReadBit(&b)) return false;
      uint64_t dod_u = 0;
      if (b == 0) {
        dod_u = 0;
      } else {
        if (!br.ReadBit(&b)) return false;
        if (b == 0) {
          uint64_t v = 0;
          if (!br.ReadBits(7, &v)) return false;
          dod_u = static_cast<uint64_t>(static_cast<int64_t>(v) - 63);
        } else {
          if (!br.ReadBit(&b)) return false;
          if (b == 0) {
            uint64_t v = 0;
            if (!br.ReadBits(9, &v)) return false;
            dod_u = static_cast<uint64_t>(static_cast<int64_t>(v) - 255);
          } else {
            if (!br.ReadBit(&b)) return false;
            if (b == 0) {
              uint64_t v = 0;
              if (!br.ReadBits(12, &v)) return false;
              dod_u = static_cast<uint64_t>(static_cast<int64_t>(v) - 2047);
            } else {
              if (!br.ReadBit(&b)) return false;
              if (b == 0) {
                uint64_t v = 0;
                if (!br.ReadBits(32, &v)) return false;
                dod_u = static_cast<uint64_t>(static_cast<int64_t>(v) - 2147483647LL);
              } else {
                if (!br.ReadBits(64, &dod_u)) return false;
              }
            }
          }
        }
      }
      delta = prev_delta + dod_u;
    }

    int64_t cur_ts = static_cast<int64_t>(static_cast<uint64_t>(prev_ts) + delta);
    if (cur_ts <= prev_ts) return false;  // Timestamps in a chunk must be strictly increasing

    uint32_t vbit = 0;
    if (!br.ReadBit(&vbit)) return false;
    uint64_t cur_val_bits = prev_val_bits;
    if (vbit == 1) {
      uint32_t ctrl = 0;
      if (!br.ReadBit(&ctrl)) return false;
      if (ctrl == 0) {
        if (prev_leading == 0xFF) return false;
        uint8_t sig_bits = static_cast<uint8_t>(64 - prev_leading - prev_trailing);
        uint64_t sig = 0;
        if (!br.ReadBits(sig_bits, &sig)) return false;
        cur_val_bits = prev_val_bits ^ (sig << prev_trailing);
      } else {
        uint64_t lead = 0, sig_m1 = 0;
        if (!br.ReadBits(5, &lead) || !br.ReadBits(6, &sig_m1)) return false;
        uint8_t sig_bits = static_cast<uint8_t>(sig_m1 + 1);
        if (lead + sig_bits > 64) return false;
        uint8_t trailing = static_cast<uint8_t>(64 - lead - sig_bits);
        uint64_t sig = 0;
        if (!br.ReadBits(sig_bits, &sig)) return false;
        cur_val_bits = prev_val_bits ^ (sig << trailing);
        prev_leading = static_cast<uint8_t>(lead);
        prev_trailing = trailing;
      }
    }

    if (out_summary) UpdateSummarySample(out_summary, cur_ts, BitsToDouble(cur_val_bits));
    prev_ts = cur_ts;
    prev_delta = delta;
    prev_val_bits = cur_val_bits;
  }

  if (br.Pos() != bit_pos) return false;

  uint32_t used = (bit_pos + 7) / 8;
  uint32_t alloc_bytes = std::max<uint32_t>(used, 32);
  uint8_t* buf = static_cast<uint8_t*>(RMCalloc(1, alloc_bytes));
  if (!buf) return false;
  if (used > 0) std::memcpy(buf, data, used);

  out_state->data = buf;
  out_state->cap_bytes = alloc_bytes;
  out_state->bit_pos = bit_pos;
  out_state->count = count;
  out_state->prev_ts = prev_ts;
  out_state->prev_delta = prev_delta;
  out_state->prev_val_bits = prev_val_bits;
  out_state->prev_leading = prev_leading;
  out_state->prev_trailing = prev_trailing;
  return true;
}

}  // namespace gemini_ts
