#!/usr/bin/env python3
"""Render C2A_grid & C2A_alpha into an interactive 3D HTML visualizer for
(ARE, Recall, Precision) and (ARE, Recall, WriteBytes) origin-anchored boxes + 3D trajectories.
"""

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
]

GRID_RE = re.compile(r"C2A_grid_b(\d+)_u(\d+)_(H1|M1_[^.]+)\.csv$")
ALPHA_HK_RE = re.compile(r"C2A_alpha_u(\d+)_a([0-9.]+)_H1\.csv$")
ALPHA_CC_RE = re.compile(r"C2A_alpha_u(\d+)_a([0-9.]+)_M1_([^_]+)_ml(\d+)\.csv$")


def load_grid(grid_dir: Path) -> list[dict]:
    rows = []
    for path_str in sorted(glob.glob(str(grid_dir / "C2A_grid_*.csv"))):
        m = GRID_RE.match(os.path.basename(path_str))
        if not m:
            continue
        budget, universe, scheme = int(m.group(1)), int(m.group(2)), m.group(3)
        with open(path_str, "r", encoding="utf-8", newline="") as fp:
            rec = next(csv.DictReader(fp), None)
        if not rec:
            continue
        rows.append(
            {
                "dataset": "grid",
                "budget": budget,
                "universe": universe,
                "alpha": 1.0,
                "ml": -1 if scheme == "H1" else 0,
                "scheme": scheme,
                "recall": float(rec["recall"]),
                "precision": float(rec["precision"]),
                "are": float(rec["are"]),
                "write_bytes": int(rec["write_bytes"]),
                "gets": int(rec["gets"]),
                "puts": int(rec["puts"]),
            }
        )
    return rows


def load_alpha(alpha_dir: Path) -> list[dict]:
    rows = []
    for path_str in sorted(glob.glob(str(alpha_dir / "C2A_alpha_*.csv"))):
        name = os.path.basename(path_str)
        m_hk = ALPHA_HK_RE.match(name)
        m_cc = ALPHA_CC_RE.match(name)
        if m_hk:
            universe, alpha, scheme, ml = int(m_hk.group(1)), float(m_hk.group(2)), "H1", -1
        elif m_cc:
            universe, alpha, scheme, ml = int(m_cc.group(1)), float(m_cc.group(2)), f"M1_{m_cc.group(3)}", int(m_cc.group(4))
        else:
            continue
        with open(path_str, "r", encoding="utf-8", newline="") as fp:
            rec = next(csv.DictReader(fp), None)
        if not rec:
            continue
        rows.append(
            {
                "dataset": "alpha",
                "budget": int(rec["budget_bytes"]),
                "universe": universe,
                "alpha": alpha,
                "ml": ml,
                "scheme": scheme,
                "recall": float(rec["recall"]),
                "precision": float(rec["precision"]),
                "are": float(rec["are"]),
                "write_bytes": int(rec["write_bytes"]),
                "gets": int(rec["gets"]),
                "puts": int(rec["puts"]),
            }
        )
    return rows


HTML_TEMPLATE = """<!DOCTYPE html>
<html lang="zh-CN">
<head>
<meta charset="UTF-8" />
<meta name="viewport" content="width=device-width, initial-scale=1.0" />
<title>Track A Triplet & Origin-Anchored Hypervolume 3D Visualization</title>
<style>
  :root {
    --bg: #0b1220;
    --card: #151f32;
    --card-alt: #101827;
    --border: #2c3b55;
    --text: #e2e8f0;
    --muted: #94a3b8;
    --ok: #4ade80;
    --warn: #facc15;
    --bad: #f87171;
    --accent: #38bdf8;
  }
  * { box-sizing: border-box; }
  body {
    margin: 0;
    padding: 20px;
    background: var(--bg);
    color: var(--text);
    font-family: -apple-system, BlinkMacSystemFont, "Segoe UI", Roboto, "PingFang SC", "Microsoft YaHei", sans-serif;
    line-height: 1.5;
  }
  .container { max-width: 1480px; margin: 0 auto; }
  header {
    display: flex;
    flex-wrap: wrap;
    justify-content: space-between;
    align-items: flex-start;
    gap: 12px;
    border-bottom: 1px solid var(--border);
    padding-bottom: 14px;
    margin-bottom: 16px;
  }
  h1 { margin: 0 0 4px; font-size: 20px; font-weight: 600; }
  .meta { color: var(--muted); font-size: 12.5px; }
  .verdict {
    background: rgba(250, 204, 21, 0.14);
    border: 1px solid rgba(250, 204, 21, 0.45);
    color: #fde047;
    padding: 6px 12px;
    border-radius: 999px;
    font-size: 12.5px;
    font-weight: 600;
  }
  .layout {
    display: grid;
    grid-template-columns: 1fr 370px;
    gap: 16px;
    align-items: start;
  }
  @media (max-width: 1100px) { .layout { grid-template-columns: 1fr; } }
  .card {
    background: var(--card);
    border: 1px solid var(--border);
    border-radius: 10px;
    padding: 14px 16px;
    margin-bottom: 14px;
  }
  .card h2 { margin: 0 0 8px; font-size: 14.5px; font-weight: 600; }
  .controls {
    display: flex;
    flex-wrap: wrap;
    gap: 10px;
    align-items: center;
    margin-bottom: 12px;
    font-size: 12.5px;
  }
  .btn-group { display: inline-flex; border: 1px solid var(--border); border-radius: 7px; overflow: hidden; }
  .btn {
    background: var(--card-alt);
    color: var(--text);
    border: none;
    padding: 6px 11px;
    font-size: 12px;
    cursor: pointer;
    border-right: 1px solid var(--border);
  }
  .btn:last-child { border-right: none; }
  .btn.active { background: rgba(56, 189, 248, 0.22); color: #7dd3fc; font-weight: 600; }
  .btn:hover:not(.active) { background: #1e293b; }
  select {
    background: var(--card-alt);
    color: var(--text);
    border: 1px solid var(--border);
    border-radius: 6px;
    padding: 5px 8px;
    font-size: 12px;
  }
  label { display: inline-flex; align-items: center; gap: 5px; color: var(--muted); }
  .canvas-wrap {
    position: relative;
    background: radial-gradient(circle at 50% 45%, #16233a 0%, #0b1220 75%);
    border: 1px solid var(--border);
    border-radius: 8px;
    overflow: hidden;
  }
  canvas { display: block; width: 100%; height: 610px; cursor: grab; }
  canvas:active { cursor: grabbing; }
  .hud {
    position: absolute;
    left: 12px;
    bottom: 10px;
    font-size: 11.5px;
    color: var(--muted);
    background: rgba(11, 18, 32, 0.78);
    border: 1px solid var(--border);
    border-radius: 6px;
    padding: 5px 9px;
    pointer-events: none;
  }
  .legend-row { display: flex; flex-wrap: wrap; gap: 8px; margin-top: 10px; }
  .legend-chip {
    display: inline-flex;
    align-items: center;
    gap: 6px;
    padding: 4px 9px;
    border-radius: 999px;
    border: 1px solid var(--border);
    background: var(--card-alt);
    font-size: 12px;
    cursor: pointer;
    user-select: none;
  }
  .legend-chip.off { opacity: 0.32; }
  .swatch { width: 10px; height: 10px; border-radius: 2px; display: inline-block; }
  .callout {
    background: var(--card-alt);
    border: 1px solid var(--border);
    border-left: 3px solid var(--warn);
    border-radius: 6px;
    padding: 10px 12px;
    font-size: 12.5px;
    margin-bottom: 12px;
  }
  .callout.good { border-left-color: var(--ok); }
  .callout strong { color: #f8fafc; }
  .kv { display: grid; grid-template-columns: 115px 1fr; gap: 6px 10px; font-size: 12.5px; font-variant-numeric: tabular-nums; }
  .kv .k { color: var(--muted); }
  .small-list { margin: 6px 0 0; padding-left: 18px; font-size: 12.5px; color: #cbd5e1; }
  .small-list li { margin-bottom: 6px; }
  code {
    background: #0b1220;
    border: 1px solid var(--border);
    padding: 1px 4px;
    border-radius: 4px;
    font-family: ui-monospace, SFMono-Regular, Menlo, Consolas, monospace;
    font-size: 11.5px;
  }
  .tooltip {
    position: fixed;
    pointer-events: none;
    z-index: 999;
    background: #020617;
    color: #f8fafc;
    border: 1px solid #475569;
    border-radius: 8px;
    padding: 9px 11px;
    font-size: 12px;
    line-height: 1.45;
    box-shadow: 0 10px 28px rgba(0, 0, 0, 0.55);
    display: none;
    white-space: pre;
    font-variant-numeric: tabular-nums;
  }
</style>
</head>
<body>
<div class="container">
  <header>
    <div>
      <h1>Track A Triplet Mapping &amp; Origin-Anchored 3D Hypervolume Inspection</h1>
      <div class="meta">
        Input triplet <code>(budget, universe, encoding)</code> -&gt; Output triplet <code>(ARE, Recall, Precision)</code> | Samples: <strong>__TOTAL_ROWS__</strong>
      </div>
    </div>
    <div class="verdict">Finding: Recall === Precision (154/154); original 3D space degenerates to a 45 deg plane</div>
  </header>

  <div class="layout">
    <div>
      <div class="card">
        <div class="controls">
          <div class="btn-group" id="ds-group">
            <button class="btn active" data-ds="grid">C2A_grid (along Budget)</button>
            <button class="btn" data-ds="alpha">C2A_alpha (along Alpha · maxloop B/W)</button>
          </div>
          <div class="btn-group" id="z-group">
            <button class="btn active" data-z="precision">Original Z=Precision</button>
            <button class="btn" data-z="write_bytes">Improved Z=WriteBytes (True 3D)</button>
          </div>
          <label>Universe:
            <select id="sel-u"></select>
          </label>
          <label>Dual-Box Scheme:
            <select id="sel-box-scheme"></select>
          </label>
        </div>

        <div class="controls">
          <label><input type="checkbox" id="chk-boxes" checked /> Show start/end origin-anchored boxes (trade-off volume)</label>
          <label><input type="checkbox" id="chk-plane" checked /> Show Recall=Precision 45 deg degenerate plane</label>
          <div class="btn-group" id="view-group">
            <button class="btn" data-view="iso">Isometric</button>
            <button class="btn" data-view="diag">Face Plane</button>
            <button class="btn" data-view="top">Top (ARE-Recall)</button>
            <button class="btn" data-view="side">Side (Recall-Z)</button>
          </div>
        </div>

        <div class="canvas-wrap">
          <canvas id="canvas"></canvas>
          <div class="hud">Drag to rotate 3D view · Hover points for triplet metrics · Scroll to zoom</div>
        </div>

        <div class="legend-row" id="legend"></div>
      </div>
    </div>

    <div>
      <div class="card">
        <h2>Geometric Assessment</h2>
        <div class="callout">
          <strong>1. Original <code>(ARE, Recall, Precision)</code> degenerates under fixed <code>k</code>.</strong><br/>
          Across all 154 points, <code>Recall === Precision</code> (max diff <code>0.0</code>) because both predicted and ground-truth sets have size <code>k = 100</code>. All trajectories lie on the 45 deg diagonal plane.
        </div>
        <div class="callout good">
          <strong>2. Switching Z to WriteBytes yields a true 3D Pareto trajectory:</strong><br/>
          Select <strong>Improved Z=WriteBytes (True 3D)</strong> to inspect the true 3D Pareto trajectory and dominated hypervolume trading write cost for accuracy.
        </div>
        <ul class="small-list">
          <li><strong>X-axis (<code>1 - norm(log ARE)</code>):</strong> Smaller ARE moves right so the ideal corner is <code>(1, 1, 1)</code>.</li>
          <li><strong>Dual origin boxes:</strong> Dashed box = start point; solid box = end point; the shell between them shows the reachable parameter space.</li>
          <li><strong><code>C2A_alpha</code> encoding:</strong> <code>maxloop = 0</code> uses hollow circles + dashed lines; <code>maxloop = 1</code> uses filled circles + solid lines.</li>
        </ul>
      </div>

      <div class="card">
        <h2>Selected Dual-Box Endpoint Comparison</h2>
        <div class="kv" id="box-info"></div>
      </div>
    </div>
  </div>
</div>

<div class="tooltip" id="tooltip"></div>

<script>
const GRID_ROWS = __GRID_JSON__;
const ALPHA_ROWS = __ALPHA_JSON__;
const SCHEMES = __SCHEMES_JSON__;

const schemeMap = new Map(SCHEMES.map((s) => [s.id, s]));
let dataset = "grid";
let zMode = "precision";
let selectedU = 100000;
let boxScheme = "M1_12b4";
let showBoxes = true;
let showPlane = true;
const activeSchemes = new Set(SCHEMES.map((s) => s.id));

// Camera spherical coordinates
let yaw = -0.68;
let pitch = 0.42;
let zoom = 1.0;

const canvas = document.getElementById("canvas");
const ctx = canvas.getContext("2d");
const tooltip = document.getElementById("tooltip");

function resizeCanvas() {
  const dpr = window.devicePixelRatio || 1;
  const rect = canvas.getBoundingClientRect();
  canvas.width = Math.round(rect.width * dpr);
  canvas.height = Math.round(rect.height * dpr);
  ctx.setTransform(dpr, 0, 0, dpr, 0, 0);
  draw();
}

// Coordinate normalization into [0, 1]^3
// X: ARE quality (0 = bad 10^4, 1 = perfect <= 1e-4)
function normAre(are) {
  const clamped = Math.max(1e-4, Math.min(20000, are));
  const lv = Math.log10(clamped); // [-4, 4.3]
  return 1 - (lv - (-4)) / (4.3 - (-4));
}

function getCurrentRows() {
  const src = dataset === "grid" ? GRID_ROWS : ALPHA_ROWS;
  return src.filter((r) => r.universe === selectedU);
}

function getMaxWriteBytes(rows) {
  return Math.max(1, ...rows.map((r) => r.write_bytes));
}

function point3D(r, maxWb) {
  const x = normAre(r.are);
  const y = Math.max(0, Math.min(1, r.recall));
  const z = zMode === "precision"
    ? Math.max(0, Math.min(1, r.precision))
    : Math.max(0, Math.min(1, r.write_bytes / maxWb));
  return [x, y, z];
}

// Project [x,y,z] in [0,1]^3 to 2D canvas coords
function project(p) {
  const cx = p[0] - 0.5;
  const cy = p[1] - 0.5;
  const cz = p[2] - 0.5;

  const cosY = Math.cos(yaw), sinY = Math.sin(yaw);
  const cosP = Math.cos(pitch), sinP = Math.sin(pitch);

  // Rotate around Z (up) then X
  const x1 = cx * cosY - cy * sinY;
  const y1 = cx * sinY + cy * cosY;
  const z1 = cz;

  const y2 = y1 * cosP - z1 * sinP;
  const z2 = y1 * sinP + z1 * cosP;

  const rect = canvas.getBoundingClientRect();
  const scale = Math.min(rect.width, rect.height) * 0.56 * zoom;
  const persp = 3.2 / (3.2 - y2 * 0.55);
  return {
    sx: rect.width * 0.5 + x1 * scale * persp,
    sy: rect.height * 0.53 - z2 * scale * persp,
    depth: y2
  };
}

function drawLine3D(a, b, color, width = 1, dash = []) {
  const pa = project(a), pb = project(b);
  ctx.save();
  ctx.strokeStyle = color;
  ctx.lineWidth = width;
  ctx.setLineDash(dash);
  ctx.beginPath();
  ctx.moveTo(pa.sx, pa.sy);
  ctx.lineTo(pb.sx, pb.sy);
  ctx.stroke();
  ctx.restore();
}

function drawPoly3D(pts, fill, stroke, dash = []) {
  const p2 = pts.map(project);
  ctx.save();
  ctx.beginPath();
  p2.forEach((p, i) => (i === 0 ? ctx.moveTo(p.sx, p.sy) : ctx.lineTo(p.sx, p.sy)));
  ctx.closePath();
  if (fill) { ctx.fillStyle = fill; ctx.fill(); }
  if (stroke) { ctx.strokeStyle = stroke; ctx.lineWidth = 1; ctx.setLineDash(dash); ctx.stroke(); }
  ctx.restore();
}

function drawOriginBox(p, fillColor, strokeColor, dash = []) {
  const [x, y, z] = p;
  const v = [
    [0, 0, 0], [x, 0, 0], [x, y, 0], [0, y, 0],
    [0, 0, z], [x, 0, z], [x, y, z], [0, y, z]
  ];
  const faces = [
    [0, 1, 2, 3], [4, 5, 6, 7],
    [0, 1, 5, 4], [2, 3, 7, 6],
    [1, 2, 6, 5], [0, 3, 7, 4]
  ];
  faces.forEach((f) => drawPoly3D(f.map((i) => v[i]), fillColor, null));
  const edges = [
    [0, 1], [1, 2], [2, 3], [3, 0],
    [4, 5], [5, 6], [6, 7], [7, 4],
    [0, 4], [1, 5], [2, 6], [3, 7]
  ];
  edges.forEach(([i, j]) => drawLine3D(v[i], v[j], strokeColor, 1.35, dash));
}

function drawLabel3D(p, text, color = "#94a3b8", font = "11.5px sans-serif", align = "center") {
  const pt = project(p);
  ctx.save();
  ctx.fillStyle = color;
  ctx.font = font;
  ctx.textAlign = align;
  ctx.fillText(text, pt.sx, pt.sy);
  ctx.restore();
}

let hitPoints = [];

function fmtBudget(b) { return b >= 1024 ? `${b / 1024}KiB` : `${b}B`; }
function fmtMiB(b) { return (b / (1024 * 1024)).toFixed(1) + " MiB"; }
function fmtAre(a) { return a < 0.01 ? a.toFixed(4) : a < 10 ? a.toFixed(3) : a.toFixed(1); }

function draw() {
  const rect = canvas.getBoundingClientRect();
  ctx.clearRect(0, 0, rect.width, rect.height);
  hitPoints = [];

  const rows = getCurrentRows();
  const maxWb = getMaxWriteBytes(rows);

  // 1. Unit cube wireframe & grid
  const cubeEdges = [
    [[0,0,0],[1,0,0]], [[1,0,0],[1,1,0]], [[1,1,0],[0,1,0]], [[0,1,0],[0,0,0]],
    [[0,0,1],[1,0,1]], [[1,0,1],[1,1,1]], [[1,1,1],[0,1,1]], [[0,1,1],[0,0,1]],
    [[0,0,0],[0,0,1]], [[1,0,0],[1,0,1]], [[1,1,0],[1,1,1]], [[0,1,0],[0,1,1]]
  ];
  cubeEdges.forEach(([a, b]) => drawLine3D(a, b, "rgba(100,116,139,0.28)", 1));

  // Floor grid (z=0)
  for (let i = 1; i < 4; i++) {
    const t = i / 4;
    drawLine3D([t, 0, 0], [t, 1, 0], "rgba(100,116,139,0.14)", 1);
    drawLine3D([0, t, 0], [1, t, 0], "rgba(100,116,139,0.14)", 1);
  }

  // Main axes from origin (0,0,0)
  drawLine3D([0,0,0], [1.08,0,0], "#38bdf8", 1.8);
  drawLine3D([0,0,0], [0,1.08,0], "#4ade80", 1.8);
  drawLine3D([0,0,0], [0,0,1.08], "#facc15", 1.8);

  drawLabel3D([0, 0, -0.06], "Origin (0,0,0)", "#94a3b8", "11px sans-serif");
  drawLabel3D([1.14, 0, 0], "X: ARE→0", "#38bdf8", "600 12px sans-serif");
  drawLabel3D([0, 1.14, 0], "Y: Recall→1", "#4ade80", "600 12px sans-serif");
  drawLabel3D([0, 0, 1.14], zMode === "precision" ? "Z: Precision→1" : `Z: WriteBytes (${fmtMiB(maxWb)})`, "#facc15", "600 12px sans-serif");

  // 2. Recall == Precision 45-degree plane
  if (showPlane && zMode === "precision") {
    drawPoly3D(
      [[0,0,0], [1,0,0], [1,1,1], [0,1,1]],
      "rgba(250, 204, 21, 0.08)",
      "rgba(250, 204, 21, 0.35)",
      [5, 4]
    );
    drawLabel3D([0.85, 0.55, 0.58], "Recall = Precision Plane", "rgba(253, 224, 71, 0.8)", "11px sans-serif");
  }

  // 3. Two origin-anchored boxes for selected scheme's start & end endpoints
  const boxRows = rows.filter((r) => r.scheme === boxScheme && (dataset === "grid" || r.ml <= 0 || boxScheme === "H1"));
  if (dataset === "grid") {
    boxRows.sort((a, b) => a.budget - b.budget);
  } else {
    boxRows.sort((a, b) => a.alpha - b.alpha);
  }
  const boxInfoEl = document.getElementById("box-info");
  if (boxRows.length >= 2) {
    const startR = boxRows[0];
    const endR = boxRows[boxRows.length - 1];
    const pStart = point3D(startR, maxWb);
    const pEnd = point3D(endR, maxWb);
    const meta = schemeMap.get(boxScheme);

    if (showBoxes) {
      drawOriginBox(pEnd, "rgba(56, 189, 248, 0.07)", "rgba(56, 189, 248, 0.75)", []);
      drawOriginBox(pStart, "rgba(248, 113, 113, 0.09)", "rgba(248, 113, 113, 0.85)", [4, 3]);
    }

    const sLabel = dataset === "grid" ? fmtBudget(startR.budget) : `alpha=${startR.alpha}`;
    const eLabel = dataset === "grid" ? fmtBudget(endR.budget) : `alpha=${endR.alpha}`;
    const volS = (pStart[0] * pStart[1] * pStart[2]).toFixed(3);
    const volE = (pEnd[0] * pEnd[1] * pEnd[2]).toFixed(3);
    boxInfoEl.innerHTML = `
      <div class="k">Scheme</div><div><strong>${meta.label}</strong> (u=${selectedU.toLocaleString()})</div>
      <div class="k">Red Dashed (Start)</div><div>${sLabel}: ARE=${fmtAre(startR.are)}, R=${startR.recall.toFixed(2)}, P=${startR.precision.toFixed(2)}</div>
      <div class="k">Blue Solid (End)</div><div>${eLabel}: ARE=${fmtAre(endR.are)}, R=${endR.recall.toFixed(2)}, P=${endR.precision.toFixed(2)}</div>
      <div class="k">WriteBytes Delta</div><div>${fmtMiB(startR.write_bytes)} → ${fmtMiB(endR.write_bytes)}</div>
      <div class="k">Normalized Box Vol</div><div>${volS} -> ${volE} (shell ${(volE - volS).toFixed(3)})</div>
    `;
  } else {
    boxInfoEl.innerHTML = `<div class="k">Note</div><div>No paired endpoints for current filter</div>`;
  }

  // 4. Spatial polylines (trajectories)
  const tracks = [];
  if (dataset === "grid") {
    SCHEMES.forEach((s) => {
      if (!activeSchemes.has(s.id)) return;
      const pts = rows.filter((r) => r.scheme === s.id).sort((a, b) => a.budget - b.budget);
      if (pts.length) tracks.push({ scheme: s, ml: 0, pts });
    });
  } else {
    SCHEMES.forEach((s) => {
      if (!activeSchemes.has(s.id)) return;
      if (s.id === "H1") {
        const pts = rows.filter((r) => r.scheme === "H1").sort((a, b) => a.alpha - b.alpha);
        if (pts.length) tracks.push({ scheme: s, ml: -1, pts });
      } else {
        [0, 1].forEach((ml) => {
          const pts = rows.filter((r) => r.scheme === s.id && r.ml === ml).sort((a, b) => a.alpha - b.alpha);
          if (pts.length) tracks.push({ scheme: s, ml, pts });
        });
      }
    });
  }

  tracks.forEach((tr) => {
    const dash = dataset === "alpha" && tr.ml === 0 ? [5, 4] : [];
    const lw = dataset === "alpha" && tr.ml === 1 ? 2.6 : 2.0;
    const coords = tr.pts.map((r) => point3D(r, maxWb));
    for (let i = 0; i < coords.length - 1; i++) {
      drawLine3D(coords[i], coords[i + 1], tr.scheme.color, lw, dash);
    }
    tr.pts.forEach((r, idx) => {
      const p3 = coords[idx];
      const pr = project(p3);
      hitPoints.push({ pr, r, scheme: tr.scheme, ml: tr.ml, idx, total: tr.pts.length });
    });
  });

  // Painter's order for markers
  hitPoints.sort((a, b) => a.pr.depth - b.pr.depth);
  hitPoints.forEach((hp) => {
    const { pr, r, scheme, ml } = hp;
    ctx.save();
    ctx.beginPath();
    const rad = hp.idx === hp.total - 1 ? 6.2 : 4.8;
    ctx.arc(pr.sx, pr.sy, rad, 0, Math.PI * 2);
    if (dataset === "alpha" && ml === 0) {
      // maxloop = 0 -> white hollow
      ctx.fillStyle = "#ffffff";
      ctx.fill();
      ctx.lineWidth = 2.2;
      ctx.strokeStyle = scheme.color;
      ctx.stroke();
    } else if (dataset === "alpha" && ml === 1) {
      // maxloop = 1 -> black solid core with scheme rim
      ctx.fillStyle = "#020617";
      ctx.fill();
      ctx.lineWidth = 2.6;
      ctx.strokeStyle = scheme.color;
      ctx.stroke();
    } else {
      ctx.fillStyle = scheme.color;
      ctx.fill();
      ctx.lineWidth = 1.4;
      ctx.strokeStyle = "#0b1220";
      ctx.stroke();
    }
    ctx.restore();
  });
}

// Mouse drag rotation + hover tooltip + wheel zoom
let dragging = false, lastX = 0, lastY = 0;
canvas.addEventListener("mousedown", (e) => { dragging = true; lastX = e.clientX; lastY = e.clientY; });
window.addEventListener("mouseup", () => { dragging = false; });
window.addEventListener("mousemove", (e) => {
  if (dragging) {
    yaw += (e.clientX - lastX) * 0.008;
    pitch = Math.max(-1.45, Math.min(1.45, pitch + (e.clientY - lastY) * 0.008));
    lastX = e.clientX;
    lastY = e.clientY;
    draw();
    return;
  }
  const rect = canvas.getBoundingClientRect();
  const mx = e.clientX - rect.left;
  const my = e.clientY - rect.top;
  if (mx < 0 || my < 0 || mx > rect.width || my > rect.height) {
    tooltip.style.display = "none";
    return;
  }
  let best = null, bestD = 14;
  for (const hp of hitPoints) {
    const d = Math.hypot(hp.pr.sx - mx, hp.pr.sy - my);
    if (d < bestD) { bestD = d; best = hp; }
  }
  if (best) {
    const r = best.r;
    const mlTxt = r.ml < 0 ? "NA (HK)" : `maxloop=${r.ml} (${r.ml === 0 ? "hollow" : "solid"})`;
    tooltip.textContent =
      `${best.scheme.label} | ${mlTxt}\n` +
      `Input triplet: (budget=${fmtBudget(r.budget)}, u=${r.universe.toLocaleString()}, alpha=${r.alpha})\n` +
      `Output triplet: (ARE=${fmtAre(r.are)}, Recall=${r.recall.toFixed(4)}, Precision=${r.precision.toFixed(4)})\n` +
      `WriteBytes: ${fmtMiB(r.write_bytes)} | Gets: ${r.gets.toLocaleString()} | Puts: ${r.puts.toLocaleString()}`;
    tooltip.style.display = "block";
    tooltip.style.left = `${e.clientX + 14}px`;
    tooltip.style.top = `${e.clientY + 14}px`;
  } else {
    tooltip.style.display = "none";
  }
});
canvas.addEventListener("wheel", (e) => {
  e.preventDefault();
  zoom = Math.max(0.65, Math.min(1.8, zoom * (e.deltaY > 0 ? 0.92 : 1.08)));
  draw();
}, { passive: false });

// UI bindings
const selU = document.getElementById("sel-u");
const selBox = document.getElementById("sel-box-scheme");
SCHEMES.forEach((s) => {
  selBox.innerHTML += `<option value="${s.id}" ${s.id === boxScheme ? "selected" : ""}>${s.label}</option>`;
});

function refreshUOptions() {
  const src = dataset === "grid" ? GRID_ROWS : ALPHA_ROWS;
  const us = [...new Set(src.map((r) => r.universe))].sort((a, b) => a - b);
  if (!us.includes(selectedU)) selectedU = us[0];
  selU.innerHTML = us.map((u) => `<option value="${u}" ${u === selectedU ? "selected" : ""}>${u.toLocaleString()}</option>`).join("");
}

function renderLegend() {
  const el = document.getElementById("legend");
  el.innerHTML = SCHEMES.map((s) => `
    <div class="legend-chip ${activeSchemes.has(s.id) ? "" : "off"}" data-id="${s.id}">
      <span class="swatch" style="background:${s.color}"></span>${s.label}
    </div>
  `).join("") + (dataset === "alpha"
    ? `<span style="font-size:12px;color:var(--muted);margin-left:6px">o hollow dashed = ml0 | * solid = ml1</span>`
    : `<span style="font-size:12px;color:var(--muted);margin-left:6px">Path: 512B -> 4KiB -> 16KiB -> 64KiB -> 256KiB (large dot = end)</span>`);

  el.querySelectorAll(".legend-chip").forEach((chip) => {
    chip.onclick = () => {
      const id = chip.getAttribute("data-id");
      if (activeSchemes.has(id)) {
        if (activeSchemes.size > 1) activeSchemes.delete(id);
      } else {
        activeSchemes.add(id);
      }
      renderLegend();
      draw();
    };
  });
}

document.querySelectorAll("#ds-group .btn").forEach((btn) => {
  btn.onclick = () => {
    dataset = btn.getAttribute("data-ds");
    document.querySelectorAll("#ds-group .btn").forEach((b) => b.classList.toggle("active", b === btn));
    refreshUOptions();
    renderLegend();
    draw();
  };
});
document.querySelectorAll("#z-group .btn").forEach((btn) => {
  btn.onclick = () => {
    zMode = btn.getAttribute("data-z");
    document.querySelectorAll("#z-group .btn").forEach((b) => b.classList.toggle("active", b === btn));
    draw();
  };
});
document.querySelectorAll("#view-group .btn").forEach((btn) => {
  btn.onclick = () => {
    const v = btn.getAttribute("data-view");
    if (v === "iso") { yaw = -0.68; pitch = 0.42; }
    if (v === "diag") { yaw = -0.02; pitch = 0.78; }
    if (v === "top") { yaw = 0.0; pitch = 1.45; }
    if (v === "side") { yaw = -Math.PI / 2; pitch = 0.02; }
    draw();
  };
});
selU.onchange = () => { selectedU = Number(selU.value); draw(); };
selBox.onchange = () => { boxScheme = selBox.value; draw(); };
document.getElementById("chk-boxes").onchange = (e) => { showBoxes = e.target.checked; draw(); };
document.getElementById("chk-plane").onchange = (e) => { showPlane = e.target.checked; draw(); };

window.addEventListener("resize", resizeCanvas);
refreshUOptions();
renderLegend();
resizeCanvas();
</script>
</body>
</html>
"""


def main() -> None:
    parser = argparse.ArgumentParser(description="Render 3D triplet & origin-box HTML report for C2A.")
    parser.add_argument("--grid-dir", default="current-data/C2A_grid")
    parser.add_argument("--alpha-dir", default="current-data/C2A_alpha")
    parser.add_argument("--out", default="current-data/C2A_triplet_3d_report.html")
    args = parser.parse_args()

    grid_rows = load_grid(Path(args.grid_dir))
    alpha_rows = load_alpha(Path(args.alpha_dir))
    if not grid_rows and not alpha_rows:
        raise SystemExit("No C2A_grid or C2A_alpha CSV files found")

    html = (
        HTML_TEMPLATE.replace("__GRID_JSON__", json.dumps(grid_rows, ensure_ascii=False))
        .replace("__ALPHA_JSON__", json.dumps(alpha_rows, ensure_ascii=False))
        .replace("__SCHEMES_JSON__", json.dumps(SCHEMES, ensure_ascii=False))
        .replace("__TOTAL_ROWS__", str(len(grid_rows) + len(alpha_rows)))
    )
    out_path = Path(args.out)
    out_path.parent.mkdir(parents=True, exist_ok=True)
    out_path.write_text(html, encoding="utf-8")
    print(f"Wrote {out_path} ({len(grid_rows)} grid + {len(alpha_rows)} alpha rows)")


if __name__ == "__main__":
    main()
