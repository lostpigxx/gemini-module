set(BITMAP_CORE_SOURCES
  src/bitmap_container.cc
  src/roaring32.cc
  src/roaring_bitmap.cc
  src/bitmap_ops.cc
  src/bitmap_codec.cc
)

set(BITMAP_MODULE_SOURCES
  src/gemini_bitmap_module.cc
  src/bitmap_type.cc
  src/bitmap_commands.cc
)

gemini_add_module(
  NAME gemini_bitmap
  SHORT_NAME bitmap
  TEST_LIB_NAME bitmap_test_lib
  CORE_SOURCES ${BITMAP_CORE_SOURCES}
  MODULE_SOURCES ${BITMAP_MODULE_SOURCES}
  EXTRA_EXPORT_SYMBOLS ValkeyModule_OnUnload
  CORE_TESTS
    bitmap_container_test
    roaring_bitmap_test
    bitmap_ops_test
    bitmap_fuzz_test
  RDB_TEST bitmap_rdb_test
  RDB_TEST_SOURCES src/bitmap_type.cc
  BENCH_TARGET bitmap_bench
)

gemini_add_fuzzer(
  NAME bitmap_codec_fuzzer
  CORPUS_DIR tests/fuzz/corpus/bitmap_codec_fuzzer
  SOURCES
    tests/fuzz/bitmap_codec_fuzzer.cc
    ${BITMAP_CORE_SOURCES}
)
