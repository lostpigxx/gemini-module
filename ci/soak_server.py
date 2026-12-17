"""Own a foreground Redis/Valkey child and the exact connection verified at startup."""
from contextlib import contextmanager
from pathlib import Path
import signal
import subprocess
import sys
import time


# redis-py can turn socket.timeout (an alias of TimeoutError) into a retried
# command. Keep the alarm outside that hierarchy until the probe unwinds.
class _StartupExpired(Exception):
    pass


@contextmanager
def startup_deadline(port, seconds):
    """Startup runs on the main thread. Interrupt even a partial HELLO or INFO."""
    deadline = time.monotonic() + seconds

    def expired(*_):
        raise _StartupExpired(f"Server on port {port} exceeded {seconds}s startup deadline")

    if signal.getitimer(signal.ITIMER_REAL)[0]:
        raise RuntimeError("Cannot replace an active startup timer")
    previous = signal.signal(signal.SIGALRM, expired)
    try:
        signal.setitimer(signal.ITIMER_REAL, seconds)
        yield deadline
        if time.monotonic() >= deadline:
            expired()
    except _StartupExpired as exc:
        raise TimeoutError(str(exc)) from exc
    finally:
        signal.setitimer(signal.ITIMER_REAL, 0)
        signal.signal(signal.SIGALRM, previous)


class SoakServer:
    def __init__(self, command, port, directory, client, timeout, *, shutdown=False, stop_timeout=5):
        self.port = port
        self.factory = client
        self.shutdown = shutdown
        self.stop_timeout = stop_timeout
        self.log = Path(directory) / f"server_{port}.log"
        self.client = None
        # Never block the child on an unread pipe. Keep earlier generations' logs.
        with self.log.open("ab") as log:
            self.proc = subprocess.Popen([*command, "--bind", "127.0.0.1", "--daemonize", "no"],
                                         stdout=log, stderr=subprocess.STDOUT)
        try:
            self.client = self.connect(timeout)
        except BaseException:
            self.abort()
            raise

    def require_running(self):
        rc = self.proc.poll()
        if rc is not None:
            raise RuntimeError(f"Server pid {self.proc.pid} port {self.port} exited unexpectedly: {rc}")

    def connect(self, timeout=0):
        """Only startup may wait for bind/loading. Each worker verifies its own socket."""
        if not timeout:
            return self._connect(None)
        with startup_deadline(self.port, timeout) as deadline:
            return self._connect(deadline)

    def _connect(self, deadline):
        while True:
            self.require_running()
            try:
                client = self.factory("127.0.0.1", self.port)
            except ConnectionRefusedError:
                if deadline is None:
                    raise
            else:
                try:
                    previous = client.sock.gettimeout()
                    if deadline is not None:
                        client.sock.settimeout(max(0.001, deadline - time.monotonic()))
                    info = client.cmd("INFO", "server", "persistence")
                    fields = dict(line.split(":", 1) for line in info.splitlines() if ":" in line)
                    actual = fields.get("process_id")
                    if actual != str(self.proc.pid):
                        raise RuntimeError(f"Port {self.port} belongs to pid {actual}, expected {self.proc.pid}")
                    if fields.get("loading") == "0":
                        if client.cmd("PING") != "PONG":
                            raise RuntimeError(f"Server {self.proc.pid} did not answer PING")
                        self.require_running()
                        if deadline is not None and time.monotonic() >= deadline:
                            raise TimeoutError(f"Late readiness reply from pid {self.proc.pid}")
                        client.sock.settimeout(previous)
                        return client
                    if fields.get("loading") != "1" or deadline is None:
                        raise RuntimeError(f"Unexpected loading state from pid {actual}: {fields.get('loading')}")
                except BaseException:
                    client.close()
                    raise
                client.close()
            remaining = deadline - time.monotonic()
            if remaining <= 0:
                raise TimeoutError(f"Server pid {self.proc.pid} on port {self.port} did not become ready")
            time.sleep(min(0.05, remaining))

    def abort(self):
        # Never reconnect to an unverified port to clean up, even on startup failure.
        if self.client is not None:
            self.client.close()
            self.client = None
        if self.proc.poll() is None:
            self.proc.kill()
        self.proc.wait()
        if self.log.exists():
            with self.log.open("rb") as log:
                log.seek(max(0, self.log.stat().st_size - 2048))
                print(f"{self.log} pid={self.proc.pid} exit={self.proc.returncode}\n"
                      f"{log.read().decode(errors='replace')}", file=sys.stderr)

    def stop(self):
        if self.client is None:
            return
        try:
            self.require_running()
            deadline = time.monotonic() + self.stop_timeout
            if self.shutdown:
                self.client.sock.settimeout(self.stop_timeout)
                # SHUTDOWN must produce an empty EOF. Any bytes (including a
                # partial reply) or a connection reset are a failure.
                if self.client.buf:
                    raise RuntimeError("Unread data before SHUTDOWN")
                self.client.sock.sendall(b"*2\r\n$8\r\nSHUTDOWN\r\n$6\r\nNOSAVE\r\n")
                first = self.client.sock.recv(1)
                if first:
                    raise RuntimeError(f"Expected EOF from SHUTDOWN, got {first!r}")
            else:
                self.proc.terminate()
            rc = self.proc.wait(timeout=max(0, deadline - time.monotonic()))
            if rc != 0:
                raise RuntimeError(f"Server pid {self.proc.pid} port {self.port} exited abnormally: {rc}")
            if time.monotonic() >= deadline:
                raise TimeoutError(f"Server pid {self.proc.pid} port {self.port} exceeded shutdown deadline")
        except BaseException:
            self.abort()
            raise
        self.client.close()
        self.client = None


def stop_servers(servers):
    """Stop every owned process even if an earlier one crashed."""
    failures = []
    for server in servers:
        try:
            server.stop()
        except Exception as exc:
            failures.append(f"pid={server.proc.pid}: {exc!r}")
    if failures:
        raise RuntimeError(f"Cluster shutdown failures: {failures}")
