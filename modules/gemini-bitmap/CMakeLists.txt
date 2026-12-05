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

add_library(redis_bitmap SHARED ${BITMAP_MODULE_SOURCES})

target_include_directories(redis_bitmap PRIVATE
  ${CMAKE_CURRENT_SOURCE_DIR}/src
)

target_link_libraries(redis_bitmap PRIVATE redis_module_api)

target_compile_options(redis_bitmap PRIVATE
  -Wall -Wextra -Wpedantic -fno-exceptions -Wno-c++20-designator
)

set_target_properties(redis_bitmap PROPERTIES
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
  add_executable(bitmap_container_test EXCLUDE_FROM_ALL
    tests/bitmap_container_test.cc
    src/bitmap_container.cc
  )
  target_include_directories(bitmap_container_test PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/src
  )
  target_link_libraries(bitmap_container_test PRIVATE GTest::gtest_main)
  target_compile_definitions(bitmap_container_test PRIVATE REDIS_BITMAP_TESTING)
  target_compile_options(bitmap_container_test PRIVATE -Wall -Wextra -Wpedantic)

  add_executable(roaring_bitmap_test EXCLUDE_FROM_ALL
    tests/roaring_bitmap_test.cc
    ${BITMAP_CORE_SOURCES}
  )
  target_include_directories(roaring_bitmap_test PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/src
  )
  target_link_libraries(roaring_bitmap_test PRIVATE GTest::gtest_main)
  target_compile_definitions(roaring_bitmap_test PRIVATE REDIS_BITMAP_TESTING)
  target_compile_options(roaring_bitmap_test PRIVATE -Wall -Wextra -Wpedantic)

  add_executable(bitmap_ops_test EXCLUDE_FROM_ALL
    tests/bitmap_ops_test.cc
    ${BITMAP_CORE_SOURCES}
  )
  target_include_directories(bitmap_ops_test PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/src
  )
  target_link_libraries(bitmap_ops_test PRIVATE GTest::gtest_main)
  target_compile_definitions(bitmap_ops_test PRIVATE REDIS_BITMAP_TESTING)
  target_compile_options(bitmap_ops_test PRIVATE -Wall -Wextra -Wpedantic)

  add_executable(bitmap_rdb_test EXCLUDE_FROM_ALL
    tests/bitmap_rdb_test.cc
    src/bitmap_type.cc
    ${BITMAP_CORE_SOURCES}
  )
  target_include_directories(bitmap_rdb_test PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/src
    ${CMAKE_SOURCE_DIR}/include
  )
  target_link_libraries(bitmap_rdb_test PRIVATE redis_module_api GTest::gtest_main)
  target_compile_definitions(bitmap_rdb_test PRIVATE REDIS_BITMAP_TESTING)
  target_compile_options(bitmap_rdb_test PRIVATE -Wall -Wextra -Wpedantic -Wno-c++20-designator)

  add_executable(bitmap_fuzz_test EXCLUDE_FROM_ALL
    tests/bitmap_fuzz_test.cc
    ${BITMAP_CORE_SOURCES}
  )
  target_include_directories(bitmap_fuzz_test PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/src
  )
  target_link_libraries(bitmap_fuzz_test PRIVATE GTest::gtest_main)
  target_compile_definitions(bitmap_fuzz_test PRIVATE REDIS_BITMAP_TESTING)
  target_compile_options(bitmap_fuzz_test PRIVATE -Wall -Wextra -Wpedantic)

  add_custom_target(bitmap_test
    COMMAND bitmap_container_test --gtest_color=yes
    COMMAND roaring_bitmap_test --gtest_color=yes
    COMMAND bitmap_ops_test --gtest_color=yes
    COMMAND bitmap_rdb_test --gtest_color=yes
    COMMAND bitmap_fuzz_test --gtest_color=yes
    DEPENDS bitmap_container_test roaring_bitmap_test bitmap_ops_test
            bitmap_rdb_test bitmap_fuzz_test
  )
endif()
