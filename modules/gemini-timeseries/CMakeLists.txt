set(TS_CORE_SOURCES
  src/ts_gorilla.cc
  src/ts_chunk.cc
  src/ts_aggregation.cc
  src/ts_compaction.cc
  src/ts_series.cc
  src/ts_label_index.cc
  src/ts_codec.cc
)

set(TS_MODULE_SOURCES
  src/gemini_timeseries_module.cc
  src/ts_type.cc
  src/ts_commands.cc
)

gemini_add_module(
  NAME gemini_timeseries
  SHORT_NAME timeseries
  TEST_LIB_NAME ts_core_test_lib
  CORE_SOURCES ${TS_CORE_SOURCES}
  MODULE_SOURCES ${TS_MODULE_SOURCES}
  CORE_TESTS
    ts_gorilla_test
    ts_series_test
    ts_aggregation_test
    ts_label_index_test
    ts_fuzz_test
  RDB_TEST ts_rdb_test
  RDB_TEST_SOURCES src/ts_type.cc
  BENCH_TARGET ts_bench
)

gemini_add_fuzzer(
  NAME timeseries_codec_fuzzer
  CORPUS_DIR tests/fuzz/corpus/timeseries_codec_fuzzer
  SOURCES
    tests/fuzz/timeseries_codec_fuzzer.cc
    ${TS_CORE_SOURCES}
)
