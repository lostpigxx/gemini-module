#include "graph_commands.h"
#include "module_key_spec.h"

#include <charconv>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

#include "graph_algo.h"
#include "graph_codec.h"
#include "graph_store.h"
#include "graph_traversal.h"
#include "graph_type.h"

namespace gemini_graph {

namespace {

bool IsReplay(ValkeyModuleCtx* ctx) {
  return ValkeyModule_GetContextFlags(ctx) &
         (VALKEYMODULE_CTX_FLAGS_LOADING | VALKEYMODULE_CTX_FLAGS_REPLICATED |
          VALKEYMODULE_CTX_FLAGS_SLOT_IMPORT_CLIENT);
}

std::string_view StrView(ValkeyModuleString* s) {
  size_t len = 0;
  const char* ptr = ValkeyModule_StringPtrLen(s, &len);
  return std::string_view(ptr, len);
}

bool EqIgnoreCase(std::string_view a, std::string_view b) {
  if (a.size() != b.size()) return false;
  for (size_t i = 0; i < a.size(); ++i) {
    char ca = (a[i] >= 'A' && a[i] <= 'Z') ? static_cast<char>(a[i] + 32) : a[i];
    char cb = (b[i] >= 'A' && b[i] <= 'Z') ? static_cast<char>(b[i] + 32) : b[i];
    if (ca != cb) return false;
  }
  return true;
}

bool ParseInt64(std::string_view sv, int64_t* out) {
  if (sv.empty()) return false;
  int64_t v = 0;
  auto [ptr, ec] = std::from_chars(sv.data(), sv.data() + sv.size(), v);
  if (ec != std::errc{} || ptr != sv.data() + sv.size()) return false;
  *out = v;
  return true;
}

bool ParseUint32(std::string_view sv, uint32_t* out) {
  int64_t v = 0;
  if (!ParseInt64(sv, &v) || v < 0 || v > UINT32_MAX) return false;
  *out = static_cast<uint32_t>(v);
  return true;
}

bool HasRemainingArgs(int pos, int argc, uint32_t count, uint32_t stride) noexcept {
  if (pos > argc || stride == 0) return false;
  uint64_t avail = static_cast<uint64_t>(argc - pos);
  return static_cast<uint64_t>(count) <= avail / stride;
}

bool ParseDouble(std::string_view sv, double* out) {
  if (sv.empty()) return false;
  unsigned char first = static_cast<unsigned char>(sv[0]);
  if (first == ' ' || first == '\t' || first == '\n' || first == '\r' || first == '\v' || first == '\f') {
    return false;
  }
  for (char c : sv) {
    if (c == 'x' || c == 'X') return false;  // Reject hex floats like 0x1p2.
  }
  std::string tmp(sv.data(), sv.size());
  char* end = nullptr;
  double v = std::strtod(tmp.c_str(), &end);
  if (!end || end != tmp.c_str() + tmp.size() || !std::isfinite(v)) return false;
  *out = v;
  return true;
}

PropValue ParsePropValue(std::string_view sv) {
  if (sv == "null") return PropValue::Null();
  if (sv == "true") return PropValue::Bool(true);
  if (sv == "false") return PropValue::Bool(false);
  int64_t iv = 0;
  if (ParseInt64(sv, &iv)) return PropValue::Int64(iv);
  double dv = 0.0;
  if (ParseDouble(sv, &dv)) return PropValue::Double(dv);
  return PropValue::String(sv);
}

template <class Properties>
bool ParseProps(ValkeyModuleString** argv, int argc, int& i, bool strings, Properties& props) {
  uint32_t count = 0;
  if (i + 1 >= argc || !ParseUint32(StrView(argv[i + 1]), &count) ||
      !HasRemainingArgs(i + 2, argc, count, 2)) return false;
  i += 2;
  for (uint32_t j = 0; j < count; ++j) {
    auto key = StrView(argv[i++]);
    auto value = StrView(argv[i++]);
    props.emplace_back(key, strings ? PropValue::String(value) : ParsePropValue(value));
  }
  return true;
}

bool ParseDirection(std::string_view sv, Direction* out) {
  if (EqIgnoreCase(sv, "OUT")) {
    *out = Direction::kOut;
    return true;
  }
  if (EqIgnoreCase(sv, "IN")) {
    *out = Direction::kIn;
    return true;
  }
  if (EqIgnoreCase(sv, "BOTH")) {
    *out = Direction::kBoth;
    return true;
  }
  return false;
}

bool ParseTimeFilter(std::string_view sv, TimeFilter* out) {
  if (EqIgnoreCase(sv, "CURRENT")) {
    *out = TimeFilter::Current();
    return true;
  }
  if (EqIgnoreCase(sv, "ALL")) {
    *out = TimeFilter::All();
    return true;
  }
  int64_t ts = 0;
  if (ParseInt64(sv, &ts)) {
    *out = TimeFilter::At(ts);
    return true;
  }
  return false;
}

int ReplyGraphErr(ValkeyModuleCtx* ctx, GraphErr err) {
  switch (err) {
    case GraphErr::kOk:
      return ValkeyModule_ReplyWithSimpleString(ctx, "OK");
    case GraphErr::kNodeNotFound:
      return ValkeyModule_ReplyWithError(ctx, "ERR node not found");
    case GraphErr::kNodeAlreadyExists:
      return ValkeyModule_ReplyWithError(ctx, "ERR node already exists");
    case GraphErr::kEdgeNotFound:
      return ValkeyModule_ReplyWithError(ctx, "ERR edge not found");
    case GraphErr::kInvalidArgument:
      return ValkeyModule_ReplyWithError(ctx, "ERR invalid argument");
    case GraphErr::kEdgeNotCurrent:
      return ValkeyModule_ReplyWithError(ctx, "ERR edge is not current or already superseded");
    case GraphErr::kInvalidTemporalWindow:
      return ValkeyModule_ReplyWithError(ctx, "ERR invalid temporal window (empty or overlapping interval)");
    case GraphErr::kInvalidWeight:
      return ValkeyModule_ReplyWithError(ctx, "ERR invalid weight (must be finite and >= 0)");
    case GraphErr::kCorruptData:
      return ValkeyModule_ReplyWithError(ctx, "ERR corrupt graph payload");
  }
  return ValkeyModule_ReplyWithError(ctx, "ERR unknown graph error");
}

void ReplyDoubleString(ValkeyModuleCtx* ctx, double d) {
  char buf[64];
  int n = std::snprintf(buf, sizeof(buf), "%.17g", d);
  ValkeyModule_ReplyWithStringBuffer(ctx, buf, static_cast<size_t>(n));
}

void ReplyPropValue(ValkeyModuleCtx* ctx, const PropValue& v) {
  switch (v.Type()) {
    case PropType::kNull:
      ValkeyModule_ReplyWithNull(ctx);
      break;
    case PropType::kBool:
      ValkeyModule_ReplyWithSimpleString(ctx, v.AsBool() ? "true" : "false");
      break;
    case PropType::kInt64:
      ValkeyModule_ReplyWithLongLong(ctx, v.AsInt64());
      break;
    case PropType::kDouble:
      {
        auto text = v.ToDisplayString();
        ValkeyModule_ReplyWithStringBuffer(ctx, text.data(), text.size());
      }
      break;
    case PropType::kString: {
      auto sv = v.AsString();
      ValkeyModule_ReplyWithStringBuffer(ctx, sv.data(), sv.size());
      break;
    }
  }
}

void ReplyPropsMap(ValkeyModuleCtx* ctx, const Graph& g, const RmVector<PropEntry>& props) {
  ValkeyModule_ReplyWithMap(ctx, static_cast<long>(props.size()));
  for (const auto& p : props) {
    auto k = g.Symbols().Resolve(p.key);
    ValkeyModule_ReplyWithStringBuffer(ctx, k.data(), k.size());
    ReplyPropValue(ctx, p.value);
  }
}

void ReplyNodeMap(ValkeyModuleCtx* ctx, const Graph& g, NodeId nid, const NodeRecord& nr, bool with_props) {
  long fields = with_props ? 5 : 4;
  ValkeyModule_ReplyWithMap(ctx, fields);

  ValkeyModule_ReplyWithSimpleString(ctx, "id");
  ValkeyModule_ReplyWithStringBuffer(ctx, nr.ext_id.data(), nr.ext_id.size());

  ValkeyModule_ReplyWithSimpleString(ctx, "labels");
  ValkeyModule_ReplyWithArray(ctx, static_cast<long>(nr.labels.size()));
  for (SymId lid : nr.labels) {
    auto sv = g.Symbols().Resolve(lid);
    ValkeyModule_ReplyWithStringBuffer(ctx, sv.data(), sv.size());
  }

  if (with_props) {
    ValkeyModule_ReplyWithSimpleString(ctx, "props");
    ReplyPropsMap(ctx, g, nr.props);
  }

  std::vector<SymId> empty_types;
  ValkeyModule_ReplyWithSimpleString(ctx, "out_degree");
  ValkeyModule_ReplyWithLongLong(ctx, static_cast<long long>(g.Degree(nid, Direction::kOut, empty_types,
                                                                     TimeFilter::Current())));

  ValkeyModule_ReplyWithSimpleString(ctx, "in_degree");
  ValkeyModule_ReplyWithLongLong(ctx, static_cast<long long>(g.Degree(nid, Direction::kIn, empty_types,
                                                                     TimeFilter::Current())));
}

void ReplyEdgeMap(ValkeyModuleCtx* ctx, const Graph& g, EdgeId eid, const EdgeRecord& er, bool with_props) {
  long fields = with_props ? 10 : 9;
  ValkeyModule_ReplyWithMap(ctx, fields);

  ValkeyModule_ReplyWithSimpleString(ctx, "id");
  ValkeyModule_ReplyWithLongLong(ctx, static_cast<long long>(eid));

  const NodeRecord* src = g.GetNodeById(er.src);
  ValkeyModule_ReplyWithSimpleString(ctx, "src");
  if (src) {
    ValkeyModule_ReplyWithStringBuffer(ctx, src->ext_id.data(), src->ext_id.size());
  } else {
    ValkeyModule_ReplyWithNull(ctx);
  }

  const NodeRecord* dst = g.GetNodeById(er.dst);
  ValkeyModule_ReplyWithSimpleString(ctx, "dst");
  if (dst) {
    ValkeyModule_ReplyWithStringBuffer(ctx, dst->ext_id.data(), dst->ext_id.size());
  } else {
    ValkeyModule_ReplyWithNull(ctx);
  }

  auto tsv = g.Symbols().Resolve(er.type_id);
  ValkeyModule_ReplyWithSimpleString(ctx, "type");
  ValkeyModule_ReplyWithStringBuffer(ctx, tsv.data(), tsv.size());

  ValkeyModule_ReplyWithSimpleString(ctx, "weight");
  ReplyDoubleString(ctx, er.weight);

  ValkeyModule_ReplyWithSimpleString(ctx, "valid_from");
  ValkeyModule_ReplyWithLongLong(ctx, er.temporal.valid_from_ms);

  ValkeyModule_ReplyWithSimpleString(ctx, "valid_to");
  ValkeyModule_ReplyWithLongLong(ctx, er.temporal.valid_to_ms);

  ValkeyModule_ReplyWithSimpleString(ctx, "created_at");
  ValkeyModule_ReplyWithLongLong(ctx, er.temporal.created_ms);

  ValkeyModule_ReplyWithSimpleString(ctx, "superseded_by");
  if (er.superseded_by == kInvalidEdgeId) {
    ValkeyModule_ReplyWithNull(ctx);
  } else {
    ValkeyModule_ReplyWithLongLong(ctx, static_cast<long long>(er.superseded_by));
  }

  if (with_props) {
    ValkeyModule_ReplyWithSimpleString(ctx, "props");
    ReplyPropsMap(ctx, g, er.props);
  }
}

Graph* OpenGraphForRead(ValkeyModuleCtx* ctx, ValkeyModuleString* key_name, ValkeyModuleKey** key_out,
                        bool* replied_err) {
  *replied_err = false;
  ValkeyModuleKey* key = static_cast<ValkeyModuleKey*>(ValkeyModule_OpenKey(ctx, key_name, VALKEYMODULE_READ));
  *key_out = key;
  int type = ValkeyModule_KeyType(key);
  if (type == VALKEYMODULE_KEYTYPE_EMPTY) {
    return nullptr;
  }
  if (ValkeyModule_ModuleTypeGetType(key) != GraphModuleType) {
    ValkeyModule_ReplyWithError(ctx, VALKEYMODULE_ERRORMSG_WRONGTYPE);
    *replied_err = true;
    ValkeyModule_CloseKey(key);
    *key_out = nullptr;
    return nullptr;
  }
  return static_cast<Graph*>(ValkeyModule_ModuleTypeGetValue(key));
}

Graph* OpenGraphForWrite(ValkeyModuleCtx* ctx, ValkeyModuleString* key_name, bool create_if_empty,
                         ValkeyModuleKey** key_out, bool* replied_err, bool* created_key_out = nullptr) {
  *replied_err = false;
  if (created_key_out) *created_key_out = false;
  ValkeyModuleKey* key =
      static_cast<ValkeyModuleKey*>(ValkeyModule_OpenKey(ctx, key_name, VALKEYMODULE_READ | VALKEYMODULE_WRITE));
  *key_out = key;
  int type = ValkeyModule_KeyType(key);
  if (type == VALKEYMODULE_KEYTYPE_EMPTY) {
    if (!create_if_empty) return nullptr;
    void* raw = RMAlloc(sizeof(Graph));
    if (!raw) std::abort();
    auto* g = new (raw) Graph();
    ValkeyModule_ModuleTypeSetValue(key, GraphModuleType, g);
    if (created_key_out) *created_key_out = true;
    return g;
  }
  if (ValkeyModule_ModuleTypeGetType(key) != GraphModuleType) {
    ValkeyModule_ReplyWithError(ctx, VALKEYMODULE_ERRORMSG_WRONGTYPE);
    *replied_err = true;
    ValkeyModule_CloseKey(key);
    *key_out = nullptr;
    return nullptr;
  }
  return static_cast<Graph*>(ValkeyModule_ModuleTypeGetValue(key));
}

// Resolve a list of edge type names into SymIds. Returns false if all requested types are unknown (guarantees 0 match).
bool ResolveTypeFilter(const Graph& g, const std::vector<std::string_view>& names, std::vector<SymId>* out) {
  out->clear();
  if (names.empty()) return true;
  for (auto n : names) {
    SymId sid = g.Symbols().Find(n);
    if (sid != kInvalidSymId) out->push_back(sid);
  }
  return !out->empty();
}

// Resolve a list of label names into SymIds.
bool ResolveLabelFilter(const Graph& g, const std::vector<std::string_view>& names, std::vector<SymId>* out) {
  out->clear();
  if (names.empty()) return true;
  for (auto n : names) {
    SymId sid = g.Symbols().Find(n);
    if (sid != kInvalidSymId) out->push_back(sid);
  }
  return !out->empty();
}

// Replicate command with any "*" timestamp arguments replaced by concrete ms strings.
void ReplicateWithConcreteTs(ValkeyModuleCtx* ctx, const char* cmd, ValkeyModuleString** argv, int argc,
                             const std::vector<std::pair<int, int64_t>>& replacements,
                             const std::vector<std::pair<std::string_view, int64_t>>& extra = {}) {
  if (replacements.empty() && extra.empty()) {
    ValkeyModule_ReplicateVerbatim(ctx);
    return;
  }
  std::vector<ValkeyModuleString*> args;
  std::vector<ValkeyModuleString*> created;
  args.reserve(static_cast<size_t>(argc - 1));
  for (int i = 1; i < argc; ++i) {
    ValkeyModuleString* s = argv[i];
    for (const auto& [idx, val] : replacements) {
      if (idx == i) {
        s = ValkeyModule_CreateStringFromLongLong(ctx, val);
        created.push_back(s);
        break;
      }
    }
    args.push_back(s);
  }
  for (const auto& [name, value] : extra) {
    auto* kw = ValkeyModule_CreateString(ctx, name.data(), name.size());
    auto* ts = ValkeyModule_CreateStringFromLongLong(ctx, value);
    args.push_back(kw);
    args.push_back(ts);
    created.push_back(kw);
    created.push_back(ts);
  }
  ValkeyModule_Replicate(ctx, cmd, "v", args.data(), static_cast<size_t>(args.size()));
  for (auto* s : created) {
    ValkeyModule_FreeString(ctx, s);
  }
}

// ---------------------------------------------------------------------------
// 1. G.NODE.SET key ext_id [LABELS n l1 ...] [PROPS n k1 v1 ...] [NX|XX] [REPLACE_PROPS]
// ---------------------------------------------------------------------------
int CmdNodeSet(ValkeyModuleCtx* ctx, ValkeyModuleString** argv, int argc) {
  if (argc < 3) return ValkeyModule_WrongArity(ctx);

  std::string_view ext_id = StrView(argv[2]);
  NodeSetOptions opts;

  int i = 3;
  while (i < argc) {
    std::string_view tok = StrView(argv[i]);
    if (EqIgnoreCase(tok, "LABELS")) {
      if (i + 1 >= argc) return ValkeyModule_ReplyWithError(ctx, "ERR syntax error: LABELS requires count");
      uint32_t cnt = 0;
      if (!ParseUint32(StrView(argv[i + 1]), &cnt) || !HasRemainingArgs(i + 2, argc, cnt, 1)) {
        return ValkeyModule_ReplyWithError(ctx, "ERR syntax error: invalid LABELS count");
      }
      i += 2;
      for (uint32_t j = 0; j < cnt; ++j) opts.labels.push_back(StrView(argv[i++]));
    } else if (EqIgnoreCase(tok, "PROPS") || EqIgnoreCase(tok, "STRING_PROPS")) {
      if (!ParseProps(argv, argc, i, EqIgnoreCase(tok, "STRING_PROPS"), opts.props)) {
        return ValkeyModule_ReplyWithError(ctx, "ERR syntax error: invalid PROPS count");
      }
    } else if (EqIgnoreCase(tok, "NX")) {
      opts.nx = true;
      ++i;
    } else if (EqIgnoreCase(tok, "XX")) {
      opts.xx = true;
      ++i;
    } else if (EqIgnoreCase(tok, "REPLACE_PROPS")) {
      opts.replace_props = true;
      ++i;
    } else {
      return ValkeyModule_ReplyWithError(ctx, "ERR syntax error");
    }
  }

  if (opts.nx && opts.xx) {
    return ValkeyModule_ReplyWithError(ctx, "ERR NX and XX options cannot be used together");
  }

  ValkeyModuleKey* key = nullptr;
  bool replied_err = false;
  bool created_key = false;
  Graph* g = OpenGraphForWrite(ctx, argv[1], !opts.xx, &key, &replied_err, &created_key);
  if (replied_err) return VALKEYMODULE_OK;
  if (!g) {
    if (key) ValkeyModule_CloseKey(key);
    return ValkeyModule_ReplyWithError(ctx, "ERR node not found");
  }

  bool created = false;
  bool modified = false;
  GraphErr err = g->SetNode(ext_id, opts, &created, &modified);
  if (err != GraphErr::kOk) {
    if (created_key) ValkeyModule_DeleteKey(key);
    ValkeyModule_CloseKey(key);
    return ReplyGraphErr(ctx, err);
  }
  ValkeyModule_CloseKey(key);

  GetGraphMetrics().node_sets.fetch_add(1, std::memory_order_relaxed);
  if (modified) {
    ValkeyModule_SignalModifiedKey(ctx, argv[1]);
    ValkeyModule_ReplicateVerbatim(ctx);
  }
  return ValkeyModule_ReplyWithLongLong(ctx, created ? 1 : 0);
}

// ---------------------------------------------------------------------------
// 2. G.NODE.GET key ext_id
// ---------------------------------------------------------------------------
int CmdNodeGet(ValkeyModuleCtx* ctx, ValkeyModuleString** argv, int argc) {
  if (argc != 3) return ValkeyModule_WrongArity(ctx);

  ValkeyModuleKey* key = nullptr;
  bool replied_err = false;
  Graph* g = OpenGraphForRead(ctx, argv[1], &key, &replied_err);
  if (replied_err) return VALKEYMODULE_OK;
  if (!g) {
    if (key) ValkeyModule_CloseKey(key);
    return ValkeyModule_ReplyWithNull(ctx);
  }

  NodeId nid = g->FindNodeId(StrView(argv[2]));
  if (nid == kInvalidNodeId) {
    ValkeyModule_CloseKey(key);
    return ValkeyModule_ReplyWithNull(ctx);
  }

  ReplyNodeMap(ctx, *g, nid, *g->GetNodeById(nid), true);
  ValkeyModule_CloseKey(key);
  return VALKEYMODULE_OK;
}

// ---------------------------------------------------------------------------
// 3. G.NODE.DEL key ext_id [ext_id ...]
// ---------------------------------------------------------------------------
int CmdNodeDel(ValkeyModuleCtx* ctx, ValkeyModuleString** argv, int argc) {
  if (argc < 3) return ValkeyModule_WrongArity(ctx);

  ValkeyModuleKey* key = nullptr;
  bool replied_err = false;
  Graph* g = OpenGraphForWrite(ctx, argv[1], false, &key, &replied_err);
  if (replied_err) return VALKEYMODULE_OK;
  if (!g) {
    if (key) ValkeyModule_CloseKey(key);
    return ValkeyModule_ReplyWithLongLong(ctx, 0);
  }

  long long deleted = 0;
  for (int i = 2; i < argc; ++i) {
    if (g->DelNode(StrView(argv[i]))) ++deleted;
  }
  ValkeyModule_CloseKey(key);
  if (deleted > 0) {
    ValkeyModule_SignalModifiedKey(ctx, argv[1]);
    ValkeyModule_ReplicateVerbatim(ctx);
  }
  return ValkeyModule_ReplyWithLongLong(ctx, deleted);
}

// ---------------------------------------------------------------------------
// 4. G.NODE.EXISTS key ext_id
// ---------------------------------------------------------------------------
int CmdNodeExists(ValkeyModuleCtx* ctx, ValkeyModuleString** argv, int argc) {
  if (argc != 3) return ValkeyModule_WrongArity(ctx);

  ValkeyModuleKey* key = nullptr;
  bool replied_err = false;
  Graph* g = OpenGraphForRead(ctx, argv[1], &key, &replied_err);
  if (replied_err) return VALKEYMODULE_OK;
  if (!g) {
    if (key) ValkeyModule_CloseKey(key);
    return ValkeyModule_ReplyWithLongLong(ctx, 0);
  }

  bool exists = g->NodeExists(StrView(argv[2]));
  ValkeyModule_CloseKey(key);
  return ValkeyModule_ReplyWithLongLong(ctx, exists ? 1 : 0);
}

// ---------------------------------------------------------------------------
// 5. G.NODES key [LABEL label] [CURSOR c] [COUNT n]
// ---------------------------------------------------------------------------
int CmdNodes(ValkeyModuleCtx* ctx, ValkeyModuleString** argv, int argc) {
  if (argc < 2) return ValkeyModule_WrongArity(ctx);

  std::string_view label_filter;
  uint64_t cursor = 0;
  uint64_t count = 100;

  int i = 2;
  while (i < argc) {
    std::string_view tok = StrView(argv[i]);
    if (EqIgnoreCase(tok, "LABEL")) {
      if (i + 1 >= argc) return ValkeyModule_ReplyWithError(ctx, "ERR syntax error: LABEL requires value");
      label_filter = StrView(argv[i + 1]);
      if (label_filter.empty()) return ValkeyModule_ReplyWithError(ctx, "ERR invalid LABEL");
      i += 2;
    } else if (EqIgnoreCase(tok, "CURSOR")) {
      int64_t c = 0;
      if (i + 1 >= argc || !ParseInt64(StrView(argv[i + 1]), &c) || c < 0) {
        return ValkeyModule_ReplyWithError(ctx, "ERR invalid CURSOR");
      }
      cursor = static_cast<uint64_t>(c);
      i += 2;
    } else if (EqIgnoreCase(tok, "COUNT")) {
      int64_t n = 0;
      if (i + 1 >= argc || !ParseInt64(StrView(argv[i + 1]), &n) || n <= 0) {
        return ValkeyModule_ReplyWithError(ctx, "ERR invalid COUNT");
      }
      count = static_cast<uint64_t>(n);
      i += 2;
    } else {
      return ValkeyModule_ReplyWithError(ctx, "ERR syntax error");
    }
  }

  ValkeyModuleKey* key = nullptr;
  bool replied_err = false;
  Graph* g = OpenGraphForRead(ctx, argv[1], &key, &replied_err);
  if (replied_err) return VALKEYMODULE_OK;
  if (!g) {
    if (key) ValkeyModule_CloseKey(key);
    ValkeyModule_ReplyWithArray(ctx, 2);
    ValkeyModule_ReplyWithLongLong(ctx, 0);
    ValkeyModule_ReplyWithArray(ctx, 0);
    return VALKEYMODULE_OK;
  }

  std::vector<std::string_view> ids;
  uint64_t next_cursor = 0;
  g->ScanNodes(label_filter, cursor, count, &ids, &next_cursor);

  ValkeyModule_ReplyWithArray(ctx, 2);
  ValkeyModule_ReplyWithLongLong(ctx, static_cast<long long>(next_cursor));
  ValkeyModule_ReplyWithArray(ctx, static_cast<long>(ids.size()));
  for (auto sv : ids) {
    ValkeyModule_ReplyWithStringBuffer(ctx, sv.data(), sv.size());
  }
  ValkeyModule_CloseKey(key);
  return VALKEYMODULE_OK;
}

// ---------------------------------------------------------------------------
// 6. G.EDGE.ADD key src dst type [WEIGHT w] [VALID_FROM ts|*] [VALID_TO ts|*] [CREATED_AT ts|*]
//    [PROPS n k v ...] [AUTOCREATE]
// ---------------------------------------------------------------------------
int CmdEdgeAdd(ValkeyModuleCtx* ctx, ValkeyModuleString** argv, int argc) {
  if (argc < 5) return ValkeyModule_WrongArity(ctx);

  std::string_view src_ext = StrView(argv[2]);
  std::string_view dst_ext = StrView(argv[3]);
  std::string_view type = StrView(argv[4]);

  EdgeAddOptions opts;
  int64_t now_ms = ValkeyModule_Milliseconds();
  opts.temporal.created_ms = now_ms;
  bool has_created_at = false;

  std::vector<std::pair<int, int64_t>> ts_replacements;
  int i = 5;
  while (i < argc) {
    std::string_view tok = StrView(argv[i]);
    if (EqIgnoreCase(tok, "WEIGHT")) {
      if (i + 1 >= argc || !ParseDouble(StrView(argv[i + 1]), &opts.weight)) {
        return ValkeyModule_ReplyWithError(ctx, "ERR invalid WEIGHT");
      }
      i += 2;
    } else if (EqIgnoreCase(tok, "VALID_FROM")) {
      if (i + 1 >= argc) return ValkeyModule_ReplyWithError(ctx, "ERR syntax error: VALID_FROM requires value");
      std::string_view v = StrView(argv[i + 1]);
      if (v == "*") {
        opts.temporal.valid_from_ms = now_ms;
        ts_replacements.emplace_back(i + 1, now_ms);
      } else if (!ParseInt64(v, &opts.temporal.valid_from_ms)) {
        return ValkeyModule_ReplyWithError(ctx, "ERR invalid VALID_FROM");
      }
      i += 2;
    } else if (EqIgnoreCase(tok, "VALID_TO")) {
      if (i + 1 >= argc) return ValkeyModule_ReplyWithError(ctx, "ERR syntax error: VALID_TO requires value");
      std::string_view v = StrView(argv[i + 1]);
      if (v == "*") {
        opts.temporal.valid_to_ms = now_ms;
        ts_replacements.emplace_back(i + 1, now_ms);
      } else if (!ParseInt64(v, &opts.temporal.valid_to_ms)) {
        return ValkeyModule_ReplyWithError(ctx, "ERR invalid VALID_TO");
      }
      i += 2;
    } else if (EqIgnoreCase(tok, "CREATED_AT")) {
      if (i + 1 >= argc) return ValkeyModule_ReplyWithError(ctx, "ERR syntax error: CREATED_AT requires value");
      has_created_at = true;
      std::string_view v = StrView(argv[i + 1]);
      if (v == "*") {
        opts.temporal.created_ms = now_ms;
        ts_replacements.emplace_back(i + 1, now_ms);
      } else if (!ParseInt64(v, &opts.temporal.created_ms)) {
        return ValkeyModule_ReplyWithError(ctx, "ERR invalid CREATED_AT");
      }
      i += 2;
    } else if (EqIgnoreCase(tok, "PROPS") || EqIgnoreCase(tok, "STRING_PROPS")) {
      if (!ParseProps(argv, argc, i, EqIgnoreCase(tok, "STRING_PROPS"), opts.props)) {
        return ValkeyModule_ReplyWithError(ctx, "ERR syntax error: invalid PROPS count");
      }
    } else if (EqIgnoreCase(tok, "AUTOCREATE")) {
      opts.autocreate = true;
      ++i;
    } else {
      return ValkeyModule_ReplyWithError(ctx, "ERR syntax error");
    }
  }

  ValkeyModuleKey* key = nullptr;
  bool replied_err = false;
  bool created_key = false;
  Graph* g = OpenGraphForWrite(ctx, argv[1], opts.autocreate, &key, &replied_err, &created_key);
  if (replied_err) return VALKEYMODULE_OK;
  if (!g) {
    if (key) ValkeyModule_CloseKey(key);
    return ValkeyModule_ReplyWithError(ctx, "ERR node not found");
  }

  EdgeId eid = kInvalidEdgeId;
  GraphErr err = g->AddEdge(src_ext, dst_ext, type, opts, &eid);
  if (err != GraphErr::kOk) {
    if (created_key) ValkeyModule_DeleteKey(key);
    ValkeyModule_CloseKey(key);
    return ReplyGraphErr(ctx, err);
  }
  ValkeyModule_CloseKey(key);

  ValkeyModule_SignalModifiedKey(ctx, argv[1]);
  GetGraphMetrics().edge_adds.fetch_add(1, std::memory_order_relaxed);
  if (!has_created_at) {
    // Always replicate explicit CREATED_AT <created_ms> so replicas produce identical DEBUG DIGEST.
    std::vector<ValkeyModuleString*> args;
    std::vector<ValkeyModuleString*> created;
    args.reserve(static_cast<size_t>(argc + 1));
    for (int k = 1; k < argc; ++k) {
      ValkeyModuleString* s = argv[k];
      for (const auto& [idx, val] : ts_replacements) {
        if (idx == k) {
          s = ValkeyModule_CreateStringFromLongLong(ctx, val);
          created.push_back(s);
          break;
        }
      }
      args.push_back(s);
    }
    ValkeyModuleString* kw = ValkeyModule_CreateString(ctx, "CREATED_AT", 10);
    ValkeyModuleString* val = ValkeyModule_CreateStringFromLongLong(ctx, opts.temporal.created_ms);
    args.push_back(kw);
    args.push_back(val);
    ValkeyModule_Replicate(ctx, "G.EDGE.ADD", "v", args.data(), static_cast<size_t>(args.size()));
    ValkeyModule_FreeString(ctx, kw);
    ValkeyModule_FreeString(ctx, val);
    for (auto* s : created) ValkeyModule_FreeString(ctx, s);
  } else {
    ReplicateWithConcreteTs(ctx, "G.EDGE.ADD", argv, argc, ts_replacements);
  }
  return ValkeyModule_ReplyWithLongLong(ctx, static_cast<long long>(eid));
}

// ---------------------------------------------------------------------------
// 7. G.EDGE.GET key edge_id
// ---------------------------------------------------------------------------
int CmdEdgeGet(ValkeyModuleCtx* ctx, ValkeyModuleString** argv, int argc) {
  if (argc != 3) return ValkeyModule_WrongArity(ctx);

  uint32_t eid = 0;
  if (!ParseUint32(StrView(argv[2]), &eid)) {
    return ValkeyModule_ReplyWithError(ctx, "ERR invalid edge_id");
  }

  ValkeyModuleKey* key = nullptr;
  bool replied_err = false;
  Graph* g = OpenGraphForRead(ctx, argv[1], &key, &replied_err);
  if (replied_err) return VALKEYMODULE_OK;
  if (!g) {
    if (key) ValkeyModule_CloseKey(key);
    return ValkeyModule_ReplyWithNull(ctx);
  }

  const EdgeRecord* er = g->GetEdge(eid);
  if (!er) {
    ValkeyModule_CloseKey(key);
    return ValkeyModule_ReplyWithNull(ctx);
  }

  ReplyEdgeMap(ctx, *g, eid, *er, true);
  ValkeyModule_CloseKey(key);
  return VALKEYMODULE_OK;
}

// ---------------------------------------------------------------------------
// 8. G.EDGE.SET key edge_id [WEIGHT w] [VALID_FROM ts] [VALID_TO ts] [PROPS n k v ...] [REPLACE_PROPS]
// ---------------------------------------------------------------------------
int CmdEdgeSet(ValkeyModuleCtx* ctx, ValkeyModuleString** argv, int argc) {
  if (argc < 3) return ValkeyModule_WrongArity(ctx);

  uint32_t eid = 0;
  if (!ParseUint32(StrView(argv[2]), &eid)) {
    return ValkeyModule_ReplyWithError(ctx, "ERR invalid edge_id");
  }

  EdgeUpdateOptions opts;
  int i = 3;
  while (i < argc) {
    std::string_view tok = StrView(argv[i]);
    if (EqIgnoreCase(tok, "WEIGHT")) {
      double w = 0.0;
      if (i + 1 >= argc || !ParseDouble(StrView(argv[i + 1]), &w)) {
        return ValkeyModule_ReplyWithError(ctx, "ERR invalid WEIGHT");
      }
      opts.weight = w;
      i += 2;
    } else if (EqIgnoreCase(tok, "VALID_FROM")) {
      int64_t ts = 0;
      if (i + 1 >= argc || !ParseInt64(StrView(argv[i + 1]), &ts)) {
        return ValkeyModule_ReplyWithError(ctx, "ERR invalid VALID_FROM");
      }
      opts.valid_from_ms = ts;
      i += 2;
    } else if (EqIgnoreCase(tok, "VALID_TO")) {
      int64_t ts = 0;
      if (i + 1 >= argc || !ParseInt64(StrView(argv[i + 1]), &ts)) {
        return ValkeyModule_ReplyWithError(ctx, "ERR invalid VALID_TO");
      }
      opts.valid_to_ms = ts;
      i += 2;
    } else if (EqIgnoreCase(tok, "PROPS") || EqIgnoreCase(tok, "STRING_PROPS")) {
      if (!ParseProps(argv, argc, i, EqIgnoreCase(tok, "STRING_PROPS"), opts.props)) {
        return ValkeyModule_ReplyWithError(ctx, "ERR syntax error: invalid PROPS count");
      }
    } else if (EqIgnoreCase(tok, "REPLACE_PROPS")) {
      opts.replace_props = true;
      ++i;
    } else {
      return ValkeyModule_ReplyWithError(ctx, "ERR syntax error");
    }
  }

  ValkeyModuleKey* key = nullptr;
  bool replied_err = false;
  Graph* g = OpenGraphForWrite(ctx, argv[1], false, &key, &replied_err);
  if (replied_err) return VALKEYMODULE_OK;
  if (!g) {
    if (key) ValkeyModule_CloseKey(key);
    return ValkeyModule_ReplyWithError(ctx, "ERR edge not found");
  }

  bool modified = false;
  GraphErr err = g->SetEdge(eid, opts, &modified, IsReplay(ctx));
  ValkeyModule_CloseKey(key);
  if (err != GraphErr::kOk) return ReplyGraphErr(ctx, err);

  if (modified) {
    ValkeyModule_SignalModifiedKey(ctx, argv[1]);
    ValkeyModule_ReplicateVerbatim(ctx);
  }
  return ValkeyModule_ReplyWithSimpleString(ctx, "OK");
}

// ---------------------------------------------------------------------------
// 9. G.EDGE.DEL key edge_id [edge_id ...]
// ---------------------------------------------------------------------------
int CmdEdgeDel(ValkeyModuleCtx* ctx, ValkeyModuleString** argv, int argc) {
  if (argc < 3) return ValkeyModule_WrongArity(ctx);

  std::vector<EdgeId> ids;
  ids.reserve(static_cast<size_t>(argc - 2));
  for (int i = 2; i < argc; ++i) {
    uint32_t eid = 0;
    if (!ParseUint32(StrView(argv[i]), &eid)) {
      return ValkeyModule_ReplyWithError(ctx, "ERR invalid edge_id");
    }
    ids.push_back(eid);
  }

  ValkeyModuleKey* key = nullptr;
  bool replied_err = false;
  Graph* g = OpenGraphForWrite(ctx, argv[1], false, &key, &replied_err);
  if (replied_err) return VALKEYMODULE_OK;
  if (!g) {
    if (key) ValkeyModule_CloseKey(key);
    return ValkeyModule_ReplyWithLongLong(ctx, 0);
  }

  long long deleted = 0;
  for (EdgeId eid : ids) {
    if (g->DelEdge(eid)) ++deleted;
  }
  ValkeyModule_CloseKey(key);
  if (deleted > 0) {
    ValkeyModule_SignalModifiedKey(ctx, argv[1]);
    ValkeyModule_ReplicateVerbatim(ctx);
  }
  return ValkeyModule_ReplyWithLongLong(ctx, deleted);
}

// ---------------------------------------------------------------------------
// 10. G.EDGE.EXPIRE key edge_id [AT ts|*]
// ---------------------------------------------------------------------------
int CmdEdgeExpire(ValkeyModuleCtx* ctx, ValkeyModuleString** argv, int argc) {
  if (argc != 3 && argc != 5) return ValkeyModule_WrongArity(ctx);

  uint32_t eid = 0;
  if (!ParseUint32(StrView(argv[2]), &eid)) {
    return ValkeyModule_ReplyWithError(ctx, "ERR invalid edge_id");
  }

  int64_t at_ts = ValkeyModule_Milliseconds();
  bool need_explicit_replicate = false;
  if (argc == 5) {
    if (!EqIgnoreCase(StrView(argv[3]), "AT")) {
      return ValkeyModule_ReplyWithError(ctx, "ERR syntax error: expected AT");
    }
    std::string_view v = StrView(argv[4]);
    if (v == "*") {
      need_explicit_replicate = true;
    } else if (!ParseInt64(v, &at_ts)) {
      return ValkeyModule_ReplyWithError(ctx, "ERR invalid AT timestamp");
    }
  } else {
    need_explicit_replicate = true;
  }

  ValkeyModuleKey* key = nullptr;
  bool replied_err = false;
  Graph* g = OpenGraphForWrite(ctx, argv[1], false, &key, &replied_err);
  if (replied_err) return VALKEYMODULE_OK;
  if (!g) {
    if (key) ValkeyModule_CloseKey(key);
    return ValkeyModule_ReplyWithLongLong(ctx, 0);
  }

  bool modified = false;
  GraphErr err = g->ExpireEdge(eid, at_ts, &modified, IsReplay(ctx));
  ValkeyModule_CloseKey(key);
  if (err == GraphErr::kEdgeNotFound) {
    return ValkeyModule_ReplyWithLongLong(ctx, 0);
  }
  if (err != GraphErr::kOk) {
    return ReplyGraphErr(ctx, err);
  }

  if (!modified) return ValkeyModule_ReplyWithLongLong(ctx, 1);
  ValkeyModule_SignalModifiedKey(ctx, argv[1]);
  if (need_explicit_replicate) {
    ValkeyModule_Replicate(ctx, "G.EDGE.EXPIRE", "slcl", argv[1], static_cast<long long>(eid), "AT",
                          static_cast<long long>(at_ts));
  } else {
    ValkeyModule_ReplicateVerbatim(ctx);
  }
  return ValkeyModule_ReplyWithLongLong(ctx, 1);
}

// ---------------------------------------------------------------------------
// 11. G.EDGE.SUPERSEDE key old_edge_id new_src new_dst new_type [AT ts|*] [WEIGHT w] [PROPS n k v ...] [AUTOCREATE]
// ---------------------------------------------------------------------------
int CmdEdgeSupersede(ValkeyModuleCtx* ctx, ValkeyModuleString** argv, int argc) {
  if (argc < 6) return ValkeyModule_WrongArity(ctx);

  uint32_t old_eid = 0;
  if (!ParseUint32(StrView(argv[2]), &old_eid)) {
    return ValkeyModule_ReplyWithError(ctx, "ERR invalid old_edge_id");
  }
  std::string_view new_src = StrView(argv[3]);
  std::string_view new_dst = StrView(argv[4]);
  std::string_view new_type = StrView(argv[5]);

  const int64_t now_ms = ValkeyModule_Milliseconds();
  int64_t at_ts = now_ms;
  bool has_at_arg = false;
  bool has_created_at = false;
  std::vector<std::pair<int, int64_t>> ts_replacements;
  EdgeAddOptions opts;
  opts.temporal.created_ms = now_ms;

  int i = 6;
  while (i < argc) {
    std::string_view tok = StrView(argv[i]);
    if (EqIgnoreCase(tok, "AT")) {
      if (i + 1 >= argc) return ValkeyModule_ReplyWithError(ctx, "ERR syntax error: AT requires value");
      has_at_arg = true;
      std::string_view v = StrView(argv[i + 1]);
      if (v == "*") {
        at_ts = now_ms;
        ts_replacements.emplace_back(i + 1, now_ms);
      } else if (!ParseInt64(v, &at_ts)) {
        return ValkeyModule_ReplyWithError(ctx, "ERR invalid AT timestamp");
      }
      i += 2;
    } else if (EqIgnoreCase(tok, "CREATED_AT")) {
      if (i + 1 >= argc) return ValkeyModule_ReplyWithError(ctx, "ERR syntax error: CREATED_AT requires value");
      has_created_at = true;
      std::string_view v = StrView(argv[i + 1]);
      if (v == "*") {
        opts.temporal.created_ms = now_ms;
        ts_replacements.emplace_back(i + 1, now_ms);
      } else if (!ParseInt64(v, &opts.temporal.created_ms)) {
        return ValkeyModule_ReplyWithError(ctx, "ERR invalid CREATED_AT");
      }
      i += 2;
    } else if (EqIgnoreCase(tok, "WEIGHT")) {
      if (i + 1 >= argc || !ParseDouble(StrView(argv[i + 1]), &opts.weight)) {
        return ValkeyModule_ReplyWithError(ctx, "ERR invalid WEIGHT");
      }
      i += 2;
    } else if (EqIgnoreCase(tok, "PROPS") || EqIgnoreCase(tok, "STRING_PROPS")) {
      if (!ParseProps(argv, argc, i, EqIgnoreCase(tok, "STRING_PROPS"), opts.props)) {
        return ValkeyModule_ReplyWithError(ctx, "ERR syntax error: invalid PROPS count");
      }
    } else if (EqIgnoreCase(tok, "AUTOCREATE")) {
      opts.autocreate = true;
      ++i;
    } else {
      return ValkeyModule_ReplyWithError(ctx, "ERR syntax error");
    }
  }

  ValkeyModuleKey* key = nullptr;
  bool replied_err = false;
  Graph* g = OpenGraphForWrite(ctx, argv[1], false, &key, &replied_err);
  if (replied_err) return VALKEYMODULE_OK;
  if (!g) {
    if (key) ValkeyModule_CloseKey(key);
    return ValkeyModule_ReplyWithError(ctx, "ERR edge not found");
  }

  EdgeId new_eid = kInvalidEdgeId;
  GraphErr err = g->SupersedeEdge(old_eid, new_src, new_dst, new_type, at_ts, opts, &new_eid);
  ValkeyModule_CloseKey(key);
  if (err != GraphErr::kOk) return ReplyGraphErr(ctx, err);

  ValkeyModule_SignalModifiedKey(ctx, argv[1]);
  GetGraphMetrics().edge_supersedes.fetch_add(1, std::memory_order_relaxed);
  std::vector<std::pair<std::string_view, int64_t>> extra;
  if (!has_at_arg) extra.emplace_back("AT", at_ts);
  if (!has_created_at) extra.emplace_back("CREATED_AT", opts.temporal.created_ms);
  ReplicateWithConcreteTs(ctx, "G.EDGE.SUPERSEDE", argv, argc, ts_replacements, extra);
  return ValkeyModule_ReplyWithLongLong(ctx, static_cast<long long>(new_eid));
}

// ---------------------------------------------------------------------------
// 12. G.NEIGHBORS key ext_id [DIR OUT|IN|BOTH] [TYPES n t1 ...] [AT ts|ALL|CURRENT] [LIMIT n] [WITH_PROPS]
// ---------------------------------------------------------------------------
int CmdNeighbors(ValkeyModuleCtx* ctx, ValkeyModuleString** argv, int argc) {
  if (argc < 3) return ValkeyModule_WrongArity(ctx);

  std::string_view ext_id = StrView(argv[2]);
  Direction dir = Direction::kOut;
  std::vector<std::string_view> type_names;
  TimeFilter tf = TimeFilter::Current();
  uint32_t limit = 100;
  bool with_props = false;

  int i = 3;
  while (i < argc) {
    std::string_view tok = StrView(argv[i]);
    if (EqIgnoreCase(tok, "DIR")) {
      if (i + 1 >= argc || !ParseDirection(StrView(argv[i + 1]), &dir)) {
        return ValkeyModule_ReplyWithError(ctx, "ERR invalid DIR");
      }
      i += 2;
    } else if (EqIgnoreCase(tok, "TYPES")) {
      uint32_t cnt = 0;
      if (i + 1 >= argc || !ParseUint32(StrView(argv[i + 1]), &cnt) || !HasRemainingArgs(i + 2, argc, cnt, 1)) {
        return ValkeyModule_ReplyWithError(ctx, "ERR invalid TYPES");
      }
      i += 2;
      for (uint32_t j = 0; j < cnt; ++j) type_names.push_back(StrView(argv[i++]));
    } else if (EqIgnoreCase(tok, "AT")) {
      if (i + 1 >= argc || !ParseTimeFilter(StrView(argv[i + 1]), &tf)) {
        return ValkeyModule_ReplyWithError(ctx, "ERR invalid AT filter");
      }
      i += 2;
    } else if (EqIgnoreCase(tok, "LIMIT")) {
      if (i + 1 >= argc || !ParseUint32(StrView(argv[i + 1]), &limit)) {
        return ValkeyModule_ReplyWithError(ctx, "ERR invalid LIMIT");
      }
      i += 2;
    } else if (EqIgnoreCase(tok, "WITH_PROPS")) {
      with_props = true;
      ++i;
    } else {
      return ValkeyModule_ReplyWithError(ctx, "ERR syntax error");
    }
  }

  ValkeyModuleKey* key = nullptr;
  bool replied_err = false;
  Graph* g = OpenGraphForRead(ctx, argv[1], &key, &replied_err);
  if (replied_err) return VALKEYMODULE_OK;
  if (!g) {
    if (key) ValkeyModule_CloseKey(key);
    return ValkeyModule_ReplyWithArray(ctx, 0);
  }

  NodeId nid = g->FindNodeId(ext_id);
  std::vector<SymId> type_ids;
  if (nid == kInvalidNodeId || !ResolveTypeFilter(*g, type_names, &type_ids)) {
    ValkeyModule_CloseKey(key);
    return ValkeyModule_ReplyWithArray(ctx, 0);
  }

  NeighborQuery q{nid, dir, std::move(type_ids), tf, limit};
  auto items = QueryNeighbors(*g, q);
  GetGraphMetrics().neighbors_queries.fetch_add(1, std::memory_order_relaxed);

  ValkeyModule_ReplyWithArray(ctx, static_cast<long>(items.size()));
  for (const auto& item : items) {
    const NodeRecord* nbr = g->GetNodeById(item.neighbor_id);
    const EdgeRecord* er = g->GetEdge(item.edge_id);
    ValkeyModule_ReplyWithMap(ctx, with_props ? 6 : 5);
    ValkeyModule_ReplyWithSimpleString(ctx, "node");
    ValkeyModule_ReplyWithStringBuffer(ctx, nbr->ext_id.data(), nbr->ext_id.size());
    ValkeyModule_ReplyWithSimpleString(ctx, "edge_id");
    ValkeyModule_ReplyWithLongLong(ctx, static_cast<long long>(item.edge_id));
    ValkeyModule_ReplyWithSimpleString(ctx, "type");
    auto tsv = g->Symbols().Resolve(er->type_id);
    ValkeyModule_ReplyWithStringBuffer(ctx, tsv.data(), tsv.size());
    ValkeyModule_ReplyWithSimpleString(ctx, "dir");
    ValkeyModule_ReplyWithSimpleString(ctx, item.is_outgoing ? "OUT" : "IN");
    ValkeyModule_ReplyWithSimpleString(ctx, "weight");
    ReplyDoubleString(ctx, er->weight);
    if (with_props) {
      ValkeyModule_ReplyWithSimpleString(ctx, "edge_props");
      ReplyPropsMap(ctx, *g, er->props);
    }
  }
  ValkeyModule_CloseKey(key);
  return VALKEYMODULE_OK;
}

// ---------------------------------------------------------------------------
// 13. G.SUBGRAPH key SEEDS n s1 ... [DEPTH k] [DIR ...] [TYPES n ...] [LABELS n ...]
//     [AT ...] [MAX_NODES m] [MAX_EDGES e] [WITH_PROPS]
// ---------------------------------------------------------------------------
int CmdSubgraph(ValkeyModuleCtx* ctx, ValkeyModuleString** argv, int argc) {
  if (argc < 4) return ValkeyModule_WrongArity(ctx);

  std::vector<std::string_view> seed_names;
  uint32_t depth = 2;
  bool depth_explicit = false;
  Direction dir = Direction::kOut;
  std::vector<std::string_view> type_names;
  std::vector<std::string_view> label_names;
  TimeFilter tf = TimeFilter::Current();
  uint32_t max_nodes = GetGraphConfig().default_max_nodes.load(std::memory_order_relaxed);
  uint32_t max_edges = GetGraphConfig().default_max_edges.load(std::memory_order_relaxed);
  bool with_props = false;

  int i = 2;
  while (i < argc) {
    std::string_view tok = StrView(argv[i]);
    if (EqIgnoreCase(tok, "SEEDS")) {
      uint32_t cnt = 0;
      if (i + 1 >= argc || !ParseUint32(StrView(argv[i + 1]), &cnt) || cnt == 0 ||
          !HasRemainingArgs(i + 2, argc, cnt, 1)) {
        return ValkeyModule_ReplyWithError(ctx, "ERR invalid SEEDS");
      }
      i += 2;
      for (uint32_t j = 0; j < cnt; ++j) seed_names.push_back(StrView(argv[i++]));
    } else if (EqIgnoreCase(tok, "DEPTH")) {
      if (i + 1 >= argc || !ParseUint32(StrView(argv[i + 1]), &depth)) {
        return ValkeyModule_ReplyWithError(ctx, "ERR invalid DEPTH");
      }
      depth_explicit = true;
      i += 2;
    } else if (EqIgnoreCase(tok, "DIR")) {
      if (i + 1 >= argc || !ParseDirection(StrView(argv[i + 1]), &dir)) {
        return ValkeyModule_ReplyWithError(ctx, "ERR invalid DIR");
      }
      i += 2;
    } else if (EqIgnoreCase(tok, "TYPES")) {
      uint32_t cnt = 0;
      if (i + 1 >= argc || !ParseUint32(StrView(argv[i + 1]), &cnt) || !HasRemainingArgs(i + 2, argc, cnt, 1)) {
        return ValkeyModule_ReplyWithError(ctx, "ERR invalid TYPES");
      }
      i += 2;
      for (uint32_t j = 0; j < cnt; ++j) type_names.push_back(StrView(argv[i++]));
    } else if (EqIgnoreCase(tok, "LABELS")) {
      uint32_t cnt = 0;
      if (i + 1 >= argc || !ParseUint32(StrView(argv[i + 1]), &cnt) || !HasRemainingArgs(i + 2, argc, cnt, 1)) {
        return ValkeyModule_ReplyWithError(ctx, "ERR invalid LABELS");
      }
      i += 2;
      for (uint32_t j = 0; j < cnt; ++j) label_names.push_back(StrView(argv[i++]));
    } else if (EqIgnoreCase(tok, "AT")) {
      if (i + 1 >= argc || !ParseTimeFilter(StrView(argv[i + 1]), &tf)) {
        return ValkeyModule_ReplyWithError(ctx, "ERR invalid AT filter");
      }
      i += 2;
    } else if (EqIgnoreCase(tok, "MAX_NODES")) {
      if (i + 1 >= argc || !ParseUint32(StrView(argv[i + 1]), &max_nodes)) {
        return ValkeyModule_ReplyWithError(ctx, "ERR invalid MAX_NODES");
      }
      i += 2;
    } else if (EqIgnoreCase(tok, "MAX_EDGES")) {
      if (i + 1 >= argc || !ParseUint32(StrView(argv[i + 1]), &max_edges)) {
        return ValkeyModule_ReplyWithError(ctx, "ERR invalid MAX_EDGES");
      }
      i += 2;
    } else if (EqIgnoreCase(tok, "WITH_PROPS")) {
      with_props = true;
      ++i;
    } else {
      return ValkeyModule_ReplyWithError(ctx, "ERR syntax error");
    }
  }

  uint32_t depth_cap = GetGraphConfig().max_depth.load(std::memory_order_relaxed);
  if (depth > depth_cap) {
    if (depth_explicit) {
      return ValkeyModule_ReplyWithError(ctx, "ERR DEPTH exceeds configured GeminiGraph.max-depth");
    }
    depth = depth_cap;
  }

  if (seed_names.empty()) {
    return ValkeyModule_ReplyWithError(ctx, "ERR SEEDS is required");
  }

  ValkeyModuleKey* key = nullptr;
  bool replied_err = false;
  Graph* g = OpenGraphForRead(ctx, argv[1], &key, &replied_err);
  if (replied_err) return VALKEYMODULE_OK;
  if (!g) {
    if (key) ValkeyModule_CloseKey(key);
    ValkeyModule_ReplyWithMap(ctx, 3);
    ValkeyModule_ReplyWithSimpleString(ctx, "nodes");
    ValkeyModule_ReplyWithArray(ctx, 0);
    ValkeyModule_ReplyWithSimpleString(ctx, "edges");
    ValkeyModule_ReplyWithArray(ctx, 0);
    ValkeyModule_ReplyWithSimpleString(ctx, "truncated");
    ValkeyModule_ReplyWithLongLong(ctx, 0);
    return VALKEYMODULE_OK;
  }

  SubgraphQuery q;
  q.max_depth = depth;
  q.dir = dir;
  q.time_filter = tf;
  q.max_nodes = max_nodes;
  q.max_edges = max_edges;
  for (auto s : seed_names) {
    NodeId nid = g->FindNodeId(s);
    if (nid != kInvalidNodeId) q.seeds.push_back(nid);
  }
  bool types_ok = ResolveTypeFilter(*g, type_names, &q.type_filter);
  bool labels_ok = ResolveLabelFilter(*g, label_names, &q.label_filter);

  SubgraphResult res;
  if (!q.seeds.empty()) {
    if (!types_ok || !labels_ok) {
      // Only return the valid seeds themselves (no matching edges).
      q.max_depth = 0;
    }
    res = ExtractSubgraph(*g, q);
  }
  GetGraphMetrics().subgraph_queries.fetch_add(1, std::memory_order_relaxed);

  ValkeyModule_ReplyWithMap(ctx, 3);
  ValkeyModule_ReplyWithSimpleString(ctx, "nodes");
  ValkeyModule_ReplyWithArray(ctx, static_cast<long>(res.nodes.size()));
  for (NodeId nid : res.nodes) {
    const NodeRecord* nr = g->GetNodeById(nid);
    if (with_props) {
      ReplyNodeMap(ctx, *g, nid, *nr, true);
    } else {
      ValkeyModule_ReplyWithStringBuffer(ctx, nr->ext_id.data(), nr->ext_id.size());
    }
  }

  ValkeyModule_ReplyWithSimpleString(ctx, "edges");
  ValkeyModule_ReplyWithArray(ctx, static_cast<long>(res.edges.size()));
  for (EdgeId eid : res.edges) {
    ReplyEdgeMap(ctx, *g, eid, *g->GetEdge(eid), with_props);
  }

  ValkeyModule_ReplyWithSimpleString(ctx, "truncated");
  ValkeyModule_ReplyWithLongLong(ctx, res.truncated ? 1 : 0);

  ValkeyModule_CloseKey(key);
  return VALKEYMODULE_OK;
}

// ---------------------------------------------------------------------------
// 14. G.SHORTESTPATH key src dst [DIR ...] [TYPES n ...] [MAX_DEPTH k] [WEIGHTED] [AT ...]
// ---------------------------------------------------------------------------
int CmdShortestPath(ValkeyModuleCtx* ctx, ValkeyModuleString** argv, int argc) {
  if (argc < 4) return ValkeyModule_WrongArity(ctx);

  std::string_view src_ext = StrView(argv[2]);
  std::string_view dst_ext = StrView(argv[3]);

  ShortestPathQuery q;
  uint32_t sp_depth_cap = GetGraphConfig().max_depth.load(std::memory_order_relaxed);
  q.max_depth = sp_depth_cap;
  bool max_depth_explicit = false;
  std::vector<std::string_view> type_names;

  int i = 4;
  while (i < argc) {
    std::string_view tok = StrView(argv[i]);
    if (EqIgnoreCase(tok, "DIR")) {
      if (i + 1 >= argc || !ParseDirection(StrView(argv[i + 1]), &q.dir)) {
        return ValkeyModule_ReplyWithError(ctx, "ERR invalid DIR");
      }
      i += 2;
    } else if (EqIgnoreCase(tok, "TYPES")) {
      uint32_t cnt = 0;
      if (i + 1 >= argc || !ParseUint32(StrView(argv[i + 1]), &cnt) || !HasRemainingArgs(i + 2, argc, cnt, 1)) {
        return ValkeyModule_ReplyWithError(ctx, "ERR invalid TYPES");
      }
      i += 2;
      for (uint32_t j = 0; j < cnt; ++j) type_names.push_back(StrView(argv[i++]));
    } else if (EqIgnoreCase(tok, "MAX_DEPTH")) {
      if (i + 1 >= argc || !ParseUint32(StrView(argv[i + 1]), &q.max_depth)) {
        return ValkeyModule_ReplyWithError(ctx, "ERR invalid MAX_DEPTH");
      }
      max_depth_explicit = true;
      i += 2;
    } else if (EqIgnoreCase(tok, "WEIGHTED")) {
      q.weighted = true;
      ++i;
    } else if (EqIgnoreCase(tok, "AT")) {
      if (i + 1 >= argc || !ParseTimeFilter(StrView(argv[i + 1]), &q.time_filter)) {
        return ValkeyModule_ReplyWithError(ctx, "ERR invalid AT filter");
      }
      i += 2;
    } else {
      return ValkeyModule_ReplyWithError(ctx, "ERR syntax error");
    }
  }

  if (q.max_depth > sp_depth_cap) {
    if (max_depth_explicit) {
      return ValkeyModule_ReplyWithError(ctx, "ERR MAX_DEPTH exceeds configured GeminiGraph.max-depth");
    }
    q.max_depth = sp_depth_cap;
  }

  ValkeyModuleKey* key = nullptr;
  bool replied_err = false;
  Graph* g = OpenGraphForRead(ctx, argv[1], &key, &replied_err);
  if (replied_err) return VALKEYMODULE_OK;

  ShortestPathResult res;
  if (g) {
    q.src_id = g->FindNodeId(src_ext);
    q.dst_id = g->FindNodeId(dst_ext);
    if (q.src_id != kInvalidNodeId && q.dst_id != kInvalidNodeId) {
      if (q.src_id == q.dst_id || ResolveTypeFilter(*g, type_names, &q.type_filter)) {
        res = FindShortestPath(*g, q);
      }
    }
  }
  GetGraphMetrics().shortest_path_queries.fetch_add(1, std::memory_order_relaxed);
  if (res.weight_overflow) {
    ValkeyModule_CloseKey(key);
    return ValkeyModule_ReplyWithError(ctx, "ERR shortest path total weight overflow");
  }

  ValkeyModule_ReplyWithMap(ctx, 5);
  ValkeyModule_ReplyWithSimpleString(ctx, "found");
  ValkeyModule_ReplyWithLongLong(ctx, res.found ? 1 : 0);
  ValkeyModule_ReplyWithSimpleString(ctx, "length");
  ValkeyModule_ReplyWithLongLong(ctx, static_cast<long long>(res.length));
  ValkeyModule_ReplyWithSimpleString(ctx, "total_weight");
  ReplyDoubleString(ctx, res.total_weight);
  ValkeyModule_ReplyWithSimpleString(ctx, "nodes");
  ValkeyModule_ReplyWithArray(ctx, static_cast<long>(res.nodes.size()));
  for (NodeId nid : res.nodes) {
    const NodeRecord* nr = g->GetNodeById(nid);
    ValkeyModule_ReplyWithStringBuffer(ctx, nr->ext_id.data(), nr->ext_id.size());
  }
  ValkeyModule_ReplyWithSimpleString(ctx, "edges");
  ValkeyModule_ReplyWithArray(ctx, static_cast<long>(res.edges.size()));
  for (EdgeId eid : res.edges) {
    ValkeyModule_ReplyWithLongLong(ctx, static_cast<long long>(eid));
  }

  if (key) ValkeyModule_CloseKey(key);
  return VALKEYMODULE_OK;
}

// ---------------------------------------------------------------------------
// 15. G.PPR key SEEDS n s1 [w1] ... [WEIGHTED_SEEDS] [DIR ...] [TYPES n ...]
//     [AT ...] [ALPHA a] [ITER k] [TOPK k] [EXCLUDE_SEEDS]
// ---------------------------------------------------------------------------
struct PprArgs {
  std::vector<std::pair<std::string_view, double>> seed_specs;
  PprQuery query;
  std::vector<std::string_view> type_names;
  bool weighted = false;
};

// Validate each complete grammar independently. An option name inside a
// counted seed or type list is always data in that interpretation.
const char* ParsePpr(ValkeyModuleString** argv, int argc, bool use_weighted, PprArgs& args) {
  auto& seed_specs = args.seed_specs;
  auto& q = args.query;
  auto& type_names = args.type_names;
  int i = 2;
  while (i < argc) {
    std::string_view tok = StrView(argv[i]);
    if (EqIgnoreCase(tok, "SEEDS")) {
      uint32_t cnt = 0;
      if (i + 1 >= argc || !ParseUint32(StrView(argv[i + 1]), &cnt) || cnt == 0) {
        return "ERR invalid SEEDS";
      }
      if (!seed_specs.empty()) return "ERR repeated SEEDS";
      uint32_t stride = use_weighted ? 2u : 1u;
      if (!HasRemainingArgs(i + 2, argc, cnt, stride)) {
        return "ERR invalid SEEDS";
      }
      i += 2;
      for (uint32_t j = 0; j < cnt; ++j) {
        std::string_view s = StrView(argv[i++]);
        double w = 1.0;
        if (use_weighted) {
          if (!ParseDouble(StrView(argv[i++]), &w) || w <= 0.0) {
            return "ERR invalid seed weight";
          }
        }
        seed_specs.emplace_back(s, w);
      }
    } else if (EqIgnoreCase(tok, "WEIGHTED_SEEDS")) {
      args.weighted = true;
      ++i;
    } else if (EqIgnoreCase(tok, "DIR")) {
      if (i + 1 >= argc || !ParseDirection(StrView(argv[i + 1]), &q.dir)) {
        return "ERR invalid DIR";
      }
      i += 2;
    } else if (EqIgnoreCase(tok, "TYPES")) {
      uint32_t cnt = 0;
      if (i + 1 >= argc || !ParseUint32(StrView(argv[i + 1]), &cnt) || !HasRemainingArgs(i + 2, argc, cnt, 1)) {
        return "ERR invalid TYPES";
      }
      i += 2;
      for (uint32_t j = 0; j < cnt; ++j) type_names.push_back(StrView(argv[i++]));
    } else if (EqIgnoreCase(tok, "AT")) {
      if (i + 1 >= argc || !ParseTimeFilter(StrView(argv[i + 1]), &q.time_filter)) {
        return "ERR invalid AT filter";
      }
      i += 2;
    } else if (EqIgnoreCase(tok, "ALPHA")) {
      if (i + 1 >= argc || !ParseDouble(StrView(argv[i + 1]), &q.alpha) || q.alpha <= 0.0 || q.alpha >= 1.0) {
        return "ERR invalid ALPHA (must be in (0, 1))";
      }
      i += 2;
    } else if (EqIgnoreCase(tok, "ITER")) {
      if (i + 1 >= argc || !ParseUint32(StrView(argv[i + 1]), &q.iterations) || q.iterations == 0) {
        return "ERR invalid ITER";
      }
      i += 2;
    } else if (EqIgnoreCase(tok, "TOPK")) {
      if (i + 1 >= argc || !ParseUint32(StrView(argv[i + 1]), &q.top_k)) {
        return "ERR invalid TOPK";
      }
      i += 2;
    } else if (EqIgnoreCase(tok, "EXCLUDE_SEEDS")) {
      q.exclude_seeds = true;
      ++i;
    } else {
      return "ERR syntax error";
    }
  }

  if (seed_specs.empty()) return "ERR SEEDS is required";
  if (use_weighted != args.weighted) return "ERR invalid SEEDS or missing WEIGHTED_SEEDS";
  return nullptr;
}

int CmdPpr(ValkeyModuleCtx* ctx, ValkeyModuleString** argv, int argc) {
  if (argc < 4) return ValkeyModule_WrongArity(ctx);

  PprArgs plain, weighted;
  const char* plain_error = ParsePpr(argv, argc, false, plain);
  const char* weighted_error = ParsePpr(argv, argc, true, weighted);
  if (!plain_error && !weighted_error) {
    return ValkeyModule_ReplyWithError(ctx, "ERR ambiguous SEEDS, move TYPES or WEIGHTED_SEEDS before SEEDS");
  }
  if (plain_error && weighted_error) {
    return ValkeyModule_ReplyWithError(ctx, plain.weighted || weighted.weighted ? weighted_error : plain_error);
  }
  auto& parsed = plain_error ? weighted : plain;
  auto& q = parsed.query;
  uint32_t iter_cap = GetGraphConfig().default_ppr_max_iters.load(std::memory_order_relaxed);
  if (q.iterations > iter_cap) q.iterations = iter_cap;

  ValkeyModuleKey* key = nullptr;
  bool replied_err = false;
  Graph* g = OpenGraphForRead(ctx, argv[1], &key, &replied_err);
  if (replied_err) return VALKEYMODULE_OK;
  if (!g) {
    if (key) ValkeyModule_CloseKey(key);
    return ValkeyModule_ReplyWithArray(ctx, 0);
  }

  for (const auto& [s, w] : parsed.seed_specs) {
    NodeId nid = g->FindNodeId(s);
    if (nid != kInvalidNodeId) q.seeds.emplace_back(nid, w);
  }
  bool types_ok = ResolveTypeFilter(*g, parsed.type_names, &q.type_filter);
  std::vector<PprResultItem> res;
  if (!q.seeds.empty()) {
    if (!types_ok) {
      // No edges match type filter; only seeds retain mass (unless excluded).
      q.iterations = 1;
      q.type_filter.push_back(kInvalidSymId);
    }
    res = ComputePPR(*g, q);
  }
  GetGraphMetrics().ppr_queries.fetch_add(1, std::memory_order_relaxed);

  ValkeyModule_ReplyWithArray(ctx, static_cast<long>(res.size()));
  for (const auto& item : res) {
    const NodeRecord* nr = g->GetNodeById(item.node_id);
    ValkeyModule_ReplyWithArray(ctx, 2);
    ValkeyModule_ReplyWithStringBuffer(ctx, nr->ext_id.data(), nr->ext_id.size());
    ReplyDoubleString(ctx, item.score);
  }
  ValkeyModule_CloseKey(key);
  return VALKEYMODULE_OK;
}

// ---------------------------------------------------------------------------
// 16. G.DEGREE key ext_id [DIR OUT|IN|BOTH] [TYPES n t1 ...] [AT ts|ALL|CURRENT]
// ---------------------------------------------------------------------------
int CmdDegree(ValkeyModuleCtx* ctx, ValkeyModuleString** argv, int argc) {
  if (argc < 3) return ValkeyModule_WrongArity(ctx);

  std::string_view ext_id = StrView(argv[2]);
  Direction dir = Direction::kOut;
  std::vector<std::string_view> type_names;
  TimeFilter tf = TimeFilter::Current();

  int i = 3;
  while (i < argc) {
    std::string_view tok = StrView(argv[i]);
    if (EqIgnoreCase(tok, "DIR")) {
      if (i + 1 >= argc || !ParseDirection(StrView(argv[i + 1]), &dir)) {
        return ValkeyModule_ReplyWithError(ctx, "ERR invalid DIR");
      }
      i += 2;
    } else if (EqIgnoreCase(tok, "TYPES")) {
      uint32_t cnt = 0;
      if (i + 1 >= argc || !ParseUint32(StrView(argv[i + 1]), &cnt) || !HasRemainingArgs(i + 2, argc, cnt, 1)) {
        return ValkeyModule_ReplyWithError(ctx, "ERR invalid TYPES");
      }
      i += 2;
      for (uint32_t j = 0; j < cnt; ++j) type_names.push_back(StrView(argv[i++]));
    } else if (EqIgnoreCase(tok, "AT")) {
      if (i + 1 >= argc || !ParseTimeFilter(StrView(argv[i + 1]), &tf)) {
        return ValkeyModule_ReplyWithError(ctx, "ERR invalid AT filter");
      }
      i += 2;
    } else {
      return ValkeyModule_ReplyWithError(ctx, "ERR syntax error");
    }
  }

  ValkeyModuleKey* key = nullptr;
  bool replied_err = false;
  Graph* g = OpenGraphForRead(ctx, argv[1], &key, &replied_err);
  if (replied_err) return VALKEYMODULE_OK;
  if (!g) {
    if (key) ValkeyModule_CloseKey(key);
    return ValkeyModule_ReplyWithLongLong(ctx, 0);
  }

  NodeId nid = g->FindNodeId(ext_id);
  std::vector<SymId> type_ids;
  if (nid == kInvalidNodeId || !ResolveTypeFilter(*g, type_names, &type_ids)) {
    ValkeyModule_CloseKey(key);
    return ValkeyModule_ReplyWithLongLong(ctx, 0);
  }

  uint64_t deg = g->Degree(nid, dir, type_ids, tf);
  ValkeyModule_CloseKey(key);
  return ValkeyModule_ReplyWithLongLong(ctx, static_cast<long long>(deg));
}

// ---------------------------------------------------------------------------
// 17. G.INFO key
// ---------------------------------------------------------------------------
int CmdInfo(ValkeyModuleCtx* ctx, ValkeyModuleString** argv, int argc) {
  if (argc != 2) return ValkeyModule_WrongArity(ctx);

  ValkeyModuleKey* key = nullptr;
  bool replied_err = false;
  Graph* g = OpenGraphForRead(ctx, argv[1], &key, &replied_err);
  if (replied_err) return VALKEYMODULE_OK;
  if (!g) {
    if (key) ValkeyModule_CloseKey(key);
    return ValkeyModule_ReplyWithError(ctx, "ERR key does not exist");
  }

  GraphStats st = g->GetStats();
  ValkeyModule_ReplyWithMap(ctx, 9);
  ValkeyModule_ReplyWithSimpleString(ctx, "node_count");
  ValkeyModule_ReplyWithLongLong(ctx, static_cast<long long>(st.node_count));
  ValkeyModule_ReplyWithSimpleString(ctx, "edge_count");
  ValkeyModule_ReplyWithLongLong(ctx, static_cast<long long>(st.edge_count));
  ValkeyModule_ReplyWithSimpleString(ctx, "active_edge_count");
  ValkeyModule_ReplyWithLongLong(ctx, static_cast<long long>(st.active_edge_count));
  ValkeyModule_ReplyWithSimpleString(ctx, "expired_edge_count");
  ValkeyModule_ReplyWithLongLong(ctx, static_cast<long long>(st.expired_edge_count));
  ValkeyModule_ReplyWithSimpleString(ctx, "label_count");
  ValkeyModule_ReplyWithLongLong(ctx, static_cast<long long>(st.label_count));
  ValkeyModule_ReplyWithSimpleString(ctx, "edge_type_count");
  ValkeyModule_ReplyWithLongLong(ctx, static_cast<long long>(st.edge_type_count));
  ValkeyModule_ReplyWithSimpleString(ctx, "symbol_count");
  ValkeyModule_ReplyWithLongLong(ctx, static_cast<long long>(st.symbol_count));
  ValkeyModule_ReplyWithSimpleString(ctx, "memory_bytes");
  ValkeyModule_ReplyWithLongLong(ctx, static_cast<long long>(st.memory_bytes));
  ValkeyModule_ReplyWithSimpleString(ctx, "dead_adj_ratio");
  ReplyDoubleString(ctx, st.dead_adj_ratio);

  ValkeyModule_CloseKey(key);
  return VALKEYMODULE_OK;
}

// ---------------------------------------------------------------------------
// 18. G.LOADCHUNK key chunk_idx total_chunks payload
// ---------------------------------------------------------------------------
constexpr size_t kMaxChunkStagingTotalBytes = 256ULL * 1024 * 1024;  // 256 MB cap
constexpr int64_t kChunkStagingTimeoutMs = 60LL * 1000LL;             // 60s stale staging eviction

struct ChunkStaging {
  int dbid = 0;
  uint64_t owner = 0;  // Reserved for replay.
  uint32_t expected_idx = 0;
  uint32_t total = 0;
  int64_t last_update_ms = 0;
  RmString buffer;
};

struct ChunkStagingState {
  std::unordered_map<std::string, ChunkStaging> entries;
  size_t total_bytes = 0;
};

ChunkStagingState& GetChunkStagingState() {
  static ChunkStagingState state;
  return state;
}

void EvictExpiredChunkStaging(ChunkStagingState* st_state, int64_t now_ms) {
  for (auto it = st_state->entries.begin(); it != st_state->entries.end();) {
    if (it->second.owner && now_ms - it->second.last_update_ms > kChunkStagingTimeoutMs) {
      st_state->total_bytes -= it->second.buffer.size();
      it = st_state->entries.erase(it);
    } else {
      ++it;
    }
  }
}

int CmdLoadChunk(ValkeyModuleCtx* ctx, ValkeyModuleString** argv, int argc) {
  if (argc != 5) return ValkeyModule_WrongArity(ctx);

  uint32_t chunk_idx = 0;
  uint32_t total_chunks = 0;
  if (!ParseUint32(StrView(argv[2]), &chunk_idx) || !ParseUint32(StrView(argv[3]), &total_chunks) ||
      total_chunks == 0 || chunk_idx >= total_chunks) {
    return ValkeyModule_ReplyWithError(ctx, "ERR invalid chunk_idx or total_chunks");
  }

  std::string_view payload = StrView(argv[4]);
  GetGraphMetrics().loadchunks_executed.fetch_add(1, std::memory_order_relaxed);

  int dbid = ValkeyModule_GetSelectedDb(ctx);
  int64_t now_ms = ValkeyModule_Milliseconds();
  auto ksv = StrView(argv[1]);
  std::string skey = std::to_string(dbid) + ":" + std::string(ksv.data(), ksv.size());
  auto& st_state = GetChunkStagingState();
  // AOF rewrite emits a contiguous sequence of 64 KiB records, including
  // for graphs larger than the interactive transfer budget. Do not expire
  // or apply the client quota to an already admitted persistence stream.
  const bool replay = IsReplay(ctx);
  const uint64_t owner = replay ? 0 : ValkeyModule_GetClientId(ctx);
  if (!replay && (!owner || (ValkeyModule_GetContextFlags(ctx) & VALKEYMODULE_CTX_FLAGS_LUA))) {
    return ValkeyModule_ReplyWithError(ctx, "ERR G.LOADCHUNK requires a direct client connection");
  }
  if (!replay) EvictExpiredChunkStaging(&st_state, now_ms);
  const auto exceeds_budget = [&](size_t staged) {
    return !replay && (payload.size() > kMaxChunkStagingTotalBytes ||
                       staged > kMaxChunkStagingTotalBytes - payload.size());
  };

  auto erase_staging = [&](const std::string& k) {
    auto it = st_state.entries.find(k);
    if (it != st_state.entries.end()) {
      st_state.total_bytes -= it->second.buffer.size();
      st_state.entries.erase(it);
    }
  };

  auto it = st_state.entries.find(skey);
  if (it != st_state.entries.end() && !replay) {
    if (it->second.owner != owner) {
      return ValkeyModule_ReplyWithError(ctx, "ERR G.LOADCHUNK transfer owned by another client");
    }
    if (chunk_idx == 0) {
      // An exact retry is safe. A conflicting start makes either tail
      // ambiguous on this connection, so invalidate both transfers.
      auto& st = it->second;
      if (st.expected_idx == 1 && st.total == total_chunks && st.buffer == payload) {
        st.last_update_ms = now_ms;
        return ValkeyModule_ReplyWithSimpleString(ctx, "OK");
      }
      erase_staging(skey);
      return ValkeyModule_ReplyWithError(ctx, "ERR conflicting G.LOADCHUNK start, restart transfer");
    }
  }

  auto finalize_decode = [&](std::string_view full_payload) -> int {
    void* raw = RMAlloc(sizeof(Graph));
    if (!raw) std::abort();
    auto* g = new (raw) Graph();
    GraphErr err = DecodeGraph(full_payload, g);
    if (err != GraphErr::kOk) {
      g->~Graph();
      RMFree(g);
      return ReplyGraphErr(ctx, err);
    }
    ValkeyModuleKey* key =
        static_cast<ValkeyModuleKey*>(ValkeyModule_OpenKey(ctx, argv[1], VALKEYMODULE_READ | VALKEYMODULE_WRITE));
    const bool foreign = ValkeyModule_KeyType(key) != VALKEYMODULE_KEYTYPE_EMPTY &&
                         ValkeyModule_ModuleTypeGetType(key) != GraphModuleType;
    if (foreign && !replay) {
      ValkeyModule_CloseKey(key);
      FreeGraph(g);
      return ValkeyModule_ReplyWithError(ctx, VALKEYMODULE_ERRORMSG_WRONGTYPE);
    }
    if (ValkeyModule_ModuleTypeSetValue(key, GraphModuleType, g) != VALKEYMODULE_OK) {
      ValkeyModule_CloseKey(key);
      FreeGraph(g);
      return ValkeyModule_ReplyWithError(ctx, "ERR G.LOADCHUNK failed to replace key");
    }
    ValkeyModule_CloseKey(key);
    ValkeyModule_SignalModifiedKey(ctx, argv[1]);
    // Older logs can replace a different type. Let indexes discard the
    // previous document once the new value is installed.
    if (foreign) ValkeyModule_NotifyKeyspaceEvent(ctx, VALKEYMODULE_NOTIFY_GENERIC, "del", argv[1]);

    if (ValkeyModule_GetContextFlags(ctx) & VALKEYMODULE_CTX_FLAGS_LOADING) {
      return ValkeyModule_ReplyWithSimpleString(ctx, "OK");
    }

    // Atomic replication: emit all chunks only after decode succeeds so failed transfers never leak.
    auto chunks = SplitIntoChunks(full_payload, kDefaultAofChunkSize);
    uint64_t nchunks = chunks.size();
    for (uint64_t idx = 0; idx < nchunks; ++idx) {
      ValkeyModule_Replicate(ctx, "G.LOADCHUNK", "sllb", argv[1], static_cast<long long>(idx),
                            static_cast<long long>(nchunks), chunks[static_cast<size_t>(idx)].data(),
                            chunks[static_cast<size_t>(idx)].size());
    }
    return ValkeyModule_ReplyWithSimpleString(ctx, "OK");
  };

  if (total_chunks == 1 && chunk_idx == 0) {
    erase_staging(skey);
    if (exceeds_budget(0)) {
      return ValkeyModule_ReplyWithError(ctx, "ERR G.LOADCHUNK staging memory limit exceeded");
    }
    return finalize_decode(payload);
  }

  if (chunk_idx == 0) {
    if (!replay) {
      ValkeyModuleKey* key = nullptr;
      bool replied_err = false;
      OpenGraphForRead(ctx, argv[1], &key, &replied_err);
      if (key) ValkeyModule_CloseKey(key);
      if (replied_err) return VALKEYMODULE_OK;
    }
    erase_staging(skey);
    if (exceeds_budget(st_state.total_bytes)) {
      return ValkeyModule_ReplyWithError(ctx, "ERR G.LOADCHUNK staging memory limit exceeded");
    }
    ChunkStaging st;
    st.dbid = dbid;
    st.owner = owner;
    st.expected_idx = 1;
    st.total = total_chunks;
    st.last_update_ms = now_ms;
    st.buffer.assign(payload.data(), payload.size());
    st_state.total_bytes += payload.size();
    st_state.entries.emplace(std::move(skey), std::move(st));
    return ValkeyModule_ReplyWithSimpleString(ctx, "OK");
  }

  if (it == st_state.entries.end() || it->second.owner != owner || it->second.expected_idx != chunk_idx ||
      it->second.total != total_chunks) {
    return ValkeyModule_ReplyWithError(ctx, "ERR out-of-order G.LOADCHUNK");
  }

  if (exceeds_budget(st_state.total_bytes)) {
    erase_staging(skey);
    return ValkeyModule_ReplyWithError(ctx, "ERR G.LOADCHUNK staging memory limit exceeded");
  }

  it->second.buffer.append(payload.data(), payload.size());
  st_state.total_bytes += payload.size();
  it->second.expected_idx = chunk_idx + 1;
  it->second.last_update_ms = now_ms;

  if (chunk_idx + 1 < total_chunks) {
    return ValkeyModule_ReplyWithSimpleString(ctx, "OK");
  }

  RmString full = std::move(it->second.buffer);
  st_state.total_bytes -= full.size();
  st_state.entries.erase(it);
  return finalize_decode(std::string_view(full.data(), full.size()));
}

// Helper to register a single-key command with Redis 7 / Valkey 9 KeySpecs.
int RegisterSingleKeyCmd(ValkeyModuleCtx* ctx, const char* name, ValkeyModuleCmdFunc fn, const char* flags,
                         const char* acl_cats, int min_arity, bool is_write) {
  if (gemini::RegisterSingleKeyCmd(ctx, name, fn, flags, min_arity, is_write) != VALKEYMODULE_OK) {
    return VALKEYMODULE_ERR;
  }
  if (acl_cats) {
    if (ValkeyModule_SetCommandACLCategories(ValkeyModule_GetCommand(ctx, name), acl_cats) != VALKEYMODULE_OK) {
      return VALKEYMODULE_ERR;
    }
  }
  return VALKEYMODULE_OK;
}

}  // namespace

void ClearGraphChunkStaging(int dbid) {
  auto& st = GetChunkStagingState();
  if (dbid < 0) {
    st.entries.clear();
    st.total_bytes = 0;
    return;
  }
  for (auto it = st.entries.begin(); it != st.entries.end();) {
    if (it->second.dbid == dbid) {
      st.total_bytes -= it->second.buffer.size();
      it = st.entries.erase(it);
    } else {
      ++it;
    }
  }
}

void ClearGraphChunkStagingForSlotRanges(const ValkeyModuleSlotRange* ranges, uint32_t count) {
  auto& st = GetChunkStagingState();
  if (!ranges || count == 0) {
    for (auto it = st.entries.begin(); it != st.entries.end();) {
      if (it->second.owner == 0) {
        st.total_bytes -= it->second.buffer.size();
        it = st.entries.erase(it);
      } else {
        ++it;
      }
    }
    return;
  }
  for (auto it = st.entries.begin(); it != st.entries.end();) {
    if (it->second.owner != 0) {
      ++it;
      continue;
    }
    auto colon = it->first.find(':');
    std::string_view key_part = (colon != std::string::npos)
                                    ? std::string_view(it->first).substr(colon + 1)
                                    : std::string_view(it->first);
    int slot = ValkeyModule_ClusterKeySlotC(key_part.data(), key_part.size());
    bool matched = false;
    for (uint32_t i = 0; i < count; ++i) {
      if (slot >= ranges[i].start && slot <= ranges[i].end) {
        matched = true;
        break;
      }
    }
    if (matched) {
      st.total_bytes -= it->second.buffer.size();
      it = st.entries.erase(it);
    } else {
      ++it;
    }
  }
}

void SwapGraphChunkStaging(int db1, int db2) {
  if (db1 == db2) return;
  auto& st = GetChunkStagingState();
  std::unordered_map<std::string, ChunkStaging> remapped;
  remapped.reserve(st.entries.size());
  for (auto& [k, v] : st.entries) {
    if (v.dbid == db1 || v.dbid == db2) {
      int new_db = (v.dbid == db1) ? db2 : db1;
      auto colon = k.find(':');
      std::string key_part = (colon != std::string::npos) ? k.substr(colon + 1) : k;
      v.dbid = new_db;
      remapped.emplace(std::to_string(new_db) + ":" + key_part, std::move(v));
    } else {
      remapped.emplace(k, std::move(v));
    }
  }
  st.entries.swap(remapped);
}

int RegisterGraphCommands(ValkeyModuleCtx* ctx) {
  struct CmdDef {
    const char* name;
    ValkeyModuleCmdFunc fn;
    const char* flags;
    const char* acl;
    int arity;
    bool is_write;
  };

  static const CmdDef kCmds[] = {
      {"G.NODE.SET", CmdNodeSet, "write deny-oom", "write slow", -3, true},
      {"G.NODE.GET", CmdNodeGet, "readonly", "read slow", 3, false},
      {"G.NODE.DEL", CmdNodeDel, "write", "write", -3, true},
      {"G.NODE.EXISTS", CmdNodeExists, "readonly fast", "read fast", 3, false},
      {"G.NODES", CmdNodes, "readonly", "read", -2, false},
      {"G.EDGE.ADD", CmdEdgeAdd, "write deny-oom", "write slow", -5, true},
      {"G.EDGE.GET", CmdEdgeGet, "readonly fast", "read fast", 3, false},
      {"G.EDGE.SET", CmdEdgeSet, "write deny-oom", "write slow", -3, true},
      {"G.EDGE.DEL", CmdEdgeDel, "write", "write", -3, true},
      {"G.EDGE.EXPIRE", CmdEdgeExpire, "write", "write slow", -3, true},
      {"G.EDGE.SUPERSEDE", CmdEdgeSupersede, "write deny-oom", "write slow", -6, true},
      {"G.NEIGHBORS", CmdNeighbors, "readonly", "read slow", -3, false},
      {"G.SUBGRAPH", CmdSubgraph, "readonly", "read slow", -4, false},
      {"G.SHORTESTPATH", CmdShortestPath, "readonly", "read slow", -4, false},
      {"G.PPR", CmdPpr, "readonly", "read slow", -4, false},
      {"G.DEGREE", CmdDegree, "readonly", "read slow", -3, false},
      {"G.INFO", CmdInfo, "readonly", "read slow", 2, false},
      {"G.LOADCHUNK", CmdLoadChunk, "write deny-oom", "write admin", 5, true},
  };

  for (const auto& c : kCmds) {
    if (RegisterSingleKeyCmd(ctx, c.name, c.fn, c.flags, c.acl, c.arity, c.is_write) != VALKEYMODULE_OK) {
      return VALKEYMODULE_ERR;
    }
  }
  return VALKEYMODULE_OK;
}

}  // namespace gemini_graph
