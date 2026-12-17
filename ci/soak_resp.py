"""Length-delimited RESP replies used by the standalone soak clients."""
import time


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


def renew_lease(client, command, *args, ttl_ms):
    # The foreground fixture shares the worker's wall clock. The engine
    # returns the absolute deadline, not a success flag or relative TTL.
    issued = time.time_ns() // 1_000_000
    expires = client.cmd(command, *args, "TTL", str(ttl_ms))
    received = time.time_ns() // 1_000_000
    if type(expires) is not int or not issued + ttl_ms <= expires <= received + ttl_ms:
        raise AssertionError(f"{command} expiry {expires!r} outside [{issued + ttl_ms}, {received + ttl_ms}]")
    return expires
