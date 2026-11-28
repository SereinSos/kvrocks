#!/usr/bin/env python3
"""Aggregate C2B3_* multi-instance RocksDB penetration runs into an offline interactive HTML report."""

from __future__ import annotations

import argparse
import csv
import glob
import json
import re
from pathlib import Path

EXP_ORDER = [
    {"id": "C2B3_title64_wh", "label": "64B Item · write-heavy (512/2048B)"},
    {"id": "C2B3_title64_wh_p1024", "label": "64B Item · write-heavy (1024B)"},
    {"id": "C2B3_title64_wh_enc16bn_ml1", "label": "64B Item · 16b-narrow (ml=1)"},
    {"id": "C2B3_title64_wh_enc_16b4_ml0", "label": "64B Item · 16b4 (ml=0)"},
    {"id": "C2B3_title64_wh_enc_16b4-24_ml0", "label": "64B Item · 16b4-24 (ml=0)"},
    {"id": "C2B3_title128_wh", "label": "128B Item · write-heavy"},
    {"id": "C2B3_title64_rh", "label": "64B Item · read-heavy"},
]

CASE_COLOR = {
    "M1": "#38bdf8",
    "M10": "#facc15",
    "M4": "#a78bfa",
    "M11": "#f472b6",
    "H1": "#fb923c",
    "H3": "#4ade80",
    "H10": "#2dd4bf",
}

DIR_RE = re.compile(r"^(?P<ts>\d{8}_\d{6})_(?P<exp>C2B3_[A-Za-z0-9_-]+?)_(?:\d+[KM]_|[0-9]+_)")


def parse_float(v: str | None) -> float | None:
    if v is None or v == "" or v == "NA":
        return None
    try:
        return float(v)
    except ValueError:
        return None


def parse_int(v: str | None) -> int | None:
    if v is None or v == "" or v == "NA":
        return None
    try:
        return int(v)
    except ValueError:
        return None


def discover_runs(data_dir: Path) -> list[dict]:
    latest_by_exp: dict[str, tuple[str, Path]] = {}
    for entry in sorted(data_dir.iterdir()):
        if not entry.is_dir():
            continue
        m = DIR_RE.match(entry.name)
        if not m:
            continue
        ts, exp = m.group("ts"), m.group("exp")
        if exp not in latest_by_exp or ts > latest_by_exp[exp][0]:
            latest_by_exp[exp] = (ts, entry)

    rows: list[dict] = []
    for exp, (ts, run_dir) in sorted(latest_by_exp.items()):
        csvs = [
            p for p in sorted(glob.glob(str(run_dir / "results_*.csv")))
            if not re.search(r"/results_[MH]\d+_", p)
        ]
        if not csvs:
            continue
        page_override = 1024 if "_p1024" in exp else 0
        with open(csvs[0], "r", encoding="utf-8", newline="") as fp:
            for rec in csv.DictReader(fp):
                cid = rec["case_id"]
                default_ps = 2048 if cid in ("M4", "M11", "H4", "H11") else 512
                rows.append(
                    {
                        "exp": exp,
                        "ts": ts,
                        "run_dir": run_dir.name,
                        "case_id": cid,
                        "algo": rec["algo"],
                        "page_size": page_override or default_ps,
                        "commands": parse_int(rec.get("commands")),
                        "measured": parse_int(rec.get("measured")),
                        "gets": parse_int(rec.get("gets")),
                        "mget_keys": parse_int(rec.get("mget_keys")),
                        "puts": parse_int(rec.get("puts")),
                        "write_bytes": parse_int(rec.get("write_bytes")),
                        "p50_us": parse_float(rec.get("p50_us")),
                        "p99_us": parse_float(rec.get("p99_us")),
                        "block_cache_hit_ratio": parse_float(rec.get("block_cache_hit_ratio")),
                        "compaction_write_bytes": parse_int(rec.get("compaction_write_bytes")),
                        "wal_bytes": parse_int(rec.get("wal_bytes")),
                        "flush_bytes": parse_int(rec.get("flush_bytes")),
                        "write_amp": parse_float(rec.get("write_amp")),
                        "space_amp_after_flush": parse_float(rec.get("space_amp_after_flush")),
                        "space_amp_after_compact": parse_float(rec.get("space_amp_after_compact")),
                        "peak_sst_bytes": parse_int(rec.get("peak_sst_bytes")),
                        "bucket_page_util": parse_float(rec.get("bucket_page_util")),
                        "bucket_payload_ratio": parse_float(rec.get("bucket_payload_ratio")),
                        "recall": parse_float(rec.get("recall")),
                        "are": parse_float(rec.get("are")),
                        "notes": rec.get("notes", ""),
                    }
                )
    return rows


HTML_TEMPLATE = """<!DOCTYPE html>
<html lang="zh-CN">
<head>
<meta charset="UTF-8" />
<meta name="viewport" content="width=device-width, initial-scale=1.0" />
<title>Track B3 (C2B3) Multi-Instance Cache Penetration Report: Bar + Line</title>
<style>
  :root {
    --bg: #0f172a; --card: #1e293b; --card-alt: #172033; --border: #334155;
    --text: #e2e8f0; --muted: #94a3b8; --ok: #4ade80; --ok-soft: rgba(74,222,128,0.16);
    --warn: #facc15; --bad: #f87171; --accent: #38bdf8;
  }
  * { box-sizing: border-box; }
  body { margin: 0; padding: 24px; background: var(--bg); color: var(--text); font-family: -apple-system, BlinkMacSystemFont, "Segoe UI", Roboto, "PingFang SC", "Microsoft YaHei", sans-serif; line-height: 1.55; }
  .container { max-width: 1460px; margin: 0 auto; }
  header { display: flex; flex-wrap: wrap; justify-content: space-between; align-items: flex-start; gap: 16px; border-bottom: 1px solid var(--border); padding-bottom: 16px; margin-bottom: 20px; }
  h1 { margin: 0 0 6px; font-size: 22px; font-weight: 600; }
  .meta { color: var(--muted); font-size: 13px; display: flex; flex-wrap: wrap; gap: 14px; }
  .pill { padding: 6px 14px; border-radius: 999px; font-size: 13px; font-weight: 600; background: var(--ok-soft); color: var(--ok); border: 1px solid rgba(74,222,128,0.4); }
  .toolbar { display: flex; flex-wrap: wrap; justify-content: space-between; align-items: center; gap: 12px; background: var(--card); border: 1px solid var(--border); border-radius: 10px; padding: 12px 16px; margin-bottom: 18px; }
  .btn-group { display: flex; flex-wrap: wrap; gap: 8px; align-items: center; }
  .toggle-btn { padding: 5px 11px; border-radius: 999px; border: 1px solid var(--border); background: var(--card-alt); color: var(--text); font-size: 12px; cursor: pointer; }
  .toggle-btn.active { border-color: var(--accent); color: var(--accent); background: rgba(56,189,248,0.14); }
  .grid-2 { display: grid; grid-template-columns: repeat(2, minmax(0, 1fr)); gap: 18px; margin-bottom: 20px; }
  @media (max-width: 1080px) { .grid-2 { grid-template-columns: 1fr; } }
  .card { background: var(--card); border: 1px solid var(--border); border-radius: 10px; padding: 16px 18px; margin-bottom: 20px; }
  .grid-2 .card { margin-bottom: 0; }
  .card h2 { margin: 0 0 4px; font-size: 15px; font-weight: 600; }
  .card .desc { color: var(--muted); font-size: 12.5px; margin-bottom: 12px; }
  svg { width: 100%; height: auto; display: block; }
  .tooltip { position: fixed; pointer-events: none; z-index: 999; background: #020617; color: #f8fafc; border: 1px solid #475569; border-radius: 8px; padding: 10px 12px; font-size: 12px; line-height: 1.5; box-shadow: 0 10px 28px rgba(0,0,0,0.5); display: none; white-space: pre; font-variant-numeric: tabular-nums; }
  .table-wrap { overflow-x: auto; }
  table { width: 100%; border-collapse: collapse; font-size: 12.5px; font-variant-numeric: tabular-nums; }
  th, td { padding: 8px 10px; border-bottom: 1px solid var(--border); text-align: right; white-space: nowrap; }
  th { background: var(--card-alt); color: var(--muted); font-weight: 600; }
  th:first-child, td:first-child { text-align: left; }
  tr:hover td { background: rgba(148,163,184,0.06); }
  .swatch { display: inline-block; width: 10px; height: 10px; border-radius: 2px; margin-right: 6px; vertical-align: middle; }
  .badge { display: inline-block; padding: 2px 7px; border-radius: 999px; font-size: 11px; font-weight: 600; }
  .badge-ok { background: var(--ok-soft); color: var(--ok); }
  .badge-warn { background: rgba(250,204,21,0.16); color: var(--warn); }
  code { background: #0b1220; border: 1px solid var(--border); padding: 1px 5px; border-radius: 4px; font-family: ui-monospace, SFMono-Regular, Menlo, Consolas, monospace; font-size: 12px; color: #cbd5e1; }
</style>
</head>
<body>
<div class="container">
  <header>
    <div>
      <h1>Track B3 (C2B3) Multi-Instance Cache Penetration Report: Bar + Line</h1>
      <div class="meta">
        <span>Scanned dir: <code>__DATA_DIR__</code> (<strong id="row-count">0</strong> penetration records)</span>
        <span>Penetration criteria: <code>block_cache_hit_ratio &lt; 0.90</code>, <code>flush_bytes &gt; 0</code>, and <code>compaction_write_bytes &gt; 0</code></span>
      </div>
    </div>
    <div class="pill">instances=2000 · threads=8 · bc=64 MiB · 5M cmds</div>
  </header>

  <section class="toolbar">
    <div class="btn-group">
      <span style="font-size:12.5px;color:var(--muted)">Left-axis bar metric:</span>
      <button class="toggle-btn active" data-bar="write_amp">write_amp</button>
      <button class="toggle-btn" data-bar="compaction_mib">Compaction (MiB)</button>
      <button class="toggle-btn" data-bar="wal_mib">WAL (MiB)</button>
    </div>
    <div class="btn-group">
      <span style="font-size:12.5px;color:var(--muted)">Right-axis line metric:</span>
      <button class="toggle-btn active" data-line="p99_us">P99 (us)</button>
      <button class="toggle-btn" data-line="p50_us">P50 (us)</button>
      <button class="toggle-btn" data-line="cache_hit_pct">CacheHit (%)</button>
    </div>
  </section>

  <section class="grid-2" id="charts-grid"></section>

  <section class="card">
    <h2>Full Cache-Penetration Benchmark Details</h2>
    <div class="table-wrap">
      <table>
        <thead>
          <tr>
            <th>Experiment</th>
            <th>Case</th>
            <th>Page Size</th>
            <th>write_amp</th>
            <th>CacheHit</th>
            <th>P50 (us)</th>
            <th>P99 (us)</th>
            <th>WAL (MiB)</th>
            <th>Flush (MiB)</th>
            <th>Compact (MiB)</th>
            <th>SA_flush</th>
            <th>page_util</th>
            <th>Penetration Gate</th>
          </tr>
        </thead>
        <tbody id="detail-tbody"></tbody>
      </table>
    </div>
  </section>
</div>
<div class="tooltip" id="tooltip"></div>
<script>
const ROWS = __DATA_JSON__.map((r) => ({
  ...r,
  compaction_mib: r.compaction_write_bytes !== null ? r.compaction_write_bytes / 1048576 : null,
  wal_mib: r.wal_bytes !== null ? r.wal_bytes / 1048576 : null,
  flush_mib: r.flush_bytes !== null ? r.flush_bytes / 1048576 : null,
  cache_hit_pct: r.block_cache_hit_ratio !== null ? r.block_cache_hit_ratio * 100 : null
}));
const EXP_ORDER = __EXP_ORDER_JSON__;
const CASE_COLOR = __CASE_COLOR_JSON__;

let barMetric = "write_amp";
let lineMetric = "p99_us";
const fmt = (v, d = 2) => (v === null || v === undefined ? "NA" : v.toFixed(d));
document.getElementById("row-count").textContent = String(ROWS.length);

const tooltip = document.getElementById("tooltip");
function showTip(evt, text) {
  tooltip.textContent = text;
  tooltip.style.display = "block";
  const pad = 14;
  let x = evt.clientX + pad, y = evt.clientY + pad;
  const rect = tooltip.getBoundingClientRect();
  if (x + rect.width > window.innerWidth - 10) x = evt.clientX - rect.width - pad;
  if (y + rect.height > window.innerHeight - 10) y = evt.clientY - rect.height - pad;
  tooltip.style.left = `${x}px`; tooltip.style.top = `${y}px`;
}
function hideTip() { tooltip.style.display = "none"; }

function buildBarLineSvg(expRows) {
  const W = 640, H = 295, ml = 56, mr = 58, mt = 20, mb = 40;
  const pw = W - ml - mr, ph = H - mt - mb;
  const maxBar = Math.max(1, ...expRows.map((r) => r[barMetric] || 0)) * 1.15;
  const maxLine = Math.max(10, ...expRows.map((r) => r[lineMetric] || 0)) * 1.15;
  const yBar = (v) => mt + ph * (1 - v / maxBar);
  const yLine = (v) => mt + ph * (1 - v / maxLine);

  let svg = `<svg viewBox="0 0 ${W} ${H}" xmlns="http://www.w3.org/2000/svg">`;
  for (let i = 0; i <= 4; i++) {
    const y = mt + ph * (1 - i / 4);
    svg += `<line x1="${ml}" y1="${y}" x2="${W - mr}" y2="${y}" stroke="#334155" stroke-width="1" opacity="0.55" />`;
    svg += `<text x="${ml - 8}" y="${y + 4}" text-anchor="end" fill="#94a3b8" font-size="10.5">${((maxBar * i) / 4).toFixed(1)}</text>`;
    svg += `<text x="${W - mr + 8}" y="${y + 4}" text-anchor="start" fill="#94a3b8" font-size="10.5">${((maxLine * i) / 4).toFixed(0)}</text>`;
  }
  svg += `<text x="14" y="${mt + ph / 2}" text-anchor="middle" fill="#cbd5e1" font-size="11" transform="rotate(-90 14 ${mt + ph / 2})">${barMetric} (bar)</text>`;
  svg += `<text x="${W - 10}" y="${mt + ph / 2}" text-anchor="middle" fill="#cbd5e1" font-size="11" transform="rotate(90 ${W - 10} ${mt + ph / 2})">${lineMetric} (line)</text>`;

  const step = pw / Math.max(expRows.length, 1);
  const bw = Math.min(34, step * 0.48);
  const pts = [];
  expRows.forEach((r, i) => {
    const cx = ml + i * step + step / 2;
    const col = CASE_COLOR[r.case_id] || "#94a3b8";
    svg += `<text x="${cx}" y="${H - 14}" text-anchor="middle" fill="#cbd5e1" font-size="11.5">${r.case_id}</text>`;
    if (r[barMetric] !== null) {
      const by = yBar(r[barMetric]);
      const tip = `${r.exp} · ${r.case_id} (${r.page_size}B)\\nwrite_amp: ${fmt(r.write_amp)} | CacheHit: ${fmt(r.cache_hit_pct, 1)}%\\nP50: ${fmt(r.p50_us, 1)} us | P99: ${fmt(r.p99_us, 1)} us\\nWAL: ${fmt(r.wal_mib, 1)} MiB | Flush: ${fmt(r.flush_mib, 1)} MiB | Compact: ${fmt(r.compaction_mib, 1)} MiB`;
      svg += `<rect x="${cx - bw / 2}" y="${by}" width="${bw}" height="${Math.max(1, mt + ph - by)}" rx="3" fill="${col}" fill-opacity="0.38" stroke="${col}" stroke-width="1.2" data-tip="${tip}" class="hover-target" />`;
    }
    if (r[lineMetric] !== null) {
      pts.push({ cx, cy: yLine(r[lineMetric]), r, col });
    }
  });
  if (pts.length > 1) {
    const d = pts.map((p, i) => `${i === 0 ? "M" : "L"}${p.cx.toFixed(1)},${p.cy.toFixed(1)}`).join(" ");
    svg += `<path d="${d}" fill="none" stroke="#f8fafc" stroke-width="2" stroke-linejoin="round" />`;
  }
  pts.forEach((p) => {
    const tip = `${p.r.exp} · ${p.r.case_id}\\n${lineMetric}: ${fmt(p.r[lineMetric], 1)} | ${barMetric}: ${fmt(p.r[barMetric], 2)}`;
    svg += `<circle cx="${p.cx.toFixed(1)}" cy="${p.cy.toFixed(1)}" r="4.5" fill="#0f172a" stroke="${p.col}" stroke-width="2.2" data-tip="${tip}" class="hover-target" />`;
  });
  svg += `<line x1="${ml}" y1="${mt + ph}" x2="${W - mr}" y2="${mt + ph}" stroke="#475569" stroke-width="1.2" />`;
  svg += `</svg>`;
  return svg;
}

function renderCharts() {
  const grid = document.getElementById("charts-grid");
  grid.innerHTML = "";
  const seen = new Set(ROWS.map((r) => r.exp));
  const orderedExps = [
    ...EXP_ORDER.filter((e) => seen.has(e.id)),
    ...[...seen].filter((id) => !EXP_ORDER.some((e) => e.id === id)).map((id) => ({ id, label: id }))
  ];
  orderedExps.forEach((e) => {
    const expRows = ROWS.filter((r) => r.exp === e.id);
    const card = document.createElement("div");
    card.className = "card";
    card.innerHTML = `<h2>${e.label}</h2><div class="desc">Exp ID: <code>${e.id}</code></div>${buildBarLineSvg(expRows)}`;
    grid.appendChild(card);
  });
  document.querySelectorAll(".hover-target").forEach((el) => {
    el.addEventListener("mousemove", (e) => showTip(e, el.getAttribute("data-tip").replace(/\\\\n/g, "\\n")));
    el.addEventListener("mouseleave", hideTip);
  });
}

document.getElementById("detail-tbody").innerHTML = ROWS.map((r) => {
  const penOk = r.block_cache_hit_ratio !== null && r.block_cache_hit_ratio < 0.90 && (r.flush_bytes || 0) > 0 && (r.compaction_write_bytes || 0) > 0;
  const col = CASE_COLOR[r.case_id] || "#94a3b8";
  return `<tr>
    <td><code>${r.exp}</code></td>
    <td><span class="swatch" style="background:${col}"></span><strong>${r.case_id}</strong></td>
    <td>${r.page_size} B</td>
    <td>${fmt(r.write_amp)}</td>
    <td>${fmt(r.cache_hit_pct, 1)}%</td>
    <td>${fmt(r.p50_us, 1)}</td>
    <td>${fmt(r.p99_us, 1)}</td>
    <td>${fmt(r.wal_mib, 1)}</td>
    <td>${fmt(r.flush_mib, 1)}</td>
    <td>${fmt(r.compaction_mib, 1)}</td>
    <td>${fmt(r.space_amp_after_flush)}</td>
    <td>${r.bucket_page_util !== null ? (r.bucket_page_util * 100).toFixed(1) + "%" : "NA"}</td>
    <td><span class="badge ${penOk ? "badge-ok" : "badge-warn"}">${penOk ? "Valid" : "Check"}</span></td>
  </tr>`;
}).join("");

document.querySelectorAll("[data-bar]").forEach((b) => {
  b.onclick = () => {
    barMetric = b.getAttribute("data-bar");
    document.querySelectorAll("[data-bar]").forEach((x) => x.classList.toggle("active", x === b));
    renderCharts();
  };
});
document.querySelectorAll("[data-line]").forEach((b) => {
  b.onclick = () => {
    lineMetric = b.getAttribute("data-line");
    document.querySelectorAll("[data-line]").forEach((x) => x.classList.toggle("active", x === b));
    renderCharts();
  };
});
renderCharts();
</script>
</body>
</html>
"""


def main() -> None:
    parser = argparse.ArgumentParser(description="Aggregate C2B3_* penetration runs into an HTML report.")
    parser.add_argument("--data-dir", default="current-data", help="Directory containing <TS>_C2B3_* run dirs")
    parser.add_argument("--out", default=None, help="Output HTML path")
    args = parser.parse_args()

    data_dir = Path(args.data_dir)
    rows = discover_runs(data_dir)
    if not rows:
        raise SystemExit(f"No C2B3_* run directories with merged results_*.csv found in {data_dir}")

    out_path = Path(args.out) if args.out else data_dir / "C2B3_penetration_report.html"
    html = (
        HTML_TEMPLATE.replace("__DATA_DIR__", str(data_dir))
        .replace("__DATA_JSON__", json.dumps(rows, ensure_ascii=False))
        .replace("__EXP_ORDER_JSON__", json.dumps(EXP_ORDER, ensure_ascii=False))
        .replace("__CASE_COLOR_JSON__", json.dumps(CASE_COLOR, ensure_ascii=False))
    )
    out_path.parent.mkdir(parents=True, exist_ok=True)
    out_path.write_text(html, encoding="utf-8")
    print(f"Wrote {out_path} ({len(rows)} rows)")


if __name__ == "__main__":
    main()
