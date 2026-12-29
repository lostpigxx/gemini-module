"""Single-module, single-writer control for the shard outage. Linux test clusters only."""

import argparse
import json
import subprocess
import sys
import threading
import time
from concurrent.futures import ThreadPoolExecutor
from pathlib import Path

import redis
from redis.backoff import NoBackoff
from redis.crc import key_slot
from redis.retry import Retry

from ..valkey_runtime import require_runtime
from .cluster_topology import ClusterTopology
from .config import preset_config, validate_config
from .outage_trace import REDIS_PY, compact, exchange, outcome

KEYS = {"json": ["json:vol:77"], "bloom": ["bf:evc:39", "cms:gold:0"], "bitmap": ["rb:{json:vol:77}"]}


def control(key):
    return "counter:" + (key if "{" in key else "{" + key + "}")


def batch(keys, seq, wait):
    commands = [("CLIENT ID",)]
    for key in keys:
        if key.startswith("json:"):
            commands.append(("JSON.SET", key, "$", json.dumps({"_v": seq})))
        elif key.startswith("bf:"):
            commands.append(("BF.ADD", key, f"item:{seq}"))
        elif key.startswith("rb:"):
            commands.append(("RB.ADD", key, seq))
        else:
            commands.append(("CMS.INCRBY", key, "hot", 3))
        commands.append(("INCR", control(key)))
    commands.append(("INFO", "replication"))
    if wait:
        commands.append(("WAIT", 1, 1000))
    commands.append(("CLIENT ID",))
    return commands


def issue(client, keys, seq, wait):
    # One send, no MULTI, no redirection, no replay. WAIT and writes use the same socket.
    commands = batch(keys, seq, wait)
    row = {"seq": seq, "start_ns": time.time_ns(), "commands": commands}
    results, row["received_ns"], error = exchange(client, commands)
    end = 1 + len(keys) * 2
    row["replies"] = [results[i] if i < len(results) else error for i in range(1, end)]
    row["outcomes"] = [outcome(cmd[0], reply) for cmd, reply in zip(commands[1:end], row["replies"])]
    if error:
        return dict(row, unknown=repr(error), partial=results)
    row["client"] = results[0]
    if isinstance(results[0], Exception) or results[-1] != results[0]:
        raise AssertionError(f"CLIENT ID mismatch: {results}")
    info = results[end]
    row["replication"] = compact(info) if isinstance(info, dict) else repr(info)
    if wait:
        row["wait"] = results[-2]
    return row


def write_window(client, keys, ready, wait, rows):
    if not ready.wait(timeout=12):
        raise TimeoutError("outage not observed")
    for seq in range(2, 402):
        row = issue(client, keys, seq, wait)
        rows.append(row)
        if "unknown" in row or any(status in ("unexpected", "rejected") for status in row["outcomes"]):
            break
        if wait and row["wait"] != 1:
            break
        time.sleep(0.0005)


def readback(node, keys, rows):
    with node.connect() as client:
        client.execute_command("READONLY")
        data = {"port": node.port, "replication": compact(client.info("replication"))}
        stats = client.info("stats")
        data.update({k: stats[k] for k in ("expired_keys", "evicted_keys", "sync_full")})
        for index, key in enumerate(keys):
            data[control(key)] = int(client.get(control(key)))
            data[key + ".pttl"] = client.pttl(key)
            if key.startswith("json:"):
                data[key] = json.loads(client.execute_command("JSON.GET", key, "$._v"))[0]
            elif key.startswith("rb:"):
                data[key] = client.execute_command("RB.CARD", key)
            elif key.startswith("bf:"):
                # A pre-existing positive and a new insertion must both still test present.
                bf_items = [r["seq"] for r in rows if r["replies"][index * 2] in (0, 1)]
                flags = client.execute_command("BF.MEXISTS", key, *(f"item:{i}" for i in bf_items))
                data[key] = [i for i, hit in zip(bf_items, flags, strict=True) if not hit]
            else:
                data[key] = client.execute_command("CMS.QUERY", key, "hot")[0]
        data["time_ns"] = time.time_ns()
        return data


def check(keys, rows, data):
    errors = []
    for i, key in enumerate(keys):
        replies = [(r["seq"], r["replies"][2 * i], r["replies"][2 * i + 1])
                   for r in rows]
        native = max(n for _, _, n in replies if type(n) is int)
        if data[control(key)] < native:
            errors.append(f"{control(key)} {data[control(key)]} < {native}")
        if key.startswith("json:"):
            version = max(seq for seq, reply, _ in replies if reply == b"OK")
            if data[key] < version:
                errors.append(f"JSON {data[key]} < {version}")
        elif key.startswith("rb:"):
            count = sum(reply == 1 for _, reply, _ in replies)
            if data[key] < count:
                errors.append(f"Bitmap {data[key]} < {count}")
        elif key.startswith("bf:"):
            if data[key]:
                errors.append(f"BF missing items {data[key]}")
        else:
            lower = 3 * sum(outcome("CMS.INCRBY", reply) == "success" for _, reply, _ in replies)
            if data[key] < lower:
                errors.append(f"CMS {data[key]} < {lower}")
    return errors


def run(topo, keys, wait, result):
    ready = threading.Event()
    rows = result["batches"]

    def event(name):
        result["events"].append([name, time.time_ns()])
        if name == "down":
            ready.set()

    shard = topo.shards[1]
    old = shard.primary
    with redis.Redis(host="127.0.0.1", port=old.port, socket_timeout=10, single_connection_client=True,
                     retry=Retry(NoBackoff(), 0)) as client:
        for key in keys:
            slot = key_slot(key.encode())
            if key_slot(control(key).encode()) != slot or topo.slot_owner_shard(slot) != 1:
                raise AssertionError(f"unexpected slot {slot} for {key}")
            if key.startswith("cms:"):
                client.execute_command("CMS.INITBYDIM", key, 128, 4)
            if key.startswith("bf:"):
                client.execute_command("BF.RESERVE", key, 0.00001, 512)
        seed = issue(client, keys, 1, True)
        rows.append(seed)
        if seed.get("wait") != 1 or not set(seed["outcomes"]) <= {"success", "inserted"}:
            raise AssertionError(f"seed not acknowledged: {rows}")
        result["before"] = [readback(n, keys, rows) for n in (old, shard.replica)]
        for data in result["before"]:
            if errors := check(keys, rows, data):
                raise AssertionError(f"seed mismatch: {errors}")
        with ThreadPoolExecutor(max_workers=1) as pool:
            worker = pool.submit(write_window, client, keys, ready, wait, rows)
            seen, _ = topo.outage_shard(1, event=event)
            if not seen:
                raise AssertionError("no CLUSTERDOWN")
            worker.result()
    if not topo.wait_converged(15):
        raise AssertionError("no convergence after recovery")
    result["after"] = [readback(n, keys, rows) for n in (shard.primary, shard.replica)]
    print(f"port {old.port} -> {shard.primary.port}, batches={len(rows) - 1}", flush=True)
    for data in result["after"]:
        if errors := check(keys, rows, data):
            raise AssertionError(f"port {data['port']}: {errors}")
    if any("unexpected" in r["outcomes"] for r in rows):
        raise AssertionError("unexpected command reply")
    complete = [r for r in rows[1:] if not set(r["outcomes"]) & {"unknown", "rejected"}]
    if not complete or "unknown" in rows[-1]:
        raise AssertionError("inconclusive write window")
    if wait and not any(r.get("wait") == 1 for r in complete):
        raise AssertionError("no replica acknowledgement during the observation window")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("module", choices=KEYS)
    parser.add_argument("--wait", action="store_true")
    parser.add_argument("--build-dir", default="build")
    parser.add_argument("--report-dir", required=True)
    args = parser.parse_args()
    cfg = preset_config("smoke")
    cfg.build_dir = args.build_dir
    cfg.report_dir = args.report_dir
    cfg.sanitizer = "none"
    cfg.modules = (args.module,)
    if err := validate_config(cfg):
        parser.error(err)
    if redis.__version__ != REDIS_PY:
        parser.error("requires redis-py==6.1.0")
    require_runtime(subprocess.check_output([cfg.redis_server, "--version"], text=True, timeout=10))
    Path(cfg.report_dir).mkdir(parents=True, exist_ok=False)
    topo = ClusterTopology(cfg)
    keys = KEYS[args.module]
    result = dict(redis_py=redis.__version__, protocol=2, wait=args.wait, retries=0, events=[], batches=[],
                  slots={k: key_slot(k.encode()) for k in keys})
    try:
        topo.start()
        run(topo, keys, args.wait, result)
    except Exception as exc:
        result["error"] = repr(exc)
        raise
    finally:
        for node in topo.all_nodes():
            node.stop(force_kill=True)
        topo.stop()
        try:
            Path(cfg.report_dir, "probe.json").write_text(json.dumps(result, indent=2, default=repr))
        except OSError as exc:
            if "error" not in result:
                raise
            print(f"Cannot save probe report: {exc}", file=sys.stderr)


if __name__ == "__main__":
    main()
