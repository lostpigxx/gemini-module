set(QUEUE_CORE_SOURCES
  src/q_engine.cc
  src/q_codec.cc
)

set(QUEUE_MODULE_SOURCES
  src/redis_queue_module.cc
  src/q_type.cc
  src/q_timer.cc
  src/q_commands.cc
  ${QUEUE_CORE_SOURCES}
)

add_library(gemini_queue SHARED ${QUEUE_MODULE_SOURCES})

target_include_directories(gemini_queue PRIVATE
  ${CMAKE_CURRENT_SOURCE_DIR}/src
)

target_link_libraries(gemini_queue PRIVATE valkey_module_api)

target_compile_options(gemini_queue PRIVATE
  -Wall -Wextra -Wpedantic -fno-exceptions
)

set_target_properties(gemini_queue PROPERTIES
  PREFIX ""
  SUFFIX ".so"
  LIBRARY_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}
)

add_executable(q_bench EXCLUDE_FROM_ALL
  tests/q_bench.cc
  ${QUEUE_CORE_SOURCES}
)
target_include_directories(q_bench PRIVATE
  ${CMAKE_CURRENT_SOURCE_DIR}/src
)
target_compile_definitions(q_bench PRIVATE REDIS_QUEUE_TESTING)
target_compile_options(q_bench PRIVATE -O2 -Wall -Wextra -Wpedantic)

find_package(GTest QUIET)
if(GTest_FOUND)
  add_library(queue_core_test_lib STATIC EXCLUDE_FROM_ALL
    ${QUEUE_CORE_SOURCES}
  )
  target_include_directories(queue_core_test_lib PUBLIC
    ${CMAKE_CURRENT_SOURCE_DIR}/src
  )
  target_compile_definitions(queue_core_test_lib PUBLIC REDIS_QUEUE_TESTING)
  # Match the module's libstdc++ container behavior, including capacity management.
  target_compile_options(queue_core_test_lib PRIVATE -Wall -Wextra -Wpedantic -fno-exceptions)

  foreach(t q_engine_test q_codec_test q_fuzz_test)
    add_executable(${t} EXCLUDE_FROM_ALL tests/${t}.cc)
    target_link_libraries(${t} PRIVATE queue_core_test_lib GTest::gtest_main)
    gemini_register_test(${t})
    target_compile_options(${t} PRIVATE -Wall -Wextra -Wpedantic)
  endforeach()

  # Scope q_type.cc and valkey_module_api strictly to q_rdb_test (cross-platform GNU ld hygiene)
  add_executable(q_rdb_test EXCLUDE_FROM_ALL tests/q_rdb_test.cc src/q_type.cc)
  target_link_libraries(q_rdb_test PRIVATE queue_core_test_lib valkey_module_api GTest::gtest_main)
  gemini_register_test(q_rdb_test)
  target_compile_options(q_rdb_test PRIVATE -Wall -Wextra -Wpedantic)

  add_custom_target(queue_test
    COMMAND q_engine_test --gtest_color=yes
    COMMAND q_codec_test --gtest_color=yes
    COMMAND q_fuzz_test --gtest_color=yes
    COMMAND q_rdb_test --gtest_color=yes
    DEPENDS q_engine_test q_codec_test q_fuzz_test q_rdb_test
  )
endif()
