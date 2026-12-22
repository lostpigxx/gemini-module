set(RATELIMIT_CORE_SOURCES
  src/rl_engine.cc
  src/rl_codec.cc
)

set(RATELIMIT_MODULE_SOURCES
  src/redis_ratelimit_module.cc
  src/rl_type.cc
  src/rl_commands.cc
  ${RATELIMIT_CORE_SOURCES}
)

add_library(gemini_ratelimit SHARED ${RATELIMIT_MODULE_SOURCES})

target_include_directories(gemini_ratelimit PRIVATE
  ${CMAKE_CURRENT_SOURCE_DIR}/src
)

target_link_libraries(gemini_ratelimit PRIVATE valkey_module_api)

target_compile_options(gemini_ratelimit PRIVATE
  -Wall -Wextra -Wpedantic -fno-exceptions
)

set_target_properties(gemini_ratelimit PROPERTIES
  PREFIX ""
  SUFFIX ".so"
  LIBRARY_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}
)

add_executable(rl_bench EXCLUDE_FROM_ALL
  tests/rl_bench.cc
  ${RATELIMIT_CORE_SOURCES}
)
target_include_directories(rl_bench PRIVATE
  ${CMAKE_CURRENT_SOURCE_DIR}/src
)
target_compile_definitions(rl_bench PRIVATE REDIS_RATELIMIT_TESTING)
target_compile_options(rl_bench PRIVATE -O2 -Wall -Wextra -Wpedantic)

find_package(GTest QUIET)
if(GTest_FOUND)
  add_library(ratelimit_core_test_lib STATIC EXCLUDE_FROM_ALL
    ${RATELIMIT_CORE_SOURCES}
  )
  target_include_directories(ratelimit_core_test_lib PUBLIC
    ${CMAKE_CURRENT_SOURCE_DIR}/src
  )
  target_compile_definitions(ratelimit_core_test_lib PUBLIC REDIS_RATELIMIT_TESTING)
  target_compile_options(ratelimit_core_test_lib PRIVATE -Wall -Wextra -Wpedantic)

  foreach(t rl_engine_test rl_codec_test rl_fuzz_test)
    add_executable(${t} EXCLUDE_FROM_ALL tests/${t}.cc)
    target_link_libraries(${t} PRIVATE ratelimit_core_test_lib GTest::gtest_main)
    gemini_register_test(${t})
    target_compile_options(${t} PRIVATE -Wall -Wextra -Wpedantic)
  endforeach()

  # Scope rl_type.cc and valkey_module_api strictly to rl_rdb_test (cross-platform GNU ld hygiene)
  add_executable(rl_rdb_test EXCLUDE_FROM_ALL tests/rl_rdb_test.cc src/rl_type.cc)
  target_link_libraries(rl_rdb_test PRIVATE ratelimit_core_test_lib valkey_module_api GTest::gtest_main)
  gemini_register_test(rl_rdb_test)
  target_compile_options(rl_rdb_test PRIVATE -Wall -Wextra -Wpedantic)

  add_custom_target(ratelimit_test
    COMMAND rl_engine_test --gtest_color=yes
    COMMAND rl_codec_test --gtest_color=yes
    COMMAND rl_fuzz_test --gtest_color=yes
    COMMAND rl_rdb_test --gtest_color=yes
    DEPENDS rl_engine_test rl_codec_test rl_fuzz_test rl_rdb_test
  )
endif()
