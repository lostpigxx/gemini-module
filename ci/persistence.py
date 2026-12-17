"""Assert completion and child status before comparing digests or restarting a server."""
import socket
import threading
import time


def wait_persistence(client, kind, timeout):
    running, status = {
        "aof": ("aof_rewrite_in_progress", "aof_last_bgrewrite_status"),
        "rdb": ("rdb_bgsave_in_progress", "rdb_last_bgsave_status"),
    }[kind]
    deadline = time.monotonic() + timeout
    info = {}

    # The clients use both recv() and buffered makefile() reads. A per-recv
    # timeout alone can be restarted indefinitely by a trickle of bytes.
    def interrupt():
        sock = getattr(client, "sock", None)
        if sock is not None:
            try:
                sock.shutdown(socket.SHUT_RDWR)
            except OSError:
                pass

    timer = threading.Timer(timeout, interrupt)
    timer.start()
    try:
        while time.monotonic() < deadline:
            try:
                raw = client.cmd("INFO", "persistence")
            except Exception as exc:
                if time.monotonic() < deadline:
                    raise
                raise TimeoutError(f"{kind} INFO exceeded {timeout}s: {info}") from exc
            info = dict(line.split(":", 1) for line in raw.splitlines() if ":" in line)
            if info[running] == "0" and (kind != "aof" or info["aof_rewrite_scheduled"] == "0"):
                if info[status] != "ok":
                    raise AssertionError(f"{status} failed: {info}")
                break
            time.sleep(max(0, min(0.05, deadline - time.monotonic())))
    finally:
        timer.cancel()
        timer.join()
    if time.monotonic() >= deadline:
        raise TimeoutError(f"{kind} did not finish in {timeout}s: {info}")
