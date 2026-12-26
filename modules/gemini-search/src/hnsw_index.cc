#include "hnsw_index.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <queue>
#include <random>

HnswIndex::HnswIndex(size_t dim, DistanceMetric metric, size_t m,
                     size_t ef_construction, VectorQuantization quantization,
                     VectorRerankType rerank, size_t bq_oversample,
                     size_t pq_m, size_t pq_nbits,
                     size_t pq_train_size, bool pq_rotate)
    : dim_(dim),
      metric_(metric),
      quantization_(quantization),
      rerank_((quantization == VectorQuantization::kBq ||
               quantization == VectorQuantization::kRabitq ||
               quantization == VectorQuantization::kPq)
                  ? rerank
                  : VectorRerankType::kNone),
      bq_oversample_(bq_oversample > 0 ? bq_oversample : 4),
      dist_fn_(GetDistanceFunction(metric)),
      m_(m),
      m_max0_(m * 2),
      ef_construction_(ef_construction),
      ef_runtime_(10),
      ml_(1.0 / std::log(static_cast<double>(m > 1 ? m : 2))),
      bq_words_(BqWords(dim)),
      rabitq_d_pad_(RabitqPaddedDim(dim)),
      rabitq_words_(RabitqWords(dim)) {
  if (quantization_ == VectorQuantization::kPq && dim_ > 0) {
    gemini_search::PqParams p;
    p.dim = dim_;
    p.nbits = (pq_nbits == 4) ? 4 : 8;
    p.m = ResolvePqM(dim_, p.nbits, pq_m);
    p.train_size = ResolvePqTrainSize(p.nbits, pq_train_size);
    p.metric = metric_;
    p.rotate = pq_rotate;
    pq_storage_.Configure(p);
  }
}

bool HnswIndex::ShouldRerankNow() const {
  if (rerank_ == VectorRerankType::kNone) return false;
  if (quantization_ == VectorQuantization::kBq ||
      quantization_ == VectorQuantization::kRabitq) {
    return true;
  }
  if (quantization_ == VectorQuantization::kPq) {
    return pq_storage_.IsTrained();
  }
  return false;
}

std::vector<std::pair<std::string, size_t>> HnswIndex::CollectLiveDocSlots() const {
  std::vector<std::pair<std::string, size_t>> out;
  out.reserve(live_count_);
  for (size_t i = 0; i < alive_.size(); ++i) {
    if (alive_[i]) out.emplace_back(doc_ids_[i], i);
  }
  return out;
}

gemini_search::PqTrainSnapshot HnswIndex::BeginAsyncPqTrain() {
  if (!IsPq()) return {};
  return pq_storage_.BeginAsyncTrain(CollectLiveDocSlots());
}

bool HnswIndex::CommitAsyncPqTrain(const gemini_search::PqTrainOutcome& outcome) {
  if (!IsPq()) return false;
  return pq_storage_.CommitAsyncTrain(outcome, CollectLiveDocSlots());
}

bool HnswIndex::TrainPqSync() {
  if (!IsPq()) return false;
  return pq_storage_.TrainSync(CollectLiveDocSlots());
}

std::string HnswIndex::SerializePqCodebook() const {
  if (!IsPq() || !pq_storage_.IsTrained()) return {};
  std::string out;
  pq_storage_.SerializeCodebookIfTrained(out);
  return out;
}

bool HnswIndex::InstallPqCodebook(const char* data, size_t len) {
  if (!IsPq()) return false;
  return pq_storage_.InstallCodebook(data, len);
}

int HnswIndex::RandomLevel(const std::string& doc_id) const {
  auto seed = static_cast<unsigned>(std::hash<std::string>{}(doc_id));
  std::mt19937 rng(seed);
  std::uniform_real_distribution<double> dist(0.0, 1.0);
  double r = dist(rng);
  if (r == 0.0) r = 1e-10;
  int level = static_cast<int>(std::floor(-std::log(r) * ml_));
  return std::min(level, 32);
}

namespace {

struct BqQueryBuf {
  uint64_t stack_buf[32];
  std::vector<uint64_t> heap_buf;
  const uint64_t* ptr = nullptr;

  void Init(const float* query, size_t dim, size_t bq_words, VectorQuantization q) {
    if (q != VectorQuantization::kBq || !query) {
      ptr = nullptr;
      return;
    }
    uint64_t* dst = stack_buf;
    if (bq_words > 32) {
      heap_buf.resize(bq_words);
      dst = heap_buf.data();
    }
    QuantizeBq(query, dim, dst);
    ptr = dst;
  }
};

}  // namespace

float HnswIndex::RerankDistanceTo(const float* query, uint32_t node_id) const {
  if (node_id >= alive_.size() || !alive_[node_id]) {
    return std::numeric_limits<float>::max();
  }
  if (rerank_ == VectorRerankType::kFp16) {
    return Fp16Distance(query, fp16_vectors_.data() + static_cast<size_t>(node_id) * dim_,
                        dim_, metric_);
  }
  if (rerank_ == VectorRerankType::kSq8) {
    return Sq8Distance(query, sq8_vectors_.data() + static_cast<size_t>(node_id) * dim_,
                       sq8_meta_[node_id], dim_, metric_);
  }
  return DistanceTo(query, nullptr, nullptr, nullptr, node_id);
}

float HnswIndex::ComputeInvNorm(const float* v) const {
  if (metric_ != DistanceMetric::kCosine || quantization_ != VectorQuantization::kNone) {
    return 0.0f;
  }
  float nsq = VectorNormSq(v, dim_);
  return (nsq > 0.0f) ? (1.0f / std::sqrt(nsq)) : 0.0f;
}

void HnswIndex::PrefetchNodeVector(uint32_t node_id) const {
  if (quantization_ == VectorQuantization::kNone) {
    const float* p = vectors_.data() + static_cast<size_t>(node_id) * dim_;
    __builtin_prefetch(p, 0, 1);
    if (dim_ > 16) __builtin_prefetch(p + 16, 0, 1);
    if (dim_ > 32) __builtin_prefetch(p + 32, 0, 1);
    if (metric_ == DistanceMetric::kCosine) {
      __builtin_prefetch(inv_norms_.data() + node_id, 0, 1);
    }
  } else if (quantization_ == VectorQuantization::kSq8) {
    __builtin_prefetch(sq8_vectors_.data() + static_cast<size_t>(node_id) * dim_, 0, 1);
    __builtin_prefetch(sq8_meta_.data() + node_id, 0, 1);
  } else if (quantization_ == VectorQuantization::kBq) {
    __builtin_prefetch(bq_vectors_.data() + static_cast<size_t>(node_id) * bq_words_, 0, 1);
  } else if (quantization_ == VectorQuantization::kRabitq) {
    __builtin_prefetch(
        rabitq_vectors_.data() + static_cast<size_t>(node_id) * rabitq_words_, 0, 1);
    __builtin_prefetch(rabitq_meta_.data() + node_id, 0, 1);
  } else if (quantization_ == VectorQuantization::kPq) {
    pq_storage_.PrefetchSlot(node_id);
  }
}

float HnswIndex::DistanceToFast(const float* query, float query_inv_norm,
                                const uint64_t* query_bq, const RabitqQuery* query_rq,
                                const gemini_search::PqQueryLut* query_pq,
                                uint32_t node_id) const {
  if (quantization_ == VectorQuantization::kNone) {
    const float* v = vectors_.data() + static_cast<size_t>(node_id) * dim_;
    if (metric_ == DistanceMetric::kCosine) {
      float scale = query_inv_norm * inv_norms_[node_id];
      if (scale == 0.0f) return 1.0f;
      return 1.0f - DotProduct(query, v, dim_) * scale;
    }
    if (metric_ == DistanceMetric::kL2) {
      return L2Distance(query, v, dim_);
    }
    return -DotProduct(query, v, dim_);
  }
  if (quantization_ == VectorQuantization::kPq) {
    return pq_storage_.DistanceToSlot(query, query_pq, node_id);
  }
  if (quantization_ == VectorQuantization::kSq8) {
    return Sq8Distance(query, sq8_vectors_.data() + static_cast<size_t>(node_id) * dim_,
                       sq8_meta_[node_id], dim_, metric_);
  }
  if (quantization_ == VectorQuantization::kRabitq) {
    if (query_rq) {
      return RabitqDistance(
          *query_rq, rabitq_vectors_.data() + static_cast<size_t>(node_id) * rabitq_words_,
          rabitq_meta_[node_id], metric_);
    }
    RabitqQuery rq;
    PrepareRabitqQuery(query, dim_, rq);
    return RabitqDistance(
        rq, rabitq_vectors_.data() + static_cast<size_t>(node_id) * rabitq_words_,
        rabitq_meta_[node_id], metric_);
  }
  if (query_bq) {
    return BqHammingDistance(
        query_bq, bq_vectors_.data() + static_cast<size_t>(node_id) * bq_words_, dim_);
  }
  BqQueryBuf buf;
  buf.Init(query, dim_, bq_words_, quantization_);
  return BqHammingDistance(
      buf.ptr, bq_vectors_.data() + static_cast<size_t>(node_id) * bq_words_, dim_);
}

float HnswIndex::DistanceTo(const float* query, const uint64_t* query_bq,
                            const RabitqQuery* query_rq,
                            const gemini_search::PqQueryLut* query_pq,
                            uint32_t node_id) const {
  if (node_id >= alive_.size() || !alive_[node_id]) {
    return std::numeric_limits<float>::max();
  }
  if (quantization_ == VectorQuantization::kNone) {
    return dist_fn_(query, vectors_.data() + static_cast<size_t>(node_id) * dim_, dim_);
  }
  return DistanceToFast(query, 0.0f, query_bq, query_rq, query_pq, node_id);
}

uint32_t HnswIndex::GreedySearchLayer(const float* query, float query_inv_norm,
                                      const uint64_t* query_bq,
                                      const RabitqQuery* query_rq,
                                      const gemini_search::PqQueryLut* query_pq,
                                      uint32_t entry, int layer) const {
  uint32_t cur = entry;
  float cur_dist = alive_[cur]
                       ? DistanceToFast(query, query_inv_norm, query_bq, query_rq, query_pq, cur)
                       : std::numeric_limits<float>::max();
  while (true) {
    bool improved = false;
    const uint32_t* nb_data = nullptr;
    size_t n_nb = 0;
    if (layer == 0) {
      nb_data = Layer0Data(cur);
      n_nb = layer0_counts_[cur];
    } else {
      const auto* nb_vec = UpperLayerNeighbors(cur, layer);
      if (nb_vec) {
        nb_data = nb_vec->data();
        n_nb = nb_vec->size();
      }
    }
    for (size_t i = 0; i < n_nb; ++i) {
      if (i + 1 < n_nb) PrefetchNodeVector(nb_data[i + 1]);
      uint32_t nb_id = nb_data[i];
      if (!alive_[nb_id]) continue;
      float d = DistanceToFast(query, query_inv_norm, query_bq, query_rq, query_pq, nb_id);
      if (d < cur_dist) {
        cur_dist = d;
        cur = nb_id;
        improved = true;
      }
    }
    if (!improved) break;
  }
  return cur;
}

std::vector<std::pair<float, uint32_t>> HnswIndex::SearchLayer(
    const float* query, float query_inv_norm, const uint64_t* query_bq,
    const RabitqQuery* query_rq, const gemini_search::PqQueryLut* query_pq,
    uint32_t entry, size_t ef, int layer) const {
  using Pair = std::pair<float, uint32_t>;
  auto cmp_min = [](const Pair& a, const Pair& b) { return a.first > b.first; };
  auto cmp_max = [](const Pair& a, const Pair& b) { return a.first < b.first; };

  // Thread-local zero-allocation heap buffers & visited-epoch buffer (safe for concurrent readers)
  struct ThreadSearchBuf {
    std::vector<uint32_t> epoch;
    uint32_t cur = 0;
    std::vector<Pair> cand_heap;
    std::vector<Pair> res_heap;
    uint32_t Next(size_t n) {
      if (epoch.size() < n) epoch.resize(n, 0);
      if (cur == std::numeric_limits<uint32_t>::max()) {
        std::fill(epoch.begin(), epoch.end(), 0);
        cur = 1;
      } else {
        cur++;
      }
      return cur;
    }
  };
  thread_local ThreadSearchBuf tb;
  const uint32_t epoch = tb.Next(alive_.size());
  auto& candidates = tb.cand_heap;
  auto& result = tb.res_heap;
  candidates.clear();
  result.clear();

  float entry_dist =
      alive_[entry]
          ? DistanceToFast(query, query_inv_norm, query_bq, query_rq, query_pq, entry)
          : std::numeric_limits<float>::max();
  candidates.push_back({entry_dist, entry});
  result.push_back({entry_dist, entry});
  tb.epoch[entry] = epoch;

  size_t hops = 0;
  while (!candidates.empty()) {
    if ((++hops & 255) == 0 && gemini_search::IsQueryTimedOut()) break;
    std::pop_heap(candidates.begin(), candidates.end(), cmp_min);
    auto [c_dist, c_id] = candidates.back();
    candidates.pop_back();

    float worst_result = result.front().first;
    if (c_dist > worst_result) break;

    const uint32_t* nb_data = nullptr;
    size_t n_nb = 0;
    if (layer == 0) {
      nb_data = Layer0Data(c_id);
      n_nb = layer0_counts_[c_id];
      if (!candidates.empty()) {
        __builtin_prefetch(Layer0Data(candidates.front().second), 0, 1);
      }
    } else {
      const auto* nb_vec = UpperLayerNeighbors(c_id, layer);
      if (!nb_vec) continue;
      nb_data = nb_vec->data();
      n_nb = nb_vec->size();
    }
    uint32_t* ep_data = tb.epoch.data();

    for (size_t i = 0; i < n_nb; ++i) {
      if (i + 2 < n_nb) {
        __builtin_prefetch(ep_data + nb_data[i + 2], 0, 1);
      }
      if (i + 1 < n_nb) {
        uint32_t next_nb = nb_data[i + 1];
        if (ep_data[next_nb] != epoch) {
          PrefetchNodeVector(next_nb);
        }
      }
      uint32_t nb_id = nb_data[i];
      if (ep_data[nb_id] == epoch) continue;
      ep_data[nb_id] = epoch;
      if (!alive_[nb_id]) continue;

      float n_dist = DistanceToFast(query, query_inv_norm, query_bq, query_rq, query_pq, nb_id);
      worst_result = result.front().first;

      if (n_dist < worst_result || result.size() < ef) {
        candidates.push_back({n_dist, nb_id});
        std::push_heap(candidates.begin(), candidates.end(), cmp_min);
        result.push_back({n_dist, nb_id});
        std::push_heap(result.begin(), result.end(), cmp_max);
        if (result.size() > ef) {
          std::pop_heap(result.begin(), result.end(), cmp_max);
          result.pop_back();
        }
      }
    }
  }

  std::vector<Pair> out(result.begin(), result.end());
  std::sort(out.begin(), out.end(),
            [](const Pair& a, const Pair& b) { return a.first < b.first; });
  return out;
}

gemini_search::RmVector<uint32_t> HnswIndex::SelectNeighbors(
    const float* query, const uint64_t* query_bq,
    const RabitqMeta* ref_rq_meta,
    uint32_t ref_pq_node,
    const uint32_t* candidates, size_t cand_count,
    size_t max_neighbors) const {
  std::vector<std::pair<float, uint32_t>> scored;
  scored.reserve(cand_count);
  for (size_t idx = 0; idx < cand_count; ++idx) {
    uint32_t id = candidates[idx];
    if (id < alive_.size() && alive_[id]) {
      float d = 0.0f;
      if (quantization_ == VectorQuantization::kPq && ref_pq_node != kInvalidNode) {
        d = pq_storage_.SymmetricDistanceSlots(ref_pq_node, id);
      } else if (quantization_ == VectorQuantization::kRabitq && query_bq && ref_rq_meta) {
        d = RabitqSymmetricDistance(
            query_bq, *ref_rq_meta,
            rabitq_vectors_.data() + static_cast<size_t>(id) * rabitq_words_,
            rabitq_meta_[id], rabitq_d_pad_, rabitq_words_, metric_);
      } else {
        d = DistanceTo(query, query_bq, nullptr, nullptr, id);
      }
      scored.push_back({d, id});
    }
  }
  size_t n = std::min(max_neighbors, scored.size());
  if (n < scored.size()) {
    std::partial_sort(scored.begin(), scored.begin() + static_cast<ptrdiff_t>(n),
                      scored.end(),
                      [](const auto& a, const auto& b) { return a.first < b.first; });
  } else {
    std::sort(scored.begin(), scored.end(),
              [](const auto& a, const auto& b) { return a.first < b.first; });
  }

  gemini_search::RmVector<uint32_t> result;
  result.reserve(n);
  for (size_t i = 0; i < n; i++) {
    result.push_back(scored[i].second);
  }
  return result;
}

void HnswIndex::StoreRerankSlot(uint32_t nid, bool is_new, const float* data) {
  if (rerank_ == VectorRerankType::kFp16) {
    if (is_new) fp16_vectors_.resize(static_cast<size_t>(nid + 1) * dim_);
    uint16_t* dst = fp16_vectors_.data() + static_cast<size_t>(nid) * dim_;
    for (size_t d = 0; d < dim_; d++) dst[d] = Float32ToFloat16(data[d]);
  } else if (rerank_ == VectorRerankType::kSq8) {
    if (is_new) {
      sq8_vectors_.resize(static_cast<size_t>(nid + 1) * dim_);
      sq8_meta_.emplace_back();
    }
    QuantizeSq8(data, dim_, sq8_vectors_.data() + static_cast<size_t>(nid) * dim_,
                sq8_meta_[nid]);
  }
}

void HnswIndex::StoreNodePayload(uint32_t nid, bool is_new, const float* data,
                                 const uint8_t* pq_code, uint16_t pq_cos_inv) {
  if (quantization_ == VectorQuantization::kSq8) {
    if (is_new) {
      sq8_vectors_.resize(static_cast<size_t>(nid + 1) * dim_);
      sq8_meta_.emplace_back();
    }
    QuantizeSq8(data, dim_, sq8_vectors_.data() + static_cast<size_t>(nid) * dim_,
                sq8_meta_[nid]);
  } else if (quantization_ == VectorQuantization::kBq) {
    if (is_new) bq_vectors_.resize(static_cast<size_t>(nid + 1) * bq_words_);
    QuantizeBq(data, dim_, bq_vectors_.data() + static_cast<size_t>(nid) * bq_words_);
    StoreRerankSlot(nid, is_new, data);
  } else if (quantization_ == VectorQuantization::kRabitq) {
    if (is_new) {
      rabitq_vectors_.resize(static_cast<size_t>(nid + 1) * rabitq_words_);
      rabitq_meta_.emplace_back();
    }
    QuantizeRabitq(data, dim_,
                   rabitq_vectors_.data() + static_cast<size_t>(nid) * rabitq_words_,
                   rabitq_meta_[nid]);
    StoreRerankSlot(nid, is_new, data);
  } else if (quantization_ == VectorQuantization::kPq) {
    pq_storage_.WriteSlot(nid, data, pq_code, pq_cos_inv);
    StoreRerankSlot(nid, is_new, data);
  } else {
    if (is_new) {
      vectors_.insert(vectors_.end(), data, data + dim_);
      if (metric_ == DistanceMetric::kCosine) inv_norms_.push_back(ComputeInvNorm(data));
    } else {
      std::memcpy(vectors_.data() + static_cast<size_t>(nid) * dim_, data,
                  dim_ * sizeof(float));
      if (metric_ == DistanceMetric::kCosine) inv_norms_[nid] = ComputeInvNorm(data);
    }
  }
}

gemini_search::RmVector<uint32_t> HnswIndex::PruneNeighborsForNode(
    uint32_t nb_id, const uint32_t* cands, size_t cand_count,
    size_t max_neighbors, std::vector<float>& tmp_nb_vec) const {
  if (quantization_ == VectorQuantization::kPq) {
    return SelectNeighbors(nullptr, nullptr, nullptr, nb_id, cands, cand_count, max_neighbors);
  }
  const float* nb_vec_ptr = nullptr;
  const uint64_t* nb_bq_ptr = nullptr;
  const RabitqMeta* nb_rq_meta = nullptr;
  if (quantization_ == VectorQuantization::kSq8) {
    tmp_nb_vec.resize(dim_);
    DequantizeSq8(sq8_vectors_.data() + static_cast<size_t>(nb_id) * dim_,
                  sq8_meta_[nb_id], dim_, tmp_nb_vec.data());
    nb_vec_ptr = tmp_nb_vec.data();
  } else if (quantization_ == VectorQuantization::kBq) {
    nb_bq_ptr = bq_vectors_.data() + static_cast<size_t>(nb_id) * bq_words_;
  } else if (quantization_ == VectorQuantization::kRabitq) {
    nb_bq_ptr = rabitq_vectors_.data() + static_cast<size_t>(nb_id) * rabitq_words_;
    nb_rq_meta = &rabitq_meta_[nb_id];
  } else {
    nb_vec_ptr = vectors_.data() + static_cast<size_t>(nb_id) * dim_;
  }
  return SelectNeighbors(nb_vec_ptr, nb_bq_ptr, nb_rq_meta, kInvalidNode,
                         cands, cand_count, max_neighbors);
}

void HnswIndex::Add(const std::string& doc_id, const float* data) {
  Remove(doc_id);

  // When PQ is trained, build ADC LUT once and simultaneously encode `data` to halve write cost.
  gemini_search::PqQueryLut data_pq_buf;
  const gemini_search::PqQueryLut* data_pq = nullptr;
  std::vector<uint8_t> pq_code_buf;
  uint16_t pq_cos_inv = 0;
  if (quantization_ == VectorQuantization::kPq && pq_storage_.IsTrained()) {
    pq_code_buf.resize(pq_storage_.CodeBytes());
    pq_storage_.Codebook().BuildQueryLut(data, data_pq_buf, pq_code_buf.data(), &pq_cos_inv);
    data_pq = &data_pq_buf;
  }

  int level = RandomLevel(doc_id);
  uint32_t nid = 0;
  const bool is_new = free_slots_.empty();
  if (!is_new) {
    nid = free_slots_.back();
    free_slots_.pop_back();
    doc_ids_[nid] = doc_id;
    alive_[nid] = 1;
    max_layers_[nid] = level;
    layer0_counts_[nid] = 0;
  } else {
    nid = static_cast<uint32_t>(alive_.size());
    doc_ids_.push_back(doc_id);
    alive_.push_back(1);
    max_layers_.push_back(level);
    layer0_neighbors_.resize(static_cast<size_t>(nid + 1) * m_max0_);
    layer0_counts_.push_back(0);
    upper_slot_.push_back(kInvalidNode);
  }
  if (level > 0) {
    uint32_t uslot = kInvalidNode;
    if (!free_upper_slots_.empty()) {
      uslot = free_upper_slots_.back();
      free_upper_slots_.pop_back();
      upper_neighbors_[uslot].assign(static_cast<size_t>(level), {});
    } else {
      uslot = static_cast<uint32_t>(upper_neighbors_.size());
      upper_neighbors_.emplace_back(static_cast<size_t>(level));
    }
    upper_slot_[nid] = uslot;
  } else {
    upper_slot_[nid] = kInvalidNode;
  }
  StoreNodePayload(nid, is_new, data,
                   pq_code_buf.empty() ? nullptr : pq_code_buf.data(), pq_cos_inv);

  id_to_node_[doc_id] = nid;
  live_count_++;

  if (max_level_ < 0 || entry_point_ == kInvalidNode) {
    entry_point_ = nid;
    max_level_ = level;
    if (pq_auto_train_sync_ && ReadyForPqTrain()) TrainPqSync();
    return;
  }

  uint32_t cur_entry = entry_point_;
  const uint64_t* data_bq =
      (quantization_ == VectorQuantization::kBq)
          ? (bq_vectors_.data() + static_cast<size_t>(nid) * bq_words_)
          : nullptr;
  RabitqQuery data_rq_buf;
  const RabitqQuery* data_rq = nullptr;
  if (quantization_ == VectorQuantization::kRabitq) {
    PrepareRabitqQuery(data, dim_, data_rq_buf);
    data_rq = &data_rq_buf;
  }
  const float data_inv_norm =
      (metric_ == DistanceMetric::kCosine && quantization_ == VectorQuantization::kNone)
          ? inv_norms_[nid]
          : 0.0f;

  for (int lc = max_level_; lc > level; lc--) {
    cur_entry = GreedySearchLayer(data, data_inv_norm, data_bq, data_rq, data_pq, cur_entry, lc);
  }

  std::vector<float> tmp_nb_vec;
  std::vector<uint32_t> tmp_l0_cands;
  for (int lc = std::min(level, max_level_); lc >= 0; lc--) {
    auto candidates = SearchLayer(data, data_inv_norm, data_bq, data_rq, data_pq, cur_entry,
                                  ef_construction_, lc);
    size_t max_conn = (lc == 0) ? m_max0_ : m_;

    gemini_search::RmVector<uint32_t> chosen;
    chosen.reserve(std::min(max_conn, candidates.size()));
    for (const auto& [dist, cid] : candidates) {
      (void)dist;
      if (cid != nid && cid < alive_.size() && alive_[cid]) {
        chosen.push_back(cid);
        if (chosen.size() >= max_conn) break;
      }
    }

    if (lc == 0) {
      uint32_t* dst = Layer0Data(nid);
      if (!chosen.empty()) {
        std::memcpy(dst, chosen.data(), chosen.size() * sizeof(uint32_t));
      }
      layer0_counts_[nid] = static_cast<uint16_t>(chosen.size());

      for (uint32_t nb_id : chosen) {
        if (!alive_[nb_id]) continue;
        uint16_t cnt = layer0_counts_[nb_id];
        uint32_t* nb_dst = Layer0Data(nb_id);
        if (cnt < m_max0_) {
          nb_dst[cnt] = nid;
          layer0_counts_[nb_id] = static_cast<uint16_t>(cnt + 1);
        } else {
          tmp_l0_cands.resize(static_cast<size_t>(cnt) + 1);
          std::memcpy(tmp_l0_cands.data(), nb_dst, static_cast<size_t>(cnt) * sizeof(uint32_t));
          tmp_l0_cands[cnt] = nid;
          auto pruned = PruneNeighborsForNode(
              nb_id, tmp_l0_cands.data(), tmp_l0_cands.size(), m_max0_, tmp_nb_vec);
          if (!pruned.empty()) {
            std::memcpy(nb_dst, pruned.data(), pruned.size() * sizeof(uint32_t));
          }
          layer0_counts_[nb_id] = static_cast<uint16_t>(pruned.size());
        }
      }
    } else {
      auto* nid_upper = UpperLayerNeighborsMut(nid, lc);
      if (nid_upper) *nid_upper = chosen;

      for (uint32_t nb_id : chosen) {
        if (!alive_[nb_id]) continue;
        auto* nb_list_ptr = UpperLayerNeighborsMut(nb_id, lc);
        if (!nb_list_ptr) continue;
        auto& nb_list = *nb_list_ptr;
        nb_list.push_back(nid);

        if (nb_list.size() > max_conn) {
          nb_list = PruneNeighborsForNode(
              nb_id, nb_list.data(), nb_list.size(), max_conn, tmp_nb_vec);
        }
      }
    }

    if (!candidates.empty()) cur_entry = candidates[0].second;
  }

  if (level > max_level_) {
    entry_point_ = nid;
    max_level_ = level;
  }
  if (pq_auto_train_sync_ && ReadyForPqTrain()) {
    TrainPqSync();
  }
}

bool HnswIndex::Remove(const std::string& doc_id) {
  auto it = id_to_node_.find(doc_id);
  if (it == id_to_node_.end()) return false;

  uint32_t nid = it->second;
  id_to_node_.erase(it);

  // Unlink nid from Layer 0 neighbors
  const uint32_t* l0_nbs = Layer0Data(nid);
  const uint16_t l0_cnt = layer0_counts_[nid];
  for (uint16_t i = 0; i < l0_cnt; ++i) {
    uint32_t nb_id = l0_nbs[i];
    if (!alive_[nb_id]) continue;
    uint32_t* nb_arr = Layer0Data(nb_id);
    uint16_t& nb_cnt = layer0_counts_[nb_id];
    uint16_t w = 0;
    for (uint16_t r = 0; r < nb_cnt; ++r) {
      if (nb_arr[r] != nid) nb_arr[w++] = nb_arr[r];
    }
    nb_cnt = w;
  }
  layer0_counts_[nid] = 0;

  // Unlink nid from upper layers (lc >= 1)
  int node_max_layer = max_layers_[nid];
  if (node_max_layer > 0 && upper_slot_[nid] != kInvalidNode) {
    uint32_t uslot = upper_slot_[nid];
    for (int lc = 1; lc <= node_max_layer; lc++) {
      if (static_cast<size_t>(lc - 1) >= upper_neighbors_[uslot].size()) break;
      for (uint32_t nb_id : upper_neighbors_[uslot][static_cast<size_t>(lc - 1)]) {
        if (!alive_[nb_id]) continue;
        auto* nb_list_ptr = UpperLayerNeighborsMut(nb_id, lc);
        if (!nb_list_ptr) continue;
        auto& nb_list = *nb_list_ptr;
        nb_list.erase(std::remove(nb_list.begin(), nb_list.end(), nid), nb_list.end());
      }
    }
    gemini_search::RmVector<gemini_search::RmVector<uint32_t>>().swap(upper_neighbors_[uslot]);
    free_upper_slots_.push_back(uslot);
    upper_slot_[nid] = kInvalidNode;
  }

  alive_[nid] = 0;
  std::string().swap(doc_ids_[nid]);
  free_slots_.push_back(nid);
  live_count_--;

  if (live_count_ == 0) {
    ResetNodesKeepCodebook();
    return true;
  }

  if (nid == entry_point_) {
    uint32_t best_id = kInvalidNode;
    int best_layer = -1;
    for (uint32_t i = 0; i < alive_.size(); i++) {
      if (alive_[i] && max_layers_[i] > best_layer) {
        best_layer = max_layers_[i];
        best_id = i;
      }
    }
    entry_point_ = best_id;
    max_level_ = best_layer;
  }

  // Amortized O(1) online tombstone compaction: when >= 50% of slots are tombstones
  // (and total slots >= 256), compact dense vector/graph arrays in O(N) so deleted
  // vector memory is reclaimed back to ValkeyModule_Free / jemalloc.
  if (alive_.size() >= 256 && free_slots_.size() * 2 >= alive_.size()) {
    Compact();
  }

  return true;
}

void HnswIndex::CopyNodePayload(
    uint32_t ni, size_t old_i,
    gemini_search::RmVector<float>& new_vectors,
    gemini_search::RmVector<float>& new_inv_norms,
    gemini_search::RmVector<uint8_t>& new_sq8_vectors,
    gemini_search::RmVector<Sq8Meta>& new_sq8_meta,
    gemini_search::RmVector<uint16_t>& new_fp16_vectors,
    gemini_search::RmVector<uint64_t>& new_bq_vectors,
    gemini_search::RmVector<uint64_t>& new_rabitq_vectors,
    gemini_search::RmVector<RabitqMeta>& new_rabitq_meta,
    gemini_search::PqVectorStorage& new_pq) const {
  if (quantization_ == VectorQuantization::kNone) {
    std::memcpy(new_vectors.data() + static_cast<size_t>(ni) * dim_,
                vectors_.data() + old_i * dim_, dim_ * sizeof(float));
    if (metric_ == DistanceMetric::kCosine) new_inv_norms[ni] = inv_norms_[old_i];
    return;
  }
  if (quantization_ == VectorQuantization::kSq8) {
    std::memcpy(new_sq8_vectors.data() + static_cast<size_t>(ni) * dim_,
                sq8_vectors_.data() + old_i * dim_, dim_ * sizeof(uint8_t));
    new_sq8_meta[ni] = sq8_meta_[old_i];
    return;
  }
  if (quantization_ == VectorQuantization::kBq) {
    std::memcpy(new_bq_vectors.data() + static_cast<size_t>(ni) * bq_words_,
                bq_vectors_.data() + old_i * bq_words_, bq_words_ * sizeof(uint64_t));
  } else if (quantization_ == VectorQuantization::kRabitq) {
    std::memcpy(new_rabitq_vectors.data() + static_cast<size_t>(ni) * rabitq_words_,
                rabitq_vectors_.data() + old_i * rabitq_words_,
                rabitq_words_ * sizeof(uint64_t));
    new_rabitq_meta[ni] = rabitq_meta_[old_i];
  } else if (quantization_ == VectorQuantization::kPq) {
    new_pq.CopySlotFrom(pq_storage_, ni, old_i);
  }
  if (rerank_ == VectorRerankType::kFp16) {
    std::memcpy(new_fp16_vectors.data() + static_cast<size_t>(ni) * dim_,
                fp16_vectors_.data() + old_i * dim_, dim_ * sizeof(uint16_t));
  } else if (rerank_ == VectorRerankType::kSq8) {
    std::memcpy(new_sq8_vectors.data() + static_cast<size_t>(ni) * dim_,
                sq8_vectors_.data() + old_i * dim_, dim_ * sizeof(uint8_t));
    new_sq8_meta[ni] = sq8_meta_[old_i];
  }
}

void HnswIndex::Compact() {
  if (live_count_ == 0) {
    ResetNodesKeepCodebook();
    return;
  }
  if (free_slots_.empty()) return;

  const size_t old_n = alive_.size();
  std::vector<uint32_t> old_to_new(old_n, kInvalidNode);
  uint32_t next_id = 0;
  for (size_t i = 0; i < old_n; ++i) {
    if (alive_[i]) old_to_new[i] = next_id++;
  }
  const size_t new_n = static_cast<size_t>(next_id);
  if (new_n == 0) {
    ResetNodesKeepCodebook();
    return;
  }

  gemini_search::RmVector<float> new_vectors;
  gemini_search::RmVector<float> new_inv_norms;
  gemini_search::RmVector<uint8_t> new_sq8_vectors;
  gemini_search::RmVector<Sq8Meta> new_sq8_meta;
  gemini_search::RmVector<uint16_t> new_fp16_vectors;
  gemini_search::RmVector<uint64_t> new_bq_vectors;
  gemini_search::RmVector<uint64_t> new_rabitq_vectors;
  gemini_search::RmVector<RabitqMeta> new_rabitq_meta;
  gemini_search::PqVectorStorage new_pq;

  if (quantization_ == VectorQuantization::kNone) {
    new_vectors.resize(new_n * dim_);
    if (metric_ == DistanceMetric::kCosine) new_inv_norms.resize(new_n);
  } else if (quantization_ == VectorQuantization::kSq8) {
    new_sq8_vectors.resize(new_n * dim_);
    new_sq8_meta.resize(new_n);
  } else if (quantization_ == VectorQuantization::kBq) {
    new_bq_vectors.resize(new_n * bq_words_);
  } else if (quantization_ == VectorQuantization::kRabitq) {
    new_rabitq_vectors.resize(new_n * rabitq_words_);
    new_rabitq_meta.resize(new_n);
  } else if (quantization_ == VectorQuantization::kPq) {
    new_pq.BeginCompactedFrom(pq_storage_, new_n);
  }
  if (rerank_ == VectorRerankType::kFp16) {
    new_fp16_vectors.resize(new_n * dim_);
  } else if (rerank_ == VectorRerankType::kSq8) {
    new_sq8_vectors.resize(new_n * dim_);
    new_sq8_meta.resize(new_n);
  }

  gemini_search::RmVector<std::string> new_doc_ids(new_n);
  gemini_search::RmVector<uint8_t> new_alive(new_n, 1);
  gemini_search::RmVector<int> new_max_layers(new_n, 0);
  gemini_search::RmVector<uint32_t> new_layer0_neighbors(new_n * m_max0_, 0);
  gemini_search::RmVector<uint16_t> new_layer0_counts(new_n, 0);
  gemini_search::RmVector<uint32_t> new_upper_slot(new_n, kInvalidNode);
  gemini_search::RmVector<gemini_search::RmVector<gemini_search::RmVector<uint32_t>>>
      new_upper_neighbors;
  gemini_search::RmUnorderedMap<std::string, uint32_t> new_id_to_node;
  new_id_to_node.reserve(new_n);

  for (size_t old_i = 0; old_i < old_n; ++old_i) {
    uint32_t ni = old_to_new[old_i];
    if (ni == kInvalidNode) continue;

    CopyNodePayload(ni, old_i, new_vectors, new_inv_norms, new_sq8_vectors, new_sq8_meta,
                    new_fp16_vectors, new_bq_vectors, new_rabitq_vectors, new_rabitq_meta,
                    new_pq);

    new_doc_ids[ni] = std::move(doc_ids_[old_i]);
    new_id_to_node.emplace(new_doc_ids[ni], ni);
    new_max_layers[ni] = max_layers_[old_i];

    // Remap Layer 0 neighbors into contiguous new_layer0_neighbors
    const uint32_t* src_l0 = Layer0Data(static_cast<uint32_t>(old_i));
    const uint16_t src_l0_cnt = layer0_counts_[old_i];
    uint32_t* dst_l0 = new_layer0_neighbors.data() + static_cast<size_t>(ni) * m_max0_;
    uint16_t w = 0;
    for (uint16_t j = 0; j < src_l0_cnt; ++j) {
      uint32_t old_nb = src_l0[j];
      if (old_nb < old_n && old_to_new[old_nb] != kInvalidNode && w < m_max0_) {
        dst_l0[w++] = old_to_new[old_nb];
      }
    }
    new_layer0_counts[ni] = w;

    // Remap upper layers (lc >= 1) only if node had upper layers
    uint32_t old_uslot = upper_slot_[old_i];
    if (old_uslot != kInvalidNode && old_uslot < upper_neighbors_.size() &&
        !upper_neighbors_[old_uslot].empty()) {
      uint32_t new_uslot = static_cast<uint32_t>(new_upper_neighbors.size());
      new_upper_slot[ni] = new_uslot;
      new_upper_neighbors.emplace_back(upper_neighbors_[old_uslot].size());
      auto& dst_layers = new_upper_neighbors[new_uslot];
      for (size_t idx = 0; idx < upper_neighbors_[old_uslot].size(); ++idx) {
        const auto& src_nb = upper_neighbors_[old_uslot][idx];
        auto& dst_nb = dst_layers[idx];
        dst_nb.reserve(src_nb.size());
        for (uint32_t old_nb : src_nb) {
          if (old_nb < old_n && old_to_new[old_nb] != kInvalidNode) {
            dst_nb.push_back(old_to_new[old_nb]);
          }
        }
      }
    }
  }

  vectors_.swap(new_vectors);
  inv_norms_.swap(new_inv_norms);
  sq8_vectors_.swap(new_sq8_vectors);
  sq8_meta_.swap(new_sq8_meta);
  fp16_vectors_.swap(new_fp16_vectors);
  bq_vectors_.swap(new_bq_vectors);
  rabitq_vectors_.swap(new_rabitq_vectors);
  rabitq_meta_.swap(new_rabitq_meta);
  if (quantization_ == VectorQuantization::kPq) pq_storage_ = std::move(new_pq);
  doc_ids_.swap(new_doc_ids);
  alive_.swap(new_alive);
  max_layers_.swap(new_max_layers);
  layer0_neighbors_.swap(new_layer0_neighbors);
  layer0_counts_.swap(new_layer0_counts);
  upper_slot_.swap(new_upper_slot);
  upper_neighbors_.swap(new_upper_neighbors);
  gemini_search::RmVector<uint32_t>().swap(free_upper_slots_);
  id_to_node_.swap(new_id_to_node);
  gemini_search::RmVector<uint32_t>().swap(free_slots_);
  live_count_ = new_n;

  if (entry_point_ < old_n && old_to_new[entry_point_] != kInvalidNode) {
    entry_point_ = old_to_new[entry_point_];
  } else {
    uint32_t best_id = kInvalidNode;
    int best_layer = -1;
    for (uint32_t i = 0; i < new_n; ++i) {
      if (max_layers_[i] > best_layer) {
        best_layer = max_layers_[i];
        best_id = i;
      }
    }
    entry_point_ = best_id;
    max_level_ = best_layer;
  }
}

std::vector<KnnResult> HnswIndex::KnnQuery(const float* query, size_t k) const {
  return KnnQueryEf(query, k, ef_runtime_, 0);
}

std::vector<KnnResult> HnswIndex::KnnQueryEf(const float* query, size_t k,
                                              size_t ef_runtime,
                                              size_t oversample) const {
  if (live_count_ == 0 || entry_point_ == kInvalidNode || k == 0) return {};

  BqQueryBuf qbq;
  qbq.Init(query, dim_, bq_words_, quantization_);
  RabitqQuery qrq_buf;
  const RabitqQuery* qrq = nullptr;
  if (quantization_ == VectorQuantization::kRabitq) {
    PrepareRabitqQuery(query, dim_, qrq_buf);
    qrq = &qrq_buf;
  }
  gemini_search::PqQueryLut qpq_buf;
  const gemini_search::PqQueryLut* qpq = nullptr;
  if (quantization_ == VectorQuantization::kPq && pq_storage_.IsTrained()) {
    pq_storage_.Codebook().BuildQueryLut(query, qpq_buf);
    qpq = &qpq_buf;
  }
  const float q_inv_norm = ComputeInvNorm(query);

  uint32_t cur = entry_point_;
  for (int lc = max_level_; lc > 0; lc--) {
    cur = GreedySearchLayer(query, q_inv_norm, qbq.ptr, qrq, qpq, cur, lc);
  }

  const bool do_rerank = ShouldRerankNow();
  const size_t req_ef = (ef_runtime > 0) ? ef_runtime : ef_runtime_;
  size_t ef = std::max(req_ef, k);
  size_t rerank_k = k;
  if (do_rerank) {
    size_t os = (oversample > 0) ? oversample : bq_oversample_;
    size_t cand_k = std::min(live_count_, std::max(k, k * os));
    if (ef_runtime > 0) {
      // Scale both coarse search and rerank pool smoothly with EF_RUNTIME so
      // EF_RUNTIME sweeps trade QPS vs Recall monotonically without clamping to cand_k.
      size_t scale = std::max<size_t>(2, (os + 3) / 4);
      ef = std::min(live_count_, std::max(k, req_ef * scale));
      rerank_k = std::min(live_count_, std::max(k, ef));
    } else {
      ef = std::min(live_count_, std::max(req_ef, cand_k));
      rerank_k = std::min(cand_k, ef);
    }
  }

  auto candidates = SearchLayer(query, q_inv_norm, qbq.ptr, qrq, qpq, cur, ef, 0);
  // Deletions can isolate a component. As in filtered KNN, fall back only
  // when traversal could not fill the requested page with live vectors.
  if (candidates.size() < std::min(k, live_count_) && !gemini_search::IsQueryTimedOut()) {
    return ScanKnn(query, std::min(k, live_count_), nullptr, candidates);
  }

  if (do_rerank) {
    std::vector<KnnResult> reranked;
    reranked.reserve(std::min(rerank_k, candidates.size()));
    for (const auto& [dist, nid] : candidates) {
      (void)dist;
      if (alive_[nid]) {
        reranked.push_back({doc_ids_[nid], RerankDistanceTo(query, nid)});
        if (reranked.size() >= rerank_k) break;
      }
    }
    size_t n = std::min(k, reranked.size());
    std::partial_sort(reranked.begin(),
                      reranked.begin() + static_cast<ptrdiff_t>(n),
                      reranked.end(),
                      [](const KnnResult& a, const KnnResult& b) {
                        return a.score < b.score;
                      });
    reranked.resize(n);
    return reranked;
  }

  std::vector<KnnResult> results;
  results.reserve(std::min(k, candidates.size()));
  for (const auto& [dist, nid] : candidates) {
    if (alive_[nid]) {
      results.push_back({doc_ids_[nid], dist});
      if (results.size() >= k) break;
    }
  }
  return results;
}

std::vector<KnnResult> HnswIndex::RangeQuery(const float* query,
                                              float radius) const {
  BqQueryBuf qbq;
  qbq.Init(query, dim_, bq_words_, quantization_);
  RabitqQuery qrq_buf;
  const RabitqQuery* qrq = nullptr;
  if (quantization_ == VectorQuantization::kRabitq) {
    PrepareRabitqQuery(query, dim_, qrq_buf);
    qrq = &qrq_buf;
  }
  gemini_search::PqQueryLut qpq_buf;
  const gemini_search::PqQueryLut* qpq = nullptr;
  if (quantization_ == VectorQuantization::kPq && pq_storage_.IsTrained()) {
    pq_storage_.Codebook().BuildQueryLut(query, qpq_buf);
    qpq = &qpq_buf;
  }

  std::vector<KnnResult> results;
  for (uint32_t i = 0; i < alive_.size(); i++) {
    if (!alive_[i]) continue;
    float score = DistanceTo(query, qbq.ptr, qrq, qpq, i);
    if (score <= radius) {
      results.push_back({doc_ids_[i], score});
    }
  }
  std::sort(results.begin(), results.end(),
            [](const KnnResult& a, const KnnResult& b) {
              if (a.score != b.score) return a.score < b.score;
              return a.doc_id < b.doc_id;
            });
  return results;
}

std::vector<KnnResult> HnswIndex::ScanKnn(
    const float* query, size_t k, const std::vector<uint32_t>* allowed,
    std::vector<std::pair<float, uint32_t>>& topk) const {
  using Pair = std::pair<float, uint32_t>;
  auto cmp_max = [](const Pair& a, const Pair& b) { return a.first < b.first; };
  const bool do_rerank = ShouldRerankNow();
  const float q_inv_norm = ComputeInvNorm(query);
  BqQueryBuf qbq;
  RabitqQuery qrq_buf;
  const RabitqQuery* qrq = nullptr;
  gemini_search::PqQueryLut qpq_buf;
  const gemini_search::PqQueryLut* qpq = nullptr;
  if (!do_rerank) {
    qbq.Init(query, dim_, bq_words_, quantization_);
    if (quantization_ == VectorQuantization::kRabitq) {
      PrepareRabitqQuery(query, dim_, qrq_buf);
      qrq = &qrq_buf;
    } else if (quantization_ == VectorQuantization::kPq && pq_storage_.IsTrained()) {
      pq_storage_.Codebook().BuildQueryLut(query, qpq_buf);
      qpq = &qpq_buf;
    }
  }

  topk.clear();
  topk.reserve(std::min(k, allowed ? allowed->size() : live_count_));
  const size_t slots = allowed ? allowed->size() : alive_.size();
  for (size_t i = 0; i < slots; ++i) {
    if ((i & 255) == 0 && gemini_search::IsQueryTimedOut()) break;
    if (allowed && i + 2 < slots) PrefetchNodeVector((*allowed)[i + 2]);
    uint32_t nid = allowed ? (*allowed)[i] : static_cast<uint32_t>(i);
    if (!alive_[nid]) continue;
    float d = do_rerank ? RerankDistanceTo(query, nid)
                        : DistanceToFast(query, q_inv_norm, qbq.ptr, qrq, qpq, nid);
    if (topk.size() < k) {
      topk.push_back({d, nid});
      if (topk.size() == k) {
        std::make_heap(topk.begin(), topk.end(), cmp_max);
      }
    } else if (d < topk.front().first) {
      std::pop_heap(topk.begin(), topk.end(), cmp_max);
      topk.back() = {d, nid};
      std::push_heap(topk.begin(), topk.end(), cmp_max);
    }
  }
  std::sort(topk.begin(), topk.end(),
            [](const Pair& a, const Pair& b) { return a.first < b.first; });
  std::vector<KnnResult> results;
  results.reserve(topk.size());
  for (const auto& [dist, nid] : topk) {
    results.push_back({doc_ids_[nid], dist});
  }
  return results;
}

std::vector<KnnResult> HnswIndex::KnnQueryFiltered(
    const float* query, size_t k,
    const std::vector<std::string>& candidates,
    size_t ef_runtime, size_t oversample) const {
  if (live_count_ == 0 || entry_point_ == kInvalidNode || k == 0 || candidates.empty()) {
    return {};
  }
  k = std::min({k, live_count_, candidates.size()});

  const bool do_rerank = ShouldRerankNow();
  const float q_inv_norm = ComputeInvNorm(query);

  using Pair = std::pair<float, uint32_t>;
  auto cmp_min = [](const Pair& a, const Pair& b) { return a.first > b.first; };
  auto cmp_max = [](const Pair& a, const Pair& b) { return a.first < b.first; };

  // Thread-local zero-allocation buffers for filtered search
  struct ThreadFilteredBuf {
    std::vector<uint64_t> allowed_bits;
    std::vector<uint32_t> touched_words;
    std::vector<uint32_t> valid_nids;
    std::vector<uint32_t> visited_epoch;
    uint32_t cur_epoch = 0;
    std::vector<Pair> frontier;
    std::vector<Pair> filtered;

    void PrepareAllowed(size_t n_nodes) {
      size_t n_words = (n_nodes + 63U) >> 6;
      if (allowed_bits.size() < n_words) {
        allowed_bits.resize(n_words, 0ULL);
      }
      for (uint32_t w : touched_words) {
        allowed_bits[w] = 0ULL;
      }
      touched_words.clear();
      valid_nids.clear();
    }

    inline bool MarkAllowed(uint32_t nid) {
      uint32_t w = nid >> 6;
      uint64_t mask = 1ULL << (nid & 63U);
      uint64_t prev = allowed_bits[w];
      if (prev & mask) return false;
      if (prev == 0ULL) touched_words.push_back(w);
      allowed_bits[w] = prev | mask;
      return true;
    }

    inline bool IsAllowed(uint32_t nid) const {
      return ((allowed_bits[nid >> 6] >> (nid & 63U)) & 1ULL) != 0ULL;
    }

    uint32_t NextVisitedEpoch(size_t n_nodes) {
      if (visited_epoch.size() < n_nodes) visited_epoch.resize(n_nodes, 0);
      if (cur_epoch == std::numeric_limits<uint32_t>::max()) {
        std::fill(visited_epoch.begin(), visited_epoch.end(), 0);
        cur_epoch = 1;
      } else {
        cur_epoch++;
      }
      return cur_epoch;
    }
  };
  thread_local ThreadFilteredBuf fb;

  // Adaptive selectivity threshold:
  // With 4-way SIMD dot product + zero-string-copy top-k heap, direct brute-force over
  // up to 768 candidates (or < 8% selectivity) is both faster and 100% exact.
  constexpr size_t kBruteForceMaxCands = 768;
  constexpr size_t kMinGraphSizeForFilteredHnsw = 1024;
  constexpr double kMinSelectivityForFilteredHnsw = 0.08;

  double est_selectivity =
      static_cast<double>(std::min(candidates.size(), live_count_)) /
      static_cast<double>(live_count_);
  if (live_count_ < kMinGraphSizeForFilteredHnsw ||
      candidates.size() <= kBruteForceMaxCands ||
      est_selectivity < kMinSelectivityForFilteredHnsw) {
    fb.valid_nids.clear();
    fb.valid_nids.reserve(candidates.size());
    for (const auto& doc_id : candidates) {
      auto it = id_to_node_.find(doc_id);
      if (it == id_to_node_.end()) continue;
      uint32_t nid = it->second;
      if (nid < alive_.size() && alive_[nid]) {
        fb.valid_nids.push_back(nid);
      }
    }
    return ScanKnn(query, k, &fb.valid_nids, fb.filtered);
  }

  fb.PrepareAllowed(alive_.size());
  for (const auto& doc_id : candidates) {
    auto it = id_to_node_.find(doc_id);
    if (it == id_to_node_.end()) continue;
    uint32_t nid = it->second;
    if (nid < alive_.size() && alive_[nid] && fb.MarkAllowed(nid)) {
      fb.valid_nids.push_back(nid);
    }
  }
  const size_t valid_cands = fb.valid_nids.size();
  if (valid_cands == 0) return {};

  double actual_sel = static_cast<double>(valid_cands) / static_cast<double>(live_count_);
  if (valid_cands <= kBruteForceMaxCands || actual_sel < kMinSelectivityForFilteredHnsw) {
    return ScanKnn(query, k, &fb.valid_nids, fb.filtered);
  }

  // Filtered HNSW graph traversal with compact uint64_t L1-resident allowed bitset
  BqQueryBuf qbq;
  qbq.Init(query, dim_, bq_words_, quantization_);
  RabitqQuery qrq_buf;
  const RabitqQuery* qrq = nullptr;
  if (quantization_ == VectorQuantization::kRabitq) {
    PrepareRabitqQuery(query, dim_, qrq_buf);
    qrq = &qrq_buf;
  }
  gemini_search::PqQueryLut qpq_buf;
  const gemini_search::PqQueryLut* qpq = nullptr;
  if (quantization_ == VectorQuantization::kPq && pq_storage_.IsTrained()) {
    pq_storage_.Codebook().BuildQueryLut(query, qpq_buf);
    qpq = &qpq_buf;
  }

  uint32_t cur = entry_point_;
  for (int lc = max_level_; lc > 0; lc--) {
    cur = GreedySearchLayer(query, q_inv_norm, qbq.ptr, qrq, qpq, cur, lc);
  }

  size_t cand_k = k;
  if (do_rerank) {
    size_t os = (oversample > 0) ? oversample : bq_oversample_;
    cand_k = std::min(valid_cands, std::max(k, k * os));
  } else {
    cand_k = std::min(valid_cands, k);
  }
  size_t target_ef = std::max(ef_runtime > 0 ? ef_runtime : ef_runtime_, cand_k);
  size_t max_expansions = static_cast<size_t>(
      std::ceil(static_cast<double>(target_ef) / std::max(actual_sel, 0.05)));
  max_expansions = std::min(live_count_, std::max(max_expansions * 2, target_ef * 4));

  auto& frontier = fb.frontier;
  auto& filtered = fb.filtered;
  frontier.clear();
  filtered.clear();

  const uint32_t visit_epoch = fb.NextVisitedEpoch(alive_.size());
  uint32_t* vis_data = fb.visited_epoch.data();
  float entry_dist =
      alive_[cur]
          ? DistanceToFast(query, q_inv_norm, qbq.ptr, qrq, qpq, cur)
          : std::numeric_limits<float>::max();
  frontier.push_back({entry_dist, cur});
  vis_data[cur] = visit_epoch;
  if (fb.IsAllowed(cur)) {
    filtered.push_back({entry_dist, cur});
  }

  size_t expanded = 0;
  while (!frontier.empty() && expanded < max_expansions) {
    std::pop_heap(frontier.begin(), frontier.end(), cmp_min);
    auto [c_dist, c_id] = frontier.back();
    frontier.pop_back();
    expanded++;

    if (filtered.size() >= target_ef && c_dist > filtered.front().first) {
      break;
    }

    const size_t n_nb = layer0_counts_[c_id];
    if (n_nb == 0) continue;
    const uint32_t* nb_data = Layer0Data(c_id);
    if (!frontier.empty()) {
      __builtin_prefetch(Layer0Data(frontier.front().second), 0, 1);
    }

    for (size_t i = 0; i < n_nb; ++i) {
      if (i + 2 < n_nb) {
        __builtin_prefetch(vis_data + nb_data[i + 2], 0, 1);
      }
      if (i + 1 < n_nb) {
        uint32_t next_nb = nb_data[i + 1];
        if (vis_data[next_nb] != visit_epoch) {
          PrefetchNodeVector(next_nb);
        }
      }
      uint32_t nb_id = nb_data[i];
      if (vis_data[nb_id] == visit_epoch) continue;
      vis_data[nb_id] = visit_epoch;
      if (!alive_[nb_id]) continue;

      float n_dist = DistanceToFast(query, q_inv_norm, qbq.ptr, qrq, qpq, nb_id);
      if (filtered.size() < target_ef || n_dist < filtered.front().first) {
        frontier.push_back({n_dist, nb_id});
        std::push_heap(frontier.begin(), frontier.end(), cmp_min);
        if (fb.IsAllowed(nb_id)) {
          filtered.push_back({n_dist, nb_id});
          std::push_heap(filtered.begin(), filtered.end(), cmp_max);
          if (filtered.size() > target_ef) {
            std::pop_heap(filtered.begin(), filtered.end(), cmp_max);
            filtered.pop_back();
          }
        }
      }
    }
  }

  // Fallback to exact brute-force if disconnected graph yielded fewer than min(k, valid_cands)
  if (filtered.size() < std::min(k, valid_cands)) {
    return ScanKnn(query, k, &fb.valid_nids, fb.filtered);
  }

  std::sort(filtered.begin(), filtered.end(),
            [](const Pair& a, const Pair& b) { return a.first < b.first; });

  if (do_rerank) {
    std::vector<KnnResult> reranked;
    reranked.reserve(std::min(cand_k, filtered.size()));
    for (const auto& [dist, nid] : filtered) {
      (void)dist;
      reranked.push_back({doc_ids_[nid], RerankDistanceTo(query, nid)});
      if (reranked.size() >= cand_k) break;
    }
    size_t n = std::min(k, reranked.size());
    std::partial_sort(reranked.begin(),
                      reranked.begin() + static_cast<ptrdiff_t>(n),
                      reranked.end(),
                      [](const KnnResult& a, const KnnResult& b) {
                        return a.score < b.score;
                      });
    reranked.resize(n);
    return reranked;
  }

  std::vector<KnnResult> results;
  results.reserve(std::min(k, filtered.size()));
  for (const auto& [dist, nid] : filtered) {
    results.push_back({doc_ids_[nid], dist});
    if (results.size() >= k) break;
  }
  return results;
}

size_t HnswIndex::Size() const { return live_count_; }
size_t HnswIndex::Dim() const { return dim_; }
DistanceMetric HnswIndex::Metric() const { return metric_; }
size_t HnswIndex::M() const { return m_; }
size_t HnswIndex::EfConstruction() const { return ef_construction_; }
size_t HnswIndex::EfRuntime() const { return ef_runtime_; }
void HnswIndex::SetEfRuntime(size_t ef) { ef_runtime_ = ef; }

size_t HnswIndex::GraphMemoryBytes() const {
  size_t bytes = layer0_neighbors_.capacity() * sizeof(uint32_t) +
                 layer0_counts_.capacity() * sizeof(uint16_t) +
                 upper_slot_.capacity() * sizeof(uint32_t) +
                 upper_neighbors_.capacity() * sizeof(upper_neighbors_[0]) +
                 free_upper_slots_.capacity() * sizeof(uint32_t) +
                 alive_.capacity() * sizeof(uint8_t) +
                 max_layers_.capacity() * sizeof(int);
  for (const auto& layers : upper_neighbors_) {
    bytes += layers.capacity() * sizeof(layers[0]);
    for (const auto& nb_vec : layers) {
      bytes += nb_vec.capacity() * sizeof(uint32_t);
    }
  }
  return bytes;
}

size_t HnswIndex::MemoryBytes() const {
  size_t bytes = GraphMemoryBytes() +
                 vectors_.capacity() * sizeof(float) +
                 inv_norms_.capacity() * sizeof(float) +
                 sq8_vectors_.capacity() * sizeof(uint8_t) +
                 sq8_meta_.capacity() * sizeof(Sq8Meta) +
                 fp16_vectors_.capacity() * sizeof(uint16_t) +
                 bq_vectors_.capacity() * sizeof(uint64_t) +
                 rabitq_vectors_.capacity() * sizeof(uint64_t) +
                 rabitq_meta_.capacity() * sizeof(RabitqMeta);
  if (quantization_ == VectorQuantization::kPq) {
    bytes += pq_storage_.MemoryBytes();
  }
  return bytes;
}

void HnswIndex::ResetNodesKeepCodebook() {
  gemini_search::RmVector<float>().swap(vectors_);
  gemini_search::RmVector<float>().swap(inv_norms_);
  gemini_search::RmVector<uint8_t>().swap(sq8_vectors_);
  gemini_search::RmVector<Sq8Meta>().swap(sq8_meta_);
  gemini_search::RmVector<uint16_t>().swap(fp16_vectors_);
  gemini_search::RmVector<uint64_t>().swap(bq_vectors_);
  gemini_search::RmVector<uint64_t>().swap(rabitq_vectors_);
  gemini_search::RmVector<RabitqMeta>().swap(rabitq_meta_);
  if (quantization_ == VectorQuantization::kPq) pq_storage_.ClearSlotsKeepCodebook();
  gemini_search::RmVector<std::string>().swap(doc_ids_);
  gemini_search::RmVector<uint8_t>().swap(alive_);
  gemini_search::RmVector<int>().swap(max_layers_);
  gemini_search::RmVector<uint32_t>().swap(layer0_neighbors_);
  gemini_search::RmVector<uint16_t>().swap(layer0_counts_);
  gemini_search::RmVector<uint32_t>().swap(upper_slot_);
  gemini_search::RmVector<gemini_search::RmVector<gemini_search::RmVector<uint32_t>>>().swap(
      upper_neighbors_);
  gemini_search::RmVector<uint32_t>().swap(free_upper_slots_);
  gemini_search::RmVector<uint32_t>().swap(free_slots_);
  gemini_search::RmUnorderedMap<std::string, uint32_t>().swap(id_to_node_);
  entry_point_ = kInvalidNode;
  max_level_ = -1;
  live_count_ = 0;
}

void HnswIndex::Clear() {
  ResetNodesKeepCodebook();
  if (quantization_ == VectorQuantization::kPq) pq_storage_.Clear();
}

namespace {

constexpr uint32_t kHnswGraphMagic = 0x57534E48u;  // "HNSW"
constexpr uint32_t kHnswGraphVersion = 3u;
constexpr uint32_t kMaxHnswRdbNodes = 100000000u;
constexpr int32_t kMaxHnswRdbLevel = 32;

template <typename T>
void AppendPod(std::string& out, const T& val) {
  const char* p = reinterpret_cast<const char*>(&val);
  out.append(p, sizeof(T));
}

template <typename T>
bool ReadPod(const char* data, size_t len, size_t& pos, T& out) {
  if (pos > len || len - pos < sizeof(T)) return false;
  std::memcpy(&out, data + pos, sizeof(T));
  pos += sizeof(T);
  return true;
}

bool ReadBytes(const char* data, size_t len, size_t& pos, void* dst, size_t n) {
  if (pos > len || len - pos < n) return false;
  if (n > 0) std::memcpy(dst, data + pos, n);
  pos += n;
  return true;
}

bool ReadSq8Payload(const char* data, size_t len, size_t& pos, size_t dim,
                    uint8_t* dst, Sq8Meta& meta) {
  float mv = 0.0f, sc = 0.0f;
  if (!ReadPod(data, len, pos, mv) || !ReadPod(data, len, pos, sc)) return false;
  if (!std::isfinite(mv) || !std::isfinite(sc) || sc < 0.0f) return false;
  meta = Sq8Meta{mv, sc};
  return ReadBytes(data, len, pos, dst, dim * sizeof(uint8_t));
}

bool ReadRerankPayload(VectorRerankType rerank, uint32_t nid, size_t dim,
                       const char* data, size_t len, size_t& pos,
                       gemini_search::RmVector<uint16_t>& new_fp16,
                       gemini_search::RmVector<uint8_t>& new_sq8,
                       gemini_search::RmVector<Sq8Meta>& new_sq8_meta) {
  if (rerank == VectorRerankType::kFp16) {
    return ReadBytes(data, len, pos, new_fp16.data() + static_cast<size_t>(nid) * dim,
                     dim * sizeof(uint16_t));
  }
  if (rerank == VectorRerankType::kSq8) {
    return ReadSq8Payload(data, len, pos, dim,
                          new_sq8.data() + static_cast<size_t>(nid) * dim,
                          new_sq8_meta[nid]);
  }
  return true;
}

bool ReadPqGraphHeader(const char* data, size_t len, size_t& pos,
                       const gemini_search::PqParams& exp,
                       gemini_search::PqVectorStorage& out_pq) {
  uint32_t pq_m = 0, pq_ts = 0;
  uint8_t pq_nbits = 0, pq_rot = 0, pq_tr = 0;
  if (!ReadPod(data, len, pos, pq_m) || !ReadPod(data, len, pos, pq_nbits) ||
      !ReadPod(data, len, pos, pq_ts) || !ReadPod(data, len, pos, pq_rot) ||
      !ReadPod(data, len, pos, pq_tr)) {
    return false;
  }
  if (pq_m != exp.m || pq_nbits != exp.nbits || pq_ts != exp.train_size ||
      (pq_rot != 0 && pq_rot != 1) || ((pq_rot != 0) != exp.rotate) ||
      (pq_tr != 0 && pq_tr != 1)) {
    return false;
  }
  out_pq.Configure(exp);
  return out_pq.DeserializeCodebookIfTrained(data, len, pos, pq_tr != 0);
}

}  // namespace

size_t HnswIndex::SerializedNodeVectorBytes() const {
  size_t bytes = 0;
  if (quantization_ == VectorQuantization::kSq8) {
    return sizeof(float) * 2 + dim_ * sizeof(uint8_t);
  }
  if (quantization_ == VectorQuantization::kBq) {
    bytes = bq_words_ * sizeof(uint64_t);
  } else if (quantization_ == VectorQuantization::kRabitq) {
    bytes = sizeof(float) * 2 + rabitq_words_ * sizeof(uint64_t);
  } else if (quantization_ == VectorQuantization::kPq) {
    bytes = pq_storage_.SerializedSlotBytes();
  } else {
    return dim_ * sizeof(float);
  }
  if (rerank_ == VectorRerankType::kFp16) {
    bytes += dim_ * sizeof(uint16_t);
  } else if (rerank_ == VectorRerankType::kSq8) {
    bytes += sizeof(float) * 2 + dim_ * sizeof(uint8_t);
  }
  return bytes;
}

void HnswIndex::SerializeNodeVector(uint32_t old_id, std::string& out) const {
  if (quantization_ == VectorQuantization::kSq8) {
    AppendPod<float>(out, sq8_meta_[old_id].min_val);
    AppendPod<float>(out, sq8_meta_[old_id].scale);
    const uint8_t* ptr = sq8_vectors_.data() + static_cast<size_t>(old_id) * dim_;
    out.append(reinterpret_cast<const char*>(ptr), dim_ * sizeof(uint8_t));
    return;
  }
  if (quantization_ == VectorQuantization::kNone) {
    const float* ptr = vectors_.data() + static_cast<size_t>(old_id) * dim_;
    out.append(reinterpret_cast<const char*>(ptr), dim_ * sizeof(float));
    return;
  }
  if (quantization_ == VectorQuantization::kBq) {
    const uint64_t* ptr = bq_vectors_.data() + static_cast<size_t>(old_id) * bq_words_;
    out.append(reinterpret_cast<const char*>(ptr), bq_words_ * sizeof(uint64_t));
  } else if (quantization_ == VectorQuantization::kRabitq) {
    AppendPod<float>(out, rabitq_meta_[old_id].norm);
    AppendPod<float>(out, rabitq_meta_[old_id].inv_l1_norm);
    const uint64_t* ptr = rabitq_vectors_.data() + static_cast<size_t>(old_id) * rabitq_words_;
    out.append(reinterpret_cast<const char*>(ptr), rabitq_words_ * sizeof(uint64_t));
  } else if (quantization_ == VectorQuantization::kPq) {
    pq_storage_.SerializeSlot(old_id, out);
  }
  if (rerank_ == VectorRerankType::kFp16) {
    const uint16_t* fptr = fp16_vectors_.data() + static_cast<size_t>(old_id) * dim_;
    out.append(reinterpret_cast<const char*>(fptr), dim_ * sizeof(uint16_t));
  } else if (rerank_ == VectorRerankType::kSq8) {
    AppendPod<float>(out, sq8_meta_[old_id].min_val);
    AppendPod<float>(out, sq8_meta_[old_id].scale);
    const uint8_t* sptr = sq8_vectors_.data() + static_cast<size_t>(old_id) * dim_;
    out.append(reinterpret_cast<const char*>(sptr), dim_ * sizeof(uint8_t));
  }
}

bool HnswIndex::DeserializeNodeVector(
    uint32_t nid, const char* data, size_t len, size_t& pos,
    gemini_search::RmVector<float>& new_vectors,
    gemini_search::RmVector<float>& new_inv_norms,
    gemini_search::RmVector<uint8_t>& new_sq8_vectors,
    gemini_search::RmVector<Sq8Meta>& new_sq8_meta,
    gemini_search::RmVector<uint16_t>& new_fp16_vectors,
    gemini_search::RmVector<uint64_t>& new_bq_vectors,
    gemini_search::RmVector<uint64_t>& new_rabitq_vectors,
    gemini_search::RmVector<RabitqMeta>& new_rabitq_meta,
    gemini_search::PqVectorStorage& new_pq) const {
  if (quantization_ == VectorQuantization::kSq8) {
    return ReadSq8Payload(data, len, pos, dim_,
                          new_sq8_vectors.data() + static_cast<size_t>(nid) * dim_,
                          new_sq8_meta[nid]);
  }
  if (quantization_ == VectorQuantization::kNone) {
    float* dst = new_vectors.data() + static_cast<size_t>(nid) * dim_;
    if (!ReadBytes(data, len, pos, dst, dim_ * sizeof(float))) return false;
    if (metric_ == DistanceMetric::kCosine) {
      float nsq = VectorNormSq(dst, dim_);
      new_inv_norms[nid] = (nsq > 0.0f) ? (1.0f / std::sqrt(nsq)) : 0.0f;
    }
    return true;
  }
  if (quantization_ == VectorQuantization::kBq) {
    if (!ReadBytes(data, len, pos,
                   new_bq_vectors.data() + static_cast<size_t>(nid) * bq_words_,
                   bq_words_ * sizeof(uint64_t))) {
      return false;
    }
  } else if (quantization_ == VectorQuantization::kRabitq) {
    float norm = 0.0f, inv_l1 = 0.0f;
    if (!ReadPod(data, len, pos, norm) || !ReadPod(data, len, pos, inv_l1)) return false;
    if (!std::isfinite(norm) || norm < 0.0f || !std::isfinite(inv_l1) || inv_l1 < 0.0f) {
      return false;
    }
    new_rabitq_meta[nid] = RabitqMeta{norm, inv_l1};
    if (!ReadBytes(data, len, pos,
                   new_rabitq_vectors.data() + static_cast<size_t>(nid) * rabitq_words_,
                   rabitq_words_ * sizeof(uint64_t))) {
      return false;
    }
  } else if (quantization_ == VectorQuantization::kPq) {
    if (!new_pq.DeserializeSlot(nid, data, len, pos)) return false;
  }
  return ReadRerankPayload(rerank_, nid, dim_, data, len, pos,
                           new_fp16_vectors, new_sq8_vectors, new_sq8_meta);
}

std::string HnswIndex::SerializeGraph() const {
  // Compact live nodes to dense IDs 0..live_count_-1 so tombstones are stripped
  std::vector<uint32_t> old_to_new(alive_.size(), kInvalidNode);
  std::vector<uint32_t> new_to_old;
  new_to_old.reserve(live_count_);
  for (uint32_t i = 0; i < alive_.size(); i++) {
    if (alive_[i]) {
      old_to_new[i] = static_cast<uint32_t>(new_to_old.size());
      new_to_old.push_back(i);
    }
  }

  uint32_t num_nodes = static_cast<uint32_t>(new_to_old.size());
  uint32_t new_entry = kInvalidNode;
  int32_t new_max_level = -1;
  if (num_nodes > 0 && entry_point_ < alive_.size() && alive_[entry_point_]) {
    new_entry = old_to_new[entry_point_];
    new_max_level = max_level_;
  } else if (num_nodes > 0) {
    // Defensive fallback: pick highest-layer live node
    for (uint32_t nid = 0; nid < num_nodes; nid++) {
      int ly = max_layers_[new_to_old[nid]];
      if (ly > new_max_level) {
        new_max_level = ly;
        new_entry = nid;
      }
    }
  }

  size_t vec_bytes_per_node = SerializedNodeVectorBytes();

  std::string out;
  out.reserve(96 + static_cast<size_t>(num_nodes) * (32 + vec_bytes_per_node + m_max0_ * 4));

  AppendPod<uint32_t>(out, kHnswGraphMagic);
  AppendPod<uint32_t>(out, kHnswGraphVersion);
  AppendPod<uint32_t>(out, static_cast<uint32_t>(dim_));
  AppendPod<uint8_t>(out, static_cast<uint8_t>(metric_));
  AppendPod<uint8_t>(out, static_cast<uint8_t>(quantization_));
  AppendPod<uint8_t>(out, static_cast<uint8_t>(rerank_));
  AppendPod<uint32_t>(out, static_cast<uint32_t>(bq_oversample_));
  AppendPod<uint32_t>(out, static_cast<uint32_t>(m_));
  AppendPod<uint32_t>(out, static_cast<uint32_t>(m_max0_));
  AppendPod<uint32_t>(out, static_cast<uint32_t>(ef_construction_));
  AppendPod<uint32_t>(out, static_cast<uint32_t>(ef_runtime_));
  AppendPod<uint32_t>(out, num_nodes);
  AppendPod<uint32_t>(out, new_entry);
  AppendPod<int32_t>(out, new_max_level);
  if (quantization_ == VectorQuantization::kPq) {
    const auto& p = pq_storage_.Params();
    AppendPod<uint32_t>(out, static_cast<uint32_t>(p.m));
    AppendPod<uint8_t>(out, static_cast<uint8_t>(p.nbits));
    AppendPod<uint32_t>(out, static_cast<uint32_t>(p.train_size));
    AppendPod<uint8_t>(out, static_cast<uint8_t>(p.rotate ? 1 : 0));
    AppendPod<uint8_t>(out, static_cast<uint8_t>(pq_storage_.IsTrained() ? 1 : 0));
    pq_storage_.SerializeCodebookIfTrained(out);
  }

  std::vector<uint32_t> mapped_nbs;
  for (uint32_t nid = 0; nid < num_nodes; nid++) {
    uint32_t old_id = new_to_old[nid];
    const std::string& did = doc_ids_[old_id];
    AppendPod<uint32_t>(out, static_cast<uint32_t>(did.size()));
    out.append(did.data(), did.size());

    int32_t upper_depth = 0;
    if (upper_slot_[old_id] != kInvalidNode &&
        upper_slot_[old_id] < upper_neighbors_.size()) {
      upper_depth = static_cast<int32_t>(upper_neighbors_[upper_slot_[old_id]].size());
    }
    int32_t layer_cap = std::min<int32_t>(max_layers_[old_id], upper_depth);
    if (layer_cap < 0) layer_cap = 0;
    AppendPod<int32_t>(out, layer_cap);

    SerializeNodeVector(old_id, out);

    for (int32_t lc = 0; lc <= layer_cap; lc++) {
      mapped_nbs.clear();
      if (lc == 0) {
        const uint32_t* l0_ptr = Layer0Data(old_id);
        const uint16_t l0_cnt = layer0_counts_[old_id];
        for (uint16_t j = 0; j < l0_cnt; ++j) {
          uint32_t old_nb = l0_ptr[j];
          if (old_nb < old_to_new.size() && old_to_new[old_nb] != kInvalidNode &&
              old_to_new[old_nb] != nid) {
            mapped_nbs.push_back(old_to_new[old_nb]);
          }
        }
      } else {
        const auto* nb_vec = UpperLayerNeighbors(old_id, lc);
        if (nb_vec) {
          for (uint32_t old_nb : *nb_vec) {
            if (old_nb < old_to_new.size() && old_to_new[old_nb] != kInvalidNode &&
                old_to_new[old_nb] != nid) {
              mapped_nbs.push_back(old_to_new[old_nb]);
            }
          }
        }
      }
      AppendPod<uint32_t>(out, static_cast<uint32_t>(mapped_nbs.size()));
      if (!mapped_nbs.empty()) {
        out.append(reinterpret_cast<const char*>(mapped_nbs.data()),
                   mapped_nbs.size() * sizeof(uint32_t));
      }
    }
  }

  return out;
}

bool HnswIndex::DeserializeGraph(const char* data, size_t len) {
  if (!data && len > 0) return false;
  size_t pos = 0;

  uint32_t magic = 0, version = 0, dim = 0;
  uint8_t raw_metric = 0, raw_quant = 0, raw_rerank = 0;
  uint32_t bq_os = 0;
  uint32_t m = 0, m_max0 = 0, ef_c = 0, ef_r = 0;
  uint32_t num_nodes = 0, entry_point = kInvalidNode;
  int32_t max_level = -1;

  if (!ReadPod(data, len, pos, magic) || magic != kHnswGraphMagic) return false;
  if (!ReadPod(data, len, pos, version) || version != kHnswGraphVersion) {
    return false;
  }
  if (!ReadPod(data, len, pos, dim) || dim != dim_) return false;
  if (!ReadPod(data, len, pos, raw_metric) ||
      raw_metric != static_cast<uint8_t>(metric_)) {
    return false;
  }
  if (!ReadPod(data, len, pos, raw_quant) ||
      raw_quant != static_cast<uint8_t>(quantization_)) {
    return false;
  }
  if (!ReadPod(data, len, pos, raw_rerank) || raw_rerank != static_cast<uint8_t>(rerank_)) return false;
  if (!ReadPod(data, len, pos, bq_os) || bq_os == 0 || bq_os > 1024) return false;
  if (!ReadPod(data, len, pos, m) || m == 0 || m > 1024) return false;
  if (!ReadPod(data, len, pos, m_max0) || m_max0 < m || m_max0 > 4096) return false;
  if (!ReadPod(data, len, pos, ef_c) || ef_c == 0 || ef_c > 100000) return false;
  if (!ReadPod(data, len, pos, ef_r) || ef_r > 100000) return false;
  if (!ReadPod(data, len, pos, num_nodes) || num_nodes > kMaxHnswRdbNodes) return false;
  if (!ReadPod(data, len, pos, entry_point)) return false;
  if (!ReadPod(data, len, pos, max_level)) return false;

  gemini_search::PqVectorStorage new_pq;
  if (quantization_ == VectorQuantization::kPq &&
      !ReadPqGraphHeader(data, len, pos, pq_storage_.Params(), new_pq)) {
    return false;
  }

  if (num_nodes == 0) {
    if (entry_point != kInvalidNode || max_level != -1 || pos != len) return false;
    Clear();
    if (quantization_ == VectorQuantization::kPq) pq_storage_ = std::move(new_pq);
    bq_oversample_ = bq_os;
    m_ = m;
    m_max0_ = m_max0;
    ef_construction_ = ef_c;
    ef_runtime_ = ef_r;
    ml_ = 1.0 / std::log(static_cast<double>(m_ > 1 ? m_ : 2));
    return true;
  }

  if (entry_point >= num_nodes || max_level < 0 || max_level > kMaxHnswRdbLevel) {
    return false;
  }

  size_t vec_bytes_per_node =
      (quantization_ == VectorQuantization::kPq)
          ? (new_pq.SerializedSlotBytes() +
             (rerank_ == VectorRerankType::kFp16 ? dim_ * sizeof(uint16_t)
              : rerank_ == VectorRerankType::kSq8 ? (sizeof(float) * 2 + dim_ * sizeof(uint8_t))
                                                  : 0))
          : SerializedNodeVectorBytes();
  size_t min_node_bytes = 12 + vec_bytes_per_node;
  if (num_nodes > (len - pos) / min_node_bytes) return false;

  gemini_search::RmVector<float> new_vectors;
  gemini_search::RmVector<float> new_inv_norms;
  gemini_search::RmVector<uint8_t> new_sq8_vectors;
  gemini_search::RmVector<Sq8Meta> new_sq8_meta;
  gemini_search::RmVector<uint16_t> new_fp16_vectors;
  gemini_search::RmVector<uint64_t> new_bq_vectors;
  gemini_search::RmVector<uint64_t> new_rabitq_vectors;
  gemini_search::RmVector<RabitqMeta> new_rabitq_meta;
  if (quantization_ == VectorQuantization::kSq8) {
    new_sq8_vectors.resize(static_cast<size_t>(num_nodes) * dim_);
    new_sq8_meta.resize(num_nodes);
  } else if (quantization_ == VectorQuantization::kBq) {
    new_bq_vectors.resize(static_cast<size_t>(num_nodes) * bq_words_);
  } else if (quantization_ == VectorQuantization::kRabitq) {
    new_rabitq_vectors.resize(static_cast<size_t>(num_nodes) * rabitq_words_);
    new_rabitq_meta.resize(num_nodes);
  } else if (quantization_ == VectorQuantization::kPq) {
    new_pq.ResizeSlots(num_nodes);
  } else {
    new_vectors.resize(static_cast<size_t>(num_nodes) * dim_);
    if (metric_ == DistanceMetric::kCosine) new_inv_norms.resize(num_nodes);
  }
  if (rerank_ == VectorRerankType::kFp16) {
    new_fp16_vectors.resize(static_cast<size_t>(num_nodes) * dim_);
  } else if (rerank_ == VectorRerankType::kSq8) {
    new_sq8_vectors.resize(static_cast<size_t>(num_nodes) * dim_);
    new_sq8_meta.resize(num_nodes);
  }

  gemini_search::RmVector<std::string> new_doc_ids(num_nodes);
  gemini_search::RmVector<uint8_t> new_alive(num_nodes, 1);
  gemini_search::RmVector<int> new_max_layers(num_nodes, 0);
  gemini_search::RmVector<uint32_t> new_layer0_neighbors(
      static_cast<size_t>(num_nodes) * m_max0, 0);
  gemini_search::RmVector<uint16_t> new_layer0_counts(num_nodes, 0);
  gemini_search::RmVector<uint32_t> new_upper_slot(num_nodes, kInvalidNode);
  gemini_search::RmVector<gemini_search::RmVector<gemini_search::RmVector<uint32_t>>>
      new_upper_neighbors;
  gemini_search::RmUnorderedMap<std::string, uint32_t> new_id_to_node;
  new_id_to_node.reserve(num_nodes);

  for (uint32_t nid = 0; nid < num_nodes; nid++) {
    uint32_t did_len = 0;
    if (!ReadPod(data, len, pos, did_len) || did_len == 0 || did_len > len - pos) {
      return false;
    }
    new_doc_ids[nid].assign(data + pos, did_len);
    pos += did_len;
    if (!new_id_to_node.emplace(new_doc_ids[nid], nid).second) {
      return false;  // duplicate doc_id
    }

    int32_t layer_cap = 0;
    if (!ReadPod(data, len, pos, layer_cap) || layer_cap < 0 || layer_cap > max_level) {
      return false;
    }
    new_max_layers[nid] = layer_cap;

    if (!DeserializeNodeVector(nid, data, len, pos, new_vectors, new_inv_norms,
                               new_sq8_vectors, new_sq8_meta, new_fp16_vectors,
                               new_bq_vectors, new_rabitq_vectors, new_rabitq_meta,
                               new_pq)) {
      return false;
    }

    if (layer_cap > 0) {
      uint32_t uslot = static_cast<uint32_t>(new_upper_neighbors.size());
      new_upper_slot[nid] = uslot;
      new_upper_neighbors.emplace_back(static_cast<size_t>(layer_cap));
    }
    for (int32_t lc = 0; lc <= layer_cap; lc++) {
      uint32_t deg = 0;
      if (!ReadPod(data, len, pos, deg)) return false;
      uint32_t max_conn = (lc == 0) ? m_max0 : m;
      if (deg > max_conn || deg > (len - pos) / sizeof(uint32_t)) return false;
      if (lc == 0) {
        uint32_t* l0_dst =
            new_layer0_neighbors.data() + static_cast<size_t>(nid) * m_max0;
        new_layer0_counts[nid] = static_cast<uint16_t>(deg);
        if (deg > 0) {
          if (!ReadBytes(data, len, pos, l0_dst, deg * sizeof(uint32_t))) {
            return false;
          }
          for (uint32_t j = 0; j < deg; ++j) {
            if (l0_dst[j] >= num_nodes || l0_dst[j] == nid) return false;
          }
        }
      } else {
        auto& nb_list =
            new_upper_neighbors[new_upper_slot[nid]][static_cast<size_t>(lc - 1)];
        nb_list.resize(deg);
        if (deg > 0) {
          if (!ReadBytes(data, len, pos, nb_list.data(), deg * sizeof(uint32_t))) {
            return false;
          }
          for (uint32_t nb : nb_list) {
            if (nb >= num_nodes || nb == nid) return false;
          }
        }
      }
    }
  }

  if (pos != len) return false;

  // Commit atomically after full validation
  bq_oversample_ = bq_os;
  m_ = m;
  m_max0_ = m_max0;
  ef_construction_ = ef_c;
  ef_runtime_ = ef_r;
  ml_ = 1.0 / std::log(static_cast<double>(m_ > 1 ? m_ : 2));
  entry_point_ = entry_point;
  max_level_ = max_level;
  live_count_ = num_nodes;
  vectors_ = std::move(new_vectors);
  inv_norms_ = std::move(new_inv_norms);
  sq8_vectors_ = std::move(new_sq8_vectors);
  sq8_meta_ = std::move(new_sq8_meta);
  fp16_vectors_ = std::move(new_fp16_vectors);
  bq_vectors_ = std::move(new_bq_vectors);
  rabitq_vectors_ = std::move(new_rabitq_vectors);
  rabitq_meta_ = std::move(new_rabitq_meta);
  if (quantization_ == VectorQuantization::kPq) pq_storage_ = std::move(new_pq);
  doc_ids_ = std::move(new_doc_ids);
  alive_ = std::move(new_alive);
  max_layers_ = std::move(new_max_layers);
  layer0_neighbors_ = std::move(new_layer0_neighbors);
  layer0_counts_ = std::move(new_layer0_counts);
  upper_slot_ = std::move(new_upper_slot);
  upper_neighbors_ = std::move(new_upper_neighbors);
  free_upper_slots_.clear();
  free_slots_.clear();
  id_to_node_ = std::move(new_id_to_node);
  return true;
}
