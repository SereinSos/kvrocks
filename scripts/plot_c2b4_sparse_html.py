#!/usr/bin/env python3
"""Aggregate C2B4 sparse memory-stub gradient and RocksDB multi-key runs into an offline HTML report."""

from __future__ import annotations

import argparse
import csv
import glob
import json
import os
import re
from pathlib import Path

PAGE_SIZES = [512, 1024, 2048]
PAGE_COLORS = {512: "#38bdf8", 1024: "#facc15", 2048: "#a78bfa"}
CASE_COLOR = {"M1": "#38bdf8", "M10": "#facc15", "H1": "#fb923c", "H10": "#2dd4bf"}

MEM_RE = re.compile(r"^C2B4_mem_n(\d+)_p(\d+)\.csv$")
DIR_RE = re.compile(r"^(?P<ts>\d{8}_\d{6})_(?P<exp>C2B4_sparse_p(?P<ps>\d+))_")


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


def load_mem_rows(mem_dir: Path) -> list[dict]:
    rows: list[dict] = []
    if not mem_dir.is_dir():
        return rows
    for path_str in sorted(glob.glob(str(mem_dir / "C2B4_mem_*.csv"))):
        name = os.path.basename(path_str)
        m = MEM_RE.match(name)
        if not m:
            continue
        n_cmds, ps = int(m.group(1)), int(m.group(2))
        with open(path_str, "r", encoding="utf-8", newline="") as fp:
            for rec in csv.DictReader(fp):
                rows.append(
                    {
                        "n": n_cmds,
                        "page_size": ps,
                        "case_id": rec["case_id"],
                        "algo": rec["algo"],
                        "gets": parse_int(rec.get("gets")),
                        "mget_keys": parse_int(rec.get("mget_keys")),
                        "puts": parse_int(rec.get("puts")),
                        "write_bytes": parse_int(rec.get("write_bytes")),
                        "allocated_bucket_pages": parse_int(rec.get("allocated_bucket_pages")),
                        "nonempty_buckets": parse_int(rec.get("nonempty_buckets")),
                        "bucket_page_util": parse_float(rec.get("bucket_page_util")),
                        "bucket_payload_ratio": parse_float(rec.get("bucket_payload_ratio")),
                    }
                )
    return rows


def load_rocksdb_rows(data_dir: Path) -> list[dict]:
    latest_by_exp: dict[str, tuple[str, Path, int]] = {}
    for entry in sorted(data_dir.iterdir()):
        if not entry.is_dir():
            continue
        m = DIR_RE.match(entry.name)
        if not m:
            continue
        ts, exp, ps = m.group("ts"), m.group("exp"), int(m.group("ps"))
        if exp not in latest_by_exp or ts > latest_by_exp[exp][0]:
            latest_by_exp[exp] = (ts, entry, ps)

    rows: list[dict] = []
    for exp, (ts, run_dir, ps) in sorted(latest_by_exp.items(), key=lambda kv: kv[1][2]):
        csvs = [
            p for p in sorted(glob.glob(str(run_dir / "results_*.csv")))
            if not re.search(r"/results_[MH]\d+_", p)
        ]
        if not csvs:
            continue
        with open(csvs[0], "r", encoding="utf-8", newline="") as fp:
            for rec in csv.DictReader(fp):
                rows.append(
                    {
                        "exp": exp,
                        "ts": ts,
                        "run_dir": run_dir.name,
                        "page_size": ps,
                        "case_id": rec["case_id"],
                        "algo": rec["algo"],
                        "p50_us": parse_float(rec.get("p50_us")),
                        "p99_us": parse_float(rec.get("p99_us")),
                        "wal_bytes": parse_int(rec.get("wal_bytes")),
                        "flush_bytes": parse_int(rec.get("flush_bytes")),
                        "compaction_write_bytes": parse_int(rec.get("compaction_write_bytes")),
                        "write_amp": parse_float(rec.get("write_amp")),
                        "sst_bytes_after_flush": parse_int(rec.get("sst_bytes_after_flush")),
                        "sst_bytes_after_compact": parse_int(rec.get("sst_bytes_after_compact")),
                        "space_amp_after_flush": parse_float(rec.get("space_amp_after_flush")),
                        "space_amp_after_compact": parse_float(rec.get("space_amp_after_compact")),
                        "allocated_bucket_pages": parse_int(rec.get("allocated_bucket_pages")),
                        "nonempty_buckets": parse_int(rec.get("nonempty_buckets")),
                        "bucket_page_util": parse_float(rec.get("bucket_page_util")),
                        "bucket_payload_ratio": parse_float(rec.get("bucket_payload_ratio")),
                    }
                )
    return rows


HTML_TEMPLATE = """<!DOCTYPE html>
<html lang="zh-CN">
<head>
<meta charset="UTF-8" />
<meta name="viewport" content="width=device-width, initial-scale=1.0" />
<title>Track B4 (C2B4) Page Size & Sparse Cold-Key Report: Bar + Line</title>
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
  .empty-note { color: var(--muted); font-size: 13px; padding: 14px 0; }
  code { background: #0b1220; border: 1px solid var(--border); padding: 1px 5px; border-radius: 4px; font-family: ui-monospace, SFMono-Regular, Menlo, Consolas, monospace; font-size: 12px; color: #cbd5e1; }
</style>
</head>
<body>
<div class="container">
  <header>
    <div>
      <h1>Track B4 (C2B4) Page Size &amp; Sparse Cold-Key Report: Bar + Line</h1>
      <div class="meta">
        <span>Scanned dir: <code>__DATA_DIR__</code></span>
        <span>Stub single-key gradient: <strong id="mem-count">0</strong> | RocksDB sparse multi-key: <strong id="rdb-count">0</strong></span>
        <span>Fixed params: <code>budget=64 KiB</code>, <code>k=100</code>, <code>item-len=64 B</code>, <code>warmup=0</code>, <code>cc-encoding=12b4</code></span>
      </div>
    </div>
    <div class="pill">Page 512 B / 1024 B / 2048 B · Sparse</div>
  </header>

  <section class="toolbar">
    <div class="btn-group">
      <span style="font-size:12.5px;color:var(--muted)">RocksDB left-axis bar:</span>
      <button class="toggle-btn active" data-rbar="wal_mib">WAL (MiB)</button>
      <button class="toggle-btn" data-rbar="sst_cp_mib">SST_compact (MiB)</button>
      <button class="toggle-btn" data-rbar="sst_fl_mib">SST_flush (MiB)</button>
    </div>
    <div class="btn-group">
      <span style="font-size:12.5px;color:var(--muted)">Right-axis line:</span>
      <button class="toggle-btn active" data-line="util_pct">bucket_page_util (%)</button>
      <button class="toggle-btn" data-line="payr_pct">bucket_payload_ratio (%)</button>
    </div>
  </section>

  <section class="grid-2" id="charts-grid"></section>

  <section class="card">
    <h2>1. RocksDB Sparse Multi-Key Persistence (<code>instances = 2000</code>, <code>commands = 100,000</code>, <code>--full-compact=1</code>)</h2>
    <div class="desc">Compares <code>512 B</code>, <code>1024 B</code>, and <code>2048 B</code> pages on uncompressed <code>WAL</code>, compacted <code>SST</code>, and page utilization.</div>
    <div class="table-wrap">
      <table>
        <thead>
          <tr>
            <th>Case</th>
            <th>Page Size</th>
            <th>WAL (MiB)</th>
            <th>Flush (MiB)</th>
            <th>SST_flush (MiB)</th>
            <th>SST_compact (MiB)</th>
            <th>SA_compact</th>
            <th>Allocated Pages</th>
            <th>Non-Empty Buckets</th>
            <th>page_util</th>
            <th>payload_ratio</th>
            <th>P50 (us)</th>
            <th>P99 (us)</th>
          </tr>
        </thead>
        <tbody id="rdb-tbody"></tbody>
      </table>
    </div>
  </section>

  <section class="card">
    <h2>2. In-Memory Single-Key Sparse Gradient (<code>commands = universe in {10, 50, 200, 1000}</code>)</h2>
    <div class="desc">Shows page utilization, payload ratio, and logical WriteBytes from 10 to 1,000 commands across page sizes.</div>
    <div class="table-wrap">
      <table>
        <thead>
          <tr>
            <th>Case</th>
            <th>Commands (n)</th>
            <th>Page Size</th>
            <th>WriteBytes (KiB)</th>
            <th>Gets</th>
            <th>MGetKeys</th>
            <th>Puts</th>
            <th>Allocated Pages</th>
            <th>Non-Empty Buckets</th>
            <th>page_util</th>
            <th>payload_ratio</th>
          </tr>
        </thead>
        <tbody id="mem-tbody"></tbody>
      </table>
    </div>
  </section>
</div>
<div class="tooltip" id="tooltip"></div>
<script>
const MEM_ROWS = __MEM_JSON__.map((r) => ({
  ...r,
  wb_kib: r.write_bytes !== null ? r.write_bytes / 1024 : null,
  util_pct: r.bucket_page_util !== null ? r.bucket_page_util * 100 : null,
  payr_pct: r.bucket_payload_ratio !== null ? r.bucket_payload_ratio * 100 : null
}));
const RDB_ROWS = __RDB_JSON__.map((r) => ({
  ...r,
  wal_mib: r.wal_bytes !== null ? r.wal_bytes / 1048576 : null,
  fl_mib: r.flush_bytes !== null ? r.flush_bytes / 1048576 : null,
  sst_fl_mib: r.sst_bytes_after_flush !== null ? r.sst_bytes_after_flush / 1048576 : null,
  sst_cp_mib: r.sst_bytes_after_compact !== null ? r.sst_bytes_after_compact / 1048576 : null,
  util_pct: r.bucket_page_util !== null ? r.bucket_page_util * 100 : null,
  payr_pct: r.bucket_payload_ratio !== null ? r.bucket_payload_ratio * 100 : null
}));
const PAGE_SIZES = __PAGE_SIZES_JSON__;
const PAGE_COLORS = __PAGE_COLORS_JSON__;
const CASE_COLOR = __CASE_COLOR_JSON__;

let rdbBarMetric = "wal_mib";
let lineMetric = "util_pct";

const fmt = (v, d = 2) => (v === null || v === undefined ? "NA" : v.toFixed(d));
const fmtInt = (v) => (v === null || v === undefined ? "NA" : v.toLocaleString("en-US"));

document.getElementById("mem-count").textContent = String(MEM_ROWS.length);
document.getElementById("rdb-count").textContent = String(RDB_ROWS.length);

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

function buildRdbSvg(algo) {
  const cases = algo === "CC" ? ["M1", "M10"] : ["H1", "H10"];
  const sub = RDB_ROWS.filter((r) => cases.includes(r.case_id));
  if (!sub.length) return `<div class="empty-note">No ${algo} sparse multi-key RocksDB data yet</div>`;
  const byPsCase = new Map(sub.map((r) => [`${r.page_size}_${r.case_id}`, r]));

  const W = 640, H = 295, ml = 56, mr = 56, mt = 20, mb = 40;
  const pw = W - ml - mr, ph = H - mt - mb;
  const maxBar = Math.max(1, ...sub.map((r) => r[rdbBarMetric] || 0)) * 1.15;
  const maxLine = Math.max(10, ...sub.map((r) => r[lineMetric] || 0)) * 1.15;
  const yBar = (v) => mt + ph * (1 - v / maxBar);
  const yLine = (v) => mt + ph * (1 - v / maxLine);

  let svg = `<svg viewBox="0 0 ${W} ${H}" xmlns="http://www.w3.org/2000/svg">`;
  for (let i = 0; i <= 4; i++) {
    const y = mt + ph * (1 - i / 4);
    svg += `<line x1="${ml}" y1="${y}" x2="${W - mr}" y2="${y}" stroke="#334155" stroke-width="1" opacity="0.55" />`;
    svg += `<text x="${ml - 8}" y="${y + 4}" text-anchor="end" fill="#94a3b8" font-size="10.5">${((maxBar * i) / 4).toFixed(1)}</text>`;
    svg += `<text x="${W - mr + 8}" y="${y + 4}" text-anchor="start" fill="#94a3b8" font-size="10.5">${((maxLine * i) / 4).toFixed(1)}%</text>`;
  }
  svg += `<text x="14" y="${mt + ph / 2}" text-anchor="middle" fill="#cbd5e1" font-size="11" transform="rotate(-90 14 ${mt + ph / 2})">${rdbBarMetric} (bar)</text>`;
  svg += `<text x="${W - 10}" y="${mt + ph / 2}" text-anchor="middle" fill="#cbd5e1" font-size="11" transform="rotate(90 ${W - 10} ${mt + ph / 2})">${lineMetric} (line)</text>`;

  const groupW = pw / PAGE_SIZES.length;
  const bw = 28;
  const totalW = cases.length * bw + (cases.length - 1) * 6;
  const linePts = {};
  cases.forEach((c) => { linePts[c] = []; });

  PAGE_SIZES.forEach((ps, pi) => {
    const cx = ml + pi * groupW + groupW / 2;
    svg += `<text x="${cx}" y="${H - 14}" text-anchor="middle" fill="#cbd5e1" font-size="11.5">${ps} B</text>`;
    const startX = cx - totalW / 2;
    cases.forEach((cid, ci) => {
      const r = byPsCase.get(`${ps}_${cid}`);
      if (!r) return;
      const col = CASE_COLOR[cid] || "#94a3b8";
      const bx = startX + ci * (bw + 6);
      if (r[rdbBarMetric] !== null) {
        const by = yBar(r[rdbBarMetric]);
        const tip = `${cid} · ${ps} B (RocksDB sparse)\\nWAL: ${fmt(r.wal_mib, 1)} MiB | SST_compact: ${fmt(r.sst_cp_mib, 1)} MiB\\npage_util: ${fmt(r.util_pct, 1)}% | payload_ratio: ${fmt(r.payr_pct, 1)}%\\nallocated_pages: ${fmtInt(r.allocated_bucket_pages)} | SA_compact: ${fmt(r.space_amp_after_compact)}`;
        svg += `<rect x="${bx}" y="${by}" width="${bw}" height="${Math.max(1, mt + ph - by)}" rx="2" fill="${col}" fill-opacity="0.38" stroke="${col}" stroke-width="1.2" data-tip="${tip}" class="hover-target" />`;
      }
      if (r[lineMetric] !== null) {
        linePts[cid].push({ cx: bx + bw / 2, cy: yLine(r[lineMetric]), r, col, ps });
      }
    });
  });

  cases.forEach((cid) => {
    const pts = linePts[cid];
    if (pts.length > 1) {
      const d = pts.map((p, i) => `${i === 0 ? "M" : "L"}${p.cx.toFixed(1)},${p.cy.toFixed(1)}`).join(" ");
      svg += `<path d="${d}" fill="none" stroke="${CASE_COLOR[cid]}" stroke-width="2" stroke-linejoin="round" />`;
    }
    pts.forEach((p) => {
      const tip = `${cid} · ${p.ps} B\\n${lineMetric}: ${fmt(p.r[lineMetric], 1)}% | ${rdbBarMetric}: ${fmt(p.r[rdbBarMetric], 1)} MiB`;
      svg += `<circle cx="${p.cx.toFixed(1)}" cy="${p.cy.toFixed(1)}" r="4.2" fill="#0f172a" stroke="${p.col}" stroke-width="2" data-tip="${tip}" class="hover-target" />`;
    });
  });

  svg += `<line x1="${ml}" y1="${mt + ph}" x2="${W - mr}" y2="${mt + ph}" stroke="#475569" stroke-width="1.2" />`;
  svg += `</svg>`;
  return svg;
}

function buildMemSvg(caseId) {
  const sub = MEM_ROWS.filter((r) => r.case_id === caseId);
  if (!sub.length) return `<div class="empty-note">No ${caseId} stub sparse gradient data yet</div>`;
  const ns = [...new Set(sub.map((r) => r.n))].sort((a, b) => a - b);
  const byNPs = new Map(sub.map((r) => [`${r.n}_${r.page_size}`, r]));

  const W = 640, H = 295, ml = 56, mr = 56, mt = 20, mb = 40;
  const pw = W - ml - mr, ph = H - mt - mb;
  const maxBar = Math.max(10, ...sub.map((r) => r.wb_kib || 0)) * 1.15;
  const maxLine = Math.max(10, ...sub.map((r) => r[lineMetric] || 0)) * 1.15;
  const yBar = (v) => mt + ph * (1 - v / maxBar);
  const yLine = (v) => mt + ph * (1 - v / maxLine);

  let svg = `<svg viewBox="0 0 ${W} ${H}" xmlns="http://www.w3.org/2000/svg">`;
  for (let i = 0; i <= 4; i++) {
    const y = mt + ph * (1 - i / 4);
    svg += `<line x1="${ml}" y1="${y}" x2="${W - mr}" y2="${y}" stroke="#334155" stroke-width="1" opacity="0.55" />`;
    svg += `<text x="${ml - 8}" y="${y + 4}" text-anchor="end" fill="#94a3b8" font-size="10.5">${((maxBar * i) / 4).toFixed(0)}</text>`;
    svg += `<text x="${W - mr + 8}" y="${y + 4}" text-anchor="start" fill="#94a3b8" font-size="10.5">${((maxLine * i) / 4).toFixed(1)}%</text>`;
  }
  svg += `<text x="14" y="${mt + ph / 2}" text-anchor="middle" fill="#cbd5e1" font-size="11" transform="rotate(-90 14 ${mt + ph / 2})">WriteBytes KiB (bar)</text>`;
  svg += `<text x="${W - 10}" y="${mt + ph / 2}" text-anchor="middle" fill="#cbd5e1" font-size="11" transform="rotate(90 ${W - 10} ${mt + ph / 2})">${lineMetric} (line)</text>`;

  const groupW = pw / Math.max(ns.length, 1);
  const bw = 20;
  const totalW = PAGE_SIZES.length * bw + (PAGE_SIZES.length - 1) * 4;
  const linePts = {};
  PAGE_SIZES.forEach((ps) => { linePts[ps] = []; });

  ns.forEach((n, ni) => {
    const cx = ml + ni * groupW + groupW / 2;
    svg += `<text x="${cx}" y="${H - 14}" text-anchor="middle" fill="#cbd5e1" font-size="11.5">n = ${n}</text>`;
    const startX = cx - totalW / 2;
    PAGE_SIZES.forEach((ps, pi) => {
      const r = byNPs.get(`${n}_${ps}`);
      if (!r) return;
      const col = PAGE_COLORS[ps];
      const bx = startX + pi * (bw + 4);
      if (r.wb_kib !== null) {
        const by = yBar(r.wb_kib);
        const tip = `${caseId} · n=${n} · ${ps} B\\nWriteBytes: ${fmt(r.wb_kib, 1)} KiB\\npage_util: ${fmt(r.util_pct, 1)}% | payload_ratio: ${fmt(r.payr_pct, 1)}%\\nallocated_pages: ${fmtInt(r.allocated_bucket_pages)} | non_empty_buckets: ${fmtInt(r.nonempty_buckets)}`;
        svg += `<rect x="${bx}" y="${by}" width="${bw}" height="${Math.max(1, mt + ph - by)}" rx="2" fill="${col}" fill-opacity="0.38" stroke="${col}" stroke-width="1.2" data-tip="${tip}" class="hover-target" />`;
      }
      if (r[lineMetric] !== null) {
        linePts[ps].push({ cx: bx + bw / 2, cy: yLine(r[lineMetric]), r, col, n, ps });
      }
    });
  });

  PAGE_SIZES.forEach((ps) => {
    const pts = linePts[ps];
    if (pts.length > 1) {
      const d = pts.map((p, i) => `${i === 0 ? "M" : "L"}${p.cx.toFixed(1)},${p.cy.toFixed(1)}`).join(" ");
      svg += `<path d="${d}" fill="none" stroke="${PAGE_COLORS[ps]}" stroke-width="2" stroke-linejoin="round" />`;
    }
    pts.forEach((p) => {
      const tip = `${caseId} · n=${p.n} · ${p.ps} B\\n${lineMetric}: ${fmt(p.r[lineMetric], 1)}% | WriteBytes: ${fmt(p.r.wb_kib, 1)} KiB`;
      svg += `<circle cx="${p.cx.toFixed(1)}" cy="${p.cy.toFixed(1)}" r="4" fill="#0f172a" stroke="${p.col}" stroke-width="2" data-tip="${tip}" class="hover-target" />`;
    });
  });

  svg += `<line x1="${ml}" y1="${mt + ph}" x2="${W - mr}" y2="${mt + ph}" stroke="#475569" stroke-width="1.2" />`;
  svg += `</svg>`;
  return svg;
}

function renderCharts() {
  const grid = document.getElementById("charts-grid");
  grid.innerHTML = "";
  [
    { title: "RocksDB Sparse Multi-Key · CC (M1 blue / M10 yellow)", desc: "X-axis: page size 512 / 1024 / 2048 B; bars: physical WAL or SST, line: page utilization.", html: buildRdbSvg("CC") },
    { title: "RocksDB Sparse Multi-Key · HK (H1 orange / H10 cyan)", desc: "X-axis: page size 512 / 1024 / 2048 B; bars: physical WAL or SST, line: page utilization.", html: buildRdbSvg("HK") },
    { title: "In-Memory Single-Key Sparse Gradient · M10 (512 / 1024 / 2048)", desc: "X-axis: commands n = 10 -> 1000; bars: logical WriteBytes (KiB), line: page utilization.", html: buildMemSvg("M10") },
    { title: "In-Memory Single-Key Sparse Gradient · H10 (512 / 1024 / 2048)", desc: "X-axis: commands n = 10 -> 1000; bars: logical WriteBytes (KiB), line: page utilization.", html: buildMemSvg("H10") }
  ].forEach((c) => {
    const card = document.createElement("div");
    card.className = "card";
    card.innerHTML = `<h2>${c.title}</h2><div class="desc">${c.desc}</div>${c.html}`;
    grid.appendChild(card);
  });
  document.querySelectorAll(".hover-target").forEach((el) => {
    el.addEventListener("mousemove", (e) => showTip(e, el.getAttribute("data-tip").replace(/\\\\n/g, "\\n")));
    el.addEventListener("mouseleave", hideTip);
  });
}

document.getElementById("rdb-tbody").innerHTML = RDB_ROWS.length
  ? RDB_ROWS.map((r) => `<tr>
      <td><span class="swatch" style="background:${CASE_COLOR[r.case_id] || "#94a3b8"}"></span><strong>${r.case_id}</strong></td>
      <td>${r.page_size} B</td>
      <td>${fmt(r.wal_mib, 1)}</td>
      <td>${fmt(r.fl_mib, 1)}</td>
      <td>${fmt(r.sst_fl_mib, 1)}</td>
      <td>${fmt(r.sst_cp_mib, 1)}</td>
      <td>${fmt(r.space_amp_after_compact)}</td>
      <td>${fmtInt(r.allocated_bucket_pages)}</td>
      <td>${fmtInt(r.nonempty_buckets)}</td>
      <td>${fmt(r.util_pct, 1)}%</td>
      <td>${fmt(r.payr_pct, 1)}%</td>
      <td>${fmt(r.p50_us, 1)}</td>
      <td>${fmt(r.p99_us, 1)}</td>
    </tr>`).join("")
  : `<tr><td colspan="13" style="text-align:center;color:var(--muted)">No RocksDB sparse multi-key data yet</td></tr>`;

document.getElementById("mem-tbody").innerHTML = MEM_ROWS.length
  ? MEM_ROWS.map((r) => `<tr>
      <td><span class="swatch" style="background:${CASE_COLOR[r.case_id] || "#94a3b8"}"></span><strong>${r.case_id}</strong></td>
      <td>${fmtInt(r.n)}</td>
      <td>${r.page_size} B</td>
      <td>${fmt(r.wb_kib, 1)}</td>
      <td>${fmtInt(r.gets)}</td>
      <td>${fmtInt(r.mget_keys)}</td>
      <td>${fmtInt(r.puts)}</td>
      <td>${fmtInt(r.allocated_bucket_pages)}</td>
      <td>${fmtInt(r.nonempty_buckets)}</td>
      <td>${fmt(r.util_pct, 1)}%</td>
      <td>${fmt(r.payr_pct, 1)}%</td>
    </tr>`).join("")
  : `<tr><td colspan="11" style="text-align:center;color:var(--muted)">No in-memory single-key gradient data yet</td></tr>`;

document.querySelectorAll("[data-rbar]").forEach((b) => {
  b.onclick = () => {
    rdbBarMetric = b.getAttribute("data-rbar");
    document.querySelectorAll("[data-rbar]").forEach((x) => x.classList.toggle("active", x === b));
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
    parser = argparse.ArgumentParser(description="Aggregate C2B4 sparse runs into an offline HTML report.")
    parser.add_argument("--data-dir", default="current-data", help="Root data directory containing C2B4 outputs")
    parser.add_argument("--out", default=None, help="Output HTML path (default: <data-dir>/C2B4_sparse_report.html)")
    args = parser.parse_args()

    data_dir = Path(args.data_dir)
    mem_rows = load_mem_rows(data_dir / "C2B4_sparse_mem")
    rdb_rows = load_rocksdb_rows(data_dir)
    if not mem_rows and not rdb_rows:
        raise SystemExit(f"No C2B4 sparse CSV data found under {data_dir}")

    out_path = Path(args.out) if args.out else data_dir / "C2B4_sparse_report.html"
    html = (
        HTML_TEMPLATE.replace("__DATA_DIR__", str(data_dir))
        .replace("__MEM_JSON__", json.dumps(mem_rows, ensure_ascii=False))
        .replace("__RDB_JSON__", json.dumps(rdb_rows, ensure_ascii=False))
        .replace("__PAGE_SIZES_JSON__", json.dumps(PAGE_SIZES))
        .replace("__PAGE_COLORS_JSON__", json.dumps(PAGE_COLORS))
        .replace("__CASE_COLOR_JSON__", json.dumps(CASE_COLOR))
    )
    out_path.parent.mkdir(parents=True, exist_ok=True)
    out_path.write_text(html, encoding="utf-8")
    print(f"Wrote {out_path} (mem={len(mem_rows)} rows, rocksdb={len(rdb_rows)} rows)")


if __name__ == "__main__":
    main()
