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
#include "rm_alloc.h"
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

std::string_view StrView(RedisModuleString* s) {
  size_t len = 0;
  const char* p = RedisModule_StringPtrLen(s, &len);
  return std::string_view(p, len);
}

bool ParseU64(RedisModuleString* s, uint64_t* out) {
  auto sv = StrView(s);
  if (sv.empty() || sv[0] == '-' || sv[0] == '+') return false;
  uint64_t val = 0;
  auto res = std::from_chars(sv.data(), sv.data() + sv.size(), val);
  if (res.ec != std::errc{} || res.ptr != sv.data() + sv.size()) return false;
  *out = val;
  return true;
}

void ReplyU64(RedisModuleCtx* ctx, uint64_t v) {
  if (v <= static_cast<uint64_t>(LLONG_MAX)) {
    RedisModule_ReplyWithLongLong(ctx, static_cast<long long>(v));
  } else {
    char buf[32];
    int n = std::snprintf(buf, sizeof(buf), "%llu", static_cast<unsigned long long>(v));
    RedisModule_ReplyWithStringBuffer(ctx, buf, static_cast<size_t>(n));
  }
}

void ReplyU64String(RedisModuleCtx* ctx, uint64_t v) {
  char buf[32];
  int n = std::snprintf(buf, sizeof(buf), "%llu", static_cast<unsigned long long>(v));
  RedisModule_ReplyWithStringBuffer(ctx, buf, static_cast<size_t>(n));
}

// Open existing key for read. Sets *out = nullptr if key does not exist.
// Returns false if key holds a different type (and replies with WRONGTYPE).
bool OpenBitmapRead(RedisModuleCtx* ctx, RedisModuleString* key_name, const RoaringBitmap** out) {
  *out = nullptr;
  auto* key = static_cast<RedisModuleKey*>(RedisModule_OpenKey(ctx, key_name, REDISMODULE_READ));
  int type = RedisModule_KeyType(key);
  if (type == REDISMODULE_KEYTYPE_EMPTY) {
    RedisModule_CloseKey(key);
    return true;
  }
  if (type != REDISMODULE_KEYTYPE_MODULE || RedisModule_ModuleTypeGetType(key) != BitmapModuleType) {
    RedisModule_CloseKey(key);
    RedisModule_ReplyWithError(ctx, REDISMODULE_ERRORMSG_WRONGTYPE);
    return false;
  }
  *out = static_cast<const RoaringBitmap*>(RedisModule_ModuleTypeGetValue(key));
  RedisModule_CloseKey(key);
  return true;
}

// Open key for write, optionally creating a new RoaringBitmap if empty.
// Caller must close `*out_key`. Returns false on WRONGTYPE (error already replied).
bool OpenBitmapWrite(RedisModuleCtx* ctx, RedisModuleString* key_name, bool create_if_empty,
                     RedisModuleKey** out_key, RoaringBitmap** out_bm) {
  *out_key = static_cast<RedisModuleKey*>(RedisModule_OpenKey(ctx, key_name, REDISMODULE_READ | REDISMODULE_WRITE));
  int type = RedisModule_KeyType(*out_key);
  if (type == REDISMODULE_KEYTYPE_EMPTY) {
    if (!create_if_empty) {
      *out_bm = nullptr;
      return true;
    }
    void* mem = RMAlloc(sizeof(RoaringBitmap));
    auto* bm = new (mem) RoaringBitmap();
    if (RedisModule_ModuleTypeSetValue(*out_key, BitmapModuleType, bm) != REDISMODULE_OK) {
      DestroyBitmap(bm);
      RedisModule_CloseKey(*out_key);
      *out_key = nullptr;
      RedisModule_ReplyWithError(ctx, "ERR failed to create bitmap key");
      return false;
    }
    *out_bm = bm;
    return true;
  }
  if (type != REDISMODULE_KEYTYPE_MODULE || RedisModule_ModuleTypeGetType(*out_key) != BitmapModuleType) {
    RedisModule_CloseKey(*out_key);
    *out_key = nullptr;
    RedisModule_ReplyWithError(ctx, REDISMODULE_ERRORMSG_WRONGTYPE);
    return false;
  }
  *out_bm = static_cast<RoaringBitmap*>(RedisModule_ModuleTypeGetValue(*out_key));
  return true;
}

void NotifyKeyDel(RedisModuleCtx* ctx, RedisModuleString* key_name) {
  if (RedisModule_NotifyKeyspaceEvent) {
    RedisModule_NotifyKeyspaceEvent(ctx, REDISMODULE_NOTIFY_GENERIC, "del", key_name);
  }
}

void SignalModified(RedisModuleCtx* ctx, RedisModuleString* key_name) {
  if (RedisModule_SignalModifiedKey) {
    RedisModule_SignalModifiedKey(ctx, key_name);
  }
}

// Unified overwrite/delete path for RB.OP and RB.IMPORT.
// Takes ownership of `res` (destroys it if empty or on error).
// When an existing key is removed (either deleted because the new result is empty,
// or overwritten with a new bitmap), the old key handle is closed and a generic
// "del" keyspace notification is emitted BEFORE installing the new bitmap so
// listeners (such as Search and TimeSeries) never observe the new type on delete.
bool StoreOrDeleteBitmapKey(RedisModuleCtx* ctx, RedisModuleString* key_name, RoaringBitmap* res,
                            const char* err_msg, bool* out_changed = nullptr) {
  const bool has_value = (res != nullptr && !res->Empty());
  if (!has_value && res != nullptr) {
    DestroyBitmap(res);
    res = nullptr;
  }

  auto* key = static_cast<RedisModuleKey*>(
      RedisModule_OpenKey(ctx, key_name, REDISMODULE_READ | REDISMODULE_WRITE));
  const bool existed = (RedisModule_KeyType(key) != REDISMODULE_KEYTYPE_EMPTY);
  if (existed) {
    RedisModule_DeleteKey(key);
  }

  if (!has_value) {
    RedisModule_CloseKey(key);
    if (existed) {
      NotifyKeyDel(ctx, key_name);
      SignalModified(ctx, key_name);
    }
    if (out_changed) *out_changed = existed;
    return true;
  }

  if (existed) {
    RedisModule_CloseKey(key);
    NotifyKeyDel(ctx, key_name);
    key = static_cast<RedisModuleKey*>(
        RedisModule_OpenKey(ctx, key_name, REDISMODULE_READ | REDISMODULE_WRITE));
  }
  if (RedisModule_ModuleTypeSetValue(key, BitmapModuleType, res) != REDISMODULE_OK) {
    DestroyBitmap(res);
    RedisModule_CloseKey(key);
    if (existed) SignalModified(ctx, key_name);
    RedisModule_ReplyWithError(ctx, err_msg);
    return false;
  }
  RedisModule_CloseKey(key);
  SignalModified(ctx, key_name);
  if (out_changed) *out_changed = true;
  return true;
}

bool ParseOpType(RedisModuleString* s, bool allow_not, BitmapOpType* out) {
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
int CmdAdd(RedisModuleCtx* ctx, RedisModuleString** argv, int argc) {
  if (argc < 3) return RedisModule_WrongArity(ctx);
  RedisModule_AutoMemory(ctx);

  std::vector<uint64_t> vals;
  vals.reserve(static_cast<size_t>(argc - 2));
  for (int i = 2; i < argc; i++) {
    uint64_t v = 0;
    if (!ParseU64(argv[i], &v)) {
      return RedisModule_ReplyWithError(ctx, "ERR offset is not an unsigned 64-bit integer");
    }
    vals.push_back(v);
  }

  RedisModuleKey* key = nullptr;
  RoaringBitmap* bm = nullptr;
  if (!OpenBitmapWrite(ctx, argv[1], true, &key, &bm)) return REDISMODULE_OK;

  uint64_t added = vals.size() == 1 ? bm->Add(vals.front()) :
      ApplyBatch(*bm, vals.size(), [&](size_t i) { return vals[i]; }, [](size_t, bool) { return true; });
  RedisModule_CloseKey(key);
  if (added > 0) {
    SignalModified(ctx, argv[1]);
    RedisModule_ReplicateVerbatim(ctx);
  }
  ReplyU64(ctx, added);
  return REDISMODULE_OK;
}

// RB.REM key v1 [v2 ...]
int CmdRem(RedisModuleCtx* ctx, RedisModuleString** argv, int argc) {
  if (argc < 3) return RedisModule_WrongArity(ctx);
  RedisModule_AutoMemory(ctx);

  std::vector<uint64_t> vals;
  vals.reserve(static_cast<size_t>(argc - 2));
  for (int i = 2; i < argc; i++) {
    uint64_t v = 0;
    if (!ParseU64(argv[i], &v)) {
      return RedisModule_ReplyWithError(ctx, "ERR offset is not an unsigned 64-bit integer");
    }
    vals.push_back(v);
  }

  RedisModuleKey* key = nullptr;
  RoaringBitmap* bm = nullptr;
  if (!OpenBitmapWrite(ctx, argv[1], false, &key, &bm)) return REDISMODULE_OK;
  if (!bm) {
    RedisModule_CloseKey(key);
    return RedisModule_ReplyWithLongLong(ctx, 0);
  }

  uint64_t removed = vals.size() == 1 ? bm->Remove(vals.front()) :
      ApplyBatch(*bm, vals.size(), [&](size_t i) { return vals[i]; }, [](size_t, bool) { return false; });
  bool deleted = false;
  if (removed > 0 && bm->Empty()) {
    RedisModule_DeleteKey(key);
    deleted = true;
  }
  RedisModule_CloseKey(key);
  if (deleted) NotifyKeyDel(ctx, argv[1]);
  if (removed > 0) {
    SignalModified(ctx, argv[1]);
    RedisModule_ReplicateVerbatim(ctx);
  }
  ReplyU64(ctx, removed);
  return REDISMODULE_OK;
}

// RB.SET key offset bit [offset bit ...]
// Single pair: returns previous bit value (0 or 1, like SETBIT).
// Multiple pairs: returns count of bits whose value actually changed.
int CmdSet(RedisModuleCtx* ctx, RedisModuleString** argv, int argc) {
  if (argc < 4 || ((argc - 2) % 2) != 0) return RedisModule_WrongArity(ctx);
  RedisModule_AutoMemory(ctx);

  struct Pair { uint64_t off; int bit; };
  std::vector<Pair> pairs;
  pairs.reserve(static_cast<size_t>((argc - 2) / 2));
  bool any_one = false;
  for (int i = 2; i < argc; i += 2) {
    uint64_t off = 0;
    uint64_t b = 0;
    if (!ParseU64(argv[i], &off)) {
      return RedisModule_ReplyWithError(ctx, "ERR offset is not an unsigned 64-bit integer");
    }
    if (!ParseU64(argv[i + 1], &b) || b > 1) {
      return RedisModule_ReplyWithError(ctx, "ERR bit must be 0 or 1");
    }
    if (b == 1) any_one = true;
    pairs.push_back(Pair{off, static_cast<int>(b)});
  }

  RedisModuleKey* key = nullptr;
  RoaringBitmap* bm = nullptr;
  if (!OpenBitmapWrite(ctx, argv[1], false, &key, &bm)) return REDISMODULE_OK;
  if (!bm && !any_one) {
    RedisModule_CloseKey(key);
    return RedisModule_ReplyWithLongLong(ctx, 0);
  }

  if (pairs.size() == 1) {
    if (!bm) {
      // pairs[0].bit == 1 because !any_one returned above.
      void* mem = RMAlloc(sizeof(RoaringBitmap));
      auto* created = new (mem) RoaringBitmap();
      created->Add(pairs[0].off);
      if (RedisModule_ModuleTypeSetValue(key, BitmapModuleType, created) != REDISMODULE_OK) {
        DestroyBitmap(created);
        RedisModule_CloseKey(key);
        return RedisModule_ReplyWithError(ctx, "ERR failed to create bitmap key");
      }
      RedisModule_CloseKey(key);
      SignalModified(ctx, argv[1]);
      RedisModule_ReplicateVerbatim(ctx);
      return RedisModule_ReplyWithLongLong(ctx, 0);
    }
    bool prev = bm->Contains(pairs[0].off);
    bool changed = false;
    if (pairs[0].bit == 1) changed = bm->Add(pairs[0].off);
    else changed = bm->Remove(pairs[0].off);
    bool deleted = false;
    if (changed && bm->Empty()) {
      RedisModule_DeleteKey(key);
      deleted = true;
    }
    RedisModule_CloseKey(key);
    if (deleted) NotifyKeyDel(ctx, argv[1]);
    if (changed) {
      SignalModified(ctx, argv[1]);
      RedisModule_ReplicateVerbatim(ctx);
    }
    return RedisModule_ReplyWithLongLong(ctx, prev ? 1 : 0);
  }

  bool net_changed = false;
  if (!bm) {
    void* mem = RMAlloc(sizeof(RoaringBitmap));
    auto* created = new (mem) RoaringBitmap();
    uint64_t changed_cnt = ApplyBatch(*created, pairs.size(), [&](size_t i) { return pairs[i].off; },
                                      [&](size_t i, bool) { return pairs[i].bit != 0; }, &net_changed);
    if (!net_changed || created->Empty()) {
      DestroyBitmap(created);
      RedisModule_CloseKey(key);
      ReplyU64(ctx, changed_cnt);
      return REDISMODULE_OK;
    }
    if (RedisModule_ModuleTypeSetValue(key, BitmapModuleType, created) != REDISMODULE_OK) {
      DestroyBitmap(created);
      RedisModule_CloseKey(key);
      return RedisModule_ReplyWithError(ctx, "ERR failed to create bitmap key");
    }
    RedisModule_CloseKey(key);
    SignalModified(ctx, argv[1]);
    RedisModule_ReplicateVerbatim(ctx);
    ReplyU64(ctx, changed_cnt);
    return REDISMODULE_OK;
  }

  uint64_t changed_cnt = ApplyBatch(*bm, pairs.size(), [&](size_t i) { return pairs[i].off; },
                                    [&](size_t i, bool) { return pairs[i].bit != 0; }, &net_changed);
  bool deleted = false;
  if (net_changed && bm->Empty()) {
    RedisModule_DeleteKey(key);
    deleted = true;
  }
  RedisModule_CloseKey(key);
  if (deleted) NotifyKeyDel(ctx, argv[1]);
  if (net_changed) {
    SignalModified(ctx, argv[1]);
    RedisModule_ReplicateVerbatim(ctx);
  }
  ReplyU64(ctx, changed_cnt);
  return REDISMODULE_OK;
}

// RB.FLIP key v1 [v2 ...]
int CmdFlip(RedisModuleCtx* ctx, RedisModuleString** argv, int argc) {
  if (argc < 3) return RedisModule_WrongArity(ctx);
  RedisModule_AutoMemory(ctx);

  std::vector<uint64_t> vals;
  vals.reserve(static_cast<size_t>(argc - 2));
  for (int i = 2; i < argc; i++) {
    uint64_t v = 0;
    if (!ParseU64(argv[i], &v)) {
      return RedisModule_ReplyWithError(ctx, "ERR offset is not an unsigned 64-bit integer");
    }
    vals.push_back(v);
  }

  RedisModuleKey* key = nullptr;
  RoaringBitmap* bm = nullptr;
  if (!OpenBitmapWrite(ctx, argv[1], false, &key, &bm)) return REDISMODULE_OK;

  if (vals.size() == 1) {
    if (!bm) {
      void* mem = RMAlloc(sizeof(RoaringBitmap));
      auto* created = new (mem) RoaringBitmap();
      created->Add(vals[0]);
      if (RedisModule_ModuleTypeSetValue(key, BitmapModuleType, created) != REDISMODULE_OK) {
        DestroyBitmap(created);
        RedisModule_CloseKey(key);
        return RedisModule_ReplyWithError(ctx, "ERR failed to create bitmap key");
      }
      RedisModule_CloseKey(key);
      SignalModified(ctx, argv[1]);
      RedisModule_ReplicateVerbatim(ctx);
      return RedisModule_ReplyWithLongLong(ctx, 1);
    }
    bool now_set = bm->Flip(vals[0]);
    bool deleted = false;
    if (bm->Empty()) {
      RedisModule_DeleteKey(key);
      deleted = true;
    }
    RedisModule_CloseKey(key);
    if (deleted) NotifyKeyDel(ctx, argv[1]);
    SignalModified(ctx, argv[1]);
    RedisModule_ReplicateVerbatim(ctx);
    return RedisModule_ReplyWithLongLong(ctx, now_set ? 1 : 0);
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
      RedisModule_CloseKey(key);
    } else {
      if (RedisModule_ModuleTypeSetValue(key, BitmapModuleType, created) != REDISMODULE_OK) {
        DestroyBitmap(created);
        RedisModule_CloseKey(key);
        return RedisModule_ReplyWithError(ctx, "ERR failed to create bitmap key");
      }
      RedisModule_CloseKey(key);
      SignalModified(ctx, argv[1]);
      RedisModule_ReplicateVerbatim(ctx);
    }
    RedisModule_ReplyWithArray(ctx, static_cast<long>(vals.size()));
    for (auto bit : replies) RedisModule_ReplyWithLongLong(ctx, bit);
    return REDISMODULE_OK;
  }

  ApplyBatch(*bm, vals.size(), [&](size_t i) { return vals[i]; },
             [&](size_t i, bool prev) {
               replies[i] = !prev;
               return !prev;
             },
             &net_changed);
  bool deleted = false;
  if (net_changed && bm->Empty()) {
    RedisModule_DeleteKey(key);
    deleted = true;
  }
  RedisModule_CloseKey(key);
  if (deleted) NotifyKeyDel(ctx, argv[1]);
  if (net_changed) {
    SignalModified(ctx, argv[1]);
    RedisModule_ReplicateVerbatim(ctx);
  }
  RedisModule_ReplyWithArray(ctx, static_cast<long>(vals.size()));
  for (auto bit : replies) RedisModule_ReplyWithLongLong(ctx, bit);
  return REDISMODULE_OK;
}

// ======================================================================
// Range Write Commands
// ======================================================================

// RB.SETRANGE key start end
int CmdSetRange(RedisModuleCtx* ctx, RedisModuleString** argv, int argc) {
  if (argc != 4) return RedisModule_WrongArity(ctx);
  RedisModule_AutoMemory(ctx);

  uint64_t start = 0, end = 0;
  if (!ParseU64(argv[2], &start) || !ParseU64(argv[3], &end)) {
    return RedisModule_ReplyWithError(ctx, "ERR start and end must be unsigned 64-bit integers");
  }
  if (start > end) {
    return RedisModule_ReplyWithError(ctx, "ERR start must be <= end");
  }
  if (end - start >= kMaxRangeSpan) {
    return RedisModule_ReplyWithError(ctx, "ERR range span exceeds safety limit");
  }

  RedisModuleKey* key = nullptr;
  RoaringBitmap* bm = nullptr;
  if (!OpenBitmapWrite(ctx, argv[1], true, &key, &bm)) return REDISMODULE_OK;

  uint64_t added = bm->AddRange(start, end);
  RedisModule_CloseKey(key);
  if (added > 0) {
    SignalModified(ctx, argv[1]);
    RedisModule_ReplicateVerbatim(ctx);
  }
  ReplyU64(ctx, added);
  return REDISMODULE_OK;
}

// RB.CLEARRANGE key start end
int CmdClearRange(RedisModuleCtx* ctx, RedisModuleString** argv, int argc) {
  if (argc != 4) return RedisModule_WrongArity(ctx);
  RedisModule_AutoMemory(ctx);

  uint64_t start = 0, end = 0;
  if (!ParseU64(argv[2], &start) || !ParseU64(argv[3], &end)) {
    return RedisModule_ReplyWithError(ctx, "ERR start and end must be unsigned 64-bit integers");
  }
  if (start > end) {
    return RedisModule_ReplyWithError(ctx, "ERR start must be <= end");
  }

  RedisModuleKey* key = nullptr;
  RoaringBitmap* bm = nullptr;
  if (!OpenBitmapWrite(ctx, argv[1], false, &key, &bm)) return REDISMODULE_OK;
  if (!bm) {
    RedisModule_CloseKey(key);
    return RedisModule_ReplyWithLongLong(ctx, 0);
  }

  uint64_t removed = bm->RemoveRange(start, end);
  bool deleted = false;
  if (removed > 0 && bm->Empty()) {
    RedisModule_DeleteKey(key);
    deleted = true;
  }
  RedisModule_CloseKey(key);
  if (deleted) NotifyKeyDel(ctx, argv[1]);
  if (removed > 0) {
    SignalModified(ctx, argv[1]);
    RedisModule_ReplicateVerbatim(ctx);
  }
  ReplyU64(ctx, removed);
  return REDISMODULE_OK;
}

// RB.FLIPRANGE key start end
int CmdFlipRange(RedisModuleCtx* ctx, RedisModuleString** argv, int argc) {
  if (argc != 4) return RedisModule_WrongArity(ctx);
  RedisModule_AutoMemory(ctx);

  uint64_t start = 0, end = 0;
  if (!ParseU64(argv[2], &start) || !ParseU64(argv[3], &end)) {
    return RedisModule_ReplyWithError(ctx, "ERR start and end must be unsigned 64-bit integers");
  }
  if (start > end) {
    return RedisModule_ReplyWithError(ctx, "ERR start must be <= end");
  }
  if (end - start >= kMaxRangeSpan) {
    return RedisModule_ReplyWithError(ctx, "ERR range span exceeds safety limit");
  }

  RedisModuleKey* key = nullptr;
  RoaringBitmap* bm = nullptr;
  if (!OpenBitmapWrite(ctx, argv[1], true, &key, &bm)) return REDISMODULE_OK;

  bm->FlipRange(start, end);
  uint64_t new_card = bm->Cardinality();
  bool deleted = false;
  if (bm->Empty()) {
    RedisModule_DeleteKey(key);
    deleted = true;
  }
  RedisModule_CloseKey(key);
  if (deleted) NotifyKeyDel(ctx, argv[1]);
  SignalModified(ctx, argv[1]);
  RedisModule_ReplicateVerbatim(ctx);
  ReplyU64(ctx, new_card);
  return REDISMODULE_OK;
}

// ======================================================================
// Point & Batch Read Commands
// ======================================================================

// RB.GET key offset
int CmdGet(RedisModuleCtx* ctx, RedisModuleString** argv, int argc) {
  if (argc != 3) return RedisModule_WrongArity(ctx);
  RedisModule_AutoMemory(ctx);

  uint64_t off = 0;
  if (!ParseU64(argv[2], &off)) {
    return RedisModule_ReplyWithError(ctx, "ERR offset is not an unsigned 64-bit integer");
  }

  const RoaringBitmap* bm = nullptr;
  if (!OpenBitmapRead(ctx, argv[1], &bm)) return REDISMODULE_OK;
  return RedisModule_ReplyWithLongLong(ctx, (bm && bm->Contains(off)) ? 1 : 0);
}

// RB.MGET / RB.EXISTS key off1 [off2 ...]
int CmdMGet(RedisModuleCtx* ctx, RedisModuleString** argv, int argc) {
  if (argc < 3) return RedisModule_WrongArity(ctx);
  RedisModule_AutoMemory(ctx);

  std::vector<uint64_t> offs;
  offs.reserve(static_cast<size_t>(argc - 2));
  for (int i = 2; i < argc; i++) {
    uint64_t v = 0;
    if (!ParseU64(argv[i], &v)) {
      return RedisModule_ReplyWithError(ctx, "ERR offset is not an unsigned 64-bit integer");
    }
    offs.push_back(v);
  }

  const RoaringBitmap* bm = nullptr;
  if (!OpenBitmapRead(ctx, argv[1], &bm)) return REDISMODULE_OK;

  RedisModule_ReplyWithArray(ctx, static_cast<long>(offs.size()));
  for (uint64_t v : offs) {
    RedisModule_ReplyWithLongLong(ctx, (bm && bm->Contains(v)) ? 1 : 0);
  }
  return REDISMODULE_OK;
}

// ======================================================================
// Cardinality & Order Statistics
// ======================================================================

// RB.CARD key [start end]
int CmdCard(RedisModuleCtx* ctx, RedisModuleString** argv, int argc) {
  if (argc != 2 && argc != 4) return RedisModule_WrongArity(ctx);
  RedisModule_AutoMemory(ctx);

  uint64_t start = 0, end = UINT64_MAX;
  bool has_range = (argc == 4);
  if (has_range) {
    if (!ParseU64(argv[2], &start) || !ParseU64(argv[3], &end)) {
      return RedisModule_ReplyWithError(ctx, "ERR start and end must be unsigned 64-bit integers");
    }
  }

  const RoaringBitmap* bm = nullptr;
  if (!OpenBitmapRead(ctx, argv[1], &bm)) return REDISMODULE_OK;
  if (!bm) return RedisModule_ReplyWithLongLong(ctx, 0);

  uint64_t card = has_range ? bm->RangeCardinality(start, end) : bm->Cardinality();
  ReplyU64(ctx, card);
  return REDISMODULE_OK;
}

// RB.MIN key
int CmdMin(RedisModuleCtx* ctx, RedisModuleString** argv, int argc) {
  if (argc != 2) return RedisModule_WrongArity(ctx);
  RedisModule_AutoMemory(ctx);

  const RoaringBitmap* bm = nullptr;
  if (!OpenBitmapRead(ctx, argv[1], &bm)) return REDISMODULE_OK;
  uint64_t v = 0;
  if (!bm || !bm->Min(&v)) return RedisModule_ReplyWithNull(ctx);
  ReplyU64(ctx, v);
  return REDISMODULE_OK;
}

// RB.MAX key
int CmdMax(RedisModuleCtx* ctx, RedisModuleString** argv, int argc) {
  if (argc != 2) return RedisModule_WrongArity(ctx);
  RedisModule_AutoMemory(ctx);

  const RoaringBitmap* bm = nullptr;
  if (!OpenBitmapRead(ctx, argv[1], &bm)) return REDISMODULE_OK;
  uint64_t v = 0;
  if (!bm || !bm->Max(&v)) return RedisModule_ReplyWithNull(ctx);
  ReplyU64(ctx, v);
  return REDISMODULE_OK;
}

// RB.RANK key val
int CmdRank(RedisModuleCtx* ctx, RedisModuleString** argv, int argc) {
  if (argc != 3) return RedisModule_WrongArity(ctx);
  RedisModule_AutoMemory(ctx);

  uint64_t val = 0;
  if (!ParseU64(argv[2], &val)) {
    return RedisModule_ReplyWithError(ctx, "ERR value is not an unsigned 64-bit integer");
  }

  const RoaringBitmap* bm = nullptr;
  if (!OpenBitmapRead(ctx, argv[1], &bm)) return REDISMODULE_OK;
  if (!bm) return RedisModule_ReplyWithLongLong(ctx, 0);
  ReplyU64(ctx, bm->Rank(val));
  return REDISMODULE_OK;
}

// RB.SELECT key rank
int CmdSelect(RedisModuleCtx* ctx, RedisModuleString** argv, int argc) {
  if (argc != 3) return RedisModule_WrongArity(ctx);
  RedisModule_AutoMemory(ctx);

  uint64_t rank = 0;
  if (!ParseU64(argv[2], &rank)) {
    return RedisModule_ReplyWithError(ctx, "ERR rank is not an unsigned 64-bit integer");
  }

  const RoaringBitmap* bm = nullptr;
  if (!OpenBitmapRead(ctx, argv[1], &bm)) return REDISMODULE_OK;
  uint64_t out = 0;
  if (!bm || !bm->Select(rank, &out)) return RedisModule_ReplyWithNull(ctx);
  ReplyU64(ctx, out);
  return REDISMODULE_OK;
}

// RB.NEXT key val
int CmdNext(RedisModuleCtx* ctx, RedisModuleString** argv, int argc) {
  if (argc != 3) return RedisModule_WrongArity(ctx);
  RedisModule_AutoMemory(ctx);

  uint64_t val = 0;
  if (!ParseU64(argv[2], &val)) {
    return RedisModule_ReplyWithError(ctx, "ERR value is not an unsigned 64-bit integer");
  }

  const RoaringBitmap* bm = nullptr;
  if (!OpenBitmapRead(ctx, argv[1], &bm)) return REDISMODULE_OK;
  uint64_t out = 0;
  if (!bm || !bm->Next(val, &out)) return RedisModule_ReplyWithNull(ctx);
  ReplyU64(ctx, out);
  return REDISMODULE_OK;
}

// RB.PREV key val
int CmdPrev(RedisModuleCtx* ctx, RedisModuleString** argv, int argc) {
  if (argc != 3) return RedisModule_WrongArity(ctx);
  RedisModule_AutoMemory(ctx);

  uint64_t val = 0;
  if (!ParseU64(argv[2], &val)) {
    return RedisModule_ReplyWithError(ctx, "ERR value is not an unsigned 64-bit integer");
  }

  const RoaringBitmap* bm = nullptr;
  if (!OpenBitmapRead(ctx, argv[1], &bm)) return REDISMODULE_OK;
  uint64_t out = 0;
  if (!bm || !bm->Prev(val, &out)) return RedisModule_ReplyWithNull(ctx);
  ReplyU64(ctx, out);
  return REDISMODULE_OK;
}

// ======================================================================
// Pagination & Scan
// ======================================================================

// RB.RANGE key start end [LIMIT offset count] [REV]
int CmdRange(RedisModuleCtx* ctx, RedisModuleString** argv, int argc) {
  if (argc < 4) return RedisModule_WrongArity(ctx);
  RedisModule_AutoMemory(ctx);

  uint64_t start = 0, end = 0;
  if (!ParseU64(argv[2], &start) || !ParseU64(argv[3], &end)) {
    return RedisModule_ReplyWithError(ctx, "ERR start and end must be unsigned 64-bit integers");
  }

  uint64_t offset = 0;
  uint64_t limit = kDefaultRangeLimit;
  bool rev = false;
  for (int i = 4; i < argc; i++) {
    auto opt = StrView(argv[i]);
    if (MatchCI(opt, "REV")) {
      rev = true;
    } else if (MatchCI(opt, "LIMIT")) {
      if (i + 2 >= argc) return RedisModule_ReplyWithError(ctx, "ERR syntax error in LIMIT");
      if (!ParseU64(argv[i + 1], &offset) || !ParseU64(argv[i + 2], &limit)) {
        return RedisModule_ReplyWithError(ctx, "ERR LIMIT offset and count must be unsigned integers");
      }
      if (limit > kMaxRangeLimit) limit = kMaxRangeLimit;
      i += 2;
    } else {
      return RedisModule_ReplyWithError(ctx, "ERR syntax error");
    }
  }

  const RoaringBitmap* bm = nullptr;
  if (!OpenBitmapRead(ctx, argv[1], &bm)) return REDISMODULE_OK;
  if (!bm || start > end || limit == 0) {
    return RedisModule_ReplyWithArray(ctx, 0);
  }

  std::vector<uint64_t> out;
  bm->Range(start, end, offset, limit, rev, &out);
  RedisModule_ReplyWithArray(ctx, static_cast<long>(out.size()));
  for (uint64_t v : out) ReplyU64(ctx, v);
  return REDISMODULE_OK;
}

// RB.SCAN key cursor [COUNT n] [MIN min] [MAX max]
int CmdScan(RedisModuleCtx* ctx, RedisModuleString** argv, int argc) {
  if (argc < 3) return RedisModule_WrongArity(ctx);
  RedisModule_AutoMemory(ctx);

  uint64_t cursor = 0;
  if (!ParseU64(argv[2], &cursor)) {
    return RedisModule_ReplyWithError(ctx, "ERR invalid cursor");
  }

  uint64_t count = kDefaultScanCount;
  uint64_t min_val = 0;
  uint64_t max_val = UINT64_MAX;
  for (int i = 3; i < argc; i++) {
    auto opt = StrView(argv[i]);
    if (i + 1 >= argc) return RedisModule_ReplyWithError(ctx, "ERR syntax error");
    if (MatchCI(opt, "COUNT")) {
      if (!ParseU64(argv[++i], &count) || count == 0) {
        return RedisModule_ReplyWithError(ctx, "ERR COUNT must be a positive integer");
      }
      if (count > kMaxScanCount) count = kMaxScanCount;
    } else if (MatchCI(opt, "MIN")) {
      if (!ParseU64(argv[++i], &min_val)) {
        return RedisModule_ReplyWithError(ctx, "ERR MIN must be an unsigned 64-bit integer");
      }
    } else if (MatchCI(opt, "MAX")) {
      if (!ParseU64(argv[++i], &max_val)) {
        return RedisModule_ReplyWithError(ctx, "ERR MAX must be an unsigned 64-bit integer");
      }
    } else {
      return RedisModule_ReplyWithError(ctx, "ERR syntax error");
    }
  }

  const RoaringBitmap* bm = nullptr;
  if (!OpenBitmapRead(ctx, argv[1], &bm)) return REDISMODULE_OK;

  std::vector<uint64_t> out;
  uint64_t next_cursor = 0;
  if (bm) {
    bm->Scan(cursor, count, min_val, max_val, &out, &next_cursor);
  }

  RedisModule_ReplyWithArray(ctx, 2);
  ReplyU64String(ctx, next_cursor);
  RedisModule_ReplyWithArray(ctx, static_cast<long>(out.size()));
  for (uint64_t v : out) ReplyU64(ctx, v);
  return REDISMODULE_OK;
}

// ======================================================================
// Zero-Materialization Set Analytics
// ======================================================================

// RB.OPCARD <AND|OR|XOR|DIFF|ANDNOT|SYMDIFF|ANDOR> k1 [k2 ...]
int CmdOpCard(RedisModuleCtx* ctx, RedisModuleString** argv, int argc) {
  if (argc < 3) return RedisModule_WrongArity(ctx);
  RedisModule_AutoMemory(ctx);

  BitmapOpType op;
  if (!ParseOpType(argv[1], false, &op)) {
    return RedisModule_ReplyWithError(ctx, "ERR unsupported operation (use AND|OR|XOR|DIFF|ANDNOT|SYMDIFF|ANDOR)");
  }

  std::vector<const RoaringBitmap*> inputs;
  inputs.reserve(static_cast<size_t>(argc - 2));
  for (int i = 2; i < argc; i++) {
    const RoaringBitmap* bm = nullptr;
    if (!OpenBitmapRead(ctx, argv[i], &bm)) return REDISMODULE_OK;
    inputs.push_back(bm);
  }

  uint64_t card = BitmapMultiOpCard(op, inputs);
  GetBitmapMetrics().opcards_executed.fetch_add(1, std::memory_order_relaxed);
  ReplyU64(ctx, card);
  return REDISMODULE_OK;
}

// RB.INTERSECTS k1 k2
int CmdIntersects(RedisModuleCtx* ctx, RedisModuleString** argv, int argc) {
  if (argc != 3) return RedisModule_WrongArity(ctx);
  RedisModule_AutoMemory(ctx);

  const RoaringBitmap* a = nullptr;
  const RoaringBitmap* b = nullptr;
  if (!OpenBitmapRead(ctx, argv[1], &a)) return REDISMODULE_OK;
  if (!OpenBitmapRead(ctx, argv[2], &b)) return REDISMODULE_OK;
  if (!a || !b) return RedisModule_ReplyWithLongLong(ctx, 0);
  return RedisModule_ReplyWithLongLong(ctx, BitmapIntersects(*a, *b) ? 1 : 0);
}

// RB.SUBSET k1 k2
int CmdSubset(RedisModuleCtx* ctx, RedisModuleString** argv, int argc) {
  if (argc != 3) return RedisModule_WrongArity(ctx);
  RedisModule_AutoMemory(ctx);

  const RoaringBitmap* a = nullptr;
  const RoaringBitmap* b = nullptr;
  if (!OpenBitmapRead(ctx, argv[1], &a)) return REDISMODULE_OK;
  if (!OpenBitmapRead(ctx, argv[2], &b)) return REDISMODULE_OK;
  if (!a || a->Empty()) return RedisModule_ReplyWithLongLong(ctx, 1);
  if (!b) return RedisModule_ReplyWithLongLong(ctx, 0);
  return RedisModule_ReplyWithLongLong(ctx, BitmapIsSubset(*a, *b) ? 1 : 0);
}

// RB.JACCARD k1 k2
int CmdJaccard(RedisModuleCtx* ctx, RedisModuleString** argv, int argc) {
  if (argc != 3) return RedisModule_WrongArity(ctx);
  RedisModule_AutoMemory(ctx);

  const RoaringBitmap* a = nullptr;
  const RoaringBitmap* b = nullptr;
  if (!OpenBitmapRead(ctx, argv[1], &a)) return REDISMODULE_OK;
  if (!OpenBitmapRead(ctx, argv[2], &b)) return REDISMODULE_OK;

  const RoaringBitmap empty;
  double j = BitmapJaccard(a ? *a : empty, b ? *b : empty);
  char buf[64];
  int n = std::snprintf(buf, sizeof(buf), "%.17g", j);
  return RedisModule_ReplyWithStringBuffer(ctx, buf, static_cast<size_t>(n));
}

// ======================================================================
// Materialized Set Operations
// ======================================================================

// RB.OP <AND|OR|XOR|DIFF|ANDNOT|SYMDIFF|ANDOR|NOT> dest k1 [k2 ...]
// For NOT: RB.OP NOT dest k1 [MIN start] [MAX end]
int CmdOp(RedisModuleCtx* ctx, RedisModuleString** argv, int argc) {
  if (RedisModule_IsKeysPositionRequest && RedisModule_IsKeysPositionRequest(ctx)) {
    if (argc >= 4) {
      auto report = [ctx](int pos, int flags) {
        if (RedisModule_KeyAtPosWithFlags) RedisModule_KeyAtPosWithFlags(ctx, pos, flags);
        else RedisModule_KeyAtPos(ctx, pos);
      };
      report(2, REDISMODULE_CMD_KEY_OW | REDISMODULE_CMD_KEY_UPDATE);
      const int read_flags = REDISMODULE_CMD_KEY_RO | REDISMODULE_CMD_KEY_ACCESS;
      BitmapOpType op;
      if (ParseOpType(argv[1], true, &op) && op == BitmapOpType::kNot) {
        report(3, read_flags);
      } else {
        for (int i = 3; i < argc; i++) report(i, read_flags);
      }
    }
    return REDISMODULE_OK;
  }

  if (argc < 4) return RedisModule_WrongArity(ctx);
  RedisModule_AutoMemory(ctx);

  BitmapOpType op;
  // Older versions propagated this undocumented alias verbatim.
  if (MatchCI(StrView(argv[1]), "DIFF1") &&
      (RedisModule_GetContextFlags(ctx) & (REDISMODULE_CTX_FLAGS_LOADING | REDISMODULE_CTX_FLAGS_REPLICATED))) {
    op = BitmapOpType::kDiff;
  } else if (!ParseOpType(argv[1], true, &op)) {
    return RedisModule_ReplyWithError(ctx, "ERR unsupported operation (use AND|OR|XOR|DIFF|ANDNOT|SYMDIFF|ANDOR|NOT)");
  }

  uint64_t not_start = 0;
  uint64_t not_end = 0;
  bool has_not_max = false;
  std::vector<const RoaringBitmap*> inputs;

  if (op == BitmapOpType::kNot) {
    const RoaringBitmap* src = nullptr;
    if (!OpenBitmapRead(ctx, argv[3], &src)) return REDISMODULE_OK;
    inputs.push_back(src);
    for (int i = 4; i < argc; i++) {
      auto opt = StrView(argv[i]);
      if (i + 1 >= argc) return RedisModule_ReplyWithError(ctx, "ERR syntax error in NOT options");
      if (MatchCI(opt, "MIN")) {
        if (!ParseU64(argv[++i], &not_start)) {
          return RedisModule_ReplyWithError(ctx, "ERR MIN must be an unsigned 64-bit integer");
        }
      } else if (MatchCI(opt, "MAX")) {
        if (!ParseU64(argv[++i], &not_end)) {
          return RedisModule_ReplyWithError(ctx, "ERR MAX must be an unsigned 64-bit integer");
        }
        has_not_max = true;
      } else {
        return RedisModule_ReplyWithError(ctx, "ERR syntax error in NOT options");
      }
    }
    if (!has_not_max) {
      if (src && src->Max(&not_end)) {
        // default [0, max_bit] (or [not_start, max_bit] if MIN was given)
      } else {
        // Empty source with no explicit MAX -> empty result
        not_start = 1;
        not_end = 0;
      }
    }
    if (not_start <= not_end && (not_end - not_start) >= kMaxRangeSpan) {
      return RedisModule_ReplyWithError(ctx, "ERR NOT range span exceeds safety limit");
    }
  } else {
    inputs.reserve(static_cast<size_t>(argc - 3));
    for (int i = 3; i < argc; i++) {
      const RoaringBitmap* bm = nullptr;
      if (!OpenBitmapRead(ctx, argv[i], &bm)) return REDISMODULE_OK;
      inputs.push_back(bm);
    }
  }

  RoaringBitmap* res = BitmapMultiOp(op, inputs, not_start, not_end);
  uint64_t card = res->Cardinality();
  if (card > 0 && GetBitmapConfig().auto_optimize_on_op.load(std::memory_order_relaxed)) {
    res->Optimize();
  }

  bool changed = false;
  if (!StoreOrDeleteBitmapKey(ctx, argv[2], res, "ERR failed to store destination bitmap", &changed)) {
    return REDISMODULE_OK;
  }

  if (changed) RedisModule_ReplicateVerbatim(ctx);
  GetBitmapMetrics().ops_executed.fetch_add(1, std::memory_order_relaxed);
  ReplyU64(ctx, card);
  return REDISMODULE_OK;
}

// ======================================================================
// Admin, Optimization & Wire Interop
// ======================================================================

// RB.OPTIMIZE key
int CmdOptimize(RedisModuleCtx* ctx, RedisModuleString** argv, int argc) {
  if (argc != 2) return RedisModule_WrongArity(ctx);
  RedisModule_AutoMemory(ctx);

  RedisModuleKey* key = nullptr;
  RoaringBitmap* bm = nullptr;
  if (!OpenBitmapWrite(ctx, argv[1], false, &key, &bm)) return REDISMODULE_OK;
  if (!bm) {
    RedisModule_CloseKey(key);
    RedisModule_ReplyWithArray(ctx, 2);
    RedisModule_ReplyWithLongLong(ctx, 0);
    RedisModule_ReplyWithLongLong(ctx, 0);
    return REDISMODULE_OK;
  }

  size_t before = bm->MemoryUsage(true);
  bool changed = bm->Optimize();
  size_t after = bm->MemoryUsage(true);
  RedisModule_CloseKey(key);
  if (changed) SignalModified(ctx, argv[1]);
  GetBitmapMetrics().optimizes_executed.fetch_add(1, std::memory_order_relaxed);

  RedisModule_ReplyWithArray(ctx, 2);
  RedisModule_ReplyWithLongLong(ctx, static_cast<long long>(before));
  RedisModule_ReplyWithLongLong(ctx, static_cast<long long>(after));
  return REDISMODULE_OK;
}

// RB.STAT key
int CmdStat(RedisModuleCtx* ctx, RedisModuleString** argv, int argc) {
  if (argc != 2) return RedisModule_WrongArity(ctx);
  RedisModule_AutoMemory(ctx);

  const RoaringBitmap* bm = nullptr;
  if (!OpenBitmapRead(ctx, argv[1], &bm)) return REDISMODULE_OK;
  if (!bm) return RedisModule_ReplyWithNull(ctx);

  BitmapStat st = bm->GetStat(true);
  long pairs = st.has_min_max ? 9 : 7;
  if (RedisModule_ReplyWithMap) {
    RedisModule_ReplyWithMap(ctx, pairs);
  } else {
    RedisModule_ReplyWithArray(ctx, pairs * 2);
  }
  RedisModule_ReplyWithSimpleString(ctx, "cardinality");
  ReplyU64(ctx, st.cardinality);
  RedisModule_ReplyWithSimpleString(ctx, "bit_width");
  RedisModule_ReplyWithLongLong(ctx, st.bit_width);
  RedisModule_ReplyWithSimpleString(ctx, "num_shards");
  ReplyU64(ctx, st.num_shards);
  RedisModule_ReplyWithSimpleString(ctx, "containers_array");
  ReplyU64(ctx, st.containers_array);
  RedisModule_ReplyWithSimpleString(ctx, "containers_bitset");
  ReplyU64(ctx, st.containers_bitset);
  RedisModule_ReplyWithSimpleString(ctx, "containers_run");
  ReplyU64(ctx, st.containers_run);
  RedisModule_ReplyWithSimpleString(ctx, "memory_bytes");
  ReplyU64(ctx, static_cast<uint64_t>(st.memory_bytes));
  if (st.has_min_max) {
    RedisModule_ReplyWithSimpleString(ctx, "min");
    ReplyU64(ctx, st.min_val);
    RedisModule_ReplyWithSimpleString(ctx, "max");
    ReplyU64(ctx, st.max_val);
  }
  return REDISMODULE_OK;
}

// RB.EXPORT key
int CmdExport(RedisModuleCtx* ctx, RedisModuleString** argv, int argc) {
  if (argc != 2) return RedisModule_WrongArity(ctx);
  RedisModule_AutoMemory(ctx);

  const RoaringBitmap* bm = nullptr;
  if (!OpenBitmapRead(ctx, argv[1], &bm)) return REDISMODULE_OK;
  if (!bm) return RedisModule_ReplyWithNull(ctx);

  std::string enc = EncodeBitmap(*bm);
  GetBitmapMetrics().exports_executed.fetch_add(1, std::memory_order_relaxed);
  return RedisModule_ReplyWithStringBuffer(ctx, enc.data(), enc.size());
}

// RB.IMPORT key bytes
int CmdImport(RedisModuleCtx* ctx, RedisModuleString** argv, int argc) {
  if (argc != 3) return RedisModule_WrongArity(ctx);
  RedisModule_AutoMemory(ctx);

  auto sv = StrView(argv[2]);
  RoaringBitmap* bm = DecodeBitmap(sv.data(), sv.size());
  if (!bm) {
    return RedisModule_ReplyWithError(ctx, "ERR invalid or corrupted bitmap payload");
  }

  bool changed = false;
  if (!StoreOrDeleteBitmapKey(ctx, argv[1], bm, "ERR failed to import bitmap", &changed)) {
    return REDISMODULE_OK;
  }

  if (changed) RedisModule_ReplicateVerbatim(ctx);
  GetBitmapMetrics().imports_executed.fetch_add(1, std::memory_order_relaxed);
  return RedisModule_ReplyWithSimpleString(ctx, "OK");
}

// RB.LOADCHUNK key chunk (used by AOF rewrite)
int CmdLoadChunk(RedisModuleCtx* ctx, RedisModuleString** argv, int argc) {
  if (argc != 3) return RedisModule_WrongArity(ctx);
  RedisModule_AutoMemory(ctx);

  auto sv = StrView(argv[2]);
  DecodedBitmapChunk chunk;
  if (!DecodeBitmapChunk(sv.data(), sv.size(), &chunk)) {
    return RedisModule_ReplyWithError(ctx, "ERR invalid bitmap chunk");
  }

  RedisModuleKey* key = nullptr;
  RoaringBitmap* bm = nullptr;
  if (!OpenBitmapWrite(ctx, argv[1], false, &key, &bm)) return REDISMODULE_OK;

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
        if (RedisModule_ModuleTypeSetValue(key, BitmapModuleType, created) != REDISMODULE_OK) {
          DestroyBitmap(created);
          RedisModule_CloseKey(key);
          return RedisModule_ReplyWithError(ctx, "ERR failed to create bitmap key");
        }
        modified = true;
      }
    }
  } else if (chunk.reset || !chunk.records.empty()) {
    ApplyDecodedBitmapChunk(bm, &chunk);
    if (bm->Empty()) {
      RedisModule_DeleteKey(key);
      deleted = true;
    }
    modified = true;
  }

  RedisModule_CloseKey(key);
  if (deleted) NotifyKeyDel(ctx, argv[1]);
  if (modified) {
    SignalModified(ctx, argv[1]);
    RedisModule_ReplicateVerbatim(ctx);
  }
  GetBitmapMetrics().loadchunks_executed.fetch_add(1, std::memory_order_relaxed);
  return RedisModule_ReplyWithSimpleString(ctx, "OK");
}

// Helper to register Redis 7 / Valkey 9 KeySpecs for multi-key commands.
int RegisterOpInfo(RedisModuleCtx* ctx) {
  if (!RedisModule_GetCommand || !RedisModule_SetCommandInfo) return REDISMODULE_OK;

  // RB.OP <op> dest k1 [k2 ...]
  // NOTE: Do NOT attach a static FK_RANGE(pos=3..-1) key_spec here, because
  // `RB.OP NOT dest src [MIN s] [MAX e]` has non-key option arguments after
  // `src`. Leaving key_specs unset lets Redis 7 / Valkey 9 delegate key
  // extraction to `getkeys-api` in CmdOp for Cluster, ACLs, and COMMAND GETKEYS.
  if (RedisModuleCommand* cmd = RedisModule_GetCommand(ctx, "RB.OP")) {
    RedisModuleCommandInfo info = {};
    info.version = REDISMODULE_COMMAND_INFO_VERSION;
    info.arity = -4;
    if (RedisModule_SetCommandInfo(cmd, &info) == REDISMODULE_ERR) return REDISMODULE_ERR;
  }

  return REDISMODULE_OK;
}

}  // namespace

int RegisterBitmapCommands(RedisModuleCtx* ctx) {
  struct CmdDef {
    const char* name;
    RedisModuleCmdFunc fn;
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
    if (RedisModule_CreateCommand(ctx, d.name, d.fn, d.flags, d.firstkey, d.lastkey, d.keystep) == REDISMODULE_ERR) {
      return REDISMODULE_ERR;
    }
    if (d.fn != CmdOp) {
      uint64_t flags = REDISMODULE_CMD_KEY_RO | REDISMODULE_CMD_KEY_ACCESS;
      if (std::strstr(d.flags, "write")) {
        flags = (d.fn == CmdImport ? REDISMODULE_CMD_KEY_OW : REDISMODULE_CMD_KEY_RW) |
                REDISMODULE_CMD_KEY_UPDATE;
      }
      if (gemini::SetRangeKeySpec(ctx, d.name, d.firstkey, d.lastkey, d.keystep, flags,
                                  d.fn == CmdOpCard ? -3 : 0) != REDISMODULE_OK) {
        return REDISMODULE_ERR;
      }
    }
    if (RedisModule_GetCommand && RedisModule_SetCommandACLCategories) {
      if (RedisModuleCommand* cmd = RedisModule_GetCommand(ctx, d.name)) {
        bool is_write = (std::strstr(d.flags, "write") != nullptr);
        bool is_fast = (std::strstr(d.flags, "fast") != nullptr);
        const char* cats = is_write ? (is_fast ? "write bitmap fast" : "write bitmap slow")
                                    : (is_fast ? "read bitmap fast" : "read bitmap slow");
        RedisModule_SetCommandACLCategories(cmd, cats);
      }
    }
  }
  return RegisterOpInfo(ctx);
}

}  // namespace gemini_bitmap
