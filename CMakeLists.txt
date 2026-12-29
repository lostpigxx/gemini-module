cmake_minimum_required(VERSION 3.14)
project(gemini_modules VERSION 1.5.2 LANGUAGES CXX)

if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
  message(STATUS "Setting build type to 'Release' as none was specified.")
  set(CMAKE_BUILD_TYPE Release CACHE STRING "Choose the type of build." FORCE)
  set_property(CACHE CMAKE_BUILD_TYPE PROPERTY STRINGS "Debug" "Release" "MinSizeRel" "RelWithDebInfo")
endif()

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_POSITION_INDEPENDENT_CODE ON)

option(ENABLE_ASAN "Build with AddressSanitizer" OFF)
option(ENABLE_UBSAN "Build with UndefinedBehaviorSanitizer" OFF)
option(ENABLE_TSAN "Build with ThreadSanitizer" OFF)
option(ENABLE_FUZZER "Build Clang libFuzzer targets (requires Clang with libFuzzer runtime)" OFF)
if(ENABLE_ASAN AND ENABLE_TSAN)
  message(FATAL_ERROR "ENABLE_ASAN and ENABLE_TSAN cannot be enabled simultaneously")
endif()
if(ENABLE_FUZZER AND ENABLE_TSAN)
  message(FATAL_ERROR "ENABLE_FUZZER and ENABLE_TSAN cannot be enabled simultaneously")
endif()
if(ENABLE_ASAN)
  add_compile_options(-fsanitize=address -fno-omit-frame-pointer -g)
  add_link_options(-fsanitize=address)
endif()
if(ENABLE_UBSAN)
  add_compile_options(-fsanitize=undefined -fno-sanitize-recover=undefined -fno-omit-frame-pointer -g)
  add_link_options(-fsanitize=undefined -fno-sanitize-recover=undefined)
  # Linux Clang with libgcc lacks __muloti4 emitted for __int128 UBSan overflow checks;
  # switch to compiler-rt (keeping libgcc unwind) when needed and supported.
  if(CMAKE_CXX_COMPILER_ID MATCHES "Clang" AND NOT APPLE)
    include(CheckCXXSourceCompiles)
    set(_saved_ubsan_req_flags "${CMAKE_REQUIRED_FLAGS}")
    set(_saved_ubsan_req_link_opts "${CMAKE_REQUIRED_LINK_OPTIONS}")
    set(_ubsan_probe_flags "-fsanitize=undefined -fno-sanitize-recover=undefined")
    set(_ubsan_probe_link "-fsanitize=undefined;-fno-sanitize-recover=undefined")
    if(ENABLE_ASAN)
      string(APPEND _ubsan_probe_flags " -fsanitize=address")
      list(APPEND _ubsan_probe_link "-fsanitize=address")
    endif()
    set(CMAKE_REQUIRED_FLAGS "${CMAKE_REQUIRED_FLAGS} ${_ubsan_probe_flags}")
    list(APPEND CMAKE_REQUIRED_LINK_OPTIONS ${_ubsan_probe_link})
    string(TOUPPER "${CMAKE_BUILD_TYPE}" _ubsan_cfg_upper)
    set(_ubsan_cfg_flags "${CMAKE_CXX_FLAGS_${_ubsan_cfg_upper}}")
    string(MD5 _ubsan_probe_hash
      "${CMAKE_CXX_COMPILER}|${CMAKE_CXX_COMPILER_VERSION}|${CMAKE_BUILD_TYPE}|${CMAKE_CXX_FLAGS}|${_ubsan_cfg_flags}|${CMAKE_EXE_LINKER_FLAGS}|${ENABLE_ASAN}")
    set(_ubsan_default_var "GEMINI_UBSAN_DEFAULT_INT128_LINKS_${_ubsan_probe_hash}")
    set(_ubsan_rtlib_var "GEMINI_UBSAN_COMPILER_RT_INT128_LINKS_${_ubsan_probe_hash}")
    set(_ubsan_probe_src
      "int main() {
         volatile __int128 a = 3;
         volatile __int128 b = 4;
         volatile __int128 c = a * b;
         return static_cast<int>(c);
       }")
    check_cxx_source_compiles("${_ubsan_probe_src}" ${_ubsan_default_var})
    if(NOT ${_ubsan_default_var})
      list(APPEND CMAKE_REQUIRED_LINK_OPTIONS "-rtlib=compiler-rt" "--unwindlib=libgcc")
      check_cxx_source_compiles("${_ubsan_probe_src}" ${_ubsan_rtlib_var})
      if(${_ubsan_rtlib_var})
        add_link_options(-rtlib=compiler-rt --unwindlib=libgcc)
      else()
        message(WARNING
          "ENABLE_UBSAN=ON: Clang failed to link __int128 UBSan overflow helper (__muloti4) with both default runtime and compiler-rt; install libclang-rt-dev")
      endif()
    endif()
    set(CMAKE_REQUIRED_FLAGS "${_saved_ubsan_req_flags}")
    set(CMAKE_REQUIRED_LINK_OPTIONS "${_saved_ubsan_req_link_opts}")
  endif()
endif()
if(ENABLE_TSAN)
  add_compile_options(-fsanitize=thread -fno-omit-frame-pointer -g)
  add_link_options(-fsanitize=thread)
endif()

if(ENABLE_FUZZER)
  if(NOT CMAKE_CXX_COMPILER_ID MATCHES "Clang")
    message(FATAL_ERROR
      "ENABLE_FUZZER=ON requires Clang (LLVM) with libFuzzer support; current compiler is ${CMAKE_CXX_COMPILER_ID}")
  endif()
  include(CheckCXXSourceCompiles)
  set(_saved_fuzzer_req_flags "${CMAKE_REQUIRED_FLAGS}")
  set(_saved_fuzzer_req_link_opts "${CMAKE_REQUIRED_LINK_OPTIONS}")
  set(CMAKE_REQUIRED_FLAGS "${CMAKE_REQUIRED_FLAGS} -fsanitize=fuzzer-no-link")
  list(APPEND CMAKE_REQUIRED_LINK_OPTIONS "-fsanitize=fuzzer")
  string(MD5 _fuzzer_probe_hash "${CMAKE_CXX_COMPILER}|${CMAKE_CXX_COMPILER_VERSION}|${CMAKE_CXX_FLAGS}")
  set(_fuzzer_probe_var "GEMINI_COMPILER_SUPPORTS_LIBFUZZER_${_fuzzer_probe_hash}")
  check_cxx_source_compiles(
    "#include <cstddef>
     #include <cstdint>
     extern \"C\" int LLVMFuzzerTestOneInput(const uint8_t* data, size_t size) {
       (void)data;
       (void)size;
       return 0;
     }"
    ${_fuzzer_probe_var}
  )
  set(CMAKE_REQUIRED_FLAGS "${_saved_fuzzer_req_flags}")
  set(CMAKE_REQUIRED_LINK_OPTIONS "${_saved_fuzzer_req_link_opts}")
  if(NOT ${_fuzzer_probe_var})
    message(FATAL_ERROR
      "ENABLE_FUZZER=ON: Clang compiler (${CMAKE_CXX_COMPILER}) does not support -fsanitize=fuzzer or lacks the libFuzzer runtime library")
  endif()
  message(STATUS "Clang libFuzzer targets enabled (build with: cmake --build <dir> --target gemini_fuzzers)")
endif()

option(ENABLE_STDLIB_HARDENING "Enable C++ standard library bounds/precondition hardening" OFF)
if(ENABLE_STDLIB_HARDENING)
  include(CheckCXXSourceCompiles)
  check_cxx_source_compiles(
    "#include <vector>
     #ifndef __GLIBCXX__
     #error not libstdc++
     #endif
     int main() { return 0; }"
    GEMINI_USES_LIBSTDCXX
  )
  if(GEMINI_USES_LIBSTDCXX)
    add_compile_definitions(_GLIBCXX_ASSERTIONS)
    message(STATUS "Standard library hardening enabled: _GLIBCXX_ASSERTIONS (libstdc++)")
  else()
    check_cxx_source_compiles(
      "#include <vector>
       #ifndef _LIBCPP_VERSION
       #error not libc++
       #endif
       int main() { return 0; }"
      GEMINI_USES_LIBCXX
    )
    if(GEMINI_USES_LIBCXX)
      check_cxx_source_compiles(
        "#include <vector>
         #ifndef _LIBCPP_HARDENING_MODE_FAST
         #error unsupported
         #endif
         int main() { return 0; }"
        GEMINI_LIBCXX_HAS_HARDENING_MODE
      )
      if(GEMINI_LIBCXX_HAS_HARDENING_MODE)
        if(CMAKE_CONFIGURATION_TYPES)
          set(_gemini_hardening_configs ${CMAKE_CONFIGURATION_TYPES})
        elseif(CMAKE_BUILD_TYPE)
          set(_gemini_hardening_configs "${CMAKE_BUILD_TYPE}")
        else()
          set(_gemini_hardening_configs "NOCONFIG")
        endif()
        set(_saved_try_compile_config "${CMAKE_TRY_COMPILE_CONFIGURATION}")
        set(_saved_try_compile_platform_vars "${CMAKE_TRY_COMPILE_PLATFORM_VARIABLES}")
        if(CMAKE_CONFIGURATION_TYPES)
          list(APPEND CMAKE_TRY_COMPILE_PLATFORM_VARIABLES CMAKE_CONFIGURATION_TYPES)
          list(REMOVE_DUPLICATES CMAKE_TRY_COMPILE_PLATFORM_VARIABLES)
        endif()
        foreach(_cfg IN LISTS _gemini_hardening_configs)
          if(_cfg STREQUAL "NOCONFIG")
            set(_cfg_flags "${CMAKE_CXX_FLAGS}")
            unset(CMAKE_TRY_COMPILE_CONFIGURATION)
          else()
            string(TOUPPER "${_cfg}" _cfg_upper)
            set(_cfg_flags "${CMAKE_CXX_FLAGS} ${CMAKE_CXX_FLAGS_${_cfg_upper}}")
            set(CMAKE_TRY_COMPILE_CONFIGURATION "${_cfg}")
          endif()
          string(MD5 _flags_hash "${CMAKE_CXX_COMPILER}|${CMAKE_CXX_COMPILER_VERSION}|${_cfg}|${_cfg_flags}")
          set(_probe_var "GEMINI_LIBCXX_HARDENING_ACTIVE_${_flags_hash}")
          check_cxx_source_compiles(
            "#include <vector>
             #if !defined(_LIBCPP_HARDENING_MODE) || !defined(_LIBCPP_HARDENING_MODE_NONE) || _LIBCPP_HARDENING_MODE == _LIBCPP_HARDENING_MODE_NONE
             #error not already hardened
             #endif
             int main() { return 0; }"
            ${_probe_var}
          )
          if(${_probe_var})
            message(STATUS "Standard library hardening [${_cfg}] preserved: toolchain/flags already enable a libc++ hardening mode")
          else()
            set(_none_probe_var "GEMINI_LIBCXX_HARDENING_EXPLICIT_NONE_${_flags_hash}")
            check_cxx_source_compiles(
              "#ifndef _LIBCPP_HARDENING_MODE
               #error not explicitly set
               #endif
               #include <vector>
               #if !defined(_LIBCPP_HARDENING_MODE_NONE) || _LIBCPP_HARDENING_MODE != _LIBCPP_HARDENING_MODE_NONE
               #error not explicit none
               #endif
               int main() { return 0; }"
              ${_none_probe_var}
            )
            if(${_none_probe_var})
              message(WARNING "Standard library hardening [${_cfg}] disabled by explicit _LIBCPP_HARDENING_MODE=_LIBCPP_HARDENING_MODE_NONE; not adding FAST despite ENABLE_STDLIB_HARDENING=ON")
            else()
              if(CMAKE_CONFIGURATION_TYPES)
                add_compile_definitions($<$<CONFIG:${_cfg}>:_LIBCPP_HARDENING_MODE=_LIBCPP_HARDENING_MODE_FAST>)
              else()
                add_compile_definitions(_LIBCPP_HARDENING_MODE=_LIBCPP_HARDENING_MODE_FAST)
              endif()
              message(STATUS "Standard library hardening [${_cfg}] enabled: _LIBCPP_HARDENING_MODE=_LIBCPP_HARDENING_MODE_FAST (libc++)")
            endif()
          endif()
        endforeach()
        if(_saved_try_compile_config)
          set(CMAKE_TRY_COMPILE_CONFIGURATION "${_saved_try_compile_config}")
        else()
          unset(CMAKE_TRY_COMPILE_CONFIGURATION)
        endif()
        if(_saved_try_compile_platform_vars)
          set(CMAKE_TRY_COMPILE_PLATFORM_VARIABLES "${_saved_try_compile_platform_vars}")
        else()
          unset(CMAKE_TRY_COMPILE_PLATFORM_VARIABLES)
        endif()
      else()
        set(_saved_cmake_required_definitions "${CMAKE_REQUIRED_DEFINITIONS}")
        set(CMAKE_REQUIRED_DEFINITIONS "-D_LIBCPP_ENABLE_ASSERTIONS=1")
        check_cxx_source_compiles(
          "#include <vector>
           int main() { return 0; }"
          GEMINI_LIBCXX_SUPPORTS_LEGACY_ASSERTIONS
        )
        set(CMAKE_REQUIRED_DEFINITIONS "${_saved_cmake_required_definitions}")
        if(GEMINI_LIBCXX_SUPPORTS_LEGACY_ASSERTIONS)
          add_compile_definitions(_LIBCPP_ENABLE_ASSERTIONS=1)
          message(STATUS "Standard library hardening enabled: _LIBCPP_ENABLE_ASSERTIONS=1 (legacy libc++)")
        else()
          message(WARNING "ENABLE_STDLIB_HARDENING=ON: libc++ hardening mode is not supported by this toolchain")
        endif()
      endif()
    else()
      message(WARNING "ENABLE_STDLIB_HARDENING=ON: unrecognized C++ standard library; no hardening macro added")
    endif()
  endif()
endif()

set(GEMINI_MODULE_GIT_SHA "" CACHE STRING "Git commit SHA embedded into module INFO (auto-detected if empty)")
if(GEMINI_MODULE_GIT_SHA STREQUAL "")
  find_package(Git QUIET)
  if(GIT_FOUND AND EXISTS "${CMAKE_SOURCE_DIR}/.git")
    execute_process(
      COMMAND "${GIT_EXECUTABLE}" rev-parse --verify HEAD
      WORKING_DIRECTORY "${CMAKE_SOURCE_DIR}"
      OUTPUT_VARIABLE _gemini_git_sha
      OUTPUT_STRIP_TRAILING_WHITESPACE
      ERROR_QUIET
    )
  endif()
  if(_gemini_git_sha)
    set(GEMINI_MODULE_GIT_SHA "${_gemini_git_sha}")
    # A commit or checkout changes the HEAD reflog in this worktree, even on a branch.
    execute_process(COMMAND "${GIT_EXECUTABLE}" rev-parse --git-path logs/HEAD
      WORKING_DIRECTORY "${CMAKE_SOURCE_DIR}" OUTPUT_VARIABLE _head_log OUTPUT_STRIP_TRAILING_WHITESPACE)
    # Git may return .git/logs/HEAD. Ninja reruns CMake from the build directory.
    get_filename_component(_head_log "${_head_log}" ABSOLUTE BASE_DIR "${CMAKE_SOURCE_DIR}")
    if(EXISTS "${_head_log}" AND NOT IS_DIRECTORY "${_head_log}")
      set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${_head_log}")
    endif()
  elseif("$ENV{GITHUB_ACTIONS}" STREQUAL "true" AND DEFINED ENV{GITHUB_SHA})
    set(GEMINI_MODULE_GIT_SHA "$ENV{GITHUB_SHA}")
  else()
    set(GEMINI_MODULE_GIT_SHA "unknown")
  endif()
endif()

if(NOT GEMINI_MODULE_GIT_SHA STREQUAL "unknown")
  string(LENGTH "${GEMINI_MODULE_GIT_SHA}" _sha_length)
  if(NOT GEMINI_MODULE_GIT_SHA MATCHES "^[0-9a-f]+$" OR NOT _sha_length EQUAL 40)
    message(FATAL_ERROR "Expected a full Git commit SHA or unknown")
  endif()
endif()

add_library(gemini_common_headers INTERFACE)
target_include_directories(gemini_common_headers INTERFACE
  ${CMAKE_SOURCE_DIR}/include
)

add_library(valkey_module_api INTERFACE)
target_link_libraries(valkey_module_api INTERFACE gemini_common_headers)
target_include_directories(valkey_module_api SYSTEM INTERFACE
  ${CMAKE_SOURCE_DIR}/include/third_party
)

list(APPEND CMAKE_MODULE_PATH "${CMAKE_SOURCE_DIR}/cmake")
include(GeminiVersions)
include(GeminiModule)

enable_testing()
include(GoogleTest)

# Keep module-specific targets available while providing one build-only
# dependency for CTest on all platforms. A missing GTest package leaves
# gemini_tests undefined, so a CI build cannot pass with an empty suite.
function(gemini_register_test target)
  if(NOT TARGET gemini_tests)
    add_custom_target(gemini_tests)
  endif()
  add_dependencies(gemini_tests ${target})
  set(discovery_options)
  if(CMAKE_VERSION VERSION_GREATER_EQUAL 3.18)
    set(discovery_options DISCOVERY_MODE PRE_TEST)
  endif()
  gtest_discover_tests(${target} TEST_PREFIX "${target}." DISCOVERY_TIMEOUT 30 ${discovery_options})
endfunction()

add_subdirectory(modules/gemini-bloom)
add_subdirectory(modules/gemini-json)
add_subdirectory(modules/gemini-search)
add_subdirectory(modules/gemini-bitmap)
add_subdirectory(modules/gemini-timeseries)
add_subdirectory(modules/gemini-graph)
add_subdirectory(modules/gemini-ratelimit)
add_subdirectory(modules/gemini-queue)
add_subdirectory(modules/gemini-crdt)
foreach(_module IN LISTS _gemini_version_modules)
  if(NOT TARGET gemini_${_module} OR NOT EXISTS "${CMAKE_SOURCE_DIR}/modules/gemini-${_module}/CMakeLists.txt")
    message(FATAL_ERROR "Unknown module in ci/module-versions.csv: ${_module}")
  endif()
endforeach()

find_package(GTest QUIET)
if(GTest_FOUND)
  add_executable(gemini_common_test EXCLUDE_FROM_ALL tests/gemini_common_test.cc)
  target_link_libraries(gemini_common_test PRIVATE gemini_common_headers GTest::gtest_main)
  target_compile_definitions(gemini_common_test PRIVATE GEMINI_TESTING GEMINI_ALLOC_BUDGET)
  target_compile_options(gemini_common_test PRIVATE -Wall -Wextra -Wpedantic)
  gemini_register_test(gemini_common_test)
endif()
