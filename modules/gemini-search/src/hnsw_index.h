#pragma once

#include "vector_index.h"

#include <cstddef>
#include <cstdint>
#include <limits>
#include <string>
#include <unordered_map>
#include <vector>

class HnswIndex : public VectorIndexBase {
 public:
  HnswIndex(size_t dim, DistanceMetric metric,
            size_t m = 16, size_t ef_construction = 200,
            VectorQuantization quantization = VectorQuantization::kNone,
            VectorRerankType rerank = VectorRerankType::kNone,
            size_t bq_oversample = 4,
            size_t pq_m = 0, size_t pq_nbits = 8,
            size_t pq_train_size = 0, bool pq_rotate = true);

  void Add(const std::string& doc_id, const float* data) override;
  bool Remove(const std::string& doc_id) override;
  std::vector<KnnResult> KnnQuery(const float* query, size_t k) const override;
  std::vector<KnnResult> KnnQueryEf(const float* query, size_t k,
                                    size_t ef_runtime,
                                    size_t oversample = 0) const override;
  std::vector<KnnResult> KnnQueryFiltered(
      const float* query, size_t k,
      const std::vector<std::string>& candidates,
      size_t ef_runtime = 0,
      size_t oversample = 0) const override;
  std::vector<KnnResult> RangeQuery(const float* query, float radius) const override;
  size_t Size() const override;
  bool Contains(const std::string& doc_id) const override { return id_to_node_.count(doc_id) > 0; }
  size_t CapacitySlots() const { return alive_.size(); }
  size_t TombstoneCount() const { return free_slots_.size(); }
  void Compact();
  size_t Dim() const override;
  DistanceMetric Metric() const override;
  size_t MemoryBytes() const override;
  void Clear() override;

  bool IsPq() const override { return quantization_ == VectorQuantization::kPq; }
  gemini_search::PqState PqTrainingState() const override { return pq_storage_.State(); }
  bool ReadyForPqTrain() const override {
    return IsPq() && pq_storage_.ReadyToTrain(live_count_);
  }
  void SetPqAutoTrainSync(bool sync) override { pq_auto_train_sync_ = sync; }
  gemini_search::PqTrainSnapshot BeginAsyncPqTrain() override;
  bool CommitAsyncPqTrain(const gemini_search::PqTrainOutcome& outcome) override;
  bool TrainPqSync() override;
  std::string SerializePqCodebook() const override;
  bool InstallPqCodebook(const char* data, size_t len) override;

  size_t M() const;
  size_t EfConstruction() const;
  size_t EfRuntime() const;
  void SetEfRuntime(size_t ef);
  VectorQuantization Quantization() const { return quantization_; }
  VectorRerankType Rerank() const { return rerank_; }
  size_t BqOversample() const { return bq_oversample_; }
  size_t GraphMemoryBytes() const;

  // Direct binary serialization/deserialization of the compacted HNSW graph
  // (avoids O(N log N) graph reconstruction on RDB reload).
  std::string SerializeGraph() const;
  bool DeserializeGraph(const char* data, size_t len);

 private:
  static constexpr uint32_t kInvalidNode = std::numeric_limits<uint32_t>::max();

  size_t dim_;
  DistanceMetric metric_;
  VectorQuantization quantization_;
  VectorRerankType rerank_;
  size_t bq_oversample_;
  bool pq_auto_train_sync_ = true;
  DistFn dist_fn_;
  size_t m_;
  size_t m_max0_;
  size_t ef_construction_;
  size_t ef_runtime_;
  double ml_;

  uint32_t entry_point_ = kInvalidNode;
  int max_level_ = -1;
  size_t live_count_ = 0;

  // Dense node storage indexed by uint32_t node_id (allocated via ValkeyModule_Alloc)
  gemini_search::RmVector<float> vectors_;
  gemini_search::RmVector<float> inv_norms_;  // Precomputed 1/||v|| for FP32 Cosine
  gemini_search::RmVector<uint8_t> sq8_vectors_;
  gemini_search::RmVector<Sq8Meta> sq8_meta_;
  gemini_search::RmVector<uint16_t> fp16_vectors_;
  size_t bq_words_ = 0;
  gemini_search::RmVector<uint64_t> bq_vectors_;
  size_t rabitq_d_pad_ = 0;
  size_t rabitq_words_ = 0;
  gemini_search::RmVector<uint64_t> rabitq_vectors_;
  gemini_search::RmVector<RabitqMeta> rabitq_meta_;
  gemini_search::PqVectorStorage pq_storage_;
  gemini_search::RmVector<std::string> doc_ids_;
  gemini_search::RmVector<uint8_t> alive_;
  gemini_search::RmVector<int> max_layers_;
  // Phase 83: Flattened contiguous Layer 0 adjacency list (m_max0_ uint32_t per slot,
  // zero per-node heap allocations, single-offset L1/L2-friendly traversal).
  gemini_search::RmVector<uint32_t> layer0_neighbors_;
  gemini_search::RmVector<uint16_t> layer0_counts_;
  // Upper layers (lc >= 1, ~1/M of nodes) stored sparsely via upper_slot_[nid].
  gemini_search::RmVector<uint32_t> upper_slot_;
  gemini_search::RmVector<gemini_search::RmVector<gemini_search::RmVector<uint32_t>>>
      upper_neighbors_;
  gemini_search::RmVector<uint32_t> free_upper_slots_;
  gemini_search::RmVector<uint32_t> free_slots_;
  gemini_search::RmUnorderedMap<std::string, uint32_t> id_to_node_;

  const uint32_t* Layer0Data(uint32_t nid) const {
    return layer0_neighbors_.data() + static_cast<size_t>(nid) * m_max0_;
  }
  uint32_t* Layer0Data(uint32_t nid) {
    return layer0_neighbors_.data() + static_cast<size_t>(nid) * m_max0_;
  }
  const gemini_search::RmVector<uint32_t>* UpperLayerNeighbors(uint32_t nid, int layer) const {
    if (layer <= 0 || nid >= upper_slot_.size()) return nullptr;
    uint32_t slot = upper_slot_[nid];
    if (slot == kInvalidNode || slot >= upper_neighbors_.size()) return nullptr;
    size_t idx = static_cast<size_t>(layer - 1);
    if (idx >= upper_neighbors_[slot].size()) return nullptr;
    return &upper_neighbors_[slot][idx];
  }
  gemini_search::RmVector<uint32_t>* UpperLayerNeighborsMut(uint32_t nid, int layer) {
    if (layer <= 0 || nid >= upper_slot_.size()) return nullptr;
    uint32_t slot = upper_slot_[nid];
    if (slot == kInvalidNode || slot >= upper_neighbors_.size()) return nullptr;
    size_t idx = static_cast<size_t>(layer - 1);
    if (idx >= upper_neighbors_[slot].size()) return nullptr;
    return &upper_neighbors_[slot][idx];
  }

  int RandomLevel(const std::string& doc_id) const;
  float ComputeInvNorm(const float* v) const;
  bool ShouldRerankNow() const;
  void StoreRerankSlot(uint32_t nid, bool is_new, const float* data);
  void StoreNodePayload(uint32_t nid, bool is_new, const float* data,
                        const uint8_t* pq_code, uint16_t pq_cos_inv);
  void ResetNodesKeepCodebook();
  void CopyNodePayload(uint32_t ni, size_t old_i,
                       gemini_search::RmVector<float>& new_vectors,
                       gemini_search::RmVector<float>& new_inv_norms,
                       gemini_search::RmVector<uint8_t>& new_sq8_vectors,
                       gemini_search::RmVector<Sq8Meta>& new_sq8_meta,
                       gemini_search::RmVector<uint16_t>& new_fp16_vectors,
                       gemini_search::RmVector<uint64_t>& new_bq_vectors,
                       gemini_search::RmVector<uint64_t>& new_rabitq_vectors,
                       gemini_search::RmVector<RabitqMeta>& new_rabitq_meta,
                       gemini_search::PqVectorStorage& new_pq) const;
  size_t SerializedNodeVectorBytes() const;
  void SerializeNodeVector(uint32_t old_id, std::string& out) const;
  bool DeserializeNodeVector(uint32_t nid, const char* data, size_t len, size_t& pos,
                             gemini_search::RmVector<float>& new_vectors,
                             gemini_search::RmVector<float>& new_inv_norms,
                             gemini_search::RmVector<uint8_t>& new_sq8_vectors,
                             gemini_search::RmVector<Sq8Meta>& new_sq8_meta,
                             gemini_search::RmVector<uint16_t>& new_fp16_vectors,
                             gemini_search::RmVector<uint64_t>& new_bq_vectors,
                             gemini_search::RmVector<uint64_t>& new_rabitq_vectors,
                             gemini_search::RmVector<RabitqMeta>& new_rabitq_meta,
                             gemini_search::PqVectorStorage& new_pq) const;
  std::vector<std::pair<std::string, size_t>> CollectLiveDocSlots() const;
  gemini_search::RmVector<uint32_t> PruneNeighborsForNode(
      uint32_t nb_id, const uint32_t* cands, size_t cand_count,
      size_t max_neighbors, std::vector<float>& tmp_nb_vec) const;
  float DistanceTo(const float* query, const uint64_t* query_bq,
                   const RabitqQuery* query_rq,
                   const gemini_search::PqQueryLut* query_pq,
                   uint32_t node_id) const;
  float DistanceToFast(const float* query, float query_inv_norm,
                       const uint64_t* query_bq, const RabitqQuery* query_rq,
                       const gemini_search::PqQueryLut* query_pq,
                       uint32_t node_id) const;
  void PrefetchNodeVector(uint32_t node_id) const;
  float RerankDistanceTo(const float* query, uint32_t node_id) const;

  std::vector<KnnResult> ScanKnn(
      const float* query, size_t k, const std::vector<uint32_t>* allowed,
      std::vector<std::pair<float, uint32_t>>& topk) const;
  uint32_t GreedySearchLayer(const float* query, float query_inv_norm,
                             const uint64_t* query_bq,
                             const RabitqQuery* query_rq,
                             const gemini_search::PqQueryLut* query_pq,
                             uint32_t entry, int layer) const;
  std::vector<std::pair<float, uint32_t>> SearchLayer(
      const float* query, float query_inv_norm, const uint64_t* query_bq,
      const RabitqQuery* query_rq,
      const gemini_search::PqQueryLut* query_pq,
      uint32_t entry, size_t ef, int layer) const;
  gemini_search::RmVector<uint32_t> SelectNeighbors(
      const float* query, const uint64_t* query_bq,
      const RabitqMeta* ref_rq_meta,
      uint32_t ref_pq_node,
      const uint32_t* candidates, size_t cand_count,
      size_t max_neighbors) const;
};
