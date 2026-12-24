// Clang libFuzzer target for gemini-json RFC 9535 & legacy JSONPath parser + evaluator.
// Build: cmake -B build-fuzz -DCMAKE_CXX_COMPILER=clang++ -DENABLE_FUZZER=ON -DENABLE_ASAN=ON -DENABLE_UBSAN=ON
//        cmake --build build-fuzz --target json_path_fuzzer

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>

#include "json_parse.h"
#include "json_path.h"
#include "json_serialize.h"
#include "json_value.h"

namespace {

struct FixtureHolder {
  JsonValue* root = nullptr;

  FixtureHolder() {
    ParseResult pr = JsonParse(R"({
      "store": {
        "book": [
          {"category": "reference", "author": "Nigel", "price": 8.95, "tags": ["a", "b"], "n": 1},
          {"category": "fiction", "author": "Tolkien", "price": 22.99, "tags": [], "n": 18446744073709551615}
        ],
        "nums": [1, 2, 3, 4, 5],
        "floats": [1.5, 2.5, 3.5],
        "mixed": [null, true, false, -5, 3.14, "hello\u0000world", {"k": "v"}]
      },
      "empty": {},
      "arr": [[1, 2], [3, 4]]
    })");
    root = pr.value;
  }

  ~FixtureHolder() {
    if (root) JsonValue::Destroy(root);
  }
};

JsonValue* GetFixtureRoot() {
  static FixtureHolder holder;
  return holder.root;
}

}  // namespace

extern "C" int LLVMFuzzerTestOneInput(const uint8_t* data, size_t size) {
  std::string_view input(reinterpret_cast<const char*>(data), size);
  PathParseResult pr = ParsePath(input);
  if (pr.error != nullptr) return 0;

  JsonValue* root = GetFixtureRoot();
  if (!root) return 0;

  EvalBudget budget;
  budget.steps = 50000;
  budget.matches = 4096;
  budget.read_only = true;
  auto matches = EvaluatePath(pr.path, root, budget);
  if (!budget.exhausted && !matches.empty()) {
    std::string out = JsonSerialize(matches[0].value);
    (void)out;
  }
  return 0;
}
