"""Result checks shared by standalone and cluster Search workloads."""


def check_hits(result, expected, limit, *, knn=False, withscores=False):
    """Check the whole page, without assuming an exact rank for approximate KNN."""
    if isinstance(result, dict):
        total = result["total_results"]
        ids = [row["id"] for row in result["results"]]
    else:
        stride = 2 if withscores else 1
        assert (len(result) - 1) % stride == 0, result
        total = result[0]
        ids = [key.decode() if isinstance(key, bytes) else key for key in result[1::stride]]
    count = min(len(expected), limit)
    assert total == (count if knn else len(expected)), (total, len(expected), limit, ids)
    assert len(ids) == len(set(ids)) == count and all(k in expected for k in ids), (
        count, ids, [k for k in ids if k not in expected])
    return ids


def check_groups(batch, expected, read_next=None):
    """RESP3 cursor reads may return a RESP2-style batch after the first page."""
    actual = {}
    while True:
        page, cursor = batch
        if isinstance(page, dict):
            rows = [row["extra_attributes"] for row in page["results"]]
            total = page["total_results"]
        else:
            total = page[0]
            rows = []
            for row in page[1:]:
                assert len(row) % 2 == 0, row
                rows.append(dict(zip(row[::2], row[1::2])))
        assert total == len(rows), (total, rows)
        for row in rows:
            cat = row["cat"]
            assert cat in expected and cat not in actual, (cat, row)
            actual[cat] = int(row["cnt"])
        if cursor == 0:
            break
        assert cursor > 0 and rows and read_next is not None, batch
        batch = read_next(cursor)
    assert actual == {k: v for k, v in expected.items() if v}, (actual, expected)
