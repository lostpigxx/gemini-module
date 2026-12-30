"""Single-writer evidence for a native asynchronous failover. No client retries or fencing."""

import time
from collections import Counter

from redis.exceptions import MovedError

from .outage_guard import identity, linked
from .outage_trace import exchange


def capture(client, commands, row, end):
    """Bracket each write on its socket. Keep the original logical reply order on partial reads."""
    info = ("INFO", "server", "replication")
    wire = [commands[0], info]
    for command in commands[1:end]:
        wire.extend([command, info])
    wire.extend(commands[end + 1:])
    mono = []
    row["send_mono_ns"] = []
    replies, times, error = exchange(client, wire, monotonic=mono, send_mono_ns=row["send_mono_ns"])
    row["positions"] = [
        {key: reply.get(key) for key in
         ("role", "run_id", "master_replid", "master_repl_offset", "connected_slaves", "slave0")}
        if isinstance(reply, dict) else repr(reply)
        for reply in replies[1:2 * end:2]
    ]
    row["reply_mono_ns"] = mono[2:2 * end:2]
    # The last INFO is the ordinary batch-end replication sample.
    keep = [0, *range(2, 2 * end, 2), *range(2 * end - 1, len(wire))]
    return ([replies[i] for i in keep if i < len(replies)], [times[i] for i in keep if i < len(times)], error)


def require(condition, message):
    if not condition:
        raise AssertionError(message)


def history_cut(result, keys):
    """Compute the old history's last retained byte without consulting the recovered values."""
    evidence = result["native"]
    require("after" in evidence, evidence.get("pair_error", "no recovery sample"))
    source, peer = evidence["before"]
    primary, replica = evidence["after"]
    for stage in ("before", "after"):
        owner, follower = evidence[stage]
        require(linked(owner, follower), f"invalid {stage} pair")
        for node, sample in zip(evidence[stage], result[stage], strict=True):
            info = sample["replication"]
            require(node["port"] == sample["port"] and node["role"] == info["role"]
                    and node["master_replid"] == info["master_replid"], "inconsistent readback history")
            require(sample["expired_keys"] == sample["evicted_keys"] == 0, "expiry or eviction")
            for key in keys:
                require(sample.get(key + ".pttl") == -1, f"missing or expiring {key}")
    require({identity(source), identity(peer)} == {identity(primary), identity(replica)}, "node identity changed")
    if primary["port"] == source["port"]:
        require(primary["master_replid"] == source["master_replid"], "history changed on original port")
        cut = primary["master_repl_offset"]
    else:
        require(primary["master_replid"] != source["master_replid"]
                and primary.get("master_replid2") == source["master_replid"], "unrelated takeover history")
        limit = primary.get("second_repl_offset")
        observed = result["after"][0]["replication"]
        require(type(limit) is int and limit == observed.get("second_repl_offset")
                and observed.get("master_replid2") == source["master_replid"], "inconsistent takeover boundary")
        cut = limit - 1
    applied = replica.get("slave_repl_offset")
    require(source["master_repl_offset"] <= cut <= primary["master_repl_offset"]
            and type(applied) is int and applied >= cut, "insufficient history coverage")
    return cut


def check_ack(info, source, cut, rejected=False):
    """Every sample of the old primary counts, even if a later INFO reports disconnection."""
    require(isinstance(info, dict), "missing replication sample")
    if rejected and info.get("role") == "slave":
        return  # The redirected request reached a demoted node, no longer the old writer.
    require(info.get("role") == "master" and info.get("master_replid") == source["master_replid"],
            "unverified writer history")
    receiver = info.get("slave0")
    if info.get("connected_slaves") == 0 and receiver is None:
        return
    require(info.get("connected_slaves") == 1 and isinstance(receiver, dict)
            and receiver.get("port") == source["slave0"]["port"]
            and type(receiver.get("offset")) is int and receiver["offset"] <= cut,
            "unexpected receiver or replica acknowledgement past the cut")


def write_offsets(row, source, previous, count, cut, rejected):
    positions = row.get("positions", [])
    require(len(positions) == count + 1, "missing command position")
    for sample in positions:
        require(isinstance(sample, dict) and sample.get("run_id") == source["run_id"], "unverified writer")
        check_ack(sample, source, cut, rejected)
    info = row["replication"]
    check_ack(info, source, cut, rejected)
    if rejected:
        return None
    offsets = [s.get("master_repl_offset") for s in positions]
    require(all(type(n) is int for n in offsets) and offsets[0] >= previous
            and offsets[-1] == info.get("master_repl_offset")
            and all(a < b for a, b in zip(offsets, offsets[1:])), "stalled or inconsistent command position")
    return offsets


def batch_clock(row, count, previous_reply):
    """Require a complete socket send bracket, even if replies arrived after recovery."""
    sent = row.get("send_mono_ns")
    times = row.get("reply_mono_ns", [])
    require(len(times) == count and all(type(t) is int for t in times)
            and times == sorted(times), "missing or unordered reply clock")
    require(isinstance(sent, list) and len(sent) == 2 and all(type(t) is int for t in sent)
            and previous_reply <= sent[0] <= sent[1] <= times[0], "missing or unordered send clock")
    return sent, times


def partition(result, keys, cut):
    """Only whole matching groups of module writes and native controls may form the missing suffix."""
    evidence = result["native"]
    source = evidence["before"][0]
    clock = evidence["clock"]
    require(all(type(clock.get(k)) is int for k in ("inject", "pause", "down", "resume", "recovered"))
            and clock["inject"] <= clock["pause"] <= clock["down"] <= clock["resume"] <= clock["recovered"],
            "invalid fault clock")
    check_ack(source, source, cut)
    check_ack(result["before"][0]["replication"], source, cut)
    previous, last = source["master_repl_offset"], 0
    retained = 0
    lost = []
    window = evidence["window_batches"] = []
    rows = result["batches"]
    for seq, row in enumerate(rows, 1):
        status = row["confirmation"]
        count = len(keys)
        rejected = status == "outage_rejection" and seq == len(rows) and set(row["outcomes"]) == {"rejected"}
        offsets = write_offsets(row, source, previous, count, cut, rejected)
        sent, times = batch_clock(row, count, last)
        if rejected:
            if any(isinstance(reply, MovedError) for reply in row["replies"]):
                require(result["recovery"] == "different_primary", "MOVED without a verified takeover")
            break
        require(row["seq"] == seq and status in ("replica_ack", "not_requested", "wait_zero")
                and ("wait" in row) == (seq == 1 or result["wait"]), "partial or unverified write batch")
        require([cmd[1] for cmd in row["commands"][1:1 + count]] == keys, "unexpected control key")
        previous, last = offsets[-1], times[-1]
        # A send straddling the boundary may have stalled before writing any bytes.
        if seq > 1 and status != "wait_zero" and clock["down"] <= sent[0] and sent[1] < clock["recovered"]:
            window.append(seq)
        if offsets[-1] <= cut:
            retained = seq
            continue
        require(result["recovery"] == "different_primary" and offsets[0] >= cut,
                "split batch or position beyond unchanged history")
        require(status != "replica_ack", "acknowledged write beyond takeover position")
        lost.extend(zip(keys, times, strict=True))
    require(window, "no complete batch sent during the observed outage")
    require(retained >= result["wait_prefix"] >= 1, "lost acknowledgement")
    return retained, lost


def reconcile(result, keys, control, check):
    """Report a native tail only after replaying the position-derived prefix on both readbacks."""
    evidence = result["native"]
    ordered = [k for key in keys for k in (key, control(key))]
    cut = history_cut(result, ordered)
    retained, lost = partition(result, ordered, cut)
    for data in result["after"]:
        errors = check(keys, result["batches"][:retained], data)
        for key in keys:
            if key.startswith(("json:", "hidx:")) and data.get(key + ".fields") != ["_v"]:
                errors.append(f"unexpected fields in {key}")
            if key.startswith("rb:") and data.get(key + ".members") != list(range(1, retained + 1)):
                errors.append("unexpected Bitmap members")
            if key.startswith("bf:"):
                # A BF hit in a supposedly absent suffix cannot prove a matched loss.
                count = sum(k == key for k, _ in lost)
                if data[key] != list(range(retained + 1, retained + count + 1)):
                    errors.append("ambiguous BF tail")
        data["native_errors"] = errors
    require(not any(sample["native_errors"] for sample in result["after"]), "replay differs from takeover position")
    inject = evidence["clock"]["inject"]
    deltas = [t - inject for _, t in lost]
    evidence["rpo"] = dict(classification="native_tail" if lost else "retained",
                           history=evidence["before"][0]["master_replid"], retained_offset=cut,
                           retained_batches=retained, lost_commands=len(lost),
                           lost_by_key=dict(Counter(key for key, _ in lost)),
                           first_lost_delta_ns=deltas[0] if lost else None,
                           last_lost_delta_ns=deltas[-1] if lost else None,
                           pre_loss_ns=max(0, -deltas[0]) if lost else 0,
                           window_lost_commands=sum(t >= 0 for t in deltas))


def stable_window(report, recovery, clock, verify):
    """Sample all target slots together. A failed probe cannot be replayed or counted as recovery."""
    origin = "resume" if recovery == "same_primary_and_history" else "inject"
    samples = report["verified_mono_ns"] = []
    report["origin"] = origin
    while True:
        verify()
        now = time.monotonic_ns()
        samples.append(now)
        if len(samples) == 1:
            report.update(rto_ns=now - clock[origin], total_ns=now - clock["inject"])
            require(0 <= report["rto_ns"] <= 30_000_000_000, "RTO exceeds 30 seconds")
        else:
            require(now - samples[-2] <= 1_000_000_000, "RTO sample gap exceeds one second")
        report["stable_ns"] = now - samples[0]
        if report["stable_ns"] >= 30_000_000_000:
            return
        time.sleep(0.2)
