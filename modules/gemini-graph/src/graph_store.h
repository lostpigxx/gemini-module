#pragma once

#include <cstdint>
#include <optional>
#include <string_view>
#include <utility>
#include <vector>

#include "graph_symbol.h"
#include "graph_types.h"
#include "gemini_alloc.h"

namespace gemini_graph {

struct NodeRecord {
  bool alive = false;
  RmString ext_id;
  RmVector<SymId> labels;       // Sorted, deduplicated
  RmVector<PropEntry> props;    // Sorted by key SymId
  RmVector<AdjEntry> out_edges;
  RmVector<AdjEntry> in_edges;
  uint32_t out_dead = 0;
  uint32_t in_dead = 0;

  void Defrag(DefragAllocFn fn, void* ctx) noexcept {
    ext_id.Defrag(fn, ctx);
    labels.Defrag(fn, ctx);
    props.Defrag(fn, ctx);
    out_edges.Defrag(fn, ctx);
    in_edges.Defrag(fn, ctx);
  }
};

class LazyPropVec {
 public:
  LazyPropVec() = default;
  ~LazyPropVec() noexcept { Reset(); }

  LazyPropVec(const LazyPropVec& other) {
    if (other.ptr_ && !other.ptr_->empty()) {
      *Ensure() = *other.ptr_;
    }
  }
  LazyPropVec& operator=(const LazyPropVec& other) {
    if (this == &other) return *this;
    if (!other.ptr_ || other.ptr_->empty()) {
      Reset();
    } else {
      *Ensure() = *other.ptr_;
    }
    return *this;
  }
  LazyPropVec(LazyPropVec&& other) noexcept : ptr_(std::exchange(other.ptr_, nullptr)) {}
  LazyPropVec& operator=(LazyPropVec&& other) noexcept {
    if (this != &other) {
      Reset();
      ptr_ = std::exchange(other.ptr_, nullptr);
    }
    return *this;
  }

  bool empty() const noexcept { return !ptr_ || ptr_->empty(); }
  size_t size() const noexcept { return ptr_ ? ptr_->size() : 0; }
  const PropEntry* begin() const noexcept { return ptr_ ? ptr_->data() : nullptr; }
  const PropEntry* end() const noexcept { return ptr_ ? ptr_->data() + ptr_->size() : nullptr; }

  const RmVector<PropEntry>& View() const noexcept {
    static const RmVector<PropEntry> kEmpty;
    return ptr_ ? *ptr_ : kEmpty;
  }

  RmVector<PropEntry>* Ensure() {
    if (!ptr_) {
      void* raw = RMAlloc(sizeof(RmVector<PropEntry>));
      if (!raw) std::abort();
      ptr_ = new (raw) RmVector<PropEntry>();
    }
    return ptr_;
  }

  void Assign(RmVector<PropEntry>&& v) {
    if (v.empty()) {
      Reset();
    } else {
      *Ensure() = std::move(v);
    }
  }

  void Reset() noexcept {
    if (ptr_) {
      ptr_->~RmVector<PropEntry>();
      RMFree(ptr_);
      ptr_ = nullptr;
    }
  }

  void CompactIfEmpty() noexcept {
    if (ptr_ && ptr_->empty()) Reset();
  }

  size_t HeapBytes() const noexcept {
    if (!ptr_) return 0;
    size_t bytes = sizeof(RmVector<PropEntry>) + ptr_->HeapBytes();
    for (const auto& p : *ptr_) bytes += p.value.HeapBytes();
    return bytes;
  }

  void Defrag(DefragAllocFn fn, void* ctx) noexcept {
    if (!ptr_) return;
    ptr_->Defrag(fn, ctx);
    void* moved = fn(ctx, ptr_);
    if (moved) ptr_ = static_cast<RmVector<PropEntry>*>(moved);
  }

 private:
  RmVector<PropEntry>* ptr_ = nullptr;
};

struct EdgeRecord {
  bool alive = false;
  NodeId src = kInvalidNodeId;
  NodeId dst = kInvalidNodeId;
  SymId type_id = kInvalidSymId;
  double weight = 1.0;
  TemporalSpan temporal;
  EdgeId superseded_by = kInvalidEdgeId;
  EdgeId superseded_from = kInvalidEdgeId;
  LazyPropVec props;  // Sorted by key SymId; lazily allocated only when non-empty.

  void Defrag(DefragAllocFn fn, void* ctx) noexcept { props.Defrag(fn, ctx); }
};
static_assert(sizeof(EdgeRecord) == 64, "EdgeRecord must fit in a single 64-byte cache line");

struct NodeSetOptions {
  std::vector<std::string_view> labels;
  std::vector<std::pair<std::string_view, PropValue>> props;
  bool nx = false;
  bool xx = false;
  bool replace_props = false;
};

struct EdgeAddOptions {
  double weight = 1.0;
  TemporalSpan temporal;
  std::vector<std::pair<std::string_view, PropValue>> props;
  bool autocreate = false;
};

struct EdgeUpdateOptions {
  std::optional<double> weight;
  std::optional<int64_t> valid_from_ms;
  std::optional<int64_t> valid_to_ms;
  std::vector<std::pair<std::string_view, PropValue>> props;
  bool replace_props = false;
};

struct PprPullCsr {
  Direction dir = Direction::kOut;
  TimeFilter time_filter = TimeFilter::Current();
  RmVector<SymId> type_filter;  // Sorted, deduplicated
  bool unit = false;
  size_t num_nodes = 0;
  RmVector<uint32_t> pull_offsets;  // size = num_nodes + 1
  RmVector<NodeId> pull_src;
  RmVector<double> pull_w;          // populated when !unit
  RmVector<double> inv_out_deg;     // populated when unit: 1.0 / out_deg (or 0.0 if dangling)
  RmVector<uint8_t> has_out;        // populated when !unit: 1 if node has outgoing transition

  bool Matches(Direction d, const TimeFilter& tf, const std::vector<SymId>& sorted_types, bool is_unit,
               size_t n) const noexcept {
    if (dir != d || unit != is_unit || num_nodes != n) return false;
    if (time_filter.mode != tf.mode) return false;
    if (tf.mode == TimeFilterMode::kAt && time_filter.ts_ms != tf.ts_ms) return false;
    if (type_filter.size() != sorted_types.size()) return false;
    for (size_t i = 0; i < sorted_types.size(); ++i) {
      if (type_filter[i] != sorted_types[i]) return false;
    }
    return true;
  }

  size_t MemoryUsage() const noexcept {
    return sizeof(PprPullCsr) + type_filter.HeapBytes() + pull_offsets.HeapBytes() + pull_src.HeapBytes() +
           pull_w.HeapBytes() + inv_out_deg.HeapBytes() + has_out.HeapBytes();
  }

  void Defrag(DefragAllocFn fn, void* ctx) noexcept {
    type_filter.Defrag(fn, ctx);
    pull_offsets.Defrag(fn, ctx);
    pull_src.Defrag(fn, ctx);
    pull_w.Defrag(fn, ctx);
    inv_out_deg.Defrag(fn, ctx);
    has_out.Defrag(fn, ctx);
  }
};

class Graph {
 public:
  Graph() = default;
  ~Graph() noexcept { InvalidatePprCache(); }

  // Non-copyable by accident; use Clone() for explicit deep copy.
  Graph(const Graph&) = delete;
  Graph& operator=(const Graph&) = delete;
  Graph(Graph&& other) noexcept;
  Graph& operator=(Graph&& other) noexcept;

  // Node CRUD
  GraphErr SetNode(std::string_view ext_id, const NodeSetOptions& opts, bool* created_out = nullptr,
                   bool* modified_out = nullptr);
  const NodeRecord* GetNode(std::string_view ext_id) const noexcept;
  const NodeRecord* GetNodeById(NodeId id) const noexcept {
    if (id >= nodes_.size() || !nodes_[id].alive) return nullptr;
    return &nodes_[id];
  }
  NodeId FindNodeId(std::string_view ext_id) const noexcept;
  bool NodeExists(std::string_view ext_id) const noexcept;
  bool DelNode(std::string_view ext_id);

  // Cursor-based node scan (optional label filter).
  void ScanNodes(std::string_view label_filter, uint64_t cursor, uint64_t count,
                 std::vector<std::string_view>* out_ext_ids, uint64_t* next_cursor) const;

  // Edge CRUD & Bi-temporal operations
  GraphErr AddEdge(std::string_view src_ext, std::string_view dst_ext, std::string_view type,
                   const EdgeAddOptions& opts, EdgeId* edge_id_out = nullptr);
  const EdgeRecord* GetEdge(EdgeId id) const noexcept {
    if (id < edges_.size()) return edges_[id].alive ? &edges_[id] : nullptr;
    return GetSparseEdge(id);
  }
  GraphErr SetEdge(EdgeId id, const EdgeUpdateOptions& opts, bool* modified_out = nullptr, bool replay = false);
  bool DelEdge(EdgeId id);
  GraphErr ExpireEdge(EdgeId id, int64_t at_ts_ms, bool* modified_out = nullptr, bool replay = false);
  GraphErr SupersedeEdge(EdgeId old_id, std::string_view new_src_ext, std::string_view new_dst_ext,
                         std::string_view new_type, int64_t at_ts_ms, const EdgeAddOptions& opts,
                         EdgeId* new_edge_id_out = nullptr);

  // Filtered degree query
  uint64_t Degree(NodeId id, Direction dir, const std::vector<SymId>& type_filter, const TimeFilter& tf) const noexcept;

  // Fast temporal check for an adjacency entry (avoids EdgeStore lookup on current-only queries).
  bool EdgeMatchesFilter(const AdjEntry& entry, const std::vector<SymId>& type_filter,
                         const TimeFilter& tf) const noexcept {
    if (entry.IsDeleted()) return false;
    if (!type_filter.empty()) {
      bool matched = false;
      for (SymId s : type_filter) {
        if (s == entry.type_id) {
          matched = true;
          break;
        }
      }
      if (!matched) return false;
    }
    switch (tf.mode) {
      case TimeFilterMode::kCurrent:
        return !entry.IsExpired();
      case TimeFilterMode::kAll:
        return true;
      case TimeFilterMode::kAt: {
        const EdgeRecord* er = GetEdge(entry.edge_id);
        return er && er->temporal.IsActiveAt(tf.ts_ms);
      }
    }
    return false;
  }

  // Symbol table access
  SymbolTable& Symbols() noexcept { return symbols_; }
  const SymbolTable& Symbols() const noexcept { return symbols_; }

  // Direct read access for traversal / algo / codec layers
  const RmVector<NodeRecord>& Nodes() const noexcept { return nodes_; }
  // A dense prefix keeps direct indexing. The sparse tail stays ordered
  // without migrating existing records when an insertion fills a gap.
  template <typename F>
  void ForEachEdge(F visit) const {
    for (EdgeId i = 0; i < edges_.size(); ++i) {
      if (edges_[i].alive) visit(i, edges_[i]);
    }
    for (const auto& [id, edge] : sparse_edges_) {
      if (edge.alive) visit(id, edge);
    }
  }

  // Bulk restore helpers for RDB / G.LOADCHUNK codec
  void Clear() noexcept;
  void RestoreBegin(uint32_t num_symbols, uint32_t num_nodes);
  GraphErr RestoreNode(std::string_view ext_id, const RmVector<SymId>& labels, RmVector<PropEntry> props,
                       NodeId* out_id = nullptr);
  GraphErr RestoreEdge(EdgeId edge_id, NodeId src, NodeId dst, SymId type_id, double weight,
                       const TemporalSpan& temporal, EdgeId superseded_by, RmVector<PropEntry> props);
  GraphErr FinalizeRestore() noexcept;

  // Introspection & lifecycle
  uint64_t NodeCount() const noexcept { return node_count_; }
  uint64_t EdgeCount() const noexcept { return edge_count_; }
  bool AllUnitWeight() const noexcept { return non_unit_weight_edges_ == 0; }
  const PprPullCsr* GetPprCache() const noexcept { return ppr_cache_; }
  void InstallPprCache(PprPullCsr* csr) const noexcept;
  void InvalidatePprCache() const noexcept;
  GraphStats GetStats() const noexcept;
  size_t MemoryUsage() const noexcept;
  RmVector<SymId> LiveSymbolMap(uint32_t& live_count) const;
  Graph* Clone() const;
  void Defrag(DefragAllocFn fn, void* ctx) noexcept;
  bool DefragStep(DefragAllocFn fn, DefragShouldStopFn should_stop, void* ctx, uint64_t* cursor) noexcept;

 private:
  using ExtIdMap = DefragHashMap<RmString, NodeId, SvHash, SvEq>;
  using LabelMap = DefragHashMap<SymId, RmVector<NodeId>>;
  using EdgeTypeCountMap = DefragHashMap<SymId, uint64_t>;

  NodeId EnsureNode(std::string_view ext_id);
  void AddLabelToIndex(SymId label, NodeId id);
  void RemoveLabelFromIndex(SymId label, NodeId id);
  bool MergeProps(RmVector<PropEntry>* target, const std::vector<std::pair<std::string_view, PropValue>>& incoming,
                  bool replace_all);
  bool MergeLazyProps(LazyPropVec* target, const std::vector<std::pair<std::string_view, PropValue>>& incoming,
                      bool replace_all);
  void MarkAdjDeleted(RmVector<AdjEntry>* adj, uint32_t* dead_count, EdgeId edge_id);
  void UpdateAdjExpiredFlag(RmVector<AdjEntry>* adj, EdgeId edge_id, bool expired);
  void MaybeCompactAdj(RmVector<AdjEntry>* adj, uint32_t* dead_count);
  void DecrementEdgeTypeCount(SymId type_id);
  void UnlinkSupersededLinks(EdgeId eid) noexcept;
  void PushFreeEdge(EdgeId eid);
  EdgeId PopFreeEdge();
  const EdgeRecord* GetSparseEdge(EdgeId id) const noexcept;

  SymbolTable symbols_;
  ExtIdMap ext_to_id_;
  RmVector<NodeRecord> nodes_;
  RmVector<NodeId> free_nodes_;
  EdgeRecord& EdgeAt(EdgeId id) {
    return id < edges_.size() ? edges_[id] : sparse_edges_.at(id);
  }
  RmVector<EdgeRecord> edges_;
  DefragBTreeMap<EdgeId, EdgeRecord, std::less<>> sparse_edges_;
  RmVector<EdgeId> free_edges_;
  // Half-open ID ranges missing on restore, smallest range last.
  RmVector<std::pair<EdgeId, EdgeId>> free_ranges_;
  LabelMap label_index_;
  EdgeTypeCountMap edge_type_counts_;

  uint64_t node_count_ = 0;
  uint64_t edge_count_ = 0;
  uint64_t active_edge_count_ = 0;
  uint64_t expired_edge_count_ = 0;
  uint64_t non_unit_weight_edges_ = 0;
  mutable PprPullCsr* ppr_cache_ = nullptr;
};

}  // namespace gemini_graph

GEMINI_TRIVIALLY_RELOCATABLE(::gemini_graph::LazyPropVec);
GEMINI_TRIVIALLY_RELOCATABLE(::gemini_graph::NodeRecord);
GEMINI_TRIVIALLY_RELOCATABLE(::gemini_graph::EdgeRecord);
GEMINI_TRIVIALLY_RELOCATABLE(::gemini_graph::Graph);
