#include "bitmap_commands.h"
#include "module_key_spec.h"

#include <algorithm>
#include <charconv>
#include <climits>
#include <cstdio>
#include <cstring>
#include <new>
#include <string>
#include <string_view>
#include <strings.h>
#include <utility>
#include <vector>

#include "bitmap_codec.h"
#include "bitmap_ops.h"
#include "bitmap_type.h"
#include "gemini_alloc.h"
#include "roaring_bitmap.h"

namespace gemini_bitmap {

namespace {

// DoS protection limits
constexpr uint64_t kMaxRangeSpan = (16ULL << 32);  // max end-start span (~68B bits, up to 17 high-32 shards when unaligned)
constexpr uint64_t kDefaultRangeLimit = 100000;
constexpr uint64_t kMaxRangeLimit = 1000000;
constexpr uint64_t kDefaultScanCount = 100;
constexpr uint64_t kMaxScanCount = 100000;

bool MatchCI(std::string_view a, std::string_view b) {
  return a.size() == b.size() && strncasecmp(a.data(), b.data(), a.size()) == 0;
}

std::string_view StrView(ValkeyModuleString* s) {
  size_t len = 0;
  const char* p = ValkeyModule_StringPtrLen(s, &len);
  return std::string_view(p, len);
}

bool ParseU64(ValkeyModuleString* s, uint64_t* out) {
  auto sv = StrView(s);
  if (sv.empty() || sv[0] == '-' || sv[0] == '+') return false;
  uint64_t val = 0;
  auto res = std::from_chars(sv.data(), sv.data() + sv.size(), val);
  if (res.ec != std::errc{} || res.ptr != sv.data() + sv.size()) return false;
  *out = val;
  return true;
}

void ReplyU64(ValkeyModuleCtx* ctx, uint64_t v) {
  if (v <= static_cast<uint64_t>(LLONG_MAX)) {
    ValkeyModule_ReplyWithLongLong(ctx, static_cast<long long>(v));
  } else {
    char buf[32];
    int n = std::snprintf(buf, sizeof(buf), "%llu", static_cast<unsigned long long>(v));
    ValkeyModule_ReplyWithStringBuffer(ctx, buf, static_cast<size_t>(n));
  }
}

void ReplyU64String(ValkeyModuleCtx* ctx, uint64_t v) {
  char buf[32];
  int n = std::snprintf(buf, sizeof(buf), "%llu", static_cast<unsigned long long>(v));
  ValkeyModule_ReplyWithStringBuffer(ctx, buf, static_cast<size_t>(n));
}

// Open existing key for read. Sets *out = nullptr if key does not exist.
// Returns false if key holds a different type (and replies with WRONGTYPE).
bool OpenBitmapRead(ValkeyModuleCtx* ctx, ValkeyModuleString* key_name, const RoaringBitmap** out) {
  *out = nullptr;
  auto* key = static_cast<ValkeyModuleKey*>(ValkeyModule_OpenKey(ctx, key_name, VALKEYMODULE_READ));
  int type = ValkeyModule_KeyType(key);
  if (type == VALKEYMODULE_KEYTYPE_EMPTY) {
    ValkeyModule_CloseKey(key);
    return true;
  }
  if (type != VALKEYMODULE_KEYTYPE_MODULE || ValkeyModule_ModuleTypeGetType(key) != BitmapModuleType) {
    ValkeyModule_CloseKey(key);
    ValkeyModule_ReplyWithError(ctx, VALKEYMODULE_ERRORMSG_WRONGTYPE);
    return false;
  }
  *out = static_cast<const RoaringBitmap*>(ValkeyModule_ModuleTypeGetValue(key));
  ValkeyModule_CloseKey(key);
  return true;
}

// Open key for write, optionally creating a new RoaringBitmap if empty.
// Caller must close `*out_key`. Returns false on WRONGTYPE (error already replied).
bool OpenBitmapWrite(ValkeyModuleCtx* ctx, ValkeyModuleString* key_name, bool create_if_empty,
                     ValkeyModuleKey** out_key, RoaringBitmap** out_bm) {
  *out_key = static_cast<ValkeyModuleKey*>(ValkeyModule_OpenKey(ctx, key_name, VALKEYMODULE_READ | VALKEYMODULE_WRITE));
  int type = ValkeyModule_KeyType(*out_key);
  if (type == VALKEYMODULE_KEYTYPE_EMPTY) {
    if (!create_if_empty) {
      *out_bm = nullptr;
      return true;
    }
    void* mem = RMAlloc(sizeof(RoaringBitmap));
    auto* bm = new (mem) RoaringBitmap();
    if (ValkeyModule_ModuleTypeSetValue(*out_key, BitmapModuleType, bm) != VALKEYMODULE_OK) {
      DestroyBitmap(bm);
      ValkeyModule_CloseKey(*out_key);
      *out_key = nullptr;
      ValkeyModule_ReplyWithError(ctx, "ERR failed to create bitmap key");
      return false;
    }
    *out_bm = bm;
    return true;
  }
  if (type != VALKEYMODULE_KEYTYPE_MODULE || ValkeyModule_ModuleTypeGetType(*out_key) != BitmapModuleType) {
    ValkeyModule_CloseKey(*out_key);
    *out_key = nullptr;
    ValkeyModule_ReplyWithError(ctx, VALKEYMODULE_ERRORMSG_WRONGTYPE);
    return false;
  }
  *out_bm = static_cast<RoaringBitmap*>(ValkeyModule_ModuleTypeGetValue(*out_key));
  return true;
}

void NotifyKeyDel(ValkeyModuleCtx* ctx, ValkeyModuleString* key_name) {
  if (ValkeyModule_NotifyKeyspaceEvent) {
    ValkeyModule_NotifyKeyspaceEvent(ctx, VALKEYMODULE_NOTIFY_GENERIC, "del", key_name);
  }
}

void SignalModified(ValkeyModuleCtx* ctx, ValkeyModuleString* key_name) {
  if (ValkeyModule_SignalModifiedKey) {
    ValkeyModule_SignalModifiedKey(ctx, key_name);
  }
}

// Unified overwrite/delete path for RB.OP and RB.IMPORT.
// Takes ownership of `res` (destroys it if empty or on error).
// When an existing key is removed (either deleted because the new result is empty,
// or overwritten with a new bitmap), the old key handle is closed and a generic
// "del" keyspace notification is emitted BEFORE installing the new bitmap so
// listeners (such as Search and TimeSeries) never observe the new type on delete.
bool StoreOrDeleteBitmapKey(ValkeyModuleCtx* ctx, ValkeyModuleString* key_name, RoaringBitmap* res,
                            const char* err_msg, bool* out_changed = nullptr) {
  const bool has_value = (res != nullptr && !res->Empty());
  if (!has_value && res != nullptr) {
    DestroyBitmap(res);
    res = nullptr;
  }

  auto* key = static_cast<ValkeyModuleKey*>(
      ValkeyModule_OpenKey(ctx, key_name, VALKEYMODULE_READ | VALKEYMODULE_WRITE));
  const bool existed = (ValkeyModule_KeyType(key) != VALKEYMODULE_KEYTYPE_EMPTY);
  if (existed) {
    ValkeyModule_DeleteKey(key);
  }

  if (!has_value) {
    ValkeyModule_CloseKey(key);
    if (existed) {
      NotifyKeyDel(ctx, key_name);
      SignalModified(ctx, key_name);
    }
    if (out_changed) *out_changed = existed;
    return true;
  }

  if (existed) {
    ValkeyModule_CloseKey(key);
    NotifyKeyDel(ctx, key_name);
    key = static_cast<ValkeyModuleKey*>(
        ValkeyModule_OpenKey(ctx, key_name, VALKEYMODULE_READ | VALKEYMODULE_WRITE));
  }
  if (ValkeyModule_ModuleTypeSetValue(key, BitmapModuleType, res) != VALKEYMODULE_OK) {
    DestroyBitmap(res);
    ValkeyModule_CloseKey(key);
    if (existed) SignalModified(ctx, key_name);
    ValkeyModule_ReplyWithError(ctx, err_msg);
    return false;
  }
  ValkeyModule_CloseKey(key);
  SignalModified(ctx, key_name);
  if (out_changed) *out_changed = true;
  return true;
}

bool ParseOpType(ValkeyModuleString* s, bool allow_not, BitmapOpType* out) {
  auto sv = StrView(s);
  if (MatchCI(sv, "AND")) { *out = BitmapOpType::kAnd; return true; }
  if (MatchCI(sv, "OR")) { *out = BitmapOpType::kOr; return true; }
  if (MatchCI(sv, "XOR")) { *out = BitmapOpType::kXor; return true; }
  if (MatchCI(sv, "DIFF") || MatchCI(sv, "ANDNOT")) {
    *out = BitmapOpType::kDiff;
    return true;
  }
  if (MatchCI(sv, "SYMDIFF")) { *out = BitmapOpType::kSymDiff; return true; }
  if (MatchCI(sv, "ANDOR")) { *out = BitmapOpType::kAndOr; return true; }
  if (allow_not && MatchCI(sv, "NOT")) { *out = BitmapOpType::kNot; return true; }
  return false;
}

// ======================================================================
// Point & Batch Write Commands
// ======================================================================

// Group by offset while preserving duplicate order. Record intermediate
// replies in argument order and merge only the net changes into the bitmap.
template <class Offset, class Next>
uint64_t ApplyBatch(RoaringBitmap& bm, size_t count, Offset offset, Next next,
                    bool* out_net_changed = nullptr) {
  std::vector<size_t> order(count);
  for (size_t i = 0; i < count; ++i) order[i] = i;
  std::stable_sort(order.begin(), order.end(), [&](size_t a, size_t b) { return offset(a) < offset(b); });
  std::vector<uint64_t> changes;
  uint64_t changed = 0;
  for (size_t i = 0; i < count;) {
    uint64_t off = offset(order[i]);
    bool initial = bm.Contains(off), bit = initial;
    do {
      bool value = next(order[i++], bit);
      changed += value != bit;
      bit = value;
    } while (i < count && offset(order[i]) == off);
    if (initial != bit) changes.push_back(off);
  }
  if (out_net_changed) *out_net_changed = !changes.empty();
  bm.FlipSorted(changes);
  return changed;
}

// RB.ADD key v1 [v2 ...]
int CmdAdd(ValkeyModuleCtx* ctx, ValkeyModuleString** argv, int argc) {
  if (argc < 3) return ValkeyModule_WrongArity(ctx);
  ValkeyModule_AutoMemory(ctx);

  std::vector<uint64_t> vals;
  vals.reserve(static_cast<size_t>(argc - 2));
  for (int i = 2; i < argc; i++) {
    uint64_t v = 0;
    if (!ParseU64(argv[i], &v)) {
      return ValkeyModule_ReplyWithError(ctx, "ERR offset is not an unsigned 64-bit integer");
    }
    vals.push_back(v);
  }

  ValkeyModuleKey* key = nullptr;
  RoaringBitmap* bm = nullptr;
  if (!OpenBitmapWrite(ctx, argv[1], true, &key, &bm)) return VALKEYMODULE_OK;

  uint64_t added = vals.size() == 1 ? bm->Add(vals.front()) :
      ApplyBatch(*bm, vals.size(), [&](size_t i) { return vals[i]; }, [](size_t, bool) { return true; });
  ValkeyModule_CloseKey(key);
  if (added > 0) {
    SignalModified(ctx, argv[1]);
    ValkeyModule_ReplicateVerbatim(ctx);
  }
  ReplyU64(ctx, added);
  return VALKEYMODULE_OK;
}

// RB.REM key v1 [v2 ...]
int CmdRem(ValkeyModuleCtx* ctx, ValkeyModuleString** argv, int argc) {
  if (argc < 3) return ValkeyModule_WrongArity(ctx);
  ValkeyModule_AutoMemory(ctx);

  std::vector<uint64_t> vals;
  vals.reserve(static_cast<size_t>(argc - 2));
  for (int i = 2; i < argc; i++) {
    uint64_t v = 0;
    if (!ParseU64(argv[i], &v)) {
      return ValkeyModule_ReplyWithError(ctx, "ERR offset is not an unsigned 64-bit integer");
    }
    vals.push_back(v);
  }

  ValkeyModuleKey* key = nullptr;
  RoaringBitmap* bm = nullptr;
  if (!OpenBitmapWrite(ctx, argv[1], false, &key, &bm)) return VALKEYMODULE_OK;
  if (!bm) {
    ValkeyModule_CloseKey(key);
    return ValkeyModule_ReplyWithLongLong(ctx, 0);
  }

  uint64_t removed = vals.size() == 1 ? bm->Remove(vals.front()) :
      ApplyBatch(*bm, vals.size(), [&](size_t i) { return vals[i]; }, [](size_t, bool) { return false; });
  bool deleted = false;
  if (removed > 0 && bm->Empty()) {
    ValkeyModule_DeleteKey(key);
    deleted = true;
  }
  ValkeyModule_CloseKey(key);
  if (deleted) NotifyKeyDel(ctx, argv[1]);
  if (removed > 0) {
    SignalModified(ctx, argv[1]);
    ValkeyModule_ReplicateVerbatim(ctx);
  }
  ReplyU64(ctx, removed);
  return VALKEYMODULE_OK;
}

// RB.SET key offset bit [offset bit ...]
// Single pair: returns previous bit value (0 or 1, like SETBIT).
// Multiple pairs: returns count of bits whose value actually changed.
int CmdSet(ValkeyModuleCtx* ctx, ValkeyModuleString** argv, int argc) {
  if (argc < 4 || ((argc - 2) % 2) != 0) return ValkeyModule_WrongArity(ctx);
  ValkeyModule_AutoMemory(ctx);

  struct Pair { uint64_t off; int bit; };
  std::vector<Pair> pairs;
  pairs.reserve(static_cast<size_t>((argc - 2) / 2));
  bool any_one = false;
  for (int i = 2; i < argc; i += 2) {
    uint64_t off = 0;
    uint64_t b = 0;
    if (!ParseU64(argv[i], &off)) {
      return ValkeyModule_ReplyWithError(ctx, "ERR offset is not an unsigned 64-bit integer");
    }
    if (!ParseU64(argv[i + 1], &b) || b > 1) {
      return ValkeyModule_ReplyWithError(ctx, "ERR bit must be 0 or 1");
    }
    if (b == 1) any_one = true;
    pairs.push_back(Pair{off, static_cast<int>(b)});
  }

  ValkeyModuleKey* key = nullptr;
  RoaringBitmap* bm = nullptr;
  if (!OpenBitmapWrite(ctx, argv[1], false, &key, &bm)) return VALKEYMODULE_OK;
  if (!bm && !any_one) {
    ValkeyModule_CloseKey(key);
    return ValkeyModule_ReplyWithLongLong(ctx, 0);
  }

  if (pairs.size() == 1) {
    if (!bm) {
      // pairs[0].bit == 1 because !any_one returned above.
      void* mem = RMAlloc(sizeof(RoaringBitmap));
      auto* created = new (mem) RoaringBitmap();
      created->Add(pairs[0].off);
      if (ValkeyModule_ModuleTypeSetValue(key, BitmapModuleType, created) != VALKEYMODULE_OK) {
        DestroyBitmap(created);
        ValkeyModule_CloseKey(key);
        return ValkeyModule_ReplyWithError(ctx, "ERR failed to create bitmap key");
      }
      ValkeyModule_CloseKey(key);
      SignalModified(ctx, argv[1]);
      ValkeyModule_ReplicateVerbatim(ctx);
      return ValkeyModule_ReplyWithLongLong(ctx, 0);
    }
    bool prev = bm->Contains(pairs[0].off);
    bool changed = false;
    if (pairs[0].bit == 1) changed = bm->Add(pairs[0].off);
    else changed = bm->Remove(pairs[0].off);
    bool deleted = false;
    if (changed && bm->Empty()) {
      ValkeyModule_DeleteKey(key);
      deleted = true;
    }
    ValkeyModule_CloseKey(key);
    if (deleted) NotifyKeyDel(ctx, argv[1]);
    if (changed) {
      SignalModified(ctx, argv[1]);
      ValkeyModule_ReplicateVerbatim(ctx);
    }
    return ValkeyModule_ReplyWithLongLong(ctx, prev ? 1 : 0);
  }

  bool net_changed = false;
  if (!bm) {
    void* mem = RMAlloc(sizeof(RoaringBitmap));
    auto* created = new (mem) RoaringBitmap();
    uint64_t changed_cnt = ApplyBatch(*created, pairs.size(), [&](size_t i) { return pairs[i].off; },
                                      [&](size_t i, bool) { return pairs[i].bit != 0; }, &net_changed);
    if (!net_changed || created->Empty()) {
      DestroyBitmap(created);
      ValkeyModule_CloseKey(key);
      ReplyU64(ctx, changed_cnt);
      return VALKEYMODULE_OK;
    }
    if (ValkeyModule_ModuleTypeSetValue(key, BitmapModuleType, created) != VALKEYMODULE_OK) {
      DestroyBitmap(created);
      ValkeyModule_CloseKey(key);
      return ValkeyModule_ReplyWithError(ctx, "ERR failed to create bitmap key");
    }
    ValkeyModule_CloseKey(key);
    SignalModified(ctx, argv[1]);
    ValkeyModule_ReplicateVerbatim(ctx);
    ReplyU64(ctx, changed_cnt);
    return VALKEYMODULE_OK;
  }

  uint64_t changed_cnt = ApplyBatch(*bm, pairs.size(), [&](size_t i) { return pairs[i].off; },
                                    [&](size_t i, bool) { return pairs[i].bit != 0; }, &net_changed);
  bool deleted = false;
  if (net_changed && bm->Empty()) {
    ValkeyModule_DeleteKey(key);
    deleted = true;
  }
  ValkeyModule_CloseKey(key);
  if (deleted) NotifyKeyDel(ctx, argv[1]);
  if (net_changed) {
    SignalModified(ctx, argv[1]);
    ValkeyModule_ReplicateVerbatim(ctx);
  }
  ReplyU64(ctx, changed_cnt);
  return VALKEYMODULE_OK;
}

// RB.FLIP key v1 [v2 ...]
int CmdFlip(ValkeyModuleCtx* ctx, ValkeyModuleString** argv, int argc) {
  if (argc < 3) return ValkeyModule_WrongArity(ctx);
  ValkeyModule_AutoMemory(ctx);

  std::vector<uint64_t> vals;
  vals.reserve(static_cast<size_t>(argc - 2));
  for (int i = 2; i < argc; i++) {
    uint64_t v = 0;
    if (!ParseU64(argv[i], &v)) {
      return ValkeyModule_ReplyWithError(ctx, "ERR offset is not an unsigned 64-bit integer");
    }
    vals.push_back(v);
  }

  ValkeyModuleKey* key = nullptr;
  RoaringBitmap* bm = nullptr;
  if (!OpenBitmapWrite(ctx, argv[1], false, &key, &bm)) return VALKEYMODULE_OK;

  if (vals.size() == 1) {
    if (!bm) {
      void* mem = RMAlloc(sizeof(RoaringBitmap));
      auto* created = new (mem) RoaringBitmap();
      created->Add(vals[0]);
      if (ValkeyModule_ModuleTypeSetValue(key, BitmapModuleType, created) != VALKEYMODULE_OK) {
        DestroyBitmap(created);
        ValkeyModule_CloseKey(key);
        return ValkeyModule_ReplyWithError(ctx, "ERR failed to create bitmap key");
      }
      ValkeyModule_CloseKey(key);
      SignalModified(ctx, argv[1]);
      ValkeyModule_ReplicateVerbatim(ctx);
      return ValkeyModule_ReplyWithLongLong(ctx, 1);
    }
    bool now_set = bm->Flip(vals[0]);
    bool deleted = false;
    if (bm->Empty()) {
      ValkeyModule_DeleteKey(key);
      deleted = true;
    }
    ValkeyModule_CloseKey(key);
    if (deleted) NotifyKeyDel(ctx, argv[1]);
    SignalModified(ctx, argv[1]);
    ValkeyModule_ReplicateVerbatim(ctx);
    return ValkeyModule_ReplyWithLongLong(ctx, now_set ? 1 : 0);
  }

  std::vector<uint8_t> replies(vals.size());
  bool net_changed = false;
  if (!bm) {
    void* mem = RMAlloc(sizeof(RoaringBitmap));
    auto* created = new (mem) RoaringBitmap();
    ApplyBatch(*created, vals.size(), [&](size_t i) { return vals[i]; },
               [&](size_t i, bool prev) {
                 replies[i] = !prev;
                 return !prev;
               },
               &net_changed);
    if (!net_changed || created->Empty()) {
      DestroyBitmap(created);
      ValkeyModule_CloseKey(key);
    } else {
      if (ValkeyModule_ModuleTypeSetValue(key, BitmapModuleType, created) != VALKEYMODULE_OK) {
        DestroyBitmap(created);
        ValkeyModule_CloseKey(key);
        return ValkeyModule_ReplyWithError(ctx, "ERR failed to create bitmap key");
      }
      ValkeyModule_CloseKey(key);
      SignalModified(ctx, argv[1]);
      ValkeyModule_ReplicateVerbatim(ctx);
    }
    ValkeyModule_ReplyWithArray(ctx, static_cast<long>(vals.size()));
    for (auto bit : replies) ValkeyModule_ReplyWithLongLong(ctx, bit);
    return VALKEYMODULE_OK;
  }

  ApplyBatch(*bm, vals.size(), [&](size_t i) { return vals[i]; },
             [&](size_t i, bool prev) {
               replies[i] = !prev;
               return !prev;
             },
             &net_changed);
  bool deleted = false;
  if (net_changed && bm->Empty()) {
    ValkeyModule_DeleteKey(key);
    deleted = true;
  }
  ValkeyModule_CloseKey(key);
  if (deleted) NotifyKeyDel(ctx, argv[1]);
  if (net_changed) {
    SignalModified(ctx, argv[1]);
    ValkeyModule_ReplicateVerbatim(ctx);
  }
  ValkeyModule_ReplyWithArray(ctx, static_cast<long>(vals.size()));
  for (auto bit : replies) ValkeyModule_ReplyWithLongLong(ctx, bit);
  return VALKEYMODULE_OK;
}

// ======================================================================
// Range Write Commands
// ======================================================================

// RB.SETRANGE key start end
int CmdSetRange(ValkeyModuleCtx* ctx, ValkeyModuleString** argv, int argc) {
  if (argc != 4) return ValkeyModule_WrongArity(ctx);
  ValkeyModule_AutoMemory(ctx);

  uint64_t start = 0, end = 0;
  if (!ParseU64(argv[2], &start) || !ParseU64(argv[3], &end)) {
    return ValkeyModule_ReplyWithError(ctx, "ERR start and end must be unsigned 64-bit integers");
  }
  if (start > end) {
    return ValkeyModule_ReplyWithError(ctx, "ERR start must be <= end");
  }
  if (end - start >= kMaxRangeSpan) {
    return ValkeyModule_ReplyWithError(ctx, "ERR range span exceeds safety limit");
  }

  ValkeyModuleKey* key = nullptr;
  RoaringBitmap* bm = nullptr;
  if (!OpenBitmapWrite(ctx, argv[1], true, &key, &bm)) return VALKEYMODULE_OK;

  uint64_t added = bm->AddRange(start, end);
  ValkeyModule_CloseKey(key);
  if (added > 0) {
    SignalModified(ctx, argv[1]);
    ValkeyModule_ReplicateVerbatim(ctx);
  }
  ReplyU64(ctx, added);
  return VALKEYMODULE_OK;
}

// RB.CLEARRANGE key start end
int CmdClearRange(ValkeyModuleCtx* ctx, ValkeyModuleString** argv, int argc) {
  if (argc != 4) return ValkeyModule_WrongArity(ctx);
  ValkeyModule_AutoMemory(ctx);

  uint64_t start = 0, end = 0;
  if (!ParseU64(argv[2], &start) || !ParseU64(argv[3], &end)) {
    return ValkeyModule_ReplyWithError(ctx, "ERR start and end must be unsigned 64-bit integers");
  }
  if (start > end) {
    return ValkeyModule_ReplyWithError(ctx, "ERR start must be <= end");
  }

  ValkeyModuleKey* key = nullptr;
  RoaringBitmap* bm = nullptr;
  if (!OpenBitmapWrite(ctx, argv[1], false, &key, &bm)) return VALKEYMODULE_OK;
  if (!bm) {
    ValkeyModule_CloseKey(key);
    return ValkeyModule_ReplyWithLongLong(ctx, 0);
  }

  uint64_t removed = bm->RemoveRange(start, end);
  bool deleted = false;
  if (removed > 0 && bm->Empty()) {
    ValkeyModule_DeleteKey(key);
    deleted = true;
  }
  ValkeyModule_CloseKey(key);
  if (deleted) NotifyKeyDel(ctx, argv[1]);
  if (removed > 0) {
    SignalModified(ctx, argv[1]);
    ValkeyModule_ReplicateVerbatim(ctx);
  }
  ReplyU64(ctx, removed);
  return VALKEYMODULE_OK;
}

// RB.FLIPRANGE key start end
int CmdFlipRange(ValkeyModuleCtx* ctx, ValkeyModuleString** argv, int argc) {
  if (argc != 4) return ValkeyModule_WrongArity(ctx);
  ValkeyModule_AutoMemory(ctx);

  uint64_t start = 0, end = 0;
  if (!ParseU64(argv[2], &start) || !ParseU64(argv[3], &end)) {
    return ValkeyModule_ReplyWithError(ctx, "ERR start and end must be unsigned 64-bit integers");
  }
  if (start > end) {
    return ValkeyModule_ReplyWithError(ctx, "ERR start must be <= end");
  }
  if (end - start >= kMaxRangeSpan) {
    return ValkeyModule_ReplyWithError(ctx, "ERR range span exceeds safety limit");
  }

  ValkeyModuleKey* key = nullptr;
  RoaringBitmap* bm = nullptr;
  if (!OpenBitmapWrite(ctx, argv[1], true, &key, &bm)) return VALKEYMODULE_OK;

  bm->FlipRange(start, end);
  uint64_t new_card = bm->Cardinality();
  bool deleted = false;
  if (bm->Empty()) {
    ValkeyModule_DeleteKey(key);
    deleted = true;
  }
  ValkeyModule_CloseKey(key);
  if (deleted) NotifyKeyDel(ctx, argv[1]);
  SignalModified(ctx, argv[1]);
  ValkeyModule_ReplicateVerbatim(ctx);
  ReplyU64(ctx, new_card);
  return VALKEYMODULE_OK;
}

// ======================================================================
// Point & Batch Read Commands
// ======================================================================

// RB.GET key offset
int CmdGet(ValkeyModuleCtx* ctx, ValkeyModuleString** argv, int argc) {
  if (argc != 3) return ValkeyModule_WrongArity(ctx);
  ValkeyModule_AutoMemory(ctx);

  uint64_t off = 0;
  if (!ParseU64(argv[2], &off)) {
    return ValkeyModule_ReplyWithError(ctx, "ERR offset is not an unsigned 64-bit integer");
  }

  const RoaringBitmap* bm = nullptr;
  if (!OpenBitmapRead(ctx, argv[1], &bm)) return VALKEYMODULE_OK;
  return ValkeyModule_ReplyWithLongLong(ctx, (bm && bm->Contains(off)) ? 1 : 0);
}

// RB.MGET / RB.EXISTS key off1 [off2 ...]
int CmdMGet(ValkeyModuleCtx* ctx, ValkeyModuleString** argv, int argc) {
  if (argc < 3) return ValkeyModule_WrongArity(ctx);
  ValkeyModule_AutoMemory(ctx);

  std::vector<uint64_t> offs;
  offs.reserve(static_cast<size_t>(argc - 2));
  for (int i = 2; i < argc; i++) {
    uint64_t v = 0;
    if (!ParseU64(argv[i], &v)) {
      return ValkeyModule_ReplyWithError(ctx, "ERR offset is not an unsigned 64-bit integer");
    }
    offs.push_back(v);
  }

  const RoaringBitmap* bm = nullptr;
  if (!OpenBitmapRead(ctx, argv[1], &bm)) return VALKEYMODULE_OK;

  ValkeyModule_ReplyWithArray(ctx, static_cast<long>(offs.size()));
  for (uint64_t v : offs) {
    ValkeyModule_ReplyWithLongLong(ctx, (bm && bm->Contains(v)) ? 1 : 0);
  }
  return VALKEYMODULE_OK;
}

// ======================================================================
// Cardinality & Order Statistics
// ======================================================================

// RB.CARD key [start end]
int CmdCard(ValkeyModuleCtx* ctx, ValkeyModuleString** argv, int argc) {
  if (argc != 2 && argc != 4) return ValkeyModule_WrongArity(ctx);
  ValkeyModule_AutoMemory(ctx);

  uint64_t start = 0, end = UINT64_MAX;
  bool has_range = (argc == 4);
  if (has_range) {
    if (!ParseU64(argv[2], &start) || !ParseU64(argv[3], &end)) {
      return ValkeyModule_ReplyWithError(ctx, "ERR start and end must be unsigned 64-bit integers");
    }
  }

  const RoaringBitmap* bm = nullptr;
  if (!OpenBitmapRead(ctx, argv[1], &bm)) return VALKEYMODULE_OK;
  if (!bm) return ValkeyModule_ReplyWithLongLong(ctx, 0);

  uint64_t card = has_range ? bm->RangeCardinality(start, end) : bm->Cardinality();
  ReplyU64(ctx, card);
  return VALKEYMODULE_OK;
}

// RB.MIN key
int CmdMin(ValkeyModuleCtx* ctx, ValkeyModuleString** argv, int argc) {
  if (argc != 2) return ValkeyModule_WrongArity(ctx);
  ValkeyModule_AutoMemory(ctx);

  const RoaringBitmap* bm = nullptr;
  if (!OpenBitmapRead(ctx, argv[1], &bm)) return VALKEYMODULE_OK;
  uint64_t v = 0;
  if (!bm || !bm->Min(&v)) return ValkeyModule_ReplyWithNull(ctx);
  ReplyU64(ctx, v);
  return VALKEYMODULE_OK;
}

// RB.MAX key
int CmdMax(ValkeyModuleCtx* ctx, ValkeyModuleString** argv, int argc) {
  if (argc != 2) return ValkeyModule_WrongArity(ctx);
  ValkeyModule_AutoMemory(ctx);

  const RoaringBitmap* bm = nullptr;
  if (!OpenBitmapRead(ctx, argv[1], &bm)) return VALKEYMODULE_OK;
  uint64_t v = 0;
  if (!bm || !bm->Max(&v)) return ValkeyModule_ReplyWithNull(ctx);
  ReplyU64(ctx, v);
  return VALKEYMODULE_OK;
}

// RB.RANK key val
int CmdRank(ValkeyModuleCtx* ctx, ValkeyModuleString** argv, int argc) {
  if (argc != 3) return ValkeyModule_WrongArity(ctx);
  ValkeyModule_AutoMemory(ctx);

  uint64_t val = 0;
  if (!ParseU64(argv[2], &val)) {
    return ValkeyModule_ReplyWithError(ctx, "ERR value is not an unsigned 64-bit integer");
  }

  const RoaringBitmap* bm = nullptr;
  if (!OpenBitmapRead(ctx, argv[1], &bm)) return VALKEYMODULE_OK;
  if (!bm) return ValkeyModule_ReplyWithLongLong(ctx, 0);
  ReplyU64(ctx, bm->Rank(val));
  return VALKEYMODULE_OK;
}

// RB.SELECT key rank
int CmdSelect(ValkeyModuleCtx* ctx, ValkeyModuleString** argv, int argc) {
  if (argc != 3) return ValkeyModule_WrongArity(ctx);
  ValkeyModule_AutoMemory(ctx);

  uint64_t rank = 0;
  if (!ParseU64(argv[2], &rank)) {
    return ValkeyModule_ReplyWithError(ctx, "ERR rank is not an unsigned 64-bit integer");
  }

  const RoaringBitmap* bm = nullptr;
  if (!OpenBitmapRead(ctx, argv[1], &bm)) return VALKEYMODULE_OK;
  uint64_t out = 0;
  if (!bm || !bm->Select(rank, &out)) return ValkeyModule_ReplyWithNull(ctx);
  ReplyU64(ctx, out);
  return VALKEYMODULE_OK;
}

// RB.NEXT key val
int CmdNext(ValkeyModuleCtx* ctx, ValkeyModuleString** argv, int argc) {
  if (argc != 3) return ValkeyModule_WrongArity(ctx);
  ValkeyModule_AutoMemory(ctx);

  uint64_t val = 0;
  if (!ParseU64(argv[2], &val)) {
    return ValkeyModule_ReplyWithError(ctx, "ERR value is not an unsigned 64-bit integer");
  }

  const RoaringBitmap* bm = nullptr;
  if (!OpenBitmapRead(ctx, argv[1], &bm)) return VALKEYMODULE_OK;
  uint64_t out = 0;
  if (!bm || !bm->Next(val, &out)) return ValkeyModule_ReplyWithNull(ctx);
  ReplyU64(ctx, out);
  return VALKEYMODULE_OK;
}

// RB.PREV key val
int CmdPrev(ValkeyModuleCtx* ctx, ValkeyModuleString** argv, int argc) {
  if (argc != 3) return ValkeyModule_WrongArity(ctx);
  ValkeyModule_AutoMemory(ctx);

  uint64_t val = 0;
  if (!ParseU64(argv[2], &val)) {
    return ValkeyModule_ReplyWithError(ctx, "ERR value is not an unsigned 64-bit integer");
  }

  const RoaringBitmap* bm = nullptr;
  if (!OpenBitmapRead(ctx, argv[1], &bm)) return VALKEYMODULE_OK;
  uint64_t out = 0;
  if (!bm || !bm->Prev(val, &out)) return ValkeyModule_ReplyWithNull(ctx);
  ReplyU64(ctx, out);
  return VALKEYMODULE_OK;
}

// ======================================================================
// Pagination & Scan
// ======================================================================

// RB.RANGE key start end [LIMIT offset count] [REV]
int CmdRange(ValkeyModuleCtx* ctx, ValkeyModuleString** argv, int argc) {
  if (argc < 4) return ValkeyModule_WrongArity(ctx);
  ValkeyModule_AutoMemory(ctx);

  uint64_t start = 0, end = 0;
  if (!ParseU64(argv[2], &start) || !ParseU64(argv[3], &end)) {
    return ValkeyModule_ReplyWithError(ctx, "ERR start and end must be unsigned 64-bit integers");
  }

  uint64_t offset = 0;
  uint64_t limit = kDefaultRangeLimit;
  bool rev = false;
  for (int i = 4; i < argc; i++) {
    auto opt = StrView(argv[i]);
    if (MatchCI(opt, "REV")) {
      rev = true;
    } else if (MatchCI(opt, "LIMIT")) {
      if (i + 2 >= argc) return ValkeyModule_ReplyWithError(ctx, "ERR syntax error in LIMIT");
      if (!ParseU64(argv[i + 1], &offset) || !ParseU64(argv[i + 2], &limit)) {
        return ValkeyModule_ReplyWithError(ctx, "ERR LIMIT offset and count must be unsigned integers");
      }
      if (limit > kMaxRangeLimit) limit = kMaxRangeLimit;
      i += 2;
    } else {
      return ValkeyModule_ReplyWithError(ctx, "ERR syntax error");
    }
  }

  const RoaringBitmap* bm = nullptr;
  if (!OpenBitmapRead(ctx, argv[1], &bm)) return VALKEYMODULE_OK;
  if (!bm || start > end || limit == 0) {
    return ValkeyModule_ReplyWithArray(ctx, 0);
  }

  std::vector<uint64_t> out;
  bm->Range(start, end, offset, limit, rev, &out);
  ValkeyModule_ReplyWithArray(ctx, static_cast<long>(out.size()));
  for (uint64_t v : out) ReplyU64(ctx, v);
  return VALKEYMODULE_OK;
}

// RB.SCAN key cursor [COUNT n] [MIN min] [MAX max]
int CmdScan(ValkeyModuleCtx* ctx, ValkeyModuleString** argv, int argc) {
  if (argc < 3) return ValkeyModule_WrongArity(ctx);
  ValkeyModule_AutoMemory(ctx);

  uint64_t cursor = 0;
  if (!ParseU64(argv[2], &cursor)) {
    return ValkeyModule_ReplyWithError(ctx, "ERR invalid cursor");
  }

  uint64_t count = kDefaultScanCount;
  uint64_t min_val = 0;
  uint64_t max_val = UINT64_MAX;
  for (int i = 3; i < argc; i++) {
    auto opt = StrView(argv[i]);
    if (i + 1 >= argc) return ValkeyModule_ReplyWithError(ctx, "ERR syntax error");
    if (MatchCI(opt, "COUNT")) {
      if (!ParseU64(argv[++i], &count) || count == 0) {
        return ValkeyModule_ReplyWithError(ctx, "ERR COUNT must be a positive integer");
      }
      if (count > kMaxScanCount) count = kMaxScanCount;
    } else if (MatchCI(opt, "MIN")) {
      if (!ParseU64(argv[++i], &min_val)) {
        return ValkeyModule_ReplyWithError(ctx, "ERR MIN must be an unsigned 64-bit integer");
      }
    } else if (MatchCI(opt, "MAX")) {
      if (!ParseU64(argv[++i], &max_val)) {
        return ValkeyModule_ReplyWithError(ctx, "ERR MAX must be an unsigned 64-bit integer");
      }
    } else {
      return ValkeyModule_ReplyWithError(ctx, "ERR syntax error");
    }
  }

  const RoaringBitmap* bm = nullptr;
  if (!OpenBitmapRead(ctx, argv[1], &bm)) return VALKEYMODULE_OK;

  std::vector<uint64_t> out;
  uint64_t next_cursor = 0;
  if (bm) {
    bm->Scan(cursor, count, min_val, max_val, &out, &next_cursor);
  }

  ValkeyModule_ReplyWithArray(ctx, 2);
  ReplyU64String(ctx, next_cursor);
  ValkeyModule_ReplyWithArray(ctx, static_cast<long>(out.size()));
  for (uint64_t v : out) ReplyU64(ctx, v);
  return VALKEYMODULE_OK;
}

// ======================================================================
// Zero-Materialization Set Analytics
// ======================================================================

// RB.OPCARD <AND|OR|XOR|DIFF|ANDNOT|SYMDIFF|ANDOR> k1 [k2 ...]
int CmdOpCard(ValkeyModuleCtx* ctx, ValkeyModuleString** argv, int argc) {
  if (argc < 3) return ValkeyModule_WrongArity(ctx);
  ValkeyModule_AutoMemory(ctx);

  BitmapOpType op;
  if (!ParseOpType(argv[1], false, &op)) {
    return ValkeyModule_ReplyWithError(ctx, "ERR unsupported operation (use AND|OR|XOR|DIFF|ANDNOT|SYMDIFF|ANDOR)");
  }

  std::vector<const RoaringBitmap*> inputs;
  inputs.reserve(static_cast<size_t>(argc - 2));
  for (int i = 2; i < argc; i++) {
    const RoaringBitmap* bm = nullptr;
    if (!OpenBitmapRead(ctx, argv[i], &bm)) return VALKEYMODULE_OK;
    inputs.push_back(bm);
  }

  uint64_t card = BitmapMultiOpCard(op, inputs);
  GetBitmapMetrics().opcards_executed.fetch_add(1, std::memory_order_relaxed);
  ReplyU64(ctx, card);
  return VALKEYMODULE_OK;
}

// RB.INTERSECTS k1 k2
int CmdIntersects(ValkeyModuleCtx* ctx, ValkeyModuleString** argv, int argc) {
  if (argc != 3) return ValkeyModule_WrongArity(ctx);
  ValkeyModule_AutoMemory(ctx);

  const RoaringBitmap* a = nullptr;
  const RoaringBitmap* b = nullptr;
  if (!OpenBitmapRead(ctx, argv[1], &a)) return VALKEYMODULE_OK;
  if (!OpenBitmapRead(ctx, argv[2], &b)) return VALKEYMODULE_OK;
  if (!a || !b) return ValkeyModule_ReplyWithLongLong(ctx, 0);
  return ValkeyModule_ReplyWithLongLong(ctx, BitmapIntersects(*a, *b) ? 1 : 0);
}

// RB.SUBSET k1 k2
int CmdSubset(ValkeyModuleCtx* ctx, ValkeyModuleString** argv, int argc) {
  if (argc != 3) return ValkeyModule_WrongArity(ctx);
  ValkeyModule_AutoMemory(ctx);

  const RoaringBitmap* a = nullptr;
  const RoaringBitmap* b = nullptr;
  if (!OpenBitmapRead(ctx, argv[1], &a)) return VALKEYMODULE_OK;
  if (!OpenBitmapRead(ctx, argv[2], &b)) return VALKEYMODULE_OK;
  if (!a || a->Empty()) return ValkeyModule_ReplyWithLongLong(ctx, 1);
  if (!b) return ValkeyModule_ReplyWithLongLong(ctx, 0);
  return ValkeyModule_ReplyWithLongLong(ctx, BitmapIsSubset(*a, *b) ? 1 : 0);
}

// RB.JACCARD k1 k2
int CmdJaccard(ValkeyModuleCtx* ctx, ValkeyModuleString** argv, int argc) {
  if (argc != 3) return ValkeyModule_WrongArity(ctx);
  ValkeyModule_AutoMemory(ctx);

  const RoaringBitmap* a = nullptr;
  const RoaringBitmap* b = nullptr;
  if (!OpenBitmapRead(ctx, argv[1], &a)) return VALKEYMODULE_OK;
  if (!OpenBitmapRead(ctx, argv[2], &b)) return VALKEYMODULE_OK;

  const RoaringBitmap empty;
  double j = BitmapJaccard(a ? *a : empty, b ? *b : empty);
  char buf[64];
  int n = std::snprintf(buf, sizeof(buf), "%.17g", j);
  return ValkeyModule_ReplyWithStringBuffer(ctx, buf, static_cast<size_t>(n));
}

// ======================================================================
// Materialized Set Operations
// ======================================================================

// RB.OP <AND|OR|XOR|DIFF|ANDNOT|SYMDIFF|ANDOR|NOT> dest k1 [k2 ...]
// For NOT: RB.OP NOT dest k1 [MIN start] [MAX end]
bool ParseNotOpArgs(ValkeyModuleCtx* ctx, ValkeyModuleString** argv, int argc,
                    std::vector<const RoaringBitmap*>* inputs, uint64_t* not_start, uint64_t* not_end) {
  const RoaringBitmap* src = nullptr;
  if (!OpenBitmapRead(ctx, argv[3], &src)) return false;
  inputs->push_back(src);
  bool has_not_max = false;
  for (int i = 4; i < argc; i++) {
    auto opt = StrView(argv[i]);
    if (i + 1 >= argc) {
      ValkeyModule_ReplyWithError(ctx, "ERR syntax error in NOT options");
      return false;
    }
    if (MatchCI(opt, "MIN")) {
      if (!ParseU64(argv[++i], not_start)) {
        ValkeyModule_ReplyWithError(ctx, "ERR MIN must be an unsigned 64-bit integer");
        return false;
      }
    } else if (MatchCI(opt, "MAX")) {
      if (!ParseU64(argv[++i], not_end)) {
        ValkeyModule_ReplyWithError(ctx, "ERR MAX must be an unsigned 64-bit integer");
        return false;
      }
      has_not_max = true;
    } else {
      ValkeyModule_ReplyWithError(ctx, "ERR syntax error in NOT options");
      return false;
    }
  }
  if (!has_not_max) {
    if (!src || !src->Max(not_end)) {
      *not_start = 1;
      *not_end = 0;
    }
  }
  if (*not_start <= *not_end && (*not_end - *not_start) >= kMaxRangeSpan) {
    ValkeyModule_ReplyWithError(ctx, "ERR NOT range span exceeds safety limit");
    return false;
  }
  return true;
}

// Fast path for non-aliased 2-way RB.OP AND overwriting an existing GeminiBitmap destination key
// in place, reusing its container table and 8 KiB BitsetContainer buffers without dict churn.
bool TryInPlaceAndOp(ValkeyModuleCtx* ctx, ValkeyModuleString* dest_name, BitmapOpType op,
                     const std::vector<const RoaringBitmap*>& inputs, bool auto_optimize, uint64_t* out_card) {
  if (op != BitmapOpType::kAnd || inputs.size() != 2 || auto_optimize) return false;
  const RoaringBitmap* a = inputs[0];
  const RoaringBitmap* b = inputs[1];
  if (!a || !b || a->Empty() || b->Empty()) return false;
  auto* dest_key = static_cast<ValkeyModuleKey*>(
      ValkeyModule_OpenKey(ctx, dest_name, VALKEYMODULE_READ | VALKEYMODULE_WRITE));
  const int ktype = ValkeyModule_KeyType(dest_key);
  if (ktype != VALKEYMODULE_KEYTYPE_MODULE || ValkeyModule_ModuleTypeGetType(dest_key) != BitmapModuleType) {
    ValkeyModule_CloseKey(dest_key);
    return false;
  }
  auto* dest_bm = static_cast<RoaringBitmap*>(ValkeyModule_ModuleTypeGetValue(dest_key));
  if (dest_bm == a || dest_bm == b) {
    ValkeyModule_CloseKey(dest_key);
    return false;
  }

  BitmapAndInto(dest_bm, *a, *b);
  const uint64_t card = dest_bm->Cardinality();
  if (card == 0) {
    ValkeyModule_DeleteKey(dest_key);
    ValkeyModule_CloseKey(dest_key);
    NotifyKeyDel(ctx, dest_name);
    SignalModified(ctx, dest_name);
  } else {
    if (ValkeyModule_GetExpire(dest_key) != VALKEYMODULE_NO_EXPIRE) {
      ValkeyModule_SetExpire(dest_key, VALKEYMODULE_NO_EXPIRE);
    }
    ValkeyModule_CloseKey(dest_key);
    SignalModified(ctx, dest_name);
  }
  ValkeyModule_ReplicateVerbatim(ctx);
  GetBitmapMetrics().ops_executed.fetch_add(1, std::memory_order_relaxed);
  *out_card = card;
  return true;
}

int CmdOp(ValkeyModuleCtx* ctx, ValkeyModuleString** argv, int argc) {
  if (ValkeyModule_IsKeysPositionRequest(ctx)) {
    if (argc >= 4) {
      ValkeyModule_KeyAtPosWithFlags(ctx, 2, VALKEYMODULE_CMD_KEY_OW | VALKEYMODULE_CMD_KEY_UPDATE);
      const int read_flags = VALKEYMODULE_CMD_KEY_RO | VALKEYMODULE_CMD_KEY_ACCESS;
      BitmapOpType op;
      if (ParseOpType(argv[1], true, &op) && op == BitmapOpType::kNot) {
        ValkeyModule_KeyAtPosWithFlags(ctx, 3, read_flags);
      } else {
        for (int i = 3; i < argc; i++) ValkeyModule_KeyAtPosWithFlags(ctx, i, read_flags);
      }
    }
    return VALKEYMODULE_OK;
  }

  if (argc < 4) return ValkeyModule_WrongArity(ctx);
  ValkeyModule_AutoMemory(ctx);

  BitmapOpType op;
  if (!ParseOpType(argv[1], true, &op)) {
    return ValkeyModule_ReplyWithError(ctx, "ERR unsupported operation (use AND|OR|XOR|DIFF|ANDNOT|SYMDIFF|ANDOR|NOT)");
  }

  uint64_t not_start = 0;
  uint64_t not_end = 0;
  std::vector<const RoaringBitmap*> inputs;

  if (op == BitmapOpType::kNot) {
    if (!ParseNotOpArgs(ctx, argv, argc, &inputs, &not_start, &not_end)) return VALKEYMODULE_OK;
  } else {
    inputs.reserve(static_cast<size_t>(argc - 3));
    for (int i = 3; i < argc; i++) {
      const RoaringBitmap* bm = nullptr;
      if (!OpenBitmapRead(ctx, argv[i], &bm)) return VALKEYMODULE_OK;
      inputs.push_back(bm);
    }
  }

  const bool auto_optimize = GetBitmapConfig().auto_optimize_on_op.load(std::memory_order_relaxed);
  uint64_t card = 0;
  if (TryInPlaceAndOp(ctx, argv[2], op, inputs, auto_optimize, &card)) {
    ReplyU64(ctx, card);
    return VALKEYMODULE_OK;
  }

  RoaringBitmap* res = BitmapMultiOp(op, inputs, not_start, not_end);
  card = res->Cardinality();
  if (card > 0 && auto_optimize) {
    res->Optimize();
  }

  bool changed = false;
  if (!StoreOrDeleteBitmapKey(ctx, argv[2], res, "ERR failed to store destination bitmap", &changed)) {
    return VALKEYMODULE_OK;
  }

  if (changed) ValkeyModule_ReplicateVerbatim(ctx);
  GetBitmapMetrics().ops_executed.fetch_add(1, std::memory_order_relaxed);
  ReplyU64(ctx, card);
  return VALKEYMODULE_OK;
}

// ======================================================================
// Admin, Optimization & Wire Interop
// ======================================================================

// RB.OPTIMIZE key
int CmdOptimize(ValkeyModuleCtx* ctx, ValkeyModuleString** argv, int argc) {
  if (argc != 2) return ValkeyModule_WrongArity(ctx);
  ValkeyModule_AutoMemory(ctx);

  ValkeyModuleKey* key = nullptr;
  RoaringBitmap* bm = nullptr;
  if (!OpenBitmapWrite(ctx, argv[1], false, &key, &bm)) return VALKEYMODULE_OK;
  if (!bm) {
    ValkeyModule_CloseKey(key);
    ValkeyModule_ReplyWithArray(ctx, 2);
    ValkeyModule_ReplyWithLongLong(ctx, 0);
    ValkeyModule_ReplyWithLongLong(ctx, 0);
    return VALKEYMODULE_OK;
  }

  size_t before = bm->MemoryUsage(true);
  bool changed = bm->Optimize();
  size_t after = bm->MemoryUsage(true);
  ValkeyModule_CloseKey(key);
  if (changed) SignalModified(ctx, argv[1]);
  GetBitmapMetrics().optimizes_executed.fetch_add(1, std::memory_order_relaxed);

  ValkeyModule_ReplyWithArray(ctx, 2);
  ValkeyModule_ReplyWithLongLong(ctx, static_cast<long long>(before));
  ValkeyModule_ReplyWithLongLong(ctx, static_cast<long long>(after));
  return VALKEYMODULE_OK;
}

// RB.STAT key
int CmdStat(ValkeyModuleCtx* ctx, ValkeyModuleString** argv, int argc) {
  if (argc != 2) return ValkeyModule_WrongArity(ctx);
  ValkeyModule_AutoMemory(ctx);

  const RoaringBitmap* bm = nullptr;
  if (!OpenBitmapRead(ctx, argv[1], &bm)) return VALKEYMODULE_OK;
  if (!bm) return ValkeyModule_ReplyWithNull(ctx);

  BitmapStat st = bm->GetStat(true);
  long pairs = st.has_min_max ? 9 : 7;
  ValkeyModule_ReplyWithMap(ctx, pairs);
  ValkeyModule_ReplyWithSimpleString(ctx, "cardinality");
  ReplyU64(ctx, st.cardinality);
  ValkeyModule_ReplyWithSimpleString(ctx, "bit_width");
  ValkeyModule_ReplyWithLongLong(ctx, st.bit_width);
  ValkeyModule_ReplyWithSimpleString(ctx, "num_shards");
  ReplyU64(ctx, st.num_shards);
  ValkeyModule_ReplyWithSimpleString(ctx, "containers_array");
  ReplyU64(ctx, st.containers_array);
  ValkeyModule_ReplyWithSimpleString(ctx, "containers_bitset");
  ReplyU64(ctx, st.containers_bitset);
  ValkeyModule_ReplyWithSimpleString(ctx, "containers_run");
  ReplyU64(ctx, st.containers_run);
  ValkeyModule_ReplyWithSimpleString(ctx, "memory_bytes");
  ReplyU64(ctx, static_cast<uint64_t>(st.memory_bytes));
  if (st.has_min_max) {
    ValkeyModule_ReplyWithSimpleString(ctx, "min");
    ReplyU64(ctx, st.min_val);
    ValkeyModule_ReplyWithSimpleString(ctx, "max");
    ReplyU64(ctx, st.max_val);
  }
  return VALKEYMODULE_OK;
}

// RB.EXPORT key
int CmdExport(ValkeyModuleCtx* ctx, ValkeyModuleString** argv, int argc) {
  if (argc != 2) return ValkeyModule_WrongArity(ctx);
  ValkeyModule_AutoMemory(ctx);

  const RoaringBitmap* bm = nullptr;
  if (!OpenBitmapRead(ctx, argv[1], &bm)) return VALKEYMODULE_OK;
  if (!bm) return ValkeyModule_ReplyWithNull(ctx);

  std::string enc = EncodeBitmap(*bm);
  GetBitmapMetrics().exports_executed.fetch_add(1, std::memory_order_relaxed);
  return ValkeyModule_ReplyWithStringBuffer(ctx, enc.data(), enc.size());
}

// RB.IMPORT key bytes
int CmdImport(ValkeyModuleCtx* ctx, ValkeyModuleString** argv, int argc) {
  if (argc != 3) return ValkeyModule_WrongArity(ctx);
  ValkeyModule_AutoMemory(ctx);

  auto sv = StrView(argv[2]);
  RoaringBitmap* bm = DecodeBitmap(sv.data(), sv.size());
  if (!bm) {
    return ValkeyModule_ReplyWithError(ctx, "ERR invalid or corrupted bitmap payload");
  }

  bool changed = false;
  if (!StoreOrDeleteBitmapKey(ctx, argv[1], bm, "ERR failed to import bitmap", &changed)) {
    return VALKEYMODULE_OK;
  }

  if (changed) ValkeyModule_ReplicateVerbatim(ctx);
  GetBitmapMetrics().imports_executed.fetch_add(1, std::memory_order_relaxed);
  return ValkeyModule_ReplyWithSimpleString(ctx, "OK");
}

// RB.LOADCHUNK key chunk (used by AOF rewrite)
int CmdLoadChunk(ValkeyModuleCtx* ctx, ValkeyModuleString** argv, int argc) {
  if (argc != 3) return ValkeyModule_WrongArity(ctx);
  ValkeyModule_AutoMemory(ctx);

  auto sv = StrView(argv[2]);
  DecodedBitmapChunk chunk;
  if (!DecodeBitmapChunk(sv.data(), sv.size(), &chunk)) {
    return ValkeyModule_ReplyWithError(ctx, "ERR invalid bitmap chunk");
  }

  ValkeyModuleKey* key = nullptr;
  RoaringBitmap* bm = nullptr;
  if (!OpenBitmapWrite(ctx, argv[1], false, &key, &bm)) return VALKEYMODULE_OK;

  bool modified = false;
  bool deleted = false;
  if (!bm) {
    if (!chunk.records.empty()) {
      void* mem = RMAlloc(sizeof(RoaringBitmap));
      auto* created = new (mem) RoaringBitmap();
      ApplyDecodedBitmapChunk(created, &chunk);
      if (created->Empty()) {
        DestroyBitmap(created);
      } else {
        if (ValkeyModule_ModuleTypeSetValue(key, BitmapModuleType, created) != VALKEYMODULE_OK) {
          DestroyBitmap(created);
          ValkeyModule_CloseKey(key);
          return ValkeyModule_ReplyWithError(ctx, "ERR failed to create bitmap key");
        }
        modified = true;
      }
    }
  } else if (chunk.reset || !chunk.records.empty()) {
    modified = ApplyDecodedBitmapChunk(bm, &chunk);
    if (modified && bm->Empty()) {
      ValkeyModule_DeleteKey(key);
      deleted = true;
    }
  }

  ValkeyModule_CloseKey(key);
  if (deleted) NotifyKeyDel(ctx, argv[1]);
  if (modified) {
    SignalModified(ctx, argv[1]);
    ValkeyModule_ReplicateVerbatim(ctx);
  }
  GetBitmapMetrics().loadchunks_executed.fetch_add(1, std::memory_order_relaxed);
  return ValkeyModule_ReplyWithSimpleString(ctx, "OK");
}

// Helper to register Redis 7 / Valkey 9 KeySpecs for multi-key commands.
int RegisterOpInfo(ValkeyModuleCtx* ctx) {

  // RB.OP <op> dest k1 [k2 ...]
  // NOTE: Do NOT attach a static FK_RANGE(pos=3..-1) key_spec here, because
  // `RB.OP NOT dest src [MIN s] [MAX e]` has non-key option arguments after
  // `src`. Leaving key_specs unset lets Redis 7 / Valkey 9 delegate key
  // extraction to `getkeys-api` in CmdOp for Cluster, ACLs, and COMMAND GETKEYS.
  if (ValkeyModuleCommand* cmd = ValkeyModule_GetCommand(ctx, "RB.OP")) {
    ValkeyModuleCommandInfo info = {};
    info.version = VALKEYMODULE_COMMAND_INFO_VERSION;
    info.arity = -4;
    if (ValkeyModule_SetCommandInfo(cmd, &info) == VALKEYMODULE_ERR) return VALKEYMODULE_ERR;
  }

  return VALKEYMODULE_OK;
}

}  // namespace

int RegisterBitmapCommands(ValkeyModuleCtx* ctx) {
  struct CmdDef {
    const char* name;
    ValkeyModuleCmdFunc fn;
    const char* flags;
    int firstkey;
    int lastkey;
    int keystep;
  };

  const CmdDef defs[] = {
      {"RB.ADD",        CmdAdd,        "write deny-oom",              1, 1, 1},
      {"RB.REM",        CmdRem,        "write",                       1, 1, 1},
      {"RB.SET",        CmdSet,        "write deny-oom",              1, 1, 1},
      {"RB.FLIP",       CmdFlip,       "write deny-oom",              1, 1, 1},
      {"RB.SETRANGE",   CmdSetRange,   "write deny-oom",              1, 1, 1},
      {"RB.CLEARRANGE", CmdClearRange, "write",                       1, 1, 1},
      {"RB.FLIPRANGE",  CmdFlipRange,  "write deny-oom",              1, 1, 1},
      {"RB.GET",        CmdGet,        "readonly fast",               1, 1, 1},
      {"RB.MGET",       CmdMGet,       "readonly fast",               1, 1, 1},
      {"RB.EXISTS",     CmdMGet,       "readonly fast",               1, 1, 1},
      {"RB.CARD",       CmdCard,       "readonly",                    1, 1, 1},
      {"RB.MIN",        CmdMin,        "readonly fast",               1, 1, 1},
      {"RB.MAX",        CmdMax,        "readonly fast",               1, 1, 1},
      {"RB.RANK",       CmdRank,       "readonly",                    1, 1, 1},
      {"RB.SELECT",     CmdSelect,     "readonly",                    1, 1, 1},
      {"RB.NEXT",       CmdNext,       "readonly fast",               1, 1, 1},
      {"RB.PREV",       CmdPrev,       "readonly fast",               1, 1, 1},
      {"RB.RANGE",      CmdRange,      "readonly",                    1, 1, 1},
      {"RB.SCAN",       CmdScan,       "readonly",                    1, 1, 1},
      {"RB.OPCARD",     CmdOpCard,     "readonly",                    2, -1, 1},
      {"RB.INTERSECTS", CmdIntersects, "readonly",                    1, 2, 1},
      {"RB.SUBSET",     CmdSubset,     "readonly",                    1, 2, 1},
      {"RB.JACCARD",    CmdJaccard,    "readonly",                    1, 2, 1},
      {"RB.OP",         CmdOp,         "write deny-oom getkeys-api",  0, 0, 0},
      {"RB.OPTIMIZE",   CmdOptimize,   "write",                       1, 1, 1},
      {"RB.STAT",       CmdStat,       "readonly",                    1, 1, 1},
      {"RB.EXPORT",     CmdExport,     "readonly",                    1, 1, 1},
      {"RB.IMPORT",     CmdImport,     "write deny-oom",              1, 1, 1},
      {"RB.LOADCHUNK",  CmdLoadChunk,  "write deny-oom",              1, 1, 1},
  };

  for (const auto& d : defs) {
    if (ValkeyModule_CreateCommand(ctx, d.name, d.fn, d.flags, d.firstkey, d.lastkey, d.keystep) == VALKEYMODULE_ERR) {
      return VALKEYMODULE_ERR;
    }
    if (d.fn != CmdOp) {
      uint64_t flags = VALKEYMODULE_CMD_KEY_RO | VALKEYMODULE_CMD_KEY_ACCESS;
      if (std::strstr(d.flags, "write")) {
        flags = (d.fn == CmdImport ? VALKEYMODULE_CMD_KEY_OW : VALKEYMODULE_CMD_KEY_RW) |
                VALKEYMODULE_CMD_KEY_UPDATE;
      }
      if (gemini::SetRangeKeySpec(ctx, d.name, d.firstkey, d.lastkey, d.keystep, flags,
                                  d.fn == CmdOpCard ? -3 : 0) != VALKEYMODULE_OK) {
        return VALKEYMODULE_ERR;
      }
    }
    if (ValkeyModuleCommand* cmd = ValkeyModule_GetCommand(ctx, d.name)) {
      bool is_write = (std::strstr(d.flags, "write") != nullptr);
      bool is_fast = (std::strstr(d.flags, "fast") != nullptr);
      const char* cats = is_write ? (is_fast ? "write bitmap fast" : "write bitmap slow")
                                  : (is_fast ? "read bitmap fast" : "read bitmap slow");
      if (ValkeyModule_SetCommandACLCategories(cmd, cats) != VALKEYMODULE_OK) return VALKEYMODULE_ERR;
    }
  }
  return RegisterOpInfo(ctx);
}

}  // namespace gemini_bitmap
