#include "graph_codec.h"

#include <algorithm>
#include <cstring>
#include <vector>

namespace gemini_graph {

namespace {

void AppendU8(std::string* out, uint8_t v) { out->push_back(static_cast<char>(v)); }

void AppendU32(std::string* out, uint32_t v) {
  char buf[4];
  std::memcpy(buf, &v, 4);
  out->append(buf, 4);
}

void AppendU64(std::string* out, uint64_t v) {
  char buf[8];
  std::memcpy(buf, &v, 8);
  out->append(buf, 8);
}

void AppendI64(std::string* out, int64_t v) {
  uint64_t u = 0;
  std::memcpy(&u, &v, 8);
  AppendU64(out, u);
}

void AppendDouble(std::string* out, double v) {
  uint64_t u = 0;
  std::memcpy(&u, &v, 8);
  AppendU64(out, u);
}

void AppendBytes(std::string* out, std::string_view sv) {
  AppendU32(out, static_cast<uint32_t>(sv.size()));
  out->append(sv.data(), sv.size());
}

void AppendProps(std::string* out, const RmVector<PropEntry>& props, const RmVector<SymId>& remap) {
  AppendU32(out, static_cast<uint32_t>(props.size()));
  for (const auto& p : props) {
    AppendU32(out, remap[p.key]);
    AppendU8(out, static_cast<uint8_t>(p.value.Type()));
    switch (p.value.Type()) {
      case PropType::kNull:
        break;
      case PropType::kBool:
        AppendU8(out, p.value.AsBool() ? 1 : 0);
        break;
      case PropType::kInt64:
        AppendI64(out, p.value.AsInt64());
        break;
      case PropType::kDouble:
        AppendDouble(out, p.value.AsDouble());
        break;
      case PropType::kString:
        AppendBytes(out, p.value.AsString());
        break;
    }
  }
}

class Reader {
 public:
  explicit Reader(std::string_view sv) : data_(sv.data()), size_(sv.size()) {}

  bool ReadU8(uint8_t* out) {
    if (pos_ + 1 > size_) return false;
    *out = static_cast<uint8_t>(data_[pos_++]);
    return true;
  }

  bool ReadU32(uint32_t* out) {
    if (pos_ + 4 > size_) return false;
    std::memcpy(out, data_ + pos_, 4);
    pos_ += 4;
    return true;
  }

  bool ReadU64(uint64_t* out) {
    if (pos_ + 8 > size_) return false;
    std::memcpy(out, data_ + pos_, 8);
    pos_ += 8;
    return true;
  }

  bool ReadI64(int64_t* out) {
    uint64_t u = 0;
    if (!ReadU64(&u)) return false;
    std::memcpy(out, &u, 8);
    return true;
  }

  bool ReadDouble(double* out) {
    uint64_t u = 0;
    if (!ReadU64(&u)) return false;
    std::memcpy(out, &u, 8);
    return true;
  }

  size_t Remaining() const noexcept { return size_ - pos_; }

  bool ReadBytes(std::string_view* out) {
    uint32_t len = 0;
    if (!ReadU32(&len)) return false;
    if (len > size_ - pos_) return false;
    *out = std::string_view(data_ + pos_, len);
    pos_ += len;
    return true;
  }

  bool AtEnd() const noexcept { return pos_ == size_; }

 private:
  const char* data_;
  size_t size_;
  size_t pos_ = 0;
};

bool ReadProps(Reader* r, uint32_t max_sym, RmVector<PropEntry>* out) {
  uint32_t count = 0;
  if (!r->ReadU32(&count)) return false;
  // Minimum 5 bytes per prop (4B key SymId + 1B type).
  if (count > r->Remaining() / 5) return false;
  out->clear();
  out->reserve(std::min(count, 256u));
  SymId prev_key = 0;
  for (uint32_t i = 0; i < count; ++i) {
    uint32_t key = 0;
    uint8_t type_raw = 0;
    if (!r->ReadU32(&key) || !r->ReadU8(&type_raw)) return false;
    if (key >= max_sym) return false;
    if (i > 0 && key <= prev_key) return false;  // Enforce strictly sorted unique keys.
    prev_key = key;
    PropValue val;
    switch (static_cast<PropType>(type_raw)) {
      case PropType::kNull:
        val = PropValue::Null();
        break;
      case PropType::kBool: {
        uint8_t b = 0;
        if (!r->ReadU8(&b)) return false;
        val = PropValue::Bool(b != 0);
        break;
      }
      case PropType::kInt64: {
        int64_t v = 0;
        if (!r->ReadI64(&v)) return false;
        val = PropValue::Int64(v);
        break;
      }
      case PropType::kDouble: {
        double d = 0.0;
        if (!r->ReadDouble(&d)) return false;
        val = PropValue::Double(d);
        break;
      }
      case PropType::kString: {
        std::string_view sv;
        if (!r->ReadBytes(&sv)) return false;
        val = PropValue::String(sv);
        break;
      }
      default:
        return false;
    }
    out->push_back(PropEntry{key, std::move(val)});
  }
  return true;
}

// 128-bit streaming mixer (two independent 64-bit FNV-1a + SplitMix64 lanes).
struct DigestState {
  uint64_t h1 = 0xcbf29ce484222325ULL;
  uint64_t h2 = 0x9e3779b97f4a7c15ULL;

  void MixBytes(const void* data, size_t len) noexcept {
    const auto* p = static_cast<const uint8_t*>(data);
    for (size_t i = 0; i < len; ++i) {
      h1 ^= p[i];
      h1 *= 0x100000001b3ULL;
      h2 ^= static_cast<uint64_t>(p[i]) + 0x9e3779b97f4a7c15ULL + (h2 << 6) + (h2 >> 2);
    }
  }

  void MixU64(uint64_t v) noexcept { MixBytes(&v, sizeof(v)); }

  void MixString(std::string_view sv) noexcept {
    MixU64(sv.size());
    MixBytes(sv.data(), sv.size());
  }

  void MixPropValue(const PropValue& v) noexcept {
    uint8_t t = static_cast<uint8_t>(v.Type());
    MixBytes(&t, 1);
    switch (v.Type()) {
      case PropType::kNull:
        break;
      case PropType::kBool: {
        uint8_t b = v.AsBool() ? 1 : 0;
        MixBytes(&b, 1);
        break;
      }
      case PropType::kInt64:
        MixU64(static_cast<uint64_t>(v.AsInt64()));
        break;
      case PropType::kDouble: {
        uint64_t bits = 0;
        double d = v.AsDouble();
        std::memcpy(&bits, &d, 8);
        MixU64(bits);
        break;
      }
      case PropType::kString:
        MixString(v.AsString());
        break;
    }
  }
};

}  // namespace

void EncodeGraph(const Graph& g, std::string* out) {
  out->clear();
  const auto& nodes = g.Nodes();
  const auto& syms = g.Symbols();

  // Build dense remap for alive nodes; preserve original EdgeIds so incremental AOF / PSYNC / COPY stay aligned.
  RmVector<NodeId> node_remap(nodes.size(), kInvalidNodeId);
  RmVector<SymId> symbols(syms.Size(), kInvalidSymId);
  uint32_t alive_nodes = 0;
  for (NodeId i = 0; i < nodes.size(); ++i) {
    if (!nodes[i].alive) continue;
    node_remap[i] = alive_nodes++;
    for (auto label : nodes[i].labels) symbols[label] = 0;
    for (const auto& prop : nodes[i].props) symbols[prop.key] = 0;
  }

  uint32_t alive_edges = static_cast<uint32_t>(g.EdgeCount());
  uint32_t edge_slot_count = 0;
  g.ForEachEdge([&](EdgeId id, const EdgeRecord& edge) {
    edge_slot_count = id + 1;
    symbols[edge.type_id] = 0;
    for (const auto& prop : edge.props) symbols[prop.key] = 0;
  });
  // Preserve symbol order so sorted labels and properties remain sorted.
  SymId live_symbols = 0;
  for (auto& id : symbols) {
    if (id != kInvalidSymId) id = live_symbols++;
  }

  AppendU32(out, kGraphCodecMagic);
  AppendU32(out, kGraphCodecVersion);
  AppendU32(out, live_symbols);
  AppendU32(out, alive_nodes);
  AppendU32(out, alive_edges);
  AppendU32(out, edge_slot_count);

  // Symbol table
  for (uint32_t i = 0; i < syms.Size(); ++i) {
    if (symbols[i] != kInvalidSymId) AppendBytes(out, syms.Resolve(i));
  }

  // Active nodes
  for (NodeId i = 0; i < nodes.size(); ++i) {
    if (!nodes[i].alive) continue;
    const NodeRecord& nr = nodes[i];
    AppendBytes(out, nr.ext_id);
    AppendU32(out, static_cast<uint32_t>(nr.labels.size()));
    for (SymId lid : nr.labels) {
      AppendU32(out, symbols[lid]);
    }
    AppendProps(out, nr.props, symbols);
  }

  // Active edges (original EdgeId preserved)
  g.ForEachEdge([&](EdgeId i, const EdgeRecord& er) {
    AppendU32(out, i);
    AppendU32(out, node_remap[er.src]);
    AppendU32(out, node_remap[er.dst]);
    AppendU32(out, symbols[er.type_id]);
    AppendDouble(out, er.weight);
    AppendI64(out, er.temporal.valid_from_ms);
    AppendI64(out, er.temporal.valid_to_ms);
    AppendI64(out, er.temporal.created_ms);
    EdgeId sup = er.superseded_by;
    if (sup != kInvalidEdgeId && !g.GetEdge(sup)) {
      sup = kInvalidEdgeId;
    }
    AppendU32(out, sup);
    AppendProps(out, er.props, symbols);
  });
}

GraphErr DecodeGraph(std::string_view data, Graph* out) {
  Reader r(data);
  uint32_t magic = 0;
  uint32_t version = 0;
  uint32_t num_syms = 0;
  uint32_t num_nodes = 0;
  uint32_t num_edges = 0;
  uint32_t edge_slot_count = 0;
  if (!r.ReadU32(&magic) || !r.ReadU32(&version) || !r.ReadU32(&num_syms) || !r.ReadU32(&num_nodes) ||
      !r.ReadU32(&num_edges) || !r.ReadU32(&edge_slot_count)) {
    return GraphErr::kCorruptData;
  }
  if (magic != kGraphCodecMagic || version != kGraphCodecVersion) {
    return GraphErr::kCorruptData;
  }

  // Bound counts against remaining payload size before reserve() to prevent OOM abort.
  // Min bytes: symbol >= 4B, node >= 12B (ext_len+lbl_cnt+prop_cnt), edge >= 56B (eid+src+dst+type+w+3*ts+sup+prop_cnt).
  if (4ULL * num_syms + 12ULL * num_nodes + 56ULL * num_edges > r.Remaining()) {
    return GraphErr::kCorruptData;
  }
  // RestoreEdge stores gaps sparsely. Validate the logical extent against
  // the ordered records below, independent of the ratio of dead to live IDs.
  if (edge_slot_count < num_edges || (num_edges == 0 && edge_slot_count != 0)) {
    return GraphErr::kCorruptData;
  }

  out->RestoreBegin(num_syms, num_nodes);
  for (uint32_t i = 0; i < num_syms; ++i) {
    std::string_view s;
    if (!r.ReadBytes(&s)) return GraphErr::kCorruptData;
    out->Symbols().Intern(s);
  }
  // Reject duplicate symbols that would shrink SymbolTable below num_syms.
  if (out->Symbols().Size() != num_syms) return GraphErr::kCorruptData;

  for (uint32_t i = 0; i < num_nodes; ++i) {
    std::string_view ext_id;
    uint32_t label_cnt = 0;
    if (!r.ReadBytes(&ext_id) || !r.ReadU32(&label_cnt)) return GraphErr::kCorruptData;
    if (label_cnt > r.Remaining() / 4) return GraphErr::kCorruptData;
    RmVector<SymId> labels;
    labels.reserve(std::min(label_cnt, 256u));
    SymId prev_lid = 0;
    for (uint32_t j = 0; j < label_cnt; ++j) {
      SymId lid = kInvalidSymId;
      if (!r.ReadU32(&lid) || lid >= num_syms) return GraphErr::kCorruptData;
      if (j > 0 && lid <= prev_lid) return GraphErr::kCorruptData;  // Enforce sorted unique labels.
      prev_lid = lid;
      labels.push_back(lid);
    }
    RmVector<PropEntry> props;
    if (!ReadProps(&r, num_syms, &props)) return GraphErr::kCorruptData;
    GraphErr err = out->RestoreNode(ext_id, labels, std::move(props));
    if (err != GraphErr::kOk) return err;
  }

  EdgeId prev_eid = 0;
  for (uint32_t i = 0; i < num_edges; ++i) {
    EdgeId eid = kInvalidEdgeId;
    NodeId src = kInvalidNodeId;
    NodeId dst = kInvalidNodeId;
    SymId type_id = kInvalidSymId;
    double weight = 1.0;
    TemporalSpan ts;
    EdgeId sup = kInvalidEdgeId;
    if (!r.ReadU32(&eid) || !r.ReadU32(&src) || !r.ReadU32(&dst) || !r.ReadU32(&type_id) || !r.ReadDouble(&weight) ||
        !r.ReadI64(&ts.valid_from_ms) || !r.ReadI64(&ts.valid_to_ms) || !r.ReadI64(&ts.created_ms) ||
        !r.ReadU32(&sup)) {
      return GraphErr::kCorruptData;
    }
    if (eid >= edge_slot_count) return GraphErr::kCorruptData;
    if (i > 0 && eid <= prev_eid) return GraphErr::kCorruptData;  // Enforce strictly ascending unique EdgeIds.
    prev_eid = eid;
    if (type_id >= num_syms) return GraphErr::kCorruptData;
    if (sup != kInvalidEdgeId && (sup >= edge_slot_count || sup == eid)) return GraphErr::kCorruptData;
    RmVector<PropEntry> props;
    if (!ReadProps(&r, num_syms, &props)) return GraphErr::kCorruptData;
    GraphErr err = out->RestoreEdge(eid, src, dst, type_id, weight, ts, sup, std::move(props));
    if (err != GraphErr::kOk) return err;
  }

  if (num_edges > 0 && prev_eid + 1 != edge_slot_count) return GraphErr::kCorruptData;
  if (!r.AtEnd()) return GraphErr::kCorruptData;
  out->FinalizeRestore();
  return GraphErr::kOk;
}

std::vector<std::string_view> SplitIntoChunks(std::string_view data, size_t max_chunk_bytes) {
  std::vector<std::string_view> chunks;
  if (max_chunk_bytes == 0) max_chunk_bytes = kDefaultAofChunkSize;
  if (data.empty()) {
    chunks.push_back(data);
    return chunks;
  }
  size_t off = 0;
  while (off < data.size()) {
    size_t len = std::min(max_chunk_bytes, data.size() - off);
    chunks.push_back(data.substr(off, len));
    off += len;
  }
  return chunks;
}

void ComputeCanonicalDigest(const Graph& g, uint8_t out_digest[16]) {
  DigestState st;
  const auto& nodes = g.Nodes();
  const auto& syms = g.Symbols();

  // Canonical node order: sorted by ext_id.
  std::vector<NodeId> sorted_nodes;
  sorted_nodes.reserve(nodes.size());
  for (NodeId i = 0; i < nodes.size(); ++i) {
    if (nodes[i].alive) sorted_nodes.push_back(i);
  }
  std::sort(sorted_nodes.begin(), sorted_nodes.end(),
            [&](NodeId a, NodeId b) { return nodes[a].ext_id < nodes[b].ext_id; });

  st.MixU64(sorted_nodes.size());
  for (NodeId nid : sorted_nodes) {
    const NodeRecord& nr = nodes[nid];
    st.MixString(nr.ext_id);

    std::vector<std::string_view> lbls;
    lbls.reserve(nr.labels.size());
    for (SymId lid : nr.labels) lbls.push_back(syms.Resolve(lid));
    std::sort(lbls.begin(), lbls.end());
    st.MixU64(lbls.size());
    for (auto l : lbls) st.MixString(l);

    std::vector<std::pair<std::string_view, const PropValue*>> props;
    props.reserve(nr.props.size());
    for (const auto& p : nr.props) props.emplace_back(syms.Resolve(p.key), &p.value);
    std::sort(props.begin(), props.end(), [](const auto& a, const auto& b) { return a.first < b.first; });
    st.MixU64(props.size());
    for (const auto& [k, pv] : props) {
      st.MixString(k);
      st.MixPropValue(*pv);
    }
  }

  // Canonical edge order: total order including superseded flag and per-edge props digest
  // so parallel edges with identical endpoints/timestamps still hash deterministically.
  struct EdgeSortItem {
    EdgeId eid;
    uint64_t props_h1;
    uint64_t props_h2;
  };
  std::vector<EdgeSortItem> sorted_edges;
  sorted_edges.reserve(g.EdgeCount());
  g.ForEachEdge([&](EdgeId i, const EdgeRecord& edge) {
    DigestState ps;
    std::vector<std::pair<std::string_view, const PropValue*>> props;
    props.reserve(edge.props.size());
    for (const auto& p : edge.props) props.emplace_back(syms.Resolve(p.key), &p.value);
    std::sort(props.begin(), props.end(), [](const auto& a, const auto& b) { return a.first < b.first; });
    ps.MixU64(props.size());
    for (const auto& [k, pv] : props) {
      ps.MixString(k);
      ps.MixPropValue(*pv);
    }
    sorted_edges.push_back(EdgeSortItem{i, ps.h1, ps.h2});
  });
  std::sort(sorted_edges.begin(), sorted_edges.end(), [&](const EdgeSortItem& sa, const EdgeSortItem& sb) {
    const EdgeRecord& ea = *g.GetEdge(sa.eid);
    const EdgeRecord& eb = *g.GetEdge(sb.eid);
    if (nodes[ea.src].ext_id != nodes[eb.src].ext_id) return nodes[ea.src].ext_id < nodes[eb.src].ext_id;
    if (nodes[ea.dst].ext_id != nodes[eb.dst].ext_id) return nodes[ea.dst].ext_id < nodes[eb.dst].ext_id;
    auto ta = syms.Resolve(ea.type_id);
    auto tb = syms.Resolve(eb.type_id);
    if (ta != tb) return ta < tb;
    if (ea.temporal.valid_from_ms != eb.temporal.valid_from_ms) {
      return ea.temporal.valid_from_ms < eb.temporal.valid_from_ms;
    }
    if (ea.temporal.valid_to_ms != eb.temporal.valid_to_ms) {
      return ea.temporal.valid_to_ms < eb.temporal.valid_to_ms;
    }
    if (ea.temporal.created_ms != eb.temporal.created_ms) return ea.temporal.created_ms < eb.temporal.created_ms;
    if (ea.weight != eb.weight) return ea.weight < eb.weight;
    bool sup_a = (ea.superseded_by != kInvalidEdgeId);
    bool sup_b = (eb.superseded_by != kInvalidEdgeId);
    if (sup_a != sup_b) return sup_a < sup_b;
    if (sa.props_h1 != sb.props_h1) return sa.props_h1 < sb.props_h1;
    return sa.props_h2 < sb.props_h2;
  });

  st.MixU64(sorted_edges.size());
  for (const auto& item : sorted_edges) {
    const EdgeRecord& er = *g.GetEdge(item.eid);
    st.MixString(nodes[er.src].ext_id);
    st.MixString(nodes[er.dst].ext_id);
    st.MixString(syms.Resolve(er.type_id));
    uint64_t wbits = 0;
    std::memcpy(&wbits, &er.weight, 8);
    st.MixU64(wbits);
    st.MixU64(static_cast<uint64_t>(er.temporal.valid_from_ms));
    st.MixU64(static_cast<uint64_t>(er.temporal.valid_to_ms));
    st.MixU64(static_cast<uint64_t>(er.temporal.created_ms));
    st.MixU64(er.superseded_by != kInvalidEdgeId ? 1ULL : 0ULL);
    st.MixU64(item.props_h1);
    st.MixU64(item.props_h2);
  }

  std::memcpy(out_digest, &st.h1, 8);
  std::memcpy(out_digest + 8, &st.h2, 8);
}

}  // namespace gemini_graph
