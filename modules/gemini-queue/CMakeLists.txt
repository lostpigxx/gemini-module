set(QUEUE_CORE_SOURCES
  src/q_engine.cc
  src/q_codec.cc
)

set(QUEUE_MODULE_SOURCES
  src/gemini_queue_module.cc
  src/q_type.cc
  src/q_timer.cc
  src/q_commands.cc
)

gemini_add_module(
  NAME gemini_queue
  SHORT_NAME queue
  CORE_SOURCES ${QUEUE_CORE_SOURCES}
  MODULE_SOURCES ${QUEUE_MODULE_SOURCES}
  EXTRA_EXPORT_SYMBOLS ValkeyModule_OnUnload
  CORE_TESTS
    q_engine_test
    q_codec_test
    q_fuzz_test
  RDB_TEST q_rdb_test
  RDB_TEST_SOURCES src/q_type.cc
  BENCH_TARGET q_bench
)
