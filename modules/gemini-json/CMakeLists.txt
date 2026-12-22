set(JSON_SOURCES
  src/redis_json_module.cc
  src/json_value.cc
  src/json_parse.cc
  src/json_serialize.cc
  src/json_path.cc
  src/json_type.cc
  src/json_commands.cc
)

add_library(gemini_json SHARED ${JSON_SOURCES})

target_include_directories(gemini_json PRIVATE
  ${CMAKE_CURRENT_SOURCE_DIR}/src
)

target_link_libraries(gemini_json PRIVATE valkey_module_api)

target_compile_options(gemini_json PRIVATE
  -Wall -Wextra -Wpedantic -fno-exceptions -Wno-c++20-designator -Wno-nested-anon-types -Wno-missing-field-initializers
)

set_target_properties(gemini_json PROPERTIES
  PREFIX ""
  SUFFIX ".so"
  LIBRARY_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}
)

find_package(GTest QUIET)
if(GTest_FOUND)
  add_library(json_test_lib STATIC EXCLUDE_FROM_ALL
    src/json_value.cc
    src/json_parse.cc
    src/json_serialize.cc
    src/json_path.cc
    src/json_type.cc
  )
  target_include_directories(json_test_lib PUBLIC
    ${CMAKE_CURRENT_SOURCE_DIR}/src
  )
  target_link_libraries(json_test_lib PUBLIC valkey_module_api)
  target_compile_definitions(json_test_lib PUBLIC REDIS_JSON_TESTING)
  target_compile_options(json_test_lib PRIVATE -Wall -Wextra -Wpedantic -Wno-c++20-designator)

  foreach(t json_value_test json_parse_test json_path_test json_asan_test json_rdb_test json_stress_test)
    add_executable(${t} EXCLUDE_FROM_ALL tests/${t}.cc)
    target_link_libraries(${t} PRIVATE json_test_lib GTest::gtest_main)
    gemini_register_test(${t})
    target_compile_options(${t} PRIVATE -Wall -Wextra -Wpedantic -Wno-c++20-designator)
  endforeach()

  add_custom_target(json_test
    COMMAND json_value_test --gtest_color=yes
    COMMAND json_parse_test --gtest_color=yes
    COMMAND json_path_test --gtest_color=yes
    COMMAND json_asan_test --gtest_color=yes
    COMMAND json_rdb_test --gtest_color=yes
    COMMAND json_stress_test --gtest_color=yes
    DEPENDS json_value_test json_parse_test json_path_test json_asan_test json_rdb_test json_stress_test
  )
endif()

add_executable(json_bench EXCLUDE_FROM_ALL
  tests/json_bench.cc
  src/json_value.cc
  src/json_parse.cc
  src/json_serialize.cc
  src/json_path.cc
  src/json_type.cc
)
target_include_directories(json_bench PRIVATE
  ${CMAKE_CURRENT_SOURCE_DIR}/src
  ${CMAKE_SOURCE_DIR}/include
)
target_link_libraries(json_bench PRIVATE valkey_module_api)
target_compile_definitions(json_bench PRIVATE REDIS_JSON_TESTING)
target_compile_options(json_bench PRIVATE -O2 -Wall -Wextra -Wpedantic -Wno-c++20-designator)
