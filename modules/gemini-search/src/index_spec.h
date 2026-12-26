#pragma once

#include <cctype>
#include <cstddef>
#include <memory>
#include <unordered_set>
#include <cstdint>
#include <string>
#include <unordered_map>
#include <vector>

enum class FieldType { kTag, kNumeric, kVector, kText, kGeo, kGeoShape };

inline const char* FieldTypeName(FieldType t) {
  switch (t) {
    case FieldType::kTag: return "TAG";
    case FieldType::kNumeric: return "NUMERIC";
    case FieldType::kVector: return "VECTOR";
    case FieldType::kText: return "TEXT";
    case FieldType::kGeo: return "GEO";
    case FieldType::kGeoShape: return "GEOSHAPE";
  }
  return "UNKNOWN";
}

enum class VectorAlgorithm { kFlat, kHnsw };

enum class VectorDataType { kFloat32, kFloat64, kFloat16, kBFloat16 };

inline const char* VectorDataTypeName(VectorDataType t) {
  switch (t) {
    case VectorDataType::kFloat32: return "FLOAT32";
    case VectorDataType::kFloat64: return "FLOAT64";
    case VectorDataType::kFloat16: return "FLOAT16";
    case VectorDataType::kBFloat16: return "BFLOAT16";
  }
  return "FLOAT32";
}

inline size_t VectorElementSize(VectorDataType t) {
  switch (t) {
    case VectorDataType::kFloat64: return sizeof(double);
    case VectorDataType::kFloat16:
    case VectorDataType::kBFloat16: return sizeof(uint16_t);
    case VectorDataType::kFloat32: return sizeof(float);
  }
  return sizeof(float);
}

enum class VectorQuantization { kNone, kSq8, kBq, kRabitq, kPq };

inline const char* VectorQuantizationName(VectorQuantization q) {
  switch (q) {
    case VectorQuantization::kNone: return "NONE";
    case VectorQuantization::kSq8: return "SQ8";
    case VectorQuantization::kBq: return "BQ";
    case VectorQuantization::kRabitq: return "RABITQ";
    case VectorQuantization::kPq:
      return "PQ";
  }
  return "NONE";
}

inline size_t ResolvePqM(size_t dim, size_t nbits, size_t requested_m) {
  if (dim == 0) return 0;
  if (requested_m > 0) return requested_m;
  const size_t preferred_subdims[3] = {
      (nbits == 4) ? size_t{8} : size_t{16},
      (nbits == 4) ? size_t{16} : size_t{8},
      size_t{4},
  };
  for (size_t sd : preferred_subdims) {
    if (dim >= sd && (dim % sd) == 0) return dim / sd;
  }
  const size_t max_m = (nbits == 4) ? size_t{128} : size_t{64};
  size_t best = 1;
  size_t limit = dim < max_m ? dim : max_m;
  for (size_t m = limit; m >= 1; --m) {
    if ((dim % m) == 0) {
      best = m;
      break;
    }
  }
  return best;
}

inline size_t ResolvePqTrainSize(size_t nbits, size_t requested_train_size) {
  if (requested_train_size > 0) return requested_train_size;
  return (nbits == 4) ? size_t{1024} : size_t{4096};
}

enum class VectorRerankType { kNone, kFp16, kSq8 };

inline const char* VectorRerankTypeName(VectorRerankType r) {
  switch (r) {
    case VectorRerankType::kNone: return "NONE";
    case VectorRerankType::kFp16: return "FP16";
    case VectorRerankType::kSq8: return "SQ8";
  }
  return "NONE";
}

enum class DistanceMetric { kL2, kCosine, kIP };

inline const char* DistanceMetricName(DistanceMetric m) {
  switch (m) {
    case DistanceMetric::kL2: return "L2";
    case DistanceMetric::kCosine: return "COSINE";
    case DistanceMetric::kIP: return "IP";
  }
  return "UNKNOWN";
}

inline const char* VectorAlgorithmName(VectorAlgorithm a) {
  switch (a) {
    case VectorAlgorithm::kFlat: return "FLAT";
    case VectorAlgorithm::kHnsw: return "HNSW";
  }
  return "UNKNOWN";
}

enum class IndexSourceType { kHash, kJson };

enum class GeoShapeCoord { kSpherical, kFlat };

struct VectorFieldParams {
  VectorAlgorithm algorithm = VectorAlgorithm::kFlat;
  size_t dim = 0;
  DistanceMetric metric = DistanceMetric::kL2;
  size_t m = 16;
  size_t ef_construction = 200;
  VectorDataType data_type = VectorDataType::kFloat32;
  VectorQuantization quantization = VectorQuantization::kNone;
  VectorRerankType rerank = VectorRerankType::kNone;
  size_t bq_oversample = 4;
  size_t pq_m = 0;
  size_t pq_nbits = 8;
  size_t pq_train_size = 0;
  bool pq_rotate = true;
};

struct FieldSpec {
  std::string name;
  FieldType type;
  VectorFieldParams vector_params;
  bool nostem = false;
  std::string json_path;
  bool sortable = false;
  bool noindex = false;
  double weight = 1.0;
  std::string phonetic;
  char tag_separator = ',';
  bool case_sensitive = false;
  GeoShapeCoord geoshape_coord = GeoShapeCoord::kSpherical;
  bool index_missing = false;
  bool index_empty = false;
};

// Immutable parser inputs, shared by readers even if ALTER extends the schema.
struct QuerySchema {
  std::unordered_map<std::string, FieldType> fields;
  std::unordered_set<std::string> stopwords;
  bool custom = false;
};

struct IndexSpec {
  std::string name;
  std::vector<FieldSpec> fields;
  std::vector<std::string> prefixes;
  std::string language = "english";
  IndexSourceType source_type = IndexSourceType::kHash;
  std::vector<std::string> custom_stopwords;
  bool has_custom_stopwords = false;
  bool nofreqs = false;
  bool nooffsets = false;
  bool nohl = false;
  int temporary_ttl = 0;
  std::string filter_expr;
  bool skip_initial_scan = false;
  std::string language_field;
  std::string custom_dict;
  uint64_t instance_id = 0;

  bool HasPrefixes() const { return !prefixes.empty(); }

  bool MatchesPrefix(const std::string& key) const {
    if (prefixes.empty()) return false;
    for (auto& p : prefixes) {
      if (key.size() >= p.size() && key.compare(0, p.size(), p) == 0) return true;
    }
    return false;
  }

  const FieldSpec* FindField(const std::string& field_name) const {
    for (auto& f : fields) {
      if (f.name == field_name) return &f;
    }
    return nullptr;
  }
};

class IndexRegistry {
  std::unordered_map<std::string, IndexSpec> indices_;

 public:
  bool Create(std::string name, std::vector<FieldSpec> fields);
  bool Drop(const std::string& name);
  const IndexSpec* Get(const std::string& name) const;
  std::vector<std::string> List() const;
  size_t Size() const;
  void Clear();
};
