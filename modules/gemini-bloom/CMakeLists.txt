set(BLOOM_CORE_SOURCES
  src/bloom_filter.cc
  src/sb_chain.cc
  src/cuckoo_filter.cc
  src/cf_chain.cc
  src/cms_sketch.cc
  src/topk_sketch.cc
  src/tdigest_sketch.cc
  src/murmur2.cc
)

set(BLOOM_RDB_SOURCES
  src/bloom_rdb.cc
  src/cf_rdb.cc
  src/cms_rdb.cc
  src/topk_rdb.cc
  src/tdigest_rdb.cc
)

set(BLOOM_MODULE_SOURCES
  src/gemini_bloom_module.cc
  src/bloom_commands.cc
  src/cf_commands.cc
  src/cms_commands.cc
  src/topk_commands.cc
  src/tdigest_commands.cc
  ${BLOOM_RDB_SOURCES}
)

gemini_add_module(
  NAME gemini_bloom
  SHORT_NAME bloom
  TEST_LIB_NAME bloom_test_lib
  CORE_SOURCES ${BLOOM_CORE_SOURCES}
  MODULE_SOURCES ${BLOOM_MODULE_SOURCES}
  TEST_LIB_EXTRA_SOURCES ${BLOOM_RDB_SOURCES}
  TEST_LIB_LINKS_VALKEY_API
  MODULE_COMPILE_DEFINITIONS GEMINI_ALLOC_BUDGET
  EXTRA_MODULE_COMPILE_OPTIONS -Wno-c++20-designator
  EXTRA_TEST_COMPILE_OPTIONS -Wno-c++20-designator
  CORE_TESTS
    bloom_filter_test
    sb_chain_test
    bloom_rdb_test
    cuckoo_filter_test
    cf_chain_test
    cf_rdb_test
    cms_sketch_test
    cms_rdb_test
    topk_sketch_test
    topk_rdb_test
    tdigest_sketch_test
    tdigest_rdb_test
    bloom_fuzz_test
  BENCH_TARGET bloom_bench
)

gemini_add_fuzzer(
  NAME bloom_codec_fuzzer
  CORPUS_DIR tests/fuzz/corpus/bloom_codec_fuzzer
  SOURCES
    tests/fuzz/bloom_codec_fuzzer.cc
    ${BLOOM_CORE_SOURCES}
    ${BLOOM_RDB_SOURCES}
  EXTRA_COMPILE_DEFINITIONS GEMINI_ALLOC_BUDGET
  EXTRA_COMPILE_OPTIONS -Wno-c++20-designator
  EXTRA_LINK_LIBRARIES valkey_module_api
)
