#include "json_value.h"
#include "gemini_alloc.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <vector>

const char* JsonTypeName(JsonType t) {
  switch (t) {
    case JsonType::kNull:    return "null";
    case JsonType::kBool:    return "boolean";
    case JsonType::kInteger: return "integer";
    case JsonType::kNumber:  return "number";
    case JsonType::kString:  return "string";
    case JsonType::kArray:   return "array";
    case JsonType::kObject:  return "object";
  }
  return "unknown";
}

static JsonValue* AllocValue() {
  return static_cast<JsonValue*>(RMCalloc(1, sizeof(JsonValue)));
}

static inline uint32_t NextPow2(uint32_t v) {
  if (v <= 16) return 16;
  v--;
  v |= v >> 1;
  v |= v >> 2;
  v |= v >> 4;
  v |= v >> 8;
  v |= v >> 16;
  return v + 1;
}

// Fast 64-bit mixing hash with process-unique seed (HashDoS resistant).
static uint64_t HashSeed() {
  static const uint64_t seed = []() -> uint64_t {
    uint64_t x = reinterpret_cast<uintptr_t>(&HashSeed) ^ 0x9e3779b97f4a7c15ULL;
    x = (x ^ (x >> 30)) * 0xbf58476d1ce4e5b9ULL;
    x = (x ^ (x >> 27)) * 0x94d049bb133111ebULL;
    return x ^ (x >> 31);
  }();
  return seed;
}

static uint32_t HashBytes(const char* data, uint32_t len) {
  uint64_t h = HashSeed() ^ (static_cast<uint64_t>(len) * 0x9e3779b97f4a7c15ULL);
  const auto* p = reinterpret_cast<const uint8_t*>(data);
  uint32_t i = 0;
  while (i + 8 <= len) {
    uint64_t k;
    std::memcpy(&k, p + i, 8);
    k *= 0xbf58476d1ce4e5b9ULL;
    k ^= k >> 31;
    h ^= k;
    h = (h * 0x94d049bb133111ebULL) + 0x52dce729ULL;
    i += 8;
  }
  uint64_t tail = 0;
  for (uint32_t rem = len - i, shift = 0; rem > 0; rem--, i++, shift += 8) {
    tail |= static_cast<uint64_t>(p[i]) << shift;
  }
  h ^= tail * 0xbf58476d1ce4e5b9ULL;
  h ^= h >> 33;
  h *= 0xff51afd7ed558ccdULL;
  h ^= h >> 33;
  return static_cast<uint32_t>(h);
}

static inline uint8_t MakeTag(JsonType t, uint8_t flags = 0) {
  return static_cast<uint8_t>(static_cast<uint8_t>(t) | flags);
}

// ---------------------------------------------------------------------------
// Bounded module-local short-key intern pool for CompactObjData.
// Fixed capacity (4096 keys, <=24B each, ~144KB static memory, never freed):
// - Zero memory leak (hard-capped).
// - Zero lock / refcount overhead on Destroy() (safe under Redis lazyfree;
//   Destroy/DestroyOwnedPayload never touch KeyInternPool()).
// - Thread-safety contract: Intern/Find/Get are main-thread-only (Redis command
//   execution and RDB save/load). Un-interned / long keys stay in standard ObjectData.
// ---------------------------------------------------------------------------
namespace {

constexpr uint16_t kNoInternKey = 0xFFFFu;
constexpr uint32_t kMaxInternKeys = 4096u;
constexpr uint32_t kInternTableCap = 8192u;  // power of 2, max load 0.5
constexpr uint32_t kMaxInternKeyLen = 24u;

struct InternPool {
  struct Slot {
    uint32_t hash;
    uint8_t len;
    char data[kMaxInternKeyLen];
  };

  Slot slots[kMaxInternKeys];
  uint16_t table[kInternTableCap];
  uint32_t count = 0;
  bool initialized = false;

  void EnsureInit() {
    if (!initialized) {
      std::memset(table, 0xFF, sizeof(table));
      initialized = true;
    }
  }

  uint16_t Find(const char* key, uint32_t len) {
    if (!initialized || len == 0 || len > kMaxInternKeyLen) return kNoInternKey;
    uint32_t h = HashBytes(key, len);
    uint32_t mask = kInternTableCap - 1u;
    uint32_t pos = h & mask;
    while (table[pos] != kNoInternKey) {
      uint16_t id = table[pos];
      const Slot& s = slots[id];
      if (s.hash == h && s.len == len && std::memcmp(s.data, key, len) == 0) {
        return id;
      }
      pos = (pos + 1u) & mask;
    }
    return kNoInternKey;
  }

  uint16_t Intern(const char* key, uint32_t len) {
    if (len == 0 || len > kMaxInternKeyLen) return kNoInternKey;
    EnsureInit();
    uint32_t h = HashBytes(key, len);
    uint32_t mask = kInternTableCap - 1u;
    uint32_t pos = h & mask;
    while (table[pos] != kNoInternKey) {
      uint16_t id = table[pos];
      const Slot& s = slots[id];
      if (s.hash == h && s.len == len && std::memcmp(s.data, key, len) == 0) {
        return id;
      }
      pos = (pos + 1u) & mask;
    }
    if (count >= kMaxInternKeys) return kNoInternKey;
    auto id = static_cast<uint16_t>(count++);
    Slot& s = slots[id];
    s.hash = h;
    s.len = static_cast<uint8_t>(len);
    std::memcpy(s.data, key, len);
    table[pos] = id;
    return id;
  }

  std::string_view Get(uint16_t id) const {
    const Slot& s = slots[id];
    return {s.data, s.len};
  }
};

InternPool& KeyInternPool() {
  static InternPool pool;
  return pool;
}

}  // namespace

JsonValue* JsonValue::CreateNull() {
  auto* v = AllocValue();
  if (!v) return nullptr;
  v->gen_.tag = MakeTag(JsonType::kNull);
  return v;
}

JsonValue* JsonValue::CreateBool(bool b) {
  auto* v = AllocValue();
  if (!v) return nullptr;
  v->gen_.tag = MakeTag(JsonType::kBool);
  v->gen_.payload.bool_val = b;
  return v;
}

JsonValue* JsonValue::CreateInteger(int64_t n) {
  auto* v = AllocValue();
  if (!v) return nullptr;
  v->gen_.tag = MakeTag(JsonType::kInteger);
  v->gen_.payload.int_val = n;
  return v;
}

JsonValue* JsonValue::CreateUnsigned(uint64_t n) {
  if (n <= static_cast<uint64_t>(INT64_MAX)) {
    return CreateInteger(static_cast<int64_t>(n));
  }
  auto* v = AllocValue();
  if (!v) return nullptr;
  v->gen_.tag = MakeTag(JsonType::kInteger, kFlagUnsigned);
  v->gen_.payload.uint_val = n;
  return v;
}

JsonValue* JsonValue::CreateNumber(double n) {
  auto* v = AllocValue();
  if (!v) return nullptr;
  v->gen_.tag = MakeTag(JsonType::kNumber);
  v->gen_.payload.num_val = n;
  return v;
}

JsonValue* JsonValue::CreateString(const char* data, uint32_t len) {
  auto* v = AllocValue();
  if (!v) return nullptr;
  if (len <= kInlineStrMaxLen) {
    v->sso_.tag = MakeTag(JsonType::kString, kFlagInlineStr);
    v->sso_.len = static_cast<uint8_t>(len);
    if (len > 0) std::memcpy(v->sso_.data, data, len);
    v->sso_.data[len] = '\0';
    return v;
  }
  v->gen_.tag = MakeTag(JsonType::kString);
  auto* hs = static_cast<HeapStrData*>(
      RMAlloc(sizeof(HeapStrData) + static_cast<size_t>(len) + 1));
  if (!hs) { RMFree(v); return nullptr; }
  hs->len = len;
  hs->cap = len;
  std::memcpy(hs->Data(), data, len);
  hs->Data()[len] = '\0';
  v->gen_.payload.str = hs;
  return v;
}

JsonValue* JsonValue::CreateArray() {
  auto* v = AllocValue();
  if (!v) return nullptr;
  v->gen_.tag = MakeTag(JsonType::kArray);
  return v;
}

JsonValue* JsonValue::CreateIntArrayFrom(const int64_t* data, uint32_t len) {
  auto* a = CreateArray();
  if (!a) return nullptr;
  if (len == 0) return a;
  if (!a->ArrayReserve(len)) {
    Destroy(a);
    return nullptr;
  }
  a->gen_.tag = MakeTag(JsonType::kArray, kFlagIntArray);
  std::memcpy(a->IntArrayDataMut(), data, static_cast<size_t>(len) * sizeof(int64_t));
  a->gen_.payload.arr->len = len;
  return a;
}

JsonValue* JsonValue::CreateDoubleArrayFrom(const double* data, uint32_t len) {
  auto* a = CreateArray();
  if (!a) return nullptr;
  if (len == 0) return a;
  if (!a->ArrayReserve(len)) {
    Destroy(a);
    return nullptr;
  }
  a->gen_.tag = MakeTag(JsonType::kArray, kFlagDoubleArray);
  std::memcpy(a->DoubleArrayDataMut(), data, static_cast<size_t>(len) * sizeof(double));
  a->gen_.payload.arr->len = len;
  return a;
}

JsonValue* JsonValue::CreateObject() {
  auto* v = AllocValue();
  if (!v) return nullptr;
  v->gen_.tag = MakeTag(JsonType::kObject);
  return v;
}

static inline void FreeEntryKey(JsonValue::ObjEntry& e) {
  if (!e.IsInlineKey()) {
    RMFree(e.heap.ptr);
    e.heap.ptr = nullptr;
    e.inl.key_tag = 0;
  }
}

static inline bool InitEntryKey(JsonValue::ObjEntry& e, const char* key, uint32_t key_len) {
  if (key_len <= JsonValue::ObjEntry::kInlineKeyMaxLen) {
    e.inl.key_tag = static_cast<uint8_t>(key_len);
    if (key_len > 0) std::memcpy(e.inl.key, key, key_len);
    return true;
  }
  if (key_len > JsonValue::ObjEntry::kMaxHeapKeyLen) return false;
  auto* k = static_cast<char*>(RMAlloc(static_cast<size_t>(key_len) + 1));
  if (!k) return false;
  std::memcpy(k, key, key_len);
  k[key_len] = '\0';
  e.heap.key_tag = JsonValue::ObjEntry::kHeapKeyTag;
  e.heap.len_lo = static_cast<uint8_t>(key_len & 0xFFu);
  e.heap.len_mid = static_cast<uint8_t>((key_len >> 8) & 0xFFu);
  e.heap.len_hi = static_cast<uint8_t>((key_len >> 16) & 0xFFu);
  e.heap.ptr = k;
  return true;
}

void JsonValue::FreeLeaf(JsonValue* v) {
  if (v->IsString() && !v->IsInlineString()) {
    RMFree(v->gen_.payload.str);
  }
  RMFree(v);
}

void JsonValue::DestroyOwnedPayload(JsonValue* v) {
  if (!v) return;
  JsonType t = v->Type();
  if (t == JsonType::kString) {
    if (!v->IsInlineString()) RMFree(v->gen_.payload.str);
    return;
  }
  if (t != JsonType::kArray && t != JsonType::kObject) return;

  std::vector<JsonValue> stack;
  stack.push_back(*v);

  while (!stack.empty()) {
    JsonValue cur = stack.back();
    stack.pop_back();

    switch (cur.Type()) {
      case JsonType::kString:
        if (!cur.IsInlineString()) RMFree(cur.gen_.payload.str);
        break;
      case JsonType::kArray: {
        ArrayHeader* arr = cur.gen_.payload.arr;
        if (arr) {
          if (cur.IsInlineArray()) {
            JsonValue* items = arr->InlineItems();
            for (uint32_t i = 0; i < arr->len; i++) {
              if (items[i].IsArray() || items[i].IsObject()) {
                stack.push_back(items[i]);
              } else if (items[i].IsString() && !items[i].IsInlineString()) {
                RMFree(items[i].gen_.payload.str);
              }
            }
          } else if (!cur.IsTypedArray()) {
            JsonValue** items = arr->Items();
            for (uint32_t i = 0; i < arr->len; i++) {
              JsonValue* child = items[i];
              if (child) {
                if (child->IsArray() || child->IsObject()) {
                  stack.push_back(*child);
                  RMFree(child);
                } else {
                  FreeLeaf(child);
                }
              }
            }
          }
          RMFree(arr);
        }
        break;
      }
      case JsonType::kObject: {
        if (cur.IsCompactObject()) {
          CompactObjData* cobj = cur.gen_.payload.cobj;
          if (cobj) {
            JsonValue* vals = cobj->Values();
            for (uint32_t i = 0; i < cobj->len; i++) {
              if (vals[i].IsArray() || vals[i].IsObject()) {
                stack.push_back(vals[i]);
              } else if (vals[i].IsString() && !vals[i].IsInlineString()) {
                RMFree(vals[i].gen_.payload.str);
              }
            }
            RMFree(cobj);
          }
        } else {
          ObjectData* od = cur.gen_.payload.obj;
          if (od) {
            ObjEntry* entries = od->Entries();
            for (uint32_t i = 0; i < od->entries_len; i++) {
              if (!entries[i].IsLive()) continue;
              FreeEntryKey(entries[i]);
              JsonValue* child = entries[i].value;
              if (child) {
                if (child->IsArray() || child->IsObject()) {
                  stack.push_back(*child);
                  RMFree(child);
                } else {
                  FreeLeaf(child);
                }
              }
            }
            RMFree(od->hash_idx);
            RMFree(od);
          }
        }
        break;
      }
      default:
        break;
    }
  }
}

void JsonValue::Destroy(JsonValue* v) {
  if (!v) return;
  JsonType root_type = v->Type();
  if (root_type != JsonType::kArray && root_type != JsonType::kObject) {
    FreeLeaf(v);
    return;
  }
  DestroyOwnedPayload(v);
  RMFree(v);
}

static JsonValue* CloneDepth(const JsonValue* v, int depth) {
  if (!v || depth > kMaxJsonDepth) return nullptr;
  switch (v->Type()) {
    case JsonType::kNull:
      return JsonValue::CreateNull();
    case JsonType::kBool:
      return JsonValue::CreateBool(v->GetBool());
    case JsonType::kInteger:
      return v->IsUnsigned() ? JsonValue::CreateUnsigned(v->GetUnsigned())
                             : JsonValue::CreateInteger(v->GetInteger());
    case JsonType::kNumber:
      return JsonValue::CreateNumber(v->GetNumber());
    case JsonType::kString: {
      auto sv = v->GetString();
      return JsonValue::CreateString(sv.data(), static_cast<uint32_t>(sv.size()));
    }
    case JsonType::kArray: {
      uint32_t n = v->ArrayLen();
      if (v->IsIntArray()) {
        return JsonValue::CreateIntArrayFrom(v->IntArrayData(), n);
      }
      if (v->IsDoubleArray()) {
        return JsonValue::CreateDoubleArrayFrom(v->DoubleArrayData(), n);
      }
      auto* a = JsonValue::CreateArray();
      if (!a) return nullptr;
      if (n == 0) return a;
      if (!a->ArrayReserve(n)) {
        JsonValue::Destroy(a);
        return nullptr;
      }
      for (uint32_t i = 0; i < n; i++) {
        auto* child = CloneDepth(v->ArrayGet(i), depth + 1);
        if (!child || !a->ArrayAppend(child)) {
          JsonValue::Destroy(child);
          JsonValue::Destroy(a);
          return nullptr;
        }
      }
      a->ArrayShrinkToFit();
      return a;
    }
    case JsonType::kObject: {
      auto* o = JsonValue::CreateObject();
      if (!o) return nullptr;
      uint32_t n = v->ObjectLen();
      if (n > 0 && !o->ObjectReserve(n)) {
        JsonValue::Destroy(o);
        return nullptr;
      }
      for (uint32_t i = 0; i < n; i++) {
        std::string_view key = v->ObjectKeyAt(i);
        auto* child = CloneDepth(v->ObjectValueAt(i), depth + 1);
        if (!child || !o->ObjectSet(key.data(), static_cast<uint32_t>(key.size()), child)) {
          JsonValue::Destroy(child);
          JsonValue::Destroy(o);
          return nullptr;
        }
      }
      o->ObjectShrinkToFit();
      return o;
    }
  }
  return nullptr;
}

JsonValue* JsonValue::Clone() const {
  return CloneDepth(this, 0);
}

double JsonValue::GetNumber() const {
  if (Type() == JsonType::kInteger) {
    return IsUnsigned() ? static_cast<double>(gen_.payload.uint_val)
                        : static_cast<double>(gen_.payload.int_val);
  }
  return gen_.payload.num_val;
}

bool JsonValue::StringAppend(std::string_view suffix) {
  if (!IsString()) return false;
  if (suffix.empty()) return true;

  if (IsInlineString()) {
    uint32_t cur_len = sso_.len;
    if (suffix.size() > static_cast<size_t>(UINT32_MAX - cur_len)) return false;
    uint32_t new_len = cur_len + static_cast<uint32_t>(suffix.size());
    if (new_len <= kInlineStrMaxLen) {
      std::memcpy(sso_.data + cur_len, suffix.data(), suffix.size());
      sso_.data[new_len] = '\0';
      sso_.len = static_cast<uint8_t>(new_len);
      return true;
    }
    uint32_t new_cap = new_len;
    if (new_cap < 64) new_cap = 64;
    auto* hs = static_cast<HeapStrData*>(
        RMAlloc(sizeof(HeapStrData) + static_cast<size_t>(new_cap) + 1));
    if (!hs) return false;
    hs->len = new_len;
    hs->cap = new_cap;
    char* buf = hs->Data();
    if (cur_len > 0) std::memcpy(buf, sso_.data, cur_len);
    std::memcpy(buf + cur_len, suffix.data(), suffix.size());
    buf[new_len] = '\0';
    gen_.tag = MakeTag(JsonType::kString);
    gen_.payload.str = hs;
    return true;
  }

  HeapStrData* hs = gen_.payload.str;
  if (suffix.size() > static_cast<size_t>(UINT32_MAX - hs->len)) return false;
  uint32_t new_len = hs->len + static_cast<uint32_t>(suffix.size());
  if (new_len > hs->cap) {
    uint64_t grown = static_cast<uint64_t>(hs->cap) * 2;
    if (grown < new_len) grown = new_len;
    if (grown > UINT32_MAX) grown = new_len;
    auto* nhs = static_cast<HeapStrData*>(
        RMRealloc(hs, sizeof(HeapStrData) + static_cast<size_t>(grown) + 1));
    if (!nhs) return false;
    hs = nhs;
    gen_.payload.str = hs;
    hs->cap = static_cast<uint32_t>(grown);
  }
  char* buf = hs->Data();
  std::memcpy(buf + hs->len, suffix.data(), suffix.size());
  hs->len = new_len;
  buf[new_len] = '\0';
  return true;
}

// --- Array operations ---

bool JsonValue::ArrayReserve(uint32_t new_cap) {
  if (IsInlineArray()) {
    if (gen_.payload.arr && new_cap <= gen_.payload.arr->cap) return true;
    if (!EnsureBoxedArray()) return false;
  }
  ArrayHeader* arr = gen_.payload.arr;
  uint32_t cur_cap = arr ? arr->cap : 0;
  if (new_cap <= cur_cap) return true;
  auto* new_arr = static_cast<ArrayHeader*>(
      RMRealloc(arr, sizeof(ArrayHeader) + static_cast<size_t>(new_cap) * sizeof(JsonValue*)));
  if (!new_arr) return false;
  if (!arr) new_arr->len = 0;
  new_arr->cap = new_cap;
  gen_.payload.arr = new_arr;
  return true;
}

bool JsonValue::ArrayGrow() {
  uint32_t cur_cap = ArrayCap();
  uint32_t new_cap = cur_cap == 0 ? 4 : cur_cap * 2;
  if (new_cap <= cur_cap) return false;
  return ArrayReserve(new_cap);
}

void JsonValue::ArrayShrinkIfNeeded() {
  ArrayHeader* arr = gen_.payload.arr;
  if (!arr || arr->cap <= 64) return;
  if (arr->len == 0) {
    RMFree(arr);
    gen_.payload.arr = nullptr;
    return;
  }
  if (arr->len * 4 < arr->cap) {
    uint32_t new_cap = arr->len * 2;
    if (new_cap < 16) new_cap = 16;
    auto* shrunk = static_cast<ArrayHeader*>(
        RMRealloc(arr, sizeof(ArrayHeader) + static_cast<size_t>(new_cap) * sizeof(JsonValue*)));
    if (shrunk) {
      shrunk->cap = new_cap;
      gen_.payload.arr = shrunk;
    }
  }
}

bool JsonValue::EnsureBoxedArray() const {
  if (!IsTypedArray() && !IsInlineArray()) return true;
  return BoxArrayInto(const_cast<JsonValue*>(this));
}

JsonValue* JsonValue::CloneBoxedNumbers() const {
  if (!IsTypedArray()) return nullptr;
  auto* copy = CreateArray();
  if (!copy) return nullptr;
  if (BoxArrayInto(copy)) return copy;
  Destroy(copy);
  return nullptr;
}

// Inline arrays transfer child ownership in place. Typed arrays contain only
// scalars and may instead populate a new empty destination for a staged edit.
bool JsonValue::BoxArrayInto(JsonValue* destination) const {
  ArrayHeader* arr = gen_.payload.arr;
  uint32_t n = arr ? arr->len : 0;
  if (n == 0) {
    destination->gen_.tag = MakeTag(JsonType::kArray);
    return true;
  }

  uint32_t cap = arr->cap < n ? n : arr->cap;
  auto* boxed_arr = static_cast<ArrayHeader*>(
      RMAlloc(sizeof(ArrayHeader) + static_cast<size_t>(cap) * sizeof(JsonValue*)));
  if (!boxed_arr) return false;
  boxed_arr->len = n;
  boxed_arr->cap = cap;
  JsonValue** boxed = boxed_arr->Items();

  if (IsInlineArray()) {
    const JsonValue* src = arr->InlineItems();
    for (uint32_t i = 0; i < n; i++) {
      auto* node = AllocValue();
      if (!node) {
        for (uint32_t j = 0; j < i; j++) RMFree(boxed[j]);
        RMFree(boxed_arr);
        return false;
      }
      *node = src[i];
      boxed[i] = node;
    }
  } else if (IsIntArray()) {
    const int64_t* src = arr->Ints();
    for (uint32_t i = 0; i < n; i++) {
      boxed[i] = CreateInteger(src[i]);
      if (!boxed[i]) {
        for (uint32_t j = 0; j < i; j++) Destroy(boxed[j]);
        RMFree(boxed_arr);
        return false;
      }
    }
  } else {
    const double* src = arr->Doubles();
    for (uint32_t i = 0; i < n; i++) {
      boxed[i] = CreateNumber(src[i]);
      if (!boxed[i]) {
        for (uint32_t j = 0; j < i; j++) Destroy(boxed[j]);
        RMFree(boxed_arr);
        return false;
      }
    }
  }

  if (destination == this) RMFree(arr);
  destination->gen_.payload.arr = boxed_arr;
  destination->gen_.tag = MakeTag(JsonType::kArray);
  return true;
}

void JsonValue::ArrayShrinkToFit() {
  ArrayHeader* arr = gen_.payload.arr;
  if (!arr) return;
  if (arr->len == 0) {
    RMFree(arr);
    gen_.payload.arr = nullptr;
    gen_.tag = MakeTag(JsonType::kArray);
    return;
  }
  if (IsTypedArray()) {
    if (arr->cap <= arr->len) return;
    auto* shrunk = static_cast<ArrayHeader*>(
        RMRealloc(arr, sizeof(ArrayHeader) + static_cast<size_t>(arr->len) * sizeof(int64_t)));
    if (shrunk) {
      shrunk->cap = shrunk->len;
      gen_.payload.arr = shrunk;
    }
    return;
  }
  if (IsInlineArray()) {
    if (arr->cap <= arr->len) return;
    auto* shrunk = static_cast<ArrayHeader*>(
        RMRealloc(arr, sizeof(ArrayHeader) + static_cast<size_t>(arr->len) * sizeof(JsonValue)));
    if (shrunk) {
      shrunk->cap = shrunk->len;
      gen_.payload.arr = shrunk;
    }
    return;
  }
  // Pack boxed pointer array into contiguous inline-value array (eliminates len * 8B pointers
  // and len separate 16B heap allocations).
  uint32_t n = arr->len;
  auto* packed = static_cast<ArrayHeader*>(
      RMAlloc(sizeof(ArrayHeader) + static_cast<size_t>(n) * sizeof(JsonValue)));
  if (packed) {
    packed->len = n;
    packed->cap = n;
    JsonValue** src = arr->Items();
    JsonValue* dst = packed->InlineItems();
    for (uint32_t i = 0; i < n; i++) {
      if (src[i]) {
        dst[i] = *src[i];
        RMFree(src[i]);
      } else {
        dst[i].gen_.tag = MakeTag(JsonType::kNull);
        dst[i].gen_.payload.uint_val = 0;
      }
    }
    RMFree(arr);
    gen_.payload.arr = packed;
    gen_.tag = MakeTag(JsonType::kArray, kFlagInlineArray);
    return;
  }
  if (arr->cap <= arr->len) return;
  auto* shrunk = static_cast<ArrayHeader*>(
      RMRealloc(arr, sizeof(ArrayHeader) + static_cast<size_t>(arr->len) * sizeof(JsonValue*)));
  if (shrunk) {
    shrunk->cap = shrunk->len;
    gen_.payload.arr = shrunk;
  }
}

bool JsonValue::ArrayReplace(uint32_t index, JsonValue* new_val) {
  ArrayHeader* arr = gen_.payload.arr;
  if (!arr || index >= arr->len) return false;
  if (IsInlineArray()) {
    JsonValue* dst = &arr->InlineItems()[index];
    DestroyOwnedPayload(dst);
    if (new_val) {
      *dst = *new_val;
      RMFree(new_val);
    } else {
      dst->gen_.tag = MakeTag(JsonType::kNull);
      dst->gen_.payload.uint_val = 0;
    }
    return true;
  }
  if (IsTypedArray() && !EnsureBoxedArray()) return false;
  arr = gen_.payload.arr;
  Destroy(arr->Items()[index]);
  arr->Items()[index] = new_val;
  return true;
}

bool JsonValue::ArrayAppendInt(int64_t val) {
  if (ArrayLen() == 0 && !IsInlineArray()) {
    gen_.tag = MakeTag(JsonType::kArray, kFlagIntArray);
  }
  if (IsIntArray()) {
    if (ArrayLen() == ArrayCap() && !ArrayGrow()) return false;
    ArrayHeader* arr = gen_.payload.arr;
    arr->Ints()[arr->len++] = val;
    return true;
  }
  if (IsDoubleArray() && !EnsureBoxedArray()) return false;
  auto* node = CreateInteger(val);
  if (!node) return false;
  if (!ArrayAppend(node)) {
    Destroy(node);
    return false;
  }
  return true;
}

bool JsonValue::ArrayAppendDouble(double val) {
  if (ArrayLen() == 0 && !IsInlineArray()) {
    gen_.tag = MakeTag(JsonType::kArray, kFlagDoubleArray);
  }
  if (IsDoubleArray()) {
    if (ArrayLen() == ArrayCap() && !ArrayGrow()) return false;
    ArrayHeader* arr = gen_.payload.arr;
    arr->Doubles()[arr->len++] = val;
    return true;
  }
  if (IsIntArray() && !EnsureBoxedArray()) return false;
  auto* node = CreateNumber(val);
  if (!node) return false;
  if (!ArrayAppend(node)) {
    Destroy(node);
    return false;
  }
  return true;
}

bool JsonValue::ArrayAppend(JsonValue* child) {
  if (IsInlineArray() && !EnsureBoxedArray()) return false;
  if (child && (ArrayLen() == 0 || IsTypedArray())) {
    if (child->Type() == JsonType::kInteger && !child->IsUnsigned() &&
        (ArrayLen() == 0 || IsIntArray())) {
      int64_t v = child->GetInteger();
      if (ArrayAppendInt(v)) {
        Destroy(child);
        return true;
      }
      return false;
    }
    if (child->Type() == JsonType::kNumber &&
        (ArrayLen() == 0 || IsDoubleArray())) {
      double d = child->GetNumber();
      if (ArrayAppendDouble(d)) {
        Destroy(child);
        return true;
      }
      return false;
    }
    if (IsTypedArray() && !EnsureBoxedArray()) return false;
  } else if (IsTypedArray() && !EnsureBoxedArray()) {
    return false;
  }
  if (ArrayLen() == ArrayCap() && !ArrayGrow()) return false;
  ArrayHeader* arr = gen_.payload.arr;
  arr->Items()[arr->len++] = child;
  return true;
}

bool JsonValue::ArrayInsert(uint32_t index, JsonValue* child) {
  uint32_t cur_len = ArrayLen();
  if (index > cur_len) return false;
  if (IsInlineArray() && !EnsureBoxedArray()) return false;
  if (IsTypedArray()) {
    if (child && IsIntArray() && child->Type() == JsonType::kInteger && !child->IsUnsigned()) {
      if (ArrayLen() == ArrayCap() && !ArrayGrow()) return false;
      ArrayHeader* arr = gen_.payload.arr;
      int64_t* data = arr->Ints();
      if (index < arr->len) {
        std::memmove(&data[index + 1], &data[index],
                     static_cast<size_t>(arr->len - index) * sizeof(int64_t));
      }
      data[index] = child->GetInteger();
      arr->len++;
      Destroy(child);
      return true;
    }
    if (child && IsDoubleArray() && child->Type() == JsonType::kNumber) {
      if (ArrayLen() == ArrayCap() && !ArrayGrow()) return false;
      ArrayHeader* arr = gen_.payload.arr;
      double* data = arr->Doubles();
      if (index < arr->len) {
        std::memmove(&data[index + 1], &data[index],
                     static_cast<size_t>(arr->len - index) * sizeof(double));
      }
      data[index] = child->GetNumber();
      arr->len++;
      Destroy(child);
      return true;
    }
    if (!EnsureBoxedArray()) return false;
  }
  if (ArrayLen() == ArrayCap() && !ArrayGrow()) return false;
  ArrayHeader* arr = gen_.payload.arr;
  JsonValue** items = arr->Items();
  if (index < arr->len) {
    std::memmove(&items[index + 1], &items[index],
                 static_cast<size_t>(arr->len - index) * sizeof(JsonValue*));
  }
  items[index] = child;
  arr->len++;
  return true;
}

JsonValue* JsonValue::ArrayPop(int32_t index) {
  if (IsInlineArray() && !EnsureBoxedArray()) return nullptr;
  ArrayHeader* arr = gen_.payload.arr;
  if (!arr || arr->len == 0) return nullptr;
  int32_t resolved = index;
  if (resolved < 0) resolved += static_cast<int32_t>(arr->len);
  if (resolved < 0 || static_cast<uint32_t>(resolved) >= arr->len) return nullptr;
  auto idx = static_cast<uint32_t>(resolved);

  if (IsIntArray()) {
    int64_t* data = arr->Ints();
    int64_t val = data[idx];
    JsonValue* popped = CreateInteger(val);
    if (!popped) return nullptr;
    if (idx < arr->len - 1) {
      std::memmove(&data[idx], &data[idx + 1],
                   static_cast<size_t>(arr->len - idx - 1) * sizeof(int64_t));
    }
    arr->len--;
    ArrayShrinkIfNeeded();
    return popped;
  }
  if (IsDoubleArray()) {
    double* data = arr->Doubles();
    double val = data[idx];
    JsonValue* popped = CreateNumber(val);
    if (!popped) return nullptr;
    if (idx < arr->len - 1) {
      std::memmove(&data[idx], &data[idx + 1],
                   static_cast<size_t>(arr->len - idx - 1) * sizeof(double));
    }
    arr->len--;
    ArrayShrinkIfNeeded();
    return popped;
  }

  JsonValue** items = arr->Items();
  JsonValue* popped = items[idx];
  if (idx < arr->len - 1) {
    std::memmove(&items[idx], &items[idx + 1],
                 static_cast<size_t>(arr->len - idx - 1) * sizeof(JsonValue*));
  }
  arr->len--;
  ArrayShrinkIfNeeded();
  return popped;
}

void JsonValue::ArrayTrim(uint32_t start, uint32_t stop) {
  if (IsInlineArray() && !EnsureBoxedArray()) return;
  ArrayHeader* arr = gen_.payload.arr;
  if (!arr) return;
  if (IsTypedArray()) {
    if (start >= arr->len || start > stop) {
      arr->len = 0;
      gen_.tag = MakeTag(JsonType::kArray);
      ArrayShrinkIfNeeded();
      return;
    }
    if (stop >= arr->len) stop = arr->len - 1;
    uint32_t new_len = stop - start + 1;
    if (start > 0) {
      std::memmove(arr->Items(),
                   reinterpret_cast<char*>(arr->Items()) + static_cast<size_t>(start) * 8,
                   static_cast<size_t>(new_len) * 8);
    }
    arr->len = new_len;
    ArrayShrinkIfNeeded();
    return;
  }

  JsonValue** items = arr->Items();
  if (start >= arr->len || start > stop) {
    for (uint32_t i = 0; i < arr->len; i++) Destroy(items[i]);
    arr->len = 0;
    ArrayShrinkIfNeeded();
    return;
  }
  if (stop >= arr->len) stop = arr->len - 1;

  for (uint32_t i = 0; i < start; i++) Destroy(items[i]);
  for (uint32_t i = stop + 1; i < arr->len; i++) Destroy(items[i]);

  uint32_t new_len = stop - start + 1;
  if (start > 0) {
    std::memmove(&items[0], &items[start],
                 static_cast<size_t>(new_len) * sizeof(JsonValue*));
  }
  arr->len = new_len;
  ArrayShrinkIfNeeded();
}

// --- Hash-accelerated object operations (power-of-2 mask + cached hash + tombstones) ---

bool JsonValue::ObjectRealloc(uint32_t new_cap) {
  ObjectData* od = gen_.payload.obj;
  size_t bytes = sizeof(ObjectData) + static_cast<size_t>(new_cap) * sizeof(ObjEntry);
  if (!od) {
    auto* fresh = static_cast<ObjectData*>(RMAlloc(bytes));
    if (!fresh) return false;
    fresh->hash_idx = nullptr;
    fresh->len = 0;
    fresh->entries_len = 0;
    fresh->cap = new_cap;
    fresh->hash_cap = 0;
    gen_.payload.obj = fresh;
    return true;
  }
  auto* resized = static_cast<ObjectData*>(RMRealloc(od, bytes));
  if (!resized) return false;
  resized->cap = new_cap;
  gen_.payload.obj = resized;
  return true;
}

void JsonValue::ObjHashClear() const {
  ObjectData* od = gen_.payload.obj;
  if (!od) return;
  RMFree(od->hash_idx);
  od->hash_idx = nullptr;
  od->hash_cap = 0;
}

void JsonValue::ObjHashInsertSlot(uint32_t slot, uint32_t hash) const {
  ObjectData* od = gen_.payload.obj;
  uint32_t mask = od->hash_cap - 1;
  uint32_t h = hash & mask;
  while (od->hash_idx[h] != -1) {
    h = (h + 1) & mask;
  }
  od->hash_idx[h] = static_cast<int32_t>(slot);
}

// Backward-shift deletion in open-addressed linear probing table (O(1) average).
void JsonValue::ObjHashRemoveSlot(uint32_t slot, uint32_t hash) const {
  ObjectData* od = gen_.payload.obj;
  if (!od || !od->hash_idx) return;
  const ObjEntry* entries = od->Entries();
  uint32_t mask = od->hash_cap - 1;
  uint32_t h = hash & mask;
  while (od->hash_idx[h] != -1) {
    if (static_cast<uint32_t>(od->hash_idx[h]) == slot) {
      // Shift subsequent elements back to fill the hole
      uint32_t hole = h;
      uint32_t cur = (hole + 1) & mask;
      while (od->hash_idx[cur] != -1) {
        uint32_t cur_slot = static_cast<uint32_t>(od->hash_idx[cur]);
        uint32_t ideal = entries[cur_slot].KeyHash() & mask;
        // Check if `hole` lies cyclically in [ideal, cur)
        uint32_t dist_cur = (cur - ideal) & mask;
        uint32_t dist_hole = (hole - ideal) & mask;
        if (dist_hole < dist_cur) {
          od->hash_idx[hole] = od->hash_idx[cur];
          hole = cur;
        }
        cur = (cur + 1) & mask;
      }
      od->hash_idx[hole] = -1;
      return;
    }
    h = (h + 1) & mask;
  }
}

void JsonValue::ObjHashRebuild(uint32_t target_cap) const {
  ObjectData* od = gen_.payload.obj;
  if (!od) return;

  uint32_t new_cap = NextPow2(target_cap);
  if (od->hash_idx && od->hash_cap == new_cap) {
    std::memset(od->hash_idx, 0xFF, static_cast<size_t>(new_cap) * sizeof(int32_t));
  } else {
    auto* new_tbl = static_cast<int32_t*>(
        RMAlloc(static_cast<size_t>(new_cap) * sizeof(int32_t)));
    if (!new_tbl) {
      ObjHashClear();
      return;
    }
    RMFree(od->hash_idx);
    od->hash_idx = new_tbl;
    od->hash_cap = new_cap;
    std::memset(od->hash_idx, 0xFF, static_cast<size_t>(new_cap) * sizeof(int32_t));
  }

  const ObjEntry* entries = od->Entries();
  uint32_t mask = od->hash_cap - 1;
  for (uint32_t i = 0; i < od->entries_len; i++) {
    if (!entries[i].IsLive()) continue;
    uint32_t h = entries[i].KeyHash() & mask;
    while (od->hash_idx[h] != -1) {
      h = (h + 1) & mask;
    }
    od->hash_idx[h] = static_cast<int32_t>(i);
  }
}

void JsonValue::ObjectCompact() const {
  ObjectData* od = gen_.payload.obj;
  if (!od || od->len == od->entries_len) return;

  ObjEntry* entries = od->Entries();
  uint32_t write = 0;
  for (uint32_t read = 0; read < od->entries_len; read++) {
    if (entries[read].IsLive()) {
      if (write != read) {
        entries[write] = entries[read];
      }
      write++;
    }
  }
  od->entries_len = write;

  if (od->len > kObjHashThreshold) {
    ObjHashRebuild(od->len * 4 / 3 + 1);
  } else {
    ObjHashClear();
  }
}

int32_t JsonValue::ObjHashProbe(const char* key, uint32_t key_len, uint32_t hash) const {
  ObjectData* od = gen_.payload.obj;
  if (!od || !od->hash_idx) return -1;

  const ObjEntry* entries = od->Entries();
  uint32_t mask = od->hash_cap - 1;
  uint32_t h = hash & mask;
  while (od->hash_idx[h] != -1) {
    auto slot = static_cast<uint32_t>(od->hash_idx[h]);
    const ObjEntry& e = entries[slot];
    if (e.IsLive() && e.KeyHash() == hash && e.KeyLen() == key_len &&
        (key_len == 0 || std::memcmp(e.KeyData(), key, key_len) == 0)) {
      return od->hash_idx[h];
    }
    h = (h + 1) & mask;
  }
  return -1;
}

bool JsonValue::EnsureStandardObject() const {
  if (!IsCompactObject()) return true;
  auto* self = const_cast<JsonValue*>(this);
  CompactObjData* cobj = self->gen_.payload.cobj;
  uint32_t n = cobj ? cobj->len : 0;
  if (n == 0) {
    RMFree(cobj);
    self->gen_.payload.obj = nullptr;
    self->gen_.tag = MakeTag(JsonType::kObject);
    return true;
  }

  size_t bytes = sizeof(ObjectData) + static_cast<size_t>(n) * sizeof(ObjEntry);
  auto* od = static_cast<ObjectData*>(RMAlloc(bytes));
  if (!od) return false;
  od->hash_idx = nullptr;
  od->len = n;
  od->entries_len = n;
  od->cap = n;
  od->hash_cap = 0;

  ObjEntry* dst = od->Entries();
  const uint16_t* kids = cobj->KeyIds();
  const JsonValue* src_vals = cobj->Values();
  auto& pool = KeyInternPool();
  for (uint32_t i = 0; i < n; i++) {
    std::string_view key = pool.Get(kids[i]);
    auto* node = AllocValue();
    if (!node || !InitEntryKey(dst[i], key.data(), static_cast<uint32_t>(key.size()))) {
      RMFree(node);
      for (uint32_t j = 0; j < i; j++) {
        FreeEntryKey(dst[j]);
        RMFree(dst[j].value);
      }
      RMFree(od);
      return false;
    }
    *node = src_vals[i];
    dst[i].SetKeyHash(HashBytes(key.data(), static_cast<uint32_t>(key.size())));
    dst[i].value = node;
  }

  RMFree(cobj);
  self->gen_.payload.obj = od;
  self->gen_.tag = MakeTag(JsonType::kObject);
  if (n > kObjHashThreshold) {
    self->ObjHashRebuild(n * 4 / 3 + 1);
  }
  return true;
}

std::string_view JsonValue::ObjectKeyAt(uint32_t index) const {
  if (IsCompactObject()) {
    return KeyInternPool().Get(gen_.payload.cobj->KeyIds()[index]);
  }
  ObjEntry* entries = ObjectEntries();
  return entries ? entries[index].KeyView() : std::string_view{};
}

JsonValue* JsonValue::ObjectValueAt(uint32_t index) const {
  if (IsCompactObject()) {
    return &gen_.payload.cobj->Values()[index];
  }
  ObjEntry* entries = ObjectEntries();
  return entries ? entries[index].value : nullptr;
}

JsonValue::ObjEntry* JsonValue::ObjectEntries() const {
  if (IsCompactObject()) {
    if (!EnsureStandardObject()) return nullptr;
  }
  ObjectData* od = gen_.payload.obj;
  if (!od) return nullptr;
  if (od->len != od->entries_len) {
    ObjectCompact();
  }
  return od->Entries();
}

bool JsonValue::ObjectReserve(uint32_t new_cap) {
  if (new_cap == 0) return true;
  if (IsCompactObject()) {
    if (gen_.payload.cobj && new_cap <= gen_.payload.cobj->cap) return true;
    if (!EnsureStandardObject()) return false;
  }
  if (gen_.payload.obj && new_cap <= gen_.payload.obj->cap) return true;
  if (!ObjectRealloc(new_cap)) return false;
  ObjectData* od = gen_.payload.obj;
  if (new_cap > kObjHashThreshold && (!od->hash_idx || od->hash_cap * 3 < new_cap * 4)) {
    ObjHashRebuild(new_cap * 4 / 3 + 1);
  }
  return true;
}

void JsonValue::ObjectShrinkToFit() {
  if (IsCompactObject()) {
    CompactObjData* cobj = gen_.payload.cobj;
    if (!cobj) return;
    if (cobj->len == 0) {
      RMFree(cobj);
      gen_.payload.cobj = nullptr;
      gen_.tag = MakeTag(JsonType::kObject);
    }
    return;
  }
  ObjectData* od = gen_.payload.obj;
  if (!od) return;
  if (od->len != od->entries_len) {
    ObjectCompact();
  }
  if (od->entries_len == 0) {
    ObjHashClear();
    RMFree(od);
    gen_.payload.obj = nullptr;
    return;
  }
  // Pack small objects (<= kObjHashThreshold) with internable keys into a single
  // CompactObjData block (2B key_id + 16B inline JsonValue per entry, zero child mallocs).
  if (od->entries_len <= kObjHashThreshold) {
    uint16_t kids[kObjHashThreshold];
    const ObjEntry* entries = od->Entries();
    auto& pool = KeyInternPool();
    bool all_interned = true;
    for (uint32_t i = 0; i < od->entries_len; i++) {
      uint16_t id = pool.Intern(entries[i].KeyData(), entries[i].KeyLen());
      if (id == kNoInternKey) {
        all_interned = false;
        break;
      }
      kids[i] = id;
    }
    if (all_interned) {
      uint32_t n = od->entries_len;
      auto* cobj = static_cast<CompactObjData*>(RMAlloc(CompactObjData::AllocBytes(n)));
      if (cobj) {
        cobj->len = static_cast<uint16_t>(n);
        cobj->cap = static_cast<uint16_t>(n);
        uint16_t* dst_kids = cobj->KeyIds();
        JsonValue* dst_vals = cobj->Values();
        ObjEntry* mut_entries = od->Entries();
        for (uint32_t i = 0; i < n; i++) {
          dst_kids[i] = kids[i];
          if (mut_entries[i].value) {
            dst_vals[i] = *mut_entries[i].value;
            RMFree(mut_entries[i].value);
          } else {
            dst_vals[i].gen_.tag = MakeTag(JsonType::kNull);
            dst_vals[i].gen_.payload.uint_val = 0;
          }
          FreeEntryKey(mut_entries[i]);
        }
        ObjHashClear();
        RMFree(od);
        gen_.payload.cobj = cobj;
        gen_.tag = MakeTag(JsonType::kObject, kFlagCompactObj);
        return;
      }
    }
  }
  if (od->cap > od->entries_len) {
    ObjectRealloc(od->entries_len);
  }
}

bool JsonValue::ObjectGrow(uint32_t min_cap) {
  uint32_t cur_cap = gen_.payload.obj ? gen_.payload.obj->cap : 0;
  uint32_t new_cap = cur_cap == 0 ? 4 : cur_cap * 2;
  if (new_cap < min_cap) new_cap = min_cap;
  if (new_cap <= cur_cap) return false;
  return ObjectRealloc(new_cap);
}

JsonValue* JsonValue::ObjectGet(std::string_view key) const {
  if (IsCompactObject()) {
    CompactObjData* cobj = gen_.payload.cobj;
    if (!cobj || cobj->len == 0) return nullptr;
    uint16_t kid = KeyInternPool().Find(key.data(), static_cast<uint32_t>(key.size()));
    if (kid == kNoInternKey) return nullptr;
    const uint16_t* kids = cobj->KeyIds();
    for (uint32_t i = 0; i < cobj->len; i++) {
      if (kids[i] == kid) return &cobj->Values()[i];
    }
    return nullptr;
  }
  ObjectData* od = gen_.payload.obj;
  if (!od || od->len == 0) return nullptr;

  const ObjEntry* entries = od->Entries();
  if (od->hash_idx) {
    uint32_t h = HashBytes(key.data(), static_cast<uint32_t>(key.size()));
    int32_t slot = ObjHashProbe(key.data(), static_cast<uint32_t>(key.size()), h);
    if (slot >= 0) return entries[slot].value;
    return nullptr;
  }

  for (uint32_t i = 0; i < od->entries_len; i++) {
    const ObjEntry& e = entries[i];
    if (e.IsLive() && key.size() == e.KeyLen() &&
        (key.size() == 0 || std::memcmp(key.data(), e.KeyData(), key.size()) == 0)) {
      return e.value;
    }
  }
  return nullptr;
}

bool JsonValue::ObjectSet(const char* key, uint32_t key_len, JsonValue* child) {
  if (IsCompactObject()) {
    CompactObjData* cobj = gen_.payload.cobj;
    if (cobj && cobj->len > 0) {
      uint16_t kid = KeyInternPool().Find(key, key_len);
      if (kid != kNoInternKey) {
        const uint16_t* kids = cobj->KeyIds();
        for (uint32_t i = 0; i < cobj->len; i++) {
          if (kids[i] == kid) {
            JsonValue* dst = &cobj->Values()[i];
            DestroyOwnedPayload(dst);
            if (child) {
              *dst = *child;
              RMFree(child);
            } else {
              dst->gen_.tag = MakeTag(JsonType::kNull);
              dst->gen_.payload.uint_val = 0;
            }
            return true;
          }
        }
      }
    }
    if (!EnsureStandardObject()) return false;
  }
  ObjectData* od = gen_.payload.obj;

  uint32_t hash = 0;
  bool hashed = false;

  // Check for existing key
  if (od) {
    ObjEntry* entries = od->Entries();
    if (od->hash_idx) {
      hash = HashBytes(key, key_len);
      hashed = true;
      int32_t slot = ObjHashProbe(key, key_len, hash);
      if (slot >= 0) {
        Destroy(entries[slot].value);
        entries[slot].value = child;
        return true;
      }
    } else {
      for (uint32_t i = 0; i < od->entries_len; i++) {
        ObjEntry& e = entries[i];
        if (e.IsLive() && key_len == e.KeyLen() &&
            (key_len == 0 || std::memcmp(key, e.KeyData(), key_len) == 0)) {
          Destroy(e.value);
          e.value = child;
          return true;
        }
      }
    }
  }

  if (!od || od->entries_len == od->cap) {
    if (od && od->entries_len > od->len && (od->entries_len - od->len) * 2 >= od->cap) {
      ObjectCompact();
    } else if (!ObjectGrow(od ? od->cap + 1 : 4)) {
      return false;
    }
    od = gen_.payload.obj;
  }

  uint32_t slot = od->entries_len;
  ObjEntry& entry = od->Entries()[slot];
  if (!InitEntryKey(entry, key, key_len)) return false;

  if (!hashed) hash = HashBytes(entry.KeyData(), key_len);
  entry.SetKeyHash(hash);
  entry.value = child;
  od->entries_len++;
  od->len++;

  if (od->hash_idx) {
    if (od->len * 4 > od->hash_cap * 3) {
      ObjHashRebuild(od->len * 4 / 3 + 1);
    } else {
      ObjHashInsertSlot(slot, hash);
    }
  } else if (od->len > kObjHashThreshold) {
    ObjHashRebuild(od->len * 4 / 3 + 1);
  }

  return true;
}

bool JsonValue::ObjectDelete(std::string_view key) {
  if (IsCompactObject()) {
    CompactObjData* cobj = gen_.payload.cobj;
    if (!cobj || cobj->len == 0) return false;
    uint16_t kid = KeyInternPool().Find(key.data(), static_cast<uint32_t>(key.size()));
    if (kid == kNoInternKey) return false;
    const uint16_t* kids = cobj->KeyIds();
    bool exists = false;
    for (uint32_t i = 0; i < cobj->len; i++) {
      if (kids[i] == kid) { exists = true; break; }
    }
    if (!exists) return false;
    if (!EnsureStandardObject()) return false;
  }
  ObjectData* od = gen_.payload.obj;
  if (!od || od->len == 0) return false;

  ObjEntry* entries = od->Entries();
  int32_t found = -1;
  uint32_t hash = 0;

  if (od->hash_idx) {
    hash = HashBytes(key.data(), static_cast<uint32_t>(key.size()));
    found = ObjHashProbe(key.data(), static_cast<uint32_t>(key.size()), hash);
  } else {
    for (uint32_t i = 0; i < od->entries_len; i++) {
      const ObjEntry& e = entries[i];
      if (e.IsLive() && key.size() == e.KeyLen() &&
          (key.size() == 0 || std::memcmp(key.data(), e.KeyData(), key.size()) == 0)) {
        found = static_cast<int32_t>(i);
        break;
      }
    }
  }

  if (found < 0) return false;

  auto slot = static_cast<uint32_t>(found);
  FreeEntryKey(entries[slot]);
  Destroy(entries[slot].value);
  entries[slot].value = nullptr;
  entries[slot].inl.key_tag = 0;
  od->len--;

  if (od->hash_idx) {
    ObjHashRemoveSlot(slot, hash);
  }

  // Compact when tombstones dominate or object shrinks below hash threshold
  if (od->len == 0) {
    od->entries_len = 0;
    ObjHashClear();
    if (od->cap > 64) {
      RMFree(od);
      gen_.payload.obj = nullptr;
    }
  } else if (od->len <= kObjHashThreshold && od->hash_idx) {
    ObjectCompact();
  } else if (od->entries_len > 64 && od->len * 4 < od->entries_len) {
    ObjectCompact();
    if (od->cap > 64 && od->len * 4 < od->cap) {
      uint32_t new_cap = od->len * 2;
      if (new_cap < 16) new_cap = 16;
      ObjectRealloc(new_cap);
    }
  }

  return true;
}

void JsonValue::Clear() {
  switch (Type()) {
    case JsonType::kArray: {
      ArrayHeader* arr = gen_.payload.arr;
      if (arr) {
        if (IsInlineArray()) {
          JsonValue* items = arr->InlineItems();
          for (uint32_t i = 0; i < arr->len; i++) DestroyOwnedPayload(&items[i]);
          RMFree(arr);
          gen_.payload.arr = nullptr;
          gen_.tag = MakeTag(JsonType::kArray);
        } else if (!IsTypedArray()) {
          JsonValue** items = arr->Items();
          for (uint32_t i = 0; i < arr->len; i++) Destroy(items[i]);
          arr->len = 0;
          ArrayShrinkIfNeeded();
        } else {
          gen_.tag = MakeTag(JsonType::kArray);
          arr->len = 0;
          ArrayShrinkIfNeeded();
        }
      }
      break;
    }
    case JsonType::kObject: {
      if (IsCompactObject()) {
        CompactObjData* cobj = gen_.payload.cobj;
        if (cobj) {
          JsonValue* vals = cobj->Values();
          for (uint32_t i = 0; i < cobj->len; i++) DestroyOwnedPayload(&vals[i]);
          RMFree(cobj);
          gen_.payload.cobj = nullptr;
        }
        gen_.tag = MakeTag(JsonType::kObject);
        break;
      }
      ObjectData* od = gen_.payload.obj;
      if (od) {
        ObjEntry* entries = od->Entries();
        for (uint32_t i = 0; i < od->entries_len; i++) {
          if (!entries[i].IsLive()) continue;
          FreeEntryKey(entries[i]);
          Destroy(entries[i].value);
        }
        od->len = 0;
        od->entries_len = 0;
        ObjHashClear();
        if (od->cap > 64) {
          RMFree(od);
          gen_.payload.obj = nullptr;
        }
      }
      break;
    }
    case JsonType::kInteger:
      gen_.tag = MakeTag(JsonType::kInteger);
      gen_.payload.int_val = 0;
      break;
    case JsonType::kNumber:
      gen_.payload.num_val = 0.0;
      break;
    default:
      break;
  }
}

size_t JsonValue::MemoryUsage() const {
  size_t total = 0;
  struct Frame {
    const JsonValue* node;
    bool count_self;
  };
  std::vector<Frame> stack;
  stack.push_back({this, true});
  while (!stack.empty()) {
    Frame fr = stack.back();
    stack.pop_back();
    const JsonValue* cur = fr.node;
    if (!cur) continue;
    if (fr.count_self) total += sizeof(JsonValue);
    switch (cur->Type()) {
      case JsonType::kString:
        if (!cur->IsInlineString()) {
          total += sizeof(HeapStrData) + static_cast<size_t>(cur->gen_.payload.str->cap) + 1;
        }
        break;
      case JsonType::kArray: {
        const ArrayHeader* arr = cur->gen_.payload.arr;
        if (arr) {
          total += sizeof(ArrayHeader);
          if (cur->IsInlineArray()) {
            total += static_cast<size_t>(arr->cap) * sizeof(JsonValue);
            const JsonValue* items = arr->InlineItems();
            for (uint32_t i = 0; i < arr->len; i++) {
              stack.push_back({&items[i], false});
            }
          } else if (cur->IsTypedArray()) {
            total += static_cast<size_t>(arr->cap) * sizeof(int64_t);
          } else {
            total += static_cast<size_t>(arr->cap) * sizeof(JsonValue*);
            const JsonValue* const* items = arr->Items();
            for (uint32_t i = 0; i < arr->len; i++) {
              stack.push_back({items[i], true});
            }
          }
        }
        break;
      }
      case JsonType::kObject: {
        if (cur->IsCompactObject()) {
          const CompactObjData* cobj = cur->gen_.payload.cobj;
          if (cobj) {
            total += CompactObjData::AllocBytes(cobj->cap);
            const JsonValue* vals = cobj->Values();
            for (uint32_t i = 0; i < cobj->len; i++) {
              stack.push_back({&vals[i], false});
            }
          }
        } else {
          const ObjectData* od = cur->gen_.payload.obj;
          if (od) {
            total += sizeof(ObjectData);
            total += static_cast<size_t>(od->cap) * sizeof(ObjEntry);
            total += static_cast<size_t>(od->hash_cap) * sizeof(int32_t);
            const ObjEntry* entries = od->Entries();
            for (uint32_t i = 0; i < od->entries_len; i++) {
              if (!entries[i].IsLive()) continue;
              if (!entries[i].IsInlineKey()) {
                total += static_cast<size_t>(entries[i].KeyLen()) + 1;
              }
              stack.push_back({entries[i].value, true});
            }
          }
        }
        break;
      }
      default:
        break;
    }
  }
  return total;
}

static bool SameDoubleValue(double a, double b) {
  return a == b && std::signbit(a) == std::signbit(b);
}

// Both arrays have the same nonzero length and packed stores only numbers.
// ArrayGet would box a typed array, so use it only on the ordinary side.
static bool SameNumericArray(const JsonValue* packed, const JsonValue* other, uint32_t n) {
  const bool integers = packed->IsIntArray();
  if (other->IsTypedArray()) {
    if (integers != other->IsIntArray()) return false;
    if (integers) {
      return std::memcmp(packed->IntArrayData(), other->IntArrayData(), static_cast<size_t>(n) * sizeof(int64_t)) == 0;
    }
    const double* values = packed->DoubleArrayData();
    return std::equal(values, values + n, other->DoubleArrayData(), SameDoubleValue);
  }

  for (uint32_t i = 0; i < n; ++i) {
    const auto* value = other->ArrayGet(i);
    if (!value) return false;
    if (integers) {
      if (!value->IsInteger() || value->IsUnsigned() || packed->IntArrayData()[i] != value->GetInteger()) return false;
    } else if (value->Type() != JsonType::kNumber ||
               !SameDoubleValue(packed->DoubleArrayData()[i], value->GetNumber())) {
      return false;
    }
  }
  return true;
}

static bool SameTypedAtDepth(const JsonValue* a, const JsonValue* b, int depth) {
  if (a == b) return true;
  if (!a || !b || depth > kMaxJsonDepth || a->Type() != b->Type()) return false;
  switch (a->Type()) {
    case JsonType::kNull:
      return true;
    case JsonType::kBool:
      return a->GetBool() == b->GetBool();
    case JsonType::kInteger:
      if (a->IsUnsigned() != b->IsUnsigned()) return false;
      return a->IsUnsigned() ? a->GetUnsigned() == b->GetUnsigned() : a->GetInteger() == b->GetInteger();
    case JsonType::kNumber:
      return SameDoubleValue(a->GetNumber(), b->GetNumber());
    case JsonType::kString:
      return a->GetString() == b->GetString();
    case JsonType::kArray: {
      const uint32_t n = a->ArrayLen();
      if (n != b->ArrayLen()) return false;
      if (n == 0) return true;
      if (a->IsTypedArray()) return SameNumericArray(a, b, n);
      if (b->IsTypedArray()) return SameNumericArray(b, a, n);
      for (uint32_t i = 0; i < n; ++i) {
        if (!SameTypedAtDepth(a->ArrayGet(i), b->ArrayGet(i), depth + 1)) return false;
      }
      return true;
    }
    case JsonType::kObject: {
      const uint32_t n = a->ObjectLen();
      if (n != b->ObjectLen()) return false;
      for (uint32_t i = 0; i < n; ++i) {
        if (a->ObjectKeyAt(i) != b->ObjectKeyAt(i)) return false;
        if (!SameTypedAtDepth(a->ObjectValueAt(i), b->ObjectValueAt(i), depth + 1)) return false;
      }
      return true;
    }
  }
  return false;
}

bool SameTypedJsonValue(const JsonValue* a, const JsonValue* b) {
  return SameTypedAtDepth(a, b, 0);
}

static bool NumbersEqual(double a, double b) {
  if (std::isnan(a) && std::isnan(b)) return true;
  return a == b;
}

std::optional<int64_t> JsonValue::ExactInt64(double d) {
  if (!std::isfinite(d) || std::trunc(d) != d) return std::nullopt;
  constexpr double kMinInt64D = -9223372036854775808.0;
  constexpr double kMaxInt64ExclusiveD = 9223372036854775808.0;
  if (d < kMinInt64D || d >= kMaxInt64ExclusiveD) return std::nullopt;
  return static_cast<int64_t>(d);
}

bool JsonValue::IntEqualsDouble(int64_t i, double d) {
  return ExactInt64(d) == i;
}

bool JsonValue::UintEqualsDouble(uint64_t u, double d) {
  if (!std::isfinite(d)) return false;
  if (std::trunc(d) != d) return false;
  constexpr double kMaxUint64ExclusiveD = 18446744073709551616.0;
  if (d < 0.0 || d >= kMaxUint64ExclusiveD) return false;
  return static_cast<uint64_t>(d) == u;
}

static bool DeepEqualDepth(const JsonValue* a, const JsonValue* b, int depth, EvalBudget* budget) {
  if (budget && !budget->Charge()) return false;
  if (!a || !b || depth > kMaxJsonDepth) return false;
  if (a == b) return true;

  if (a->Type() == JsonType::kInteger && b->Type() == JsonType::kInteger) {
    if (a->IsUnsigned() != b->IsUnsigned()) return false;
    return a->IsUnsigned() ? (a->GetUnsigned() == b->GetUnsigned())
                           : (a->GetInteger() == b->GetInteger());
  }
  if (a->Type() == JsonType::kInteger && b->Type() == JsonType::kNumber) {
    return a->IsUnsigned() ? JsonValue::UintEqualsDouble(a->GetUnsigned(), b->GetNumber())
                           : JsonValue::IntEqualsDouble(a->GetInteger(), b->GetNumber());
  }
  if (a->Type() == JsonType::kNumber && b->Type() == JsonType::kInteger) {
    return b->IsUnsigned() ? JsonValue::UintEqualsDouble(b->GetUnsigned(), a->GetNumber())
                           : JsonValue::IntEqualsDouble(b->GetInteger(), a->GetNumber());
  }

  if (a->Type() != b->Type()) return false;

  switch (a->Type()) {
    case JsonType::kNull:
      return true;
    case JsonType::kBool:
      return a->GetBool() == b->GetBool();
    case JsonType::kInteger:
      return a->GetInteger() == b->GetInteger();
    case JsonType::kNumber:
      return NumbersEqual(a->GetNumber(), b->GetNumber());
    case JsonType::kString:
      if (budget && !budget->Charge(a->GetString().size() / 64)) return false;
      return a->GetString() == b->GetString();
    case JsonType::kArray: {
      uint32_t n = a->ArrayLen();
      if (n != b->ArrayLen()) return false;
      if (budget && (a->IsTypedArray() || b->IsTypedArray()) && !budget->Charge(n)) return false;
      if (a->IsIntArray() && b->IsIntArray()) {
        return n == 0 || std::memcmp(a->IntArrayData(), b->IntArrayData(),
                                     static_cast<size_t>(n) * sizeof(int64_t)) == 0;
      }
      if (a->IsDoubleArray() && b->IsDoubleArray()) {
        const double* da = a->DoubleArrayData();
        const double* db = b->DoubleArrayData();
        for (uint32_t i = 0; i < n; i++) {
          if (!NumbersEqual(da[i], db[i])) return false;
        }
        return true;
      }
      if (a->IsTypedArray() || b->IsTypedArray()) {
        for (uint32_t i = 0; i < n; i++) {
          bool a_int = a->IsIntArray();
          bool a_dbl = a->IsDoubleArray();
          bool b_int = b->IsIntArray();
          bool b_dbl = b->IsDoubleArray();
          if (a_int && b_dbl) {
            if (!JsonValue::IntEqualsDouble(a->IntArrayData()[i], b->DoubleArrayData()[i])) return false;
          } else if (a_dbl && b_int) {
            if (!JsonValue::IntEqualsDouble(b->IntArrayData()[i], a->DoubleArrayData()[i])) return false;
          } else if (a_int) {
            const JsonValue* bv = b->ArrayGet(i);
            if (!bv) return false;
            if (bv->Type() == JsonType::kInteger) {
              if (bv->IsUnsigned() || a->IntArrayData()[i] != bv->GetInteger()) return false;
            } else if (bv->Type() == JsonType::kNumber) {
              if (!JsonValue::IntEqualsDouble(a->IntArrayData()[i], bv->GetNumber())) return false;
            } else {
              return false;
            }
          } else if (a_dbl) {
            const JsonValue* bv = b->ArrayGet(i);
            if (!bv) return false;
            if (bv->Type() == JsonType::kNumber) {
              if (!NumbersEqual(a->DoubleArrayData()[i], bv->GetNumber())) return false;
            } else if (bv->Type() == JsonType::kInteger) {
              bool eq = bv->IsUnsigned()
                            ? JsonValue::UintEqualsDouble(bv->GetUnsigned(), a->DoubleArrayData()[i])
                            : JsonValue::IntEqualsDouble(bv->GetInteger(), a->DoubleArrayData()[i]);
              if (!eq) return false;
            } else {
              return false;
            }
          } else if (b_int) {
            const JsonValue* av = a->ArrayGet(i);
            if (!av) return false;
            if (av->Type() == JsonType::kInteger) {
              if (av->IsUnsigned() || av->GetInteger() != b->IntArrayData()[i]) return false;
            } else if (av->Type() == JsonType::kNumber) {
              if (!JsonValue::IntEqualsDouble(b->IntArrayData()[i], av->GetNumber())) return false;
            } else {
              return false;
            }
          } else {
            const JsonValue* av = a->ArrayGet(i);
            if (!av) return false;
            if (av->Type() == JsonType::kNumber) {
              if (!NumbersEqual(av->GetNumber(), b->DoubleArrayData()[i])) return false;
            } else if (av->Type() == JsonType::kInteger) {
              bool eq = av->IsUnsigned()
                            ? JsonValue::UintEqualsDouble(av->GetUnsigned(), b->DoubleArrayData()[i])
                            : JsonValue::IntEqualsDouble(av->GetInteger(), b->DoubleArrayData()[i]);
              if (!eq) return false;
            } else {
              return false;
            }
          }
        }
        return true;
      }
      for (uint32_t i = 0; i < n; i++) {
        if (!DeepEqualDepth(a->ArrayGet(i), b->ArrayGet(i), depth + 1, budget)) return false;
      }
      return true;
    }
    case JsonType::kObject: {
      if (a->ObjectLen() != b->ObjectLen()) return false;
      for (uint32_t i = 0; i < a->ObjectLen(); i++) {
        auto* other_val = b->ObjectGet(a->ObjectKeyAt(i));
        if (!other_val || !DeepEqualDepth(a->ObjectValueAt(i), other_val, depth + 1, budget)) return false;
      }
      return true;
    }
  }
  return false;
}

bool JsonValue::DeepEqual(const JsonValue* other, EvalBudget* budget) const {
  return DeepEqualDepth(this, other, 0, budget);
}

JsonValue* JsonValue::DefragTree(JsonValue* root, DefragAllocFn defrag_fn, void* ctx) {
  if (!root || !defrag_fn) return root;

  auto Reloc = [&](auto*& ptr) {
    if (!ptr) return;
    void* moved = defrag_fn(ctx, ptr);
    if (moved) ptr = static_cast<std::remove_reference_t<decltype(ptr)>>(moved);
  };

  Reloc(root);

  std::vector<JsonValue*> stack;
  stack.push_back(root);

  while (!stack.empty()) {
    JsonValue* cur = stack.back();
    stack.pop_back();
    if (!cur) continue;

    switch (cur->Type()) {
      case JsonType::kString:
        if (!cur->IsInlineString()) {
          Reloc(cur->gen_.payload.str);
        }
        break;
      case JsonType::kArray: {
        Reloc(cur->gen_.payload.arr);
        ArrayHeader* arr = cur->gen_.payload.arr;
        if (arr) {
          if (cur->IsInlineArray()) {
            JsonValue* items = arr->InlineItems();
            for (uint32_t i = 0; i < arr->len; i++) {
              stack.push_back(&items[i]);
            }
          } else if (!cur->IsTypedArray()) {
            JsonValue** items = arr->Items();
            for (uint32_t i = 0; i < arr->len; i++) {
              Reloc(items[i]);
              if (items[i]) stack.push_back(items[i]);
            }
          }
        }
        break;
      }
      case JsonType::kObject: {
        if (cur->IsCompactObject()) {
          Reloc(cur->gen_.payload.cobj);
          CompactObjData* cobj = cur->gen_.payload.cobj;
          if (cobj) {
            JsonValue* vals = cobj->Values();
            for (uint32_t i = 0; i < cobj->len; i++) {
              stack.push_back(&vals[i]);
            }
          }
        } else {
          Reloc(cur->gen_.payload.obj);
          ObjectData* od = cur->gen_.payload.obj;
          if (od) {
            Reloc(od->hash_idx);
            ObjEntry* entries = od->Entries();
            for (uint32_t i = 0; i < od->entries_len; i++) {
              if (!entries[i].IsLive()) continue;
              if (!entries[i].IsInlineKey()) {
                Reloc(entries[i].heap.ptr);
              }
              Reloc(entries[i].value);
              if (entries[i].value) stack.push_back(entries[i].value);
            }
          }
        }
        break;
      }
      default:
        break;
    }
  }

  return root;
}
