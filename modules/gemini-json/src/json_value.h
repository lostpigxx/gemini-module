#pragma once

#include <cstddef>
#include <cstdint>
#include <deque>
#include <optional>
#include <string_view>

// Unified maximum nesting depth across Parse, Serialize, Path, Clone, and RDB.
constexpr int kMaxJsonDepth = 128;

struct EvalBudget;

enum class JsonType : uint8_t {
  kNull = 0,
  kBool = 1,
  kInteger = 2,
  kNumber = 3,
  kString = 4,
  kArray = 5,
  kObject = 6,
};

const char* JsonTypeName(JsonType t);

class JsonValue {
public:
  struct ObjEntry {
    static constexpr uint32_t kInlineKeyMaxLen = 11;  // 11 chars inline inside 24B entry
    static constexpr uint8_t kHeapKeyTag = 0xFFu;
    static constexpr uint32_t kMaxHeapKeyLen = (1u << 24) - 1u;

    struct InlineKey {
      uint32_t key_hash;
      uint8_t key_tag;  // 0..11 = inline key length
      char key[kInlineKeyMaxLen];
    };
    struct HeapKey {
      uint32_t key_hash;
      uint8_t key_tag;  // 0xFF = heap-allocated key
      uint8_t len_lo;
      uint8_t len_mid;
      uint8_t len_hi;
      char* ptr;
    };

    JsonValue* value;
    union {
      InlineKey inl;
      HeapKey heap;
    };

    bool IsLive() const { return value != nullptr; }
    bool IsInlineKey() const { return inl.key_tag != kHeapKeyTag; }
    uint32_t KeyHash() const { return inl.key_hash; }
    void SetKeyHash(uint32_t h) { inl.key_hash = h; }
    uint32_t KeyLen() const {
      if (IsInlineKey()) return inl.key_tag;
      return static_cast<uint32_t>(heap.len_lo) |
             (static_cast<uint32_t>(heap.len_mid) << 8) |
             (static_cast<uint32_t>(heap.len_hi) << 16);
    }
    const char* KeyData() const { return IsInlineKey() ? inl.key : heap.ptr; }
    std::string_view KeyView() const { return {KeyData(), KeyLen()}; }
  };

  struct ObjectData {
    int32_t* hash_idx;     // nullptr when len <= kObjHashThreshold
    uint32_t len;          // live entry count
    uint32_t entries_len;  // total slots used in entries (including tombstones)
    uint32_t cap;          // inline ObjEntry slots allocated after this header
    uint32_t hash_cap;     // always power of 2 when non-zero

    ObjEntry* Entries() { return reinterpret_cast<ObjEntry*>(this + 1); }
    const ObjEntry* Entries() const { return reinterpret_cast<const ObjEntry*>(this + 1); }
  };

  struct CompactObjData {
    uint16_t len;
    uint16_t cap;

    static constexpr size_t ValuesOffset(uint32_t c) {
      return (sizeof(CompactObjData) + static_cast<size_t>(c) * sizeof(uint16_t) + 7u) & ~size_t{7u};
    }
    static constexpr size_t AllocBytes(uint32_t c) {
      return ValuesOffset(c) + static_cast<size_t>(c) * sizeof(JsonValue);
    }
    uint16_t* KeyIds() { return reinterpret_cast<uint16_t*>(this + 1); }
    const uint16_t* KeyIds() const { return reinterpret_cast<const uint16_t*>(this + 1); }
    JsonValue* Values() {
      return reinterpret_cast<JsonValue*>(reinterpret_cast<char*>(this) + ValuesOffset(cap));
    }
    const JsonValue* Values() const {
      return reinterpret_cast<const JsonValue*>(
          reinterpret_cast<const char*>(this) + ValuesOffset(cap));
    }
  };

  static constexpr uint32_t kInlineStrMaxLen = 13;  // 13 bytes + '\0' inside 16B node
  static constexpr uint16_t kNoInternKeyId = 0xFFFFu;

  static JsonValue* CreateNull();
  static JsonValue* CreateBool(bool v);
  static JsonValue* CreateInteger(int64_t v);
  static JsonValue* CreateUnsigned(uint64_t v);
  static JsonValue* CreateNumber(double v);
  static JsonValue* CreateString(const char* data, uint32_t len);
  static JsonValue* CreateArray();
  static JsonValue* CreateIntArrayFrom(const int64_t* data, uint32_t len);
  static JsonValue* CreateDoubleArrayFrom(const double* data, uint32_t len);
  static JsonValue* CreateObject();

  static void Destroy(JsonValue* v);

  JsonValue* Clone() const;

  JsonType Type() const { return static_cast<JsonType>(gen_.tag & kTypeMask); }
  bool IsNull() const { return Type() == JsonType::kNull; }
  bool IsBool() const { return Type() == JsonType::kBool; }
  bool IsInteger() const { return Type() == JsonType::kInteger; }
  bool IsUnsigned() const {
    return Type() == JsonType::kInteger && (gen_.tag & kFlagUnsigned) != 0;
  }
  bool IsNumber() const {
    JsonType t = Type();
    return t == JsonType::kNumber || t == JsonType::kInteger;
  }
  bool IsString() const { return Type() == JsonType::kString; }
  bool IsArray() const { return Type() == JsonType::kArray; }
  bool IsObject() const { return Type() == JsonType::kObject; }
  bool IsInlineString() const { return (gen_.tag & kFlagInlineStr) != 0; }

  bool GetBool() const { return gen_.payload.bool_val; }
  int64_t GetInteger() const { return gen_.payload.int_val; }
  uint64_t GetUnsigned() const { return gen_.payload.uint_val; }
  double GetNumber() const;
  std::string_view GetString() const {
    if (IsInlineString()) {
      return {sso_.data, sso_.len};
    }
    return {gen_.payload.str->Data(), gen_.payload.str->len};
  }
  bool StringAppend(std::string_view suffix);

  // Array operations
  bool IsIntArray() const {
    return Type() == JsonType::kArray && (gen_.tag & kFlagIntArray) != 0;
  }
  bool IsDoubleArray() const {
    return Type() == JsonType::kArray && (gen_.tag & kFlagDoubleArray) != 0;
  }
  bool IsTypedArray() const {
    return Type() == JsonType::kArray &&
           (gen_.tag & (kFlagIntArray | kFlagDoubleArray)) != 0;
  }
  bool IsInlineArray() const {
    return Type() == JsonType::kArray && (gen_.tag & kFlagInlineArray) != 0;
  }
  bool IsCompactObject() const {
    return Type() == JsonType::kObject && (gen_.tag & kFlagCompactObj) != 0;
  }
  const int64_t* IntArrayData() const {
    return gen_.payload.arr ? gen_.payload.arr->Ints() : nullptr;
  }
  const double* DoubleArrayData() const {
    return gen_.payload.arr ? gen_.payload.arr->Doubles() : nullptr;
  }
  int64_t* IntArrayDataMut() {
    return gen_.payload.arr ? gen_.payload.arr->Ints() : nullptr;
  }
  double* DoubleArrayDataMut() {
    return gen_.payload.arr ? gen_.payload.arr->Doubles() : nullptr;
  }
  bool EnsureBoxedArray() const;
  // Return an owned boxed copy of a typed numeric array, or nullptr if the
  // source is not typed or allocation fails. The source is never modified.
  JsonValue* CloneBoxedNumbers() const;

  uint32_t ArrayLen() const { return gen_.payload.arr ? gen_.payload.arr->len : 0; }
  uint32_t ArrayCap() const { return gen_.payload.arr ? gen_.payload.arr->cap : 0; }
  JsonValue* ArrayGet(uint32_t index) const {
    if (IsInlineArray()) return &gen_.payload.arr->InlineItems()[index];
    if (IsTypedArray()) EnsureBoxedArray();
    return gen_.payload.arr->Items()[index];
  }
  JsonValue** ArrayData() const {
    if (IsTypedArray() || IsInlineArray()) {
      if (!EnsureBoxedArray()) return nullptr;
    }
    return gen_.payload.arr ? gen_.payload.arr->Items() : nullptr;
  }
  bool ArrayReplace(uint32_t index, JsonValue* new_val);
  bool ArrayReserve(uint32_t new_cap);
  void ArrayShrinkToFit();
  bool ArrayAppend(JsonValue* child);
  bool ArrayAppendInt(int64_t val);
  bool ArrayAppendDouble(double val);
  bool ArrayInsert(uint32_t index, JsonValue* child);
  JsonValue* ArrayPop(int32_t index);
  void ArrayTrim(uint32_t start, uint32_t stop);

  // Object operations
  uint32_t ObjectLen() const {
    if (IsCompactObject()) return gen_.payload.cobj ? gen_.payload.cobj->len : 0;
    return gen_.payload.obj ? gen_.payload.obj->len : 0;
  }
  uint32_t ObjectCap() const {
    if (IsCompactObject()) return gen_.payload.cobj ? gen_.payload.cobj->cap : 0;
    return gen_.payload.obj ? gen_.payload.obj->cap : 0;
  }
  bool ObjectReserve(uint32_t new_cap);
  void ObjectShrinkToFit();
  JsonValue* ObjectGet(std::string_view key) const;
  JsonValue* ObjectGetByInternId(std::string_view key, uint16_t& cached_id) const;
  bool ObjectSet(const char* key, uint32_t key_len, JsonValue* child);
  bool ObjectDelete(std::string_view key);
  ObjEntry* ObjectEntries() const;
  uint32_t ObjectEntryCount() const { return ObjectLen(); }
  // Compact-aware iteration (never unpacks kFlagCompactObj).
  std::string_view ObjectKeyAt(uint32_t index) const;
  JsonValue* ObjectValueAt(uint32_t index) const;
  bool EnsureStandardObject() const;

  void Clear();

  size_t MemoryUsage() const;

  bool DeepEqual(const JsonValue* other, EvalBudget* budget = nullptr) const;
  static std::optional<int64_t> ExactInt64(double d);
  static bool IntEqualsDouble(int64_t i, double d);
  static bool UintEqualsDouble(uint64_t u, double d);

  // Relocate all heap allocations owned by this tree via `defrag_fn`.
  // Returns the (possibly relocated) root pointer.
  using DefragAllocFn = void* (*)(void* ctx, void* ptr);
  static JsonValue* DefragTree(JsonValue* root, DefragAllocFn defrag_fn, void* ctx);

private:
  friend struct EvalBudget;
  JsonValue() = default;

  static void FreeLeaf(JsonValue* v);
  static void DestroyOwnedPayload(JsonValue* v);

  bool BoxArrayInto(JsonValue* destination) const;
  bool ArrayGrow();
  void ArrayShrinkIfNeeded();

  bool ObjectRealloc(uint32_t new_cap);
  bool ObjectGrow(uint32_t min_cap);
  void ObjectCompact() const;
  void ObjHashRebuild(uint32_t target_cap) const;
  void ObjHashClear() const;
  int32_t ObjHashProbe(const char* key, uint32_t key_len, uint32_t hash) const;
  JsonValue* ObjectGetStandard(std::string_view key) const;
  void ObjHashInsertSlot(uint32_t slot, uint32_t hash) const;
  void ObjHashRemoveSlot(uint32_t slot, uint32_t hash) const;

  static constexpr uint8_t kTypeMask = 0x0F;
  static constexpr uint8_t kFlagInlineStr = 0x10;
  static constexpr uint8_t kFlagInlineArray = 0x10;  // Only valid when Type() == kArray
  static constexpr uint8_t kFlagCompactObj = 0x10;   // Only valid when Type() == kObject
  static constexpr uint8_t kFlagIntArray = 0x20;
  static constexpr uint8_t kFlagDoubleArray = 0x40;
  static constexpr uint8_t kFlagUnsigned = 0x80;
  static constexpr uint32_t kObjHashThreshold = 16;

  struct HeapStrData {
    uint32_t len;
    uint32_t cap;
    char* Data() { return reinterpret_cast<char*>(this + 1); }
    const char* Data() const { return reinterpret_cast<const char*>(this + 1); }
  };

  struct ArrayHeader {
    uint32_t len;
    uint32_t cap;
    JsonValue** Items() { return reinterpret_cast<JsonValue**>(this + 1); }
    const JsonValue* const* Items() const { return reinterpret_cast<const JsonValue* const*>(this + 1); }
    JsonValue* InlineItems() { return reinterpret_cast<JsonValue*>(this + 1); }
    const JsonValue* InlineItems() const { return reinterpret_cast<const JsonValue*>(this + 1); }
    int64_t* Ints() { return reinterpret_cast<int64_t*>(this + 1); }
    const int64_t* Ints() const { return reinterpret_cast<const int64_t*>(this + 1); }
    double* Doubles() { return reinterpret_cast<double*>(this + 1); }
    const double* Doubles() const { return reinterpret_cast<const double*>(this + 1); }
  };

  union Payload {
    bool bool_val;
    int64_t int_val;
    uint64_t uint_val;
    double num_val;
    HeapStrData* str;
    ArrayHeader* arr;
    ObjectData* obj;
    CompactObjData* cobj;
  };

  struct GeneralNode {
    uint8_t tag;
    uint8_t pad[7];
    Payload payload;
  };

  struct InlineStrNode {
    uint8_t tag;
    uint8_t len;
    char data[kInlineStrMaxLen + 1];  // 14 bytes (13 chars + '\0')
  };

  union {
    GeneralNode gen_;
    InlineStrNode sso_;
  };
};

static_assert(sizeof(JsonValue) == 16, "JsonValue must fit in 16-byte jemalloc size class");
static_assert(sizeof(JsonValue::ObjEntry) == 24, "ObjEntry must remain compact (24 bytes)");
static_assert(sizeof(JsonValue::ObjectData) == 24, "ObjectData header must remain 8-byte aligned (24 bytes)");

// JSON.MERGE compares values without changing either representation. Unlike
// DeepEqual, key order, integer vs float, and the sign of zero matter here.
bool SameTypedJsonValue(const JsonValue* a, const JsonValue* b);

struct EvalBudget {
  size_t steps = 2000000;
  size_t matches = 500000;
  bool exhausted = false;

  bool Charge(size_t work = 1) {
    if (exhausted || work > steps) {
      exhausted = true;
      return false;
    }
    steps -= work;
    return true;
  }

  bool Match() {
    if (!matches) exhausted = true;
    if (exhausted) return false;
    --matches;
    return true;
  }

  // Keep scalar addresses stable until all paths in a read command have
  // been serialized. Mutators still require pointers into the document.
  bool read_only = false;
  std::optional<std::deque<JsonValue>> scalars;
  JsonValue* Element(JsonValue* array, uint32_t index) {
    if (!read_only || !array->IsTypedArray()) return array->ArrayGet(index);
    if (!scalars) scalars.emplace();
    JsonValue value{};
    if (array->IsIntArray()) {
      value.gen_.tag = static_cast<uint8_t>(JsonType::kInteger);
      value.gen_.payload.int_val = array->IntArrayData()[index];
    } else {
      value.gen_.tag = static_cast<uint8_t>(JsonType::kNumber);
      value.gen_.payload.num_val = array->DoubleArrayData()[index];
    }
    scalars->push_back(value);
    return &scalars->back();
  }
};
