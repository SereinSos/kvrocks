#!/usr/bin/env python3
"""Aggregate C2B2_* RocksDB benchmark runs under current-data/ into an offline interactive HTML report."""

from __future__ import annotations

import argparse
import csv
import glob
import json
import os
import re
from pathlib import Path

POINTS = [
    {"id": "P1", "k": 10, "item_len": 13, "label": "P1 (k=10,13B)"},
    {"id": "P2", "k": 100, "item_len": 13, "label": "P2 (k=100,13B)"},
    {"id": "P3", "k": 100, "item_len": 128, "label": "P3 (k=100,128B)"},
    {"id": "P4", "k": 500, "item_len": 13, "label": "P4 (k=500,13B)"},
    {"id": "P5", "k": 1000, "item_len": 13, "label": "P5 (k=1000,13B)"},
    {"id": "P6", "k": 1000, "item_len": 256, "label": "P6 (k=1000,256B)"},
]

CASE_META = {
    "M1": {"algo": "CC", "group": "p512_blob", "label": "M1 (P512+Blob)", "color": "#38bdf8", "default_ps": 512},
    "M3": {"algo": "CC", "group": "p512_idx", "label": "M3 (P512+SlotIdx)", "color": "#4ade80", "default_ps": 512},
    "M4": {"algo": "CC", "group": "p2048_blob", "label": "M4 (P2048+Blob)", "color": "#a78bfa", "default_ps": 2048},
    "M10": {"algo": "CC", "group": "p512_fix", "label": "M10 (P512+Fixed)", "color": "#facc15", "default_ps": 512},
    "M11": {"algo": "CC", "group": "p2048_fix", "label": "M11 (P2048+Fixed)", "color": "#f472b6", "default_ps": 2048},
    "H1": {"algo": "HK", "group": "p512_blob", "label": "H1 (P512+Blob)", "color": "#38bdf8", "default_ps": 512},
    "H3": {"algo": "HK", "group": "p512_idx", "label": "H3 (P512+SlotIdx)", "color": "#4ade80", "default_ps": 512},
    "H10": {"algo": "HK", "group": "p512_fix", "label": "H10 (P512+Fixed)", "color": "#facc15", "default_ps": 512},
    "H4": {"algo": "HK", "group": "p2048_blob", "label": "H4 (P2048+Blob)", "color": "#a78bfa", "default_ps": 2048},
    "H11": {"algo": "HK", "group": "p2048_fix", "label": "H11 (P2048+Fixed)", "color": "#f472b6", "default_ps": 2048},
}

# Match run dir: <TS>_C2B2_<point>_<wh|rh>[_<extra>]_<scale_tag>...
DIR_RE = re.compile(
    r"^(?P<ts>\d{8}_\d{6})_(?P<exp>C2B2_(?P<pt>P\d+)_(?P<wl>wh|rh)(?:_(?P<extra>p\d+|enc[A-Za-z0-9-]+_ml\d+|m3check))?)_"
)


def parse_float(val: str | None) -> float | None:
    if val is None or val == "" or val == "NA":
        return None
    try:
        return float(val)
    except ValueError:
        return None


def parse_int(val: str | None) -> int | None:
    if val is None or val == "" or val == "NA":
        return None
    try:
        return int(val)
    except ValueError:
        return None


def discover_runs(data_dir: Path) -> list[dict]:
    """Pick the latest run directory for each C2B2 exp tag and load its merged CSV."""
    latest_by_exp: dict[str, tuple[str, Path, re.Match]] = {}
    for entry in sorted(data_dir.iterdir()):
        if not entry.is_dir():
            continue
        m = DIR_RE.match(entry.name)
        if not m:
            continue
        exp = m.group("exp")
        ts = m.group("ts")
        if exp not in latest_by_exp or ts > latest_by_exp[exp][0]:
            latest_by_exp[exp] = (ts, entry, m)

    rows: list[dict] = []
    for exp, (ts, run_dir, m) in sorted(latest_by_exp.items()):
        pt = m.group("pt")
        wl = "write-heavy" if m.group("wl") == "wh" else "read-heavy"
        extra = m.group("extra") or "main"

        # Find merged CSV (exclude per-case results_M1_... / results_H1_...)
        csv_candidates = [
            p for p in sorted(glob.glob(str(run_dir / "results_*.csv")))
            if not re.search(r"/results_[MH]\d+_", p)
        ]
        if not csv_candidates:
            continue
        csv_path = Path(csv_candidates[0])

        page_override = 0
        if extra.startswith("p") and extra[1:].isdigit():
            page_override = int(extra[1:])

        enc_tag = "12b4_ml0"
        if extra.startswith("enc"):
            enc_tag = extra[3:]

        with open(csv_path, "r", encoding="utf-8", newline="") as fp:
            for rec in csv.DictReader(fp):
                cid = rec["case_id"]
                meta = CASE_META.get(cid, {"algo": rec["algo"], "group": "other", "label": cid, "color": "#94a3b8", "default_ps": 512})
                ps = page_override if page_override > 0 else meta["default_ps"]
                rows.append(
                    {
                        "exp": exp,
                        "ts": ts,
                        "run_dir": run_dir.name,
                        "point": pt,
                        "workload": wl,
                        "extra": extra,
                        "enc_tag": enc_tag,
                        "page_size": ps,
                        "case_id": cid,
                        "algo": rec["algo"],
                        "budget": parse_int(rec.get("budget_bytes")),
                        "k": parse_int(rec.get("k")),
                        "gets": parse_int(rec.get("gets")),
                        "mget_keys": parse_int(rec.get("mget_keys")),
                        "puts": parse_int(rec.get("puts")),
                        "deletes": parse_int(rec.get("deletes")),
                        "write_bytes": parse_int(rec.get("write_bytes")),
                        "p50_us": parse_float(rec.get("p50_us")),
                        "p99_us": parse_float(rec.get("p99_us")),
                        "compaction_write_bytes": parse_int(rec.get("compaction_write_bytes")),
                        "wal_bytes": parse_int(rec.get("wal_bytes")),
                        "flush_bytes": parse_int(rec.get("flush_bytes")),
                        "write_amp": parse_float(rec.get("write_amp")),
                        "space_amp_after_flush": parse_float(rec.get("space_amp_after_flush")),
                        "space_amp_after_compact": parse_float(rec.get("space_amp_after_compact")),
                        "peak_sst_bytes": parse_int(rec.get("peak_sst_bytes")),
                        "sst_bytes_after_compact": parse_int(rec.get("sst_bytes_after_compact")),
                        "recall": parse_float(rec.get("recall")),
                        "are": parse_float(rec.get("are")),
                        "bucket_page_util": parse_float(rec.get("bucket_page_util")),
                        "bucket_payload_ratio": parse_float(rec.get("bucket_payload_ratio")),
                        "notes": rec.get("notes", ""),
                    }
                )
    return rows


HTML_TEMPLATE = """<!DOCTYPE html>
<html lang="zh-CN">
<head>
<meta charset="UTF-8" />
<meta name="viewport" content="width=device-width, initial-scale=1.0" />
<title>Track B2 (C2B2) Single-Instance RocksDB Inflection Report</title>
<style>
  :root {
    --bg: #0f172a;
    --card: #1e293b;
    --card-alt: #172033;
    --border: #334155;
    --text: #e2e8f0;
    --muted: #94a3b8;
    --ok: #4ade80;
    --ok-soft: rgba(74, 222, 128, 0.16);
    --warn: #facc15;
    --bad: #f87171;
    --accent: #38bdf8;
  }
  * { box-sizing: border-box; }
  body {
    margin: 0;
    padding: 24px;
    background: var(--bg);
    color: var(--text);
    font-family: -apple-system, BlinkMacSystemFont, "Segoe UI", Roboto, "PingFang SC", "Microsoft YaHei", sans-serif;
    line-height: 1.55;
  }
  .container { max-width: 1460px; margin: 0 auto; }
  header {
    display: flex;
    flex-wrap: wrap;
    justify-content: space-between;
    align-items: flex-start;
    gap: 16px;
    border-bottom: 1px solid var(--border);
    padding-bottom: 16px;
    margin-bottom: 20px;
  }
  h1 { margin: 0 0 6px; font-size: 22px; font-weight: 600; }
  .meta { color: var(--muted); font-size: 13px; display: flex; flex-wrap: wrap; gap: 14px; }
  .pill {
    padding: 6px 14px;
    border-radius: 999px;
    font-size: 13px;
    font-weight: 600;
    background: var(--ok-soft);
    color: var(--ok);
    border: 1px solid rgba(74, 222, 128, 0.4);
  }
  .toolbar {
    display: flex;
    flex-wrap: wrap;
    justify-content: space-between;
    align-items: center;
    gap: 12px;
    background: var(--card);
    border: 1px solid var(--border);
    border-radius: 10px;
    padding: 12px 16px;
    margin-bottom: 18px;
  }
  .btn-group { display: flex; flex-wrap: wrap; gap: 8px; align-items: center; }
  .toggle-btn {
    padding: 5px 11px;
    border-radius: 999px;
    border: 1px solid var(--border);
    background: var(--card-alt);
    color: var(--text);
    font-size: 12px;
    cursor: pointer;
  }
  .toggle-btn.active { border-color: var(--accent); color: var(--accent); background: rgba(56, 189, 248, 0.14); }
  .grid-2 {
    display: grid;
    grid-template-columns: repeat(2, minmax(0, 1fr));
    gap: 18px;
    margin-bottom: 20px;
  }
  @media (max-width: 1080px) { .grid-2 { grid-template-columns: 1fr; } }
  .card {
    background: var(--card);
    border: 1px solid var(--border);
    border-radius: 10px;
    padding: 16px 18px;
    margin-bottom: 20px;
  }
  .grid-2 .card { margin-bottom: 0; }
  .card h2 { margin: 0 0 4px; font-size: 15px; font-weight: 600; }
  .card .desc { color: var(--muted); font-size: 12.5px; margin-bottom: 12px; }
  svg { width: 100%; height: auto; display: block; }
  .tooltip {
    position: fixed;
    pointer-events: none;
    z-index: 999;
    background: #020617;
    color: #f8fafc;
    border: 1px solid #475569;
    border-radius: 8px;
    padding: 10px 12px;
    font-size: 12px;
    line-height: 1.5;
    box-shadow: 0 10px 28px rgba(0, 0, 0, 0.5);
    display: none;
    white-space: pre;
    font-variant-numeric: tabular-nums;
  }
  .table-wrap { overflow-x: auto; }
  table { width: 100%; border-collapse: collapse; font-size: 12.5px; font-variant-numeric: tabular-nums; }
  th, td { padding: 8px 10px; border-bottom: 1px solid var(--border); text-align: right; white-space: nowrap; }
  th { background: var(--card-alt); color: var(--muted); font-weight: 600; }
  th:first-child, td:first-child { text-align: left; }
  tr:hover td { background: rgba(148, 163, 184, 0.06); }
  .swatch { display: inline-block; width: 10px; height: 10px; border-radius: 2px; margin-right: 6px; vertical-align: middle; }
  .filters { display: flex; flex-wrap: wrap; gap: 10px; margin-bottom: 12px; align-items: center; font-size: 12.5px; }
  select {
    background: var(--card-alt);
    color: var(--text);
    border: 1px solid var(--border);
    border-radius: 6px;
    padding: 5px 8px;
    font-size: 12.5px;
  }
  code {
    background: #0b1220;
    border: 1px solid var(--border);
    padding: 1px 5px;
    border-radius: 4px;
    font-family: ui-monospace, SFMono-Regular, Menlo, Consolas, monospace;
    font-size: 12px;
    color: #cbd5e1;
  }
  .empty-note { color: var(--muted); font-size: 13px; padding: 14px 0; }
</style>
</head>
<body>
<div class="container">
  <header>
    <div>
      <h1>Track B2 (C2B2) Single-Instance RocksDB Inflection Report: Bar + Line</h1>
      <div class="meta">
        <span>Scanned dir: <code>__DATA_DIR__</code> (<strong id="row-count">0</strong> RocksDB records)</span>
        <span>Note: single-instance mode focuses on <code>write_amp</code>, <code>space_amp</code>, and <code>P50 / P99</code></span>
      </div>
    </div>
    <div class="pill">Embedded RocksDB · --full-compact=1</div>
  </header>

  <section class="toolbar">
    <div class="btn-group">
      <span style="font-size:12.5px;color:var(--muted)">Left-axis bar metric:</span>
      <button class="toggle-btn active" data-bar="write_amp">write_amp</button>
      <button class="toggle-btn" data-bar="space_amp_after_flush">space_amp_flush</button>
      <button class="toggle-btn" data-bar="space_amp_after_compact">space_amp_compact</button>
    </div>
    <div class="btn-group">
      <span style="font-size:12.5px;color:var(--muted)">Right-axis line metric:</span>
      <button class="toggle-btn active" data-line="p99_us">P99 (us)</button>
      <button class="toggle-btn" data-line="p50_us">P50 (us)</button>
    </div>
  </section>

  <section class="grid-2" id="main-charts"></section>

  <section class="card">
    <h2>1. Page Size Comparison (<code>512 B</code> / <code>1024 B</code> / <code>2048 B</code>, <code>write-heavy</code>)</h2>
    <div class="desc">Compares <code>M1/M10/H1/H10</code> across <code>512 B</code>, <code>1024 B</code>, and <code>2048 B</code> pages on write_amp, space_amp, page_util, and latency.</div>
    <div class="table-wrap" id="page-table-wrap"></div>
  </section>

  <section class="card">
    <h2>2. CC Encoding Latency Comparison (<code>12b4, ml=0</code> vs <code>16b-narrow, ml=1</code>)</h2>
    <div class="desc">Quantifies <code>P50/P99</code> latency and write_amp overhead of enabling <code>cc-maxloop=1</code> on real RocksDB.</div>
    <div class="table-wrap" id="enc-table-wrap"></div>
  </section>

  <section class="card">
    <h2>3. Full RocksDB Benchmark Details</h2>
    <div class="filters">
      <label>Group:
        <select id="f-extra"><option value="all">All</option></select>
      </label>
      <label>Algo:
        <select id="f-algo"><option value="all">All</option><option value="CC">CC</option><option value="HK">HK</option></select>
      </label>
      <label>Workload:
        <select id="f-wl"><option value="all">All</option><option value="write-heavy">write-heavy</option><option value="read-heavy">read-heavy</option></select>
      </label>
      <label>Point:
        <select id="f-pt"><option value="all">All</option></select>
      </label>
    </div>
    <div class="table-wrap">
      <table>
        <thead>
          <tr>
            <th>Case</th>
            <th>Point</th>
            <th>Workload</th>
            <th>Group / Page Size</th>
            <th>write_amp</th>
            <th>P50 (us)</th>
            <th>P99 (us)</th>
            <th>space_amp (flush)</th>
            <th>space_amp (compact)</th>
            <th>WAL (MiB)</th>
            <th>Compact (MiB)</th>
            <th>page_util</th>
          </tr>
        </thead>
        <tbody id="detail-tbody"></tbody>
      </table>
    </div>
  </section>
</div>

<div class="tooltip" id="tooltip"></div>

<script>
const ROWS = __DATA_JSON__;
const POINTS = __POINTS_JSON__;
const CASE_META = __CASE_META_JSON__;

let barMetric = "write_amp";
let lineMetric = "p99_us";

const fmtNum = (v, d = 2) => (v === null || v === undefined ? "NA" : v.toFixed(d));
const fmtMiB = (b) => (b === null || b === undefined ? "NA" : (b / (1024 * 1024)).toFixed(1));
const fmtPct = (v) => (v === null || v === undefined ? "NA" : `${(v * 100).toFixed(1)}%`);

document.getElementById("row-count").textContent = String(ROWS.length);

const tooltip = document.getElementById("tooltip");
function showTip(evt, text) {
  tooltip.textContent = text;
  tooltip.style.display = "block";
  const pad = 14;
  let x = evt.clientX + pad;
  let y = evt.clientY + pad;
  const rect = tooltip.getBoundingClientRect();
  if (x + rect.width > window.innerWidth - 10) x = evt.clientX - rect.width - pad;
  if (y + rect.height > window.innerHeight - 10) y = evt.clientY - rect.height - pad;
  tooltip.style.left = `${x}px`;
  tooltip.style.top = `${y}px`;
}
function hideTip() { tooltip.style.display = "none"; }

function buildPanelSvg(algo, wl) {
  const cases = algo === "CC" ? ["M1", "M10", "M3", "M4", "M11"] : ["H1", "H3", "H10"];
  const panelRows = ROWS.filter((r) => r.algo === algo && r.workload === wl && (r.extra === "main" || r.extra === "m3check") && cases.includes(r.case_id));
  if (!panelRows.length) {
    return `<div class="empty-note">No ${algo} · ${wl} data yet</div>`;
  }
  const byPtCase = new Map(panelRows.map((r) => [`${r.point}_${r.case_id}`, r]));
  const presentCases = cases.filter((c) => panelRows.some((r) => r.case_id === c));

  const W = 660, H = 310;
  const ml = 54, mr = 58, mt = 20, mb = 44;
  const pw = W - ml - mr;
  const ph = H - mt - mb;

  const barVals = panelRows.map((r) => r[barMetric]).filter((v) => v !== null && v !== undefined);
  const lineVals = panelRows.map((r) => r[lineMetric]).filter((v) => v !== null && v !== undefined);
  const maxBar = Math.max(1, ...barVals) * 1.15;
  const maxLine = Math.max(10, ...lineVals) * 1.15;

  const yBar = (v) => mt + ph * (1 - v / maxBar);
  const yLine = (v) => mt + ph * (1 - v / maxLine);

  let svg = `<svg viewBox="0 0 ${W} ${H}" xmlns="http://www.w3.org/2000/svg">`;
  for (let i = 0; i <= 4; i++) {
    const y = mt + ph * (1 - i / 4);
    svg += `<line x1="${ml}" y1="${y}" x2="${W - mr}" y2="${y}" stroke="#334155" stroke-width="1" opacity="0.55" />`;
    svg += `<text x="${ml - 8}" y="${y + 4}" text-anchor="end" fill="#94a3b8" font-size="10.5">${((maxBar * i) / 4).toFixed(1)}</text>`;
    svg += `<text x="${W - mr + 8}" y="${y + 4}" text-anchor="start" fill="#94a3b8" font-size="10.5">${Math.round((maxLine * i) / 4)}</text>`;
  }
  svg += `<text x="14" y="${mt + ph / 2}" text-anchor="middle" fill="#cbd5e1" font-size="11" transform="rotate(-90 14 ${mt + ph / 2})">${barMetric} (bar)</text>`;
  svg += `<text x="${W - 10}" y="${mt + ph / 2}" text-anchor="middle" fill="#cbd5e1" font-size="11" transform="rotate(90 ${W - 10} ${mt + ph / 2})">${lineMetric} (line)</text>`;

  const groupW = pw / POINTS.length;
  const barW = Math.min(14, (groupW - 14) / Math.max(presentCases.length, 1) - 2);
  const totalBarsW = presentCases.length * barW + Math.max(0, presentCases.length - 1) * 2;

  POINTS.forEach((pt, pi) => {
    const cx = ml + pi * groupW + groupW / 2;
    svg += `<text x="${cx}" y="${H - 22}" text-anchor="middle" fill="#cbd5e1" font-size="11">${pt.id}</text>`;
    svg += `<text x="${cx}" y="${H - 8}" text-anchor="middle" fill="#64748b" font-size="9.5">k=${pt.k},${pt.item_len}B</text>`;
    const startX = cx - totalBarsW / 2;
    presentCases.forEach((cid, ci) => {
      const r = byPtCase.get(`${pt.id}_${cid}`);
      if (!r || r[barMetric] === null) return;
      const meta = CASE_META[cid] || { color: "#94a3b8", label: cid };
      const bx = startX + ci * (barW + 2);
      const by = yBar(r[barMetric]);
      const bh = Math.max(1, mt + ph - by);
      const tip = `${meta.label} | ${pt.label} | ${wl}\\nwrite_amp: ${fmtNum(r.write_amp)} | space_amp(flush/compact): ${fmtNum(r.space_amp_after_flush)} / ${fmtNum(r.space_amp_after_compact)}\\nP50: ${fmtNum(r.p50_us, 1)} us | P99: ${fmtNum(r.p99_us, 1)} us\\nWAL: ${fmtMiB(r.wal_bytes)} MiB | Compact: ${fmtMiB(r.compaction_write_bytes)} MiB`;
      svg += `<rect x="${bx}" y="${by}" width="${barW}" height="${bh}" rx="1.5" fill="${meta.color}" fill-opacity="0.34" stroke="${meta.color}" stroke-width="1" data-tip="${tip}" class="hover-target" />`;
    });
  });

  presentCases.forEach((cid, ci) => {
    const meta = CASE_META[cid] || { color: "#94a3b8", label: cid };
    const isDashed = meta.default_ps === 2048;
    const pts = [];
    POINTS.forEach((pt, pi) => {
      const r = byPtCase.get(`${pt.id}_${cid}`);
      if (!r || r[lineMetric] === null) return;
      const groupCx = ml + pi * groupW + groupW / 2;
      const startX = groupCx - totalBarsW / 2;
      const cx = startX + ci * (barW + 2) + barW / 2;
      const cy = yLine(r[lineMetric]);
      pts.push({ cx, cy, r, pt });
    });
    if (pts.length > 1) {
      const d = pts.map((p, i) => `${i === 0 ? "M" : "L"}${p.cx.toFixed(1)},${p.cy.toFixed(1)}`).join(" ");
      svg += `<path d="${d}" fill="none" stroke="${meta.color}" stroke-width="2" ${isDashed ? 'stroke-dasharray="5,4"' : ""} stroke-linejoin="round" />`;
    }
    pts.forEach((p) => {
      const tip = `${meta.label} | ${p.pt.label} | ${wl}\\n${lineMetric}: ${fmtNum(p.r[lineMetric], 1)} us | write_amp: ${fmtNum(p.r.write_amp)}`;
      svg += `<circle cx="${p.cx.toFixed(1)}" cy="${p.cy.toFixed(1)}" r="3.8" fill="#0f172a" stroke="${meta.color}" stroke-width="2" data-tip="${tip}" class="hover-target" />`;
    });
  });

  svg += `<line x1="${ml}" y1="${mt + ph}" x2="${W - mr}" y2="${mt + ph}" stroke="#475569" stroke-width="1.2" />`;
  svg += `</svg>`;
  return svg;
}

function renderMainCharts() {
  const container = document.getElementById("main-charts");
  container.innerHTML = "";
  [
    { algo: "CC", wl: "write-heavy", title: "CC · write-heavy (M1 / M10 / M3 / M4 / M11)" },
    { algo: "CC", wl: "read-heavy", title: "CC · read-heavy (M1 / M10 / M4 / M11)" },
    { algo: "HK", wl: "write-heavy", title: "HK · write-heavy (H1 / H3 / H10)" },
    { algo: "HK", wl: "read-heavy", title: "HK · read-heavy (H1 / H3 / H10)" }
  ].forEach((p) => {
    const card = document.createElement("div");
    card.className = "card";
    card.innerHTML = `<h2>${p.title}</h2><div class="desc">Bars: <code>${barMetric}</code>; lines: <code>${lineMetric}</code> (solid: 512 B page, dashed: 2048 B page).</div>${buildPanelSvg(p.algo, p.wl)}`;
    container.appendChild(card);
  });
  document.querySelectorAll(".hover-target").forEach((el) => {
    el.addEventListener("mousemove", (e) => showTip(e, el.getAttribute("data-tip").replace(/\\\\n/g, "\\n")));
    el.addEventListener("mouseleave", hideTip);
  });
}

// Page-size comparison table
const pageRows = ROWS.filter((r) => r.workload === "write-heavy" && (r.extra === "p1024" || (r.extra === "main" && ["P2", "P3", "P5"].includes(r.point) && ["M1", "M4", "M10", "M11", "H1", "H10"].includes(r.case_id))));
const pageWrap = document.getElementById("page-table-wrap");
if (!pageRows.length) {
  pageWrap.innerHTML = `<div class="empty-note">No 1024 B page comparison data yet (run <code>C2B2_*_wh_p1024</code>).</div>`;
} else {
  const sorted = [...pageRows].sort((a, b) => a.point.localeCompare(b.point) || a.algo.localeCompare(b.algo) || a.page_size - b.page_size || a.case_id.localeCompare(b.case_id));
  pageWrap.innerHTML = `<table><thead><tr><th>Point</th><th>Case</th><th>Page Size</th><th>write_amp</th><th>space_amp (compact)</th><th>P50 (us)</th><th>P99 (us)</th><th>WAL (MiB)</th><th>page_util</th></tr></thead><tbody>` +
    sorted.map((r) => `<tr><td>${r.point}</td><td>${r.case_id}</td><td>${r.page_size} B</td><td>${fmtNum(r.write_amp)}</td><td>${fmtNum(r.space_amp_after_compact)}</td><td>${fmtNum(r.p50_us, 1)}</td><td>${fmtNum(r.p99_us, 1)}</td><td>${fmtMiB(r.wal_bytes)}</td><td>${fmtPct(r.bucket_page_util)}</td></tr>`).join("") +
    `</tbody></table>`;
}

// Encoding latency comparison table
const encRows = ROWS.filter((r) => r.extra.startsWith("enc") || (r.extra === "main" && r.point === "P2" && r.workload === "write-heavy" && r.case_id === "M10"));
const encWrap = document.getElementById("enc-table-wrap");
if (!encRows.some((r) => r.extra.startsWith("enc"))) {
  encWrap.innerHTML = `<div class="empty-note">No encoding latency comparison data yet (run <code>C2B2_P2_wh_enc16bn_ml1</code>).</div>`;
} else {
  encWrap.innerHTML = `<table><thead><tr><th>Encoding</th><th>Case</th><th>P50 (us)</th><th>P99 (us)</th><th>write_amp</th><th>WAL (MiB)</th><th>Compact (MiB)</th><th>Recall</th><th>ARE</th></tr></thead><tbody>` +
    encRows.map((r) => `<tr><td><strong>${r.enc_tag}</strong></td><td>${r.case_id}</td><td>${fmtNum(r.p50_us, 1)}</td><td>${fmtNum(r.p99_us, 1)}</td><td>${fmtNum(r.write_amp)}</td><td>${fmtMiB(r.wal_bytes)}</td><td>${fmtMiB(r.compaction_write_bytes)}</td><td>${fmtNum(r.recall, 4)}</td><td>${fmtNum(r.are, 4)}</td></tr>`).join("") +
    `</tbody></table>`;
}

// Detail table
const fExtra = document.getElementById("f-extra");
const fAlgo = document.getElementById("f-algo");
const fWl = document.getElementById("f-wl");
const fPt = document.getElementById("f-pt");
[...new Set(ROWS.map((r) => r.extra))].sort().forEach((e) => { fExtra.innerHTML += `<option value="${e}">${e}</option>`; });
POINTS.forEach((p) => { fPt.innerHTML += `<option value="${p.id}">${p.label}</option>`; });

function renderDetailTable() {
  const filtered = ROWS.filter((r) => {
    if (fExtra.value !== "all" && r.extra !== fExtra.value) return false;
    if (fAlgo.value !== "all" && r.algo !== fAlgo.value) return false;
    if (fWl.value !== "all" && r.workload !== fWl.value) return false;
    if (fPt.value !== "all" && r.point !== fPt.value) return false;
    return true;
  });
  document.getElementById("detail-tbody").innerHTML = filtered.map((r) => {
    const meta = CASE_META[r.case_id] || { color: "#94a3b8" };
    return `<tr>
      <td><span class="swatch" style="background:${meta.color}"></span><strong>${r.case_id}</strong></td>
      <td>${r.point}</td>
      <td>${r.workload}</td>
      <td>${r.extra} (${r.page_size} B)</td>
      <td>${fmtNum(r.write_amp)}</td>
      <td>${fmtNum(r.p50_us, 1)}</td>
      <td>${fmtNum(r.p99_us, 1)}</td>
      <td>${fmtNum(r.space_amp_after_flush)}</td>
      <td>${fmtNum(r.space_amp_after_compact)}</td>
      <td>${fmtMiB(r.wal_bytes)}</td>
      <td>${fmtMiB(r.compaction_write_bytes)}</td>
      <td>${fmtPct(r.bucket_page_util)}</td>
    </tr>`;
  }).join("");
}

document.querySelectorAll("[data-bar]").forEach((btn) => {
  btn.onclick = () => {
    barMetric = btn.getAttribute("data-bar");
    document.querySelectorAll("[data-bar]").forEach((b) => b.classList.toggle("active", b === btn));
    renderMainCharts();
  };
});
document.querySelectorAll("[data-line]").forEach((btn) => {
  btn.onclick = () => {
    lineMetric = btn.getAttribute("data-line");
    document.querySelectorAll("[data-line]").forEach((b) => b.classList.toggle("active", b === btn));
    renderMainCharts();
  };
});
[fExtra, fAlgo, fWl, fPt].forEach((el) => el.addEventListener("change", renderDetailTable));

renderMainCharts();
renderDetailTable();
</script>
</body>
</html>
"""


def main() -> None:
    parser = argparse.ArgumentParser(description="Aggregate C2B2_* RocksDB runs into an interactive HTML report.")
    parser.add_argument(
        "--data-dir",
        default="current-data",
        help="Root directory containing <TS>_C2B2_* run directories",
    )
    parser.add_argument(
        "--out",
        default=None,
        help="Output HTML path (default: <data-dir>/C2B2_rocksdb_report.html)",
    )
    args = parser.parse_args()

    data_dir = Path(args.data_dir)
    rows = discover_runs(data_dir)
    if not rows:
        raise SystemExit(f"No C2B2_* run directories with merged results_*.csv found in {data_dir}")

    out_path = Path(args.out) if args.out else data_dir / "C2B2_rocksdb_report.html"
    html = (
        HTML_TEMPLATE.replace("__DATA_DIR__", str(data_dir))
        .replace("__DATA_JSON__", json.dumps(rows, ensure_ascii=False))
        .replace("__POINTS_JSON__", json.dumps(POINTS, ensure_ascii=False))
        .replace("__CASE_META_JSON__", json.dumps(CASE_META, ensure_ascii=False))
    )
    out_path.parent.mkdir(parents=True, exist_ok=True)
    out_path.write_text(html, encoding="utf-8")
    print(f"Wrote {out_path} ({len(rows)} rows)")


if __name__ == "__main__":
    main()
