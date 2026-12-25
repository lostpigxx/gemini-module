set(JSON_CORE_SOURCES
  src/json_value.cc
  src/json_parse.cc
  src/json_serialize.cc
  src/json_path.cc
)

set(JSON_MODULE_SOURCES
  src/gemini_json_module.cc
  src/json_type.cc
  src/json_commands.cc
)

gemini_add_module(
  NAME gemini_json
  SHORT_NAME json
  TEST_LIB_NAME json_test_lib
  CORE_SOURCES ${JSON_CORE_SOURCES}
  MODULE_SOURCES ${JSON_MODULE_SOURCES}
  TEST_LIB_EXTRA_SOURCES src/json_type.cc
  TEST_LIB_LINKS_VALKEY_API
  EXTRA_MODULE_COMPILE_OPTIONS -Wno-c++20-designator -Wno-nested-anon-types -Wno-missing-field-initializers
  EXTRA_TEST_COMPILE_OPTIONS -Wno-c++20-designator
  EXTRA_BENCH_COMPILE_OPTIONS -Wno-c++20-designator
  CORE_TESTS
    json_value_test
    json_parse_test
    json_path_test
    json_asan_test
    json_rdb_test
    json_stress_test
    json_fuzz_test
  BENCH_TARGET json_bench
  BENCH_SOURCES tests/json_bench.cc ${JSON_CORE_SOURCES} src/json_type.cc
  BENCH_LINKS_VALKEY_API
)

gemini_add_fuzzer(
  NAME json_parse_fuzzer
  CORPUS_DIR tests/fuzz/corpus/json_parse_fuzzer
  SOURCES
    tests/fuzz/json_parse_fuzzer.cc
    src/json_value.cc
    src/json_parse.cc
    src/json_serialize.cc
)

gemini_add_fuzzer(
  NAME json_path_fuzzer
  CORPUS_DIR tests/fuzz/corpus/json_path_fuzzer
  SOURCES
    tests/fuzz/json_path_fuzzer.cc
    ${JSON_CORE_SOURCES}
)
