#!/usr/bin/env bash
# Standalone launcher for the Gemini Full-Stack Soak Test (Master + Replica, 6 modules).
# Intentionally NOT called by ci/run_tests.sh — trigger manually or from a nightly/release job.
#
# Usage:
#   ci/run_full_soak.sh [smoke|stress|mini|4g1h|full|marathon] [--profile default|crash-recovery|cluster-failover|asan-concurrency|extreme-hnsw|tx-script-edge|quantized-search|rdb-fuzz-upgrade] [extra args...]
#
# Examples:
#   ci/run_full_soak.sh smoke
#   ci/run_full_soak.sh smoke --profile crash-recovery
#   ci/run_full_soak.sh smoke --profile cluster-failover
#   ci/run_full_soak.sh smoke --profile asan-concurrency
#   BUILD_DIR=build_asan ci/run_full_soak.sh mini --profile asan-concurrency --duration 180
#   BUILD_DIR=build_tsan ci/run_full_soak.sh smoke --profile asan-concurrency
#   ci/run_full_soak.sh smoke --profile extreme-hnsw
#   ci/run_full_soak.sh smoke --profile tx-script-edge
#   ci/run_full_soak.sh smoke --profile quantized-search
#   BUILD_DIR=build_asan ci/run_full_soak.sh smoke --profile rdb-fuzz-upgrade
#   ci/run_full_soak.sh 4g1h
#   ci/run_full_soak.sh full --maxmemory-mb 4096 --duration 86400
set -euo pipefail

REPO_ROOT="$(cd "$(dirname "$0")/.." && pwd)"
cd "$REPO_ROOT"

MODE="${1:-full}"
if [ $# -gt 0 ]; then
  shift
fi

BUILD_DIR="${BUILD_DIR:-build}"

# Pick a python3 interpreter that has redis-py installed
PYTHON_BIN="${PYTHON_BIN:-}"
if [ -z "$PYTHON_BIN" ]; then
  for cand in "$(command -v python3 || true)" /usr/bin/python3 /opt/homebrew/bin/python3; do
    if [ -n "$cand" ] && [ -x "$cand" ] && "$cand" -c "import redis" >/dev/null 2>&1; then
      PYTHON_BIN="$cand"
      break
    fi
  done
fi

if [ -z "$PYTHON_BIN" ]; then
  echo "ERROR: No python3 with 'redis' package found. Install redis-py or set PYTHON_BIN." >&2
  exit 2
fi

# Ensure all 6 modules are built
if [ ! -f "$BUILD_DIR/gemini_json.so" ] || [ ! -f "$BUILD_DIR/gemini_bloom.so" ] || [ ! -f "$BUILD_DIR/gemini_search.so" ] || [ ! -f "$BUILD_DIR/gemini_bitmap.so" ] || [ ! -f "$BUILD_DIR/gemini_timeseries.so" ] || [ ! -f "$BUILD_DIR/gemini_graph.so" ]; then
  NPROC=$(command -v nproc >/dev/null 2>&1 && nproc || sysctl -n hw.ncpu)
  cmake -B "$BUILD_DIR" >/dev/null
  cmake --build "$BUILD_DIR" --target gemini_bloom gemini_json gemini_search gemini_bitmap gemini_timeseries gemini_graph -j"$NPROC"
fi

exec "$PYTHON_BIN" -m ci.soak_full.orchestrator \
  --mode "$MODE" \
  --build-dir "$BUILD_DIR" \
  "$@"
