#include "graph_codec.h"

#include <algorithm>
#include <cstring>
#include <vector>

#include "gemini_binary.h"

namespace gemini_graph {

namespace {

void AppendProps(gemini::BinWriter* w, const RmVector<PropEntry>& props, const RmVector<SymId>& remap) {
  w->WriteU32(static_cast<uint32_t>(props.size()));
  for (const auto& p : props) {
    w->WriteU32(remap[p.key]);
    w->WriteU8(static_cast<uint8_t>(p.value.Type()));
    switch (p.value.Type()) {
      case PropType::kNull:
        break;
      case PropType::kBool:
        w->WriteU8(p.value.AsBool() ? 1 : 0);
        break;
      case PropType::kInt64:
        w->WriteI64(p.value.AsInt64());
        break;
      case PropType::kDouble:
        w->WriteDouble(p.value.AsDouble());
        break;
      case PropType::kString:
        w->WriteBytes(p.value.AsString());
        break;
    }
  }
}

bool ReadProps(gemini::BinReader* r, uint32_t max_sym, RmVector<PropEntry>* out) {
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
  uint32_t live_symbols = 0;
  const auto symbols = g.LiveSymbolMap(live_symbols);
  uint32_t alive_nodes = 0;
  for (NodeId i = 0; i < nodes.size(); ++i) {
    if (nodes[i].alive) node_remap[i] = alive_nodes++;
  }
  uint32_t alive_edges = static_cast<uint32_t>(g.EdgeCount());
  uint32_t edge_slot_count = 0;
  g.ForEachEdge([&](EdgeId id, const EdgeRecord&) { edge_slot_count = id + 1; });

  gemini::BinWriter w(out);
  w.WriteU32(kGraphCodecMagic);
  w.WriteU32(kGraphCodecVersion);
  w.WriteU32(live_symbols);
  w.WriteU32(alive_nodes);
  w.WriteU32(alive_edges);
  w.WriteU32(edge_slot_count);

  // Symbol table
  for (uint32_t i = 0; i < syms.Size(); ++i) {
    if (symbols[i] != kInvalidSymId) w.WriteBytes(syms.Resolve(i));
  }

  // Active nodes
  for (NodeId i = 0; i < nodes.size(); ++i) {
    if (!nodes[i].alive) continue;
    const NodeRecord& nr = nodes[i];
    w.WriteBytes(nr.ext_id);
    w.WriteU32(static_cast<uint32_t>(nr.labels.size()));
    for (SymId lid : nr.labels) {
      w.WriteU32(symbols[lid]);
    }
    AppendProps(&w, nr.props, symbols);
  }

  // Active edges (original EdgeId preserved)
  g.ForEachEdge([&](EdgeId i, const EdgeRecord& er) {
    w.WriteU32(i);
    w.WriteU32(node_remap[er.src]);
    w.WriteU32(node_remap[er.dst]);
    w.WriteU32(symbols[er.type_id]);
    w.WriteDouble(er.weight);
    w.WriteI64(er.temporal.valid_from_ms);
    w.WriteI64(er.temporal.valid_to_ms);
    w.WriteI64(er.temporal.created_ms);
    EdgeId sup = er.superseded_by;
    if (sup != kInvalidEdgeId && !g.GetEdge(sup)) {
      sup = kInvalidEdgeId;
    }
    w.WriteU32(sup);
    AppendProps(&w, er.props.View(), symbols);
  });
}

namespace {

struct GraphCodecHeader {
  uint32_t num_syms = 0;
  uint32_t num_nodes = 0;
  uint32_t num_edges = 0;
  uint32_t edge_slot_count = 0;
};

// Reads and validates the codec header, minimum payload size bounds, and edge slot extent.
// Does not touch the target Graph; returns false on truncated or malformed header.
bool ReadGraphHeader(gemini::BinReader* r, GraphCodecHeader* hdr) {
  uint32_t magic = 0;
  uint32_t version = 0;
  if (!r->ReadU32(&magic) || !r->ReadU32(&version) || !r->ReadU32(&hdr->num_syms) || !r->ReadU32(&hdr->num_nodes) ||
      !r->ReadU32(&hdr->num_edges) || !r->ReadU32(&hdr->edge_slot_count)) {
    return false;
  }
  if (magic != kGraphCodecMagic || version != kGraphCodecVersion) {
    return false;
  }
  // Bound counts against remaining payload size before reserve() to prevent OOM abort.
  // Min bytes: symbol >= 4B, node >= 12B (ext_len+lbl_cnt+prop_cnt), edge >= 56B (eid+src+dst+type+w+3*ts+sup+prop_cnt).
  if (4ULL * hdr->num_syms + 12ULL * hdr->num_nodes + 56ULL * hdr->num_edges > r->Remaining()) {
    return false;
  }
  // RestoreEdge stores gaps sparsely. Validate the logical extent against
  // the ordered records below, independent of the ratio of dead to live IDs.
  if (hdr->edge_slot_count < hdr->num_edges || (hdr->num_edges == 0 && hdr->edge_slot_count != 0)) {
    return false;
  }
  return true;
}

// Interns `num_syms` unique symbols into `out`; rejects duplicate symbols that shrink the table.
bool DecodeGraphSymbols(gemini::BinReader* r, uint32_t num_syms, Graph* out) {
  for (uint32_t i = 0; i < num_syms; ++i) {
    std::string_view s;
    if (!r->ReadBytes(&s)) return false;
    out->Symbols().Intern(s);
  }
  return out->Symbols().Size() == num_syms;
}

// Decodes `num_nodes` node records (ext_id, strictly ascending unique labels, properties) into `out`.
GraphErr DecodeGraphNodes(gemini::BinReader* r, uint32_t num_syms, uint32_t num_nodes, Graph* out) {
  for (uint32_t i = 0; i < num_nodes; ++i) {
    std::string_view ext_id;
    uint32_t label_cnt = 0;
    if (!r->ReadBytes(&ext_id) || !r->ReadU32(&label_cnt)) return GraphErr::kCorruptData;
    if (label_cnt > r->Remaining() / 4) return GraphErr::kCorruptData;
    RmVector<SymId> labels;
    labels.reserve(std::min(label_cnt, 256u));
    SymId prev_lid = 0;
    for (uint32_t j = 0; j < label_cnt; ++j) {
      SymId lid = kInvalidSymId;
      if (!r->ReadU32(&lid) || lid >= num_syms) return GraphErr::kCorruptData;
      if (j > 0 && lid <= prev_lid) return GraphErr::kCorruptData;  // Enforce sorted unique labels.
      prev_lid = lid;
      labels.push_back(lid);
    }
    RmVector<PropEntry> props;
    if (!ReadProps(r, num_syms, &props)) return GraphErr::kCorruptData;
    GraphErr err = out->RestoreNode(ext_id, labels, std::move(props));
    if (err != GraphErr::kOk) return err;
  }
  return GraphErr::kOk;
}

// Decodes `hdr.num_edges` edge records with strictly ascending unique EdgeIds and validates
// that the final EdgeId matches `hdr.edge_slot_count - 1`.
GraphErr DecodeGraphEdges(gemini::BinReader* r, const GraphCodecHeader& hdr, Graph* out) {
  EdgeId prev_eid = 0;
  for (uint32_t i = 0; i < hdr.num_edges; ++i) {
    EdgeId eid = kInvalidEdgeId;
    NodeId src = kInvalidNodeId;
    NodeId dst = kInvalidNodeId;
    SymId type_id = kInvalidSymId;
    double weight = 1.0;
    TemporalSpan ts;
    EdgeId sup = kInvalidEdgeId;
    if (!r->ReadU32(&eid) || !r->ReadU32(&src) || !r->ReadU32(&dst) || !r->ReadU32(&type_id) ||
        !r->ReadDouble(&weight) || !r->ReadI64(&ts.valid_from_ms) || !r->ReadI64(&ts.valid_to_ms) ||
        !r->ReadI64(&ts.created_ms) || !r->ReadU32(&sup)) {
      return GraphErr::kCorruptData;
    }
    if (eid >= hdr.edge_slot_count) return GraphErr::kCorruptData;
    if (i > 0 && eid <= prev_eid) return GraphErr::kCorruptData;  // Enforce strictly ascending unique EdgeIds.
    prev_eid = eid;
    if (type_id >= hdr.num_syms) return GraphErr::kCorruptData;
    if (sup != kInvalidEdgeId && (sup >= hdr.edge_slot_count || sup == eid)) return GraphErr::kCorruptData;
    RmVector<PropEntry> props;
    if (!ReadProps(r, hdr.num_syms, &props)) return GraphErr::kCorruptData;
    GraphErr err = out->RestoreEdge(eid, src, dst, type_id, weight, ts, sup, std::move(props));
    if (err != GraphErr::kOk) return err;
  }
  if (hdr.num_edges > 0 && prev_eid + 1 != hdr.edge_slot_count) return GraphErr::kCorruptData;
  return GraphErr::kOk;
}

}  // namespace

GraphErr DecodeGraph(std::string_view data, Graph* out) {
  gemini::BinReader r(data);
  GraphCodecHeader hdr;
  if (!ReadGraphHeader(&r, &hdr)) return GraphErr::kCorruptData;

  out->RestoreBegin(hdr.num_syms, hdr.num_nodes);
  if (!DecodeGraphSymbols(&r, hdr.num_syms, out)) return GraphErr::kCorruptData;
  if (GraphErr err = DecodeGraphNodes(&r, hdr.num_syms, hdr.num_nodes, out); err != GraphErr::kOk) return err;
  if (GraphErr err = DecodeGraphEdges(&r, hdr, out); err != GraphErr::kOk) return err;
  if (!r.AtEnd()) return GraphErr::kCorruptData;
  return out->FinalizeRestore();
}

std::vector<std::string_view> SplitIntoChunks(std::string_view data, size_t max_chunk_bytes) {
  return gemini::SplitIntoChunkViews(data, max_chunk_bytes ? max_chunk_bytes : kDefaultAofChunkSize);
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

  // Supersede links form disjoint directed chains. Hash each complete
  // chain in order and sort the chain digests, so changing a successor
  // changes the digest without depending on numeric edge or node IDs.
  std::vector<std::pair<uint64_t, uint64_t>> chains;
  g.ForEachEdge([&](EdgeId, const EdgeRecord& first) {
    if (first.superseded_from != kInvalidEdgeId) return;
    DigestState chain;
    for (auto* e = &first; e; e = g.GetEdge(e->superseded_by)) {
      chain.MixString(nodes[e->src].ext_id);
      chain.MixString(nodes[e->dst].ext_id);
      chain.MixString(syms.Resolve(e->type_id));
      chain.MixBytes(&e->weight, sizeof(e->weight));
      chain.MixU64(static_cast<uint64_t>(e->temporal.valid_from_ms));
      chain.MixU64(static_cast<uint64_t>(e->temporal.valid_to_ms));
      chain.MixU64(static_cast<uint64_t>(e->temporal.created_ms));
      std::vector<std::pair<std::string_view, const PropValue*>> props;
      props.reserve(e->props.size());
      for (const auto& p : e->props) props.emplace_back(syms.Resolve(p.key), &p.value);
      std::sort(props.begin(), props.end(), [](const auto& a, const auto& b) { return a.first < b.first; });
      chain.MixU64(props.size());
      for (const auto& [k, pv] : props) {
        chain.MixString(k);
        chain.MixPropValue(*pv);
      }
      if (e->superseded_by == kInvalidEdgeId) break;
    }
    chains.emplace_back(chain.h1, chain.h2);
  });

  std::sort(chains.begin(), chains.end());
  st.MixU64(chains.size());
  for (const auto& [h1, h2] : chains) {
    st.MixU64(h1);
    st.MixU64(h2);
  }

  std::memcpy(out_digest, &st.h1, 8);
  std::memcpy(out_digest + 8, &st.h2, 8);
}

}  // namespace gemini_graph
