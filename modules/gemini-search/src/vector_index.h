#pragma once

#include "index_spec.h"
#include "pq_quantizer.h"
#include "search_alloc.h"

#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <unordered_map>
#include <vector>

struct KnnResult {
  std::string doc_id;
  float score;
};

float L2Distance(const float* a, const float* b, size_t dim);
float CosineDistance(const float* a, const float* b, size_t dim);
float InnerProductDistance(const float* a, const float* b, size_t dim);
float DotProduct(const float* a, const float* b, size_t dim);
float VectorNormSq(const float* a, size_t dim);

using DistFn = float (*)(const float*, const float*, size_t);
DistFn GetDistanceFunction(DistanceMetric metric);

// Half-precision / BFloat16 conversions
float Float16ToFloat32(uint16_t h);
uint16_t Float32ToFloat16(float f);
float BFloat16ToFloat32(uint16_t bf);
uint16_t Float32ToBFloat16(float f);

// Decode a binary vector blob (FLOAT32, FLOAT64, FLOAT16, BFLOAT16) into float32 buffer.
bool DecodeVectorBlob(const std::string& blob, size_t dim,
                      VectorDataType dtype, std::vector<float>& out);

// Per-vector 8-bit scalar quantization (SQ8) helpers
struct Sq8Meta {
  float min_val = 0.0f;
  float scale = 0.0f;  // (max - min) / 255.0f
};

void QuantizeSq8(const float* src, size_t dim, uint8_t* dst, Sq8Meta& meta);
void DequantizeSq8(const uint8_t* src, const Sq8Meta& meta, size_t dim, float* dst);
float Sq8Distance(const float* query, const uint8_t* qvec, const Sq8Meta& meta,
                  size_t dim, DistanceMetric metric);

// 1-bit Binary Quantization (BQ) helpers (32x compression vs FP32)
inline size_t BqWords(size_t dim) { return (dim + 63) / 64; }
void QuantizeBq(const float* src, size_t dim, uint64_t* dst);
void DequantizeBq(const uint64_t* src, size_t dim, float* dst);
float BqHammingDistance(const uint64_t* a, const uint64_t* b, size_t dim);

// RaBitQ (1-bit + 3-round FWHT orthogonal rotation + 4-bit asymmetric query bit-planes)
constexpr uint64_t kRabitqDefaultSeed = 0x5241424954515631ULL;  // "RABITQV1"

inline size_t RabitqPaddedDim(size_t dim) {
  if (dim == 0) return 0;
  size_t p = 1;
  while (p < dim) p <<= 1;
  return p;
}

inline size_t RabitqWords(size_t dim) {
  return (RabitqPaddedDim(dim) + 63) / 64;
}

struct RabitqMeta {
  float norm = 0.0f;         // ||x||_2
  float inv_l1_norm = 0.0f;  // 1.0f / sum_i |(Px / ||x||)_i|
};

struct RabitqQuery {
  size_t d_pad = 0;
  size_t words = 0;
  float q_norm = 0.0f;
  float c_bit = 0.0f;    // 2.0f * delta
  float c_pop = 0.0f;    // 2.0f * v_min
  float c_const = 0.0f;  // -sum_i (v_min + delta * u_i)
  uint64_t stack_planes[4 * 32];
  std::vector<uint64_t> heap_planes;
  const uint64_t* plane0 = nullptr;
  const uint64_t* plane1 = nullptr;
  const uint64_t* plane2 = nullptr;
  const uint64_t* plane3 = nullptr;
};

void RabitqRotate(const float* src, size_t dim, float* dst,
                  uint64_t seed = kRabitqDefaultSeed);
void QuantizeRabitq(const float* src, size_t dim, uint64_t* dst_bits,
                    RabitqMeta& meta, uint64_t seed = kRabitqDefaultSeed);
void PrepareRabitqQuery(const float* query, size_t dim, RabitqQuery& out,
                        uint64_t seed = kRabitqDefaultSeed);
float RabitqDistance(const RabitqQuery& query, const uint64_t* code,
                     const RabitqMeta& meta, DistanceMetric metric);
float RabitqSymmetricDistance(const uint64_t* code_a, const RabitqMeta& meta_a,
                              const uint64_t* code_b, const RabitqMeta& meta_b,
                              size_t d_pad, size_t words, DistanceMetric metric);

// FP16 exact distance helper (used for BQ/RaBitQ two-stage reranking)
float Fp16Distance(const float* query, const uint16_t* fp16_vec,
                   size_t dim, DistanceMetric metric);

class VectorIndexBase {
 public:
  virtual ~VectorIndexBase() = default;
  virtual void Add(const std::string& doc_id, const float* data) = 0;
  virtual bool Contains(const std::string& doc_id) const = 0;
  virtual bool Remove(const std::string& doc_id) = 0;
  virtual std::vector<KnnResult> KnnQuery(const float* query, size_t k) const = 0;
  virtual std::vector<KnnResult> KnnQueryEf(const float* query, size_t k,
                                            size_t /*ef_runtime*/,
                                            size_t /*oversample*/ = 0) const {
    return KnnQuery(query, k);
  }
  virtual std::vector<KnnResult> KnnQueryFiltered(
      const float* query, size_t k,
      const std::vector<std::string>& candidates,
      size_t /*ef_runtime*/ = 0,
      size_t /*oversample*/ = 0) const = 0;
  virtual std::vector<KnnResult> RangeQuery(const float* query, float radius) const = 0;
  virtual size_t Size() const = 0;
  virtual size_t Dim() const = 0;
  virtual DistanceMetric Metric() const = 0;
  virtual size_t MemoryBytes() const = 0;
  virtual void Clear() = 0;

  // Product Quantization (PQ) lifecycle hooks (no-op for non-PQ indices).
  virtual bool IsPq() const { return false; }
  virtual gemini_search::PqState PqTrainingState() const {
    return gemini_search::PqState::kWarmup;
  }
  virtual bool ReadyForPqTrain() const { return false; }
  virtual void SetPqAutoTrainSync(bool /*sync*/) {}
  virtual gemini_search::PqTrainSnapshot BeginAsyncPqTrain() { return {}; }
  virtual bool CommitAsyncPqTrain(const gemini_search::PqTrainOutcome& /*outcome*/) {
    return false;
  }
  virtual bool TrainPqSync() { return false; }
  virtual std::string SerializePqCodebook() const { return {}; }
  virtual bool InstallPqCodebook(const char* /*data*/, size_t /*len*/) { return false; }
};

class FlatVectorIndex : public VectorIndexBase {
  size_t dim_;
  DistanceMetric metric_;
  VectorQuantization quantization_;
  VectorRerankType rerank_;
  size_t bq_oversample_;
  bool pq_auto_train_sync_ = true;
  gemini_search::RmVector<float> data_;
  gemini_search::RmVector<uint8_t> sq8_data_;
  gemini_search::RmVector<Sq8Meta> sq8_meta_;
  gemini_search::RmVector<uint16_t> fp16_data_;
  size_t bq_words_ = 0;
  gemini_search::RmVector<uint64_t> bq_data_;
  size_t rabitq_words_ = 0;
  gemini_search::RmVector<uint64_t> rabitq_data_;
  gemini_search::RmVector<RabitqMeta> rabitq_meta_;
  gemini_search::PqVectorStorage pq_storage_;
  gemini_search::RmVector<std::string> ids_;
  gemini_search::RmUnorderedMap<std::string, size_t> id_to_idx_;

  float DistanceAt(const float* query, size_t idx, DistFn dist_fn) const;
  float RerankDistanceAt(const float* query, size_t idx) const;
  bool SupportsRerank() const;
  bool ShouldRerankNow() const;
  void WriteSlotPayload(size_t idx, bool is_new, const float* data);
  void MoveSlotPayload(size_t dst, size_t src);
  void PopSlotPayload(size_t new_size);
  void StoreRerankSlot(size_t idx, bool is_new, const float* data);
  void MoveRerankSlot(size_t dst, size_t src);
  void PopRerankSlot(size_t new_size);
  std::vector<std::pair<std::string, size_t>> CollectLiveDocSlots() const;
  std::vector<KnnResult> KnnQueryPq(const float* query, size_t k, size_t oversample) const;
  std::vector<KnnResult> KnnQueryCoarseRerank(const float* query, size_t k,
                                              size_t oversample) const;
  std::vector<KnnResult> KnnQueryFilteredPq(const float* query, size_t k,
                                            const std::vector<std::string>& candidates) const;
  std::vector<KnnResult> RangeQueryPq(const float* query, float radius) const;

 public:
  FlatVectorIndex(size_t dim, DistanceMetric metric,
                  VectorQuantization quantization = VectorQuantization::kNone,
                  VectorRerankType rerank = VectorRerankType::kNone,
                  size_t bq_oversample = 4,
                  size_t pq_m = 0, size_t pq_nbits = 8,
                  size_t pq_train_size = 0, bool pq_rotate = true);
  void Add(const std::string& doc_id, const float* data) override;
  bool Contains(const std::string& doc_id) const override { return id_to_idx_.count(doc_id) != 0; }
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
  size_t Dim() const override;
  DistanceMetric Metric() const override;
  size_t MemoryBytes() const override;
  void Clear() override;

  bool IsPq() const override { return quantization_ == VectorQuantization::kPq; }
  gemini_search::PqState PqTrainingState() const override { return pq_storage_.State(); }
  bool ReadyForPqTrain() const override {
    return IsPq() && pq_storage_.ReadyToTrain(ids_.size());
  }
  void SetPqAutoTrainSync(bool sync) override { pq_auto_train_sync_ = sync; }
  gemini_search::PqTrainSnapshot BeginAsyncPqTrain() override;
  bool CommitAsyncPqTrain(const gemini_search::PqTrainOutcome& outcome) override;
  bool TrainPqSync() override;
  std::string SerializePqCodebook() const override;
  bool InstallPqCodebook(const char* data, size_t len) override;
};

class VectorFieldIndices {
  std::unordered_map<std::string, std::unique_ptr<VectorIndexBase>> field_indices_;

 public:
  VectorIndexBase& GetOrCreate(const std::string& field_name,
                                const VectorFieldParams& params);
  const VectorIndexBase* Get(const std::string& field_name) const;
  VectorIndexBase* GetMutable(const std::string& field_name) {
    auto it = field_indices_.find(field_name);
    return it == field_indices_.end() ? nullptr : it->second.get();
  }
  void Clear();
};
