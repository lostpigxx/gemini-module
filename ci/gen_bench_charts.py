#!/usr/bin/env python3
"""Generate crisp SVG benchmark charts and Markdown report from head_to_head_results.json.

Zero external dependencies (pure Python SVG). Designed for high legibility on both
GitHub light and dark themes (clean card background, high-contrast palette).
"""

from __future__ import annotations

import json
import math
import sys
from pathlib import Path
from typing import Any


COLORS = {
    "gemini": "#2563EB",      # Royal Blue
    "gemini_sq8": "#0EA5E9",  # Sky Blue
    "gemini_bq": "#8B5CF6",   # Violet
    "valkey": "#F59E0B",      # Amber
    "redisbloom": "#EF4444",  # Red
    "redis_stack": "#DC2626", # Crimson
}


def fmt_num(v: float) -> str:
    if v >= 10000:
        return f"{v / 1000:.1f}k"
    if v >= 1000:
        return f"{v / 1000:.2f}k"
    if v >= 100:
        return f"{v:.0f}"
    if v >= 10:
        return f"{v:.1f}"
    return f"{v:.2f}"


def svg_header(w: int, h: int, title: str, subtitle: str) -> list[str]:
    return [
        f'<svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 {w} {h}" width="{w}" height="{h}" font-family="-apple-system, BlinkMacSystemFont, \'Segoe UI\', Roboto, Helvetica, Arial, sans-serif">',
        f'  <rect x="0" y="0" width="{w}" height="{h}" rx="12" fill="#FFFFFF" stroke="#E2E8F0" stroke-width="1.5"/>',
        f'  <text x="28" y="34" font-size="17" font-weight="700" fill="#0F172A">{title}</text>',
        f'  <text x="28" y="54" font-size="12" fill="#64748B">{subtitle}</text>',
    ]


def svg_grouped_bars(
    out_path: Path,
    title: str,
    subtitle: str,
    categories: list[str],
    series: list[tuple[str, str, list[float]]],  # (label, color, values)
    y_label: str,
    unit: str = "",
) -> None:
    w, h = 840, 390
    ml, mr, mt, mb = 74, 28, 92, 62
    cw = w - ml - mr
    ch = h - mt - mb

    max_v = max((v for _, _, vals in series for v in vals), default=1.0)
    if max_v <= 0:
        max_v = 1.0
    # Nice ceiling
    exp = 10 ** math.floor(math.log10(max_v))
    y_max = math.ceil(max_v / (exp / 2)) * (exp / 2)

    lines = svg_header(w, h, title, subtitle)

    # Legend
    lx = 28
    ly = 74
    for label, color, _ in series:
        lines.append(f'  <rect x="{lx}" y="{ly - 10}" width="12" height="12" rx="3" fill="{color}"/>')
        lines.append(f'  <text x="{lx + 18}" y="{ly}" font-size="12" font-weight="600" fill="#334155">{label}</text>')
        lx += 26 + len(label) * 7.2

    # Grid & Y axis
    for step in range(5):
        frac = step / 4.0
        yv = y_max * frac
        py = mt + ch - ch * frac
        lines.append(f'  <line x1="{ml}" y1="{py:.1f}" x2="{w - mr}" y2="{py:.1f}" stroke="#E2E8F0" stroke-dasharray="3,3"/>')
        lines.append(f'  <text x="{ml - 10}" y="{py + 4:.1f}" text-anchor="end" font-size="11" fill="#64748B">{fmt_num(yv)}</text>')

    lines.append(f'  <text x="18" y="{mt + ch / 2:.1f}" text-anchor="middle" font-size="11" font-weight="600" fill="#475569" transform="rotate(-90 18 {mt + ch / 2:.1f})">{y_label}</text>')

    # Bars
    n_cat = len(categories)
    n_ser = len(series)
    group_w = cw / max(n_cat, 1)
    bar_pad = 4
    bar_w = min(38, (group_w * 0.72 - bar_pad * (n_ser - 1)) / max(n_ser, 1))
    total_bars_w = n_ser * bar_w + (n_ser - 1) * bar_pad

    for ci, cat in enumerate(categories):
        gx = ml + ci * group_w + (group_w - total_bars_w) / 2
        cx = ml + ci * group_w + group_w / 2
        lines.append(f'  <text x="{cx:.1f}" y="{h - mb + 22}" text-anchor="middle" font-size="12" font-weight="600" fill="#1E293B">{cat}</text>')
        for si, (_, color, vals) in enumerate(series):
            val = vals[ci]
            bx = gx + si * (bar_w + bar_pad)
            bh = (val / y_max) * ch if val > 0 else 0
            by = mt + ch - bh
            if val > 0:
                lines.append(f'  <rect x="{bx:.1f}" y="{by:.1f}" width="{bar_w:.1f}" height="{bh:.1f}" rx="4" fill="{color}"/>')
                lbl = f"{fmt_num(val)}{unit}"
                lines.append(f'  <text x="{bx + bar_w / 2:.1f}" y="{by - 6:.1f}" text-anchor="middle" font-size="10.5" font-weight="600" fill="#0F172A">{lbl}</text>')
            else:
                lines.append(f'  <text x="{bx + bar_w / 2:.1f}" y="{mt + ch - 4:.1f}" text-anchor="middle" font-size="10" fill="#94A3B8">N/A</text>')

    lines.append(f'  <line x1="{ml}" y1="{mt + ch}" x2="{w - mr}" y2="{mt + ch}" stroke="#94A3B8" stroke-width="1.2"/>')
    lines.append("</svg>\n")
    out_path.write_text("\n".join(lines))


def svg_qps_recall_curve(
    out_path: Path,
    title: str,
    subtitle: str,
    curves: list[tuple[str, str, list[tuple[float, float, int]]]],  # (label, color, [(recall, qps, ef)])
) -> None:
    w, h = 840, 410
    ml, mr, mt, mb = 78, 36, 96, 56
    cw = w - ml - mr
    ch = h - mt - mb

    all_recalls = [r for _, _, pts in curves for r, _, _ in pts]
    all_qps = [q for _, _, pts in curves for _, q, _ in pts]
    x_min = max(0.0, math.floor((min(all_recalls, default=0.7) - 0.03) * 20) / 20)
    x_max = 1.0
    max_q = max(all_qps, default=1000.0)
    exp = 10 ** math.floor(math.log10(max_q))
    y_max = math.ceil(max_q / (exp / 2)) * (exp / 2)

    def px(rec: float) -> float:
        return ml + ((rec - x_min) / max(x_max - x_min, 0.01)) * cw

    def py(q: float) -> float:
        return mt + ch - (q / y_max) * ch

    lines = svg_header(w, h, title, subtitle)

    # Legend
    lx = 28
    ly = 74
    for label, color, _ in curves:
        lines.append(f'  <line x1="{lx}" y1="{ly - 4}" x2="{lx + 18}" y2="{ly - 4}" stroke="{color}" stroke-width="3"/>')
        lines.append(f'  <circle cx="{lx + 9}" cy="{ly - 4}" r="3.5" fill="{color}"/>')
        lines.append(f'  <text x="{lx + 24}" y="{ly}" font-size="12" font-weight="600" fill="#334155">{label}</text>')
        lx += 34 + len(label) * 7.0

    # Grid
    for step in range(5):
        frac = step / 4.0
        yv = y_max * frac
        y = mt + ch - ch * frac
        lines.append(f'  <line x1="{ml}" y1="{y:.1f}" x2="{w - mr}" y2="{y:.1f}" stroke="#E2E8F0" stroke-dasharray="3,3"/>')
        lines.append(f'  <text x="{ml - 10}" y="{y + 4:.1f}" text-anchor="end" font-size="11" fill="#64748B">{fmt_num(yv)}</text>')

    for step in range(5):
        frac = step / 4.0
        xv = x_min + (x_max - x_min) * frac
        x = ml + cw * frac
        lines.append(f'  <line x1="{x:.1f}" y1="{mt}" x2="{x:.1f}" y2="{mt + ch}" stroke="#E2E8F0" stroke-dasharray="3,3"/>')
        lines.append(f'  <text x="{x:.1f}" y="{mt + ch + 20}" text-anchor="middle" font-size="11" fill="#64748B">{xv:.2f}</text>')

    lines.append(f'  <text x="{ml + cw / 2:.1f}" y="{h - 14}" text-anchor="middle" font-size="12" font-weight="600" fill="#475569">Recall@10 (higher is better →)</text>')
    lines.append(f'  <text x="18" y="{mt + ch / 2:.1f}" text-anchor="middle" font-size="12" font-weight="600" fill="#475569" transform="rotate(-90 18 {mt + ch / 2:.1f})">QPS (higher is better →)</text>')

    for _, color, pts in curves:
        pts_sorted = sorted(pts, key=lambda t: t[0])
        poly = " ".join(f"{px(r):.1f},{py(q):.1f}" for r, q, _ in pts_sorted)
        lines.append(f'  <polyline fill="none" stroke="{color}" stroke-width="2.6" points="{poly}"/>')
        for r, q, ef in pts_sorted:
            cx, cy = px(r), py(q)
            lines.append(f'  <circle cx="{cx:.1f}" cy="{cy:.1f}" r="4.5" fill="{color}" stroke="#FFFFFF" stroke-width="1.5"/>')
            lines.append(f'  <text x="{cx:.1f}" y="{cy - 9:.1f}" text-anchor="middle" font-size="10" font-weight="600" fill="#334155">ef={ef}</text>')

    lines.append(f'  <line x1="{ml}" y1="{mt + ch}" x2="{w - mr}" y2="{mt + ch}" stroke="#94A3B8" stroke-width="1.2"/>')
    lines.append(f'  <line x1="{ml}" y1="{mt}" x2="{ml}" y2="{mt + ch}" stroke="#94A3B8" stroke-width="1.2"/>')
    lines.append("</svg>\n")
    out_path.write_text("\n".join(lines))


def generate_all(json_path: Path) -> None:
    data = json.loads(json_path.read_text())
    out_dir = json_path.parent
    st = data.get("standalone", {})
    cl = data.get("cluster", {})
    env = data.get("environment", {})

    gem = st.get("gemini", {})
    val = st.get("valkey", {})
    rb = st.get("redisbloom", {})
    rs = st.get("redis_stack", {})

    # 1. Throughput QPS Comparison Chart
    cats = ["BF.ADD", "BF.EXISTS", "JSON.SET", "JSON.GET", "JSONPath Filter", "HNSW KNN (ef=64)", "Filtered KNN"]
    def get_ef64_qps(d: dict) -> float:
        for p in d.get("vector", {}).get("hnsw_fp32", {}).get("ef_curve", []):
            if p["ef_runtime"] == 64:
                return p["qps"]
        return 0.0

    def extract_qps_row(d: dict) -> list[float]:
        return [
            d.get("bloom", {}).get("bf_add", {}).get("qps", 0.0),
            d.get("bloom", {}).get("bf_exists_hit", {}).get("qps", 0.0),
            d.get("json", {}).get("json_set", {}).get("qps", 0.0),
            d.get("json", {}).get("json_get_path", {}).get("qps", 0.0),
            d.get("json", {}).get("json_get_filter", {}).get("qps", 0.0),
            get_ef64_qps(d),
            d.get("vector", {}).get("hnsw_fp32", {}).get("filtered_knn_ef64", {}).get("qps", 0.0),
        ]

    qps_series = [("gemini-module v1.3.0", COLORS["gemini"], extract_qps_row(gem))]
    if val:
        qps_series.append(("Valkey Bundle 9.0.5", COLORS["valkey"], extract_qps_row(val)))
    if rb:
        qps_series.append(("RedisBloom 2.6.25", COLORS["redisbloom"], extract_qps_row(rb)))
    if rs:
        qps_series.append(("Redis Stack", COLORS["redis_stack"], extract_qps_row(rs)))

    svg_grouped_bars(
        out_dir / "qps_comparison.svg",
        "Throughput Comparison (Single-Client QPS, Higher is Better)",
        f"Linux jemalloc-5.3.0 · 127.0.0.1 loopback · {env.get('host_cpu', '')}",
        cats,
        qps_series,
        "Operations / sec (QPS)",
    )

    # 2. Vector QPS @ Recall@10 Curve
    curves = []
    if "hnsw_fp32" in gem.get("vector", {}):
        curves.append((
            "gemini-search (FP32)", COLORS["gemini"],
            [(p["recall_at_10"], p["qps"], p["ef_runtime"]) for p in gem["vector"]["hnsw_fp32"]["ef_curve"]],
        ))
    if "hnsw_sq8" in gem.get("vector", {}):
        curves.append((
            "gemini-search (SQ8)", COLORS["gemini_sq8"],
            [(p["recall_at_10"], p["qps"], p["ef_runtime"]) for p in gem["vector"]["hnsw_sq8"]["ef_curve"]],
        ))
    if "hnsw_bq_rerank" in gem.get("vector", {}):
        curves.append((
            "gemini-search (BQ+FP16)", COLORS["gemini_bq"],
            [(p["recall_at_10"], p["qps"], p["ef_runtime"]) for p in gem["vector"]["hnsw_bq_rerank"]["ef_curve"]],
        ))
    if "hnsw_fp32" in val.get("vector", {}):
        curves.append((
            "Valkey Search 1.0.3 (FP32)", COLORS["valkey"],
            [(p["recall_at_10"], p["qps"], p["ef_runtime"]) for p in val["vector"]["hnsw_fp32"]["ef_curve"]],
        ))
    if "hnsw_fp32" in rs.get("vector", {}):
        curves.append((
            "Redis Stack (FP32)", COLORS["redis_stack"],
            [(p["recall_at_10"], p["qps"], p["ef_runtime"]) for p in rs["vector"]["hnsw_fp32"]["ef_curve"]],
        ))

    if curves:
        n_v = gem.get("vector", {}).get("hnsw_fp32", {}).get("n_vecs", 10000)
        svg_qps_recall_curve(
            out_dir / "vector_qps_recall.svg",
            f"Vector Search: QPS vs Recall@10 ({n_v:,} x 128D COSINE, HNSW M=16)",
            "Upper-right is better · EF_RUNTIME sweep (16 / 32 / 64 / 128) against exact brute-force ground truth",
            curves,
        )

    # 3. Memory Footprint Comparison
    mem_cats = ["Bloom (cap=100k)", "JSON (10k docs)", "JSON (100k int array)", "HNSW 128D (FP32)"]
    mem_series = [
        ("gemini-module v1.3.0", COLORS["gemini"], [
            gem.get("bloom", {}).get("memory_delta_mb", 0.0),
            gem.get("json", {}).get("docs_memory_delta_mb", 0.0),
            gem.get("json", {}).get("int100k_memory_delta_mb", 0.0),
            gem.get("vector", {}).get("hnsw_fp32", {}).get("memory_delta_mb", 0.0),
        ]),
    ]
    if val:
        mem_series.append(("Valkey Bundle 9.0.5", COLORS["valkey"], [
            val.get("bloom", {}).get("memory_delta_mb", 0.0),
            val.get("json", {}).get("docs_memory_delta_mb", 0.0),
            val.get("json", {}).get("int100k_memory_delta_mb", 0.0),
            val.get("vector", {}).get("hnsw_fp32", {}).get("memory_delta_mb", 0.0),
        ]))
    if rb:
        mem_series.append(("RedisBloom 2.6.25", COLORS["redisbloom"], [
            rb.get("bloom", {}).get("memory_delta_mb", 0.0), 0.0, 0.0, 0.0,
        ]))
    svg_grouped_bars(
        out_dir / "memory_comparison.svg",
        "Memory Footprint Comparison (used_memory Delta in MB, Lower is Better)",
        "Measured via INFO memory after full dataset load (jemalloc-5.3.0)",
        mem_cats,
        mem_series,
        "used_memory Delta (MB)",
        unit=" MB",
    )

    # 4. 3-Node Cluster Scaling Chart
    g1 = cl.get("gemini_1n", {})
    g3 = cl.get("gemini_3n", {})
    v1 = cl.get("valkey_1n", {})
    v3 = cl.get("valkey_3n", {})
    if g1 and g3:
        cl_cats = ["HNSW KNN", "Filtered KNN", "BM25 Search", "FT.HYBRID", "FT.AGGREGATE"]
        cl_series = [
            ("gemini-search (1-Node)", "#93C5FD", [
                g1.get("knn_ef64", {}).get("qps", 0.0),
                g1.get("filtered_knn", {}).get("qps", 0.0),
                g1.get("bm25", {}).get("qps", 0.0),
                g1.get("hybrid_rrf", {}).get("qps", 0.0),
                g1.get("aggregate", {}).get("qps", 0.0),
            ]),
            ("gemini-search (3-Node Cluster)", COLORS["gemini"], [
                g3.get("knn_ef64", {}).get("qps", 0.0),
                g3.get("filtered_knn", {}).get("qps", 0.0),
                g3.get("bm25", {}).get("qps", 0.0),
                g3.get("hybrid_rrf", {}).get("qps", 0.0),
                g3.get("aggregate", {}).get("qps", 0.0),
            ]),
        ]
        if v1 and v3:
            cl_series.append(("Valkey Search (1-Node)", "#FDE68A", [
                v1.get("knn_ef64", {}).get("qps", 0.0),
                v1.get("filtered_knn", {}).get("qps", 0.0),
                0.0, 0.0, 0.0,
            ]))
            cl_series.append(("Valkey Search (3-Node Cluster)", COLORS["valkey"], [
                v3.get("knn_ef64", {}).get("qps", 0.0),
                v3.get("filtered_knn", {}).get("qps", 0.0),
                0.0, 0.0, 0.0,
            ]))
        svg_grouped_bars(
            out_dir / "cluster_scaling.svg",
            f"3-Node Cluster Throughput Scaling ({g1.get('n_docs', 12000):,} docs, {g1.get('threads', 6)} concurrent workers)",
            "Concurrent QPS (higher is better) · Valkey Search 1.0.3 does not yet support TEXT / FT.HYBRID / FT.AGGREGATE",
            cl_cats,
            cl_series,
            "Concurrent QPS",
        )

    # 5. Full Markdown Report
    md: list[str] = [
        "# Head-to-Head Benchmark Report (`gemini-module v1.3.0`)",
        "",
        f"> Generated: `{data.get('timestamp', '')}`  ",
        f"> Environment: `{env.get('host_cpu', '')}` · Container kernel `{env.get('container_kernel', '')}` · `jemalloc-5.3.0` · Linux `127.0.0.1` loopback (`--network container`)  ",
        f"> Raw data: [head_to_head_results.json](head_to_head_results.json) · Reproducible script: [ci/head_to_head_bench.py](../../ci/head_to_head_bench.py)",
        "",
        "## Reproduce",
        "",
        "```bash",
        "# Runs gemini-module v1.3.0 vs Valkey Bundle 9.0.5 vs RedisBloom 2.6.25",
        "python3 ci/head_to_head_bench.py",
        "",
        "# Optional: include official Redis Stack in the same run",
        "python3 ci/head_to_head_bench.py --redis-stack-image redis/redis-stack-server:7.2.0-v18",
        "```",
        "",
        "---",
        "",
        "## 1. Throughput & P99 Latency Overview",
        "",
        "![Throughput Comparison](qps_comparison.svg)",
        "",
        f"### Bloom Filter (`cap=100,000`, `err=0.01`, {gem.get('bloom', {}).get('items_loaded', 50000):,} items loaded)",
        "",
        "| Engine | `BF.ADD` QPS (P99) | `BF.EXISTS` Hit QPS (P99) | `BF.EXISTS` Miss QPS (P99) | `used_memory` Δ |",
        "|---|---:|---:|---:|---:|",
    ]

    for label, d in [
        ("**gemini-bloom v1.3.0**", gem),
        ("Valkey Bloom 1.0.1", val),
        ("RedisBloom 2.6.25", rb),
        ("Redis Stack", rs),
    ]:
        b = d.get("bloom")
        if b:
            md.append(
                f"| {label} | {b['bf_add']['qps']:,.1f} ({b['bf_add']['p99_ms']:.3f} ms) "
                f"| {b['bf_exists_hit']['qps']:,.1f} ({b['bf_exists_hit']['p99_ms']:.3f} ms) "
                f"| {b['bf_exists_miss']['qps']:,.1f} ({b['bf_exists_miss']['p99_ms']:.3f} ms) "
                f"| {b['memory_delta_mb']:.3f} MB |"
            )

    md += [
        "",
        f"### JSON Engine ({gem.get('json', {}).get('n_docs', 10000):,} nested docs + 100k-int Typed Array)",
        "",
        "| Engine | `JSON.SET` QPS (P99) | `JSON.GET $.path` QPS (P99) | JSONPath Filter QPS (P99) | 10k Docs Mem Δ | 100k Int Array Mem Δ |",
        "|---|---:|---:|---:|---:|---:|",
    ]
    for label, d in [
        ("**gemini-json v1.3.0**", gem),
        ("Valkey JSON 1.0.2", val),
        ("Redis Stack", rs),
    ]:
        j = d.get("json")
        if j:
            md.append(
                f"| {label} | {j['json_set']['qps']:,.1f} ({j['json_set']['p99_ms']:.3f} ms) "
                f"| {j['json_get_path']['qps']:,.1f} ({j['json_get_path']['p99_ms']:.3f} ms) "
                f"| {j['json_get_filter']['qps']:,.1f} ({j['json_get_filter']['p99_ms']:.3f} ms) "
                f"| {j['docs_memory_delta_mb']:.2f} MB | **{j['int100k_memory_delta_mb']:.2f} MB** |"
            )

    md += [
        "",
        "---",
        "",
        "## 2. Vector Search: `QPS @ Recall@10` & Filtered HNSW",
        "",
        "![Vector QPS vs Recall](vector_qps_recall.svg)",
        "",
        "| Engine / Variant | Index Speed | `used_memory` Δ | `ef=32` QPS / Recall@10 / P99 | `ef=64` QPS / Recall@10 / P99 | `ef=128` QPS / Recall@10 / P99 | Filtered KNN (`ef=64`) QPS (P99) |",
        "|---|---:|---:|---:|---:|---:|---:|",
    ]

    def ef_cell(v: dict, ef: int) -> str:
        for p in v.get("ef_curve", []):
            if p["ef_runtime"] == ef:
                return f"{p['qps']:,.0f} / {p['recall_at_10']:.4f} / {p['p99_ms']:.2f}ms"
        return "—"

    vec_rows = [
        ("**gemini-search (FP32)**", gem.get("vector", {}).get("hnsw_fp32")),
        ("**gemini-search (SQ8)**", gem.get("vector", {}).get("hnsw_sq8")),
        ("**gemini-search (BQ+FP16)**", gem.get("vector", {}).get("hnsw_bq_rerank")),
        ("Valkey Search 1.0.3 (FP32)", val.get("vector", {}).get("hnsw_fp32")),
        ("Redis Stack (FP32)", rs.get("vector", {}).get("hnsw_fp32")),
    ]
    for label, v in vec_rows:
        if v:
            fk = v["filtered_knn_ef64"]
            md.append(
                f"| {label} | {v['index_docs_per_sec']:,.0f} docs/s | {v['memory_delta_mb']:.2f} MB "
                f"| {ef_cell(v, 32)} | {ef_cell(v, 64)} | {ef_cell(v, 128)} "
                f"| {fk['qps']:,.0f} ({fk['p99_ms']:.2f}ms) |"
            )

    md += [
        "",
        "---",
        "",
        "## 3. Memory Footprint Comparison",
        "",
        "![Memory Comparison](memory_comparison.svg)",
        "",
        "---",
        "",
        "## 4. Full-Text BM25, `FT.HYBRID` & `FT.AGGREGATE`",
        "",
        "> Note: `valkey-search 1.0.3` (in `valkey/valkey-bundle:9.0`) currently supports `VECTOR`, `TAG`, and `NUMERIC` fields only (`TEXT`, `FT.HYBRID`, and `FT.AGGREGATE` are not yet supported).",
        "",
        "| Engine | Index Throughput | `used_memory` Δ | BM25 Single QPS (P99) | BM25 + TAG QPS (P99) | `FT.AGGREGATE` QPS (P99) | `FT.HYBRID` RRF QPS (P99) |",
        "|---|---:|---:|---:|---:|---:|---:|",
    ]
    for label, d in [("**gemini-search v1.3.0**", gem), ("Redis Stack", rs)]:
        ft = d.get("fulltext")
        if ft:
            hy = ft.get("hybrid_rrf")
            hy_str = f"{hy['qps']:,.1f} ({hy['p99_ms']:.2f} ms)" if hy else "—"
            md.append(
                f"| {label} | {ft['index_docs_per_sec']:,.0f} docs/s | {ft['memory_delta_mb']:.2f} MB "
                f"| {ft['bm25_single']['qps']:,.1f} ({ft['bm25_single']['p99_ms']:.2f} ms) "
                f"| {ft['bm25_and_tag']['qps']:,.1f} ({ft['bm25_and_tag']['p99_ms']:.2f} ms) "
                f"| {ft['aggregate_groupby']['qps']:,.1f} ({ft['aggregate_groupby']['p99_ms']:.2f} ms) "
                f"| {hy_str} |"
            )

    md += [
        "",
        "---",
        "",
        "## 5. 3-Node Cluster Scaling (6 Concurrent Workers)",
        "",
        "![Cluster Scaling](cluster_scaling.svg)",
        "",
        "| Engine | Workload | 1-Node QPS (P99) | 3-Node Cluster QPS (P99) | Scaling |",
        "|---|---|---:|---:|---:|",
    ]
    if g1 and g3:
        for wname, wkey in [
            ("HNSW KNN (`ef=64`)", "knn_ef64"),
            ("Filtered KNN (`ef=64`)", "filtered_knn"),
            ("BM25 Full-Text", "bm25"),
            ("`FT.HYBRID` RRF", "hybrid_rrf"),
            ("`FT.AGGREGATE` Map-Reduce", "aggregate"),
        ]:
            if wkey in g1 and wkey in g3:
                q1, q3 = g1[wkey]["qps"], g3[wkey]["qps"]
                scale = f"{q3 / q1:.2f}×" if q1 > 0 else "—"
                md.append(
                    f"| **gemini-search v1.3.0** | {wname} "
                    f"| {q1:,.1f} ({g1[wkey]['p99_ms']:.2f} ms) "
                    f"| {q3:,.1f} ({g3[wkey]['p99_ms']:.2f} ms) | **{scale}** |"
                )
    if v1 and v3:
        for wname, wkey in [
            ("HNSW KNN (`ef=64`)", "knn_ef64"),
            ("Filtered KNN (`ef=64`)", "filtered_knn"),
        ]:
            if wkey in v1 and wkey in v3:
                q1, q3 = v1[wkey]["qps"], v3[wkey]["qps"]
                scale = f"{q3 / q1:.2f}×" if q1 > 0 else "—"
                md.append(
                    f"| Valkey Search 1.0.3 | {wname} "
                    f"| {q1:,.1f} ({v1[wkey]['p99_ms']:.2f} ms) "
                    f"| {q3:,.1f} ({v3[wkey]['p99_ms']:.2f} ms) | {scale} |"
                )

    (out_dir / "head_to_head_report.md").write_text("\n".join(md) + "\n")
    print(f"Generated SVG charts and report in {out_dir}")


if __name__ == "__main__":
    p = Path(sys.argv[1]) if len(sys.argv) > 1 else Path("doc/benchmarks/head_to_head_results.json")
    generate_all(p)
