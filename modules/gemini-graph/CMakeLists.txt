set(GRAPH_CORE_SOURCES
  src/graph_symbol.cc
  src/graph_store.cc
  src/graph_traversal.cc
  src/graph_algo.cc
  src/graph_codec.cc
)

set(GRAPH_MODULE_SOURCES
  src/gemini_graph_module.cc
  src/graph_type.cc
  src/graph_commands.cc
)

gemini_add_module(
  NAME gemini_graph
  SHORT_NAME graph
  CORE_SOURCES ${GRAPH_CORE_SOURCES}
  MODULE_SOURCES ${GRAPH_MODULE_SOURCES}
  CORE_TESTS
    graph_store_test
    graph_traversal_test
    graph_codec_test
    graph_fuzz_test
  RDB_TEST graph_rdb_test
  RDB_TEST_SOURCES src/graph_type.cc
  BENCH_TARGET graph_bench
)

gemini_add_fuzzer(
  NAME graph_codec_fuzzer
  CORPUS_DIR tests/fuzz/corpus/graph_codec_fuzzer
  SOURCES
    tests/fuzz/graph_codec_fuzzer.cc
    ${GRAPH_CORE_SOURCES}
)
