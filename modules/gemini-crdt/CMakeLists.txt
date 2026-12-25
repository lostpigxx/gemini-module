set(CRDT_CORE_SOURCES
  src/crdt_hlc.cc
  src/crdt_context.cc
  src/crdt_object.cc
  src/crdt_codec.cc
)

set(CRDT_MODULE_SOURCES
  src/gemini_crdt_module.cc
  src/crdt_type.cc
  src/crdt_commands.cc
)

# GCC 13 and later enable stack-use-after-return detection at run time by default. With GCC's
# fake-stack instrumentation the CRDT tests run two orders of magnitude slower (a test that
# takes 3 s runs for more than 5 minutes with GCC 13.3), so the CRDT test targets are built
# without that instrumentation. All other AddressSanitizer and UBSan checks stay enabled.
set(CRDT_TEST_SANITIZER_OPTIONS "")
if(ENABLE_ASAN AND CMAKE_CXX_COMPILER_ID STREQUAL "GNU")
  set(CRDT_TEST_SANITIZER_OPTIONS --param=asan-use-after-return=0)
endif()

gemini_add_module(
  NAME gemini_crdt
  SHORT_NAME crdt
  CORE_SOURCES ${CRDT_CORE_SOURCES}
  MODULE_SOURCES ${CRDT_MODULE_SOURCES}
  EXTRA_TEST_INCLUDE_DIRS ${CMAKE_CURRENT_SOURCE_DIR}/tests
  EXTRA_TEST_COMPILE_OPTIONS ${CRDT_TEST_SANITIZER_OPTIONS}
  CORE_TESTS
    crdt_hlc_test
    crdt_context_test
    crdt_object_test
    crdt_codec_test
    crdt_property_test
    crdt_fuzz_test
  RDB_TEST crdt_rdb_test
  RDB_TEST_SOURCES src/crdt_type.cc
  BENCH_TARGET crdt_bench
)

gemini_add_fuzzer(
  NAME crdt_codec_fuzzer
  CORPUS_DIR tests/fuzz/corpus/crdt_codec_fuzzer
  SOURCES
    tests/fuzz/crdt_codec_fuzzer.cc
    ${CRDT_CORE_SOURCES}
)
