"""Assert completion and child status before comparing digests or restarting a server."""
import time


def wait_persistence(client, kind, timeout):
    running, status = {
        "aof": ("aof_rewrite_in_progress", "aof_last_bgrewrite_status"),
        "rdb": ("rdb_bgsave_in_progress", "rdb_last_bgsave_status"),
    }[kind]
    deadline = time.monotonic() + timeout
    while True:
        raw = client.cmd("INFO", "persistence")
        info = dict(line.split(":", 1) for line in raw.splitlines() if ":" in line)
        if info[running] == "0" and (kind != "aof" or info["aof_rewrite_scheduled"] == "0"):
            if info[status] != "ok":
                raise AssertionError(f"{status} failed: {info}")
            return
        if time.monotonic() >= deadline:
            raise TimeoutError(f"{kind} did not finish in {timeout}s: {info}")
        time.sleep(0.05)
