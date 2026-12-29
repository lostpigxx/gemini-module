"""Deterministic Q1 inputs. No server, pacing or acceptance logic. See doc/release-readiness.md."""

import json
import random

SEEDS = (20261229, 20261230, 20261231)
RATES = {"bitmap": 8000, "bloom": 5000, "json": 5000}


def document(index, size=1024, views=0):
    """Return exactly size ASCII bytes using the paths from head_to_head_bench.py."""
    obj = {"id": index, "title": f"Product {index}", "metrics": {"views": views},
           "items": [{"sku": f"s{index}a", "price": 19.99}, {"sku": f"s{index}b", "price": 49.50}],
           "pad": ""}
    padding = size - len(json.dumps(obj, separators=(",", ":")))
    if padding < 0:
        raise ValueError("document too small")
    obj["pad"] = "x" * padding
    return json.dumps(obj, separators=(",", ":"))


def negatives(seed, case):
    """Independent B1/B2 negative queries. Use a different case label at each checkpoint."""
    rng = random.Random(f"{seed}:negative:{case}")
    for _ in range(200_000):
        yield f"neg:{rng.getrandbits(128):032x}"


def samples(case, seed):
    """One shuffled 100,000-observation stream for B3–B5. 'shift' continues 'hot'."""
    if case == "uniform":
        data = list(range(10_000)) * 10
    elif case == "hot":
        data = list(range(20)) * 2500 + list(range(100, 5100)) * 10
    elif case == "tie":
        data = list(range(10)) * 3000 + list(range(10, 30)) * 1000 + list(range(100, 5100)) * 10
    elif case == "shift":
        data = list(range(20, 40)) * 4000 + list(range(100, 2100)) * 10
    elif case == "linear":
        data = list(range(100_000))
    elif case == "repeat":
        data = list(range(100)) * 1000
    elif case == "tail":
        data = [(100_000 / i) ** 2 for i in range(1, 100_001)]
    else:
        raise ValueError(case)
    random.Random(f"{seed}:{case}").shuffle(data)
    return data


def _group(rng, count):
    hot = (count + 4) // 5
    return rng.randrange(hot) if rng.randrange(5) else rng.randrange(hot, count)


def _bitmap(rng, _block):
    for op, count in (("RB.GET", 30), ("RB.CARD", 20), ("RB.OPCARD", 20), ("RB.FLIP", 20), ("RB.OP", 10)):
        for n in range(count):
            group = _group(rng, 64)
            key = f"rb:{{{group}}}:"
            if op == "RB.OP":
                yield op, "AND", key + "D", key + "A", key + "B"
            elif op == "RB.OPCARD":
                yield op, "AND", key + "A", key + "B"
            elif op == "RB.CARD":
                yield op, key + "A"
            elif n % 2:
                yield op, key + "H", 2**63 + group * 2**32 + rng.randrange(20_000)
            else:
                yield op, key + "A", rng.randrange(1_000_000)


def _bloom(rng, block):
    # Preload the next generation before routing requests to it. Retain old keys for verification.
    generation = block // (300 * RATES["bloom"] // 100)
    for n in range(20):
        for kind, size in (("BF", 50_000), ("CF", 65_536)):
            key = f"{kind}:{{{_group(rng, 16)}}}:{generation}"
            if n < 12:
                yield kind + ".EXISTS", key, f"{'p' if n % 2 else 'neg'}:{rng.randrange(size)}"
            else:
                yield kind + ".ADD", key, f"new:{block}:{n}"
        cms = f"CMS:{{{_group(rng, 16)}}}"
        top = f"TOPK:{{{_group(rng, 16)}}}"
        td = f"TDIGEST:{{{_group(rng, 16)}}}"
        if n < 12:
            yield "CMS.QUERY", cms, rng.randrange(10_000)
            yield "TOPK.LIST", top, "WITHCOUNT"
            yield "TDIGEST.QUANTILE", td, 0.5, 0.95, 0.99
        else:
            yield "CMS.INCRBY", cms, rng.randrange(10_000), 1
            yield "TOPK.ADD", top, rng.randrange(20) if n % 2 else rng.randrange(100, 5100)
            yield "TDIGEST.ADD", td, rng.randrange(100_000)


def _json(rng, block):
    for n in range(95):
        index = _group(rng, 100_000)
        key = f"j:{index}"
        if n < 40:
            yield "JSON.GET", key, "$.metrics.views"
        elif n < 60:
            yield "JSON.GET", key, "$.items[?(@.price > 30)].sku"
        elif n < 80:
            yield "JSON.NUMINCRBY", key, "$.metrics.views", 1
        else:
            yield "JSON.SET", key, "$", document(index, views=100 * block + n)
    for _ in range(4):
        yield "JSON.GET", f"large:{_group(rng, 100)}", "$"
    yield "JSON.GET", "j:intarr", "$"


def requests(module, seed, block):
    """Generate one ordered block of 100 commands, indexed from zero including warm-up."""
    rng = random.Random(f"{module}:{seed}:{block}")
    generate = {"bitmap": _bitmap, "bloom": _bloom, "json": _json}[module]
    commands = list(generate(rng, block))
    rng.shuffle(commands)
    return commands
