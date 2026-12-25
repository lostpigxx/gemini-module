set(RATELIMIT_CORE_SOURCES
  src/rl_engine.cc
  src/rl_codec.cc
)

set(RATELIMIT_MODULE_SOURCES
  src/gemini_ratelimit_module.cc
  src/rl_type.cc
  src/rl_commands.cc
)

gemini_add_module(
  NAME gemini_ratelimit
  SHORT_NAME ratelimit
  CORE_SOURCES ${RATELIMIT_CORE_SOURCES}
  MODULE_SOURCES ${RATELIMIT_MODULE_SOURCES}
  CORE_TESTS
    rl_engine_test
    rl_codec_test
    rl_fuzz_test
  RDB_TEST rl_rdb_test
  RDB_TEST_SOURCES src/rl_type.cc
  BENCH_TARGET rl_bench
)

gemini_add_fuzzer(
  NAME ratelimit_codec_fuzzer
  CORPUS_DIR tests/fuzz/corpus/ratelimit_codec_fuzzer
  SOURCES
    tests/fuzz/ratelimit_codec_fuzzer.cc
    ${RATELIMIT_CORE_SOURCES}
)
