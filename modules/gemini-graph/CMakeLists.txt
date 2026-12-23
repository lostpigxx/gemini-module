set(GRAPH_CORE_SOURCES
  src/graph_symbol.cc
  src/graph_store.cc
  src/graph_traversal.cc
  src/graph_algo.cc
  src/graph_codec.cc
)

set(GRAPH_MODULE_SOURCES
  src/redis_graph_module.cc
  src/graph_type.cc
  src/graph_commands.cc
  ${GRAPH_CORE_SOURCES}
)

add_library(gemini_graph SHARED ${GRAPH_MODULE_SOURCES})

target_include_directories(gemini_graph PRIVATE
  ${CMAKE_CURRENT_SOURCE_DIR}/src
)

target_link_libraries(gemini_graph PRIVATE valkey_module_api)

target_compile_options(gemini_graph PRIVATE
  -Wall -Wextra -Wpedantic -fno-exceptions
)

set_target_properties(gemini_graph PROPERTIES
  PREFIX ""
  SUFFIX ".so"
  LIBRARY_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}
)

add_executable(graph_bench EXCLUDE_FROM_ALL
  tests/graph_bench.cc
  ${GRAPH_CORE_SOURCES}
)
target_include_directories(graph_bench PRIVATE
  ${CMAKE_CURRENT_SOURCE_DIR}/src
)
target_compile_definitions(graph_bench PRIVATE REDIS_GRAPH_TESTING)
target_compile_options(graph_bench PRIVATE -O2 -Wall -Wextra -Wpedantic)

find_package(GTest QUIET)
if(GTest_FOUND)
  add_library(graph_core_test_lib STATIC EXCLUDE_FROM_ALL
    ${GRAPH_CORE_SOURCES}
  )
  target_include_directories(graph_core_test_lib PUBLIC
    ${CMAKE_CURRENT_SOURCE_DIR}/src
  )
  target_compile_definitions(graph_core_test_lib PUBLIC REDIS_GRAPH_TESTING)
  target_compile_options(graph_core_test_lib PRIVATE -Wall -Wextra -Wpedantic)

  foreach(t graph_store_test graph_traversal_test graph_codec_test graph_fuzz_test)
    add_executable(${t} EXCLUDE_FROM_ALL tests/${t}.cc)
    target_link_libraries(${t} PRIVATE graph_core_test_lib GTest::gtest_main)
    gemini_register_test(${t})
    target_compile_options(${t} PRIVATE -Wall -Wextra -Wpedantic)
  endforeach()

  # Scope graph_type.cc and valkey_module_api strictly to graph_rdb_test (cross-platform GNU ld hygiene)
  add_executable(graph_rdb_test EXCLUDE_FROM_ALL tests/graph_rdb_test.cc src/graph_type.cc)
  target_link_libraries(graph_rdb_test PRIVATE graph_core_test_lib valkey_module_api GTest::gtest_main)
  gemini_register_test(graph_rdb_test)
  target_compile_options(graph_rdb_test PRIVATE -Wall -Wextra -Wpedantic)

  add_custom_target(graph_test
    COMMAND graph_store_test --gtest_color=yes
    COMMAND graph_traversal_test --gtest_color=yes
    COMMAND graph_codec_test --gtest_color=yes
    COMMAND graph_fuzz_test --gtest_color=yes
    COMMAND graph_rdb_test --gtest_color=yes
    DEPENDS graph_store_test graph_traversal_test graph_codec_test graph_fuzz_test graph_rdb_test
  )
endif()
