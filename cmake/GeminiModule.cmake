# Shared CMake helper for building a Gemini Valkey module, its unit-test library,
# isolated RDB test target, GTest executables, and benchmark binary with uniform flags.

function(gemini_add_module)
  set(options
    TEST_LIB_LINKS_VALKEY_API
    BENCH_LINKS_VALKEY_API
  )
  set(one_value_args
    NAME
    SHORT_NAME
    TEST_LIB_NAME
    RDB_TEST
    BENCH_TARGET
    BENCH_OPT_LEVEL
  )
  set(multi_value_args
    MODULE_SOURCES
    CORE_SOURCES
    TEST_LIB_EXTRA_SOURCES
    CORE_TESTS
    RDB_TEST_SOURCES
    BENCH_SOURCES
    EXTRA_LINK_LIBRARIES
    MODULE_COMPILE_DEFINITIONS
    TEST_COMPILE_DEFINITIONS
    EXTRA_MODULE_COMPILE_OPTIONS
    EXTRA_TEST_COMPILE_OPTIONS
    EXTRA_BENCH_COMPILE_OPTIONS
    EXTRA_TEST_INCLUDE_DIRS
    EXTRA_EXPORT_SYMBOLS
  )
  cmake_parse_arguments(ARG "${options}" "${one_value_args}" "${multi_value_args}" ${ARGN})

  if(NOT ARG_NAME)
    message(FATAL_ERROR "gemini_add_module: NAME is required")
  endif()
  if(NOT ARG_SHORT_NAME)
    message(FATAL_ERROR "gemini_add_module(${ARG_NAME}): SHORT_NAME is required")
  endif()

  set(_base_warnings -Wall -Wextra -Wpedantic)

  # 1. Shared module library (<NAME>.so)
  add_library(${ARG_NAME} SHARED
    ${ARG_MODULE_SOURCES}
    ${ARG_CORE_SOURCES}
  )
  gemini_configure_version(${ARG_NAME} ${ARG_SHORT_NAME})
  target_include_directories(${ARG_NAME} PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/src
  )
  target_link_libraries(${ARG_NAME} PRIVATE
    valkey_module_api
    ${ARG_EXTRA_LINK_LIBRARIES}
  )
  if(ARG_MODULE_COMPILE_DEFINITIONS)
    target_compile_definitions(${ARG_NAME} PRIVATE ${ARG_MODULE_COMPILE_DEFINITIONS})
  endif()
  target_compile_options(${ARG_NAME} PRIVATE
    ${_base_warnings}
    -fno-exceptions
    -fvisibility=hidden
    -fvisibility-inlines-hidden
    ${ARG_EXTRA_MODULE_COMPILE_OPTIONS}
  )
  set_target_properties(${ARG_NAME} PROPERTIES
    PREFIX ""
    SUFFIX ".so"
    LIBRARY_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}
  )

  # Enforce a strict dynamic symbol export whitelist on every .so so loading all 9
  # modules into one valkey-server cannot collide on internal C++ or ValkeyModule_* symbols.
  set(_export_symbols ValkeyModule_OnLoad ${ARG_EXTRA_EXPORT_SYMBOLS})
  if(APPLE)
    set(_export_file "${CMAKE_CURRENT_BINARY_DIR}/${ARG_NAME}.exports")
    set(_export_content "")
    foreach(_sym IN LISTS _export_symbols)
      string(APPEND _export_content "_${_sym}\n")
    endforeach()
    file(GENERATE OUTPUT "${_export_file}" CONTENT "${_export_content}")
    target_link_options(${ARG_NAME} PRIVATE "-Wl,-exported_symbols_list,${_export_file}")
    set_property(TARGET ${ARG_NAME} APPEND PROPERTY LINK_DEPENDS "${_export_file}")
  elseif(UNIX)
    set(_export_file "${CMAKE_CURRENT_BINARY_DIR}/${ARG_NAME}.map")
    set(_export_content "{\n  global:\n")
    foreach(_sym IN LISTS _export_symbols)
      string(APPEND _export_content "    ${_sym};\n")
    endforeach()
    string(APPEND _export_content "  local:\n    *;\n};\n")
    file(GENERATE OUTPUT "${_export_file}" CONTENT "${_export_content}")
    target_link_options(${ARG_NAME} PRIVATE "-Wl,--version-script=${_export_file}")
    set_property(TARGET ${ARG_NAME} APPEND PROPERTY LINK_DEPENDS "${_export_file}")
  endif()

  # 2. Optional benchmark executable
  if(ARG_BENCH_TARGET)
    if(ARG_BENCH_SOURCES)
      set(_bench_sources ${ARG_BENCH_SOURCES})
    else()
      set(_bench_sources tests/${ARG_BENCH_TARGET}.cc ${ARG_CORE_SOURCES})
    endif()
    if(ARG_BENCH_OPT_LEVEL)
      set(_bench_opt ${ARG_BENCH_OPT_LEVEL})
    else()
      set(_bench_opt -O2)
    endif()

    add_executable(${ARG_BENCH_TARGET} EXCLUDE_FROM_ALL ${_bench_sources})
    target_include_directories(${ARG_BENCH_TARGET} PRIVATE
      ${CMAKE_CURRENT_SOURCE_DIR}/src
      ${ARG_EXTRA_TEST_INCLUDE_DIRS}
    )
    if(ARG_BENCH_LINKS_VALKEY_API)
      target_link_libraries(${ARG_BENCH_TARGET} PRIVATE valkey_module_api)
    else()
      target_link_libraries(${ARG_BENCH_TARGET} PRIVATE gemini_common_headers)
    endif()
    target_compile_definitions(${ARG_BENCH_TARGET} PRIVATE GEMINI_TESTING)
    target_compile_options(${ARG_BENCH_TARGET} PRIVATE
      ${_bench_opt}
      ${_base_warnings}
      -fno-exceptions
      ${ARG_EXTRA_BENCH_COMPILE_OPTIONS}
    )
  endif()

  # 3. Unit tests (GTest)
  find_package(GTest QUIET)
  if(GTest_FOUND AND (ARG_CORE_TESTS OR ARG_RDB_TEST))
    if(ARG_TEST_LIB_NAME)
      set(_test_lib ${ARG_TEST_LIB_NAME})
    else()
      set(_test_lib ${ARG_SHORT_NAME}_core_test_lib)
    endif()

    add_library(${_test_lib} STATIC EXCLUDE_FROM_ALL
      ${ARG_CORE_SOURCES}
      ${ARG_TEST_LIB_EXTRA_SOURCES}
    )
    target_include_directories(${_test_lib} PUBLIC
      ${CMAKE_CURRENT_SOURCE_DIR}/src
      ${ARG_EXTRA_TEST_INCLUDE_DIRS}
    )
    if(ARG_TEST_LIB_LINKS_VALKEY_API)
      target_link_libraries(${_test_lib} PUBLIC
        valkey_module_api
        ${ARG_EXTRA_LINK_LIBRARIES}
      )
    else()
      target_link_libraries(${_test_lib} PUBLIC
        gemini_common_headers
        ${ARG_EXTRA_LINK_LIBRARIES}
      )
    endif()
    target_compile_definitions(${_test_lib} PUBLIC
      GEMINI_TESTING
      ${ARG_TEST_COMPILE_DEFINITIONS}
    )
    # Match the module's -fno-exceptions ABI and STL container behavior.
    target_compile_options(${_test_lib} PRIVATE
      ${_base_warnings}
      -fno-exceptions
      ${ARG_EXTRA_TEST_COMPILE_OPTIONS}
    )

    set(_all_tests "")
    set(_run_commands "")

    foreach(_t IN LISTS ARG_CORE_TESTS)
      add_executable(${_t} EXCLUDE_FROM_ALL tests/${_t}.cc)
      target_link_libraries(${_t} PRIVATE ${_test_lib} GTest::gtest_main)
      gemini_register_test(${_t})
      target_compile_options(${_t} PRIVATE
        ${_base_warnings}
        ${ARG_EXTRA_TEST_COMPILE_OPTIONS}
      )
      list(APPEND _all_tests ${_t})
      list(APPEND _run_commands COMMAND ${_t} --gtest_color=yes)
    endforeach()

    # Scope *_type.cc and valkey_module_api strictly to the RDB test (cross-platform GNU ld hygiene).
    if(ARG_RDB_TEST)
      add_executable(${ARG_RDB_TEST} EXCLUDE_FROM_ALL
        tests/${ARG_RDB_TEST}.cc
        ${ARG_RDB_TEST_SOURCES}
      )
      target_link_libraries(${ARG_RDB_TEST} PRIVATE
        ${_test_lib}
        valkey_module_api
        GTest::gtest_main
      )
      gemini_register_test(${ARG_RDB_TEST})
      target_compile_options(${ARG_RDB_TEST} PRIVATE
        ${_base_warnings}
        ${ARG_EXTRA_TEST_COMPILE_OPTIONS}
      )
      list(APPEND _all_tests ${ARG_RDB_TEST})
      list(APPEND _run_commands COMMAND ${ARG_RDB_TEST} --gtest_color=yes)
    endif()

    add_custom_target(${ARG_SHORT_NAME}_test_binaries DEPENDS ${_all_tests})
    add_custom_target(${ARG_SHORT_NAME}_test
      ${_run_commands}
      DEPENDS ${_all_tests}
    )
  endif()
endfunction()

# Register a Clang libFuzzer target when ENABLE_FUZZER=ON.
# Compiles the harness and core parser sources directly with -fsanitize=fuzzer so
# coverage instrumentation covers all parser/decoder branches without affecting .so
# or GTest targets.
function(gemini_add_fuzzer)
  if(NOT ENABLE_FUZZER)
    return()
  endif()

  set(one_value_args NAME CORPUS_DIR)
  set(multi_value_args SOURCES EXTRA_COMPILE_DEFINITIONS EXTRA_COMPILE_OPTIONS EXTRA_LINK_LIBRARIES EXTRA_INCLUDE_DIRS)
  cmake_parse_arguments(ARG "" "${one_value_args}" "${multi_value_args}" ${ARGN})

  if(NOT ARG_NAME)
    message(FATAL_ERROR "gemini_add_fuzzer: NAME is required")
  endif()
  if(NOT ARG_SOURCES)
    message(FATAL_ERROR "gemini_add_fuzzer(${ARG_NAME}): SOURCES is required")
  endif()

  add_executable(${ARG_NAME} EXCLUDE_FROM_ALL ${ARG_SOURCES})
  target_include_directories(${ARG_NAME} PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/src
    ${ARG_EXTRA_INCLUDE_DIRS}
  )
  target_link_libraries(${ARG_NAME} PRIVATE
    gemini_common_headers
    ${ARG_EXTRA_LINK_LIBRARIES}
  )
  target_compile_definitions(${ARG_NAME} PRIVATE
    GEMINI_TESTING
    ${ARG_EXTRA_COMPILE_DEFINITIONS}
  )
  target_compile_options(${ARG_NAME} PRIVATE
    -Wall -Wextra -Wpedantic
    -fno-exceptions
    -fno-omit-frame-pointer
    -g
    -fsanitize=fuzzer-no-link
    ${ARG_EXTRA_COMPILE_OPTIONS}
  )
  target_link_options(${ARG_NAME} PRIVATE -fsanitize=fuzzer)

  if(NOT TARGET gemini_fuzzers)
    add_custom_target(gemini_fuzzers)
  endif()
  add_dependencies(gemini_fuzzers ${ARG_NAME})

  if(ARG_CORPUS_DIR)
    set(_corpus_path "${CMAKE_CURRENT_SOURCE_DIR}/${ARG_CORPUS_DIR}")
    add_test(
      NAME ${ARG_NAME}_corpus
      COMMAND $<TARGET_FILE:${ARG_NAME}> -runs=0 "${_corpus_path}"
    )
  endif()
endfunction()
