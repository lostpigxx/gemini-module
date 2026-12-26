#include "graph_store.h"

#include <algorithm>
#include <cmath>
#include <map>
#include <unordered_set>

namespace gemini_graph {

namespace {

bool IsValidWeight(double w) noexcept { return std::isfinite(w) && w >= 0.0; }

}  // namespace

Graph::Graph(Graph&& other) noexcept
    : symbols_(std::move(other.symbols_)),
      ext_to_id_(std::move(other.ext_to_id_)),
      nodes_(std::move(other.nodes_)),
      free_nodes_(std::move(other.free_nodes_)),
      edges_(std::move(other.edges_)),
      sparse_edges_(std::move(other.sparse_edges_)),
      free_edges_(std::move(other.free_edges_)),
      free_ranges_(std::move(other.free_ranges_)),
      label_index_(std::move(other.label_index_)),
      edge_type_counts_(std::move(other.edge_type_counts_)),
      node_count_(other.node_count_),
      edge_count_(other.edge_count_),
      active_edge_count_(other.active_edge_count_),
      expired_edge_count_(other.expired_edge_count_),
      non_unit_weight_edges_(other.non_unit_weight_edges_),
      ppr_cache_(std::exchange(other.ppr_cache_, nullptr)) {}

Graph& Graph::operator=(Graph&& other) noexcept {
  if (this != &other) {
    InvalidatePprCache();
    symbols_ = std::move(other.symbols_);
    ext_to_id_ = std::move(other.ext_to_id_);
    nodes_ = std::move(other.nodes_);
    free_nodes_ = std::move(other.free_nodes_);
    edges_ = std::move(other.edges_);
    sparse_edges_ = std::move(other.sparse_edges_);
    free_edges_ = std::move(other.free_edges_);
    free_ranges_ = std::move(other.free_ranges_);
    label_index_ = std::move(other.label_index_);
    edge_type_counts_ = std::move(other.edge_type_counts_);
    node_count_ = other.node_count_;
    edge_count_ = other.edge_count_;
    active_edge_count_ = other.active_edge_count_;
    expired_edge_count_ = other.expired_edge_count_;
    non_unit_weight_edges_ = other.non_unit_weight_edges_;
    ppr_cache_ = std::exchange(other.ppr_cache_, nullptr);
  }
  return *this;
}

void Graph::InstallPprCache(PprPullCsr* csr) const noexcept {
  if (ppr_cache_ == csr) return;
  InvalidatePprCache();
  ppr_cache_ = csr;
}

void Graph::InvalidatePprCache() const noexcept {
  if (ppr_cache_) {
    ppr_cache_->~PprPullCsr();
    RMFree(ppr_cache_);
    ppr_cache_ = nullptr;
  }
}

void Graph::AddLabelToIndex(SymId label, NodeId id) {
  auto& vec = label_index_[label];
  auto it = std::lower_bound(vec.begin(), vec.end(), id);
  if (it == vec.end() || *it != id) {
    vec.insert(it, id);
  }
}

void Graph::RemoveLabelFromIndex(SymId label, NodeId id) {
  auto map_it = label_index_.find(label);
  if (map_it == label_index_.end()) return;
  auto& vec = map_it->second;
  auto it = std::lower_bound(vec.begin(), vec.end(), id);
  if (it != vec.end() && *it == id) {
    vec.erase(it);
  }
  if (vec.empty()) {
    label_index_.erase(map_it);
  }
}

bool Graph::MergeProps(RmVector<PropEntry>* target,
                       const std::vector<std::pair<std::string_view, PropValue>>& incoming, bool replace_all) {
  // Apply each key's final value once, so a repeated key that ends up
  // unchanged does not invalidate WATCH. Keep interning in input order.
  bool changed = false;
  RmVector<PropEntry> replacement;
  auto& result = replace_all ? replacement : *target;
  auto same_value = [](const PropValue& a, const PropValue& b) {
    return a == b && (a.Type() != PropType::kDouble || std::signbit(a.AsDouble()) == std::signbit(b.AsDouble()));
  };
  auto apply = [&](SymId key_id, const PropValue& v) {
    auto it = std::lower_bound(result.begin(), result.end(), key_id,
                               [](const PropEntry& e, SymId id) { return e.key < id; });
    if (it != result.end() && it->key == key_id) {
      if (same_value(it->value, v)) return;
      it->value = v;
    } else {
      result.insert(it, PropEntry{key_id, v});
    }
    changed = true;
  };
  if (incoming.size() == 1 || replace_all || target->empty()) {
    for (const auto& [key, v] : incoming) apply(symbols_.Intern(key), v);
  } else {
    std::map<SymId, const PropValue*, std::less<SymId>,
             RmAllocator<std::pair<const SymId, const PropValue*>>> updates;
    for (const auto& [key, v] : incoming) updates[symbols_.Intern(key)] = &v;
    for (const auto& [id, v] : updates) apply(id, *v);
  }
  if (replace_all) {
    if (std::equal(target->begin(), target->end(), result.begin(), result.end(), [&](const auto& a, const auto& b) {
          return a.key == b.key && same_value(a.value, b.value);
        })) return false;
    target->swap(result);
    return true;
  }
  return changed;
}

bool Graph::MergeLazyProps(LazyPropVec* target,
                           const std::vector<std::pair<std::string_view, PropValue>>& incoming, bool replace_all) {
  if (incoming.empty()) {
    if (!replace_all || target->empty()) return false;
    target->Reset();
    return true;
  }
  bool changed = MergeProps(target->Ensure(), incoming, replace_all);
  target->CompactIfEmpty();
  return changed;
}

NodeId Graph::EnsureNode(std::string_view ext_id) {
  auto it = ext_to_id_.find(ext_id);
  if (it != ext_to_id_.end()) {
    return it->second;
  }
  NodeId id;
  if (!free_nodes_.empty()) {
    id = free_nodes_.back();
    free_nodes_.pop_back();
    nodes_[id] = NodeRecord{};
  } else {
    id = static_cast<NodeId>(nodes_.size());
    nodes_.emplace_back();
  }
  NodeRecord& nr = nodes_[id];
  nr.alive = true;
  nr.ext_id.assign(ext_id.data(), ext_id.size());
  ext_to_id_.emplace(nr.ext_id, id);
  ++node_count_;
  InvalidatePprCache();
  return id;
}

GraphErr Graph::SetNode(std::string_view ext_id, const NodeSetOptions& opts, bool* created_out, bool* modified_out) {
  if (modified_out) *modified_out = false;
  if (ext_id.empty()) return GraphErr::kInvalidArgument;
  if (opts.nx && opts.xx) return GraphErr::kInvalidArgument;
  for (std::string_view lbl : opts.labels) {
    if (lbl.empty()) return GraphErr::kInvalidArgument;
  }

  auto it = ext_to_id_.find(ext_id);
  bool exists = (it != ext_to_id_.end());
  if (opts.nx && exists) {
    if (created_out) *created_out = false;
    return GraphErr::kNodeAlreadyExists;
  }
  if (opts.xx && !exists) {
    if (created_out) *created_out = false;
    return GraphErr::kNodeNotFound;
  }

  bool changed = !exists;
  NodeId id = exists ? it->second : EnsureNode(ext_id);
  NodeRecord& nr = nodes_[id];

  for (std::string_view lbl : opts.labels) {
    SymId lid = symbols_.Intern(lbl);
    auto lit = std::lower_bound(nr.labels.begin(), nr.labels.end(), lid);
    if (lit == nr.labels.end() || *lit != lid) {
      nr.labels.insert(lit, lid);
      AddLabelToIndex(lid, id);
      changed = true;
    }
  }

  if (!opts.props.empty() || opts.replace_props) {
    changed |= MergeProps(&nr.props, opts.props, opts.replace_props);
  }

  if (created_out) *created_out = !exists;
  if (modified_out) *modified_out = changed;
  return GraphErr::kOk;
}

const NodeRecord* Graph::GetNode(std::string_view ext_id) const noexcept {
  NodeId id = FindNodeId(ext_id);
  if (id == kInvalidNodeId) return nullptr;
  return &nodes_[id];
}

NodeId Graph::FindNodeId(std::string_view ext_id) const noexcept {
  auto it = ext_to_id_.find(ext_id);
  if (it == ext_to_id_.end()) return kInvalidNodeId;
  return it->second;
}

bool Graph::NodeExists(std::string_view ext_id) const noexcept { return FindNodeId(ext_id) != kInvalidNodeId; }

void Graph::MarkAdjDeleted(RmVector<AdjEntry>* adj, uint32_t* dead_count, EdgeId edge_id) {
  for (auto& e : *adj) {
    if (e.edge_id == edge_id && !e.IsDeleted()) {
      e.flags |= kAdjFlagDeleted;
      ++(*dead_count);
      break;
    }
  }
  MaybeCompactAdj(adj, dead_count);
}

void Graph::UpdateAdjExpiredFlag(RmVector<AdjEntry>* adj, EdgeId edge_id, bool expired) {
  for (auto& e : *adj) {
    if (e.edge_id == edge_id && !e.IsDeleted()) {
      if (expired) {
        e.flags |= kAdjFlagExpired;
      } else {
        e.flags &= ~kAdjFlagExpired;
      }
      break;
    }
  }
}

void Graph::MaybeCompactAdj(RmVector<AdjEntry>* adj, uint32_t* dead_count) {
  if (*dead_count == 0 || adj->size() < 8) return;
  if (static_cast<size_t>(*dead_count) * 4 < adj->size()) return;
  size_t w = 0;
  for (size_t r = 0; r < adj->size(); ++r) {
    if (!(*adj)[r].IsDeleted()) {
      if (w != r) (*adj)[w] = (*adj)[r];
      ++w;
    }
  }
  adj->resize(w);
  *dead_count = 0;
}

void Graph::DecrementEdgeTypeCount(SymId type_id) {
  auto it = edge_type_counts_.find(type_id);
  if (it == edge_type_counts_.end()) return;
  if (it->second <= 1) {
    edge_type_counts_.erase(it);
  } else {
    --it->second;
  }
}

void Graph::PushFreeEdge(EdgeId eid) {
  free_edges_.push_back(eid);
  std::push_heap(free_edges_.begin(), free_edges_.end(), std::greater<EdgeId>{});
}

EdgeId Graph::PopFreeEdge() {
  std::pop_heap(free_edges_.begin(), free_edges_.end(), std::greater<EdgeId>{});
  EdgeId eid = free_edges_.back();
  free_edges_.pop_back();
  return eid;
}

void Graph::UnlinkSupersededLinks(EdgeId eid) noexcept {
  EdgeRecord& er = EdgeAt(eid);
  if (GetEdge(er.superseded_from)) {
    EdgeRecord& prev = EdgeAt(er.superseded_from);
    if (prev.alive && prev.superseded_by == eid) {
      prev.superseded_by = kInvalidEdgeId;
    }
  }
  if (GetEdge(er.superseded_by)) {
    EdgeRecord& next = EdgeAt(er.superseded_by);
    if (next.alive && next.superseded_from == eid) {
      next.superseded_from = kInvalidEdgeId;
    }
  }
  er.superseded_from = kInvalidEdgeId;
  er.superseded_by = kInvalidEdgeId;
}

bool Graph::DelNode(std::string_view ext_id) {
  auto it = ext_to_id_.find(ext_id);
  if (it == ext_to_id_.end()) return false;
  NodeId id = it->second;
  ext_to_id_.erase(it);

  NodeRecord& nr = nodes_[id];
  for (SymId lbl : nr.labels) {
    RemoveLabelFromIndex(lbl, id);
  }

  // Each neighbor list is scanned at most once per direction, including
  // when many parallel edges have the same endpoints.
  auto remove_incident = [&](const RmVector<AdjEntry>& entries, bool outgoing) {
    std::unordered_set<NodeId, std::hash<NodeId>, std::equal_to<NodeId>, RmAllocator<NodeId>> seen;
    for (const auto& e : entries) {
      if (e.IsDeleted() || (!outgoing && e.neighbor == id)) continue;  // Self-loops handled on the outgoing pass.
      if (e.neighbor != id && seen.insert(e.neighbor).second) {
        auto& neighbor = nodes_[e.neighbor];
        auto& adj = outgoing ? neighbor.in_edges : neighbor.out_edges;
        auto& dead = outgoing ? neighbor.in_dead : neighbor.out_dead;
        for (auto& other : adj) {
          if (other.neighbor == id && !other.IsDeleted()) {
            other.flags |= kAdjFlagDeleted;
            ++dead;
          }
        }
        MaybeCompactAdj(&adj, &dead);
      }
      EdgeRecord& er = EdgeAt(e.edge_id);
      if (er.temporal.IsCurrent()) {
        --active_edge_count_;
      } else {
        --expired_edge_count_;
      }
      if (er.weight != 1.0) --non_unit_weight_edges_;
      DecrementEdgeTypeCount(er.type_id);
      UnlinkSupersededLinks(e.edge_id);
      er.alive = false;
      er.props.Reset();
      PushFreeEdge(e.edge_id);
      --edge_count_;
    }
  };
  remove_incident(nr.out_edges, true);
  remove_incident(nr.in_edges, false);

  // A dead slot retains only the fixed record until its ID is reused.
  NodeRecord empty;
  std::swap(nr, empty);
  free_nodes_.push_back(id);
  --node_count_;
  InvalidatePprCache();
  return true;
}

void Graph::ScanNodes(std::string_view label_filter, uint64_t cursor, uint64_t count,
                      std::vector<std::string_view>* out_ext_ids, uint64_t* next_cursor) const {
  out_ext_ids->clear();
  *next_cursor = 0;
  if (count == 0) count = 100;

  if (!label_filter.empty()) {
    SymId lid = symbols_.Find(label_filter);
    if (lid == kInvalidSymId) return;
    auto it = label_index_.find(lid);
    if (it == label_index_.end()) return;
    const auto& vec = it->second;
    auto pos = std::lower_bound(vec.begin(), vec.end(), cursor);
    while (pos != vec.end() && out_ext_ids->size() < count) {
      out_ext_ids->push_back(nodes_[*pos].ext_id);
      ++pos;
    }
    if (pos != vec.end()) *next_cursor = static_cast<uint64_t>(*(pos - 1)) + 1;
    return;
  }

  uint64_t i = cursor;
  while (i < nodes_.size() && out_ext_ids->size() < count) {
    if (nodes_[static_cast<size_t>(i)].alive) {
      out_ext_ids->push_back(nodes_[static_cast<size_t>(i)].ext_id);
    }
    ++i;
  }
  *next_cursor = (i < nodes_.size()) ? i : 0;
}

GraphErr Graph::AddEdge(std::string_view src_ext, std::string_view dst_ext, std::string_view type,
                        const EdgeAddOptions& opts, EdgeId* edge_id_out) {
  if (src_ext.empty() || dst_ext.empty() || type.empty()) {
    return GraphErr::kInvalidArgument;
  }
  if (!IsValidWeight(opts.weight)) {
    return GraphErr::kInvalidWeight;
  }
  if (opts.temporal.valid_from_ms >= opts.temporal.valid_to_ms) {
    return GraphErr::kInvalidTemporalWindow;
  }

  NodeId src_id = FindNodeId(src_ext);
  NodeId dst_id = FindNodeId(dst_ext);
  if (!opts.autocreate) {
    if (src_id == kInvalidNodeId || dst_id == kInvalidNodeId) {
      return GraphErr::kNodeNotFound;
    }
  } else {
    if (src_id == kInvalidNodeId) src_id = EnsureNode(src_ext);
    if (dst_id == kInvalidNodeId) dst_id = EnsureNode(dst_ext);
  }

  SymId type_id = symbols_.Intern(type);
  EdgeId gap = free_ranges_.empty() ? kInvalidEdgeId : free_ranges_.back().first;
  EdgeId eid;
  if (!free_edges_.empty() && free_edges_.front() < gap) {
    eid = PopFreeEdge();
    EdgeAt(eid) = EdgeRecord{};
  } else {
    if (gap != kInvalidEdgeId) {
      eid = gap;
      auto& range = free_ranges_.back();
      if (++range.first == range.second) free_ranges_.pop_back();
    } else {
      eid = sparse_edges_.empty() ? static_cast<EdgeId>(edges_.size()) : sparse_edges_.rbegin()->first + 1;
    }
    // Once a sparse tail exists keep the dense prefix fixed, even when
    // the next slot is adjacent. Filling a hole must not resize the prefix.
    if (sparse_edges_.empty() && eid == edges_.size()) {
      edges_.emplace_back();
    } else {
      sparse_edges_.try_emplace(eid);
    }
  }

  EdgeRecord& er = EdgeAt(eid);
  er.alive = true;
  er.src = src_id;
  er.dst = dst_id;
  er.type_id = type_id;
  er.weight = opts.weight;
  er.temporal = opts.temporal;
  er.superseded_by = kInvalidEdgeId;
  if (!opts.props.empty()) {
    MergeLazyProps(&er.props, opts.props, false);
  }

  uint32_t flags = er.temporal.IsCurrent() ? 0u : kAdjFlagExpired;
  nodes_[src_id].out_edges.push_back(AdjEntry{dst_id, eid, type_id, flags});
  nodes_[dst_id].in_edges.push_back(AdjEntry{src_id, eid, type_id, flags});

  ++edge_count_;
  if (er.temporal.IsCurrent()) {
    ++active_edge_count_;
  } else {
    ++expired_edge_count_;
  }
  if (er.weight != 1.0) ++non_unit_weight_edges_;
  ++edge_type_counts_[type_id];
  InvalidatePprCache();

  if (edge_id_out) *edge_id_out = eid;
  return GraphErr::kOk;
}

const EdgeRecord* Graph::GetSparseEdge(EdgeId id) const noexcept {
  auto it = sparse_edges_.find(id);
  return it != sparse_edges_.end() && it->second.alive ? &it->second : nullptr;
}

GraphErr Graph::SetEdge(EdgeId id, const EdgeUpdateOptions& opts, bool* modified_out, bool replay) {
  if (modified_out) *modified_out = false;
  if (!GetEdge(id)) return GraphErr::kEdgeNotFound;
  EdgeRecord& er = EdgeAt(id);

  if (opts.weight.has_value() && !IsValidWeight(*opts.weight)) {
    return GraphErr::kInvalidWeight;
  }

  int64_t new_from = opts.valid_from_ms.value_or(er.temporal.valid_from_ms);
  int64_t new_to = opts.valid_to_ms.value_or(er.temporal.valid_to_ms);
  if (new_from >= new_to) {
    return GraphErr::kInvalidTemporalWindow;
  }

  const bool from_changed = new_from != er.temporal.valid_from_ms;
  const bool to_changed = new_to != er.temporal.valid_to_ms;
  // Pre-validation AOFs may contain overlapping histories. Preserve them
  // during replay and allow unrelated edits without reopening a boundary.
  if (!replay) {
    if (from_changed && er.superseded_from != kInvalidEdgeId &&
        new_from < EdgeAt(er.superseded_from).temporal.valid_to_ms) return GraphErr::kInvalidTemporalWindow;
    if (to_changed && er.superseded_by != kInvalidEdgeId &&
        new_to > EdgeAt(er.superseded_by).temporal.valid_from_ms) return GraphErr::kInvalidTemporalWindow;
  }
  bool changed = from_changed || to_changed;
  bool was_current = er.temporal.IsCurrent();
  er.temporal.valid_from_ms = new_from;
  er.temporal.valid_to_ms = new_to;
  bool is_current = er.temporal.IsCurrent();

  if (was_current != is_current) {
    if (is_current) {
      ++active_edge_count_;
      --expired_edge_count_;
    } else {
      --active_edge_count_;
      ++expired_edge_count_;
    }
    UpdateAdjExpiredFlag(&nodes_[er.src].out_edges, id, !is_current);
    UpdateAdjExpiredFlag(&nodes_[er.dst].in_edges, id, !is_current);
  }

  if (opts.weight.has_value()) {
    if (er.weight != 1.0) --non_unit_weight_edges_;
    changed |= er.weight != *opts.weight || std::signbit(er.weight) != std::signbit(*opts.weight);
    er.weight = *opts.weight;
    if (er.weight != 1.0) ++non_unit_weight_edges_;
  }
  InvalidatePprCache();
  if (!opts.props.empty() || opts.replace_props) {
    changed |= MergeLazyProps(&er.props, opts.props, opts.replace_props);
  }
  if (modified_out) *modified_out = changed;
  return GraphErr::kOk;
}

bool Graph::DelEdge(EdgeId id) {
  if (!GetEdge(id)) return false;
  EdgeRecord& er = EdgeAt(id);

  MarkAdjDeleted(&nodes_[er.src].out_edges, &nodes_[er.src].out_dead, id);
  MarkAdjDeleted(&nodes_[er.dst].in_edges, &nodes_[er.dst].in_dead, id);

  if (er.temporal.IsCurrent()) {
    --active_edge_count_;
  } else {
    --expired_edge_count_;
  }
  if (er.weight != 1.0) --non_unit_weight_edges_;
  DecrementEdgeTypeCount(er.type_id);
  UnlinkSupersededLinks(id);

  er.alive = false;
  er.props.Reset();
  PushFreeEdge(id);
  --edge_count_;
  InvalidatePprCache();
  return true;
}

GraphErr Graph::ExpireEdge(EdgeId id, int64_t at_ts_ms, bool* modified_out, bool replay) {
  if (modified_out) *modified_out = false;
  if (!GetEdge(id)) return GraphErr::kEdgeNotFound;
  if (at_ts_ms == kTimePosInf) return GraphErr::kInvalidTemporalWindow;
  EdgeUpdateOptions opts;
  opts.valid_to_ms = at_ts_ms;
  return SetEdge(id, opts, modified_out, replay);
}

GraphErr Graph::SupersedeEdge(EdgeId old_id, std::string_view new_src_ext, std::string_view new_dst_ext,
                              std::string_view new_type, int64_t at_ts_ms, const EdgeAddOptions& opts,
                              EdgeId* new_edge_id_out) {
  if (!GetEdge(old_id)) {
    return GraphErr::kEdgeNotFound;
  }
  const auto& old = EdgeAt(old_id);
  if (!old.temporal.IsCurrent() || old.superseded_by != kInvalidEdgeId) {
    return GraphErr::kEdgeNotCurrent;
  }
  if (new_src_ext.empty() || new_dst_ext.empty() || new_type.empty()) {
    return GraphErr::kInvalidArgument;
  }
  if (!IsValidWeight(opts.weight)) {
    return GraphErr::kInvalidWeight;
  }
  if (at_ts_ms == kTimePosInf || at_ts_ms <= EdgeAt(old_id).temporal.valid_from_ms) {
    return GraphErr::kInvalidTemporalWindow;
  }
  if (!opts.autocreate) {
    if (FindNodeId(new_src_ext) == kInvalidNodeId || FindNodeId(new_dst_ext) == kInvalidNodeId) {
      return GraphErr::kNodeNotFound;
    }
  }

  EdgeAddOptions new_opts = opts;
  new_opts.temporal.valid_from_ms = at_ts_ms;
  new_opts.temporal.valid_to_ms = kTimePosInf;

  EdgeId new_id = kInvalidEdgeId;
  GraphErr err = AddEdge(new_src_ext, new_dst_ext, new_type, new_opts, &new_id);
  if (err != GraphErr::kOk) return err;

  // Expire old edge and link superseded_by / superseded_from.
  EdgeRecord& old_er = EdgeAt(old_id);
  old_er.temporal.valid_to_ms = at_ts_ms;
  old_er.superseded_by = new_id;
  EdgeAt(new_id).superseded_from = old_id;
  --active_edge_count_;
  ++expired_edge_count_;
  UpdateAdjExpiredFlag(&nodes_[old_er.src].out_edges, old_id, true);
  UpdateAdjExpiredFlag(&nodes_[old_er.dst].in_edges, old_id, true);
  InvalidatePprCache();

  if (new_edge_id_out) *new_edge_id_out = new_id;
  return GraphErr::kOk;
}

uint64_t Graph::Degree(NodeId id, Direction dir, const std::vector<SymId>& type_filter,
                       const TimeFilter& tf) const noexcept {
  if (id >= nodes_.size() || !nodes_[id].alive) return 0;
  const NodeRecord& nr = nodes_[id];
  uint64_t deg = 0;
  if (dir == Direction::kOut || dir == Direction::kBoth) {
    for (const auto& e : nr.out_edges) {
      if (EdgeMatchesFilter(e, type_filter, tf)) ++deg;
    }
  }
  if (dir == Direction::kIn || dir == Direction::kBoth) {
    for (const auto& e : nr.in_edges) {
      if (EdgeMatchesFilter(e, type_filter, tf)) ++deg;
    }
  }
  return deg;
}

void Graph::Clear() noexcept {
  symbols_.Clear();
  ext_to_id_.clear();
  nodes_.clear();
  free_nodes_.clear();
  edges_.clear();
  sparse_edges_.clear();
  free_ranges_.clear();
  free_edges_.clear();
  label_index_.clear();
  edge_type_counts_.clear();
  node_count_ = 0;
  edge_count_ = 0;
  active_edge_count_ = 0;
  expired_edge_count_ = 0;
  non_unit_weight_edges_ = 0;
  InvalidatePprCache();
}

void Graph::RestoreBegin(uint32_t num_symbols, uint32_t num_nodes) {
  Clear();
  // Header counts are hints, not proof that those records are present.
  symbols_.Reserve(std::min(num_symbols, 4096u));
  nodes_.reserve(std::min(num_nodes, 4096u));
  ext_to_id_.reserve(std::min(num_nodes, 4096u));
}

GraphErr Graph::RestoreNode(std::string_view ext_id, const RmVector<SymId>& labels, RmVector<PropEntry> props,
                            NodeId* out_id) {
  if (ext_id.empty() || ext_to_id_.find(ext_id) != ext_to_id_.end()) {
    return GraphErr::kCorruptData;
  }
  NodeId id = static_cast<NodeId>(nodes_.size());
  nodes_.emplace_back();
  NodeRecord& nr = nodes_[id];
  nr.alive = true;
  nr.ext_id.assign(ext_id.data(), ext_id.size());
  nr.labels = labels;
  nr.props = std::move(props);
  ext_to_id_.emplace(nr.ext_id, id);
  for (SymId lid : nr.labels) {
    AddLabelToIndex(lid, id);
  }
  ++node_count_;
  if (out_id) *out_id = id;
  return GraphErr::kOk;
}

GraphErr Graph::RestoreEdge(EdgeId edge_id, NodeId src, NodeId dst, SymId type_id, double weight,
                            const TemporalSpan& temporal, EdgeId superseded_by, RmVector<PropEntry> props) {
  if (edge_id == kInvalidEdgeId || edge_id < edges_.size() ||
      (!sparse_edges_.empty() && edge_id <= sparse_edges_.rbegin()->first)) {
    return GraphErr::kCorruptData;
  }
  if (src >= nodes_.size() || dst >= nodes_.size() || !nodes_[src].alive || !nodes_[dst].alive) {
    return GraphErr::kCorruptData;
  }
  if (!IsValidWeight(weight) || temporal.valid_from_ms >= temporal.valid_to_ms) {
    return GraphErr::kCorruptData;
  }
  EdgeId next_id = sparse_edges_.empty() ? static_cast<EdgeId>(edges_.size()) : sparse_edges_.rbegin()->first + 1;
  if (edge_id > next_id) free_ranges_.emplace_back(next_id, edge_id);
  EdgeRecord& er = edge_id == edges_.size() ? edges_.emplace_back() : sparse_edges_.try_emplace(edge_id).first->second;
  er.alive = true;
  er.src = src;
  er.dst = dst;
  er.type_id = type_id;
  er.weight = weight;
  er.temporal = temporal;
  er.superseded_by = superseded_by;
  er.props.Assign(std::move(props));

  uint32_t flags = er.temporal.IsCurrent() ? 0u : kAdjFlagExpired;
  nodes_[src].out_edges.push_back(AdjEntry{dst, edge_id, type_id, flags});
  nodes_[dst].in_edges.push_back(AdjEntry{src, edge_id, type_id, flags});

  ++edge_count_;
  if (er.temporal.IsCurrent()) {
    ++active_edge_count_;
  } else {
    ++expired_edge_count_;
  }
  if (er.weight != 1.0) ++non_unit_weight_edges_;
  ++edge_type_counts_[type_id];
  return GraphErr::kOk;
}

GraphErr Graph::FinalizeRestore() noexcept {
  free_edges_.clear();
  std::reverse(free_ranges_.begin(), free_ranges_.end());
  bool valid = true;
  ForEachEdge([&](EdgeId eid, const EdgeRecord& edge) {
    EdgeId sup = edge.superseded_by;
    if (sup == kInvalidEdgeId) return;
    auto* next = GetEdge(sup);
    if (!next || sup == eid || next->superseded_from != kInvalidEdgeId) {
      valid = false;
      return;
    }
    EdgeAt(sup).superseded_from = eid;
  });
  if (!valid) return GraphErr::kCorruptData;

  // With at most one predecessor per edge, cycles have no reachable head.
  uint64_t reached = 0;
  ForEachEdge([&](EdgeId, const EdgeRecord& edge) {
    if (edge.superseded_from != kInvalidEdgeId) return;
    for (auto* e = &edge; e; e = GetEdge(e->superseded_by)) {
      ++reached;
      if (e->superseded_by == kInvalidEdgeId) break;
    }
  });
  return reached == edge_count_ ? GraphErr::kOk : GraphErr::kCorruptData;
}

size_t Graph::MemoryUsage() const noexcept {
  size_t total = sizeof(*this);
  total += symbols_.MemoryUsage() - sizeof(symbols_);
  for (const auto& entry : ext_to_id_) total += entry.first.HeapBytes();
  total += ext_to_id_.HeapBytes();
  total += nodes_.HeapBytes();
  total += free_nodes_.HeapBytes();
  for (const auto& nr : nodes_) {
    if (!nr.alive) continue;
    total += nr.ext_id.HeapBytes();
    total += nr.labels.HeapBytes();
    total += nr.props.HeapBytes();
    for (const auto& p : nr.props) total += p.value.HeapBytes();
    total += nr.out_edges.HeapBytes();
    total += nr.in_edges.HeapBytes();
  }
  total += edges_.HeapBytes();
  total += free_edges_.HeapBytes();
  total += free_ranges_.HeapBytes();
  total += sparse_edges_.HeapBytes();
  ForEachEdge([&](EdgeId, const EdgeRecord& er) {
    total += er.props.HeapBytes();
  });
  total += label_index_.HeapBytes();
  for (const auto& [k, v] : label_index_) {
    (void)k;
    total += v.HeapBytes();
  }
  total += edge_type_counts_.HeapBytes();
  if (ppr_cache_) total += ppr_cache_->MemoryUsage();
  return total;
}

bool Graph::DefragStep(DefragAllocFn fn, DefragShouldStopFn should_stop, void* ctx, uint64_t* cursor) noexcept {
  if (!fn) return true;
  constexpr uint64_t kPhaseShift = 56;
  constexpr uint64_t kIndexMask = (1ULL << kPhaseShift) - 1;
  constexpr size_t kCheckInterval = 256;

  uint64_t cur = cursor ? *cursor : 0;
  uint64_t phase = cur >> kPhaseShift;
  size_t idx = static_cast<size_t>(cur & kIndexMask);

  if (phase == 0) {
    symbols_.Defrag(fn, ctx);
    free_nodes_.Defrag(fn, ctx);
    free_edges_.Defrag(fn, ctx);
    free_ranges_.Defrag(fn, ctx);
    label_index_.Defrag(fn, ctx);
    edge_type_counts_.Defrag(fn, ctx);
    sparse_edges_.Defrag(fn, ctx);
    if (ppr_cache_) {
      ppr_cache_->Defrag(fn, ctx);
      void* moved = fn(ctx, ppr_cache_);
      if (moved) ppr_cache_ = static_cast<PprPullCsr*>(moved);
    }
    phase = 1;
    idx = 0;
    if (should_stop && should_stop(ctx)) {
      if (cursor) *cursor = (phase << kPhaseShift) | static_cast<uint64_t>(idx);
      return false;
    }
  }

  if (phase == 1) {
    if (!ext_to_id_.DefragStep(fn, should_stop, ctx, &idx, kCheckInterval)) {
      if (cursor) *cursor = (phase << kPhaseShift) | static_cast<uint64_t>(idx);
      return false;
    }
    phase = 2;
    idx = 0;
  }

  if (phase == 2) {
    size_t work = 0;
    for (; idx < nodes_.size(); ++idx) {
      nodes_[idx].Defrag(fn, ctx);
      if (++work >= kCheckInterval) {
        work = 0;
        if (should_stop && should_stop(ctx)) {
          if (cursor) *cursor = (phase << kPhaseShift) | static_cast<uint64_t>(idx + 1);
          return false;
        }
      }
    }
    nodes_.DefragBuffer(fn, ctx);
    phase = 3;
    idx = 0;
  }

  if (phase == 3) {
    size_t work = 0;
    for (; idx < edges_.size(); ++idx) {
      edges_[idx].Defrag(fn, ctx);
      if (++work >= kCheckInterval) {
        work = 0;
        if (should_stop && should_stop(ctx)) {
          if (cursor) *cursor = (phase << kPhaseShift) | static_cast<uint64_t>(idx + 1);
          return false;
        }
      }
    }
    edges_.DefragBuffer(fn, ctx);
  }

  if (cursor) *cursor = 0;
  return true;
}

void Graph::Defrag(DefragAllocFn fn, void* ctx) noexcept {
  uint64_t cursor = 0;
  DefragStep(fn, nullptr, ctx, &cursor);
}

GraphStats Graph::GetStats() const noexcept {
  GraphStats s;
  s.node_count = node_count_;
  s.edge_count = edge_count_;
  s.active_edge_count = active_edge_count_;
  s.expired_edge_count = expired_edge_count_;
  s.label_count = label_index_.size();
  s.edge_type_count = edge_type_counts_.size();
  s.symbol_count = symbols_.Size();
  s.memory_bytes = MemoryUsage();

  uint64_t total_adj = 0;
  uint64_t dead_adj = 0;
  for (const auto& nr : nodes_) {
    if (!nr.alive) continue;
    total_adj += nr.out_edges.size() + nr.in_edges.size();
    dead_adj += nr.out_dead + nr.in_dead;
  }
  s.dead_adj_ratio = total_adj > 0 ? static_cast<double>(dead_adj) / static_cast<double>(total_adj) : 0.0;
  return s;
}

RmVector<SymId> Graph::LiveSymbolMap(uint32_t& live_count) const {
  RmVector<SymId> map(symbols_.Size(), kInvalidSymId);
  for (const auto& node : nodes_) {
    if (!node.alive) continue;
    for (auto id : node.labels) map[id] = 0;
    for (const auto& prop : node.props) map[prop.key] = 0;
  }
  ForEachEdge([&](EdgeId, const EdgeRecord& edge) {
    map[edge.type_id] = 0;
    for (const auto& prop : edge.props) map[prop.key] = 0;
  });
  live_count = 0;
  for (auto& id : map) {
    if (id != kInvalidSymId) id = live_count++;
  }
  return map;
}

Graph* Graph::Clone() const {
  void* raw = RMAlloc(sizeof(Graph));
  if (!raw) std::abort();
  auto* copy = new (raw) Graph();

  uint32_t live_count;
  const auto map = LiveSymbolMap(live_count);
  auto remap_props = [&](RmVector<PropEntry> props) {
    for (auto& prop : props) prop.key = map[prop.key];
    return props;
  };
  copy->RestoreBegin(live_count, static_cast<uint32_t>(node_count_));
  for (uint32_t i = 0; i < symbols_.Size(); ++i) {
    if (map[i] != kInvalidSymId) copy->symbols_.Intern(symbols_.Resolve(i));
  }
  std::vector<NodeId> node_remap(nodes_.size(), kInvalidNodeId);
  for (NodeId i = 0; i < nodes_.size(); ++i) {
    if (!nodes_[i].alive) continue;
    NodeId new_nid = kInvalidNodeId;
    auto labels = nodes_[i].labels;
    for (auto& id : labels) id = map[id];
    copy->RestoreNode(nodes_[i].ext_id, labels, remap_props(nodes_[i].props), &new_nid);
    node_remap[i] = new_nid;
  }
  ForEachEdge([&](EdgeId i, const EdgeRecord& er) {
    copy->RestoreEdge(i, node_remap[er.src], node_remap[er.dst], map[er.type_id], er.weight, er.temporal,
                      er.superseded_by, remap_props(er.props.View()));
  });
  copy->FinalizeRestore();
  return copy;
}

}  // namespace gemini_graph
