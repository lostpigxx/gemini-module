"""Offline single-module packaging. Only pack() loads code, from a trusted native build."""
import argparse
import gzip
import hashlib
import io
import json
import os
from pathlib import Path
import platform
import re
import subprocess
import tarfile

from module_versions_test import ROOT, check_runtime, version_number, version_rows


FORMATS = {
    "bitmap": {"rdb_version"},
    "bloom": {name + "_rdb_version" for name in ("bf", "cf", "cms", "topk", "tdigest")},
    "json": {"binary_rdb_version", "compat_rdb_version"},
}
MACHINES = {"linux-x86_64": 62, "linux-arm64": 183}
# A separate reviewed decision must pin the digest of the D1 report for each (tag, commit).
# Never infer approval from eligibility, the input directory, an environment variable or a CLI switch.
APPROVED_REPORTS = {}


def require(condition, message):
    if not condition:
        raise ValueError(message)


def digest(data):
    return hashlib.sha256(data).hexdigest()


def encode(record):
    return (json.dumps(record, indent=2, sort_keys=True) + "\n").encode()


def identity(module, commit):
    require(re.fullmatch("[0-9a-f]{40}", commit) and commit != "0" * 40, "expected full commit")
    rows = [r for r in version_rows() if r["module"] == module and r["acceptance_eligible"] == "true"]
    require(len(rows) == 1, "module ineligible for acceptance")
    row, = rows
    version_number(row["version"])
    return {"module": module, "version": row["version"], "git_sha": commit, "stability": row["stability"],
            "library": row["library"], "acceptance_eligible": True}


def filename(target, system):
    require(system in MACHINES, "unexpected platform")
    return "gemini-{module}-{version}-{git_sha}-".format(**target) + system + ".tar.gz"


def documents(target):
    readme = ROOT / "modules" / ("gemini-" + target["module"]) / "README.md"
    paths = {"README.md": readme, "LICENSE": ROOT / "LICENSE", "GUIDE.md": ROOT / "ci/package-guide.md"}
    docs = {name: path.read_bytes() for name, path in paths.items()}
    require(all(data.strip() for data in docs.values()), "empty documentation")
    return docs


def check_elf(library, system):
    # ELF64, little endian, ET_DYN. Verify e_machine independently of filenames and build metadata.
    require(library[:6] == b"\x7fELF\x02\x01" and library[16:18] == b"\x03\x00" and
            int.from_bytes(library[18:20], "little") == MACHINES[system], "library architecture mismatch")


def tarball(files):
    buffer = io.BytesIO()
    with gzip.GzipFile(fileobj=buffer, mode="wb", mtime=0) as stream:
        with tarfile.open(fileobj=stream, mode="w", format=tarfile.USTAR_FORMAT) as archive:
            for name, data in files.items():
                entry = tarfile.TarInfo(name)
                entry.mode = 0o755 if name.endswith('.so') else 0o644
                entry.size = len(data)
                archive.addfile(entry, io.BytesIO(data))
    return buffer.getvalue()


def inspect_archive(data, target, system):
    """Inspect bytes without extracting paths or executing any archive contents."""
    docs = documents(target)
    expected = {*docs, target["library"], "manifest.json"}
    files = {}
    with tarfile.open(fileobj=io.BytesIO(data), mode="r:gz") as archive:
        for member in archive:
            require(member.name in expected and member.name not in files and member.type == tarfile.REGTYPE
                    and not member.pax_headers and not member.linkname and member.size > 0, "unexpected member")
            mode = 0o755 if member.name == target["library"] else 0o644
            require(member.mode == mode, "incorrect member permissions")
            files[member.name] = archive.extractfile(member).read()
    require(files.keys() == expected, "incomplete archive")
    require(all(files[name] == body for name, body in docs.items()), "wrong package documentation")
    library = files[target["library"]]
    check_elf(library, system)
    manifest = json.loads(files["manifest.json"])
    expected = dict(target, platform=system, sha256=digest(library), build_type="Release",
                    build_kind="development" if target["stability"] == "unstable" else "release",
                    version_num=version_number(target["version"]))
    for field, value in expected.items():
        require(type(manifest.get(field)) is type(value) and manifest[field] == value, f"wrong {field}")
    require(files["manifest.json"] == encode(manifest), "ambiguous manifest")
    for key in ("compiler", "cmake"):
        require(manifest["tools"][key].strip(), "missing build tools")
    require(manifest["formats"].keys() == FORMATS[target["module"]] and
            all(re.fullmatch("[0-9]+", v) for v in manifest["formats"].values()), "missing formats")
    dependencies = manifest["dependencies"]
    require(isinstance(dependencies, list) and dependencies and all(dependencies), "missing dependencies")
    return manifest


def report(target, system, data):
    return encode(dict(target, platform=system, archive_sha256=digest(data), check="single-module-load", result="pass"))


def write_new(path, data):
    with path.open("xb") as stream:
        stream.write(data)


def pack(build, target, system, directory):
    """Load one locally built library, then check the resulting archive before recording its digest."""
    machine = {"aarch64": "linux-arm64", "x86_64": "linux-x86_64"}.get(platform.machine())
    require(platform.system() == "Linux" and machine == system, "native Linux build required")
    path = build.resolve() / target["library"]
    library = path.read_bytes()
    check_elf(library, system)
    manifest, formats, _ = check_runtime(path.parent, module=target["module"])[target["module"]]
    dynamic = subprocess.check_output(["readelf", "-d", path], text=True, env=dict(os.environ, LC_ALL="C"))
    needed = re.findall(r"\(NEEDED\).*?\[([^\]]+)\]", dynamic)
    manifest.update(platform=system, formats=formats, dependencies=sorted(needed))
    files = {path.name: library, "manifest.json": encode(manifest), **documents(target)}
    data = tarball(files)
    inspect_archive(data, target, system)
    name = filename(target, system)
    directory.mkdir(parents=True, exist_ok=True)
    write_new(directory / name, data)
    write_new(directory / (name + ".report.json"), report(target, system, data))
    print(digest(data), name)
    return digest(data)


def verify(directory, target, system, expected_sha256):
    """Return exactly the bytes checked against the independently obtained digest."""
    name = filename(target, system)
    data = (directory / name).read_bytes()
    require(digest(data) == expected_sha256, "archive digest mismatch")
    require((directory / (name + ".report.json")).read_bytes() == report(target, system, data),
            "missing or mismatched package verification")
    inspect_archive(data, target, system)
    return data


def handoff(directory, target, tag, output):
    """Prepare an exclusive local destination only. No build, packaging, tag or network operations."""
    require(tag == "{module}/v{version}".format(**target), "expected exact module tag")
    decision = (directory / "D1.json").read_bytes()
    require(digest(decision) == APPROVED_REPORTS.get((tag, target["git_sha"])), "D1 report not approved")
    require(target["stability"] == "stable", "unstable module")
    hashes = json.loads(decision)["archives"]
    require(hashes.keys() == MACHINES.keys(), "both native platforms required")
    require(decision == encode(dict(target, archives=hashes, result="accepted")), "wrong D1 report")
    checked = {filename(target, system): verify(directory, target, system, sha) for system, sha in hashes.items()}
    stage_new(output / tag, checked)


def stage_new(destination, checked):
    destination.mkdir(parents=True, exist_ok=False)
    for name, data in checked.items():
        write_new(destination / name, data)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("module")
    parser.add_argument("commit")
    parser.add_argument("directory", type=Path)
    commands = parser.add_subparsers(dest="action", required=True)
    create = commands.add_parser("pack")
    create.add_argument("platform", choices=MACHINES)
    create.add_argument("build", type=Path)
    check = commands.add_parser("verify")
    check.add_argument("platform", choices=MACHINES)
    check.add_argument("sha256")
    stage = commands.add_parser("handoff", help="disabled until a reviewed D1 report is pinned")
    stage.add_argument("tag")
    stage.add_argument("output", type=Path)
    args = parser.parse_args()
    target = identity(args.module, args.commit)
    if args.action == "pack":
        pack(args.build, target, args.platform, args.directory)
    elif args.action == "verify":
        print(digest(verify(args.directory, target, args.platform, args.sha256)), filename(target, args.platform))
    else:
        handoff(args.directory, target, args.tag, args.output)


if __name__ == "__main__":
    main()
