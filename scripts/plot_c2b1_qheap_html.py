#!/usr/bin/env python3
"""Render C2B1_qheap CSV outputs into an offline interactive HTML report with bar + line combo charts and Pareto screening."""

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

LAYOUT_GROUPS = [
    {"key": "p512_blob", "label": "P512 + Heap-Blob (M1/H1)", "cases": ["M1", "H1"], "color": "#38bdf8"},
    {"key": "p512_idx", "label": "P512 + Heap-Slot+Idx (M3/H3)", "cases": ["M3", "H3"], "color": "#4ade80"},
    {"key": "p512_fix", "label": "P512 + Heap-Fixed (M10/H10)", "cases": ["M10", "H10"], "color": "#facc15"},
    {"key": "p2048_blob", "label": "P2048 + Heap-Blob (M4/H4)", "cases": ["M4", "H4"], "color": "#a78bfa"},
    {"key": "p2048_idx", "label": "P2048 + Heap-Slot+Idx (M6/H6)", "cases": ["M6", "H6"], "color": "#fb923c"},
    {"key": "p2048_fix", "label": "P2048 + Heap-Fixed (M11/H11)", "cases": ["M11", "H11"], "color": "#f472b6"},
]

CASE_TO_GROUP = {c: g["key"] for g in LAYOUT_GROUPS for c in g["cases"]}
FILE_RE = re.compile(r"C2B1_(P\d+)_(write-heavy|read-heavy)_([^.]+)\.csv$")


def parse_int(val: str | None) -> int | None:
    if val is None or val == "" or val == "NA":
        return None
    return int(val)


def parse_float(val: str | None) -> float | None:
    if val is None or val == "" or val == "NA":
        return None
    return float(val)


def load_rows(input_dir: Path, enc_filter: str | None = None) -> list[dict]:
    rows = []
    for path_str in sorted(glob.glob(str(input_dir / "C2B1_*.csv"))):
        name = os.path.basename(path_str)
        m = FILE_RE.match(name)
        if not m:
            continue
        point, workload, enc = m.group(1), m.group(2), m.group(3)
        if enc_filter and enc != enc_filter:
            continue
        with open(path_str, "r", encoding="utf-8", newline="") as fp:
            for rec in csv.DictReader(fp):
                notes = rec.get("notes", "") or ""
                invalid_1mib = "INVALID_1MiB" in notes
                gets = parse_int(rec.get("gets"))
                mget_keys = parse_int(rec.get("mget_keys"))
                puts = parse_int(rec.get("puts"))
                deletes = parse_int(rec.get("deletes"))
                write_bytes = parse_int(rec.get("write_bytes"))
                read_keys = (gets + mget_keys) if (gets is not None and mget_keys is not None) else None
                write_ops = (puts + deletes) if (puts is not None and deletes is not None) else None
                rows.append(
                    {
                        "file": name,
                        "point": point,
                        "workload": workload,
                        "enc": enc,
                        "case_id": rec["case_id"],
                        "algo": rec["algo"],
                        "group": CASE_TO_GROUP.get(rec["case_id"], "other"),
                        "budget": parse_int(rec.get("budget_bytes")),
                        "k": parse_int(rec.get("k")),
                        "gets": gets,
                        "mget_keys": mget_keys,
                        "read_keys": read_keys,
                        "puts": puts,
                        "deletes": deletes,
                        "write_ops": write_ops,
                        "write_bytes": write_bytes,
                        "recall": parse_float(rec.get("recall")),
                        "are": parse_float(rec.get("are")),
                        "counter_bytes": parse_int(rec.get("counter_bytes")),
                        "heap_bytes": parse_int(rec.get("heap_bytes")),
                        "invalid_1mib": invalid_1mib,
                        "notes": notes,
                    }
                )
    return rows


HTML_TEMPLATE = """<!DOCTYPE html>
<html lang="zh-CN">
<head>
<meta charset="UTF-8" />
<meta name="viewport" content="width=device-width, initial-scale=1.0" />
<title>Track B1 (C2B1_qheap) Logical Cost & Pareto Screening Report</title>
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
    --warn-soft: rgba(250, 204, 21, 0.16);
    --bad: #f87171;
    --bad-soft: rgba(248, 113, 113, 0.16);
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
  .kpi-grid {
    display: grid;
    grid-template-columns: repeat(4, minmax(0, 1fr));
    gap: 12px;
    margin-bottom: 18px;
  }
  @media (max-width: 1024px) { .kpi-grid { grid-template-columns: repeat(2, minmax(0, 1fr)); } }
  .kpi {
    background: var(--card);
    border: 1px solid var(--border);
    border-radius: 10px;
    padding: 12px 14px;
  }
  .kpi .title { font-size: 12px; color: var(--muted); }
  .kpi .val { font-size: 20px; font-weight: 700; margin: 4px 0 2px; font-variant-numeric: tabular-nums; }
  .kpi .sub { font-size: 12px; color: var(--muted); }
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
  .legend { display: flex; flex-wrap: wrap; gap: 8px; align-items: center; }
  .legend-btn, .scale-btn {
    display: inline-flex;
    align-items: center;
    gap: 6px;
    padding: 5px 10px;
    border-radius: 999px;
    border: 1px solid var(--border);
    background: var(--card-alt);
    color: var(--text);
    font-size: 12px;
    cursor: pointer;
    user-select: none;
  }
  .legend-btn.muted { opacity: 0.32; }
  .scale-btn.active { border-color: var(--accent); color: var(--accent); background: rgba(56, 189, 248, 0.14); }
  .swatch { display: inline-block; width: 10px; height: 10px; border-radius: 2px; }
  .chart-guide { font-size: 12px; color: var(--muted); display: flex; flex-wrap: wrap; gap: 12px; align-items: center; }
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
  .badge {
    display: inline-block;
    padding: 2px 7px;
    border-radius: 999px;
    font-size: 11px;
    font-weight: 600;
    margin: 1px 2px;
  }
  .badge-front { background: var(--ok-soft); color: var(--ok); }
  .badge-dom { background: rgba(148, 163, 184, 0.14); color: var(--muted); }
  .badge-inv { background: var(--bad-soft); color: var(--bad); }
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
</style>
</head>
<body>
<div class="container">
  <header>
    <div>
      <h1>Track B1 (C2B1_qheap) Logical Cost &amp; Pareto Screening: Bar (WriteBytes) + Line (ReadKeys)</h1>
      <div class="meta">
        <span>Source: <code>__INPUT_DIR__</code> (<strong id="row-count">0</strong> records)</span>
        <span>Fixed params: <code>budget=64 KiB</code>, <code>commands=200,000</code>, <code>warmup=20,000</code>, <code>universe=100,000</code>, <code>alpha=1.0</code></span>
        <span>Pareto objectives (minimize all): <code>write_bytes</code>, <code>gets + mget_keys</code>, <code>puts + deletes</code></span>
      </div>
    </div>
    <div class="pill">P1–P6 × 2 Workloads × 12 Layouts</div>
  </header>

  <section class="kpi-grid" id="kpi-grid"></section>

  <section class="toolbar">
    <div class="legend" id="legend"></div>
    <div class="chart-guide">
      <span>Bar (left axis): <code>write_bytes (MiB)</code></span>
      <span>Line (right axis): <code>gets + mget_keys</code> (solid: 512 B page, dashed: 2048 B page)</span>
      <button class="scale-btn active" id="btn-log">Log Scale</button>
      <button class="scale-btn" id="btn-lin">Linear Scale</button>
    </div>
  </section>

  <section class="grid-2" id="charts-grid"></section>

  <section class="card">
    <h2>1. Pareto Front Matrix (Non-Dominated Layouts per Point)</h2>
    <div class="desc">Only layouts not simultaneously dominated on <code>write_bytes</code>, <code>gets + mget_keys</code>, and <code>puts + deletes</code> advance to Track B2 (RocksDB).</div>
    <div class="table-wrap">
      <table id="pareto-table"></table>
    </div>
  </section>

  <section class="card">
    <h2>2. Full Detail Table</h2>
    <div class="filters">
      <label>Algorithm:
        <select id="f-algo">
          <option value="all">All</option>
          <option value="CC">CC</option>
          <option value="HK">HK</option>
        </select>
      </label>
      <label>Workload:
        <select id="f-wl">
          <option value="all">All</option>
          <option value="write-heavy">write-heavy</option>
          <option value="read-heavy">read-heavy</option>
        </select>
      </label>
      <label>Point:
        <select id="f-pt"><option value="all">All</option></select>
      </label>
      <label>Encoding:
        <select id="f-enc"><option value="all">All</option></select>
      </label>
      <label><input type="checkbox" id="f-front-only" /> Pareto front only</label>
    </div>
    <div class="table-wrap">
      <table>
        <thead>
          <tr>
            <th>Case</th>
            <th>Algo</th>
            <th>Point</th>
            <th>Workload</th>
            <th>Encoding</th>
            <th>WriteBytes (MiB)</th>
            <th>Gets</th>
            <th>MGetKeys</th>
            <th>ReadKeys</th>
            <th>Puts + Deletes</th>
            <th>HeapBytes</th>
            <th>Pareto Status</th>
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
const GROUPS = __GROUPS_JSON__;

let useLog = true;
const activeGroups = new Set(GROUPS.map((g) => g.key));
const groupMeta = new Map(GROUPS.map((g) => [g.key, g]));
const encs = [...new Set(ROWS.map((r) => r.enc))].sort();
const primaryEnc = encs.includes("12b4") ? "12b4" : encs[0];

const fmtInt = (n) => (n === null || n === undefined ? "NA" : n.toLocaleString("en-US"));
const fmtMiB = (b) => (b === null || b === undefined ? "NA" : (b / (1024 * 1024)).toFixed(2));
const fmtCompact = (n) => {
  if (n >= 1e9) return (n / 1e9).toFixed(1) + "G";
  if (n >= 1e6) return (n / 1e6).toFixed(1) + "M";
  if (n >= 1e3) return (n / 1e3).toFixed(0) + "K";
  return String(Math.round(n));
};

// Compute Pareto frontier per (algo, workload, point, enc)
function computePareto(rows) {
  const buckets = new Map();
  rows.forEach((r) => {
    const key = `${r.algo}_${r.workload}_${r.point}_${r.enc}`;
    if (!buckets.has(key)) buckets.set(key, []);
    buckets.get(key).push(r);
  });
  buckets.forEach((list) => {
    const valid = list.filter((r) => !r.invalid_1mib && r.write_bytes !== null);
    valid.forEach((a) => {
      let dominatedBy = null;
      for (const b of valid) {
        if (b === a) continue;
        const leAll =
          b.write_bytes <= a.write_bytes &&
          b.read_keys <= a.read_keys &&
          b.write_ops <= a.write_ops;
        const ltAny =
          b.write_bytes < a.write_bytes ||
          b.read_keys < a.read_keys ||
          b.write_ops < a.write_ops;
        if (leAll && ltAny) {
          dominatedBy = b.case_id;
          break;
        }
      }
      a.pareto = dominatedBy === null;
      a.dominated_by = dominatedBy;
    });
    list.filter((r) => r.invalid_1mib).forEach((r) => {
      r.pareto = false;
      r.dominated_by = "INVALID_1MiB";
    });
  });
}

computePareto(ROWS);
document.getElementById("row-count").textContent = String(ROWS.length);

// 1. KPI cards
const kpiGrid = document.getElementById("kpi-grid");
const primaryRows = ROWS.filter((r) => r.enc === primaryEnc);
const invCount = primaryRows.filter((r) => r.invalid_1mib).length;
const ccFrontSet = [...new Set(primaryRows.filter((r) => r.algo === "CC" && r.pareto).map((r) => r.case_id))];
const hkFrontSet = [...new Set(primaryRows.filter((r) => r.algo === "HK" && r.pareto).map((r) => r.case_id))];
const allCases = [...new Set(primaryRows.map((r) => r.case_id))];
const pruned = allCases.filter((c) => !ccFrontSet.includes(c) && !hkFrontSet.includes(c));

[
  { title: "Valid / INVALID_1MiB", val: `${primaryRows.length - invCount} / ${invCount}`, sub: `Primary encoding: ${primaryEnc}`, color: invCount === 0 ? "var(--ok)" : "var(--bad)" },
  { title: "CC Retained Pareto Layouts", val: ccFrontSet.length ? ccFrontSet.join(", ") : "None", sub: "Union across P1-P6 x 2 workloads", color: "var(--accent)" },
  { title: "HK Retained Pareto Layouts", val: hkFrontSet.length ? hkFrontSet.join(", ") : "None", sub: "Union across P1-P6 x 2 workloads", color: "var(--warn)" },
  { title: "Dominated Across All Points (Prunable)", val: pruned.length ? pruned.join(", ") : "None", sub: "Never on Pareto front across all 12 points", color: pruned.length ? "var(--ok)" : "var(--muted)" }
].forEach((k) => {
  const el = document.createElement("div");
  el.className = "kpi";
  el.innerHTML = `<div class="title">${k.title}</div><div class="val" style="color:${k.color};font-size:17px">${k.val}</div><div class="sub">${k.sub}</div>`;
  kpiGrid.appendChild(el);
});

// 2. Legend & scale toggles
const legendEl = document.getElementById("legend");
function renderLegend() {
  legendEl.innerHTML = "";
  GROUPS.forEach((g) => {
    const btn = document.createElement("button");
    btn.className = "legend-btn" + (activeGroups.has(g.key) ? "" : " muted");
    btn.innerHTML = `<span class="swatch" style="background:${g.color}"></span>${g.label}`;
    btn.onclick = () => {
      if (activeGroups.has(g.key)) {
        if (activeGroups.size > 1) activeGroups.delete(g.key);
      } else {
        activeGroups.add(g.key);
      }
      renderLegend();
      renderCharts();
    };
    legendEl.appendChild(btn);
  });
}

const btnLog = document.getElementById("btn-log");
const btnLin = document.getElementById("btn-lin");
btnLog.onclick = () => { useLog = true; btnLog.classList.add("active"); btnLin.classList.remove("active"); renderCharts(); };
btnLin.onclick = () => { useLog = false; btnLin.classList.add("active"); btnLog.classList.remove("active"); renderCharts(); };

// 3. Combo charts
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

function buildComboSvg(algo, wl) {
  const panelRows = primaryRows.filter((r) => r.algo === algo && r.workload === wl && !r.invalid_1mib && r.write_bytes !== null);
  const visGroups = GROUPS.filter((g) => activeGroups.has(g.key));
  const byPtGrp = new Map(panelRows.map((r) => [`${r.point}_${r.group}`, r]));

  const W = 660, H = 315;
  const ml = 56, mr = 58, mt = 20, mb = 44;
  const pw = W - ml - mr;
  const ph = H - mt - mb;

  const wbVals = panelRows.filter((r) => activeGroups.has(r.group)).map((r) => r.write_bytes / (1024 * 1024));
  const rkVals = panelRows.filter((r) => activeGroups.has(r.group)).map((r) => r.read_keys);
  const maxWb = Math.max(10, ...wbVals);
  const minWb = Math.max(0.5, Math.min(...wbVals, 1));
  const maxRk = Math.max(1e5, ...rkVals);
  const minRk = Math.max(1e4, Math.min(...rkVals, 1e5));

  const logMinWb = Math.floor(Math.log10(minWb));
  const logMaxWb = Math.ceil(Math.log10(maxWb * 1.15));
  const logMinRk = Math.floor(Math.log10(minRk));
  const logMaxRk = Math.ceil(Math.log10(maxRk * 1.15));

  const yWb = (mib) => {
    if (useLog) {
      const lv = Math.log10(Math.max(Math.pow(10, logMinWb), mib));
      return mt + ph * (1 - (lv - logMinWb) / Math.max(1, logMaxWb - logMinWb));
    }
    return mt + ph * (1 - mib / (maxWb * 1.1));
  };
  const yRk = (rk) => {
    if (useLog) {
      const lv = Math.log10(Math.max(Math.pow(10, logMinRk), rk));
      return mt + ph * (1 - (lv - logMinRk) / Math.max(1, logMaxRk - logMinRk));
    }
    return mt + ph * (1 - rk / (maxRk * 1.1));
  };

  let svg = `<svg viewBox="0 0 ${W} ${H}" xmlns="http://www.w3.org/2000/svg">`;

  // Left axis ticks (WriteBytes MiB)
  if (useLog) {
    for (let e = logMinWb; e <= logMaxWb; e++) {
      const v = Math.pow(10, e);
      const y = yWb(v);
      svg += `<line x1="${ml}" y1="${y}" x2="${W - mr}" y2="${y}" stroke="#334155" stroke-width="1" opacity="0.55" />`;
      svg += `<text x="${ml - 8}" y="${y + 4}" text-anchor="end" fill="#94a3b8" font-size="10.5">${v >= 1000 ? (v / 1000) + "K" : v}</text>`;
    }
    for (let e = logMinRk; e <= logMaxRk; e++) {
      const v = Math.pow(10, e);
      const y = yRk(v);
      svg += `<line x1="${W - mr}" y1="${y}" x2="${W - mr + 5}" y2="${y}" stroke="#64748b" stroke-width="1" />`;
      svg += `<text x="${W - mr + 8}" y="${y + 4}" text-anchor="start" fill="#94a3b8" font-size="10.5">${fmtCompact(v)}</text>`;
    }
  } else {
    for (let i = 0; i <= 4; i++) {
      const vWb = (maxWb * 1.1 * i) / 4;
      const y = mt + ph * (1 - i / 4);
      svg += `<line x1="${ml}" y1="${y}" x2="${W - mr}" y2="${y}" stroke="#334155" stroke-width="1" opacity="0.55" />`;
      svg += `<text x="${ml - 8}" y="${y + 4}" text-anchor="end" fill="#94a3b8" font-size="10.5">${Math.round(vWb)}</text>`;
      const vRk = (maxRk * 1.1 * i) / 4;
      svg += `<text x="${W - mr + 8}" y="${y + 4}" text-anchor="start" fill="#94a3b8" font-size="10.5">${fmtCompact(vRk)}</text>`;
    }
  }

  svg += `<text x="14" y="${mt + ph / 2}" text-anchor="middle" fill="#cbd5e1" font-size="11" transform="rotate(-90 14 ${mt + ph / 2})">WriteBytes MiB (bar)</text>`;
  svg += `<text x="${W - 10}" y="${mt + ph / 2}" text-anchor="middle" fill="#cbd5e1" font-size="11" transform="rotate(90 ${W - 10} ${mt + ph / 2})">ReadKeys (line)</text>`;

  const groupW = pw / POINTS.length;
  const barAreaW = groupW - 14;
  const barW = Math.min(13, barAreaW / Math.max(visGroups.length, 1) - 1.5);
  const totalBarsW = visGroups.length * barW + Math.max(0, visGroups.length - 1) * 1.5;

  POINTS.forEach((pt, pi) => {
    const gx = ml + pi * groupW;
    const cx = gx + groupW / 2;
    svg += `<text x="${cx}" y="${H - 22}" text-anchor="middle" fill="#cbd5e1" font-size="11">${pt.id}</text>`;
    svg += `<text x="${cx}" y="${H - 8}" text-anchor="middle" fill="#64748b" font-size="9.5">k=${pt.k},${pt.item_len}B</text>`;

    const startX = cx - totalBarsW / 2;
    visGroups.forEach((g, gi) => {
      const r = byPtGrp.get(`${pt.id}_${g.key}`);
      if (!r) return;
      const mib = r.write_bytes / (1024 * 1024);
      const bx = startX + gi * (barW + 1.5);
      const by = yWb(mib);
      const bh = Math.max(1, mt + ph - by);
      const status = r.pareto ? "Pareto Front" : `Dominated by ${r.dominated_by}`;
      const tip = `${r.case_id} (${g.label}) | ${pt.label} | ${wl}\\nWriteBytes: ${fmtMiB(r.write_bytes)} MiB (${fmtInt(r.write_bytes)} B)\\nReadKeys: ${fmtInt(r.read_keys)} (Gets ${fmtInt(r.gets)} + MGetKeys ${fmtInt(r.mget_keys)})\\nPuts+Deletes: ${fmtInt(r.write_ops)}\\nStatus: ${status}`;
      svg += `<rect x="${bx}" y="${by}" width="${barW}" height="${bh}" rx="1.5" fill="${g.color}" fill-opacity="0.34" stroke="${g.color}" stroke-width="1" data-tip="${tip}" class="hover-target" />`;
    });
  });

  const orderedLineGroups = [
    ...visGroups.filter((g) => g.key.startsWith("p2048_")),
    ...visGroups.filter((g) => !g.key.startsWith("p2048_"))
  ];
  orderedLineGroups.forEach((g) => {
    const gi = visGroups.findIndex((x) => x.key === g.key);
    const isDashed = g.key.startsWith("p2048_");
    const pts = [];
    POINTS.forEach((pt, pi) => {
      const r = byPtGrp.get(`${pt.id}_${g.key}`);
      if (!r) return;
      const gx = ml + pi * groupW;
      const groupCx = gx + groupW / 2;
      const startX = groupCx - totalBarsW / 2;
      const cx = startX + gi * (barW + 1.5) + barW / 2;
      const cy = yRk(r.read_keys);
      pts.push({ cx, cy, r, pt });
    });
    if (pts.length > 1) {
      const d = pts.map((p, i) => `${i === 0 ? "M" : "L"}${p.cx.toFixed(1)},${p.cy.toFixed(1)}`).join(" ");
      svg += `<path d="${d}" fill="none" stroke="${g.color}" stroke-width="${isDashed ? "1.8" : "2.2"}" ${isDashed ? 'stroke-dasharray="5,4"' : ""} stroke-linejoin="round" />`;
    }
    pts.forEach((p) => {
      const status = p.r.pareto ? "Pareto Front" : `Dominated by ${p.r.dominated_by}`;
      const tip = `${p.r.case_id} (${g.label}) | ${p.pt.label} | ${wl}\\nWriteBytes: ${fmtMiB(p.r.write_bytes)} MiB\\nReadKeys: ${fmtInt(p.r.read_keys)}\\nPuts+Deletes: ${fmtInt(p.r.write_ops)}\\nStatus: ${status}`;
      svg += `<circle cx="${p.cx.toFixed(1)}" cy="${p.cy.toFixed(1)}" r="${isDashed ? "3.4" : "4.0"}" fill="#0f172a" stroke="${g.color}" stroke-width="2" data-tip="${tip}" class="hover-target" />`;
    });
  });

  svg += `<line x1="${ml}" y1="${mt + ph}" x2="${W - mr}" y2="${mt + ph}" stroke="#475569" stroke-width="1.2" />`;
  svg += `</svg>`;
  return svg;
}

const chartsGrid = document.getElementById("charts-grid");
function renderCharts() {
  chartsGrid.innerHTML = "";
  [
    { algo: "CC", wl: "write-heavy", title: "CC · write-heavy (90% ADD)" },
    { algo: "CC", wl: "read-heavy", title: "CC · read-heavy (10% ADD)" },
    { algo: "HK", wl: "write-heavy", title: "HK · write-heavy (90% ADD)" },
    { algo: "HK", wl: "read-heavy", title: "HK · read-heavy (10% ADD)" }
  ].forEach((panel) => {
    const card = document.createElement("div");
    card.className = "card";
    card.innerHTML = `
      <h2>${panel.title}</h2>
      <div class="desc">X-axis increases along <code>Q_heap</code> from <code>P1</code> (0.3 KiB) to <code>P6</code> (275 KiB); lower bars and lines are better.</div>
      ${buildComboSvg(panel.algo, panel.wl)}
    `;
    chartsGrid.appendChild(card);
  });
  document.querySelectorAll(".hover-target").forEach((el) => {
    el.addEventListener("mousemove", (e) => showTip(e, el.getAttribute("data-tip").replace(/\\\\n/g, "\\n")));
    el.addEventListener("mouseleave", hideTip);
  });
}

// 4. Pareto matrix table
const paretoTable = document.getElementById("pareto-table");
let pHtml = `<thead><tr><th>Point</th><th style="text-align:left">CC write-heavy Front</th><th style="text-align:left">CC read-heavy Front</th><th style="text-align:left">HK write-heavy Front</th><th style="text-align:left">HK read-heavy Front</th></tr></thead><tbody>`;
POINTS.forEach((pt) => {
  const cells = [
    ["CC", "write-heavy"],
    ["CC", "read-heavy"],
    ["HK", "write-heavy"],
    ["HK", "read-heavy"]
  ].map(([algo, wl]) => {
    const front = primaryRows.filter((r) => r.algo === algo && r.workload === wl && r.point === pt.id && r.pareto);
    if (!front.length) return `<span class="badge badge-dom">No data</span>`;
    return front.map((r) => {
      const gm = groupMeta.get(r.group) || { color: "#94a3b8" };
      return `<span class="badge" style="background:${gm.color}26;color:${gm.color};border:1px solid ${gm.color}66">${r.case_id}</span>`;
    }).join("");
  });
  pHtml += `<tr><td><strong>${pt.label}</strong></td>${cells.map((c) => `<td style="text-align:left">${c}</td>`).join("")}</tr>`;
});
pHtml += `</tbody>`;
paretoTable.innerHTML = pHtml;

// 5. Detail table
const fAlgo = document.getElementById("f-algo");
const fWl = document.getElementById("f-wl");
const fPt = document.getElementById("f-pt");
const fEnc = document.getElementById("f-enc");
const fFront = document.getElementById("f-front-only");

POINTS.forEach((pt) => { fPt.innerHTML += `<option value="${pt.id}">${pt.label}</option>`; });
encs.forEach((e) => { fEnc.innerHTML += `<option value="${e}">${e}</option>`; });

const ptOrder = new Map(POINTS.map((p, i) => [p.id, i]));
const detailTbody = document.getElementById("detail-tbody");
function renderTable() {
  const filtered = ROWS.filter((r) => {
    if (fAlgo.value !== "all" && r.algo !== fAlgo.value) return false;
    if (fWl.value !== "all" && r.workload !== fWl.value) return false;
    if (fPt.value !== "all" && r.point !== fPt.value) return false;
    if (fEnc.value !== "all" && r.enc !== fEnc.value) return false;
    if (fFront.checked && !r.pareto) return false;
    return true;
  }).sort((a, b) => (ptOrder.get(a.point) ?? 99) - (ptOrder.get(b.point) ?? 99) || a.workload.localeCompare(b.workload) || a.algo.localeCompare(b.algo) || a.case_id.localeCompare(b.case_id));

  detailTbody.innerHTML = filtered.map((r) => {
    const gm = groupMeta.get(r.group) || { color: "#94a3b8" };
    const statusHtml = r.invalid_1mib
      ? `<span class="badge badge-inv">INVALID_1MiB</span>`
      : r.pareto
        ? `<span class="badge badge-front">Pareto Front</span>`
        : `<span class="badge badge-dom">Dominated by ${r.dominated_by}</span>`;
    return `
      <tr>
        <td><span class="swatch" style="background:${gm.color}"></span><strong>${r.case_id}</strong></td>
        <td>${r.algo}</td>
        <td>${r.point}</td>
        <td>${r.workload}</td>
        <td>${r.enc}</td>
        <td>${fmtMiB(r.write_bytes)}</td>
        <td>${fmtInt(r.gets)}</td>
        <td>${fmtInt(r.mget_keys)}</td>
        <td>${fmtInt(r.read_keys)}</td>
        <td>${fmtInt(r.write_ops)}</td>
        <td>${fmtInt(r.heap_bytes)}</td>
        <td>${statusHtml}</td>
      </tr>
    `;
  }).join("");
}

[fAlgo, fWl, fPt, fEnc, fFront].forEach((el) => el.addEventListener("change", renderTable));

renderLegend();
renderCharts();
renderTable();
</script>
</body>
</html>
"""


def main() -> None:
    parser = argparse.ArgumentParser(description="Render C2B1_qheap CSV files into a bar+line Pareto HTML report.")
    parser.add_argument(
        "--input-dir",
        default="current-data/C2B1_qheap",
        help="Directory containing C2B1_*.csv files",
    )
    parser.add_argument(
        "--out",
        default=None,
        help="Output HTML path (default: <input-dir>/C2B1_qheap_report.html)",
    )
    parser.add_argument("--enc", default=None, help="Optional encoding tag filter (e.g. 12b4)")
    args = parser.parse_args()

    input_dir = Path(args.input_dir)
    rows = load_rows(input_dir, args.enc)
    if not rows:
        raise SystemExit(f"No C2B1_*.csv files found in {input_dir}")

    out_path = Path(args.out) if args.out else input_dir / "C2B1_qheap_report.html"
    html = (
        HTML_TEMPLATE.replace("__INPUT_DIR__", str(input_dir))
        .replace("__DATA_JSON__", json.dumps(rows, ensure_ascii=False))
        .replace("__POINTS_JSON__", json.dumps(POINTS, ensure_ascii=False))
        .replace("__GROUPS_JSON__", json.dumps(LAYOUT_GROUPS, ensure_ascii=False))
    )
    out_path.parent.mkdir(parents=True, exist_ok=True)
    out_path.write_text(html, encoding="utf-8")
    print(f"Wrote {out_path} ({len(rows)} rows)")


if __name__ == "__main__":
    main()
