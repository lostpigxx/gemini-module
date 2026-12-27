"""Length-delimited RESP replies used by the integration and soak clients."""
import socket


class RespError(Exception):
    pass


def split_header(line):
    if b"\r" in line or b"\n" in line:
        raise RespError(f"Malformed RESP header {line[:64]!r}")
    return line[:1], line[1:]


def resp_length(prefix, field):
    if field == b"-1" and prefix in (b"$", b"*"):
        return -1
    # int() alone accepts embedded underscores, signs and trailing CR.
    if not field.isdigit() or (len(field) > 1 and field.startswith(b"0")):
        raise RespError(f"Invalid RESP length {field!r}")
    return int(field)


def read_bulk(prefix, field, read, raw_bytes=False):
    length = resp_length(prefix, field)
    if length == -1:
        return None
    data = read(length)
    if len(data) != length:
        raise EOFError(f"Incomplete RESP body: expected {length} bytes, received {len(data)}")
    if read(2) != b"\r\n":
        raise RespError("Missing RESP bulk terminator")
    if prefix == b"=":
        if len(data) < 4 or data[3] != ord(":") or not data[:3].isalnum():
            raise RespError("Missing RESP verbatim string format")
        data = data[4:]
    return data if raw_bytes else data.decode("utf-8", "replace")


class RespClient:
    def __init__(self, host, port, timeout=10):
        self.sock = socket.create_connection((host, port), timeout=timeout)
        self.buf = bytearray()

    def close(self):
        try:
            self.sock.close()
        except OSError:
            pass

    def _read_line(self):
        while True:
            idx = self.buf.find(b"\r\n")
            if idx != -1:
                line = bytes(self.buf[:idx])
                del self.buf[: idx + 2]
                return line
            chunk = self.sock.recv(65536)
            if not chunk:
                raise ConnectionError("EOF from Redis/Valkey")
            self.buf.extend(chunk)

    def _read_exact(self, n):
        while len(self.buf) < n:
            chunk = self.sock.recv(65536)
            if not chunk:
                raise ConnectionError("EOF from Redis/Valkey")
            self.buf.extend(chunk)
        data = bytes(self.buf[:n])
        del self.buf[:n]
        return data

    def _read_reply(self):
        line = self._read_line()
        prefix, payload = split_header(line)
        if prefix == b"+":
            return payload.decode("utf-8", errors="replace")
        if prefix == b"-":
            raise RespError(payload.decode("utf-8", errors="replace"))
        if prefix == b":":
            return int(payload)
        if prefix in (b"$", b"="):
            return read_bulk(prefix, payload, self._read_exact)
        if prefix == b"*":
            n = resp_length(prefix, payload)
            if n < 0:
                return None
            return [self._read_reply() for _ in range(n)]
        if prefix == b"%":
            n = resp_length(prefix, payload)
            return [self._read_reply() for _ in range(n * 2)]
        if prefix == b"_" and not payload:
            return None
        raise RuntimeError(f"Unsupported RESP prefix: {prefix!r}")

    def cmd(self, *args):
        out = bytearray(f"*{len(args)}\r\n".encode())
        for a in args:
            b = a if isinstance(a, bytes) else str(a).encode("utf-8")
            out.extend(f"${len(b)}\r\n".encode())
            out.extend(b)
            out.extend(b"\r\n")
        self.sock.sendall(out)
        return self._read_reply()


def _server_time_ms(client):
    reply = client.cmd("TIME")
    if (not isinstance(reply, list) or len(reply) != 2 or
            not all(isinstance(v, str) and v.isascii() and v.isdigit() for v in reply) or
            int(reply[1]) >= 1_000_000):
        raise AssertionError(f"Invalid TIME reply: {reply!r}")
    return int(reply[0]) * 1000 + int(reply[1]) // 1000


def renew_lease(client, command, *args, ttl_ms):
    # Bracket the implicit server timestamp on the same connection. The client's
    # wall clock can cross a millisecond boundary at a different instant.
    issued = _server_time_ms(client)
    expires = client.cmd(command, *args, "TTL", str(ttl_ms))
    received = _server_time_ms(client)
    if type(expires) is not int or not issued + ttl_ms <= expires <= received + ttl_ms:
        raise AssertionError(f"{command} expiry {expires!r} outside [{issued + ttl_ms}, {received + ttl_ms}]")
    return expires
