"""Run the offline archive contract against this runner's real Release build."""
import io
import json
from pathlib import Path
import re
import sys
import tarfile
import tempfile
from unittest import TestCase

import module_package as package


test = TestCase()


def check_workflows():
    workflows = package.ROOT / ".github/workflows"
    release = (workflows / "release.yml").read_text()
    assert "workflow_dispatch:" in release and not re.search(r"^  (push|pull_request):", release, re.M)
    assert "github.ref_type == 'branch'" in release and "uses: ./.github/workflows/ci.yml" in release
    for name in ("release.yml", "ci.yml"):
        text = (workflows / name).read_text()
        assert "contents: read" in text and "contents: write" not in text
        assert "action-gh-release" not in text


def check_contents(target, system, data):
    with tarfile.open(fileobj=io.BytesIO(data), mode="r:gz") as archive:
        files = {m.name: archive.extractfile(m).read() for m in archive}
        mode = archive.getmember(target["library"]).mode
    lib = target["library"]
    test.assertEqual(files.keys(), {lib, "README.md", "LICENSE", "GUIDE.md", "manifest.json"})
    manifest = json.loads(files["manifest.json"])
    # Only load a freshly built, verified package. Never run code from the negative cases.
    with tempfile.TemporaryDirectory() as directory:
        path = Path(directory) / lib
        path.write_bytes(files[lib])
        path.chmod(mode)
        path.with_suffix(".so.json").write_bytes(files["manifest.json"])
        _, formats, _ = package.check_runtime(path.parent, module=target["module"])[target["module"]]
        test.assertEqual(formats, manifest["formats"])
    other = next(p for p in package.MACHINES if p != system)
    with test.assertRaisesRegex(ValueError, "architecture"):
        package.inspect_archive(data, target, other)

    def reject(members, reason):
        with test.assertRaisesRegex(ValueError, reason):
            package.inspect_archive(package.tarball(members), target, system)

    for name in files:
        reject({k: v for k, v in files.items() if k != name}, "incomplete")
    reject({**files, "gemini_graph.so": files[lib]}, "unexpected")
    reject({**files, lib: files[lib] + b"!"}, "wrong sha256")
    reject({**files, "README.md": b"wrong docs"}, "documentation")
    for key, value in (("git_sha", "unknown"), ("module", "graph"), ("version", "1.0.0-rc1"),
                       ("platform", other), ("build_kind", "release"), ("acceptance_eligible", False),
                       ("formats", {}), ("tools", {"compiler": ""}), ("dependencies", [])):
        changed = package.encode({**manifest, key: value})
        reject({**files, "manifest.json": changed}, "wrong|missing")


def check_reports(target, system, data, directory):
    name = package.filename(target, system)
    verified = package.digest(data)
    path = directory / name
    report = directory / (name + ".report.json")
    path.write_bytes(data)
    with test.assertRaises(FileNotFoundError):
        package.verify(directory, target, system, verified)
    report.write_bytes(package.report(target, system, data + b"x"))
    with test.assertRaisesRegex(ValueError, "verification"):
        package.verify(directory, target, system, verified)
    path.write_bytes(data + b"x")
    with test.assertRaisesRegex(ValueError, "digest"):
        package.verify(directory, target, system, verified)
    path.write_bytes(data)
    report.write_bytes(package.report(target, system, data))
    checked = package.verify(directory, target, system, verified)
    destination = directory / "copy"
    package.stage_new(destination, {name: checked})
    with test.assertRaises(FileExistsError):
        package.stage_new(destination, {name: b"overwrite"})
    test.assertEqual((destination / name).read_bytes(), data)
    with test.assertRaises(FileExistsError):
        package.write_new(path, b"overwrite")
    tag = "{module}/v{version}".format(**target)
    for wrong in (tag.split("/")[1], tag + "-rc1", tag + "+1", tag + ".0", "graph/v1.0.0", tag + "1"):
        with test.assertRaisesRegex(ValueError, "exact module tag"):
            package.handoff(directory, target, wrong, destination)
    with test.assertRaises(FileNotFoundError):
        package.handoff(directory, target, tag, destination)
    (directory / "D1.json").write_bytes(package.encode(dict(target, archives={system: verified}, result="accepted")))
    with test.assertRaisesRegex(ValueError, "not approved"):
        package.handoff(directory, target, tag, destination)


def check_swapped_library(build, sha, system):
    # A matching file digest alone cannot prove module identity.
    with tempfile.TemporaryDirectory() as directory:
        path = Path(directory)
        wrong = (build / "gemini_json.so").read_bytes()
        manifest = json.loads((build / "gemini_bitmap.so.json").read_text())
        manifest["sha256"] = package.digest(wrong)
        (path / "gemini_bitmap.so").write_bytes(wrong)
        (path / "gemini_bitmap.so").chmod(0o755)
        (path / "gemini_bitmap.so.json").write_bytes(package.encode(manifest))
        with test.assertRaisesRegex(AssertionError, "GeminiJSON"):
            package.pack(path, package.identity("bitmap", sha), system, path / "rejected")


def run(build, system, sha, output, selected=""):
    check_workflows()
    for invalid in ("unknown", "0" * 40, sha[:12]):
        with test.assertRaisesRegex(ValueError, "full commit"):
            package.identity("bitmap", invalid)
    for row in package.version_rows():
        if row["module"] not in package.FORMATS:
            with test.assertRaisesRegex(ValueError, "ineligible"):
                package.identity(row["module"], sha)
    if not selected:
        check_swapped_library(Path(build), sha, system)
    for module in [selected] if selected else package.FORMATS:
        target = package.identity(module, sha)
        digest = package.pack(Path(build), target, system, Path(output))
        data = package.verify(Path(output), target, system, digest)
        check_contents(target, system, data)
        with tempfile.TemporaryDirectory() as directory:
            check_reports(target, system, data, Path(directory))
        print(f"PASS {module} {system} archive, report, rejection and byte-preservation checks")


if __name__ == "__main__":
    run(*sys.argv[1:])
