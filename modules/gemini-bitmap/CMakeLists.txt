set(BITMAP_CORE_SOURCES
  src/bitmap_container.cc
  src/roaring32.cc
  src/roaring_bitmap.cc
  src/bitmap_ops.cc
  src/bitmap_codec.cc
)

set(BITMAP_MODULE_SOURCES
  src/redis_bitmap_module.cc
  src/bitmap_type.cc
  src/bitmap_commands.cc
  ${BITMAP_CORE_SOURCES}
)

add_library(gemini_bitmap SHARED ${BITMAP_MODULE_SOURCES})

target_include_directories(gemini_bitmap PRIVATE
  ${CMAKE_CURRENT_SOURCE_DIR}/src
)

target_link_libraries(gemini_bitmap PRIVATE valkey_module_api)

target_compile_options(gemini_bitmap PRIVATE
  -Wall -Wextra -Wpedantic -fno-exceptions
)

set_target_properties(gemini_bitmap PROPERTIES
  PREFIX ""
  SUFFIX ".so"
  LIBRARY_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}
)

add_executable(bitmap_bench EXCLUDE_FROM_ALL
  tests/bitmap_bench.cc
  ${BITMAP_CORE_SOURCES}
)
target_include_directories(bitmap_bench PRIVATE
  ${CMAKE_CURRENT_SOURCE_DIR}/src
)
target_compile_definitions(bitmap_bench PRIVATE REDIS_BITMAP_TESTING)
target_compile_options(bitmap_bench PRIVATE -O2 -Wall -Wextra -Wpedantic)

find_package(GTest QUIET)
if(GTest_FOUND)
  add_library(bitmap_test_lib STATIC EXCLUDE_FROM_ALL
    ${BITMAP_CORE_SOURCES}
    src/bitmap_type.cc
  )
  target_include_directories(bitmap_test_lib PUBLIC
    ${CMAKE_CURRENT_SOURCE_DIR}/src
  )
  target_link_libraries(bitmap_test_lib PUBLIC valkey_module_api)
  target_compile_definitions(bitmap_test_lib PUBLIC REDIS_BITMAP_TESTING)
  target_compile_options(bitmap_test_lib PRIVATE -Wall -Wextra -Wpedantic)

  set(test_binaries bitmap_container_test roaring_bitmap_test bitmap_ops_test bitmap_rdb_test bitmap_fuzz_test)
  foreach(t IN LISTS test_binaries)
    add_executable(${t} EXCLUDE_FROM_ALL tests/${t}.cc)
    target_link_libraries(${t} PRIVATE bitmap_test_lib GTest::gtest_main)
    gemini_register_test(${t})
    target_compile_options(${t} PRIVATE -Wall -Wextra -Wpedantic)
  endforeach()

  add_custom_target(bitmap_test_binaries DEPENDS ${test_binaries})
  add_custom_target(bitmap_test
    COMMAND bitmap_container_test --gtest_color=yes
    COMMAND roaring_bitmap_test --gtest_color=yes
    COMMAND bitmap_ops_test --gtest_color=yes
    COMMAND bitmap_rdb_test --gtest_color=yes
    COMMAND bitmap_fuzz_test --gtest_color=yes
    DEPENDS ${test_binaries}
  )
endif()
