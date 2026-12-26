#pragma once

#include "index_spec.h"
#include "search_alloc.h"

#include <cstddef>
#include <cstdint>
#include <memory>
#include <span>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

namespace gemini_search {

constexpr uint64_t kPqRotateSeed = 0x5051524F545631ULL;  // "PQROTV1"
constexpr size_t kPqMaxTrainSamples = 1000000;

enum class PqState : uint8_t {
  kWarmup = 0,
  kTraining = 1,
  kTrained = 2,
};

inline const char* PqStateName(PqState s) {
  switch (s) {
    case PqState::kWarmup:
      return "warmup";
    case PqState::kTraining:
      return "training";
    case PqState::kTrained:
      return "trained";
  }
  return "warmup";
}

struct PqParams {
  size_t dim = 0;
  size_t m = 0;
  size_t nbits = 8;
  size_t train_size = 4096;
  DistanceMetric metric = DistanceMetric::kL2;
  bool rotate = true;

  size_t SubDim() const { return (m > 0) ? (dim / m) : 0; }
  size_t NumCentroids() const { return (nbits == 4 || nbits == 8) ? (size_t{1} << nbits) : 0; }
  size_t CodeBytes() const { return (nbits == 4) ? ((m + 1) / 2) : m; }
  bool Valid() const {
    if (dim == 0 || m == 0 || (dim % m) != 0) return false;
    if (nbits != 4 && nbits != 8) return false;
    const size_t k = NumCentroids();
    return train_size >= k && train_size <= kPqMaxTrainSamples;
  }
};

// Deterministic 3-round permuted dyadic-block FWHT orthogonal transform.
// Strictly isometric (R^T R = I_D) for every integer dim >= 1 with zero padding.
class PqRotator {
 public:
  PqRotator() = default;
  explicit PqRotator(size_t dim, uint64_t seed = kPqRotateSeed);

  void Init(size_t dim, uint64_t seed = kPqRotateSeed);
  void Transform(const float* src, float* dst) const;
  size_t Dim() const { return dim_; }
  size_t MemoryBytes() const;

 private:
  static constexpr size_t kRounds = 3;
  size_t dim_ = 0;
  RmVector<uint32_t> perms_;  // kRounds * dim_
  RmVector<uint64_t> signs_;  // kRounds * ((dim_ + 63) / 64)
  RmVector<size_t> blocks_;   // dyadic power-of-2 block lengths summing to dim_
};

struct PqQueryLut {
  size_t m = 0;
  size_t k = 0;
  size_t nbits = 8;
  DistanceMetric metric = DistanceMetric::kL2;
  bool query_is_zero = false;
  // Float LUT [m * k] (always populated; used by PQ8 and single-node PQ4)
  std::vector<float> lut;
  // Quantized uint8 LUT [((m + 1) & ~1) * 16] for PQ4 16-vector SIMD FastScan
  std::vector<uint8_t> qlut;
  float qlut_bias = 0.0f;
  float qlut_scale = 0.0f;
  // Upper bound on the error in the unnormalized FastScan sum vs float ADC.
  float qlut_error = 0.0f;
};

struct PqPreEncodedEntry {
  std::vector<uint8_t> code;
  uint16_t cos_inv_norm = 0;
};

struct PqTrainSnapshot {
  PqParams params;
  uint64_t snapshot_seq = 0;
  uint64_t train_epoch = 0;
  std::vector<std::string> doc_ids;                   // sorted ascending by doc_id
  std::shared_ptr<const std::vector<float>> vectors;  // Frozen rows shared with AUX until commit.
};

struct PqTrainOutcome {
  bool ok = false;
  uint64_t snapshot_seq = 0;
  uint64_t train_epoch = 0;
  std::string serialized_codebook;
  std::unordered_map<std::string, PqPreEncodedEntry> pre_encoded;
};

class PqCodebook {
 public:
  PqCodebook() = default;
  explicit PqCodebook(const PqParams& params);

  void Configure(const PqParams& params);
  const PqParams& Params() const { return params_; }
  bool IsTrained() const { return trained_; }
  void Reset();

  // Deterministic k-means++ + Lloyd training on row-major [n * dim] samples.
  // Caller should pass deterministically ordered samples (e.g. sorted by doc_id).
  bool TrainDeterministic(const float* samples, size_t n, size_t max_iters = 20);

  // Encode a single FP32 vector into packed PQ code (+ optional FP16 inv_hat_norm for Cosine).
  void Encode(const float* vec, uint8_t* out_code, uint16_t* out_cos_inv_norm) const;

  // Build query ADC LUT; when optional_encode_out != nullptr, simultaneously encodes
  // `query` into its PQ code in the same pass (used by HnswIndex::Add to halve write cost).
  void BuildQueryLut(const float* query, PqQueryLut& out, uint8_t* optional_encode_out = nullptr,
                     uint16_t* optional_cos_inv_norm_out = nullptr) const;

  // Single-vector ADC distance (L1-resident float LUT for PQ4 & PQ8).
  float AdcDistance(const PqQueryLut& lut, const uint8_t* code, uint16_t cos_inv_norm) const;

  // Batch-16 ADC distance over 16 contiguous row-major vectors.
  // For PQ4 uses 16x16 register transpose + NEON vqtbl1q_u8 / AVX2 pshufb FastScan.
  void AdcDistanceBatch16(const PqQueryLut& lut, const uint8_t* codes_base, const uint16_t* cos_inv_norms,
                          float* out_dists) const;

  // Tail companion to AdcDistanceBatch16 so PQ4 flat scan scores are bit-exact
  // regardless of vector slot position (body vs <16 tail).
  float AdcDistanceQuantizedSingle(const PqQueryLut& lut, const uint8_t* code, uint16_t cos_inv_norm) const;

  // On-the-fly symmetric distance between two PQ codes (for HNSW SelectNeighbors pruning).
  float SymmetricDistance(const uint8_t* code_a, uint16_t inv_a, const uint8_t* code_b, uint16_t inv_b) const;

  size_t MemoryBytes() const;

  void Serialize(std::string& out) const;
  bool Deserialize(const char* data, size_t len, size_t& pos);

  static PqTrainOutcome RunBackgroundTrain(const PqTrainSnapshot& snap, size_t max_iters = 20);

 private:
  PqParams params_;
  bool trained_ = false;
  PqRotator rotator_;
  RmVector<float> centroids_;         // [M * K * d_s]
  RmVector<float> centroid_norm_sq_;  // [M * K]

  void PreprocessVector(const float* src, float* dst, bool& out_is_zero) const;
  void BuildPq4QuantizedLut(PqQueryLut& out) const;
};

// Shared PQ storage component embedded in both FlatVectorIndex and HnswIndex.
// Encapsulates warmup FP32 staging, write_seq race tracking, deterministic snapshot export,
// pre-encoded commit, slot copy/swap/compact, and binary serialization.
class PqVectorStorage {
 public:
  explicit PqVectorStorage(const PqParams& params = {});

  void Configure(const PqParams& params);
  const PqParams& Params() const { return params_; }
  const PqCodebook& Codebook() const { return codebook_; }
  PqState State() const { return state_; }
  bool IsTrained() const { return state_ == PqState::kTrained && codebook_.IsTrained(); }
  uint64_t TrainEpoch() const { return train_epoch_; }
  size_t SlotCount() const {
    if (IsTrained()) {
      const size_t cb = params_.CodeBytes();
      return cb > 0 ? (codes_.size() / cb) : 0;
    }
    return slot_write_seq_.size();
  }
  size_t CodeBytes() const { return params_.CodeBytes(); }

  void EnsureSlot(size_t slot);
  void ResizeSlots(size_t new_count);
  // Dropped HNSW nodes keep their storage until reuse or compaction.
  void ForgetSlot(size_t slot);
  void WriteSlot(size_t slot, const float* data, const uint8_t* precomputed_code = nullptr,
                 uint16_t precomputed_cos_inv = 0);
  void CopySlot(size_t dst_slot, size_t src_slot);
  void BeginCompactedFrom(const PqVectorStorage& src, size_t new_count);
  void CopySlotFrom(const PqVectorStorage& src, size_t dst_slot, size_t src_slot);
  void Clear();
  void ClearSlotsKeepCodebook();

  const float* StagingVector(size_t slot) const { return staging_vectors_.data() + slot * params_.dim; }
  const uint8_t* CodeAt(size_t slot) const { return codes_.data() + slot * params_.CodeBytes(); }
  uint16_t CosInvNormAt(size_t slot) const {
    return (params_.metric == DistanceMetric::kCosine && slot < cos_inv_norms_.size()) ? cos_inv_norms_[slot] : 0;
  }
  const uint16_t* CosInvNormsData() const {
    return (params_.metric == DistanceMetric::kCosine) ? cos_inv_norms_.data() : nullptr;
  }

  float DistanceToSlot(const float* query, const PqQueryLut* lut, size_t slot) const;
  void DistanceBatch16(const float* query, const PqQueryLut* lut, size_t start_slot, float* out_dists) const;
  float SymmetricDistanceSlots(size_t slot_a, size_t slot_b) const;
  void PrefetchSlot(size_t slot) const;

  // Check if warmup has reached train_size and not yet training/trained.
  bool ReadyToTrain(size_t live_count) const {
    return state_ == PqState::kWarmup &&
           (frozen_ || (live_count >= params_.train_size && usable_samples_ >= params_.train_size));
  }

  // Export deterministic sorted-by-doc_id snapshot and transition kWarmup -> kTraining.
  PqTrainSnapshot BeginAsyncTrain(const std::vector<std::pair<std::string, size_t>>& live_docs);

  // Install trained codebook + pre-encoded codes (re-encoding any slot with write_seq > snapshot_seq).
  // Releases FP32 staging memory on success.
  bool CommitAsyncTrain(const PqTrainOutcome& outcome, const std::vector<std::pair<std::string, size_t>>& live_docs);

  // Keep the immutable sample for later dispatch while following a primary
  // or replaying an AOF segment. Stale completions cannot cancel a newer job.
  void DeferTraining(uint64_t epoch);

  // Synchronous train directly from live staging vectors (used in standalone pure-core tests).
  bool TrainSync(const std::vector<std::pair<std::string, size_t>>& live_docs);

  // AUX saves only the immutable sample. Resumed jobs re-encode all current
  // slots because document membership and writes may have changed since SAVE.
  std::span<const float> FrozenSamples() const {
    return frozen_ ? std::span<const float>(*frozen_) : std::span<const float>();
  }
  bool RestoreFrozenSamples(const char* data, size_t len);

  // A replayed codebook supersedes pending training and encodes live FP32
  // slots. Invalid input leaves the current storage and training job intact.
  bool InstallCodebook(const char* data, size_t len);

  size_t MemoryBytes() const;

  // Binary serialization for HNSW graph v3 and Flat codebook persistence.
  void SerializeCodebookIfTrained(std::string& out) const;
  bool DeserializeCodebookIfTrained(const char* data, size_t len, size_t& pos, bool trained);
  void SerializeSlot(size_t slot, std::string& out) const;
  bool DeserializeSlot(size_t slot, const char* data, size_t len, size_t& pos);
  size_t SerializedSlotBytes() const;

 private:
  PqParams params_;
  PqState state_ = PqState::kWarmup;
  void SetSlotSequence(size_t slot, uint64_t seq);
  void RecordWrite(size_t slot);
  std::shared_ptr<const std::vector<float>> frozen_;
  size_t usable_samples_ = 0;
  uint64_t write_seq_ = 0;
  uint64_t train_epoch_ = 0;
  PqCodebook codebook_;
  RmVector<float> staging_vectors_;    // active during kWarmup & kTraining
  RmVector<uint64_t> slot_write_seq_;  // active during kWarmup & kTraining
  RmVector<uint8_t> codes_;            // active during kTrained
  RmVector<uint16_t> cos_inv_norms_;   // active during kTrained when metric == kCosine
};

}  // namespace gemini_search
