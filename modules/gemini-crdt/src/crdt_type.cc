#include "crdt_type.h"

#include <new>
#include <string>

#include "crdt_codec.h"
#include "gemini_alloc.h"

namespace gemini_crdt {

ValkeyModuleType* CrdtModuleType = nullptr;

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

bool HasIoError(ValkeyModuleIO* rdb) { return ValkeyModule_IsIOError && ValkeyModule_IsIOError(rdb) != 0; }

void* DefragAllocCallback(void* ctx, void* ptr) {
  if (!ValkeyModule_DefragAlloc || !ptr) return nullptr;
  return ValkeyModule_DefragAlloc(static_cast<ValkeyModuleDefragCtx*>(ctx), ptr);
}

}  // namespace

CrdtObject* NewCrdtObject(CrdtType type) {
  void* raw = RMAlloc(sizeof(CrdtObject));
  if (!raw) return nullptr;
  return new (raw) CrdtObject(type);
}

void RdbSaveCrdt(ValkeyModuleIO* rdb, void* value) {
  GetCrdtMetrics().rdb_saves.fetch_add(1, std::memory_order_relaxed);
  const auto* obj = static_cast<const CrdtObject*>(value);
  std::string encoded;
  EncodeState(*obj, &encoded);
  ValkeyModule_SaveStringBuffer(rdb, encoded.data(), encoded.size());
}

void AuxSaveCrdt2(ValkeyModuleIO* rdb, int when) {
  if (when != VALKEYMODULE_AUX_AFTER_RDB) return;
  std::vector<std::pair<uint64_t, uint64_t>> single_site;
  std::vector<std::pair<uint64_t, DeletedGenInfo>> pending;
  GetCrdtProcessState().SnapshotRememberedGens(&single_site, &pending);
  constexpr uint64_t kAuxVer = 4;
  ValkeyModule_SaveUnsigned(rdb, kAuxVer);
  ValkeyModule_SaveUnsigned(rdb, static_cast<uint64_t>(single_site.size()));
  for (const auto& [binding, wg] : single_site) {
    ValkeyModule_SaveUnsigned(rdb, binding);
    ValkeyModule_SaveUnsigned(rdb, wg);
  }
  ValkeyModule_SaveUnsigned(rdb, static_cast<uint64_t>(pending.size()));
  for (const auto& [binding, info] : pending) {
    ValkeyModule_SaveUnsigned(rdb, binding);
    ValkeyModule_SaveUnsigned(rdb, info.write_gen);
    ValkeyModule_SaveUnsigned(rdb, info.folded_gen);
    ValkeyModule_SaveUnsigned(rdb, static_cast<uint64_t>(info.required_peers.size()));
    for (const std::string& peer : info.required_peers) {
      ValkeyModule_SaveStringBuffer(rdb, peer.data(), peer.size());
    }
  }
}

int AuxLoadCrdt(ValkeyModuleIO* rdb, int encver, int when) {
  if (encver != kCrdtRdbEncVer) return VALKEYMODULE_ERR;
  if (when != VALKEYMODULE_AUX_AFTER_RDB) return VALKEYMODULE_OK;
  constexpr uint64_t kAuxVer = 4;
  uint64_t ver = ValkeyModule_LoadUnsigned(rdb);
  if (HasIoError(rdb)) return VALKEYMODULE_ERR;
  if (ver != kAuxVer) {
    if (ValkeyModule_LogIOError) {
      ValkeyModule_LogIOError(rdb, "warning", "GeminiCRDT: unsupported RDB AUX version %llu (expected %llu)",
                             static_cast<unsigned long long>(ver), static_cast<unsigned long long>(kAuxVer));
    }
    return VALKEYMODULE_ERR;
  }
  uint64_t scount = ValkeyModule_LoadUnsigned(rdb);
  if (HasIoError(rdb) || scount > CrdtProcessState::kMaxSingleSiteRemembered) return VALKEYMODULE_ERR;
  std::vector<std::pair<uint64_t, uint64_t>> single_site;
  single_site.reserve(static_cast<size_t>(std::min<uint64_t>(scount, 1024)));
  for (uint64_t i = 0; i < scount; ++i) {
    uint64_t binding = ValkeyModule_LoadUnsigned(rdb);
    uint64_t wg = ValkeyModule_LoadUnsigned(rdb);
    if (HasIoError(rdb) || wg > kMaxGeneration) return VALKEYMODULE_ERR;
    single_site.emplace_back(binding, wg);
  }
  uint64_t pcount = ValkeyModule_LoadUnsigned(rdb);
  if (HasIoError(rdb)) return VALKEYMODULE_ERR;
  std::vector<std::pair<uint64_t, DeletedGenInfo>> pending;
  pending.reserve(static_cast<size_t>(std::min<uint64_t>(pcount, 1024)));
  for (uint64_t i = 0; i < pcount; ++i) {
    uint64_t binding = ValkeyModule_LoadUnsigned(rdb);
    uint64_t wg = ValkeyModule_LoadUnsigned(rdb);
    uint64_t fg = ValkeyModule_LoadUnsigned(rdb);
    uint64_t np = ValkeyModule_LoadUnsigned(rdb);
    if (HasIoError(rdb) || wg > kMaxGeneration || fg > kMaxGeneration || np == 0 || np > kMaxSites) {
      return VALKEYMODULE_ERR;
    }
    DeletedGenInfo info;
    info.write_gen = wg;
    info.folded_gen = fg;
    for (uint64_t j = 0; j < np; ++j) {
      size_t plen = 0;
      char* buf = ValkeyModule_LoadStringBuffer(rdb, &plen);
      if (!buf || HasIoError(rdb) || !IsValidSiteName(std::string_view(buf, plen))) {
        if (buf) ValkeyModule_Free(buf);
        return VALKEYMODULE_ERR;
      }
      info.required_peers.emplace(buf, plen);
      ValkeyModule_Free(buf);
    }
    pending.emplace_back(binding, std::move(info));
  }
  GetCrdtProcessState().MergeLoadedState(single_site, &pending);
  return VALKEYMODULE_OK;
}

void* RdbLoadCrdt(ValkeyModuleIO* rdb, int encver) {
  if (encver != kCrdtRdbEncVer) return nullptr;
  size_t len = 0;
  char* buf = ValkeyModule_LoadStringBuffer(rdb, &len);
  if (!buf || HasIoError(rdb)) {
    if (buf) ValkeyModule_Free(buf);
    return nullptr;
  }
  CrdtObject* obj = NewCrdtObject(CrdtType::kNone);
  if (!obj) {
    ValkeyModule_Free(buf);
    return nullptr;
  }
  CrdtErr err = DecodeState(std::string_view(buf, len), obj);
  ValkeyModule_Free(buf);
  if (err != CrdtErr::kOk) {
    DestroyCrdtObject(obj);
    return nullptr;
  }
  // Attach any pending multi-site recovery obligation onto the loaded object (e.g. RESTORE of old DUMP).
  if (obj->binding != 0) {
    DeletedGenInfo rec;
    if (GetCrdtProcessState().RecallKeyGen(obj->binding, &rec) && rec.HasRecovery()) {
      obj->recovery.MergeFrom(rec.folded_gen, rec.required_peers);
    }
  }
  GetCrdtMetrics().rdb_loads.fetch_add(1, std::memory_order_relaxed);
  return obj;
}

void AofRewriteCrdt(ValkeyModuleIO* aof, ValkeyModuleString* key, void* value) {
  GetCrdtMetrics().aof_rewrites.fetch_add(1, std::memory_order_relaxed);
  const auto* obj = static_cast<const CrdtObject*>(value);
  std::string encoded;
  EncodeState(*obj, &encoded);
  auto chunks = SplitIntoChunks(encoded, kAofChunkSize);
  long long total = static_cast<long long>(chunks.size());
  for (long long idx = 0; idx < total; ++idx) {
    const std::string& c = chunks[static_cast<size_t>(idx)];
    ValkeyModule_EmitAOF(aof, "CRDT.LOADCHUNK", "sllb", key, idx, total, c.data(), c.size());
  }
}

void DestroyCrdtObject(CrdtObject* obj) {
  if (!obj) return;
  obj->~CrdtObject();
  RMFree(obj);
}

void RememberDeletedObj(const CrdtObject* obj) {
  if (!obj || obj->binding == 0) return;
  const std::string& site = GetCrdtConfig().site_id;
  DeletedGenInfo info;
  info.write_gen = obj->write_gen;
  info.folded_gen = obj->folded_gen;
  for (uint32_t s = 0; s < obj->tables.SiteCount(); ++s) {
    std::string_view name = obj->tables.SiteName(s);
    if (!site.empty() && name == site) continue;
    info.required_peers.emplace(name);
  }
  if (obj->recovery.Active()) {
    if (obj->recovery.required_folded_gen > info.folded_gen) info.folded_gen = obj->recovery.required_folded_gen;
    for (const RmString& peer : obj->recovery.required_peers) {
      info.required_peers.emplace(peer.data(), peer.size());
    }
  }
  if (info.Empty()) return;
  GetCrdtProcessState().RememberGen(obj->binding, info);
}

void UnlinkCrdt2(ValkeyModuleKeyOptCtx* /*ctx*/, const void* value) {
  if (!value) return;
  RememberDeletedObj(static_cast<const CrdtObject*>(value));
}

void FreeCrdt(void* value) {
  if (!value) return;
  auto* obj = static_cast<CrdtObject*>(value);
  RememberDeletedObj(obj);
  DestroyCrdtObject(obj);
}

size_t CrdtMemUsage2(ValkeyModuleKeyOptCtx* /*ctx*/, const void* value, size_t /*sample_size*/) {
  if (!value) return 0;
  return static_cast<const CrdtObject*>(value)->MemoryUsage();
}

void DigestCrdt(ValkeyModuleDigest* md, void* value) {
  if (!value) return;
  uint8_t digest[16];
  StateDigest(*static_cast<const CrdtObject*>(value), digest);
  ValkeyModule_DigestAddStringBuffer(md, reinterpret_cast<const char*>(digest), sizeof(digest));
  ValkeyModule_DigestEndSequence(md);
}

void* CopyCrdt2(ValkeyModuleKeyOptCtx* /*ctx*/, const void* value) {
  if (!value) return nullptr;
  const auto* src = static_cast<const CrdtObject*>(value);
  CrdtObject* dst = NewCrdtObject(src->type);
  if (!dst) return nullptr;
  src->CloneInto(dst);
  return dst;
}

size_t FreeEffortCrdt2(ValkeyModuleKeyOptCtx* /*ctx*/, const void* value) {
  if (!value) return 1;
  const auto* obj = static_cast<const CrdtObject*>(value);
  size_t effort = obj->EntriesCount() + obj->tombstones.size() + obj->ctx.WriterCount() + obj->peers.size() + 1;
  if (const CounterState* c = obj->Counter()) effort += c->slots.size() + c->bases.size();
  if (const MapState* m = obj->Map()) effort += m->fields.size();
  return effort;
}

int DefragCrdt(ValkeyModuleDefragCtx* ctx, ValkeyModuleString* /*key*/, void** value) {
  if (!value || !*value || !ValkeyModule_DefragAlloc) return 0;
  auto* obj = static_cast<CrdtObject*>(*value);
  if (void* np = ValkeyModule_DefragAlloc(ctx, obj)) {
    obj = static_cast<CrdtObject*>(np);
    *value = obj;
  }
  obj->Defrag(&DefragAllocCallback, ctx);
  return 0;
}

}  // namespace gemini_crdt
