"""Shared Linux/macOS cluster fixtures. Keep reservations until the test process exits."""
import errno
import fcntl
import os
import signal
import socket
import threading
import time
from contextlib import ExitStack, contextmanager

# Byte-range locks belong to the process, so retain one fd and track our own allocations.
# A crashed test automatically releases its leases. Never unlink the shared lock file.
_lock = os.open(f"/tmp/gemini-cluster-{os.getuid()}.lock", os.O_CREAT | os.O_RDWR | os.O_NOFOLLOW, 0o600)
_reserved = set()


def bus_port(port):
    # MEET opens a server-to-server connection. An unrelated process that
    # later binds our client port must not join via the default port + 10000.
    return port + 15000


def cluster_ports(count):
    # Disjoint client/bus/RPC ranges below the usual Linux ephemeral port range.
    # Cooperating scripts cannot take a port between the probe and redis-server bind.
    ports = []
    for base in range(10000, 12000):
        if base in _reserved:
            continue
        try:
            fcntl.lockf(_lock, fcntl.LOCK_EX | fcntl.LOCK_NB, 1, base)
        except OSError as error:
            if error.errno not in (errno.EACCES, errno.EAGAIN):
                raise
            continue
        try:
            with ExitStack() as stack:
                for port in (base, base + 10000, bus_port(base), base + 20000):
                    sock = stack.enter_context(socket.socket())
                    sock.bind(("127.0.0.1", port))
        except OSError as error:
            fcntl.lockf(_lock, fcntl.LOCK_UN, 1, base)
            if error.errno != errno.EADDRINUSE:
                raise
            continue
        _reserved.add(base)
        ports.append(base)
        if len(ports) == count:
            return ports
    raise RuntimeError(f"Cannot reserve {count} client, default bus, fixture bus and RPC ports")


@contextmanager
def paused_node(proc, resume_after=None):
    """Start the RPC test window only after the whole child has stopped."""
    timer = None
    proc.send_signal(signal.SIGSTOP)
    try:
        deadline = time.monotonic() + 1
        while True:
            pid, status = os.waitpid(proc.pid, os.WUNTRACED | os.WNOHANG)
            if pid:
                if not os.WIFSTOPPED(status):
                    proc.returncode = os.waitstatus_to_exitcode(status)
                    raise RuntimeError(f"Node {pid} exited before SIGSTOP: {proc.returncode}")
                if os.WSTOPSIG(status) != signal.SIGSTOP:
                    raise RuntimeError(f"Unexpected stop signal on node {pid}: {os.WSTOPSIG(status)}")
                break
            if time.monotonic() >= deadline:
                raise TimeoutError(f"Node {proc.pid} did not acknowledge SIGSTOP")
            time.sleep(0.001)
        if resume_after is not None:
            timer = threading.Timer(resume_after, proc.send_signal, args=(signal.SIGCONT,))
            timer.start()
        yield
    finally:
        if timer is not None:
            timer.cancel()
            timer.join()
        proc.send_signal(signal.SIGCONT)


def wait_for_seed(masters, replicas):
    # The cluster client writes on different connections. WAIT on the admin
    # connections would only cover their own last writes, not the seed data.
    targets = {port: c.info("replication") for _, port, c in masters}
    start = time.monotonic()
    while True:
        caught_up = set()
        progress = {}
        for _, port, c in replicas:
            info = c.info("replication")
            primary = info.get("master_port")
            target = targets.get(primary, {})
            applied = info.get("slave_repl_offset", -1)
            offset = target.get("master_repl_offset")
            link = info.get("master_link_status")
            same_history = primary in targets and info["master_replid"] == target["master_replid"]
            progress[port] = (primary, link, same_history, applied, offset)
            if link == "up" and same_history and offset is not None and applied >= offset:
                caught_up.add(primary)
        elapsed = time.monotonic() - start
        if caught_up == targets.keys():
            print(f"  Seed replicated in {elapsed:.3f}s (primary, link, same history, applied, target): {progress}")
            return
        if elapsed >= 10:
            raise AssertionError(f"Seed replication timeout after {elapsed:.3f}s: {progress}")
        time.sleep(0.05)
