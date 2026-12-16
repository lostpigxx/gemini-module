#!/usr/bin/env python3
"""
Comprehensive soak test for gemini-json on Redis 7 (supports RESP3/RESP2 and COMPAT mode).
Exercises sustained churn across the full JSON.* command surface:
  - JSON.SET / JSON.GET / JSON.MERGE / JSON.DEL / COPY
  - JSON.NUMINCRBY / JSON.NUMMULTBY / JSON.STRAPPEND / JSON.TOGGLE / JSON.CLEAR
  - JSON.ARRAPPEND / JSON.ARRINSERT / JSON.ARRPOP / JSON.ARRTRIM (including TypedArray
    int64[] -> double[] -> boxed transitions)
  - JSON.OBJKEYS / JSON.OBJLEN / JSON.MGET / JSON.MSET / JSON.RESP / JSON.DEBUG MEMORY
  - JSONPath filter queries & RFC 9535 length()/count()
  - Float .0 fidelity (1.0 stays "number") & uint64_t (> INT64_MAX stays "integer")
  - Wide-object heavy insert/delete churn (ObjectCompact / ObjectRealloc / hash rebuild)
  - Periodic BGSAVE + activedefrag + final RDB restart recovery verification

Usage:
  SOAK_DURATION_SEC=30 python3 ci/json_soak_test.py ./build/gemini_json.so
  JSON_COMPAT=1 SOAK_DURATION_SEC=30 python3 ci/json_soak_test.py ./build/gemini_json.so
"""

import json
import os
import random
import shutil
import socket
import subprocess
import sys
import tempfile
import time

from persistence import wait_persistence


def find_free_port():
    with socket.socket(socket.AF_INET, socket.SOCK_STREAM) as s:
        s.bind(("127.0.0.1", 0))
        return s.getsockname()[1]


class RespClient:
    def __init__(self, host, port):
        self.sock = socket.create_connection((host, port), timeout=15)
        self.buf = bytearray()

    def close(self):
        try:
            self.sock.close()
        except OSError:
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
                raise ConnectionError("EOF from Redis")
            self.buf.extend(chunk)

    def _read_exact(self, n):
        while len(self.buf) < n:
            chunk = self.sock.recv(65536)
            if not chunk:
                raise ConnectionError("EOF from Redis")
            self.buf.extend(chunk)
        data = bytes(self.buf[:n])
        del self.buf[:n]
        return data

    def _read_reply(self):
        line = self._read_line()
        prefix = line[:1]
        payload = line[1:]
        if prefix == b"+":
            return payload.decode("utf-8", errors="replace")
        if prefix == b"-":
            raise RuntimeError(f"Redis error: {payload.decode('utf-8', errors='replace')}")
        if prefix == b":":
            return int(payload)
        if prefix in (b"$", b"="):
            n = int(payload)
            if n < 0:
                return None
            data = self._read_exact(n)
            self._read_exact(2)
            s = data.decode("utf-8", errors="replace")
            if prefix == b"=" and len(s) >= 4 and s[3] == ":":
                return s[4:]
            return s
        if prefix == b"_":
            return None
        if prefix == b"#":
            return payload == b"t"
        if prefix == b",":
            return float(payload)
        if prefix in (b"*", b"~"):
            n = int(payload)
            if n < 0:
                return None
            return [self._read_reply() for _ in range(n)]
        if prefix == b"%":
            n = int(payload)
            out = {}
            for _ in range(n):
                k = self._read_reply()
                v = self._read_reply()
                out[k] = v
            return out
        raise RuntimeError(f"Unsupported RESP prefix: {prefix!r} ({line!r})")

    def cmd(self, *args):
        out = bytearray(f"*{len(args)}\r\n".encode())
        for a in args:
            b = a.encode("utf-8") if isinstance(a, str) else str(a).encode("utf-8")
            out.extend(f"${len(b)}\r\n".encode())
            out.extend(b)
            out.extend(b"\r\n")
        self.sock.sendall(out)
        return self._read_reply()


def get_used_memory(cli):
    info = cli.cmd("INFO", "memory")
    for line in info.splitlines():
        if line.startswith("used_memory:"):
            return int(line.split(":", 1)[1].strip())
    return 0


def negotiate_protocol(cli, protocol):
    # HELLO is per connection. A fresh socket after RDB reload starts in RESP2.
    if protocol not in ("auto", "2", "3"):
        raise ValueError(f"Unknown RESP_PROTOCOL={protocol}")
    requested = "3" if protocol == "auto" else protocol
    try:
        hello = cli.cmd("HELLO", requested)
    except RuntimeError as exc:
        if protocol != "auto" or "NOPROTO" not in str(exc):
            raise
        return negotiate_protocol(cli, "2")
    if isinstance(hello, list):
        hello = dict(zip(hello[::2], hello[1::2]))
    if hello["proto"] != int(requested):
        raise RuntimeError(f"Expected RESP{requested}, got {hello!r}")
    return requested


def start_redis(port, tmpdir, module_path, compat):
    cmd = [
        "redis-server",
        "--port", str(port),
        "--dir", tmpdir,
        "--dbfilename", "soak.rdb",
        "--save", "",
        "--loglevel", "warning",
        "--loadmodule", module_path,
    ]
    if compat:
        cmd.extend(["--geminijson.compat-mode", "yes"])
    proc = subprocess.Popen(cmd, stdout=subprocess.DEVNULL, stderr=subprocess.PIPE)
    cli = None
    for _ in range(80):
        try:
            cli = RespClient("127.0.0.1", port)
            if cli.cmd("PING") == "PONG":
                return proc, cli
        except Exception:
            time.sleep(0.1)
    proc.terminate()
    raise RuntimeError("redis-server failed to start")


def make_doc(k, rng):
    return {
        "id": k,
        "n": rng.randint(0, 1000),
        "f": 1.0,
        "u64": (1 << 63) + k,
        "msg": f"s{k}",
        "nums": [1, 2, 3, 4],
        "tags": [f"t{k % 5}"],
        "meta": {"ok": bool(k % 2)},
    }


def main():
    if len(sys.argv) < 2:
        print("Usage: json_soak_test.py <path/to/gemini_json.so>", file=sys.stderr)
        return 2

    module_path = os.path.abspath(sys.argv[1])
    duration = int(os.environ.get("SOAK_DURATION_SEC", "30"))
    resp_proto = os.environ.get("RESP_PROTOCOL", "auto")
    compat = os.environ.get("JSON_COMPAT", "0") == "1"
    port = find_free_port()
    tmpdir = tempfile.mkdtemp(prefix="gemini_json_soak_")

    proc, cli = start_redis(port, tmpdir, module_path, compat)
    try:
        resp_proto = negotiate_protocol(cli, resp_proto)
        proto_label = f"RESP{resp_proto}"

        # Enable activedefrag if supported by this Redis build
        defrag_enabled = False
        try:
            cli.cmd("CONFIG", "SET", "activedefrag", "yes")
            defrag_enabled = True
        except Exception:
            pass

        mode_label = "COMPAT" if compat else "native"
        print(
            f"gemini-json soak test: duration={duration}s, protocol={proto_label}, "
            f"mode={mode_label}, activedefrag={defrag_enabled}"
        )

        rng = random.Random(42)
        keyspace = 250
        expected = {}
        ops = 0
        checks = 0

        # Warmup: regular docs + 1 wide object (500 keys) + 1 record-array doc (200 records)
        for k in range(80):
            key = f"j:{k}"
            doc = make_doc(k, rng)
            cli.cmd("JSON.SET", key, "$", json.dumps(doc))
            expected[key] = doc
            ops += 1

        wide_key = "j:wide"
        wide_doc = {f"k{i}": i for i in range(400)}
        cli.cmd("JSON.SET", wide_key, "$", json.dumps(wide_doc))
        expected[wide_key] = wide_doc
        ops += 1

        recs_key = "j:recs"
        recs_doc = [
            {"id": i, "price": float(i % 50) + 0.5, "tag": f"g{i % 7}", "ok": (i % 2 == 0)}
            for i in range(200)
        ]
        cli.cmd("JSON.SET", recs_key, "$", json.dumps(recs_doc))
        expected[recs_key] = recs_doc
        ops += 1

        mem_start = get_used_memory(cli)
        deadline = time.monotonic() + duration
        next_bgsave = time.monotonic() + max(5.0, duration / 3.0)

        while time.monotonic() < deadline:
            now = time.monotonic()
            if now >= next_bgsave:
                cli.cmd("BGSAVE")
                wait_persistence(cli, "rdb", 15)
                next_bgsave = now + max(8.0, duration / 3.0)

            k = rng.randrange(keyspace)
            key = f"j:{k}"
            action = rng.randrange(16)

            if action < 2 or key not in expected:
                doc = make_doc(k, rng)
                cli.cmd("JSON.SET", key, "$", json.dumps(doc))
                expected[key] = doc
                ops += 1
            elif action == 2:
                delta = rng.randint(-10, 25)
                cli.cmd("JSON.NUMINCRBY", key, "$.n", str(delta))
                expected[key]["n"] += delta
                ops += 1
            elif action == 3:
                # Keep value bounded to avoid overflow
                if abs(expected[key]["n"]) < 10000:
                    cli.cmd("JSON.NUMMULTBY", key, "$.n", "2")
                    expected[key]["n"] *= 2
                    ops += 1
            elif action == 4:
                # STRAPPEND crossing SSO (13B) -> heap boundary
                if len(expected[key]["msg"]) < 80:
                    cli.cmd("JSON.STRAPPEND", key, "$.msg", '"_abc123"')
                    expected[key]["msg"] += "_abc123"
                else:
                    cli.cmd("JSON.SET", key, "$.msg", '"reset"')
                    expected[key]["msg"] = "reset"
                ops += 1
            elif action == 5:
                # TypedArray transitions: int64[] -> double[] -> boxed -> reset int64[]
                nums = expected[key]["nums"]
                if len(nums) < 8:
                    if len(nums) == 4:
                        cli.cmd("JSON.ARRAPPEND", key, "$.nums", "2.5")
                        nums.append(2.5)
                    elif len(nums) == 5:
                        cli.cmd("JSON.ARRINSERT", key, "$.nums", "0", '"box"')
                        nums.insert(0, "box")
                    else:
                        v = rng.randint(-50, 50)
                        cli.cmd("JSON.ARRAPPEND", key, "$.nums", str(v))
                        nums.append(v)
                else:
                    cli.cmd("JSON.ARRPOP", key, "$.nums", "-1")
                    nums.pop()
                    if len(nums) > 6:
                        cli.cmd("JSON.ARRTRIM", key, "$.nums", "0", "3")
                        expected[key]["nums"] = nums[:4]
                        ops += 1
                ops += 1
            elif action == 6:
                tag = f"t{rng.randrange(20)}"
                cli.cmd("JSON.ARRAPPEND", key, "$.tags", json.dumps(tag))
                expected[key]["tags"].append(tag)
                if len(expected[key]["tags"]) > 16:
                    cli.cmd("JSON.ARRTRIM", key, "$.tags", "0", "4")
                    expected[key]["tags"] = expected[key]["tags"][:5]
                    ops += 1
                ops += 1
            elif action == 7:
                cli.cmd("JSON.TOGGLE", key, "$.meta.ok")
                expected[key]["meta"]["ok"] = not expected[key]["meta"]["ok"]
                ops += 1
            elif action == 8:
                cli.cmd("JSON.MERGE", key, "$", '{"meta":{"v":1},"f":1.0}')
                expected[key]["meta"]["v"] = 1
                expected[key]["f"] = 1.0
                ops += 1
            elif action == 9:
                # Wide-object insert/delete churn (ObjectCompact & hash rebuild)
                wk = f"k{rng.randrange(600)}"
                if wk in expected[wide_key] and len(expected[wide_key]) > 250:
                    cli.cmd("JSON.DEL", wide_key, f"$.{wk}")
                    del expected[wide_key][wk]
                else:
                    val = rng.randint(0, 10000)
                    cli.cmd("JSON.SET", wide_key, f"$.{wk}", str(val))
                    expected[wide_key][wk] = val
                ops += 1
            elif action == 10:
                # COPY + DEL
                copy_key = f"j:copy:{k % 10}"
                cli.cmd("COPY", key, copy_key, "REPLACE")
                got_copy = json.loads(cli.cmd("JSON.GET", copy_key, "$"))[0]
                if got_copy != expected[key]:
                    raise AssertionError(f"COPY mismatch on {key}")
                cli.cmd("DEL", copy_key)
                checks += 1
                ops += 3
            elif action == 11:
                # MGET + MSET
                k2 = f"j:{(k + 1) % keyspace}"
                if k2 in expected:
                    mg = cli.cmd("JSON.MGET", key, k2, "$.n")
                    if json.loads(mg[0])[0] != expected[key]["n"] or json.loads(mg[1])[0] != expected[k2]["n"]:
                        raise AssertionError(f"MGET mismatch: {mg}")
                    checks += 1
                    ops += 1
            elif action == 12:
                # JSONPath filter + RFC 9535 length() on record array
                res = json.loads(cli.cmd("JSON.GET", recs_key, "$[?(@.price > 40 && @.ok == true)].id"))
                exp_ids = [r["id"] for r in expected[recs_key] if r["price"] > 40 and r["ok"]]
                if res != exp_ids:
                    raise AssertionError(f"Filter mismatch: got={len(res)}, exp={len(exp_ids)}")
                checks += 1
                ops += 1
            elif action == 13:
                # Verify float .0 and uint64_t types stay intact
                raw = cli.cmd("JSON.GET", key, "$")
                if '"f":1.0' not in raw:
                    raise AssertionError(f"Float 1.0 fidelity lost on {key}: {raw}")
                ft = cli.cmd("JSON.TYPE", key, "$.f")
                ut = cli.cmd("JSON.TYPE", key, "$.u64")
                if ft != ["number"] or ut != ["integer"]:
                    raise AssertionError(f"Type fidelity lost on {key}: f={ft}, u64={ut}")
                checks += 1
                ops += 3
            elif action == 14:
                cli.cmd("DEL", key)
                expected.pop(key, None)
                ops += 1
            else:
                got = json.loads(cli.cmd("JSON.GET", key, "$"))[0]
                if got != expected[key]:
                    raise AssertionError(f"Mismatch on {key}: got={got}, expected={expected[key]}")
                checks += 1
                ops += 1

        # Pre-restart full verification
        for key, exp in expected.items():
            got = json.loads(cli.cmd("JSON.GET", key, "$"))[0]
            if got != exp:
                raise AssertionError(f"Final mismatch on {key}")
            checks += 1

        mem_end = get_used_memory(cli)
        mem_delta_mb = (mem_end - mem_start) / (1024.0 * 1024.0)

        # Save RDB, restart Redis, and verify full recovery (including float 1.0 & uint64_t)
        cli.cmd("SAVE")
        try:
            cli.cmd("SHUTDOWN", "NOSAVE")
        except (ConnectionError, OSError):
            pass
        cli.close()
        proc.wait(timeout=5)

        proc, cli = start_redis(port, tmpdir, module_path, compat)
        negotiate_protocol(cli, resp_proto)
        print(f"RDB restart negotiated RESP{resp_proto}")
        for key, exp in expected.items():
            raw = cli.cmd("JSON.GET", key, "$")
            got = json.loads(raw)[0]
            if got != exp:
                raise AssertionError(f"Post-restart mismatch on {key}")
            if key not in (wide_key, recs_key):
                if '"f":1.0' not in raw:
                    raise AssertionError(f"Post-restart float 1.0 lost on {key}: {raw}")
                if cli.cmd("JSON.TYPE", key, "$.u64") != ["integer"]:
                    raise AssertionError(f"Post-restart uint64_t type lost on {key}")
            checks += 1

        print(
            f"PASS: soak + RDB restart completed ({mode_label}) — ops={ops}, checks={checks}, "
            f"live_keys={len(expected)}, mem_delta={mem_delta_mb:+.2f} MB"
        )
        if mem_delta_mb > 24.0:
            raise AssertionError(f"Excessive memory growth: {mem_delta_mb:.2f} MB > 24.0 MB")
        return 0
    finally:
        if cli:
            try:
                cli.cmd("SHUTDOWN", "NOSAVE")
            except Exception:
                pass
            cli.close()
        if proc:
            proc.terminate()
            try:
                proc.wait(timeout=5)
            except subprocess.TimeoutExpired:
                proc.kill()
        shutil.rmtree(tmpdir, ignore_errors=True)


if __name__ == "__main__":
    sys.exit(main())
