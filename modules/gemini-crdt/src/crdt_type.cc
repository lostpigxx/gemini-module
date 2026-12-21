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

void AuxSaveCrdt2(RedisModuleIO* rdb, int when) {
  if (when != REDISMODULE_AUX_AFTER_RDB) return;
  uint64_t evicted_wg = 0;
  std::vector<std::pair<uint64_t, DeletedGenInfo>> entries;
  std::vector<std::pair<uint64_t, RecoveryObligation>> active;
  GetCrdtProcessState().SnapshotRememberedGens(&evicted_wg, &entries, &active);
  constexpr uint64_t kAuxVer = 3;
  RedisModule_SaveUnsigned(rdb, kAuxVer);
  RedisModule_SaveUnsigned(rdb, evicted_wg);
  RedisModule_SaveUnsigned(rdb, static_cast<uint64_t>(entries.size()));
  for (const auto& [binding, info] : entries) {
    RedisModule_SaveUnsigned(rdb, binding);
    RedisModule_SaveUnsigned(rdb, info.write_gen);
    RedisModule_SaveUnsigned(rdb, info.folded_gen);
    RedisModule_SaveUnsigned(rdb, static_cast<uint64_t>(info.required_peers.size()));
    for (const std::string& peer : info.required_peers) {
      RedisModule_SaveStringBuffer(rdb, peer.data(), peer.size());
    }
  }
  RedisModule_SaveUnsigned(rdb, static_cast<uint64_t>(active.size()));
  for (const auto& [binding, ob] : active) {
    RedisModule_SaveUnsigned(rdb, binding);
    RedisModule_SaveUnsigned(rdb, ob.required_folded_gen);
    RedisModule_SaveUnsigned(rdb, static_cast<uint64_t>(ob.required_peers.size()));
    for (const std::string& peer : ob.required_peers) {
      RedisModule_SaveStringBuffer(rdb, peer.data(), peer.size());
    }
  }
}

int AuxLoadCrdt(RedisModuleIO* rdb, int encver, int when) {
  if (encver != kCrdtRdbEncVer) return REDISMODULE_ERR;
  if (when != REDISMODULE_AUX_AFTER_RDB) return REDISMODULE_OK;
  uint64_t ver = RedisModule_LoadUnsigned(rdb);
  if (HasIoError(rdb) || ver < 1 || ver > 3) return REDISMODULE_ERR;
  auto& ps = GetCrdtProcessState();
  if (ver == 1) {
    // Compatibility loader for pre-release AUX v1 (saved evicted wg/fg/had_peers + per-key entries).
    uint64_t ev_wg = RedisModule_LoadUnsigned(rdb);
    uint64_t ev_fg = RedisModule_LoadUnsigned(rdb);
    uint64_t ev_hp = RedisModule_LoadUnsigned(rdb);
    uint64_t count = RedisModule_LoadUnsigned(rdb);
    if (HasIoError(rdb) || ev_wg > kMaxGeneration || ev_fg > kMaxGeneration || ev_hp > 1 ||
        count > CrdtProcessState::kMaxRememberedWriteGens) {
      return REDISMODULE_ERR;
    }
    std::vector<std::pair<uint64_t, DeletedGenInfo>> entries;
    entries.reserve(static_cast<size_t>(std::min<uint64_t>(count, 1024)));
    for (uint64_t i = 0; i < count; ++i) {
      uint64_t binding = RedisModule_LoadUnsigned(rdb);
      uint64_t wg = RedisModule_LoadUnsigned(rdb);
      uint64_t fg = RedisModule_LoadUnsigned(rdb);
      uint64_t hp = RedisModule_LoadUnsigned(rdb);
      if (HasIoError(rdb) || wg > kMaxGeneration || fg > kMaxGeneration || hp > 1) return REDISMODULE_ERR;
      entries.emplace_back(binding, DeletedGenInfo{wg, fg, {}});
    }
    ps.MergeEvictedWriteGen(ev_wg);
    for (const auto& [binding, info] : entries) ps.RememberGen(binding, info);
    return REDISMODULE_OK;
  }

  uint64_t ev_wg = RedisModule_LoadUnsigned(rdb);
  uint64_t count = RedisModule_LoadUnsigned(rdb);
  if (HasIoError(rdb) || ev_wg > kMaxGeneration || count > CrdtProcessState::kMaxRememberedWriteGens) {
    return REDISMODULE_ERR;
  }
  auto read_peers = [&](uint64_t np, std::set<std::string>* out) -> bool {
    if (np > kMaxSites) return false;
    for (uint64_t j = 0; j < np; ++j) {
      size_t plen = 0;
      char* buf = RedisModule_LoadStringBuffer(rdb, &plen);
      if (!buf || HasIoError(rdb) || !IsValidSiteName(std::string_view(buf, plen))) {
        if (buf) RedisModule_Free(buf);
        return false;
      }
      out->emplace(buf, plen);
      RedisModule_Free(buf);
    }
    return true;
  };
  std::vector<std::pair<uint64_t, DeletedGenInfo>> entries;
  entries.reserve(static_cast<size_t>(std::min<uint64_t>(count, 1024)));
  for (uint64_t i = 0; i < count; ++i) {
    uint64_t binding = RedisModule_LoadUnsigned(rdb);
    uint64_t wg = RedisModule_LoadUnsigned(rdb);
    uint64_t fg = RedisModule_LoadUnsigned(rdb);
    uint64_t np = RedisModule_LoadUnsigned(rdb);
    if (HasIoError(rdb) || wg > kMaxGeneration || fg > kMaxGeneration) return REDISMODULE_ERR;
    DeletedGenInfo info;
    info.write_gen = wg;
    info.folded_gen = fg;
    if (!read_peers(np, &info.required_peers)) return REDISMODULE_ERR;
    entries.emplace_back(binding, std::move(info));
  }
  std::vector<std::pair<uint64_t, RecoveryObligation>> active;
  if (ver >= 3) {
    constexpr uint64_t kMaxActiveRecovery = 1000000;
    uint64_t acount = RedisModule_LoadUnsigned(rdb);
    if (HasIoError(rdb) || acount > kMaxActiveRecovery) return REDISMODULE_ERR;
    active.reserve(static_cast<size_t>(std::min<uint64_t>(acount, 1024)));
    for (uint64_t i = 0; i < acount; ++i) {
      uint64_t binding = RedisModule_LoadUnsigned(rdb);
      uint64_t fg = RedisModule_LoadUnsigned(rdb);
      uint64_t np = RedisModule_LoadUnsigned(rdb);
      if (HasIoError(rdb) || fg > kMaxGeneration) return REDISMODULE_ERR;
      RecoveryObligation ob;
      ob.required_folded_gen = fg;
      if (!read_peers(np, &ob.required_peers)) return REDISMODULE_ERR;
      if (ob.Active()) active.emplace_back(binding, std::move(ob));
    }
  }
  ps.MergeEvictedWriteGen(ev_wg);
  for (const auto& [binding, info] : entries) ps.RememberGen(binding, info);
  for (const auto& [binding, ob] : active) ps.SetActiveRecovery(binding, ob);
  return REDISMODULE_OK;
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
  // If this key (e.g. RESTORE of an older DUMP snapshot) had a remembered deletion record or
  // active recovery obligation, attach it to the live object so unrelated cache evictions cannot drop it.
  if (obj->binding != 0) {
    auto& ps = GetCrdtProcessState();
    DeletedGenInfo rec;
    if (ps.RecallKeyGen(obj->binding, &rec) && !rec.required_peers.empty()) {
      obj->recovery.MergeFrom(rec.folded_gen, rec.required_peers);
    }
    RecoveryObligation act;
    if (ps.RecallActiveRecovery(obj->binding, &act) && act.Active()) {
      obj->recovery.MergeFrom(act.required_folded_gen, act.required_peers);
    }
    if (obj->recovery.Active()) ps.SetActiveRecovery(obj->binding, obj->recovery);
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

void RememberDeletedObj(const CrdtObject* obj) {
  if (!obj || obj->binding == 0) return;
  const std::string& site = GetCrdtConfig().site_id;
  auto& ps = GetCrdtProcessState();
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
    info.required_peers.insert(obj->recovery.required_peers.begin(), obj->recovery.required_peers.end());
  }
  RecoveryObligation act;
  if (ps.TakeActiveRecovery(obj->binding, &act) && act.Active()) {
    if (act.required_folded_gen > info.folded_gen) info.folded_gen = act.required_folded_gen;
    info.required_peers.insert(act.required_peers.begin(), act.required_peers.end());
  }
  if (info.Empty()) return;
  ps.RememberGen(obj->binding, info);
}

void UnlinkCrdt2(RedisModuleKeyOptCtx* /*ctx*/, const void* value) {
  if (!value) return;
  RememberDeletedObj(static_cast<const CrdtObject*>(value));
}

void FreeCrdt(void* value) {
  if (!value) return;
  auto* obj = static_cast<CrdtObject*>(value);
  RememberDeletedObj(obj);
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
