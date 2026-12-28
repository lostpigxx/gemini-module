#pragma once

#include "json_value.h"

#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

struct CompiledRegex;
size_t JsonRegexBytesEstimate();
size_t JsonRegexCount();

enum class PathSegType : uint8_t {
  kRoot,
  kKey,
  kIndex,
  kSlice,
  kWildcard,
  kRecursive,
  kFilter,
  kUnion,
};

struct SliceParams {
  int32_t start = 0;
  int32_t stop = 0;
  int32_t step = 1;
  bool start_set = false;
  bool stop_set = false;
};

enum class FilterOp : uint8_t {
  kExists,
  kEq,
  kNe,
  kGt,
  kGe,
  kLt,
  kLe,
  kRegex,
};

struct FilterValue {
  enum class Kind : uint8_t { kNull, kBool, kInteger, kUnsigned, kNumber, kString };
  Kind kind = Kind::kNull;
  bool bool_val = false;
  int64_t int_val = 0;
  uint64_t uint_val = 0;
  double num_val = 0.0;
  std::string str_val;
};

struct FilterStep {
  bool is_index = false;
  bool is_wildcard = false;
  int32_t index = 0;
  std::string key;
  mutable uint16_t intern_key_id = JsonValue::kNoInternKeyId;
};

enum class FilterFuncKind : uint8_t {
  kNone,
  kLength,
  kCount,
  kMatch,
  kSearch,
};

struct FilterOperand {
  enum class Kind : uint8_t { kLiteral, kCurrentPath, kRootPath, kFuncCall };
  Kind kind = Kind::kLiteral;
  FilterValue literal;
  std::vector<FilterStep> steps;
  FilterFuncKind func = FilterFuncKind::kNone;
  std::vector<FilterOperand> func_args;
  std::shared_ptr<const CompiledRegex> compiled_regex;
};

struct FilterNode {
  enum class Kind : uint8_t { kOr, kAnd, kNot, kExists, kCompare };
  Kind kind = Kind::kExists;
  int32_t left = -1;
  int32_t right = -1;
  FilterOp op = FilterOp::kExists;
  FilterOperand lhs;
  FilterOperand rhs;
  bool regex_icase = false;
  std::shared_ptr<const CompiledRegex> compiled_regex;
};

struct FilterCondition {
  // Full boolean/comparison/regex AST arena
  std::vector<FilterNode> nodes;
  int32_t root = -1;
};

struct UnionMember {
  enum class Kind : uint8_t { kIndex, kKey, kSlice };
  Kind kind = Kind::kIndex;
  int32_t index = 0;
  std::string key;
  SliceParams slice;
  mutable uint16_t intern_key_id = JsonValue::kNoInternKeyId;
};

struct UnionParams {
  std::vector<UnionMember> members;
};

struct PathSegment {
  PathSegType type = PathSegType::kRoot;
  std::string key;
  int32_t index = 0;
  SliceParams slice;
  FilterCondition filter;
  UnionParams union_params;
  mutable uint16_t intern_key_id = JsonValue::kNoInternKeyId;
};

struct JsonPath {
  std::vector<PathSegment> segments;
  bool is_legacy = false;
  bool is_simple = false;          // true if only kRoot / kKey / kIndex
  bool has_multi_recursive = false;
};

struct PathMatch {
  JsonValue* value;
  JsonValue* parent;
  int32_t array_index = -1;
  std::string object_key;
  bool has_object_key = false;
  int depth = 0;
};

struct PathParseResult {
  JsonPath path;
  const char* error = nullptr;
};

PathParseResult ParsePath(std::string_view input);

// Cached path parser (128-entry LRU, single-threaded).
// Returns pointer to cached JsonPath on success, or nullptr with *error set.
const JsonPath* ParsePathCached(std::string_view input, const char** error);

std::vector<PathMatch> EvaluatePath(const JsonPath& path, JsonValue* root, EvalBudget& budget);
inline std::vector<PathMatch> EvaluatePath(const JsonPath& path, JsonValue* root) {
  EvalBudget budget;
  return EvaluatePath(path, root, budget);
}

// Zero-allocation read-only evaluation for deterministic simple paths (path.is_simple == true).
// Returns matched JsonValue* or nullptr if missing / budget exhausted.
const JsonValue* EvaluateSimplePathReadOnly(const JsonPath& path, JsonValue* root, EvalBudget& budget);

// Lightweight read-only evaluation writing matched value pointers directly into `out`
// without constructing PathMatch records or copying object key strings.
void EvaluatePathReadOnly(const JsonPath& path, JsonValue* root, EvalBudget& budget,
                          std::vector<const JsonValue*>& out);
