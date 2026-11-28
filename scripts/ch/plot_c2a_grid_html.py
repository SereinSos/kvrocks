#!/usr/bin/env python3
"""Render C2A_grid CSV outputs into an offline interactive HTML report with bar + line combo charts."""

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

FILE_RE = re.compile(r"C2A_grid_b(\d+)_u(\d+)_(H1|M1_[^.]+)\.csv$")


def load_rows(input_dir: Path) -> list[dict]:
    rows = []
    for path_str in sorted(glob.glob(str(input_dir / "C2A_grid_*.csv"))):
        name = os.path.basename(path_str)
        m = FILE_RE.match(name)
        if not m:
            continue
        budget = int(m.group(1))
        universe = int(m.group(2))
        scheme = m.group(3)
        with open(path_str, "r", encoding="utf-8", newline="") as fp:
            reader = csv.DictReader(fp)
            rec = next(reader, None)
            if rec is None:
                continue
        rows.append(
            {
                "file": name,
                "budget": budget,
                "universe": universe,
                "scheme": scheme,
                "case_id": rec["case_id"],
                "algo": rec["algo"],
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
<title>轨道 A（C2A_grid）精度子空间报告：柱状 + 折线</title>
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
  .kpi .val { font-size: 22px; font-weight: 700; margin: 4px 0 2px; font-variant-numeric: tabular-nums; }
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
  .findings { margin: 8px 0 0; padding-left: 20px; font-size: 13.5px; }
  .findings li { margin-bottom: 7px; }
</style>
</head>
<body>
<div class="container">
  <header>
    <div>
      <h1>轨道 A（C2A_grid）精度子空间报告：柱状（Recall）+ 折线（ARE）</h1>
      <div class="meta">
        <span>数据源：<code>__INPUT_DIR__</code>（共 <strong id="row-count">0</strong> 份 CSV）</span>
        <span>固定参数：<code>commands=1,000,000</code>, <code>warmup=100,000</code>, <code>alpha=1.0</code>, <code>k=100</code>, <code>cc-maxloop=0</code></span>
        <span>硬约束门槛：<code>Recall ≥ __RECALL_MIN__</code> 且 <code>ARE ≤ __ARE_MAX__</code></span>
      </div>
    </div>
    <div class="pill">5 Budgets × 4 Universes × 5 Schemes</div>
  </header>

  <section class="kpi-grid" id="kpi-grid"></section>

  <section class="toolbar">
    <div class="legend" id="legend"></div>
    <div class="chart-guide">
      <span>■ 柱状（左轴）：<code>Recall</code>（越高越好，绿虚线 = <code>__RECALL_MIN__</code>）</span>
      <span>●—● 折线（右轴对数）：<code>ARE</code>（越低越好，红虚线 = <code>__ARE_MAX__</code>）</span>
      <span>点击左侧图例可开关单个方案</span>
    </div>
  </section>

  <section class="grid-2" id="charts-grid"></section>

  <section class="card">
    <h2>1. 硬约束达标矩阵（<code>Recall ≥ __RECALL_MIN__</code> 且 <code>ARE ≤ __ARE_MAX__</code>）</h2>
    <div class="desc">每个网格列出同时满足两项硬约束的方案；<code>16 KiB</code> 是 HK 与 CC(12b4) 的精度分界带，<code>64 KiB</code> 起两者在全部唯一数下均达标。</div>
    <div class="table-wrap">
      <table id="matrix-table"></table>
    </div>
  </section>

  <section class="card">
    <h2>2. 关键结论与子空间 B 承接范围</h2>
    <ul class="findings" id="findings-list"></ul>
  </section>

  <section class="card">
    <h2>3. 全量明细表（100 组实测）</h2>
    <div class="filters">
      <label>Universe:
        <select id="f-universe"><option value="all">全部</option></select>
      </label>
      <label>Budget:
        <select id="f-budget"><option value="all">全部</option></select>
      </label>
      <label>方案:
        <select id="f-scheme"><option value="all">全部</option></select>
      </label>
      <label><input type="checkbox" id="f-pass-only" /> 仅看达标项</label>
    </div>
    <div class="table-wrap">
      <table>
        <thead>
          <tr>
            <th>方案</th>
            <th>Budget</th>
            <th>Universe</th>
            <th>Recall</th>
            <th>Precision</th>
            <th>ARE</th>
            <th>硬约束</th>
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
const budgets = [...new Set(ROWS.map((r) => r.budget))].sort((a, b) => a - b);
const universes = [...new Set(ROWS.map((r) => r.universe))].sort((a, b) => a - b);
const byKey = new Map(ROWS.map((r) => [`${r.budget}_${r.universe}_${r.scheme}`, r]));

const isPass = (r) => r.recall >= RECALL_MIN && r.are <= ARE_MAX;
const fmtBudget = (b) => (b >= 1024 ? `${b / 1024} KiB` : `${b} B`);
const fmtUniv = (u) => {
  if (u >= 1000000) return `${u / 1000000}M`;
  if (u >= 1000) return `${u / 1000}K`;
  return String(u);
};
const fmtInt = (n) => n.toLocaleString("en-US");
const fmtAre = (v) => {
  if (v === 0) return "0.0000";
  if (v < 0.01) return v.toFixed(4);
  if (v < 10) return v.toFixed(3);
  return v.toFixed(1);
};

document.getElementById("row-count").textContent = String(ROWS.length);

// 1. KPI cards
const kpiGrid = document.getElementById("kpi-grid");
SCHEMES.forEach((s) => {
  const sRows = ROWS.filter((r) => r.scheme === s.id);
  const passCount = sRows.filter(isPass).length;
  const pass64 = sRows.filter((r) => r.budget === 65536 && isPass(r)).length;
  const minBudgetPass = sRows.filter(isPass).map((r) => r.budget).sort((a, b) => a - b)[0];
  const el = document.createElement("div");
  el.className = "kpi";
  el.innerHTML = `
    <div class="title"><span class="swatch" style="background:${s.color}"></span>${s.label}</div>
    <div class="val" style="color:${passCount >= 9 ? "var(--ok)" : passCount >= 4 ? "var(--warn)" : "var(--bad)"}">${passCount} / ${sRows.length}</div>
    <div class="sub">64 KiB 达标 ${pass64}/${universes.length} · 最低达标 ${minBudgetPass ? fmtBudget(minBudgetPass) : "无"}</div>
  `;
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

// Log mapping for ARE: clamp to [1e-4, 2e4]
const ARE_LOG_MIN = -4;   // 10^-4 (represents 0 / <=0.0001)
const ARE_LOG_MAX = 4.3;  // ~20,000
function areToNorm(are) {
  const clamped = Math.max(1e-4, Math.min(20000, are));
  const lv = Math.log10(clamped);
  return (lv - ARE_LOG_MIN) / (ARE_LOG_MAX - ARE_LOG_MIN);
}

function buildComboSvg(u) {
  const W = 640, H = 310;
  const ml = 48, mr = 58, mt = 20, mb = 40;
  const pw = W - ml - mr;
  const ph = H - mt - mb;
  const visSchemes = SCHEMES.filter((s) => activeSchemes.has(s.id));
  const groupW = pw / budgets.length;
  const innerPad = 14;
  const barAreaW = groupW - innerPad * 2;
  const barW = Math.min(18, barAreaW / Math.max(visSchemes.length, 1) - 2);
  const totalBarsW = visSchemes.length * barW + Math.max(0, visSchemes.length - 1) * 2;

  const yRecall = (v) => mt + ph * (1 - Math.max(0, Math.min(1, v)));
  const yAre = (v) => mt + ph * (1 - areToNorm(v));

  let svg = `<svg viewBox="0 0 ${W} ${H}" xmlns="http://www.w3.org/2000/svg">`;

  // Grid lines for Recall (left axis)
  [0, 0.25, 0.5, 0.75, 1.0].forEach((tick) => {
    const y = yRecall(tick);
    svg += `<line x1="${ml}" y1="${y}" x2="${W - mr}" y2="${y}" stroke="#334155" stroke-width="1" opacity="0.55" />`;
    svg += `<text x="${ml - 8}" y="${y + 4}" text-anchor="end" fill="#94a3b8" font-size="11">${tick.toFixed(2)}</text>`;
  });

  // Right axis ticks for ARE (log scale)
  const areTicks = [
    { v: 1e-4, label: "≤1e-4" },
    { v: 1e-2, label: "0.01" },
    { v: 1, label: "1" },
    { v: 1e2, label: "100" },
    { v: 1e4, label: "10k" }
  ];
  areTicks.forEach((t) => {
    const y = yAre(t.v);
    svg += `<line x1="${W - mr}" y1="${y}" x2="${W - mr + 5}" y2="${y}" stroke="#64748b" stroke-width="1" />`;
    svg += `<text x="${W - mr + 8}" y="${y + 4}" text-anchor="start" fill="#94a3b8" font-size="10.5">${t.label}</text>`;
  });

  // Axis labels
  svg += `<text x="14" y="${mt + ph / 2}" text-anchor="middle" fill="#cbd5e1" font-size="11" transform="rotate(-90 14 ${mt + ph / 2})">Recall（柱状）</text>`;
  svg += `<text x="${W - 10}" y="${mt + ph / 2}" text-anchor="middle" fill="#cbd5e1" font-size="11" transform="rotate(90 ${W - 10} ${mt + ph / 2})">ARE 对数（折线）</text>`;

  // Threshold lines
  const yRThr = yRecall(RECALL_MIN);
  svg += `<line x1="${ml}" y1="${yRThr}" x2="${W - mr}" y2="${yRThr}" stroke="#4ade80" stroke-width="1.3" stroke-dasharray="5,4" opacity="0.85" />`;
  svg += `<text x="${ml + 4}" y="${yRThr - 4}" fill="#4ade80" font-size="10">Recall=${RECALL_MIN}</text>`;

  const yAThr = yAre(ARE_MAX);
  svg += `<line x1="${ml}" y1="${yAThr}" x2="${W - mr}" y2="${yAThr}" stroke="#f87171" stroke-width="1.3" stroke-dasharray="4,4" opacity="0.85" />`;
  svg += `<text x="${W - mr - 4}" y="${yAThr - 4}" text-anchor="end" fill="#f87171" font-size="10">ARE=${ARE_MAX}</text>`;

  // X-axis labels and grouped bars (Recall)
  budgets.forEach((b, bi) => {
    const gx = ml + bi * groupW;
    const cx = gx + groupW / 2;
    svg += `<text x="${cx}" y="${H - 14}" text-anchor="middle" fill="#cbd5e1" font-size="11.5">${fmtBudget(b)}</text>`;

    const startX = cx - totalBarsW / 2;
    visSchemes.forEach((s, si) => {
      const r = byKey.get(`${b}_${u}_${s.id}`);
      if (!r) return;
      const bx = startX + si * (barW + 2);
      const by = yRecall(r.recall);
      const bh = mt + ph - by;
      const passTag = isPass(r) ? "达标" : "未达标";
      const tip = `${s.label} | budget=${fmtBudget(b)} | universe=${fmtInt(u)}\\nRecall: ${r.recall.toFixed(4)} (门槛 ≥ ${RECALL_MIN})\\nARE: ${fmtAre(r.are)} (门槛 ≤ ${ARE_MAX})\\n判定: ${passTag}\\nWriteBytes: ${fmtInt(r.write_bytes)} | MGetKeys: ${fmtInt(r.mget_keys)}`;
      svg += `<rect x="${bx}" y="${by}" width="${barW}" height="${bh}" rx="2" fill="${s.color}" fill-opacity="0.34" stroke="${s.color}" stroke-width="1" data-tip="${tip}" class="hover-target" />`;
    });
  });

  // Lines and markers (ARE on log right axis)
  visSchemes.forEach((s) => {
    const pts = [];
    budgets.forEach((b, bi) => {
      const r = byKey.get(`${b}_${u}_${s.id}`);
      if (!r) return;
      const cx = ml + bi * groupW + groupW / 2;
      const cy = yAre(r.are);
      pts.push({ cx, cy, r, b });
    });
    if (pts.length > 1) {
      const d = pts.map((p, i) => `${i === 0 ? "M" : "L"}${p.cx.toFixed(1)},${p.cy.toFixed(1)}`).join(" ");
      svg += `<path d="${d}" fill="none" stroke="${s.color}" stroke-width="2.2" stroke-linejoin="round" stroke-linecap="round" />`;
    }
    pts.forEach((p) => {
      const passTag = isPass(p.r) ? "达标" : "未达标";
      const tip = `${s.label} | budget=${fmtBudget(p.b)} | universe=${fmtInt(u)}\\nRecall: ${p.r.recall.toFixed(4)} (门槛 ≥ ${RECALL_MIN})\\nARE: ${fmtAre(p.r.are)} (门槛 ≤ ${ARE_MAX})\\n判定: ${passTag}\\nWriteBytes: ${fmtInt(p.r.write_bytes)} | MGetKeys: ${fmtInt(p.r.mget_keys)}`;
      svg += `<circle cx="${p.cx.toFixed(1)}" cy="${p.cy.toFixed(1)}" r="4.2" fill="#0f172a" stroke="${s.color}" stroke-width="2.2" data-tip="${tip}" class="hover-target" />`;
    });
  });

  // Bottom axis baseline
  svg += `<line x1="${ml}" y1="${mt + ph}" x2="${W - mr}" y2="${mt + ph}" stroke="#475569" stroke-width="1.2" />`;
  svg += `</svg>`;
  return svg;
}

const chartsGrid = document.getElementById("charts-grid");
function renderCharts() {
  chartsGrid.innerHTML = "";
  universes.forEach((u) => {
    const card = document.createElement("div");
    card.className = "card";
    const passAt16 = SCHEMES.filter((s) => {
      const r = byKey.get(`16384_${u}_${s.id}`);
      return r && isPass(r);
    }).map((s) => s.label);
    const passAt64 = SCHEMES.filter((s) => {
      const r = byKey.get(`65536_${u}_${s.id}`);
      return r && isPass(r);
    }).map((s) => s.label);
    card.innerHTML = `
      <h2>Universe = ${fmtInt(u)}（${fmtUniv(u)}）</h2>
      <div class="desc">16 KiB 达标：${passAt16.length ? passAt16.join("、") : "无"} ｜ 64 KiB 达标：${passAt64.length ? passAt64.join("、") : "无"}</div>
      ${buildComboSvg(u)}
    `;
    chartsGrid.appendChild(card);
  });
  document.querySelectorAll(".hover-target").forEach((el) => {
    el.addEventListener("mousemove", (e) => showTip(e, el.getAttribute("data-tip").replace(/\\\\n/g, "\\n")));
    el.addEventListener("mouseleave", hideTip);
  });
}

// 4. Pass/fail matrix
const matrixTable = document.getElementById("matrix-table");
let mHtml = `<thead><tr><th>Budget \\\\ Universe</th>${universes.map((u) => `<th style="text-align:left">${fmtInt(u)}</th>`).join("")}</tr></thead><tbody>`;
budgets.forEach((b) => {
  mHtml += `<tr><td><strong>${fmtBudget(b)}</strong></td>`;
  universes.forEach((u) => {
    const passed = SCHEMES.filter((s) => {
      const r = byKey.get(`${b}_${u}_${s.id}`);
      return r && isPass(r);
    });
    if (passed.length === 0) {
      mHtml += `<td style="text-align:left"><span class="badge badge-none">全部未达标</span></td>`;
    } else {
      const badges = passed.map((s) => `<span class="badge" style="background:${s.color}26;color:${s.color};border:1px solid ${s.color}66">${s.label}</span>`).join("");
      mHtml += `<td style="text-align:left">${badges}</td>`;
    }
  });
  mHtml += `</tr>`;
});
mHtml += `</tbody>`;
matrixTable.innerHTML = mHtml;

// 5. Key findings
const findingsEl = document.getElementById("findings-list");
const cc64Pass = SCHEMES.filter((s) => s.id.startsWith("M1_")).map((s) => {
  const cnt = universes.filter((u) => {
    const r = byKey.get(`65536_${u}_${s.id}`);
    return r && isPass(r);
  }).length;
  return `${s.label}（${cnt}/${universes.length}）`;
});
findingsEl.innerHTML = `
  <li><strong>CC 内部编码裁定：<code>12b4</code> 唯一全面达标。</strong>在生产基准 <code>64 KiB</code> 下，4 种 CC 编码跨 4 档唯一数的达标情况为：${cc64Pass.join("、")}。<code>8b</code> 在 <code>100K–1M</code> 下 ARE 高达 <code>156–292</code>；<code>16b</code> 与 <code>16b-narrow</code> 在 <code>100K–1M</code> 下 <code>Recall</code> 跌至 <code>0.70–0.94</code>，均未达标。</li>
  <li><strong>HK 与 CC(12b4) 的分界线在 <code>budget = 16 KiB</code>。</strong>在 <code>16 KiB</code> 下，<code>100K</code> 与 <code>500K</code> 仅 <code>H1</code> 达标（<code>ARE = 0.0149 / 0.0351</code>），<code>12b4</code> 虽 <code>Recall = 0.98</code> 但 <code>ARE = 82.0 / 7.68</code>；预算升至 <code>64 KiB</code> 与 <code>256 KiB</code> 后，<code>H1</code> 与 <code>12b4</code> 在全部唯一数下均达标，且 <code>12b4</code> 的 ARE（<code>0.0000–0.0013</code>）不高于 <code>H1</code>（<code>0.0000–0.0017</code>）。</li>
  <li><strong>小预算（<code>512 B</code>、<code>4 KiB</code>）全部未达标。</strong><code>512 B</code> 与 <code>4 KiB</code> 下没有方案同时满足 <code>Recall ≥ ${RECALL_MIN}</code> 与 <code>ARE ≤ ${ARE_MAX}</code>。若只看误差上界，<code>H1</code> 的 ARE 始终小于 <code>1.0</code>，而 <code>12b4</code> 与 <code>8b</code> 在 <code>512 B</code> 出现千级以上 ARE 爆炸。</li>
  <li><strong>子空间 B 承接结论：</strong>按当前硬约束，进入子空间 B 的 CC 编码只需保留 <strong><code>12b4</code></strong>（外加 <code>HK</code> 对照），无需为 <code>8b</code>、<code>16b</code>、<code>16b-narrow</code> 加跑存储成本对照组。</li>
`;

// 6. Detail table with filters
const fUniv = document.getElementById("f-universe");
const fBud = document.getElementById("f-budget");
const fSch = document.getElementById("f-scheme");
const fPass = document.getElementById("f-pass-only");

universes.forEach((u) => { fUniv.innerHTML += `<option value="${u}">${fmtInt(u)}</option>`; });
budgets.forEach((b) => { fBud.innerHTML += `<option value="${b}">${fmtBudget(b)}</option>`; });
SCHEMES.forEach((s) => { fSch.innerHTML += `<option value="${s.id}">${s.label}</option>`; });

const schemeMeta = new Map(SCHEMES.map((s) => [s.id, s]));
const detailTbody = document.getElementById("detail-tbody");
function renderTable() {
  const uVal = fUniv.value;
  const bVal = fBud.value;
  const sVal = fSch.value;
  const onlyPass = fPass.checked;
  const filtered = ROWS.filter((r) => {
    if (uVal !== "all" && String(r.universe) !== uVal) return false;
    if (bVal !== "all" && String(r.budget) !== bVal) return false;
    if (sVal !== "all" && r.scheme !== sVal) return false;
    if (onlyPass && !isPass(r)) return false;
    return true;
  }).sort((a, b) => a.universe - b.universe || a.budget - b.budget || SCHEMES.findIndex((x) => x.id === a.scheme) - SCHEMES.findIndex((x) => x.id === b.scheme));

  detailTbody.innerHTML = filtered.map((r) => {
    const meta = schemeMeta.get(r.scheme) || { label: r.scheme, color: "#94a3b8" };
    const pass = isPass(r);
    return `
      <tr>
        <td><span class="swatch" style="background:${meta.color}"></span><strong>${meta.label}</strong></td>
        <td>${fmtBudget(r.budget)}</td>
        <td>${fmtInt(r.universe)}</td>
        <td style="color:${r.recall >= RECALL_MIN ? "var(--ok)" : "var(--bad)"}">${r.recall.toFixed(4)}</td>
        <td>${r.precision.toFixed(4)}</td>
        <td style="color:${r.are <= ARE_MAX ? "var(--ok)" : "var(--bad)"}">${fmtAre(r.are)}</td>
        <td><span class="badge ${pass ? "badge-pass" : "badge-fail"}">${pass ? "达标" : "未达标"}</span></td>
        <td>${fmtInt(r.gets)}</td>
        <td>${fmtInt(r.mget_keys)}</td>
        <td>${fmtInt(r.puts)}</td>
        <td>${fmtInt(r.write_bytes)}</td>
      </tr>
    `;
  }).join("");
}

[fUniv, fBud, fSch, fPass].forEach((el) => el.addEventListener("change", renderTable));

renderLegend();
renderCharts();
renderTable();
</script>
</body>
</html>
"""


def main() -> None:
    parser = argparse.ArgumentParser(description="Render C2A_grid CSV files into a bar+line HTML report.")
    parser.add_argument(
        "--input-dir",
        default="current-data/C2A_grid",
        help="Directory containing C2A_grid_*.csv files",
    )
    parser.add_argument(
        "--out",
        default=None,
        help="Output HTML path (default: <input-dir>/C2A_grid_report.html)",
    )
    parser.add_argument("--recall-min", type=float, default=0.98, help="Recall hard constraint threshold")
    parser.add_argument("--are-max", type=float, default=0.05, help="ARE hard constraint threshold")
    args = parser.parse_args()

    input_dir = Path(args.input_dir)
    rows = load_rows(input_dir)
    if not rows:
        raise SystemExit(f"No C2A_grid_*.csv files found in {input_dir}")

    out_path = Path(args.out) if args.out else input_dir / "C2A_grid_report.html"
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
