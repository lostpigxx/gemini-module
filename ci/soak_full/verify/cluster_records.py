"""Shared read-only I3/I4/I8 checks for the cluster checkpoint and migration recovery."""

import json

from ..shadow.model import digest_obj


def verify_record(client, rec, *, allkeys_eviction=False):
    required = rec.key_class == "gold" and not allkeys_eviction
    if rec.module in ("json", "json_idx"):
        raw = client.execute_command("JSON.GET", rec.key, "$")
        if raw is not None:
            got = json.loads(raw)[0]
            if got.get("_k") != rec.key or got.get("_v") != rec.version:
                raise AssertionError(f"I4: Cluster JSON mismatch on {rec.key}: got _v={got.get('_v')} expected={rec.version}")
            if rec.digest and digest_obj(got) != rec.digest:
                raise AssertionError(f"I4: Cluster JSON digest mismatch on {rec.key}")
            return
        kind = "JSON"
    elif rec.module in ("hash_idx", "vec"):
        name, version, category, price = client.hmget(rec.key, "_k", "_v", "cat", "price")
        if any(v is not None for v in (name, version, category, price)):
            got_k = name.decode() if isinstance(name, bytes) else str(name)
            got_v = int(version) if version is not None else -1
            if got_k != rec.key or got_v != rec.version:
                raise AssertionError(
                    f"I4: Cluster HASH mismatch on {rec.key}: got _k={got_k!r} _v={got_v} expected={rec.version}"
                )
            return
        kind = "HASH"
    elif rec.module == "bf":
        if client.exists(rec.key):
            for item in rec.meta.get("items", []):
                if client.execute_command("BF.EXISTS", rec.key, item) != 1:
                    if required:
                        raise AssertionError(f"I8: Cluster BF false negative on gold {rec.key} item={item}")
                    if client.exists(rec.key):
                        raise AssertionError(f"I8: Cluster BF false negative on live {rec.key} item={item}")
                    break
            return
        kind = "BF"
    else:
        raise ValueError(f"unsupported cluster record {rec.module}")
    if required:
        raise AssertionError(f"I3: Gold {kind} key missing in cluster: {rec.key}")
