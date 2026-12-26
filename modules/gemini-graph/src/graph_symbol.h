#pragma once

#include <cstdint>
#include <cstring>
#include <string>
#include <string_view>

#include "gemini_alloc.h"
#include "graph_types.h"

namespace gemini_graph {

using gemini::DefragAllocFn;
using gemini::DefragBTreeMap;
using gemini::DefragHashMap;
using gemini::DefragShouldStopFn;
using gemini::RmAllocator;
using RmString = gemini::DefragString;
template <typename T>
using RmVector = gemini::DefragVector<T>;

enum class PropType : uint8_t {
  kNull = 0,
  kBool = 1,
  kInt64 = 2,
  kDouble = 3,
  kString = 4,
};

// 24-byte compact scalar property value with 15-byte inline SSO.
class PropValue {
 public:
  static constexpr size_t kSsoMaxLen = 15;

  PropValue() noexcept : type_(PropType::kNull), is_heap_(0), sso_len_(0) { data_.i64 = 0; }

  static PropValue Null() noexcept { return PropValue(); }
  static PropValue Bool(bool b) noexcept;
  static PropValue Int64(int64_t v) noexcept;
  static PropValue Double(double v) noexcept;
  static PropValue String(std::string_view sv) noexcept;

  PropValue(const PropValue& other) noexcept;
  PropValue& operator=(const PropValue& other) noexcept;
  PropValue(PropValue&& other) noexcept;
  PropValue& operator=(PropValue&& other) noexcept;
  ~PropValue() noexcept;

  PropType Type() const noexcept { return type_; }
  bool AsBool() const noexcept { return data_.b; }
  int64_t AsInt64() const noexcept { return data_.i64; }
  double AsDouble() const noexcept { return data_.d; }
  std::string_view AsString() const noexcept;

  std::string ToDisplayString() const;
  size_t HeapBytes() const noexcept;
  void Defrag(DefragAllocFn fn, void* ctx) noexcept;

  bool operator==(const PropValue& other) const noexcept;
  bool operator!=(const PropValue& other) const noexcept { return !(*this == other); }

 private:
  void Reset() noexcept;
  void CopyFrom(const PropValue& other) noexcept;

  PropType type_;
  uint8_t is_heap_;
  uint8_t sso_len_;

  union Storage {
    bool b;
    int64_t i64;
    double d;
    struct {
      char* ptr;
      uint64_t len;
    } heap_str;
    char sso[kSsoMaxLen + 1];
  } data_;
};
static_assert(sizeof(PropValue) == 24, "PropValue must stay compact at 24 bytes");

struct PropEntry {
  SymId key = kInvalidSymId;
  PropValue value;

  void Defrag(DefragAllocFn fn, void* ctx) noexcept { value.Defrag(fn, ctx); }
};

struct SvHash {
  using is_transparent = void;
  size_t operator()(std::string_view sv) const noexcept { return std::hash<std::string_view>{}(sv); }
  size_t operator()(const RmString& s) const noexcept { return std::hash<std::string_view>{}(s.View()); }
};

struct SvEq {
  using is_transparent = void;
  bool operator()(std::string_view a, std::string_view b) const noexcept { return a == b; }
};

// Graph-local string interning table for labels, edge types, and property keys.
class SymbolTable {
 public:
  SymId Intern(std::string_view sv);
  SymId Find(std::string_view sv) const noexcept;
  std::string_view Resolve(SymId id) const noexcept;

  uint32_t Size() const noexcept { return static_cast<uint32_t>(id_to_str_.size()); }
  void Clear() noexcept;
  size_t MemoryUsage() const noexcept;
  void Defrag(DefragAllocFn fn, void* ctx) noexcept;

  // Bulk load helper for RDB/codec restore.
  void Reserve(uint32_t count);

 private:
  using StrMap = DefragHashMap<RmString, SymId, SvHash, SvEq>;

  RmVector<RmString> id_to_str_;
  StrMap str_to_id_;
  size_t str_bytes_ = 0;
};

}  // namespace gemini_graph

GEMINI_TRIVIALLY_RELOCATABLE(::gemini_graph::PropValue);
GEMINI_TRIVIALLY_RELOCATABLE(::gemini_graph::PropEntry);
GEMINI_TRIVIALLY_RELOCATABLE(::gemini_graph::SymbolTable);
