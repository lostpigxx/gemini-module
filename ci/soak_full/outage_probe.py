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
from redis.crc import key_slot

from ..valkey_runtime import require_runtime
from . import outage_native
from .cluster_topology import ClusterTopology
from .config import preset_config, validate_config
from .outage_guard import PeerCheck, direct, pair
from .outage_trace import REDIS_PY, compact, exchange, outcome

KEYS = {"json": ["json:vol:77"], "bloom": ["bf:evc:39", "cms:gold:0"],
        "bitmap": ["rb:{json:vol:77}"], "hash": ["hidx:gold:12"]}


def control(key):
    return "counter:" + (key if "{" in key else "{" + key + "}")


def batch(keys, seq, wait):
    commands = [("CLIENT ID",)]
    for key in keys:
        if key.startswith("json:"):
            commands.append(("JSON.SET", key, "$", json.dumps({"_v": seq})))
        elif key.startswith("hidx:"):
            commands.append(("HSET", key, "_v", seq))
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


def issue(client, keys, seq, wait, guard=None, native=False):
    # One send, no MULTI, no redirection, no replay. WAIT and writes use the same socket.
    commands = batch(keys, seq, wait)
    row = {"seq": seq, "start_ns": time.time_ns(), "commands": commands}
    end = 1 + len(keys) * 2
    if native:
        results, row["received_ns"], error = outage_native.capture(client, commands, row, end)
    else:
        wire = guard.encode(commands, row, end) if guard else commands
        results, row["received_ns"], error = exchange(client, wire)
    row["replies"] = [results[i] if i < len(results) else error for i in range(1, end)]
    row["outcomes"] = [outcome(cmd[0], reply) for cmd, reply in zip(commands[1:end], row["replies"])]
    if results:
        row["client"] = results[0]
    if len(results) > end:
        info = results[end]
        row["replication"] = compact(info) if isinstance(info, dict) else repr(info)
        if guard:
            row["writer_run_id"] = info.get("run_id") if isinstance(info, dict) else None
    if wait and len(results) > end + 1:
        row["wait"] = results[end + 1]
    if error:
        return dict(row, unknown=repr(error), partial=results)
    if type(results[0]) is not int or results[-1] != results[0]:
        if guard or native:
            return dict(row, client_mismatch=repr(results[-1]))
        raise AssertionError(f"CLIENT ID mismatch: {results}")
    return row


def submit(client, keys, seq, wait, rows, guard, native=False):
    row = issue(client, keys, seq, wait, guard, native)
    rows.append(row)
    if native and ("client_mismatch" in row or row.get("client") != rows[0].get("client")):
        return False
    if guard:
        status = confirmation(row, rows[0], guard.peer["port"])
        return guard.observe(row, status)
    return True


def write_window(client, keys, ready, wait, rows, guard=None, native=False):
    if not ready.wait(timeout=12):
        raise TimeoutError("outage not observed")
    for seq in range(2, 402):
        if not submit(client, keys, seq, wait, rows, guard, native):
            break
        row = rows[-1]
        if "unknown" in row or any(status in ("unexpected", "rejected") for status in row["outcomes"]):
            break
        if wait and row["wait"] != 1:
            break
        time.sleep(0.0005)


def readback(node, keys, rows, native=False):
    with node.connect() as client:
        client.execute_command("READONLY")
        data = {"port": node.port, "replication": compact(client.info("replication"))}
        stats = client.info("stats")
        data.update({k: stats[k] for k in ("expired_keys", "evicted_keys", "sync_full")})
        for index, key in enumerate(keys):
            counter = client.get(control(key))
            data[control(key)] = int(counter) if counter is not None else None
            if native:
                data[control(key) + ".pttl"] = client.pttl(control(key))
            data[key + ".pttl"] = client.pttl(key)
            if data[key + ".pttl"] == -2:
                data[key] = None
            elif native and key.startswith("json:"):
                doc = json.loads(client.execute_command("JSON.GET", key, "$"))[0]
                data[key + ".fields"] = sorted(doc)
                data[key] = doc.get("_v")
            elif native and key.startswith("hidx:"):
                fields = client.hgetall(key)
                data[key + ".fields"] = sorted(k.decode() for k in fields)
                data[key] = int(fields[b"_v"]) if b"_v" in fields else None
            elif key.startswith("json:"):
                data[key] = json.loads(client.execute_command("JSON.GET", key, "$._v"))[0]
            elif key.startswith("hidx:"):
                data[key] = int(client.hget(key, "_v"))
            elif key.startswith("rb:"):
                data[key] = client.execute_command("RB.CARD", key)
                data[key + ".members"] = client.execute_command("RB.RANGE", key, 0, rows[-1]["seq"])
            elif key.startswith("bf:"):
                # A pre-existing positive and a new insertion must both still test present.
                bf_items = [r["seq"] for r in rows if r["replies"][index * 2] in (0, 1)]
                flags = client.execute_command("BF.MEXISTS", key, *(f"item:{i}" for i in bf_items))
                data[key] = [i for i, hit in zip(bf_items, flags, strict=True) if not hit]
            else:
                data[key] = client.execute_command("CMS.QUERY", key, "hot")[0]
        data["time_ns"] = time.time_ns()
        return data


def reply_errors(key, seq, reply, counter):
    """The first error ends this single-writer stream, so each returned increment has a fixed rank."""
    if type(counter) is int and counter != seq:
        yield f"INCR {control(key)} batch {seq}: got {counter}, expected {seq}"
    if key.startswith("cms:") and outcome("CMS.INCRBY", reply) == "success" and reply != [3 * seq]:
        yield f"CMS.INCRBY batch {seq}: got {reply}, expected {[3 * seq]}"
    if key.startswith("hidx:") and type(reply) is int and reply != int(seq == 1):
        yield f"HSET batch {seq}: unexpected number of new fields {reply}"


def check(keys, rows, data, *, through=None):
    """Check every known success. For a WAIT prefix later writes need not be absent."""
    errors = []

    def compare(label, actual, expected, unknown):
        if type(actual) is not int:
            errors.append(f"{label} missing or invalid: {actual}")
        elif actual < expected:
            errors.append(f"{label} {actual} < {expected}")
        elif through is None and not unknown and actual > expected:
            errors.append(f"{label} {actual} > {expected}")

    for i, key in enumerate(keys):
        replies = [(r["seq"], r["replies"][2 * i], r["replies"][2 * i + 1])
                   for r in rows if through is None or r["seq"] <= through]
        for reply in replies:
            errors.extend(reply_errors(key, *reply))
        native = max(seq for seq, _, n in replies if type(n) is int)
        uncertain = any(outcome("INCR", n) == "unknown" for _, _, n in replies)
        compare(control(key), data[control(key)], native, uncertain)
        unknown = any(isinstance(r, (redis.ConnectionError, redis.TimeoutError)) for _, r, _ in replies)
        if key.startswith(("json:", "hidx:")):
            name = "JSON.SET" if key.startswith("json:") else "HSET"
            version = max(seq for seq, reply, _ in replies if outcome(name, reply) == "success")
            compare(name.split(".")[0], data[key], version, unknown)
        elif key.startswith("rb:"):
            ids = [seq for seq, reply, _ in replies if reply == 1]
            compare("Bitmap", data[key], len(ids), unknown)
            missing = sorted(set(ids) - set(data.get(key + ".members", [])))
            if missing:
                errors.append(f"Bitmap missing IDs {missing}")
        elif key.startswith("bf:"):
            required = {seq for seq, reply, _ in replies if reply in (0, 1)}
            if data[key] is None:
                errors.append("BF missing key")
            elif missing := sorted(required.intersection(data[key])):
                errors.append(f"BF missing items {missing}")
        else:
            # This probe uses one item in a new sketch, so other items cannot inflate the count.
            expected = 3 * sum(outcome("CMS.INCRBY", reply) == "success" for _, reply, _ in replies)
            compare("CMS", data[key], expected, unknown)
    return errors


def expected_outage_error(command, reply, replica_port):
    """Only this shard can take over. This probe never migrates a slot or follows a redirect."""
    if type(reply) is redis.exceptions.ClusterDownError:
        return True
    return (isinstance(reply, redis.exceptions.MovedError)
            and reply.slot_id == key_slot(command[1].encode())
            and reply.node_addr == ("127.0.0.1", replica_port))


def write_error(row, redirect_port):
    """WAIT may acknowledge an INCR even when the preceding module command failed, or vice versa."""
    writes = row["commands"][1:1 + len(row["replies"])]
    for cmd, reply, status in zip(writes, row["replies"], row["outcomes"], strict=True):
        if status == "rejected" and not expected_outage_error(cmd, reply, redirect_port):
            return "unexpected_rejection"
    if not writes or not set(row["outcomes"]) <= {"success", "inserted", "positive", "rejected"}:
        return "unexpected_reply"
    for i in range(0, len(writes), 2):
        if any(reply_errors(writes[i][1], row["seq"], row["replies"][i], row["replies"][i + 1])):
            return "unexpected_reply"
    return "outage_rejection" if "rejected" in row["outcomes"] else None


def confirmation(row, seed, replica_port, *, no_promotion=False):
    """Label transport failures separately from WAIT=0, including a disconnect after WAIT."""
    if "unknown" in row:
        return "incomplete_after_wait" if "wait" in row else "incomplete"
    if "client_mismatch" in row or row["client"] != seed["client"]:
        return "different_connection"
    problem = write_error(row, None if no_promotion else replica_port)
    if problem and problem != "outage_rejection":
        return problem
    if "wait" not in row:
        return problem or "not_requested"
    wait = row["wait"]
    info = row.get("replication")
    # A demoted primary rejects WAIT. An earlier MOVED must not hide an unrelated WAIT error.
    if type(wait) is not int or wait not in (0, 1):
        if (problem and not no_promotion and isinstance(info, dict) and info.get("role") == "slave"
                and type(wait) is redis.ResponseError
                and str(wait).startswith("WAIT cannot be used with replica instances.")):
            return "outage_rejection"
        return "unexpected_wait"
    if wait == 0:
        return problem or "wait_zero"
    if all(status == "rejected" for status in row["outcomes"]):
        return "outage_rejection"
    if (not isinstance(info, dict) or info.get("role") != "master"
            or not info.get("master_replid") or info["master_replid"] != seed["replication"]["master_replid"]
            or info.get("connected_slaves") != 1 or info.get("slave0", {}).get("port") != replica_port):
        return "unverified_wait"
    return problem or "replica_ack"


def verify_recovery(keys, result):
    """Save both comparisons before failing. WAIT adds evidence, never weakens the strict check."""
    rows = result["batches"]
    old, peer = result["before"]
    primary, replica = result["after"]
    # A second election can put the original process back in charge on a different history.
    if primary["port"] != old["port"]:
        result["recovery"] = "different_primary"
    elif primary["replication"]["master_replid"] != old["replication"]["master_replid"]:
        result["recovery"] = "same_port_new_history"
    else:
        result["recovery"] = "same_primary_and_history"
    errors = []
    prefix = 0
    for row in rows:
        status = row["confirmation"] = confirmation(row, rows[0], peer["port"], no_promotion=result["no_promotion"])
        if status in ("different_connection", "unexpected_wait", "unverified_wait",
                      "unexpected_rejection", "unexpected_reply"):
            errors.append(f"batch {row['seq']}: {status} {row['replies']} WAIT={row.get('wait')!r}")
        if row["seq"] == prefix + 1 and status == "replica_ack":
            prefix = row["seq"]
    result["wait_prefix"] = prefix
    for data in (primary, replica):
        data["strict_errors"] = check(keys, rows, data)
        data["wait_prefix_errors"] = check(keys, rows, data, through=prefix) if prefix else None
        if data["wait_prefix_errors"] or (data["strict_errors"] and "native" not in result):
            errors.append(f"port {data['port']}: {data['strict_errors']} (prefix: {data['wait_prefix_errors']})")
    if primary["replication"]["role"] != "master" or replica["replication"]["role"] != "slave":
        errors.append("unexpected roles after recovery")
    if result["no_promotion"] and result["recovery"] != "same_primary_and_history":
        errors.append("unexpected primary or replication history in control")
    if not prefix or (result["wait"] and prefix < 2):
        errors.append("no verified replica acknowledgement in required window")
    complete = any(r["confirmation"] in ("replica_ack", "not_requested", "wait_zero") for r in rows[1:])
    if not complete or any("unknown" in row for row in rows):
        errors.append("inconclusive write window")
    if "peer_check" in result:
        for name in ("peer_check", "continuation"):
            if problem := result[name].get("error"):
                errors.append(f"{name}: {problem}")
        if any(r["decision"] == "reconcile" for r in rows):
            errors.append("unconfirmed writes require reconciliation")
    if errors:
        raise AssertionError(errors)
    if "native" in result:
        outage_native.reconcile(result, keys, control, check)


def start_stream(client, keys, guard, rows, native=False):
    for key in keys:
        if key.startswith("cms:"):
            client.execute_command("CMS.INITBYDIM", key, 128, 4)
        if key.startswith("bf:"):
            client.execute_command("BF.RESERVE", key, 0.00001, 512)
    if not submit(client, keys, 1, True, rows, guard, native):
        raise AssertionError("unverified seed")


def read_pair(shard, keys, rows, report, field="after"):
    """A late CLUSTERDOWN is fatal, but preserve the other node's evidence. Never replay the writes."""
    samples = report[field] = []
    for node in (shard.primary, shard.replica):
        try:
            samples.append(readback(node, keys, rows, native="native" in report))
        except (redis.RedisError, OSError) as exc:
            samples.append({"port": node.port, "read_error": repr(exc)})
    if any("read_error" in data for data in samples):
        for data in samples:
            if "read_error" not in data:
                data["strict_errors"] = check(keys, rows, data)
        raise AssertionError("incomplete recovery readback")


def fresh_keys(keys):
    return [key.split(":")[0] + ":after:" + control(key).removeprefix("counter:") for key in keys]


def continue_on_owner(shard, keys, ttl_ms, report):
    """Exercise a fresh generation after recovery. Never replay or overwrite a disputed write."""
    fresh = fresh_keys(keys)
    report.update(keys=fresh, batches=[])
    rows = report["batches"]
    guard = PeerCheck(shard, ttl_ms, report)
    with direct(shard.primary.port) as client:
        start_stream(client, fresh, guard, rows)
    read_pair(shard, fresh, rows, report, field="readback")
    for data in report["readback"]:
        if errors := check(fresh, rows, data):
            raise AssertionError(errors)
    guard.audit(shard, rows)


def finish_experiment(topo, shard, keys, rows, guard, result):
    # Keep intact evidence on both paths even if the independent follow-up fails.
    result["continuation"] = {}
    try:
        if any(topo.slot_owner_shard(key_slot(k.encode())) != 1 for k in keys):
            raise AssertionError("slot no longer assigned to the expected shard")
        guard.audit(shard, rows)
    except (AssertionError, redis.RedisError, OSError, RuntimeError) as exc:
        result["peer_check"]["error"] = repr(exc)
        result["continuation"]["not_run"] = "unverified recovery"
        return
    try:
        continue_on_owner(shard, keys, guard.ttl_ms, result["continuation"])
    except (AssertionError, redis.RedisError, OSError, RuntimeError) as exc:
        result["continuation"]["error"] = repr(exc)


def measure_routes(topo, shard, keys, result):
    """Test the same slots with fresh keys. Leave every disputed write and model untouched."""
    fresh = fresh_keys(keys)
    rows = []
    evidence = result["native"]
    report = evidence["rto"] = dict(keys=fresh, batches=rows)
    if "after" not in evidence:
        raise AssertionError("cannot verify recovery routes without a known owner")
    owner, peer = evidence["after"]

    def verify():
        if any(topo.slot_owner_shard(key_slot(k.encode())) != 1 for k in fresh):
            raise AssertionError("slot moved during RTO check")
        if not rows:
            start_stream(client, fresh, None, rows)
        else:
            rows.append(issue(client, fresh, len(rows) + 1, False))
        row = rows[-1]
        status = confirmation(row, rows[0], peer["port"])
        if status != ("replica_ack" if len(rows) == 1 else "not_requested"):
            raise AssertionError(f"RTO probe failed: {status}")
        info = row["replication"]
        if info["role"] != "master" or info["master_replid"] != owner["master_replid"]:
            raise AssertionError("RTO writer changed history")
        row["readback"] = readback(shard.primary, fresh, rows)
        if errors := check(fresh, rows, row["readback"]):
            raise AssertionError(errors)

    with direct(owner["port"]) as client:
        outage_native.stable_window(report, result["recovery"], evidence["clock"], verify)


def finish_native(topo, shard, keys, result, started):
    """Keep replay and RTO verdicts separate, even when one fails."""
    evidence = result["native"]
    try:
        verify_recovery(keys, result)
    except AssertionError as exc:
        evidence["rpo_error"] = repr(exc)
    evidence["reconcile_ns"] = time.monotonic_ns() - started
    try:
        measure_routes(topo, shard, keys, result)
    except (AssertionError, redis.RedisError, OSError, RuntimeError) as exc:
        evidence["rto_error"] = repr(exc)
    failures = [evidence[k] for k in ("rpo_error", "rto_error") if k in evidence]
    if failures:
        raise AssertionError(failures)


def run(topo, keys, wait, result):
    ready = threading.Event()
    rows = result["batches"]
    native = "native" in result

    def event(name):
        if native:
            result["native"]["clock"][name] = time.monotonic_ns()
        result["events"].append([name, time.time_ns()])
        if name == "down":
            ready.set()

    shard = topo.shards[1]
    old = shard.primary
    guard = PeerCheck(shard, result["guard_ms"], result["peer_check"]) if "peer_check" in result else None
    if native:
        result["native"].update(before=pair(shard), clock={})
    with direct(old.port) as client:
        for key in keys:
            slot = key_slot(key.encode())
            if key_slot(control(key).encode()) != slot or topo.slot_owner_shard(slot) != 1:
                raise AssertionError(f"unexpected slot {slot} for {key}")
        start_stream(client, keys, guard, rows, native)
        seed = rows[0]
        if (confirmation(seed, seed, shard.replica.port) != "replica_ack"
                or not set(seed["outcomes"]) <= {"success", "inserted"}):
            raise AssertionError(f"seed not acknowledged: {rows}")
        result["before"] = [readback(n, keys, rows, native) for n in (old, shard.replica)]
        for data in result["before"]:
            if errors := check(keys, rows, data):
                raise AssertionError(f"seed mismatch: {errors}")
        with ThreadPoolExecutor(max_workers=1) as pool:
            worker = pool.submit(write_window, client, keys, ready, wait, rows, guard, native)
            if native:
                result["native"]["clock"]["inject"] = time.monotonic_ns()
            seen, _ = topo.outage_shard(1, event=event)
            if native:
                # Cluster and replica recovery were observed independently of the pending writer.
                result["native"]["clock"]["recovered"] = time.monotonic_ns()
            if not seen:
                raise AssertionError("no CLUSTERDOWN")
            worker.result()
    if not topo.wait_converged(15):
        raise AssertionError("no convergence after recovery")
    started = time.monotonic_ns()
    read_pair(shard, keys, rows, result)
    if native:
        try:
            if any(topo.slot_owner_shard(key_slot(k.encode())) != 1 for k in keys):
                raise AssertionError("slot moved during outage")
            result["native"]["after"] = pair(shard)
        except (AssertionError, redis.RedisError, OSError, RuntimeError) as exc:
            result["native"]["pair_error"] = repr(exc)
    if guard:
        finish_experiment(topo, shard, keys, rows, guard, result)
    print(f"port {old.port} -> {shard.primary.port}, batches={len(rows) - 1}", flush=True)
    if native:
        finish_native(topo, shard, keys, result, started)
    else:
        verify_recovery(keys, result)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("module", choices=KEYS)
    parser.add_argument("--wait", action="store_true")
    parser.add_argument("--native-tail", action="store_true", help="Compare each write to the takeover position")
    parser.add_argument("--verify-peer", action="store_true", help="Check designated receiver after each WAIT")
    parser.add_argument("--guard-ms", type=int, help="Experimental write lifetime, implies --verify-peer and --wait")
    parser.add_argument("--no-promotion", action="store_true", help="Separate control without automatic elections")
    parser.add_argument("--build-dir", default="build")
    parser.add_argument("--report-dir", required=True)
    args = parser.parse_args()
    if args.guard_ms is not None and not 1 <= args.guard_ms <= 60000:
        parser.error("--guard-ms must be in [1, 60000]")
    if args.guard_ms or args.verify_peer:
        if args.native_tail:
            parser.error("--native-tail cannot be combined with --guard-ms or --verify-peer")
        args.wait = True
    cfg = preset_config("smoke")
    cfg.build_dir = args.build_dir
    cfg.report_dir = args.report_dir
    cfg.sanitizer = "none"
    cfg.modules = () if args.module == "hash" else (args.module,)
    if args.no_promotion:
        cfg.extra_redis_conf.append("cluster-replica-no-failover yes")
    if err := validate_config(cfg):
        parser.error(err)
    if redis.__version__ != REDIS_PY:
        parser.error("requires redis-py==6.1.0")
    require_runtime(subprocess.check_output([cfg.redis_server, "--version"], text=True, timeout=10))
    Path(cfg.report_dir).mkdir(parents=True, exist_ok=False)
    topo = ClusterTopology(cfg)
    keys = KEYS[args.module]
    result = dict(redis_py=redis.__version__, protocol=2, wait=args.wait, retries=0, events=[], batches=[],
                  no_promotion=args.no_promotion, modules=cfg.modules,
                  slots={k: key_slot(k.encode()) for k in keys})
    if args.guard_ms or args.verify_peer:
        result.update(peer_check={}, guard_ms=args.guard_ms)
    if args.native_tail:
        result["native"] = {}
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
