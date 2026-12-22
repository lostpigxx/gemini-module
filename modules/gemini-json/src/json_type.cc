#include "json_type.h"
#include "json_value.h"
#include "json_parse.h"
#include "json_serialize.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <vector>

ValkeyModuleType* JsonModuleType = nullptr;
ValkeyModuleType* JsonAlternateType = nullptr;
bool JsonCompatMode = false;

namespace {

constexpr int kMaxRdbDepth = kMaxJsonDepth;
// Native array and object lengths are uint32_t. Generic collections grow
// incrementally and typed arrays validate the full byte string before reserving.
constexpr uint64_t kMaxRdbCollectionLen = UINT32_MAX;
// Redis lazyfree.c offloads deletion only when free_effort > LAZYFREE_THRESHOLD (64).
// Cap traversal at 65 so large documents cross the threshold with O(1) work.
constexpr size_t kLazyFreeEffortCutoff = 65;

bool HasIoError(ValkeyModuleIO* rdb) {
  return ValkeyModule_IsIOError && ValkeyModule_IsIOError(rdb) != 0;
}

size_t CountNodesBounded(const JsonValue* v, size_t limit, int depth = 0) {
  if (!v || depth > kMaxRdbDepth || limit == 0) return 0;
  size_t count = 1;
  if (count >= limit) return count;
  if (v->IsArray()) {
    if (v->IsTypedArray()) return 1;
    for (uint32_t i = 0; i < v->ArrayLen() && count < limit; i++) {
      count += CountNodesBounded(v->ArrayGet(i), limit - count, depth + 1);
    }
  } else if (v->IsObject()) {
    for (uint32_t i = 0; i < v->ObjectLen() && count < limit; i++) {
      count += CountNodesBounded(v->ObjectValueAt(i), limit - count, depth + 1);
    }
  }
  return count;
}

void DigestNode(ValkeyModuleDigest* digest, const JsonValue* v, int depth = 0) {
  if (!v || depth > kMaxRdbDepth) return;
  ValkeyModule_DigestAddLongLong(digest, static_cast<long long>(v->Type()));
  switch (v->Type()) {
    case JsonType::kNull:
      break;
    case JsonType::kBool:
      ValkeyModule_DigestAddLongLong(digest, v->GetBool() ? 1 : 0);
      break;
    case JsonType::kInteger:
      if (v->IsUnsigned()) {
        ValkeyModule_DigestAddLongLong(digest, 1);
        ValkeyModule_DigestAddLongLong(digest, static_cast<long long>(v->GetUnsigned()));
      } else {
        ValkeyModule_DigestAddLongLong(digest, v->GetInteger());
      }
      break;
    case JsonType::kNumber: {
      double d = v->GetNumber();
      if (d == 0.0) d = 0.0;  // canonicalize -0.0
      uint64_t bits = 0;
      std::memcpy(&bits, &d, sizeof(bits));
      ValkeyModule_DigestAddLongLong(digest, static_cast<long long>(bits));
      break;
    }
    case JsonType::kString: {
      auto sv = v->GetString();
      ValkeyModule_DigestAddLongLong(digest, static_cast<long long>(sv.size()));
      ValkeyModule_DigestAddStringBuffer(digest, sv.data(), sv.size());
      break;
    }
    case JsonType::kArray:
      ValkeyModule_DigestAddLongLong(digest, static_cast<long long>(v->ArrayLen()));
      if (v->IsIntArray()) {
        const int64_t* data = v->IntArrayData();
        for (uint32_t i = 0; i < v->ArrayLen(); i++) {
          ValkeyModule_DigestAddLongLong(digest, static_cast<long long>(JsonType::kInteger));
          ValkeyModule_DigestAddLongLong(digest, data[i]);
        }
      } else if (v->IsDoubleArray()) {
        const double* data = v->DoubleArrayData();
        for (uint32_t i = 0; i < v->ArrayLen(); i++) {
          ValkeyModule_DigestAddLongLong(digest, static_cast<long long>(JsonType::kNumber));
          double d = data[i];
          if (d == 0.0) d = 0.0;
          uint64_t bits = 0;
          std::memcpy(&bits, &d, sizeof(bits));
          ValkeyModule_DigestAddLongLong(digest, static_cast<long long>(bits));
        }
      } else {
        for (uint32_t i = 0; i < v->ArrayLen(); i++) {
          DigestNode(digest, v->ArrayGet(i), depth + 1);
        }
      }
      break;
    case JsonType::kObject: {
      uint32_t n = v->ObjectLen();
      ValkeyModule_DigestAddLongLong(digest, static_cast<long long>(n));
      std::vector<uint32_t> order(n);
      for (uint32_t i = 0; i < n; i++) order[i] = i;
      std::sort(order.begin(), order.end(), [&](uint32_t a, uint32_t b) {
        return v->ObjectKeyAt(a) < v->ObjectKeyAt(b);
      });
      for (uint32_t idx : order) {
        std::string_view key = v->ObjectKeyAt(idx);
        ValkeyModule_DigestAddLongLong(digest, static_cast<long long>(key.size()));
        ValkeyModule_DigestAddStringBuffer(digest, key.data(), key.size());
        DigestNode(digest, v->ObjectValueAt(idx), depth + 1);
      }
      break;
    }
  }
}

}  // namespace

// ======================================================================
// Binary RDB format (encver 2) — Gemini native
// ======================================================================

enum : uint64_t {
  kTagNull        = 0,
  kTagFalse       = 1,
  kTagTrue        = 2,
  kTagInteger     = 3,
  kTagDouble      = 4,
  kTagString      = 5,
  kTagArray       = 6,
  kTagObject      = 7,
  kTagIntArray    = 8,
  kTagDoubleArray = 9,
  kTagUnsigned    = 10,
};

static void BinarySave(ValkeyModuleIO* rdb, const JsonValue* v, int depth = 0) {
  if (!v || depth > kMaxRdbDepth) {
    ValkeyModule_SaveUnsigned(rdb, kTagNull);
    return;
  }
  switch (v->Type()) {
    case JsonType::kNull:
      ValkeyModule_SaveUnsigned(rdb, kTagNull);
      break;
    case JsonType::kBool:
      ValkeyModule_SaveUnsigned(rdb, v->GetBool() ? kTagTrue : kTagFalse);
      break;
    case JsonType::kInteger:
      if (v->IsUnsigned()) {
        ValkeyModule_SaveUnsigned(rdb, kTagUnsigned);
        ValkeyModule_SaveUnsigned(rdb, v->GetUnsigned());
      } else {
        ValkeyModule_SaveUnsigned(rdb, kTagInteger);
        ValkeyModule_SaveSigned(rdb, v->GetInteger());
      }
      break;
    case JsonType::kNumber:
      ValkeyModule_SaveUnsigned(rdb, kTagDouble);
      ValkeyModule_SaveDouble(rdb, v->GetNumber());
      break;
    case JsonType::kString: {
      ValkeyModule_SaveUnsigned(rdb, kTagString);
      auto sv = v->GetString();
      ValkeyModule_SaveStringBuffer(rdb, sv.data(), sv.size());
      break;
    }
    case JsonType::kArray:
      if (v->IsIntArray()) {
        uint32_t len = v->ArrayLen();
        ValkeyModule_SaveUnsigned(rdb, kTagIntArray);
        ValkeyModule_SaveUnsigned(rdb, len);
        if (len > 0) {
          ValkeyModule_SaveStringBuffer(
              rdb, reinterpret_cast<const char*>(v->IntArrayData()),
              static_cast<size_t>(len) * sizeof(int64_t));
        }
      } else if (v->IsDoubleArray()) {
        uint32_t len = v->ArrayLen();
        ValkeyModule_SaveUnsigned(rdb, kTagDoubleArray);
        ValkeyModule_SaveUnsigned(rdb, len);
        if (len > 0) {
          ValkeyModule_SaveStringBuffer(
              rdb, reinterpret_cast<const char*>(v->DoubleArrayData()),
              static_cast<size_t>(len) * sizeof(double));
        }
      } else {
        ValkeyModule_SaveUnsigned(rdb, kTagArray);
        ValkeyModule_SaveUnsigned(rdb, v->ArrayLen());
        for (uint32_t i = 0; i < v->ArrayLen(); i++) {
          BinarySave(rdb, v->ArrayGet(i), depth + 1);
        }
      }
      break;
    case JsonType::kObject: {
      ValkeyModule_SaveUnsigned(rdb, kTagObject);
      ValkeyModule_SaveUnsigned(rdb, v->ObjectLen());
      for (uint32_t i = 0; i < v->ObjectLen(); i++) {
        std::string_view key = v->ObjectKeyAt(i);
        ValkeyModule_SaveStringBuffer(rdb, key.data(), key.size());
        BinarySave(rdb, v->ObjectValueAt(i), depth + 1);
      }
      break;
    }
  }
}

static JsonValue* BinaryLoad(ValkeyModuleIO* rdb, int depth = 0) {
  if (depth > kMaxRdbDepth) return nullptr;
  uint64_t tag = ValkeyModule_LoadUnsigned(rdb);
  if (HasIoError(rdb)) return nullptr;

  switch (tag) {
    case kTagNull:
      return JsonValue::CreateNull();
    case kTagFalse:
      return JsonValue::CreateBool(false);
    case kTagTrue:
      return JsonValue::CreateBool(true);
    case kTagInteger: {
      int64_t val = ValkeyModule_LoadSigned(rdb);
      if (HasIoError(rdb)) return nullptr;
      return JsonValue::CreateInteger(val);
    }
    case kTagUnsigned: {
      uint64_t val = ValkeyModule_LoadUnsigned(rdb);
      if (HasIoError(rdb)) return nullptr;
      return JsonValue::CreateUnsigned(val);
    }
    case kTagDouble: {
      double val = ValkeyModule_LoadDouble(rdb);
      if (HasIoError(rdb) || !std::isfinite(val)) return nullptr;
      return JsonValue::CreateNumber(val);
    }
    case kTagString: {
      size_t len = 0;
      char* buf = ValkeyModule_LoadStringBuffer(rdb, &len);
      if (HasIoError(rdb) || !buf) {
        if (buf) ValkeyModule_Free(buf);
        return nullptr;
      }
      auto* v = JsonValue::CreateString(buf, static_cast<uint32_t>(len));
      ValkeyModule_Free(buf);
      return v;
    }
    case kTagIntArray: {
      uint64_t count = ValkeyModule_LoadUnsigned(rdb);
      if (HasIoError(rdb) || count > kMaxRdbCollectionLen) return nullptr;
      auto* arr = JsonValue::CreateArray();
      if (!arr) return nullptr;
      if (count == 0) return arr;
      size_t bytes = 0;
      char* buf = ValkeyModule_LoadStringBuffer(rdb, &bytes);
      if (HasIoError(rdb) || !buf || bytes != static_cast<size_t>(count) * sizeof(int64_t)) {
        if (buf) ValkeyModule_Free(buf);
        JsonValue::Destroy(arr);
        return nullptr;
      }
      if (!arr->ArrayReserve(static_cast<uint32_t>(count))) {
        ValkeyModule_Free(buf);
        JsonValue::Destroy(arr);
        return nullptr;
      }
      for (uint64_t i = 0; i < count; i++) {
        int64_t val = 0;
        std::memcpy(&val, buf + static_cast<size_t>(i) * sizeof(int64_t), sizeof(int64_t));
        if (!arr->ArrayAppendInt(val)) {
          ValkeyModule_Free(buf);
          JsonValue::Destroy(arr);
          return nullptr;
        }
      }
      ValkeyModule_Free(buf);
      return arr;
    }
    case kTagDoubleArray: {
      uint64_t count = ValkeyModule_LoadUnsigned(rdb);
      if (HasIoError(rdb) || count > kMaxRdbCollectionLen) return nullptr;
      auto* arr = JsonValue::CreateArray();
      if (!arr) return nullptr;
      if (count == 0) return arr;
      size_t bytes = 0;
      char* buf = ValkeyModule_LoadStringBuffer(rdb, &bytes);
      if (HasIoError(rdb) || !buf || bytes != static_cast<size_t>(count) * sizeof(double)) {
        if (buf) ValkeyModule_Free(buf);
        JsonValue::Destroy(arr);
        return nullptr;
      }
      if (!arr->ArrayReserve(static_cast<uint32_t>(count))) {
        ValkeyModule_Free(buf);
        JsonValue::Destroy(arr);
        return nullptr;
      }
      for (uint64_t i = 0; i < count; i++) {
        double val = 0.0;
        std::memcpy(&val, buf + static_cast<size_t>(i) * sizeof(double), sizeof(double));
        if (!std::isfinite(val) || !arr->ArrayAppendDouble(val)) {
          ValkeyModule_Free(buf);
          JsonValue::Destroy(arr);
          return nullptr;
        }
      }
      ValkeyModule_Free(buf);
      return arr;
    }
    case kTagArray: {
      uint64_t count = ValkeyModule_LoadUnsigned(rdb);
      if (HasIoError(rdb) || count > kMaxRdbCollectionLen) return nullptr;
      auto* arr = JsonValue::CreateArray();
      if (!arr) return nullptr;
      if (count > 0 && !arr->ArrayReserve(static_cast<uint32_t>(std::min<uint64_t>(count, 256)))) {
        JsonValue::Destroy(arr);
        return nullptr;
      }
      for (uint64_t i = 0; i < count; i++) {
        auto* child = BinaryLoad(rdb, depth + 1);
        if (!child || !arr->ArrayAppend(child)) {
          JsonValue::Destroy(child);
          JsonValue::Destroy(arr);
          return nullptr;
        }
      }
      arr->ArrayShrinkToFit();
      return arr;
    }
    case kTagObject: {
      uint64_t count = ValkeyModule_LoadUnsigned(rdb);
      if (HasIoError(rdb) || count > kMaxRdbCollectionLen) return nullptr;
      auto* obj = JsonValue::CreateObject();
      if (!obj) return nullptr;
      if (count > 0 && !obj->ObjectReserve(static_cast<uint32_t>(std::min<uint64_t>(count, 256)))) {
        JsonValue::Destroy(obj);
        return nullptr;
      }
      for (uint64_t i = 0; i < count; i++) {
        size_t key_len = 0;
        char* key = ValkeyModule_LoadStringBuffer(rdb, &key_len);
        if (HasIoError(rdb) || !key) {
          if (key) ValkeyModule_Free(key);
          JsonValue::Destroy(obj);
          return nullptr;
        }
        auto* val = BinaryLoad(rdb, depth + 1);
        if (!val) {
          ValkeyModule_Free(key);
          JsonValue::Destroy(obj);
          return nullptr;
        }
        bool ok = obj->ObjectSet(key, static_cast<uint32_t>(key_len), val);
        ValkeyModule_Free(key);
        if (!ok) {
          JsonValue::Destroy(val);
          JsonValue::Destroy(obj);
          return nullptr;
        }
      }
      obj->ObjectShrinkToFit();
      return obj;
    }
    default:
      return nullptr;
  }
}

// ======================================================================
// JSON text RDB format (encver 3) — compat with RedisJSON
// ======================================================================

static void TextSave(ValkeyModuleIO* rdb, const JsonValue* v) {
  auto json = JsonSerialize(v);
  ValkeyModule_SaveStringBuffer(rdb, json.data(), json.size());
}

static JsonValue* TextLoad(ValkeyModuleIO* rdb) {
  size_t len = 0;
  char* buf = ValkeyModule_LoadStringBuffer(rdb, &len);
  if (HasIoError(rdb) || !buf) {
    if (buf) ValkeyModule_Free(buf);
    return nullptr;
  }
  auto result = JsonParse(std::string_view{buf, len});
  ValkeyModule_Free(buf);
  return result.value;
}

// ======================================================================
// Public interface — dispatches based on encver and compat mode
// ======================================================================

void* RdbLoadJson(ValkeyModuleIO* rdb, int encver) {
  if (encver == kJsonEncVerCompat) return TextLoad(rdb);
  if (encver == kJsonEncVerBinary) return BinaryLoad(rdb, 0);
  return nullptr;
}

void RdbSaveJson(ValkeyModuleIO* rdb, void* value) {
  auto* v = static_cast<JsonValue*>(value);
  if (JsonCompatMode) {
    TextSave(rdb, v);
  } else {
    BinarySave(rdb, v);
  }
}

// Redis retains the registered type on load. Its encoding must continue
// to match the type ID even after changing the default for new keys.
void RdbSaveAlternateJson(ValkeyModuleIO* rdb, void* value) {
  auto* v = static_cast<JsonValue*>(value);
  if (JsonCompatMode) BinarySave(rdb, v);
  else TextSave(rdb, v);
}

void AofRewriteJson(ValkeyModuleIO* aof, ValkeyModuleString* key, void* value) {
  auto* root = static_cast<JsonValue*>(value);
  auto json = JsonSerialize(root);
  ValkeyModule_EmitAOF(aof, "JSON.SET", "scb", key, "$", json.data(), json.size());
}

void FreeJson(void* value) {
  JsonValue::Destroy(static_cast<JsonValue*>(value));
}

size_t JsonMemUsage(const void* value) {
  return static_cast<const JsonValue*>(value)->MemoryUsage();
}

void DigestJson(ValkeyModuleDigest* digest, void* value) {
  DigestNode(digest, static_cast<const JsonValue*>(value), 0);
  ValkeyModule_DigestEndSequence(digest);
}

void* CopyJson2(ValkeyModuleKeyOptCtx* /*ctx*/, const void* value) {
  if (!value) return nullptr;
  return static_cast<const JsonValue*>(value)->Clone();
}

size_t FreeEffortJson2(ValkeyModuleKeyOptCtx* /*ctx*/, const void* value) {
  if (!value) return 1;
  return CountNodesBounded(static_cast<const JsonValue*>(value), kLazyFreeEffortCutoff, 0);
}

static void* DefragBridge(void* ctx, void* ptr) {
  return ValkeyModule_DefragAlloc(static_cast<ValkeyModuleDefragCtx*>(ctx), ptr);
}

int DefragJson(ValkeyModuleDefragCtx* ctx, ValkeyModuleString* /*key*/,
               void** value) {
  if (!value || !*value || !ValkeyModule_DefragAlloc) return 0;
  auto* root = static_cast<JsonValue*>(*value);
  *value = JsonValue::DefragTree(root, DefragBridge, ctx);
  return 0;
}
