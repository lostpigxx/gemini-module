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
        for name in [
            CPP,
            HEADER,
            RUST,
            "modules/new/src/sub/test.hpp",
            "include/search_match.hpp",
            "include/fuzzy_match.hpp",
            "include/fuzzy/match.h",
        ]:
            self.assertTrue(gate.SOURCES.fullmatch(name))
        for name in [
            "include/third_party/vendor.h",
            "include/mock_valkeymodule_io.h",
            "include/gemini_fuzz_env.h",
            "modules/a/tests/test.cc",
            "ci/demo.py",
            "deps/code.cc",
        ]:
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

    def test_rust_cfg_test_items_are_excluded_without_shifting_prod_lines(self):
        prod_before = b"fn before(x: i32) -> i32 { x + 1 }\n"
        test_helper = (
            b"#[cfg(test)]\n"
            b"pub fn test_array_helper(x: i32) -> [u8; 4] {\n"
            b'  let _s = "}";\n'
            b'  let _r = r#"}"#;\n'
            b"  let _c = '}';\n"
            b"  /* nested /* } */ comment */\n"
            + b"  if x > 1 { return [0; 4]; }\n" * 26
            + b"  [1; 4]\n"
            b"}\n"
        )
        dup_body = "".join(f"    let v{i} = x + {i};\n" for i in range(18)).encode()
        test_mod = (
            b"#[cfg(test)]\n"
            b"mod tests {\n"
            b"  use super::*;\n"
            b"  fn big_test(x: i32) {\n"
            + b"    if x > 1 { return; }\n" * 26
            + dup_body
            + b"  }\n"
            b"  fn big_test_dup(x: i32) {\n"
            + dup_body
            + b"  }\n"
            b"}\n"
        )
        prod_after = b"fn after(x: i32) {\n" + b"  if x > 1 { return; }\n" * 26 + b"}\n"
        base = {CPP: function(), RUST: prod_before}
        # Only adding #[cfg(test)] mod/fn blocks (even with high CCN or repeated test setup) must not fail or warn.
        self.assertEqual(
            compare(base, {**base, RUST: prod_before + test_helper + test_mod}),
            gate.Findings(),
        )
        # Production function after #[cfg(test)] must still fail and report its exact line number.
        combined = prod_before + test_helper + test_mod + prod_after
        expected_line = (prod_before + test_helper + test_mod).count(b"\n") + 1
        failures = compare(base, {**base, RUST: combined}).failures
        self.assertEqual(len(failures), 1)
        self.assertEqual(failures[0][:2], (RUST, expected_line))
        self.assertIn("after cyclomatic_complexity", failures[0][2])

    def test_rust_cfg_test_unsupported_syntax_falls_back_to_preserving_source(self):
        # Struct fields, enum variants (unit or struct-like), and non-mod/fn items must never swallow
        # outer delimiters or hide a following production function.
        price_body = "".join(f"  if x == {i} {{ return {i + 1}; }}\n" for i in range(26)).encode()
        price_fn = b"pub fn price(x: i32) -> i32 {\n" + price_body + b"  x\n}\n"
        cases = [
            (
                b"pub struct Config {\n"
                b"  #[cfg(test)]\n"
                b"  trace: bool,\n"
                b"  pub limit: u32,\n"
                b"}\n"
            ),
            (
                b"pub struct PubField {\n"
                b"  #[cfg(test)]\n"
                b"  pub trace: bool,\n"
                b"  pub limit: u32,\n"
                b"}\n"
            ),
            (
                b"pub enum Mode {\n"
                b"  #[cfg(test)]\n"
                b"  Debug,\n"
                b"  Prod,\n"
                b"}\n"
            ),
            (
                b"pub enum RichMode {\n"
                b"  #[cfg(test)]\n"
                b"  Debug { verbose: bool },\n"
                b"  Prod,\n"
                b"}\n"
            ),
        ]
        for prefix in cases:
            source = prefix + price_fn
            expected_line = prefix.count(b"\n") + 1
            stripped = gate.strip_rust_cfg_test(source.decode())
            self.assertEqual(stripped, source.decode())
            failures = compare({CPP: function()}, {CPP: function(), RUST: source}).failures
            self.assertEqual(len(failures), 1)
            self.assertEqual(failures[0][:2], (RUST, expected_line))
            self.assertIn("price cyclomatic_complexity", failures[0][2])

        # A bodyless trait method declaration #[cfg(test)] fn on_test(&self); must also fail closed.
        trait_case = b"pub trait Hook {\n  #[cfg(test)]\n  fn on_test(&self);\n}\n" + price_fn
        self.assertEqual(gate.strip_rust_cfg_test(trait_case.decode()), trait_case.decode())
        self.assertEqual(len(compare({CPP: function()}, {CPP: function(), RUST: trait_case}).failures), 1)

        # Unsupported #[cfg(test)] field followed by a regular #[cfg(test)] mod tests still strips mod tests
        # while keeping the struct field and trailing production function intact.
        test_mod = (
            b"#[cfg(test)]\nmod tests {\n  fn t(x: i32) {\n"
            + b"    if x > 0 { return; }\n" * 26
            + b"  }\n}\n"
        )
        mixed = cases[0] + test_mod + price_fn
        expected_line = (cases[0] + test_mod).count(b"\n") + 1
        failures = compare({CPP: function()}, {CPP: function(), RUST: mixed}).failures
        self.assertEqual(len(failures), 1)
        self.assertEqual(failures[0][:2], (RUST, expected_line))
        self.assertIn("price cyclomatic_complexity", failures[0][2])

        # An unclosed #[cfg(test)] mod block fails closed and preserves the original text.
        unclosed = "fn keep() {}\n#[cfg(test)]\nmod broken {\n  fn x() {}\n"
        self.assertEqual(gate.strip_rust_cfg_test(unclosed), unclosed)

        # Unbalanced generics in a #[cfg(test)] fn signature fail closed instead of stripping half a signature.
        unclosed_generic = (
            "#[cfg(test)]\n"
            "fn bad() -> Buffer<{9 + 9} {\n"
            "  panic!()\n"
            "}\n"
            "pub fn keep(x: i32) -> i32 { x }\n"
        )
        self.assertEqual(gate.strip_rust_cfg_test(unclosed_generic), unclosed_generic)

    def test_rust_cfg_test_const_generics_fn_matches_plain_generics_without_partial_strip(self):
        dup_body = "".join(f"  a[{i}] = {i};\n" for i in range(18)).encode()
        prod_after = b"pub fn after_const(x: i32) -> i32 {\n" + b"  if x > 0 { return x; }\n" * 26 + b"  x\n}\n"
        base_header = b"pub struct Buffer<const N: usize>([u8; N]);\n"

        def make_src(ret_type):
            src = base_header
            for name in ("one", "two"):
                src += (
                    b"#[cfg(test)]\n"
                    + f"fn fixture_{name}() -> {ret_type} {{\n".encode()
                    + b"  let mut a = [0u8; 18];\n"
                    + dup_body
                    + b"  Buffer(a)\n}\n"
                )
            return src

        plain = make_src("Buffer<18>")
        const_expr = make_src("Buffer<{9 + 9}>")
        nested_cmp = make_src("Vec<Buffer<{ 1 < 2 }>>")
        base = {CPP: function(), RUST: base_header}
        for variant in (plain, const_expr, nested_cmp):
            self.assertEqual(compare(base, {**base, RUST: variant}), gate.Findings())
            expected_line = variant.count(b"\n") + 1
            failures = compare(base, {**base, RUST: variant + prod_after}).failures
            self.assertEqual(len(failures), 1)
            self.assertEqual(failures[0][:2], (RUST, expected_line))
            self.assertIn("after_const cyclomatic_complexity", failures[0][2])

    def test_rust_non_pure_cfg_test_and_string_literals_are_not_stripped(self):
        # cfg(any(test, ...)) and cfg(not(test)) can compile into production builds and must stay gated.
        for attr in [b'#[cfg(any(test, feature = "bench"))]\n', b"#[cfg(not(test))]\n"]:
            body = attr + b"fn prod_like(x: i32) {\n" + b"  if x > 1 { return; }\n" * 26 + b"}\n"
            failures = compare({CPP: function()}, {CPP: function(), RUST: body}).failures
            self.assertEqual(len(failures), 1)
            self.assertIn("prod_like cyclomatic_complexity", failures[0][2])
        # A string literal mentioning #[cfg(test)] must not mask the following function.
        body = (
            b'const TAG: &str = "#[cfg(test)]";\n'
            b"fn real_prod(x: i32) {\n"
            + b"  if x > 1 { return; }\n" * 26
            + b"}\n"
        )
        failures = compare({CPP: function()}, {CPP: function(), RUST: body}).failures
        self.assertEqual(len(failures), 1)
        self.assertIn("real_prod cyclomatic_complexity", failures[0][2])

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
        with self.assertRaisesRegex(ValueError, "no production functions"):
            gate.scan({})
        # Include a clean companion file so suppression cannot hide behind an empty-scan error.
        for suppressed in [
            {HEADER: function(), CPP: b"// #lizard forgive\n" + function()},
            {HEADER: function(), CPP: b"/* GENERATED CODE */\n" + function()},
            {HEADER: function(), RUST: b"// GENERATED CODE\nfn ok() {}\n"},
        ]:
            with self.assertRaisesRegex(ValueError, "suppression markers"):
                gate.scan(suppressed)

    def test_suppression_marker_text_inside_string_literal_is_allowed(self):
        code = (
            b'const char* Describe() { return "GENERATED CODE and #lizard forgive"; }\n'
            + function()
        )
        self.assertEqual(compare({CPP: function()}, {CPP: code}), gate.Findings())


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

    def test_fuzzy_include_headers_are_gated_and_known_test_helpers_are_excluded(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            script = root / "ci" / "maintainability.py"
            script.parent.mkdir()
            shutil.copyfile(gate.__file__, script)
            source = root / CPP
            source.parent.mkdir(parents=True)
            source.write_bytes(function())

            def git(*args):
                subprocess.run(["git", "-c", "user.name=Test", "-c", "user.email=test@example.org", *args],
                               cwd=root, check=True, capture_output=True)

            git("init", "-q")
            git("add", CPP)
            git("commit", "-qm", "baseline")

            high_ccn = function("FuzzyMatch", branches=26)
            for rel in ["include/search_match.hpp", "include/fuzzy_match.hpp", "include/fuzzy/match.h"]:
                target = root / rel
                target.parent.mkdir(parents=True, exist_ok=True)
                target.write_bytes(high_ccn)
                result = subprocess.run([sys.executable, script, "--base", "HEAD"], cwd=root,
                                        capture_output=True, text=True)
                self.assertEqual(result.returncode, 1, rel)
                self.assertIn(f"{rel}:1: FuzzyMatch cyclomatic_complexity", result.stderr)
                target.unlink()

            for rel in ["include/mock_valkeymodule_io.h", "include/gemini_fuzz_env.h"]:
                target = root / rel
                target.parent.mkdir(parents=True, exist_ok=True)
                target.write_bytes(high_ccn)
                result = subprocess.run([sys.executable, script, "--base", "HEAD"], cwd=root,
                                        capture_output=True, text=True)
                self.assertEqual(result.returncode, 0, rel)
                self.assertIn("0 production files changed", result.stdout)
                target.unlink()


if __name__ == "__main__":
    unittest.main()
