#include "cluster_coordinator.h"
#include "cluster_topology.h"
#include "search_internal.h"
#include "module_key_acl.h"
#include "expr_engine.h"
#include "search_config.h"
#include "search_rdb.h"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

namespace {

bool ParsePositiveIntArg(const std::string& arg, long max_val, size_t& out) {
  char* endptr = nullptr;
  long v = std::strtol(arg.c_str(), &endptr, 10);
  if (endptr == arg.c_str() || *endptr != '\0' || v <= 0 || v > max_val) return false;
  out = static_cast<size_t>(v);
  return true;
}

bool ParsePqOption(const std::vector<std::string>& args, size_t& i, size_t argc, VectorFieldParams& vp,
                   bool& saw_pq_opt, bool& handled, std::string& err_out) {
  handled = false;
  std::string_view param = args[i];
  if (MatchArg(param, "PQ_M")) {
    handled = true;
    saw_pq_opt = true;
    if (i + 1 >= argc) {
      err_out = "ERR PQ_M requires a value";
      return false;
    }
    if (!ParsePositiveIntArg(args[i + 1], 65536, vp.pq_m)) {
      err_out = "ERR PQ_M must be a positive integer (<= 65536)";
      return false;
    }
    i += 2;
    return true;
  }
  if (MatchArg(param, "PQ_NBITS")) {
    handled = true;
    saw_pq_opt = true;
    if (i + 1 >= argc) {
      err_out = "ERR PQ_NBITS requires a value";
      return false;
    }
    size_t nb = 0;
    if (!ParsePositiveIntArg(args[i + 1], 8, nb) || (nb != 4 && nb != 8)) {
      err_out = "ERR PQ_NBITS must be 4 or 8";
      return false;
    }
    vp.pq_nbits = nb;
    i += 2;
    return true;
  }
  if (MatchArg(param, "PQ_TRAIN_SIZE")) {
    handled = true;
    saw_pq_opt = true;
    if (i + 1 >= argc) {
      err_out = "ERR PQ_TRAIN_SIZE requires a value";
      return false;
    }
    if (!ParsePositiveIntArg(args[i + 1], 1000000, vp.pq_train_size)) {
      err_out = "ERR PQ_TRAIN_SIZE must be a positive integer (<= 1000000)";
      return false;
    }
    i += 2;
    return true;
  }
  if (MatchArg(param, "PQ_ROTATE")) {
    handled = true;
    saw_pq_opt = true;
    if (i + 1 >= argc) {
      err_out = "ERR PQ_ROTATE requires a value";
      return false;
    }
    std::string_view v = args[i + 1];
    if (MatchArg(v, "ON") || MatchArg(v, "TRUE") || v == "1") {
      vp.pq_rotate = true;
    } else if (MatchArg(v, "OFF") || MatchArg(v, "FALSE") || v == "0") {
      vp.pq_rotate = false;
    } else {
      err_out = "ERR PQ_ROTATE must be ON or OFF";
      return false;
    }
    i += 2;
    return true;
  }
  return true;
}

bool ValidateVectorFieldParams(const VectorFieldParams& vp, bool has_dim, bool has_metric, bool saw_pq_opt,
                               std::string& err_out) {
  if (!has_dim) {
    err_out = "ERR VECTOR field requires DIM parameter";
    return false;
  }
  if (!has_metric) {
    err_out = "ERR VECTOR field requires DISTANCE_METRIC parameter";
    return false;
  }
  if (vp.rerank != VectorRerankType::kNone && vp.quantization != VectorQuantization::kBq &&
      vp.quantization != VectorQuantization::kRabitq && vp.quantization != VectorQuantization::kPq) {
    err_out = "ERR RERANK requires QUANTIZATION BQ, RABITQ, or PQ";
    return false;
  }
  if (saw_pq_opt && vp.quantization != VectorQuantization::kPq) {
    err_out = "ERR PQ_* parameters require QUANTIZATION PQ";
    return false;
  }
  if (vp.quantization == VectorQuantization::kPq) {
    const size_t eff_m = ResolvePqM(vp.dim, vp.pq_nbits, vp.pq_m);
    if (eff_m == 0 || eff_m > vp.dim || (vp.dim % eff_m) != 0) {
      err_out = "ERR DIM must be divisible by PQ_M";
      return false;
    }
    const size_t min_train = size_t{1} << vp.pq_nbits;
    const size_t eff_ts = ResolvePqTrainSize(vp.pq_nbits, vp.pq_train_size);
    if (eff_ts < min_train) {
      err_out = "ERR PQ_TRAIN_SIZE must be >= 2^PQ_NBITS";
      return false;
    }
  }
  return true;
}

bool ParseVectorQuantizationArg(std::string_view qstr, VectorQuantization& out, std::string& err_out) {
  if (MatchArg(qstr, "NONE")) {
    out = VectorQuantization::kNone;
    return true;
  }
  if (MatchArg(qstr, "SQ8")) {
    out = VectorQuantization::kSq8;
    return true;
  }
  if (MatchArg(qstr, "BQ")) {
    out = VectorQuantization::kBq;
    return true;
  }
  if (MatchArg(qstr, "RABITQ")) {
    out = VectorQuantization::kRabitq;
    return true;
  }
  if (MatchArg(qstr, "PQ")) {
    out = VectorQuantization::kPq;
    return true;
  }
  err_out = "ERR unknown QUANTIZATION, expected NONE, SQ8, BQ, RABITQ, or PQ";
  return false;
}

bool ParseVectorDataTypeArg(std::string_view dtype_str, VectorDataType& out, std::string& err_out) {
  if (MatchArg(dtype_str, "FLOAT32")) {
    out = VectorDataType::kFloat32;
    return true;
  }
  if (MatchArg(dtype_str, "FLOAT64")) {
    out = VectorDataType::kFloat64;
    return true;
  }
  if (MatchArg(dtype_str, "FLOAT16")) {
    out = VectorDataType::kFloat16;
    return true;
  }
  if (MatchArg(dtype_str, "BFLOAT16")) {
    out = VectorDataType::kBFloat16;
    return true;
  }
  err_out = "ERR unknown VECTOR TYPE, expected FLOAT32, FLOAT64, FLOAT16, or BFLOAT16";
  return false;
}

bool ParseVectorRerankArg(std::string_view rstr, VectorRerankType& out, std::string& err_out) {
  if (MatchArg(rstr, "NONE")) {
    out = VectorRerankType::kNone;
    return true;
  }
  if (MatchArg(rstr, "FP16")) {
    out = VectorRerankType::kFp16;
    return true;
  }
  if (MatchArg(rstr, "SQ8")) {
    out = VectorRerankType::kSq8;
    return true;
  }
  err_out = "ERR unknown RERANK, expected NONE, FP16, or SQ8";
  return false;
}

bool ParseVectorMetricArg(std::string_view mstr, DistanceMetric& out, std::string& err_out) {
  if (MatchArg(mstr, "L2")) {
    out = DistanceMetric::kL2;
    return true;
  }
  if (MatchArg(mstr, "COSINE")) {
    out = DistanceMetric::kCosine;
    return true;
  }
  if (MatchArg(mstr, "IP")) {
    out = DistanceMetric::kIP;
    return true;
  }
  err_out = "ERR unknown DISTANCE_METRIC, expected L2, COSINE, or IP";
  return false;
}

bool ParseSingleVectorParam(const std::vector<std::string>& args, size_t& i, size_t argc, VectorFieldParams& vp,
                            bool& has_dim, bool& has_metric, bool& handled, std::string& err_out) {
  handled = true;
  std::string_view param = args[i];
  if (MatchArg(param, "TYPE")) {
    if (i + 1 >= argc) {
      err_out = "ERR TYPE requires a value";
      return false;
    }
    if (!ParseVectorDataTypeArg(args[i + 1], vp.data_type, err_out)) return false;
    i += 2;
    return true;
  }
  if (MatchArg(param, "QUANTIZATION")) {
    if (i + 1 >= argc) {
      err_out = "ERR QUANTIZATION requires a value";
      return false;
    }
    if (!ParseVectorQuantizationArg(args[i + 1], vp.quantization, err_out)) return false;
    i += 2;
    return true;
  }
  if (MatchArg(param, "RERANK")) {
    if (i + 1 >= argc) {
      err_out = "ERR RERANK requires a value";
      return false;
    }
    if (!ParseVectorRerankArg(args[i + 1], vp.rerank, err_out)) return false;
    i += 2;
    return true;
  }
  if (MatchArg(param, "OVERSAMPLE")) {
    if (i + 1 >= argc) {
      err_out = "ERR OVERSAMPLE requires a value";
      return false;
    }
    if (!ParsePositiveIntArg(args[i + 1], 1024, vp.bq_oversample)) {
      err_out = "ERR OVERSAMPLE must be a positive integer (<= 1024)";
      return false;
    }
    i += 2;
    return true;
  }
  if (MatchArg(param, "DIM")) {
    if (i + 1 >= argc) {
      err_out = "ERR DIM requires a value";
      return false;
    }
    if (!ParsePositiveIntArg(args[i + 1], 65536, vp.dim)) {
      err_out = "ERR DIM must be a positive integer (<= 65536)";
      return false;
    }
    has_dim = true;
    i += 2;
    return true;
  }
  if (MatchArg(param, "DISTANCE_METRIC")) {
    if (i + 1 >= argc) {
      err_out = "ERR DISTANCE_METRIC requires a value";
      return false;
    }
    if (!ParseVectorMetricArg(args[i + 1], vp.metric, err_out)) return false;
    has_metric = true;
    i += 2;
    return true;
  }
  if (MatchArg(param, "M")) {
    if (i + 1 >= argc) {
      err_out = "ERR M requires a value";
      return false;
    }
    if (!ParsePositiveIntArg(args[i + 1], 1024, vp.m)) {
      err_out = "ERR M must be a positive integer (<= 1024)";
      return false;
    }
    i += 2;
    return true;
  }
  if (MatchArg(param, "EF_CONSTRUCTION")) {
    if (i + 1 >= argc) {
      err_out = "ERR EF_CONSTRUCTION requires a value";
      return false;
    }
    if (!ParsePositiveIntArg(args[i + 1], 100000, vp.ef_construction)) {
      err_out = "ERR EF_CONSTRUCTION must be a positive integer (<= 100000)";
      return false;
    }
    i += 2;
    return true;
  }
  handled = false;
  return true;
}

bool ParseVectorFieldSpec(const std::vector<std::string>& args, size_t& i, size_t argc, VectorFieldParams& vp,
                          std::string& err_out) {
  if (i >= argc) {
    err_out = "ERR VECTOR field requires algorithm (FLAT)";
    return false;
  }
  std::string_view algo_str = args[i++];
  if (MatchArg(algo_str, "FLAT")) {
    vp.algorithm = VectorAlgorithm::kFlat;
  } else if (MatchArg(algo_str, "HNSW")) {
    vp.algorithm = VectorAlgorithm::kHnsw;
  } else {
    err_out = "ERR unknown VECTOR algorithm, expected FLAT or HNSW";
    return false;
  }

  size_t param_end = argc;
  bool has_attr_count = false;
  if (i < argc && !args[i].empty() && std::isdigit(static_cast<unsigned char>(args[i][0]))) {
    char* ep = nullptr;
    long attr_cnt = std::strtol(args[i].c_str(), &ep, 10);
    if (*ep == '\0' && attr_cnt >= 0) {
      i++;
      if (static_cast<size_t>(attr_cnt) > argc - i) {
        err_out = "ERR VECTOR attribute count exceeds arguments";
        return false;
      }
      param_end = i + static_cast<size_t>(attr_cnt);
      has_attr_count = true;
    }
  }

  bool has_dim = false, has_metric = false, saw_pq_opt = false;
  while (i < param_end) {
    bool handled = false;
    if (!ParsePqOption(args, i, param_end, vp, saw_pq_opt, handled, err_out)) return false;
    if (handled) continue;
    if (!ParseSingleVectorParam(args, i, param_end, vp, has_dim, has_metric, handled, err_out)) {
      return false;
    }
    if (!handled) break;
  }
  if (has_attr_count && i != param_end) {
    err_out = "ERR unexpected VECTOR attribute";
    return false;
  }
  return ValidateVectorFieldParams(vp, has_dim, has_metric, saw_pq_opt, err_out);
}

void ReplyVectorFieldInfo(ValkeyModuleCtx* ctx, const IndexEntry& entry, const FieldSpec& f) {
  const auto& vp = f.vector_params;
  long vec_info_len = (vp.algorithm == VectorAlgorithm::kHnsw) ? 12 : 8;
  if (vp.quantization != VectorQuantization::kNone) vec_info_len += 2;
  if (vp.quantization == VectorQuantization::kPq) vec_info_len += 10;
  if (vp.rerank != VectorRerankType::kNone) vec_info_len += 4;
  ValkeyModule_ReplyWithArray(ctx, vec_info_len);
  ValkeyModule_ReplyWithCString(ctx, f.name.c_str());
  ValkeyModule_ReplyWithSimpleString(ctx, "VECTOR");
  ValkeyModule_ReplyWithSimpleString(ctx, "algorithm");
  ValkeyModule_ReplyWithSimpleString(ctx, VectorAlgorithmName(vp.algorithm));
  ValkeyModule_ReplyWithSimpleString(ctx, "dim");
  ValkeyModule_ReplyWithLongLong(ctx, static_cast<long long>(vp.dim));
  ValkeyModule_ReplyWithSimpleString(ctx, "distance_metric");
  ValkeyModule_ReplyWithSimpleString(ctx, DistanceMetricName(vp.metric));
  if (vp.algorithm == VectorAlgorithm::kHnsw) {
    ValkeyModule_ReplyWithSimpleString(ctx, "m");
    ValkeyModule_ReplyWithLongLong(ctx, static_cast<long long>(vp.m));
    ValkeyModule_ReplyWithSimpleString(ctx, "ef_construction");
    ValkeyModule_ReplyWithLongLong(ctx, static_cast<long long>(vp.ef_construction));
  }
  if (vp.quantization != VectorQuantization::kNone) {
    ValkeyModule_ReplyWithSimpleString(ctx, "quantization");
    ValkeyModule_ReplyWithSimpleString(ctx, VectorQuantizationName(vp.quantization));
  }
  if (vp.quantization == VectorQuantization::kPq) {
    const auto* vidx = entry.vector_indices.Get(f.name);
    const auto pq_state = vidx ? vidx->PqTrainingState() : gemini_search::PqState::kWarmup;
    ValkeyModule_ReplyWithSimpleString(ctx, "pq_m");
    ValkeyModule_ReplyWithLongLong(ctx, static_cast<long long>(ResolvePqM(vp.dim, vp.pq_nbits, vp.pq_m)));
    ValkeyModule_ReplyWithSimpleString(ctx, "pq_nbits");
    ValkeyModule_ReplyWithLongLong(ctx, static_cast<long long>(vp.pq_nbits));
    ValkeyModule_ReplyWithSimpleString(ctx, "pq_train_size");
    ValkeyModule_ReplyWithLongLong(ctx, static_cast<long long>(ResolvePqTrainSize(vp.pq_nbits, vp.pq_train_size)));
    ValkeyModule_ReplyWithSimpleString(ctx, "pq_rotate");
    ValkeyModule_ReplyWithSimpleString(ctx, vp.pq_rotate ? "ON" : "OFF");
    ValkeyModule_ReplyWithSimpleString(ctx, "pq_state");
    ValkeyModule_ReplyWithSimpleString(ctx, gemini_search::PqStateName(pq_state));
  }
  if (vp.rerank != VectorRerankType::kNone) {
    ValkeyModule_ReplyWithSimpleString(ctx, "rerank");
    ValkeyModule_ReplyWithSimpleString(ctx, VectorRerankTypeName(vp.rerank));
    ValkeyModule_ReplyWithSimpleString(ctx, "oversample");
    ValkeyModule_ReplyWithLongLong(ctx, static_cast<long long>(vp.bq_oversample));
  }
}

}  // namespace

bool ParseCreateSpec(const std::vector<std::string>& args, IndexSpec& out_spec,
                     std::string& err_out) {
  if (args.size() < 4) {
    err_out = "ERR wrong number of arguments for 'FT.CREATE' command";
    return false;
  }

  size_t argc = args.size();
  const std::string& index_name = args[0];

  size_t i = 1;
  std::vector<std::string> prefixes;
  IndexSourceType source_type = IndexSourceType::kHash;

  if (i < argc && MatchArg(args[i], "ON")) {
    i++;
    if (i >= argc) {
      err_out = "ERR ON requires HASH or JSON";
      return false;
    }
    if (MatchArg(args[i], "HASH")) {
      source_type = IndexSourceType::kHash;
    } else if (MatchArg(args[i], "JSON")) {
      source_type = IndexSourceType::kJson;
    } else {
      err_out = "ERR ON requires HASH or JSON";
      return false;
    }
    i++;
    if (i >= argc || !MatchArg(args[i], "PREFIX")) {
      err_out = "ERR expected PREFIX after ON HASH/JSON";
      return false;
    }
    i++;
    if (i >= argc) {
      err_out = "ERR PREFIX requires a count";
      return false;
    }
    char* endptr = nullptr;
    long prefix_count = std::strtol(args[i].c_str(), &endptr, 10);
    i++;
    if (*endptr != '\0' || prefix_count <= 0) {
      err_out = "ERR PREFIX count must be a positive integer";
      return false;
    }
    for (long p = 0; p < prefix_count; p++) {
      if (i >= argc) {
        err_out = "ERR not enough PREFIX values";
        return false;
      }
      prefixes.push_back(args[i]);
      i++;
    }
  }

  std::string index_language = "english";
  std::string index_language_field;
  std::string index_custom_dict;
  std::vector<std::string> custom_stopwords;
  bool has_custom_stopwords = false;
  bool idx_nofreqs = false;
  bool idx_nooffsets = false;
  bool idx_nohl = false;
  int idx_temporary = 0;
  std::string idx_filter_expr;
  bool idx_skip_initial_scan = false;

  while (i < argc && !MatchArg(args[i], "SCHEMA")) {
    std::string_view opt = args[i];
    if (MatchArg(opt, "LANGUAGE")) {
      i++;
      if (i >= argc) { err_out = "ERR LANGUAGE requires a value"; return false; }
      index_language = args[i];
      i++;
    } else if (MatchArg(opt, "LANGUAGE_FIELD")) {
      i++;
      if (i >= argc) { err_out = "ERR LANGUAGE_FIELD requires a field name"; return false; }
      index_language_field = args[i];
      i++;
    } else if (MatchArg(opt, "DICT")) {
      i++;
      if (i >= argc) { err_out = "ERR DICT requires a dictionary name"; return false; }
      index_custom_dict = args[i];
      i++;
    } else if (MatchArg(opt, "STOPWORDS")) {
      i++;
      if (i >= argc) { err_out = "ERR STOPWORDS requires count"; return false; }
      char* ep = nullptr;
      long sw_count = std::strtol(args[i].c_str(), &ep, 10);
      i++;
      if (*ep != '\0' || sw_count < 0) {
        err_out = "ERR STOPWORDS count must be non-negative";
        return false;
      }
      has_custom_stopwords = true;
      for (long sw = 0; sw < sw_count; sw++) {
        if (i >= argc) { err_out = "ERR not enough STOPWORDS"; return false; }
        custom_stopwords.push_back(args[i]);
        i++;
      }
    } else if (MatchArg(opt, "NOFREQS")) {
      idx_nofreqs = true;
      i++;
    } else if (MatchArg(opt, "NOOFFSETS")) {
      idx_nooffsets = true;
      i++;
    } else if (MatchArg(opt, "NOHL")) {
      idx_nohl = true;
      i++;
    } else if (MatchArg(opt, "TEMPORARY")) {
      i++;
      if (i >= argc) { err_out = "ERR TEMPORARY requires seconds"; return false; }
      char* ep = nullptr;
      idx_temporary = static_cast<int>(std::strtol(args[i].c_str(), &ep, 10));
      if (*ep != '\0' || idx_temporary < 0) {
        err_out = "ERR TEMPORARY must be non-negative";
        return false;
      }
      i++;
    } else if (MatchArg(opt, "SKIPINITIALSCAN")) {
      idx_skip_initial_scan = true;
      i++;
    } else if (MatchArg(opt, "FILTER")) {
      i++;
      if (i >= argc) { err_out = "ERR FILTER requires an expression"; return false; }
      idx_filter_expr = args[i];
      ExprNode test_expr;
      std::string expr_err;
      if (!ParseExpr(idx_filter_expr, test_expr, expr_err)) {
        err_out = expr_err;
        return false;
      }
      i++;
    } else if (MatchArg(opt, "MAXTEXTFIELDS") || MatchArg(opt, "NOFIELDS")) {
      i++;
    } else if (MatchArg(opt, "SCORE")) {
      i++;
      if (i >= argc) { err_out = "ERR SCORE requires a value"; return false; }
      char* ep = nullptr;
      double sc = std::strtod(args[i].c_str(), &ep);
      if (*ep != '\0' || !std::isfinite(sc) || sc < 0.0) {
        err_out = "ERR SCORE must be a non-negative finite number";
        return false;
      }
      i++;
    } else if (MatchArg(opt, "SCORE_FIELD") || MatchArg(opt, "PAYLOAD_FIELD")) {
      i++;
      if (i >= argc) { err_out = "ERR option requires a field name"; return false; }
      i++;
    } else {
      break;
    }
  }

  if (i >= argc || !MatchArg(args[i], "SCHEMA")) {
    err_out = "ERR syntax error, expected SCHEMA keyword";
    return false;
  }
  i++;

  std::vector<FieldSpec> fields;
  while (i < argc) {
    if (i + 1 >= argc) {
      err_out = "ERR syntax error, missing field type";
      return false;
    }

    std::string_view fname = args[i];
    i++;

    FieldSpec fspec;
    fspec.name = std::string(fname);

    // JSON schema: $.path AS alias TYPE
    if (source_type == IndexSourceType::kJson && !fname.empty() && fname[0] == '$') {
      fspec.json_path = std::string(fname);
      if (i + 2 >= argc || !MatchArg(args[i], "AS")) {
        err_out = "ERR JSON field requires AS alias";
        return false;
      }
      i++;
      fspec.name = args[i];
      i++;
    }

    if (i >= argc) {
      err_out = "ERR syntax error, missing field type";
      return false;
    }
    std::string_view ftype_str = args[i];
    i++;

    if (MatchArg(ftype_str, "TAG")) {
      fspec.type = FieldType::kTag;
    } else if (MatchArg(ftype_str, "NUMERIC")) {
      fspec.type = FieldType::kNumeric;
    } else if (MatchArg(ftype_str, "VECTOR")) {
      fspec.type = FieldType::kVector;
      if (!ParseVectorFieldSpec(args, i, argc, fspec.vector_params, err_out)) {
        return false;
      }
    } else if (MatchArg(ftype_str, "TEXT")) {
      fspec.type = FieldType::kText;
    } else if (MatchArg(ftype_str, "GEO")) {
      fspec.type = FieldType::kGeo;
    } else if (MatchArg(ftype_str, "GEOSHAPE")) {
      fspec.type = FieldType::kGeoShape;
      if (i < argc) {
        std::string_view cs = args[i];
        if (MatchArg(cs, "FLAT")) {
          fspec.geoshape_coord = GeoShapeCoord::kFlat;
          i++;
        } else if (MatchArg(cs, "SPHERICAL")) {
          fspec.geoshape_coord = GeoShapeCoord::kSpherical;
          i++;
        }
      }
    } else {
      err_out = "ERR unknown field type, expected TAG, NUMERIC, TEXT, VECTOR, GEO, or GEOSHAPE";
      return false;
    }

    while (i < argc) {
      std::string_view attr = args[i];
      if (MatchArg(attr, "SORTABLE")) {
        fspec.sortable = true;
        i++;
      } else if (MatchArg(attr, "NOINDEX")) {
        fspec.noindex = true;
        i++;
      } else if (MatchArg(attr, "NOSTEM") && fspec.type == FieldType::kText) {
        fspec.nostem = true;
        i++;
      } else if (MatchArg(attr, "WEIGHT") && fspec.type == FieldType::kText) {
        i++;
        if (i >= argc) { err_out = "ERR WEIGHT requires a value"; return false; }
        char* ep = nullptr;
        fspec.weight = std::strtod(args[i].c_str(), &ep);
        if (*ep != '\0' || !std::isfinite(fspec.weight) || fspec.weight < 0) {
          err_out = "ERR WEIGHT must be a non-negative finite number";
          return false;
        }
        i++;
      } else if (MatchArg(attr, "PHONETIC") && fspec.type == FieldType::kText) {
        i++;
        if (i >= argc) { err_out = "ERR PHONETIC requires a matcher"; return false; }
        fspec.phonetic = args[i];
        i++;
      } else if (MatchArg(attr, "SEPARATOR") && fspec.type == FieldType::kTag) {
        i++;
        if (i >= argc) { err_out = "ERR SEPARATOR requires a single character"; return false; }
        if (args[i].size() != 1) {
          err_out = "ERR SEPARATOR must be a single character";
          return false;
        }
        fspec.tag_separator = args[i][0];
        i++;
      } else if (MatchArg(attr, "CASESENSITIVE") && fspec.type == FieldType::kTag) {
        fspec.case_sensitive = true;
        i++;
      } else if (MatchArg(attr, "WITHSUFFIXTRIE") &&
                 (fspec.type == FieldType::kText || fspec.type == FieldType::kTag)) {
        i++;
      } else if (MatchArg(attr, "INDEXMISSING")) {
        fspec.index_missing = true;
        i++;
      } else if (MatchArg(attr, "INDEXEMPTY")) {
        fspec.index_empty = true;
        i++;
      } else {
        break;
      }
    }

    for (auto& existing : fields) {
      if (existing.name == fspec.name) {
        err_out = "ERR duplicate field name in schema";
        return false;
      }
    }

    fields.push_back(std::move(fspec));
  }

  if (fields.empty()) {
    err_out = "ERR schema requires at least one field";
    return false;
  }

  out_spec = IndexSpec{index_name, std::move(fields), std::move(prefixes),
                       index_language, source_type,
                       std::move(custom_stopwords), has_custom_stopwords,
                       idx_nofreqs, idx_nooffsets, idx_nohl, idx_temporary,
                       std::move(idx_filter_expr), idx_skip_initial_scan,
                       std::move(index_language_field),
                       std::move(index_custom_dict),
                       /*instance_id=*/0};
  return true;
}

bool ApplyLocalCreate(ValkeyModuleCtx* ctx, const std::vector<std::string>& args,
                      bool is_cluster_mode, std::string& err_out, uint64_t instance_id) {
  (void)is_cluster_mode;
  if (ctx && ValkeyModule_GetSelectedDb(ctx) != 0) {
    err_out = "ERR Cannot create index on db != 0";
    return false;
  }
  IndexSpec spec;
  if (!ParseCreateSpec(args, spec, err_out)) return false;

  std::string idx_str = spec.name;
  std::shared_ptr<IndexEntry> entry_ptr;
  {
    std::unique_lock<std::shared_mutex> lk(GetIndicesMutex());
    std::shared_lock<std::shared_mutex> alk(GetAliasesMutex());
    if (GetAliases().count(idx_str)) {
      err_out = "ERR alias already exists";
      return false;
    }
    auto [it, inserted] = GetIndices().try_emplace(idx_str, std::make_shared<IndexEntry>());
    if (!inserted) {
      err_out = "ERR index already exists";
      return false;
    }
    entry_ptr = it->second;
    entry_ptr->generation = NextIndexGeneration();
    spec.instance_id = (instance_id != 0) ? instance_id : entry_ptr->generation;
    entry_ptr->spec = std::move(spec);
    entry_ptr->RefreshQuerySchema();
    TouchIndex(*entry_ptr);
  }

  // Indices are persisted via RDB aux_save2 (both standalone and cluster) rather than
  // keyspace anchor keys, so allkeys-* eviction, DEL, EXPIRE, or RENAME cannot corrupt them.

  if (entry_ptr->spec.HasPrefixes() && !entry_ptr->spec.skip_initial_scan) {
    StartOrRunInitialScan(ctx, *entry_ptr);
  }
  return true;
}

static bool DeleteDocumentKey(ValkeyModuleCtx* ctx, ValkeyModuleString* name) {
  auto* key = static_cast<ValkeyModuleKey*>(ValkeyModule_OpenKey(ctx, name, VALKEYMODULE_WRITE));
  if (!key) return false;
  bool deleted = ValkeyModule_KeyType(key) != VALKEYMODULE_KEYTYPE_EMPTY &&
                 ValkeyModule_DeleteKey(key) == VALKEYMODULE_OK;
  ValkeyModule_CloseKey(key);
  if (deleted) ValkeyModule_NotifyKeyspaceEvent(ctx, VALKEYMODULE_NOTIFY_GENERIC, "del", name);
  return deleted;
}

static bool IsReplay(ValkeyModuleCtx* ctx) {
  return ValkeyModule_GetContextFlags(ctx) & (VALKEYMODULE_CTX_FLAGS_REPLICATED | VALKEYMODULE_CTX_FLAGS_LOADING);
}

bool ApplyLocalDropIndex(ValkeyModuleCtx* ctx, const std::vector<std::string>& args,
                         bool is_cluster_mode, bool idempotent_missing, std::string& err_out) {
  if (args.empty() || args.size() > 2) {
    err_out = "ERR wrong number of arguments for 'FT.DROPINDEX' command";
    return false;
  }
  bool delete_docs = false;
  if (args.size() == 2) {
    if (!MatchArg(args[1], "DD")) {
      err_out = "ERR unknown option, expected DD";
      return false;
    }
    delete_docs = true;
  }

  std::string idx_str = ResolveAlias(args[0]);
  std::vector<std::string> doc_ids;
  bool dropped_was_skip = false;
  uint64_t dropped_instance_id = 0;
  {
    std::unique_lock<std::shared_mutex> lk(GetIndicesMutex());
    auto it = GetIndices().find(idx_str);
    if (it == GetIndices().end()) {
      if (idempotent_missing) return true;
      err_out = "ERR index not found";
      return false;
    }
    dropped_was_skip = it->second->spec.skip_initial_scan;
    dropped_instance_id = it->second->spec.instance_id;
    if (delete_docs) {
      std::shared_lock<std::shared_mutex> idx_lk(it->second->Mutex());
      doc_ids = it->second->doc_store.AllIds();
      // Check the whole set before touching the index, aliases or any keys.
      // Cluster requests were authorized by the coordinator before dispatch.
      if (!is_cluster_mode && !IsReplay(ctx)) {
        gemini::KeyAcl acl(ctx);
        for (const auto& id : doc_ids) {
          if (!acl.Allows(id, VALKEYMODULE_CMD_KEY_DELETE)) {
            err_out = "NOPERM insufficient key permissions for FT.DROPINDEX DD";
            return false;
          }
        }
      }
    }
    StopBackgroundIndexing(ctx, idx_str);
    RemoveIndexCursors(idx_str);
    GetIndices().erase(it);
    {
      std::unique_lock<std::shared_mutex> alk(GetAliasesMutex());
      for (auto ait = GetAliases().begin(); ait != GetAliases().end(); ) {
        if (ait->second == idx_str) ait = GetAliases().erase(ait);
        else ++ait;
      }
    }
  }

  if (dropped_was_skip) {
    OnSkipIndexDropped(ctx, idx_str, dropped_instance_id);
  }

  for (const auto& doc_id : doc_ids) {
    ValkeyModuleString* dk = ValkeyModule_CreateString(ctx, doc_id.data(), doc_id.size());
    // Replay the exact mutations. Replicas and AOF replay can have different
    // initial scan progress, so they must never recompute the DD set.
    if (DeleteDocumentKey(ctx, dk) && !IsReplay(ctx)) {
      ValkeyModule_Replicate(ctx, "DEL", "s", dk);
    }
    ValkeyModule_FreeString(ctx, dk);
  }
  return true;
}

// FT.CREATE <index_name> [ON HASH|JSON PREFIX <count> <prefix> ...] SCHEMA <field> <type> [params...]
int FtCreateCommand(ValkeyModuleCtx* ctx, ValkeyModuleString** argv,
                           int argc) {
  if (argc < 5) return ValkeyModule_WrongArity(ctx);
  ValkeyModule_AutoMemory(ctx);

  std::vector<std::string> args;
  args.reserve(static_cast<size_t>(argc - 1));
  for (int i = 1; i < argc; i++) args.emplace_back(ArgView(argv[i]));

  IndexSpec spec_check;
  std::string err;
  if (!ParseCreateSpec(args, spec_check, err)) {
    return ValkeyModule_ReplyWithError(ctx, err.c_str());
  }

  {
    std::shared_lock<std::shared_mutex> lk(GetIndicesMutex());
    std::shared_lock<std::shared_mutex> alk(GetAliasesMutex());
    if (GetAliases().count(spec_check.name)) {
      return ValkeyModule_ReplyWithError(ctx, "ERR alias already exists");
    }
    if (GetIndices().find(spec_check.name) != GetIndices().end()) {
      return ValkeyModule_ReplyWithError(ctx, "ERR index already exists");
    }
  }

  int ctx_flags = ValkeyModule_GetContextFlags(ctx);
  bool is_replica_or_replay = (ctx_flags & (VALKEYMODULE_CTX_FLAGS_REPLICATED |
                                            VALKEYMODULE_CTX_FLAGS_REPLICA |
                                            VALKEYMODULE_CTX_FLAGS_LOADING |
                                            VALKEYMODULE_CTX_FLAGS_SLOT_IMPORT_CLIENT)) != 0;
  auto& mgr = gemini_search::ClusterManager::Instance();
  if (!is_replica_or_replay && mgr.IsClusterScatterEnabled()) {
    return gemini_search::ExecuteClusterDdl(
        ctx, gemini_search::RpcOpCode::kRpcDdlCreate, "FT.CREATE", args, /*reply_integer=*/false);
  }

  uint64_t next_instance_id = 0;
  if (mgr.IsClusterMode() && !is_replica_or_replay) {
    next_instance_id = mgr.GetSchemaEpoch() + 1;
  }
  if (!ApplyLocalCreate(ctx, args, mgr.IsClusterMode(), err, next_instance_id)) {
    return ValkeyModule_ReplyWithError(ctx, err.c_str());
  }
  uint64_t assigned_id = next_instance_id;
  if (assigned_id == 0) {
    if (auto ep = GetIndexEntryShared(spec_check.name)) assigned_id = ep->spec.instance_id;
  }
  ValkeyModule_ReplicateVerbatim(ctx);
  if (!is_replica_or_replay && assigned_id != 0) {
    ReplicateDdlCommand(ctx, "FT._IDXID", {spec_check.name, std::to_string(assigned_id)});
  }
  if (mgr.IsClusterMode() && !is_replica_or_replay) {
    PersistAndReplicateSchemaEpoch(ctx, next_instance_id);
  }
  return ValkeyModule_ReplyWithSimpleString(ctx, "OK");
}

// FT.DROPINDEX <index_name> [DD]
int FtDropIndexCommand(ValkeyModuleCtx* ctx, ValkeyModuleString** argv,
                              int argc) {
  if (argc != 2 && argc != 3) return ValkeyModule_WrongArity(ctx);
  ValkeyModule_AutoMemory(ctx);

  std::vector<std::string> args;
  args.reserve(static_cast<size_t>(argc - 1));
  for (int i = 1; i < argc; i++) args.emplace_back(ArgView(argv[i]));

  if (args.size() == 2 && !MatchArg(args[1], "DD")) {
    return ValkeyModule_ReplyWithError(ctx, "ERR unknown option, expected DD");
  }

  if (args.size() == 2) {
    if (ValkeyModule_GetSelectedDb(ctx) != 0) {
      return ValkeyModule_ReplyWithError(ctx, "ERR FT.DROPINDEX DD requires database 0");
    }
    const bool cluster = gemini_search::ClusterManager::Instance().IsClusterMode();
    if (!IsReplay(ctx) && !gemini::KeyAcl(ctx).AllowsDynamicDelete(cluster)) {
      return ValkeyModule_ReplyWithError(ctx, cluster
          ? "NOPERM cluster FT.DROPINDEX DD requires one selector with write access to all keys"
          : "NOPERM FT.DROPINDEX DD requires a single ACL selector");
    }
  }

  std::string idx_str = ResolveAlias(args[0]);
  {
    std::shared_lock<std::shared_mutex> lk(GetIndicesMutex());
    if (GetIndices().find(idx_str) == GetIndices().end()) {
      return ValkeyModule_ReplyWithError(ctx, "ERR index not found");
    }
  }

  int ctx_flags = ValkeyModule_GetContextFlags(ctx);
  bool is_replica_or_replay = (ctx_flags & (VALKEYMODULE_CTX_FLAGS_REPLICATED |
                                            VALKEYMODULE_CTX_FLAGS_REPLICA |
                                            VALKEYMODULE_CTX_FLAGS_LOADING |
                                            VALKEYMODULE_CTX_FLAGS_SLOT_IMPORT_CLIENT)) != 0;
  auto& mgr = gemini_search::ClusterManager::Instance();
  if (!is_replica_or_replay && mgr.IsClusterScatterEnabled()) {
    return gemini_search::ExecuteClusterDdl(
        ctx, gemini_search::RpcOpCode::kRpcDdlDrop, "FT.DROPINDEX", args, /*reply_integer=*/false);
  }

  std::string err;
  if (!ApplyLocalDropIndex(ctx, args, mgr.IsClusterMode(), /*idempotent_missing=*/false, err)) {
    return ValkeyModule_ReplyWithError(ctx, err.c_str());
  }
  ReplicateDdlCommand(ctx, "FT.DROPINDEX", args);
  if (mgr.IsClusterMode() && !is_replica_or_replay) {
    PersistAndReplicateSchemaEpoch(ctx, mgr.AdvanceSchemaEpoch());
  }
  return ValkeyModule_ReplyWithSimpleString(ctx, "OK");
}

// Shared FT.INFO reply formatter (standalone + cluster)
void ReplyWithIndexInfo(
    ValkeyModuleCtx* ctx, const IndexEntry& entry, uint64_t num_docs, uint64_t num_terms,
    uint64_t inverted_bytes, uint64_t vector_bytes, bool bg_indexing, double percent_indexed,
    uint64_t cursor_idle, uint64_t cursor_created, uint64_t cursor_expired,
    const gemini_search::FieldFailures& failures,
    const std::vector<std::tuple<std::string, uint64_t, bool, double>>* cluster_shards) {
  long info_len = (entry.spec.HasPrefixes() ? 10 : 8) + 42 +
                  (!entry.spec.custom_dict.empty() ? 2 : 0) +
                  (cluster_shards != nullptr ? 2 : 0);
  ReplyWithMapOrArray(ctx, info_len / 2);

  ValkeyModule_ReplyWithSimpleString(ctx, "index_name");
  ValkeyModule_ReplyWithCString(ctx, entry.spec.name.c_str());

  ValkeyModule_ReplyWithSimpleString(ctx, "num_docs");
  ValkeyModule_ReplyWithLongLong(ctx, static_cast<long long>(num_docs));

  ValkeyModule_ReplyWithSimpleString(ctx, "language");
  ValkeyModule_ReplyWithCString(ctx, entry.spec.language.c_str());

  if (!entry.spec.custom_dict.empty()) {
    ValkeyModule_ReplyWithSimpleString(ctx, "custom_dict");
    ValkeyModule_ReplyWithCString(ctx, entry.spec.custom_dict.c_str());
  }

  if (entry.spec.HasPrefixes()) {
    ValkeyModule_ReplyWithSimpleString(ctx, "index_definition");
    long def_len = 2 + static_cast<long>(entry.spec.prefixes.size());
    ValkeyModule_ReplyWithArray(ctx, def_len);
    ValkeyModule_ReplyWithSimpleString(ctx, "key_type");
    ValkeyModule_ReplyWithSimpleString(
        ctx, entry.spec.source_type == IndexSourceType::kJson ? "JSON" : "HASH");
    for (auto& p : entry.spec.prefixes) {
      ValkeyModule_ReplyWithCString(ctx, p.c_str());
    }
  }

  ValkeyModule_ReplyWithSimpleString(ctx, "fields");
  ValkeyModule_ReplyWithArray(ctx, static_cast<long>(entry.spec.fields.size()));
  for (auto& f : entry.spec.fields) {
    if (f.type == FieldType::kVector) {
      ReplyVectorFieldInfo(ctx, entry, f);
    } else {
      long attr_count = 2;
      if (f.nostem) attr_count++;
      if (f.sortable) attr_count++;
      if (f.noindex) attr_count++;
      if (f.index_missing) attr_count++;
      if (f.index_empty) attr_count++;
      if (f.weight != 1.0) attr_count += 2;
      if (!f.json_path.empty()) attr_count += 2;
      ValkeyModule_ReplyWithArray(ctx, attr_count);
      ValkeyModule_ReplyWithCString(ctx, f.name.c_str());
      ValkeyModule_ReplyWithSimpleString(ctx, FieldTypeName(f.type));
      if (f.nostem) ValkeyModule_ReplyWithSimpleString(ctx, "NOSTEM");
      if (f.sortable) ValkeyModule_ReplyWithSimpleString(ctx, "SORTABLE");
      if (f.noindex) ValkeyModule_ReplyWithSimpleString(ctx, "NOINDEX");
      if (f.index_missing) ValkeyModule_ReplyWithSimpleString(ctx, "INDEXMISSING");
      if (f.index_empty) ValkeyModule_ReplyWithSimpleString(ctx, "INDEXEMPTY");
      if (f.weight != 1.0) {
        ValkeyModule_ReplyWithSimpleString(ctx, "WEIGHT");
        ValkeyModule_ReplyWithCString(ctx, std::to_string(f.weight).c_str());
      }
      if (!f.json_path.empty()) {
        ValkeyModule_ReplyWithSimpleString(ctx, "json_path");
        ValkeyModule_ReplyWithCString(ctx, f.json_path.c_str());
      }
    }
  }

  auto FormatMb = [](uint64_t bytes) -> std::string {
    char buf[32];
    std::snprintf(buf, sizeof(buf), "%.4f", static_cast<double>(bytes) / (1024.0 * 1024.0));
    return std::string(buf);
  };

  ValkeyModule_ReplyWithSimpleString(ctx, "num_terms");
  ValkeyModule_ReplyWithLongLong(ctx, static_cast<long long>(num_terms));

  ValkeyModule_ReplyWithSimpleString(ctx, "inverted_sz_mb");
  ValkeyModule_ReplyWithCString(ctx, FormatMb(inverted_bytes).c_str());

  ValkeyModule_ReplyWithSimpleString(ctx, "vector_index_sz_mb");
  ValkeyModule_ReplyWithCString(ctx, FormatMb(vector_bytes).c_str());

  ValkeyModule_ReplyWithSimpleString(ctx, "total_index_memory_sz_mb");
  ValkeyModule_ReplyWithCString(ctx, FormatMb(inverted_bytes + vector_bytes).c_str());

  size_t doc_mem = entry.doc_store.MemoryUsage(64);
  ValkeyModule_ReplyWithSimpleString(ctx, "doc_table_size_mb");
  ValkeyModule_ReplyWithCString(ctx, FormatMb(doc_mem).c_str());

  ValkeyModule_ReplyWithSimpleString(ctx, "max_doc_id");
  ValkeyModule_ReplyWithLongLong(ctx, static_cast<long long>(num_docs));

  ValkeyModule_ReplyWithSimpleString(ctx, "num_records");
  ValkeyModule_ReplyWithLongLong(ctx, static_cast<long long>(num_terms));

  ValkeyModule_ReplyWithSimpleString(ctx, "sortable_values_size_mb");
  ValkeyModule_ReplyWithCString(ctx, "0.0000");

  ValkeyModule_ReplyWithSimpleString(ctx, "key_table_size_mb");
  ValkeyModule_ReplyWithCString(ctx, FormatMb(doc_mem).c_str());

  const auto& [vectors, geo, shapes, json_errs] = failures;
  ValkeyModule_ReplyWithSimpleString(ctx, "hash_indexing_failures");
  ValkeyModule_ReplyWithLongLong(ctx, static_cast<long long>(vectors + geo + shapes + json_errs));
  ValkeyModule_ReplyWithSimpleString(ctx, "field_indexing_failures");
  ReplyWithMapOrArray(ctx, 4);
  ValkeyModule_ReplyWithSimpleString(ctx, "VECTOR");
  ValkeyModule_ReplyWithLongLong(ctx, static_cast<long long>(vectors));
  ValkeyModule_ReplyWithSimpleString(ctx, "GEO");
  ValkeyModule_ReplyWithLongLong(ctx, static_cast<long long>(geo));
  ValkeyModule_ReplyWithSimpleString(ctx, "GEOSHAPE");
  ValkeyModule_ReplyWithLongLong(ctx, static_cast<long long>(shapes));
  ValkeyModule_ReplyWithSimpleString(ctx, "JSON");
  ValkeyModule_ReplyWithLongLong(ctx, static_cast<long long>(json_errs));

  ValkeyModule_ReplyWithSimpleString(ctx, "cleaning");
  ValkeyModule_ReplyWithLongLong(ctx, 0);

  uint64_t uses = entry.stats ? entry.stats->number_of_uses.load(std::memory_order_relaxed) : 0;
  uint64_t d1 = entry.stats ? entry.stats->dialect_1.load(std::memory_order_relaxed) : 0;
  uint64_t d2 = entry.stats ? entry.stats->dialect_2.load(std::memory_order_relaxed) : 0;
  uint64_t d3 = entry.stats ? entry.stats->dialect_3.load(std::memory_order_relaxed) : 0;
  uint64_t d4 = entry.stats ? entry.stats->dialect_4.load(std::memory_order_relaxed) : 0;
  uint64_t idx_us =
      entry.stats ? entry.stats->total_indexing_time_us.load(std::memory_order_relaxed) : 0;

  ValkeyModule_ReplyWithSimpleString(ctx, "number_of_uses");
  ValkeyModule_ReplyWithLongLong(ctx, static_cast<long long>(uses));

  ValkeyModule_ReplyWithSimpleString(ctx, "total_indexing_time");
  {
    char buf[32];
    std::snprintf(buf, sizeof(buf), "%.3f", static_cast<double>(idx_us) / 1000.0);
    ValkeyModule_ReplyWithCString(ctx, buf);
  }

  ValkeyModule_ReplyWithSimpleString(ctx, "gc_stats");
  ReplyWithMapOrArray(ctx, 2);
  ValkeyModule_ReplyWithSimpleString(ctx, "bytes_collected");
  ValkeyModule_ReplyWithCString(ctx, "0");
  ValkeyModule_ReplyWithSimpleString(ctx, "total_ms_run");
  ValkeyModule_ReplyWithCString(ctx, "0");

  ValkeyModule_ReplyWithSimpleString(ctx, "dialect_stats");
  ReplyWithMapOrArray(ctx, 4);
  ValkeyModule_ReplyWithSimpleString(ctx, "dialect_1");
  ValkeyModule_ReplyWithLongLong(ctx, static_cast<long long>(d1));
  ValkeyModule_ReplyWithSimpleString(ctx, "dialect_2");
  ValkeyModule_ReplyWithLongLong(ctx, static_cast<long long>(d2));
  ValkeyModule_ReplyWithSimpleString(ctx, "dialect_3");
  ValkeyModule_ReplyWithLongLong(ctx, static_cast<long long>(d3));
  ValkeyModule_ReplyWithSimpleString(ctx, "dialect_4");
  ValkeyModule_ReplyWithLongLong(ctx, static_cast<long long>(d4));

  ValkeyModule_ReplyWithSimpleString(ctx, "index_options");
  {
    std::vector<const char*> iopts;
    if (entry.spec.nooffsets) iopts.push_back("NOOFFSETS");
    if (entry.spec.nofreqs) iopts.push_back("NOFREQS");
    if (entry.spec.nohl) iopts.push_back("NOHL");
    ValkeyModule_ReplyWithArray(ctx, static_cast<long>(iopts.size()));
    for (const char* opt : iopts) {
      ValkeyModule_ReplyWithSimpleString(ctx, opt);
    }
  }

  ValkeyModule_ReplyWithSimpleString(ctx, "attributes");
  ValkeyModule_ReplyWithArray(ctx, static_cast<long>(entry.spec.fields.size()));
  for (const auto& f : entry.spec.fields) {
    const std::string& ident = f.json_path.empty() ? f.name : f.json_path;
    std::vector<std::string> kvs;
    kvs.push_back("identifier");
    kvs.push_back(ident);
    kvs.push_back("attribute");
    kvs.push_back(f.name);
    kvs.push_back("type");
    kvs.push_back(FieldTypeName(f.type));
    if (f.type == FieldType::kText) {
      kvs.push_back("WEIGHT");
      kvs.push_back(std::to_string(f.weight));
    } else if (f.type == FieldType::kTag) {
      kvs.push_back("SEPARATOR");
      kvs.emplace_back(1, f.tag_separator);
    }
    long flags = (f.sortable ? 1 : 0) + (f.noindex ? 1 : 0) + (f.nostem ? 1 : 0) +
                 (f.case_sensitive ? 1 : 0) + (f.index_missing ? 1 : 0) +
                 (f.index_empty ? 1 : 0);
    ValkeyModule_ReplyWithArray(ctx, static_cast<long>(kvs.size()) + flags);
    for (const auto& s : kvs) {
      ValkeyModule_ReplyWithStringBuffer(ctx, s.data(), s.size());
    }
    if (f.sortable) ValkeyModule_ReplyWithSimpleString(ctx, "SORTABLE");
    if (f.noindex) ValkeyModule_ReplyWithSimpleString(ctx, "NOINDEX");
    if (f.nostem) ValkeyModule_ReplyWithSimpleString(ctx, "NOSTEM");
    if (f.case_sensitive) ValkeyModule_ReplyWithSimpleString(ctx, "CASESENSITIVE");
    if (f.index_missing) ValkeyModule_ReplyWithSimpleString(ctx, "INDEXMISSING");
    if (f.index_empty) ValkeyModule_ReplyWithSimpleString(ctx, "INDEXEMPTY");
  }

  ValkeyModule_ReplyWithSimpleString(ctx, "cursor_stats");
  ReplyWithMapOrArray(ctx, 4);
  ValkeyModule_ReplyWithSimpleString(ctx, "global_idle");
  ValkeyModule_ReplyWithLongLong(ctx, static_cast<long long>(cursor_idle));
  ValkeyModule_ReplyWithSimpleString(ctx, "index_capacity");
  ValkeyModule_ReplyWithLongLong(ctx, static_cast<long long>(kMaxCursorsPerIndex));
  ValkeyModule_ReplyWithSimpleString(ctx, "total_created");
  ValkeyModule_ReplyWithLongLong(ctx, static_cast<long long>(cursor_created));
  ValkeyModule_ReplyWithSimpleString(ctx, "total_expired");
  ValkeyModule_ReplyWithLongLong(ctx, static_cast<long long>(cursor_expired));

  ValkeyModule_ReplyWithSimpleString(ctx, "indexing");
  ValkeyModule_ReplyWithLongLong(ctx, bg_indexing ? 1 : 0);

  char pct_buf[32];
  std::snprintf(pct_buf, sizeof(pct_buf), "%.2f", percent_indexed);
  ValkeyModule_ReplyWithSimpleString(ctx, "percent_indexed");
  ValkeyModule_ReplyWithCString(ctx, pct_buf);

  if (cluster_shards != nullptr) {
    ValkeyModule_ReplyWithSimpleString(ctx, "cluster_shards");
    ValkeyModule_ReplyWithArray(ctx, static_cast<long>(cluster_shards->size()));
    for (const auto& [nid, sdocs, sind, spct] : *cluster_shards) {
      ValkeyModule_ReplyWithArray(ctx, 8);
      ValkeyModule_ReplyWithSimpleString(ctx, "node_id");
      ValkeyModule_ReplyWithCString(ctx, nid.c_str());
      ValkeyModule_ReplyWithSimpleString(ctx, "num_docs");
      ValkeyModule_ReplyWithLongLong(ctx, static_cast<long long>(sdocs));
      ValkeyModule_ReplyWithSimpleString(ctx, "indexing");
      ValkeyModule_ReplyWithLongLong(ctx, sind ? 1 : 0);
      char spbuf[32];
      std::snprintf(spbuf, sizeof(spbuf), "%.2f", spct);
      ValkeyModule_ReplyWithSimpleString(ctx, "percent_indexed");
      ValkeyModule_ReplyWithCString(ctx, spbuf);
    }
  }
}

gemini_search::RpcInfoStatsResponse ExecuteLocalInfoStats(
    const gemini_search::RpcInfoStatsRequest& req) {
  gemini_search::RpcInfoStatsResponse resp;
  auto entry_ptr = GetIndexEntryShared(req.index_name);
  if (!entry_ptr) {
    resp.ok = false;
    resp.error_msg = "ERR index not found";
    return resp;
  }

  const auto& entry = *entry_ptr;
  std::shared_lock<std::shared_mutex> idx_lk(entry.Mutex());

  uint64_t num_terms = 0;
  uint64_t inverted_bytes = static_cast<uint64_t>(entry.doc_store.MemoryUsage());
  uint64_t vector_bytes = 0;
  for (const auto& f : entry.spec.fields) {
    if (f.type == FieldType::kText) {
      if (const auto* tidx = entry.text_indices.Get(f.name)) {
        num_terms += static_cast<uint64_t>(tidx->NumTerms());
        inverted_bytes += static_cast<uint64_t>(tidx->MemoryUsage());
      }
    } else if (f.type == FieldType::kVector) {
      if (const auto* vidx = entry.vector_indices.Get(f.name)) {
        vector_bytes += static_cast<uint64_t>(vidx->MemoryBytes());
      }
    }
  }

  resp.ok = true;
  resp.num_docs = static_cast<uint64_t>(entry.doc_store.Size());
  resp.num_terms = num_terms;
  resp.inverted_bytes = inverted_bytes;
  resp.vector_bytes = vector_bytes;
  // A queued cluster rescan is indexing work. Per-key extraction failures
  // alone are not a scan (e.g. standalone JSON reply limits).
  const bool recovering = entry.json_recovery_pending;
  resp.bg_indexing = entry.bg_indexing || recovering;
  resp.bg_scanned_keys = static_cast<uint64_t>(entry.bg_scanned_keys);
  resp.bg_total_keys = static_cast<uint64_t>(entry.bg_total_keys);
  resp.percent_indexed = entry.percent_indexed;
  if (recovering) {
    // There is no denominator for a queued rescan.
    resp.bg_scanned_keys = resp.bg_total_keys = 0;
    resp.percent_indexed = 0.0;
  }
  if (entry.stats) {
    resp.failures.vector = entry.stats->vector_errors.load(std::memory_order_relaxed);
    resp.failures.geo = entry.stats->geo_errors.load(std::memory_order_relaxed);
    resp.failures.shape = entry.stats->shape_errors.load(std::memory_order_relaxed);
    resp.failures.json = entry.stats->json_errors.load(std::memory_order_relaxed);
  }
  {
    std::lock_guard<std::mutex> clk(GetCursorsMutex());
    resp.cursor_idle = static_cast<uint64_t>(GetCursors().size());
    resp.cursor_total_created = GetTotalCursorsCreated();
    resp.cursor_total_expired = GetTotalCursorsExpired();
  }
  return resp;
}

// FT.INFO <index_name>
int FtInfoCommand(ValkeyModuleCtx* ctx, ValkeyModuleString** argv,
                         int argc) {
  if (argc != 2) return ValkeyModule_WrongArity(ctx);
  ValkeyModule_AutoMemory(ctx);

  std::string idx_str = ResolveAlias(std::string(ArgView(argv[1])));
  {
    std::shared_lock<std::shared_mutex> lk(GetIndicesMutex());
    if (GetIndices().find(idx_str) == GetIndices().end()) {
      return ValkeyModule_ReplyWithError(ctx, "ERR index not found");
    }
  }

  if (gemini_search::ClusterManager::Instance().IsClusterScatterEnabled()) {
    return gemini_search::ExecuteClusterInfo(ctx, idx_str);
  }

  auto entry_ptr = GetIndexEntryShared(idx_str);
  if (!entry_ptr) {
    return ValkeyModule_ReplyWithError(ctx, "ERR index not found");
  }
  gemini_search::RpcInfoStatsRequest req;
  req.index_name = idx_str;
  auto stats = ExecuteLocalInfoStats(req);
  if (!stats.ok) {
    return ValkeyModule_ReplyWithError(ctx, stats.error_msg.c_str());
  }

  std::shared_lock<std::shared_mutex> idx_lk(entry_ptr->Mutex());
  ReplyWithIndexInfo(ctx, *entry_ptr, stats.num_docs, stats.num_terms, stats.inverted_bytes,
                     stats.vector_bytes, stats.bg_indexing, stats.percent_indexed,
                     stats.cursor_idle, stats.cursor_total_created, stats.cursor_total_expired,
                     stats.failures);
  return VALKEYMODULE_OK;
}

// FT._LIST
int FtListCommand(ValkeyModuleCtx* ctx, ValkeyModuleString** /*argv*/,
                         int argc) {
  if (argc != 1) return ValkeyModule_WrongArity(ctx);
  ValkeyModule_AutoMemory(ctx);

  std::vector<std::pair<uint64_t, std::string>> entries;
  {
    std::shared_lock<std::shared_mutex> lk(GetIndicesMutex());
    entries.reserve(GetIndices().size());
    for (auto& [k, v] : GetIndices()) {
      entries.emplace_back(v ? v->generation : 0, k);
    }
  }
  std::sort(entries.begin(), entries.end(),
            [](const auto& a, const auto& b) {
              if (a.first != b.first) return a.first < b.first;
              return a.second < b.second;
            });

  ValkeyModule_ReplyWithArray(ctx, static_cast<long>(entries.size()));
  for (auto& [gen, n] : entries) {
    (void)gen;
    ValkeyModule_ReplyWithCString(ctx, n.c_str());
  }

  return VALKEYMODULE_OK;
}

// FT.ADD <index> <doc_id> [PAYLOAD <payload>] FIELDS <field1> <val1> [field2 val2 ...]
int FtAddCommand(ValkeyModuleCtx* ctx, ValkeyModuleString** argv,
                        int argc) {
  if (argc < 6) return ValkeyModule_WrongArity(ctx);
  ValkeyModule_AutoMemory(ctx);

  int ctx_flags = ValkeyModule_GetContextFlags(ctx);
  bool is_replay = (ctx_flags & (VALKEYMODULE_CTX_FLAGS_REPLICATED |
                                 VALKEYMODULE_CTX_FLAGS_LOADING)) != 0;
  if (!is_replay && gemini_search::ClusterManager::Instance().IsClusterMode()) {
    return ValkeyModule_ReplyWithError(
        ctx, "ERR FT.ADD/FT.DEL not supported in cluster mode, use HSET/JSON.SET");
  }

  std::string idx_str(ArgView(argv[1]));
  auto doc_id = ArgView(argv[2]);

  int arg_i = 3;
  // Accept optional legacy RediSearch <score> before options/FIELDS
  if (arg_i < argc) {
    auto tok = ArgView(argv[arg_i]);
    if (!MatchArg(tok, "FIELDS") && !MatchArg(tok, "PAYLOAD") &&
        !MatchArg(tok, "REPLACE") && !MatchArg(tok, "NOSAVE") &&
        !MatchArg(tok, "PARTIAL") && !MatchArg(tok, "LANGUAGE")) {
      std::string s(tok);
      char* ep = nullptr;
      double sc = std::strtod(s.c_str(), &ep);
      if (ep != s.c_str() && *ep == '\0' && !std::isnan(sc)) {
        arg_i++;
      }
    }
  }
  std::string payload;
  bool has_payload = false;
  bool partial = false;
  while (arg_i < argc && !MatchArg(ArgView(argv[arg_i]), "FIELDS")) {
    auto kw = ArgView(argv[arg_i]);
    if (MatchArg(kw, "PAYLOAD") && arg_i + 1 < argc) {
      payload = ArgStr(argv[arg_i + 1]);
      has_payload = true;
      arg_i += 2;
    } else if (MatchArg(kw, "PARTIAL")) {
      partial = true;
      arg_i++;
    } else if (MatchArg(kw, "REPLACE") || MatchArg(kw, "NOSAVE")) {
      arg_i++;
    } else if (MatchArg(kw, "LANGUAGE") && arg_i + 1 < argc) {
      arg_i += 2;
    } else {
      break;
    }
  }

  if (arg_i >= argc || !MatchArg(ArgView(argv[arg_i]), "FIELDS")) {
    return ValkeyModule_ReplyWithError(
        ctx, "ERR syntax error, expected FIELDS keyword");
  }
  arg_i++;

  int field_argc = argc - arg_i;
  if (field_argc < 2 || field_argc % 2 != 0) {
    return ValkeyModule_ReplyWithError(
        ctx, "ERR syntax error, FIELDS requires pairs of <field> <value>");
  }

  auto it = GetIndices().find(idx_str);
  if (it == GetIndices().end()) {
    return ValkeyModule_ReplyWithError(ctx, "ERR index not found");
  }
  auto& entry = *it->second;

  std::unordered_map<std::string, std::string> doc_fields;
  for (int i = arg_i; i < argc; i += 2) {
    std::string fname_str(ArgView(argv[i]));

    const auto* fspec = entry.spec.FindField(fname_str);
    if (!fspec) {
      return ValkeyModule_ReplyWithError(ctx, "ERR field not in schema");
    }

    // For VECTOR fields, store raw binary; for others, store as string
    std::string fval_str = ArgStr(argv[i + 1]);

    if (fspec->type == FieldType::kVector) {
      size_t expected = fspec->vector_params.dim *
                        VectorElementSize(fspec->vector_params.data_type);
      if (fval_str.size() != expected) {
        return ValkeyModule_ReplyWithError(
            ctx, "ERR vector dimension mismatch");
      }
    }

    doc_fields[std::move(fname_str)] = std::move(fval_str);
  }

  std::string doc_id_str(doc_id);
  // Direct writes cannot outlive a refresh from the source key. Allow
  // manual documents outside the tracked prefixes, as before.
  if (!is_replay && entry.spec.MatchesPrefix(doc_id_str)) {
    return ValkeyModule_ReplyWithError(ctx, "ERR use HSET or JSON.SET for keyspace-backed documents");
  }

  {
    std::shared_lock<std::shared_mutex> tbl_lk(GetIndicesMutex());
    std::unique_lock<std::shared_mutex> idx_lk(entry.Mutex());
    if (partial) {
      if (const auto* previous = entry.doc_store.Get(doc_id_str)) {
        for (const auto& [field, value] : previous->fields) {
          doc_fields.try_emplace(gemini_search::ToStdString(field), gemini_search::ToStdString(value));
        }
        if (!has_payload && previous->has_payload) {
          payload = gemini_search::ToStdString(previous->payload);
          has_payload = true;
        }
        // Keyspace-backed vectors have no raw copy in DocumentStore.
        if (entry.spec.HasPrefixes()) {
          for (const auto& field : entry.spec.fields) {
            if (field.type != FieldType::kVector || doc_fields.count(field.name)) continue;
            const auto* index = entry.vector_indices.Get(field.name);
            if (index && index->Contains(doc_id_str)) {
              return ValkeyModule_ReplyWithError(ctx, "ERR PARTIAL requires the original keyspace vector");
            }
          }
        }
      }
    }
    RemoveDocFromIndices(entry, doc_id_str);
    entry.doc_store.Add(doc_id_str, doc_fields, payload, has_payload);
    AddDocToIndices(entry, doc_id_str, doc_fields);
  }
  ArmPqTrainCommitTimerIfNeeded(ctx);

  if (partial && !is_replay) {
    // Propagate the complete document so replay requires no merge.
    std::vector<std::string> args{idx_str, doc_id_str, "REPLACE"};
    if (has_payload) {
      args.emplace_back("PAYLOAD");
      args.push_back(std::move(payload));
    }
    args.emplace_back("FIELDS");
    for (auto& [field, value] : doc_fields) {
      args.push_back(field);
      args.push_back(std::move(value));
    }
    ReplicateDdlCommand(ctx, "FT.ADD", args);
  } else if (!is_replay) {
    ValkeyModule_ReplicateVerbatim(ctx);
  }
  return ValkeyModule_ReplyWithSimpleString(ctx, "OK");
}

// FT.DEL <index> <doc_id> [DD]
int FtDelCommand(ValkeyModuleCtx* ctx, ValkeyModuleString** argv,
                        int argc) {
  if (argc != 3 && argc != 4) return ValkeyModule_WrongArity(ctx);
  if (argc == 4 && !MatchArg(ArgView(argv[3]), "DD")) {
    return ValkeyModule_ReplyWithError(ctx, "ERR syntax error, expected DD");
  }
  ValkeyModule_AutoMemory(ctx);

  int ctx_flags = ValkeyModule_GetContextFlags(ctx);
  bool is_replay = (ctx_flags & (VALKEYMODULE_CTX_FLAGS_REPLICATED |
                                 VALKEYMODULE_CTX_FLAGS_LOADING)) != 0;
  if (!is_replay && gemini_search::ClusterManager::Instance().IsClusterMode()) {
    return ValkeyModule_ReplyWithError(
        ctx, "ERR FT.ADD/FT.DEL not supported in cluster mode, use HSET/JSON.SET");
  }

  if (ValkeyModule_GetSelectedDb(ctx) != 0) {
    return ValkeyModule_ReplyWithError(ctx, "ERR FT.DEL requires database 0");
  }
  if (!is_replay && !gemini::KeyAcl(ctx).Allows(argv[2], VALKEYMODULE_CMD_KEY_DELETE)) {
    return ValkeyModule_ReplyWithError(ctx, "NOPERM insufficient key permissions for FT.DEL");
  }

  std::string idx_str = ResolveAlias(std::string(ArgView(argv[1])));
  std::shared_lock<std::shared_mutex> tbl_lk(GetIndicesMutex());
  auto it = GetIndices().find(idx_str);
  if (it == GetIndices().end()) {
    return ValkeyModule_ReplyWithError(ctx, "ERR index not found");
  }
  auto& entry = *it->second;
  bool deleted = false;
  {
    std::unique_lock<std::shared_mutex> idx_lk(entry.Mutex());
    std::string doc_id_str(ArgView(argv[2]));
    if (entry.doc_store.Contains(doc_id_str)) {
      RemoveDocFromIndices(entry, doc_id_str);
      entry.doc_store.Remove(doc_id_str);
      deleted = true;
    }
  }
  // Notification callbacks may re-enter the index table.
  tbl_lk.unlock();
  if (DeleteDocumentKey(ctx, argv[2])) deleted = true;

  if (deleted) {
    ValkeyModule_ReplicateVerbatim(ctx);
  }
  return ValkeyModule_ReplyWithLongLong(ctx, deleted ? 1 : 0);
}


bool ParseAlterFields(const IndexSpec& spec, const std::vector<std::string>& args,
                      std::vector<FieldSpec>& out_fields, std::string& err_out) {
  if (args.size() < 5) {
    err_out = "ERR wrong number of arguments for 'FT.ALTER' command";
    return false;
  }
  if (!MatchArg(args[1], "SCHEMA") || !MatchArg(args[2], "ADD")) {
    err_out = "ERR syntax error, expected SCHEMA ADD";
    return false;
  }

  out_fields.clear();
  size_t i = 3;
  while (i < args.size()) {
    if (i + 1 >= args.size()) {
      err_out = "ERR syntax error, missing field type";
      return false;
    }
    std::string_view fname = args[i];
    std::string_view ftype_str = args[i + 1];
    i += 2;

    FieldSpec fspec;
    fspec.name = std::string(fname);

    if (spec.FindField(fspec.name)) {
      err_out = "ERR field already exists in schema";
      return false;
    }
    for (auto& nf : out_fields) {
      if (nf.name == fspec.name) {
        err_out = "ERR duplicate field name";
        return false;
      }
    }

    if (MatchArg(ftype_str, "TAG")) {
      fspec.type = FieldType::kTag;
    } else if (MatchArg(ftype_str, "NUMERIC")) {
      fspec.type = FieldType::kNumeric;
    } else if (MatchArg(ftype_str, "TEXT")) {
      fspec.type = FieldType::kText;
      if (i < args.size() && MatchArg(args[i], "NOSTEM")) {
        fspec.nostem = true;
        i++;
      }
    } else if (MatchArg(ftype_str, "GEO")) {
      fspec.type = FieldType::kGeo;
    } else {
      err_out = "ERR unknown field type in ALTER, expected TAG, NUMERIC, TEXT, or GEO";
      return false;
    }

    if (i < args.size() && MatchArg(args[i], "SORTABLE")) {
      fspec.sortable = true;
      i++;
    }

    out_fields.push_back(std::move(fspec));
  }

  if (out_fields.empty()) {
    err_out = "ERR SCHEMA ADD requires at least one field";
    return false;
  }
  return true;
}

bool ApplyLocalAlter(ValkeyModuleCtx* ctx, const std::vector<std::string>& args,
                     std::string& err_out) {
  if (ValkeyModule_GetSelectedDb(ctx) != 0) {
    err_out = "ERR FT.ALTER requires database 0";
    return false;
  }
  if (args.size() < 5) {
    err_out = "ERR wrong number of arguments for 'FT.ALTER' command";
    return false;
  }
  std::string idx_str = ResolveAlias(args[0]);
  std::shared_ptr<IndexEntry> entry_ptr = GetIndexEntryShared(idx_str);
  if (!entry_ptr) {
    err_out = "ERR index not found";
    return false;
  }
  auto& entry = *entry_ptr;
  bool needs_scan = false;
  {
    std::unique_lock<std::shared_mutex> idx_lk(entry.Mutex());
    std::vector<FieldSpec> new_fields;
    if (!ParseAlterFields(entry.spec, args, new_fields, err_out)) return false;
    for (auto& nf : new_fields) {
      entry.spec.fields.push_back(std::move(nf));
    }
    entry.RefreshQuerySchema();
    needs_scan = entry.spec.HasPrefixes();
  }
  if (needs_scan) {
    if (entry.spec.skip_initial_scan) RefreshIndexMembers(ctx, entry);
    else ScanExistingKeys(ctx, entry);
  }
  return true;
}

bool ApplyLocalAliasAdd(const std::vector<std::string>& args, std::string& err_out) {
  if (args.size() != 2) {
    err_out = "ERR wrong number of arguments for 'FT.ALIASADD' command";
    return false;
  }
  const std::string& alias = args[0];
  const std::string& idx = args[1];
  std::shared_lock<std::shared_mutex> lk(GetIndicesMutex());
  if (GetIndices().count(alias)) {
    err_out = "ERR index already exists";
    return false;
  }
  if (GetIndices().find(idx) == GetIndices().end()) {
    err_out = "ERR index not found";
    return false;
  }
  std::unique_lock<std::shared_mutex> alk(GetAliasesMutex());
  if (GetAliases().find(alias) != GetAliases().end()) {
    err_out = "ERR alias already exists";
    return false;
  }
  GetAliases()[alias] = idx;
  return true;
}

bool ApplyLocalAliasDel(const std::vector<std::string>& args, bool idempotent_missing,
                        std::string& err_out) {
  if (args.size() != 1) {
    err_out = "ERR wrong number of arguments for 'FT.ALIASDEL' command";
    return false;
  }
  std::unique_lock<std::shared_mutex> alk(GetAliasesMutex());
  if (GetAliases().erase(args[0]) == 0) {
    if (idempotent_missing) return true;
    err_out = "ERR alias not found";
    return false;
  }
  return true;
}

bool ApplyLocalAliasUpdate(const std::vector<std::string>& args, std::string& err_out) {
  if (args.size() != 2) {
    err_out = "ERR wrong number of arguments for 'FT.ALIASUPDATE' command";
    return false;
  }
  const std::string& alias = args[0];
  const std::string& idx = args[1];
  std::shared_lock<std::shared_mutex> lk(GetIndicesMutex());
  if (GetIndices().count(alias)) {
    err_out = "ERR index already exists";
    return false;
  }
  if (GetIndices().find(idx) == GetIndices().end()) {
    err_out = "ERR index not found";
    return false;
  }
  std::unique_lock<std::shared_mutex> alk(GetAliasesMutex());
  GetAliases()[alias] = idx;
  return true;
}

bool ApplyLocalDdlCommand(ValkeyModuleCtx* ctx, const std::string& cmd_name,
                          const std::vector<std::string>& args, bool is_cluster_mode,
                          bool is_rollback, int64_t& out_int_reply, std::string& err_out,
                          uint64_t schema_epoch) {
  out_int_reply = 0;
  if (MatchArg(cmd_name, "FT.CREATE")) {
    return ApplyLocalCreate(ctx, args, is_cluster_mode, err_out, schema_epoch);
  }
  if (MatchArg(cmd_name, "FT.DROPINDEX")) {
    return ApplyLocalDropIndex(ctx, args, is_cluster_mode, is_rollback, err_out);
  }
  if (MatchArg(cmd_name, "FT.ALTER")) {
    return ApplyLocalAlter(ctx, args, err_out);
  }
  if (MatchArg(cmd_name, "FT.ALIASADD")) {
    return ApplyLocalAliasAdd(args, err_out);
  }
  if (MatchArg(cmd_name, "FT.ALIASDEL")) {
    return ApplyLocalAliasDel(args, is_rollback, err_out);
  }
  if (MatchArg(cmd_name, "FT.ALIASUPDATE")) {
    return ApplyLocalAliasUpdate(args, err_out);
  }
  if (MatchArg(cmd_name, "FT.SYNUPDATE")) {
    return ApplyLocalSynUpdate(args, err_out);
  }
  if (MatchArg(cmd_name, "FT.DICTADD")) {
    return ApplyLocalDictAdd(args, out_int_reply, err_out);
  }
  if (MatchArg(cmd_name, "FT.DICTDEL")) {
    return ApplyLocalDictDel(args, out_int_reply, err_out);
  }
  err_out = "ERR unsupported DDL command: " + cmd_name;
  return false;
}

void ReplicateDdlCommand(ValkeyModuleCtx* ctx, const std::string& cmd_name,
                         const std::vector<std::string>& args) {
  if (!ctx || !ValkeyModule_Replicate) return;
  if (MatchArg(cmd_name, "FT.DROPINDEX") && args.size() == 2) {
    // ApplyLocalDropIndex already propagated each key that was deleted.
    ValkeyModule_Replicate(ctx, "FT.DROPINDEX", "b", args[0].data(), args[0].size());
    return;
  }
  std::vector<ValkeyModuleString*> rms;
  rms.reserve(args.size());
  for (const auto& a : args) {
    rms.push_back(ValkeyModule_CreateString(ctx, a.data(), a.size()));
  }
  ValkeyModule_Replicate(ctx, cmd_name.c_str(), "v", rms.data(), rms.size());
  for (auto* s : rms) ValkeyModule_FreeString(ctx, s);
}

// FT.ALTER <index> SCHEMA ADD <field> <type> [params...] [<field> <type> ...]
int FtAlterCommand(ValkeyModuleCtx* ctx, ValkeyModuleString** argv,
                          int argc) {
  if (argc < 6) return ValkeyModule_WrongArity(ctx);
  ValkeyModule_AutoMemory(ctx);

  std::vector<std::string> args;
  args.reserve(static_cast<size_t>(argc - 1));
  for (int i = 1; i < argc; i++) args.emplace_back(ArgView(argv[i]));

  std::string idx_str = ResolveAlias(args[0]);
  std::string err;
  {
    auto entry_ptr = GetIndexEntryShared(idx_str);
    if (!entry_ptr) {
      return ValkeyModule_ReplyWithError(ctx, "ERR index not found");
    }
    std::shared_lock<std::shared_mutex> idx_lk(entry_ptr->Mutex());
    std::vector<FieldSpec> check_fields;
    if (!ParseAlterFields(entry_ptr->spec, args, check_fields, err)) {
      return ValkeyModule_ReplyWithError(ctx, err.c_str());
    }
  }

  int ctx_flags = ValkeyModule_GetContextFlags(ctx);
  bool is_replica_or_replay = (ctx_flags & (VALKEYMODULE_CTX_FLAGS_REPLICATED |
                                            VALKEYMODULE_CTX_FLAGS_REPLICA |
                                            VALKEYMODULE_CTX_FLAGS_LOADING |
                                            VALKEYMODULE_CTX_FLAGS_SLOT_IMPORT_CLIENT)) != 0;
  auto& mgr = gemini_search::ClusterManager::Instance();
  if (!is_replica_or_replay && mgr.IsClusterScatterEnabled()) {
    return gemini_search::ExecuteClusterDdl(
        ctx, gemini_search::RpcOpCode::kRpcDdlAlter, "FT.ALTER", args, /*reply_integer=*/false);
  }

  if (!ApplyLocalAlter(ctx, args, err)) {
    return ValkeyModule_ReplyWithError(ctx, err.c_str());
  }
  ValkeyModule_ReplicateVerbatim(ctx);
  if (mgr.IsClusterMode() && !is_replica_or_replay) {
    PersistAndReplicateSchemaEpoch(ctx, mgr.AdvanceSchemaEpoch());
  }
  return ValkeyModule_ReplyWithSimpleString(ctx, "OK");
}

// FT.ALIASADD <alias> <index>
int FtAliasAddCommand(ValkeyModuleCtx* ctx, ValkeyModuleString** argv,
                             int argc) {
  if (argc != 3) return ValkeyModule_WrongArity(ctx);
  ValkeyModule_AutoMemory(ctx);

  std::vector<std::string> args = {ArgStr(argv[1]), ArgStr(argv[2])};
  {
    std::shared_lock<std::shared_mutex> lk(GetIndicesMutex());
    if (GetIndices().count(args[0])) {
      return ValkeyModule_ReplyWithError(ctx, "ERR index already exists");
    }
    if (GetIndices().find(args[1]) == GetIndices().end()) {
      return ValkeyModule_ReplyWithError(ctx, "ERR index not found");
    }
  }
  {
    std::shared_lock<std::shared_mutex> alk(GetAliasesMutex());
    if (GetAliases().find(args[0]) != GetAliases().end()) {
      return ValkeyModule_ReplyWithError(ctx, "ERR alias already exists");
    }
  }

  int ctx_flags = ValkeyModule_GetContextFlags(ctx);
  bool is_replica_or_replay = (ctx_flags & (VALKEYMODULE_CTX_FLAGS_REPLICATED |
                                            VALKEYMODULE_CTX_FLAGS_REPLICA |
                                            VALKEYMODULE_CTX_FLAGS_LOADING |
                                            VALKEYMODULE_CTX_FLAGS_SLOT_IMPORT_CLIENT)) != 0;
  auto& mgr = gemini_search::ClusterManager::Instance();
  if (!is_replica_or_replay && mgr.IsClusterScatterEnabled()) {
    return gemini_search::ExecuteClusterDdl(
        ctx, gemini_search::RpcOpCode::kRpcDdlAlias, "FT.ALIASADD", args, /*reply_integer=*/false);
  }

  std::string err;
  if (!ApplyLocalAliasAdd(args, err)) {
    return ValkeyModule_ReplyWithError(ctx, err.c_str());
  }
  ValkeyModule_ReplicateVerbatim(ctx);
  if (mgr.IsClusterMode() && !is_replica_or_replay) {
    PersistAndReplicateSchemaEpoch(ctx, mgr.AdvanceSchemaEpoch());
  }
  return ValkeyModule_ReplyWithSimpleString(ctx, "OK");
}

// FT.ALIASDEL <alias>
int FtAliasDelCommand(ValkeyModuleCtx* ctx, ValkeyModuleString** argv,
                             int argc) {
  if (argc != 2) return ValkeyModule_WrongArity(ctx);
  ValkeyModule_AutoMemory(ctx);

  std::vector<std::string> args = {ArgStr(argv[1])};
  {
    std::shared_lock<std::shared_mutex> alk(GetAliasesMutex());
    if (GetAliases().find(args[0]) == GetAliases().end()) {
      return ValkeyModule_ReplyWithError(ctx, "ERR alias not found");
    }
  }

  int ctx_flags = ValkeyModule_GetContextFlags(ctx);
  bool is_replica_or_replay = (ctx_flags & (VALKEYMODULE_CTX_FLAGS_REPLICATED |
                                            VALKEYMODULE_CTX_FLAGS_REPLICA |
                                            VALKEYMODULE_CTX_FLAGS_LOADING |
                                            VALKEYMODULE_CTX_FLAGS_SLOT_IMPORT_CLIENT)) != 0;
  auto& mgr = gemini_search::ClusterManager::Instance();
  if (!is_replica_or_replay && mgr.IsClusterScatterEnabled()) {
    return gemini_search::ExecuteClusterDdl(
        ctx, gemini_search::RpcOpCode::kRpcDdlAlias, "FT.ALIASDEL", args, /*reply_integer=*/false);
  }

  std::string err;
  if (!ApplyLocalAliasDel(args, /*idempotent_missing=*/false, err)) {
    return ValkeyModule_ReplyWithError(ctx, err.c_str());
  }
  ValkeyModule_ReplicateVerbatim(ctx);
  if (mgr.IsClusterMode() && !is_replica_or_replay) {
    PersistAndReplicateSchemaEpoch(ctx, mgr.AdvanceSchemaEpoch());
  }
  return ValkeyModule_ReplyWithSimpleString(ctx, "OK");
}

// FT.ALIASUPDATE <alias> <index>
int FtAliasUpdateCommand(ValkeyModuleCtx* ctx, ValkeyModuleString** argv,
                                int argc) {
  if (argc != 3) return ValkeyModule_WrongArity(ctx);
  ValkeyModule_AutoMemory(ctx);

  std::vector<std::string> args = {ArgStr(argv[1]), ArgStr(argv[2])};
  {
    std::shared_lock<std::shared_mutex> lk(GetIndicesMutex());
    if (GetIndices().count(args[0])) {
      return ValkeyModule_ReplyWithError(ctx, "ERR index already exists");
    }
    if (GetIndices().find(args[1]) == GetIndices().end()) {
      return ValkeyModule_ReplyWithError(ctx, "ERR index not found");
    }
  }

  int ctx_flags = ValkeyModule_GetContextFlags(ctx);
  bool is_replica_or_replay = (ctx_flags & (VALKEYMODULE_CTX_FLAGS_REPLICATED |
                                            VALKEYMODULE_CTX_FLAGS_REPLICA |
                                            VALKEYMODULE_CTX_FLAGS_LOADING |
                                            VALKEYMODULE_CTX_FLAGS_SLOT_IMPORT_CLIENT)) != 0;
  auto& mgr = gemini_search::ClusterManager::Instance();
  if (!is_replica_or_replay && mgr.IsClusterScatterEnabled()) {
    return gemini_search::ExecuteClusterDdl(
        ctx, gemini_search::RpcOpCode::kRpcDdlAlias, "FT.ALIASUPDATE", args,
        /*reply_integer=*/false);
  }

  std::string err;
  if (!ApplyLocalAliasUpdate(args, err)) {
    return ValkeyModule_ReplyWithError(ctx, err.c_str());
  }
  ValkeyModule_ReplicateVerbatim(ctx);
  if (mgr.IsClusterMode() && !is_replica_or_replay) {
    PersistAndReplicateSchemaEpoch(ctx, mgr.AdvanceSchemaEpoch());
  }
  return ValkeyModule_ReplyWithSimpleString(ctx, "OK");
}

gemini_search::RpcTagValsResponse ExecuteLocalTagVals(
    const gemini_search::RpcTagValsRequest& req) {
  gemini_search::RpcTagValsResponse resp;
  auto entry_ptr = GetIndexEntryShared(req.index_name);
  if (!entry_ptr) {
    resp.ok = false;
    resp.error_msg = "ERR index not found";
    return resp;
  }

  const auto& entry = *entry_ptr;
  std::shared_lock<std::shared_mutex> idx_lk(entry.Mutex());
  const auto* fspec = entry.spec.FindField(req.field_name);
  if (!fspec) {
    resp.ok = false;
    resp.error_msg = "ERR field not in schema";
    return resp;
  }
  if (fspec->type != FieldType::kTag) {
    resp.ok = false;
    resp.error_msg = "ERR field is not a TAG field";
    return resp;
  }

  resp.ok = true;
  if (const auto* tidx = entry.tag_indices.Get(req.field_name)) {
    resp.tags = tidx->AllTags();
  }
  return resp;
}

// FT.TAGVALS <index> <field>
int FtTagvalsCommand(ValkeyModuleCtx* ctx, ValkeyModuleString** argv,
                            int argc) {
  if (argc != 3) return ValkeyModule_WrongArity(ctx);
  ValkeyModule_AutoMemory(ctx);

  std::string idx_str = ResolveAlias(std::string(ArgView(argv[1])));
  std::string field_name(ArgView(argv[2]));

  auto entry_ptr = GetIndexEntryShared(idx_str);
  if (!entry_ptr) {
    return ValkeyModule_ReplyWithError(ctx, "ERR index not found");
  }
  {
    std::shared_lock<std::shared_mutex> idx_lk(entry_ptr->Mutex());
    const auto* fspec = entry_ptr->spec.FindField(field_name);
    if (!fspec) {
      return ValkeyModule_ReplyWithError(ctx, "ERR field not in schema");
    }
    if (fspec->type != FieldType::kTag) {
      return ValkeyModule_ReplyWithError(ctx, "ERR field is not a TAG field");
    }
  }

  if (gemini_search::ClusterManager::Instance().IsClusterScatterEnabled()) {
    return gemini_search::ExecuteClusterTagVals(ctx, idx_str, field_name);
  }

  std::shared_lock<std::shared_mutex> idx_lk(entry_ptr->Mutex());
  const auto* tidx = entry_ptr->tag_indices.Get(field_name);
  if (!tidx) {
    ValkeyModule_ReplyWithArray(ctx, 0);
    return VALKEYMODULE_OK;
  }

  auto tags = tidx->AllTags();
  ValkeyModule_ReplyWithArray(ctx, static_cast<long>(tags.size()));
  for (auto& t : tags) {
    ValkeyModule_ReplyWithCString(ctx, t.c_str());
  }
  return VALKEYMODULE_OK;
}

