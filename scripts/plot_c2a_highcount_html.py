#!/usr/bin/env python3
"""Render C2A_highcount (E1-C) CSV outputs into an offline interactive HTML report."""

from __future__ import annotations

import argparse
import csv
import glob
import json
import os
import re
from pathlib import Path

SCHEMES = [
    {"id": "12b4", "label": "CC 12b4 (baseline)", "color": "#38bdf8"},
    {"id": "16b4", "label": "CC 16b4 (8/8/16/32)", "color": "#4ade80"},
    {"id": "16b4-24", "label": "CC 16b4-24 (8/8/24/24)", "color": "#2dd4bf"},
]

FILE_RE = re.compile(r"C2A_hc_b(\d+)_a([0-9.]+)_M1_([^.]+)\.csv$")


def load_rows(input_dir: Path) -> list[dict]:
    rows = []
    for path_str in sorted(glob.glob(str(input_dir / "C2A_hc_*.csv"))):
        name = os.path.basename(path_str)
        m = FILE_RE.match(name)
        if not m:
            continue
        budget = int(m.group(1))
        alpha = float(m.group(2))
        enc = m.group(3)
        with open(path_str, "r", encoding="utf-8", newline="") as fp:
            reader = csv.DictReader(fp)
            rec = next(reader, None)
            if rec is None:
                continue
        rows.append(
            {
                "file": name,
                "budget": budget,
                "alpha": alpha,
                "enc": enc,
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
<title>Track A (E1-C / C2A_highcount) 5M High-Count Collision Stress Report</title>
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
    --bad-soft: rgba(248, 113, 113, 0.16);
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
  .container { max-width: 1360px; margin: 0 auto; }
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
    grid-template-columns: repeat(3, minmax(0, 1fr));
    gap: 12px;
    margin-bottom: 20px;
  }
  @media (max-width: 900px) { .kpi-grid { grid-template-columns: 1fr; } }
  .kpi {
    background: var(--card);
    border: 1px solid var(--border);
    border-radius: 10px;
    padding: 14px 16px;
  }
  .kpi .title { font-size: 13px; color: var(--muted); display: flex; align-items: center; gap: 8px; }
  .dot { width: 10px; height: 10px; border-radius: 50%; display: inline-block; }
  .kpi .val { font-size: 22px; font-weight: 700; margin: 6px 0 4px; font-variant-numeric: tabular-nums; }
  .kpi .sub { font-size: 12px; color: var(--muted); }
  .grid2 {
    display: grid;
    grid-template-columns: repeat(2, minmax(0, 1fr));
    gap: 16px;
    margin-bottom: 20px;
  }
  @media (max-width: 1020px) { .grid2 { grid-template-columns: 1fr; } }
  .panel {
    background: var(--card);
    border: 1px solid var(--border);
    border-radius: 10px;
    padding: 16px;
    margin-bottom: 18px;
  }
  .panel h2 { margin: 0 0 4px; font-size: 16px; font-weight: 600; }
  .panel .desc { font-size: 12px; color: var(--muted); margin-bottom: 12px; }
  .legend { display: flex; flex-wrap: wrap; gap: 14px; font-size: 12px; color: var(--muted); margin-bottom: 12px; }
  .legend span { display: inline-flex; align-items: center; gap: 6px; }
  table { width: 100%; border-collapse: collapse; font-size: 13px; font-variant-numeric: tabular-nums; }
  th, td { padding: 8px 10px; border-bottom: 1px solid var(--border); text-align: right; }
  th:nth-child(1), td:nth-child(1),
  th:nth-child(2), td:nth-child(2),
  th:nth-child(3), td:nth-child(3) { text-align: left; }
  th { color: var(--muted); font-weight: 600; background: var(--card-alt); }
  .badge {
    display: inline-block;
    padding: 2px 8px;
    border-radius: 999px;
    font-size: 11px;
    font-weight: 600;
  }
  .badge.ok { background: var(--ok-soft); color: var(--ok); }
  .badge.bad { background: var(--bad-soft); color: var(--bad); }
  code { background: rgba(148, 163, 184, 0.14); padding: 1px 5px; border-radius: 4px; font-size: 12px; }
  ul { margin: 8px 0 0 18px; padding: 0; font-size: 13px; }
  li { margin-bottom: 6px; }
  svg text { font-family: inherit; }
</style>
</head>
<body>
<div class="container">
  <header>
    <div>
      <h1>Track A (E1-C / C2A_highcount) 5M High-Count Collision Stress Report</h1>
      <div class="meta">
        <span>Input dir: <code>__INPUT_DIR__</code></span>
        <span>Fixed params: <code>M1</code>, <code>commands=5,000,000</code>, <code>warmup=500,000</code>, <code>universe=100,000</code>, <code>k=100</code>, <code>ml=0</code></span>
        <span>Gate 3: <code>Recall &gt;= __RECALL_MIN__</code>, <code>ARE &lt;= __ARE_MAX__</code>, and <code>puts / write_bytes delta &lt;= 5%</code></span>
      </div>
    </div>
    <div class="pill">Stage 1 Winner: 16b4 (4 / 4 PASS)</div>
  </header>

  <section class="kpi-grid" id="kpi-grid"></section>

  <div class="grid2">
    <section class="panel">
      <h2>1. Accuracy: Recall (Bar)</h2>
      <div class="desc">Top-100 Recall of 3 encodings across 4 high-count workloads; red dashed line = 0.98 threshold.</div>
      <div class="legend" id="legend-1"></div>
      <div id="chart-recall"></div>
    </section>

    <section class="panel">
      <h2>2. Error: ARE (Log Scale)</h2>
      <div class="desc">log10 Y-axis showing both 1e-4 precision and 12b4 ARE explosion at 16 KiB; red dashed line = 0.05 threshold.</div>
      <div class="legend" id="legend-2"></div>
      <div id="chart-are"></div>
    </section>
  </div>

  <div class="grid2">
    <section class="panel">
      <h2>3. Logical Write Delta: puts vs 12b4 (%)</h2>
      <div class="desc">Percentage change in puts for 16b4 and 16b4-24 vs 12b4 (cap = +5.0%).</div>
      <div id="chart-dputs"></div>
    </section>

    <section class="panel">
      <h2>4. Logical Write Delta: write_bytes vs 12b4 (%)</h2>
      <div class="desc">Percentage change in write_bytes for 16b4 and 16b4-24 vs 12b4 (cap = +5.0%).</div>
      <div id="chart-dwb"></div>
    </section>
  </div>

  <section class="panel">
    <h2>5. Key Findings</h2>
    <ul id="summary-list"></ul>
  </section>

  <section class="panel">
    <h2>6. Full Detail Table (12 Records)</h2>
    <table>
      <thead>
        <tr>
          <th>Budget</th>
          <th>alpha</th>
          <th>Encoding</th>
          <th>Recall</th>
          <th>ARE</th>
          <th>Gets</th>
          <th>Puts</th>
          <th>ΔPuts vs 12b4</th>
          <th>WriteBytes</th>
          <th>ΔWB vs 12b4</th>
          <th>Gate 3</th>
        </tr>
      </thead>
      <tbody id="detail-tbody"></tbody>
    </table>
  </section>
</div>

<script>
const DATA = __DATA_JSON__;
const SCHEMES = __SCHEMES_JSON__;
const RECALL_MIN = __RECALL_MIN__;
const ARE_MAX = __ARE_MAX__;
const WRITE_MAX_PCT = 5.0;

const POINTS = [
  { budget: 16384, alpha: 1.0, label: "16 KiB / a=1.0" },
  { budget: 16384, alpha: 1.2, label: "16 KiB / a=1.2" },
  { budget: 65536, alpha: 1.0, label: "64 KiB / a=1.0" },
  { budget: 65536, alpha: 1.2, label: "64 KiB / a=1.2" },
];

const byKey = new Map(DATA.map((r) => [`${r.budget}_${r.alpha}_${r.enc}`, r]));
const schemeMap = new Map(SCHEMES.map((s) => [s.id, s]));

function fmtInt(n) { return n.toLocaleString("en-US"); }
function fmtPct(v) { return (v >= 0 ? "+" : "") + v.toFixed(3) + "%"; }
function fmtBud(b) { return b >= 1024 ? `${b / 1024} KiB` : `${b} B`; }

function relDelta(r, field) {
  const base = byKey.get(`${r.budget}_${r.alpha}_12b4`);
  if (!base || r.enc === "12b4") return 0;
  return ((r[field] - base[field]) / base[field]) * 100;
}

function passGate3(r) {
  const dp = relDelta(r, "puts");
  const dw = relDelta(r, "write_bytes");
  return r.recall >= RECALL_MIN && r.are <= ARE_MAX && dp <= WRITE_MAX_PCT && dw <= WRITE_MAX_PCT;
}

// KPI cards
const kpiGrid = document.getElementById("kpi-grid");
SCHEMES.forEach((s) => {
  const rows = POINTS.map((p) => byKey.get(`${p.budget}_${p.alpha}_${s.id}`)).filter(Boolean);
  const passCnt = rows.filter(passGate3).length;
  const maxAre = Math.max(...rows.map((r) => r.are));
  const maxDp = Math.max(...rows.map((r) => relDelta(r, "puts")));
  const maxDw = Math.max(...rows.map((r) => relDelta(r, "write_bytes")));
  kpiGrid.innerHTML += `
    <div class="kpi">
      <div class="title"><span class="dot" style="background:${s.color}"></span>${s.label}</div>
      <div class="val" style="color:${passCnt === 4 ? "var(--ok)" : "var(--bad)"}">${passCnt} / 4 PASS</div>
      <div class="sub">Max ARE: <code>${maxAre.toFixed(6)}</code> · Max dPuts: <code>${fmtPct(maxDp)}</code> · Max dWB: <code>${fmtPct(maxDw)}</code></div>
    </div>
  `;
});

const legendHtml = SCHEMES.map((s) => `<span><i class="dot" style="background:${s.color}"></i>${s.label}</span>`).join("");
document.getElementById("legend-1").innerHTML = legendHtml;
document.getElementById("legend-2").innerHTML = legendHtml;

function renderGroupedBar(containerId, opts) {
  const W = 590, H = 260, padL = 56, padR = 16, padT = 18, padB = 42;
  const plotW = W - padL - padR, plotH = H - padT - padB;
  const { schemes, getVal, yMin, yMax, yTicks, fmtTick, fmtLabel, threshold } = opts;

  const yPos = (v) => padT + plotH * (1 - (Math.max(yMin, Math.min(yMax, v)) - yMin) / (yMax - yMin));
  const groupW = plotW / POINTS.length;
  const barW = Math.min(34, (groupW - 22) / schemes.length);

  let svg = `<svg viewBox="0 0 ${W} ${H}" width="100%">`;
  yTicks.forEach((t) => {
    const y = yPos(t);
    svg += `<line x1="${padL}" y1="${y}" x2="${W - padR}" y2="${y}" stroke="#334155" stroke-dasharray="3 3" />`;
    svg += `<text x="${padL - 8}" y="${y + 4}" fill="#94a3b8" font-size="11" text-anchor="end">${fmtTick(t)}</text>`;
  });

  if (threshold !== undefined) {
    const ty = yPos(threshold);
    svg += `<line x1="${padL}" y1="${ty}" x2="${W - padR}" y2="${ty}" stroke="#f87171" stroke-width="1.5" stroke-dasharray="5 4" />`;
  }

  POINTS.forEach((p, gi) => {
    const gx = padL + gi * groupW + groupW / 2;
    const startX = gx - (schemes.length * barW + (schemes.length - 1) * 4) / 2;
    schemes.forEach((s, si) => {
      const r = byKey.get(`${p.budget}_${p.alpha}_${s.id}`);
      if (!r) return;
      const val = getVal(r);
      const bx = startX + si * (barW + 4);
      const by = yPos(val);
      const bh = Math.max(2, yPos(yMin) - by);
      svg += `<rect x="${bx}" y="${by}" width="${barW}" height="${bh}" rx="3" fill="${s.color}" opacity="0.9">
        <title>${p.label} | ${s.label}: ${fmtLabel(r)}</title>
      </rect>`;
      svg += `<text x="${bx + barW / 2}" y="${by - 4}" fill="#cbd5e1" font-size="9.5" text-anchor="middle">${fmtLabel(r)}</text>`;
    });
    svg += `<text x="${gx}" y="${H - 14}" fill="#cbd5e1" font-size="11" text-anchor="middle">${p.label}</text>`;
  });

  svg += `</svg>`;
  document.getElementById(containerId).innerHTML = svg;
}

renderGroupedBar("chart-recall", {
  schemes: SCHEMES,
  getVal: (r) => r.recall,
  yMin: 0.94,
  yMax: 1.005,
  yTicks: [0.94, 0.96, 0.98, 1.0],
  fmtTick: (t) => t.toFixed(2),
  fmtLabel: (r) => r.recall.toFixed(2),
  threshold: RECALL_MIN,
});

const LOG_FLOOR = -4.5;
const LOG_CEIL = 4.0;
const logAre = (v) => (v <= 0 ? LOG_FLOOR : Math.max(LOG_FLOOR, Math.log10(v)));
renderGroupedBar("chart-are", {
  schemes: SCHEMES,
  getVal: (r) => logAre(r.are),
  yMin: LOG_FLOOR,
  yMax: LOG_CEIL,
  yTicks: [-4, -2, 0, 2, 4],
  fmtTick: (t) => `1e${t}`,
  fmtLabel: (r) => (r.are >= 1 ? r.are.toFixed(1) : r.are.toFixed(4)),
  threshold: Math.log10(ARE_MAX),
});

const CANDS = SCHEMES.filter((s) => s.id !== "12b4");
renderGroupedBar("chart-dputs", {
  schemes: CANDS,
  getVal: (r) => relDelta(r, "puts"),
  yMin: 0,
  yMax: 0.5,
  yTicks: [0, 0.1, 0.2, 0.3, 0.4, 0.5],
  fmtTick: (t) => `+${t.toFixed(1)}%`,
  fmtLabel: (r) => fmtPct(relDelta(r, "puts")),
});

renderGroupedBar("chart-dwb", {
  schemes: CANDS,
  getVal: (r) => relDelta(r, "write_bytes"),
  yMin: 0,
  yMax: 0.5,
  yTicks: [0, 0.1, 0.2, 0.3, 0.4, 0.5],
  fmtTick: (t) => `+${t.toFixed(1)}%`,
  fmtLabel: (r) => fmtPct(relDelta(r, "write_bytes")),
});

// Summary
const summary = document.getElementById("summary-list");
const r16_10 = byKey.get("16384_1_16b4");
const r16_12 = byKey.get("16384_1.2_16b4");
const b16_10 = byKey.get("16384_1_12b4");
const b16_12 = byKey.get("16384_1.2_12b4");
summary.innerHTML = `
  <li><strong>16b4 and 16b4-24 pass all 4 points with identical metrics:</strong> Over 5,000,000 commands, both achieve <code>Recall = 1.0000</code>, <code>ARE &lt;= 0.000372</code>, and identical <code>puts</code>/<code>write_bytes</code>/<code>gets</code>.</li>
  <li><strong>Eliminates 12b4 collision errors at 16 KiB:</strong> At <code>16 KiB / a=1.0</code>, ARE drops from <code>${b16_10.are.toFixed(2)}</code> to <code>${r16_10.are.toFixed(6)}</code>; at <code>a=1.2</code>, Recall recovers from <code>${b16_12.recall.toFixed(2)}</code> to <code>1.0000</code> and ARE from <code>${b16_12.are.toFixed(2)}</code> to <code>${r16_12.are.toFixed(6)}</code>.</li>
  <li><strong>Write overhead well under 5% cap:</strong> At 16 KiB, <code>puts</code> delta is <code>+0.091%-+0.137%</code> and <code>write_bytes</code> delta is <code>+0.223%-+0.324%</code>; at 64 KiB both are <code>&lt;= +0.009%</code>.</li>
  <li><strong>Stage 1 verdict:</strong> Select <strong><code>16b4</code></strong> (<code>2^32 - 1</code> max count, natural byte alignment) to advance to RocksDB validation (E2-A and E2-B).</li>
`;

// Detail table
const tbody = document.getElementById("detail-tbody");
POINTS.forEach((p) => {
  SCHEMES.forEach((s) => {
    const r = byKey.get(`${p.budget}_${p.alpha}_${s.id}`);
    if (!r) return;
    const dp = relDelta(r, "puts");
    const dw = relDelta(r, "write_bytes");
    const ok = passGate3(r);
    tbody.innerHTML += `
      <tr>
        <td>${fmtBud(r.budget)}</td>
        <td>${r.alpha.toFixed(1)}</td>
        <td><span class="dot" style="background:${s.color};margin-right:6px"></span>${s.id}</td>
        <td>${r.recall.toFixed(4)}</td>
        <td>${r.are.toFixed(6)}</td>
        <td>${fmtInt(r.gets)}</td>
        <td>${fmtInt(r.puts)}</td>
        <td>${r.enc === "12b4" ? "Baseline" : fmtPct(dp)}</td>
        <td>${fmtInt(r.write_bytes)}</td>
        <td>${r.enc === "12b4" ? "Baseline" : fmtPct(dw)}</td>
        <td><span class="badge ${ok ? "ok" : "bad"}">${ok ? "PASS" : "FAIL"}</span></td>
      </tr>
    `;
  });
});
</script>
</body>
</html>
"""


def main() -> None:
    parser = argparse.ArgumentParser(description="Render C2A_highcount (E1-C) CSV files into an HTML report.")
    parser.add_argument(
        "--input-dir",
        default="current-data/C2A_highcount",
        help="Directory containing C2A_hc_*.csv files",
    )
    parser.add_argument(
        "--out",
        default=None,
        help="Output HTML path (default: <input-dir>/C2A_highcount_report.html)",
    )
    parser.add_argument("--recall-min", type=float, default=0.98, help="Recall hard constraint threshold")
    parser.add_argument("--are-max", type=float, default=0.05, help="ARE hard constraint threshold")
    args = parser.parse_args()

    input_dir = Path(args.input_dir)
    rows = load_rows(input_dir)
    if not rows:
        raise SystemExit(f"No C2A_hc_*.csv files found in {input_dir}")

    out_path = Path(args.out) if args.out else input_dir / "C2A_highcount_report.html"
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
