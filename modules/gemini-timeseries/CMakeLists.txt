set(TS_CORE_SOURCES
  src/ts_gorilla.cc
  src/ts_chunk.cc
  src/ts_aggregation.cc
  src/ts_compaction.cc
  src/ts_series.cc
  src/ts_label_index.cc
  src/ts_codec.cc
)

set(TS_MODULE_SOURCES
  src/redis_timeseries_module.cc
  src/ts_type.cc
  src/ts_commands.cc
  ${TS_CORE_SOURCES}
)

add_library(gemini_timeseries SHARED ${TS_MODULE_SOURCES})

target_include_directories(gemini_timeseries PRIVATE
  ${CMAKE_CURRENT_SOURCE_DIR}/src
)

target_link_libraries(gemini_timeseries PRIVATE valkey_module_api)

target_compile_options(gemini_timeseries PRIVATE
  -Wall -Wextra -Wpedantic -fno-exceptions
)

set_target_properties(gemini_timeseries PROPERTIES
  PREFIX ""
  SUFFIX ".so"
  LIBRARY_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}
)

add_executable(ts_bench EXCLUDE_FROM_ALL
  tests/ts_bench.cc
  ${TS_CORE_SOURCES}
)
target_include_directories(ts_bench PRIVATE
  ${CMAKE_CURRENT_SOURCE_DIR}/src
)
target_compile_definitions(ts_bench PRIVATE REDIS_TIMESERIES_TESTING)
target_compile_options(ts_bench PRIVATE -O2 -Wall -Wextra -Wpedantic)

find_package(GTest QUIET)
if(GTest_FOUND)
  add_library(ts_core_test_lib STATIC EXCLUDE_FROM_ALL
    ${TS_CORE_SOURCES}
  )
  target_include_directories(ts_core_test_lib PUBLIC
    ${CMAKE_CURRENT_SOURCE_DIR}/src
  )
  target_compile_definitions(ts_core_test_lib PUBLIC REDIS_TIMESERIES_TESTING)
  target_compile_options(ts_core_test_lib PRIVATE -Wall -Wextra -Wpedantic)

  set(test_binaries ts_gorilla_test ts_series_test ts_aggregation_test ts_label_index_test ts_fuzz_test)
  foreach(t IN LISTS test_binaries)
    add_executable(${t} EXCLUDE_FROM_ALL tests/${t}.cc)
    target_link_libraries(${t} PRIVATE ts_core_test_lib GTest::gtest_main)
    gemini_register_test(${t})
    target_compile_options(${t} PRIVATE -Wall -Wextra -Wpedantic)
  endforeach()

  # Scope ts_type.cc and valkey_module_api strictly to ts_rdb_test (cross-platform GNU ld hygiene)
  add_executable(ts_rdb_test EXCLUDE_FROM_ALL tests/ts_rdb_test.cc src/ts_type.cc)
  target_link_libraries(ts_rdb_test PRIVATE ts_core_test_lib valkey_module_api GTest::gtest_main)
  gemini_register_test(ts_rdb_test)
  list(APPEND test_binaries ts_rdb_test)
  target_compile_options(ts_rdb_test PRIVATE -Wall -Wextra -Wpedantic)

  add_custom_target(timeseries_test_binaries DEPENDS ${test_binaries})
  add_custom_target(timeseries_test
    COMMAND ts_gorilla_test --gtest_color=yes
    COMMAND ts_series_test --gtest_color=yes
    COMMAND ts_aggregation_test --gtest_color=yes
    COMMAND ts_label_index_test --gtest_color=yes
    COMMAND ts_rdb_test --gtest_color=yes
    COMMAND ts_fuzz_test --gtest_color=yes
    DEPENDS ${test_binaries}
  )
endif()
