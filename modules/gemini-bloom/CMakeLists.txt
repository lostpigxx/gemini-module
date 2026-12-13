set(BLOOM_SOURCES
  src/redis_bloom_module.cc
  src/bloom_filter.cc
  src/sb_chain.cc
  src/bloom_commands.cc
  src/bloom_rdb.cc
  src/bloom_config.cc
  src/murmur2.cc
  src/cuckoo_filter.cc
  src/cf_chain.cc
  src/cf_commands.cc
  src/cf_rdb.cc
  src/cf_config.cc
  src/cms_sketch.cc
  src/cms_rdb.cc
  src/cms_commands.cc
  src/topk_sketch.cc
  src/topk_rdb.cc
  src/topk_commands.cc
  src/tdigest_sketch.cc
  src/tdigest_rdb.cc
  src/tdigest_commands.cc
)

add_library(gemini_bloom SHARED ${BLOOM_SOURCES})

target_include_directories(gemini_bloom PRIVATE
  ${CMAKE_CURRENT_SOURCE_DIR}/src
)

target_link_libraries(gemini_bloom PRIVATE redis_module_api)

target_compile_options(gemini_bloom PRIVATE
  -Wall -Wextra -Wpedantic -fno-exceptions -Wno-c++20-designator
)

set_target_properties(gemini_bloom PROPERTIES
  PREFIX ""
  SUFFIX ".so"
  LIBRARY_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}
)

add_executable(bloom_bench EXCLUDE_FROM_ALL
  tests/bloom_bench.cc
  src/bloom_filter.cc
  src/sb_chain.cc
  src/cuckoo_filter.cc
  src/cf_chain.cc
  src/cms_sketch.cc
  src/topk_sketch.cc
  src/tdigest_sketch.cc
  src/murmur2.cc
)
target_include_directories(bloom_bench PRIVATE
  ${CMAKE_CURRENT_SOURCE_DIR}/src
)
target_compile_definitions(bloom_bench PRIVATE REDIS_BLOOM_TESTING)
target_compile_options(bloom_bench PRIVATE -O2 -Wall -Wextra -Wpedantic)

find_package(GTest QUIET)
if(GTest_FOUND)
  add_library(bloom_test_lib STATIC EXCLUDE_FROM_ALL
    src/bloom_filter.cc
    src/sb_chain.cc
    src/bloom_rdb.cc
    src/cuckoo_filter.cc
    src/cf_chain.cc
    src/cf_rdb.cc
    src/cms_sketch.cc
    src/cms_rdb.cc
    src/topk_sketch.cc
    src/topk_rdb.cc
    src/tdigest_sketch.cc
    src/tdigest_rdb.cc
    src/murmur2.cc
  )
  target_include_directories(bloom_test_lib PUBLIC
    ${CMAKE_CURRENT_SOURCE_DIR}/src
  )
  target_link_libraries(bloom_test_lib PUBLIC redis_module_api)
  target_compile_definitions(bloom_test_lib PUBLIC REDIS_BLOOM_TESTING)
  target_compile_options(bloom_test_lib PRIVATE -Wall -Wextra -Wpedantic -Wno-c++20-designator)

  foreach(t
    bloom_filter_test sb_chain_test bloom_rdb_test
    cuckoo_filter_test cf_chain_test cf_rdb_test
    cms_sketch_test cms_rdb_test
    topk_sketch_test topk_rdb_test
    tdigest_sketch_test tdigest_rdb_test
    bloom_fuzz_test
  )
    add_executable(${t} EXCLUDE_FROM_ALL tests/${t}.cc)
    target_link_libraries(${t} PRIVATE bloom_test_lib GTest::gtest_main)
    gemini_register_test(${t})
    target_compile_options(${t} PRIVATE -Wall -Wextra -Wpedantic -Wno-c++20-designator)
  endforeach()

  add_custom_target(bloom_test
    COMMAND bloom_filter_test --gtest_color=yes
    COMMAND sb_chain_test --gtest_color=yes
    COMMAND bloom_rdb_test --gtest_color=yes
    COMMAND cuckoo_filter_test --gtest_color=yes
    COMMAND cf_chain_test --gtest_color=yes
    COMMAND cf_rdb_test --gtest_color=yes
    COMMAND cms_sketch_test --gtest_color=yes
    COMMAND cms_rdb_test --gtest_color=yes
    COMMAND topk_sketch_test --gtest_color=yes
    COMMAND topk_rdb_test --gtest_color=yes
    COMMAND tdigest_sketch_test --gtest_color=yes
    COMMAND tdigest_rdb_test --gtest_color=yes
    COMMAND bloom_fuzz_test --gtest_color=yes
    DEPENDS bloom_filter_test sb_chain_test bloom_rdb_test
            cuckoo_filter_test cf_chain_test cf_rdb_test
            cms_sketch_test cms_rdb_test
            topk_sketch_test topk_rdb_test
            tdigest_sketch_test tdigest_rdb_test
            bloom_fuzz_test
  )
endif()
