#!/usr/bin/env bash
# Verify that every built Gemini module .so exports ONLY its whitelisted Valkey entry points
# (ValkeyModule_OnLoad, plus ValkeyModule_OnUnload where implemented) and leaks zero internal
# C++ or ValkeyModule_* symbols.
set -euo pipefail

BUILD_DIR="${1:-build}"
OS="$(uname -s)"
FAIL=0

expected_exports() {
  case "$1" in
    gemini_bitmap.so|gemini_queue.so)
      printf '%s\n' "ValkeyModule_OnLoad" "ValkeyModule_OnUnload"
      ;;
    *)
      printf '%s\n' "ValkeyModule_OnLoad"
      ;;
  esac
}

list_exports() {
  local so="$1"
  if [ "$OS" = "Darwin" ]; then
    # Mach-O C symbols carry a leading underscore; strip one leading '_'.
    nm -gU "$so" | awk '{print $NF}' | sed 's/^_//' | LC_ALL=C sort
  else
    # ELF dynamic symbol table: all defined global/weak/unique symbols (strip any @version suffix).
    nm -D --defined-only -g "$so" | awk 'NF >= 3 {print $3}' | sed 's/@.*//' | LC_ALL=C sort
  fi
}

MODULES=(
  gemini_bitmap.so
  gemini_bloom.so
  gemini_crdt.so
  gemini_graph.so
  gemini_json.so
  gemini_queue.so
  gemini_ratelimit.so
  gemini_search.so
  gemini_timeseries.so
)

for mod in "${MODULES[@]}"; do
  so="${BUILD_DIR}/${mod}"
  if [ ! -f "$so" ]; then
    echo "FAIL: missing module binary $so" >&2
    FAIL=1
    continue
  fi
  actual="$(list_exports "$so")"
  expected="$(expected_exports "$mod" | LC_ALL=C sort)"
  if [ "$actual" != "$expected" ]; then
    echo "FAIL: $so exported symbols mismatch!" >&2
    echo "  expected:" >&2
    printf '    %s\n' $expected >&2
    echo "  actual:" >&2
    printf '    %s\n' $actual >&2
    FAIL=1
  else
    count=$(printf '%s\n' "$actual" | wc -l | tr -d ' ')
    echo "PASS: $mod exports exactly $count whitelisted symbol(s): $(printf '%s' "$actual" | tr '\n' ' ')"
  fi
done

exit "$FAIL"
