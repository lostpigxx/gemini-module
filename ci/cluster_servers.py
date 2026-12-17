"""redis-py clients for foreground cluster fixtures, including pooled reconnects."""
from pathlib import Path
import subprocess
import time

import redis
from redis.cluster import RedisCluster

from cluster_migration import migrate
from soak_server import startup_deadline


# Each suite runs in its own process. An intentional restart replaces the owner
# for this port. Existing cluster pools must verify every replacement socket.
_owners = {}


class Loading(RuntimeError):
    pass


def verify_connection(connection):
    port = int(connection.port)
    proc = _owners.get(port)
    try:
        if connection.host != "127.0.0.1":
            raise RuntimeError(f"Unexpected cluster endpoint {connection.host}:{port}")
        if proc is None or proc.poll() is not None:
            raise RuntimeError(f"No live test process on port {port}")
        connection.send_command("INFO", "server", "persistence")
        raw = connection.read_response()
        if isinstance(raw, bytes):
            raw = raw.decode()
        fields = dict(line.split(":", 1) for line in raw.splitlines() if ":" in line)
        actual = fields.get("process_id")
        if actual != str(proc.pid) or proc.poll() is not None:
            raise RuntimeError(f"Port {port} belongs to pid {actual}, expected live pid {proc.pid}")
        if fields.get("loading") == "1":
            raise Loading(f"Node {port} is loading")
        if fields.get("loading") != "0":
            raise RuntimeError(f"Missing readiness status on port {port}")
    except BaseException:
        connection.disconnect()
        raise


def node_client(*, port, username=None, password=None, **kwargs):
    def connected(connection):
        connection.on_connect()
        verify_connection(connection)
        # The restricted ACL test user cannot run INFO. Switch users only
        # after verification, including on reconnect.
        if username is not None:
            connection.send_command("AUTH", username, password)
            if connection.read_response() not in (b"OK", "OK"):
                connection.disconnect()
                raise RuntimeError("Could not switch to the test user")

    return redis.Redis(port=port, redis_connect_func=connected, **kwargs)


def cluster_client(**kwargs):
    # RedisCluster calls its own on_connect before invoking this callback.
    return RedisCluster(redis_connect_func=verify_connection, **kwargs)


def node_clients(ports, **kwargs):
    clients = []
    try:
        for port in ports:
            client = node_client(host="127.0.0.1", port=port, **kwargs)
            clients.append(client)
            if not client.ping():
                raise RuntimeError(f"Bad PING on port {port}")
        return clients
    except BaseException:
        for client in clients:
            client.close()
        raise


def migrate_keys(source, port, keys):
    return migrate(source.execute_command, port, _owners.get(port), "", "KEYS", *keys)


def start_node(command, port, directory, timeout=10):
    if port in _owners:
        raise RuntimeError(f"Already managing port {port}")
    log = Path(directory) / "server.log"
    with log.open("ab") as stream:
        proc = subprocess.Popen([*command, "--daemonize", "no"], stdout=stream, stderr=subprocess.STDOUT)
    _owners[port] = proc
    try:
        with startup_deadline(port, timeout) as deadline:
            while time.monotonic() < deadline:
                if proc.poll() is not None:
                    raise RuntimeError(f"Node {port} exited at startup: {proc.returncode}")
                try:
                    with node_client(host="127.0.0.1", port=port, protocol=2) as client:
                        if not client.ping():
                            raise RuntimeError(f"Bad PING on port {port}")
                    return proc
                except (redis.ConnectionError, Loading):
                    time.sleep(0.05)
            raise TimeoutError(f"Node {port} failed to start")
    except BaseException:
        del _owners[port]
        if proc.poll() is None:
            proc.kill()
        proc.wait()
        with log.open("rb") as stream:
            stream.seek(max(0, log.stat().st_size - 2048))
            print(f"Node {port} pid={proc.pid} exit={proc.returncode}: {stream.read().decode(errors='replace')}")
        raise


def stop_node(proc, *, crash=False, timeout=5):
    port = next(port for port, owner in _owners.items() if owner is proc)
    del _owners[port]
    if proc.poll() is not None:
        raise RuntimeError(f"Node {port} pid={proc.pid} exited unexpectedly: {proc.returncode}")
    if crash:
        proc.kill()
    else:
        proc.terminate()
    try:
        code = proc.wait(timeout=timeout)
    except subprocess.TimeoutExpired:
        proc.kill()
        proc.wait()
        raise
    if code != (-9 if crash else 0):
        raise RuntimeError(f"Node {port} pid={proc.pid} exited abnormally: {code}")


def stop_nodes(procs=None, *, timeout=5):
    # Drain all handles even when one node crashed. Include nodes started
    # just before an exception in setup, before clients were constructed.
    failures = []
    for proc in list(_owners.values()) if procs is None else procs:
        if proc in _owners.values():
            try:
                stop_node(proc, timeout=timeout)
            except Exception as exc:
                failures.append(repr(exc))
    if failures:
        raise RuntimeError(f"Cluster shutdown failures: {failures}")
