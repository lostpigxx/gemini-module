#!/usr/bin/env python3
"""Compare production code with a Git tree. See doc/maintainability.md."""
import argparse
import io
import os
import posixpath
import re
import statistics
import subprocess
import sys
import zipfile
from collections import Counter, defaultdict
from dataclasses import dataclass, field
from difflib import SequenceMatcher
from functools import cache
from itertools import combinations
from pathlib import Path

import lizard

LIMITS = {"nloc": 150, "cyclomatic_complexity": 25}
BLOCK_LINES = 15
MIN_TOKENS = 60
SOURCES = re.compile(
    r"(?:(?:modules|tools)/[^/]+/src/"
    r"|include/(?!third_party/|mock_valkeymodule_io\.h$|gemini_fuzz_env\.h$))"
    r".+\.(?:cc|cpp|cxx|h|hpp|rs)$"
)
RUST_FN_QUALIFIERS = frozenset({"default", "const", "async", "unsafe"})
INCLUDE = re.compile(r'^\s*#\s*include\s*[<"]([^">]+)[">]')


def component(path):
    root, name, *_ = path.split("/")
    return "include" if root == "include" else name


def _skip_rust_comment(text, i):
    """Advance past a Rust line comment or nested block comment at index i."""
    if text.startswith("//", i):
        end = text.find("\n", i + 2)
        return len(text) if end == -1 else end
    if not text.startswith("/*", i):
        return i
    depth, j, n = 1, i + 2, len(text)
    while j < n and depth > 0:
        if text.startswith("/*", j):
            depth += 1
            j += 2
        elif text.startswith("*/", j):
            depth -= 1
            j += 2
        else:
            j += 1
    return j


def _skip_rust_raw_string(text, i):
    """Advance past a Rust raw string (r#\"...\"# / br#\"...\"#) at index i."""
    if i > 0 and (text[i - 1].isalnum() or text[i - 1] == "_"):
        return i
    r_pos = i + 1 if text.startswith("br", i) else (i if text[i] == "r" else -1)
    if r_pos == -1:
        return i
    j, n = r_pos + 1, len(text)
    while j < n and text[j] == "#":
        j += 1
    if j >= n or text[j] != '"':
        return i
    closing = '"' + "#" * (j - r_pos - 1)
    end = text.find(closing, j + 1)
    return n if end == -1 else end + len(closing)


def _skip_rust_quoted(text, i):
    """Advance past a Rust string/byte-string or char/byte-char literal at index i."""
    n = len(text)
    prev_ident = i > 0 and (text[i - 1].isalnum() or text[i - 1] == "_")
    pos = i + 1 if (not prev_ident and text[i] == "b" and i + 1 < n and text[i + 1] in "\"'") else i
    if text[pos] == '"':
        j = pos + 1
        while j < n:
            if text[j] == "\\":
                j += 2
            elif text[j] == '"':
                return j + 1
            else:
                j += 1
        return n
    if text[pos] != "'":
        return i
    # Distinguish char literals ('a', '\n', '\u{10FFFF}') from lifetimes ('a, 'static).
    if pos + 1 < n and text[pos + 1] == "\\":
        j = pos + 2
        while j < min(n, pos + 14) and text[j] != "\n":
            if text[j] == "'":
                return j + 1
            j += 1
    elif pos + 2 < n and text[pos + 1] not in ("'", "\n", "\\") and text[pos + 2] == "'":
        return pos + 3
    return i


def _skip_rust_non_code(text, i):
    for skipper in (_skip_rust_comment, _skip_rust_raw_string, _skip_rust_quoted):
        nxt = skipper(text, i)
        if nxt > i:
            return nxt
    return i


def _skip_rust_ws_and_comments(text, i):
    n = len(text)
    while i < n:
        if text[i].isspace():
            i += 1
            continue
        nxt = _skip_rust_comment(text, i)
        if nxt > i:
            i = nxt
            continue
        break
    return i


def _read_rust_ident(text, i):
    n = len(text)
    if i >= n or not (text[i].isalpha() or text[i] == "_"):
        return "", i
    if text.startswith("r#", i):
        return "", i
    j = i + 1
    while j < n and (text[j].isalnum() or text[j] == "_"):
        j += 1
    return text[i:j], j


def _skip_rust_delimited(text, i, opener, closer):
    """Return the index after a balanced opener..closer pair starting at i, or -1 if unclosed."""
    j, depth, n = i + len(opener), 1, len(text)
    while j < n and depth > 0:
        nxt = _skip_rust_non_code(text, j)
        if nxt > j:
            j = nxt
            continue
        depth += (text[j] == opener[-1]) - (text[j] == closer)
        j += 1
    return j if depth == 0 else -1


def _find_rust_fn_body_brace(text, i):
    """Find the opening '{' of a fn item after 'fn', or return -1 if no body block is confirmed."""
    name, i = _read_rust_ident(text, _skip_rust_ws_and_comments(text, i))
    if not name:
        return -1
    n, depths, angle = len(text), {"(": 0, "[": 0}, 0
    closers = {")": "(", "]": "["}
    while i < n:
        nxt = _skip_rust_non_code(text, i)
        if nxt > i:
            i = nxt
            continue
        ch = text[i]
        if ch in depths:
            depths[ch] += 1
        elif ch in closers:
            opener = closers[ch]
            if depths[opener] == 0:
                return -1
            depths[opener] -= 1
        elif not any(depths.values()):
            if text[i:i + 2] in ("->", "=>"):
                i += 2
                continue
            if ch == "<":
                angle += 1
            elif ch == ">":
                if angle == 0:
                    return -1
                angle -= 1
            elif ch == "{":
                if angle == 0:
                    return i
                i = _skip_rust_delimited(text, i, "{", "}")
                if i == -1:
                    return -1
                continue
            elif ch in ";}":
                return -1
        i += 1
    return -1


def _find_rust_test_body_brace(text, j):
    """Return the '{' index for a #[cfg(test)] mod or fn block, or -1 to fail closed."""
    while True:
        j = _skip_rust_ws_and_comments(text, j)
        if not text.startswith("#[", j):
            break
        j = _skip_rust_delimited(text, j, "#[", "]")
        if j == -1:
            return -1
    word, j = _read_rust_ident(text, j)
    if word == "pub":
        j = _skip_rust_ws_and_comments(text, j)
        if j < len(text) and text[j] == "(":
            j = _skip_rust_delimited(text, j, "(", ")")
            if j == -1:
                return -1
        word, j = _read_rust_ident(text, _skip_rust_ws_and_comments(text, j))
    if word == "mod":
        name, j = _read_rust_ident(text, _skip_rust_ws_and_comments(text, j))
        j = _skip_rust_ws_and_comments(text, j)
        return j if name and j < len(text) and text[j] == "{" else -1
    while word in RUST_FN_QUALIFIERS or word == "extern":
        j = _skip_rust_ws_and_comments(text, j)
        if word == "extern" and j < len(text) and text[j] == '"':
            j = _skip_rust_quoted(text, j)
        word, j = _read_rust_ident(text, _skip_rust_ws_and_comments(text, j))
    return _find_rust_fn_body_brace(text, j) if word == "fn" else -1


def strip_rust_cfg_test(text):
    """Replace confirmed pure #[cfg(test)] mod/fn blocks with spaces, preserving line numbers."""
    n, spans, i = len(text), [], 0
    while i < n:
        nxt = _skip_rust_non_code(text, i)
        if nxt > i:
            i = nxt
            continue
        if not text.startswith("#[", i):
            i += 1
            continue
        attr_end = _skip_rust_delimited(text, i, "#[", "]")
        if attr_end == -1:
            break
        if re.sub(r"\s+", "", text[i + 2:attr_end - 1]) != "cfg(test)":
            i = attr_end
            continue
        body_brace = _find_rust_test_body_brace(text, attr_end)
        block_end = _skip_rust_delimited(text, body_brace, "{", "}") if body_brace != -1 else -1
        if block_end == -1:
            i = attr_end
            continue
        spans.append((i, block_end))
        i = block_end
    if not spans:
        return text
    out, cursor = [], 0
    for start, end in spans:
        out.append(text[cursor:start])
        out.append("".join("\n" if ch == "\n" else " " for ch in text[start:end]))
        cursor = end
    out.append(text[cursor:])
    return "".join(out)


def code_lines(path, text):
    """Retain tokens (including literals) and source coordinates, ignoring layout and comments."""
    reader = lizard.get_reader_for(path)
    number = 1
    line = []
    for token in reader.generate_tokens(text):
        comment = reader.get_comment_from_token(token)
        if comment is not None:
            if "GENERATED CODE" in comment or "#lizard forgive" in comment:
                raise ValueError(f"{path}: remove Lizard suppression markers")
        elif not token.isspace():
            line.append(token)
        if "\n" in token:
            if line:
                yield number, tuple(line)
                line = []
            number += token.count("\n")
    if line:
        yield number, tuple(line)


def signature_without_names(fn):
    """Ignore simple parameter names, preserving Lizard's type and default tokens."""
    args = fn.long_name.removeprefix(fn.name)
    if fn.filename.endswith(".rs"):
        return fn.name + re.sub(r"\b\w+ (?=: )", "_ ", args)
    if not args.startswith("( ") or not args.endswith(")") or "(" in args[1:]:
        return fn.long_name

    def normalize(param):
        decl, sep, default = param.partition(" = ")
        kind, _, name = decl.rpartition(" ")
        if not kind or not name.isidentifier() or kind.endswith("::"):
            return param
        # An unnamed parameter like 'const Reader' or 'unsigned long' has no binding.
        if all(word in {"const", "volatile", "struct", "class", "enum", "typename"} for word in kind.split()):
            return param
        if name in {"const", "volatile", "char", "short", "int", "long", "double", "float"}:
            return param
        return kind + " _" + sep + default

    return fn.name + "( " + " , ".join(map(normalize, args[2:-1].split(" , "))) + ")"


@dataclass
class Scan:
    functions: dict = field(default_factory=dict)
    unique_signatures: dict = field(default_factory=dict)
    blocks: dict = field(default_factory=lambda: defaultdict(list))
    imports: dict = field(default_factory=dict)
    lines: dict = field(default_factory=dict)

    def add(self, path, text):
        source = strip_rust_cfg_test(text) if path.endswith(".rs") else text
        lines = list(code_lines(path, source))
        info = lizard.analyze_file.analyze_source_code(path, source)
        occurrences = Counter()
        for fn in info.function_list:
            occurrences[fn.long_name] += 1
            self.functions[path, fn.long_name, occurrences[fn.long_name]] = fn
            key = (path, signature_without_names(fn))
            self.unique_signatures[key] = None if key in self.unique_signatures else fn

        self.lines[path] = lines
        for i in range(len(lines) - BLOCK_LINES + 1):
            block = tuple(tokens for _, tokens in lines[i:i + BLOCK_LINES])
            if sum(map(len, block)) < MIN_TOKENS:
                continue
            locations = self.blocks[block]
            start = lines[i][0]
            if not locations or locations[-1][0] != path or locations[-1][2] < start:
                locations.append((path, start, lines[i + BLOCK_LINES - 1][0]))

        for number, tokens in lines:
            match = INCLUDE.match(tokens[0])
            if not match:
                continue
            header = match[1]
            if header.startswith("."):
                header = posixpath.join(posixpath.dirname(path), header)
            target = posixpath.normpath(header)
            if target.startswith("modules/") and component(target) != component(path):
                self.imports[path, target] = number


def scan(files):
    result = Scan()
    for path, source in sorted(files.items()):
        result.add(path, source.decode("utf-8"))
    if not result.functions:
        raise ValueError("no production functions found, check the source selection")
    return result


def exact_moves(base, current):
    # Match each deletion only once. A second copy gets no inherited allowance.
    removed = defaultdict(list)
    for path in sorted(base.keys() - current.keys()):
        removed[base[path]].append(path)
    return {p: removed[current[p]].pop() for p in sorted(current.keys() - base.keys()) if removed.get(current[p])}


@dataclass
class Findings:
    warnings: list = field(default_factory=list)
    failures: list = field(default_factory=list)


def compare(before, after, changed, moves):
    findings = Findings()
    for (path, signature, index), fn in after.functions.items():
        previous_path = moves.get(path, path)
        old = before.functions.get((previous_path, signature, index))
        if old is None:
            # A rename can inherit a baseline only when both sides are unambiguous.
            key = signature_without_names(fn)
            if after.unique_signatures[path, key] is fn:
                old = before.unique_signatures.get((previous_path, key))
        for metric, limit in LIMITS.items():
            previous = getattr(old, metric, 0)
            value = getattr(fn, metric)
            if value > max(limit, previous):
                messages = findings.warnings if metric == "nloc" else findings.failures
                reason = f"{fn.name} {metric} {previous if old else 'new'} -> {value} (threshold {limit})"
                messages.append((fn.filename, fn.start_line, reason))

    for (path, target), line in after.imports.items():
        if (path, target) not in before.imports:
            findings.failures.append((path, line, f"new dependency on private module header {target}"))

    check_duplicates(before, after, changed, moves, findings)
    return findings


def check_duplicates(before, after, changed, moves, findings):
    @cache
    def additions(path):
        old = before.lines.get(moves.get(path, path), ())
        new = after.lines[path]
        diff = SequenceMatcher(None, [t for _, t in old], [t for _, t in new], autojunk=False)
        return {new[i][0] for tag, _, _, lo, hi in diff.get_opcodes() if tag != "equal" for i in range(lo, hi)}

    # Compare each block independently. Removing an unrelated clone cannot pay for a new one.
    last = {}
    for block, locations in after.blocks.items():
        if len(locations) <= max(1, len(before.blocks.get(block, ()))):
            continue
        touched = [loc for loc in locations if loc[0] in changed]
        added = next(((p, a, b) for p, a, b in touched if not additions(p).isdisjoint(range(a, b + 1))), None)
        path, start, end = added or touched[0]
        key = (path, bool(added))
        if start > last.get(key, -1) + 1:
            other = next(loc for loc in locations if loc[:2] != (path, start))
            reason = f"duplicate block also at {other[0]}:{other[1]} ({len(locations)} copies)"
            if added:
                findings.failures.append((path, start, reason))
            else:
                findings.warnings.append((path, start, reason + " joined by deletion"))
        last[key] = end


def emit_warning(path, line, reason):
    if os.environ.get("GITHUB_ACTIONS") == "true":
        # Keep annotations out of the Markdown piped to GITHUB_STEP_SUMMARY.
        def escape(value):
            return value.replace("%", "%25").replace("\r", "%0D").replace("\n", "%0A")

        filename = escape(path).replace(":", "%3A").replace(",", "%2C")
        print(f"::warning file={filename},line={line}::{escape(reason)}", file=sys.stderr)
    else:
        print(f"{path}:{line}: warning: {reason}", file=sys.stderr)


def summary(result):
    rows = defaultdict(Counter)
    for fn in result.functions.values():
        row = rows[component(fn.filename)]
        row["functions"] += 1
        for metric, limit in LIMITS.items():
            row[metric] += getattr(fn, metric) > limit
    yield f"| Component | Functions | NLOC > {LIMITS['nloc']} | CCN > {LIMITS['cyclomatic_complexity']} |"
    yield "| --- | ---: | ---: | ---: |"
    for name, row in sorted(rows.items()) + [("Total", sum(rows.values(), Counter()))]:
        yield f"| {name} | {row['functions']} | {row['nloc']} | {row['cyclomatic_complexity']} |"
    yield ""
    duplicate_count = sum(len(locations) > 1 for locations in result.blocks.values())
    yield f"Repeated {BLOCK_LINES}-line windows: {duplicate_count}. Cross-module includes: {len(result.imports)}."
    yield ""
    yield "### Highest complexity (advisory)"
    for fn in sorted(result.functions.values(), key=lambda f: -f.cyclomatic_complexity)[:5]:
        yield f"- `{fn.filename}:{fn.start_line}` {fn.name} (CCN {fn.cyclomatic_complexity}, NLOC {fn.nloc})"


def git(*args):
    return subprocess.check_output(["git", *args])


def tree(revision):
    roots = git("ls-tree", "--name-only", revision, "--", "modules", "include", "tools").decode().splitlines()
    if not roots:
        raise ValueError(f"{revision}: missing production source directories")
    with zipfile.ZipFile(io.BytesIO(git("archive", "--format=zip", revision, *roots))) as archive:
        return {name: archive.read(name) for name in archive.namelist() if SOURCES.fullmatch(name)}


def worktree():
    names = git("ls-files", "-co", "--exclude-standard", "-z", "--", "modules", "include", "tools")
    sources = {}
    for name in names.decode().split("\0"):
        if not SOURCES.fullmatch(name):
            continue
        path = Path(name)
        if path.is_symlink():
            raise ValueError(f"expected regular source file: {name}")
        if path.is_file():
            sources[name] = path.read_bytes()
    return sources


def history(revision):
    raw = git("log", "--no-merges", "--no-renames", "--format=%x00%s", "--name-only",
              revision, "--", "modules/*/src/*", "tools/*/src/*", "include").decode()
    commits = []
    for entry in raw.split("\0"):
        if not entry:
            continue
        subject, *paths = entry.splitlines()
        files = sorted({p for p in paths if SOURCES.fullmatch(p)})
        if files:
            commits.append((subject.lower().startswith("fix"), files))
        if len(commits) == 200:
            break
    return commits


def hotspots(commits, changed):
    yield "### Change history (advisory)"
    for label, group in (("Latest", commits[:100]), ("Previous", commits[100:])):
        if group:
            single = sum(len({component(p) for p in paths}) == 1 for _, paths in group)
            size = statistics.median(len(paths) for _, paths in group)
            yield f"- {label} {len(group)} commits: {single} in one component, median {size:g} files."
    touches, fixes, pairs = Counter(), Counter(), Counter()
    for fix, paths in commits[:100]:
        touches.update(paths)
        if fix:
            fixes.update(paths)
        pairs.update(combinations(paths, 2))
    for path in sorted(changed, key=lambda p: (-touches[p], p))[:10]:
        yield f"- Changed: `{path}` ({touches[path]} prior touches, {fixes[path]} fix subjects)."
    for (a, b), count in pairs.most_common(3):
        yield f"- Changed together {count} times: `{a}` and `{b}`."


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    mode = parser.add_mutually_exclusive_group(required=True)
    mode.add_argument("--base", help="compare the current checkout with this commit")
    mode.add_argument("--snapshot", help="report a single commit without comparing")
    args = parser.parse_args()
    os.chdir(Path(__file__).resolve().parents[1])
    ref = args.base if args.base is not None else args.snapshot
    if not ref:
        parser.error("a valid Git revision is required")
    revision = git("rev-parse", "--verify", "--end-of-options", ref + "^{commit}").decode().strip()
    base = tree(revision)
    before = scan(base)
    if args.snapshot:
        print("\n".join(summary(before)))
        return 0

    current = worktree()
    changed = {p for p in base.keys() | current.keys() if base.get(p) != current.get(p)}
    after = scan(current) if changed else before
    findings = compare(before, after, changed, exact_moves(base, current))
    report = [f"## Maintainability vs `{revision[:12]}`", "",
              f"{len(changed)} production files changed, {len(findings.failures)} blocking regressions, "
              f"{len(findings.warnings)} warnings.", "",
              *summary(after), "", *hotspots(history(revision), changed)]
    for path, line, reason in findings.failures:
        print(f"{path}:{line}: {reason}", file=sys.stderr)
    for warning in findings.warnings:
        emit_warning(*warning)
    for title, items in (("Blocking regressions", findings.failures), ("Warnings", findings.warnings)):
        if items:
            report.extend(["", f"### {title}", ""])
            report.extend(f"- `{p}:{n}` {reason}" for p, n, reason in items[:30])
    print("\n".join(report))
    return int(bool(findings.failures))


if __name__ == "__main__":
    try:
        sys.exit(main())
    except (ValueError, subprocess.CalledProcessError) as exc:
        sys.exit(f"Maintainability scan failed: {exc}")
