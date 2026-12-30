"""Cross-check all nine linked modules, including disposable incremental builds."""
import csv
import hashlib
import json
import os
from pathlib import Path
import re
import socket
import subprocess
import sys
import tempfile

from soak_resp import RespClient
from soak_server import SoakServer


ROOT = Path(__file__).resolve().parents[1]
SOURCE = "ci/module-versions.csv"


def version_number(version):
    if not re.fullmatch(r"(0|[1-9]\d{0,5})(\.(0|[1-9]\d?)){2}", version, re.ASCII):
        raise ValueError("invalid version")
    major, minor, patch = map(int, version.split("."))
    number = major * 10000 + minor * 100 + patch
    if number > 2147483647:
        raise ValueError("version overflows module number")
    return number


def check_module(row, build, registered, server):
    library = build / row["library"]
    number = version_number(row["version"])
    module = registered[str(library)]
    name = module["name"]
    assert name.lower() == "gemini" + row["module"], module
    assert module["ver"] == number, (name, number, module)

    manifest = json.loads(library.with_suffix(".so.json").read_text())
    for key in ("module", "library", "version", "stability"):
        assert manifest[key] == row[key], (row, manifest)
    assert manifest["version_num"] == number, manifest
    assert manifest["acceptance_eligible"] is (row["acceptance_eligible"] == "true"), manifest
    assert manifest["stability"] == "unstable" and manifest["build_kind"] == "development", manifest
    assert re.fullmatch(r"unknown|[0-9a-f]{40}", manifest["git_sha"]), manifest
    assert manifest["sha256"] == hashlib.sha256(library.read_bytes()).hexdigest(), manifest

    lines = server.client.cmd("INFO", name).splitlines()
    fields = dict(line[len(name) + 1:].split(":", 1) for line in lines if line.startswith(name + "_"))
    for key in ("version", "git_sha", "stability", "build_kind", "build_type"):
        assert fields[key] == manifest[key], (name, key, fields[key], manifest)
    identity = f'{name} v{row["version"]} (unstable, development, {manifest["build_type"]}, git={manifest["git_sha"]})'
    assert identity in server.log.read_text(), identity
    formats = {k: v for k, v in fields.items() if k.endswith("rdb_version") or k == "aux_version"}
    assert len(formats) == {"bloom": 5, "json": 2, "search": 2}.get(row["module"], 1), (name, formats)
    print(identity, number, formats, manifest["sha256"])
    return manifest, formats, library.stat().st_mtime_ns


def version_rows(source=ROOT):
    if not __debug__:
        raise RuntimeError("Python assertions are disabled")
    with (source / SOURCE).open() as stream:
        rows = list(csv.DictReader(stream))
    assert len(rows) == len({row["module"] for row in rows}) == 9
    assert all(row["library"] == f'gemini_{row["module"]}.so' for row in rows)
    assert {row["module"] for row in rows if row["acceptance_eligible"] == "true"} == {"bitmap", "bloom", "json"}
    return rows


def check_runtime(build, source=ROOT, module=None):
    rows = version_rows(source)
    if module is not None:
        rows = [row for row in rows if row["module"] == module]
        assert len(rows) == 1, module
    with tempfile.TemporaryDirectory() as directory:
        with socket.socket() as sock:
            sock.bind(("127.0.0.1", 0))
            port = sock.getsockname()[1]
        command = [os.environ.get("VALKEY_SERVER_BIN", "valkey-server"), "--port", str(port),
                   "--dir", directory, "--save", ""]
        if any(row["module"] == "crdt" for row in rows):
            command.extend(["--GeminiCRDT.site-id", "versions"])
        for row in rows:
            command.extend(["--loadmodule", str(build / row["library"])])
        server = SoakServer(command, port, directory, RespClient, timeout=15)
        try:
            if module is not None:
                assert "valkey_version:9.1.5" in server.client.cmd("INFO", "SERVER").splitlines()
            modules = [dict(zip(item[::2], item[1::2])) for item in server.client.cmd("MODULE", "LIST")]
            registered = {item["path"]: item for item in modules if item["name"].startswith("Gemini")}
            assert len(registered) == len(rows), registered
            return {row["module"]: check_module(row, build, registered, server) for row in rows}
        finally:
            server.stop()


def prepare_source(source):
    for item in ("CMakeLists.txt", "cmake", "modules", "include", "tests"):
        (source / item).symlink_to(ROOT / item)
    path = source / SOURCE
    path.parent.mkdir()
    path.write_text((ROOT / SOURCE).read_text())
    return path


def check_git_head(source):
    prepare_source(source)
    build = source / "build"
    # Keep Git commands, including those run by Ninja, independent of the caller's checkout and config.
    env = {key: value for key, value in os.environ.items() if not key.startswith("GIT_")}
    env.update(GIT_CONFIG_NOSYSTEM="1", GIT_CONFIG_GLOBAL=os.devnull, HOME=str(source), XDG_CONFIG_HOME=str(source))

    def git(*args):
        command = ["git", "-c", "user.name=Test", "-c", "user.email=test@example.org", *args]
        return subprocess.check_output(command, cwd=source, env=env, text=True).strip()

    git("init", "--quiet", "--template=")
    git("add", SOURCE)
    for step in range(3):
        git("commit", "--quiet", "--allow-empty", "-m", f"Build {step}")
        head = git("rev-parse", "HEAD")
        if step == 0:
            subprocess.run(["cmake", "-G", "Ninja", "-B", build], cwd=source, env=env, check=True)
        # Ninja regenerates from the build directory after each HEAD change.
        subprocess.run(["cmake", "--build", ".", "-j3"], cwd=build, env=env, check=True)
        for name, (manifest, _, _) in check_runtime(build, source).items():
            assert manifest["git_sha"] == head, (step, name, head, manifest["git_sha"])
            header = build / "modules" / f"gemini-{name}" / "generated" / "gemini_version.h"
            assert head in header.read_text(), (step, header, head)


def check_rebuild(source):
    path = prepare_source(source)
    original = path.read_text()
    build = source / "build"
    sha = "abcdef01" * 5
    configure = ["cmake", "-S", source, "-B", build, "-G", "Ninja", "-DGEMINI_MODULE_GIT_SHA=" + sha]
    compile_all = ["cmake", "--build", build, "-j3"]
    subprocess.run(configure, check=True)
    subprocess.run(compile_all, check=True)
    before = check_runtime(build, source)
    assert all(m["git_sha"] == sha and m["build_type"] == "Release" for m, _, _ in before.values())

    # Rely on CMake's automatic regeneration, without reconfiguring by hand.
    row = next(line for line in original.splitlines() if line.startswith("json,"))
    version = row.split(",")[2]
    for new, number in (("1.99.99", 19999), ("2.0.0", 20000), ("214748.36.47", 2147483647)):
        path.write_text(original.replace(row, row.replace(version, new)))
        subprocess.run(compile_all, check=True)
        after = check_runtime(build, source)
        assert after["json"][0]["version_num"] == number
        assert after["json"][0]["sha256"] != before["json"][0]["sha256"]
        assert after["json"][1] == before["json"][1]
        for key in before.keys() - {"json"}:
            assert after[key] == before[key], (key, before[key], after[key])

    invalid = [row.replace(version, bad) for bad in (
        "", "1.0", "1.0.0-rc1", "01.0.0", "1.0.01", "1.0.100", "1.100.0", "214748.36.48", "99999999999999999999.0.0")]
    invalid.extend(["", row + "\n" + row, row.replace("unstable", "stable"), row.replace("json.so", "bloom.so"),
                    row + "\n" + row.replace("json", "extra")])
    for bad in invalid:
        path.write_text(original.replace(row, bad))
        result = subprocess.run(configure, capture_output=True, text=True)
        assert result.returncode and re.search("version|library|Unknown module", result.stderr), (bad, result.stderr)
    print(f"Rejected {len(invalid)} invalid version records")


if __name__ == "__main__":
    if not __debug__:
        sys.exit("Python assertions are disabled")
    if len(sys.argv) != 2:
        sys.exit("Usage: module_versions_test.py BUILD_DIR | --rebuild | --git-head")
    checks = {"--rebuild": check_rebuild, "--git-head": check_git_head}
    if sys.argv[1] in checks:
        with tempfile.TemporaryDirectory() as directory:
            checks[sys.argv[1]](Path(directory))
    else:
        check_runtime(Path(sys.argv[1]).resolve())
