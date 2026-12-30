"""Reconcile interrupted slot moves in a quiesced six-node soak cluster."""

from __future__ import annotations

from contextlib import ExitStack
from dataclasses import dataclass

from redis.crc import key_slot

from .outage_guard import direct, pair
from .verify.cluster_records import verify_record


@dataclass(frozen=True)
class SlotPlan:
    slot: int
    owner: int
    donor: int
    expected: frozenset[bytes]
    misplaced: frozenset[bytes]


def _inventory(client, slot):
    count = client.execute_command("CLUSTER", "COUNTKEYSINSLOT", slot)
    keys = frozenset(client.execute_command("CLUSTER", "GETKEYSINSLOT", slot, max(1, count)))
    if len(keys) != count:
        raise AssertionError(f"slot {slot}: inventory changed during recovery")
    return keys


def _owner(client, slot):
    matches = [(entry[2][1], entry[2][2]) for entry in client.execute_command("CLUSTER", "SLOTS")
               if entry[0] <= slot <= entry[1]]
    if len(matches) != 1:
        raise AssertionError(f"slot {slot}: ambiguous owner {matches}")
    return matches[0]


def _check_markers(client, topo, slot, shard, src, dst, stable):
    lines = client.execute_command("CLUSTER", "NODES").decode().splitlines()
    local, = (line.split() for line in lines if "myself" in line.split()[2].split(","))
    marks = [part for part in local if part.startswith(f"[{slot}-")]
    if not marks:
        return
    if stable or shard not in (src, dst) or len(marks) != 1:
        raise AssertionError(f"slot {slot}: unexpected migration state {marks} on shard {shard}")
    peer = topo.shards[dst if shard == src else src]
    allowed = {f"[{slot}{direction}{node}]" for direction in ("->-", "-<-")
               for node in (peer.primary_id, peer.replica_id)}
    if marks[0] not in allowed:
        raise AssertionError(f"slot {slot}: unrelated migration peer {marks}")


def _inspect(topo, slot, src, dst, *, stable=False):
    owners = {}
    inventory = {}
    for shard in topo.shards:
        for node in (shard.primary, shard.replica):
            with direct(node.port) as client:
                owners[node.port] = _owner(client, slot)
                _check_markers(client, topo, slot, shard.shard_id, src, dst, stable)
                keys = _inventory(client, slot)
                if keys != inventory.setdefault(shard.shard_id, keys):
                    raise AssertionError(f"slot {slot}: replica keys differ on shard {shard.shard_id}")
    candidates = {(topo.shards[i].primary.port, topo.shards[i].primary_id.encode()): i for i in (src, dst)}
    if len(set(owners.values())) != 1 or next(iter(owners.values())) not in candidates:
        raise AssertionError(f"slot {slot}: unexpected or inconsistent owners {owners}")
    owner = candidates[next(iter(owners.values()))]
    donor = src if owner == dst else dst
    if any(keys for i, keys in inventory.items() if i not in (src, dst)):
        raise AssertionError(f"slot {slot}: keys on an unrelated shard")
    duplicates = inventory[src] & inventory[dst]
    if duplicates:
        raise AssertionError(f"slot {slot}: conflicting copies of {min(duplicates)!r}")
    return SlotPlan(slot, owner, donor, inventory[src] | inventory[dst], inventory[donor])


def _apply(topo, plan):
    owner, donor = topo.shards[plan.owner], topo.shards[plan.donor]
    # The owner must accept RESTORE-ASKING locally. ASKING on the other end
    # lets the non-owner address its imported keys without following MOVED.
    with direct(owner.primary.port) as current, direct(donor.primary.port) as other:
        current.execute_command("CLUSTER", "SETSLOT", plan.slot, "STABLE")
        if plan.misplaced:
            other.execute_command("CLUSTER", "SETSLOT", plan.slot, "IMPORTING", owner.primary_id)
            keys = sorted(plan.misplaced)
            for i in range(0, len(keys), 100):
                other.execute_command("ASKING")
                result = other.execute_command(
                    "MIGRATE", "127.0.0.1", owner.primary.port, "", 0, 5000, "KEYS", *keys[i:i+100]
                )
                if result != b"OK":
                    raise AssertionError(f"slot {plan.slot}: unexpected MIGRATE reply {result!r}")
        other.execute_command("CLUSTER", "SETSLOT", plan.slot, "STABLE")


def _verify(topo, plan, src, dst):
    final = _inspect(topo, plan.slot, src, dst, stable=True)
    if final.owner != plan.owner or final.misplaced or final.expected != plan.expected:
        raise AssertionError(f"slot {plan.slot}: owner or physical keys changed during recovery")
    owner = topo.shards[plan.owner]
    for node in (owner.primary, owner.replica):
        with direct(node.port) as client:
            if node == owner.replica:
                client.execute_command("READONLY")
            for key in plan.expected:
                if client.exists(key) != 1:
                    raise AssertionError(f"slot {plan.slot}: unreadable {key!r} on {node.port}")


def _converge(topo):
    topo.wait_cluster_ok(timeout_sec=30.0)
    if not topo.wait_converged(timeout_sec=30.0):
        raise AssertionError("migration recovery: replicas did not converge")
    for shard in topo.shards:
        pair(shard)


def recover_slots(topo, slots, src, dst, *, interrupted=None):
    """With all writers drained, honor the agreed owner. Never elect, overwrite or retry.

    Plan every slot before modifying any. If an operation fails partway, propagate
    the error and leave the shadow untouched. A fresh run must inspect both sides.
    """
    if not slots or src == dst:
        raise AssertionError("migration recovery requires slots and distinct endpoints")
    _converge(topo)
    plans = [_inspect(topo, slot, src, dst) for slot in slots]
    if interrupted is not None:
        cut, = (p for p in plans if p.slot == interrupted)
        if cut.owner != src or not cut.misplaced or any(p.owner != dst for p in plans if p != cut):
            raise AssertionError(f"slot {interrupted}: physical layout did not confirm the requested interruption")
    for plan in plans:
        _apply(topo, plan)
    _converge(topo)
    for plan in plans:
        _verify(topo, plan, src, dst)
    return plans


def verify_recovered_records(topo, shadow, plans):
    """Read the authoritative model directly, without MOVED or ASK redirects."""
    affected = {plan.slot: plan.owner for plan in plans}
    with ExitStack() as stack:
        primaries = {s.shard_id: stack.enter_context(direct(s.primary.port)) for s in topo.shards}
        replicas = {s.shard_id: stack.enter_context(direct(s.replica.port)) for s in topo.shards}
        for client in replicas.values():
            client.execute_command("READONLY")
        ports = {s.primary.port: s.shard_id for s in topo.shards}
        owners = {slot: ports[addr[1]] for lo, hi, addr, *_ in primaries[0].execute_command("CLUSTER", "SLOTS")
                  for slot in range(lo, hi + 1)}
        for mod in ("json", "json_idx", "bf", "hash_idx", "vec"):
            for rec in shadow.snapshot_by_module(mod):
                slot = key_slot(rec.key.encode())
                verify_record(primaries[owners[slot]], rec)
                if slot in affected:
                    verify_record(replicas[affected[slot]], rec)
