set(SEARCH_SOURCES
  src/redis_search_module.cc
  src/index_spec.cc
  src/search_state.cc
  src/search_commands.cc
  src/search_index_cmds.cc
  src/search_query_cmds.cc
  src/search_agg_cmds.cc
  src/search_aux_cmds.cc
  src/search_keyspace.cc
  src/document_store.cc
  src/tag_index.cc
  src/text_index.cc
  src/query_parser.cc
  src/numeric_index.cc
  src/vector_index.cc
  src/hnsw_index.cc
  src/geo_index.cc
  src/geoshape_index.cc
  src/expr_engine.cc
  src/suggest_dict.cc
  src/search_rdb.cc
  src/stemmer.cc
  src/phonetic.cc
  src/hybrid_fusion.cc
  src/search_executor.cc
  src/cluster_codec.cc
  src/cluster_merger.cc
  src/cluster_agg_reduce.cc
  src/cluster_rpc.cc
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
    set_source_files_properties(src/vector_index.cc PROPERTIES
      COMPILE_OPTIONS "${GEMINI_SEARCH_AVX2_FLAGS}"
    )
  endif()
endif()

option(GEMINI_SEARCH_ENABLE_TLS "Enable optional OpenSSL TLS/mTLS for Cluster RPC" ON)
set(GEMINI_SEARCH_TLS_LIBS "")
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
  else()
    message(STATUS "gemini-search: OpenSSL not found — Cluster RPC TLS/mTLS disabled")
  endif()
endif()

add_library(gemini_search SHARED ${SEARCH_SOURCES})

target_include_directories(gemini_search PRIVATE
  ${CMAKE_CURRENT_SOURCE_DIR}/src
)

target_link_libraries(gemini_search PRIVATE valkey_module_api pthread ${GEMINI_SEARCH_TLS_LIBS})
if(GEMINI_SEARCH_TLS_LIBS)
  target_compile_definitions(gemini_search PRIVATE GEMINI_SEARCH_HAS_TLS=1)
endif()

target_compile_options(gemini_search PRIVATE
  -Wall -Wextra -Wpedantic -fno-exceptions -Wno-c++20-designator
)

set_target_properties(gemini_search PROPERTIES
  PREFIX ""
  SUFFIX ".so"
  LIBRARY_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}
)

add_executable(search_bench EXCLUDE_FROM_ALL
  tests/search_bench.cc
  src/document_store.cc
  src/text_index.cc
  src/stemmer.cc
  src/phonetic.cc
  src/geo_index.cc
  src/tag_index.cc
  src/numeric_index.cc
  src/vector_index.cc
  src/hnsw_index.cc
)
target_include_directories(search_bench PRIVATE
  ${CMAKE_CURRENT_SOURCE_DIR}/src
)
target_compile_options(search_bench PRIVATE -O3 -Wall -Wextra -Wpedantic)

find_package(GTest QUIET)
if(GTest_FOUND)
  add_library(search_test_lib STATIC EXCLUDE_FROM_ALL
    src/index_spec.cc
    src/document_store.cc
    src/tag_index.cc
    src/text_index.cc
    src/query_parser.cc
    src/numeric_index.cc
    src/vector_index.cc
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
  target_include_directories(search_test_lib PUBLIC
    ${CMAKE_CURRENT_SOURCE_DIR}/src
  )
  target_link_libraries(search_test_lib PUBLIC valkey_module_api pthread ${GEMINI_SEARCH_TLS_LIBS})
  target_compile_definitions(search_test_lib PUBLIC GEMINI_SEARCH_TESTING)
  if(GEMINI_SEARCH_TLS_LIBS)
    target_compile_definitions(search_test_lib PUBLIC GEMINI_SEARCH_HAS_TLS=1)
  endif()
  target_compile_options(search_test_lib PRIVATE -Wall -Wextra -Wpedantic -Wno-c++20-designator)

  foreach(t
    index_spec_test document_store_test tag_index_test text_index_test
    numeric_index_test vector_index_test hnsw_index_test geo_index_test
    phonetic_test geoshape_index_test suggest_dict_test expr_engine_test
    query_parser_test hybrid_search_test search_executor_test
    cluster_codec_test cluster_merger_test cluster_agg_reduce_test
    cluster_rpc_test search_rdb_test search_asan_test
  )
    add_executable(${t} EXCLUDE_FROM_ALL tests/${t}.cc)
    target_link_libraries(${t} PRIVATE search_test_lib GTest::gtest_main)
    gemini_register_test(${t})
    target_compile_options(${t} PRIVATE -Wall -Wextra -Wpedantic -Wno-c++20-designator)
  endforeach()

  add_custom_target(search_test
    COMMAND index_spec_test --gtest_color=yes
    COMMAND document_store_test --gtest_color=yes
    COMMAND tag_index_test --gtest_color=yes
    COMMAND text_index_test --gtest_color=yes
    COMMAND numeric_index_test --gtest_color=yes
    COMMAND vector_index_test --gtest_color=yes
    COMMAND hnsw_index_test --gtest_color=yes
    COMMAND geo_index_test --gtest_color=yes
    COMMAND phonetic_test --gtest_color=yes
    COMMAND geoshape_index_test --gtest_color=yes
    COMMAND suggest_dict_test --gtest_color=yes
    COMMAND expr_engine_test --gtest_color=yes
    COMMAND query_parser_test --gtest_color=yes
    COMMAND hybrid_search_test --gtest_color=yes
    COMMAND search_executor_test --gtest_color=yes
    COMMAND cluster_codec_test --gtest_color=yes
    COMMAND cluster_merger_test --gtest_color=yes
    COMMAND cluster_agg_reduce_test --gtest_color=yes
    COMMAND cluster_rpc_test --gtest_color=yes
    COMMAND search_rdb_test --gtest_color=yes
    COMMAND search_asan_test --gtest_color=yes
    DEPENDS index_spec_test document_store_test tag_index_test text_index_test numeric_index_test vector_index_test hnsw_index_test geo_index_test phonetic_test geoshape_index_test suggest_dict_test expr_engine_test query_parser_test hybrid_search_test search_executor_test cluster_codec_test cluster_merger_test cluster_agg_reduce_test cluster_rpc_test search_rdb_test search_asan_test
  )
endif()
