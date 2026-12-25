#!/usr/bin/env bash
# Incremental C++ static analysis gate (Linux CI & container workflow):
#   1. .clang-format check:
#      - Newly added / explicit C/C++ files: whole-file clang-format --dry-run --Werror
#      - Modified / renamed C/C++ files: diff-scoped --lines=START:END clang-format --dry-run --Werror
#   2. Incremental .clang-tidy check:
#      - Analyzes changed .cc files plus representative TUs including changed .h files
#        against a Clang compile_commands.json database, failing on compiler errors or
#        tidy diagnostics whose primary location falls in added files or modified line ranges.
#
# Usage:
#   bash ci/check_static_analysis.sh                   # diff against DIFF_BASE or HEAD~1
#   DIFF_BASE=origin/main bash ci/check_static_analysis.sh
#   bash ci/check_static_analysis.sh file1.cc file2.h  # explicit file list (full-file check)
set -euo pipefail

ROOT_DIR="$(cd "$(dirname "$0")/.." && pwd)"
cd "$ROOT_DIR"

CLANG_FORMAT_BIN="${CLANG_FORMAT_BIN:-$(command -v clang-format || true)}"
CLANG_TIDY_BIN="${CLANG_TIDY_BIN:-$(command -v clang-tidy || true)}"
CLANG_CXX_BIN="${CLANG_CXX_BIN:-$(command -v clang++ || true)}"
TIDY_BUILD_DIR="${TIDY_BUILD_DIR:-build_tidy}"
CLANG_TIDY_MAX_HEADER_TUS="${CLANG_TIDY_MAX_HEADER_TUS:-12}"
RUN_CLANG_FORMAT="${RUN_CLANG_FORMAT:-1}"
RUN_CLANG_TIDY="${RUN_CLANG_TIDY:-1}"
NPROC="$(nproc)"

TMP_FILES=()
cleanup() {
  if [ "${#TMP_FILES[@]}" -gt 0 ]; then
    rm -f "${TMP_FILES[@]}"
  fi
}
trap cleanup EXIT
trap 'exit 130' INT
trap 'exit 143' TERM

if [ "$RUN_CLANG_FORMAT" = "1" ] && [ -z "$CLANG_FORMAT_BIN" ]; then
  echo "FAIL: clang-format not found in PATH (set CLANG_FORMAT_BIN or install clang-format)" >&2
  exit 1
fi
if [ "$RUN_CLANG_TIDY" = "1" ] && [ -z "$CLANG_TIDY_BIN" ]; then
  echo "FAIL: clang-tidy not found in PATH (set CLANG_TIDY_BIN or install clang-tidy)" >&2
  exit 1
fi
if [ "$RUN_CLANG_TIDY" = "1" ] && [ -z "$CLANG_CXX_BIN" ]; then
  echo "FAIL: clang++ not found in PATH (set CLANG_CXX_BIN or install clang)" >&2
  exit 1
fi

is_cpp_file() {
  case "$1" in
    include/third_party/*|deps/*|build*/*) return 1 ;;
    *.cc|*.cpp|*.cxx|*.h|*.hpp) return 0 ;;
    *) return 1 ;;
  esac
}

ADDED_FILES=()
MODIFIED_FILES=()
ALL_CHANGED_FILES=()
DIFF_RANGE=""
USE_WORKTREE=0

if [ "$#" -gt 0 ]; then
  while IFS= read -r rel; do
    [ -n "$rel" ] || continue
    if [ -f "$rel" ] && is_cpp_file "$rel"; then
      ADDED_FILES+=("$rel")
      ALL_CHANGED_FILES+=("$rel")
    fi
  done < <(python3 - "$ROOT_DIR" "$@" <<'PY'
import os
import sys

root = os.path.realpath(sys.argv[1])
seen = set()
for raw in sys.argv[2:]:
    full = os.path.realpath(raw)
    if not full.startswith(root + os.sep):
        continue
    rel = os.path.relpath(full, root)
    if rel not in seen:
        seen.add(rel)
        print(rel)
PY
  )
else
  BASE="${DIFF_BASE:-}"
  ZERO_SHA="0000000000000000000000000000000000000000"
  if [ -n "$BASE" ] && [ "$BASE" != "$ZERO_SHA" ] && git rev-parse --verify "${BASE}^{commit}" >/dev/null 2>&1; then
    MERGE_BASE="$(git merge-base "$BASE" HEAD 2>/dev/null || echo "$BASE")"
    DIFF_RANGE="${MERGE_BASE}..HEAD"
  elif [ -z "${CI:-}" ] && {
    ! git diff --quiet || ! git diff --cached --quiet || [ -n "$(git ls-files --others --exclude-standard)" ]
  }; then
    USE_WORKTREE=1
    DIFF_RANGE="HEAD"
  elif git rev-parse --verify "HEAD~1^{commit}" >/dev/null 2>&1; then
    DIFF_RANGE="HEAD~1..HEAD"
  else
    DIFF_RANGE=""
  fi

  if [ "$USE_WORKTREE" -eq 1 ]; then
    diff_cmd=(git diff -M --name-status HEAD)
  elif [ -n "$DIFF_RANGE" ]; then
    diff_cmd=(git diff -M --name-status "$DIFF_RANGE")
  else
    diff_cmd=()
  fi

  if [ "${#diff_cmd[@]}" -gt 0 ]; then
    while IFS=$'\t' read -r st p1 p2; do
      [ -n "$st" ] || continue
      case "$st" in
        A*)
          if [ -f "$p1" ] && is_cpp_file "$p1"; then
            ADDED_FILES+=("$p1")
            ALL_CHANGED_FILES+=("$p1")
          fi
          ;;
        M*)
          if [ -f "$p1" ] && is_cpp_file "$p1"; then
            MODIFIED_FILES+=("$p1")
            ALL_CHANGED_FILES+=("$p1")
          fi
          ;;
        R*|C*)
          if [ -f "$p2" ] && is_cpp_file "$p2"; then
            MODIFIED_FILES+=("$p2")
            ALL_CHANGED_FILES+=("$p2")
          fi
          ;;
      esac
    done < <("${diff_cmd[@]}")
  fi

  if [ "$USE_WORKTREE" -eq 1 ]; then
    while IFS= read -r uf; do
      [ -n "$uf" ] || continue
      if [ -f "$uf" ] && is_cpp_file "$uf"; then
        ADDED_FILES+=("$uf")
        ALL_CHANGED_FILES+=("$uf")
      fi
    done < <(git ls-files --others --exclude-standard)
  fi
fi

echo "=== Static Analysis Gate (range=${DIFF_RANGE:-explicit}, files=${#ALL_CHANGED_FILES[@]}) ==="
if [ "${#ALL_CHANGED_FILES[@]}" -eq 0 ]; then
  echo "No changed C/C++ files to check."
  exit 0
fi

# Parse unified diff (-M) once so renamed/copied files keep true diff-scoped hunks.
HUNK_MAP_FILE="$(mktemp /tmp/gemini_diff_hunks.XXXXXX)"
TMP_FILES+=("$HUNK_MAP_FILE")

python3 - "$USE_WORKTREE" "$DIFF_RANGE" "$HUNK_MAP_FILE" "${MODIFIED_FILES[@]}" <<'PY'
import json
import re
import subprocess
import sys

use_worktree = sys.argv[1] == "1"
diff_range = sys.argv[2]
out_path = sys.argv[3]
wanted = set(sys.argv[4:])

hunks = {p: [] for p in wanted}
if wanted:
    cmd = [
        "git",
        "-c",
        "diff.mnemonicPrefix=false",
        "-c",
        "diff.noprefix=false",
        "diff",
        "--no-ext-diff",
        "-M",
        "-U0",
    ]
    if use_worktree:
        cmd.append("HEAD")
    elif diff_range:
        cmd.append(diff_range)
    diff_out = subprocess.check_output(cmd, text=True, errors="replace")

    hunk_re = re.compile(r"^@@ -\d+(?:,\d+)? \+(\d+)(?:,(\d+))? @@")
    cur_file = None
    in_header = False
    for line in diff_out.splitlines():
        if line.startswith("diff --git "):
            cur_file = None
            in_header = True
            continue
        if in_header:
            if line.startswith("+++ "):
                target = line[4:].strip()
                if target.startswith("b/"):
                    target = target[2:]
                cur_file = target if target in wanted else None
                continue
            if line.startswith("@@ "):
                in_header = False
            else:
                continue
        if cur_file is None:
            continue
        m = hunk_re.match(line)
        if not m:
            continue
        start = int(m.group(1))
        count = 1 if m.group(2) is None else int(m.group(2))
        if count <= 0:
            continue
        hunks[cur_file].append([start, start + count - 1])

with open(out_path, "w", encoding="utf-8") as f:
    json.dump(hunks, f)
PY

# ── 1. clang-format gate ──────────────────────────────────────────────────────
if [ "$RUN_CLANG_FORMAT" = "1" ]; then
  echo "--- [1/2] Checking .clang-format ---"
  FORMAT_FAIL=0

  if [ "${#ADDED_FILES[@]}" -gt 0 ]; then
    echo "Checking ${#ADDED_FILES[@]} added/explicit C++ file(s) (whole-file):"
    for f in "${ADDED_FILES[@]}"; do
      if ! "$CLANG_FORMAT_BIN" --style=file --dry-run --Werror "$f"; then
        FORMAT_FAIL=1
      fi
    done
  fi

  if [ "${#MODIFIED_FILES[@]}" -gt 0 ]; then
    echo "Checking ${#MODIFIED_FILES[@]} modified C++ file(s) (diff-scoped changed lines):"
    if ! python3 - "$CLANG_FORMAT_BIN" "$HUNK_MAP_FILE" "${MODIFIED_FILES[@]}" <<'PY'
import json
import subprocess
import sys

clang_format = sys.argv[1]
hunk_path = sys.argv[2]
files = sys.argv[3:]

with open(hunk_path, "r", encoding="utf-8") as f:
    hunks = json.load(f)

failed = False
for path in files:
    ranges = hunks.get(path, [])
    if not ranges:
        continue
    line_args = [f"--lines={s}:{e}" for s, e in ranges]
    res = subprocess.run(
        [clang_format, "--style=file", "--dry-run", "--Werror", *line_args, path],
        check=False,
    )
    if res.returncode != 0:
        failed = True

sys.exit(1 if failed else 0)
PY
    then
      FORMAT_FAIL=1
    fi
  fi

  if [ "$FORMAT_FAIL" -ne 0 ]; then
    echo "FAIL: .clang-format check failed. Run: clang-format -i <file>" >&2
    exit 1
  fi
  echo "PASS: .clang-format check succeeded."
fi

# ── 2. Incremental clang-tidy gate ───────────────────────────────────────────
if [ "$RUN_CLANG_TIDY" = "1" ]; then
  echo "--- [2/2] Running incremental .clang-tidy ---"

  CMAKE_ARGS=(
    -S "$ROOT_DIR"
    -B "$TIDY_BUILD_DIR"
    -DCMAKE_BUILD_TYPE=Release
    -DCMAKE_CXX_COMPILER="$CLANG_CXX_BIN"
    -DCMAKE_EXPORT_COMPILE_COMMANDS=ON
    -DENABLE_STDLIB_HARDENING=ON
  )
  if command -v ninja >/dev/null 2>&1; then
    if [ ! -f "$TIDY_BUILD_DIR/CMakeCache.txt" ] || grep -q '^CMAKE_GENERATOR:INTERNAL=Ninja$' "$TIDY_BUILD_DIR/CMakeCache.txt" 2>/dev/null; then
      CMAKE_ARGS+=(-G Ninja)
    fi
  fi
  if command -v ccache >/dev/null 2>&1; then
    CMAKE_ARGS+=(-DCMAKE_CXX_COMPILER_LAUNCHER=ccache)
  fi

  # Enable fuzzer targets in compile_commands.json when the Clang toolchain ships libFuzzer.
  PROBE_BIN="$(mktemp /tmp/gemini_tidy_fuzzer_probe.XXXXXX)"
  TMP_FILES+=("$PROBE_BIN")
  if printf 'extern "C" int LLVMFuzzerTestOneInput(const unsigned char*, unsigned long) { return 0; }\n' \
      | "$CLANG_CXX_BIN" -x c++ -fsanitize=fuzzer - -o "$PROBE_BIN" >/dev/null 2>&1; then
    CMAKE_ARGS+=(-DENABLE_FUZZER=ON)
  else
    CMAKE_ARGS+=(-DENABLE_FUZZER=OFF)
  fi

  cmake "${CMAKE_ARGS[@]}" >/dev/null

  # Build --line-filter JSON and select matching TUs (with dedicated quota for changed headers).
  TIDY_PLAN_FILE="$(mktemp /tmp/gemini_tidy_plan.XXXXXX)"
  TMP_FILES+=("$TIDY_PLAN_FILE")

  python3 - "$ROOT_DIR" "$TIDY_BUILD_DIR/compile_commands.json" "$CLANG_TIDY_MAX_HEADER_TUS" \
      "$HUNK_MAP_FILE" "$TIDY_PLAN_FILE" \
      --added "${ADDED_FILES[@]}" --modified "${MODIFIED_FILES[@]}" <<'PY'
import json
import os
import re
import sys

root = os.path.realpath(sys.argv[1])
cc_path = sys.argv[2]
max_hdr_tus = int(sys.argv[3])
hunk_path = sys.argv[4]
plan_path = sys.argv[5]

rest = sys.argv[6:]
added = []
modified = []
mode = None
for arg in rest:
    if arg == "--added":
        mode = "added"
    elif arg == "--modified":
        mode = "modified"
    elif mode == "added":
        added.append(arg)
    elif mode == "modified":
        modified.append(arg)

with open(hunk_path, "r", encoding="utf-8") as f:
    hunks = json.load(f)

line_filters = []
active_files = []

for path in added:
    line_filters.append({"name": path})
    active_files.append(path)

for path in modified:
    ranges = hunks.get(path, [])
    if ranges:
        line_filters.append({"name": path, "lines": ranges})
        active_files.append(path)

with open(cc_path, "r", encoding="utf-8") as f:
    db = json.load(f)

db_files = {}
for entry in db:
    full = os.path.realpath(entry["file"])
    if full.startswith(root + os.sep):
        rel = os.path.relpath(full, root)
        db_files.setdefault(rel, full)

selected = []
seen = set()
missing_cc = []

def add_tu(rel):
    if rel in db_files and rel not in seen:
        seen.add(rel)
        selected.append(db_files[rel])
        return True
    return False

# 1. Include ALL directly changed .cc/.cpp translation units (never dropped or starved).
changed_headers = []
for rel in active_files:
    if rel.endswith((".cc", ".cpp", ".cxx")):
        if not add_tu(rel) and rel not in seen:
            missing_cc.append(rel)
    elif rel.endswith((".h", ".hpp")):
        changed_headers.append(rel)

# 2. Reserve an independent TU quota for changed headers so large .cc diffs cannot starve them.
if changed_headers and max_hdr_tus > 0:
    all_tus = sorted(db_files.keys())
    # Index repo headers once so we can also follow 1-hop transitive includes (hdr -> wrapper.h -> tu.cc).
    repo_headers = []
    for search_dir in ("include", "modules"):
        base_dir = os.path.join(root, search_dir)
        if not os.path.isdir(base_dir):
            continue
        for dirpath, dirnames, filenames in os.walk(base_dir):
            dirnames[:] = [d for d in dirnames if d != "third_party"]
            for fn in filenames:
                if fn.endswith((".h", ".hpp")):
                    full_h = os.path.join(dirpath, fn)
                    repo_headers.append((os.path.relpath(full_h, root), full_h))
    repo_headers.sort()

    hdr_tus_added = 0
    for hdr in changed_headers:
        if hdr_tus_added >= max_hdr_tus:
            break
        stem = os.path.splitext(hdr)[0]
        base = os.path.basename(hdr)
        for ext in (".cc", ".cpp"):
            if hdr_tus_added < max_hdr_tus and add_tu(stem + ext):
                hdr_tus_added += 1
        mod_prefix = ""
        parts = hdr.split("/")
        if len(parts) >= 2 and parts[0] == "modules":
            mod_prefix = "/".join(parts[:2]) + "/"

        direct_pat = re.compile(r'#\s*include\s*[<"/]' + re.escape(base) + r'[>"]')
        match_bases = {base}
        for rel_h, full_h in repo_headers:
            if mod_prefix and not rel_h.startswith(mod_prefix):
                continue
            try:
                with open(full_h, "r", encoding="utf-8", errors="ignore") as f:
                    if direct_pat.search(f.read()):
                        match_bases.add(os.path.basename(rel_h))
            except OSError:
                pass
        pat = re.compile(
            r'#\s*include\s*[<"/](?:' + "|".join(re.escape(b) for b in sorted(match_bases)) + r')[>"]'
        )
        per_hdr_added = 0
        for tu_rel in all_tus:
            if hdr_tus_added >= max_hdr_tus or per_hdr_added >= 4:
                break
            if mod_prefix and not tu_rel.startswith(mod_prefix):
                continue
            if tu_rel in seen:
                continue
            try:
                with open(db_files[tu_rel], "r", encoding="utf-8", errors="ignore") as f:
                    if pat.search(f.read()):
                        if add_tu(tu_rel):
                            per_hdr_added += 1
                            hdr_tus_added += 1
            except OSError:
                pass

with open(plan_path, "w", encoding="utf-8") as f:
    json.dump({"line_filter": line_filters, "tus": selected, "missing_cc": missing_cc}, f)
PY

  if ! python3 - "$TIDY_PLAN_FILE" <<'PY'
import json
import sys

with open(sys.argv[1], "r", encoding="utf-8") as f:
    missing = json.load(f).get("missing_cc", [])
if missing:
    print("FAIL: changed C++ source file(s) missing from compile_commands.json:", file=sys.stderr)
    for path in missing:
        print(f"  - {path}", file=sys.stderr)
    sys.exit(1)
PY
  then
    exit 1
  fi

  LINE_FILTER_JSON="$(python3 -c 'import json, sys; d=json.load(open(sys.argv[1])); print(json.dumps(d["line_filter"]))' "$TIDY_PLAN_FILE")"
  TIDY_TUS=()
  while IFS= read -r tu; do
    [ -n "$tu" ] && TIDY_TUS+=("$tu")
  done < <(python3 -c 'import json, sys; d=json.load(open(sys.argv[1])); print("\n".join(d["tus"]))' "$TIDY_PLAN_FILE")

  if [ "$LINE_FILTER_JSON" = "[]" ] || [ "${#TIDY_TUS[@]}" -eq 0 ]; then
    echo "No added/modified C++ lines or matching translation units to analyze."
    exit 0
  fi

  echo "Running clang-tidy on ${#TIDY_TUS[@]} translation unit(s) (jobs=$NPROC):"
  for tu in "${TIDY_TUS[@]}"; do
    echo "  - ${tu#"$ROOT_DIR/"}"
  done

  if ! python3 - "$ROOT_DIR" "$CLANG_TIDY_BIN" "$TIDY_BUILD_DIR" "$TIDY_PLAN_FILE" "$NPROC" <<'PY'
import concurrent.futures
import json
import os
import re
import subprocess
import sys

root = os.path.realpath(sys.argv[1])
clang_tidy = sys.argv[2]
build_dir = sys.argv[3]
plan_path = sys.argv[4]
jobs = max(1, int(sys.argv[5]))

with open(plan_path, "r", encoding="utf-8") as f:
    plan = json.load(f)

line_filter = plan["line_filter"]
tus = plan["tus"]
line_filter_json = json.dumps(line_filter)

allowed = {}
for item in line_filter:
    rel = os.path.normpath(item["name"])
    if "lines" in item:
        allowed[rel] = [(int(s), int(e)) for s, e in item["lines"]]
    else:
        allowed[rel] = None

diag_re = re.compile(r"^(.+?):(\d+):(\d+):\s+(warning|error|fatal error):\s+(.*)$")
note_re = re.compile(r"^(.+?):(\d+):(\d+):\s+note:\s+")

def is_in_scope(file_path, line_num):
    norm = os.path.realpath(file_path) if os.path.exists(file_path) else os.path.abspath(file_path)
    if norm.startswith(root + os.sep):
        rel = os.path.normpath(os.path.relpath(norm, root))
    else:
        rel = os.path.normpath(file_path)
    if rel not in allowed:
        return False
    ranges = allowed[rel]
    if ranges is None:
        return True
    return any(s <= line_num <= e for s, e in ranges)

def run_one(tu):
    cmd = [
        clang_tidy,
        "-p",
        build_dir,
        f"--line-filter={line_filter_json}",
        "--quiet",
        tu,
    ]
    res = subprocess.run(cmd, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)
    failures = []
    keep_block = False
    cur_block = []

    def flush():
        if cur_block and keep_block:
            failures.append("\n".join(cur_block))

    for line in res.stdout.splitlines():
        m = diag_re.match(line)
        if m:
            flush()
            cur_block = [line]
            fpath, lnum, sev = m.group(1), int(m.group(2)), m.group(4)
            keep_block = (sev != "warning") or is_in_scope(fpath, lnum)
        elif note_re.match(line):
            cur_block.append(line)
        else:
            if cur_block:
                cur_block.append(line)
    flush()
    if res.returncode != 0 and not failures:
        failures.append(f"clang-tidy exited with code {res.returncode} on {tu}:\n{res.stdout}")
    return tu, failures

all_failures = []
with concurrent.futures.ThreadPoolExecutor(max_workers=jobs) as pool:
    for tu, fails in pool.map(run_one, tus):
        all_failures.extend(fails)

if all_failures:
    for block in all_failures:
        print(block, file=sys.stderr)
    sys.exit(1)
sys.exit(0)
PY
  then
    echo "FAIL: incremental .clang-tidy check failed." >&2
    exit 1
  fi
  echo "PASS: incremental .clang-tidy check succeeded."
fi
