#include "crdt_commands.h"

#include <algorithm>
#include <cctype>
#include <cinttypes>
#include <cstdio>
#include <cstring>
#include <functional>
#include <map>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "crdt_codec.h"
#include "crdt_object.h"
#include "crdt_type.h"
#include "rm_alloc.h"

namespace gemini_crdt {

namespace {

constexpr const char* kErrKeyBinding =
    "CRDTKEY key was created under another key name or database; only reads are allowed";
constexpr const char* kErrStale = "CRDTSTALE delta base context is not covered by this key";
constexpr const char* kErrReadonly = "READONLY You can't write against a read only replica.";
constexpr const char* kErrNoSite = "ERR CRDT site-id is not configured";
constexpr const char* kErrNotInteger = "ERR value is not an integer or out of range";
constexpr const char* kErrSyntax = "ERR syntax error";
constexpr const char* kErrLoadOnly = "ERR CRDT.LOADCHUNK is only accepted while loading";
constexpr const char* kErrChunkIndex = "ERR invalid CRDT.LOADCHUNK index/total";
constexpr const char* kErrChunkOrder = "ERR out-of-order CRDT.LOADCHUNK";

// ---------------------------------------------------------------------------
// CRDT.LOADCHUNK staging (one loading process; cleared by the Loading server event)
// ---------------------------------------------------------------------------

struct ChunkStage {
  int64_t total = 0;
  int64_t next_idx = 0;
  std::string buffer;
};

using StageKey = std::pair<int, std::string>;

std::map<StageKey, ChunkStage>& Staging() {
  static std::map<StageKey, ChunkStage> staging;
  return staging;
}

// ---------------------------------------------------------------------------
// Small helpers
// ---------------------------------------------------------------------------

std::string_view ArgView(RedisModuleString* s) {
  size_t len = 0;
  const char* ptr = RedisModule_StringPtrLen(s, &len);
  return std::string_view(ptr, len);
}

bool EqIgnoreCase(std::string_view a, std::string_view b) {
  if (a.size() != b.size()) return false;
  for (size_t i = 0; i < a.size(); ++i) {
    if (std::toupper(static_cast<unsigned char>(a[i])) != std::toupper(static_cast<unsigned char>(b[i]))) {
      return false;
    }
  }
  return true;
}

bool ParseI64(RedisModuleString* s, int64_t* out) {
  long long v = 0;
  if (RedisModule_StringToLongLong(s, &v) != REDISMODULE_OK) return false;
  *out = static_cast<int64_t>(v);
  return true;
}

// Splits a signed delta into (positive, negative) magnitudes; `negate` handles DECRBY without overflow.
void SplitDelta(int64_t d, bool negate, uint64_t* pos, uint64_t* neg) {
  uint64_t mag = d < 0 ? (uint64_t{0} - static_cast<uint64_t>(d)) : static_cast<uint64_t>(d);
  bool negative = (d < 0) != negate;
  if (d == 0) negative = false;
  *pos = negative ? 0 : mag;
  *neg = negative ? mag : 0;
}

int ReplyInt128(RedisModuleCtx* ctx, Int128 v) {
  if (FitsInt64(v)) return RedisModule_ReplyWithLongLong(ctx, static_cast<long long>(v));
  std::string s = Int128ToString(v);
  if (RedisModule_ReplyWithBigNumber) return RedisModule_ReplyWithBigNumber(ctx, s.data(), s.size());
  return RedisModule_ReplyWithStringBuffer(ctx, s.data(), s.size());
}

int ReplyMapLen(RedisModuleCtx* ctx, size_t pairs) {
  if (RedisModule_ReplyWithMap) return RedisModule_ReplyWithMap(ctx, static_cast<long>(pairs));
  return RedisModule_ReplyWithArray(ctx, static_cast<long>(pairs * 2));
}

int ReplyNull(RedisModuleCtx* ctx) {
  if (RedisModule_ReplyWithNull) return RedisModule_ReplyWithNull(ctx);
  return RedisModule_ReplyWithNullArray(ctx);
}

int ReplyWrongCrdtType(RedisModuleCtx* ctx, CrdtType key_type) {
  std::string msg = "WRONGTYPE CRDT key holds a different CRDT type (";
  msg += CrdtTypeName(key_type);
  msg += ")";
  return RedisModule_ReplyWithError(ctx, msg.c_str());
}

int ReplyCrdtErr(RedisModuleCtx* ctx, CrdtErr e, CrdtType key_type) {
  switch (e) {
    case CrdtErr::kWrongType:
      return ReplyWrongCrdtType(ctx, key_type);
    case CrdtErr::kStale:
      return RedisModule_ReplyWithError(ctx, kErrStale);
    case CrdtErr::kInvalidPayload:
      return RedisModule_ReplyWithError(ctx, "ERR invalid CRDT payload");
    case CrdtErr::kUnsupportedVersion:
      return RedisModule_ReplyWithError(ctx, "ERR unsupported CRDT encoding version");
    case CrdtErr::kCounterOverflow:
      return RedisModule_ReplyWithError(ctx, "ERR CRDT counter overflow");
    case CrdtErr::kMemberTooLong:
      return RedisModule_ReplyWithError(ctx, "ERR CRDT member or field too long");
    case CrdtErr::kValueTooLong:
      return RedisModule_ReplyWithError(ctx, "ERR CRDT value too long");
    case CrdtErr::kNotCounter:
      return RedisModule_ReplyWithError(ctx, "ERR CRDT map field is not a counter");
    case CrdtErr::kWriterLimit:
      return RedisModule_ReplyWithError(ctx, "ERR CRDT writer limit reached for this key");
    case CrdtErr::kClockExhausted:
      return RedisModule_ReplyWithError(ctx, "ERR CRDT clock exhausted");
    case CrdtErr::kOk:
      break;
  }
  return RedisModule_ReplyWithError(ctx, "ERR internal CRDT error");
}

// Valkey 9 atomic slot migration context flag (valkeymodule.h, absent from Redis 7 redismodule.h).
constexpr int kValkeyCtxFlagSlotImportClient = 1 << 25;

uint16_t KeyHashSlot(std::string_view key) {
  size_t s = key.find('{');
  if (s != std::string_view::npos) {
    size_t e = key.find('}', s + 1);
    if (e != std::string_view::npos && e > s + 1) {
      key = key.substr(s + 1, e - s - 1);
    }
  }
  uint16_t crc = 0;
  for (unsigned char c : key) {
    crc ^= static_cast<uint16_t>(c) << 8;
    for (int i = 0; i < 8; ++i) {
      crc = (crc & 0x8000u) ? static_cast<uint16_t>((crc << 1) ^ 0x1021u) : static_cast<uint16_t>(crc << 1);
    }
  }
  return static_cast<uint16_t>(crc & 0x3FFFu);
}

int Flags(RedisModuleCtx* ctx) { return RedisModule_GetContextFlags ? RedisModule_GetContextFlags(ctx) : 0; }
bool IsReplicaNode(int flags) { return (flags & REDISMODULE_CTX_FLAGS_SLAVE) != 0; }
bool FromPrimaryOrLoading(int flags) {
  return (flags & (REDISMODULE_CTX_FLAGS_REPLICATED | REDISMODULE_CTX_FLAGS_LOADING |
                   kValkeyCtxFlagSlotImportClient)) != 0;
}
// True when this command may make primary-only decisions (local events, tombstone collection).
bool ActsAsPrimary(int flags) { return !IsReplicaNode(flags) && !FromPrimaryOrLoading(flags); }

uint64_t NowMs() {
  if (RedisModule_Milliseconds) return static_cast<uint64_t>(RedisModule_Milliseconds());
  return 0;
}

uint64_t RandomWid() {
  uint64_t v = 0;
  RedisModule_GetRandomBytes(reinterpret_cast<unsigned char*>(&v), sizeof(v));
  return v;
}

struct OpenedKey {
  RedisModuleKey* key = nullptr;
  CrdtObject* obj = nullptr;  // nullptr when the key does not exist
};

// Opens a key and checks that it holds a GmCRDT--- value. Replies with WRONGTYPE and returns false otherwise.
bool OpenCrdtKey(RedisModuleCtx* ctx, RedisModuleString* name, int mode, OpenedKey* out) {
  out->key = static_cast<RedisModuleKey*>(RedisModule_OpenKey(ctx, name, mode));
  int kt = RedisModule_KeyType(out->key);
  if (kt == REDISMODULE_KEYTYPE_EMPTY) return true;
  if (kt != REDISMODULE_KEYTYPE_MODULE || RedisModule_ModuleTypeGetType(out->key) != CrdtModuleType) {
    RedisModule_ReplyWithError(ctx, REDISMODULE_ERRORMSG_WRONGTYPE);
    return false;
  }
  out->obj = static_cast<CrdtObject*>(RedisModule_ModuleTypeGetValue(out->key));
  return true;
}

bool BindingMatches(RedisModuleCtx* ctx, RedisModuleString* name, const CrdtObject* obj) {
  return obj->binding == KeyBinding(RedisModule_GetSelectedDb(ctx), ArgView(name));
}

int ReplyBindingMismatch(RedisModuleCtx* ctx) {
  GetCrdtMetrics().key_binding_rejections.fetch_add(1, std::memory_order_relaxed);
  return RedisModule_ReplyWithError(ctx, kErrKeyBinding);
}

void Notify(RedisModuleCtx* ctx, const char* event, RedisModuleString* key) {
  RedisModule_NotifyKeyspaceEvent(ctx, REDISMODULE_NOTIFY_MODULE, event, key);
}

void RecordConflicts(RedisModuleCtx* ctx, uint64_t conflicts, RedisModuleString* key) {
  if (conflicts == 0) return;
  GetCrdtMetrics().dot_conflicts.fetch_add(conflicts, std::memory_order_relaxed);
  std::string_view k = ArgView(key);
  RedisModule_Log(ctx, "warning", "GeminiCRDT: %llu dot conflict(s) while merging key '%.*s'",
                  static_cast<unsigned long long>(conflicts), static_cast<int>(k.size()), k.data());
}

std::string FormatWriter(const WriterTable& t, uint32_t w) {
  char buf[48];
  const WriterId& wid = t.Writer(w);
  std::snprintf(buf, sizeof(buf), "/g%" PRIu64 "/%016" PRIx64, wid.gen, wid.wid);
  std::string s(t.WriterSite(w));
  s += buf;
  return s;
}

// ---------------------------------------------------------------------------
// Local writes
// ---------------------------------------------------------------------------

using LocalOp = std::function<CrdtErr(CrdtObject*, const LocalEnv&, Delta*, LocalResult*)>;
using LocalReply = std::function<int(RedisModuleCtx*, const CrdtObject*, const LocalResult&)>;

size_t AutoCollect(RedisModuleCtx* ctx, RedisModuleString* key, CrdtObject* obj, const std::string& site);
size_t AutoCompact(RedisModuleCtx* ctx, RedisModuleString* key, CrdtObject* obj, const std::string& site);

void SignalModified(RedisModuleCtx* ctx, RedisModuleString* key) {
  if (RedisModule_SignalModifiedKey) RedisModule_SignalModifiedKey(ctx, key);
}

// Synchronizes a live object's RecoveryObligation with CrdtProcessState (combining any deleted-key
// cache entry and persisted active_recovery_), promotes active obligations out of the evictable
// deleted-key cache, and clears them once the object has recovered both folded_gen and all peers.
bool SyncAndCheckRecovery(CrdtObject* obj, std::string_view site, bool promote = true) {
  if (!obj || obj->binding == 0) return false;
  auto& ps = GetCrdtProcessState();
  DeletedGenInfo rec;
  if (ps.RecallKeyGen(obj->binding, &rec) && !rec.required_peers.empty()) {
    obj->recovery.MergeFrom(rec.folded_gen, rec.required_peers);
  }
  RecoveryObligation act;
  if (ps.RecallActiveRecovery(obj->binding, &act) && act.Active()) {
    obj->recovery.MergeFrom(act.required_folded_gen, act.required_peers);
  }
  if (!obj->recovery.Active()) return false;
  bool satisfied = obj->folded_gen >= obj->recovery.required_folded_gen;
  if (satisfied) {
    for (const std::string& p : obj->recovery.required_peers) {
      if (!site.empty() && p == site) continue;
      int64_t ps_idx = obj->tables.FindSite(p);
      if (ps_idx < 0 || obj->peers.find(static_cast<uint32_t>(ps_idx)) == obj->peers.end()) {
        satisfied = false;
        break;
      }
    }
  }
  if (satisfied) {
    obj->recovery.Clear();
    if (promote) ps.ClearActiveRecovery(obj->binding, obj->write_gen);
    return false;
  }
  if (promote) ps.SetActiveRecovery(obj->binding, obj->recovery);
  return true;
}

bool NeedsBaselineRecovery(CrdtObject* obj, std::string_view site) { return SyncAndCheckRecovery(obj, site); }

// Watermark protection: caps tombstone growth during partitions by folding the oldest tombstones
// into gc_floor and replicating the floor explicitly (design 5.4).
size_t CompactTombstonesToCap(RedisModuleCtx* ctx, RedisModuleString* key, CrdtObject* obj) {
  uint64_t cap = GetCrdtConfig().max_tombstones.load(std::memory_order_relaxed);
  if (cap == 0 || obj->tombstones.size() <= cap) return 0;
  CausalContext eff;
  bool changed = false;
  size_t removed = obj->CompactTombstones(static_cast<size_t>(cap), &eff, &changed);
  if (!changed) return 0;
  std::string enc;
  EncodeContext(obj->tables, eff, &enc);
  RedisModule_Replicate(ctx, "CRDT.GC", "scb", key, "FLOOR", enc.data(), enc.size());
  SignalModified(ctx, key);
  auto& m = GetCrdtMetrics();
  m.tombstones_collected.fetch_add(removed, std::memory_order_relaxed);
  m.tombstone_cap_compactions.fetch_add(1, std::memory_order_relaxed);
  Notify(ctx, "crdt.gc", key);
  return removed;
}

// Common path of every local write command (design 8.2): role, site-id, key binding, writer,
// event delta applied through Merge, replicated as CRDT.MERGE key delta.
int RunLocalWrite(RedisModuleCtx* ctx, RedisModuleString** argv, CrdtType type, bool create_if_missing,
                  const char* event, const LocalOp& op, const LocalReply& reply) {
  int flags = Flags(ctx);
  if (IsReplicaNode(flags)) return RedisModule_ReplyWithError(ctx, kErrReadonly);
  const std::string& site = GetCrdtConfig().site_id;
  if (site.empty()) return RedisModule_ReplyWithError(ctx, kErrNoSite);

  OpenedKey k;
  if (!OpenCrdtKey(ctx, argv[1], REDISMODULE_READ | REDISMODULE_WRITE, &k)) return REDISMODULE_OK;
  if (k.obj) {
    if (type != CrdtType::kNone && k.obj->type != type) return ReplyWrongCrdtType(ctx, k.obj->type);
    if (!BindingMatches(ctx, argv[1], k.obj)) return ReplyBindingMismatch(ctx);
  } else if (!create_if_missing) {
    LocalResult empty;
    return reply(ctx, nullptr, empty);
  }

  CrdtProcessState& ps = GetCrdtProcessState();
  bool created = false;
  CrdtObject* obj = k.obj;
  if (!obj) {
    obj = NewCrdtObject(type);
    if (!obj) return RedisModule_ReplyWithError(ctx, "ERR out of memory");
    obj->binding = KeyBinding(RedisModule_GetSelectedDb(ctx), ArgView(argv[1]));
    created = true;
  }

  // Promote/check any recovery obligation before writing so live unrecovered keys remain protected
  // even after > 4096 unrelated key deletions and across SAVE + restart.
  bool unrecovered = SyncAndCheckRecovery(obj, site, /*promote=*/!created);
  LocalEnv env;
  env.site = site;
  env.epoch = ps.epoch;
  env.now_ms = NowMs();
  // Always apply the monotonic write_gen floor (including evicted_write_gen_) so even a deleted key
  // first recreated via a delayed pre-fold MERGE writes above any previously folded generation.
  env.min_write_gen = ps.RecallWriteGen(obj->binding);
  env.required_folded_gen = unrecovered ? obj->recovery.required_folded_gen : 0;
  env.clock = &ps.clock;
  env.random_wid = RandomWid;

  Delta delta;
  LocalResult res;
  CrdtErr e = op(obj, env, &delta, &res);
  if (e != CrdtErr::kOk) {
    CrdtType t = obj->type;
    if (created) DestroyCrdtObject(obj);
    if (e == CrdtErr::kStale) GetCrdtMetrics().stale_base_rejections.fetch_add(1, std::memory_order_relaxed);
    if (e == CrdtErr::kWriterLimit) GetCrdtMetrics().writer_limit_rejections.fetch_add(1, std::memory_order_relaxed);
    return ReplyCrdtErr(ctx, e, t);
  }
  if (!res.has_event) {
    if (created) {
      DestroyCrdtObject(obj);
      obj = nullptr;
    }
    return reply(ctx, obj, res);
  }
  if (created) {
    RedisModule_ModuleTypeSetValue(k.key, CrdtModuleType, obj);
    if (obj->recovery.Active()) ps.SetActiveRecovery(obj->binding, obj->recovery);
  }
  SignalModified(ctx, argv[1]);
  std::string enc;
  EncodeDelta(delta, &enc);
  RedisModule_Replicate(ctx, "CRDT.MERGE", "sb", argv[1], enc.data(), enc.size());
  Notify(ctx, event, argv[1]);
  if (ActsAsPrimary(flags)) {
    CompactTombstonesToCap(ctx, argv[1], obj);
    AutoCompact(ctx, argv[1], obj, site);
  }
  auto& m = GetCrdtMetrics();
  m.local_events.fetch_add(res.events, std::memory_order_relaxed);
  if (res.new_writer) m.writers_created.fetch_add(1, std::memory_order_relaxed);
  RecordConflicts(ctx, res.merge.dot_conflicts, argv[1]);
  return reply(ctx, obj, res);
}

int ReplyCount(RedisModuleCtx* ctx, const CrdtObject*, const LocalResult& r) {
  return RedisModule_ReplyWithLongLong(ctx, r.count);
}

int ReplyValue(RedisModuleCtx* ctx, const CrdtObject*, const LocalResult& r) { return ReplyInt128(ctx, r.value); }

int ReplyOk(RedisModuleCtx* ctx, const CrdtObject*, const LocalResult&) {
  return RedisModule_ReplyWithSimpleString(ctx, "OK");
}

// Opens a key for reading and checks its CRDT type. Returns false after replying (error or nil).
bool OpenForRead(RedisModuleCtx* ctx, RedisModuleString* name, CrdtType type, OpenedKey* k) {
  if (!OpenCrdtKey(ctx, name, REDISMODULE_READ, k)) return false;
  if (k->obj && type != CrdtType::kNone && k->obj->type != type) {
    ReplyWrongCrdtType(ctx, k->obj->type);
    return false;
  }
  return true;
}

bool CheckMemberArgs(RedisModuleCtx* ctx, RedisModuleString** argv, int from, int argc, int step) {
  for (int i = from; i < argc; i += step) {
    if (ArgView(argv[i]).size() > kMaxMemberLen) {
      RedisModule_ReplyWithError(ctx, "ERR CRDT member or field too long");
      return false;
    }
  }
  return true;
}

// ---------------------------------------------------------------------------
// Counter
// ---------------------------------------------------------------------------

int CounterIncrImpl(RedisModuleCtx* ctx, RedisModuleString** argv, int argc, bool negate, const char* event) {
  RedisModule_AutoMemory(ctx);
  if (argc != 3) return RedisModule_WrongArity(ctx);
  int64_t d = 0;
  if (!ParseI64(argv[2], &d)) return RedisModule_ReplyWithError(ctx, kErrNotInteger);
  uint64_t pos = 0, neg = 0;
  SplitDelta(d, negate, &pos, &neg);
  return RunLocalWrite(
      ctx, argv, CrdtType::kCounter, true, event,
      [&](CrdtObject* o, const LocalEnv& env, Delta* delta, LocalResult* res) {
        return o->CounterIncr(env, pos, neg, delta, res);
      },
      ReplyValue);
}

int CmdCounterIncrBy(RedisModuleCtx* ctx, RedisModuleString** argv, int argc) {
  return CounterIncrImpl(ctx, argv, argc, false, "crdt.counter.incrby");
}

int CmdCounterDecrBy(RedisModuleCtx* ctx, RedisModuleString** argv, int argc) {
  return CounterIncrImpl(ctx, argv, argc, true, "crdt.counter.decrby");
}

int CmdCounterGet(RedisModuleCtx* ctx, RedisModuleString** argv, int argc) {
  RedisModule_AutoMemory(ctx);
  if (argc != 2) return RedisModule_WrongArity(ctx);
  OpenedKey k;
  if (!OpenForRead(ctx, argv[1], CrdtType::kCounter, &k)) return REDISMODULE_OK;
  if (!k.obj) return ReplyNull(ctx);
  return ReplyInt128(ctx, k.obj->CounterValue());
}

// ---------------------------------------------------------------------------
// Set
// ---------------------------------------------------------------------------

std::vector<std::string_view> ArgsFrom(RedisModuleString** argv, int from, int argc) {
  std::vector<std::string_view> v;
  for (int i = from; i < argc; ++i) v.push_back(ArgView(argv[i]));
  return v;
}

int CmdSetAdd(RedisModuleCtx* ctx, RedisModuleString** argv, int argc) {
  RedisModule_AutoMemory(ctx);
  if (argc < 3) return RedisModule_WrongArity(ctx);
  if (!CheckMemberArgs(ctx, argv, 2, argc, 1)) return REDISMODULE_OK;
  std::vector<std::string_view> members = ArgsFrom(argv, 2, argc);
  return RunLocalWrite(
      ctx, argv, CrdtType::kSet, true, "crdt.set.add",
      [&](CrdtObject* o, const LocalEnv& env, Delta* delta, LocalResult* res) {
        return o->SetAdd(env, members, delta, res);
      },
      ReplyCount);
}

int CmdSetRem(RedisModuleCtx* ctx, RedisModuleString** argv, int argc) {
  RedisModule_AutoMemory(ctx);
  if (argc < 3) return RedisModule_WrongArity(ctx);
  if (!CheckMemberArgs(ctx, argv, 2, argc, 1)) return REDISMODULE_OK;
  std::vector<std::string_view> members = ArgsFrom(argv, 2, argc);
  return RunLocalWrite(
      ctx, argv, CrdtType::kSet, false, "crdt.set.rem",
      [&](CrdtObject* o, const LocalEnv& env, Delta* delta, LocalResult* res) {
        return o->SetRem(env, members, delta, res);
      },
      ReplyCount);
}

int CmdSetMembers(RedisModuleCtx* ctx, RedisModuleString** argv, int argc) {
  RedisModule_AutoMemory(ctx);
  if (argc != 2) return RedisModule_WrongArity(ctx);
  OpenedKey k;
  if (!OpenForRead(ctx, argv[1], CrdtType::kSet, &k)) return REDISMODULE_OK;
  if (!k.obj) return RedisModule_ReplyWithArray(ctx, 0);
  const SetState* s = k.obj->Set();
  RedisModule_ReplyWithArray(ctx, static_cast<long>(s->members.size()));
  for (const auto& [member, dots] : s->members) RedisModule_ReplyWithStringBuffer(ctx, member.data(), member.size());
  return REDISMODULE_OK;
}

int CmdSetIsMember(RedisModuleCtx* ctx, RedisModuleString** argv, int argc) {
  RedisModule_AutoMemory(ctx);
  if (argc != 3) return RedisModule_WrongArity(ctx);
  OpenedKey k;
  if (!OpenForRead(ctx, argv[1], CrdtType::kSet, &k)) return REDISMODULE_OK;
  if (!k.obj) return RedisModule_ReplyWithLongLong(ctx, 0);
  return RedisModule_ReplyWithLongLong(ctx, k.obj->Set()->members.count(ArgView(argv[2])) ? 1 : 0);
}

int CmdSetCard(RedisModuleCtx* ctx, RedisModuleString** argv, int argc) {
  RedisModule_AutoMemory(ctx);
  if (argc != 2) return RedisModule_WrongArity(ctx);
  OpenedKey k;
  if (!OpenForRead(ctx, argv[1], CrdtType::kSet, &k)) return REDISMODULE_OK;
  if (!k.obj) return RedisModule_ReplyWithLongLong(ctx, 0);
  return RedisModule_ReplyWithLongLong(ctx, static_cast<long long>(k.obj->SetCard()));
}

// ---------------------------------------------------------------------------
// Registers
// ---------------------------------------------------------------------------

int RegSetImpl(RedisModuleCtx* ctx, RedisModuleString** argv, int argc, CrdtType type, const char* event) {
  RedisModule_AutoMemory(ctx);
  if (argc != 3) return RedisModule_WrongArity(ctx);
  std::string_view value = ArgView(argv[2]);
  if (value.size() > kMaxValueLen) return RedisModule_ReplyWithError(ctx, "ERR CRDT value too long");
  return RunLocalWrite(
      ctx, argv, type, true, event,
      [&](CrdtObject* o, const LocalEnv& env, Delta* delta, LocalResult* res) {
        return o->RegSet(env, value, delta, res);
      },
      ReplyOk);
}

int CmdLwwSet(RedisModuleCtx* ctx, RedisModuleString** argv, int argc) {
  return RegSetImpl(ctx, argv, argc, CrdtType::kLww, "crdt.lww.set");
}

int CmdMvRegSet(RedisModuleCtx* ctx, RedisModuleString** argv, int argc) {
  return RegSetImpl(ctx, argv, argc, CrdtType::kMvReg, "crdt.mvreg.set");
}

int CmdLwwGet(RedisModuleCtx* ctx, RedisModuleString** argv, int argc) {
  RedisModule_AutoMemory(ctx);
  if (argc != 2) return RedisModule_WrongArity(ctx);
  OpenedKey k;
  if (!OpenForRead(ctx, argv[1], CrdtType::kLww, &k)) return REDISMODULE_OK;
  std::string_view v;
  if (!k.obj || !k.obj->LwwValue(&v)) return ReplyNull(ctx);
  return RedisModule_ReplyWithStringBuffer(ctx, v.data(), v.size());
}

int CmdMvRegGet(RedisModuleCtx* ctx, RedisModuleString** argv, int argc) {
  RedisModule_AutoMemory(ctx);
  if (argc != 2) return RedisModule_WrongArity(ctx);
  OpenedKey k;
  if (!OpenForRead(ctx, argv[1], CrdtType::kMvReg, &k)) return REDISMODULE_OK;
  if (!k.obj) return RedisModule_ReplyWithArray(ctx, 0);
  std::vector<std::string_view> vals;
  k.obj->MvValues(&vals);
  RedisModule_ReplyWithArray(ctx, static_cast<long>(vals.size()));
  for (auto v : vals) RedisModule_ReplyWithStringBuffer(ctx, v.data(), v.size());
  return REDISMODULE_OK;
}

// ---------------------------------------------------------------------------
// Map
// ---------------------------------------------------------------------------

int CmdMapSet(RedisModuleCtx* ctx, RedisModuleString** argv, int argc) {
  RedisModule_AutoMemory(ctx);
  if (argc < 4 || (argc - 2) % 2 != 0) {
    return RedisModule_ReplyWithError(ctx, "ERR wrong number of arguments for 'crdt.map.set' command");
  }
  if (!CheckMemberArgs(ctx, argv, 2, argc, 2)) return REDISMODULE_OK;
  std::vector<std::pair<std::string_view, std::string_view>> fv;
  for (int i = 2; i + 1 < argc; i += 2) {
    std::string_view v = ArgView(argv[i + 1]);
    if (v.size() > kMaxValueLen) return RedisModule_ReplyWithError(ctx, "ERR CRDT value too long");
    fv.emplace_back(ArgView(argv[i]), v);
  }
  return RunLocalWrite(
      ctx, argv, CrdtType::kMap, true, "crdt.map.set",
      [&](CrdtObject* o, const LocalEnv& env, Delta* delta, LocalResult* res) {
        return o->MapSet(env, fv, delta, res);
      },
      ReplyCount);
}

int CmdMapDel(RedisModuleCtx* ctx, RedisModuleString** argv, int argc) {
  RedisModule_AutoMemory(ctx);
  if (argc < 3) return RedisModule_WrongArity(ctx);
  if (!CheckMemberArgs(ctx, argv, 2, argc, 1)) return REDISMODULE_OK;
  std::vector<std::string_view> fields = ArgsFrom(argv, 2, argc);
  return RunLocalWrite(
      ctx, argv, CrdtType::kMap, false, "crdt.map.del",
      [&](CrdtObject* o, const LocalEnv& env, Delta* delta, LocalResult* res) {
        return o->MapDel(env, fields, delta, res);
      },
      ReplyCount);
}

int CmdMapIncrBy(RedisModuleCtx* ctx, RedisModuleString** argv, int argc) {
  RedisModule_AutoMemory(ctx);
  if (argc != 4) return RedisModule_WrongArity(ctx);
  if (!CheckMemberArgs(ctx, argv, 2, 3, 1)) return REDISMODULE_OK;
  int64_t d = 0;
  if (!ParseI64(argv[3], &d)) return RedisModule_ReplyWithError(ctx, kErrNotInteger);
  uint64_t pos = 0, neg = 0;
  SplitDelta(d, false, &pos, &neg);
  std::string_view field = ArgView(argv[2]);
  return RunLocalWrite(
      ctx, argv, CrdtType::kMap, true, "crdt.map.incrby",
      [&](CrdtObject* o, const LocalEnv& env, Delta* delta, LocalResult* res) {
        return o->MapIncr(env, field, pos, neg, delta, res);
      },
      ReplyValue);
}

int CmdMapGet(RedisModuleCtx* ctx, RedisModuleString** argv, int argc) {
  RedisModule_AutoMemory(ctx);
  if (argc != 3) return RedisModule_WrongArity(ctx);
  OpenedKey k;
  if (!OpenForRead(ctx, argv[1], CrdtType::kMap, &k)) return REDISMODULE_OK;
  std::string v;
  if (!k.obj || !k.obj->MapFieldValue(ArgView(argv[2]), &v)) return ReplyNull(ctx);
  return RedisModule_ReplyWithStringBuffer(ctx, v.data(), v.size());
}

int CmdMapGetAll(RedisModuleCtx* ctx, RedisModuleString** argv, int argc) {
  RedisModule_AutoMemory(ctx);
  if (argc != 2) return RedisModule_WrongArity(ctx);
  OpenedKey k;
  if (!OpenForRead(ctx, argv[1], CrdtType::kMap, &k)) return REDISMODULE_OK;
  std::vector<std::pair<std::string_view, std::string>> all;
  if (k.obj) k.obj->MapVisible(&all);
  ReplyMapLen(ctx, all.size());
  for (const auto& [f, v] : all) {
    RedisModule_ReplyWithStringBuffer(ctx, f.data(), f.size());
    RedisModule_ReplyWithStringBuffer(ctx, v.data(), v.size());
  }
  return REDISMODULE_OK;
}

int CmdMapLen(RedisModuleCtx* ctx, RedisModuleString** argv, int argc) {
  RedisModule_AutoMemory(ctx);
  if (argc != 2) return RedisModule_WrongArity(ctx);
  OpenedKey k;
  if (!OpenForRead(ctx, argv[1], CrdtType::kMap, &k)) return REDISMODULE_OK;
  if (!k.obj) return RedisModule_ReplyWithLongLong(ctx, 0);
  return RedisModule_ReplyWithLongLong(ctx, static_cast<long long>(k.obj->MapVisibleCount()));
}

// ---------------------------------------------------------------------------
// CRDT.CLEAR
// ---------------------------------------------------------------------------

int CmdClear(RedisModuleCtx* ctx, RedisModuleString** argv, int argc) {
  RedisModule_AutoMemory(ctx);
  if (argc != 2) return RedisModule_WrongArity(ctx);
  return RunLocalWrite(
      ctx, argv, CrdtType::kNone, false, "crdt.clear",
      [&](CrdtObject* o, const LocalEnv& env, Delta* delta, LocalResult* res) { return o->Clear(env, delta, res); },
      ReplyCount);
}

// ---------------------------------------------------------------------------
// Sync commands
// ---------------------------------------------------------------------------

int CmdContext(RedisModuleCtx* ctx, RedisModuleString** argv, int argc) {
  RedisModule_AutoMemory(ctx);
  if (argc != 2) return RedisModule_WrongArity(ctx);
  OpenedKey k;
  if (!OpenForRead(ctx, argv[1], CrdtType::kNone, &k)) return REDISMODULE_OK;
  if (!k.obj) return ReplyNull(ctx);
  if (!BindingMatches(ctx, argv[1], k.obj)) return ReplyBindingMismatch(ctx);
  std::string enc;
  EncodeContext(k.obj->tables, k.obj->ctx, &enc, k.obj->write_gen, k.obj->folded_gen);
  return RedisModule_ReplyWithStringBuffer(ctx, enc.data(), enc.size());
}

int CmdDelta(RedisModuleCtx* ctx, RedisModuleString** argv, int argc) {
  RedisModule_AutoMemory(ctx);
  if (argc != 2 && argc != 4) {
    if (argc < 2) return RedisModule_WrongArity(ctx);
    return RedisModule_ReplyWithError(ctx, kErrSyntax);
  }
  ContextMsg cq;
  bool has_cq = false;
  if (argc == 4) {
    if (!EqIgnoreCase(ArgView(argv[2]), "CONTEXT")) return RedisModule_ReplyWithError(ctx, kErrSyntax);
    CrdtErr e = DecodeContext(ArgView(argv[3]), &cq);
    if (e != CrdtErr::kOk) return ReplyCrdtErr(ctx, e, CrdtType::kNone);
    has_cq = true;
  }
  OpenedKey k;
  if (!OpenForRead(ctx, argv[1], CrdtType::kNone, &k)) return REDISMODULE_OK;
  if (!k.obj) return ReplyNull(ctx);
  if (!BindingMatches(ctx, argv[1], k.obj)) return ReplyBindingMismatch(ctx);
  Delta delta;
  CrdtErr e = k.obj->ExtractDelta(has_cq ? &cq : nullptr, GetCrdtConfig().site_id, &delta);
  if (e != CrdtErr::kOk) {
    if (e == CrdtErr::kWriterLimit) GetCrdtMetrics().writer_limit_rejections.fetch_add(1, std::memory_order_relaxed);
    return ReplyCrdtErr(ctx, e, k.obj->type);
  }
  std::string enc;
  EncodeDelta(delta, &enc);
  auto& m = GetCrdtMetrics();
  m.deltas_served.fetch_add(1, std::memory_order_relaxed);
  if (delta.full) m.full_deltas_served.fetch_add(1, std::memory_order_relaxed);
  return RedisModule_ReplyWithStringBuffer(ctx, enc.data(), enc.size());
}

// Collects tombstones up to the stable point and replicates the floor explicitly (design 5.3).
size_t AutoCollect(RedisModuleCtx* ctx, RedisModuleString* key, CrdtObject* obj, const std::string& site) {
  if (obj->tombstones.empty()) return 0;
  CausalContext stable = obj->StablePoint(site);
  if (stable.Empty() || !obj->HasTombstoneIn(stable)) return 0;
  CausalContext eff;
  bool changed = false;
  size_t removed = obj->ApplyFloor(stable, &eff, &changed);
  if (!changed) return 0;
  std::string enc;
  EncodeContext(obj->tables, eff, &enc);
  RedisModule_Replicate(ctx, "CRDT.GC", "scb", key, "FLOOR", enc.data(), enc.size());
  SignalModified(ctx, key);
  GetCrdtMetrics().tombstones_collected.fetch_add(removed, std::memory_order_relaxed);
  Notify(ctx, "crdt.gc", key);
  return removed;
}

// Returns the highest folded_gen target > obj->folded_gen that is GenerationStable across all members,
// or obj->folded_gen when no generation can be folded yet. O(writers), independent of delta-gen.
uint64_t MaxStableFoldTarget(const CrdtObject* obj, std::string_view site) {
  uint64_t min_wg = obj->MinMemberWriteGen(site);
  if (min_wg < 2) return obj->folded_gen;
  uint64_t cap = std::min(min_wg - 1, kMaxGeneration - 1);
  if (cap <= obj->folded_gen) return obj->folded_gen;
  CausalContext stable = obj->StablePoint(site);
  uint64_t min_unstable_gen = UINT64_MAX;
  for (const auto& [w, list] : obj->ctx.Writers()) {
    if (list.empty()) continue;
    uint64_t wg = obj->tables.Writer(w).gen;
    if (wg > cap) continue;
    const IntervalList* sl = stable.Find(w);
    if (!sl || !CausalContext::ListIncludes(*sl, list)) {
      if (wg < min_unstable_gen) min_unstable_gen = wg;
    }
  }
  uint64_t target = cap;
  if (min_unstable_gen <= target) target = (min_unstable_gen == 0) ? 0 : (min_unstable_gen - 1);
  return target > obj->folded_gen ? target : obj->folded_gen;
}

// Drives safe Two-Phase Generation Folding (GMCD v2) automatically on primaries with known peers.
size_t AutoCompact(RedisModuleCtx* ctx, RedisModuleString* key, CrdtObject* obj, const std::string& site) {
  uint64_t thresh = GetCrdtConfig().writer_compact_threshold.load(std::memory_order_relaxed);
  if (thresh == 0 || site.empty() || !obj->HasOtherPeer(site)) return 0;
  if (NeedsBaselineRecovery(obj, site)) return 0;
  auto needs_fold = [&](bool include_next) -> bool {
    // O(1) upper-bound check avoids scanning dot stores when total writer count is below threshold.
    if (obj->ctx.WriterCount() < thresh) return false;
    size_t in_cur = obj->WritersInGen(obj->folded_gen);
    if (in_cur >= thresh) return true;
    if (include_next && obj->WritersInGen(obj->folded_gen + 1) >= thresh) return true;
    // O(writers) upper bound on writers below folded_gen before doing an O(store) reclaimable scan.
    size_t below_total = 0;
    for (const auto& [w, list] : obj->ctx.Writers()) {
      if (!list.empty() && obj->tables.Writer(w).gen < obj->folded_gen) ++below_total;
    }
    if (in_cur + below_total < thresh) return false;
    return in_cur + obj->ReclaimableWritersBelow(obj->folded_gen) >= thresh;
  };
  if (obj->write_gen == obj->folded_gen) {
    if (!needs_fold(false) || obj->folded_gen >= kMaxGeneration) return 0;
    uint64_t next_wg = obj->folded_gen + 1;
    if (obj->ApplyAdvance(next_wg)) {
      RedisModule_Replicate(ctx, "CRDT.COMPACT", "scl", key, "ADVANCE", static_cast<long long>(next_wg));
      SignalModified(ctx, key);
      Notify(ctx, "crdt.compact", key);
    }
    return 0;
  }
  if (obj->write_gen == obj->folded_gen + 1) {
    if (!needs_fold(true) || obj->folded_gen + 2 > kMaxGeneration) return 0;
    if (!obj->GenerationStable(site, obj->folded_gen + 1, obj->folded_gen)) return 0;
    uint64_t next_wg = obj->folded_gen + 2;
    if (obj->ApplyAdvance(next_wg)) {
      RedisModule_Replicate(ctx, "CRDT.COMPACT", "scl", key, "ADVANCE", static_cast<long long>(next_wg));
      SignalModified(ctx, key);
      Notify(ctx, "crdt.compact", key);
    }
    return 0;
  }
  uint64_t target_fg = MaxStableFoldTarget(obj, site);
  if (target_fg <= obj->folded_gen) return 0;
  AutoCollect(ctx, key, obj, site);
  bool fold_changed = false;
  size_t rec = obj->FoldGeneration(target_fg, &fold_changed);
  if (!fold_changed) return 0;
  RedisModule_Replicate(ctx, "CRDT.COMPACT", "scl", key, "FOLD", static_cast<long long>(target_fg));
  SignalModified(ctx, key);
  auto& m = GetCrdtMetrics();
  m.writers_reclaimed.fetch_add(rec, std::memory_order_relaxed);
  m.writer_compactions.fetch_add(1, std::memory_order_relaxed);
  Notify(ctx, "crdt.compact", key);
  return rec;
}

int CmdMerge(RedisModuleCtx* ctx, RedisModuleString** argv, int argc) {
  RedisModule_AutoMemory(ctx);
  if (argc != 3) return RedisModule_WrongArity(ctx);
  int flags = Flags(ctx);
  if (IsReplicaNode(flags) && !FromPrimaryOrLoading(flags)) return RedisModule_ReplyWithError(ctx, kErrReadonly);

  Delta delta;
  CrdtErr e = DecodeDelta(ArgView(argv[2]), &delta);
  if (e != CrdtErr::kOk) {
    if (e == CrdtErr::kInvalidPayload || e == CrdtErr::kUnsupportedVersion) {
      GetCrdtMetrics().invalid_delta_rejections.fetch_add(1, std::memory_order_relaxed);
    }
    return ReplyCrdtErr(ctx, e, CrdtType::kNone);
  }

  OpenedKey k;
  if (!OpenCrdtKey(ctx, argv[1], REDISMODULE_READ | REDISMODULE_WRITE, &k)) return REDISMODULE_OK;
  if (k.obj) {
    if (k.obj->type != delta.st.type) return ReplyWrongCrdtType(ctx, k.obj->type);
    if (!BindingMatches(ctx, argv[1], k.obj)) return ReplyBindingMismatch(ctx);
  }
  uint64_t key_binding = k.obj ? k.obj->binding : KeyBinding(RedisModule_GetSelectedDb(ctx), ArgView(argv[1]));
  auto& m = GetCrdtMetrics();
  CrdtProcessState& ps = GetCrdtProcessState();
  // Reject delayed pre-fold deltas on a locally deleted multi-site key before it has recovered the
  // remembered folded baseline (per-key lookup only so unrelated brand-new keys are never blocked).
  if (ActsAsPrimary(flags)) {
    uint64_t req_fg = 0;
    DeletedGenInfo rec;
    if (ps.RecallKeyGen(key_binding, &rec) && !rec.required_peers.empty()) req_fg = rec.folded_gen;
    RecoveryObligation act;
    if (ps.RecallActiveRecovery(key_binding, &act) && act.Active() && act.required_folded_gen > req_fg) {
      req_fg = act.required_folded_gen;
    }
    if (k.obj && k.obj->recovery.Active() && k.obj->recovery.required_folded_gen > req_fg) {
      req_fg = k.obj->recovery.required_folded_gen;
    }
    if (req_fg > 0 && (!k.obj || k.obj->folded_gen < req_fg) && delta.st.folded_gen < req_fg &&
        delta.st.write_gen <= req_fg) {
      m.stale_base_rejections.fetch_add(1, std::memory_order_relaxed);
      return RedisModule_ReplyWithError(ctx, kErrStale);
    }
  }
  bool created = false;
  CrdtObject* obj = k.obj;
  if (!obj) {
    obj = NewCrdtObject(CrdtType::kNone);
    if (!obj) return RedisModule_ReplyWithError(ctx, "ERR out of memory");
    obj->binding = key_binding;
    created = true;
  }

  MergeStats stats;
  e = obj->MergeExternal(delta, ps.epoch, &stats);
  if (e != CrdtErr::kOk) {
    CrdtType t = obj->type;
    if (created) DestroyCrdtObject(obj);
    if (e == CrdtErr::kStale) m.stale_base_rejections.fetch_add(1, std::memory_order_relaxed);
    if (e == CrdtErr::kInvalidPayload) m.invalid_delta_rejections.fetch_add(1, std::memory_order_relaxed);
    if (e == CrdtErr::kWriterLimit) m.writer_limit_rejections.fetch_add(1, std::memory_order_relaxed);
    return ReplyCrdtErr(ctx, e, t);
  }
  m.merges.fetch_add(1, std::memory_order_relaxed);
  if (ps.clock.Observe(delta.st.MaxTimestamp(), NowMs(), GetCrdtConfig().max_clock_drift_ms.load())) {
    m.clock_drift_clamps.fetch_add(1, std::memory_order_relaxed);
  }
  RecordConflicts(ctx, stats.dot_conflicts, argv[1]);

  bool changed = stats.changed;
  if (created) {
    if (!changed || (obj->ctx.Empty() && obj->folded_gen == 0 && obj->write_gen == 0)) {
      DestroyCrdtObject(obj);
      obj = nullptr;
      changed = false;
    } else {
      RedisModule_ModuleTypeSetValue(k.key, CrdtModuleType, obj);
    }
  }
  if (changed) {
    SignalModified(ctx, argv[1]);
    m.merges_changed.fetch_add(1, std::memory_order_relaxed);
    RedisModule_Replicate(ctx, "CRDT.MERGE", "ss", argv[1], argv[2]);
    if (stats.data_changed) Notify(ctx, "crdt.merge", argv[1]);
    const std::string& site = GetCrdtConfig().site_id;
    if (ActsAsPrimary(flags)) {
      SyncAndCheckRecovery(obj, site);
      if (GetCrdtConfig().auto_gc.load() && !site.empty()) {
        AutoCollect(ctx, argv[1], obj, site);
      }
      CompactTombstonesToCap(ctx, argv[1], obj);
      if (!site.empty()) AutoCompact(ctx, argv[1], obj, site);
    }
  }

  std::string enc;
  if (obj) {
    EncodeContext(obj->tables, obj->ctx, &enc, obj->write_gen, obj->folded_gen);
  } else {
    EncodeContext(WriterTable(), CausalContext(), &enc);
  }
  ReplyMapLen(ctx, 2);
  RedisModule_ReplyWithSimpleString(ctx, "changed");
  RedisModule_ReplyWithLongLong(ctx, changed ? 1 : 0);
  RedisModule_ReplyWithSimpleString(ctx, "context");
  return RedisModule_ReplyWithStringBuffer(ctx, enc.data(), enc.size());
}

int CmdGc(RedisModuleCtx* ctx, RedisModuleString** argv, int argc) {
  RedisModule_AutoMemory(ctx);
  if (argc != 2 && argc != 4) {
    if (argc < 2) return RedisModule_WrongArity(ctx);
    return RedisModule_ReplyWithError(ctx, kErrSyntax);
  }
  int flags = Flags(ctx);
  ContextMsg floor_msg;
  bool has_floor = false;
  if (argc == 4) {
    if (!EqIgnoreCase(ArgView(argv[2]), "FLOOR")) return RedisModule_ReplyWithError(ctx, kErrSyntax);
    CrdtErr e = DecodeContext(ArgView(argv[3]), &floor_msg);
    if (e != CrdtErr::kOk) return ReplyCrdtErr(ctx, e, CrdtType::kNone);
    has_floor = true;
  }
  if (has_floor) {
    if (IsReplicaNode(flags) && !FromPrimaryOrLoading(flags)) return RedisModule_ReplyWithError(ctx, kErrReadonly);
  } else {
    if (IsReplicaNode(flags)) return RedisModule_ReplyWithError(ctx, kErrReadonly);
    if (GetCrdtConfig().site_id.empty()) return RedisModule_ReplyWithError(ctx, kErrNoSite);
  }
  OpenedKey k;
  if (!OpenCrdtKey(ctx, argv[1], REDISMODULE_READ | REDISMODULE_WRITE, &k)) return REDISMODULE_OK;
  if (!k.obj) return RedisModule_ReplyWithLongLong(ctx, 0);
  if (!BindingMatches(ctx, argv[1], k.obj)) return ReplyBindingMismatch(ctx);
  CrdtObject* obj = k.obj;

  CausalContext floor;
  if (has_floor) {
    floor = obj->ToLocal(floor_msg);
  } else {
    floor = obj->StablePoint(GetCrdtConfig().site_id);
    if (!obj->HasTombstoneIn(floor)) floor.Clear();
  }
  if (floor.Empty()) return RedisModule_ReplyWithLongLong(ctx, 0);
  CausalContext eff;
  bool changed = false;
  size_t removed = obj->ApplyFloor(floor, &eff, &changed);
  if (changed) {
    std::string enc;
    EncodeContext(obj->tables, eff, &enc);
    RedisModule_Replicate(ctx, "CRDT.GC", "scb", argv[1], "FLOOR", enc.data(), enc.size());
    SignalModified(ctx, argv[1]);
    GetCrdtMetrics().tombstones_collected.fetch_add(removed, std::memory_order_relaxed);
    Notify(ctx, "crdt.gc", argv[1]);
  }
  return RedisModule_ReplyWithLongLong(ctx, static_cast<long long>(removed));
}

int ReplyCompact(RedisModuleCtx* ctx, uint64_t write_gen, uint64_t folded_gen, size_t reclaimed) {
  ReplyMapLen(ctx, 3);
  RedisModule_ReplyWithSimpleString(ctx, "write_gen");
  RedisModule_ReplyWithLongLong(ctx, static_cast<long long>(write_gen));
  RedisModule_ReplyWithSimpleString(ctx, "folded_gen");
  RedisModule_ReplyWithLongLong(ctx, static_cast<long long>(folded_gen));
  RedisModule_ReplyWithSimpleString(ctx, "writers_reclaimed");
  return RedisModule_ReplyWithLongLong(ctx, static_cast<long long>(reclaimed));
}

int CmdCompact(RedisModuleCtx* ctx, RedisModuleString** argv, int argc) {
  RedisModule_AutoMemory(ctx);
  if (argc < 2 || argc > 4) {
    if (argc < 2) return RedisModule_WrongArity(ctx);
    return RedisModule_ReplyWithError(ctx, kErrSyntax);
  }
  enum class Mode { kSafe, kForce, kAdvance, kFold };
  Mode mode = Mode::kSafe;
  uint64_t arg_gen = 0;
  if (argc == 3) {
    if (!EqIgnoreCase(ArgView(argv[2]), "FORCE")) return RedisModule_ReplyWithError(ctx, kErrSyntax);
    mode = Mode::kForce;
  } else if (argc == 4) {
    if (EqIgnoreCase(ArgView(argv[2]), "ADVANCE")) {
      mode = Mode::kAdvance;
    } else if (EqIgnoreCase(ArgView(argv[2]), "FOLD")) {
      mode = Mode::kFold;
    } else {
      return RedisModule_ReplyWithError(ctx, kErrSyntax);
    }
    int64_t g = 0;
    if (!ParseI64(argv[3], &g) || g < 0 || static_cast<uint64_t>(g) > kMaxGeneration) {
      return RedisModule_ReplyWithError(ctx, kErrNotInteger);
    }
    arg_gen = static_cast<uint64_t>(g);
  }

  int flags = Flags(ctx);
  bool replay = FromPrimaryOrLoading(flags);
  if (mode == Mode::kAdvance || mode == Mode::kFold) {
    if (IsReplicaNode(flags) && !replay) return RedisModule_ReplyWithError(ctx, kErrReadonly);
    if (!replay && GetCrdtConfig().site_id.empty()) return RedisModule_ReplyWithError(ctx, kErrNoSite);
  } else {
    if (IsReplicaNode(flags)) return RedisModule_ReplyWithError(ctx, kErrReadonly);
    if (GetCrdtConfig().site_id.empty()) return RedisModule_ReplyWithError(ctx, kErrNoSite);
  }

  OpenedKey k;
  if (!OpenCrdtKey(ctx, argv[1], REDISMODULE_READ | REDISMODULE_WRITE, &k)) return REDISMODULE_OK;
  if (!k.obj) return ReplyCompact(ctx, 0, 0, 0);
  if (!BindingMatches(ctx, argv[1], k.obj)) return ReplyBindingMismatch(ctx);
  CrdtObject* obj = k.obj;
  const std::string& site = GetCrdtConfig().site_id;
  size_t reclaimed = 0;

  if (mode == Mode::kAdvance) {
    if (!replay && arg_gen > obj->write_gen) {
      if (NeedsBaselineRecovery(obj, site)) {
        GetCrdtMetrics().stale_base_rejections.fetch_add(1, std::memory_order_relaxed);
        return RedisModule_ReplyWithError(ctx, kErrStale);
      }
      if (arg_gen > obj->folded_gen + 1) {
        if (arg_gen > obj->write_gen + 1 || !obj->GenerationStable(site, arg_gen - 1, arg_gen - 2)) {
          return RedisModule_ReplyWithError(ctx, "ERR CRDT generation is not stable across peers");
        }
      }
    }
    if (obj->ApplyAdvance(arg_gen)) {
      RedisModule_Replicate(ctx, "CRDT.COMPACT", "scl", argv[1], "ADVANCE", static_cast<long long>(arg_gen));
      SignalModified(ctx, argv[1]);
      Notify(ctx, "crdt.compact", argv[1]);
    }
    return ReplyCompact(ctx, obj->write_gen, obj->folded_gen, 0);
  }

  if (mode == Mode::kFold) {
    if (arg_gen > obj->folded_gen && (arg_gen >= kMaxGeneration || obj->write_gen < arg_gen + 1)) {
      return RedisModule_ReplyWithError(ctx, "ERR CRDT fold generation requires write_gen >= folded_gen + 1");
    }
    if (!replay && arg_gen > obj->folded_gen) {
      if (NeedsBaselineRecovery(obj, site)) {
        GetCrdtMetrics().stale_base_rejections.fetch_add(1, std::memory_order_relaxed);
        return RedisModule_ReplyWithError(ctx, kErrStale);
      }
      if (arg_gen > MaxStableFoldTarget(obj, site)) {
        return RedisModule_ReplyWithError(ctx, "ERR CRDT generation is not stable across peers");
      }
      AutoCollect(ctx, argv[1], obj, site);
    }
    bool changed = false;
    reclaimed = obj->FoldGeneration(arg_gen, &changed);
    if (changed) {
      RedisModule_Replicate(ctx, "CRDT.COMPACT", "scl", argv[1], "FOLD", static_cast<long long>(arg_gen));
      SignalModified(ctx, argv[1]);
      auto& m = GetCrdtMetrics();
      m.writers_reclaimed.fetch_add(reclaimed, std::memory_order_relaxed);
      m.writer_compactions.fetch_add(1, std::memory_order_relaxed);
      Notify(ctx, "crdt.compact", argv[1]);
    }
    return ReplyCompact(ctx, obj->write_gen, obj->folded_gen, reclaimed);
  }

  if (mode == Mode::kForce) {
    if (obj->folded_gen + 2 > kMaxGeneration) {
      return RedisModule_ReplyWithError(ctx, "ERR CRDT generation limit reached");
    }
    bool compact_changed = false;
    uint64_t next_fg = obj->folded_gen + 1;
    uint64_t need_wg = std::max(obj->write_gen, next_fg + 1);
    if (obj->ApplyAdvance(need_wg)) {
      RedisModule_Replicate(ctx, "CRDT.COMPACT", "scl", argv[1], "ADVANCE", static_cast<long long>(need_wg));
      compact_changed = true;
    }
    // Collect any tombstones in gen <= next_fg so writers with no live dots can be reclaimed.
    CausalContext force_floor;
    for (const auto& [w, list] : obj->ctx.Writers()) {
      if (!list.empty() && obj->tables.Writer(w).gen <= next_fg) force_floor.SetWriterList(w, list);
    }
    if (obj->HasTombstoneIn(force_floor)) {
      CausalContext eff;
      bool gc_changed = false;
      size_t gc_removed = obj->ApplyFloor(force_floor, &eff, &gc_changed);
      if (gc_changed) {
        std::string enc;
        EncodeContext(obj->tables, eff, &enc);
        RedisModule_Replicate(ctx, "CRDT.GC", "scb", argv[1], "FLOOR", enc.data(), enc.size());
        SignalModified(ctx, argv[1]);
        GetCrdtMetrics().tombstones_collected.fetch_add(gc_removed, std::memory_order_relaxed);
        Notify(ctx, "crdt.gc", argv[1]);
      }
    }
    bool fold_changed = false;
    reclaimed = obj->FoldGeneration(next_fg, &fold_changed);
    if (fold_changed) {
      RedisModule_Replicate(ctx, "CRDT.COMPACT", "scl", argv[1], "FOLD", static_cast<long long>(next_fg));
      auto& m = GetCrdtMetrics();
      m.writers_reclaimed.fetch_add(reclaimed, std::memory_order_relaxed);
      m.writer_compactions.fetch_add(1, std::memory_order_relaxed);
      compact_changed = true;
    }
    if (compact_changed) {
      SignalModified(ctx, argv[1]);
      Notify(ctx, "crdt.compact", argv[1]);
    }
    return ReplyCompact(ctx, obj->write_gen, obj->folded_gen, reclaimed);
  }

  // Safe mode: block until a locally deleted multi-site key recovers its baseline & peer membership.
  if (NeedsBaselineRecovery(obj, site)) {
    return ReplyCompact(ctx, obj->write_gen, obj->folded_gen, 0);
  }
  // Advance write_gen / fold as far as GenerationStable allows, without spinning idle keys.
  // Up to 3 passes handle both fresh keys (wg=0,fg=0 -> wg=2,fg=1) and recreated single-site keys
  // (wg=g,fg=0 with writers at gen=g -> catch-up fg to g-1, advance+fold to g, advance+fold to g+1).
  bool compact_changed = false;
  for (int pass = 0; pass < 3; ++pass) {
    bool has_work_cur = obj->WritersInGen(obj->folded_gen) > 0 || obj->ReclaimableWritersBelow(obj->folded_gen) > 0;
    if (obj->write_gen == obj->folded_gen) {
      if (!has_work_cur || obj->folded_gen >= kMaxGeneration) break;
      uint64_t next_wg = obj->folded_gen + 1;
      if (obj->ApplyAdvance(next_wg)) {
        RedisModule_Replicate(ctx, "CRDT.COMPACT", "scl", argv[1], "ADVANCE", static_cast<long long>(next_wg));
        compact_changed = true;
      }
    }
    if (obj->write_gen == obj->folded_gen + 1 && obj->folded_gen + 2 <= kMaxGeneration &&
        obj->GenerationStable(site, obj->folded_gen + 1, obj->folded_gen)) {
      if (!has_work_cur && obj->WritersInGen(obj->folded_gen + 1) == 0) break;
      uint64_t next_wg = obj->folded_gen + 2;
      if (obj->ApplyAdvance(next_wg)) {
        RedisModule_Replicate(ctx, "CRDT.COMPACT", "scl", argv[1], "ADVANCE", static_cast<long long>(next_wg));
        compact_changed = true;
      }
    }
    uint64_t target_fg = MaxStableFoldTarget(obj, site);
    if (target_fg <= obj->folded_gen) break;
    AutoCollect(ctx, argv[1], obj, site);
    bool fold_changed = false;
    size_t rec = obj->FoldGeneration(target_fg, &fold_changed);
    if (!fold_changed) break;
    RedisModule_Replicate(ctx, "CRDT.COMPACT", "scl", argv[1], "FOLD", static_cast<long long>(target_fg));
    auto& m = GetCrdtMetrics();
    m.writers_reclaimed.fetch_add(rec, std::memory_order_relaxed);
    m.writer_compactions.fetch_add(1, std::memory_order_relaxed);
    compact_changed = true;
    reclaimed += rec;
  }
  if (compact_changed) {
    SignalModified(ctx, argv[1]);
    Notify(ctx, "crdt.compact", argv[1]);
  }
  return ReplyCompact(ctx, obj->write_gen, obj->folded_gen, reclaimed);
}

int CmdInfo(RedisModuleCtx* ctx, RedisModuleString** argv, int argc) {
  RedisModule_AutoMemory(ctx);
  if (argc != 2) return RedisModule_WrongArity(ctx);
  OpenedKey k;
  if (!OpenForRead(ctx, argv[1], CrdtType::kNone, &k)) return REDISMODULE_OK;
  if (!k.obj) return ReplyNull(ctx);
  const CrdtObject* o = k.obj;
  bool binding_ok = BindingMatches(ctx, argv[1], o);

  std::vector<std::pair<std::string, uint64_t>> vv;
  {
    std::vector<uint32_t> ws;
    for (const auto& [w, list] : o->ctx.Writers()) ws.push_back(w);
    std::sort(ws.begin(), ws.end(), [&](uint32_t a, uint32_t b) { return o->tables.CompareWriters(a, b) < 0; });
    for (uint32_t w : ws) vv.emplace_back(FormatWriter(o->tables, w), o->ctx.MaxKnown(w));
  }
  size_t writer_count = 0;
  {
    std::vector<bool> used(o->tables.WriterCount(), false);
    for (const auto& [w, list] : o->ctx.Writers()) used[w] = true;
    for (bool b : used) writer_count += b ? 1 : 0;
  }
  size_t site_count = 0;
  {
    std::vector<bool> used(o->tables.SiteCount(), false);
    for (const auto& [w, list] : o->ctx.Writers()) used[o->tables.Writer(w).site] = true;
    for (const auto& [s, c] : o->peers) used[s] = true;
    for (bool b : used) site_count += b ? 1 : 0;
  }

  ReplyMapLen(ctx, 15);
  RedisModule_ReplyWithSimpleString(ctx, "type");
  RedisModule_ReplyWithSimpleString(ctx, CrdtTypeName(o->type));
  RedisModule_ReplyWithSimpleString(ctx, "binding");
  RedisModule_ReplyWithSimpleString(ctx, binding_ok ? "ok" : "mismatch");
  RedisModule_ReplyWithSimpleString(ctx, "sites");
  RedisModule_ReplyWithLongLong(ctx, static_cast<long long>(site_count));
  RedisModule_ReplyWithSimpleString(ctx, "writers");
  RedisModule_ReplyWithLongLong(ctx, static_cast<long long>(writer_count));
  RedisModule_ReplyWithSimpleString(ctx, "values");
  RedisModule_ReplyWithLongLong(ctx, static_cast<long long>(o->ValuesCount()));
  RedisModule_ReplyWithSimpleString(ctx, "entries");
  RedisModule_ReplyWithLongLong(ctx, static_cast<long long>(o->EntriesCount()));
  RedisModule_ReplyWithSimpleString(ctx, "tombstones");
  RedisModule_ReplyWithLongLong(ctx, static_cast<long long>(o->tombstones.size()));
  RedisModule_ReplyWithSimpleString(ctx, "context_intervals");
  RedisModule_ReplyWithLongLong(ctx, static_cast<long long>(o->ctx.IntervalCount()));
  RedisModule_ReplyWithSimpleString(ctx, "peers");
  RedisModule_ReplyWithLongLong(ctx, static_cast<long long>(o->peers.size()));
  RedisModule_ReplyWithSimpleString(ctx, "vv");
  RedisModule_ReplyWithArray(ctx, static_cast<long>(vv.size() * 2));
  for (const auto& [name, t] : vv) {
    RedisModule_ReplyWithStringBuffer(ctx, name.data(), name.size());
    RedisModule_ReplyWithLongLong(ctx, static_cast<long long>(t));
  }
  RedisModule_ReplyWithSimpleString(ctx, "gc_floor_intervals");
  RedisModule_ReplyWithLongLong(ctx, static_cast<long long>(o->gc_floor.IntervalCount()));
  RedisModule_ReplyWithSimpleString(ctx, "memory_bytes");
  RedisModule_ReplyWithLongLong(ctx, static_cast<long long>(o->MemoryUsage()));
  RedisModule_ReplyWithSimpleString(ctx, "write_gen");
  RedisModule_ReplyWithLongLong(ctx, static_cast<long long>(o->write_gen));
  RedisModule_ReplyWithSimpleString(ctx, "folded_gen");
  RedisModule_ReplyWithLongLong(ctx, static_cast<long long>(o->folded_gen));
  RedisModule_ReplyWithSimpleString(ctx, "state_digest");
  std::string digest = ConvergenceDigestHex(*o);
  return RedisModule_ReplyWithStringBuffer(ctx, digest.data(), digest.size());
}

// ---------------------------------------------------------------------------
// CRDT.LOADCHUNK (AOF rewrite output with aof-use-rdb-preamble no)
// ---------------------------------------------------------------------------

int CmdLoadChunk(RedisModuleCtx* ctx, RedisModuleString** argv, int argc) {
  RedisModule_AutoMemory(ctx);
  if (argc != 5) return RedisModule_WrongArity(ctx);
  int flags = Flags(ctx);
  bool loading = (flags & REDISMODULE_CTX_FLAGS_LOADING) != 0;
  bool replicated = (flags & REDISMODULE_CTX_FLAGS_REPLICATED) != 0;
  bool slot_import = (flags & kValkeyCtxFlagSlotImportClient) != 0;
  if (!loading && !replicated && !slot_import) return RedisModule_ReplyWithError(ctx, kErrLoadOnly);
  int64_t idx = 0, total = 0;
  if (!ParseI64(argv[2], &idx) || !ParseI64(argv[3], &total)) return RedisModule_ReplyWithError(ctx, kErrNotInteger);
  if (total < 1 || idx < 0 || idx >= total) return RedisModule_ReplyWithError(ctx, kErrChunkIndex);

  auto& staging = Staging();
  StageKey sk{RedisModule_GetSelectedDb(ctx), std::string(ArgView(argv[1]))};
  if (idx == 0) {
    ChunkStage fresh;
    fresh.total = total;
    staging[sk] = std::move(fresh);
  }
  auto it = staging.find(sk);
  if (it == staging.end() || it->second.total != total || it->second.next_idx != idx) {
    if (it != staging.end()) staging.erase(it);
    return RedisModule_ReplyWithError(ctx, kErrChunkOrder);
  }
  std::string_view chunk = ArgView(argv[4]);
  it->second.buffer.append(chunk.data(), chunk.size());
  it->second.next_idx++;
  GetCrdtMetrics().loadchunks_executed.fetch_add(1, std::memory_order_relaxed);
  if (it->second.next_idx < total) {
    // Only cascade-replicate intermediate chunks on replicas; slot imports emit the full verified
    // chunk sequence atomically on completion so aborted imports never leak replica staging or AOF.
    if (!loading && replicated) RedisModule_ReplicateVerbatim(ctx);
    return RedisModule_ReplyWithSimpleString(ctx, "OK");
  }

  std::string payload = std::move(it->second.buffer);
  staging.erase(it);
  CrdtObject* obj = NewCrdtObject(CrdtType::kNone);
  if (!obj) return RedisModule_ReplyWithError(ctx, "ERR out of memory");
  CrdtErr e = DecodeState(payload, obj);
  if (e != CrdtErr::kOk) {
    DestroyCrdtObject(obj);
    std::string_view k = ArgView(argv[1]);
    RedisModule_Log(ctx, "warning", "GeminiCRDT: CRDT.LOADCHUNK payload for key '%.*s' failed validation",
                    static_cast<int>(k.size()), k.data());
    return ReplyCrdtErr(ctx, e, CrdtType::kNone);
  }
  OpenedKey key;
  if (!OpenCrdtKey(ctx, argv[1], REDISMODULE_READ | REDISMODULE_WRITE, &key)) {
    DestroyCrdtObject(obj);
    return REDISMODULE_OK;
  }
  RedisModule_ModuleTypeSetValue(key.key, CrdtModuleType, obj);
  SignalModified(ctx, argv[1]);
  if (!loading) {
    if (slot_import) {
      auto chunks = SplitIntoChunks(payload, kAofChunkSize);
      long long nchunks = static_cast<long long>(chunks.size());
      for (long long ci = 0; ci < nchunks; ++ci) {
        const std::string& c = chunks[static_cast<size_t>(ci)];
        RedisModule_Replicate(ctx, "CRDT.LOADCHUNK", "sllb", argv[1], ci, nchunks, c.data(), c.size());
      }
    } else if (replicated) {
      RedisModule_ReplicateVerbatim(ctx);
    }
  }
  return RedisModule_ReplyWithSimpleString(ctx, "OK");
}

// ---------------------------------------------------------------------------
// Registration
// ---------------------------------------------------------------------------

struct CmdDef {
  const char* name;
  RedisModuleCmdFunc fn;
  const char* flags;
  int arity;
  bool is_write;
  bool sync;
};

int RegisterOne(RedisModuleCtx* ctx, const CmdDef& d, bool has_crdt_cat, bool has_sync_cat) {
  if (RedisModule_CreateCommand(ctx, d.name, d.fn, d.flags, 1, 1, 1) == REDISMODULE_ERR) return REDISMODULE_ERR;
  if (!RedisModule_GetCommand) return REDISMODULE_OK;
  RedisModuleCommand* cmd = RedisModule_GetCommand(ctx, d.name);
  if (!cmd) return REDISMODULE_OK;
  if (RedisModule_SetCommandInfo) {
    RedisModuleCommandInfo info = {};
    info.version = REDISMODULE_COMMAND_INFO_VERSION;
    info.arity = d.arity;
    RedisModuleCommandKeySpec spec = {};
    if (d.is_write) {
      // The server rejects INSERT combined with UPDATE (they are mutually exclusive), so commands
      // that may create the key are registered as RW UPDATE as well.
      spec.flags = REDISMODULE_CMD_KEY_RW | REDISMODULE_CMD_KEY_UPDATE;
    } else {
      spec.flags = REDISMODULE_CMD_KEY_RO | REDISMODULE_CMD_KEY_ACCESS;
    }
    spec.begin_search_type = REDISMODULE_KSPEC_BS_INDEX;
    spec.bs.index.pos = 1;
    spec.find_keys_type = REDISMODULE_KSPEC_FK_RANGE;
    spec.fk.range.lastkey = 0;
    spec.fk.range.keystep = 1;
    spec.fk.range.limit = 0;
    RedisModuleCommandKeySpec specs[2] = {spec, {}};
    info.key_specs = specs;
    if (RedisModule_SetCommandInfo(cmd, &info) != REDISMODULE_OK) {
      RedisModule_Log(ctx, "warning", "GeminiCRDT: command info rejected for %s", d.name);
    }
  }
  if (RedisModule_SetCommandACLCategories) {
    bool fast = std::strstr(d.flags, "fast") != nullptr;
    std::string cats = d.is_write ? "write" : "read";
    cats += fast ? " fast" : " slow";
    if (has_crdt_cat) cats += " crdt";
    if (d.sync && has_sync_cat) cats += " crdt-sync";
    if (RedisModule_SetCommandACLCategories(cmd, cats.c_str()) != REDISMODULE_OK) return REDISMODULE_ERR;
  }
  return REDISMODULE_OK;
}

}  // namespace

void ClearCrdtChunkStaging(int dbnum) {
  auto& staging = Staging();
  if (dbnum < 0) {
    staging.clear();
    return;
  }
  for (auto it = staging.begin(); it != staging.end();) {
    if (it->first.first == dbnum) {
      it = staging.erase(it);
    } else {
      ++it;
    }
  }
}

size_t ClearCrdtChunkStagingForSlotRanges(const std::pair<int, int>* ranges, size_t count) {
  auto& staging = Staging();
  if (staging.empty()) return 0;
  if (!ranges || count == 0) {
    size_t n = staging.size();
    staging.clear();
    return n;
  }
  size_t removed = 0;
  for (auto it = staging.begin(); it != staging.end();) {
    int slot = static_cast<int>(KeyHashSlot(it->first.second));
    bool matched = false;
    for (size_t i = 0; i < count; ++i) {
      if (slot >= ranges[i].first && slot <= ranges[i].second) {
        matched = true;
        break;
      }
    }
    if (matched) {
      it = staging.erase(it);
      ++removed;
    } else {
      ++it;
    }
  }
  return removed;
}

void SwapCrdtChunkStaging(int db1, int db2) {
  auto& staging = Staging();
  std::map<StageKey, ChunkStage> updated;
  for (auto& [k, v] : staging) {
    StageKey nk = k;
    if (nk.first == db1) {
      nk.first = db2;
    } else if (nk.first == db2) {
      nk.first = db1;
    }
    updated.emplace(std::move(nk), std::move(v));
  }
  staging = std::move(updated);
}

size_t CrdtChunkStagingKeys() { return Staging().size(); }

int RegisterCrdtCommands(RedisModuleCtx* ctx) {
  bool has_crdt_cat = RedisModule_AddACLCategory && RedisModule_AddACLCategory(ctx, "crdt") == REDISMODULE_OK;
  bool has_sync_cat =
      has_crdt_cat && RedisModule_AddACLCategory && RedisModule_AddACLCategory(ctx, "crdt-sync") == REDISMODULE_OK;

  const CmdDef defs[] = {
      {"CRDT.COUNTER.INCRBY", CmdCounterIncrBy, "write deny-oom fast", 3, true, false},
      {"CRDT.COUNTER.DECRBY", CmdCounterDecrBy, "write deny-oom fast", 3, true, false},
      {"CRDT.COUNTER.GET", CmdCounterGet, "readonly fast", 2, false, false},
      {"CRDT.SET.ADD", CmdSetAdd, "write deny-oom fast", -3, true, false},
      {"CRDT.SET.REM", CmdSetRem, "write fast", -3, true, false},
      {"CRDT.SET.MEMBERS", CmdSetMembers, "readonly", 2, false, false},
      {"CRDT.SET.ISMEMBER", CmdSetIsMember, "readonly fast", 3, false, false},
      {"CRDT.SET.CARD", CmdSetCard, "readonly fast", 2, false, false},
      {"CRDT.LWW.SET", CmdLwwSet, "write deny-oom fast", 3, true, false},
      {"CRDT.LWW.GET", CmdLwwGet, "readonly fast", 2, false, false},
      {"CRDT.MVREG.SET", CmdMvRegSet, "write deny-oom fast", 3, true, false},
      {"CRDT.MVREG.GET", CmdMvRegGet, "readonly fast", 2, false, false},
      {"CRDT.MAP.SET", CmdMapSet, "write deny-oom fast", -4, true, false},
      {"CRDT.MAP.GET", CmdMapGet, "readonly fast", 3, false, false},
      {"CRDT.MAP.GETALL", CmdMapGetAll, "readonly", 2, false, false},
      {"CRDT.MAP.DEL", CmdMapDel, "write fast", -3, true, false},
      {"CRDT.MAP.INCRBY", CmdMapIncrBy, "write deny-oom fast", 4, true, false},
      {"CRDT.MAP.LEN", CmdMapLen, "readonly fast", 2, false, false},
      {"CRDT.CLEAR", CmdClear, "write", 2, true, false},
      {"CRDT.CONTEXT", CmdContext, "readonly fast", 2, false, true},
      {"CRDT.DELTA", CmdDelta, "readonly", -2, false, true},
      {"CRDT.MERGE", CmdMerge, "write deny-oom", 3, true, true},
      {"CRDT.INFO", CmdInfo, "readonly", 2, false, false},
      {"CRDT.GC", CmdGc, "write", -2, true, true},
      {"CRDT.COMPACT", CmdCompact, "write", -2, true, true},
      {"CRDT.LOADCHUNK", CmdLoadChunk, "write deny-oom", 5, true, false},
  };
  for (const auto& d : defs) {
    if (RegisterOne(ctx, d, has_crdt_cat, has_sync_cat) != REDISMODULE_OK) {
      RedisModule_Log(ctx, "warning", "GeminiCRDT: failed to register %s", d.name);
      return REDISMODULE_ERR;
    }
  }
  return REDISMODULE_OK;
}

}  // namespace gemini_crdt
