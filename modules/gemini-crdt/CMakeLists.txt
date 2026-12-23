set(CRDT_CORE_SOURCES
  src/crdt_hlc.cc
  src/crdt_context.cc
  src/crdt_object.cc
  src/crdt_codec.cc
)

set(CRDT_MODULE_SOURCES
  src/redis_crdt_module.cc
  src/crdt_type.cc
  src/crdt_commands.cc
  ${CRDT_CORE_SOURCES}
)

add_library(gemini_crdt SHARED ${CRDT_MODULE_SOURCES})

target_include_directories(gemini_crdt PRIVATE
  ${CMAKE_CURRENT_SOURCE_DIR}/src
)

target_link_libraries(gemini_crdt PRIVATE valkey_module_api)

target_compile_options(gemini_crdt PRIVATE
  -Wall -Wextra -Wpedantic -fno-exceptions
)

set_target_properties(gemini_crdt PROPERTIES
  PREFIX ""
  SUFFIX ".so"
  LIBRARY_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}
)

add_executable(crdt_bench EXCLUDE_FROM_ALL
  tests/crdt_bench.cc
  ${CRDT_CORE_SOURCES}
)
target_include_directories(crdt_bench PRIVATE
  ${CMAKE_CURRENT_SOURCE_DIR}/src
  ${CMAKE_CURRENT_SOURCE_DIR}/tests
)
target_compile_definitions(crdt_bench PRIVATE REDIS_CRDT_TESTING)
target_compile_options(crdt_bench PRIVATE -O2 -Wall -Wextra -Wpedantic)

find_package(GTest QUIET)
if(GTest_FOUND)
  # GCC 13 and later enable stack-use-after-return detection at run time by default. With GCC's
  # fake-stack instrumentation the CRDT tests run two orders of magnitude slower (a test that
  # takes 3 s runs for more than 5 minutes with GCC 13.3), so the CRDT test targets are built
  # without that instrumentation. All other AddressSanitizer and UBSan checks stay enabled.
  set(CRDT_TEST_SANITIZER_OPTIONS "")
  if(ENABLE_ASAN AND CMAKE_CXX_COMPILER_ID STREQUAL "GNU")
    set(CRDT_TEST_SANITIZER_OPTIONS --param=asan-use-after-return=0)
  endif()

  add_library(crdt_core_test_lib STATIC EXCLUDE_FROM_ALL
    ${CRDT_CORE_SOURCES}
  )
  target_include_directories(crdt_core_test_lib PUBLIC
    ${CMAKE_CURRENT_SOURCE_DIR}/src
    ${CMAKE_CURRENT_SOURCE_DIR}/tests
  )
  target_compile_definitions(crdt_core_test_lib PUBLIC REDIS_CRDT_TESTING)
  target_compile_options(crdt_core_test_lib PRIVATE -Wall -Wextra -Wpedantic ${CRDT_TEST_SANITIZER_OPTIONS})

  set(CRDT_CORE_TESTS
    crdt_hlc_test
    crdt_context_test
    crdt_object_test
    crdt_codec_test
    crdt_property_test
    crdt_fuzz_test
  )
  foreach(t ${CRDT_CORE_TESTS})
    add_executable(${t} EXCLUDE_FROM_ALL tests/${t}.cc)
    target_link_libraries(${t} PRIVATE crdt_core_test_lib GTest::gtest_main)
    gemini_register_test(${t})
    target_compile_options(${t} PRIVATE -Wall -Wextra -Wpedantic ${CRDT_TEST_SANITIZER_OPTIONS})
  endforeach()

  # Scope crdt_type.cc and valkey_module_api strictly to crdt_rdb_test (cross-platform GNU ld hygiene)
  add_executable(crdt_rdb_test EXCLUDE_FROM_ALL tests/crdt_rdb_test.cc src/crdt_type.cc)
  target_link_libraries(crdt_rdb_test PRIVATE crdt_core_test_lib valkey_module_api GTest::gtest_main)
  gemini_register_test(crdt_rdb_test)
  target_compile_options(crdt_rdb_test PRIVATE -Wall -Wextra -Wpedantic ${CRDT_TEST_SANITIZER_OPTIONS})

  add_custom_target(crdt_test
    COMMAND crdt_hlc_test --gtest_color=yes
    COMMAND crdt_context_test --gtest_color=yes
    COMMAND crdt_object_test --gtest_color=yes
    COMMAND crdt_codec_test --gtest_color=yes
    COMMAND crdt_property_test --gtest_color=yes
    COMMAND crdt_fuzz_test --gtest_color=yes
    COMMAND crdt_rdb_test --gtest_color=yes
    DEPENDS ${CRDT_CORE_TESTS} crdt_rdb_test
  )
endif()
