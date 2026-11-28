#!/usr/bin/env python3
"""
TopK simulator benchmark CSV visualizer (zero external dependencies; offline single-page HTML + SVG).

Usage:
  python3 topk-simulator/mvp/scripts/plot_bench_csv_en.py \
    --input topk-simulator/mvp/archive/results_staged-20261123-3-8b-1M-10/results_1M_10.csv \
    --output topk-simulator/mvp/doc/bench_report_sample_8b_1M_10.html \
    --title "TopK Simulator Benchmark (8B CC vs HK, 64 KiB, 1M, k=10)"
"""

import argparse
import csv
import html
import json
import sys
from pathlib import Path

LAYOUT_MAP = {
    "M1": "Bucket-Page{512} + Heap-Blob",
    "M2": "Bucket-Page{512} + Heap-Slot + Scan",
    "M3": "Bucket-Page{512} + Heap-Slot + Index",
    "M4": "Bucket-Page{2048} + Heap-Blob",
    "M5": "Bucket-Page{2048} + Heap-Slot + Scan",
    "M6": "Bucket-Page{2048} + Heap-Slot + Index",
    "M7": "Bucket-Blob + Heap-Blob",
    "M8": "Bucket-Blob + Heap-Slot + Scan",
    "M9": "Bucket-Blob + Heap-Slot + Index",
    "M10": "Bucket-Page{512} + Heap-Fixed",
    "M11": "Bucket-Page{2048} + Heap-Fixed",
    "M12": "Bucket-Page{1024} + Heap-Blob",
    "M13": "Bucket-Page{1024} + Heap-Fixed",
    "H1": "Bucket-Page{512} + Heap-Blob",
    "H2": "Bucket-Page{512} + Heap-Slot + Scan",
    "H3": "Bucket-Page{512} + Heap-Slot + Index",
    "H4": "Bucket-Page{2048} + Heap-Blob",
    "H5": "Bucket-Page{2048} + Heap-Slot + Scan",
    "H6": "Bucket-Page{2048} + Heap-Slot + Index",
    "H7": "Bucket-Blob + Heap-Blob",
    "H8": "Bucket-Blob + Heap-Slot + Scan",
    "H9": "Bucket-Blob + Heap-Slot + Index",
    "H10": "Bucket-Page{512} + Heap-Fixed",
    "H11": "Bucket-Page{2048} + Heap-Fixed",
    "H12": "Bucket-Page{1024} + Heap-Blob",
    "H13": "Bucket-Page{1024} + Heap-Fixed",
}

INVALID_1MIB_SUFFIX = "_INVALID_1MiB"


def parse_optional_int(val):
    s = (val or "").strip()
    if not s or s.upper() == "NA":
        return None
    return int(s)


def parse_optional_float(val):
    s = (val or "").strip()
    if not s or s.upper() == "NA":
        return None
    return float(s)


def load_rows(input_paths):
    rows = []
    for p in input_paths:
        path = Path(p)
        if path.is_dir():
            files = sorted(path.glob("results_*.csv"))
        else:
            files = [path]
        for fp in files:
            with fp.open("r", encoding="utf-8", newline="") as f:
                reader = csv.DictReader(f)
                for r in reader:
                    if not r.get("case_id"):
                        continue
                    case_id = r["case_id"].strip()
                    notes = (r.get("notes") or "").strip()
                    invalid_1mib = case_id.endswith(INVALID_1MIB_SUFFIX) or ("INVALID_1MiB" in notes)
                    base_id = case_id[:-len(INVALID_1MIB_SUFFIX)] if case_id.endswith(INVALID_1MIB_SUFFIX) else case_id
                    base_layout = LAYOUT_MAP.get(base_id, "Custom")
                    layout = f"{base_layout} (INVALID_1MiB)" if invalid_1mib else base_layout
                    rows.append({
                        "source": fp.name,
                        "case_id": case_id,
                        "algo": r["algo"].strip(),
                        "layout": layout,
                        "invalid_1mib": invalid_1mib,
                        "budget_bytes": int(r["budget_bytes"]),
                        "k": int(r["k"]),
                        "commands": parse_optional_int(r.get("commands")),
                        "measured": parse_optional_int(r.get("measured")),
                        "gets": parse_optional_int(r.get("gets")),
                        "mget_calls": parse_optional_int(r.get("mget_calls")),
                        "mget_keys": parse_optional_int(r.get("mget_keys")),
                        "puts": parse_optional_int(r.get("puts")),
                        "deletes": parse_optional_int(r.get("deletes")),
                        "write_bytes": parse_optional_int(r.get("write_bytes")),
                        "p50_us": parse_optional_float(r.get("p50_us")),
                        "p99_us": parse_optional_float(r.get("p99_us")),
                        "block_cache_hit_ratio": parse_optional_float(r.get("block_cache_hit_ratio")),
                        "compaction_write_bytes": parse_optional_int(r.get("compaction_write_bytes")),
                        "recall": parse_optional_float(r.get("recall")),
                        "precision": parse_optional_float(r.get("precision")),
                        "are": parse_optional_float(r.get("are")),
                        "wal_bytes": parse_optional_int(r.get("wal_bytes")),
                        "flush_bytes": parse_optional_int(r.get("flush_bytes")),
                        "write_amp": parse_optional_float(r.get("write_amp")),
                        "logical_data_bytes": parse_optional_int(r.get("logical_data_bytes")),
                        "sst_bytes_after_flush": parse_optional_int(r.get("sst_bytes_after_flush")),
                        "live_bytes_after_flush": parse_optional_int(r.get("live_bytes_after_flush")),
                        "space_amp_after_flush": parse_optional_float(r.get("space_amp_after_flush")),
                        "sst_bytes_after_compact": parse_optional_int(r.get("sst_bytes_after_compact")),
                        "live_bytes_after_compact": parse_optional_int(r.get("live_bytes_after_compact")),
                        "space_amp_after_compact": parse_optional_float(r.get("space_amp_after_compact")),
                        "peak_sst_bytes": parse_optional_int(r.get("peak_sst_bytes")),
                        "counter_bytes": parse_optional_int(r.get("counter_bytes")),
                        "heap_bytes": parse_optional_int(r.get("heap_bytes")),
                        "notes": notes,
                        "allocated_bucket_pages": parse_optional_int(r.get("allocated_bucket_pages")),
                        "nonempty_buckets": parse_optional_int(r.get("nonempty_buckets")),
                        "bucket_page_util": parse_optional_float(r.get("bucket_page_util")),
                        "bucket_payload_ratio": parse_optional_float(r.get("bucket_payload_ratio")),
                    })
    return rows


HTML_TEMPLATE = r"""<!DOCTYPE html>
<html lang="en">
<head>
<meta charset="UTF-8" />
<meta name="viewport" content="width=device-width, initial-scale=1.0" />
<title>__TITLE__</title>
<style>
  :root {
    --bg: #0f172a;
    --card: #1e293b;
    --border: #334155;
    --grid: #334155;
    --text: #e2e8f0;
    --label: #cbd5e1;
    --muted: #94a3b8;
    --th-bg: #172033;
    --row-hover: rgba(148, 163, 184, 0.08);
    --tip-bg: #020617;
    --tip-text: #f8fafc;
    --tip-border: #475569;
    --tip-shadow: rgba(0, 0, 0, 0.45);
    --cc: #38bdf8;
    --cc-soft: rgba(56, 189, 248, 0.25);
    --hk: #fb923c;
    --hk-soft: rgba(251, 146, 60, 0.25);
    --mget: #a78bfa;
    --ok: #4ade80;
    --warn: #facc15;
    --bad: #f87171;
  }
  :root[data-theme="light"] {
    --bg: #f8fafc;
    --card: #ffffff;
    --border: #e2e8f0;
    --grid: #e2e8f0;
    --text: #0f172a;
    --label: #334155;
    --muted: #64748b;
    --th-bg: #f1f5f9;
    --row-hover: rgba(15, 23, 42, 0.04);
    --tip-bg: #ffffff;
    --tip-text: #0f172a;
    --tip-border: #cbd5e1;
    --tip-shadow: rgba(15, 23, 42, 0.14);
    --cc: #0284c7;
    --cc-soft: rgba(2, 132, 199, 0.14);
    --hk: #ea580c;
    --hk-soft: rgba(234, 88, 12, 0.14);
    --mget: #7c3aed;
    --ok: #16a34a;
    --warn: #ca8a04;
    --bad: #dc2626;
  }
  * { box-sizing: border-box; }
  body {
    margin: 0; padding: 24px;
    background: var(--bg); color: var(--text);
    font-family: -apple-system, BlinkMacSystemFont, "Segoe UI", Roboto, sans-serif;
    line-height: 1.5;
  }
  .container { max-width: 1440px; margin: 0 auto; }
  header { margin-bottom: 20px; border-bottom: 1px solid var(--border); padding-bottom: 14px; }
  .header-top { display: flex; justify-content: space-between; align-items: flex-start; gap: 16px; }
  h1 { margin: 0 0 6px; font-size: 22px; font-weight: 600; }
  .theme-btn {
    flex-shrink: 0; cursor: pointer;
    background: var(--card); color: var(--text);
    border: 1px solid var(--border); border-radius: 8px;
    padding: 6px 12px; font-size: 13px; font-weight: 500;
  }
  .theme-btn:hover { border-color: var(--cc); }
  .meta { color: var(--muted); font-size: 13px; display: flex; flex-wrap: wrap; gap: 16px; }
  .legend { display: flex; gap: 18px; align-items: center; margin-top: 10px; font-size: 13px; }
  .dot { display: inline-block; width: 10px; height: 10px; border-radius: 50%; margin-right: 6px; }
  .grid { display: grid; grid-template-columns: repeat(2, minmax(0, 1fr)); gap: 18px; margin-bottom: 20px; }
  @media (max-width: 1024px) { .grid { grid-template-columns: 1fr; } }
  .card {
    background: var(--card); border: 1px solid var(--border); border-radius: 10px;
    padding: 16px; position: relative;
  }
  .card h2 { margin: 0 0 4px; font-size: 15px; font-weight: 600; }
  .card .sub { color: var(--muted); font-size: 12px; margin-bottom: 10px; }
  svg { width: 100%; height: auto; display: block; }
  .tooltip {
    position: fixed; pointer-events: none; z-index: 999;
    background: var(--tip-bg); color: var(--tip-text); border: 1px solid var(--tip-border);
    border-radius: 6px; padding: 8px 10px; font-size: 12px;
    box-shadow: 0 8px 24px var(--tip-shadow); display: none; white-space: pre;
  }
  .table-wrap { overflow-x: auto; }
  .grp-toolbar {
    display: flex; flex-wrap: wrap; align-items: center; gap: 8px;
    margin: 0 0 12px; font-size: 12px; color: var(--muted);
  }
  .mode-switch {
    display: inline-flex; border: 1px solid var(--border); border-radius: 8px;
    overflow: hidden; margin-right: 6px;
  }
  .mode-btn {
    cursor: pointer; border: none; background: var(--th-bg); color: var(--muted);
    padding: 4px 10px; font-size: 12px; font-weight: 500;
  }
  .mode-btn.active { background: var(--cc); color: #0f172a; font-weight: 600; }
  .caveat-stack { display: flex; flex-direction: column; gap: 6px; margin: 0 0 12px; }
  .caveat-stack:empty { display: none; }
  .caveat-banner {
    padding: 7px 11px; border-radius: 7px; font-size: 12px; border: 1px solid var(--border);
    background: var(--th-bg); color: var(--label);
  }
  .caveat-danger { border-color: var(--bad); background: rgba(248, 113, 113, 0.12); color: var(--bad); font-weight: 600; }
  .caveat-warn { border-color: var(--warn); background: rgba(250, 204, 21, 0.10); color: var(--warn); }
  .caveat-info { border-color: var(--cc); background: var(--cc-soft); color: var(--text); }
  .p-tag {
    display: inline-block; margin-left: 4px; padding: 0 4px; border-radius: 4px;
    font-size: 10px; font-weight: 600; vertical-align: middle; line-height: 1.45;
  }
  .p0 { background: rgba(74, 222, 128, 0.18); color: var(--ok); }
  .p1 { background: rgba(250, 204, 21, 0.18); color: var(--warn); }
  .p2 { background: rgba(148, 163, 184, 0.18); color: var(--muted); }
  .grp-pill {
    display: inline-flex; align-items: center; gap: 6px;
    padding: 3px 9px; border-radius: 999px; cursor: pointer; user-select: none;
    border: 1px solid var(--border); background: var(--th-bg); color: var(--label);
  }
  .grp-pill input { margin: 0; cursor: pointer; }
  .grp-pill .swatch { width: 8px; height: 8px; border-radius: 50%; display: inline-block; }
  table { width: 100%; border-collapse: separate; border-spacing: 0; font-size: 12.5px; }
  th, td { padding: 7px 10px; border-bottom: 1px solid var(--border); text-align: right; white-space: nowrap; }
  th { color: var(--muted); font-weight: 600; user-select: none; background: var(--th-bg); }
  thead tr.col-row th { cursor: pointer; }
  thead tr.col-row th:hover { color: var(--text); }
  thead tr.group-row th {
    text-align: center; font-size: 11.5px; letter-spacing: 0.02em;
    color: var(--label); padding: 6px 10px; border-bottom: 1px solid var(--border);
    border-top: 3px solid transparent;
  }
  .grp-sep { border-left: 1px solid var(--border); }
  .sticky-col {
    position: sticky; left: 0; z-index: 2;
    background: var(--card); border-right: 1px solid var(--border);
  }
  thead .sticky-col { z-index: 4; background: var(--th-bg); }
  tr:hover td { background: var(--row-hover); }
  tr:hover td.sticky-col { background: var(--th-bg); }
  .align-left { text-align: left !important; }
  .notes-cell { max-width: 280px; overflow: hidden; text-overflow: ellipsis; color: var(--muted); font-size: 11.5px; }
  .badge {
    display: inline-block; padding: 1px 7px; border-radius: 999px; font-size: 11px; font-weight: 600;
  }
  .badge-cc { background: var(--cc-soft); color: var(--cc); }
  .badge-hk { background: var(--hk-soft); color: var(--hk); }
  .num-good { color: var(--ok); }
  .num-warn { color: var(--warn); }
  .num-bad { color: var(--bad); }
  .num-na { color: var(--muted); }
</style>
</head>
<body>
<div class="container">
  <header>
    <div class="header-top">
      <h1>__TITLE__</h1>
      <button id="theme-toggle" class="theme-btn" type="button">Light Mode</button>
    </div>
    <div class="meta" id="meta-bar"></div>
    <div class="legend">
      <span><i class="dot" style="background:var(--cc)"></i>CC (Cuckoo Counter)</span>
      <span><i class="dot" style="background:var(--hk)"></i>HK (HeavyKeeper)</span>
      <span style="color:var(--muted)">Hover bars or points for details; click table headers to sort</span>
    </div>
  </header>

  <div class="grid">
    <div class="card">
      <h2>1. Logical Write Volume (WriteBytes, GiB)</h2>
      <div class="sub">Accumulated as InternalKey + value per Put and InternalKey per Delete; lower means less logical write amplification</div>
      <div id="chart-write"></div>
    </div>
    <div class="card">
      <h2>2. Command Latency P50 / P99 (us)</h2>
      <div class="sub">Solid bar = P50 median latency; translucent taller bar = P99 tail latency (lower is better)</div>
      <div id="chart-latency"></div>
    </div>
    <div class="card">
      <h2>3. Logical Reads: Single-Key Gets vs MultiGet Keys (millions)</h2>
      <div class="sub">Highlights Heap-Slot linear-scan read amplification and HK 7-row batch read overhead</div>
      <div id="chart-reads"></div>
    </div>
    <div class="card">
      <h2>4. Cost vs Latency Pareto View (WriteBytes vs P50, Recall Border)</h2>
      <div class="sub">Closer to bottom-left is better; green border = Recall >= 0.95, red border = below threshold</div>
      <div id="chart-pareto"></div>
    </div>
    <div class="card">
      <h2>5. Background Compaction Write Volume (KiB)</h2>
      <div class="sub">Delta of RocksDB COMPACT_WRITE_BYTES; reflects background write amplification</div>
      <div id="chart-compact"></div>
    </div>
    <div class="card">
      <h2>6. Algorithm Accuracy: Recall &amp; ARE</h2>
      <div class="sub">Bar height = Recall (max 1.0); top label = ARE (closer to 0 is better)</div>
      <div id="chart-acc"></div>
    </div>
  </div>

  <div class="card">
    <h2>Detailed Metrics Table (grouped by source layer; click column header to sort)</h2>
    <div class="sub">Sources: __SOURCES__</div>
    <div class="caveat-stack" id="table-caveats"></div>
    <div class="grp-toolbar" id="group-toggles"></div>
    <div class="table-wrap">
      <table id="data-table">
        <thead></thead>
        <tbody></tbody>
      </table>
    </div>
  </div>
</div>
<div class="tooltip" id="tooltip"></div>

<script>
const ROWS = __ROWS_JSON__;
const VALID_ROWS = ROWS.filter(r => !r.invalid_1mib && r.write_bytes !== null);
const tooltip = document.getElementById("tooltip");

function showTip(evt, text) {
  tooltip.textContent = text;
  tooltip.style.display = "block";
  const x = Math.min(evt.clientX + 14, window.innerWidth - 320);
  const y = Math.min(evt.clientY + 14, window.innerHeight - 160);
  tooltip.style.left = x + "px";
  tooltip.style.top = y + "px";
}
function hideTip() { tooltip.style.display = "none"; }

function fmtNum(n) { return (n === null || n === undefined) ? "NA" : Number(n).toLocaleString("en-US"); }
function colorOf(algo) { return algo === "CC" ? "var(--cc)" : "var(--hk)"; }

// Light/Dark theme toggle (supports ?theme=light|dark and localStorage persistence)
const themeBtn = document.getElementById("theme-toggle");
function applyTheme(theme) {
  const t = theme === "light" ? "light" : "dark";
  document.documentElement.dataset.theme = t;
  themeBtn.textContent = t === "light" ? "Dark Mode" : "Light Mode";
  try { localStorage.setItem("topk-bench-theme", t); } catch (_) {}
}
(() => {
  const param = new URLSearchParams(window.location.search).get("theme");
  let saved = null;
  try { saved = localStorage.getItem("topk-bench-theme"); } catch (_) {}
  applyTheme(param || saved || "dark");
})();
themeBtn.addEventListener("click", () => {
  applyTheme(document.documentElement.dataset.theme === "light" ? "dark" : "light");
});

// Metadata summary bar
if (ROWS.length > 0) {
  const r0 = VALID_ROWS[0] || ROWS[0];
  const skippedCount = ROWS.length - VALID_ROWS.length;
  const metaParts = [
    `Cases: <b>${ROWS.length}</b>` + (skippedCount > 0 ? ` (skipped <b>${skippedCount}</b>)` : ""),
    `Memory Budget: <b>${(r0.budget_bytes / 1024).toFixed(0)} KiB</b>`,
    `Top-K: <b>k = ${r0.k}</b>`,
    `Total Commands: <b>${fmtNum(r0.commands)}</b> (measured <b>${fmtNum(r0.measured)}</b>)`
  ];
  document.getElementById("meta-bar").innerHTML = metaParts.map(s => `<span>${s}</span>`).join("");
}

function makeBarChart(containerId, items, opts) {
  const W = 640, H = 260;
  const pad = { l: 58, r: 18, t: 24, b: 36 };
  const plotW = W - pad.l - pad.r;
  const plotH = H - pad.t - pad.b;
  const maxVal = Math.max(opts.minMax || 0.001, ...items.map(d => Math.max(d.v1, d.v2 || 0))) * 1.15;
  const step = plotW / Math.max(1, items.length);
  const barW = Math.min(34, step * 0.62);

  let svg = `<svg viewBox="0 0 ${W} ${H}">`;
  for (let i = 0; i <= 4; i++) {
    const y = pad.t + plotH - (plotH * i / 4);
    const val = (maxVal * i / 4);
    svg += `<line x1="${pad.l}" y1="${y}" x2="${W - pad.r}" y2="${y}" stroke="var(--grid)" stroke-dasharray="3,3" />`;
    svg += `<text x="${pad.l - 8}" y="${y + 4}" text-anchor="end" fill="var(--muted)" font-size="11">${opts.yFmt(val)}</text>`;
  }

  items.forEach((d, idx) => {
    const cx = pad.l + step * idx + step / 2;
    const x = cx - barW / 2;
    const c = colorOf(d.algo);

    if (d.v2 !== undefined) {
      const h2 = Math.max(1, (d.v2 / maxVal) * plotH);
      const y2 = pad.t + plotH - h2;
      svg += `<rect x="${x}" y="${y2}" width="${barW}" height="${h2}" rx="3" fill="${c}" fill-opacity="0.32" data-tip="${d.tip}" class="hoverable" />`;
    }
    const h1 = Math.max(1, (d.v1 / maxVal) * plotH);
    const y1 = pad.t + plotH - h1;
    const topY = d.v2 !== undefined ? Math.min(y1, pad.t + plotH - (d.v2 / maxVal) * plotH) : y1;
    svg += `<rect x="${x}" y="${y1}" width="${barW}" height="${h1}" rx="3" fill="${c}" data-tip="${d.tip}" class="hoverable" />`;
    svg += `<text x="${cx}" y="${Math.max(12, topY - 5)}" text-anchor="middle" fill="var(--label)" font-size="10">${d.label}</text>`;
    svg += `<text x="${cx}" y="${H - 12}" text-anchor="middle" fill="var(--text)" font-size="11" font-weight="600">${d.case_id}</text>`;
  });
  svg += `</svg>`;
  const el = document.getElementById(containerId);
  el.innerHTML = svg;
  bindTips(el);
}

function makeGroupedReadChart(containerId) {
  const W = 640, H = 260;
  const pad = { l: 58, r: 18, t: 24, b: 36 };
  const plotW = W - pad.l - pad.r;
  const plotH = H - pad.t - pad.b;
  const maxVal = Math.max(1, ...VALID_ROWS.map(r => Math.max(r.gets, r.mget_keys) / 1e6)) * 1.15;
  const step = plotW / Math.max(1, VALID_ROWS.length);
  const bw = Math.min(16, step * 0.34);

  let svg = `<svg viewBox="0 0 ${W} ${H}">`;
  for (let i = 0; i <= 4; i++) {
    const y = pad.t + plotH - (plotH * i / 4);
    const val = (maxVal * i / 4);
    svg += `<line x1="${pad.l}" y1="${y}" x2="${W - pad.r}" y2="${y}" stroke="var(--grid)" stroke-dasharray="3,3" />`;
    svg += `<text x="${pad.l - 8}" y="${y + 4}" text-anchor="end" fill="var(--muted)" font-size="11">${val.toFixed(1)}M</text>`;
  }
  VALID_ROWS.forEach((r, idx) => {
    const cx = pad.l + step * idx + step / 2;
    const gM = r.gets / 1e6;
    const mM = r.mget_keys / 1e6;
    const hG = Math.max(1, (gM / maxVal) * plotH);
    const hM = Math.max(1, (mM / maxVal) * plotH);
    const tip = `${r.case_id} (${r.layout})\nGets: ${fmtNum(r.gets)}\nMGetKeys: ${fmtNum(r.mget_keys)}\nMGetCalls: ${fmtNum(r.mget_calls)}`;
    svg += `<rect x="${cx - bw - 1}" y="${pad.t + plotH - hG}" width="${bw}" height="${hG}" rx="2" fill="var(--cc)" data-tip="${tip}" class="hoverable" />`;
    svg += `<rect x="${cx + 1}" y="${pad.t + plotH - hM}" width="${bw}" height="${hM}" rx="2" fill="var(--mget)" data-tip="${tip}" class="hoverable" />`;
    svg += `<text x="${cx}" y="${H - 12}" text-anchor="middle" fill="var(--text)" font-size="11" font-weight="600">${r.case_id}</text>`;
  });
  svg += `<rect x="${W - 190}" y="4" width="10" height="10" fill="var(--cc)"/><text x="${W - 175}" y="13" fill="var(--label)" font-size="11">Gets</text>`;
  svg += `<rect x="${W - 125}" y="4" width="10" height="10" fill="var(--mget)"/><text x="${W - 110}" y="13" fill="var(--label)" font-size="11">MGetKeys</text>`;
  svg += `</svg>`;
  const el = document.getElementById(containerId);
  el.innerHTML = svg;
  bindTips(el);
}

function makeParetoChart(containerId) {
  const W = 640, H = 260;
  const pad = { l: 58, r: 28, t: 24, b: 38 };
  const plotW = W - pad.l - pad.r;
  const plotH = H - pad.t - pad.b;
  const maxX = Math.max(0.5, ...VALID_ROWS.map(r => r.write_bytes / (1024 ** 3))) * 1.15;
  const maxY = Math.max(5, ...VALID_ROWS.map(r => r.p50_us)) * 1.18;

  let svg = `<svg viewBox="0 0 ${W} ${H}">`;
  for (let i = 0; i <= 4; i++) {
    const y = pad.t + plotH - (plotH * i / 4);
    svg += `<line x1="${pad.l}" y1="${y}" x2="${W - pad.r}" y2="${y}" stroke="var(--grid)" stroke-dasharray="3,3" />`;
    svg += `<text x="${pad.l - 8}" y="${y + 4}" text-anchor="end" fill="var(--muted)" font-size="11">${(maxY * i / 4).toFixed(0)}us</text>`;
    const x = pad.l + (plotW * i / 4);
    svg += `<line x1="${x}" y1="${pad.t}" x2="${x}" y2="${pad.t + plotH}" stroke="var(--grid)" stroke-dasharray="3,3" />`;
    svg += `<text x="${x}" y="${H - 12}" text-anchor="middle" fill="var(--muted)" font-size="11">${(maxX * i / 4).toFixed(1)} GiB</text>`;
  }
  VALID_ROWS.forEach(r => {
    const gb = r.write_bytes / (1024 ** 3);
    const cx = pad.l + (gb / maxX) * plotW;
    const cy = pad.t + plotH - (r.p50_us / maxY) * plotH;
    const stroke = (r.recall === null) ? "var(--muted)" : (r.recall >= 0.95 ? "var(--ok)" : "var(--bad)");
    const recStr = (r.recall === null) ? "NA" : r.recall.toFixed(4);
    const areStr = (r.are === null) ? "NA" : r.are.toFixed(4);
    const tip = `${r.case_id} (${r.layout})\nWriteBytes: ${gb.toFixed(2)} GiB\nP50 / P99: ${r.p50_us.toFixed(2)} / ${r.p99_us.toFixed(2)} us\nRecall: ${recStr}  ARE: ${areStr}`;
    svg += `<circle cx="${cx}" cy="${cy}" r="8" fill="${colorOf(r.algo)}" fill-opacity="0.85" stroke="${stroke}" stroke-width="2.2" data-tip="${tip}" class="hoverable" />`;
    svg += `<text x="${cx + 11}" y="${cy + 4}" fill="var(--text)" font-size="11" font-weight="600">${r.case_id}</text>`;
  });
  svg += `</svg>`;
  const el = document.getElementById(containerId);
  el.innerHTML = svg;
  bindTips(el);
}

function bindTips(root) {
  root.querySelectorAll(".hoverable").forEach(node => {
    node.addEventListener("mousemove", e => showTip(e, node.getAttribute("data-tip")));
    node.addEventListener("mouseleave", hideTip);
  });
}

// 1. WriteBytes
makeBarChart("chart-write", VALID_ROWS.map(r => {
  const gib = r.write_bytes / (1024 ** 3);
  return {
    case_id: r.case_id, algo: r.algo, v1: gib, label: gib.toFixed(2),
    tip: `${r.case_id} (${r.layout})\nWriteBytes: ${fmtNum(r.write_bytes)} Byte (${gib.toFixed(2)} GiB)\nPuts: ${fmtNum(r.puts)}`
  };
}), { yFmt: v => v.toFixed(1) + "G" });

// 2. P50 / P99
makeBarChart("chart-latency", VALID_ROWS.map(r => ({
  case_id: r.case_id, algo: r.algo, v1: r.p50_us, v2: r.p99_us, label: r.p50_us.toFixed(1),
  tip: `${r.case_id} (${r.layout})\nP50: ${r.p50_us.toFixed(3)} us\nP99: ${r.p99_us.toFixed(3)} us`
})), { yFmt: v => v.toFixed(0) + "us" });

// 3. Reads
makeGroupedReadChart("chart-reads");

// 4. Pareto
makeParetoChart("chart-pareto");

// 5. Compaction
makeBarChart("chart-compact", VALID_ROWS.map(r => {
  const kib = r.compaction_write_bytes / 1024;
  return {
    case_id: r.case_id, algo: r.algo, v1: kib, label: kib >= 1024 ? (kib/1024).toFixed(1)+"M" : kib.toFixed(0)+"K",
    tip: `${r.case_id} (${r.layout})\nCompactionWriteBytes: ${fmtNum(r.compaction_write_bytes)} Byte (${kib.toFixed(1)} KiB)`
  };
}), { yFmt: v => v >= 1024 ? (v/1024).toFixed(1)+"M" : v.toFixed(0)+"K" });

// 6. Recall + ARE
makeBarChart("chart-acc", VALID_ROWS.map(r => {
  const recVal = (r.recall === null) ? 0 : r.recall;
  const areLbl = (r.are === null) ? "NA" : (r.are < 0.01 ? r.are.toFixed(4) : (r.are > 100 ? r.are.toFixed(0) : r.are.toFixed(2)));
  const recTip = (r.recall === null) ? "NA" : r.recall.toFixed(6);
  const precTip = (r.precision === null) ? "NA" : r.precision.toFixed(6);
  const areTip = (r.are === null) ? "NA" : r.are.toFixed(6);
  return {
    case_id: r.case_id, algo: r.algo, v1: recVal,
    label: areLbl,
    tip: `${r.case_id} (${r.layout})\nRecall: ${recTip}\nPrecision: ${precTip}\nARE: ${areTip}`
  };
}), { minMax: 1.0, yFmt: v => Math.min(1, v).toFixed(2) });

// Table layer groups, caveat annotations, view toggle and sorting
function fmtBytes(b) {
  if (b === null || b === undefined) return "NA";
  const n = Number(b);
  if (n >= 1024 ** 3) return (n / (1024 ** 3)).toFixed(2) + " GiB";
  if (n >= 1024 ** 2) return (n / (1024 ** 2)).toFixed(2) + " MiB";
  if (n >= 1024) return (n / 1024).toFixed(1) + " KiB";
  return n.toLocaleString("en-US") + " B";
}
function fmtFixed(v, d) { return (v === null || v === undefined) ? "NA" : Number(v).toFixed(d); }
function escHtml(s) {
  return String(s).replace(/&/g, "&amp;").replace(/</g, "&lt;").replace(/>/g, "&gt;").replace(/"/g, "&quot;");
}

// Render caveat annotations inside the detailed table card
const NOTE_FLAGS = {
  calSkipped: ROWS.some(r => (r.notes || "").includes("calibration_skipped")),
  singleInstCache: ROWS.some(r => (r.notes || "").includes("single_instance_cache_hit_uncomparable")),
  multiInstAcc: ROWS.some(r => (r.notes || "").includes("multi_instance_accuracy_na")),
  bgTimeout: ROWS.some(r => (r.notes || "").includes("bg_wait_timeout")),
  invalidCases: ROWS.filter(r => r.invalid_1mib).map(r => r.case_id),
};
(() => {
  const banners = [];
  if (NOTE_FLAGS.calSkipped) {
    banners.push(`<div class="caveat-banner caveat-danger">Warning: Pre-benchmark calibration was skipped (calibration_skipped). Do not use for formal conclusions.</div>`);
  }
  if (NOTE_FLAGS.singleInstCache) {
    banners.push(`<div class="caveat-banner caveat-warn">Note: Single-instance runs mostly hit MemTable; CacheHit is not comparable across layouts (single_instance_cache_hit_uncomparable).</div>`);
  }
  if (NOTE_FLAGS.multiInstAcc) {
    banners.push(`<div class="caveat-banner caveat-warn">Note: Multi-instance mode tracks only instance 0; Recall / Precision / ARE are NA (multi_instance_accuracy_na).</div>`);
  }
  if (NOTE_FLAGS.bgTimeout) {
    banners.push(`<div class="caveat-banner caveat-warn">Notice: Background compaction wait timed out (bg_wait_timeout); write/space amplification may be understated.</div>`);
  }
  if (NOTE_FLAGS.invalidCases.length > 0) {
    banners.push(`<div class="caveat-banner caveat-info">1 MiB Record Limit: Skipped <b>${escHtml(NOTE_FLAGS.invalidCases.join(", "))}</b> (omitted from charts; shown as NA in table below).</div>`);
  }
  document.getElementById("table-caveats").innerHTML = banners.join("");
})();

const HAS_COMPACT_SPACE = ROWS.some(r => r.space_amp_after_compact !== null && r.space_amp_after_compact !== undefined);

// Left-to-right: Case Identity | Algorithm | Logical KV | RocksDB Latency & Cache | RocksDB Write & Space Amp
const COL_GROUPS = [
  {
    id: "ident", label: "Case Identity", color: "#64748b", lock: true,
    cols: [
      { k: "case_id", label: "Case", align: "left", sticky: true, core: true, render: r => `<b>${escHtml(r.case_id)}</b>` },
      { k: "algo", label: "Algo", align: "left", core: true, render: r => r.algo === "CC" ? `<span class="badge badge-cc">CC</span>` : `<span class="badge badge-hk">HK</span>` },
      { k: "layout", label: "Storage Layout", align: "left", core: true, render: r => escHtml(r.layout) },
    ]
  },
  {
    id: "algo", label: "Algorithm", color: "#4ade80",
    cols: [
      { k: "recall", label: "Recall", tier: "P0", core: true, render: r => fmtFixed(r.recall, 4), cls: r => r.recall === null ? "num-na" : (r.recall >= 0.95 ? "num-good" : (r.recall >= 0.8 ? "num-warn" : "num-bad")) },
      { k: "are", label: "ARE", tier: "P0", core: true, render: r => fmtFixed(r.are, 4), cls: r => r.are === null ? "num-na" : (r.are <= 0.05 ? "num-good" : (r.are <= 1 ? "num-warn" : "num-bad")) },
      { k: "precision", label: "Precision", tier: "P1", core: false, render: r => fmtFixed(r.precision, 4), cls: r => r.precision === null ? "num-na" : (r.precision >= 0.95 ? "num-good" : (r.precision >= 0.8 ? "num-warn" : "num-bad")) },
      { k: "counter_bytes", label: "CounterBytes", tier: "P2", core: false, render: r => fmtBytes(r.counter_bytes), title: r => r.counter_bytes === null ? "" : `${fmtNum(r.counter_bytes)} B` },
      { k: "heap_bytes", label: "HeapBytes", tier: "P2", core: false, render: r => fmtBytes(r.heap_bytes), title: r => r.heap_bytes === null ? "" : `${fmtNum(r.heap_bytes)} B` },
    ]
  },
  {
    id: "kv", label: "Logical KV Layer (TopKStore)", color: "#38bdf8",
    cols: [
      { k: "gets", label: "Gets", tier: "P0", core: true, render: r => fmtNum(r.gets) },
      { k: "mget_keys", label: "MGetKeys", tier: "P0", core: true, render: r => fmtNum(r.mget_keys) },
      { k: "write_bytes", label: "WriteBytes", tier: "P0", core: true, render: r => fmtBytes(r.write_bytes), title: r => r.write_bytes === null ? "" : `${fmtNum(r.write_bytes)} B` },
      { k: "puts", label: "Puts", tier: "P1", core: false, render: r => fmtNum(r.puts) },
      { k: "mget_calls", label: "MGetCalls", tier: "P2", core: false, render: r => fmtNum(r.mget_calls) },
      { k: "deletes", label: "Deletes", tier: "P2", core: false, render: r => fmtNum(r.deletes) },
    ]
  },
  {
    id: "lat", label: "RocksDB Latency & Cache", color: "#a78bfa",
    cols: [
      { k: "p50_us", label: "P50 (us)", tier: "P0", core: true, render: r => fmtFixed(r.p50_us, 2) },
      { k: "p99_us", label: "P99 (us)", tier: "P0", core: true, render: r => fmtFixed(r.p99_us, 2) },
      { k: "block_cache_hit_ratio", label: "CacheHit", tier: "P1", core: true, render: r => fmtFixed(r.block_cache_hit_ratio, 4) },
    ]
  },
  {
    id: "amp", label: "RocksDB Write & Space Amp", color: "#fb923c",
    cols: [
      { k: "compaction_write_bytes", label: "Compact", tier: "P0", core: true, render: r => fmtBytes(r.compaction_write_bytes), title: r => r.compaction_write_bytes === null ? "" : `${fmtNum(r.compaction_write_bytes)} B` },
      { k: "write_amp", label: "WriteAmp", tier: "P0", core: true, render: r => fmtFixed(r.write_amp, 3) },
      { k: "flush_bytes", label: "Flush", tier: "P2", core: false, render: r => fmtBytes(r.flush_bytes), title: r => r.flush_bytes === null ? "" : `${fmtNum(r.flush_bytes)} B` },
      { k: "wal_bytes", label: "WAL", tier: "P2", core: false, render: r => fmtBytes(r.wal_bytes), title: r => r.wal_bytes === null ? "" : `${fmtNum(r.wal_bytes)} B` },
      { k: "space_amp_after_flush", label: "SpaceAmp(F)", tier: "P0", core: true, render: r => fmtFixed(r.space_amp_after_flush, 3) },
      { k: "peak_sst_bytes", label: "PeakSST", tier: "P0", core: true, render: r => fmtBytes(r.peak_sst_bytes), title: r => r.peak_sst_bytes === null ? "" : `${fmtNum(r.peak_sst_bytes)} B` },
      { k: "space_amp_after_compact", label: "SpaceAmp(C)", tier: "P1", core: HAS_COMPACT_SPACE, render: r => fmtFixed(r.space_amp_after_compact, 3) },
      { k: "sst_bytes_after_flush", label: "SST(Flush)", tier: "P2", core: false, render: r => fmtBytes(r.sst_bytes_after_flush), title: r => r.sst_bytes_after_flush === null ? "" : `${fmtNum(r.sst_bytes_after_flush)} B` },
      { k: "logical_data_bytes", label: "Logical", tier: "P2", core: false, render: r => fmtBytes(r.logical_data_bytes), title: r => r.logical_data_bytes === null ? "" : `${fmtNum(r.logical_data_bytes)} B` },
      { k: "sst_bytes_after_compact", label: "SST(Compact)", tier: "P2", core: false, render: r => fmtBytes(r.sst_bytes_after_compact), title: r => r.sst_bytes_after_compact === null ? "" : `${fmtNum(r.sst_bytes_after_compact)} B` },
      { k: "live_bytes_after_flush", label: "Live(Flush)", tier: "P2", core: false, render: r => fmtBytes(r.live_bytes_after_flush), title: r => r.live_bytes_after_flush === null ? "" : `${fmtNum(r.live_bytes_after_flush)} B` },
      { k: "live_bytes_after_compact", label: "Live(Compact)", tier: "P2", core: false, render: r => fmtBytes(r.live_bytes_after_compact), title: r => r.live_bytes_after_compact === null ? "" : `${fmtNum(r.live_bytes_after_compact)} B` },
    ]
  },
  {
    id: "page_util", label: "Page Utilization", color: "#2dd4bf",
    cols: [
      { k: "allocated_bucket_pages", label: "AllocPages", tier: "P1", core: false, render: r => fmtNum(r.allocated_bucket_pages) },
      { k: "nonempty_buckets", label: "NonEmptyBkt", tier: "P1", core: false, render: r => fmtNum(r.nonempty_buckets) },
      { k: "bucket_page_util", label: "PageUtil", tier: "P0", core: true, render: r => fmtFixed(r.bucket_page_util, 4) },
      { k: "bucket_payload_ratio", label: "PayloadRatio", tier: "P0", core: true, render: r => fmtFixed(r.bucket_payload_ratio, 4) },
    ]
  },
  {
    id: "notes", label: "Notes", color: "#94a3b8", fullOnly: true,
    cols: [
      { k: "notes", label: "Notes", align: "left", core: false, cls: () => "notes-cell", render: r => escHtml(r.notes || ""), title: r => r.notes || "" },
    ]
  }
];

function groupHasData(grp) {
  if (grp.lock) return true;
  if (grp.id === "notes") return ROWS.some(r => r.notes && r.notes.length > 0);
  return grp.cols.some(c => ROWS.some(r => r[c.k] !== null && r[c.k] !== undefined));
}

let tableMode = "compact"; // "compact" (screenshot view) | "full" (all 37 cols)
const visibleGroups = new Set(COL_GROUPS.filter(g => g.lock || groupHasData(g)).map(g => g.id));
let sortKey = null, sortAsc = true;

function getSortedRows() {
  if (!sortKey) return ROWS;
  return [...ROWS].sort((a, b) => {
    const va = a[sortKey], vb = b[sortKey];
    if (va === null && vb === null) return 0;
    if (va === null) return 1;
    if (vb === null) return -1;
    if (typeof va === "number") return sortAsc ? va - vb : vb - va;
    return sortAsc ? String(va).localeCompare(String(vb)) : String(vb).localeCompare(String(va));
  });
}

function getActiveGroups() {
  const out = [];
  for (const g of COL_GROUPS) {
    if (!visibleGroups.has(g.id)) continue;
    if (tableMode === "compact" && g.fullOnly) continue;
    const cols = tableMode === "compact" ? g.cols.filter(c => c.core) : g.cols;
    if (cols.length > 0) out.push({ ...g, cols });
  }
  return out;
}

function renderGroupToggles() {
  const bar = document.getElementById("group-toggles");
  const modeHtml = `
    <div class="mode-switch">
      <button type="button" class="mode-btn ${tableMode === "compact" ? "active" : ""}" data-mode="compact">Compact View</button>
      <button type="button" class="mode-btn ${tableMode === "full" ? "active" : ""}" data-mode="full">Full 37 Cols</button>
    </div>`;
  const pillsHtml = COL_GROUPS.filter(g => !g.lock && !(tableMode === "compact" && g.fullOnly)).map(g => {
    const checked = visibleGroups.has(g.id) ? "checked" : "";
    const emptyHint = groupHasData(g) ? "" : " (all NA)";
    return `<label class="grp-pill"><input type="checkbox" data-gid="${g.id}" ${checked} /><span class="swatch" style="background:${g.color}"></span>${g.label}${emptyHint}</label>`;
  }).join("");
  bar.innerHTML = modeHtml + `<span>Layers:</span>` + pillsHtml;

  bar.querySelectorAll(".mode-btn").forEach(btn => {
    btn.addEventListener("click", () => {
      tableMode = btn.getAttribute("data-mode");
      renderGroupToggles();
      renderTable();
    });
  });
  bar.querySelectorAll("input[type=checkbox]").forEach(cb => {
    cb.addEventListener("change", () => {
      const gid = cb.getAttribute("data-gid");
      if (cb.checked) visibleGroups.add(gid); else visibleGroups.delete(gid);
      renderTable();
    });
  });
}

function renderTable() {
  const activeGroups = getActiveGroups();
  const thead = document.querySelector("#data-table thead");
  const tbody = document.querySelector("#data-table tbody");

  const grpRowHtml = activeGroups.map((g, gi) => {
    const sep = gi > 0 ? " grp-sep" : "";
    return `<th class="${sep.trim()}" colspan="${g.cols.length}" style="border-top-color:${g.color}">${g.label}</th>`;
  }).join("");

  const colRowHtml = activeGroups.map((g, gi) => g.cols.map((c, ci) => {
    const cls = [];
    if (gi > 0 && ci === 0) cls.push("grp-sep");
    if (c.sticky) cls.push("sticky-col");
    if (c.align === "left") cls.push("align-left");
    const tierTag = c.tier ? `<span class="p-tag ${c.tier.toLowerCase()}">${c.tier}</span>` : "";
    const arrow = sortKey === c.k ? (sortAsc ? " ▲" : " ▼") : "";
    return `<th class="${cls.join(" ")}" data-k="${c.k}">${c.label}${tierTag}${arrow}</th>`;
  }).join("")).join("");

  thead.innerHTML = `<tr class="group-row">${grpRowHtml}</tr><tr class="col-row">${colRowHtml}</tr>`;

  const data = getSortedRows();
  tbody.innerHTML = data.map(r => {
    const tds = activeGroups.map((g, gi) => g.cols.map((c, ci) => {
      const cls = [];
      if (gi > 0 && ci === 0) cls.push("grp-sep");
      if (c.sticky) cls.push("sticky-col");
      if (c.align === "left") cls.push("align-left");
      const extraCls = c.cls ? c.cls(r) : ((r[c.k] === null || r[c.k] === undefined) ? "num-na" : "");
      if (extraCls) cls.push(extraCls);
      const t = c.title ? c.title(r) : "";
      const titleAttr = t ? ` title="${escHtml(t)}"` : "";
      return `<td class="${cls.join(" ")}"${titleAttr}>${c.render(r)}</td>`;
    }).join("")).join("");
    return `<tr>${tds}</tr>`;
  }).join("");

  thead.querySelectorAll("tr.col-row th").forEach(th => {
    th.addEventListener("click", () => {
      const k = th.getAttribute("data-k");
      if (sortKey === k) sortAsc = !sortAsc; else { sortKey = k; sortAsc = true; }
      renderTable();
    });
  });
}

renderGroupToggles();
renderTable();
</script>
</body>
</html>
"""


def main():
    parser = argparse.ArgumentParser(description="Render TopK simulator benchmark CSVs into an offline interactive HTML report")
    parser.add_argument("--input", "-i", nargs="+", required=True, help="One or more CSV file or directory paths")
    parser.add_argument("--output", "-o", required=True, help="Output HTML file path")
    parser.add_argument("--title", "-t", default="TopK Simulator Benchmark Report", help="Report title")
    args = parser.parse_args()

    rows = load_rows(args.input)
    if not rows:
        print("Error: no data rows read from input.", file=sys.stderr)
        sys.exit(1)

    sources = ", ".join(str(Path(p)) for p in args.input)
    out_html = (
        HTML_TEMPLATE
        .replace("__TITLE__", html.escape(args.title))
        .replace("__SOURCES__", html.escape(sources))
        .replace("__ROWS_JSON__", json.dumps(rows, ensure_ascii=False))
    )

    out_path = Path(args.output)
    out_path.parent.mkdir(parents=True, exist_ok=True)
    out_path.write_text(out_html, encoding="utf-8")
    print(f"Generated HTML report: {out_path} ({len(rows)} cases)")


if __name__ == "__main__":
    main()
