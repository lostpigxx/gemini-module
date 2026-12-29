#include "crdt_commands.h"

#include <algorithm>
#include <cinttypes>
#include <cstdio>
#include <cstring>
#include <functional>
#include <memory>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "crdt_codec.h"
#include "crdt_object.h"
#include "crdt_type.h"
#include "gemini_alloc.h"
#include "gemini_chunk_staging.h"
#include "gemini_str.h"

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
// Small helpers
// ---------------------------------------------------------------------------

using gemini::EqIgnoreCase;

std::string_view ArgView(ValkeyModuleString* s) {
  size_t len = 0;
  const char* ptr = ValkeyModule_StringPtrLen(s, &len);
  return std::string_view(ptr, len);
}

bool ParseI64(ValkeyModuleString* s, int64_t* out) {
  long long v = 0;
  if (ValkeyModule_StringToLongLong(s, &v) != VALKEYMODULE_OK) return false;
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

int ReplyInt128(ValkeyModuleCtx* ctx, Int128 v) {
  if (FitsInt64(v)) return ValkeyModule_ReplyWithLongLong(ctx, static_cast<long long>(v));
  std::string s = Int128ToString(v);
  if (ValkeyModule_ReplyWithBigNumber) return ValkeyModule_ReplyWithBigNumber(ctx, s.data(), s.size());
  return ValkeyModule_ReplyWithStringBuffer(ctx, s.data(), s.size());
}

int ReplyMapLen(ValkeyModuleCtx* ctx, size_t pairs) {
  if (ValkeyModule_ReplyWithMap) return ValkeyModule_ReplyWithMap(ctx, static_cast<long>(pairs));
  return ValkeyModule_ReplyWithArray(ctx, static_cast<long>(pairs * 2));
}

int ReplyNull(ValkeyModuleCtx* ctx) {
  if (ValkeyModule_ReplyWithNull) return ValkeyModule_ReplyWithNull(ctx);
  return ValkeyModule_ReplyWithNullArray(ctx);
}

int ReplyWrongCrdtType(ValkeyModuleCtx* ctx, CrdtType key_type) {
  std::string msg = "WRONGTYPE CRDT key holds a different CRDT type (";
  msg += CrdtTypeName(key_type);
  msg += ")";
  return ValkeyModule_ReplyWithError(ctx, msg.c_str());
}

int ReplyCrdtErr(ValkeyModuleCtx* ctx, CrdtErr e, CrdtType key_type) {
  switch (e) {
    case CrdtErr::kWrongType:
      return ReplyWrongCrdtType(ctx, key_type);
    case CrdtErr::kStale:
      return ValkeyModule_ReplyWithError(ctx, kErrStale);
    case CrdtErr::kInvalidPayload:
      return ValkeyModule_ReplyWithError(ctx, "ERR invalid CRDT payload");
    case CrdtErr::kUnsupportedVersion:
      return ValkeyModule_ReplyWithError(ctx, "ERR unsupported CRDT encoding version");
    case CrdtErr::kCounterOverflow:
      return ValkeyModule_ReplyWithError(ctx, "ERR CRDT counter overflow");
    case CrdtErr::kMemberTooLong:
      return ValkeyModule_ReplyWithError(ctx, "ERR CRDT member or field too long");
    case CrdtErr::kValueTooLong:
      return ValkeyModule_ReplyWithError(ctx, "ERR CRDT value too long");
    case CrdtErr::kNotCounter:
      return ValkeyModule_ReplyWithError(ctx, "ERR CRDT map field is not a counter");
    case CrdtErr::kWriterLimit:
      return ValkeyModule_ReplyWithError(ctx, "ERR CRDT writer limit reached for this key");
    case CrdtErr::kClockExhausted:
      return ValkeyModule_ReplyWithError(ctx, "ERR CRDT clock exhausted");
    case CrdtErr::kOk:
      break;
  }
  return ValkeyModule_ReplyWithError(ctx, "ERR internal CRDT error");
}

int Flags(ValkeyModuleCtx* ctx) { return ValkeyModule_GetContextFlags(ctx); }
bool IsReplicaNode(int flags) { return (flags & VALKEYMODULE_CTX_FLAGS_REPLICA) != 0; }
bool FromPrimaryOrLoading(int flags) {
  return (flags & (VALKEYMODULE_CTX_FLAGS_REPLICATED | VALKEYMODULE_CTX_FLAGS_LOADING |
                   VALKEYMODULE_CTX_FLAGS_SLOT_IMPORT_CLIENT)) != 0;
}
// True when this command may make primary-only decisions (local events, tombstone collection).
bool ActsAsPrimary(int flags) { return !IsReplicaNode(flags) && !FromPrimaryOrLoading(flags); }

uint64_t NowMs() { return static_cast<uint64_t>(ValkeyModule_Milliseconds()); }

uint64_t RandomWid() {
  uint64_t v = 0;
  ValkeyModule_GetRandomBytes(reinterpret_cast<unsigned char*>(&v), sizeof(v));
  return v;
}

struct OpenedKey {
  ValkeyModuleKey* key = nullptr;
  CrdtObject* obj = nullptr;  // nullptr when the key does not exist
};

// Opens a key and checks that it holds a GmCRDT--- value. Replies with WRONGTYPE and returns false otherwise.
bool OpenCrdtKey(ValkeyModuleCtx* ctx, ValkeyModuleString* name, int mode, OpenedKey* out) {
  out->key = static_cast<ValkeyModuleKey*>(ValkeyModule_OpenKey(ctx, name, mode));
  int kt = ValkeyModule_KeyType(out->key);
  if (kt == VALKEYMODULE_KEYTYPE_EMPTY) return true;
  if (kt != VALKEYMODULE_KEYTYPE_MODULE || ValkeyModule_ModuleTypeGetType(out->key) != CrdtModuleType) {
    ValkeyModule_ReplyWithError(ctx, VALKEYMODULE_ERRORMSG_WRONGTYPE);
    return false;
  }
  out->obj = static_cast<CrdtObject*>(ValkeyModule_ModuleTypeGetValue(out->key));
  return true;
}

bool BindingMatches(ValkeyModuleCtx* ctx, ValkeyModuleString* name, const CrdtObject* obj) {
  return obj->binding == KeyBinding(ValkeyModule_GetSelectedDb(ctx), ArgView(name));
}

int ReplyBindingMismatch(ValkeyModuleCtx* ctx) {
  GetCrdtMetrics().key_binding_rejections.fetch_add(1, std::memory_order_relaxed);
  return ValkeyModule_ReplyWithError(ctx, kErrKeyBinding);
}

void Notify(ValkeyModuleCtx* ctx, const char* event, ValkeyModuleString* key) {
  ValkeyModule_NotifyKeyspaceEvent(ctx, VALKEYMODULE_NOTIFY_MODULE, event, key);
}

void RecordConflicts(ValkeyModuleCtx* ctx, uint64_t conflicts, ValkeyModuleString* key) {
  if (conflicts == 0) return;
  GetCrdtMetrics().dot_conflicts.fetch_add(conflicts, std::memory_order_relaxed);
  std::string_view k = ArgView(key);
  ValkeyModule_Log(ctx, "warning", "GeminiCRDT: %llu dot conflict(s) while merging key '%.*s'",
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
using LocalReply = std::function<int(ValkeyModuleCtx*, const CrdtObject*, const LocalResult&)>;

size_t AutoCollect(ValkeyModuleCtx* ctx, ValkeyModuleString* key, CrdtObject* obj, const std::string& site);
size_t AutoCompact(ValkeyModuleCtx* ctx, ValkeyModuleString* key, CrdtObject* obj, const std::string& site);

void SignalModified(ValkeyModuleCtx* ctx, ValkeyModuleString* key) {
  if (ValkeyModule_SignalModifiedKey) ValkeyModule_SignalModifiedKey(ctx, key);
}

// Synchronizes a live object's RecoveryObligation with CrdtProcessState::pending_recovery_
// (which is never evicted by unrelated deletions), and clears it once the object has genuinely
// recovered both folded_gen and every required peer site. Safe to call on primaries, replicas,
// and AOF/slot-import replay alike.
bool SyncAndCheckRecovery(CrdtObject* obj, std::string_view site, bool persist = true) {
  if (!obj || obj->binding == 0) return false;
  auto& ps = GetCrdtProcessState();
  DeletedGenInfo rec;
  if (ps.RecallKeyGen(obj->binding, &rec) && rec.HasRecovery()) {
    obj->recovery.MergeFrom(rec.folded_gen, rec.required_peers);
  }
  if (!obj->recovery.Active()) return false;
  bool satisfied = obj->folded_gen >= obj->recovery.required_folded_gen;
  if (satisfied) {
    for (const RmString& p : obj->recovery.required_peers) {
      if (!site.empty() && p.View() == site) continue;
      int64_t ps_idx = obj->tables.FindSite(p.View());
      if (ps_idx < 0 || obj->peers.find(static_cast<uint32_t>(ps_idx)) == obj->peers.end()) {
        satisfied = false;
        break;
      }
    }
  }
  if (satisfied) {
    obj->recovery.Clear();
    if (persist) ps.ClearPendingRecovery(obj->binding, obj->write_gen);
    return false;
  }
  if (persist) ps.SetPendingRecovery(obj->binding, obj->write_gen, obj->recovery);
  return true;
}

bool NeedsBaselineRecovery(CrdtObject* obj, std::string_view site) { return SyncAndCheckRecovery(obj, site); }

// Watermark protection: caps tombstone growth during partitions by folding the oldest tombstones
// into gc_floor and replicating the floor explicitly (design 5.4).
size_t CompactTombstonesToCap(ValkeyModuleCtx* ctx, ValkeyModuleString* key, CrdtObject* obj) {
  uint64_t cap = GetCrdtConfig().max_tombstones.load(std::memory_order_relaxed);
  if (cap == 0 || obj->tombstones.size() <= cap) return 0;
  CausalContext eff;
  bool changed = false;
  size_t removed = obj->CompactTombstones(static_cast<size_t>(cap), &eff, &changed);
  if (!changed) return 0;
  std::string enc;
  EncodeContext(obj->tables, eff, &enc);
  ValkeyModule_Replicate(ctx, "CRDT.GC", "scb", key, "FLOOR", enc.data(), enc.size());
  SignalModified(ctx, key);
  auto& m = GetCrdtMetrics();
  m.tombstones_collected.fetch_add(removed, std::memory_order_relaxed);
  m.tombstone_cap_compactions.fetch_add(1, std::memory_order_relaxed);
  Notify(ctx, "crdt.gc", key);
  return removed;
}

// Common path of every local write command (design 8.2): role, site-id, key binding, writer,
// event delta applied through Merge, replicated as CRDT.MERGE key delta.
int RunLocalWrite(ValkeyModuleCtx* ctx, ValkeyModuleString** argv, CrdtType type, bool create_if_missing,
                  const char* event, const LocalOp& op, const LocalReply& reply) {
  int flags = Flags(ctx);
  if (IsReplicaNode(flags)) return ValkeyModule_ReplyWithError(ctx, kErrReadonly);
  const std::string& site = GetCrdtConfig().site_id;
  if (site.empty()) return ValkeyModule_ReplyWithError(ctx, kErrNoSite);

  OpenedKey k;
  if (!OpenCrdtKey(ctx, argv[1], VALKEYMODULE_READ | VALKEYMODULE_WRITE, &k)) return VALKEYMODULE_OK;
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
    if (!obj) return ValkeyModule_ReplyWithError(ctx, "ERR out of memory");
    obj->binding = KeyBinding(ValkeyModule_GetSelectedDb(ctx), ArgView(argv[1]));
    created = true;
  }

  // Sync any pending recovery obligation for this key before writing.
  bool unrecovered = SyncAndCheckRecovery(obj, site, /*persist=*/!created);
  LocalEnv env;
  env.site = site;
  env.epoch = ps.epoch;
  env.now_ms = NowMs();
  // Strictly per-key write_gen floor (never leaks onto unrelated live keys).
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
    ValkeyModule_ModuleTypeSetValue(k.key, CrdtModuleType, obj);
    if (obj->recovery.Active()) ps.SetPendingRecovery(obj->binding, obj->write_gen, obj->recovery);
  }
  SignalModified(ctx, argv[1]);
  std::string enc;
  EncodeDelta(delta, &enc);
  ValkeyModule_Replicate(ctx, "CRDT.MERGE", "sb", argv[1], enc.data(), enc.size());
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

int ReplyCount(ValkeyModuleCtx* ctx, const CrdtObject*, const LocalResult& r) {
  return ValkeyModule_ReplyWithLongLong(ctx, r.count);
}

int ReplyValue(ValkeyModuleCtx* ctx, const CrdtObject*, const LocalResult& r) { return ReplyInt128(ctx, r.value); }

int ReplyOk(ValkeyModuleCtx* ctx, const CrdtObject*, const LocalResult&) {
  return ValkeyModule_ReplyWithSimpleString(ctx, "OK");
}

// Opens a key for reading and checks its CRDT type. Returns false after replying (error or nil).
bool OpenForRead(ValkeyModuleCtx* ctx, ValkeyModuleString* name, CrdtType type, OpenedKey* k) {
  if (!OpenCrdtKey(ctx, name, VALKEYMODULE_READ, k)) return false;
  if (k->obj && type != CrdtType::kNone && k->obj->type != type) {
    ReplyWrongCrdtType(ctx, k->obj->type);
    return false;
  }
  return true;
}

bool CheckMemberArgs(ValkeyModuleCtx* ctx, ValkeyModuleString** argv, int from, int argc, int step) {
  for (int i = from; i < argc; i += step) {
    if (ArgView(argv[i]).size() > kMaxMemberLen) {
      ValkeyModule_ReplyWithError(ctx, "ERR CRDT member or field too long");
      return false;
    }
  }
  return true;
}

// ---------------------------------------------------------------------------
// Counter
// ---------------------------------------------------------------------------

int CounterIncrImpl(ValkeyModuleCtx* ctx, ValkeyModuleString** argv, int argc, bool negate, const char* event) {
  ValkeyModule_AutoMemory(ctx);
  if (argc != 3) return ValkeyModule_WrongArity(ctx);
  int64_t d = 0;
  if (!ParseI64(argv[2], &d)) return ValkeyModule_ReplyWithError(ctx, kErrNotInteger);
  uint64_t pos = 0, neg = 0;
  SplitDelta(d, negate, &pos, &neg);
  return RunLocalWrite(
      ctx, argv, CrdtType::kCounter, true, event,
      [&](CrdtObject* o, const LocalEnv& env, Delta* delta, LocalResult* res) {
        return o->CounterIncr(env, pos, neg, delta, res);
      },
      ReplyValue);
}

int CmdCounterIncrBy(ValkeyModuleCtx* ctx, ValkeyModuleString** argv, int argc) {
  return CounterIncrImpl(ctx, argv, argc, false, "crdt.counter.incrby");
}

int CmdCounterDecrBy(ValkeyModuleCtx* ctx, ValkeyModuleString** argv, int argc) {
  return CounterIncrImpl(ctx, argv, argc, true, "crdt.counter.decrby");
}

int CmdCounterGet(ValkeyModuleCtx* ctx, ValkeyModuleString** argv, int argc) {
  ValkeyModule_AutoMemory(ctx);
  if (argc != 2) return ValkeyModule_WrongArity(ctx);
  OpenedKey k;
  if (!OpenForRead(ctx, argv[1], CrdtType::kCounter, &k)) return VALKEYMODULE_OK;
  if (!k.obj) return ReplyNull(ctx);
  return ReplyInt128(ctx, k.obj->CounterValue());
}

// ---------------------------------------------------------------------------
// Set
// ---------------------------------------------------------------------------

std::vector<std::string_view> ArgsFrom(ValkeyModuleString** argv, int from, int argc) {
  std::vector<std::string_view> v;
  for (int i = from; i < argc; ++i) v.push_back(ArgView(argv[i]));
  return v;
}

int CmdSetAdd(ValkeyModuleCtx* ctx, ValkeyModuleString** argv, int argc) {
  ValkeyModule_AutoMemory(ctx);
  if (argc < 3) return ValkeyModule_WrongArity(ctx);
  if (!CheckMemberArgs(ctx, argv, 2, argc, 1)) return VALKEYMODULE_OK;
  std::vector<std::string_view> members = ArgsFrom(argv, 2, argc);
  return RunLocalWrite(
      ctx, argv, CrdtType::kSet, true, "crdt.set.add",
      [&](CrdtObject* o, const LocalEnv& env, Delta* delta, LocalResult* res) {
        return o->SetAdd(env, members, delta, res);
      },
      ReplyCount);
}

int CmdSetRem(ValkeyModuleCtx* ctx, ValkeyModuleString** argv, int argc) {
  ValkeyModule_AutoMemory(ctx);
  if (argc < 3) return ValkeyModule_WrongArity(ctx);
  if (!CheckMemberArgs(ctx, argv, 2, argc, 1)) return VALKEYMODULE_OK;
  std::vector<std::string_view> members = ArgsFrom(argv, 2, argc);
  return RunLocalWrite(
      ctx, argv, CrdtType::kSet, false, "crdt.set.rem",
      [&](CrdtObject* o, const LocalEnv& env, Delta* delta, LocalResult* res) {
        return o->SetRem(env, members, delta, res);
      },
      ReplyCount);
}

int CmdSetMembers(ValkeyModuleCtx* ctx, ValkeyModuleString** argv, int argc) {
  ValkeyModule_AutoMemory(ctx);
  if (argc != 2) return ValkeyModule_WrongArity(ctx);
  OpenedKey k;
  if (!OpenForRead(ctx, argv[1], CrdtType::kSet, &k)) return VALKEYMODULE_OK;
  if (!k.obj) return ValkeyModule_ReplyWithArray(ctx, 0);
  const SetState* s = k.obj->Set();
  ValkeyModule_ReplyWithArray(ctx, static_cast<long>(s->members.size()));
  for (const auto& [member, dots] : s->members) ValkeyModule_ReplyWithStringBuffer(ctx, member.data(), member.size());
  return VALKEYMODULE_OK;
}

int CmdSetIsMember(ValkeyModuleCtx* ctx, ValkeyModuleString** argv, int argc) {
  ValkeyModule_AutoMemory(ctx);
  if (argc != 3) return ValkeyModule_WrongArity(ctx);
  OpenedKey k;
  if (!OpenForRead(ctx, argv[1], CrdtType::kSet, &k)) return VALKEYMODULE_OK;
  if (!k.obj) return ValkeyModule_ReplyWithLongLong(ctx, 0);
  return ValkeyModule_ReplyWithLongLong(ctx, k.obj->Set()->members.count(ArgView(argv[2])) ? 1 : 0);
}

int CmdSetCard(ValkeyModuleCtx* ctx, ValkeyModuleString** argv, int argc) {
  ValkeyModule_AutoMemory(ctx);
  if (argc != 2) return ValkeyModule_WrongArity(ctx);
  OpenedKey k;
  if (!OpenForRead(ctx, argv[1], CrdtType::kSet, &k)) return VALKEYMODULE_OK;
  if (!k.obj) return ValkeyModule_ReplyWithLongLong(ctx, 0);
  return ValkeyModule_ReplyWithLongLong(ctx, static_cast<long long>(k.obj->SetCard()));
}

// ---------------------------------------------------------------------------
// Registers
// ---------------------------------------------------------------------------

int RegSetImpl(ValkeyModuleCtx* ctx, ValkeyModuleString** argv, int argc, CrdtType type, const char* event) {
  ValkeyModule_AutoMemory(ctx);
  if (argc != 3) return ValkeyModule_WrongArity(ctx);
  std::string_view value = ArgView(argv[2]);
  if (value.size() > kMaxValueLen) return ValkeyModule_ReplyWithError(ctx, "ERR CRDT value too long");
  return RunLocalWrite(
      ctx, argv, type, true, event,
      [&](CrdtObject* o, const LocalEnv& env, Delta* delta, LocalResult* res) {
        return o->RegSet(env, value, delta, res);
      },
      ReplyOk);
}

int CmdLwwSet(ValkeyModuleCtx* ctx, ValkeyModuleString** argv, int argc) {
  return RegSetImpl(ctx, argv, argc, CrdtType::kLww, "crdt.lww.set");
}

int CmdMvRegSet(ValkeyModuleCtx* ctx, ValkeyModuleString** argv, int argc) {
  return RegSetImpl(ctx, argv, argc, CrdtType::kMvReg, "crdt.mvreg.set");
}

int CmdLwwGet(ValkeyModuleCtx* ctx, ValkeyModuleString** argv, int argc) {
  ValkeyModule_AutoMemory(ctx);
  if (argc != 2) return ValkeyModule_WrongArity(ctx);
  OpenedKey k;
  if (!OpenForRead(ctx, argv[1], CrdtType::kLww, &k)) return VALKEYMODULE_OK;
  std::string_view v;
  if (!k.obj || !k.obj->LwwValue(&v)) return ReplyNull(ctx);
  return ValkeyModule_ReplyWithStringBuffer(ctx, v.data(), v.size());
}

int CmdMvRegGet(ValkeyModuleCtx* ctx, ValkeyModuleString** argv, int argc) {
  ValkeyModule_AutoMemory(ctx);
  if (argc != 2) return ValkeyModule_WrongArity(ctx);
  OpenedKey k;
  if (!OpenForRead(ctx, argv[1], CrdtType::kMvReg, &k)) return VALKEYMODULE_OK;
  if (!k.obj) return ValkeyModule_ReplyWithArray(ctx, 0);
  std::vector<std::string_view> vals;
  k.obj->MvValues(&vals);
  ValkeyModule_ReplyWithArray(ctx, static_cast<long>(vals.size()));
  for (auto v : vals) ValkeyModule_ReplyWithStringBuffer(ctx, v.data(), v.size());
  return VALKEYMODULE_OK;
}

// ---------------------------------------------------------------------------
// Map
// ---------------------------------------------------------------------------

int CmdMapSet(ValkeyModuleCtx* ctx, ValkeyModuleString** argv, int argc) {
  ValkeyModule_AutoMemory(ctx);
  if (argc < 4 || (argc - 2) % 2 != 0) {
    return ValkeyModule_ReplyWithError(ctx, "ERR wrong number of arguments for 'crdt.map.set' command");
  }
  if (!CheckMemberArgs(ctx, argv, 2, argc, 2)) return VALKEYMODULE_OK;
  std::vector<std::pair<std::string_view, std::string_view>> fv;
  for (int i = 2; i + 1 < argc; i += 2) {
    std::string_view v = ArgView(argv[i + 1]);
    if (v.size() > kMaxValueLen) return ValkeyModule_ReplyWithError(ctx, "ERR CRDT value too long");
    fv.emplace_back(ArgView(argv[i]), v);
  }
  return RunLocalWrite(
      ctx, argv, CrdtType::kMap, true, "crdt.map.set",
      [&](CrdtObject* o, const LocalEnv& env, Delta* delta, LocalResult* res) {
        return o->MapSet(env, fv, delta, res);
      },
      ReplyCount);
}

int CmdMapDel(ValkeyModuleCtx* ctx, ValkeyModuleString** argv, int argc) {
  ValkeyModule_AutoMemory(ctx);
  if (argc < 3) return ValkeyModule_WrongArity(ctx);
  if (!CheckMemberArgs(ctx, argv, 2, argc, 1)) return VALKEYMODULE_OK;
  std::vector<std::string_view> fields = ArgsFrom(argv, 2, argc);
  return RunLocalWrite(
      ctx, argv, CrdtType::kMap, false, "crdt.map.del",
      [&](CrdtObject* o, const LocalEnv& env, Delta* delta, LocalResult* res) {
        return o->MapDel(env, fields, delta, res);
      },
      ReplyCount);
}

int CmdMapIncrBy(ValkeyModuleCtx* ctx, ValkeyModuleString** argv, int argc) {
  ValkeyModule_AutoMemory(ctx);
  if (argc != 4) return ValkeyModule_WrongArity(ctx);
  if (!CheckMemberArgs(ctx, argv, 2, 3, 1)) return VALKEYMODULE_OK;
  int64_t d = 0;
  if (!ParseI64(argv[3], &d)) return ValkeyModule_ReplyWithError(ctx, kErrNotInteger);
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

int CmdMapGet(ValkeyModuleCtx* ctx, ValkeyModuleString** argv, int argc) {
  ValkeyModule_AutoMemory(ctx);
  if (argc != 3) return ValkeyModule_WrongArity(ctx);
  OpenedKey k;
  if (!OpenForRead(ctx, argv[1], CrdtType::kMap, &k)) return VALKEYMODULE_OK;
  std::string v;
  if (!k.obj || !k.obj->MapFieldValue(ArgView(argv[2]), &v)) return ReplyNull(ctx);
  return ValkeyModule_ReplyWithStringBuffer(ctx, v.data(), v.size());
}

int CmdMapGetAll(ValkeyModuleCtx* ctx, ValkeyModuleString** argv, int argc) {
  ValkeyModule_AutoMemory(ctx);
  if (argc != 2) return ValkeyModule_WrongArity(ctx);
  OpenedKey k;
  if (!OpenForRead(ctx, argv[1], CrdtType::kMap, &k)) return VALKEYMODULE_OK;
  std::vector<std::pair<std::string_view, std::string>> all;
  if (k.obj) k.obj->MapVisible(&all);
  ReplyMapLen(ctx, all.size());
  for (const auto& [f, v] : all) {
    ValkeyModule_ReplyWithStringBuffer(ctx, f.data(), f.size());
    ValkeyModule_ReplyWithStringBuffer(ctx, v.data(), v.size());
  }
  return VALKEYMODULE_OK;
}

int CmdMapLen(ValkeyModuleCtx* ctx, ValkeyModuleString** argv, int argc) {
  ValkeyModule_AutoMemory(ctx);
  if (argc != 2) return ValkeyModule_WrongArity(ctx);
  OpenedKey k;
  if (!OpenForRead(ctx, argv[1], CrdtType::kMap, &k)) return VALKEYMODULE_OK;
  if (!k.obj) return ValkeyModule_ReplyWithLongLong(ctx, 0);
  return ValkeyModule_ReplyWithLongLong(ctx, static_cast<long long>(k.obj->MapVisibleCount()));
}

// ---------------------------------------------------------------------------
// CRDT.CLEAR
// ---------------------------------------------------------------------------

int CmdClear(ValkeyModuleCtx* ctx, ValkeyModuleString** argv, int argc) {
  ValkeyModule_AutoMemory(ctx);
  if (argc != 2) return ValkeyModule_WrongArity(ctx);
  return RunLocalWrite(
      ctx, argv, CrdtType::kNone, false, "crdt.clear",
      [&](CrdtObject* o, const LocalEnv& env, Delta* delta, LocalResult* res) { return o->Clear(env, delta, res); },
      ReplyCount);
}

// ---------------------------------------------------------------------------
// Sync commands
// ---------------------------------------------------------------------------

int CmdContext(ValkeyModuleCtx* ctx, ValkeyModuleString** argv, int argc) {
  ValkeyModule_AutoMemory(ctx);
  if (argc != 2) return ValkeyModule_WrongArity(ctx);
  OpenedKey k;
  if (!OpenForRead(ctx, argv[1], CrdtType::kNone, &k)) return VALKEYMODULE_OK;
  if (!k.obj) return ReplyNull(ctx);
  if (!BindingMatches(ctx, argv[1], k.obj)) return ReplyBindingMismatch(ctx);
  std::string enc;
  EncodeContext(k.obj->tables, k.obj->ctx, &enc, k.obj->write_gen, k.obj->folded_gen);
  return ValkeyModule_ReplyWithStringBuffer(ctx, enc.data(), enc.size());
}

int CmdDelta(ValkeyModuleCtx* ctx, ValkeyModuleString** argv, int argc) {
  ValkeyModule_AutoMemory(ctx);
  if (argc != 2 && argc != 4) {
    if (argc < 2) return ValkeyModule_WrongArity(ctx);
    return ValkeyModule_ReplyWithError(ctx, kErrSyntax);
  }
  ContextMsg cq;
  bool has_cq = false;
  if (argc == 4) {
    if (!EqIgnoreCase(ArgView(argv[2]), "CONTEXT")) return ValkeyModule_ReplyWithError(ctx, kErrSyntax);
    CrdtErr e = DecodeContext(ArgView(argv[3]), &cq);
    if (e != CrdtErr::kOk) return ReplyCrdtErr(ctx, e, CrdtType::kNone);
    has_cq = true;
  }
  OpenedKey k;
  if (!OpenForRead(ctx, argv[1], CrdtType::kNone, &k)) return VALKEYMODULE_OK;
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
  return ValkeyModule_ReplyWithStringBuffer(ctx, enc.data(), enc.size());
}

// Collects tombstones up to the stable point and replicates the floor explicitly (design 5.3).
size_t AutoCollect(ValkeyModuleCtx* ctx, ValkeyModuleString* key, CrdtObject* obj, const std::string& site) {
  if (obj->tombstones.empty()) return 0;
  CausalContext stable = obj->StablePoint(site);
  if (stable.Empty() || !obj->HasTombstoneIn(stable)) return 0;
  CausalContext eff;
  bool changed = false;
  size_t removed = obj->ApplyFloor(stable, &eff, &changed);
  if (!changed) return 0;
  std::string enc;
  EncodeContext(obj->tables, eff, &enc);
  ValkeyModule_Replicate(ctx, "CRDT.GC", "scb", key, "FLOOR", enc.data(), enc.size());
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
size_t AutoCompact(ValkeyModuleCtx* ctx, ValkeyModuleString* key, CrdtObject* obj, const std::string& site) {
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
      ValkeyModule_Replicate(ctx, "CRDT.COMPACT", "scl", key, "ADVANCE", static_cast<long long>(next_wg));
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
      ValkeyModule_Replicate(ctx, "CRDT.COMPACT", "scl", key, "ADVANCE", static_cast<long long>(next_wg));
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
  ValkeyModule_Replicate(ctx, "CRDT.COMPACT", "scl", key, "FOLD", static_cast<long long>(target_fg));
  SignalModified(ctx, key);
  auto& m = GetCrdtMetrics();
  m.writers_reclaimed.fetch_add(rec, std::memory_order_relaxed);
  m.writer_compactions.fetch_add(1, std::memory_order_relaxed);
  Notify(ctx, "crdt.compact", key);
  return rec;
}

int RejectMerge(ValkeyModuleCtx* ctx, CrdtErr error, CrdtType type) {
  auto& m = GetCrdtMetrics();
  if (error == CrdtErr::kStale) m.stale_base_rejections.fetch_add(1, std::memory_order_relaxed);
  if (error == CrdtErr::kInvalidPayload || error == CrdtErr::kUnsupportedVersion) {
    m.invalid_delta_rejections.fetch_add(1, std::memory_order_relaxed);
  }
  if (error == CrdtErr::kWriterLimit) m.writer_limit_rejections.fetch_add(1, std::memory_order_relaxed);
  return ReplyCrdtErr(ctx, error, type);
}

// On primaries only, reject delayed pre-fold deltas until this key recovers its remembered baseline.
// Inspect both sources without persisting recovery changes for a rejected or duplicate merge.
bool PredatesRecovery(uint64_t binding, const CrdtObject* obj, const CrdtState& incoming) {
  DeletedGenInfo rec;
  uint64_t required = 0;
  if (GetCrdtProcessState().RecallKeyGen(binding, &rec) && rec.HasRecovery()) required = rec.folded_gen;
  if (obj && obj->recovery.Active()) required = std::max(required, obj->recovery.required_folded_gen);
  return required > 0 && (!obj || obj->folded_gen < required) && incoming.folded_gen < required &&
         incoming.write_gen <= required;
}

// Publish committed changes, including peer-only updates. Only changes to data generate a merge event.
void PublishMerge(ValkeyModuleCtx* ctx, ValkeyModuleString** argv, CrdtObject* obj, bool data_changed, bool primary) {
  SignalModified(ctx, argv[1]);
  GetCrdtMetrics().merges_changed.fetch_add(1, std::memory_order_relaxed);
  ValkeyModule_Replicate(ctx, "CRDT.MERGE", "ss", argv[1], argv[2]);
  if (data_changed) Notify(ctx, "crdt.merge", argv[1]);

  const std::string& site = GetCrdtConfig().site_id;
  // Replicas, AOF replay and slot import must track the same recovery obligations as the primary.
  SyncAndCheckRecovery(obj, site);
  if (!primary) return;
  if (GetCrdtConfig().auto_gc.load() && !site.empty()) AutoCollect(ctx, argv[1], obj, site);
  CompactTombstonesToCap(ctx, argv[1], obj);
  if (!site.empty()) AutoCompact(ctx, argv[1], obj, site);
}

int ReplyMerge(ValkeyModuleCtx* ctx, const CrdtObject* obj, bool changed) {
  std::string enc;
  if (obj) {
    EncodeContext(obj->tables, obj->ctx, &enc, obj->write_gen, obj->folded_gen);
  } else {
    EncodeContext(WriterTable(), CausalContext(), &enc);
  }
  ReplyMapLen(ctx, 2);
  ValkeyModule_ReplyWithSimpleString(ctx, "changed");
  ValkeyModule_ReplyWithLongLong(ctx, changed ? 1 : 0);
  ValkeyModule_ReplyWithSimpleString(ctx, "context");
  return ValkeyModule_ReplyWithStringBuffer(ctx, enc.data(), enc.size());
}

int CmdMerge(ValkeyModuleCtx* ctx, ValkeyModuleString** argv, int argc) {
  ValkeyModule_AutoMemory(ctx);
  if (argc != 3) return ValkeyModule_WrongArity(ctx);
  int flags = Flags(ctx);
  if (IsReplicaNode(flags) && !FromPrimaryOrLoading(flags)) return ValkeyModule_ReplyWithError(ctx, kErrReadonly);

  Delta delta;
  CrdtErr e = DecodeDelta(ArgView(argv[2]), &delta);
  if (e != CrdtErr::kOk) return RejectMerge(ctx, e, CrdtType::kNone);

  OpenedKey k;
  if (!OpenCrdtKey(ctx, argv[1], VALKEYMODULE_READ | VALKEYMODULE_WRITE, &k)) return VALKEYMODULE_OK;
  if (k.obj) {
    if (k.obj->type != delta.st.type) return ReplyWrongCrdtType(ctx, k.obj->type);
    if (!BindingMatches(ctx, argv[1], k.obj)) return ReplyBindingMismatch(ctx);
  }
  uint64_t binding = k.obj ? k.obj->binding : KeyBinding(ValkeyModule_GetSelectedDb(ctx), ArgView(argv[1]));
  bool primary = ActsAsPrimary(flags);
  if (primary && PredatesRecovery(binding, k.obj, delta.st)) return RejectMerge(ctx, CrdtErr::kStale, delta.st.type);

  // Existing values are borrowed. Only a new value is ours to discard on rejection or no-op.
  std::unique_ptr<CrdtObject, decltype(&DestroyCrdtObject)> pending(nullptr, DestroyCrdtObject);
  CrdtObject* obj = k.obj;
  if (!obj) {
    pending.reset(NewCrdtObject(CrdtType::kNone));
    if (!pending) return ValkeyModule_ReplyWithError(ctx, "ERR out of memory");
    pending->binding = binding;
    obj = pending.get();
  }

  auto& ps = GetCrdtProcessState();
  MergeStats stats;
  e = obj->MergeExternal(delta, ps.epoch, &stats);
  if (e != CrdtErr::kOk) return RejectMerge(ctx, e, obj->type);

  auto& m = GetCrdtMetrics();
  m.merges.fetch_add(1, std::memory_order_relaxed);
  if (ps.clock.Observe(delta.st.MaxTimestamp(), NowMs(), GetCrdtConfig().max_clock_drift_ms.load())) {
    m.clock_drift_clamps.fetch_add(1, std::memory_order_relaxed);
  }
  RecordConflicts(ctx, stats.dot_conflicts, argv[1]);

  if (!stats.changed) return ReplyMerge(ctx, k.obj, false);
  if (pending) {
    // A peer table alone does not create a key, but a generation watermark must survive.
    if (obj->ctx.Empty() && obj->folded_gen == 0 && obj->write_gen == 0) return ReplyMerge(ctx, nullptr, false);
    ValkeyModule_ModuleTypeSetValue(k.key, CrdtModuleType, pending.release());
  }
  PublishMerge(ctx, argv, obj, stats.data_changed, primary);
  return ReplyMerge(ctx, obj, true);
}

int CmdGc(ValkeyModuleCtx* ctx, ValkeyModuleString** argv, int argc) {
  ValkeyModule_AutoMemory(ctx);
  if (argc != 2 && argc != 4) {
    if (argc < 2) return ValkeyModule_WrongArity(ctx);
    return ValkeyModule_ReplyWithError(ctx, kErrSyntax);
  }
  int flags = Flags(ctx);
  ContextMsg floor_msg;
  bool has_floor = false;
  if (argc == 4) {
    if (!EqIgnoreCase(ArgView(argv[2]), "FLOOR")) return ValkeyModule_ReplyWithError(ctx, kErrSyntax);
    CrdtErr e = DecodeContext(ArgView(argv[3]), &floor_msg);
    if (e != CrdtErr::kOk) return ReplyCrdtErr(ctx, e, CrdtType::kNone);
    has_floor = true;
  }
  if (has_floor) {
    if (IsReplicaNode(flags) && !FromPrimaryOrLoading(flags)) return ValkeyModule_ReplyWithError(ctx, kErrReadonly);
  } else {
    if (IsReplicaNode(flags)) return ValkeyModule_ReplyWithError(ctx, kErrReadonly);
    if (GetCrdtConfig().site_id.empty()) return ValkeyModule_ReplyWithError(ctx, kErrNoSite);
  }
  OpenedKey k;
  if (!OpenCrdtKey(ctx, argv[1], VALKEYMODULE_READ | VALKEYMODULE_WRITE, &k)) return VALKEYMODULE_OK;
  if (!k.obj) return ValkeyModule_ReplyWithLongLong(ctx, 0);
  if (!BindingMatches(ctx, argv[1], k.obj)) return ReplyBindingMismatch(ctx);
  CrdtObject* obj = k.obj;

  CausalContext floor;
  if (has_floor) {
    floor = obj->ToLocal(floor_msg);
  } else {
    floor = obj->StablePoint(GetCrdtConfig().site_id);
    if (!obj->HasTombstoneIn(floor)) floor.Clear();
  }
  if (floor.Empty()) return ValkeyModule_ReplyWithLongLong(ctx, 0);
  CausalContext eff;
  bool changed = false;
  size_t removed = obj->ApplyFloor(floor, &eff, &changed);
  if (changed) {
    std::string enc;
    EncodeContext(obj->tables, eff, &enc);
    ValkeyModule_Replicate(ctx, "CRDT.GC", "scb", argv[1], "FLOOR", enc.data(), enc.size());
    SignalModified(ctx, argv[1]);
    GetCrdtMetrics().tombstones_collected.fetch_add(removed, std::memory_order_relaxed);
    Notify(ctx, "crdt.gc", argv[1]);
  }
  return ValkeyModule_ReplyWithLongLong(ctx, static_cast<long long>(removed));
}

int ReplyCompact(ValkeyModuleCtx* ctx, uint64_t write_gen, uint64_t folded_gen, size_t reclaimed) {
  ReplyMapLen(ctx, 3);
  ValkeyModule_ReplyWithSimpleString(ctx, "write_gen");
  ValkeyModule_ReplyWithLongLong(ctx, static_cast<long long>(write_gen));
  ValkeyModule_ReplyWithSimpleString(ctx, "folded_gen");
  ValkeyModule_ReplyWithLongLong(ctx, static_cast<long long>(folded_gen));
  ValkeyModule_ReplyWithSimpleString(ctx, "writers_reclaimed");
  return ValkeyModule_ReplyWithLongLong(ctx, static_cast<long long>(reclaimed));
}

enum class CompactMode { kSafe, kForce, kAdvance, kFold };

struct CompactArgs {
  CompactMode mode = CompactMode::kSafe;
  uint64_t gen = 0;
};

// Parses `CRDT.COMPACT key [FORCE | ADVANCE gen | FOLD gen]`.
// On failure replies directly to `ctx` with the exact arity/syntax/integer error and returns false.
bool ParseCompactArgs(ValkeyModuleCtx* ctx, ValkeyModuleString** argv, int argc, CompactArgs* out) {
  *out = CompactArgs{};
  if (argc < 2) {
    ValkeyModule_WrongArity(ctx);
    return false;
  }
  if (argc > 4) {
    ValkeyModule_ReplyWithError(ctx, kErrSyntax);
    return false;
  }
  if (argc == 3) {
    if (!EqIgnoreCase(ArgView(argv[2]), "FORCE")) {
      ValkeyModule_ReplyWithError(ctx, kErrSyntax);
      return false;
    }
    out->mode = CompactMode::kForce;
    return true;
  }
  if (argc == 4) {
    if (EqIgnoreCase(ArgView(argv[2]), "ADVANCE")) {
      out->mode = CompactMode::kAdvance;
    } else if (EqIgnoreCase(ArgView(argv[2]), "FOLD")) {
      out->mode = CompactMode::kFold;
    } else {
      ValkeyModule_ReplyWithError(ctx, kErrSyntax);
      return false;
    }
    int64_t g = 0;
    if (!ParseI64(argv[3], &g) || g < 0 || static_cast<uint64_t>(g) > kMaxGeneration) {
      ValkeyModule_ReplyWithError(ctx, kErrNotInteger);
      return false;
    }
    out->gen = static_cast<uint64_t>(g);
  }
  return true;
}

void RecordAndReplicateFold(ValkeyModuleCtx* ctx, ValkeyModuleString* key, uint64_t target_fg, size_t reclaimed) {
  ValkeyModule_Replicate(ctx, "CRDT.COMPACT", "scl", key, "FOLD", static_cast<long long>(target_fg));
  auto& m = GetCrdtMetrics();
  m.writers_reclaimed.fetch_add(reclaimed, std::memory_order_relaxed);
  m.writer_compactions.fetch_add(1, std::memory_order_relaxed);
}

// Executes `CRDT.COMPACT key ADVANCE <gen>`. Rejects unstable or unrecovered client advances
// without modifying `obj`. Replicates and notifies only when `write_gen` actually advances.
int ExecuteCompactAdvance(ValkeyModuleCtx* ctx, ValkeyModuleString* key, CrdtObject* obj, const std::string& site,
                          uint64_t arg_gen, bool replay) {
  if (!replay && arg_gen > obj->write_gen) {
    if (NeedsBaselineRecovery(obj, site)) {
      GetCrdtMetrics().stale_base_rejections.fetch_add(1, std::memory_order_relaxed);
      return ValkeyModule_ReplyWithError(ctx, kErrStale);
    }
    if (arg_gen > obj->folded_gen + 1) {
      if (arg_gen > obj->write_gen + 1 || !obj->GenerationStable(site, arg_gen - 1, arg_gen - 2)) {
        return ValkeyModule_ReplyWithError(ctx, "ERR CRDT generation is not stable across peers");
      }
    }
  }
  if (obj->ApplyAdvance(arg_gen)) {
    ValkeyModule_Replicate(ctx, "CRDT.COMPACT", "scl", key, "ADVANCE", static_cast<long long>(arg_gen));
    SignalModified(ctx, key);
    Notify(ctx, "crdt.compact", key);
  }
  return ReplyCompact(ctx, obj->write_gen, obj->folded_gen, 0);
}

// Executes `CRDT.COMPACT key FOLD <gen>`. Validates generation invariants and stability before
// collecting tombstones and folding `obj`. Leaves `obj` unchanged on rejection.
int ExecuteCompactFold(ValkeyModuleCtx* ctx, ValkeyModuleString* key, CrdtObject* obj, const std::string& site,
                       uint64_t arg_gen, bool replay) {
  if (arg_gen > obj->folded_gen && (arg_gen >= kMaxGeneration || obj->write_gen < arg_gen + 1)) {
    return ValkeyModule_ReplyWithError(ctx, "ERR CRDT fold generation requires write_gen >= folded_gen + 1");
  }
  if (!replay && arg_gen > obj->folded_gen) {
    if (NeedsBaselineRecovery(obj, site)) {
      GetCrdtMetrics().stale_base_rejections.fetch_add(1, std::memory_order_relaxed);
      return ValkeyModule_ReplyWithError(ctx, kErrStale);
    }
    if (arg_gen > MaxStableFoldTarget(obj, site)) {
      return ValkeyModule_ReplyWithError(ctx, "ERR CRDT generation is not stable across peers");
    }
    AutoCollect(ctx, key, obj, site);
  }
  bool changed = false;
  size_t reclaimed = obj->FoldGeneration(arg_gen, &changed);
  if (changed) {
    RecordAndReplicateFold(ctx, key, arg_gen, reclaimed);
    SignalModified(ctx, key);
    Notify(ctx, "crdt.compact", key);
  }
  return ReplyCompact(ctx, obj->write_gen, obj->folded_gen, reclaimed);
}

// Executes `CRDT.COMPACT key FORCE`: advances `write_gen` if needed, collects tombstones up to
// `folded_gen + 1`, and force-folds one generation without waiting for `GenerationStable`.
int ExecuteCompactForce(ValkeyModuleCtx* ctx, ValkeyModuleString* key, CrdtObject* obj) {
  if (obj->folded_gen + 2 > kMaxGeneration) {
    return ValkeyModule_ReplyWithError(ctx, "ERR CRDT generation limit reached");
  }
  bool compact_changed = false;
  uint64_t next_fg = obj->folded_gen + 1;
  uint64_t need_wg = std::max(obj->write_gen, next_fg + 1);
  if (obj->ApplyAdvance(need_wg)) {
    ValkeyModule_Replicate(ctx, "CRDT.COMPACT", "scl", key, "ADVANCE", static_cast<long long>(need_wg));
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
      ValkeyModule_Replicate(ctx, "CRDT.GC", "scb", key, "FLOOR", enc.data(), enc.size());
      SignalModified(ctx, key);
      GetCrdtMetrics().tombstones_collected.fetch_add(gc_removed, std::memory_order_relaxed);
      Notify(ctx, "crdt.gc", key);
    }
  }
  bool fold_changed = false;
  size_t reclaimed = obj->FoldGeneration(next_fg, &fold_changed);
  if (fold_changed) {
    RecordAndReplicateFold(ctx, key, next_fg, reclaimed);
    compact_changed = true;
  }
  if (compact_changed) {
    SignalModified(ctx, key);
    Notify(ctx, "crdt.compact", key);
  }
  return ReplyCompact(ctx, obj->write_gen, obj->folded_gen, reclaimed);
}

// Executes safe `CRDT.COMPACT key`: blocks while baseline recovery is pending, otherwise advances
// and folds as far as `GenerationStable` allows across up to 3 passes without spinning idle keys.
int ExecuteCompactSafe(ValkeyModuleCtx* ctx, ValkeyModuleString* key, CrdtObject* obj, const std::string& site) {
  if (NeedsBaselineRecovery(obj, site)) {
    return ReplyCompact(ctx, obj->write_gen, obj->folded_gen, 0);
  }
  bool compact_changed = false;
  size_t reclaimed = 0;
  for (int pass = 0; pass < 3; ++pass) {
    bool has_work_cur = obj->WritersInGen(obj->folded_gen) > 0 || obj->ReclaimableWritersBelow(obj->folded_gen) > 0;
    if (obj->write_gen == obj->folded_gen) {
      if (!has_work_cur || obj->folded_gen >= kMaxGeneration) break;
      uint64_t next_wg = obj->folded_gen + 1;
      if (obj->ApplyAdvance(next_wg)) {
        ValkeyModule_Replicate(ctx, "CRDT.COMPACT", "scl", key, "ADVANCE", static_cast<long long>(next_wg));
        compact_changed = true;
      }
    }
    if (obj->write_gen == obj->folded_gen + 1 && obj->folded_gen + 2 <= kMaxGeneration &&
        obj->GenerationStable(site, obj->folded_gen + 1, obj->folded_gen)) {
      if (!has_work_cur && obj->WritersInGen(obj->folded_gen + 1) == 0) break;
      uint64_t next_wg = obj->folded_gen + 2;
      if (obj->ApplyAdvance(next_wg)) {
        ValkeyModule_Replicate(ctx, "CRDT.COMPACT", "scl", key, "ADVANCE", static_cast<long long>(next_wg));
        compact_changed = true;
      }
    }
    uint64_t target_fg = MaxStableFoldTarget(obj, site);
    if (target_fg <= obj->folded_gen) break;
    AutoCollect(ctx, key, obj, site);
    bool fold_changed = false;
    size_t rec = obj->FoldGeneration(target_fg, &fold_changed);
    if (!fold_changed) break;
    RecordAndReplicateFold(ctx, key, target_fg, rec);
    compact_changed = true;
    reclaimed += rec;
  }
  if (compact_changed) {
    SignalModified(ctx, key);
    Notify(ctx, "crdt.compact", key);
  }
  return ReplyCompact(ctx, obj->write_gen, obj->folded_gen, reclaimed);
}

int CmdCompact(ValkeyModuleCtx* ctx, ValkeyModuleString** argv, int argc) {
  ValkeyModule_AutoMemory(ctx);
  CompactArgs args;
  if (!ParseCompactArgs(ctx, argv, argc, &args)) return VALKEYMODULE_OK;

  int flags = Flags(ctx);
  bool replay = FromPrimaryOrLoading(flags);
  bool deterministic = (args.mode == CompactMode::kAdvance || args.mode == CompactMode::kFold);
  if (IsReplicaNode(flags) && (!deterministic || !replay)) {
    return ValkeyModule_ReplyWithError(ctx, kErrReadonly);
  }
  if ((!deterministic || !replay) && GetCrdtConfig().site_id.empty()) {
    return ValkeyModule_ReplyWithError(ctx, kErrNoSite);
  }

  OpenedKey k;
  if (!OpenCrdtKey(ctx, argv[1], VALKEYMODULE_READ | VALKEYMODULE_WRITE, &k)) return VALKEYMODULE_OK;
  if (!k.obj) return ReplyCompact(ctx, 0, 0, 0);
  if (!BindingMatches(ctx, argv[1], k.obj)) return ReplyBindingMismatch(ctx);
  const std::string& site = GetCrdtConfig().site_id;

  switch (args.mode) {
    case CompactMode::kAdvance:
      return ExecuteCompactAdvance(ctx, argv[1], k.obj, site, args.gen, replay);
    case CompactMode::kFold:
      return ExecuteCompactFold(ctx, argv[1], k.obj, site, args.gen, replay);
    case CompactMode::kForce:
      return ExecuteCompactForce(ctx, argv[1], k.obj);
    case CompactMode::kSafe:
      return ExecuteCompactSafe(ctx, argv[1], k.obj, site);
  }
  return VALKEYMODULE_OK;
}

int CmdInfo(ValkeyModuleCtx* ctx, ValkeyModuleString** argv, int argc) {
  ValkeyModule_AutoMemory(ctx);
  if (argc != 2) return ValkeyModule_WrongArity(ctx);
  OpenedKey k;
  if (!OpenForRead(ctx, argv[1], CrdtType::kNone, &k)) return VALKEYMODULE_OK;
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
  ValkeyModule_ReplyWithSimpleString(ctx, "type");
  ValkeyModule_ReplyWithSimpleString(ctx, CrdtTypeName(o->type));
  ValkeyModule_ReplyWithSimpleString(ctx, "binding");
  ValkeyModule_ReplyWithSimpleString(ctx, binding_ok ? "ok" : "mismatch");
  ValkeyModule_ReplyWithSimpleString(ctx, "sites");
  ValkeyModule_ReplyWithLongLong(ctx, static_cast<long long>(site_count));
  ValkeyModule_ReplyWithSimpleString(ctx, "writers");
  ValkeyModule_ReplyWithLongLong(ctx, static_cast<long long>(writer_count));
  ValkeyModule_ReplyWithSimpleString(ctx, "values");
  ValkeyModule_ReplyWithLongLong(ctx, static_cast<long long>(o->ValuesCount()));
  ValkeyModule_ReplyWithSimpleString(ctx, "entries");
  ValkeyModule_ReplyWithLongLong(ctx, static_cast<long long>(o->EntriesCount()));
  ValkeyModule_ReplyWithSimpleString(ctx, "tombstones");
  ValkeyModule_ReplyWithLongLong(ctx, static_cast<long long>(o->tombstones.size()));
  ValkeyModule_ReplyWithSimpleString(ctx, "context_intervals");
  ValkeyModule_ReplyWithLongLong(ctx, static_cast<long long>(o->ctx.IntervalCount()));
  ValkeyModule_ReplyWithSimpleString(ctx, "peers");
  ValkeyModule_ReplyWithLongLong(ctx, static_cast<long long>(o->peers.size()));
  ValkeyModule_ReplyWithSimpleString(ctx, "vv");
  ValkeyModule_ReplyWithArray(ctx, static_cast<long>(vv.size() * 2));
  for (const auto& [name, t] : vv) {
    ValkeyModule_ReplyWithStringBuffer(ctx, name.data(), name.size());
    ValkeyModule_ReplyWithLongLong(ctx, static_cast<long long>(t));
  }
  ValkeyModule_ReplyWithSimpleString(ctx, "gc_floor_intervals");
  ValkeyModule_ReplyWithLongLong(ctx, static_cast<long long>(o->gc_floor.IntervalCount()));
  ValkeyModule_ReplyWithSimpleString(ctx, "memory_bytes");
  ValkeyModule_ReplyWithLongLong(ctx, static_cast<long long>(o->MemoryUsage()));
  ValkeyModule_ReplyWithSimpleString(ctx, "write_gen");
  ValkeyModule_ReplyWithLongLong(ctx, static_cast<long long>(o->write_gen));
  ValkeyModule_ReplyWithSimpleString(ctx, "folded_gen");
  ValkeyModule_ReplyWithLongLong(ctx, static_cast<long long>(o->folded_gen));
  ValkeyModule_ReplyWithSimpleString(ctx, "state_digest");
  std::string digest = ConvergenceDigestHex(*o);
  return ValkeyModule_ReplyWithStringBuffer(ctx, digest.data(), digest.size());
}

// ---------------------------------------------------------------------------
// CRDT.LOADCHUNK (AOF rewrite output with aof-use-rdb-preamble no)
// ---------------------------------------------------------------------------

int CmdLoadChunk(ValkeyModuleCtx* ctx, ValkeyModuleString** argv, int argc) {
  ValkeyModule_AutoMemory(ctx);
  if (argc != 5) return ValkeyModule_WrongArity(ctx);
  int flags = Flags(ctx);
  bool loading = (flags & VALKEYMODULE_CTX_FLAGS_LOADING) != 0;
  bool replicated = (flags & VALKEYMODULE_CTX_FLAGS_REPLICATED) != 0;
  bool slot_import = (flags & VALKEYMODULE_CTX_FLAGS_SLOT_IMPORT_CLIENT) != 0;
  if (!loading && !replicated && !slot_import) return ValkeyModule_ReplyWithError(ctx, kErrLoadOnly);
  int64_t idx = 0, total = 0;
  if (!ParseI64(argv[2], &idx) || !ParseI64(argv[3], &total)) return ValkeyModule_ReplyWithError(ctx, kErrNotInteger);
  if (total < 1 || idx < 0 || idx >= total) return ValkeyModule_ReplyWithError(ctx, kErrChunkIndex);

  gemini::ChunkStageRequest req;
  req.db = ValkeyModule_GetSelectedDb(ctx);
  req.owner = 0;  // CRDT.LOADCHUNK is strictly replay / loading / slot-import only.
  req.key = ArgView(argv[1]);
  req.chunk_idx = idx;
  req.total_chunks = total;
  req.payload = ArgView(argv[4]);
  req.now_ms = static_cast<int64_t>(ValkeyModule_Milliseconds());

  auto res = GetCrdtChunkStaging().Feed(req);
  if (res.status == gemini::ChunkStageStatus::kOutOfOrder) {
    return ValkeyModule_ReplyWithError(ctx, kErrChunkOrder);
  }
  GetCrdtMetrics().loadchunks_executed.fetch_add(1, std::memory_order_relaxed);
  if (res.status == gemini::ChunkStageStatus::kIncomplete) {
    // Only cascade-replicate intermediate chunks on replicas; slot imports emit the full verified
    // chunk sequence atomically on completion so aborted imports never leak replica staging or AOF.
    if (!loading && replicated && !slot_import) ValkeyModule_ReplicateVerbatim(ctx);
    return ValkeyModule_ReplyWithSimpleString(ctx, "OK");
  }

  std::string_view payload(res.completed.buffer.data(), res.completed.buffer.size());
  CrdtObject* obj = NewCrdtObject(CrdtType::kNone);
  if (!obj) return ValkeyModule_ReplyWithError(ctx, "ERR out of memory");
  CrdtErr e = DecodeState(payload, obj);
  if (e != CrdtErr::kOk) {
    DestroyCrdtObject(obj);
    std::string_view k = ArgView(argv[1]);
    ValkeyModule_Log(ctx, "warning", "GeminiCRDT: CRDT.LOADCHUNK payload for key '%.*s' failed validation",
                    static_cast<int>(k.size()), k.data());
    return ReplyCrdtErr(ctx, e, CrdtType::kNone);
  }
  OpenedKey key;
  if (!OpenCrdtKey(ctx, argv[1], VALKEYMODULE_READ | VALKEYMODULE_WRITE, &key)) {
    DestroyCrdtObject(obj);
    return VALKEYMODULE_OK;
  }
  ValkeyModule_ModuleTypeSetValue(key.key, CrdtModuleType, obj);
  SyncAndCheckRecovery(obj, GetCrdtConfig().site_id);
  SignalModified(ctx, argv[1]);
  if (!loading) {
    if (slot_import) {
      auto chunks = SplitIntoChunks(payload, kAofChunkSize);
      long long nchunks = static_cast<long long>(chunks.size());
      for (long long ci = 0; ci < nchunks; ++ci) {
        const std::string& c = chunks[static_cast<size_t>(ci)];
        ValkeyModule_Replicate(ctx, "CRDT.LOADCHUNK", "sllb", argv[1], ci, nchunks, c.data(), c.size());
      }
    } else if (replicated) {
      ValkeyModule_ReplicateVerbatim(ctx);
    }
  }
  return ValkeyModule_ReplyWithSimpleString(ctx, "OK");
}

// ---------------------------------------------------------------------------
// Registration
// ---------------------------------------------------------------------------

struct CmdDef {
  const char* name;
  ValkeyModuleCmdFunc fn;
  const char* flags;
  int arity;
  bool is_write;
  bool sync;
};

int RegisterOne(ValkeyModuleCtx* ctx, const CmdDef& d, bool has_crdt_cat, bool has_sync_cat) {
  if (ValkeyModule_CreateCommand(ctx, d.name, d.fn, d.flags, 1, 1, 1) == VALKEYMODULE_ERR) return VALKEYMODULE_ERR;
  ValkeyModuleCommand* cmd = ValkeyModule_GetCommand(ctx, d.name);
  if (!cmd) return VALKEYMODULE_ERR;
  ValkeyModuleCommandInfo info = {};
  info.version = VALKEYMODULE_COMMAND_INFO_VERSION;
  info.arity = d.arity;
  ValkeyModuleCommandKeySpec spec = {};
  if (d.is_write) {
    // The server rejects INSERT combined with UPDATE (they are mutually exclusive), so commands
    // that may create the key are registered as RW UPDATE as well.
    spec.flags = VALKEYMODULE_CMD_KEY_RW | VALKEYMODULE_CMD_KEY_UPDATE;
  } else {
    spec.flags = VALKEYMODULE_CMD_KEY_RO | VALKEYMODULE_CMD_KEY_ACCESS;
  }
  spec.begin_search_type = VALKEYMODULE_KSPEC_BS_INDEX;
  spec.bs.index.pos = 1;
  spec.find_keys_type = VALKEYMODULE_KSPEC_FK_RANGE;
  spec.fk.range.lastkey = 0;
  spec.fk.range.keystep = 1;
  spec.fk.range.limit = 0;
  ValkeyModuleCommandKeySpec specs[2] = {spec, {}};
  info.key_specs = specs;
  if (ValkeyModule_SetCommandInfo(cmd, &info) != VALKEYMODULE_OK) {
    ValkeyModule_Log(ctx, "warning", "GeminiCRDT: command info rejected for %s", d.name);
    return VALKEYMODULE_ERR;
  }
  bool fast = std::strstr(d.flags, "fast") != nullptr;
  std::string cats = d.is_write ? "write" : "read";
  cats += fast ? " fast" : " slow";
  if (has_crdt_cat) cats += " crdt";
  if (d.sync && has_sync_cat) cats += " crdt-sync";
  if (ValkeyModule_SetCommandACLCategories(cmd, cats.c_str()) != VALKEYMODULE_OK) return VALKEYMODULE_ERR;
  return VALKEYMODULE_OK;
}

}  // namespace

gemini::ChunkStagingTable<>& GetCrdtChunkStaging() {
  static gemini::ChunkStagingTable<> staging([] {
    gemini::ChunkStagingOptions opts;
    opts.erase_on_out_of_order = true;
    return opts;
  }());
  return staging;
}

int RegisterCrdtCommands(ValkeyModuleCtx* ctx) {
  bool has_crdt_cat = ValkeyModule_AddACLCategory(ctx, "crdt") == VALKEYMODULE_OK;
  bool has_sync_cat = has_crdt_cat && ValkeyModule_AddACLCategory(ctx, "crdt-sync") == VALKEYMODULE_OK;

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
    if (RegisterOne(ctx, d, has_crdt_cat, has_sync_cat) != VALKEYMODULE_OK) {
      ValkeyModule_Log(ctx, "warning", "GeminiCRDT: failed to register %s", d.name);
      return VALKEYMODULE_ERR;
    }
  }
  return VALKEYMODULE_OK;
}

}  // namespace gemini_crdt
