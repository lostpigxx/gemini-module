#!/usr/bin/env bash
# Build all 9 modules' Clang libFuzzer targets under ASan + UBSan + Stdlib Hardening (Linux),
# run deterministic corpus regression (-runs=0) across all 11 fuzzers, and optionally
# execute a bounded coverage-guided smoke fuzzing pass in isolated temporary directories.
#
# Usage:
#   bash ci/run_fuzzers.sh                    # build + corpus regression + 5s smoke fuzz/target
#   FUZZ_TIME_SEC=0 bash ci/run_fuzzers.sh    # build + deterministic corpus regression only
#   FUZZ_TIME_SEC=30 bash ci/run_fuzzers.sh   # longer coverage-guided run
set -euo pipefail

ROOT_DIR="$(cd "$(dirname "$0")/.." && pwd)"
cd "$ROOT_DIR"

BUILD_DIR="${FUZZ_BUILD_DIR:-build_fuzz}"
CLANG_CXX="${CLANG_CXX:-$(command -v clang++ || true)}"
FUZZ_TIME_SEC="${FUZZ_TIME_SEC:-5}"
FUZZ_INPUT_TIMEOUT_SEC="${FUZZ_INPUT_TIMEOUT_SEC:-15}"
FUZZ_MAX_LEN="${FUZZ_MAX_LEN:-4096}"
NPROC="$(nproc)"
MAX_JOBS="${MAX_PARALLEL_JOBS:-$(( NPROC > 6 ? 6 : NPROC ))}"

if [ -z "$CLANG_CXX" ]; then
  echo "FAIL: clang++ is required for ENABLE_FUZZER=ON" >&2
  exit 1
fi
if ! [[ "$FUZZ_TIME_SEC" =~ ^[0-9]+$ ]]; then
  echo "FAIL: FUZZ_TIME_SEC must be a non-negative integer, got '$FUZZ_TIME_SEC'" >&2
  exit 1
fi
if ! [[ "$FUZZ_INPUT_TIMEOUT_SEC" =~ ^[1-9][0-9]*$ ]]; then
  echo "FAIL: FUZZ_INPUT_TIMEOUT_SEC must be a positive integer, got '$FUZZ_INPUT_TIMEOUT_SEC'" >&2
  exit 1
fi

# All 11 libFuzzer targets spanning all 9 modules (module_dir:target_name).
FUZZ_TARGETS=(
  "modules/gemini-bloom:bloom_codec_fuzzer"
  "modules/gemini-json:json_parse_fuzzer"
  "modules/gemini-json:json_path_fuzzer"
  "modules/gemini-search:search_query_fuzzer"
  "modules/gemini-search:search_codec_fuzzer"
  "modules/gemini-bitmap:bitmap_codec_fuzzer"
  "modules/gemini-timeseries:timeseries_codec_fuzzer"
  "modules/gemini-graph:graph_codec_fuzzer"
  "modules/gemini-ratelimit:ratelimit_codec_fuzzer"
  "modules/gemini-queue:queue_codec_fuzzer"
  "modules/gemini-crdt:crdt_codec_fuzzer"
)

# 1. Verify every target has a non-empty committed seed corpus directory.
for entry in "${FUZZ_TARGETS[@]}"; do
  mod_dir="${entry%%:*}"
  target="${entry##*:}"
  corpus_dir="${mod_dir}/tests/fuzz/corpus/${target}"
  if [ ! -d "$corpus_dir" ]; then
    echo "FAIL: missing corpus directory: $corpus_dir" >&2
    exit 1
  fi
  seed_count="$(find "$corpus_dir" -maxdepth 1 -type f | wc -l | tr -d ' ')"
  if [ "$seed_count" -eq 0 ]; then
    echo "FAIL: empty corpus directory: $corpus_dir" >&2
    exit 1
  fi
done

# 2. Configure and build all libFuzzer targets with ASan + UBSan + Stdlib Hardening.
CMAKE_ARGS=(
  -S "$ROOT_DIR"
  -B "$BUILD_DIR"
  -DCMAKE_BUILD_TYPE=Release
  -DCMAKE_CXX_COMPILER="$CLANG_CXX"
  -DENABLE_FUZZER=ON
  -DENABLE_ASAN=ON
  -DENABLE_UBSAN=ON
  -DENABLE_STDLIB_HARDENING=ON
  "-DCMAKE_CXX_FLAGS_RELEASE=-O1 -DNDEBUG"
)
if command -v ninja >/dev/null 2>&1; then
  if [ ! -f "$BUILD_DIR/CMakeCache.txt" ] || grep -q '^CMAKE_GENERATOR:INTERNAL=Ninja$' "$BUILD_DIR/CMakeCache.txt" 2>/dev/null; then
    CMAKE_ARGS+=(-G Ninja)
  fi
fi
if command -v ccache >/dev/null 2>&1; then
  CMAKE_ARGS+=(-DCMAKE_CXX_COMPILER_LAUNCHER=ccache)
fi

echo "=== Configuring Clang libFuzzer build ($BUILD_DIR) ==="
cmake "${CMAKE_ARGS[@]}"
echo "=== Building gemini_fuzzers (${#FUZZ_TARGETS[@]} targets across all 9 modules) ==="
cmake --build "$BUILD_DIR" --target gemini_fuzzers -j"$NPROC"

export ASAN_OPTIONS="${ASAN_OPTIONS:-detect_leaks=1:abort_on_error=1:symbolize=1}"
export UBSAN_OPTIONS="${UBSAN_OPTIONS:-print_stacktrace=1:halt_on_error=1}"

# 3. Deterministic corpus regression via CTest (-runs=0 on every committed corpus).
echo "=== Running deterministic corpus regression across all ${#FUZZ_TARGETS[@]} fuzzers ==="
ctest --test-dir "$BUILD_DIR" --output-on-failure --no-tests=error -j"$MAX_JOBS" -R '_corpus$'

# 4. Bounded coverage-guided smoke fuzzing in temporary scratch copies of each corpus.
if [ "$FUZZ_TIME_SEC" -gt 0 ]; then
  TMP_WORK="$(mktemp -d /tmp/gemini_fuzz_smoke.XXXXXX)"
  PIDS=()
  NAMES=()
  LOGS=()
  FAIL=0
  CANCELLED=0

  cleanup_work() {
    local pid
    for pid in "${PIDS[@]}"; do
      if kill -0 "$pid" 2>/dev/null; then
        kill -TERM "$pid" 2>/dev/null || true
      fi
    done
    wait 2>/dev/null || true
    if [ "$CANCELLED" -ne 0 ] || [ "$FAIL" -eq 0 ]; then
      rm -rf "$TMP_WORK"
    else
      echo "Fuzzer crash artifacts & logs retained in $TMP_WORK" >&2
    fi
  }
  trap cleanup_work EXIT
  trap 'CANCELLED=1; exit 130' INT
  trap 'CANCELLED=1; exit 143' TERM

  echo "=== Running bounded libFuzzer smoke pass (${FUZZ_TIME_SEC}s/target, timeout=${FUZZ_INPUT_TIMEOUT_SEC}s, max_len=${FUZZ_MAX_LEN}, jobs=${MAX_JOBS}) ==="

  wait_slot() {
    while [ "$(jobs -pr | wc -l | tr -d ' ')" -ge "$MAX_JOBS" ]; do
      sleep 0.1
    done
  }

  for entry in "${FUZZ_TARGETS[@]}"; do
    mod_dir="${entry%%:*}"
    target="${entry##*:}"
    bin="${BUILD_DIR}/${mod_dir}/${target}"
    corpus_dir="${mod_dir}/tests/fuzz/corpus/${target}"
    work_dir="${TMP_WORK}/${target}"
    artifact_dir="${TMP_WORK}/artifacts_${target}"
    log_file="${TMP_WORK}/${target}.log"
    mkdir -p "$work_dir" "$artifact_dir"
    cp -a "${corpus_dir}/." "$work_dir/"

    if [ ! -x "$bin" ]; then
      echo "FAIL: expected fuzzer binary not found: $bin" >&2
      FAIL=1
      exit 1
    fi

    wait_slot
    "$bin" \
      -max_total_time="$FUZZ_TIME_SEC" \
      -timeout="$FUZZ_INPUT_TIMEOUT_SEC" \
      -max_len="$FUZZ_MAX_LEN" \
      -rss_limit_mb=2048 \
      -artifact_prefix="${artifact_dir}/" \
      "$work_dir" >"$log_file" 2>&1 &
    PIDS+=($!)
    NAMES+=("$target")
    LOGS+=("$log_file")
  done

  for idx in "${!PIDS[@]}"; do
    name="${NAMES[$idx]}"
    log="${LOGS[$idx]}"
    if wait "${PIDS[$idx]}"; then
      summary="$(grep -E '^Done [0-9]+ runs' "$log" | tail -n 1 || true)"
      printf '  [PASS] %-26s %s\n' "$name" "$summary"
    else
      FAIL=1
      printf '  [FAIL] %s\n' "$name" >&2
      tail -n 80 "$log" >&2 || true
    fi
  done

  if [ "$FAIL" -ne 0 ]; then
    echo "FAIL: one or more libFuzzer targets failed during smoke fuzzing" >&2
    exit 1
  fi
fi

echo "PASS: all ${#FUZZ_TARGETS[@]} libFuzzer targets passed corpus regression and smoke checks."
