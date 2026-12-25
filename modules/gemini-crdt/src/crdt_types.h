#pragma once

#include <cstddef>
#include <cstdint>
#include <string_view>

#include "gemini_alloc.h"

namespace gemini_crdt {

using gemini::DefragAllocFn;
using gemini::kRmMaxAlign;
using gemini::RmAllocator;
template <typename K, typename V, typename Cmp = std::less<>>
using RmMap = gemini::DefragBTreeMap<K, V, Cmp>;
using gemini::RmSet;
using gemini::RmSmallVec;
using RmString = gemini::DefragString;
template <typename T>
using RmVector = gemini::DefragVector<T>;

// Signed 128-bit integer used for counter sums (GCC/Clang extension).
__extension__ typedef __int128 Int128;
__extension__ typedef unsigned __int128 UInt128;

// CRDT value types. The numeric values are part of the binary encoding (header byte 6).
enum class CrdtType : uint8_t {
  kNone = 0,
  kCounter = 1,
  kSet = 2,
  kLww = 3,
  kMvReg = 4,
  kMap = 5,
};

enum class CrdtErr : uint8_t {
  kOk = 0,
  kWrongType,           // CRDT type of the key differs from the command or delta
  kStale,               // delta base context is not covered by the key (CRDTSTALE)
  kInvalidPayload,      // malformed or non-canonical encoding
  kUnsupportedVersion,  // encoding version is not 2
  kCounterOverflow,     // a counter slot would exceed 2^64 - 1
  kMemberTooLong,       // member or field name longer than 64 KiB
  kValueTooLong,        // register or map value longer than 16 MiB
  kNotCounter,          // CRDT.MAP.INCRBY on a field whose visible value is a register value
  kWriterLimit,         // the result would exceed the per-object site or writer limit
  kClockExhausted,      // no timestamp <= 2^63 - 1 is left for this writer
};

// Hard limits, enforced identically when parsing write commands, decoding deltas and loading state.
inline constexpr size_t kMaxSiteNameLen = 64;
inline constexpr size_t kMaxSites = 1024;
inline constexpr size_t kMaxWriters = 65536;
inline constexpr uint64_t kMaxTimestamp = (uint64_t{1} << 63) - 1;
// Maximum generation watermark: leaves +2 headroom within signed int64_t for RESP / replication args.
inline constexpr uint64_t kMaxGeneration = (uint64_t{1} << 63) - 3;
inline constexpr size_t kMaxMemberLen = 64 * 1024;
inline constexpr size_t kMaxValueLen = 16 * 1024 * 1024;
inline constexpr size_t kAofChunkSize = 64 * 1024;

// A dot identifies one event: (writer index within the owning table, HLC timestamp).
// Writer indices are local to one object or one decoded message; comparisons across
// objects always go through the writer identity (site name, wid).
struct Dot {
  uint32_t writer = 0;
  uint64_t t = 0;

  bool operator==(const Dot& o) const { return writer == o.writer && t == o.t; }
  bool operator!=(const Dot& o) const { return !(*this == o); }
  bool operator<(const Dot& o) const { return writer != o.writer ? writer < o.writer : t < o.t; }
};

struct WriterId {
  uint32_t site = 0;
  uint64_t gen = 0;
  uint64_t wid = 0;
};

inline const char* CrdtTypeName(CrdtType t) {
  switch (t) {
    case CrdtType::kCounter:
      return "COUNTER";
    case CrdtType::kSet:
      return "SET";
    case CrdtType::kLww:
      return "LWW";
    case CrdtType::kMvReg:
      return "MVREG";
    case CrdtType::kMap:
      return "MAP";
    case CrdtType::kNone:
      break;
  }
  return "NONE";
}

inline bool IsValidCrdtType(uint8_t v) { return v >= 1 && v <= 5; }

// Site names: 1-64 bytes from [A-Za-z0-9._:-].
inline bool IsValidSiteName(std::string_view s) {
  if (s.empty() || s.size() > kMaxSiteNameLen) return false;
  for (char c : s) {
    bool ok = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '.' || c == '_' ||
              c == ':' || c == '-';
    if (!ok) return false;
  }
  return true;
}

}  // namespace gemini_crdt
