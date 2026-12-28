#include "graph_algo.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <limits>
#include <utility>
#include <vector>

namespace gemini_graph {

namespace {

constexpr uint32_t kPprBitSeed = 1u << 31;
constexpr uint32_t kPprBitCached = 1u << 30;
constexpr uint32_t kPprLenMask = 0x3FFFFFFFu;
constexpr uint32_t kEmptySlot = std::numeric_limits<uint32_t>::max();
constexpr size_t kDirectDenseMaxNodes = 16384;
constexpr size_t kPromoteDenseMaxNodes = 2000000;
constexpr size_t kFullDenseMinNodes = 64;
constexpr uint32_t kCachedPullMinIterations = 4;
constexpr double kConvergeL1Eps = 1e-6;

inline uint32_t HashNodeId(uint32_t x) noexcept {
  x = ((x >> 16) ^ x) * 0x45d9f3bu;
  x = ((x >> 16) ^ x) * 0x45d9f3bu;
  return (x >> 16) ^ x;
}

struct PprState {
  bool is_dense = false;

  // Dense SoA storage (indexed directly by NodeId).
  // During the hot scatter loop, only scores[next] (8 bytes/node) is touched.
  RmVector<double> scores[2];
  RmVector<uint32_t> cache_off;
  RmVector<uint32_t> cache_meta;

  // Sparse storage: flat open-addressed hash table (NodeId -> slot index) + compact SoA.
  RmVector<uint32_t> ht_keys;
  RmVector<uint32_t> ht_vals;
  size_t ht_mask = 0;
  RmVector<NodeId> slot_node;
  RmVector<double> slot_scores[2];
  RmVector<uint32_t> slot_cache_off;
  RmVector<uint32_t> slot_cache_meta;

  explicit PprState(size_t n) {
    if (n <= kDirectDenseMaxNodes) {
      is_dense = true;
      scores[0].resize(n, 0.0);
      scores[1].resize(n, 0.0);
      cache_off.resize(n, 0u);
      cache_meta.resize(n, 0u);
    } else {
      is_dense = false;
      constexpr size_t kInitCap = 64;
      ht_keys.resize(kInitCap, kEmptySlot);
      ht_vals.resize(kInitCap, 0u);
      ht_mask = kInitCap - 1;
    }
  }

  void RehashSparse(size_t new_cap) {
    RmVector<uint32_t> new_keys;
    new_keys.resize(new_cap, kEmptySlot);
    RmVector<uint32_t> new_vals;
    new_vals.resize(new_cap, 0u);
    const size_t new_mask = new_cap - 1;
    for (size_t i = 0; i < ht_keys.size(); ++i) {
      uint32_t k = ht_keys[i];
      if (k == kEmptySlot) continue;
      size_t idx = HashNodeId(k) & new_mask;
      while (new_keys[idx] != kEmptySlot) idx = (idx + 1) & new_mask;
      new_keys[idx] = k;
      new_vals[idx] = ht_vals[i];
    }
    ht_keys.swap(new_keys);
    ht_vals.swap(new_vals);
    ht_mask = new_mask;
  }

  uint32_t FindOrInsertSlot(NodeId id) {
    if ((slot_node.size() + 1) * 2 > ht_keys.size()) {
      RehashSparse(ht_keys.size() * 2);
    }
    size_t idx = HashNodeId(id) & ht_mask;
    while (true) {
      uint32_t cur = ht_keys[idx];
      if (cur == id) return ht_vals[idx];
      if (cur == kEmptySlot) {
        uint32_t slot = static_cast<uint32_t>(slot_node.size());
        ht_keys[idx] = id;
        ht_vals[idx] = slot;
        slot_node.push_back(id);
        slot_scores[0].push_back(0.0);
        slot_scores[1].push_back(0.0);
        slot_cache_off.push_back(0u);
        slot_cache_meta.push_back(0u);
        return slot;
      }
      idx = (idx + 1) & ht_mask;
    }
  }

  void PromoteToDense(size_t n, unsigned current, RmVector<uint32_t>& active) {
    scores[0].resize(n, 0.0);
    scores[1].resize(n, 0.0);
    cache_off.resize(n, 0u);
    cache_meta.resize(n, 0u);

    for (size_t s = 0; s < slot_node.size(); ++s) {
      NodeId nid = slot_node[s];
      scores[current][nid] = slot_scores[current][s];
      cache_off[nid] = slot_cache_off[s];
      cache_meta[nid] = slot_cache_meta[s];
    }
    for (uint32_t& entry : active) {
      entry = slot_node[entry];
    }

    RmVector<uint32_t>().swap(ht_keys);
    RmVector<uint32_t>().swap(ht_vals);
    RmVector<NodeId>().swap(slot_node);
    RmVector<double>().swap(slot_scores[0]);
    RmVector<double>().swap(slot_scores[1]);
    RmVector<uint32_t>().swap(slot_cache_off);
    RmVector<uint32_t>().swap(slot_cache_meta);
    ht_mask = 0;
    is_dense = true;
  }
};

// Scale first for extreme weights so both overflow and subnormals are handled.
void NormalizeWeights(double* wptr, uint32_t len, double w_sum, double max_weight) {
  if (std::isfinite(w_sum) && max_weight >= 1e-150 && max_weight <= 1e150) {
    const double inv_w_sum = 1.0 / w_sum;
    for (uint32_t k = 0; k < len; ++k) {
      wptr[k] *= inv_w_sum;
    }
  } else {
    // Extreme subnormal or near-DBL_MAX weights: divide directly by max_weight to avoid overflow/underflow.
    double scaled_sum = 0.0;
    for (uint32_t k = 0; k < len; ++k) {
      const double scaled = wptr[k] / max_weight;
      wptr[k] = scaled;
      scaled_sum += scaled;
    }
    const double inv_w_sum = 1.0 / scaled_sum;
    for (uint32_t k = 0; k < len; ++k) {
      wptr[k] *= inv_w_sum;
    }
  }
}

struct Transitions {
  const Graph& graph;
  const PprQuery& query;
  const bool unit;
  RmVector<NodeId> destinations;
  RmVector<double> weights;

  void Reserve(size_t limit) {
    size_t count = std::min<size_t>(graph.EdgeCount(), limit);
    destinations.reserve(count);
    if (!unit) weights.reserve(count);
  }

  uint32_t Populate(NodeId id) {
    const NodeRecord* node = graph.GetNodeById(id);
    if (!node) return 0;
    const auto start = destinations.size();
    double sum = 0, max_weight = 0;
    auto collect = [&](const auto& edges, bool skip_self) {
      for (const auto& e : edges) {
        if (skip_self && e.neighbor == id) continue;
        if (!graph.EdgeMatchesFilter(e, query.type_filter, query.time_filter)) continue;
        if (!unit) {
          const auto* edge = graph.GetEdge(e.edge_id);
          if (!edge || edge->weight <= 0) continue;
          weights.push_back(edge->weight);
          sum += edge->weight;
          max_weight = std::max(max_weight, edge->weight);
        }
        destinations.push_back(e.neighbor);
      }
    };
    if (query.dir != Direction::kIn) collect(node->out_edges, false);
    if (query.dir != Direction::kOut) collect(node->in_edges, query.dir == Direction::kBoth);
    auto len = static_cast<uint32_t>(destinations.size() - start);
    if (!unit && len) NormalizeWeights(weights.data() + start, len, sum, max_weight);
    return len;
  }
};

std::vector<SymId> CanonicalTypeFilter(const std::vector<SymId>& in) {
  std::vector<SymId> out = in;
  if (out.size() > 1) {
    std::sort(out.begin(), out.end());
    out.erase(std::unique(out.begin(), out.end()), out.end());
  }
  return out;
}

// Normalizes positive finite seed weights with scaling so subnormal and DBL_MAX weights are safe.
// Deduplicates repeated seed node IDs by summing their scaled weights.
bool NormalizeSeeds(const Graph& g, const PprQuery& q, size_t n, RmVector<std::pair<NodeId, double>>* seeds_out) {
  double max_seed = 0.0;
  for (const auto& [nid, w] : q.seeds) {
    if (g.GetNodeById(nid) && std::isfinite(w)) max_seed = std::max(max_seed, w);
  }
  if (max_seed <= 0.0) return false;

  double seed_w_sum = 0.0;
  for (const auto& [nid, w] : q.seeds) {
    if (nid >= n || !g.GetNodeById(nid) || !std::isfinite(w) || w <= 0.0) continue;
    const double scaled = w / max_seed;
    seed_w_sum += scaled;
    bool merged = false;
    for (auto& [sid, sw] : *seeds_out) {
      if (sid == nid) {
        sw += scaled;
        merged = true;
        break;
      }
    }
    if (!merged) seeds_out->emplace_back(nid, scaled);
  }
  if (seed_w_sum <= 0.0) return false;
  for (auto& [id, weight] : *seeds_out) {
    weight /= seed_w_sum;
  }
  return true;
}

// Executes one full-dense Pull power iteration + fused L1 diff computation using a transposed CSR.
double ExecutePullStep(const PprPullCsr& csr, const PprQuery& q, const RmVector<std::pair<NodeId, double>>& seeds,
                       const uint8_t* is_seed, const double* src, double* dst, double* sc) {
  const size_t n = csr.num_nodes;
  const double alpha = q.alpha;
  double dangling = 0.0;

  if (csr.unit) {
    const double* inv_deg = csr.inv_out_deg.data();
    for (size_t u = 0; u < n; ++u) {
      const double prob = src[u];
      const double factor = inv_deg[u];
      if (prob < q.prune_eps || factor == 0.0) {
        dangling += prob;
        sc[u] = 0.0;
      } else {
        sc[u] = (alpha * prob) * factor;
      }
    }
  } else {
    const uint8_t* has_out = csr.has_out.data();
    for (size_t u = 0; u < n; ++u) {
      const double prob = src[u];
      if (prob < q.prune_eps || !has_out[u]) {
        dangling += prob;
        sc[u] = 0.0;
      } else {
        sc[u] = alpha * prob;
      }
    }
  }

  const uint32_t* offsets = csr.pull_offsets.data();
  const NodeId* psrc = csr.pull_src.data();
  double diff = 0.0;
  if (csr.unit) {
    for (size_t v = 0; v < n; ++v) {
      double acc = 0.0;
      const uint32_t end = offsets[v + 1];
      for (uint32_t e = offsets[v]; e < end; ++e) acc += sc[psrc[e]];
      dst[v] = acc;
      if (!is_seed[v]) diff += std::abs(acc - src[v]);
    }
  } else {
    const double* pw = csr.pull_w.data();
    for (size_t v = 0; v < n; ++v) {
      double acc = 0.0;
      const uint32_t end = offsets[v + 1];
      for (uint32_t e = offsets[v]; e < end; ++e) acc += sc[psrc[e]] * pw[e];
      dst[v] = acc;
      if (!is_seed[v]) diff += std::abs(acc - src[v]);
    }
  }

  const double teleport = (1.0 - alpha) + alpha * dangling;
  for (const auto& [sid, weight] : seeds) {
    dst[sid] += teleport * weight;
    diff += std::abs(dst[sid] - src[sid]);
  }
  return diff;
}

std::vector<PprResultItem> RunCachedPullPpr(const Graph& g, const PprQuery& q, const PprPullCsr& csr) {
  const size_t n = csr.num_nodes;
  RmVector<std::pair<NodeId, double>> seeds;
  if (!NormalizeSeeds(g, q, n, &seeds)) return {};

  RmVector<double> scores[2];
  scores[0].resize(n, 0.0);
  scores[1].resize(n, 0.0);
  RmVector<double> scaled_src;
  scaled_src.resize(n, 0.0);
  RmVector<uint8_t> is_seed;
  is_seed.resize(n, 0);

  unsigned current = 0;
  for (const auto& [sid, weight] : seeds) {
    is_seed[sid] = 1;
    if (weight > 0.0) scores[current][sid] = weight;
  }

  for (uint32_t step = 0; step < q.iterations; ++step) {
    const double diff = ExecutePullStep(csr, q, seeds, is_seed.data(), scores[current].data(),
                                        scores[1 - current].data(), scaled_src.data());
    current = 1 - current;
    if (diff < kConvergeL1Eps) break;
  }

  const auto& final_scores = scores[current];
  std::vector<PprResultItem> out;
  out.reserve(std::min<size_t>(n, static_cast<size_t>(q.top_k) * 4 + 64));
  for (size_t i = 0; i < n; ++i) {
    if (final_scores[i] <= 0.0 || (q.exclude_seeds && is_seed[i])) continue;
    out.push_back({static_cast<NodeId>(i), final_scores[i]});
  }
  return out;
}

class PprWalk {
  const Graph& g;
  const PprQuery& q;
  size_t n;
  PprState st;
  Transitions edges;
  unsigned current = 0;
  bool full_dense = false;
  const PprPullCsr* pull_csr = nullptr;
  RmVector<std::pair<NodeId, double>> seeds;
  RmVector<uint32_t> active;
  RmVector<uint32_t> next_active;
  RmVector<double> scaled_src;
  RmVector<uint8_t> is_seed;

  uint32_t Slot(NodeId nid) { return st.is_dense ? nid : st.FindOrInsertSlot(nid); }

  bool Initialize() {
    if (!NormalizeSeeds(g, q, n, &seeds)) return false;
    for (const auto& [id, weight] : seeds) {
      const auto slot = Slot(id);
      auto& meta = st.is_dense ? st.cache_meta[slot] : st.slot_cache_meta[slot];
      meta |= kPprBitSeed;
      if (weight <= 0) continue;
      (st.is_dense ? st.scores[current] : st.slot_scores[current])[slot] = weight;
      active.push_back(slot);
    }
    if (st.is_dense && n >= kFullDenseMinNodes) {
      edges.Reserve(65536);
      active.reserve(std::min<size_t>(n, 4096));
      next_active.reserve(std::min<size_t>(n, 4096));
    }
    return true;
  }

  // Both sparse slots and dense node IDs use the same transition rules.
  // Never hold a reference into slot storage while inserting a new destination.
  template <bool Sparse, bool Full>
  void Scatter() {
    auto& src = Sparse ? st.slot_scores[current] : st.scores[current];
    auto& dst = Sparse ? st.slot_scores[1 - current] : st.scores[1 - current];
    auto& offsets = Sparse ? st.slot_cache_off : st.cache_off;
    auto& metadata = Sparse ? st.slot_cache_meta : st.cache_meta;
    next_active.clear();
    auto add = [&](NodeId id, double mass) {
      if constexpr (!Full) {
        if (mass <= 0) return;
      }
      const uint32_t slot = Sparse ? st.FindOrInsertSlot(id) : id;
      if constexpr (!Full) {
        if (dst[slot] == 0) next_active.push_back(slot);
      }
      dst[slot] += mass;
    };
    double dangling = 0;
    size_t count = Full ? n : active.size();
    for (size_t i = 0; i < count; ++i) {
      const auto slot = Full ? static_cast<uint32_t>(i) : active[i];
      const double prob = src[slot];
      if (prob == 0) continue;
      if (prob < q.prune_eps) {
        dangling += prob;
        continue;
      }
      if (!(metadata[slot] & kPprBitCached)) {
        offsets[slot] = static_cast<uint32_t>(edges.destinations.size());
        uint32_t len = edges.Populate(Sparse ? st.slot_node[slot] : slot);
        metadata[slot] |= kPprBitCached | (len & kPprLenMask);
      }
      const auto len = metadata[slot] & kPprLenMask;
      if (!len) {
        dangling += prob;
        continue;
      }
      const auto off = offsets[slot];
      const NodeId* ids = edges.destinations.data() + off;
      const double mass = q.alpha * prob;
      if (edges.unit) {
        const double delta = mass / len;
        for (uint32_t k = 0; k < len; ++k) add(ids[k], delta);
      } else {
        const double* weights = edges.weights.data() + off;
        for (uint32_t k = 0; k < len; ++k) add(ids[k], mass * weights[k]);
      }
    }
    const double teleport = (1.0 - q.alpha) + q.alpha * dangling;
    for (const auto& [id, weight] : seeds) add(id, teleport * weight);
  }

  void PreparePullState() {
    scaled_src.resize(n, 0.0);
    is_seed.resize(n, 0);
    for (const auto& [sid, weight] : seeds) {
      (void)weight;
      is_seed[sid] = 1;
    }
    // Free forward CSR vectors now that transposed pull CSR is cached on Graph.
    RmVector<NodeId>().swap(edges.destinations);
    RmVector<double>().swap(edges.weights);
  }

  void AttachOrBuildPullCsr() {
    auto sorted_types = CanonicalTypeFilter(q.type_filter);
    const PprPullCsr* existing = g.GetPprCache();
    if (existing && existing->Matches(q.dir, q.time_filter, sorted_types, edges.unit, n)) {
      PreparePullState();
      pull_csr = existing;
      return;
    }
    BuildAndCachePullCsr(sorted_types);
  }

  void BuildAndCachePullCsr(const std::vector<SymId>& sorted_types) {
    // Populate any uncached nodes using the exact same Transitions::Populate filter/weight rules.
    for (size_t u = 0; u < n; ++u) {
      if (!(st.cache_meta[u] & kPprBitCached)) {
        st.cache_off[u] = static_cast<uint32_t>(edges.destinations.size());
        uint32_t len = edges.Populate(static_cast<NodeId>(u));
        st.cache_meta[u] |= kPprBitCached | (len & kPprLenMask);
      }
    }

    void* raw = RMAlloc(sizeof(PprPullCsr));
    if (!raw) std::abort();
    auto* csr = new (raw) PprPullCsr();
    csr->dir = q.dir;
    csr->time_filter = q.time_filter;
    csr->type_filter.reserve(sorted_types.size());
    for (SymId sid : sorted_types) csr->type_filter.push_back(sid);
    csr->unit = edges.unit;
    csr->num_nodes = n;
    csr->pull_offsets.resize(n + 1, 0u);
    if (edges.unit) {
      csr->inv_out_deg.resize(n, 0.0);
    } else {
      csr->has_out.resize(n, 0);
    }

    for (size_t u = 0; u < n; ++u) {
      const uint32_t len = st.cache_meta[u] & kPprLenMask;
      if (!len) continue;
      if (edges.unit) {
        csr->inv_out_deg[u] = 1.0 / static_cast<double>(len);
      } else {
        csr->has_out[u] = 1;
      }
      const NodeId* ids = edges.destinations.data() + st.cache_off[u];
      for (uint32_t k = 0; k < len; ++k) csr->pull_offsets[ids[k] + 1]++;
    }

    for (size_t v = 0; v < n; ++v) csr->pull_offsets[v + 1] += csr->pull_offsets[v];
    const uint32_t total_edges = csr->pull_offsets[n];
    csr->pull_src.resize(total_edges);
    if (!edges.unit) csr->pull_w.resize(total_edges);

    RmVector<uint32_t> write_pos;
    write_pos.resize(n);
    for (size_t v = 0; v < n; ++v) write_pos[v] = csr->pull_offsets[v];

    for (size_t u = 0; u < n; ++u) {
      const uint32_t len = st.cache_meta[u] & kPprLenMask;
      if (!len) continue;
      const uint32_t off = st.cache_off[u];
      const NodeId* ids = edges.destinations.data() + off;
      if (edges.unit) {
        for (uint32_t k = 0; k < len; ++k) {
          csr->pull_src[write_pos[ids[k]]++] = static_cast<NodeId>(u);
        }
      } else {
        const double* ws = edges.weights.data() + off;
        for (uint32_t k = 0; k < len; ++k) {
          const uint32_t pos = write_pos[ids[k]]++;
          csr->pull_src[pos] = static_cast<NodeId>(u);
          csr->pull_w[pos] = ws[k];
        }
      }
    }

    PreparePullState();
    g.InstallPprCache(csr);
    pull_csr = csr;
  }

  double Advance() {
    auto& prev = st.is_dense ? st.scores[current] : st.slot_scores[current];
    current = 1 - current;
    const auto& next = st.is_dense ? st.scores[current] : st.slot_scores[current];
    double diff = 0;
    if (full_dense) {
      for (size_t i = 0; i < n; ++i) {
        diff += std::abs(next[i] - prev[i]);
        prev[i] = 0;
      }
    } else {
      for (auto slot : next_active) {
        diff += std::abs(next[slot] - prev[slot]);
        prev[slot] = 0;
      }
      for (auto slot : active) {
        diff += prev[slot];
        prev[slot] = 0;
      }
      active.swap(next_active);
    }
    return diff;
  }

  void AdjustStorage(uint32_t remaining_steps) {
    if (full_dense) return;
    if (!st.is_dense && n <= kPromoteDenseMaxNodes && st.slot_node.size() * 16 >= n) {
      st.PromoteToDense(n, current, active);
      edges.Reserve(524288);
    }
    if (st.is_dense && n >= kFullDenseMinNodes && active.size() * 4 >= n) {
      full_dense = true;
      edges.Reserve(524288);
      if (remaining_steps >= 2) {
        AttachOrBuildPullCsr();
      }
    }
  }

 public:
  PprWalk(const Graph& graph, const PprQuery& query)
      : g(graph), q(query), n(g.Nodes().size()), st(n), edges{g, q, g.AllUnitWeight(), {}, {}} {}
  std::vector<PprResultItem> Run() {
    if (!Initialize()) return {};
    for (uint32_t step = 0; step < q.iterations; ++step) {
      double diff = 0.0;
      if (pull_csr) {
        diff = ExecutePullStep(*pull_csr, q, seeds, is_seed.data(), st.scores[current].data(),
                               st.scores[1 - current].data(), scaled_src.data());
        current = 1 - current;
      } else {
        if (full_dense)
          Scatter<false, true>();
        else if (st.is_dense)
          Scatter<false, false>();
        else
          Scatter<true, false>();
        diff = Advance();
      }
      if (diff < kConvergeL1Eps || step + 1 == q.iterations) break;
      AdjustStorage(q.iterations - step - 1);
    }

    const auto& scores = st.is_dense ? st.scores[current] : st.slot_scores[current];
    const auto& meta = st.is_dense ? st.cache_meta : st.slot_cache_meta;
    std::vector<PprResultItem> out;
    size_t count = full_dense ? n : active.size();
    out.reserve(std::min<size_t>(count, static_cast<size_t>(q.top_k) * 4 + 64));
    for (size_t i = 0; i < count; ++i) {
      const auto slot = full_dense ? static_cast<uint32_t>(i) : active[i];
      if (scores[slot] <= 0 || (q.exclude_seeds && (meta[slot] & kPprBitSeed))) continue;
      out.push_back({st.is_dense ? slot : st.slot_node[slot], scores[slot]});
    }
    return out;
  }
};
}  // namespace

bool ShouldUseCachedPullPpr(size_t num_nodes, uint32_t iterations) noexcept {
  return num_nodes <= kDirectDenseMaxNodes || iterations >= kCachedPullMinIterations;
}

std::vector<PprResultItem> ComputePPR(const Graph& g, const PprQuery& q) {
  std::vector<PprResultItem> out;
  const size_t n = g.Nodes().size();
  if (n == 0 || q.seeds.empty() || q.top_k == 0 || q.iterations == 0) return out;
  if (q.alpha <= 0.0 || q.alpha >= 1.0) return out;

  const PprPullCsr* cached = g.GetPprCache();
  if (cached && ShouldUseCachedPullPpr(n, q.iterations) &&
      cached->Matches(q.dir, q.time_filter, CanonicalTypeFilter(q.type_filter), g.AllUnitWeight(), n)) {
    out = RunCachedPullPpr(g, q, *cached);
  } else {
    out = PprWalk(g, q).Run();
  }

  auto cmp = [&](const PprResultItem& a, const PprResultItem& b) {
    if (a.score != b.score) return a.score > b.score;
    const NodeRecord* na = g.GetNodeById(a.node_id);
    const NodeRecord* nb = g.GetNodeById(b.node_id);
    if (na && nb) return na->ext_id < nb->ext_id;
    return a.node_id < b.node_id;
  };

  if (out.size() > q.top_k) {
    std::partial_sort(out.begin(), out.begin() + static_cast<ptrdiff_t>(q.top_k), out.end(), cmp);
    out.resize(q.top_k);
  } else {
    std::sort(out.begin(), out.end(), cmp);
  }
  return out;
}

}  // namespace gemini_graph
