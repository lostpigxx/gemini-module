// Clang libFuzzer target for gemini-json JSON parser & serializer round-trip.
// Build: cmake -B build-fuzz -DCMAKE_CXX_COMPILER=clang++ -DENABLE_FUZZER=ON -DENABLE_ASAN=ON -DENABLE_UBSAN=ON
//        cmake --build build-fuzz --target json_parse_fuzzer

#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <string>
#include <string_view>

#include "json_parse.h"
#include "json_serialize.h"
#include "json_value.h"

extern "C" int LLVMFuzzerTestOneInput(const uint8_t* data, size_t size) {
  std::string_view input(reinterpret_cast<const char*>(data), size);
  ParseResult pr = JsonParse(input);
  if (!pr.value) return 0;

  std::string serialized = JsonSerialize(pr.value);
  if (serialized.empty()) std::abort();

  ParseResult reparsed = JsonParse(serialized);
  if (!reparsed.value) std::abort();
  if (!pr.value->DeepEqual(reparsed.value)) std::abort();

  JsonValue::Destroy(reparsed.value);
  JsonValue::Destroy(pr.value);
  return 0;
}
