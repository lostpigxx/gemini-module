"""Assert completion and child status before comparing digests or restarting a server."""
from pathlib import Path
import socket
import threading
import time


class RedisPersistence:
    """Use raw start replies on a dedicated, decoded redis-py test client."""
    def __init__(self, client):
        self.client = client
        # redis-py can convert any non-error reply (even PONG) to True.
        for command in ("BGSAVE", "BGREWRITEAOF"):
            client.set_response_callback(command, lambda reply, **kwargs: reply)

    def cmd(self, *args):
        return self.client.execute_command(*args)


def active_rdb_base(directory):
    folder = Path(directory) / "appendonlydir"
    manifest = (folder / "appendonly.aof.manifest").read_text()
    bases = []
    for line in manifest.splitlines():
        fields = line.split()
        if len(fields) >= 6 and fields[0] == "file" and fields[4:6] == ["type", "b"]:
            bases.append(folder / fields[1])
    if len(bases) != 1 or bases[0].suffix != ".rdb" or not bases[0].stat().st_size:
        raise AssertionError(f"Expected one nonempty active RDB base: {manifest}")
    return bases[0]


def rewrite_aof(client, timeout, *, snapshot=False, rdb_dir=None):
    """Require this request to start and finish its own rewrite within one budget."""
    before = active_rdb_base(rdb_dir) if rdb_dir is not None else None
    wait_persistence(client, "aof", timeout, rewrite=True, snapshot=snapshot)
    if before is not None and active_rdb_base(rdb_dir) == before:
        raise AssertionError(f"AOF rewrite did not replace {before}")


def bgsave(client, timeout, *, defer=False, previous=None):
    """Start an explicit child with automatic saves disabled.

    For concurrent workloads return the expected counter and check it at
    the next bgsave(previous=...) or wait_persistence(expected_saves=...).
    """
    return wait_persistence(client, "rdb", timeout, save=True, defer=defer, expected_saves=previous)


def _counter(info, name):
    value = info[name]
    if not (value.isascii() and value.isdecimal()):
        raise AssertionError(f"Bad {name} counter: {value!r}")
    return int(value)


def wait_persistence(client, kind, timeout, *, rewrite=False, snapshot=False, save=False, defer=False,
                     expected_saves=None):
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

    def require_ok(*args):
        reply = client.cmd(*args)
        if reply != "OK":
            raise AssertionError(f"{args} failed: {reply!r}")

    timer = threading.Timer(timeout, interrupt)
    timer.start()
    try:
        setting = "auto-aof-rewrite-percentage"
        before = None
        if rewrite:
            config = client.cmd("CONFIG", "GET", setting)
            previous = config[setting] if isinstance(config, dict) else config[1]
            # Only reserve the handoff. A concurrent size-triggered child must
            # neither satisfy the counter nor race the explicit command.
            require_ok("CONFIG", "SET", setting, 0)
        while time.monotonic() < deadline:
            raw = client.cmd("INFO", "persistence")
            if isinstance(raw, dict):
                info = {name: str(value) for name, value in raw.items()}
            else:
                info = dict(line.split(":", 1) for line in raw.splitlines() if ":" in line)
            if info[running] == "0" and (kind != "aof" or info["aof_rewrite_scheduled"] == "0"):
                if info[status] != "ok":
                    raise AssertionError(f"{status} failed: {info}")
                if expected_saves is not None and _counter(info, "rdb_saves") != expected_saves:
                    raise AssertionError(f"Expected rdb_saves={expected_saves}: {info}")
                if save:
                    expected_saves = _counter(info, "rdb_saves") + 1
                    if time.monotonic() >= deadline:
                        break
                    reply = client.cmd("BGSAVE")
                    if reply != "Background saving started":
                        raise AssertionError(f"BGSAVE did not start: {reply!r}")
                    if defer:
                        break
                    save = False
                    continue
                if not rewrite:
                    break
                count = _counter(info, "aof_rewrites")
                if before is not None:
                    if count != before + 1:
                        raise AssertionError(f"Expected one AOF rewrite after {before}, got {count}: {info}")
                    require_ok("CONFIG", "SET", setting, previous)
                    break
                if info["rdb_bgsave_in_progress"] == "0":
                    before = count
                    if snapshot:
                        assert info["rdb_last_bgsave_status"] == "ok", info
                        require_ok("SAVE")
                    if time.monotonic() >= deadline:
                        break
                    reply = client.cmd("BGREWRITEAOF")
                    if reply != "Background append only file rewriting started":
                        raise AssertionError(f"BGREWRITEAOF did not start: {reply!r}")
                    continue
            time.sleep(max(0, min(0.05, deadline - time.monotonic())))
    except Exception as exc:
        # Failure aborts the owned instance. Never send another command on
        # a socket that may still have part of a timed-out reply in flight.
        if time.monotonic() >= deadline:
            raise TimeoutError(f"{kind} persistence exceeded {timeout}s: {info}") from exc
        raise
    finally:
        timer.cancel()
        timer.join()
    if time.monotonic() >= deadline:
        raise TimeoutError(f"{kind} did not finish in {timeout}s: {info}")
    if defer:
        return expected_saves
