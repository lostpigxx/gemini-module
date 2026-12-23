#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <limits>
#include <string>
#include <string_view>
#include <vector>

namespace gemini {

inline constexpr size_t kDefaultAofChunkSize = 65536;  // 64 KiB

// Little-endian binary writer backed by a caller-owned std::string.
class BinWriter {
 public:
  explicit BinWriter(std::string* out) noexcept : out_(out) {}

  void WriteU8(uint8_t v) { out_->push_back(static_cast<char>(v)); }

  void WriteU16(uint16_t v) {
    char buf[2];
    buf[0] = static_cast<char>(v & 0xFFU);
    buf[1] = static_cast<char>((v >> 8) & 0xFFU);
    out_->append(buf, sizeof(buf));
  }

  void WriteU32(uint32_t v) {
    char buf[4];
    buf[0] = static_cast<char>(v & 0xFFU);
    buf[1] = static_cast<char>((v >> 8) & 0xFFU);
    buf[2] = static_cast<char>((v >> 16) & 0xFFU);
    buf[3] = static_cast<char>((v >> 24) & 0xFFU);
    out_->append(buf, sizeof(buf));
  }

  void WriteI32(int32_t v) { WriteU32(static_cast<uint32_t>(v)); }

  void WriteU64(uint64_t v) {
    char buf[8];
    for (int i = 0; i < 8; ++i) {
      buf[i] = static_cast<char>((v >> (i * 8)) & 0xFFU);
    }
    out_->append(buf, sizeof(buf));
  }

  void WriteI64(int64_t v) { WriteU64(static_cast<uint64_t>(v)); }

  void WriteDouble(double v) {
    uint64_t bits = 0;
    std::memcpy(&bits, &v, sizeof(bits));
    WriteU64(bits);
  }

  // Unsigned LEB128 varint (at most 10 bytes for 64-bit values).
  void WriteVarint(uint64_t v) {
    char buf[10];
    size_t n = 0;
    do {
      uint8_t b = static_cast<uint8_t>(v & 0x7FU);
      v >>= 7;
      if (v != 0) b |= 0x80U;
      buf[n++] = static_cast<char>(b);
    } while (v != 0);
    out_->append(buf, n);
  }

  void WriteRaw(const void* data, size_t len) {
    if (len > 0) out_->append(static_cast<const char*>(data), len);
  }

  void WriteRaw(std::string_view sv) {
    if (!sv.empty()) out_->append(sv.data(), sv.size());
  }

  // u32 length-prefixed byte string.
  void WriteBytes(std::string_view sv) {
    WriteU32(static_cast<uint32_t>(sv.size()));
    WriteRaw(sv);
  }

  // Unsigned LEB128 length-prefixed byte string.
  void WriteVarBytes(std::string_view sv) {
    WriteVarint(sv.size());
    WriteRaw(sv);
  }

  std::string* Buffer() const noexcept { return out_; }
  size_t Size() const noexcept { return out_->size(); }

 private:
  std::string* out_;
};

// Strictly bounds-checked little-endian binary reader.
// Sets Incomplete() whenever a read fails specifically due to insufficient bytes,
// enabling streaming decoders (e.g. chunked LOADCHUNK) to distinguish truncation
// from malformed payloads.
class BinReader {
 public:
  BinReader(const uint8_t* data, size_t len) noexcept : data_(data), len_(len), pos_(0) {}
  BinReader(const char* data, size_t len) noexcept
      : data_(reinterpret_cast<const uint8_t*>(data)), len_(len), pos_(0) {}
  explicit BinReader(std::string_view sv) noexcept
      : data_(reinterpret_cast<const uint8_t*>(sv.data())), len_(sv.size()), pos_(0) {}

  size_t Pos() const noexcept { return pos_; }
  size_t Size() const noexcept { return len_; }
  size_t Remaining() const noexcept { return len_ - pos_; }
  bool AtEnd() const noexcept { return pos_ == len_; }
  bool Incomplete() const noexcept { return incomplete_; }
  const uint8_t* Data() const noexcept { return data_; }
  const uint8_t* Current() const noexcept { return data_ + pos_; }

  bool Has(size_t n) const noexcept { return n <= len_ - pos_; }

  // Checks whether at least `n` bytes remain, marking Incomplete() if not.
  bool Require(size_t n) noexcept {
    if (n > len_ - pos_) {
      incomplete_ = true;
      return false;
    }
    return true;
  }

  bool Skip(size_t n) noexcept {
    if (!Require(n)) return false;
    pos_ += n;
    return true;
  }

  void ResetIncomplete() noexcept { incomplete_ = false; }

  bool MatchMagic(const char* magic, size_t len) noexcept {
    if (!Require(len)) return false;
    if (std::memcmp(data_ + pos_, magic, len) != 0) return false;
    pos_ += len;
    return true;
  }

  bool ReadU8(uint8_t* out) noexcept {
    if (!Require(1)) return false;
    *out = data_[pos_++];
    return true;
  }

  bool ReadU16(uint16_t* out) noexcept {
    if (!Require(2)) return false;
    uint16_t v = static_cast<uint16_t>(data_[pos_]) | (static_cast<uint16_t>(data_[pos_ + 1]) << 8);
    pos_ += 2;
    *out = v;
    return true;
  }

  bool ReadU32(uint32_t* out) noexcept {
    if (!Require(4)) return false;
    uint32_t v = static_cast<uint32_t>(data_[pos_]) | (static_cast<uint32_t>(data_[pos_ + 1]) << 8) |
                 (static_cast<uint32_t>(data_[pos_ + 2]) << 16) | (static_cast<uint32_t>(data_[pos_ + 3]) << 24);
    pos_ += 4;
    *out = v;
    return true;
  }

  bool ReadI32(int32_t* out) noexcept {
    uint32_t u = 0;
    if (!ReadU32(&u)) return false;
    *out = static_cast<int32_t>(u);
    return true;
  }

  bool ReadU64(uint64_t* out) noexcept {
    if (!Require(8)) return false;
    uint64_t v = 0;
    for (int i = 0; i < 8; ++i) {
      v |= static_cast<uint64_t>(data_[pos_ + i]) << (i * 8);
    }
    pos_ += 8;
    *out = v;
    return true;
  }

  bool ReadI64(int64_t* out) noexcept {
    uint64_t u = 0;
    if (!ReadU64(&u)) return false;
    *out = static_cast<int64_t>(u);
    return true;
  }

  bool ReadDouble(double* out) noexcept {
    uint64_t bits = 0;
    if (!ReadU64(&bits)) return false;
    std::memcpy(out, &bits, sizeof(*out));
    return true;
  }

  // Canonical unsigned LEB128: at most 10 bytes, minimal encoding (no trailing zero byte),
  // no overflow past 64 bits.
  bool ReadVarint(uint64_t* out) noexcept {
    uint64_t r = 0;
    for (int i = 0; i < 10; ++i) {
      if (!Require(1)) return false;
      uint8_t b = data_[pos_++];
      if (i == 9 && b > 1) return false;
      r |= static_cast<uint64_t>(b & 0x7FU) << (7 * i);
      if ((b & 0x80U) == 0) {
        if (i > 0 && b == 0) return false;
        *out = r;
        return true;
      }
    }
    return false;
  }

  // Reads a varint record count and rejects counts larger than remaining bytes can hold.
  bool ReadVarCount(uint64_t* out, size_t min_record_bytes) noexcept {
    if (!ReadVarint(out)) return false;
    if (min_record_bytes > 0 && *out > Remaining() / min_record_bytes) return false;
    return true;
  }

  bool ReadRaw(size_t n, std::string_view* out) noexcept {
    if (!Require(n)) return false;
    *out = std::string_view(reinterpret_cast<const char*>(data_ + pos_), n);
    pos_ += n;
    return true;
  }

  bool ReadRaw(void* dst, size_t n) noexcept {
    if (!Require(n)) return false;
    if (n > 0) std::memcpy(dst, data_ + pos_, n);
    pos_ += n;
    return true;
  }

  // Reads a u32 length-prefixed byte slice into a string_view.
  // Note: exceeding `max_len` fails WITHOUT setting Incomplete().
  bool ReadBytes(std::string_view* out, size_t max_len = std::numeric_limits<size_t>::max()) noexcept {
    uint32_t n = 0;
    if (!ReadU32(&n)) return false;
    if (n > max_len) return false;
    return ReadRaw(n, out);
  }

  // Reads a u32 length-prefixed string into std::string or RmString.
  template <typename Str>
  bool ReadLengthPrefixed(Str* out, size_t max_len = std::numeric_limits<size_t>::max()) {
    std::string_view sv;
    if (!ReadBytes(&sv, max_len)) return false;
    out->assign(sv.data(), sv.size());
    return true;
  }

  // Reads a varint length-prefixed byte slice into a string_view.
  bool ReadVarBytes(std::string_view* out, size_t max_len = std::numeric_limits<size_t>::max()) noexcept {
    uint64_t n = 0;
    if (!ReadVarint(&n)) return false;
    if (n > max_len) return false;
    if (n > Remaining()) {
      incomplete_ = true;
      return false;
    }
    *out = std::string_view(reinterpret_cast<const char*>(data_ + pos_), static_cast<size_t>(n));
    pos_ += static_cast<size_t>(n);
    return true;
  }

 private:
  const uint8_t* data_ = nullptr;
  size_t len_ = 0;
  size_t pos_ = 0;
  bool incomplete_ = false;
};

// Splits `data` into non-overlapping views of at most `chunk_size` bytes.
// Always returns at least one chunk (an empty view when `data` is empty).
inline std::vector<std::string_view> SplitIntoChunkViews(std::string_view data,
                                                         size_t chunk_size = kDefaultAofChunkSize) {
  std::vector<std::string_view> chunks;
  if (chunk_size == 0) chunk_size = kDefaultAofChunkSize;
  if (data.empty()) {
    chunks.push_back(data);
    return chunks;
  }
  chunks.reserve((data.size() + chunk_size - 1) / chunk_size);
  for (size_t off = 0; off < data.size(); off += chunk_size) {
    chunks.push_back(data.substr(off, std::min(chunk_size, data.size() - off)));
  }
  return chunks;
}

// Owning variant of SplitIntoChunkViews.
inline std::vector<std::string> SplitIntoChunks(std::string_view data,
                                                size_t chunk_size = kDefaultAofChunkSize) {
  auto views = SplitIntoChunkViews(data, chunk_size);
  std::vector<std::string> chunks;
  chunks.reserve(views.size());
  for (std::string_view v : views) {
    chunks.emplace_back(v.data(), v.size());
  }
  return chunks;
}

}  // namespace gemini
