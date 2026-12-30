"""Run the B2 reference workload from doc/release-readiness.md on a disposable server.

Usage: python3 ci/bloom_cf_accuracy.py build/gemini_bloom.so
All checkpoints are reported. An unmet budget causes a nonzero exit.
"""
from collections import Counter
from itertools import islice
import math
import os
from pathlib import Path
import socket
import sys
import tempfile

import redis

from fixtures.q1_workload import SEEDS, negatives
from soak_resp import RespClient
from soak_server import SoakServer


def batches(items):
    it = iter(items)
    while batch := list(islice(it, 1000)):
        yield batch


def require(actual, expected):
    if actual != expected or type(actual) is not type(expected):
        raise AssertionError(f"expected {expected!r}, got {actual!r}")


def reserve(client, key, capacity, bucket_size):
    require(client.execute_command("CF.RESERVE", key, capacity, "BUCKETSIZE", bucket_size,
                                   "MAXITERATIONS", 20, "EXPANSION", 2), "OK")


def check_collision(client):
    # Original Q1 pair plus a v2 pair with identical 16-bit fingerprints.
    for first, second in (("0", "775"), ("775", "0"), ("57", "141"), ("141", "57")):
        for victim, survivor in ((first, second), (second, first)):
            for size in (1, 2):
                key = "b2:collision"
                client.delete(key)
                reserve(client, key, size, size)
                for item in (first, second):
                    require(client.execute_command("CF.ADD", key, item), 1)
                require(client.execute_command("CF.MEXISTS", key, first, second), [1, 1])
                require(client.execute_command("CF.DEL", key, victim), 1)
                require(client.execute_command("CF.EXISTS", key, survivor), 1)
                require(client.execute_command("CF.COUNT", key, survivor), 1)


def check_v1_count_pairs(client):
    """v1 produced identical serialized keys for each one-vs-five pair."""
    for target, once, five in (
        (490, [490] + [815] * 4, [490] * 5),
        (9824, [490, 815] * 2 + [8874] * 3 + [9824], [8874] * 3 + [9824] * 5),
    ):
        for expected, ids in ((1, once), (5, five)):
            key = f"b2:count:{target}:{expected}"
            client.delete(key)
            reserve(client, key, 16_384, 4)
            items = [f"p:20261230:{i}" for i in ids]
            require(client.execute_command("CF.INSERT", key, "ITEMS", *items), [1] * len(items))
            for item, count in Counter(items).items():
                require(client.execute_command("CF.COUNT", key, item), count)


def update(client, key, live, items, delete):
    for batch in batches(items):
        if delete:
            with client.pipeline(transaction=False) as pipe:
                for item in batch:
                    pipe.execute_command("CF.DEL", key, item)
                replies = pipe.execute()
        else:
            replies = client.execute_command("CF.INSERT", key, "ITEMS", *batch)
        for item, reply in zip(batch, replies, strict=True):
            require(reply, 1)
            if delete and live[item] < 1:
                raise AssertionError(f"invalid deletion of {item}")
            live[item] += -1 if delete else 1
            if not live[item]:
                del live[item]


def wilson(hits, n):
    z = 1.96
    center = (hits + z * z / 2) / (n + z * z)
    radius = z * math.sqrt(hits * (1 - hits / n) + z * z / 4) / (n + z * z)
    return center - radius, center + radius


def checkpoint(client, key, live, seed, case, expected):
    info = client.execute_command("CF.INFO", key)
    if isinstance(info, list):
        info = dict(zip(info[::2], info[1::2], strict=True))
    fields = ("Number of filters", "Number of items inserted", "Number of items deleted")
    require(tuple(info[name] for name in fields), expected)
    layers, inserted, deleted = expected
    require(live.total(), inserted - deleted)

    missed = 0
    errors = []
    for batch in batches(live):
        with client.pipeline(transaction=False) as pipe:
            for item in batch:
                pipe.execute_command("CF.EXISTS", key, item)
                pipe.execute_command("CF.COUNT", key, item)
            replies = pipe.execute()
        for item, found, count in zip(batch, replies[::2], replies[1::2], strict=True):
            if type(found) is not int or found not in (0, 1) or type(count) is not int or count < 0:
                raise AssertionError((item, found, count))
            missed += 1 - found
            errors.append(count - live[item])
    worst = max(zip(errors, live, strict=True))
    errors.sort()
    p99 = errors[math.ceil(.99 * len(errors)) - 1]

    hits = n = 0
    for batch in batches(negatives(seed, case)):
        replies = client.execute_command("CF.MEXISTS", key, *batch)
        require(len(replies), len(batch))
        if any(type(reply) is not int or reply not in (0, 1) for reply in replies):
            raise AssertionError("invalid CF.MEXISTS reply")
        hits += sum(replies)
        n += len(batch)
    require(n, 200_000)
    lower, upper = wilson(hits, n)
    ok = missed == 0 and errors[0] >= 0 and p99 <= 1 and errors[-1] <= 3 and upper <= (.025 if layers == 1 else .05)
    print(f"{seed} {case} layers={layers} inserted={inserted} deleted={deleted} live={len(live)} "
          f"missed={missed} under={sum(e < 0 for e in errors)} min/p99/max={errors[0]}/{p99}/{errors[-1]} "
          f"hits={hits}/{n} Wilson95=[{lower:.5%},{upper:.5%}] {'PASS' if ok else 'FAIL'}")
    if worst[0] > 3:
        delta, item = worst
        print(f"  {item} COUNT={live[item] + delta} expected={live[item]} overestimate={delta}")
    return ok


def run_seed(client, protocol, seed):
    key = f"b2:{protocol}:{seed}"
    items = [f"p:{seed}:{i}" for i in range(19_456)]
    reserve(client, key, 16_384, 4)
    live = Counter()
    passed = True
    for case, batch, delete, expected in (
        ("cf:half", items[:8192], False, (1, 8192, 0)),
        ("cf:grow", items[:1024] + items[8192:], False, (2, 20_480, 0)),
        ("cf:delete", items[:1024], True, (2, 20_480, 1024)),
        ("cf:late", items[-1024:], True, (2, 20_480, 2048)),
    ):
        update(client, key, live, batch, delete)
        passed &= checkpoint(client, key, live, seed, case, expected)
    return passed


def main(module):
    with tempfile.TemporaryDirectory() as directory:
        with socket.socket() as sock:
            sock.bind(("127.0.0.1", 0))
            port = sock.getsockname()[1]
        command = [os.getenv("VALKEY_SERVER_BIN", "valkey-server"), "--port", str(port),
                   "--dir", directory, "--save", "", "--loadmodule", str(Path(module).resolve())]
        server = SoakServer(command, port, directory, RespClient, timeout=15)
        try:
            passed = True
            for protocol in (2, 3):
                print(f"RESP{protocol}")
                with redis.Redis(port=port, protocol=protocol, decode_responses=True, socket_timeout=10) as client:
                    require(client.info("server")["process_id"], server.proc.pid)
                    check_collision(client)
                    check_v1_count_pairs(client)
                    for seed in SEEDS:
                        passed &= run_seed(client, protocol, seed)
            return 0 if passed else 1
        finally:
            server.stop()


if __name__ == "__main__":
    sys.exit(main(sys.argv[1]))
