set(SEARCH_CORE_SOURCES
  src/index_spec.cc
  src/document_store.cc
  src/tag_index.cc
  src/text_index.cc
  src/query_parser.cc
  src/numeric_index.cc
  src/vector_index.cc
  src/pq_quantizer.cc
  src/hnsw_index.cc
  src/geo_index.cc
  src/geoshape_index.cc
  src/expr_engine.cc
  src/suggest_dict.cc
  src/stemmer.cc
  src/phonetic.cc
  src/hybrid_fusion.cc
  src/search_executor.cc
  src/cluster_codec.cc
  src/cluster_merger.cc
  src/cluster_agg_reduce.cc
  src/cluster_rpc.cc
  src/search_state.cc
  src/search_rdb.cc
)

set(SEARCH_MODULE_SOURCES
  src/gemini_search_module.cc
  src/search_commands.cc
  src/search_index_cmds.cc
  src/search_query_cmds.cc
  src/search_agg_cmds.cc
  src/search_aux_cmds.cc
  src/search_keyspace.cc
  src/cluster_topology.cc
  src/cluster_coordinator.cc
)

option(GEMINI_SEARCH_ENABLE_AVX2 "Enable AVX2/FMA/POPCNT SIMD on x86_64 (opt-in for portability)" OFF)
if(GEMINI_SEARCH_ENABLE_AVX2 AND CMAKE_SYSTEM_PROCESSOR MATCHES "^(x86_64|AMD64|amd64)$")
  include(CheckCXXCompilerFlag)
  check_cxx_compiler_flag("-mavx2" COMPILER_SUPPORTS_AVX2)
  if(COMPILER_SUPPORTS_AVX2)
    set(GEMINI_SEARCH_AVX2_FLAGS "-mavx2")
    check_cxx_compiler_flag("-mfma" COMPILER_SUPPORTS_FMA)
    if(COMPILER_SUPPORTS_FMA)
      list(APPEND GEMINI_SEARCH_AVX2_FLAGS "-mfma")
    endif()
    check_cxx_compiler_flag("-mpopcnt" COMPILER_SUPPORTS_POPCNT)
    if(COMPILER_SUPPORTS_POPCNT)
      list(APPEND GEMINI_SEARCH_AVX2_FLAGS "-mpopcnt")
    endif()
    set_source_files_properties(src/vector_index.cc src/pq_quantizer.cc PROPERTIES
      COMPILE_OPTIONS "${GEMINI_SEARCH_AVX2_FLAGS}"
    )
  endif()
endif()

option(GEMINI_SEARCH_ENABLE_TLS "Enable optional OpenSSL TLS/mTLS for Cluster RPC" ON)
set(GEMINI_SEARCH_TLS_LIBS "")
set(GEMINI_SEARCH_TLS_DEFS "")
if(GEMINI_SEARCH_ENABLE_TLS)
  if(APPLE AND NOT DEFINED OPENSSL_ROOT_DIR)
    if(EXISTS "/opt/homebrew/opt/openssl@3")
      set(OPENSSL_ROOT_DIR "/opt/homebrew/opt/openssl@3")
    elseif(EXISTS "/usr/local/opt/openssl@3")
      set(OPENSSL_ROOT_DIR "/usr/local/opt/openssl@3")
    endif()
  endif()
  find_package(OpenSSL QUIET)
  if(OpenSSL_FOUND)
    message(STATUS "gemini-search: OpenSSL ${OPENSSL_VERSION} found — Cluster RPC TLS/mTLS enabled")
    set(GEMINI_SEARCH_TLS_LIBS OpenSSL::SSL OpenSSL::Crypto)
    set(GEMINI_SEARCH_TLS_DEFS GEMINI_SEARCH_HAS_TLS=1)
  else()
    message(STATUS "gemini-search: OpenSSL not found — Cluster RPC TLS/mTLS disabled")
  endif()
endif()

gemini_add_module(
  NAME gemini_search
  SHORT_NAME search
  TEST_LIB_NAME search_test_lib
  CORE_SOURCES ${SEARCH_CORE_SOURCES}
  MODULE_SOURCES ${SEARCH_MODULE_SOURCES}
  TEST_LIB_LINKS_VALKEY_API
  EXTRA_LINK_LIBRARIES pthread ${GEMINI_SEARCH_TLS_LIBS}
  MODULE_COMPILE_DEFINITIONS ${GEMINI_SEARCH_TLS_DEFS}
  TEST_COMPILE_DEFINITIONS ${GEMINI_SEARCH_TLS_DEFS}
  EXTRA_MODULE_COMPILE_OPTIONS -Wno-c++20-designator
  EXTRA_TEST_COMPILE_OPTIONS -Wno-c++20-designator
  CORE_TESTS
    index_spec_test
    document_store_test
    tag_index_test
    text_index_test
    numeric_index_test
    vector_index_test
    pq_quantizer_test
    hnsw_index_test
    geo_index_test
    phonetic_test
    geoshape_index_test
    suggest_dict_test
    expr_engine_test
    query_parser_test
    hybrid_search_test
    search_executor_test
    cluster_codec_test
    cluster_merger_test
    cluster_agg_reduce_test
    cluster_rpc_test
    search_rdb_test
    search_asan_test
    search_fuzz_test
  BENCH_TARGET search_bench
  BENCH_OPT_LEVEL -O3
  BENCH_SOURCES
    tests/search_bench.cc
    src/document_store.cc
    src/text_index.cc
    src/stemmer.cc
    src/phonetic.cc
    src/geo_index.cc
    src/tag_index.cc
    src/numeric_index.cc
    src/vector_index.cc
    src/pq_quantizer.cc
    src/hnsw_index.cc
)

gemini_add_fuzzer(
  NAME search_query_fuzzer
  CORPUS_DIR tests/fuzz/corpus/search_query_fuzzer
  SOURCES
    tests/fuzz/search_query_fuzzer.cc
    src/index_spec.cc
    src/document_store.cc
    src/tag_index.cc
    src/text_index.cc
    src/query_parser.cc
    src/numeric_index.cc
    src/vector_index.cc
    src/pq_quantizer.cc
    src/hnsw_index.cc
    src/geo_index.cc
    src/geoshape_index.cc
    src/expr_engine.cc
    src/suggest_dict.cc
    src/stemmer.cc
    src/phonetic.cc
  EXTRA_COMPILE_OPTIONS -Wno-c++20-designator
)

gemini_add_fuzzer(
  NAME search_codec_fuzzer
  CORPUS_DIR tests/fuzz/corpus/search_codec_fuzzer
  SOURCES
    tests/fuzz/search_codec_fuzzer.cc
    src/index_spec.cc
    src/expr_engine.cc
    src/cluster_agg_reduce.cc
    src/cluster_codec.cc
  EXTRA_COMPILE_OPTIONS -Wno-c++20-designator
)
