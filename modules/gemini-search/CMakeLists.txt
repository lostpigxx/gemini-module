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

add_library(redis_search SHARED ${SEARCH_SOURCES})

target_include_directories(redis_search PRIVATE
  ${CMAKE_CURRENT_SOURCE_DIR}/src
)

target_link_libraries(redis_search PRIVATE redis_module_api pthread)

target_compile_options(redis_search PRIVATE
  -Wall -Wextra -Wpedantic -fno-exceptions -Wno-c++20-designator
)

set_target_properties(redis_search PROPERTIES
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
  add_executable(index_spec_test EXCLUDE_FROM_ALL
    tests/index_spec_test.cc
    src/index_spec.cc
  )
  target_include_directories(index_spec_test PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/src
  )
  target_link_libraries(index_spec_test PRIVATE
    redis_module_api
    GTest::gtest_main
  )
  target_compile_definitions(index_spec_test PRIVATE GEMINI_SEARCH_TESTING)
  target_compile_options(index_spec_test PRIVATE -Wall -Wextra -Wpedantic)

  add_executable(document_store_test EXCLUDE_FROM_ALL
    tests/document_store_test.cc
    src/document_store.cc
  )
  target_include_directories(document_store_test PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/src
  )
  target_link_libraries(document_store_test PRIVATE
    GTest::gtest_main
  )
  target_compile_definitions(document_store_test PRIVATE GEMINI_SEARCH_TESTING)
  target_compile_options(document_store_test PRIVATE -Wall -Wextra -Wpedantic)

  add_executable(tag_index_test EXCLUDE_FROM_ALL
    tests/tag_index_test.cc
    src/tag_index.cc
  )
  target_include_directories(tag_index_test PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/src
  )
  target_link_libraries(tag_index_test PRIVATE
    GTest::gtest_main
  )
  target_compile_definitions(tag_index_test PRIVATE GEMINI_SEARCH_TESTING)
  target_compile_options(tag_index_test PRIVATE -Wall -Wextra -Wpedantic)

  add_executable(numeric_index_test EXCLUDE_FROM_ALL
    tests/numeric_index_test.cc
    src/numeric_index.cc
  )
  target_include_directories(numeric_index_test PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/src
  )
  target_link_libraries(numeric_index_test PRIVATE
    GTest::gtest_main
  )
  target_compile_definitions(numeric_index_test PRIVATE GEMINI_SEARCH_TESTING)
  target_compile_options(numeric_index_test PRIVATE -Wall -Wextra -Wpedantic)

  add_executable(hnsw_index_test EXCLUDE_FROM_ALL
    tests/hnsw_index_test.cc
    src/hnsw_index.cc
    src/vector_index.cc
    src/index_spec.cc
  )
  target_include_directories(hnsw_index_test PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/src
  )
  target_link_libraries(hnsw_index_test PRIVATE
    redis_module_api
    GTest::gtest_main
  )
  target_compile_definitions(hnsw_index_test PRIVATE GEMINI_SEARCH_TESTING)
  target_compile_options(hnsw_index_test PRIVATE -Wall -Wextra -Wpedantic)

  add_executable(vector_index_test EXCLUDE_FROM_ALL
    tests/vector_index_test.cc
    src/vector_index.cc
    src/hnsw_index.cc
    src/index_spec.cc
  )
  target_include_directories(vector_index_test PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/src
  )
  target_link_libraries(vector_index_test PRIVATE
    redis_module_api
    GTest::gtest_main
  )
  target_compile_definitions(vector_index_test PRIVATE GEMINI_SEARCH_TESTING)
  target_compile_options(vector_index_test PRIVATE -Wall -Wextra -Wpedantic)

  add_executable(text_index_test EXCLUDE_FROM_ALL
    tests/text_index_test.cc
    src/text_index.cc
    src/stemmer.cc
    src/phonetic.cc
  )
  target_include_directories(text_index_test PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/src
  )
  target_link_libraries(text_index_test PRIVATE
    GTest::gtest_main
  )
  target_compile_definitions(text_index_test PRIVATE GEMINI_SEARCH_TESTING)
  target_compile_options(text_index_test PRIVATE -Wall -Wextra -Wpedantic)

  add_executable(phonetic_test EXCLUDE_FROM_ALL
    tests/phonetic_test.cc
    src/phonetic.cc
  )
  target_include_directories(phonetic_test PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/src
  )
  target_link_libraries(phonetic_test PRIVATE
    GTest::gtest_main
  )
  target_compile_definitions(phonetic_test PRIVATE GEMINI_SEARCH_TESTING)
  target_compile_options(phonetic_test PRIVATE -Wall -Wextra -Wpedantic)

  add_executable(geoshape_index_test EXCLUDE_FROM_ALL
    tests/geoshape_index_test.cc
    src/geoshape_index.cc
  )
  target_include_directories(geoshape_index_test PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/src
  )
  target_link_libraries(geoshape_index_test PRIVATE
    GTest::gtest_main
  )
  target_compile_definitions(geoshape_index_test PRIVATE GEMINI_SEARCH_TESTING)
  target_compile_options(geoshape_index_test PRIVATE -Wall -Wextra -Wpedantic)

  add_executable(suggest_dict_test EXCLUDE_FROM_ALL
    tests/suggest_dict_test.cc
    src/suggest_dict.cc
  )
  target_include_directories(suggest_dict_test PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/src
  )
  target_link_libraries(suggest_dict_test PRIVATE
    GTest::gtest_main
  )
  target_compile_definitions(suggest_dict_test PRIVATE GEMINI_SEARCH_TESTING)
  target_compile_options(suggest_dict_test PRIVATE -Wall -Wextra -Wpedantic)

  add_executable(expr_engine_test EXCLUDE_FROM_ALL
    tests/expr_engine_test.cc
    src/expr_engine.cc
  )
  target_include_directories(expr_engine_test PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/src
  )
  target_link_libraries(expr_engine_test PRIVATE
    GTest::gtest_main
  )
  target_compile_definitions(expr_engine_test PRIVATE GEMINI_SEARCH_TESTING)
  target_compile_options(expr_engine_test PRIVATE -Wall -Wextra -Wpedantic)

  add_executable(geo_index_test EXCLUDE_FROM_ALL
    tests/geo_index_test.cc
    src/geo_index.cc
  )
  target_include_directories(geo_index_test PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/src
  )
  target_link_libraries(geo_index_test PRIVATE
    GTest::gtest_main
  )
  target_compile_definitions(geo_index_test PRIVATE GEMINI_SEARCH_TESTING)
  target_compile_options(geo_index_test PRIVATE -Wall -Wextra -Wpedantic)

  add_executable(query_parser_test EXCLUDE_FROM_ALL
    tests/query_parser_test.cc
    src/query_parser.cc
    src/index_spec.cc
    src/document_store.cc
    src/tag_index.cc
    src/text_index.cc
    src/stemmer.cc
    src/phonetic.cc
    src/numeric_index.cc
    src/vector_index.cc
    src/hnsw_index.cc
    src/geo_index.cc
    src/geoshape_index.cc
    src/suggest_dict.cc
  )
  target_include_directories(query_parser_test PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/src
  )
  target_link_libraries(query_parser_test PRIVATE
    redis_module_api
    GTest::gtest_main
  )
  target_compile_definitions(query_parser_test PRIVATE GEMINI_SEARCH_TESTING)
  target_compile_options(query_parser_test PRIVATE -Wall -Wextra -Wpedantic)

  add_executable(search_rdb_test EXCLUDE_FROM_ALL
    tests/search_rdb_test.cc
    src/search_rdb.cc
    src/search_state.cc
    src/search_executor.cc
    src/cluster_codec.cc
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
  )
  target_include_directories(search_rdb_test PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/src
    ${CMAKE_SOURCE_DIR}/include
  )
  target_link_libraries(search_rdb_test PRIVATE
    redis_module_api
    GTest::gtest_main
    pthread
  )
  target_compile_definitions(search_rdb_test PRIVATE GEMINI_SEARCH_TESTING)
  target_compile_options(search_rdb_test PRIVATE -Wall -Wextra -Wpedantic -Wno-c++20-designator)

  add_executable(search_asan_test EXCLUDE_FROM_ALL
    tests/search_asan_test.cc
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
    src/stemmer.cc
    src/phonetic.cc
    src/suggest_dict.cc
  )
  target_include_directories(search_asan_test PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/src
  )
  target_link_libraries(search_asan_test PRIVATE
    redis_module_api
    GTest::gtest_main
  )
  target_compile_definitions(search_asan_test PRIVATE GEMINI_SEARCH_TESTING)
  target_compile_options(search_asan_test PRIVATE -Wall -Wextra -Wpedantic)

  add_executable(hybrid_search_test EXCLUDE_FROM_ALL
    tests/hybrid_search_test.cc
    src/hybrid_fusion.cc
  )
  target_include_directories(hybrid_search_test PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/src
  )
  target_link_libraries(hybrid_search_test PRIVATE
    GTest::gtest_main
  )
  target_compile_definitions(hybrid_search_test PRIVATE GEMINI_SEARCH_TESTING)
  target_compile_options(hybrid_search_test PRIVATE -Wall -Wextra -Wpedantic)

  add_executable(search_executor_test EXCLUDE_FROM_ALL
    tests/search_executor_test.cc
    src/search_executor.cc
    src/text_index.cc
    src/stemmer.cc
    src/phonetic.cc
    src/vector_index.cc
    src/hnsw_index.cc
    src/index_spec.cc
  )
  target_include_directories(search_executor_test PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/src
  )
  target_link_libraries(search_executor_test PRIVATE
    redis_module_api
    GTest::gtest_main
    pthread
  )
  target_compile_definitions(search_executor_test PRIVATE GEMINI_SEARCH_TESTING)
  target_compile_options(search_executor_test PRIVATE -Wall -Wextra -Wpedantic)

  add_executable(cluster_codec_test EXCLUDE_FROM_ALL
    tests/cluster_codec_test.cc
    src/cluster_codec.cc
  )
  target_include_directories(cluster_codec_test PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/src
  )
  target_link_libraries(cluster_codec_test PRIVATE
    GTest::gtest_main
  )
  target_compile_definitions(cluster_codec_test PRIVATE GEMINI_SEARCH_TESTING)
  target_compile_options(cluster_codec_test PRIVATE -Wall -Wextra -Wpedantic)

  add_executable(cluster_merger_test EXCLUDE_FROM_ALL
    tests/cluster_merger_test.cc
    src/cluster_merger.cc
    src/cluster_codec.cc
    src/hybrid_fusion.cc
    src/text_index.cc
    src/stemmer.cc
    src/phonetic.cc
    src/query_parser.cc
    src/index_spec.cc
    src/document_store.cc
    src/tag_index.cc
    src/numeric_index.cc
    src/vector_index.cc
    src/hnsw_index.cc
    src/geo_index.cc
    src/geoshape_index.cc
    src/suggest_dict.cc
  )
  target_include_directories(cluster_merger_test PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/src
  )
  target_link_libraries(cluster_merger_test PRIVATE
    redis_module_api
    GTest::gtest_main
  )
  target_compile_definitions(cluster_merger_test PRIVATE GEMINI_SEARCH_TESTING)
  target_compile_options(cluster_merger_test PRIVATE -Wall -Wextra -Wpedantic)

  add_executable(cluster_rpc_test EXCLUDE_FROM_ALL
    tests/cluster_rpc_test.cc
    src/cluster_rpc.cc
    src/cluster_codec.cc
  )
  target_include_directories(cluster_rpc_test PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/src
  )
  target_link_libraries(cluster_rpc_test PRIVATE
    GTest::gtest_main
    pthread
  )
  target_compile_definitions(cluster_rpc_test PRIVATE GEMINI_SEARCH_TESTING)
  target_compile_options(cluster_rpc_test PRIVATE -Wall -Wextra -Wpedantic)

  add_executable(cluster_agg_reduce_test EXCLUDE_FROM_ALL
    tests/cluster_agg_reduce_test.cc
    src/cluster_agg_reduce.cc
    src/cluster_codec.cc
    src/expr_engine.cc
  )
  target_include_directories(cluster_agg_reduce_test PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/src
  )
  target_link_libraries(cluster_agg_reduce_test PRIVATE
    GTest::gtest_main
  )
  target_compile_definitions(cluster_agg_reduce_test PRIVATE GEMINI_SEARCH_TESTING)
  target_compile_options(cluster_agg_reduce_test PRIVATE -Wall -Wextra -Wpedantic)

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
