#!/usr/bin/env python3
"""
Pre-flight compatibility checker for GeminiBloom mixed-version replication and
rollback to pre-1.5.3 (9670937 / v1.5.2) nodes.

Zero external dependencies (Python 3 standard library only).

Checks performed:
  1. Live server scan (--host / --port):
     - Audits GeminiBloom.cf-max-expansions, cf-initial-size, cf-bucket-size.
     - Scans all keys with SCAN + CF.SCANDUMP <key> 0 to inspect exact layer
       counts and per-layer byte sizes from CfWireHeader / CfWireLayerMeta:
         * numLayers > 1024:
             Incompatible with pre-1.5.3 RDB, BGREWRITEAOF, and full sync
             (1.5.2 hardcodes kCfMaxLayers = 1024 in CfDeserializeHeader /
             ReadCfChain).
         * layer0 dataSize > 32 MiB (33,554,432 bytes):
             Creation falls back to CF.RESERVE ... MAXEXPANSIONS, which 1.5.2
             rejects on online replication and incremental AOF replay.
         * any layer dataSize > 512 MiB:
             Exceeds default Redis proto-max-bulk-len during command-based AOF
             rewrite.
  2. AOF file / Redis 7 appendonlydir scan (--aof <path>):
     - Inspects .manifest + referenced base/incr AOF files (or a single .aof).
     - Flags any CF.RESERVE command containing MAXEXPANSIONS (rejected by 1.5.2).
     - Flags any CF.LOADCHUNK cursor-1 header with numLayers > 1024 (rejected
       by 1.5.2).
     - Notes if an RDB preamble is present in a base AOF file (recommending a
       live --host/--port scan to verify no key inside the RDB exceeds 1024
       layers).

Exit codes:
  0  - Safe for pre-1.5.3 mixed-version / rollback target
  2  - Incompatible keys, config, or AOF records detected
  1  - Usage / connection / I/O error

Usage:
  python3 ci/bloom_compat_precheck.py --host 127.0.0.1 --port 6379
  python3 ci/bloom_compat_precheck.py --aof /var/lib/redis/appendonlydir
  python3 ci/bloom_compat_precheck.py --host 127.0.0.1 --port 6379 --aof /var/lib/redis/appendonlydir
  python3 ci/bloom_compat_precheck.py --self-test
"""

import argparse
import os
import socket
import struct
import sys
import tempfile

LEGACY_MAX_LAYERS = 1024
REPLICATE_CHUNK_MAX_BYTES = 32 * 1024 * 1024
DEFAULT_PROTO_MAX_BULK_LEN = 512 * 1024 * 1024

CF_HEADER_FMT = "<QQIIIII"
CF_HEADER_SIZE = struct.calcsize(CF_HEADER_FMT)  # 36 bytes
CF_LAYER_META_FMT = "<QQ"
CF_LAYER_META_SIZE = struct.calcsize(CF_LAYER_META_FMT)  # 16 bytes


class RespError(Exception):
    pass


class RespClient:
    """Minimal RESP2 client using raw TCP sockets (zero external dependencies)."""

    def __init__(self, host, port, password=None, timeout=10.0):
        self.sock = socket.create_connection((host, port), timeout=timeout)
        self.buf = bytearray()
        if password:
            self.cmd("AUTH", password)

    def close(self):
        try:
            self.sock.close()
        except Exception:
            pass

    def _read_line(self):
        while True:
            idx = self.buf.find(b"\r\n")
            if idx != -1:
                line = bytes(self.buf[:idx])
                del self.buf[: idx + 2]
                return line
            chunk = self.sock.recv(65536)
            if not chunk:
                raise EOFError("Connection closed by server")
            self.buf.extend(chunk)

    def _read_exact(self, n):
        while len(self.buf) < n:
            chunk = self.sock.recv(65536)
            if not chunk:
                raise EOFError("Connection closed by server")
            self.buf.extend(chunk)
        data = bytes(self.buf[:n])
        del self.buf[:n]
        return data

    def _read_resp(self):
        line = self._read_line()
        prefix = line[:1]
        payload = line[1:]
        if prefix == b"+":
            return payload.decode("utf-8", errors="replace")
        if prefix == b"-":
            raise RespError(payload.decode("utf-8", errors="replace"))
        if prefix == b":":
            return int(payload)
        if prefix == b"$":
            length = int(payload)
            if length == -1:
                return None
            data = self._read_exact(length)
            crlf = self._read_exact(2)
            if crlf != b"\r\n":
                raise ValueError("Malformed RESP bulk string terminator")
            return data
        if prefix == b"*":
            count = int(payload)
            if count == -1:
                return None
            return [self._read_resp() for _ in range(count)]
        raise ValueError(f"Unsupported RESP reply prefix: {line!r}")

    def cmd(self, *args):
        parts = [f"*{len(args)}\r\n".encode()]
        for arg in args:
            raw = arg if isinstance(arg, bytes) else str(arg).encode("utf-8")
            parts.append(f"${len(raw)}\r\n".encode())
            parts.append(raw)
            parts.append(b"\r\n")
        self.sock.sendall(b"".join(parts))
        return self._read_resp()


def next_power_of_two(n):
    if n <= 1:
        return 1
    return 1 << (n - 1).bit_length()


def rounded_initial_layer_bytes(capacity, bucket_size):
    """Mirror cf_chain.cc BucketsForCapacity(capacity, bucketSize) * bucketSize."""
    if bucket_size <= 0:
        return 0
    buckets = capacity // bucket_size + (1 if capacity % bucket_size != 0 else 0)
    if buckets == 0:
        buckets = 1
    return next_power_of_two(buckets) * bucket_size


def parse_cf_wire_header(blob):
    """Parse CfWireHeader + CfWireLayerMeta[] produced by CF.SCANDUMP key 0."""
    if len(blob) < CF_HEADER_SIZE:
        raise ValueError(f"CF wire header too short: {len(blob)} < {CF_HEADER_SIZE}")
    (
        total_items,
        total_deleted,
        num_layers,
        bucket_size,
        max_iterations,
        expansion,
        max_expansions,
    ) = struct.unpack_from(CF_HEADER_FMT, blob, 0)
    expected = CF_HEADER_SIZE + num_layers * CF_LAYER_META_SIZE
    if len(blob) != expected:
        raise ValueError(
            f"CF wire header length mismatch: got {len(blob)}, expected {expected} "
            f"for {num_layers} layers"
        )
    layers = []
    offset = CF_HEADER_SIZE
    for _ in range(num_layers):
        num_buckets, data_size = struct.unpack_from(CF_LAYER_META_FMT, blob, offset)
        layers.append((num_buckets, data_size))
        offset += CF_LAYER_META_SIZE
    return {
        "total_items": total_items,
        "total_deleted": total_deleted,
        "num_layers": num_layers,
        "bucket_size": bucket_size,
        "max_iterations": max_iterations,
        "expansion": expansion,
        "max_expansions": max_expansions,
        "layers": layers,
    }


def check_cf_header_compat(key_label, hdr):
    """Return list of incompatibility issue strings for one parsed CF header."""
    issues = []
    num_layers = hdr["num_layers"]
    layers = hdr["layers"]
    if num_layers > LEGACY_MAX_LAYERS:
        issues.append(
            f"key={key_label!r}: numLayers={num_layers} > {LEGACY_MAX_LAYERS} "
            "(pre-1.5.3 RDB, BGREWRITEAOF, and full sync will reject this key)"
        )
    if layers:
        layer0_bytes = layers[0][1]
        max_layer_bytes = max(ds for _, ds in layers)
        if layer0_bytes > REPLICATE_CHUNK_MAX_BYTES:
            issues.append(
                f"key={key_label!r}: initial layer0 dataSize={layer0_bytes} bytes "
                f"(> {REPLICATE_CHUNK_MAX_BYTES} bytes / 32 MiB; creation replicates via "
                "CF.RESERVE ... MAXEXPANSIONS which pre-1.5.3 online replicas and "
                "incremental AOF reject)"
            )
        if max_layer_bytes > DEFAULT_PROTO_MAX_BULK_LEN:
            issues.append(
                f"key={key_label!r}: max layer dataSize={max_layer_bytes} bytes "
                f"(> {DEFAULT_PROTO_MAX_BULK_LEN} bytes default proto-max-bulk-len)"
            )
    return issues


def scan_live_server(host, port, password=None, scan_count=1000):
    issues = []
    warnings = []
    client = RespClient(host, port, password=password)
    try:
        # 1. Config checks
        def get_int_cfg(name):
            res = client.cmd("CONFIG", "GET", name)
            if isinstance(res, list) and len(res) == 2:
                val = res[1].decode() if isinstance(res[1], bytes) else str(res[1])
                return int(val)
            return None

        cf_max_exp = get_int_cfg("GeminiBloom.cf-max-expansions")
        cf_init_sz = get_int_cfg("GeminiBloom.cf-initial-size")
        cf_bkt_sz = get_int_cfg("GeminiBloom.cf-bucket-size")

        if cf_max_exp is not None and cf_max_exp > LEGACY_MAX_LAYERS:
            warnings.append(
                f"config: GeminiBloom.cf-max-expansions={cf_max_exp} > {LEGACY_MAX_LAYERS}; "
                "keys allowed to grow beyond 1024 layers will not load on pre-1.5.3 RDB/AOF rewrite"
            )
        if cf_init_sz is not None and cf_bkt_sz is not None:
            init_bytes = rounded_initial_layer_bytes(cf_init_sz, cf_bkt_sz)
            if init_bytes > REPLICATE_CHUNK_MAX_BYTES:
                issues.append(
                    f"config: default CF layer0 size is {init_bytes} bytes "
                    f"(cf-initial-size={cf_init_sz}, cf-bucket-size={cf_bkt_sz}) > 32 MiB; "
                    "new auto-created CFs will replicate CF.RESERVE ... MAXEXPANSIONS "
                    "and fail on pre-1.5.3 replicas"
                )

        # 2. Keyspace scan
        cursor = b"0"
        scanned_keys = 0
        cf_keys = 0
        while True:
            reply = client.cmd("SCAN", cursor, "COUNT", str(scan_count))
            cursor = reply[0]
            keys = reply[1]
            for raw_key in keys:
                scanned_keys += 1
                key_type = client.cmd("TYPE", raw_key)
                if key_type != "cuckoo_gf":
                    # Some Redis versions report generic module type name or custom type;
                    # probe CF.SCANDUMP only for non-core Redis types.
                    if key_type in ("string", "list", "set", "zset", "hash", "stream"):
                        continue
                try:
                    scandump = client.cmd("CF.SCANDUMP", raw_key, "0")
                except RespError as err:
                    msg = str(err)
                    if "WRONGTYPE" in msg or "does not exist" in msg:
                        continue
                    if "being loaded" in msg:
                        issues.append(
                            f"key={raw_key.decode('utf-8', errors='replace')!r}: "
                            "CF is mid-LOADCHUNK; complete loading before upgrade/rollback"
                        )
                        continue
                    raise
                cf_keys += 1
                hdr_blob = scandump[1]
                key_label = raw_key.decode("utf-8", errors="replace")
                hdr = parse_cf_wire_header(hdr_blob)
                issues.extend(check_cf_header_compat(key_label, hdr))

            if cursor == b"0":
                break
        return {
            "scanned_keys": scanned_keys,
            "cf_keys": cf_keys,
            "issues": issues,
            "warnings": warnings,
        }
    finally:
        client.close()


def _iter_resp_commands(fh):
    """Yield RESP array commands (list of bytes) from an AOF file object."""
    while True:
        pos = fh.tell()
        line = fh.readline()
        if not line:
            return
        if line in (b"\r\n", b"\n"):
            continue
        if not line.startswith(b"*"):
            raise ValueError(
                f"Unexpected AOF byte at offset {pos}: expected '*', got {line[:16]!r}"
            )
        argc = int(line[1:].strip())
        args = []
        for _ in range(argc):
            len_line = fh.readline()
            if not len_line.startswith(b"$"):
                raise ValueError(f"Malformed AOF bulk length: {len_line[:16]!r}")
            blen = int(len_line[1:].strip())
            data = fh.read(blen)
            if len(data) != blen:
                raise ValueError("Truncated AOF bulk argument")
            crlf = fh.read(2)
            if crlf != b"\r\n":
                raise ValueError("Malformed AOF bulk terminator")
            args.append(data)
        yield args


def scan_aof_file(path):
    """Scan a single AOF file (base or incr) for pre-1.5.3 incompatibilities."""
    issues = []
    warnings = []
    commands_checked = 0
    with open(path, "rb") as fh:
        head = fh.read(5)
        fh.seek(0)
        if head == b"REDIS":
            warnings.append(
                f"aof={path}: contains an RDB preamble; run --host/--port live scan "
                "before rollback to confirm no RDB CF key exceeds 1024 layers"
            )
            return {
                "file": path,
                "commands_checked": 0,
                "issues": issues,
                "warnings": warnings,
            }

        for cmd_args in _iter_resp_commands(fh):
            if not cmd_args:
                continue
            commands_checked += 1
            op = cmd_args[0].upper()
            if op == b"CF.RESERVE":
                upper_tokens = [a.upper() for a in cmd_args[3:]]
                if b"MAXEXPANSIONS" in upper_tokens:
                    key_label = (
                        cmd_args[1].decode("utf-8", errors="replace")
                        if len(cmd_args) > 1
                        else "<unknown>"
                    )
                    issues.append(
                        f"aof={path} key={key_label!r}: contains 'CF.RESERVE ... MAXEXPANSIONS' "
                        "(rejected by pre-1.5.3 with ERR unrecognized option)"
                    )
            elif op == b"CF.LOADCHUNK" and len(cmd_args) >= 4:
                try:
                    cursor = int(cmd_args[2])
                except ValueError:
                    cursor = -1
                if cursor == 1:
                    key_label = cmd_args[1].decode("utf-8", errors="replace")
                    hdr = parse_cf_wire_header(cmd_args[3])
                    if hdr["num_layers"] > LEGACY_MAX_LAYERS:
                        issues.append(
                            f"aof={path} key={key_label!r}: CF.LOADCHUNK header has "
                            f"numLayers={hdr['num_layers']} > {LEGACY_MAX_LAYERS} "
                            "(rejected by pre-1.5.3 with ERR corrupted header payload)"
                        )
    return {
        "file": path,
        "commands_checked": commands_checked,
        "issues": issues,
        "warnings": warnings,
    }


def resolve_aof_paths(target):
    """Resolve a single .aof file, a .manifest file, or an appendonlydir directory."""
    if os.path.isdir(target):
        manifests = sorted(
            f for f in os.listdir(target) if f.endswith(".manifest")
        )
        if manifests:
            manifest_path = os.path.join(target, manifests[0])
            return resolve_aof_paths(manifest_path)
        aofs = sorted(
            os.path.join(target, f) for f in os.listdir(target) if ".aof" in f
        )
        return aofs

    if target.endswith(".manifest"):
        base_dir = os.path.dirname(os.path.abspath(target))
        paths = []
        with open(target, "r", encoding="utf-8") as fh:
            for line in fh:
                tokens = line.strip().split()
                # Format: file <filename> seq <n> type <b|i|h>
                if len(tokens) >= 6 and tokens[0] == "file" and tokens[5] in ("b", "i"):
                    paths.append(os.path.join(base_dir, tokens[1]))
        return paths

    return [target]


def scan_aof_target(target):
    paths = resolve_aof_paths(target)
    if not paths:
        raise FileNotFoundError(f"No AOF files found at {target}")
    total_cmds = 0
    issues = []
    warnings = []
    for p in paths:
        res = scan_aof_file(p)
        total_cmds += res["commands_checked"]
        issues.extend(res["issues"])
        warnings.extend(res["warnings"])
    return {
        "files": paths,
        "commands_checked": total_cmds,
        "issues": issues,
        "warnings": warnings,
    }


def _build_cf_header(num_layers, layer_data_size, max_expansions=32):
    hdr = struct.pack(
        CF_HEADER_FMT, 0, 0, num_layers, 1, 20, 1, max_expansions
    )
    meta = b"".join(
        struct.pack(CF_LAYER_META_FMT, layer_data_size, layer_data_size)
        for _ in range(num_layers)
    )
    return hdr + meta


def _encode_resp(args):
    out = [f"*{len(args)}\r\n".encode()]
    for a in args:
        raw = a if isinstance(a, bytes) else str(a).encode()
        out.append(f"${len(raw)}\r\n".encode() + raw + b"\r\n")
    return b"".join(out)


def run_self_test():
    # 1. Power-of-two rounding boundary (32 MiB vs 64 MiB)
    assert rounded_initial_layer_bytes(33554432, 1) == 32 * 1024 * 1024
    assert rounded_initial_layer_bytes(33554433, 1) == 64 * 1024 * 1024

    # 2. Header compatibility checks across all 4 reviewer boundaries
    h1024 = parse_cf_wire_header(_build_cf_header(1024, 1, max_expansions=1025))
    assert check_cf_header_compat("multi1024", h1024) == []

    h1025 = parse_cf_wire_header(_build_cf_header(1025, 1, max_expansions=1025))
    issues_1025 = check_cf_header_compat("multi1025", h1025)
    assert len(issues_1025) == 1 and "numLayers=1025 > 1024" in issues_1025[0]

    h32m = parse_cf_wire_header(_build_cf_header(1, 32 * 1024 * 1024))
    assert check_cf_header_compat("large32m", h32m) == []

    h64m = parse_cf_wire_header(_build_cf_header(1, 64 * 1024 * 1024))
    issues_64m = check_cf_header_compat("large64m", h64m)
    assert len(issues_64m) == 1 and "32 MiB" in issues_64m[0]

    # 3. AOF scanner checks (clean vs MAXEXPANSIONS vs 1025-layer LOADCHUNK)
    with tempfile.TemporaryDirectory() as tmp:
        clean_aof = os.path.join(tmp, "clean.aof")
        with open(clean_aof, "wb") as f:
            f.write(_encode_resp(["CF.LOADCHUNK", "k1", "1", _build_cf_header(1, 1, 1025)]))
            f.write(_encode_resp(["CF.LOADCHUNK", "k1", "2", b"\x00"]))
            f.write(_encode_resp(["CF.INSERT", "k1", "NOCREATE", "ITEMS", "x"]))
        res_clean = scan_aof_target(clean_aof)
        assert res_clean["issues"] == [] and res_clean["commands_checked"] == 3

        bad_aof = os.path.join(tmp, "bad.aof")
        with open(bad_aof, "wb") as f:
            f.write(
                _encode_resp([
                    "CF.RESERVE", "large64m", "33554433",
                    "BUCKETSIZE", "1", "MAXITERATIONS", "1",
                    "EXPANSION", "1", "MAXEXPANSIONS", "1025",
                ])
            )
            f.write(_encode_resp(["CF.LOADCHUNK", "multi1025", "1", _build_cf_header(1025, 1, 1025)]))
        res_bad = scan_aof_target(bad_aof)
        assert len(res_bad["issues"]) == 2
        assert any("MAXEXPANSIONS" in s for s in res_bad["issues"])
        assert any("numLayers=1025 > 1024" in s for s in res_bad["issues"])

    print("PRECHECK SELF-TEST PASSED")


def main():
    parser = argparse.ArgumentParser(
        description="Pre-flight compatibility check for GeminiBloom mixed-version / 1.5.2 rollback."
    )
    parser.add_argument("--host", default=None, help="Redis/Valkey host for live keyspace & config scan")
    parser.add_argument("--port", type=int, default=6379, help="Redis/Valkey port (default: 6379)")
    parser.add_argument("--password", default=None, help="Optional AUTH password")
    parser.add_argument("--aof", default=None, help="Path to AOF file, .manifest, or appendonlydir")
    parser.add_argument("--self-test", action="store_true", help="Run built-in unit self-test and exit")
    args = parser.parse_args()

    if args.self_test:
        run_self_test()
        return

    if not args.host and not args.aof:
        parser.error("Provide at least one of --host or --aof (or --self-test)")

    all_issues = []
    all_warnings = []

    if args.host:
        res = scan_live_server(args.host, args.port, password=args.password)
        print(
            f"[LIVE] {args.host}:{args.port} — scanned {res['scanned_keys']} keys "
            f"({res['cf_keys']} CF keys), {len(res['issues'])} issues, {len(res['warnings'])} warnings"
        )
        all_issues.extend(res["issues"])
        all_warnings.extend(res["warnings"])

    if args.aof:
        res = scan_aof_target(args.aof)
        print(
            f"[AOF]  {args.aof} ({len(res['files'])} files, {res['commands_checked']} commands) — "
            f"{len(res['issues'])} issues, {len(res['warnings'])} warnings"
        )
        all_issues.extend(res["issues"])
        all_warnings.extend(res["warnings"])

    for w in all_warnings:
        print(f"  WARN:  {w}")
    for iss in all_issues:
        print(f"  ISSUE: {iss}")

    if all_issues:
        print("\nPRECHECK FAILED: NOT safe for pre-1.5.3 mixed-version replication / rollback.")
        print("Upgrade all replicas before promoting the new master, or migrate/remove flagged keys first.")
        sys.exit(2)

    print("\nPRECHECK PASSED: Safe for pre-1.5.3 compatibility checks.")


if __name__ == "__main__":
    main()
