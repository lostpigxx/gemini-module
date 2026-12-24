#include "json_commands.h"
#include "gemini_json_api.h"
#include "module_key_spec.h"
#include "json_type.h"
#include "json_value.h"
#include "json_parse.h"
#include "json_serialize.h"
#include "json_path.h"
#include "gemini_alloc.h"

#include <algorithm>
#include <charconv>
#include <cmath>
#include <cstring>
#include <memory>
#include <string>
#include <unordered_map>
#include <string_view>
#include <unordered_set>
#include <vector>

// --- Helpers ---

static JsonValue* GetJsonValue(ValkeyModuleKey* key) {
  auto* type = ValkeyModule_ModuleTypeGetType(key);
  if (type != JsonModuleType && type != JsonAlternateType) return nullptr;
  return static_cast<JsonValue*>(ValkeyModule_ModuleTypeGetValue(key));
}

static bool MatchArg(std::string_view arg, std::string_view target) {
  if (arg.size() != target.size()) return false;
  return strncasecmp(arg.data(), target.data(), arg.size()) == 0;
}

static std::string_view ArgView(ValkeyModuleString* s) {
  size_t len;
  const char* data = ValkeyModule_StringPtrLen(s, &len);
  return {data, len};
}

static int ReplyPathError(ValkeyModuleCtx* ctx, const char* error) {
  std::string message = error ? error : "invalid path";
  if (!message.starts_with("ERR ")) message.insert(0, "ERR ");
  return ValkeyModule_ReplyWithError(ctx, message.c_str());
}

static const JsonPath* ParsePathFromArgCached(ValkeyModuleCtx* ctx,
                                              ValkeyModuleString* arg) {
  auto sv = ArgView(arg);
  const char* err = nullptr;
  const JsonPath* cached = ParsePathCached(sv, &err);
  if (!cached) {
    ReplyPathError(ctx, err);
    return nullptr;
  }
  return cached;
}

static bool ParsePathFromArg(ValkeyModuleCtx* ctx, ValkeyModuleString* arg,
                              JsonPath& out) {
  const JsonPath* cached = ParsePathFromArgCached(ctx, arg);
  if (!cached) return false;
  out = *cached;
  return true;
}

static JsonValue* ParseJsonArg(ValkeyModuleCtx* ctx, ValkeyModuleString* arg) {
  auto sv = ArgView(arg);
  auto result = JsonParse(sv);
  if (!result.value) {
    std::string err = "ERR ";
    err += result.error ? result.error : "parse error";
    ValkeyModule_ReplyWithError(ctx, err.c_str());
    return nullptr;
  }
  return result.value;
}

static JsonValue* OpenReadOnly(ValkeyModuleCtx* ctx, ValkeyModuleString* keyName,
                               ValkeyModuleKey** outKey) {
  auto* key = static_cast<ValkeyModuleKey*>(
    ValkeyModule_OpenKey(ctx, keyName, VALKEYMODULE_READ));
  if (outKey) *outKey = key;

  int type = ValkeyModule_KeyType(key);
  if (type == VALKEYMODULE_KEYTYPE_EMPTY) {
    ValkeyModule_ReplyWithNull(ctx);
    return nullptr;
  }
  if (type != VALKEYMODULE_KEYTYPE_MODULE) {
    ValkeyModule_ReplyWithError(ctx, VALKEYMODULE_ERRORMSG_WRONGTYPE);
    return nullptr;
  }
  auto* val = GetJsonValue(key);
  if (!val) {
    ValkeyModule_ReplyWithError(ctx, VALKEYMODULE_ERRORMSG_WRONGTYPE);
    return nullptr;
  }
  return val;
}

static bool IsRootOnlyPath(const JsonPath& path) {
  return path.segments.size() == 1 && path.segments[0].type == PathSegType::kRoot;
}

constexpr const char* kPathLimit = "ERR JSONPath evaluation limit exceeded";
constexpr const char* kReplyLimit = "ERR JSON reply byte limit exceeded";

static void ReplyWithJsonValue(ValkeyModuleCtx* ctx, const JsonValue* val,
                               const SerializeOptions& opts = {}) {
  auto json = JsonSerialize(val, opts);
  if (json.empty()) {
    ValkeyModule_ReplyWithError(ctx, kReplyLimit);
    return;
  }
  ValkeyModule_ReplyWithStringBuffer(ctx, json.data(), json.size());
}

// Replace value at a path match location and return the stored live JsonValue*.
// Note: CompactObj/InlineArray may move `new_val`'s payload inline and free `new_val`,
// so callers must use the returned pointer rather than `new_val` after this call.
static JsonValue* SetAtMatch(PathMatch& m, JsonValue* new_val) {
  if (!m.parent) return nullptr;

  if (m.parent->IsObject() && m.has_object_key) {
    if (!m.parent->ObjectSet(m.object_key.c_str(),
                             static_cast<uint32_t>(m.object_key.size()), new_val)) {
      return nullptr;
    }
    return m.parent->ObjectGet(m.object_key);
  }
  if (m.parent->IsArray() && m.array_index >= 0) {
    auto idx = static_cast<uint32_t>(m.array_index);
    if (idx < m.parent->ArrayLen()) {
      if (!m.parent->ArrayReplace(idx, new_val)) return nullptr;
      return m.parent->ArrayGet(idx);
    }
  }
  return nullptr;
}

// Delete value at a path match location.
static bool DeleteAtMatch(PathMatch& m) {
  if (!m.parent) return false;

  if (m.parent->IsObject() && m.has_object_key) {
    return m.parent->ObjectDelete(m.object_key);
  }
  if (m.parent->IsArray() && m.array_index >= 0) {
    auto* popped = m.parent->ArrayPop(m.array_index);
    if (popped) { JsonValue::Destroy(popped); return true; }
  }
  return false;
}

struct MatchLocKey {
  const JsonValue* parent;
  bool has_object_key;
  int32_t array_index;
  std::string object_key;
  bool operator==(const MatchLocKey& o) const {
    return parent == o.parent && has_object_key == o.has_object_key &&
           array_index == o.array_index && object_key == o.object_key;
  }
};

struct MatchLocHash {
  size_t operator()(const MatchLocKey& k) const {
    size_t h = std::hash<const void*>{}(k.parent);
    h ^= std::hash<bool>{}(k.has_object_key) + 0x9e3779b97f4a7c15ULL + (h << 6) + (h >> 2);
    h ^= std::hash<int32_t>{}(k.array_index) + 0x9e3779b97f4a7c15ULL + (h << 6) + (h >> 2);
    if (k.has_object_key) {
      h ^= std::hash<std::string>{}(k.object_key) + 0x9e3779b97f4a7c15ULL + (h << 6) + (h >> 2);
    }
    return h;
  }
};

static MatchLocKey MakeMatchLoc(const PathMatch& m) {
  return MatchLocKey{m.parent, m.has_object_key, m.array_index,
                     m.has_object_key ? m.object_key : std::string()};
}

// Deduplicate matches by document location, prune descendants of already-matched
// containers (which prevents Use-After-Free when mutating/deleting overlapping
// recursive paths such as $..*, without unboxing typed numeric arrays), and sort
// with a valid strict weak ordering so that array mutations within the same parent
// proceed from highest index to lowest.
static void PruneAndSortMatchesForMutation(std::vector<PathMatch>& matches) {
  if (matches.size() <= 1) return;

  // Step 1: Collect matched containers and all their descendant containers.
  // Any match whose parent is in `pruned_parents` is a strict descendant of a
  // matched container. Typed arrays hold only scalars and are never unboxed.
  std::unordered_set<const JsonValue*> pruned_parents;
  std::vector<const JsonValue*> stack;
  for (const auto& m : matches) {
    const JsonValue* v = m.value;
    if (v && (v->IsArray() || v->IsObject()) && pruned_parents.insert(v).second) {
      stack.push_back(v);
    }
  }
  const bool any_container = !pruned_parents.empty();

  while (!stack.empty()) {
    const JsonValue* cur = stack.back();
    stack.pop_back();
    if (cur->IsArray()) {
      if (cur->IsTypedArray()) continue;
      for (uint32_t i = 0; i < cur->ArrayLen(); i++) {
        const JsonValue* c = cur->ArrayGet(i);
        if (c && (c->IsArray() || c->IsObject()) && pruned_parents.insert(c).second) {
          stack.push_back(c);
        }
      }
    } else if (cur->IsObject()) {
      for (uint32_t i = 0; i < cur->ObjectLen(); i++) {
        const JsonValue* c = cur->ObjectValueAt(i);
        if (c && (c->IsArray() || c->IsObject()) && pruned_parents.insert(c).second) {
          stack.push_back(c);
        }
      }
    }
  }

  // Step 2: Filter out descendants and duplicate document locations.
  std::unordered_set<MatchLocKey, MatchLocHash> seen;
  seen.reserve(matches.size());
  std::vector<PathMatch> filtered;
  filtered.reserve(matches.size());
  for (auto& m : matches) {
    if (!m.value) continue;
    if (any_container && m.parent && pruned_parents.count(m.parent)) continue;
    MatchLocKey loc{m.parent, m.has_object_key, m.array_index,
                    m.has_object_key ? m.object_key : std::string()};
    if (!seen.insert(std::move(loc)).second) continue;
    filtered.push_back(std::move(m));
  }
  matches.swap(filtered);

  // Step 3: Strict weak ordering: process deepest nodes first so unpacking an
  // ancestor CompactObj / InlineArray never invalidates deeper PathMatch pointers,
  // then group by parent pointer, then descending array_index / object_key.
  std::sort(matches.begin(), matches.end(), [](const PathMatch& a, const PathMatch& b) {
    if (a.depth != b.depth) return a.depth > b.depth;
    if (a.parent != b.parent) return a.parent < b.parent;
    if (a.parent && a.parent->IsArray()) return a.array_index > b.array_index;
    if (a.has_object_key != b.has_object_key) return a.has_object_key < b.has_object_key;
    return a.object_key < b.object_key;
  });
}

// Same as PruneAndSortMatchesForMutation, except when `patch_is_object` is true
// matched objects are patched in place rather than replaced wholesale, so only
// descendants of matched non-object containers (arrays) are pruned while nested
// matched objects are preserved and processed deepest-first.
static void PruneAndSortMatchesForMerge(std::vector<PathMatch>& matches, bool patch_is_object) {
  if (!patch_is_object) {
    PruneAndSortMatchesForMutation(matches);
    return;
  }
  if (matches.size() <= 1) return;

  std::unordered_set<const JsonValue*> pruned_parents;
  std::vector<const JsonValue*> stack;
  for (const auto& m : matches) {
    const JsonValue* v = m.value;
    if (v && v->IsArray() && pruned_parents.insert(v).second) {
      stack.push_back(v);
    }
  }
  const bool any_replaced_container = !pruned_parents.empty();

  while (!stack.empty()) {
    const JsonValue* cur = stack.back();
    stack.pop_back();
    if (cur->IsArray()) {
      if (cur->IsTypedArray()) continue;
      for (uint32_t i = 0; i < cur->ArrayLen(); i++) {
        const JsonValue* c = cur->ArrayGet(i);
        if (c && (c->IsArray() || c->IsObject()) && pruned_parents.insert(c).second) {
          stack.push_back(c);
        }
      }
    } else if (cur->IsObject()) {
      for (uint32_t i = 0; i < cur->ObjectLen(); i++) {
        const JsonValue* c = cur->ObjectValueAt(i);
        if (c && (c->IsArray() || c->IsObject()) && pruned_parents.insert(c).second) {
          stack.push_back(c);
        }
      }
    }
  }

  std::unordered_set<MatchLocKey, MatchLocHash> seen;
  seen.reserve(matches.size());
  std::vector<PathMatch> filtered;
  filtered.reserve(matches.size());
  for (auto& m : matches) {
    if (!m.value) continue;
    if (any_replaced_container && m.parent && pruned_parents.count(m.parent)) continue;
    if (!seen.insert(MakeMatchLoc(m)).second) continue;
    filtered.push_back(std::move(m));
  }
  matches.swap(filtered);

  std::sort(matches.begin(), matches.end(), [](const PathMatch& a, const PathMatch& b) {
    if (a.depth != b.depth) return a.depth > b.depth;
    if (a.parent != b.parent) return a.parent < b.parent;
    if (a.parent && a.parent->IsArray()) return a.array_index > b.array_index;
    if (a.has_object_key != b.has_object_key) return a.has_object_key < b.has_object_key;
    return a.object_key < b.object_key;
  });
}

enum class UnmatchedSetOutcome : uint8_t {
  kReturnNull,
  kErrArrayOutOfRange,
  kErrWrongStaticPath,
};

// Shared RedisJSON v8.12.0 path classification when JSON.SET / JSON.MSET
// finds no matching target and cannot create a leaf key.
static UnmatchedSetOutcome ClassifyUnmatchedSetPath(const JsonPath& path) {
  if (!path.is_simple) return UnmatchedSetOutcome::kErrWrongStaticPath;
  if (path.segments.size() >= 2 && path.segments.back().type == PathSegType::kIndex) {
    return UnmatchedSetOutcome::kErrArrayOutOfRange;
  }
  return UnmatchedSetOutcome::kReturnNull;
}

static size_t CalcDepth(const JsonValue* v, int depth = 0) {
  if (!v || depth > kMaxJsonDepth) return 0;
  size_t max_child = 0;
  if (v->IsArray()) {
    if (v->IsTypedArray()) return 1;
    for (uint32_t i = 0; i < v->ArrayLen(); i++) {
      max_child = std::max(max_child, CalcDepth(v->ArrayGet(i), depth + 1));
    }
    return 1 + max_child;
  }
  if (v->IsObject()) {
    for (uint32_t i = 0; i < v->ObjectLen(); i++) {
      max_child = std::max(max_child, CalcDepth(v->ObjectValueAt(i), depth + 1));
    }
    return 1 + max_child;
  }
  return 0;
}

// RFC 7396: when applying a merge patch onto a non-existent target, any
// null-valued object members in the patch must be stripped recursively.
static void StripNullKeys(JsonValue* v, int depth = 0) {
  if (!v || depth > kMaxJsonDepth || !v->IsObject()) return;
  std::vector<std::string> to_delete;
  for (uint32_t i = 0; i < v->ObjectLen(); i++) {
    JsonValue* child = v->ObjectValueAt(i);
    if (child && child->IsNull()) {
      to_delete.emplace_back(v->ObjectKeyAt(i));
    } else if (child && child->IsObject()) {
      StripNullKeys(child, depth + 1);
    }
  }
  for (const auto& k : to_delete) {
    v->ObjectDelete(k);
  }
}

// Single-pass helper: try to insert new_val into an object parent at the
// leaf key of the given path. Walks the path minus the last segment to find
// candidate parent objects, then inserts the key directly.
// Returns true if at least one insertion happened.
// Sets *depth_exceeded = true if insertion would exceed kMaxJsonDepth.
static bool TryCreateAtLeafKey(const JsonPath& path, JsonValue* root,
                               JsonValue* new_val, EvalBudget& budget, bool* depth_exceeded) {
  if (depth_exceeded) *depth_exceeded = false;
  auto& segs = path.segments;
  if (segs.size() < 2) return false;

  auto& leaf = segs.back();
  if (leaf.type != PathSegType::kKey) return false;

  // Build a temporary path containing everything except the leaf segment
  JsonPath ancestor_path;
  ancestor_path.segments.assign(segs.begin(), segs.end() - 1);
  ancestor_path.is_legacy = path.is_legacy;
  ancestor_path.is_simple = path.is_simple;
  ancestor_path.has_multi_recursive = path.has_multi_recursive;

  auto candidates = EvaluatePath(ancestor_path, root, budget);
  if (budget.exhausted) return false;
  int val_depth = static_cast<int>(CalcDepth(new_val));
  for (const auto& c : candidates) {
    if (c.value && c.value->IsObject() && c.depth + 1 + val_depth > kMaxJsonDepth) {
      if (depth_exceeded) *depth_exceeded = true;
      return false;
    }
  }

  // Process deepest objects first (and deduplicate) so unpacking an outer
  // CompactObj cannot invalidate inline child pointers in `candidates`.
  std::vector<PathMatch> obj_cands;
  obj_cands.reserve(candidates.size());
  std::unordered_set<const JsonValue*> seen_objs;
  for (auto& c : candidates) {
    if (c.value && c.value->IsObject() && seen_objs.insert(c.value).second) {
      obj_cands.push_back(std::move(c));
    }
  }
  std::sort(obj_cands.begin(), obj_cands.end(), [](const PathMatch& a, const PathMatch& b) {
    return a.depth > b.depth;
  });

  // ObjectSet may consume and free its argument when storing inline.
  for (size_t i = 0; i < obj_cands.size(); ++i) {
    auto* val = i + 1 == obj_cands.size() ? new_val : new_val->Clone();
    if (!val || !obj_cands[i].value->ObjectSet(leaf.key.data(), static_cast<uint32_t>(leaf.key.size()), val)) {
      if (val != new_val) JsonValue::Destroy(val);
      return false;
    }
  }
  return !obj_cands.empty();
}

// --- JSON.SET ---
static void NotifyJsonEvent(ValkeyModuleCtx* ctx, const char* event,
                            ValkeyModuleString* key) {
  ValkeyModule_SignalModifiedKey(ctx, key);
  ValkeyModule_NotifyKeyspaceEvent(ctx, VALKEYMODULE_NOTIFY_MODULE, event, key);
}

// Replace an existing JSON key's root value while preserving its original
// module type (GmJsonDo- vs ReJSON-RL) and absolute expiration time.
static bool ReplaceRootKeepingTTL(ValkeyModuleKey* key, JsonValue* new_val) {
  if (!new_val) return false;
  auto* mt = ValkeyModule_ModuleTypeGetType(key);
  if (!mt) mt = JsonModuleType;
  void* old = nullptr;
  if (ValkeyModule_ModuleTypeReplaceValue(key, mt, new_val, &old) != VALKEYMODULE_OK) {
    JsonValue::Destroy(new_val);
    return false;
  }
  JsonValue::Destroy(static_cast<JsonValue*>(old));
  return true;
}

static int CmdSet(ValkeyModuleCtx* ctx, ValkeyModuleString** argv, int argc) {
  if (argc < 4 || argc > 5) return ValkeyModule_WrongArity(ctx);
  ValkeyModule_AutoMemory(ctx);

  JsonPath path;
  if (!ParsePathFromArg(ctx, argv[2], path)) return VALKEYMODULE_OK;

  auto* new_val = ParseJsonArg(ctx, argv[3]);
  if (!new_val) return VALKEYMODULE_OK;

  bool nx = false, xx = false;
  if (argc == 5) {
    auto opt = ArgView(argv[4]);
    if (MatchArg(opt, "NX")) nx = true;
    else if (MatchArg(opt, "XX")) xx = true;
    else {
      JsonValue::Destroy(new_val);
      return ValkeyModule_ReplyWithError(ctx, "ERR syntax error");
    }
  }

  auto* key = static_cast<ValkeyModuleKey*>(
    ValkeyModule_OpenKey(ctx, argv[1], VALKEYMODULE_READ | VALKEYMODULE_WRITE));
  int key_type = ValkeyModule_KeyType(key);

  if (key_type != VALKEYMODULE_KEYTYPE_EMPTY &&
      key_type != VALKEYMODULE_KEYTYPE_MODULE) {
    JsonValue::Destroy(new_val);
    return ValkeyModule_ReplyWithError(ctx, VALKEYMODULE_ERRORMSG_WRONGTYPE);
  }

  // --- Key already exists ---
  if (key_type == VALKEYMODULE_KEYTYPE_MODULE) {
    auto* existing = GetJsonValue(key);
    if (!existing) {
      JsonValue::Destroy(new_val);
      return ValkeyModule_ReplyWithError(ctx, VALKEYMODULE_ERRORMSG_WRONGTYPE);
    }

    if (IsRootOnlyPath(path)) {
      if (nx) {
        JsonValue::Destroy(new_val);
        return ValkeyModule_ReplyWithNull(ctx);
      }
      ValkeyModule_ModuleTypeSetValue(key, JsonModuleType, new_val);
      NotifyJsonEvent(ctx, "json.set", argv[1]);
      ValkeyModule_ReplicateVerbatim(ctx);
      return ValkeyModule_ReplyWithSimpleString(ctx, "OK");
    }

    if (nx && !path.is_simple) {
      JsonValue::Destroy(new_val);
      return ValkeyModule_ReplyWithError(ctx, "ERR wrong static path");
    }

    EvalBudget budget;
    budget.read_only = true;
    auto matches = EvaluatePath(path, existing, budget);
    if (budget.exhausted) {
      JsonValue::Destroy(new_val);
      return ValkeyModule_ReplyWithError(ctx, kPathLimit);
    }

    if (nx && !matches.empty()) {
      JsonValue::Destroy(new_val);
      return ValkeyModule_ReplyWithNull(ctx);
    }
    if (xx && matches.empty()) {
      JsonValue::Destroy(new_val);
      return ValkeyModule_ReplyWithNull(ctx);
    }

    if (!matches.empty()) {
      PruneAndSortMatchesForMutation(matches);
      int val_depth = static_cast<int>(CalcDepth(new_val));
      for (const auto& m : matches) {
        if (m.depth + val_depth > kMaxJsonDepth) {
          JsonValue::Destroy(new_val);
          return ValkeyModule_ReplyWithError(ctx, "ERR maximum nesting depth exceeded");
        }
      }
      for (size_t i = 0; i < matches.size(); i++) {
        auto* val_to_set = (i == matches.size() - 1) ? new_val : new_val->Clone();
        if (!val_to_set) continue;
        if (!matches[i].parent) {
          ValkeyModule_ModuleTypeSetValue(key, JsonModuleType, val_to_set);
        } else {
          SetAtMatch(matches[i], val_to_set);
        }
      }
    } else {
      bool depth_exceeded = false;
      if (!TryCreateAtLeafKey(path, existing, new_val, budget, &depth_exceeded)) {
        JsonValue::Destroy(new_val);
        if (budget.exhausted) return ValkeyModule_ReplyWithError(ctx, kPathLimit);
        if (depth_exceeded) {
          return ValkeyModule_ReplyWithError(ctx, "ERR maximum nesting depth exceeded");
        }
        switch (ClassifyUnmatchedSetPath(path)) {
          case UnmatchedSetOutcome::kErrWrongStaticPath:
            return ValkeyModule_ReplyWithError(ctx, "ERR wrong static path");
          case UnmatchedSetOutcome::kErrArrayOutOfRange:
            return ValkeyModule_ReplyWithError(ctx, "ERR array index out of range");
          case UnmatchedSetOutcome::kReturnNull:
            return ValkeyModule_ReplyWithNull(ctx);
        }
      }
    }

    NotifyJsonEvent(ctx, "json.set", argv[1]);
    ValkeyModule_ReplicateVerbatim(ctx);
    return ValkeyModule_ReplyWithSimpleString(ctx, "OK");
  }

  // --- Key is empty ---
  if (xx) {
    JsonValue::Destroy(new_val);
    return ValkeyModule_ReplyWithNull(ctx);
  }
  if (!IsRootOnlyPath(path)) {
    JsonValue::Destroy(new_val);
    return ValkeyModule_ReplyWithError(ctx, "ERR new objects must be created at the root");
  }

  ValkeyModule_ModuleTypeSetValue(key, JsonModuleType, new_val);
  NotifyJsonEvent(ctx, "json.set", argv[1]);
  ValkeyModule_ReplicateVerbatim(ctx);
  return ValkeyModule_ReplyWithSimpleString(ctx, "OK");
}

// --- JSON.GET ---
// Both JSON.GET and the local indexer must apply the same path and reply
// budgets. Empty output on success represents a missing legacy path.
static const char* ReadSinglePath(JsonValue* root, std::string_view arg,
                                  const SerializeOptions& opts, std::string& out) {
  const char* err = nullptr;
  const JsonPath* path = ParsePathCached(arg, &err);
  if (!path) return err ? err : "invalid path";
  EvalBudget budget;
  budget.read_only = true;
  auto matches = EvaluatePath(*path, root, budget);
  if (budget.exhausted) return kPathLimit;
  if (path->is_legacy) {
    if (matches.empty()) return nullptr;
    out = JsonSerialize(matches[0].value, opts);
  } else {
    std::vector<const JsonValue*> ptrs;
    ptrs.reserve(matches.size());
    for (const auto& m : matches) ptrs.push_back(m.value);
    out = JsonSerializeArray(ptrs.data(), ptrs.size(), opts);
  }
  return out.empty() ? kReplyLimit : nullptr;
}

static int ReadLocalPath(ValkeyModuleCtx* ctx, ValkeyModuleKey* key, const char* arg,
                         size_t len, ValkeyModuleString** result) {
  *result = nullptr;
  if (ValkeyModule_KeyType(key) != VALKEYMODULE_KEYTYPE_MODULE) return VALKEYMODULE_ERR;
  auto* root = GetJsonValue(key);
  if (!root) return VALKEYMODULE_ERR;
  SerializeOptions opts;
  opts.byte_limit = static_cast<size_t>(JsonReplyLimit);
  std::string json;
  if (ReadSinglePath(root, {arg, len}, opts, json)) return VALKEYMODULE_ERR;
  if (!json.empty()) *result = ValkeyModule_CreateString(ctx, json.data(), json.size());
  return VALKEYMODULE_OK;
}

static int CmdGet(ValkeyModuleCtx* ctx, ValkeyModuleString** argv, int argc) {
  if (argc < 2) return ValkeyModule_WrongArity(ctx);
  ValkeyModule_AutoMemory(ctx);

  auto* root = OpenReadOnly(ctx, argv[1], nullptr);
  if (!root) return VALKEYMODULE_OK;

  SerializeOptions opts{};
  opts.byte_limit = static_cast<size_t>(JsonReplyLimit);
  std::vector<std::string_view> path_args;
  std::string indent_store, newline_store, space_store;

  for (int i = 2; i < argc; i++) {
    auto sv = ArgView(argv[i]);
    if (MatchArg(sv, "INDENT") && i + 1 < argc) {
      indent_store = std::string(ArgView(argv[++i]));
      opts.indent = indent_store.c_str();
    } else if (MatchArg(sv, "NEWLINE") && i + 1 < argc) {
      newline_store = std::string(ArgView(argv[++i]));
      opts.newline = newline_store.c_str();
    } else if (MatchArg(sv, "SPACE") && i + 1 < argc) {
      space_store = std::string(ArgView(argv[++i]));
      opts.space = space_store.c_str();
    } else if (MatchArg(sv, "NOESCAPE")) {
      opts.noescape = true;
    } else {
      path_args.push_back(sv);
    }
  }

  if (path_args.empty()) {
    ReplyWithJsonValue(ctx, root, opts);
    return VALKEYMODULE_OK;
  }

  if (path_args.size() == 1) {
    std::string json;
    if (const char* err = ReadSinglePath(root, path_args[0], opts, json)) return ReplyPathError(ctx, err);
    if (json.empty()) return ValkeyModule_ReplyWithNull(ctx);
    return ValkeyModule_ReplyWithStringBuffer(ctx, json.data(), json.size());
  }

  // Multiple paths:
  // Deduplicate repeated path arguments (preserving first-seen order) so the
  // resulting JSON object never emits duplicate keys (e.g. JSON.GET k .a .a).
  // - All legacy paths: { path: value, ... } (or error if a requested path is missing)
  // - All JSONPath or mixed: { path: [matches...], ... }
  EvalBudget budget;
  budget.read_only = true;
  std::vector<std::string_view> unique_paths;
  unique_paths.reserve(path_args.size());
  std::unordered_set<std::string_view> seen_paths;
  seen_paths.reserve(path_args.size());
  for (std::string_view p : path_args) {
    if (seen_paths.insert(p).second) unique_paths.push_back(p);
  }
  std::vector<std::vector<const JsonValue*>> all_ptrs(unique_paths.size());
  std::vector<NamedMatchList> lists(unique_paths.size());
  bool all_legacy = true;
  for (size_t idx = 0; idx < unique_paths.size(); idx++) {
    const char* err = nullptr;
    const JsonPath* path = ParsePathCached(unique_paths[idx], &err);
    if (!path) {
      return ReplyPathError(ctx, err);
    }
    if (!path->is_legacy) all_legacy = false;
    auto matches = EvaluatePath(*path, root, budget);
    if (budget.exhausted) return ValkeyModule_ReplyWithError(ctx, kPathLimit);
    all_ptrs[idx].reserve(matches.size());
    for (const auto& m : matches) all_ptrs[idx].push_back(m.value);
    lists[idx] = {unique_paths[idx], all_ptrs[idx].data(), all_ptrs[idx].size()};
  }
  std::string json;
  if (all_legacy) {
    std::vector<NamedValue> values;
    values.reserve(unique_paths.size());
    for (size_t idx = 0; idx < unique_paths.size(); idx++) {
      if (all_ptrs[idx].empty()) {
        std::string msg = "ERR Path '" + std::string(unique_paths[idx]) + "' does not exist";
        return ValkeyModule_ReplyWithError(ctx, msg.c_str());
      }
      values.push_back({unique_paths[idx], all_ptrs[idx][0]});
    }
    json = JsonSerializeObjectOfValues(values.data(), values.size(), opts);
  } else {
    json = JsonSerializeObjectOfArrays(lists.data(), lists.size(), opts);
  }
  if (json.empty()) return ValkeyModule_ReplyWithError(ctx, kReplyLimit);
  ValkeyModule_ReplyWithStringBuffer(ctx, json.data(), json.size());
  return VALKEYMODULE_OK;
}

// --- JSON.DEL / JSON.FORGET ---
static int CmdDel(ValkeyModuleCtx* ctx, ValkeyModuleString** argv, int argc) {
  if (argc < 2 || argc > 3) return ValkeyModule_WrongArity(ctx);
  ValkeyModule_AutoMemory(ctx);

  auto* key = static_cast<ValkeyModuleKey*>(
    ValkeyModule_OpenKey(ctx, argv[1], VALKEYMODULE_READ | VALKEYMODULE_WRITE));
  int key_type = ValkeyModule_KeyType(key);

  if (key_type == VALKEYMODULE_KEYTYPE_EMPTY)
    return ValkeyModule_ReplyWithLongLong(ctx, 0);
  if (key_type != VALKEYMODULE_KEYTYPE_MODULE)
    return ValkeyModule_ReplyWithError(ctx, VALKEYMODULE_ERRORMSG_WRONGTYPE);

  auto* root = GetJsonValue(key);
  if (!root) return ValkeyModule_ReplyWithError(ctx, VALKEYMODULE_ERRORMSG_WRONGTYPE);

  JsonPath path;
  if (argc == 3) {
    if (!ParsePathFromArg(ctx, argv[2], path)) return VALKEYMODULE_OK;
  } else {
    path.segments.push_back({PathSegType::kRoot, {}, 0, {}});
    path.is_legacy = true;
  }

  if (IsRootOnlyPath(path)) {
    ValkeyModule_DeleteKey(key);
    NotifyJsonEvent(ctx, "json.del", argv[1]);
    ValkeyModule_ReplicateVerbatim(ctx);
    return ValkeyModule_ReplyWithLongLong(ctx, 1);
  }

  EvalBudget budget;
  budget.read_only = true;
  auto matches = EvaluatePath(path, root, budget);
  if (budget.exhausted) return ValkeyModule_ReplyWithError(ctx, kPathLimit);
  if (matches.empty()) return ValkeyModule_ReplyWithLongLong(ctx, 0);

  PruneAndSortMatchesForMutation(matches);

  int deleted = 0;
  bool key_deleted = false;
  for (auto& m : matches) {
    if (!m.parent) {
      ValkeyModule_DeleteKey(key);
      key_deleted = true;
      deleted++;
      break;
    }
    if (DeleteAtMatch(m)) deleted++;
  }

  if (deleted > 0) {
    // Follow RedisJSON v8.12.0: when JSON.DEL/JSON.FORGET deletes elements/keys
    // and leaves the root array or object empty, delete the key itself.
    if (!key_deleted &&
        ((root->IsArray() && root->ArrayLen() == 0) ||
         (root->IsObject() && root->ObjectLen() == 0))) {
      ValkeyModule_DeleteKey(key);
    }
    NotifyJsonEvent(ctx, "json.del", argv[1]);
    ValkeyModule_ReplicateVerbatim(ctx);
  }
  return ValkeyModule_ReplyWithLongLong(ctx, deleted);
}

// --- JSON.TYPE ---
static int CmdType(ValkeyModuleCtx* ctx, ValkeyModuleString** argv, int argc) {
  if (argc < 2 || argc > 3) return ValkeyModule_WrongArity(ctx);
  ValkeyModule_AutoMemory(ctx);

  auto* root = OpenReadOnly(ctx, argv[1], nullptr);
  if (!root) return VALKEYMODULE_OK;

  JsonPath path;
  if (argc == 3) {
    if (!ParsePathFromArg(ctx, argv[2], path)) return VALKEYMODULE_OK;
  } else {
    path.segments.push_back({PathSegType::kRoot, {}, 0, {}});
    path.is_legacy = true;
  }

  EvalBudget budget;
  budget.read_only = true;
  auto matches = EvaluatePath(path, root, budget);
  if (budget.exhausted) return ValkeyModule_ReplyWithError(ctx, kPathLimit);

  if (path.is_legacy) {
    if (matches.empty()) return ValkeyModule_ReplyWithNull(ctx);
    return ValkeyModule_ReplyWithSimpleString(ctx, JsonTypeName(matches[0].value->Type()));
  }

  ValkeyModule_ReplyWithArray(ctx, matches.size());
  for (auto& m : matches) {
    ValkeyModule_ReplyWithSimpleString(ctx, JsonTypeName(m.value->Type()));
  }
  return VALKEYMODULE_OK;
}

// --- JSON.ARRAPPEND ---
static int CmdArrAppend(ValkeyModuleCtx* ctx, ValkeyModuleString** argv, int argc) {
  if (argc < 4) return ValkeyModule_WrongArity(ctx);
  ValkeyModule_AutoMemory(ctx);

  auto* key = static_cast<ValkeyModuleKey*>(
    ValkeyModule_OpenKey(ctx, argv[1], VALKEYMODULE_READ | VALKEYMODULE_WRITE));
  if (ValkeyModule_KeyType(key) == VALKEYMODULE_KEYTYPE_EMPTY)
    return ValkeyModule_ReplyWithError(ctx, "ERR key does not exist");
  auto* root = GetJsonValue(key);
  if (!root) return ValkeyModule_ReplyWithError(ctx, VALKEYMODULE_ERRORMSG_WRONGTYPE);

  JsonPath path;
  if (!ParsePathFromArg(ctx, argv[2], path)) return VALKEYMODULE_OK;

  std::vector<JsonValue*> values;
  for (int i = 3; i < argc; i++) {
    auto* v = ParseJsonArg(ctx, argv[i]);
    if (!v) {
      for (auto* prev : values) JsonValue::Destroy(prev);
      return VALKEYMODULE_OK;
    }
    values.push_back(v);
  }

  EvalBudget budget;
  budget.read_only = true;
  auto matches = EvaluatePath(path, root, budget);
  if (budget.exhausted) {
    for (auto* v : values) JsonValue::Destroy(v);
    return ValkeyModule_ReplyWithError(ctx, kPathLimit);
  }
  int max_val_depth = 0;
  for (auto* v : values) {
    max_val_depth = std::max(max_val_depth, static_cast<int>(CalcDepth(v)));
  }

  if (path.is_legacy) {
    if (matches.empty() || !matches[0].value->IsArray()) {
      for (auto* v : values) JsonValue::Destroy(v);
      return ValkeyModule_ReplyWithError(ctx, "ERR path does not exist or is not an array");
    }
    if (matches[0].depth + 1 + max_val_depth > kMaxJsonDepth) {
      for (auto* v : values) JsonValue::Destroy(v);
      return ValkeyModule_ReplyWithError(ctx, "ERR maximum nesting depth exceeded");
    }
    auto* arr = matches[0].value;
    for (auto* v : values) arr->ArrayAppend(v);
    NotifyJsonEvent(ctx, "json.arrappend", argv[1]);
    ValkeyModule_ReplicateVerbatim(ctx);
    return ValkeyModule_ReplyWithLongLong(ctx, arr->ArrayLen());
  }

  for (const auto& m : matches) {
    if (m.value->IsArray() && m.depth + 1 + max_val_depth > kMaxJsonDepth) {
      for (auto* v : values) JsonValue::Destroy(v);
      return ValkeyModule_ReplyWithError(ctx, "ERR maximum nesting depth exceeded");
    }
  }

  // Mutate deepest arrays first so unpacking an outer InlineArray never invalidates
  // inner match pointers, while buffering replies to preserve original match order.
  std::vector<size_t> order(matches.size());
  for (size_t i = 0; i < matches.size(); i++) order[i] = i;
  std::stable_sort(order.begin(), order.end(), [&](size_t a, size_t b) {
    return matches[a].depth > matches[b].depth;
  });

  std::vector<int64_t> reply_lens(matches.size(), -1);
  std::unordered_map<MatchLocKey, int64_t, MatchLocHash> done_locs;
  bool changed = false;
  for (size_t p = 0; p < order.size(); p++) {
    size_t idx = order[p];
    auto& m = matches[idx];
    if (!m.value->IsArray()) continue;
    MatchLocKey loc = MakeMatchLoc(m);
    if (auto it = done_locs.find(loc); it != done_locs.end()) {
      reply_lens[idx] = it->second;
      continue;
    }
    for (auto* v : values) m.value->ArrayAppend(v->Clone());
    int64_t new_len = static_cast<int64_t>(m.value->ArrayLen());
    done_locs.emplace(std::move(loc), new_len);
    reply_lens[idx] = new_len;
    changed = true;
  }
  for (auto* v : values) JsonValue::Destroy(v);

  ValkeyModule_ReplyWithArray(ctx, matches.size());
  for (size_t i = 0; i < matches.size(); i++) {
    if (reply_lens[i] < 0) ValkeyModule_ReplyWithNull(ctx);
    else ValkeyModule_ReplyWithLongLong(ctx, reply_lens[i]);
  }
  if (changed) {
    NotifyJsonEvent(ctx, "json.arrappend", argv[1]);
    ValkeyModule_ReplicateVerbatim(ctx);
  }
  return VALKEYMODULE_OK;
}

// --- JSON.ARRINDEX ---
static int CmdArrIndex(ValkeyModuleCtx* ctx, ValkeyModuleString** argv, int argc) {
  if (argc < 4 || argc > 6) return ValkeyModule_WrongArity(ctx);
  ValkeyModule_AutoMemory(ctx);

  auto* root = OpenReadOnly(ctx, argv[1], nullptr);
  if (!root) return VALKEYMODULE_OK;

  JsonPath path;
  if (!ParsePathFromArg(ctx, argv[2], path)) return VALKEYMODULE_OK;

  auto* search_val = ParseJsonArg(ctx, argv[3]);
  if (!search_val) return VALKEYMODULE_OK;

  long long start_arg = 0, stop_arg = 0;
  bool stop_set = false;
  if (argc >= 5) {
    if (ValkeyModule_StringToLongLong(argv[4], &start_arg) != VALKEYMODULE_OK) {
      JsonValue::Destroy(search_val);
      return ValkeyModule_ReplyWithError(ctx, "ERR invalid start index");
    }
  }
  if (argc >= 6) {
    if (ValkeyModule_StringToLongLong(argv[5], &stop_arg) != VALKEYMODULE_OK) {
      JsonValue::Destroy(search_val);
      return ValkeyModule_ReplyWithError(ctx, "ERR invalid stop index");
    }
    stop_set = true;
  }

  EvalBudget budget;
  budget.read_only = true;
  auto matches = EvaluatePath(path, root, budget);
  if (budget.exhausted) {
    JsonValue::Destroy(search_val);
    return ValkeyModule_ReplyWithError(ctx, kPathLimit);
  }

  auto FindIndex = [&](JsonValue* arr_val) -> long long {
    int64_t len = static_cast<int64_t>(arr_val->ArrayLen());
    if (len == 0) return -1;
    // RedisJSON v8.12.0: clamp start to [0, len - 1] on non-empty arrays;
    // stop == 0 (omitted or explicit) means end of array (len).
    int64_t s = start_arg < 0 ? start_arg + len : start_arg;
    if (s < 0) s = 0;
    if (s >= len) s = len - 1;
    int64_t e = (!stop_set || stop_arg == 0) ? len : (stop_arg < 0 ? stop_arg + len : stop_arg);
    if (e < 0) e = 0;
    if (e > len) e = len;
    if (arr_val->IsIntArray()) {
      if (search_val->Type() != JsonType::kInteger && search_val->Type() != JsonType::kNumber) {
        return -1;
      }
      const int64_t* data = arr_val->IntArrayData();
      if (search_val->Type() == JsonType::kInteger) {
        if (search_val->IsUnsigned()) return -1;
        int64_t target = search_val->GetInteger();
        for (int64_t i = s; i < e; i++) {
          if (data[i] == target) return static_cast<long long>(i);
        }
      } else {
        double target = search_val->GetNumber();
        if (!std::isfinite(target) || std::trunc(target) != target ||
            target < -9223372036854775808.0 || target >= 9223372036854775808.0) {
          return -1;
        }
        int64_t itarget = static_cast<int64_t>(target);
        for (int64_t i = s; i < e; i++) {
          if (data[i] == itarget) return static_cast<long long>(i);
        }
      }
      return -1;
    }
    if (arr_val->IsDoubleArray()) {
      if (search_val->Type() != JsonType::kInteger && search_val->Type() != JsonType::kNumber) {
        return -1;
      }
      const double* data = arr_val->DoubleArrayData();
      if (search_val->Type() == JsonType::kInteger) {
        if (search_val->IsUnsigned()) {
          uint64_t target = search_val->GetUnsigned();
          for (int64_t i = s; i < e; i++) {
            if (JsonValue::UintEqualsDouble(target, data[i])) return static_cast<long long>(i);
          }
        } else {
          int64_t target = search_val->GetInteger();
          for (int64_t i = s; i < e; i++) {
            if (JsonValue::IntEqualsDouble(target, data[i])) return static_cast<long long>(i);
          }
        }
        return -1;
      }
      double target = search_val->GetNumber();
      for (int64_t i = s; i < e; i++) {
        if (data[i] == target) return static_cast<long long>(i);
      }
      return -1;
    }
    for (int64_t i = s; i < e; i++) {
      if (i >= 0 && i < len &&
          arr_val->ArrayGet(static_cast<uint32_t>(i))->DeepEqual(search_val)) {
        return static_cast<long long>(i);
      }
    }
    return -1;
  };

  if (path.is_legacy) {
    if (matches.empty()) {
      JsonValue::Destroy(search_val);
      return ValkeyModule_ReplyWithError(ctx, "ERR path does not exist");
    }
    if (!matches[0].value->IsArray()) {
      JsonValue::Destroy(search_val);
      return ValkeyModule_ReplyWithError(ctx, "ERR path is not an array");
    }
    long long idx = FindIndex(matches[0].value);
    JsonValue::Destroy(search_val);
    return ValkeyModule_ReplyWithLongLong(ctx, idx);
  }

  ValkeyModule_ReplyWithArray(ctx, matches.size());
  for (auto& m : matches) {
    if (!m.value->IsArray()) {
      ValkeyModule_ReplyWithNull(ctx);
      continue;
    }
    ValkeyModule_ReplyWithLongLong(ctx, FindIndex(m.value));
  }
  JsonValue::Destroy(search_val);
  return VALKEYMODULE_OK;
}

// --- JSON.ARRINSERT ---
static int CmdArrInsert(ValkeyModuleCtx* ctx, ValkeyModuleString** argv, int argc) {
  if (argc < 5) return ValkeyModule_WrongArity(ctx);
  ValkeyModule_AutoMemory(ctx);

  auto* key = static_cast<ValkeyModuleKey*>(
    ValkeyModule_OpenKey(ctx, argv[1], VALKEYMODULE_READ | VALKEYMODULE_WRITE));
  if (ValkeyModule_KeyType(key) == VALKEYMODULE_KEYTYPE_EMPTY)
    return ValkeyModule_ReplyWithError(ctx, "ERR key does not exist");
  auto* root = GetJsonValue(key);
  if (!root) return ValkeyModule_ReplyWithError(ctx, VALKEYMODULE_ERRORMSG_WRONGTYPE);

  JsonPath path;
  if (!ParsePathFromArg(ctx, argv[2], path)) return VALKEYMODULE_OK;

  long long index_arg;
  if (ValkeyModule_StringToLongLong(argv[3], &index_arg) != VALKEYMODULE_OK)
    return ValkeyModule_ReplyWithError(ctx, "ERR invalid index");

  std::vector<JsonValue*> values;
  for (int i = 4; i < argc; i++) {
    auto* v = ParseJsonArg(ctx, argv[i]);
    if (!v) {
      for (auto* prev : values) JsonValue::Destroy(prev);
      return VALKEYMODULE_OK;
    }
    values.push_back(v);
  }

  EvalBudget budget;
  budget.read_only = true;
  auto matches = EvaluatePath(path, root, budget);
  if (budget.exhausted) {
    for (auto* v : values) JsonValue::Destroy(v);
    return ValkeyModule_ReplyWithError(ctx, kPathLimit);
  }
  int max_val_depth = 0;
  for (auto* v : values) {
    max_val_depth = std::max(max_val_depth, static_cast<int>(CalcDepth(v)));
  }

  if (path.is_legacy) {
    if (matches.empty() || !matches[0].value->IsArray()) {
      for (auto* v : values) JsonValue::Destroy(v);
      return ValkeyModule_ReplyWithError(ctx, "ERR path does not exist or is not an array");
    }
    if (matches[0].depth + 1 + max_val_depth > kMaxJsonDepth) {
      for (auto* v : values) JsonValue::Destroy(v);
      return ValkeyModule_ReplyWithError(ctx, "ERR maximum nesting depth exceeded");
    }
    auto* arr = matches[0].value;
    int64_t len = static_cast<int64_t>(arr->ArrayLen());
    int64_t idx = index_arg < 0 ? index_arg + len : index_arg;
    if (idx < 0 || idx > len) {
      for (auto* v : values) JsonValue::Destroy(v);
      return ValkeyModule_ReplyWithError(ctx, "ERR index out of range");
    }
    for (size_t i = 0; i < values.size(); i++) {
      arr->ArrayInsert(static_cast<uint32_t>(idx + static_cast<int64_t>(i)), values[i]);
    }
    NotifyJsonEvent(ctx, "json.arrinsert", argv[1]);
    ValkeyModule_ReplicateVerbatim(ctx);
    return ValkeyModule_ReplyWithLongLong(ctx, arr->ArrayLen());
  }

  // Pre-validate depth and insertion index for ALL matched arrays before
  // mutating any target (all-or-nothing atomicity).
  for (const auto& m : matches) {
    if (!m.value->IsArray()) continue;
    if (m.depth + 1 + max_val_depth > kMaxJsonDepth) {
      for (auto* v : values) JsonValue::Destroy(v);
      return ValkeyModule_ReplyWithError(ctx, "ERR maximum nesting depth exceeded");
    }
    int64_t len = static_cast<int64_t>(m.value->ArrayLen());
    int64_t idx = index_arg < 0 ? index_arg + len : index_arg;
    if (idx < 0 || idx > len) {
      for (auto* v : values) JsonValue::Destroy(v);
      return ValkeyModule_ReplyWithError(ctx, "ERR index out of range");
    }
  }

  // Mutate deepest arrays first so unpacking an outer InlineArray never invalidates
  // inner match pointers, while buffering replies to preserve original match order.
  std::vector<size_t> order(matches.size());
  for (size_t i = 0; i < matches.size(); i++) order[i] = i;
  std::stable_sort(order.begin(), order.end(), [&](size_t a, size_t b) {
    return matches[a].depth > matches[b].depth;
  });

  std::vector<int64_t> reply_lens(matches.size(), -1);
  std::unordered_map<MatchLocKey, int64_t, MatchLocHash> done_locs;

  bool changed = false;
  for (size_t pos : order) {
    auto& m = matches[pos];
    if (!m.value->IsArray()) continue;
    MatchLocKey loc = MakeMatchLoc(m);
    if (auto it = done_locs.find(loc); it != done_locs.end()) {
      reply_lens[pos] = it->second;
      continue;
    }
    auto* arr = m.value;
    int64_t len = static_cast<int64_t>(arr->ArrayLen());
    int64_t idx = index_arg < 0 ? index_arg + len : index_arg;
    for (size_t i = 0; i < values.size(); i++) {
      auto* cloned = values[i]->Clone();
      if (!cloned) break;
      arr->ArrayInsert(static_cast<uint32_t>(idx + static_cast<int64_t>(i)), cloned);
    }
    int64_t new_len = static_cast<int64_t>(arr->ArrayLen());
    done_locs.emplace(std::move(loc), new_len);
    reply_lens[pos] = new_len;
    changed = true;
  }
  for (auto* v : values) JsonValue::Destroy(v);

  ValkeyModule_ReplyWithArray(ctx, matches.size());
  for (int64_t rlen : reply_lens) {
    if (rlen < 0) ValkeyModule_ReplyWithNull(ctx);
    else ValkeyModule_ReplyWithLongLong(ctx, rlen);
  }
  if (changed) {
    NotifyJsonEvent(ctx, "json.arrinsert", argv[1]);
    ValkeyModule_ReplicateVerbatim(ctx);
  }
  return VALKEYMODULE_OK;
}

// --- JSON.ARRLEN ---
static int CmdArrLen(ValkeyModuleCtx* ctx, ValkeyModuleString** argv, int argc) {
  if (argc < 2 || argc > 3) return ValkeyModule_WrongArity(ctx);
  ValkeyModule_AutoMemory(ctx);

  auto* root = OpenReadOnly(ctx, argv[1], nullptr);
  if (!root) return VALKEYMODULE_OK;

  JsonPath path;
  if (argc == 3) {
    if (!ParsePathFromArg(ctx, argv[2], path)) return VALKEYMODULE_OK;
  } else {
    path.segments.push_back({PathSegType::kRoot, {}, 0, {}});
    path.is_legacy = true;
  }

  EvalBudget budget;
  budget.read_only = true;
  auto matches = EvaluatePath(path, root, budget);
  if (budget.exhausted) return ValkeyModule_ReplyWithError(ctx, kPathLimit);

  if (path.is_legacy) {
    if (matches.empty()) return ValkeyModule_ReplyWithNull(ctx);
    if (!matches[0].value->IsArray()) return ValkeyModule_ReplyWithNull(ctx);
    return ValkeyModule_ReplyWithLongLong(ctx, matches[0].value->ArrayLen());
  }

  ValkeyModule_ReplyWithArray(ctx, matches.size());
  for (auto& m : matches) {
    if (!m.value->IsArray()) ValkeyModule_ReplyWithNull(ctx);
    else ValkeyModule_ReplyWithLongLong(ctx, m.value->ArrayLen());
  }
  return VALKEYMODULE_OK;
}

// --- JSON.ARRPOP ---
static int CmdArrPop(ValkeyModuleCtx* ctx, ValkeyModuleString** argv, int argc) {
  if (argc < 2 || argc > 4) return ValkeyModule_WrongArity(ctx);
  ValkeyModule_AutoMemory(ctx);

  auto* key = static_cast<ValkeyModuleKey*>(
    ValkeyModule_OpenKey(ctx, argv[1], VALKEYMODULE_READ | VALKEYMODULE_WRITE));
  if (ValkeyModule_KeyType(key) == VALKEYMODULE_KEYTYPE_EMPTY)
    return ValkeyModule_ReplyWithError(ctx, "ERR key does not exist");
  auto* root = GetJsonValue(key);
  if (!root) return ValkeyModule_ReplyWithError(ctx, VALKEYMODULE_ERRORMSG_WRONGTYPE);

  JsonPath path;
  if (argc >= 3) {
    if (!ParsePathFromArg(ctx, argv[2], path)) return VALKEYMODULE_OK;
  } else {
    path.segments.push_back({PathSegType::kRoot, {}, 0, {}});
    path.is_legacy = true;
  }

  long long pop_index_arg = -1;
  if (argc == 4) {
    if (ValkeyModule_StringToLongLong(argv[3], &pop_index_arg) != VALKEYMODULE_OK)
      return ValkeyModule_ReplyWithError(ctx, "ERR invalid index");
  }

  auto PopResolved = [&](JsonValue* arr) -> JsonValue* {
    int64_t len = static_cast<int64_t>(arr->ArrayLen());
    if (len == 0) return nullptr;
    int64_t idx = pop_index_arg < 0 ? pop_index_arg + len : pop_index_arg;
    if (idx < 0) idx = 0;
    if (idx >= len) idx = len - 1;
    return arr->ArrayPop(static_cast<int32_t>(idx));
  };

  EvalBudget budget;
  budget.read_only = true;
  auto matches = EvaluatePath(path, root, budget);
  if (budget.exhausted) return ValkeyModule_ReplyWithError(ctx, kPathLimit);

  if (path.is_legacy) {
    if (matches.empty() || !matches[0].value->IsArray())
      return ValkeyModule_ReplyWithError(ctx, "ERR path does not exist or is not an array");
    auto* arr = matches[0].value;
    if (arr->ArrayLen() == 0) return ValkeyModule_ReplyWithNull(ctx);
    auto* popped = PopResolved(arr);
    if (!popped) return ValkeyModule_ReplyWithNull(ctx);
    ReplyWithJsonValue(ctx, popped);
    JsonValue::Destroy(popped);
    NotifyJsonEvent(ctx, "json.arrpop", argv[1]);
    ValkeyModule_ReplicateVerbatim(ctx);
    return VALKEYMODULE_OK;
  }

  // Process deepest arrays first to avoid UAF if an outer array pops an inner matched array.
  std::vector<size_t> order(matches.size());
  for (size_t i = 0; i < matches.size(); i++) order[i] = i;
  std::stable_sort(order.begin(), order.end(), [&](size_t a, size_t b) {
    return matches[a].depth > matches[b].depth;
  });

  std::vector<std::string> replies(matches.size());
  std::vector<bool> has_reply(matches.size(), false);
  std::unordered_map<MatchLocKey, std::pair<bool, std::string>, MatchLocHash> done_locs;
  bool changed = false;
  for (size_t idx : order) {
    auto& m = matches[idx];
    if (!m.value->IsArray()) continue;
    MatchLocKey loc = MakeMatchLoc(m);
    if (auto it = done_locs.find(loc); it != done_locs.end()) {
      has_reply[idx] = it->second.first;
      replies[idx] = it->second.second;
      continue;
    }
    if (m.value->ArrayLen() == 0) {
      done_locs.emplace(std::move(loc), std::make_pair(false, std::string()));
      continue;
    }
    auto* popped = PopResolved(m.value);
    if (!popped) {
      done_locs.emplace(std::move(loc), std::make_pair(false, std::string()));
      continue;
    }
    replies[idx] = JsonSerialize(popped);
    has_reply[idx] = true;
    done_locs.emplace(std::move(loc), std::make_pair(true, replies[idx]));
    JsonValue::Destroy(popped);
    changed = true;
  }

  ValkeyModule_ReplyWithArray(ctx, matches.size());
  for (size_t i = 0; i < matches.size(); i++) {
    if (!has_reply[i]) ValkeyModule_ReplyWithNull(ctx);
    else ValkeyModule_ReplyWithStringBuffer(ctx, replies[i].data(), replies[i].size());
  }
  if (changed) {
    NotifyJsonEvent(ctx, "json.arrpop", argv[1]);
    ValkeyModule_ReplicateVerbatim(ctx);
  }
  return VALKEYMODULE_OK;
}

// --- JSON.ARRTRIM ---
static int CmdArrTrim(ValkeyModuleCtx* ctx, ValkeyModuleString** argv, int argc) {
  if (argc != 5) return ValkeyModule_WrongArity(ctx);
  ValkeyModule_AutoMemory(ctx);

  auto* key = static_cast<ValkeyModuleKey*>(
    ValkeyModule_OpenKey(ctx, argv[1], VALKEYMODULE_READ | VALKEYMODULE_WRITE));
  if (ValkeyModule_KeyType(key) == VALKEYMODULE_KEYTYPE_EMPTY)
    return ValkeyModule_ReplyWithError(ctx, "ERR key does not exist");
  auto* root = GetJsonValue(key);
  if (!root) return ValkeyModule_ReplyWithError(ctx, VALKEYMODULE_ERRORMSG_WRONGTYPE);

  JsonPath path;
  if (!ParsePathFromArg(ctx, argv[2], path)) return VALKEYMODULE_OK;

  long long start_arg, stop_arg;
  if (ValkeyModule_StringToLongLong(argv[3], &start_arg) != VALKEYMODULE_OK ||
      ValkeyModule_StringToLongLong(argv[4], &stop_arg) != VALKEYMODULE_OK)
    return ValkeyModule_ReplyWithError(ctx, "ERR invalid index");

  EvalBudget budget;
  budget.read_only = true;
  auto matches = EvaluatePath(path, root, budget);
  if (budget.exhausted) return ValkeyModule_ReplyWithError(ctx, kPathLimit);

  auto TrimResolved = [&](JsonValue* arr) -> bool {
    int64_t len = static_cast<int64_t>(arr->ArrayLen());
    if (len == 0) return false;
    int64_t s = start_arg < 0 ? start_arg + len : start_arg;
    int64_t e = stop_arg < 0 ? stop_arg + len : stop_arg;
    if (s < 0) s = 0;
    if (e < 0 || s >= len || s > e) {
      arr->Clear();
      return true;
    }
    if (e >= len) e = len - 1;
    if (s == 0 && e == len - 1) return false;
    arr->ArrayTrim(static_cast<uint32_t>(s), static_cast<uint32_t>(e));
    return true;
  };

  if (path.is_legacy) {
    if (matches.empty() || !matches[0].value->IsArray())
      return ValkeyModule_ReplyWithError(ctx, "ERR path does not exist or is not an array");
    auto* arr = matches[0].value;
    if (TrimResolved(arr)) {
      NotifyJsonEvent(ctx, "json.arrtrim", argv[1]);
      ValkeyModule_ReplicateVerbatim(ctx);
    }
    return ValkeyModule_ReplyWithLongLong(ctx, arr->ArrayLen());
  }

  // Process deepest arrays first to avoid UAF if an outer trim destroys inner matched arrays.
  std::vector<size_t> order(matches.size());
  for (size_t i = 0; i < matches.size(); i++) order[i] = i;
  std::stable_sort(order.begin(), order.end(), [&](size_t a, size_t b) {
    return matches[a].depth > matches[b].depth;
  });

  std::vector<long long> new_lens(matches.size(), -1);
  std::unordered_map<MatchLocKey, long long, MatchLocHash> done_locs;
  bool changed = false;
  for (size_t idx : order) {
    auto& m = matches[idx];
    if (!m.value->IsArray()) continue;
    MatchLocKey loc = MakeMatchLoc(m);
    if (auto it = done_locs.find(loc); it != done_locs.end()) {
      new_lens[idx] = it->second;
      continue;
    }
    if (TrimResolved(m.value)) changed = true;
    long long nlen = static_cast<long long>(m.value->ArrayLen());
    done_locs.emplace(std::move(loc), nlen);
    new_lens[idx] = nlen;
  }

  ValkeyModule_ReplyWithArray(ctx, matches.size());
  for (size_t i = 0; i < matches.size(); i++) {
    if (new_lens[i] < 0) ValkeyModule_ReplyWithNull(ctx);
    else ValkeyModule_ReplyWithLongLong(ctx, new_lens[i]);
  }
  if (changed) {
    NotifyJsonEvent(ctx, "json.arrtrim", argv[1]);
    ValkeyModule_ReplicateVerbatim(ctx);
  }
  return VALKEYMODULE_OK;
}

// --- JSON.STRAPPEND ---
static int CmdStrAppend(ValkeyModuleCtx* ctx, ValkeyModuleString** argv, int argc) {
  if (argc < 3 || argc > 4) return ValkeyModule_WrongArity(ctx);
  ValkeyModule_AutoMemory(ctx);

  auto* key = static_cast<ValkeyModuleKey*>(
    ValkeyModule_OpenKey(ctx, argv[1], VALKEYMODULE_READ | VALKEYMODULE_WRITE));
  if (ValkeyModule_KeyType(key) == VALKEYMODULE_KEYTYPE_EMPTY)
    return ValkeyModule_ReplyWithError(ctx, "ERR key does not exist");
  auto* root = GetJsonValue(key);
  if (!root) return ValkeyModule_ReplyWithError(ctx, VALKEYMODULE_ERRORMSG_WRONGTYPE);

  int path_idx, val_idx;
  if (argc == 4) { path_idx = 2; val_idx = 3; }
  else { path_idx = -1; val_idx = 2; }

  JsonPath path;
  if (path_idx >= 0) {
    if (!ParsePathFromArg(ctx, argv[path_idx], path)) return VALKEYMODULE_OK;
  } else {
    path.segments.push_back({PathSegType::kRoot, {}, 0, {}});
    path.is_legacy = true;
  }

  auto* append_val = ParseJsonArg(ctx, argv[val_idx]);
  if (!append_val) return VALKEYMODULE_OK;
  if (!append_val->IsString()) {
    JsonValue::Destroy(append_val);
    return ValkeyModule_ReplyWithError(ctx, "ERR value must be a JSON string");
  }
  auto append_sv = append_val->GetString();

  EvalBudget budget;
  budget.read_only = true;
  auto matches = EvaluatePath(path, root, budget);
  if (budget.exhausted) {
    JsonValue::Destroy(append_val);
    return ValkeyModule_ReplyWithError(ctx, kPathLimit);
  }

  if (path.is_legacy) {
    if (matches.empty() || !matches[0].value->IsString()) {
      JsonValue::Destroy(append_val);
      return ValkeyModule_ReplyWithError(ctx, "ERR path does not exist or is not a string");
    }
    auto* str_val = matches[0].value;
    if (!str_val->StringAppend(append_sv)) {
      JsonValue::Destroy(append_val);
      return ValkeyModule_ReplyWithError(ctx, "ERR string append failed or overflow");
    }
    size_t new_len = str_val->GetString().size();
    JsonValue::Destroy(append_val);
    NotifyJsonEvent(ctx, "json.strappend", argv[1]);
    ValkeyModule_ReplicateVerbatim(ctx);
    return ValkeyModule_ReplyWithLongLong(ctx, static_cast<long long>(new_len));
  }

  ValkeyModule_ReplyWithArray(ctx, matches.size());
  std::unordered_map<MatchLocKey, long long, MatchLocHash> done_locs;
  bool changed = false;
  for (auto& m : matches) {
    if (!m.value->IsString()) { ValkeyModule_ReplyWithNull(ctx); continue; }
    MatchLocKey loc = MakeMatchLoc(m);
    if (auto it = done_locs.find(loc); it != done_locs.end()) {
      if (it->second < 0) ValkeyModule_ReplyWithNull(ctx);
      else ValkeyModule_ReplyWithLongLong(ctx, it->second);
      continue;
    }
    if (!m.value->StringAppend(append_sv)) {
      done_locs.emplace(std::move(loc), -1);
      ValkeyModule_ReplyWithNull(ctx);
      continue;
    }
    long long nlen = static_cast<long long>(m.value->GetString().size());
    done_locs.emplace(std::move(loc), nlen);
    ValkeyModule_ReplyWithLongLong(ctx, nlen);
    changed = true;
  }
  JsonValue::Destroy(append_val);
  if (changed) {
    NotifyJsonEvent(ctx, "json.strappend", argv[1]);
    ValkeyModule_ReplicateVerbatim(ctx);
  }
  return VALKEYMODULE_OK;
}

// --- JSON.STRLEN ---
static int CmdStrLen(ValkeyModuleCtx* ctx, ValkeyModuleString** argv, int argc) {
  if (argc < 2 || argc > 3) return ValkeyModule_WrongArity(ctx);
  ValkeyModule_AutoMemory(ctx);

  auto* root = OpenReadOnly(ctx, argv[1], nullptr);
  if (!root) return VALKEYMODULE_OK;

  JsonPath path;
  if (argc == 3) {
    if (!ParsePathFromArg(ctx, argv[2], path)) return VALKEYMODULE_OK;
  } else {
    path.segments.push_back({PathSegType::kRoot, {}, 0, {}});
    path.is_legacy = true;
  }

  EvalBudget budget;
  budget.read_only = true;
  auto matches = EvaluatePath(path, root, budget);
  if (budget.exhausted) return ValkeyModule_ReplyWithError(ctx, kPathLimit);

  if (path.is_legacy) {
    if (matches.empty() || !matches[0].value->IsString())
      return ValkeyModule_ReplyWithNull(ctx);
    return ValkeyModule_ReplyWithLongLong(ctx, matches[0].value->GetString().size());
  }

  ValkeyModule_ReplyWithArray(ctx, matches.size());
  for (auto& m : matches) {
    if (!m.value->IsString()) ValkeyModule_ReplyWithNull(ctx);
    else ValkeyModule_ReplyWithLongLong(ctx, m.value->GetString().size());
  }
  return VALKEYMODULE_OK;
}

__extension__ using JsonInt128 = __int128;
__extension__ using JsonUint128 = unsigned __int128;

static JsonValue* AddJsonNumbers(const JsonValue* lhs, const JsonValue* rhs, bool& overflow) {
  overflow = false;
  if (lhs->IsInteger() && rhs->IsInteger()) {
    JsonInt128 a = lhs->IsUnsigned() ? static_cast<JsonInt128>(lhs->GetUnsigned())
                                     : static_cast<JsonInt128>(lhs->GetInteger());
    JsonInt128 b = rhs->IsUnsigned() ? static_cast<JsonInt128>(rhs->GetUnsigned())
                                     : static_cast<JsonInt128>(rhs->GetInteger());
    JsonInt128 sum = a + b;
    if (sum >= static_cast<JsonInt128>(INT64_MIN) && sum <= static_cast<JsonInt128>(INT64_MAX)) {
      return JsonValue::CreateInteger(static_cast<int64_t>(sum));
    }
    if (sum > static_cast<JsonInt128>(INT64_MAX) && sum <= static_cast<JsonInt128>(UINT64_MAX)) {
      return JsonValue::CreateUnsigned(static_cast<uint64_t>(sum));
    }
    double res = static_cast<double>(sum);
    if (!std::isfinite(res)) { overflow = true; return nullptr; }
    return JsonValue::CreateNumber(res);
  }
  double res = lhs->GetNumber() + rhs->GetNumber();
  if (!std::isfinite(res)) { overflow = true; return nullptr; }
  return JsonValue::CreateNumber(res);
}

static JsonValue* MultJsonNumbers(const JsonValue* lhs, const JsonValue* rhs, bool& overflow) {
  overflow = false;
  if (lhs->IsInteger() && rhs->IsInteger()) {
    auto SplitSignMag = [](const JsonValue* v, bool& neg) -> uint64_t {
      if (v->IsUnsigned()) {
        neg = false;
        return v->GetUnsigned();
      }
      int64_t iv = v->GetInteger();
      neg = (iv < 0);
      return neg ? (0ULL - static_cast<uint64_t>(iv)) : static_cast<uint64_t>(iv);
    };
    bool neg_a = false, neg_b = false;
    uint64_t ua = SplitSignMag(lhs, neg_a);
    uint64_t ub = SplitSignMag(rhs, neg_b);
    JsonUint128 uprod =
        static_cast<JsonUint128>(ua) * static_cast<JsonUint128>(ub);
    if (uprod == 0) return JsonValue::CreateInteger(0);
    bool neg = neg_a ^ neg_b;
    if (!neg) {
      if (uprod <= static_cast<uint64_t>(INT64_MAX)) {
        return JsonValue::CreateInteger(static_cast<int64_t>(uprod));
      }
      if (uprod <= UINT64_MAX) {
        return JsonValue::CreateUnsigned(static_cast<uint64_t>(uprod));
      }
      double res = static_cast<double>(uprod);
      if (!std::isfinite(res)) { overflow = true; return nullptr; }
      return JsonValue::CreateNumber(res);
    }
    if (uprod <= static_cast<uint64_t>(INT64_MAX)) {
      return JsonValue::CreateInteger(-static_cast<int64_t>(uprod));
    }
    if (uprod == static_cast<uint64_t>(INT64_MAX) + 1ULL) {
      return JsonValue::CreateInteger(INT64_MIN);
    }
    double res = -static_cast<double>(uprod);
    if (!std::isfinite(res)) { overflow = true; return nullptr; }
    return JsonValue::CreateNumber(res);
  }
  double res = lhs->GetNumber() * rhs->GetNumber();
  if (!std::isfinite(res)) { overflow = true; return nullptr; }
  return JsonValue::CreateNumber(res);
}

// --- JSON.NUMINCRBY ---
static int CmdNumIncrBy(ValkeyModuleCtx* ctx, ValkeyModuleString** argv, int argc) {
  if (argc != 4) return ValkeyModule_WrongArity(ctx);
  ValkeyModule_AutoMemory(ctx);

  auto* key = static_cast<ValkeyModuleKey*>(
    ValkeyModule_OpenKey(ctx, argv[1], VALKEYMODULE_READ | VALKEYMODULE_WRITE));
  if (ValkeyModule_KeyType(key) == VALKEYMODULE_KEYTYPE_EMPTY)
    return ValkeyModule_ReplyWithError(ctx, "ERR key does not exist");
  auto* root = GetJsonValue(key);
  if (!root) return ValkeyModule_ReplyWithError(ctx, VALKEYMODULE_ERRORMSG_WRONGTYPE);

  JsonPath path;
  if (!ParsePathFromArg(ctx, argv[2], path)) return VALKEYMODULE_OK;

  std::unique_ptr<JsonValue, decltype(&JsonValue::Destroy)> incr_val(
      ParseJsonArg(ctx, argv[3]), JsonValue::Destroy);
  if (!incr_val) return VALKEYMODULE_OK;
  if (!incr_val->IsNumber()) {
    return ValkeyModule_ReplyWithError(ctx, "ERR value must be a number");
  }

  EvalBudget budget;
  budget.read_only = true;
  auto matches = EvaluatePath(path, root, budget);
  if (budget.exhausted) return ValkeyModule_ReplyWithError(ctx, kPathLimit);

  auto IncrementValue = [&](JsonValue* v, bool& overflow) -> JsonValue* {
    return AddJsonNumbers(v, incr_val.get(), overflow);
  };

  if (path.is_legacy) {
    if (matches.empty() || !matches[0].value->IsNumber())
      return ValkeyModule_ReplyWithError(ctx, "ERR path does not exist or is not a number");

    bool overflow = false;
    auto* new_val = IncrementValue(matches[0].value, overflow);
    if (overflow || !new_val)
      return ValkeyModule_ReplyWithError(ctx, "ERR result is not a finite number");
    auto result = JsonSerialize(new_val);
    if (matches[0].parent) {
      SetAtMatch(matches[0], new_val);
    } else if (!ReplaceRootKeepingTTL(key, new_val)) {
      return ValkeyModule_ReplyWithError(ctx, "ERR failed to update root value");
    }

    NotifyJsonEvent(ctx, "json.numincrby", argv[1]);
    ValkeyModule_ReplicateVerbatim(ctx);
    return ValkeyModule_ReplyWithStringBuffer(ctx, result.data(), result.size());
  }

  // Pre-check overflow before mutating any match in JSONPath mode
  std::vector<JsonValue*> computed(matches.size(), nullptr);
  for (size_t i = 0; i < matches.size(); i++) {
    auto* v = matches[i].value;
    if (!v->IsNumber()) continue;
    bool overflow = false;
    computed[i] = IncrementValue(v, overflow);
    if (overflow || !computed[i]) {
      for (auto* c : computed) JsonValue::Destroy(c);
      return ValkeyModule_ReplyWithError(ctx, "ERR result is not a finite number");
    }
  }

  std::string reply = "[";
  std::unordered_set<MatchLocKey, MatchLocHash> written_locs;
  bool changed = false;
  for (size_t i = 0; i < matches.size(); i++) {
    if (i > 0) reply += ",";
    if (!computed[i]) {
      reply += "null";
      continue;
    }
    reply += JsonSerialize(computed[i]);
    if (!written_locs.insert(MakeMatchLoc(matches[i])).second) {
      JsonValue::Destroy(computed[i]);
      continue;
    }
    if (matches[i].parent) {
      SetAtMatch(matches[i], computed[i]);
    } else if (!ReplaceRootKeepingTTL(key, computed[i])) {
      for (size_t j = i + 1; j < computed.size(); j++) JsonValue::Destroy(computed[j]);
      return ValkeyModule_ReplyWithError(ctx, "ERR failed to update root value");
    }
    changed = true;
  }
  reply += "]";
  if (changed) {
    NotifyJsonEvent(ctx, "json.numincrby", argv[1]);
    ValkeyModule_ReplicateVerbatim(ctx);
  }
  return ValkeyModule_ReplyWithStringBuffer(ctx, reply.data(), reply.size());
}

// --- JSON.NUMMULTBY ---
static int CmdNumMultBy(ValkeyModuleCtx* ctx, ValkeyModuleString** argv, int argc) {
  if (argc != 4) return ValkeyModule_WrongArity(ctx);
  ValkeyModule_AutoMemory(ctx);

  auto* key = static_cast<ValkeyModuleKey*>(
    ValkeyModule_OpenKey(ctx, argv[1], VALKEYMODULE_READ | VALKEYMODULE_WRITE));
  if (ValkeyModule_KeyType(key) == VALKEYMODULE_KEYTYPE_EMPTY)
    return ValkeyModule_ReplyWithError(ctx, "ERR key does not exist");
  auto* root = GetJsonValue(key);
  if (!root) return ValkeyModule_ReplyWithError(ctx, VALKEYMODULE_ERRORMSG_WRONGTYPE);

  JsonPath path;
  if (!ParsePathFromArg(ctx, argv[2], path)) return VALKEYMODULE_OK;

  std::unique_ptr<JsonValue, decltype(&JsonValue::Destroy)> mult_val(
      ParseJsonArg(ctx, argv[3]), JsonValue::Destroy);
  if (!mult_val) return VALKEYMODULE_OK;
  if (!mult_val->IsNumber()) {
    return ValkeyModule_ReplyWithError(ctx, "ERR value must be a number");
  }

  EvalBudget budget;
  budget.read_only = true;
  auto matches = EvaluatePath(path, root, budget);
  if (budget.exhausted) return ValkeyModule_ReplyWithError(ctx, kPathLimit);

  auto MultiplyValue = [&](JsonValue* v, bool& overflow) -> JsonValue* {
    return MultJsonNumbers(v, mult_val.get(), overflow);
  };

  if (path.is_legacy) {
    if (matches.empty() || !matches[0].value->IsNumber())
      return ValkeyModule_ReplyWithError(ctx, "ERR path does not exist or is not a number");

    bool overflow = false;
    auto* new_val = MultiplyValue(matches[0].value, overflow);
    if (overflow || !new_val)
      return ValkeyModule_ReplyWithError(ctx, "ERR result is not a finite number");
    auto reply = JsonSerialize(new_val);
    if (matches[0].parent) {
      SetAtMatch(matches[0], new_val);
    } else if (!ReplaceRootKeepingTTL(key, new_val)) {
      return ValkeyModule_ReplyWithError(ctx, "ERR failed to update root value");
    }
    NotifyJsonEvent(ctx, "json.nummultby", argv[1]);
    ValkeyModule_ReplicateVerbatim(ctx);
    return ValkeyModule_ReplyWithStringBuffer(ctx, reply.data(), reply.size());
  }

  std::vector<JsonValue*> computed(matches.size(), nullptr);
  for (size_t i = 0; i < matches.size(); i++) {
    auto* v = matches[i].value;
    if (!v->IsNumber()) continue;
    bool overflow = false;
    computed[i] = MultiplyValue(v, overflow);
    if (overflow || !computed[i]) {
      for (auto* c : computed) JsonValue::Destroy(c);
      return ValkeyModule_ReplyWithError(ctx, "ERR result is not a finite number");
    }
  }

  std::string reply = "[";
  std::unordered_set<MatchLocKey, MatchLocHash> written_locs;
  bool changed = false;
  for (size_t i = 0; i < matches.size(); i++) {
    if (i > 0) reply += ",";
    if (!computed[i]) { reply += "null"; continue; }
    reply += JsonSerialize(computed[i]);
    if (!written_locs.insert(MakeMatchLoc(matches[i])).second) {
      JsonValue::Destroy(computed[i]);
      continue;
    }
    if (matches[i].parent) {
      SetAtMatch(matches[i], computed[i]);
    } else if (!ReplaceRootKeepingTTL(key, computed[i])) {
      for (size_t j = i + 1; j < computed.size(); j++) JsonValue::Destroy(computed[j]);
      return ValkeyModule_ReplyWithError(ctx, "ERR failed to update root value");
    }
    changed = true;
  }
  reply += "]";
  if (changed) {
    NotifyJsonEvent(ctx, "json.nummultby", argv[1]);
    ValkeyModule_ReplicateVerbatim(ctx);
  }
  return ValkeyModule_ReplyWithStringBuffer(ctx, reply.data(), reply.size());
}

// Run the same traversal twice so oversized replies fail before the first
// array header. Charge framing as well as repeated values and object keys.
struct RespOutput {
  ValkeyModuleCtx* ctx;
  size_t remaining;
  bool resp3;
  bool ok = true;

  void Charge(size_t bytes) {
    if (bytes > remaining) ok = false;
    else remaining -= bytes;
  }
  static size_t Digits(long long n) {
    char buf[32];
    return std::to_chars(buf, buf + sizeof(buf), n).ptr - buf;
  }
  void Null() {
    if (ctx) ValkeyModule_ReplyWithNull(ctx);
    else Charge(resp3 ? 3 : 5);
  }
  void Array(size_t count) {
    if (ctx) ValkeyModule_ReplyWithArray(ctx, count);
    else Charge(3 + Digits(count));
  }
  void LongLong(long long value) {
    if (ctx) ValkeyModule_ReplyWithLongLong(ctx, value);
    else Charge(3 + Digits(value));
  }
  void SimpleString(const char* value) {
    if (ctx) ValkeyModule_ReplyWithSimpleString(ctx, value);
    else Charge(3 + std::strlen(value));
  }
  void StringBuffer(const char* value, size_t len) {
    if (ctx) ValkeyModule_ReplyWithStringBuffer(ctx, value, len);
    else Charge(5 + Digits(len) + len);
  }
};

static void ReplyResp(RespOutput& out, const JsonValue* v, int depth = 0) {
  if (!v || depth > kMaxJsonDepth) {
    out.Null();
    return;
  }
  switch (v->Type()) {
    case JsonType::kNull:
      out.Null();
      break;
    case JsonType::kBool:
      out.SimpleString(v->GetBool() ? "true" : "false");
      break;
    case JsonType::kInteger:
      if (v->IsUnsigned()) {
        auto s = JsonSerialize(v);
        out.StringBuffer(s.data(), s.size());
      } else {
        out.LongLong(v->GetInteger());
      }
      break;
    case JsonType::kNumber: {
      auto s = JsonSerialize(v);
      out.StringBuffer(s.data(), s.size());
      break;
    }
    case JsonType::kString: {
      auto sv = v->GetString();
      out.StringBuffer(sv.data(), sv.size());
      break;
    }
    case JsonType::kArray: {
      out.Array(v->ArrayLen() + 1);
      out.SimpleString("[");
      if (v->IsIntArray()) {
        const int64_t* data = v->IntArrayData();
        for (uint32_t i = 0; out.ok && i < v->ArrayLen(); i++) {
          out.LongLong(data[i]);
        }
      } else if (v->IsDoubleArray()) {
        const double* data = v->DoubleArrayData();
        for (uint32_t i = 0; out.ok && i < v->ArrayLen(); i++) {
          char buf[64];
          size_t n = FormatJsonDouble(data[i], buf, sizeof(buf));
          out.StringBuffer(buf, n);
        }
      } else {
        for (uint32_t i = 0; out.ok && i < v->ArrayLen(); i++) {
          ReplyResp(out, v->ArrayGet(i), depth + 1);
        }
      }
      break;
    }
    case JsonType::kObject: {
      out.Array(size_t(v->ObjectLen()) * 2 + 1);
      out.SimpleString("{");
      for (uint32_t i = 0; out.ok && i < v->ObjectLen(); i++) {
        std::string_view key = v->ObjectKeyAt(i);
        out.StringBuffer(key.data(), key.size());
        ReplyResp(out, v->ObjectValueAt(i), depth + 1);
      }
      break;
    }
  }
}

static int ReplyStructured(ValkeyModuleCtx* ctx, const std::vector<PathMatch>& matches, bool legacy, bool keys) {
  RespOutput out{nullptr, static_cast<size_t>(JsonReplyLimit),
                 (ValkeyModule_GetContextFlags(ctx) & VALKEYMODULE_CTX_FLAGS_RESP3) != 0};
  for (int pass = 0; pass < 2; ++pass) {
    if (!legacy) out.Array(matches.size());
    const size_t count = legacy ? 1 : matches.size();
    for (size_t i = 0; out.ok && i < count; ++i) {
      const auto* v = matches[i].value;
      if (!keys) {
        ReplyResp(out, v);
      } else if (!v->IsObject()) {
        out.Null();
      } else {
        out.Array(v->ObjectLen());
        for (uint32_t j = 0; out.ok && j < v->ObjectLen(); ++j) {
          auto key = v->ObjectKeyAt(j);
          out.StringBuffer(key.data(), key.size());
        }
      }
    }
    if (!out.ok) return ValkeyModule_ReplyWithError(ctx, kReplyLimit);
    out.ctx = ctx;
  }
  return VALKEYMODULE_OK;
}

// --- JSON.OBJKEYS ---
static int CmdObjKeys(ValkeyModuleCtx* ctx, ValkeyModuleString** argv, int argc) {
  if (argc < 2 || argc > 3) return ValkeyModule_WrongArity(ctx);
  ValkeyModule_AutoMemory(ctx);

  auto* root = OpenReadOnly(ctx, argv[1], nullptr);
  if (!root) return VALKEYMODULE_OK;

  JsonPath path;
  if (argc == 3) {
    if (!ParsePathFromArg(ctx, argv[2], path)) return VALKEYMODULE_OK;
  } else {
    path.segments.push_back({PathSegType::kRoot, {}, 0, {}});
    path.is_legacy = true;
  }

  EvalBudget budget;
  budget.read_only = true;
  auto matches = EvaluatePath(path, root, budget);
  if (budget.exhausted) return ValkeyModule_ReplyWithError(ctx, kPathLimit);

  if (path.is_legacy && matches.empty()) return ValkeyModule_ReplyWithNull(ctx);
  return ReplyStructured(ctx, matches, path.is_legacy, true);
}

// --- JSON.OBJLEN ---
static int CmdObjLen(ValkeyModuleCtx* ctx, ValkeyModuleString** argv, int argc) {
  if (argc < 2 || argc > 3) return ValkeyModule_WrongArity(ctx);
  ValkeyModule_AutoMemory(ctx);

  auto* root = OpenReadOnly(ctx, argv[1], nullptr);
  if (!root) return VALKEYMODULE_OK;

  JsonPath path;
  if (argc == 3) {
    if (!ParsePathFromArg(ctx, argv[2], path)) return VALKEYMODULE_OK;
  } else {
    path.segments.push_back({PathSegType::kRoot, {}, 0, {}});
    path.is_legacy = true;
  }

  EvalBudget budget;
  budget.read_only = true;
  auto matches = EvaluatePath(path, root, budget);
  if (budget.exhausted) return ValkeyModule_ReplyWithError(ctx, kPathLimit);

  if (path.is_legacy) {
    if (matches.empty() || !matches[0].value->IsObject())
      return ValkeyModule_ReplyWithNull(ctx);
    return ValkeyModule_ReplyWithLongLong(ctx, matches[0].value->ObjectLen());
  }

  ValkeyModule_ReplyWithArray(ctx, matches.size());
  for (auto& m : matches) {
    if (!m.value->IsObject()) ValkeyModule_ReplyWithNull(ctx);
    else ValkeyModule_ReplyWithLongLong(ctx, m.value->ObjectLen());
  }
  return VALKEYMODULE_OK;
}

// --- JSON.CLEAR ---
static int CmdClear(ValkeyModuleCtx* ctx, ValkeyModuleString** argv, int argc) {
  if (argc < 2 || argc > 3) return ValkeyModule_WrongArity(ctx);
  ValkeyModule_AutoMemory(ctx);

  auto* key = static_cast<ValkeyModuleKey*>(
    ValkeyModule_OpenKey(ctx, argv[1], VALKEYMODULE_READ | VALKEYMODULE_WRITE));
  if (ValkeyModule_KeyType(key) == VALKEYMODULE_KEYTYPE_EMPTY)
    return ValkeyModule_ReplyWithLongLong(ctx, 0);
  auto* root = GetJsonValue(key);
  if (!root) return ValkeyModule_ReplyWithError(ctx, VALKEYMODULE_ERRORMSG_WRONGTYPE);

  JsonPath path;
  if (argc == 3) {
    if (!ParsePathFromArg(ctx, argv[2], path)) return VALKEYMODULE_OK;
  } else {
    path.segments.push_back({PathSegType::kRoot, {}, 0, {}});
    path.is_legacy = true;
  }

  EvalBudget budget;
  budget.read_only = true;
  auto matches = EvaluatePath(path, root, budget);
  if (budget.exhausted) return ValkeyModule_ReplyWithError(ctx, kPathLimit);
  PruneAndSortMatchesForMutation(matches);
  int cleared = 0;
  for (auto& m : matches) {
    if (m.parent && m.parent->IsTypedArray() && m.array_index >= 0) {
      auto idx = static_cast<uint32_t>(m.array_index);
      if (idx < m.parent->ArrayLen()) {
        if (m.parent->IsIntArray()) m.parent->IntArrayDataMut()[idx] = 0;
        else m.parent->DoubleArrayDataMut()[idx] = 0.0;
        cleared++;
      }
      continue;
    }
    auto* v = m.value;
    if (v->IsArray() || v->IsObject() || v->IsNumber()) {
      v->Clear();
      cleared++;
    }
  }
  if (cleared > 0) {
    NotifyJsonEvent(ctx, "json.clear", argv[1]);
    ValkeyModule_ReplicateVerbatim(ctx);
  }
  return ValkeyModule_ReplyWithLongLong(ctx, cleared);
}

// --- JSON.TOGGLE ---
static int CmdToggle(ValkeyModuleCtx* ctx, ValkeyModuleString** argv, int argc) {
  if (argc < 2 || argc > 3) return ValkeyModule_WrongArity(ctx);
  ValkeyModule_AutoMemory(ctx);

  auto* key = static_cast<ValkeyModuleKey*>(
    ValkeyModule_OpenKey(ctx, argv[1], VALKEYMODULE_READ | VALKEYMODULE_WRITE));
  if (ValkeyModule_KeyType(key) == VALKEYMODULE_KEYTYPE_EMPTY)
    return ValkeyModule_ReplyWithError(ctx, "ERR key does not exist");
  auto* root = GetJsonValue(key);
  if (!root) return ValkeyModule_ReplyWithError(ctx, VALKEYMODULE_ERRORMSG_WRONGTYPE);

  JsonPath path;
  if (argc == 3) {
    if (!ParsePathFromArg(ctx, argv[2], path)) return VALKEYMODULE_OK;
  } else {
    path.segments.push_back({PathSegType::kRoot, {}, 0, {}});
    path.is_legacy = true;
  }

  EvalBudget budget;
  budget.read_only = true;
  auto matches = EvaluatePath(path, root, budget);
  if (budget.exhausted) return ValkeyModule_ReplyWithError(ctx, kPathLimit);

  if (path.is_legacy) {
    if (matches.empty() || !matches[0].value->IsBool())
      return ValkeyModule_ReplyWithError(ctx, "ERR path does not exist or is not a boolean");
    bool old_val = matches[0].value->GetBool();
    auto* new_val = JsonValue::CreateBool(!old_val);
    if (matches[0].parent) {
      SetAtMatch(matches[0], new_val);
    } else if (!ReplaceRootKeepingTTL(key, new_val)) {
      return ValkeyModule_ReplyWithError(ctx, "ERR failed to update root value");
    }
    NotifyJsonEvent(ctx, "json.toggle", argv[1]);
    ValkeyModule_ReplicateVerbatim(ctx);
    return ValkeyModule_ReplyWithSimpleString(ctx, !old_val ? "true" : "false");
  }

  // Pre-snapshot booleans before mutating to prevent UAF on duplicate union matches (e.g. $['a','a']).
  std::vector<int8_t> target_vals(matches.size(), -1);  // -1 = non-bool, 0 = false, 1 = true
  for (size_t i = 0; i < matches.size(); i++) {
    if (matches[i].value->IsBool()) {
      target_vals[i] = matches[i].value->GetBool() ? 0 : 1;
    }
  }

  ValkeyModule_ReplyWithArray(ctx, matches.size());
  std::unordered_set<MatchLocKey, MatchLocHash> written_locs;
  bool changed = false;
  for (size_t i = 0; i < matches.size(); i++) {
    if (target_vals[i] < 0) { ValkeyModule_ReplyWithNull(ctx); continue; }
    bool toggled = (target_vals[i] == 1);
    if (!written_locs.insert(MakeMatchLoc(matches[i])).second) {
      ValkeyModule_ReplyWithLongLong(ctx, toggled ? 1 : 0);
      continue;
    }
    auto* new_val = JsonValue::CreateBool(toggled);
    if (matches[i].parent) {
      SetAtMatch(matches[i], new_val);
    } else if (!ReplaceRootKeepingTTL(key, new_val)) {
      ValkeyModule_ReplyWithNull(ctx);
      continue;
    }
    ValkeyModule_ReplyWithLongLong(ctx, toggled ? 1 : 0);
    changed = true;
  }
  if (changed) {
    NotifyJsonEvent(ctx, "json.toggle", argv[1]);
    ValkeyModule_ReplicateVerbatim(ctx);
  }
  return VALKEYMODULE_OK;
}

// --- JSON.MGET ---
static int CmdMGet(ValkeyModuleCtx* ctx, ValkeyModuleString** argv, int argc) {
  if (argc < 3) return ValkeyModule_WrongArity(ctx);
  ValkeyModule_AutoMemory(ctx);

  JsonPath path;
  if (!ParsePathFromArg(ctx, argv[argc - 1], path)) return VALKEYMODULE_OK;

  int num_keys = argc - 2;
  EvalBudget budget;
  budget.read_only = true;
  SerializeOptions opts{};
  opts.byte_limit = static_cast<size_t>(JsonReplyLimit);
  std::vector<std::string> replies(num_keys);
  for (int i = 1; i <= num_keys; i++) {
    auto* key = static_cast<ValkeyModuleKey*>(ValkeyModule_OpenKey(ctx, argv[i], VALKEYMODULE_READ));
    if (ValkeyModule_KeyType(key) != VALKEYMODULE_KEYTYPE_MODULE) continue;
    auto* root = GetJsonValue(key);
    if (!root) continue;
    auto matches = EvaluatePath(path, root, budget);
    if (budget.exhausted) return ValkeyModule_ReplyWithError(ctx, kPathLimit);
    if (matches.empty()) continue;
    auto& reply = replies[i - 1];
    if (path.is_legacy) {
      reply = JsonSerialize(matches[0].value, opts);
    } else {
      std::vector<const JsonValue*> ptrs;
      ptrs.reserve(matches.size());
      for (const auto& m : matches) ptrs.push_back(m.value);
      reply = JsonSerializeArray(ptrs.data(), ptrs.size(), opts);
    }
    if (reply.empty()) return ValkeyModule_ReplyWithError(ctx, kReplyLimit);
    opts.byte_limit -= reply.size();
  }
  ValkeyModule_ReplyWithArray(ctx, num_keys);
  for (const auto& reply : replies) {
    if (reply.empty()) ValkeyModule_ReplyWithNull(ctx);
    else ValkeyModule_ReplyWithStringBuffer(ctx, reply.data(), reply.size());
  }
  return VALKEYMODULE_OK;
}

// --- JSON.MSET ---
static int CmdMSet(ValkeyModuleCtx* ctx, ValkeyModuleString** argv, int argc) {
  if (argc < 4 || (argc - 1) % 3 != 0) return ValkeyModule_WrongArity(ctx);
  ValkeyModule_AutoMemory(ctx);

  // Evaluate repeated keys in command order on private roots. Commit once
  // per key only after all paths resolve, without retaining read handles.
  using Value = std::unique_ptr<JsonValue, decltype(&JsonValue::Destroy)>;
  struct Document {
    ValkeyModuleString* key;
    Value root{nullptr, JsonValue::Destroy};
    bool replace_root = false;
  };
  std::unordered_map<std::string_view, size_t> index;
  EvalBudget budget;
  budget.read_only = true;
  std::vector<Document> docs;
  for (int i = 1; i < argc; i += 3) {
    JsonPath path;
    if (!ParsePathFromArg(ctx, argv[i + 1], path)) return VALKEYMODULE_OK;
    Value value(ParseJsonArg(ctx, argv[i + 2]), JsonValue::Destroy);
    if (!value) return VALKEYMODULE_OK;

    auto [it, first] = index.emplace(ArgView(argv[i]), docs.size());
    if (first) {
      docs.push_back(Document{argv[i]});
      auto* key = static_cast<ValkeyModuleKey*>(ValkeyModule_OpenKey(ctx, argv[i], VALKEYMODULE_READ));
      const bool exists = ValkeyModule_KeyType(key) != VALKEYMODULE_KEYTYPE_EMPTY;
      auto* existing = exists ? GetJsonValue(key) : nullptr;
      if (existing && !IsRootOnlyPath(path)) docs.back().root.reset(existing->Clone());
      ValkeyModule_CloseKey(key);
      if (exists && !existing) return ValkeyModule_ReplyWithError(ctx, VALKEYMODULE_ERRORMSG_WRONGTYPE);
      if (existing && !IsRootOnlyPath(path) && !docs.back().root) {
        return ValkeyModule_ReplyWithError(ctx, "ERR out of memory");
      }
    }
    auto& doc = docs[it->second];
    if (IsRootOnlyPath(path)) {
      doc.root = std::move(value);
      doc.replace_root = true;
      continue;
    }
    if (!doc.root) return ValkeyModule_ReplyWithError(ctx, "ERR new objects must be created at the root");
    auto matches = EvaluatePath(path, doc.root.get(), budget);
    if (budget.exhausted) return ValkeyModule_ReplyWithError(ctx, kPathLimit);
    if (matches.empty()) {
      bool exceeded = false;
      if (!TryCreateAtLeafKey(path, doc.root.get(), value.get(), budget, &exceeded)) {
        if (budget.exhausted) return ValkeyModule_ReplyWithError(ctx, kPathLimit);
        if (exceeded) return ValkeyModule_ReplyWithError(ctx, "ERR maximum nesting depth exceeded");
        switch (ClassifyUnmatchedSetPath(path)) {
          case UnmatchedSetOutcome::kErrWrongStaticPath:
            return ValkeyModule_ReplyWithError(ctx, "ERR wrong static path");
          case UnmatchedSetOutcome::kErrArrayOutOfRange:
            return ValkeyModule_ReplyWithError(ctx, "ERR array index out of range");
          case UnmatchedSetOutcome::kReturnNull:
            // Roll back all staged documents atomically without committing.
            return ValkeyModule_ReplyWithNull(ctx);
        }
      }
      value.release();
      continue;
    }
    PruneAndSortMatchesForMutation(matches);
    const int value_depth = static_cast<int>(CalcDepth(value.get()));
    for (const auto& match : matches) {
      if (match.depth + value_depth > kMaxJsonDepth) {
        return ValkeyModule_ReplyWithError(ctx, "ERR maximum nesting depth exceeded");
      }
    }
    for (size_t j = 0; j < matches.size(); ++j) {
      Value next(j + 1 == matches.size() ? value.release() : value->Clone(), JsonValue::Destroy);
      if (!next) return ValkeyModule_ReplyWithError(ctx, "ERR out of memory");
      if (!matches[j].parent) {
        doc.root = std::move(next);
        doc.replace_root = true;
      } else {
        if (!SetAtMatch(matches[j], next.get())) return ValkeyModule_ReplyWithError(ctx, "ERR failed to set path");
        next.release();
      }
    }
  }

  for (auto& doc : docs) {
    auto* key = static_cast<ValkeyModuleKey*>(ValkeyModule_OpenKey(ctx, doc.key, VALKEYMODULE_WRITE));
    if (doc.replace_root) {
      ValkeyModule_ModuleTypeSetValue(key, JsonModuleType, doc.root.release());
    } else {
      // Keep the original key's TTL for child updates.
      void* old = nullptr;
      ValkeyModule_ModuleTypeReplaceValue(key, ValkeyModule_ModuleTypeGetType(key), doc.root.release(), &old);
      JsonValue::Destroy(static_cast<JsonValue*>(old));
    }
    ValkeyModule_CloseKey(key);
  }
  for (const auto& doc : docs) NotifyJsonEvent(ctx, "json.set", doc.key);
  ValkeyModule_ReplicateVerbatim(ctx);
  return ValkeyModule_ReplyWithSimpleString(ctx, "OK");
}

// --- JSON.MERGE (RFC 7396) ---
static bool SameDoubleValue(double a, double b) {
  return a == b && std::signbit(a) == std::signbit(b);
}

// Strict value-and-type equality used by JSON.MERGE to avoid spurious
// replacements (and WATCH invalidations) on no-op patches while preserving
// integer vs float (1 vs 1.0), signed vs unsigned, and -0.0 vs 0.0 semantics
// without unboxing compact typed arrays.
static bool SameTypedJsonValue(const JsonValue* a, const JsonValue* b, int depth = 0) {
  if (a == b) return true;
  if (!a || !b || depth > kMaxJsonDepth) return false;
  if (a->Type() != b->Type()) return false;
  switch (a->Type()) {
    case JsonType::kNull:
      return true;
    case JsonType::kBool:
      return a->GetBool() == b->GetBool();
    case JsonType::kInteger:
      if (a->IsUnsigned() != b->IsUnsigned()) return false;
      return a->IsUnsigned() ? (a->GetUnsigned() == b->GetUnsigned())
                             : (a->GetInteger() == b->GetInteger());
    case JsonType::kNumber:
      return SameDoubleValue(a->GetNumber(), b->GetNumber());
    case JsonType::kString:
      return a->GetString() == b->GetString();
    case JsonType::kArray: {
      const uint32_t n = a->ArrayLen();
      if (n != b->ArrayLen()) return false;
      if (n == 0) return true;
      if (a->IsIntArray() && b->IsIntArray()) {
        return std::memcmp(a->IntArrayData(), b->IntArrayData(),
                           static_cast<size_t>(n) * sizeof(int64_t)) == 0;
      }
      if (a->IsDoubleArray() && b->IsDoubleArray()) {
        const double* da = a->DoubleArrayData();
        const double* db = b->DoubleArrayData();
        for (uint32_t i = 0; i < n; i++) {
          if (!SameDoubleValue(da[i], db[i])) return false;
        }
        return true;
      }
      if ((a->IsIntArray() && b->IsDoubleArray()) ||
          (a->IsDoubleArray() && b->IsIntArray())) {
        return false;
      }
      if (a->IsIntArray()) {
        const int64_t* da = a->IntArrayData();
        for (uint32_t i = 0; i < n; i++) {
          const JsonValue* bv = b->ArrayGet(i);
          if (!bv || bv->Type() != JsonType::kInteger || bv->IsUnsigned() ||
              da[i] != bv->GetInteger()) {
            return false;
          }
        }
        return true;
      }
      if (b->IsIntArray()) {
        const int64_t* db = b->IntArrayData();
        for (uint32_t i = 0; i < n; i++) {
          const JsonValue* av = a->ArrayGet(i);
          if (!av || av->Type() != JsonType::kInteger || av->IsUnsigned() ||
              av->GetInteger() != db[i]) {
            return false;
          }
        }
        return true;
      }
      if (a->IsDoubleArray()) {
        const double* da = a->DoubleArrayData();
        for (uint32_t i = 0; i < n; i++) {
          const JsonValue* bv = b->ArrayGet(i);
          if (!bv || bv->Type() != JsonType::kNumber ||
              !SameDoubleValue(da[i], bv->GetNumber())) {
            return false;
          }
        }
        return true;
      }
      if (b->IsDoubleArray()) {
        const double* db = b->DoubleArrayData();
        for (uint32_t i = 0; i < n; i++) {
          const JsonValue* av = a->ArrayGet(i);
          if (!av || av->Type() != JsonType::kNumber ||
              !SameDoubleValue(av->GetNumber(), db[i])) {
            return false;
          }
        }
        return true;
      }
      for (uint32_t i = 0; i < n; i++) {
        if (!SameTypedJsonValue(a->ArrayGet(i), b->ArrayGet(i), depth + 1)) return false;
      }
      return true;
    }
    case JsonType::kObject: {
      const uint32_t n = a->ObjectLen();
      if (n != b->ObjectLen()) return false;
      for (uint32_t i = 0; i < n; i++) {
        if (a->ObjectKeyAt(i) != b->ObjectKeyAt(i)) return false;
        if (!SameTypedJsonValue(a->ObjectValueAt(i), b->ObjectValueAt(i), depth + 1)) {
          return false;
        }
      }
      return true;
    }
  }
  return false;
}

static bool MergePatch(JsonValue* target, JsonValue* patch, JsonValue* /*parent*/,
                       PathMatch& match, ValkeyModuleKey* key) {
  if (!patch->IsObject()) {
    if (SameTypedJsonValue(target, patch)) return false;
    auto* cloned = patch->Clone();
    if (!cloned) return false;
    if (match.parent) {
      match.value = SetAtMatch(match, cloned);
    } else {
      ValkeyModule_ModuleTypeSetValue(key, JsonModuleType, cloned);
      match.value = cloned;
    }
    return true;
  }

  bool modified = false;
  if (!target->IsObject()) {
    auto* new_obj = JsonValue::CreateObject();
    if (match.parent) {
      new_obj = SetAtMatch(match, new_obj);
      match.value = new_obj;
    } else {
      ValkeyModule_ModuleTypeSetValue(key, JsonModuleType, new_obj);
      match.value = new_obj;
    }
    target = new_obj;
    if (!target) return false;
    modified = true;
  }

  for (uint32_t i = 0; i < patch->ObjectLen(); i++) {
    auto pk = patch->ObjectKeyAt(i);
    auto* pv = patch->ObjectValueAt(i);

    if (pv->IsNull()) {
      if (target->ObjectDelete(pk)) modified = true;
    } else {
      auto* existing = target->ObjectGet(pk);
      if (existing) {
        PathMatch child_match;
        child_match.value = existing;
        child_match.parent = target;
        child_match.object_key = std::string(pk);
        child_match.has_object_key = true;
        if (MergePatch(existing, pv, target, child_match, key)) modified = true;
      } else {
        auto* cloned = pv->Clone();
        if (cloned) {
          StripNullKeys(cloned);
          if (target->ObjectSet(pk.data(), static_cast<uint32_t>(pk.size()), cloned)) {
            modified = true;
          } else {
            JsonValue::Destroy(cloned);
          }
        }
      }
    }
  }
  return modified;
}

static int CmdMerge(ValkeyModuleCtx* ctx, ValkeyModuleString** argv, int argc) {
  if (argc != 4) return ValkeyModule_WrongArity(ctx);
  ValkeyModule_AutoMemory(ctx);

  auto* key = static_cast<ValkeyModuleKey*>(
    ValkeyModule_OpenKey(ctx, argv[1], VALKEYMODULE_READ | VALKEYMODULE_WRITE));

  JsonPath path;
  if (!ParsePathFromArg(ctx, argv[2], path)) return VALKEYMODULE_OK;

  auto* patch = ParseJsonArg(ctx, argv[3]);
  if (!patch) return VALKEYMODULE_OK;

  int key_type = ValkeyModule_KeyType(key);

  if (key_type == VALKEYMODULE_KEYTYPE_EMPTY) {
    if (IsRootOnlyPath(path)) {
      StripNullKeys(patch);
      ValkeyModule_ModuleTypeSetValue(key, JsonModuleType, patch);
      NotifyJsonEvent(ctx, "json.merge", argv[1]);
      ValkeyModule_ReplicateVerbatim(ctx);
      return ValkeyModule_ReplyWithSimpleString(ctx, "OK");
    }
    JsonValue::Destroy(patch);
    return ValkeyModule_ReplyWithError(ctx, "ERR new objects must be created at the root");
  }

  if (key_type != VALKEYMODULE_KEYTYPE_MODULE) {
    JsonValue::Destroy(patch);
    return ValkeyModule_ReplyWithError(ctx, VALKEYMODULE_ERRORMSG_WRONGTYPE);
  }

  auto* root = GetJsonValue(key);
  if (!root) {
    JsonValue::Destroy(patch);
    return ValkeyModule_ReplyWithError(ctx, VALKEYMODULE_ERRORMSG_WRONGTYPE);
  }

  EvalBudget budget;
  budget.read_only = true;
  auto matches = EvaluatePath(path, root, budget);
  if (budget.exhausted) {
    JsonValue::Destroy(patch);
    return ValkeyModule_ReplyWithError(ctx, kPathLimit);
  }
  if (matches.empty()) {
    if (patch->IsNull()) {
      JsonValue::Destroy(patch);
      return ValkeyModule_ReplyWithSimpleString(ctx, "OK");
    }
    StripNullKeys(patch);
    bool depth_exceeded = false;
    if (TryCreateAtLeafKey(path, root, patch, budget, &depth_exceeded)) {
      NotifyJsonEvent(ctx, "json.merge", argv[1]);
      ValkeyModule_ReplicateVerbatim(ctx);
      return ValkeyModule_ReplyWithSimpleString(ctx, "OK");
    }
    JsonValue::Destroy(patch);
    if (budget.exhausted) return ValkeyModule_ReplyWithError(ctx, kPathLimit);
    if (depth_exceeded) {
      return ValkeyModule_ReplyWithError(ctx, "ERR maximum nesting depth exceeded");
    }
    return ValkeyModule_ReplyWithError(ctx, "ERR path does not exist");
  }

  PruneAndSortMatchesForMerge(matches, patch->IsObject());
  int patch_depth = static_cast<int>(CalcDepth(patch));
  for (const auto& m : matches) {
    if (m.depth + patch_depth > kMaxJsonDepth) {
      JsonValue::Destroy(patch);
      return ValkeyModule_ReplyWithError(ctx, "ERR maximum nesting depth exceeded");
    }
  }
  bool changed = false;
  for (auto& m : matches) {
    if (MergePatch(m.value, patch, m.parent, m, key)) changed = true;
  }

  JsonValue::Destroy(patch);
  if (changed) {
    NotifyJsonEvent(ctx, "json.merge", argv[1]);
    ValkeyModule_ReplicateVerbatim(ctx);
  }
  return ValkeyModule_ReplyWithSimpleString(ctx, "OK");
}

// --- JSON.DEBUG ---
static size_t CalcFields(const JsonValue* v, int depth = 0) {
  if (!v || depth > kMaxJsonDepth) return 0;
  if (v->IsArray()) {
    size_t total = v->ArrayLen();
    if (v->IsTypedArray()) return total;
    for (uint32_t i = 0; i < v->ArrayLen(); i++) {
      total += CalcFields(v->ArrayGet(i), depth + 1);
    }
    return total;
  }
  if (v->IsObject()) {
    size_t total = v->ObjectLen();
    for (uint32_t i = 0; i < v->ObjectLen(); i++) {
      total += CalcFields(v->ObjectValueAt(i), depth + 1);
    }
    return total;
  }
  return 0;
}

static int CmdDebug(ValkeyModuleCtx* ctx, ValkeyModuleString** argv, int argc) {
  if (argc < 2) return ValkeyModule_WrongArity(ctx);
  ValkeyModule_AutoMemory(ctx);

  auto subcmd = ArgView(argv[1]);

  if (MatchArg(subcmd, "MEMORY") || MatchArg(subcmd, "DEPTH") || MatchArg(subcmd, "FIELDS")) {
    if (argc < 3 || argc > 4) return ValkeyModule_WrongArity(ctx);

    auto* root = OpenReadOnly(ctx, argv[2], nullptr);
    if (!root) return VALKEYMODULE_OK;

    JsonPath path;
    if (argc == 4) {
      if (!ParsePathFromArg(ctx, argv[3], path)) return VALKEYMODULE_OK;
    } else {
      path.segments.push_back({PathSegType::kRoot, {}, 0, {}, {}, {}});
      path.is_legacy = true;
    }

    EvalBudget budget;
    budget.read_only = true;
    auto matches = EvaluatePath(path, root, budget);
    if (budget.exhausted) return ValkeyModule_ReplyWithError(ctx, kPathLimit);
    bool is_mem = MatchArg(subcmd, "MEMORY");
    bool is_depth = MatchArg(subcmd, "DEPTH");

    auto MetricOf = [&](const JsonValue* v) -> long long {
      if (is_mem) return static_cast<long long>(v->MemoryUsage());
      if (is_depth) return static_cast<long long>(CalcDepth(v));
      return static_cast<long long>(CalcFields(v));
    };

    if (path.is_legacy) {
      if (matches.empty()) return ValkeyModule_ReplyWithLongLong(ctx, 0);
      return ValkeyModule_ReplyWithLongLong(ctx, MetricOf(matches[0].value));
    }

    ValkeyModule_ReplyWithArray(ctx, matches.size());
    for (auto& m : matches) {
      ValkeyModule_ReplyWithLongLong(ctx, MetricOf(m.value));
    }
    return VALKEYMODULE_OK;
  }

  if (MatchArg(subcmd, "HELP")) {
    ValkeyModule_ReplyWithArray(ctx, 4);
    ValkeyModule_ReplyWithSimpleString(ctx, "JSON.DEBUG MEMORY <key> [path] - report memory usage");
    ValkeyModule_ReplyWithSimpleString(ctx, "JSON.DEBUG DEPTH <key> [path] - report nesting depth");
    ValkeyModule_ReplyWithSimpleString(ctx, "JSON.DEBUG FIELDS <key> [path] - report total field/element count");
    ValkeyModule_ReplyWithSimpleString(ctx, "JSON.DEBUG HELP - show help");
    return VALKEYMODULE_OK;
  }

  return ValkeyModule_ReplyWithError(ctx, "ERR unknown JSON.DEBUG subcommand");
}

// --- JSON.RESP ---
static int CmdResp(ValkeyModuleCtx* ctx, ValkeyModuleString** argv, int argc) {
  if (argc < 2 || argc > 3) return ValkeyModule_WrongArity(ctx);
  ValkeyModule_AutoMemory(ctx);

  auto* root = OpenReadOnly(ctx, argv[1], nullptr);
  if (!root) return VALKEYMODULE_OK;

  JsonPath path;
  if (argc == 3) {
    if (!ParsePathFromArg(ctx, argv[2], path)) return VALKEYMODULE_OK;
  } else {
    path.segments.push_back({PathSegType::kRoot, {}, 0, {}});
    path.is_legacy = true;
  }

  EvalBudget budget;
  budget.read_only = true;
  auto matches = EvaluatePath(path, root, budget);
  if (budget.exhausted) return ValkeyModule_ReplyWithError(ctx, kPathLimit);

  if (path.is_legacy && matches.empty()) return ValkeyModule_ReplyWithNull(ctx);
  return ReplyStructured(ctx, matches, path.is_legacy, false);
}

// --- Command Registration ---
int RegisterJsonCommands(ValkeyModuleCtx* ctx) {
  GeminiJsonReadPath* read_path = ReadLocalPath;
  if (ValkeyModule_ExportSharedAPI(ctx, kGeminiJsonReadPath,
                                   reinterpret_cast<void*>(read_path)) != VALKEYMODULE_OK) {
    return VALKEYMODULE_ERR;
  }

  struct CmdEntry {
    const char* name;
    ValkeyModuleCmdFunc handler;
    const char* flags;
    int firstkey;
    int lastkey;
    int keystep;
  };

  CmdEntry commands[] = {
    {"JSON.SET",       CmdSet,       "write deny-oom", 1,  1, 1},
    {"JSON.GET",       CmdGet,       "readonly",       1,  1, 1},
    {"JSON.DEL",       CmdDel,       "write",          1,  1, 1},
    {"JSON.FORGET",    CmdDel,       "write",          1,  1, 1},
    {"JSON.TYPE",      CmdType,      "readonly",       1,  1, 1},
    {"JSON.ARRAPPEND", CmdArrAppend, "write deny-oom", 1,  1, 1},
    {"JSON.ARRINDEX",  CmdArrIndex,  "readonly",       1,  1, 1},
    {"JSON.ARRINSERT", CmdArrInsert, "write deny-oom", 1,  1, 1},
    {"JSON.ARRLEN",    CmdArrLen,    "readonly",       1,  1, 1},
    {"JSON.ARRPOP",    CmdArrPop,    "write",          1,  1, 1},
    {"JSON.ARRTRIM",   CmdArrTrim,   "write",          1,  1, 1},
    {"JSON.STRAPPEND", CmdStrAppend, "write deny-oom", 1,  1, 1},
    {"JSON.STRLEN",    CmdStrLen,    "readonly",       1,  1, 1},
    {"JSON.NUMINCRBY", CmdNumIncrBy, "write deny-oom", 1,  1, 1},
    {"JSON.NUMMULTBY", CmdNumMultBy, "write deny-oom", 1,  1, 1},
    {"JSON.OBJKEYS",   CmdObjKeys,   "readonly",       1,  1, 1},
    {"JSON.OBJLEN",    CmdObjLen,    "readonly",       1,  1, 1},
    {"JSON.CLEAR",     CmdClear,     "write",          1,  1, 1},
    {"JSON.TOGGLE",    CmdToggle,    "write",          1,  1, 1},
    {"JSON.MGET",      CmdMGet,      "readonly",       1, -2, 1},
    {"JSON.MSET",      CmdMSet,      "write deny-oom", 1, -1, 3},
    {"JSON.MERGE",     CmdMerge,     "write deny-oom", 1,  1, 1},
    {"JSON.DEBUG",     CmdDebug,     "readonly",       2,  2, 1},
    {"JSON.RESP",      CmdResp,      "readonly",       1,  1, 1},
  };

  for (auto& cmd : commands) {
    if (ValkeyModule_CreateCommand(ctx, cmd.name, cmd.handler, cmd.flags,
                                  cmd.firstkey, cmd.lastkey, cmd.keystep) ==
        VALKEYMODULE_ERR) {
      return VALKEYMODULE_ERR;
    }
    uint64_t flags = VALKEYMODULE_CMD_KEY_RO | VALKEYMODULE_CMD_KEY_ACCESS;
    if (std::strstr(cmd.flags, "write")) {
      flags = VALKEYMODULE_CMD_KEY_RW |
              (cmd.handler == CmdDel ? VALKEYMODULE_CMD_KEY_DELETE : VALKEYMODULE_CMD_KEY_UPDATE);
    }
    if (gemini::SetRangeKeySpec(ctx, cmd.name, cmd.firstkey, cmd.lastkey, cmd.keystep, flags) != VALKEYMODULE_OK) {
      return VALKEYMODULE_ERR;
    }
  }
  return VALKEYMODULE_OK;
}
