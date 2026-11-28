#!/usr/bin/env python3
"""Render C2A_alpha CSV outputs into an offline interactive HTML report with bar + line combo charts."""

from __future__ import annotations

import argparse
import csv
import glob
import json
import os
import re
from pathlib import Path

SCHEMES = [
    {"id": "H1", "label": "HK (H1)", "color": "#fb923c"},
    {"id": "M1_12b4", "label": "CC 12b4", "color": "#38bdf8"},
    {"id": "M1_8b", "label": "CC 8b", "color": "#a78bfa"},
    {"id": "M1_16b-narrow", "label": "CC 16b-narrow", "color": "#facc15"},
    {"id": "M1_16b", "label": "CC 16b", "color": "#f472b6"},
    {"id": "M1_16b4", "label": "CC 16b4", "color": "#4ade80"},
    {"id": "M1_16b4-24", "label": "CC 16b4-24", "color": "#2dd4bf"},
]

HK_RE = re.compile(r"C2A_alpha_u(\d+)_a([0-9.]+)_H1\.csv$")
CC_RE = re.compile(r"C2A_alpha_u(\d+)_a([0-9.]+)_M1_([^_]+)_ml(\d+)\.csv$")


def load_rows(input_dir: Path) -> list[dict]:
    rows = []
    for path_str in sorted(glob.glob(str(input_dir / "C2A_alpha_*.csv"))):
        name = os.path.basename(path_str)
        m_hk = HK_RE.match(name)
        m_cc = CC_RE.match(name)
        if m_hk:
            universe = int(m_hk.group(1))
            alpha = float(m_hk.group(2))
            scheme = "H1"
            ml = -1
        elif m_cc:
            universe = int(m_cc.group(1))
            alpha = float(m_cc.group(2))
            scheme = f"M1_{m_cc.group(3)}"
            ml = int(m_cc.group(4))
        else:
            continue

        with open(path_str, "r", encoding="utf-8", newline="") as fp:
            reader = csv.DictReader(fp)
            rec = next(reader, None)
            if rec is None:
                continue

        rows.append(
            {
                "file": name,
                "universe": universe,
                "alpha": alpha,
                "scheme": scheme,
                "ml": ml,
                "case_id": rec["case_id"],
                "algo": rec["algo"],
                "budget": int(rec["budget_bytes"]),
                "k": int(rec["k"]),
                "commands": int(rec["commands"]),
                "measured": int(rec["measured"]),
                "gets": int(rec["gets"]),
                "mget_keys": int(rec["mget_keys"]),
                "puts": int(rec["puts"]),
                "write_bytes": int(rec["write_bytes"]),
                "recall": float(rec["recall"]),
                "precision": float(rec["precision"]),
                "are": float(rec["are"]),
                "counter_bytes": int(rec["counter_bytes"]),
                "heap_bytes": int(rec["heap_bytes"]),
            }
        )
    return rows


HTML_TEMPLATE = """<!DOCTYPE html>
<html lang="zh-CN">
<head>
<meta charset="UTF-8" />
<meta name="viewport" content="width=device-width, initial-scale=1.0" />
<title>Track A (C2A_alpha) Skewness & maxloop Report: Bar + Line</title>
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
  .container { max-width: 1440px; margin: 0 auto; }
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
    grid-template-columns: repeat(5, minmax(0, 1fr));
    gap: 12px;
    margin-bottom: 18px;
  }
  @media (max-width: 1080px) { .kpi-grid { grid-template-columns: repeat(2, minmax(0, 1fr)); } }
  .kpi {
    background: var(--card);
    border: 1px solid var(--border);
    border-radius: 10px;
    padding: 12px 14px;
  }
  .kpi .title { font-size: 12px; color: var(--muted); display: flex; align-items: center; gap: 6px; }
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
  .legend { display: flex; flex-wrap: wrap; gap: 10px; align-items: center; }
  .legend-btn {
    display: inline-flex;
    align-items: center;
    gap: 6px;
    padding: 5px 10px;
    border-radius: 999px;
    border: 1px solid var(--border);
    background: var(--card-alt);
    color: var(--text);
    font-size: 12.5px;
    cursor: pointer;
    user-select: none;
    transition: opacity 0.15s ease, border-color 0.15s ease;
  }
  .legend-btn.muted { opacity: 0.35; }
  .legend-btn:hover { border-color: #64748b; }
  .swatch { display: inline-block; width: 10px; height: 10px; border-radius: 2px; }
  .chart-guide { font-size: 12.5px; color: var(--muted); display: flex; flex-wrap: wrap; gap: 14px; align-items: center; }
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
  .badge-pass { background: var(--ok-soft); color: var(--ok); }
  .badge-fail { background: var(--bad-soft); color: var(--bad); }
  .badge-none { background: rgba(148, 163, 184, 0.14); color: var(--muted); }
  .filters { display: flex; flex-wrap: wrap; gap: 10px; margin-bottom: 12px; align-items: center; font-size: 12.5px; }
  select, input[type="checkbox"] { cursor: pointer; }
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
      <h1>Track A (C2A_alpha) Skewness &amp; maxloop Report: Bar (Recall) + Line (ARE)</h1>
      <div class="meta">
        <span>Source: <code>__INPUT_DIR__</code> (<strong id="row-count">0</strong> CSV files)</span>
        <span>Fixed params: <code>budget=64 KiB</code>, <code>commands=1,000,000</code>, <code>warmup=100,000</code>, <code>k=100</code></span>
        <span>Pass criteria: <code>Recall &gt;= __RECALL_MIN__</code> and <code>ARE &lt;= __ARE_MAX__</code></span>
      </div>
    </div>
    <div class="pill">2 Universes × 3 Alphas × (HK + 4 CC × 2 maxloop)</div>
  </header>

  <section class="kpi-grid" id="kpi-grid"></section>

  <section class="toolbar">
    <div class="legend" id="legend"></div>
    <div class="chart-guide">
      <span>Bar (left axis): <code>Recall</code> (green dashed = <code>__RECALL_MIN__</code>)</span>
      <span>Line (right log axis): <code>ARE</code> (red dashed = <code>__ARE_MAX__</code>)</span>
      <span>Click legend items to toggle individual schemes</span>
    </div>
  </section>

  <section class="grid-2" id="charts-grid"></section>

  <section class="card">
    <h2>1. Pass Matrix (<code>Recall &gt;= __RECALL_MIN__</code> and <code>ARE &lt;= __ARE_MAX__</code>)</h2>
    <div class="desc">Compares passing schemes for <code>cc-maxloop = 0</code> vs <code>cc-maxloop = 1</code> across <code>(universe, alpha)</code> (with <code>HK (H1)</code> baseline).</div>
    <div class="table-wrap">
      <table id="matrix-table"></table>
    </div>
  </section>

  <section class="card">
    <h2>2. Gain and Cost Delta of <code>cc-maxloop = 1</code> vs <code>0</code></h2>
    <div class="desc">Shows changes in <code>Recall</code>, <code>ARE</code>, and logical I/O (<code>gets</code>, <code>puts</code>, <code>write_bytes</code>) when enabling <code>maxloop = 1</code>.</div>
    <div class="table-wrap">
      <table>
        <thead>
          <tr>
            <th>Universe</th>
            <th>Alpha</th>
            <th>CC Encoding</th>
            <th>Recall (ml0 → ml1)</th>
            <th>ARE (ml0 → ml1)</th>
            <th>ΔGets</th>
            <th>ΔPuts</th>
            <th>ΔWriteBytes</th>
            <th>Verdict Change</th>
          </tr>
        </thead>
        <tbody id="delta-tbody"></tbody>
      </table>
    </div>
  </section>

  <section class="card">
    <h2>3. Full Detail Table</h2>
    <div class="filters">
      <label>Universe:
        <select id="f-universe"><option value="all">All</option></select>
      </label>
      <label>Alpha:
        <select id="f-alpha"><option value="all">All</option></select>
      </label>
      <label>Scheme:
        <select id="f-scheme"><option value="all">All</option></select>
      </label>
      <label>maxloop:
        <select id="f-ml">
          <option value="all">All</option>
          <option value="-1">NA (HK)</option>
          <option value="0">0</option>
          <option value="1">1</option>
        </select>
      </label>
      <label><input type="checkbox" id="f-pass-only" /> Passing only</label>
    </div>
    <div class="table-wrap">
      <table>
        <thead>
          <tr>
            <th>Scheme</th>
            <th>maxloop</th>
            <th>Universe</th>
            <th>Alpha</th>
            <th>Recall</th>
            <th>Precision</th>
            <th>ARE</th>
            <th>Status</th>
            <th>Gets</th>
            <th>MGetKeys</th>
            <th>Puts</th>
            <th>WriteBytes</th>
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
const SCHEMES = __SCHEMES_JSON__;
const RECALL_MIN = __RECALL_MIN__;
const ARE_MAX = __ARE_MAX__;

const activeSchemes = new Set(SCHEMES.map((s) => s.id));
const universes = [...new Set(ROWS.map((r) => r.universe))].sort((a, b) => a - b);
const alphas = [...new Set(ROWS.map((r) => r.alpha))].sort((a, b) => a - b);
const mls = [0, 1];

const byKey = new Map(ROWS.map((r) => [`${r.universe}_${r.alpha}_${r.scheme}_${r.ml}`, r]));
const getRow = (u, a, scheme, ml) => byKey.get(`${u}_${a}_${scheme}_${scheme === "H1" ? -1 : ml}`);

const isPass = (r) => r.recall >= RECALL_MIN && r.are <= ARE_MAX;
const fmtInt = (n) => n.toLocaleString("en-US");
const fmtUniv = (u) => (u >= 1000000 ? `${u / 1000000}M` : `${u / 1000}K`);
const fmtAre = (v) => {
  if (v === 0) return "0.0000";
  if (v < 0.01) return v.toFixed(4);
  if (v < 10) return v.toFixed(3);
  return v.toFixed(1);
};
const fmtPctDelta = (v1, v0) => {
  if (!v0) return "0.0%";
  const d = ((v1 - v0) / v0) * 100;
  return `${d >= 0 ? "+" : ""}${d.toFixed(2)}%`;
};

document.getElementById("row-count").textContent = String(ROWS.length);

// 1. KPI cards
const kpiGrid = document.getElementById("kpi-grid");
const totalPairs = universes.length * alphas.length;
SCHEMES.forEach((s) => {
  const el = document.createElement("div");
  el.className = "kpi";
  if (s.id === "H1") {
    const sRows = ROWS.filter((r) => r.scheme === "H1");
    const pass = sRows.filter(isPass).length;
    el.innerHTML = `
      <div class="title"><span class="swatch" style="background:${s.color}"></span>${s.label}</div>
      <div class="val" style="color:${pass === sRows.length && pass > 0 ? "var(--ok)" : "var(--warn)"}">${pass} / ${sRows.length}</div>
      <div class="sub">Across ${universes.length} universes x ${alphas.length} alphas</div>
    `;
  } else {
    const r0 = ROWS.filter((r) => r.scheme === s.id && r.ml === 0);
    const r1 = ROWS.filter((r) => r.scheme === s.id && r.ml === 1);
    const p0 = r0.filter(isPass).length;
    const p1 = r1.filter(isPass).length;
    const best = Math.max(p0, p1);
    el.innerHTML = `
      <div class="title"><span class="swatch" style="background:${s.color}"></span>${s.label}</div>
      <div class="val" style="color:${best >= totalPairs && best > 0 ? "var(--ok)" : best > 0 ? "var(--warn)" : "var(--bad)"}">ml0: ${p0}/${r0.length} · ml1: ${p1}/${r1.length}</div>
      <div class="sub">Criteria: Recall >= ${RECALL_MIN}, ARE <= ${ARE_MAX}</div>
    `;
  }
  kpiGrid.appendChild(el);
});

// 2. Legend toggles
const legendEl = document.getElementById("legend");
function renderLegend() {
  legendEl.innerHTML = "";
  SCHEMES.forEach((s) => {
    const btn = document.createElement("button");
    btn.className = "legend-btn" + (activeSchemes.has(s.id) ? "" : " muted");
    btn.innerHTML = `<span class="swatch" style="background:${s.color}"></span>${s.label}`;
    btn.onclick = () => {
      if (activeSchemes.has(s.id)) {
        if (activeSchemes.size > 1) activeSchemes.delete(s.id);
      } else {
        activeSchemes.add(s.id);
      }
      renderLegend();
      renderCharts();
    };
    legendEl.appendChild(btn);
  });
}

// 3. Combo charts (Grouped Bar for Recall + Log Line for ARE)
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

const ARE_LOG_MIN = -4;
const ARE_LOG_MAX = 4.3;
function areToNorm(are) {
  const clamped = Math.max(1e-4, Math.min(20000, are));
  const lv = Math.log10(clamped);
  return (lv - ARE_LOG_MIN) / (ARE_LOG_MAX - ARE_LOG_MIN);
}

function buildComboSvg(u, ml) {
  const W = 640, H = 300;
  const mlPad = 48, mrPad = 58, mt = 20, mb = 40;
  const pw = W - mlPad - mrPad;
  const ph = H - mt - mb;
  const visSchemes = SCHEMES.filter((s) => activeSchemes.has(s.id));
  const groupW = pw / Math.max(alphas.length, 1);
  const innerPad = 24;
  const barAreaW = groupW - innerPad * 2;
  const barW = Math.min(24, barAreaW / Math.max(visSchemes.length, 1) - 3);
  const totalBarsW = visSchemes.length * barW + Math.max(0, visSchemes.length - 1) * 3;

  const yRecall = (v) => mt + ph * (1 - Math.max(0, Math.min(1, v)));
  const yAre = (v) => mt + ph * (1 - areToNorm(v));

  let svg = `<svg viewBox="0 0 ${W} ${H}" xmlns="http://www.w3.org/2000/svg">`;

  [0, 0.25, 0.5, 0.75, 1.0].forEach((tick) => {
    const y = yRecall(tick);
    svg += `<line x1="${mlPad}" y1="${y}" x2="${W - mrPad}" y2="${y}" stroke="#334155" stroke-width="1" opacity="0.55" />`;
    svg += `<text x="${mlPad - 8}" y="${y + 4}" text-anchor="end" fill="#94a3b8" font-size="11">${tick.toFixed(2)}</text>`;
  });

  [
    { v: 1e-4, label: "≤1e-4" },
    { v: 1e-2, label: "0.01" },
    { v: 1, label: "1" },
    { v: 1e2, label: "100" },
    { v: 1e4, label: "10k" }
  ].forEach((t) => {
    const y = yAre(t.v);
    svg += `<line x1="${W - mrPad}" y1="${y}" x2="${W - mrPad + 5}" y2="${y}" stroke="#64748b" stroke-width="1" />`;
    svg += `<text x="${W - mrPad + 8}" y="${y + 4}" text-anchor="start" fill="#94a3b8" font-size="10.5">${t.label}</text>`;
  });

  svg += `<text x="14" y="${mt + ph / 2}" text-anchor="middle" fill="#cbd5e1" font-size="11" transform="rotate(-90 14 ${mt + ph / 2})">Recall (bar)</text>`;
  svg += `<text x="${W - 10}" y="${mt + ph / 2}" text-anchor="middle" fill="#cbd5e1" font-size="11" transform="rotate(90 ${W - 10} ${mt + ph / 2})">log10 ARE (line)</text>`;

  const yRThr = yRecall(RECALL_MIN);
  svg += `<line x1="${mlPad}" y1="${yRThr}" x2="${W - mrPad}" y2="${yRThr}" stroke="#4ade80" stroke-width="1.3" stroke-dasharray="5,4" opacity="0.85" />`;
  svg += `<text x="${mlPad + 4}" y="${yRThr - 4}" fill="#4ade80" font-size="10">Recall=${RECALL_MIN}</text>`;

  const yAThr = yAre(ARE_MAX);
  svg += `<line x1="${mlPad}" y1="${yAThr}" x2="${W - mrPad}" y2="${yAThr}" stroke="#f87171" stroke-width="1.3" stroke-dasharray="4,4" opacity="0.85" />`;
  svg += `<text x="${W - mrPad - 4}" y="${yAThr - 4}" text-anchor="end" fill="#f87171" font-size="10">ARE=${ARE_MAX}</text>`;

  alphas.forEach((a, ai) => {
    const gx = mlPad + ai * groupW;
    const cx = gx + groupW / 2;
    svg += `<text x="${cx}" y="${H - 14}" text-anchor="middle" fill="#cbd5e1" font-size="12">alpha = ${a}</text>`;

    const startX = cx - totalBarsW / 2;
    visSchemes.forEach((s, si) => {
      const r = getRow(u, a, s.id, ml);
      if (!r) return;
      const bx = startX + si * (barW + 3);
      const by = yRecall(r.recall);
      const bh = mt + ph - by;
      const passTag = isPass(r) ? "PASS" : "FAIL";
      const mlTag = s.id === "H1" ? "NA (HK)" : `ml=${ml}`;
      const tip = `${s.label} (${mlTag}) | u=${fmtInt(u)} | alpha=${a}\\nRecall: ${r.recall.toFixed(4)} (threshold >= ${RECALL_MIN})\\nARE: ${fmtAre(r.are)} (threshold <= ${ARE_MAX})\\nStatus: ${passTag}\\nGets: ${fmtInt(r.gets)} | Puts: ${fmtInt(r.puts)} | WriteBytes: ${fmtInt(r.write_bytes)}`;
      svg += `<rect x="${bx}" y="${by}" width="${barW}" height="${bh}" rx="2" fill="${s.color}" fill-opacity="0.34" stroke="${s.color}" stroke-width="1" data-tip="${tip}" class="hover-target" />`;
    });
  });

  visSchemes.forEach((s) => {
    const pts = [];
    alphas.forEach((a, ai) => {
      const r = getRow(u, a, s.id, ml);
      if (!r) return;
      const cx = mlPad + ai * groupW + groupW / 2;
      const cy = yAre(r.are);
      pts.push({ cx, cy, r, a });
    });
    if (pts.length > 1) {
      const d = pts.map((p, i) => `${i === 0 ? "M" : "L"}${p.cx.toFixed(1)},${p.cy.toFixed(1)}`).join(" ");
      svg += `<path d="${d}" fill="none" stroke="${s.color}" stroke-width="2.2" stroke-linejoin="round" stroke-linecap="round" />`;
    }
    pts.forEach((p) => {
      const passTag = isPass(p.r) ? "PASS" : "FAIL";
      const mlTag = s.id === "H1" ? "NA (HK)" : `ml=${ml}`;
      const tip = `${s.label} (${mlTag}) | u=${fmtInt(u)} | alpha=${p.a}\\nRecall: ${p.r.recall.toFixed(4)} (threshold >= ${RECALL_MIN})\\nARE: ${fmtAre(p.r.are)} (threshold <= ${ARE_MAX})\\nStatus: ${passTag}\\nGets: ${fmtInt(p.r.gets)} | Puts: ${fmtInt(p.r.puts)} | WriteBytes: ${fmtInt(p.r.write_bytes)}`;
      svg += `<circle cx="${p.cx.toFixed(1)}" cy="${p.cy.toFixed(1)}" r="4.2" fill="#0f172a" stroke="${s.color}" stroke-width="2.2" data-tip="${tip}" class="hover-target" />`;
    });
  });

  svg += `<line x1="${mlPad}" y1="${mt + ph}" x2="${W - mrPad}" y2="${mt + ph}" stroke="#475569" stroke-width="1.2" />`;
  svg += `</svg>`;
  return svg;
}

const chartsGrid = document.getElementById("charts-grid");
function renderCharts() {
  chartsGrid.innerHTML = "";
  mls.forEach((ml) => {
    universes.forEach((u) => {
      const card = document.createElement("div");
      card.className = "card";
      card.innerHTML = `
        <h2>Universe = ${fmtInt(u)} (${fmtUniv(u)}) · cc-maxloop = ${ml}</h2>
        <div class="desc">X-axis: Zipf skewness <code>alpha</code> (0.6 heavy-tail -&gt; 1.4 skewed); <code>HK (H1)</code> plotted as maxloop-free baseline.</div>
        ${buildComboSvg(u, ml)}
      `;
      chartsGrid.appendChild(card);
    });
  });
  document.querySelectorAll(".hover-target").forEach((el) => {
    el.addEventListener("mousemove", (e) => showTip(e, el.getAttribute("data-tip").replace(/\\\\n/g, "\\n")));
    el.addEventListener("mouseleave", hideTip);
  });
}

// 4. Pass/fail matrix
const matrixTable = document.getElementById("matrix-table");
let mHtml = `<thead><tr><th>Universe</th><th style="text-align:left">Alpha</th><th style="text-align:left">cc-maxloop = 0 (incl. HK baseline)</th><th style="text-align:left">cc-maxloop = 1 (incl. HK baseline)</th></tr></thead><tbody>`;
universes.forEach((u) => {
  alphas.forEach((a) => {
    const cells = mls.map((ml) => {
      const passed = SCHEMES.filter((s) => {
        const r = getRow(u, a, s.id, ml);
        return r && isPass(r);
      });
      if (!passed.length) return `<span class="badge badge-none">None passed</span>`;
      return passed.map((s) => `<span class="badge" style="background:${s.color}26;color:${s.color};border:1px solid ${s.color}66">${s.label}</span>`).join("");
    });
    mHtml += `<tr><td><strong>${fmtInt(u)}</strong></td><td style="text-align:left">${a}</td><td style="text-align:left">${cells[0]}</td><td style="text-align:left">${cells[1]}</td></tr>`;
  });
});
mHtml += `</tbody>`;
matrixTable.innerHTML = mHtml;

// 5. maxloop=1 vs 0 delta table
const deltaTbody = document.getElementById("delta-tbody");
const ccSchemes = SCHEMES.filter((s) => s.id !== "H1");
const deltaRows = [];
universes.forEach((u) => {
  alphas.forEach((a) => {
    ccSchemes.forEach((s) => {
      const r0 = getRow(u, a, s.id, 0);
      const r1 = getRow(u, a, s.id, 1);
      if (!r0 || !r1) return;
      const p0 = isPass(r0);
      const p1 = isPass(r1);
      let statusHtml = `<span class="badge badge-none">${p0 ? "Both pass" : "Both fail"}</span>`;
      if (!p0 && p1) statusHtml = `<span class="badge badge-pass">ml1 flipped to PASS</span>`;
      if (p0 && !p1) statusHtml = `<span class="badge badge-fail">ml1 regressed to FAIL</span>`;
      const dRec = r1.recall - r0.recall;
      deltaRows.push(`
        <tr>
          <td>${fmtInt(u)}</td>
          <td>${a}</td>
          <td style="text-align:left"><span class="swatch" style="background:${s.color}"></span><strong>${s.label}</strong></td>
          <td>${r0.recall.toFixed(3)} → ${r1.recall.toFixed(3)} <span style="color:${dRec > 0 ? "var(--ok)" : dRec < 0 ? "var(--bad)" : "var(--muted)"}">(${dRec >= 0 ? "+" : ""}${dRec.toFixed(3)})</span></td>
          <td>${fmtAre(r0.are)} → ${fmtAre(r1.are)}</td>
          <td>${fmtPctDelta(r1.gets, r0.gets)}</td>
          <td>${fmtPctDelta(r1.puts, r0.puts)}</td>
          <td>${fmtPctDelta(r1.write_bytes, r0.write_bytes)}</td>
          <td>${statusHtml}</td>
        </tr>
      `);
    });
  });
});
deltaTbody.innerHTML = deltaRows.length ? deltaRows.join("") : `<tr><td colspan="9" style="text-align:center;color:var(--muted)">No complete ml0/ml1 pairs found</td></tr>`;

// 6. Detail table with filters
const fUniv = document.getElementById("f-universe");
const fAlpha = document.getElementById("f-alpha");
const fSch = document.getElementById("f-scheme");
const fMl = document.getElementById("f-ml");
const fPass = document.getElementById("f-pass-only");

universes.forEach((u) => { fUniv.innerHTML += `<option value="${u}">${fmtInt(u)}</option>`; });
alphas.forEach((a) => { fAlpha.innerHTML += `<option value="${a}">${a}</option>`; });
SCHEMES.forEach((s) => { fSch.innerHTML += `<option value="${s.id}">${s.label}</option>`; });

const schemeMeta = new Map(SCHEMES.map((s) => [s.id, s]));
const detailTbody = document.getElementById("detail-tbody");
function renderTable() {
  const uVal = fUniv.value;
  const aVal = fAlpha.value;
  const sVal = fSch.value;
  const mVal = fMl.value;
  const onlyPass = fPass.checked;
  const filtered = ROWS.filter((r) => {
    if (uVal !== "all" && String(r.universe) !== uVal) return false;
    if (aVal !== "all" && String(r.alpha) !== aVal) return false;
    if (sVal !== "all" && r.scheme !== sVal) return false;
    if (mVal !== "all" && String(r.ml) !== mVal) return false;
    if (onlyPass && !isPass(r)) return false;
    return true;
  }).sort((a, b) => a.universe - b.universe || a.alpha - b.alpha || a.ml - b.ml || SCHEMES.findIndex((x) => x.id === a.scheme) - SCHEMES.findIndex((x) => x.id === b.scheme));

  detailTbody.innerHTML = filtered.map((r) => {
    const meta = schemeMeta.get(r.scheme) || { label: r.scheme, color: "#94a3b8" };
    const pass = isPass(r);
    return `
      <tr>
        <td><span class="swatch" style="background:${meta.color}"></span><strong>${meta.label}</strong></td>
        <td>${r.ml < 0 ? "NA" : r.ml}</td>
        <td>${fmtInt(r.universe)}</td>
        <td>${r.alpha}</td>
        <td style="color:${r.recall >= RECALL_MIN ? "var(--ok)" : "var(--bad)"}">${r.recall.toFixed(4)}</td>
        <td>${r.precision.toFixed(4)}</td>
        <td style="color:${r.are <= ARE_MAX ? "var(--ok)" : "var(--bad)"}">${fmtAre(r.are)}</td>
        <td><span class="badge ${pass ? "badge-pass" : "badge-fail"}">${pass ? "PASS" : "FAIL"}</span></td>
        <td>${fmtInt(r.gets)}</td>
        <td>${fmtInt(r.mget_keys)}</td>
        <td>${fmtInt(r.puts)}</td>
        <td>${fmtInt(r.write_bytes)}</td>
      </tr>
    `;
  }).join("");
}

[fUniv, fAlpha, fSch, fMl, fPass].forEach((el) => el.addEventListener("change", renderTable));

renderLegend();
renderCharts();
renderTable();
</script>
</body>
</html>
"""


def main() -> None:
    parser = argparse.ArgumentParser(description="Render C2A_alpha CSV files into a bar+line HTML report.")
    parser.add_argument(
        "--input-dir",
        default="current-data/C2A_alpha",
        help="Directory containing C2A_alpha_*.csv files",
    )
    parser.add_argument(
        "--out",
        default=None,
        help="Output HTML path (default: <input-dir>/C2A_alpha_report.html)",
    )
    parser.add_argument("--recall-min", type=float, default=0.98, help="Recall hard constraint threshold")
    parser.add_argument("--are-max", type=float, default=0.05, help="ARE hard constraint threshold")
    args = parser.parse_args()

    input_dir = Path(args.input_dir)
    rows = load_rows(input_dir)
    if not rows:
        raise SystemExit(f"No C2A_alpha_*.csv files found in {input_dir}")

    out_path = Path(args.out) if args.out else input_dir / "C2A_alpha_report.html"
    html = (
        HTML_TEMPLATE.replace("__INPUT_DIR__", str(input_dir))
        .replace("__DATA_JSON__", json.dumps(rows, ensure_ascii=False))
        .replace("__SCHEMES_JSON__", json.dumps(SCHEMES, ensure_ascii=False))
        .replace("__RECALL_MIN__", f"{args.recall_min:g}")
        .replace("__ARE_MAX__", f"{args.are_max:g}")
    )
    out_path.parent.mkdir(parents=True, exist_ok=True)
    out_path.write_text(html, encoding="utf-8")
    print(f"Wrote {out_path} ({len(rows)} rows)")


if __name__ == "__main__":
    main()
