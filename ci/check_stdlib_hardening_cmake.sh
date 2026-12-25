#!/usr/bin/env bash
# Regression test for ENABLE_STDLIB_HARDENING CMake configuration:
#   1. Reconfiguring the same build directory when CMAKE_CXX_FLAGS drops an explicit
#      libc++ hardening mode must refresh the probe and restore FAST (not NONE).
#   2. A configuration-specific mode (e.g. CMAKE_CXX_FLAGS_RELEASE with EXTENSIVE and
#      -Werror=macro-redefined) must be detected and preserved without adding FAST.
#   3. On libstdc++, ENABLE_STDLIB_HARDENING=ON enables _GLIBCXX_ASSERTIONS.
set -euo pipefail

ROOT_DIR="$(cd "$(dirname "$0")/.." && pwd)"
TMP_DIR="$(mktemp -d /tmp/gemini_hardening_test.XXXXXX)"
trap 'rm -rf "$TMP_DIR"' EXIT

# Extract the effective compiler + flags for gemini_json from compile_commands.json and
# evaluate a C++ preprocessor expression against <vector>.
eval_mode() {
  local build_dir="$1"
  local expr="$2"
  python3 - "$build_dir/compile_commands.json" "$expr" <<'PY'
import json, shlex, subprocess, sys

with open(sys.argv[1], "r", encoding="utf-8") as f:
    entries = json.load(f)

entry = next(e for e in entries if e["file"].endswith("gemini_json_module.cc"))
args = shlex.split(entry["command"])
compiler = args[0]
flags = []
i = 1
while i < len(args):
    a = args[i]
    if a in ("-c", "-o", "-MD", "-MT", "-MF"):
        i += 2
        continue
    if a == entry["file"]:
        i += 1
        continue
    flags.append(a)
    i += 1

src = f"""#include <vector>
#if {sys.argv[2]}
GEMINI_EVAL_RESULT = 1;
#else
GEMINI_EVAL_RESULT = 0;
#endif
"""
out = subprocess.check_output(
    [compiler, *flags, "-E", "-P", "-x", "c++", "-"],
    input=src,
    text=True,
)
for line in reversed(out.splitlines()):
    if "GEMINI_EVAL_RESULT" in line:
        print(line.split("=", 1)[1].strip().rstrip(";").strip())
        sys.exit(0)
sys.exit(1)
PY
}

# Detect libstdc++ vs libc++ using the default C++ compiler.
STDLIB="$(${CXX:-c++} -std=c++20 -E -P -x c++ - <<'CPP' | tail -n 1 | tr -d ' '
#include <vector>
#if defined(__GLIBCXX__)
libstdcxx
#elif defined(_LIBCPP_VERSION)
libcxx
#else
other
#endif
CPP
)"

GEN_ARGS=()
if command -v ninja >/dev/null 2>&1; then
  GEN_ARGS=(-G Ninja)
fi

if [ "$STDLIB" = "libstdcxx" ]; then
  cmake -S "$ROOT_DIR" -B "$TMP_DIR/stdcxx" "${GEN_ARGS[@]}" \
    -DCMAKE_BUILD_TYPE=Release \
    -DCMAKE_EXPORT_COMPILE_COMMANDS=ON \
    -DENABLE_STDLIB_HARDENING=ON >/dev/null
  val="$(eval_mode "$TMP_DIR/stdcxx" "defined(_GLIBCXX_ASSERTIONS)")"
  if [ "$val" != "1" ]; then
    echo "FAIL: expected _GLIBCXX_ASSERTIONS to be defined, got '$val'" >&2
    exit 1
  fi
  echo "PASS: libstdc++ ENABLE_STDLIB_HARDENING=ON defines _GLIBCXX_ASSERTIONS"
  exit 0
fi

if [ "$STDLIB" != "libcxx" ]; then
  echo "SKIP: unrecognized stdlib '$STDLIB'"
  exit 0
fi

# Case 1: Same build dir transition: EXTENSIVE -> empty CMAKE_CXX_FLAGS must restore FAST.
cmake -S "$ROOT_DIR" -B "$TMP_DIR/repro" "${GEN_ARGS[@]}" \
  -DCMAKE_BUILD_TYPE=Release \
  -DCMAKE_EXPORT_COMPILE_COMMANDS=ON \
  -DENABLE_STDLIB_HARDENING=ON \
  '-DCMAKE_CXX_FLAGS=-D_LIBCPP_HARDENING_MODE=_LIBCPP_HARDENING_MODE_EXTENSIVE -Werror=macro-redefined' >/dev/null

is_ext="$(eval_mode "$TMP_DIR/repro" "_LIBCPP_HARDENING_MODE == _LIBCPP_HARDENING_MODE_EXTENSIVE")"
cmake --build "$TMP_DIR/repro" --target gemini_json >/dev/null
if [ "$is_ext" != "1" ]; then
  echo "FAIL: expected EXTENSIVE mode on initial configure, got '$is_ext'" >&2
  exit 1
fi

cmake -S "$ROOT_DIR" -B "$TMP_DIR/repro" -DCMAKE_CXX_FLAGS= >/dev/null
is_fast="$(eval_mode "$TMP_DIR/repro" "_LIBCPP_HARDENING_MODE == _LIBCPP_HARDENING_MODE_FAST")"
cmake --build "$TMP_DIR/repro" --target gemini_json >/dev/null
if [ "$is_fast" != "1" ]; then
  echo "FAIL: expected FAST mode after clearing CMAKE_CXX_FLAGS, got '$is_fast'" >&2
  exit 1
fi
echo "PASS: libc++ reconfigure transition (EXTENSIVE -> empty CMAKE_CXX_FLAGS) restored FAST"

# Case 2: Config-specific Release EXTENSIVE with -Werror=macro-redefined must preserve EXTENSIVE.
cmake -S "$ROOT_DIR" -B "$TMP_DIR/release-ext" "${GEN_ARGS[@]}" \
  -DCMAKE_BUILD_TYPE=Release \
  -DCMAKE_EXPORT_COMPILE_COMMANDS=ON \
  -DENABLE_STDLIB_HARDENING=ON \
  '-DCMAKE_CXX_FLAGS_RELEASE=-O3 -DNDEBUG -D_LIBCPP_HARDENING_MODE=_LIBCPP_HARDENING_MODE_EXTENSIVE -Werror=macro-redefined' >/dev/null

is_rel_ext="$(eval_mode "$TMP_DIR/release-ext" "_LIBCPP_HARDENING_MODE == _LIBCPP_HARDENING_MODE_EXTENSIVE")"
cmake --build "$TMP_DIR/release-ext" --target gemini_json >/dev/null
if [ "$is_rel_ext" != "1" ]; then
  echo "FAIL: expected Release-specific EXTENSIVE mode to be preserved, got '$is_rel_ext'" >&2
  exit 1
fi
echo "PASS: libc++ Release-specific EXTENSIVE mode preserved with -Werror=macro-redefined"

# Case 3: Ninja Multi-Config with additional configuration (MinSizeRel) preserves EXTENSIVE without macro redefinition.
cmake -S "$ROOT_DIR" -B "$TMP_DIR/minrel" -G "Ninja Multi-Config" \
  -DENABLE_STDLIB_HARDENING=ON \
  '-DCMAKE_CONFIGURATION_TYPES=Debug;Release;RelWithDebInfo;MinSizeRel' \
  '-DCMAKE_CXX_FLAGS_MINSIZEREL=-Os -DNDEBUG -D_LIBCPP_HARDENING_MODE=_LIBCPP_HARDENING_MODE_EXTENSIVE -Werror=macro-redefined' >/dev/null
cmake --build "$TMP_DIR/minrel" --config MinSizeRel --target gemini_json >/dev/null
echo "PASS: Ninja Multi-Config MinSizeRel EXTENSIVE preserved with -Werror=macro-redefined"

# Case 4: Explicit NONE override warns accurately and does not add conflicting FAST macro.
none_log="$TMP_DIR/none_cfg.log"
cmake -S "$ROOT_DIR" -B "$TMP_DIR/explicit-none" "${GEN_ARGS[@]}" \
  -DCMAKE_BUILD_TYPE=Release \
  -DCMAKE_EXPORT_COMPILE_COMMANDS=ON \
  -DENABLE_STDLIB_HARDENING=ON \
  '-DCMAKE_CXX_FLAGS_RELEASE=-O3 -DNDEBUG -D_LIBCPP_HARDENING_MODE=_LIBCPP_HARDENING_MODE_NONE -Werror=macro-redefined' >"$none_log" 2>&1
flat_log="$(tr '\n' ' ' <"$none_log" | tr -s ' ')"
if printf '%s' "$flat_log" | grep -q "enabled: _LIBCPP_HARDENING_MODE=_LIBCPP_HARDENING_MODE_FAST" || \
   ! printf '%s' "$flat_log" | grep -q "disabled by explicit _LIBCPP_HARDENING_MODE=_LIBCPP_HARDENING_MODE_NONE"; then
  echo "FAIL: expected explicit NONE diagnostic without FAST fallback, got:" >&2
  cat "$none_log" >&2
  exit 1
fi
cmake --build "$TMP_DIR/explicit-none" --target gemini_json >/dev/null
echo "PASS: explicit NONE override reported accurately without redefining macro"
