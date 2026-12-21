#include "crdt_type.h"

#include <new>
#include <string>

#include "crdt_codec.h"
#include "rm_alloc.h"

namespace gemini_crdt {

RedisModuleType* CrdtModuleType = nullptr;

CrdtModuleConfig& GetCrdtConfig() {
  static auto* cfg = new CrdtModuleConfig();
  return *cfg;
}

CrdtProcessState& GetCrdtProcessState() {
  static auto* st = new CrdtProcessState();
  return *st;
}

CrdtModuleMetrics& GetCrdtMetrics() {
  static auto* metrics = new CrdtModuleMetrics();
  return *metrics;
}

namespace {

bool HasIoError(RedisModuleIO* rdb) { return RedisModule_IsIOError && RedisModule_IsIOError(rdb) != 0; }

}  // namespace

CrdtObject* NewCrdtObject(CrdtType type) {
  void* raw = RMAlloc(sizeof(CrdtObject));
  if (!raw) return nullptr;
  return new (raw) CrdtObject(type);
}

void RdbSaveCrdt(RedisModuleIO* rdb, void* value) {
  GetCrdtMetrics().rdb_saves.fetch_add(1, std::memory_order_relaxed);
  const auto* obj = static_cast<const CrdtObject*>(value);
  std::string encoded;
  EncodeState(*obj, &encoded);
  RedisModule_SaveStringBuffer(rdb, encoded.data(), encoded.size());
}

void* RdbLoadCrdt(RedisModuleIO* rdb, int encver) {
  if (encver != kCrdtRdbEncVer) return nullptr;
  size_t len = 0;
  char* buf = RedisModule_LoadStringBuffer(rdb, &len);
  if (!buf || HasIoError(rdb)) {
    if (buf) RedisModule_Free(buf);
    return nullptr;
  }
  CrdtObject* obj = NewCrdtObject(CrdtType::kNone);
  if (!obj) {
    RedisModule_Free(buf);
    return nullptr;
  }
  CrdtErr err = DecodeState(std::string_view(buf, len), obj);
  RedisModule_Free(buf);
  if (err != CrdtErr::kOk) {
    DestroyCrdtObject(obj);
    return nullptr;
  }
  GetCrdtMetrics().rdb_loads.fetch_add(1, std::memory_order_relaxed);
  return obj;
}

void AofRewriteCrdt(RedisModuleIO* aof, RedisModuleString* key, void* value) {
  GetCrdtMetrics().aof_rewrites.fetch_add(1, std::memory_order_relaxed);
  const auto* obj = static_cast<const CrdtObject*>(value);
  std::string encoded;
  EncodeState(*obj, &encoded);
  auto chunks = SplitIntoChunks(encoded, kAofChunkSize);
  long long total = static_cast<long long>(chunks.size());
  for (long long idx = 0; idx < total; ++idx) {
    const std::string& c = chunks[static_cast<size_t>(idx)];
    RedisModule_EmitAOF(aof, "CRDT.LOADCHUNK", "sllb", key, idx, total, c.data(), c.size());
  }
}

void DestroyCrdtObject(CrdtObject* obj) {
  if (!obj) return;
  obj->~CrdtObject();
  RMFree(obj);
}

void UnlinkCrdt2(RedisModuleKeyOptCtx* /*ctx*/, const void* value) {
  if (!value) return;
  const auto* obj = static_cast<const CrdtObject*>(value);
  if (obj->write_gen > 0 && obj->binding != 0) {
    GetCrdtProcessState().RememberWriteGen(obj->binding, obj->write_gen);
  }
}

void FreeCrdt(void* value) {
  if (!value) return;
  auto* obj = static_cast<CrdtObject*>(value);
  if (obj->write_gen > 0 && obj->binding != 0) {
    GetCrdtProcessState().RememberWriteGen(obj->binding, obj->write_gen);
  }
  DestroyCrdtObject(obj);
}

size_t CrdtMemUsage2(RedisModuleKeyOptCtx* /*ctx*/, const void* value, size_t /*sample_size*/) {
  if (!value) return 0;
  return static_cast<const CrdtObject*>(value)->MemoryUsage();
}

void DigestCrdt(RedisModuleDigest* md, void* value) {
  if (!value) return;
  uint8_t digest[16];
  StateDigest(*static_cast<const CrdtObject*>(value), digest);
  RedisModule_DigestAddStringBuffer(md, reinterpret_cast<const char*>(digest), sizeof(digest));
  RedisModule_DigestEndSequence(md);
}

void* CopyCrdt2(RedisModuleKeyOptCtx* /*ctx*/, const void* value) {
  if (!value) return nullptr;
  const auto* src = static_cast<const CrdtObject*>(value);
  CrdtObject* dst = NewCrdtObject(src->type);
  if (!dst) return nullptr;
  src->CloneInto(dst);
  return dst;
}

size_t FreeEffortCrdt2(RedisModuleKeyOptCtx* /*ctx*/, const void* value) {
  if (!value) return 1;
  const auto* obj = static_cast<const CrdtObject*>(value);
  size_t effort = obj->EntriesCount() + obj->tombstones.size() + obj->ctx.WriterCount() + obj->peers.size() + 1;
  if (const CounterState* c = obj->Counter()) effort += c->slots.size() + c->bases.size();
  if (const MapState* m = obj->Map()) effort += m->fields.size();
  return effort;
}

int DefragCrdt(RedisModuleDefragCtx* /*ctx*/, RedisModuleString* /*key*/, void** /*value*/) { return 0; }

}  // namespace gemini_crdt
