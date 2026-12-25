#include "graph_symbol.h"

#include <charconv>
#include <cmath>
#include <cstdio>

namespace gemini_graph {

PropValue PropValue::Bool(bool b) noexcept {
  PropValue v;
  v.type_ = PropType::kBool;
  v.data_.b = b;
  return v;
}

PropValue PropValue::Int64(int64_t i) noexcept {
  PropValue v;
  v.type_ = PropType::kInt64;
  v.data_.i64 = i;
  return v;
}

PropValue PropValue::Double(double d) noexcept {
  PropValue v;
  v.type_ = PropType::kDouble;
  v.data_.d = d;
  return v;
}

PropValue PropValue::String(std::string_view sv) noexcept {
  PropValue v;
  v.type_ = PropType::kString;
  if (sv.size() <= kSsoMaxLen) {
    v.is_heap_ = 0;
    v.sso_len_ = static_cast<uint8_t>(sv.size());
    if (!sv.empty()) {
      std::memcpy(v.data_.sso, sv.data(), sv.size());
    }
    v.data_.sso[sv.size()] = '\0';
  } else {
    v.is_heap_ = 1;
    v.sso_len_ = 0;
    char* buf = static_cast<char*>(RMAlloc(sv.size() + 1));
    if (!buf) std::abort();
    std::memcpy(buf, sv.data(), sv.size());
    buf[sv.size()] = '\0';
    v.data_.heap_str.ptr = buf;
    v.data_.heap_str.len = sv.size();
  }
  return v;
}

PropValue::PropValue(const PropValue& other) noexcept : type_(PropType::kNull), is_heap_(0), sso_len_(0) {
  data_.i64 = 0;
  CopyFrom(other);
}

PropValue& PropValue::operator=(const PropValue& other) noexcept {
  if (this != &other) {
    Reset();
    CopyFrom(other);
  }
  return *this;
}

PropValue::PropValue(PropValue&& other) noexcept
    : type_(other.type_), is_heap_(other.is_heap_), sso_len_(other.sso_len_), data_(other.data_) {
  other.type_ = PropType::kNull;
  other.is_heap_ = 0;
  other.sso_len_ = 0;
  other.data_.i64 = 0;
}

PropValue& PropValue::operator=(PropValue&& other) noexcept {
  if (this != &other) {
    Reset();
    type_ = other.type_;
    is_heap_ = other.is_heap_;
    sso_len_ = other.sso_len_;
    data_ = other.data_;
    other.type_ = PropType::kNull;
    other.is_heap_ = 0;
    other.sso_len_ = 0;
    other.data_.i64 = 0;
  }
  return *this;
}

PropValue::~PropValue() noexcept { Reset(); }

void PropValue::Reset() noexcept {
  if (type_ == PropType::kString && is_heap_ && data_.heap_str.ptr) {
    RMFree(data_.heap_str.ptr);
  }
  type_ = PropType::kNull;
  is_heap_ = 0;
  sso_len_ = 0;
  data_.i64 = 0;
}

void PropValue::CopyFrom(const PropValue& other) noexcept {
  type_ = other.type_;
  is_heap_ = other.is_heap_;
  sso_len_ = other.sso_len_;
  if (type_ == PropType::kString && is_heap_) {
    uint64_t len = other.data_.heap_str.len;
    char* buf = static_cast<char*>(RMAlloc(len + 1));
    if (!buf) std::abort();
    std::memcpy(buf, other.data_.heap_str.ptr, len + 1);
    data_.heap_str.ptr = buf;
    data_.heap_str.len = len;
  } else {
    data_ = other.data_;
  }
}

std::string_view PropValue::AsString() const noexcept {
  if (type_ != PropType::kString) return {};
  if (is_heap_) {
    return std::string_view(data_.heap_str.ptr, static_cast<size_t>(data_.heap_str.len));
  }
  return std::string_view(data_.sso, sso_len_);
}

std::string PropValue::ToDisplayString() const {
  char buf[64];
  switch (type_) {
    case PropType::kNull:
      return "null";
    case PropType::kBool:
      return data_.b ? "true" : "false";
    case PropType::kInt64:
      std::snprintf(buf, sizeof(buf), "%lld", static_cast<long long>(data_.i64));
      return buf;
    case PropType::kDouble: {
      auto result = std::to_chars(buf, buf + sizeof(buf), data_.d);
      return std::string(buf, result.ptr);
    }
    case PropType::kString: {
      auto sv = AsString();
      return std::string(sv.data(), sv.size());
    }
  }
  return "";
}

size_t PropValue::HeapBytes() const noexcept {
  if (type_ == PropType::kString && is_heap_) {
    return static_cast<size_t>(data_.heap_str.len) + 1;
  }
  return 0;
}

void PropValue::Defrag(DefragAllocFn fn, void* ctx) noexcept {
  if (type_ == PropType::kString && is_heap_ && data_.heap_str.ptr && fn) {
    if (void* np = fn(ctx, data_.heap_str.ptr)) {
      data_.heap_str.ptr = static_cast<char*>(np);
    }
  }
}

bool PropValue::operator==(const PropValue& other) const noexcept {
  if (type_ != other.type_) return false;
  switch (type_) {
    case PropType::kNull:
      return true;
    case PropType::kBool:
      return data_.b == other.data_.b;
    case PropType::kInt64:
      return data_.i64 == other.data_.i64;
    case PropType::kDouble:
      if (std::isnan(data_.d) && std::isnan(other.data_.d)) return true;
      return data_.d == other.data_.d;
    case PropType::kString:
      return AsString() == other.AsString();
  }
  return false;
}

SymId SymbolTable::Intern(std::string_view sv) {
  auto it = str_to_id_.find(sv);
  if (it != str_to_id_.end()) {
    return it->second;
  }
  SymId id = static_cast<SymId>(id_to_str_.size());
  RmString copy(sv.data(), sv.size());
  id_to_str_.push_back(copy);
  str_to_id_.emplace(std::move(copy), id);
  str_bytes_ += sv.size() * 2;
  return id;
}

SymId SymbolTable::Find(std::string_view sv) const noexcept {
  auto it = str_to_id_.find(sv);
  if (it == str_to_id_.end()) return kInvalidSymId;
  return it->second;
}

std::string_view SymbolTable::Resolve(SymId id) const noexcept {
  if (id >= id_to_str_.size()) return {};
  return id_to_str_[id];
}

void SymbolTable::Clear() noexcept {
  id_to_str_.clear();
  str_to_id_.clear();
  str_bytes_ = 0;
}

size_t SymbolTable::MemoryUsage() const noexcept {
  size_t total = sizeof(*this);
  total += id_to_str_.HeapBytes();
  total += str_to_id_.HeapBytes();
  total += str_bytes_;
  return total;
}

void SymbolTable::Defrag(DefragAllocFn fn, void* ctx) noexcept {
  if (!fn) return;
  id_to_str_.Defrag(fn, ctx);
  str_to_id_.Defrag(fn, ctx);
}

void SymbolTable::Reserve(uint32_t count) {
  id_to_str_.reserve(count);
  str_to_id_.reserve(count);
}

}  // namespace gemini_graph
