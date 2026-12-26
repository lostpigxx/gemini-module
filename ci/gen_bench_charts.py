#!/usr/bin/env python3
"""Generate crisp SVG benchmark charts and Markdown report from head_to_head_results.json.

Zero external dependencies (pure Python SVG). Designed for high legibility on both
GitHub light and dark themes (clean card background, high-contrast palette).
"""

from __future__ import annotations

import json
import math
import re
import sys
from pathlib import Path
from xml.sax.saxutils import escape
from typing import Any


COLORS = {
    "gemini": "#2563EB",      # Royal Blue
    "gemini_sq8": "#0EA5E9",  # Sky Blue
    "gemini_bq": "#8B5CF6",   # Violet
    "gemini_rabitq": "#10B981",       # Emerald
    "gemini_rabitq_fp16": "#059669",  # Deep Emerald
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
        f'  <text x="28" y="34" font-size="17" font-weight="700" fill="#0F172A">{escape(title)}</text>',
        f'  <text x="28" y="54" font-size="12" fill="#64748B">{escape(subtitle)}</text>',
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
        lines.append(f'  <text x="{lx + 18}" y="{ly}" font-size="12" font-weight="600" fill="#334155">{escape(label)}</text>')
        lx += 26 + len(label) * 7.2

    # Grid & Y axis
    for step in range(5):
        frac = step / 4.0
        yv = y_max * frac
        py = mt + ch - ch * frac
        lines.append(f'  <line x1="{ml}" y1="{py:.1f}" x2="{w - mr}" y2="{py:.1f}" stroke="#E2E8F0" stroke-dasharray="3,3"/>')
        lines.append(f'  <text x="{ml - 10}" y="{py + 4:.1f}" text-anchor="end" font-size="11" fill="#64748B">{fmt_num(yv)}</text>')

    lines.append(f'  <text x="18" y="{mt + ch / 2:.1f}" text-anchor="middle" font-size="11" font-weight="600" fill="#475569" transform="rotate(-90 18 {mt + ch / 2:.1f})">{escape(y_label)}</text>')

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
        for row, caption in enumerate(cat.splitlines()):
            y = h - mb + 22 + row * 15
            lines.append(f'  <text x="{cx:.1f}" y="{y}" text-anchor="middle" font-size="12" font-weight="600" fill="#1E293B">{escape(caption)}</text>')
        for si, (_, color, vals) in enumerate(series):
            val = vals[ci]
            bx = gx + si * (bar_w + bar_pad)
            bh = (val / y_max) * ch if val > 0 else 0
            by = mt + ch - bh
            if val > 0:
                lines.append(f'  <rect x="{bx:.1f}" y="{by:.1f}" width="{bar_w:.1f}" height="{bh:.1f}" rx="4" fill="{color}"/>')
                lbl = f"{fmt_num(val)}{unit}"
                lines.append(f'  <text x="{bx + bar_w / 2:.1f}" y="{by - 6:.1f}" text-anchor="middle" font-size="10.5" font-weight="600" fill="#0F172A">{escape(lbl)}</text>')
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
        lines.append(f'  <text x="{lx + 24}" y="{ly}" font-size="12" font-weight="600" fill="#334155">{escape(label)}</text>')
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


def fmt_kb(kb: float) -> str:
    if kb >= 1024.0:
        return f"{kb / 1024.0:.2f} MB"
    if kb >= 100.0:
        return f"{kb:.0f} KB"
    return f"{kb:.1f} KB"


def svg_bitmap_comparison(out_path: Path, bm: dict[str, Any]) -> None:
    """Two-panel chart: Left = QPS (higher is better), Right = Memory KB log10 scale (lower is better)."""
    w, h = 840, 410
    lines = svg_header(
        w, h,
        "gemini-bitmap (RB.*) vs Redis Native Bitmap (SETBIT / BITCOUNT / BITOP)",
        "Same Redis 7.2.11 + jemalloc-5.3.0 container · Left: Throughput QPS (higher is better) · Right: Memory Usage log scale (lower is better)",
    )

    c_rb = COLORS["gemini"]       # Royal Blue
    c_nat = "#94A3B8"             # Slate Gray

    # Shared Legend
    lx, ly = 28, 74
    for label, color in [("gemini-bitmap (RB.*)", c_rb), ("Redis Native Bitmap (SETBIT / BITOP)", c_nat)]:
        lines.append(f'  <rect x="{lx}" y="{ly - 10}" width="12" height="12" rx="3" fill="{color}"/>')
        lines.append(f'  <text x="{lx + 18}" y="{ly}" font-size="12" font-weight="600" fill="#334155">{escape(label)}</text>')
        lx += 34 + len(label) * 7.0

    # ── Left Panel: Throughput QPS ──
    tp = bm.get("throughput", {})
    q_cats = [
        ("Point Write", "point_write"),
        ("Point Read", "point_read"),
        ("Cardinality", "cardinality"),
        ("AND Count", "and_card"),
        ("AND Store", "and_store"),
    ]
    q_rb = [tp.get(k, {}).get("roaring", {}).get("qps", 0.0) for _, k in q_cats]
    q_nat = [tp.get(k, {}).get("native", {}).get("qps", 0.0) for _, k in q_cats]

    l_x0, l_w = 62, 410
    mt, ch = 104, 240
    max_q = max(q_rb + q_nat + [1.0])
    exp = 10 ** math.floor(math.log10(max_q))
    y_max_q = math.ceil(max_q / (exp / 2)) * (exp / 2)

    lines.append(f'  <text x="{l_x0 + l_w / 2:.1f}" y="{mt - 10}" text-anchor="middle" font-size="12" font-weight="700" fill="#1E293B">Throughput on 1M-bit Dense Sets (QPS)</text>')
    for step in range(5):
        frac = step / 4.0
        yv = y_max_q * frac
        py = mt + ch - ch * frac
        lines.append(f'  <line x1="{l_x0}" y1="{py:.1f}" x2="{l_x0 + l_w}" y2="{py:.1f}" stroke="#E2E8F0" stroke-dasharray="3,3"/>')
        lines.append(f'  <text x="{l_x0 - 8}" y="{py + 4:.1f}" text-anchor="end" font-size="10.5" fill="#64748B">{fmt_num(yv)}</text>')

    gw = l_w / len(q_cats)
    bw, bpad = 24, 4
    tot_bw = 2 * bw + bpad
    for i, (lbl, _) in enumerate(q_cats):
        gx = l_x0 + i * gw + (gw - tot_bw) / 2
        cx = l_x0 + i * gw + gw / 2
        lines.append(f'  <text x="{cx:.1f}" y="{mt + ch + 20}" text-anchor="middle" font-size="11" font-weight="600" fill="#1E293B">{escape(lbl)}</text>')
        for si, (val, col) in enumerate([(q_rb[i], c_rb), (q_nat[i], c_nat)]):
            bx = gx + si * (bw + bpad)
            bh = (val / y_max_q) * ch if val > 0 else 0
            by = mt + ch - bh
            lines.append(f'  <rect x="{bx:.1f}" y="{by:.1f}" width="{bw}" height="{bh:.1f}" rx="3.5" fill="{col}"/>')
            lines.append(f'  <text x="{bx + bw / 2:.1f}" y="{by - 5:.1f}" text-anchor="middle" font-size="9.5" font-weight="600" fill="#0F172A">{fmt_num(val)}</text>')
    lines.append(f'  <line x1="{l_x0}" y1="{mt + ch}" x2="{l_x0 + l_w}" y2="{mt + ch}" stroke="#94A3B8" stroke-width="1.2"/>')

    # Divider
    lines.append(f'  <line x1="494" y1="{mt - 14}" x2="494" y2="{mt + ch + 30}" stroke="#E2E8F0" stroke-width="1"/>')

    # ── Right Panel: Memory Footprint (KB, log10 scale) ──
    mk = bm.get("memory_kb", {})
    m_cats = [
        ("Dense 1M", "dense_1m"),
        ("Sparse 10k@100M", "sparse_10k_in_100m"),
        ("Range 10M", "range_10m"),
    ]
    m_rb = [mk.get(k, {}).get("roaring", 0.0) for _, k in m_cats]
    m_nat = [mk.get(k, {}).get("native", 0.0) for _, k in m_cats]

    r_x0, r_w = 550, 264
    log_min, log_max = 0.0, 4.5  # 1 KB .. ~31.6 MB

    def log_y(kb: float) -> float:
        lv = max(log_min, math.log10(max(kb, 1.0)))
        frac = min(1.0, (lv - log_min) / (log_max - log_min))
        return mt + ch - ch * frac

    lines.append(f'  <text x="{r_x0 + r_w / 2:.1f}" y="{mt - 10}" text-anchor="middle" font-size="12" font-weight="700" fill="#1E293B">Memory Footprint (Log Scale, Lower Better)</text>')
    for kb_tick, tick_lbl in [(1, "1 KB"), (10, "10 KB"), (100, "100 KB"), (1024, "1 MB"), (10240, "10 MB")]:
        py = log_y(kb_tick)
        lines.append(f'  <line x1="{r_x0}" y1="{py:.1f}" x2="{r_x0 + r_w}" y2="{py:.1f}" stroke="#E2E8F0" stroke-dasharray="3,3"/>')
        lines.append(f'  <text x="{r_x0 - 8}" y="{py + 4:.1f}" text-anchor="end" font-size="10.5" fill="#64748B">{tick_lbl}</text>')

    mgw = r_w / len(m_cats)
    mbw, mpad = 28, 5
    mtot = 2 * mbw + mpad
    for i, (lbl, _) in enumerate(m_cats):
        gx = r_x0 + i * mgw + (mgw - mtot) / 2
        cx = r_x0 + i * mgw + mgw / 2
        lines.append(f'  <text x="{cx:.1f}" y="{mt + ch + 20}" text-anchor="middle" font-size="10.5" font-weight="600" fill="#1E293B">{escape(lbl)}</text>')
        for si, (val, col) in enumerate([(m_rb[i], c_rb), (m_nat[i], c_nat)]):
            bx = gx + si * (mbw + mpad)
            by = log_y(val)
            bh = max(4.0, mt + ch - by)
            lines.append(f'  <rect x="{bx:.1f}" y="{by:.1f}" width="{mbw}" height="{bh:.1f}" rx="3.5" fill="{col}"/>')
            lines.append(f'  <text x="{bx + mbw / 2:.1f}" y="{by - 5:.1f}" text-anchor="middle" font-size="9.5" font-weight="600" fill="#0F172A">{fmt_kb(val)}</text>')
        if m_rb[i] > 0 and m_nat[i] > m_rb[i] * 2:
            ratio = m_nat[i] / m_rb[i]
            lines.append(f'  <text x="{cx:.1f}" y="{mt + ch + 36}" text-anchor="middle" font-size="10" font-weight="700" fill="#2563EB">{ratio:.0f}× smaller</text>')
    lines.append(f'  <line x1="{r_x0}" y1="{mt + ch}" x2="{r_x0 + r_w}" y2="{mt + ch}" stroke="#94A3B8" stroke-width="1.2"/>')

    # Footer note about 64-bit support
    sf64 = mk.get("snowflake_64bit_10k", {}).get("roaring")
    if sf64:
        lines.append(f'  <text x="28" y="{h - 14}" font-size="11" fill="#475569">Note: 64-bit Snowflake IDs (10k bits up to 2^62+10^12): gemini-bitmap uses {fmt_kb(sf64)} · Redis Native SETBIT fails (&gt;2^32 offset limit).</text>')

    lines.append("</svg>\n")
    out_path.write_text("\n".join(lines))


def svg_timeseries_comparison(out_path: Path, ts_data: dict[str, Any]) -> None:
    """Two-panel chart: TimeSeries Throughput QPS (left) + Gorilla Compression & Memory (right)."""
    gem = ts_data.get("gemini", {})
    rs = ts_data.get("redis_stack", {})
    if not gem:
        return

    w, h = 840, 420
    c_gem = COLORS["gemini"]
    c_rs = COLORS["redis_stack"]

    lines = [
        f'<svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 {w} {h}" width="{w}" height="{h}" '
        f'font-family="-apple-system, BlinkMacSystemFont, \'Segoe UI\', Roboto, Helvetica, Arial, sans-serif">',
        f'  <rect width="{w}" height="{h}" rx="12" fill="#FFFFFF" stroke="#E2E8F0" stroke-width="1"/>',
        '  <text x="28" y="34" font-size="17" font-weight="700" fill="#0F172A">Time Series: gemini-timeseries vs RedisTimeSeries</text>',
        '  <text x="28" y="54" font-size="12" fill="#64748B">Gorilla DoD/XOR compressed series · 100k-sample telemetry + 50 labeled series (Linux container, jemalloc)</text>',
    ]

    # Legend
    lines.append(f'  <rect x="28" y="68" width="12" height="12" rx="3" fill="{c_gem}"/>')
    lines.append('  <text x="46" y="78" font-size="12" font-weight="600" fill="#0F172A">gemini-timeseries v1.5.0</text>')
    if rs:
        lines.append(f'  <rect x="218" y="68" width="12" height="12" rx="3" fill="{c_rs}"/>')
        lines.append('  <text x="236" y="78" font-size="12" font-weight="600" fill="#0F172A">RedisTimeSeries (Redis Stack 7.2.0)</text>')

    mt, mb = 112, 72
    ch = h - mt - mb

    # ── Left Panel: Throughput (QPS, log10 scale) ──
    ops = [
        ("TS.ADD", "ts_add"),
        ("TS.GET", "ts_get"),
        ("TS.RANGE 1k", "ts_range_1k"),
        ("TS.AGG 100k", "ts_agg_100k"),
        ("TS.MRANGE", "ts_mrange_50"),
    ]
    l_x0, l_w = 56, 470
    g_vals = [gem.get(k, {}).get("qps", 0.0) for _, k in ops]
    r_vals = [rs.get(k, {}).get("qps", 0.0) for _, k in ops] if rs else [0.0] * len(ops)

    q_min, q_max = 2.0, 5.2

    def q_log_y(qps: float) -> float:
        lv = max(q_min, math.log10(max(qps, 100.0)))
        frac = min(1.0, (lv - q_min) / (q_max - q_min))
        return mt + ch - ch * frac

    lines.append(f'  <text x="{l_x0 + l_w / 2:.1f}" y="{mt - 10}" text-anchor="middle" font-size="12" font-weight="700" fill="#1E293B">Throughput QPS (Log Scale, Higher Better)</text>')
    for qtick, tlbl in [(100, "100"), (1000, "1k"), (10000, "10k"), (100000, "100k")]:
        py = q_log_y(qtick)
        lines.append(f'  <line x1="{l_x0}" y1="{py:.1f}" x2="{l_x0 + l_w}" y2="{py:.1f}" stroke="#E2E8F0" stroke-dasharray="3,3"/>')
        lines.append(f'  <text x="{l_x0 - 8}" y="{py + 4:.1f}" text-anchor="end" font-size="10.5" fill="#64748B">{tlbl}</text>')

    gw = l_w / len(ops)
    bw, pad = (26, 4) if rs else (36, 0)
    tot = (2 * bw + pad) if rs else bw
    for i, (lbl, _) in enumerate(ops):
        gx = l_x0 + i * gw + (gw - tot) / 2
        cx = l_x0 + i * gw + gw / 2
        lines.append(f'  <text x="{cx:.1f}" y="{mt + ch + 20}" text-anchor="middle" font-size="10.5" font-weight="600" fill="#1E293B">{escape(lbl)}</text>')
        series_bars = [(g_vals[i], c_gem), (r_vals[i], c_rs)] if rs else [(g_vals[i], c_gem)]
        for si, (val, col) in enumerate(series_bars):
            bx = gx + si * (bw + pad)
            by = q_log_y(val)
            bh = max(4.0, mt + ch - by)
            lines.append(f'  <rect x="{bx:.1f}" y="{by:.1f}" width="{bw}" height="{bh:.1f}" rx="3.5" fill="{col}"/>')
            lines.append(f'  <text x="{bx + bw / 2:.1f}" y="{by - 5:.1f}" text-anchor="middle" font-size="9" font-weight="600" fill="#0F172A">{fmt_num(val)}</text>')
    lines.append(f'  <line x1="{l_x0}" y1="{mt + ch}" x2="{l_x0 + l_w}" y2="{mt + ch}" stroke="#94A3B8" stroke-width="1.2"/>')

    # Divider
    lines.append(f'  <line x1="546" y1="{mt - 14}" x2="546" y2="{mt + ch + 30}" stroke="#E2E8F0" stroke-width="1"/>')

    # ── Right Panel: Compression (Bytes / Sample on 100k series, Lower Better) ──
    r_x0, r_w = 592, 220
    bps_g = gem.get("bytes_per_sample", 0.0)
    bps_r = rs.get("bytes_per_sample", 0.0) if rs else 0.0
    m50_g = gem.get("memory_50series_mb", 0.0)
    m50_r = rs.get("memory_50series_mb", 0.0) if rs else 0.0

    max_bps = max(bps_g, bps_r, 1.0) * 1.3
    lines.append(f'  <text x="{r_x0 + r_w / 2:.1f}" y="{mt - 10}" text-anchor="middle" font-size="12" font-weight="700" fill="#1E293B">Compression (Bytes/Sample, Lower)</text>')
    for tick in range(5):
        v = max_bps * tick / 4
        py = mt + ch - ch * (tick / 4)
        lines.append(f'  <line x1="{r_x0}" y1="{py:.1f}" x2="{r_x0 + r_w}" y2="{py:.1f}" stroke="#E2E8F0" stroke-dasharray="3,3"/>')
        lines.append(f'  <text x="{r_x0 - 8}" y="{py + 4:.1f}" text-anchor="end" font-size="10.5" fill="#64748B">{v:.1f}B</text>')

    bars = [("gemini-ts", bps_g, c_gem)]
    if rs:
        bars.append(("RedisTS", bps_r, c_rs))
    bgw = r_w / len(bars)
    bbw = 48
    for i, (lbl, val, col) in enumerate(bars):
        bx = r_x0 + i * bgw + (bgw - bbw) / 2
        cx = r_x0 + i * bgw + bgw / 2
        bh = ch * (val / max_bps) if max_bps > 0 else 0
        by = mt + ch - bh
        lines.append(f'  <rect x="{bx:.1f}" y="{by:.1f}" width="{bbw}" height="{bh:.1f}" rx="4" fill="{col}"/>')
        lines.append(f'  <text x="{cx:.1f}" y="{by - 6:.1f}" text-anchor="middle" font-size="11" font-weight="700" fill="#0F172A">{val:.2f} B</text>')
        lines.append(f'  <text x="{cx:.1f}" y="{mt + ch + 20}" text-anchor="middle" font-size="10.5" font-weight="600" fill="#1E293B">{escape(lbl)}</text>')
    lines.append(f'  <line x1="{r_x0}" y1="{mt + ch}" x2="{r_x0 + r_w}" y2="{mt + ch}" stroke="#94A3B8" stroke-width="1.2"/>')

    g_madd = gem.get("ts_madd_50", {}).get("samples_per_sec", 0.0)
    r_madd = rs.get("ts_madd_50", {}).get("samples_per_sec", 0.0) if rs else 0.0
    if rs:
        lines.append(
            f'  <text x="28" y="{h - 14}" font-size="11" fill="#475569">'
            f'TS.MADD (50/call): gemini {fmt_num(g_madd)} samples/s vs RedisTS {fmt_num(r_madd)} samples/s · '
            f'50-series (50k samples) mem Δ: {m50_g:.2f} MB vs {m50_r:.2f} MB.</text>'
        )

    lines.append("</svg>\n")
    out_path.write_text("\n".join(lines))


def svg_json_comparison(out_path: Path, gem: dict, val: dict, rs: dict) -> None:
    """Two-panel chart: JSON Throughput QPS (left) + JSON Memory Footprint MB (right)."""
    engines = [("gemini-json v1.5.0", COLORS["gemini"], gem.get("json", {}))]
    if val.get("json"):
        engines.append(("Valkey JSON 1.0.2", COLORS["valkey"], val["json"]))
    if rs.get("json"):
        engines.append(("Redis Stack", COLORS["redis_stack"], rs["json"]))
    if not gem.get("json"):
        return

    w, h = 840, 410
    lines = [
        f'<svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 {w} {h}" width="{w}" height="{h}" '
        f'font-family="-apple-system, BlinkMacSystemFont, \'Segoe UI\', Roboto, Helvetica, Arial, sans-serif">',
        f'  <rect width="{w}" height="{h}" rx="12" fill="#FFFFFF" stroke="#E2E8F0" stroke-width="1"/>',
        '  <text x="28" y="34" font-size="17" font-weight="700" fill="#0F172A">JSON: gemini-json vs Valkey JSON vs Redis Stack</text>',
        '  <text x="28" y="54" font-size="12" fill="#64748B">10,000 nested docs + 100k-int Typed Numeric Array (Linux container, jemalloc-5.3.0)</text>',
    ]

    # Legend
    lx = 28
    for name, col, _ in engines:
        lines.append(f'  <rect x="{lx}" y="68" width="12" height="12" rx="3" fill="{col}"/>')
        lines.append(f'  <text x="{lx + 18}" y="78" font-size="12" font-weight="600" fill="#0F172A">{escape(name)}</text>')
        lx += max(120, len(name) * 7.8 + 36)

    mt, mb = 112, 54
    ch = h - mt - mb

    # Left panel: Throughput QPS
    q_ops = [("JSON.SET", "json_set"), ("JSON.GET $.path", "json_get_path"), ("JSONPath Filter", "json_get_filter")]
    l_x0, l_w = 56, 420
    q_max = max(
        (eng.get(k, {}).get("qps", 0.0) for _, _, eng in engines for _, k in q_ops),
        default=1.0,
    ) * 1.18
    lines.append(f'  <text x="{l_x0 + l_w / 2:.1f}" y="{mt - 10}" text-anchor="middle" font-size="12" font-weight="700" fill="#1E293B">Throughput QPS (Higher Better)</text>')
    for tick in range(5):
        v = q_max * tick / 4
        py = mt + ch - ch * (tick / 4)
        lines.append(f'  <line x1="{l_x0}" y1="{py:.1f}" x2="{l_x0 + l_w}" y2="{py:.1f}" stroke="#E2E8F0" stroke-dasharray="3,3"/>')
        lines.append(f'  <text x="{l_x0 - 8}" y="{py + 4:.1f}" text-anchor="end" font-size="10.5" fill="#64748B">{fmt_num(v)}</text>')

    gw = l_w / len(q_ops)
    n_eng = len(engines)
    bw, pad = 28, 4
    tot = n_eng * bw + (n_eng - 1) * pad
    for i, (lbl, k) in enumerate(q_ops):
        gx = l_x0 + i * gw + (gw - tot) / 2
        cx = l_x0 + i * gw + gw / 2
        lines.append(f'  <text x="{cx:.1f}" y="{mt + ch + 20}" text-anchor="middle" font-size="10.5" font-weight="600" fill="#1E293B">{escape(lbl)}</text>')
        for si, (_, col, eng) in enumerate(engines):
            val_q = eng.get(k, {}).get("qps", 0.0)
            bx = gx + si * (bw + pad)
            bh = ch * (val_q / q_max) if q_max > 0 else 0
            by = mt + ch - bh
            lines.append(f'  <rect x="{bx:.1f}" y="{by:.1f}" width="{bw}" height="{bh:.1f}" rx="3.5" fill="{col}"/>')
            lines.append(f'  <text x="{bx + bw / 2:.1f}" y="{by - 5:.1f}" text-anchor="middle" font-size="9" font-weight="600" fill="#0F172A">{fmt_num(val_q)}</text>')
    lines.append(f'  <line x1="{l_x0}" y1="{mt + ch}" x2="{l_x0 + l_w}" y2="{mt + ch}" stroke="#94A3B8" stroke-width="1.2"/>')

    # Divider
    lines.append(f'  <line x1="498" y1="{mt - 14}" x2="498" y2="{mt + ch + 24}" stroke="#E2E8F0" stroke-width="1"/>')

    # Right panel: Memory Footprint (MB, Lower Better)
    m_ops = [("10k Nested Docs", "docs_memory_delta_mb"), ("100k Int Array", "int100k_memory_delta_mb")]
    r_x0, r_w = 548, 266
    m_max = max(
        (eng.get(k, 0.0) for _, _, eng in engines for _, k in m_ops),
        default=1.0,
    ) * 1.2
    lines.append(f'  <text x="{r_x0 + r_w / 2:.1f}" y="{mt - 10}" text-anchor="middle" font-size="12" font-weight="700" fill="#1E293B">Memory Footprint MB (Lower Better)</text>')
    for tick in range(5):
        v = m_max * tick / 4
        py = mt + ch - ch * (tick / 4)
        lines.append(f'  <line x1="{r_x0}" y1="{py:.1f}" x2="{r_x0 + r_w}" y2="{py:.1f}" stroke="#E2E8F0" stroke-dasharray="3,3"/>')
        lines.append(f'  <text x="{r_x0 - 8}" y="{py + 4:.1f}" text-anchor="end" font-size="10.5" fill="#64748B">{v:.1f}M</text>')

    mgw = r_w / len(m_ops)
    mbw, mpad = 28, 4
    mtot = n_eng * mbw + (n_eng - 1) * mpad
    for i, (lbl, k) in enumerate(m_ops):
        gx = r_x0 + i * mgw + (mgw - mtot) / 2
        cx = r_x0 + i * mgw + mgw / 2
        lines.append(f'  <text x="{cx:.1f}" y="{mt + ch + 20}" text-anchor="middle" font-size="10.5" font-weight="600" fill="#1E293B">{escape(lbl)}</text>')
        for si, (_, col, eng) in enumerate(engines):
            val_m = eng.get(k, 0.0)
            bx = gx + si * (mbw + mpad)
            bh = ch * (val_m / m_max) if m_max > 0 else 0
            by = mt + ch - bh
            lines.append(f'  <rect x="{bx:.1f}" y="{by:.1f}" width="{mbw}" height="{bh:.1f}" rx="3.5" fill="{col}"/>')
            lines.append(f'  <text x="{bx + mbw / 2:.1f}" y="{by - 5:.1f}" text-anchor="middle" font-size="9" font-weight="600" fill="#0F172A">{val_m:.2f}</text>')
    lines.append(f'  <line x1="{r_x0}" y1="{mt + ch}" x2="{r_x0 + r_w}" y2="{mt + ch}" stroke="#94A3B8" stroke-width="1.2"/>')

    lines.append("</svg>\n")
    out_path.write_text("\n".join(lines))


def generate_all(json_path: Path) -> None:
    data = json.loads(json_path.read_text())
    out_dir = json_path.parent
    st = data.get("standalone", {})
    cl = data.get("cluster", {})
    env = data.get("environment", {})
    vk_ver = env.get("valkey_server", "Valkey")
    version = re.search(r"\bv=(\d+\.\d+\.\d+)", vk_ver)
    vk_label = f"Valkey {version[1]}" if version else "Valkey"

    gem = st.get("gemini", {})
    val = st.get("valkey", {})
    rb = st.get("redisbloom", {})
    rs = st.get("redis_stack", {})

    # 1. gemini-bloom Chart
    if gem.get("bloom"):
        bloom_cats = ["BF.ADD", "BF.EXISTS (Hit)", "BF.EXISTS (Miss)"]
        def extract_bloom_qps(d: dict) -> list[float]:
            b = d.get("bloom", {})
            return [
                b.get("bf_add", {}).get("qps", 0.0),
                b.get("bf_exists_hit", {}).get("qps", 0.0),
                b.get("bf_exists_miss", {}).get("qps", 0.0),
            ]
        bloom_series = [("gemini-bloom v1.5.0", COLORS["gemini"], extract_bloom_qps(gem))]
        if val.get("bloom"):
            bloom_series.append(("Valkey Bloom 1.0.1", COLORS["valkey"], extract_bloom_qps(val)))
        if rb.get("bloom"):
            bloom_series.append(("RedisBloom 2.6.25", COLORS["redisbloom"], extract_bloom_qps(rb)))
        if rs.get("bloom"):
            bloom_series.append(("Redis Stack", COLORS["redis_stack"], extract_bloom_qps(rs)))
        svg_grouped_bars(
            out_dir / "bloom_comparison.svg",
            "Bloom Filter: gemini-bloom vs Valkey Bloom vs RedisBloom / Redis Stack",
            f"Single-client QPS (higher is better) · cap=100k, err=0.01 · {env.get('host_cpu', '')}",
            bloom_cats,
            bloom_series,
            "Operations / sec (QPS)",
        )

    # 2. gemini-json Chart
    if gem.get("json"):
        svg_json_comparison(out_dir / "json_comparison.svg", gem, val, rs)

    # 3. gemini-search Vector QPS @ Recall@10 Curve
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
    if "hnsw_rabitq" in gem.get("vector", {}):
        curves.append((
            "gemini-search (RaBitQ)", COLORS["gemini_rabitq"],
            [(p["recall_at_10"], p["qps"], p["ef_runtime"]) for p in gem["vector"]["hnsw_rabitq"]["ef_curve"]],
        ))
    if "hnsw_rabitq_rerank" in gem.get("vector", {}):
        curves.append((
            "gemini-search (RaBitQ+FP16)", COLORS["gemini_rabitq_fp16"],
            [(p["recall_at_10"], p["qps"], p["ef_runtime"]) for p in gem["vector"]["hnsw_rabitq_rerank"]["ef_curve"]],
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

    # 4b. Bitmap vs Redis Native Bitmap Chart
    bm = data.get("bitmap", {})
    if bm and bm.get("throughput"):
        svg_bitmap_comparison(out_dir / "bitmap_comparison.svg", bm)

    # 4c. TimeSeries vs RedisTimeSeries Chart
    ts = data.get("timeseries", {})
    if ts and ts.get("gemini"):
        svg_timeseries_comparison(out_dir / "timeseries_comparison.svg", ts)

    # 4d. Graph Chart (G.* operations & Subgraph vs Lua Set-BFS)
    gr = data.get("graph", {})
    if gr and gr.get("subgraph_d2"):
        svg_grouped_bars(
            out_dir / "graph_comparison.svg",
            f"gemini-graph on {vk_label} ({gr.get('n_nodes', 5000):,} nodes, {gr.get('n_edges', 25000):,} edges)",
            f"Higher is better (QPS) · G.SUBGRAPH (depth=2, max {gr.get('subgraph_bound', 50)} nodes / 100 edges) vs Lua Set-BFS",
            ["G.NEIGHBORS\n(CURRENT)", "G.NEIGHBORS\n(AT ts)", "SUBGRAPH d=2\n(Full / Compact)", "SHORTESTPATH\n(BFS)", "G.PPR\n(Weighted)"],
            [
                (f"gemini-graph ({vk_label})", COLORS["gemini"], [
                    gr.get("neighbors_current", {}).get("qps", 0.0),
                    gr.get("neighbors_at_ts", {}).get("qps", 0.0),
                    gr.get("subgraph_d2", {}).get("gemini_compact", gr.get("subgraph_d2", {}).get("gemini", {})).get("qps", 0.0),
                    gr.get("shortestpath_bfs", {}).get("qps", 0.0),
                    gr.get("ppr_weighted", {}).get("qps", 0.0),
                ]),
                ("Lua Set-BFS Baseline", COLORS["valkey"], [
                    0.0,
                    0.0,
                    gr.get("subgraph_d2", {}).get("lua", {}).get("qps", 0.0),
                    0.0,
                    0.0,
                ]),
            ],
            "QPS",
        )

    # 4e. RateLimit vs Lua Chart
    rl = data.get("ratelimit", {})
    if rl and rl.get("gcra_throttle"):
        svg_grouped_bars(
            out_dir / "ratelimit_comparison.svg",
            f"gemini-ratelimit (RL.*) vs Production EVALSHA Lua ({vk_label})",
            "Higher is better (QPS) · Single-key C++20 composite quota vs Lua GCRA & 3D RPM+TPM+Concurrency",
            ["GCRA Throttle", "3D Acquire+Settle", "RL.PEEK"],
            [
                ("gemini-ratelimit (RL.*)", COLORS["gemini"], [
                    rl["gcra_throttle"]["gemini"]["qps"],
                    rl["composite_acquire_settle"]["gemini"]["qps"],
                    rl["rl_peek"]["qps"],
                ]),
                ("EVALSHA Lua Baseline", COLORS["valkey"], [
                    rl["gcra_throttle"]["lua"]["qps"],
                    rl["composite_acquire_settle"]["lua"]["qps"],
                    0.0,
                ]),
            ],
            "QPS",
        )

    # 4f. Queue vs BullMQ-Style Lua Chart
    qu = data.get("queue", {})
    if qu and qu.get("lifecycle_1"):
        svg_grouped_bars(
            out_dir / "queue_comparison.svg",
            f"gemini-queue (Q.*) vs BullMQ-Style Multi-Key Lua ({vk_label})",
            "Higher is better (Ops/s or Jobs/s) · Single-key C++20 state machine vs multi-key Hash/ZSet Lua",
            ["1-Job Cycle\n(Enq+Deq+Ack)", "Batch Dequeue\n(COUNT 16, jobs/s)", "5-Node DAG\n(jobs/s)"],
            [
                ("gemini-queue (Q.*)", COLORS["gemini"], [
                    qu["lifecycle_1"]["gemini"]["qps"],
                    qu["batch_dequeue_16"]["gemini"].get("jobs_per_sec", 0.0),
                    qu["dag_5node"]["gemini"].get("jobs_per_sec", 0.0),
                ]),
                ("BullMQ-Style Lua", COLORS["valkey"], [
                    qu["lifecycle_1"]["lua"]["qps"],
                    qu["batch_dequeue_16"]["lua"].get("jobs_per_sec", 0.0),
                    qu["dag_5node"]["lua"].get("jobs_per_sec", 0.0),
                ]),
            ],
            "Throughput (ops/s or jobs/s)",
        )

    # 4g. CRDT & Rust crdt-syncer Chart
    cr = data.get("crdt", {})
    if cr and cr.get("syncer"):
        sy = cr["syncer"]
        sync_cats = []
        sync_vals = []
        for k, lbl in [
            ("py_direct", "Python Direct"),
            ("rs_direct", "Rust Direct\n(Pipeline)"),
            ("py_http", "Python HTTP/1.1"),
            ("rs_http", "Rust HTTP/2\n(Batch+zstd)"),
        ]:
            if k in sy:
                sync_cats.append(lbl)
                sync_vals.append(sy[k]["keys_per_sec"])
        if sync_cats:
            svg_grouped_bars(
                out_dir / "crdt_syncer_comparison.svg",
                "gemini-crdt Cross-DC Syncer: Rust gemini-crdt-syncer vs Python Reference",
                f"Higher is better (keys/sec synced across 2 {vk_label} sites over 127.0.0.1)",
                sync_cats,
                [("Sync Throughput (keys/s)", COLORS["gemini"], sync_vals)],
                "Keys / sec",
            )

    # 5. Full Per-Module Markdown Report
    git_sha = env.get("git_sha", "HEAD")
    md: list[str] = [
        f"# Head-to-Head Benchmark Report (`gemini-module` on {vk_label} · `{git_sha}`)",
        "",
        f"> Generated: `{data.get('timestamp', '')}`<br>",
        f"> Server: `{vk_ver}`<br>",
        f"> Environment: `{env.get('host_cpu', '')}` · Container kernel `{env.get('container_kernel', '')}` · `jemalloc-5.3.0` · Linux `127.0.0.1` loopback (`--network container`)<br>",
        f"> Raw data: [head_to_head_results.json](head_to_head_results.json) · Reproducible script: [ci/head_to_head_bench.py](../../ci/head_to_head_bench.py)",
        "",
        "**All 9 Modules**: [1. `gemini-bloom`](#1-gemini-bloom) · [2. `gemini-json`](#2-gemini-json) · [3. `gemini-search`](#3-gemini-search) · [4. `gemini-bitmap`](#4-gemini-bitmap) · [5. `gemini-timeseries`](#5-gemini-timeseries) · [6. `gemini-graph`](#6-gemini-graph) · [7. `gemini-ratelimit`](#7-gemini-ratelimit) · [8. `gemini-queue`](#8-gemini-queue) · [9. `gemini-crdt` & `crdt-syncer`](#9-gemini-crdt--rust-crdt-syncer) · [Hotspots](#10-measured-performance-hotspots--watchlist)",
        "",
        "## Reproduce",
        "",
        "```bash",
        f"# Full 9-module {vk_label} suite",
        "python3 ci/head_to_head_bench.py --redis-stack-image redis/redis-stack-server:7.2.0-v18",
        "",
        "# Single-module incremental runs",
        "python3 ci/head_to_head_bench.py --only-ratelimit --only-queue --only-crdt --only-graph",
        "```",
        "",
        "---",
        "",
        "## 1. `gemini-bloom`",
        "",
        "![Bloom Filter Comparison](bloom_comparison.svg)",
        "",
        f"Dataset: Scalable Bloom Filter (`cap=100,000`, `err=0.01`, {gem.get('bloom', {}).get('items_loaded', 50000):,} items loaded).",
        "",
        "| Engine | `BF.ADD` QPS (P99) | `BF.EXISTS` Hit QPS (P99) | `BF.EXISTS` Miss QPS (P99) | `used_memory` Δ |",
        "|---|---:|---:|---:|---:|",
    ]

    for label, d in [
        (f"**gemini-bloom ({vk_label})**", gem),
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
        "---",
        "",
        "## 2. `gemini-json`",
        "",
        "![JSON Comparison](json_comparison.svg)",
        "",
        f"Dataset: {gem.get('json', {}).get('n_docs', 10000):,} nested documents + 100k-int Typed Numeric Array.",
        "",
        "| Engine | `JSON.SET` QPS (P99) | `JSON.GET $.path` QPS (P99) | JSONPath Filter QPS (P99) | 10k Docs Mem Δ | 100k Int Array Mem Δ |",
        "|---|---:|---:|---:|---:|---:|",
    ]
    for label, d in [
        (f"**gemini-json ({vk_label})**", gem),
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
        "## 3. `gemini-search`",
        "",
        "### 3.1 Vector Search: `QPS @ Recall@10` & Filtered HNSW",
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
        ("**gemini-search (RaBitQ)**", gem.get("vector", {}).get("hnsw_rabitq")),
        ("**gemini-search (RaBitQ+FP16)**", gem.get("vector", {}).get("hnsw_rabitq_rerank")),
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
        "### 3.2 Full-Text BM25, `FT.HYBRID` & `FT.AGGREGATE`",
        "",
        "> Note: `valkey-search 1.0.3` (in `valkey/valkey-bundle:9.0`) currently supports `VECTOR`, `TAG`, and `NUMERIC` fields only (`TEXT`, `FT.HYBRID`, and `FT.AGGREGATE` are not yet supported).",
        "",
        "| Engine | Index Throughput | `used_memory` Δ | BM25 Single QPS (P99) | BM25 + TAG QPS (P99) | `FT.AGGREGATE` QPS (P99) | `FT.HYBRID` RRF QPS (P99) |",
        "|---|---:|---:|---:|---:|---:|---:|",
    ]
    for label, d in [(f"**gemini-search ({vk_label})**", gem), ("Redis Stack", rs)]:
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
        "### 3.3 3-Node Cluster Scaling (6 Concurrent Workers)",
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
                    f"| **gemini-search ({vk_label})** | {wname} "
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

    if bm and bm.get("throughput"):
        tp = bm["throughput"]
        mk = bm.get("memory_kb", {})
        md += [
            "",
            "---",
            "",
            "## 4. `gemini-bitmap` (vs Redis Native Bitmap)",
            "",
            "![Bitmap Comparison](bitmap_comparison.svg)",
            "",
            f"### Throughput on 1M-bit Dense Sets (Same {vk_label} + `jemalloc` Container)",
            "",
            "| Operation | **`gemini-bitmap` (`RB.*`)** QPS (P99) | **Valkey Native** QPS (P99) | Speedup |",
            "|---|---:|---:|---:|",
        ]
        for label, key in [
            ("Point Write (`RB.ADD` vs `SETBIT`)", "point_write"),
            ("Point Read (`RB.GET` vs `GETBIT`)", "point_read"),
            ("Cardinality (`RB.CARD` vs `BITCOUNT`)", "cardinality"),
            ("Intersection Count (`RB.OPCARD AND` vs `BITOP AND` + `BITCOUNT`)", "and_card"),
            ("Materialized AND (`RB.OP AND` vs `BITOP AND`)", "and_store"),
        ]:
            if key in tp:
                rq = tp[key]["roaring"]
                nq = tp[key]["native"]
                sp = rq["qps"] / nq["qps"] if nq["qps"] > 0 else 0.0
                md.append(
                    f"| {label} | **{rq['qps']:,.1f}** ({rq['p99_ms']:.3f} ms) "
                    f"| {nq['qps']:,.1f} ({nq['p99_ms']:.3f} ms) | **{sp:.2f}×** |"
                )
        md += [
            "",
            "### Memory Footprint (`MEMORY USAGE`)",
            "",
            "| Dataset | **`gemini-bitmap`** | **Redis Native Bitmap** | Savings |",
            "|---|---:|---:|---:|",
        ]
        for label, key in [
            ("Dense 1M bits (500k set in `[0, 1M)`)", "dense_1m"),
            ("Sparse 10k bits in 100M ID space", "sparse_10k_in_100m"),
            ("Contiguous Range 10M bits (`[0, 10M)`)", "range_10m"),
            ("64-bit Snowflake IDs (10k bits up to `2^62 + 10^12`)", "snowflake_64bit_10k"),
        ]:
            if key in mk:
                rk = mk[key]["roaring"]
                nk = mk[key]["native"]
                if nk is None:
                    md.append(f"| {label} | **{fmt_kb(rk)}** | Unsupported (`> 2^32` error) | **Native 64-bit** |")
                else:
                    ratio = nk / rk if rk > 0 else 0.0
                    sav = f"**{ratio:.0f}× smaller**" if ratio >= 2.0 else f"{ratio:.2f}× (parity)"
                    md.append(f"| {label} | **{fmt_kb(rk)}** | {fmt_kb(nk)} | {sav} |")

    if ts and ts.get("gemini"):
        tg = ts["gemini"]
        tr = ts.get("redis_stack", {})
        md += [
            "",
            "---",
            "",
            "## 5. `gemini-timeseries` (vs `RedisTimeSeries`)",
            "",
            "![TimeSeries Comparison](timeseries_comparison.svg)",
            "",
            "### Throughput & Latency (Gorilla Compressed, 100k-sample series + 50 labeled series)",
            "",
            f"| Operation | **`gemini-timeseries` ({vk_label})** QPS (P99) | **RedisTimeSeries (Redis Stack 7.2.0)** QPS (P99) | Speedup |",
            "|---|---:|---:|---:|",
        ]
        for label, key in [
            ("Single Write (`TS.ADD`)", "ts_add"),
            ("Latest Read (`TS.GET`)", "ts_get"),
            ("Batch Write (`TS.MADD` × 50 samples/call)", "ts_madd_50"),
            ("Range Scan (`TS.RANGE`, 1,000-sample window)", "ts_range_1k"),
            ("Full Aggregation (`TS.RANGE AGGREGATION avg`, 100k → 100 buckets)", "ts_agg_100k"),
            ("Multi-Series Label Query (`TS.MRANGE AGGREGATION avg`, 50 series)", "ts_mrange_50"),
        ]:
            gq = tg.get(key)
            rq = tr.get(key) if tr else None
            if gq:
                g_str = f"**{gq['qps']:,.1f}** ({gq['p99_ms']:.3f} ms)"
                if key == "ts_madd_50" and "samples_per_sec" in gq:
                    g_str += f" · {gq['samples_per_sec']/1000:.0f}k samples/s"
                if rq:
                    r_str = f"{rq['qps']:,.1f} ({rq['p99_ms']:.3f} ms)"
                    if key == "ts_madd_50" and "samples_per_sec" in rq:
                        r_str += f" · {rq['samples_per_sec']/1000:.0f}k samples/s"
                    sp = f"**{gq['qps'] / rq['qps']:.2f}×**" if rq["qps"] > 0 else "—"
                else:
                    r_str, sp = "—", "—"
                md.append(f"| {label} | {g_str} | {r_str} | {sp} |")
        md += [
            "",
            "### Compression & Memory Footprint",
            "",
            f"| Metric | **`gemini-timeseries` ({vk_label})** | **RedisTimeSeries** | Diff |",
            "|---|---:|---:|---:|",
            f"| 100k-sample series (`MEMORY USAGE`) | **{tg.get('memory_100k_kb', 0.0):.1f} KB** | "
            + (f"{tr.get('memory_100k_kb', 0.0):.1f} KB | " if tr else "— | ")
            + (f"{(tg['memory_100k_kb'] - tr['memory_100k_kb']) / tr['memory_100k_kb'] * 100:+.1f}% |" if tr and tr.get("memory_100k_kb") else "— |"),
            f"| Compression density (`bytes / sample`) | **{tg.get('bytes_per_sample', 0.0):.2f} B/sample** | "
            + (f"{tr.get('bytes_per_sample', 0.0):.2f} B/sample | " if tr else "— | ")
            + (f"{tr['bytes_per_sample'] / tg['bytes_per_sample']:.2f}× |" if tr and tg.get("bytes_per_sample") else "— |"),
            f"| 50 labeled series × 1k samples (`used_memory` Δ) | **{tg.get('memory_50series_mb', 0.0):.2f} MB** | "
            + (f"{tr.get('memory_50series_mb', 0.0):.2f} MB | " if tr else "— | ")
            + (f"{(tg['memory_50series_mb'] - tr['memory_50series_mb']) / tr['memory_50series_mb'] * 100:+.1f}% |" if tr and tr.get("memory_50series_mb") else "— |"),
        ]

    # --- 6. gemini-graph ---
    md += [
        "",
        "---",
        "",
        "## 6. `gemini-graph` (vs Lua Set-BFS)",
        "",
    ]
    if gr and gr.get("subgraph_d2"):
        md += [
            "![Graph Comparison](graph_comparison.svg)",
            "",
            f"Dataset: {gr.get('n_nodes', 0):,} nodes, {gr.get('n_edges', 0):,} bi-temporal edges ({gr.get('superseded_edges', 0):,} superseded at T2).",
            (
                f"All {gr['verified_adjacency_sets']:,} outgoing neighbor sets matched after supersession. "
                f"Full, COMPACT and Lua returned identical node IDs and directed endpoint pairs for all "
                f"{gr['verified_traversals']:,} seed triples before timing. The returned metadata differs. "
                "COMPACT includes edge types and Lua returns endpoint pairs."
                if gr.get("verified_traversals") and gr.get("verified_adjacency_sets") == gr["n_nodes"]
                else "This historical dataset lacks traversal verification. Rerun the Graph suite before comparing throughput."
            ),
            "",
            f"| Operation | **`gemini-graph` ({vk_label})** QPS (P50 / P99) | **Lua Set-BFS Baseline** QPS (P99) | Speedup |",
            "|---|---:|---:|---:|",
        ]
        for lbl, key in [
            ("`G.NODE.SET`", "node_set"),
            ("`G.EDGE.ADD`", "edge_add"),
            ("`G.EDGE.SUPERSEDE`", "edge_supersede"),
            ("`G.NEIGHBORS` (`CURRENT`)", "neighbors_current"),
            ("`G.NEIGHBORS` (`AT <ts>`)", "neighbors_at_ts"),
            ("`G.SHORTESTPATH` (BFS)", "shortestpath_bfs"),
            ("`G.SHORTESTPATH` (`WEIGHTED`)", "shortestpath_weighted"),
            ("`G.PPR` (Unit, 3 seeds, 20 iters)", "ppr_unit"),
            ("`G.PPR` (`WEIGHTED_SEEDS`, 3 seeds)", "ppr_weighted"),
        ]:
            m = gr.get(key)
            if m:
                md.append(f"| {lbl} | **{m['qps']:,.1f}** ({m['p50_ms']:.3f} / {m['p99_ms']:.3f} ms) | — | — |")
        gs = gr["subgraph_d2"]["gemini"]
        gc = gr["subgraph_d2"].get("gemini_compact")
        ls = gr["subgraph_d2"]["lua"]
        sp = gs["qps"] / ls["qps"] if ls["qps"] > 0 else 0.0
        md.append(
            f"| `G.SUBGRAPH` Full (3 seeds, d=2, max {gr.get('subgraph_bound', 50)}n/100e) | **{gs['qps']:,.1f}** ({gs['p50_ms']:.3f} / {gs['p99_ms']:.3f} ms) "
            f"| {ls['qps']:,.1f} ({ls['p99_ms']:.3f} ms) | **{sp:.2f}×** |"
        )
        if gc:
            spc = gc["qps"] / ls["qps"] if ls["qps"] > 0 else 0.0
            md.append(
                f"| `G.SUBGRAPH COMPACT` (3 seeds, d=2, max {gr.get('subgraph_bound', 50)}n/100e) | **{gc['qps']:,.1f}** ({gc['p50_ms']:.3f} / {gc['p99_ms']:.3f} ms) "
                f"| {ls['qps']:,.1f} ({ls['p99_ms']:.3f} ms) | **{spc:.2f}×** |"
            )
        gm = gr.get("memory", {})
        if gm:
            md.append(
                f"\n- **Memory (`MEMORY USAGE` vs native Sets)**: `gemini-graph` single key = **{gm.get('gemini_graph_mb', 0):.3f} MB** "
                f"(includes bi-temporal intervals, dual IN/OUT adjacency & properties) vs Lua adjacency Sets = **{gm.get('lua_sets_mb', 0):.3f} MB**."
            )
    else:
        md.append("_Not run in this snapshot._")

    # --- 7. gemini-ratelimit ---
    md += [
        "",
        "---",
        "",
        "## 7. `gemini-ratelimit` (vs Production EVALSHA Lua)",
        "",
    ]
    if rl and rl.get("gcra_throttle"):
        md += [
            "![RateLimit Comparison](ratelimit_comparison.svg)",
            "",
            "| Workload | **`gemini-ratelimit` (`RL.*`)** QPS (P50 / P99) | **EVALSHA Lua Baseline** QPS (P99) | Speedup |",
            "|---|---:|---:|---:|",
        ]
        for lbl, key in [
            ("Single-Rule GCRA (`RL.THROTTLE` vs Lua GCRA)", "gcra_throttle"),
            ("3D AI Gateway (`RL.ACQUIRE` + `RL.SETTLE` vs 3-key Lua)", "composite_acquire_settle"),
        ]:
            gm = rl[key]["gemini"]
            lm = rl[key]["lua"]
            sp = gm["qps"] / lm["qps"] if lm["qps"] > 0 else 0.0
            md.append(
                f"| {lbl} | **{gm['qps']:,.1f}** ({gm['p50_ms']:.3f} / {gm['p99_ms']:.3f} ms) "
                f"| {lm['qps']:,.1f} ({lm['p99_ms']:.3f} ms) | **{sp:.2f}×** |"
            )
        pk = rl.get("rl_peek")
        if pk:
            md.append(f"| Read-only Simulation (`RL.PEEK`) | **{pk['qps']:,.1f}** ({pk['p50_ms']:.3f} / {pk['p99_ms']:.3f} ms) | — | — |")

        mt = rl.get("memory_tenants", {})
        if mt:
            sav = mt["lua_mb"] / mt["gemini_mb"] if mt.get("gemini_mb", 0) > 0 else 0.0
            md.append(
                f"\n- **Multi-Tenant Memory ({mt.get('n_tenants', 0):,} tenants × 3 rules + 2 leases)**: "
                f"`gemini-ratelimit` = **{mt['gemini_mb']:.3f} MB** vs 3-key Lua = **{mt['lua_mb']:.3f} MB** (**{sav:.2f}× smaller**)."
            )

        ls_rows = rl.get("lease_scaling", [])
        if ls_rows:
            md += [
                "",
                "### Active Concurrency Lease Scaling Probe (Single Key)",
                "",
                "| Active Leases | `RL.ACQUIRE` Allow QPS (P99) | `RL.ACQUIRE` Reject-Conc QPS (P99) | `RL.INFO` QPS (P99) | `MEMORY USAGE` |",
                "|---:|---:|---:|---:|---:|",
            ]
            for row in ls_rows:
                aa, ar, ri = row["acquire_allow"], row["acquire_reject_conc"], row["rl_info"]
                md.append(
                    f"| {row['active_leases']:,} | {aa['qps']:,.1f} ({aa['p99_ms']:.3f} ms) "
                    f"| {ar['qps']:,.1f} ({ar['p99_ms']:.3f} ms) "
                    f"| {ri['qps']:,.1f} ({ri['p99_ms']:.3f} ms) | {row['memory_kb']:.1f} KB |"
                )

    # --- 8. gemini-queue ---
    md += [
        "",
        "---",
        "",
        "## 8. `gemini-queue` (vs BullMQ-Style Multi-Key Lua)",
        "",
    ]
    if qu and qu.get("lifecycle_1"):
        md += [
            "![Queue Comparison](queue_comparison.svg)",
            "",
            "| Workload | **`gemini-queue` (`Q.*`)** Throughput (P50 / P99) | **BullMQ-Style Lua** Throughput (P99) | Speedup |",
            "|---|---:|---:|---:|",
        ]
        gl, ll = qu["lifecycle_1"]["gemini"], qu["lifecycle_1"]["lua"]
        md.append(
            f"| 1-Job Lifecycle (`ENQUEUE`→`DEQUEUE`→`ACK`) | **{gl['qps']:,.1f} cycles/s** ({gl['p50_ms']:.3f} / {gl['p99_ms']:.3f} ms) "
            f"| {ll['qps']:,.1f} cycles/s ({ll['p99_ms']:.3f} ms) | **{gl['qps']/ll['qps']:.2f}×** |"
        )
        gb, lb = qu["batch_dequeue_16"]["gemini"], qu["batch_dequeue_16"]["lua"]
        md.append(
            f"| Batch Dequeue (`COUNT 16`) | **{gb['jobs_per_sec']:,.0f} jobs/s** ({gb['p50_ms']:.3f} / {gb['p99_ms']:.3f} ms) "
            f"| {lb['jobs_per_sec']:,.0f} jobs/s ({lb['p99_ms']:.3f} ms) | **{gb['jobs_per_sec']/lb['jobs_per_sec']:.2f}×** |"
        )
        gd, ld = qu["dag_5node"]["gemini"], qu["dag_5node"]["lua"]
        md.append(
            f"| 5-Node AI Agent DAG (`plan→[t1,t2,t3]→sum`) | **{gd['jobs_per_sec']:,.0f} jobs/s** ({gd['qps']:,.1f} DAGs/s, P99 {gd['p99_ms']:.3f} ms) "
            f"| {ld['jobs_per_sec']:,.0f} jobs/s ({ld['qps']:,.1f} DAGs/s, P99 {ld['p99_ms']:.3f} ms) | **{gd['qps']/ld['qps']:.2f}×** |"
        )
        db = qu.get("delayed_burst")
        if db:
            md.append(
                f"\n- **Delayed Burst Promotion (`Q.TICK LIMIT 256`)**: promoted **{db['jobs_promoted']:,}** simultaneous jobs in "
                f"**{db['elapsed_s']:.4f} s** (**{db['promoted_per_sec']:,.0f} jobs/s**, tick P50={db['tick_p50_ms']:.3f} ms, P99={db['tick_p99_ms']:.3f} ms)."
            )
        ds = qu.get("depth_scaling", [])
        if ds:
            md += [
                "",
                "### Backlog Depth Scaling & Memory Footprint",
                "",
                "| Depth | `Q.ENQUEUE` QPS (P99) | `Q.DEQUEUE` QPS (P99) | `Q.INFO` QPS (P99) | `gemini-queue` Mem | BullMQ-Style Lua Mem |",
                "|---:|---:|---:|---:|---:|---:|",
            ]
            for row in ds:
                e, d, inf = row["q_enqueue"], row["q_dequeue"], row["q_info"]
                md.append(
                    f"| {row['depth']:,} | {e['qps']:,.1f} ({e['p99_ms']:.3f} ms) "
                    f"| {d['qps']:,.1f} ({d['p99_ms']:.3f} ms) "
                    f"| {inf['qps']:,.1f} ({inf['p99_ms']:.3f} ms) "
                    f"| **{row['gemini_mem_mb']:.3f} MB** | {row['lua_mem_mb']:.3f} MB |"
                )

    # --- 9. gemini-crdt & Rust crdt-syncer ---
    md += [
        "",
        "---",
        "",
        "## 9. `gemini-crdt` & Rust `crdt-syncer`",
        "",
    ]
    if cr and cr.get("single_node"):
        sn = cr["single_node"]
        md += [
            "### Single-Node CRDT Ops vs Valkey Native & Delta Protocol",
            "",
            "| Operation | **`gemini-crdt` (`CRDT.*`)** QPS (P50 / P99) | **Valkey Native** QPS (P99) | Overhead / Ratio |",
            "|---|---:|---:|---:|",
        ]
        for lbl, key in [
            ("Counter (`CRDT.COUNTER.INCRBY` vs `INCRBY`)", "counter_incr"),
            ("Set Add (`CRDT.SET.ADD` vs `SADD`)", "set_add"),
            ("Map Set (`CRDT.MAP.SET` vs `HSET`)", "map_set"),
        ]:
            cm, nm = sn[key]["crdt"], sn[key]["native"]
            ratio = cm["qps"] / nm["qps"] if nm["qps"] > 0 else 0.0
            md.append(
                f"| {lbl} | **{cm['qps']:,.1f}** ({cm['p50_ms']:.3f} / {cm['p99_ms']:.3f} ms) "
                f"| {nm['qps']:,.1f} ({nm['p99_ms']:.3f} ms) | {ratio:.2f}× |"
            )
        d100 = sn["delta_100"]
        mf = sn["merge_fresh_1"]
        md.append(f"| `CRDT.DELTA` (100 missing events, {d100['delta_bytes']} B) | **{d100['qps']:,.1f}** ({d100['p50_ms']:.3f} / {d100['p99_ms']:.3f} ms) | — | — |")
        md.append(f"| `CRDT.MERGE` (fresh 1-event delta) | **{mf['qps']:,.1f}** ({mf['p50_ms']:.3f} / {mf['p99_ms']:.3f} ms) | — | — |")

        tg = cr.get("tombstone_gc")
        if tg:
            md += [
                "",
                f"### Tombstone Accumulation & `CRDT.GC` Impact ({tg['tombstones']:,} tombstones / {tg['total_added']:,} added)",
                "",
                f"- `CRDT.GC FLOOR` took **{tg['gc_ms']:.3f} ms**: `MEMORY USAGE` **{tg['mem_before_kb']:.1f} KB → {tg['mem_after_kb']:.1f} KB** "
                f"(-{(1 - tg['mem_after_kb']/max(tg['mem_before_kb'], 0.01))*100:.1f}%), "
                f"`CRDT.DELTA` payload **{tg['delta_bytes_before']:,} B → {tg['delta_bytes_after']:,} B**, "
                f"`CRDT.DELTA` QPS **{tg['delta_before']['qps']:,.1f} → {tg['delta_after']['qps']:,.1f}** "
                f"(P99 {tg['delta_before']['p99_ms']:.3f} → {tg['delta_after']['p99_ms']:.3f} ms).",
            ]

        sy = cr.get("syncer", {})
        if sy:
            md += [
                "",
                "### Cross-DC Sync Throughput: Rust `gemini-crdt-syncer` vs Python Reference",
                "",
                "![CRDT Syncer Comparison](crdt_syncer_comparison.svg)",
                "",
                "| Syncer & Transport | Keys Synced | Elapsed | Throughput | Speedup vs Python |",
                "|---|---:|---:|---:|---:|",
            ]
            py_dir_rate = sy.get("py_direct", {}).get("keys_per_sec", 0.0)
            py_http_rate = sy.get("py_http", {}).get("keys_per_sec", 0.0)
            for k in ("py_direct", "rs_direct", "py_http", "rs_http"):
                if k in sy:
                    e = sy[k]
                    base = py_http_rate if k.endswith("_http") else py_dir_rate
                    sp = f"**{e['keys_per_sec'] / base:.2f}×**" if (k.startswith("rs_") and base > 0) else "1.00× (baseline)"
                    md.append(f"| {e['label']} | {e['keys']:,} | {e['elapsed_s']:.3f} s | **{e['keys_per_sec']:,.1f} keys/s** | {sp} |")
            ck = sy.get("rs_checkpoint_resume")
            if ck:
                md.append(
                    f"\n- **Rust `redb` Checkpoint Incremental Resume** ({ck['total_keys']:,} total keys, {ck['mutated_keys']} mutated): "
                    f"cold sync **{ck['cold_sync_s']:.3f} s** → incremental restart resume **{ck['incremental_resume_s']:.3f} s**, "
                    f"`full_deltas_served` on resume = **{ck['full_deltas_on_resume']}**."
                )

    # --- 10. Automatic Hotspot Watchlist ---
    md += [
        "",
        "---",
        "",
        "## 10. Measured Performance Hotspots & Watchlist",
        "",
    ]
    hotspots: list[str] = []
    if rl and rl.get("lease_scaling") and len(rl["lease_scaling"]) >= 2:
        first, last = rl["lease_scaling"][0], rl["lease_scaling"][-1]
        rej_ratio = last["acquire_reject_conc"]["p99_ms"] / max(first["acquire_reject_conc"]["p99_ms"], 0.001)
        info_ratio = last["rl_info"]["p99_ms"] / max(first["rl_info"]["p99_ms"], 0.001)
        hotspots.append(
            f"- **`gemini-ratelimit` lease scaling ({first['active_leases']} → {last['active_leases']} active leases)**: "
            f"`RL.ACQUIRE` reject-conc P99 `{first['acquire_reject_conc']['p99_ms']:.3f} ms → {last['acquire_reject_conc']['p99_ms']:.3f} ms` ({rej_ratio:.2f}×), "
            f"`RL.INFO` P99 `{first['rl_info']['p99_ms']:.3f} ms → {last['rl_info']['p99_ms']:.3f} ms` ({info_ratio:.2f}×)."
        )
    if qu and qu.get("depth_scaling") and len(qu["depth_scaling"]) >= 2:
        first, last = qu["depth_scaling"][0], qu["depth_scaling"][-1]
        enq_r = last["q_enqueue"]["p99_ms"] / max(first["q_enqueue"]["p99_ms"], 0.001)
        deq_r = last["q_dequeue"]["p99_ms"] / max(first["q_dequeue"]["p99_ms"], 0.001)
        hotspots.append(
            f"- **`gemini-queue` backlog depth ({first['depth']:,} → {last['depth']:,} jobs)**: "
            f"`Q.ENQUEUE` P99 `{first['q_enqueue']['p99_ms']:.3f} → {last['q_enqueue']['p99_ms']:.3f} ms` ({enq_r:.2f}×), "
            f"`Q.DEQUEUE` P99 `{first['q_dequeue']['p99_ms']:.3f} → {last['q_dequeue']['p99_ms']:.3f} ms` ({deq_r:.2f}×); "
            f"memory at {last['depth']:,}: `{last['gemini_mem_mb']:.3f} MB` vs Lua `{last['lua_mem_mb']:.3f} MB`."
        )
    if cr and cr.get("tombstone_gc"):
        tg = cr["tombstone_gc"]
        hotspots.append(
            f"- **`gemini-crdt` tombstone amplification ({tg['tombstones']:,} tombstones)**: "
            f"before `CRDT.GC`, `CRDT.DELTA` P99 is `{tg['delta_before']['p99_ms']:.3f} ms` ({tg['delta_bytes_before']:,} B) "
            f"vs `{tg['delta_after']['p99_ms']:.3f} ms` ({tg['delta_bytes_after']:,} B) after GC."
        )
    if gr and gr.get("ppr_weighted"):
        hotspots.append(
            f"- **`gemini-graph` traversal latency**: `G.PPR` weighted P99 `{gr['ppr_weighted']['p99_ms']:.3f} ms` "
            f"vs unit-weight `{gr['ppr_unit']['p99_ms']:.3f} ms`; `G.SUBGRAPH d=2` P99 `{gr['subgraph_d2']['gemini']['p99_ms']:.3f} ms` "
            f"vs Lua Set-BFS `{gr['subgraph_d2']['lua']['p99_ms']:.3f} ms`."
        )
    if hotspots:
        md.extend(hotspots)
    else:
        md.append("_Run full suite to populate hotspot analysis._")

    (out_dir / "head_to_head_report.md").write_text("\n".join(md) + "\n")
    print(f"Generated SVG charts and report in {out_dir}")


if __name__ == "__main__":
    p = Path(sys.argv[1]) if len(sys.argv) > 1 else Path("doc/benchmarks/head_to_head_results.json")
    generate_all(p)
