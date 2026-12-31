"""Confirm a single rejected diagnostic command against both sides of a shard promotion."""

from ..outage_guard import direct, linked
from ..outage_trace import compact, model


def _pair(node):
    return dict(node["replication"], port=node["port"])


def _check_route(request, error, expected):
    row = request.row
    source, target = request.trace.before
    batch, = row["batches"]
    command, = batch["commands"]
    if (command["cmd"] != expected or command["reply"] is not error or command["outcome"] != "rejected"
            or batch.get("diagnostic_errors") or "client" not in batch or "close_error" in row):
        raise AssertionError("redirect lacks complete command evidence")
    if (not request.trace.sent_during_outage(batch, allow_open=True)
            or batch["reply_mono_ns"][0] < request.trace.clock["resume"]):
        raise AssertionError("redirect outside observed outage")
    if (row["port"] != source["port"] or error.slot_id != row["slot"]
            or error.node_addr != ("127.0.0.1", target["port"]) or not linked(_pair(source), _pair(target))):
        raise AssertionError("redirect did not name the original replica for this slot")
    reply = batch["replication"]
    if (reply.get("role") != "slave" or reply.get("master_link_status") != "up"
            or reply.get("master_port") != target["port"] or reply["run_id"] != source["replication"]["run_id"]):
        raise AssertionError("redirect lacks demotion evidence")
    return source, target, reply["master_replid"]


def _read(node, target, slot, rec, reads, read):
    """Read a known local endpoint once. Never connect to an address supplied by MOVED."""
    state = {"port": node["port"]}
    reads.append(state)
    with direct(node["port"], timeout=5.0) as client:
        state["node_id"] = client.execute_command("CLUSTER", "MYID").decode()
        state["replication"] = compact(client.info("server", "replication"))
        if (state["node_id"] != node["node_id"]
                or state["replication"]["run_id"] != node["replication"]["run_id"]):
            raise AssertionError("redirect changed node identity")
        slots = client.execute_command("CLUSTER", "SLOTS")
        owners = [owner[:3] for lo, hi, owner, *_ in slots if lo <= slot <= hi]
        if owners != [[b"127.0.0.1", target["port"], target["node_id"].encode()]]:
            raise AssertionError(f"redirect has inconsistent slot owner: {owners}")
        state["owner"] = target["node_id"]
        if node is not target:
            client.execute_command("READONLY")
        read(client, rec, state)
    return _pair(state)


def verify_redirect(request, error, read, *, command):
    """Call read(client, record, evidence) on both sides. A check failure always stops the worker."""
    row = request.row
    proof = row["redirect"] = dict(target=error.port, slot=error.slot_id, verified=False, reads=[])
    try:
        source, target, history = _check_route(request, error, command)
        rec = request.trace.shadow.get(request.key)
        if not rec or model(rec) != row["before"] or row["after"] != row["before"]:
            raise AssertionError("redirect lacks a stable expected record")
        primary = _read(target, target, row["slot"], rec, proof["reads"], read)
        replica = _read(source, target, row["slot"], rec, proof["reads"], read)
        # A full sync can clear the demoted node's secondary ID. Check the promotion on the new master.
        if (not linked(primary, replica) or primary["master_replid"] != history
                or primary["master_replid2"] != source["replication"]["master_replid"]
                or primary["master_replid2"] == history):
            raise AssertionError("redirect lacks a linked promoted pair")
        proof["verified"] = True
    except Exception as exc:
        # A failed independent observation is never a benign workload disconnect.
        proof["error"] = repr(exc)
        raise AssertionError(f"unverified redirect on {request.key}: {exc}") from exc
