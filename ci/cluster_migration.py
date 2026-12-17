"""Run native MIGRATE using only the destination connection we verified."""
from concurrent.futures import ThreadPoolExecutor
import select
import socket
import time


def _verify(target, port, proc, deadline):
    # Use an independent RESP2 socket. After INFO, only the two servers speak
    # on this connection. In particular, never reconnect after losing it.
    target.sendall(b"INFO server persistence\r\n")
    data = bytearray()
    end = None
    while end is None or len(data) < end:
        remaining = deadline - time.monotonic()
        if remaining <= 0:
            raise TimeoutError(f"Timed out verifying MIGRATE target {port}")
        target.settimeout(remaining)
        chunk = target.recv(8192)
        if not chunk:
            raise EOFError(f"MIGRATE target {port} closed during INFO")
        data.extend(chunk)
        if end is None and b"\r\n" in data:
            start = data.index(b"\r\n") + 2
            size = data[1:start - 2]
            if data[:1] != b"$" or not size.isdigit() or size.startswith(b"0") or len(size) > 8:
                raise RuntimeError(f"Invalid INFO header on MIGRATE target {port}")
            end = start + int(size) + 2
        if len(data) > 1024 * 1024:
            raise RuntimeError(f"Oversized INFO on MIGRATE target {port}")
    if len(data) != end or data[-2:] != b"\r\n":
        raise RuntimeError(f"Invalid INFO reply on MIGRATE target {port}")
    fields = dict(line.split(":", 1) for line in data[start:-2].decode().splitlines() if ":" in line)
    actual = fields.get("process_id")
    if proc.poll() is not None or actual != str(proc.pid) or fields.get("loading") != "0":
        raise RuntimeError(f"Expected live MIGRATE target pid {proc.pid} on port {port}, got {actual}")


def _relay(listener, target, done):
    # The source caches MIGRATE sockets. Keep the listening address reserved
    # until its command returns, but accept only this single connection.
    if done in select.select([listener, done], [], [])[0]:
        return False
    try:
        return _forward(listener.accept()[0], target, done)
    finally:
        # MIGRATE may retry a failed transfer internally. Reject subsequent
        # sockets without reconnecting to the target or releasing our port.
        while done not in select.select([listener, done], [], [])[0]:
            listener.accept()[0].close()


def _forward(source, target, done):
    with source:
        source.settimeout(5)
        target.settimeout(5)
        for conn in (source, target):
            conn.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
        forwarded = False
        while True:
            ready = select.select([done, source, target], [], [])[0]
            if done in ready:
                return forwarded
            for reader in ready:
                chunk = reader.recv(65536)
                if not chunk:
                    return forwarded
                writer = target if reader is source else source
                writer.sendall(chunk)
                forwarded = True


def migrate(command, port, proc, key, *options):
    """Relay the engine's own SELECT/RESTORE stream, including binary payloads.

    An INFO on a separate probe connection cannot protect a new connection
    opened by MIGRATE. Bind a one-shot loopback listener *after* pinning the
    target socket to the owned child. A replacement never receives a RESTORE.
    """
    if proc is None or proc.poll() is not None:
        raise RuntimeError(f"No live MIGRATE target on port {port}")
    deadline = time.monotonic() + 5
    with socket.create_connection(("127.0.0.1", port), timeout=5) as target, socket.socket() as listener:
        _verify(target, port, proc, deadline)
        listener.bind(("127.0.0.1", 0))
        listener.listen(1)
        done, notify = socket.socketpair()
        with done, notify, ThreadPoolExecutor(max_workers=1) as pool:
            relay = pool.submit(_relay, listener, target, done)
            try:
                result = command("MIGRATE", "127.0.0.1", listener.getsockname()[1], key, 0, 5000, *options)
            finally:
                notify.close()
            if not relay.result() or result not in ("OK", b"OK"):
                raise RuntimeError(f"MIGRATE to port {port} failed: {result!r}")
            if proc.poll() is not None:
                raise RuntimeError(f"MIGRATE target pid {proc.pid} exited unexpectedly")
            return result
