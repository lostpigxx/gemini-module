"""3-Primary x 3-Replica Redis 7 Cluster topology with all 3 Gemini modules loaded."""

from __future__ import annotations

import dataclasses
import os
import random
import shutil
import signal
import socket
import tempfile
import threading
import time
from typing import Callable, Dict, List, Optional, Tuple

import redis
from redis.cluster import RedisCluster

from .config import SoakConfig
from .topology import BaseTopology, RedisNode


def parse_kv_list(arr: list) -> dict:
    out = {}
    for i in range(0, len(arr) - 1, 2):
        k = arr[i].decode() if isinstance(arr[i], bytes) else arr[i]
        v = arr[i + 1].decode() if isinstance(arr[i + 1], bytes) else arr[i + 1]
        out[k] = v
    return out


def find_free_cluster_ports(count: int) -> List[int]:
    """Find `count` free ports whose cluster bus (p+10000) and search RPC (p+20000) are free."""
    ports: List[int] = []
    sockets: List[socket.socket] = []
    candidates = list(range(20000, 30000))
    random.shuffle(candidates)
    try:
        for p in candidates:
            if len(ports) >= count:
                break
            s = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
            bus = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
            rpc = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
            try:
                s.bind(("127.0.0.1", p))
                bus.bind(("127.0.0.1", p + 10000))
                rpc.bind(("127.0.0.1", p + 20000))
            except OSError:
                rpc.close()
                bus.close()
                s.close()
                continue
            sockets.extend([s, bus, rpc])
            ports.append(p)
        if len(ports) < count:
            raise RuntimeError(f"Could not find {count} free cluster port triplets in [20000, 29999]")
    finally:
        for s in sockets:
            s.close()
    return ports


@dataclasses.dataclass
class ClusterShard:
    shard_id: int
    primary: RedisNode
    replica: RedisNode
    primary_id: str = ""
    replica_id: str = ""


class ClusterTopology(BaseTopology):
    """Manages a 3-shard (3 primaries + 3 replicas) Redis 7 Cluster with Gemini modules."""

    SLOT_RANGES: Tuple[Tuple[int, int], ...] = (
        (0, 5460),
        (5461, 10922),
        (10923, 16383),
    )

    def __init__(self, cfg: SoakConfig, base_dir: Optional[str] = None):
        self.cfg = cfg
        self.base_dir = base_dir or tempfile.mkdtemp(prefix="gemini_cluster_soak_")
        self.owned_dir = base_dir is None
        self.role_lock = threading.RLock()
        self.fork_lock = threading.Lock()

        ports = find_free_cluster_ports(6)
        self.shards: List[ClusterShard] = []
        for s in range(3):
            p_node = RedisNode(
                f"s{s}_n0", ports[s * 2], os.path.join(self.base_dir, f"s{s}_n0"), cfg
            )
            r_node = RedisNode(
                f"s{s}_n1", ports[s * 2 + 1], os.path.join(self.base_dir, f"s{s}_n1"), cfg
            )
            self.shards.append(ClusterShard(shard_id=s, primary=p_node, replica=r_node))

    def _cluster_extra_conf(self, node: RedisNode) -> List[str]:
        return [
            "cluster-enabled yes",
            f"cluster-config-file nodes-{node.port}.conf",
            "cluster-node-timeout 2000",
            "cluster-replica-validity-factor 0",
            "cluster-allow-reads-when-down no",
        ]

    def start(self) -> None:
        # 1. Start all 6 cluster nodes
        for node in self.all_nodes():
            node.write_conf(replicaof=None, extra_lines=self._cluster_extra_conf(node))
            node.start(timeout_sec=30.0)

        # 2. Assign slots to the 3 initial primaries and record node IDs
        for shard, (lo, hi) in zip(self.shards, self.SLOT_RANGES):
            pc = shard.primary.connect(decode_responses=True, timeout=10.0)
            try:
                pc.execute_command("CLUSTER", "ADDSLOTS", *range(lo, hi + 1))
                shard.primary_id = str(pc.execute_command("CLUSTER", "MYID"))
            finally:
                pc.close()
            rc = shard.replica.connect(decode_responses=True, timeout=10.0)
            try:
                shard.replica_id = str(rc.execute_command("CLUSTER", "MYID"))
            finally:
                rc.close()

        # 3. CLUSTER MEET from shard 0 primary to all other 5 nodes
        p0 = self.shards[0].primary.connect(decode_responses=True, timeout=10.0)
        try:
            for node in self.all_nodes():
                if node.port != self.shards[0].primary.port:
                    p0.execute_command("CLUSTER", "MEET", "127.0.0.1", node.port)
        finally:
            p0.close()

        # 4. Wait for all 6 nodes to discover each other
        deadline = time.monotonic() + 20.0
        while time.monotonic() < deadline:
            known_ok = True
            for node in self.all_nodes():
                try:
                    c = node.connect(decode_responses=True, timeout=3.0)
                    info = c.execute_command("CLUSTER", "INFO")
                    c.close()
                    if "cluster_known_nodes:6" not in str(info):
                        known_ok = False
                        break
                except Exception:
                    known_ok = False
                    break
            if known_ok:
                break
            time.sleep(0.15)
        else:
            raise RuntimeError("Cluster nodes did not discover all 6 members in time")

        # 5. Attach each replica to its shard primary
        for shard in self.shards:
            rc = shard.replica.connect(decode_responses=True, timeout=10.0)
            try:
                rc.execute_command("CLUSTER", "REPLICATE", shard.primary_id)
            finally:
                rc.close()

        # 6. Wait for cluster_state:ok, replication links up, and search RPC peer discovery
        self.wait_cluster_ok(timeout_sec=30.0)
        self.wait_converged(timeout_sec=30.0)

    def all_nodes(self) -> List[RedisNode]:
        out: List[RedisNode] = []
        for s in self.shards:
            out.append(s.primary)
            out.append(s.replica)
        return out

    def primary_nodes(self) -> List[RedisNode]:
        with self.role_lock:
            return [s.primary for s in self.shards]

    def replica_nodes(self) -> List[RedisNode]:
        with self.role_lock:
            return [s.replica for s in self.shards]

    def labeled_nodes(self) -> List[Tuple[str, RedisNode]]:
        with self.role_lock:
            out: List[Tuple[str, RedisNode]] = []
            for s in self.shards:
                out.append((f"s{s.shard_id}_primary", s.primary))
                out.append((f"s{s.shard_id}_replica", s.replica))
            return out

    def connect_cluster(
        self,
        decode_responses: bool = False,
        timeout: float = 10.0,
    ) -> RedisCluster:
        from redis.cluster import ClusterNode

        startup = [ClusterNode("127.0.0.1", n.port) for n in self.primary_nodes()]
        return RedisCluster(
            startup_nodes=startup,
            decode_responses=decode_responses,
            socket_timeout=timeout,
            socket_connect_timeout=timeout,
            skip_full_coverage_check=True,
            cluster_error_retry_attempts=5,
        )

    def refresh_roles(self) -> None:
        """Sync each shard's (primary, replica) pointers with live Redis INFO replication roles."""
        with self.role_lock:
            for shard in self.shards:
                if not shard.primary.is_alive() or not shard.replica.is_alive():
                    continue
                try:
                    pc = shard.primary.connect(decode_responses=True, timeout=2.0)
                    p_role = pc.info("replication").get("role")
                    pc.close()
                    rc = shard.replica.connect(decode_responses=True, timeout=2.0)
                    r_role = rc.info("replication").get("role")
                    rc.close()
                    if p_role == "slave" and r_role == "master":
                        shard.primary, shard.replica = shard.replica, shard.primary
                        shard.primary_id, shard.replica_id = shard.replica_id, shard.primary_id
                except Exception:
                    pass

    def wait_cluster_ok(self, timeout_sec: float = 30.0, check_rpc: bool = True) -> None:
        deadline = time.monotonic() + timeout_sec
        while time.monotonic() < deadline:
            all_ok = True
            for node in self.all_nodes():
                if not node.is_alive():
                    all_ok = False
                    break
                try:
                    c = node.connect(decode_responses=True, timeout=3.0)
                    cinfo = str(c.execute_command("CLUSTER", "INFO"))
                    c.close()
                    if "cluster_state:ok" not in cinfo:
                        all_ok = False
                        break
                except Exception:
                    all_ok = False
                    break
            if all_ok:
                break
            time.sleep(0.2)
        else:
            raise RuntimeError("Cluster did not reach cluster_state:ok in time")

        self.refresh_roles()

        if not check_rpc or "search" not in self.cfg.modules:
            return

        # Wait for full gemini-search RPC peer discovery across all primaries
        rpc_deadline = time.monotonic() + min(20.0, timeout_sec)
        while time.monotonic() < rpc_deadline:
            rpc_ok = True
            for pnode in self.primary_nodes():
                try:
                    c = pnode.connect(decode_responses=True, timeout=3.0)
                    dbg = parse_kv_list(c.execute_command("FT._DEBUG", "CLUSTER"))
                    c.close()
                    nodes_list = dbg.get("nodes", [])
                    if not nodes_list:
                        rpc_ok = False
                        break
                    for n_entry in nodes_list:
                        nd = parse_kv_list(n_entry)
                        if int(nd.get("discovered", 0)) != 1:
                            rpc_ok = False
                            break
                except Exception:
                    rpc_ok = False
                    break
                if not rpc_ok:
                    break
            if rpc_ok:
                return
            time.sleep(0.15)
        raise RuntimeError("Cluster search RPC peers did not finish discovery in time")

    def wait_converged(self, timeout_sec: float = 30.0) -> bool:
        """Wait for all 3 shards' replicas to reach link=up and catch up to primary offset."""
        deadline = time.monotonic() + timeout_sec
        while time.monotonic() < deadline:
            all_synced = True
            for shard in self.shards:
                if not shard.primary.is_alive() or not shard.replica.is_alive():
                    all_synced = False
                    break
                try:
                    pc = shard.primary.connect(decode_responses=True, timeout=3.0)
                    rc = shard.replica.connect(decode_responses=True, timeout=3.0)
                    pinfo = pc.info("replication")
                    rinfo = rc.info("replication")
                    pc.close()
                    rc.close()
                    p_off = int(pinfo.get("master_repl_offset", 0))
                    r_off = int(rinfo.get("slave_repl_offset", -1))
                    if rinfo.get("master_link_status") != "up" or r_off < p_off:
                        all_synced = False
                        break
                except Exception:
                    all_synced = False
                    break
            if all_synced:
                return True
            time.sleep(0.15)
        return False

    def wait_lazyfree_drained(
        self, node: Optional[RedisNode] = None, timeout_sec: float = 30.0
    ) -> None:
        targets = [node] if node is not None else self.all_nodes()
        deadline = time.monotonic() + timeout_sec
        while time.monotonic() < deadline:
            all_done = True
            for n in targets:
                if not n.is_alive():
                    continue
                try:
                    c = n.connect(decode_responses=True, timeout=3.0)
                    mem = c.info("memory")
                    c.close()
                    if int(mem.get("lazyfree_pending_objects", 0)) > 0:
                        all_done = False
                except Exception:
                    all_done = False
            if all_done:
                return
            time.sleep(0.1)

    def wait_no_fork_in_progress(self, timeout_sec: float = 60.0) -> None:
        deadline = time.monotonic() + timeout_sec
        while time.monotonic() < deadline:
            busy = False
            for node in self.all_nodes():
                if not node.is_alive():
                    continue
                try:
                    c = node.connect(decode_responses=True, timeout=3.0)
                    p = c.info("persistence")
                    c.close()
                    if (
                        int(p.get("rdb_bgsave_in_progress", 0))
                        or int(p.get("aof_rewrite_in_progress", 0))
                        or int(p.get("loading", 0))
                    ):
                        busy = True
                except Exception:
                    busy = True
            if not busy:
                return
            time.sleep(0.2)
        raise RuntimeError("Timed out waiting for cluster background fork/load to complete")

    def slot_owner_shard(self, slot: int) -> int:
        """Return shard_id currently owning `slot`."""
        p0 = self.shards[0].primary.connect(decode_responses=True, timeout=5.0)
        try:
            slots_info = p0.execute_command("CLUSTER", "SLOTS")
        finally:
            p0.close()
        port_to_shard = {s.primary.port: s.shard_id for s in self.shards}
        for entry in slots_info:
            lo, hi = int(entry[0]), int(entry[1])
            if lo <= slot <= hi:
                master_port = int(entry[2][1])
                if master_port in port_to_shard:
                    return port_to_shard[master_port]
        raise RuntimeError(f"Could not determine owner shard for slot {slot}")

    def migrate_slot(self, slot: int, src_shard_idx: int, dst_shard_idx: int) -> int:
        """Live-migrate all keys in `slot` from src_shard to dst_shard."""
        src_shard = self.shards[src_shard_idx]
        dst_shard = self.shards[dst_shard_idx]
        src_c = src_shard.primary.connect(decode_responses=False, timeout=10.0)
        dst_c = dst_shard.primary.connect(decode_responses=False, timeout=10.0)
        try:
            dst_c.execute_command("CLUSTER", "SETSLOT", slot, "IMPORTING", src_shard.primary_id)
            src_c.execute_command("CLUSTER", "SETSLOT", slot, "MIGRATING", dst_shard.primary_id)
            moved = 0
            while True:
                keys = src_c.execute_command("CLUSTER", "GETKEYSINSLOT", slot, 100)
                if not keys:
                    break
                try:
                    src_c.execute_command(
                        "MIGRATE", "127.0.0.1", dst_shard.primary.port, "", 0, 5000, "REPLACE", "KEYS", *keys
                    )
                    moved += len(keys)
                except redis.ResponseError as e:
                    # Handle transient single-key race (expired/deleted between GETKEYSINSLOT and MIGRATE)
                    if "NOKEY" in str(e):
                        continue
                    # Fallback key-by-key migration to isolate any raced key
                    for k in keys:
                        try:
                            src_c.execute_command(
                                "MIGRATE", "127.0.0.1", dst_shard.primary.port, k, 0, 5000, "REPLACE"
                            )
                            moved += 1
                        except redis.ResponseError:
                            pass
            for s in self.shards:
                pc = s.primary.connect(decode_responses=True, timeout=5.0)
                try:
                    pc.execute_command("CLUSTER", "SETSLOT", slot, "NODE", dst_shard.primary_id)
                finally:
                    pc.close()
            return moved
        finally:
            src_c.close()
            dst_c.close()

    def failover_shard(self, shard_idx: int, use_kill9: bool = True) -> str:
        """Kill primary of shard_idx, promote its replica, restart old primary as replica."""
        shard = self.shards[shard_idx]
        old_p = shard.primary
        old_r = shard.replica

        if use_kill9:
            old_p.stop(force_kill=True)
            # Wait for automatic cluster failover; fall back to TAKEOVER if election is slow
            deadline = time.monotonic() + 8.0
            promoted = False
            while time.monotonic() < deadline:
                try:
                    rc = old_r.connect(decode_responses=True, timeout=3.0)
                    role = rc.info("replication").get("role")
                    rc.close()
                    if role == "master":
                        promoted = True
                        break
                except Exception:
                    pass
                time.sleep(0.2)
            if not promoted:
                rc = old_r.connect(decode_responses=True, timeout=5.0)
                try:
                    rc.execute_command("CLUSTER", "FAILOVER", "TAKEOVER")
                finally:
                    rc.close()
                for _ in range(30):
                    rc = old_r.connect(decode_responses=True, timeout=3.0)
                    role = rc.info("replication").get("role")
                    rc.close()
                    if role == "master":
                        break
                    time.sleep(0.2)
        else:
            rc = old_r.connect(decode_responses=True, timeout=5.0)
            try:
                rc.execute_command("CLUSTER", "FAILOVER")
            finally:
                rc.close()
            for _ in range(30):
                rc = old_r.connect(decode_responses=True, timeout=3.0)
                role = rc.info("replication").get("role")
                rc.close()
                if role == "master":
                    break
                time.sleep(0.2)

        with self.role_lock:
            shard.primary, shard.replica = old_r, old_p
            shard.primary_id, shard.replica_id = shard.replica_id, shard.primary_id

        if use_kill9:
            # Restart old primary; Redis Cluster automatically demotes it to replica of new primary
            old_p.start(timeout_sec=45.0)

        self.wait_cluster_ok(timeout_sec=30.0)
        self.wait_converged(timeout_sec=30.0)
        return f"shard={shard_idx} new_primary={shard.primary.name}:{shard.primary.port}"

    def outage_shard(
        self, shard_idx: int, hold_sec: float = 6.0, event: Optional[Callable[[str], None]] = None
    ) -> Tuple[bool, str]:
        """Briefly SIGSTOP both primary & replica of a shard to trigger CLUSTERDOWN, then SIGCONT."""
        shard = self.shards[shard_idx]
        p_pid = shard.primary.pid()
        r_pid = shard.replica.pid()
        if p_pid is None or r_pid is None:
            raise RuntimeError(f"Shard {shard_idx} processes not alive")

        observer = self.shards[(shard_idx + 1) % 3].primary
        clusterdown_seen = False
        try:
            os.kill(p_pid, signal.SIGSTOP)
            os.kill(r_pid, signal.SIGSTOP)
            if event:
                event("pause")
            deadline = time.monotonic() + max(hold_sec, 6.0)
            while time.monotonic() < deadline:
                try:
                    oc = observer.connect(decode_responses=True, timeout=2.0)
                    cinfo = str(oc.execute_command("CLUSTER", "INFO"))
                    oc.close()
                    if "cluster_state:fail" in cinfo:
                        clusterdown_seen = True
                        break
                except Exception:
                    pass
                time.sleep(0.15)
            if event:
                event("down" if clusterdown_seen else "no_down")
            # Keep down briefly so in-flight workers observe CLUSTERDOWN / timeouts
            time.sleep(0.4)
        finally:
            # Always resume both processes even if an exception occurred
            for pid in (p_pid, r_pid):
                try:
                    os.kill(pid, signal.SIGCONT)
                except OSError:
                    pass

        if event:
            event("resume")
        self.wait_cluster_ok(timeout_sec=30.0)
        if not self.wait_converged(timeout_sec=30.0):
            raise AssertionError(f"Shard {shard_idx} outage: replicas did not converge after recovery")
        return clusterdown_seen, f"shard={shard_idx} outage recovered (clusterdown_seen={clusterdown_seen})"

    def stop(self) -> None:
        for node in self.all_nodes():
            node.stop(save=False)
        if self.owned_dir and not self.cfg.keep_on_fail:
            shutil.rmtree(self.base_dir, ignore_errors=True)

    def snapshot_info(self) -> Dict[str, Dict[str, object]]:
        out: Dict[str, Dict[str, object]] = {}
        for label, node in self.labeled_nodes():
            try:
                c = node.connect(decode_responses=True, timeout=3.0)
                out[label] = {
                    "port": node.port,
                    "memory": c.info("memory"),
                    "stats": c.info("stats"),
                    "replication": c.info("replication"),
                    "cluster_info": c.execute_command("CLUSTER", "INFO"),
                }
                c.close()
            except Exception as e:
                out[label] = {"port": node.port, "error": str(e)}
        return out
