"""Positive and negative controls for the incremental maintainability gate."""
import os
import shutil
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

import maintainability as gate

CPP = "modules/gemini-example/src/cmd.cc"
HEADER = "include/example.h"
RUST = "tools/crdt-syncer/src/lib.rs"


def function(name="Read", branches=0, lines=0):
    return (f"int {name}(int x) {{\n"
            + "  if (x > 0) --x;\n" * branches
            + "".join(f"  x += {i};\n" for i in range(lines))
            + "  return x;\n}\n").encode()


def compare(old, new):
    changed = {p for p in old.keys() | new.keys() if old.get(p) != new.get(p)}
    return gate.compare(gate.scan(old), gate.scan(new), changed, gate.exact_moves(old, new))


class MaintainabilityTest(unittest.TestCase):
    def test_scope(self):
        for name in [CPP, HEADER, RUST, "modules/new/src/sub/test.hpp"]:
            self.assertTrue(gate.SOURCES.fullmatch(name))
        for name in ["include/third_party/vendor.h", "modules/a/tests/test.cc", "ci/demo.py", "deps/code.cc"]:
            self.assertFalse(gate.SOURCES.fullmatch(name))

    def test_old_debt_can_shrink_and_move_down_the_file(self):
        old = {CPP: function(lines=185)}
        self.assertEqual(compare(old, old), gate.Findings())
        self.assertEqual(compare(old, {CPP: b"// offset\n\n" + function(lines=175)}), gate.Findings())

    def test_pure_move_does_not_grandfather_copies(self):
        source = function(lines=170)
        renamed = CPP.replace("cmd.cc", "renamed.cc")
        self.assertEqual(compare({CPP: source}, {renamed: source}), gate.Findings())
        warnings = compare({CPP: source}, {renamed: source, HEADER: source}).warnings
        self.assertEqual(sum("nloc new" in reason for _, _, reason in warnings), 1)

    def test_changed_signature_cannot_hide_a_new_overload(self):
        old = {CPP: function(lines=175)}
        extra = function(lines=160).replace(b"int x", b"long x")
        warnings = compare(old, {CPP: old[CPP] + extra}).warnings
        self.assertTrue(any("nloc new" in reason for _, _, reason in warnings))

    def test_parameter_rename_inherits_limits_but_cannot_hide_growth(self):
        old = {CPP: function(branches=26, lines=130)}
        renamed = old[CPP].replace(b"x", b"count")
        self.assertEqual(compare(old, {CPP: renamed}), gate.Findings())
        result = compare(old, {CPP: renamed.replace(b"return", b"if (count) ++count;\n  return")})
        self.assertIn("27 -> 28", result.failures[0][2])
        self.assertIn("159 -> 160", result.warnings[0][2])

    def test_parameter_rename_cannot_grandfather_another_type(self):
        old = {CPP: function(branches=26)}
        overload = function(branches=26).replace(b"int x", b"long x")
        for source in [overload, overload + old[CPP].replace(b"x", b"count")]:
            failures = compare(old, {CPP: source}).failures
            self.assertEqual(len(failures), 1)
            self.assertIn("cyclomatic_complexity new", failures[0][2])

    def test_rust_parameter_rename_preserves_the_type(self):
        body = b"fn read(x: i32) {\n" + b"  if x > 1 { return; }\n" * 26 + b"}\n"
        renamed = body.replace(b"x", b"value")
        self.assertEqual(compare({RUST: body}, {RUST: renamed}), gate.Findings())
        self.assertTrue(compare({RUST: body}, {RUST: renamed.replace(b"i32", b"u32")}).failures)

    def test_ambiguous_binding_keeps_exact_match_only(self):
        source = function(branches=26)
        extra = source.replace(b"x", b"count")
        new = b"#if ONE\n" + source + b"#else\n" + extra + b"#endif\n"
        result = compare({CPP: source}, {CPP: new})
        self.assertEqual(len(result.failures), 1)
        self.assertIn("cyclomatic_complexity new", result.failures[0][2])

    def test_growth_cannot_be_offset_by_an_unrelated_deletion(self):
        old = {CPP: function(lines=170) + function("Delete", branches=35)}
        result = compare(old, {CPP: function(lines=171)})
        self.assertFalse(result.failures)
        self.assertTrue(any("Read nloc" in reason for _, _, reason in result.warnings))

    def test_new_function_in_existing_file_and_new_header(self):
        old = {CPP: function()}
        for path in [CPP, HEADER]:
            new = {**old, path: old.get(path, b"") + function("Added", lines=151)}
            result = compare(old, new)
            self.assertFalse(result.failures)
            self.assertTrue(any("Added nloc new" in reason for _, _, reason in result.warnings))

    def test_150_effective_lines_are_allowed_and_151_only_warns(self):
        old = {CPP: function()}
        # The signature, return statement and closing brace occupy three lines.
        self.assertEqual(compare(old, {CPP: function(lines=147)}), gate.Findings())
        result = compare(old, {CPP: function(lines=148)})
        self.assertFalse(result.failures)
        self.assertEqual(len(result.warnings), 1)
        self.assertIn("-> 151", result.warnings[0][2])

    def test_branch_limit_and_growing_legacy_complexity(self):
        old = {CPP: function(branches=24)}
        self.assertEqual(compare({CPP: function()}, old), gate.Findings())
        for n in [24, 30]:
            errors = compare({CPP: function(branches=n)}, {CPP: function(branches=n + 1)}).failures
            self.assertTrue(any("cyclomatic_complexity" in reason for _, _, reason in errors))

    def test_rust_is_analyzed(self):
        body = b"fn select(x: i32) {\n" + b"  if x > 1 { return; }\n" * 26 + b"}\n"
        errors = compare({CPP: function()}, {CPP: function(), RUST: body}).failures
        self.assertTrue(any(p == RUST and "cyclomatic_complexity" in reason for p, _, reason in errors))

    def test_copy_from_unchanged_file_or_same_file(self):
        old = {CPP: function(lines=30)}
        copy = function("Other", lines=30).replace(b"  x +=", b"/* comment */  x+=")
        for path in [CPP, HEADER]:
            errors = compare(old, {**old, path: old.get(path, b"") + copy}).failures
            self.assertEqual(len(errors), 1)
            self.assertEqual(errors[0][0], path)
            self.assertIn("duplicate", errors[0][2])

    def test_existing_clones_are_not_a_pool_of_credits(self):
        old = {CPP: function(lines=30), HEADER: function("Other", lines=30)}
        self.assertEqual(compare(old, {**old, CPP: b"\n" + old[CPP]}), gate.Findings())
        self.assertTrue(compare(old, {**old, CPP: old[CPP] + function("Third", lines=30)}).failures)

    def test_deletions_only_joining_existing_lines_warn(self):
        source = function(lines=16) + function("Other", lines=16)
        old = {CPP: source.replace(b"x += 8;", b"--x;\n  x += 8;")}
        result = compare(old, {CPP: source})
        self.assertFalse(result.failures)
        self.assertIn("duplicate", result.warnings[0][2])
        # An unrelated edit does not turn a deletion into a newly written copy.
        self.assertFalse(compare(old, {CPP: source + function("Tiny")}).failures)
        # The same window with an actual third copy must still fail.
        result = compare(old, {CPP: source, HEADER: function("Third", lines=16)})
        self.assertTrue(any(p == HEADER and "duplicate" in reason for p, _, reason in result.failures))

    def test_private_dependency(self):
        old = {CPP: function()}
        for target in ["../../gemini-other/src/private.h", "modules/gemini-other/src/private.h"]:
            errors = compare(old, {CPP: f'#include "{target}"\n'.encode() + function()}).failures
            self.assertIn("private module", errors[0][2])
        self.assertFalse(compare(old, {CPP: b'#include "gemini_json_api.h"\n' + function()}).failures)

    def test_public_header_must_not_pull_in_private_code(self):
        old = {HEADER: function()}
        new = {HEADER: b'#include "../modules/gemini-other/src/private.h"\n' + function()}
        self.assertIn("private module", compare(old, new).failures[0][2])
        comment = b'/*\n#include "modules/gemini-other/src/private.h"\n*/\n'
        self.assertFalse(compare(old, {HEADER: comment + function()}).failures)

    def test_empty_selection_and_suppression_fail_closed(self):
        for files in [{}, {CPP: b"// #lizard forgive\n" + function()}]:
            with self.assertRaises(ValueError):
                gate.scan(files)


class CheckoutTest(unittest.TestCase):
    def test_comparison_uses_explicit_base_and_includes_untracked_sources(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            script = root / "ci" / "maintainability.py"
            script.parent.mkdir()
            shutil.copyfile(gate.__file__, script)
            source = root / CPP
            source.parent.mkdir(parents=True)
            source.write_bytes(function(lines=170))

            def git(*args):
                subprocess.run(["git", "-c", "user.name=Test", "-c", "user.email=test@example.org", *args],
                               cwd=root, check=True, capture_output=True)

            def run(ref, actions=False):
                env = dict(os.environ, GITHUB_ACTIONS="true" if actions else "false")
                return subprocess.run([sys.executable, script, "--base", ref], cwd=root,
                                      env=env, capture_output=True, text=True)

            git("init", "-q")
            git("add", CPP)
            git("commit", "-qm", "baseline")
            source.write_bytes(function(lines=165))
            git("commit", "-qam", "simplify")
            source.write_bytes(function(lines=167))
            self.assertIn("0 warnings", run("HEAD^").stdout)
            result = run("HEAD")
            self.assertEqual(result.returncode, 0)
            self.assertIn("warning: Read nloc", result.stderr)
            self.assertIn("### Warnings", result.stdout)
            result = run("HEAD", actions=True)
            self.assertEqual(result.returncode, 0)
            self.assertIn(f"::warning file={CPP},line=1::Read nloc", result.stderr)
            self.assertNotIn("::warning", result.stdout)
            self.assertNotEqual(run("missing-base").returncode, 0)

            # A length warning must never downgrade a simultaneous blocking failure.
            (source.parent / "new.cc").write_bytes(function("Double", branches=30))
            result = run("HEAD")
            self.assertEqual(result.returncode, 1)
            self.assertIn("Double cyclomatic_complexity", result.stderr)
            self.assertIn("warning: Read nloc", result.stderr)

            source.write_bytes(function(lines=165))
            (source.parent / "new.cc").write_bytes(function("Long", lines=155).replace(b"+=", b"-="))
            result = run("HEAD")
            self.assertEqual(result.returncode, 0)
            self.assertIn("warning: Long nloc new", result.stderr)


if __name__ == "__main__":
    unittest.main()
