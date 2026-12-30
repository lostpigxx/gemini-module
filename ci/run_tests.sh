#!/usr/bin/env bash
set -uo pipefail

BUILD_DIR="${BUILD_DIR:-build}"
CI_MODE="${CI_MODE:-all}"  # all | gtest | smoke | integration | soak | integration-and-soak
NPROC=$(command -v nproc >/dev/null 2>&1 && nproc || sysctl -n hw.ncpu)
# Cap concurrent test jobs to avoid CPU/IO starvation and port races on 2-4 core CI VMs.
MAX_PARALLEL_JOBS="${MAX_PARALLEL_JOBS:-$(( NPROC > 6 ? 6 : NPROC ))}"
if ! [[ "$MAX_PARALLEL_JOBS" =~ ^[1-9][0-9]*$ ]]; then
  echo "MAX_PARALLEL_JOBS must be a positive integer" >&2
  exit 1
fi
FAIL=0
START_TS=$(date +%s)
JOB_TIMEOUT_SEC=${JOB_TIMEOUT_SEC:-720}
if ! [[ "$JOB_TIMEOUT_SEC" =~ ^[1-9][0-9]*$ ]]; then
  echo "JOB_TIMEOUT_SEC must be a positive integer" >&2
  exit 1
fi
TIMEOUT_BIN=$(command -v timeout || command -v gtimeout) || {
  echo "GNU timeout is required (macOS: brew install coreutils)" >&2
  exit 1
}
LOG_DIR=$(mktemp -d /tmp/gemini_ci_logs.XXXXXX) || exit 1
cleanup_logs() {
  if [ "$?" -eq 0 ]; then
    rm -rf "$LOG_DIR"
  else
    echo "CI logs retained in $LOG_DIR" >&2
  fi
}
trap cleanup_logs EXIT

green()  { printf '\033[32m%s\033[0m\n' "$*"; }
red()    { printf '\033[31m%s\033[0m\n' "$*"; }
header() { printf '\n\033[1;36m========== %s ==========\033[0m\n' "$*"; }

HAS_NINJA=0
if command -v ninja >/dev/null 2>&1; then HAS_NINJA=1; fi
HAS_CCACHE=0
if command -v ccache >/dev/null 2>&1; then HAS_CCACHE=1; fi

cmake_configure() {
  local dir="$1"
  shift
  local args=(-B "$dir")
  if [ "$HAS_NINJA" -eq 1 ]; then
    # Only pass -G Ninja if the build directory is fresh or already uses Ninja.
    if [ ! -f "$dir/CMakeCache.txt" ] || grep -q '^CMAKE_GENERATOR:INTERNAL=Ninja$' "$dir/CMakeCache.txt" 2>/dev/null; then
      args+=(-G Ninja)
    fi
  fi
  if [ "$HAS_CCACHE" -eq 1 ]; then
    args+=(-DCMAKE_CXX_COMPILER_LAUNCHER=ccache)
  fi
  cmake "${args[@]}" "$@"
}

SERVER_BIN="${VALKEY_SERVER_BIN:-${REDIS_SERVER_BIN:-valkey-server}}"
if [[ "$SERVER_BIN" == */* ]]; then
  export PATH="$(dirname "$SERVER_BIN"):$PATH"
fi
export VALKEY_SERVER_BIN="$SERVER_BIN"
export REDIS_SERVER_BIN="$SERVER_BIN"
export REDIS_SERVER="$SERVER_BIN"
if command -v "$SERVER_BIN" >/dev/null 2>&1; then
  SERVER_VER=$("$SERVER_BIN" --version)
else
  SERVER_VER="(no valkey-server; gtest-only)"
fi
header "Server: $SERVER_VER (mode=$CI_MODE, nproc=$NPROC, max_jobs=$MAX_PARALLEL_JOBS, ninja=$HAS_NINJA, ccache=$HAS_CCACHE)"

# Parallel job runner helpers
PIDS=()
JOB_NAMES=()
JOB_LOGS=()

cancel_jobs() {
  trap - INT TERM
  local pid
  for pid in $(jobs -pr); do
    kill -TERM "$pid" 2>/dev/null || true
  done
  wait
  exit 143
}
trap cancel_jobs INT TERM

wait_for_slot() {
  while [ "$(jobs -pr | wc -l | tr -d ' ')" -ge "$MAX_PARALLEL_JOBS" ]; do
    sleep 0.1
  done
}

launch_job() {
  local name="$1"
  shift
  wait_for_slot
  local safe_name
  safe_name=$(printf '%s' "$name" | tr ' /():' '_____')
  local log_file="$LOG_DIR/${safe_name}.log"
  local t0
  t0=$(date +%s)
  (
    if [[ $OSTYPE == linux* && $name != GTest:* ]]; then
      set -- python3 ci/run_isolated.py "$@"
    fi
    "$TIMEOUT_BIN" --kill-after=10s "${JOB_TIMEOUT_SEC}s" "$@" >"$log_file" 2>&1 &
    timer=$!
    trap 'kill -TERM "$timer" 2>/dev/null; wait "$timer"; exit 143' TERM INT
    wait "$timer"
    rc=$?
    trap - TERM INT
    if [ "$rc" -eq 124 ]; then
      echo "Timed out after ${JOB_TIMEOUT_SEC}s: $name" >>"$log_file"
    fi
    t1=$(date +%s)
    elapsed=$((t1 - t0))
    if [ "$rc" -eq 0 ]; then
      if [[ $name == GTest:* ]]; then
        grep -E '^CTest: |tests passed|^Total Test time' "$log_file" || true
      elif [[ $name == "SDK Compat:"* ]]; then
        grep -E '^GeminiJSON RESP|^\|( Command |---| JSON\.)|^  PASS: .*gemini-json ' "$log_file" || true
      elif [[ $name == Chaos:* || $name == *PSYNC ]]; then
        grep -E 'JSON \(keys|Live migrated|^PSYNC |Seed replicated|TAKEOVER local|Verified post-election' \
          "$log_file" || true
      fi
      printf '\033[32m  [PASS %3ds]\033[0m %s\n' "$elapsed" "$name"
    else
      printf '\033[31m  [FAIL %3ds]\033[0m %s\n' "$elapsed" "$name"
    fi
    exit "$rc"
  ) &
  PIDS+=($!)
  JOB_NAMES+=("$name")
  JOB_LOGS+=("$log_file")
}

wait_all_jobs() {
  local idx
  for idx in "${!PIDS[@]}"; do
    if ! wait "${PIDS[$idx]}"; then
      FAIL=1
      red "--- Failure log: ${JOB_NAMES[$idx]} ---"
      cat "${JOB_LOGS[$idx]}" || true
      red "--- End log: ${JOB_NAMES[$idx]} ---"
    fi
  done
  PIDS=()
  JOB_NAMES=()
  JOB_LOGS=()
}

RUN_GTEST=0
RUN_SMOKE=0
RUN_INTEGRATION=0
RUN_SOAK=0
case "$CI_MODE" in
  all)                  RUN_GTEST=1; RUN_INTEGRATION=1; RUN_SOAK=1 ;;
  gtest)                RUN_GTEST=1 ;;
  smoke)                RUN_SMOKE=1 ;;
  integration)          RUN_INTEGRATION=1 ;;
  soak)                 RUN_SOAK=1 ;;
  integration-and-soak) RUN_INTEGRATION=1; RUN_SOAK=1 ;;
  *) red "FAIL: unknown CI_MODE='$CI_MODE' (expected all|gtest|smoke|integration|soak|integration-and-soak)"; exit 1 ;;
esac

if [[ $RUN_GTEST == 1 && ${SKIP_BUILD:-0} == 1 ]]; then
  red "SKIP_BUILD=1 would omit GTest. Choose a runtime CI_MODE for prebuilt modules."
  exit 1
fi
if [[ $RUN_SMOKE == 1 || $RUN_INTEGRATION == 1 || $RUN_SOAK == 1 ]]; then
  export PYTHONUNBUFFERED=1
  python3 -c 'import sys; sys.exit(0 if __debug__ else "Python assertions disabled")' || exit 1
  python3 ci/valkey_runtime.py "$SERVER_VER" || exit 1
  if [[ -n ${EXPECTED_SERVER:-} && "$SERVER_VER" != "$EXPECTED_SERVER"* ]]; then
    red "Expected $EXPECTED_SERVER, got $SERVER_VER"
    exit 1
  fi
  if [[ $RUN_INTEGRATION == 1 ]] && ! command -v openssl >/dev/null; then
    red "Missing openssl for Cluster mTLS tests"
    exit 1
  fi
  if [[ ${REQUIRE_REDISBLOOM:-0} == 1 && ! -s /opt/redisbloom.so ]]; then
    red "Missing required RedisBloom reference module"
    exit 1
  fi
fi

# ── Stage 1: Build .so modules & run Normal + ASan + TSan GTest ─────
if [ "${SKIP_BUILD:-0}" != "1" ]; then
  HARDENING_ARGS=()
  if [ "$RUN_GTEST" -eq 1 ]; then
    HARDENING_ARGS=(-DENABLE_STDLIB_HARDENING=ON)
  fi
  if [[ $RUN_SMOKE == 1 || $RUN_INTEGRATION == 1 || $RUN_SOAK == 1 ]]; then
    header "Stage 1: Build modules (-j$NPROC)"
    cmake_configure "$BUILD_DIR" "${HARDENING_ARGS[@]}" >/dev/null && \
      cmake --build "$BUILD_DIR" --target gemini_bloom gemini_json gemini_search gemini_bitmap gemini_timeseries gemini_graph gemini_ratelimit gemini_queue gemini_crdt -j"$NPROC" && \
      bash ci/check_so_exports.sh "$BUILD_DIR" || \
      { red "FAIL: module build or symbol export check"; exit 1; }
  elif [ "$RUN_GTEST" -eq 1 ]; then
    header "Stage 1: Configure & run GTest (Normal + ASan + TSan + Stdlib Hardening)"
    cmake_configure "$BUILD_DIR" "${HARDENING_ARGS[@]}" >/dev/null || { red "FAIL: cmake configure"; exit 1; }
  fi

  if [ "$RUN_GTEST" -eq 1 ]; then
    # Run CMake hardening regression check, normal GTest, ASan+UBSan GTest, and TSan GTest in parallel
    GTEST_JOBS=$(( NPROC > 2 ? NPROC / 2 : 1 ))
    launch_job "GTest: CMake ENABLE_STDLIB_HARDENING verification" \
      bash ci/check_stdlib_hardening_cmake.sh
    launch_job "GTest: bloom + json + search + bitmap + timeseries + graph + ratelimit + queue + crdt (normal+Hardening)" \
      bash -c "cmake --build '$BUILD_DIR' --target gemini_tests -j$GTEST_JOBS && bash ci/run_ctest.sh '$BUILD_DIR'"

    export HAS_NINJA HAS_CCACHE
    export -f cmake_configure
    launch_job "GTest: bloom + json + search + bitmap + timeseries + graph + ratelimit + queue + crdt (ASan+UBSan+Hardening)" \
      bash -c "cmake_configure '${BUILD_DIR}_asan' -DENABLE_ASAN=ON -DENABLE_UBSAN=ON -DENABLE_STDLIB_HARDENING=ON '-DCMAKE_CXX_FLAGS_RELEASE=-O1 -DNDEBUG' >/dev/null && cmake --build '${BUILD_DIR}_asan' --target gemini_tests -j$GTEST_JOBS && bash ci/run_ctest.sh '${BUILD_DIR}_asan'"
    # Keep the compiler override local to the separate TSan build tree.
    tsan_env=(env)
    if [ -n "${TSAN_CXX:-}" ]; then
      tsan_env+=("CXX=$TSAN_CXX")
    fi
    launch_job "GTest: search concurrency (TSan+Hardening)" \
      "${tsan_env[@]}" bash -c "cmake_configure '${BUILD_DIR}_tsan' -DENABLE_TSAN=ON -DENABLE_STDLIB_HARDENING=ON '-DCMAKE_CXX_FLAGS_RELEASE=-O1 -DNDEBUG' >/dev/null && cmake --build '${BUILD_DIR}_tsan' --target search_executor_test cluster_rpc_test -j$GTEST_JOBS && '${BUILD_DIR}_tsan/modules/gemini-search/search_executor_test' && '${BUILD_DIR}_tsan/modules/gemini-search/cluster_rpc_test'"
  fi
else
  header "Stage 1: SKIP_BUILD=1 (using prebuilt modules in $BUILD_DIR)"
fi

# Exercise the same module load, RESP2/3 and persistence checks on both architectures.
launch_smoke_tests() {
  launch_job "Module versions and build identity" python3 ci/module_versions_test.py "$BUILD_DIR"
  launch_job "Tcl: server lifecycle and AOF deadlines" tclsh ci/restart_test.tcl "./$BUILD_DIR/gemini_json.so"
  launch_job "SDK Compat: redis-py (RESP2 & RESP3)" \
    python3 ci/sdk_compat_test.py "./$BUILD_DIR/gemini_bloom.so" "./$BUILD_DIR/gemini_json.so" "./$BUILD_DIR/gemini_search.so" "./$BUILD_DIR/gemini_bitmap.so" "./$BUILD_DIR/gemini_timeseries.so" "./$BUILD_DIR/gemini_graph.so" "./$BUILD_DIR/gemini_ratelimit.so" "./$BUILD_DIR/gemini_queue.so" "./$BUILD_DIR/gemini_crdt.so"
}

if [ "$RUN_SMOKE" -eq 1 ]; then
  header "Stage 2: Runtime smoke tests"
  launch_smoke_tests
fi

# ── Stage 2: Launch Integration, Compat, Migrate, SDK, Cluster & Chaos in parallel ─
if [ "$RUN_INTEGRATION" -eq 1 ]; then
header "Stage 2: Parallel Integration, Compat, Migrate, SDK, Cluster & Chaos"
if [[ $OSTYPE == linux* ]]; then
  launch_job "Runner isolation and failure reporting" python3 ci/runner_test.py
fi
# Start both long cluster suites early so short jobs can fill the remaining slots.
launch_job "Cluster: all 9 modules atomic slot migration (Valkey 9.1)" \
  python3 ci/all_modules_atomic_slot_migration_test.py "./$BUILD_DIR"
launch_job "Cluster: 3-node Cluster" \
  python3 ci/cluster_test.py "./$BUILD_DIR/gemini_bloom.so" "./$BUILD_DIR/gemini_json.so" "./$BUILD_DIR/gemini_search.so"

# Tcl suites (all have isolated /tmp files and dynamic ports)
launch_job "Tcl: gemini-bloom (BF)"      tclsh modules/gemini-bloom/tests/tcl/bloom_test.tcl "./$BUILD_DIR/gemini_bloom.so"
launch_job "Tcl: gemini-bloom (CF)"      tclsh modules/gemini-bloom/tests/tcl/cf_test.tcl "./$BUILD_DIR/gemini_bloom.so"
launch_job "Tcl: gemini-bloom (CMS)"     tclsh modules/gemini-bloom/tests/tcl/cms_test.tcl "./$BUILD_DIR/gemini_bloom.so"
launch_job "Tcl: gemini-bloom (Top-K)"   tclsh modules/gemini-bloom/tests/tcl/topk_test.tcl "./$BUILD_DIR/gemini_bloom.so"
launch_job "Tcl: gemini-bloom (T-Digest)" tclsh modules/gemini-bloom/tests/tcl/tdigest_test.tcl "./$BUILD_DIR/gemini_bloom.so"
launch_job "Tcl: gemini-json"            tclsh modules/gemini-json/tests/tcl/json_test.tcl "./$BUILD_DIR/gemini_json.so"
launch_smoke_tests
launch_job "Soak server ownership and abnormal exit" python3 ci/soak_server_test.py "./$BUILD_DIR"
launch_job "Tcl: gemini-bitmap"          tclsh modules/gemini-bitmap/tests/tcl/bitmap_test.tcl "./$BUILD_DIR/gemini_bitmap.so"
launch_job "Tcl: gemini-timeseries"      tclsh modules/gemini-timeseries/tests/tcl/timeseries_test.tcl "./$BUILD_DIR/gemini_timeseries.so"
launch_job "Tcl: gemini-graph"           tclsh modules/gemini-graph/tests/tcl/graph_test.tcl "./$BUILD_DIR/gemini_graph.so"
launch_job "Tcl: gemini-ratelimit"       tclsh modules/gemini-ratelimit/tests/tcl/ratelimit_test.tcl "./$BUILD_DIR/gemini_ratelimit.so"
launch_job "Tcl: gemini-ratelimit PSYNC" tclsh modules/gemini-ratelimit/tests/tcl/ratelimit_repl_test.tcl "./$BUILD_DIR/gemini_ratelimit.so"
launch_job "Tcl: gemini-queue"           tclsh modules/gemini-queue/tests/tcl/queue_test.tcl "./$BUILD_DIR/gemini_queue.so"
launch_job "Tcl: gemini-queue PSYNC"     tclsh modules/gemini-queue/tests/tcl/queue_repl_test.tcl "./$BUILD_DIR/gemini_queue.so"
launch_job "Tcl: gemini-search"        tclsh modules/gemini-search/tests/tcl/search_test.tcl "./$BUILD_DIR/gemini_search.so"
launch_job "Tcl: search+graph E2E"     tclsh modules/gemini-graph/tests/tcl/graph_agent_e2e_test.tcl "./$BUILD_DIR/gemini_search.so" "./$BUILD_DIR/gemini_graph.so"
launch_job "Tcl: gemini-crdt"          tclsh modules/gemini-crdt/tests/tcl/crdt_test.tcl "./$BUILD_DIR/gemini_crdt.so"
launch_job "Tcl: gemini-crdt replication" tclsh modules/gemini-crdt/tests/tcl/crdt_repl_test.tcl "./$BUILD_DIR/gemini_crdt.so"
launch_job "Tcl: gemini-crdt multi-site" tclsh modules/gemini-crdt/tests/tcl/crdt_multisite_test.tcl "./$BUILD_DIR/gemini_crdt.so"

# RedisBloom Compat & RDB Migration (RESP3 + RESP2) — only when RedisBloom reference .so is installed
if [ -f /opt/redisbloom.so ]; then
  launch_job "Compat: bloom vs RedisBloom (RESP3)" env RESP_PROTOCOL=3 python3 ci/bloom_compat_test.py "./$BUILD_DIR/gemini_bloom.so" /opt/redisbloom.so
  launch_job "Compat: bloom vs RedisBloom (RESP2)" env RESP_PROTOCOL=2 python3 ci/bloom_compat_test.py "./$BUILD_DIR/gemini_bloom.so" /opt/redisbloom.so
  launch_job "Migrate: RDB round-trip (RESP3)"     env RESP_PROTOCOL=3 python3 ci/bloom_migrate_test.py "./$BUILD_DIR/gemini_bloom.so" /opt/redisbloom.so
  launch_job "Migrate: RDB round-trip (RESP2)"     env RESP_PROTOCOL=2 python3 ci/bloom_migrate_test.py "./$BUILD_DIR/gemini_bloom.so" /opt/redisbloom.so
fi

# Config & TLS, Eviction/OOM, HA/Multi-Module & 3-node Cluster
launch_job "Config & TLS: native CONFIG REWRITE & Cluster mTLS" \
  python3 ci/config_tls_test.py "./$BUILD_DIR/gemini_bloom.so" "./$BUILD_DIR/gemini_json.so" "./$BUILD_DIR/gemini_search.so" "./$BUILD_DIR/gemini_bitmap.so" "./$BUILD_DIR/gemini_timeseries.so" "./$BUILD_DIR/gemini_graph.so" "./$BUILD_DIR/gemini_ratelimit.so" "./$BUILD_DIR/gemini_queue.so" "./$BUILD_DIR/gemini_crdt.so"
launch_job "Search: maxmemory eviction & OOM" \
  python3 ci/search_eviction_oom_test.py "./$BUILD_DIR/gemini_search.so"
launch_job "Search: HA (PSYNC/AOF) & Multi-Module" \
  python3 ci/search_ha_multimodule_test.py "./$BUILD_DIR/gemini_json.so" "./$BUILD_DIR/gemini_search.so"
launch_job "Cluster: gemini-json 3-node Cluster" \
  python3 ci/json_cluster_test.py "./$BUILD_DIR/gemini_json.so"
launch_job "Cluster: gemini-bitmap 3-node Cluster" \
  python3 ci/bitmap_cluster_test.py "./$BUILD_DIR/gemini_bitmap.so"
launch_job "Cluster: gemini-timeseries 3-node Cluster" \
  python3 ci/timeseries_cluster_test.py "./$BUILD_DIR/gemini_timeseries.so"
launch_job "Cluster: gemini-graph 3-node Cluster" \
  python3 ci/graph_cluster_test.py "./$BUILD_DIR/gemini_graph.so"
launch_job "Cluster: gemini-ratelimit 3-node Cluster" \
  python3 ci/ratelimit_cluster_test.py "./$BUILD_DIR/gemini_ratelimit.so"
launch_job "Cluster: gemini-queue 3-node Cluster" \
  python3 ci/queue_cluster_test.py "./$BUILD_DIR/gemini_queue.so"
launch_job "Cluster: gemini-crdt 3-node Cluster + multi-site sync" \
  python3 ci/crdt_cluster_test.py "./$BUILD_DIR/gemini_crdt.so"
launch_job "Cluster: gemini-crdt atomic slot migration (Valkey 9)" \
  python3 ci/crdt_atomic_slot_migration_test.py "./$BUILD_DIR/gemini_crdt.so"
launch_job "Chaos: 6-node 3-module combined chaos" \
  python3 ci/linux_combined_chaos_test.py "./$BUILD_DIR/gemini_bloom.so" "./$BUILD_DIR/gemini_json.so" "./$BUILD_DIR/gemini_search.so"
launch_job "Regression: Phase 0/1 P0+P1 suite" \
  python3 ci/search_p0_regression_test.py "./$BUILD_DIR/gemini_search.so" "./$BUILD_DIR/gemini_bloom.so"

wait_all_jobs
if [[ $FAIL != 0 && $RUN_SOAK == 1 && ${SKIP_SOAK_ON_FAILURE:-0} == 1 ]]; then
  red "Skipping Soak after a failed integration stage"
  RUN_SOAK=0
fi
fi

if [ "$RUN_SOAK" -eq 1 ]; then
header "Stage 3: Parallel Soak Suite (max_jobs=$MAX_PARALLEL_JOBS)"
# With four slots, interleave the 20s suites with the 30s ones to avoid a long final wave.
launch_job "Soak: gemini-crdt multi-site (${CRDT_SOAK_DURATION_SEC:-30}s)" \
  env SOAK_DURATION_SEC="${CRDT_SOAK_DURATION_SEC:-30}" python3 ci/crdt_soak_test.py "./$BUILD_DIR/gemini_crdt.so"
launch_job "Soak: gemini-search Cluster (${CLUSTER_SOAK_DURATION_SEC:-30}s)" \
  env SOAK_DURATION_SEC="${CLUSTER_SOAK_DURATION_SEC:-30}" python3 ci/search_cluster_soak_test.py "./$BUILD_DIR/gemini_json.so" "./$BUILD_DIR/gemini_search.so"
launch_job "Soak: gemini-queue (${QUEUE_SOAK_DURATION_SEC:-30}s)" \
  env SOAK_DURATION_SEC="${QUEUE_SOAK_DURATION_SEC:-30}" python3 ci/queue_soak_test.py "./$BUILD_DIR/gemini_queue.so"
launch_job "Soak: gemini-ratelimit (${RL_SOAK_DURATION_SEC:-30}s)" \
  env SOAK_DURATION_SEC="${RL_SOAK_DURATION_SEC:-30}" python3 ci/ratelimit_soak_test.py "./$BUILD_DIR/gemini_ratelimit.so"
launch_job "Soak: gemini-search (${SEARCH_SOAK_DURATION_SEC:-60}s, RESP3)" \
  env RESP_PROTOCOL=3 SOAK_DURATION_SEC="${SEARCH_SOAK_DURATION_SEC:-60}" python3 ci/search_soak_test.py "./$BUILD_DIR/gemini_search.so"
launch_job "Soak: gemini-search (${SEARCH_SOAK_DURATION_SEC:-60}s, RESP2)" \
  env SOAK_DURATION_SEC="${SEARCH_SOAK_DURATION_SEC:-60}" RESP_PROTOCOL=2 python3 ci/search_soak_test.py "./$BUILD_DIR/gemini_search.so"
launch_job "Soak: gemini-bloom (${SOAK_DURATION_SEC:-300}s, RESP3)" \
  env RESP_PROTOCOL=3 SOAK_DURATION_SEC="${SOAK_DURATION_SEC:-300}" python3 ci/bloom_soak_test.py "./$BUILD_DIR/gemini_bloom.so"
launch_job "Soak: gemini-bloom (${SOAK_DURATION_SEC:-300}s, RESP2)" \
  env SOAK_DURATION_SEC="${SOAK_DURATION_SEC:-300}" RESP_PROTOCOL=2 python3 ci/bloom_soak_test.py "./$BUILD_DIR/gemini_bloom.so"
launch_job "Soak: gemini-bitmap (${BITMAP_SOAK_DURATION_SEC:-30}s, RESP3)" \
  env RESP_PROTOCOL=3 SOAK_DURATION_SEC="${BITMAP_SOAK_DURATION_SEC:-30}" python3 ci/bitmap_soak_test.py "./$BUILD_DIR/gemini_bitmap.so"
launch_job "Soak: gemini-bitmap (${BITMAP_SOAK_DURATION_SEC:-30}s, RESP2)" \
  env SOAK_DURATION_SEC="${BITMAP_SOAK_DURATION_SEC:-30}" RESP_PROTOCOL=2 python3 ci/bitmap_soak_test.py "./$BUILD_DIR/gemini_bitmap.so"
launch_job "Soak: gemini-json (${JSON_SOAK_DURATION_SEC:-30}s, RESP3)" \
  env RESP_PROTOCOL=3 SOAK_DURATION_SEC="${JSON_SOAK_DURATION_SEC:-30}" python3 ci/json_soak_test.py "./$BUILD_DIR/gemini_json.so"
launch_job "Soak: gemini-json (${JSON_SOAK_DURATION_SEC:-30}s, RESP2)" \
  env SOAK_DURATION_SEC="${JSON_SOAK_DURATION_SEC:-30}" RESP_PROTOCOL=2 python3 ci/json_soak_test.py "./$BUILD_DIR/gemini_json.so"
launch_job "Soak: gemini-graph (${GRAPH_SOAK_DURATION_SEC:-30}s)" \
  env SOAK_DURATION_SEC="${GRAPH_SOAK_DURATION_SEC:-30}" python3 ci/graph_soak_test.py "./$BUILD_DIR/gemini_graph.so"
launch_job "Soak: gemini-timeseries (${TS_SOAK_DURATION_SEC:-30}s)" \
  env SOAK_DURATION_SEC="${TS_SOAK_DURATION_SEC:-30}" python3 ci/timeseries_soak_test.py "./$BUILD_DIR/gemini_timeseries.so"
fi

wait_all_jobs

# ── Summary ──────────────────────────────────────────────────
ELAPSED=$(( $(date +%s) - START_TS ))
echo
if [ "$FAIL" -ne 0 ]; then
  red "Some tests FAILED (total ${ELAPSED}s)"
  exit 1
else
  green "All tests PASSED in ${ELAPSED}s"
fi
