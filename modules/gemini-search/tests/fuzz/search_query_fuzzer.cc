// Clang libFuzzer target for gemini-search query parser and expression parser/evaluator.
// Build: cmake -B build-fuzz -DCMAKE_CXX_COMPILER=clang++ -DENABLE_FUZZER=ON -DENABLE_ASAN=ON -DENABLE_UBSAN=ON
//        cmake --build build-fuzz --target search_query_fuzzer

#include <cstddef>
#include <cstdint>
#include <string>
#include <unordered_map>

#include "expr_engine.h"
#include "query_parser.h"

namespace {

const std::unordered_map<std::string, std::string>& GetQueryParams() {
  static const std::unordered_map<std::string, std::string> kParams = {
      {"q", "hello"},
      {"lo", "10"},
      {"hi", "200"},
      {"blob", std::string(16, '\x01')},
      {"poly", "POLYGON((0 0, 1 0, 1 1, 0 1, 0 0))"},
  };
  return kParams;
}

const ExprRow& GetExprRow() {
  static const ExprRow kRow = {
      {"a", "42"},
      {"b", "-3.5"},
      {"c", "0"},
      {"x", "-16"},
      {"y", "100"},
      {"s", "hello,world"},
      {"lon1", "-122.4"},
      {"lat1", "37.7"},
      {"lon2", "-73.9"},
      {"lat2", "40.7"},
      {"ts", "1700000000"},
  };
  return kRow;
}

}  // namespace

extern "C" int LLVMFuzzerTestOneInput(const uint8_t* data, size_t size) {
  if (size < 2) return 0;

  uint8_t mode = data[0];
  std::string input(reinterpret_cast<const char*>(data + 1), size - 1);

  if ((mode & 0x01u) == 0) {
    ParsedQuery parsed;
    std::string err;
    QueryOptions qopts;
    qopts.dialect = 1 + static_cast<int>((mode >> 1) & 0x03u);
    if ((mode & 0x08u) != 0) qopts.params = &GetQueryParams();
    (void)ParseQuery(input, parsed, err, qopts);
  } else {
    ExprNode node;
    std::string err;
    if (ParseExpr(input, node, err)) {
      ExprValue val;
      std::string eval_err;
      (void)TryEvalExpr(node, GetExprRow(), 0, val, eval_err);
    }
  }
  return 0;
}
