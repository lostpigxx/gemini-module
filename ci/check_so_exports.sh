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

list_elf_exports() {
  local so="$1"
  # ELF dynamic symbol table: all defined global/weak/unique symbols (strip any @version suffix).
  nm -D --defined-only -g "$so" | awk 'NF >= 3 {print $3}' | sed 's/@.*//' | LC_ALL=C sort
}

check_darwin_module() {
  local mod="$1"
  local so="$2"
  local expected="$3"
  local archs
  archs="$(lipo -archs "$so")"
  if [ -z "$archs" ]; then
    echo "FAIL: $so has no Mach-O architectures" >&2
    FAIL=1
    return
  fi

  local mod_fail=0
  local arch actual
  for arch in $archs; do
    # Mach-O C symbols carry a leading underscore; strip one leading '_'.
    actual="$(nm -arch "$arch" -gU "$so" | awk '{print $NF}' | sed 's/^_//' | LC_ALL=C sort)"
    if [ "$actual" != "$expected" ]; then
      echo "FAIL: $so ($arch) exported symbols mismatch!" >&2
      echo "  expected:" >&2
      printf '    %s\n' $expected >&2
      echo "  actual:" >&2
      printf '    %s\n' $actual >&2
      mod_fail=1
      FAIL=1
    fi
  done

  if [ "$mod_fail" -eq 0 ]; then
    local count
    count=$(printf '%s\n' "$expected" | wc -l | tr -d ' ')
    echo "PASS: $mod ($archs) exports exactly $count whitelisted symbol(s): $(printf '%s' "$expected" | tr '\n' ' ')"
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
  expected="$(expected_exports "$mod" | LC_ALL=C sort)"
  if [ "$OS" = "Darwin" ]; then
    check_darwin_module "$mod" "$so" "$expected"
  else
    actual="$(list_elf_exports "$so")"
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
  fi
done

exit "$FAIL"
