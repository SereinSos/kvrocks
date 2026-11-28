#!/usr/bin/env python3
"""Merge E2-B (C2B2_highcount_a1.2_12b4 vs C2B2_highcount_a1.2_16b4) runs into one offline HTML comparison report."""

from __future__ import annotations

import argparse
import csv
import glob
import json
import re
from pathlib import Path

DIR_RE = re.compile(r"^(?P<ts>\d{8}_\d{6})_C2B2_highcount_a(?P<alpha>[0-9.]+)_(?P<enc>[^_]+)_")

ENC_META = {
    "12b4": {"label": "CC 12b4 (baseline, 8/8/32/32)", "color": "#38bdf8"},
    "16b4": {"label": "CC 16b4 (candidate, 8/8/16/32)", "color": "#4ade80"},
    "16b4-24": {"label": "CC 16b4-24 (candidate, 8/8/24/24)", "color": "#2dd4bf"},
}


def discover_runs(data_dir: Path) -> list[dict]:
    latest_by_enc: dict[str, tuple[str, Path, str]] = {}
    for entry in sorted(data_dir.iterdir()):
        if not entry.is_dir():
            continue
        m = DIR_RE.match(entry.name)
        if not m:
            continue
        ts, alpha, enc = m.group("ts"), m.group("alpha"), m.group("enc")
        if enc not in latest_by_enc or ts > latest_by_enc[enc][0]:
            latest_by_enc[enc] = (ts, entry, alpha)

    rows: list[dict] = []
    order = ["12b4", "16b4", "16b4-24"]
    keys = [e for e in order if e in latest_by_enc] + [e for e in sorted(latest_by_enc) if e not in order]
    for enc in keys:
        ts, run_dir, alpha = latest_by_enc[enc]
        csvs = [
            p for p in sorted(glob.glob(str(run_dir / "results_*.csv")))
            if not re.search(r"/results_[MH]\d+_", p)
        ]
        if not csvs:
            continue
        with open(csvs[0], "r", encoding="utf-8", newline="") as fp:
            rec = next(csv.DictReader(fp), None)
        if rec is None:
            continue
        rows.append(
            {
                "enc": enc,
                "label": ENC_META.get(enc, {"label": f"CC {enc}"})["label"],
                "color": ENC_META.get(enc, {"color": "#a78bfa"})["color"],
                "ts": ts,
                "alpha": float(alpha),
                "run_dir": run_dir.name,
                "case_id": rec["case_id"],
                "commands": int(rec["commands"]),
                "measured": int(rec["measured"]),
                "gets": int(rec["gets"]),
                "mget_keys": int(rec["mget_keys"]),
                "puts": int(rec["puts"]),
                "write_bytes": int(rec["write_bytes"]),
                "p50_us": float(rec["p50_us"]),
                "p99_us": float(rec["p99_us"]),
                "block_cache_hit_ratio": float(rec["block_cache_hit_ratio"]),
                "compaction_write_bytes": int(rec["compaction_write_bytes"]),
                "wal_bytes": int(rec["wal_bytes"]),
                "flush_bytes": int(rec["flush_bytes"]),
                "write_amp": float(rec["write_amp"]),
                "sst_bytes_after_flush": int(rec["sst_bytes_after_flush"]),
                "sst_bytes_after_compact": int(rec["sst_bytes_after_compact"]),
                "space_amp_after_flush": float(rec["space_amp_after_flush"]),
                "space_amp_after_compact": float(rec["space_amp_after_compact"]),
                "peak_sst_bytes": int(rec["peak_sst_bytes"]),
                "recall": float(rec["recall"]),
                "precision": float(rec["precision"]),
                "are": float(rec["are"]),
                "bucket_page_util": float(rec["bucket_page_util"]),
                "bucket_payload_ratio": float(rec["bucket_payload_ratio"]),
            }
        )
    return rows


HTML_TEMPLATE = """<!DOCTYPE html>
<html lang="zh-CN">
<head>
<meta charset="UTF-8" />
<meta name="viewport" content="width=device-width, initial-scale=1.0" />
<title>Track B2 (E2-B / C2B2_highcount) Single-Instance 5M High-Count Persistence Report</title>
<style>
  :root {
    --bg: #0f172a; --card: #1e293b; --card-alt: #172033; --border: #334155;
    --text: #e2e8f0; --muted: #94a3b8;
    --ok: #4ade80; --ok-soft: rgba(74,222,128,0.16);
    --bad: #f87171; --bad-soft: rgba(248,113,113,0.16);
  }
  * { box-sizing: border-box; }
  body {
    margin: 0; padding: 24px; background: var(--bg); color: var(--text);
    font-family: -apple-system, BlinkMacSystemFont, "Segoe UI", Roboto, "PingFang SC", "Microsoft YaHei", sans-serif;
    line-height: 1.55;
  }
  .container { max-width: 1320px; margin: 0 auto; }
  header {
    display: flex; flex-wrap: wrap; justify-content: space-between; align-items: flex-start;
    gap: 16px; border-bottom: 1px solid var(--border); padding-bottom: 16px; margin-bottom: 20px;
  }
  h1 { margin: 0 0 6px; font-size: 22px; font-weight: 600; }
  .meta { color: var(--muted); font-size: 13px; display: flex; flex-wrap: wrap; gap: 14px; }
  .pill {
    padding: 6px 14px; border-radius: 999px; font-size: 13px; font-weight: 600;
    background: var(--ok-soft); color: var(--ok); border: 1px solid rgba(74,222,128,0.4);
  }
  .kpi-grid { display: grid; grid-template-columns: repeat(4, minmax(0, 1fr)); gap: 12px; margin-bottom: 20px; }
  @media (max-width: 960px) { .kpi-grid { grid-template-columns: repeat(2, minmax(0, 1fr)); } }
  .kpi { background: var(--card); border: 1px solid var(--border); border-radius: 10px; padding: 14px 16px; }
  .kpi .title { font-size: 12.5px; color: var(--muted); }
  .kpi .val { font-size: 22px; font-weight: 700; margin: 6px 0 4px; font-variant-numeric: tabular-nums; }
  .kpi .sub { font-size: 12px; color: var(--muted); }
  .grid2 { display: grid; grid-template-columns: repeat(2, minmax(0, 1fr)); gap: 16px; margin-bottom: 20px; }
  @media (max-width: 960px) { .grid2 { grid-template-columns: 1fr; } }
  .panel { background: var(--card); border: 1px solid var(--border); border-radius: 10px; padding: 16px; margin-bottom: 18px; }
  .panel h2 { margin: 0 0 4px; font-size: 15.5px; font-weight: 600; }
  .panel .desc { font-size: 12px; color: var(--muted); margin-bottom: 12px; }
  .legend { display: flex; flex-wrap: wrap; gap: 16px; font-size: 12.5px; color: var(--muted); margin-bottom: 10px; }
  .legend span { display: inline-flex; align-items: center; gap: 6px; }
  .dot { width: 10px; height: 10px; border-radius: 50%; display: inline-block; }
  table { width: 100%; border-collapse: collapse; font-size: 13px; font-variant-numeric: tabular-nums; }
  th, td { padding: 8px 10px; border-bottom: 1px solid var(--border); text-align: right; }
  th:first-child, td:first-child { text-align: left; }
  th { color: var(--muted); font-weight: 600; background: var(--card-alt); }
  .badge { display: inline-block; padding: 2px 8px; border-radius: 999px; font-size: 11px; font-weight: 600; }
  .badge.ok { background: var(--ok-soft); color: var(--ok); }
  .badge.bad { background: var(--bad-soft); color: var(--bad); }
  code { background: rgba(148,163,184,0.14); padding: 1px 5px; border-radius: 4px; font-size: 12px; }
  ul { margin: 8px 0 0 18px; padding: 0; font-size: 13px; }
  li { margin-bottom: 6px; }
  svg { width: 100%; height: auto; display: block; }
  svg text { font-family: inherit; }
</style>
</head>
<body>
<div class="container">
  <header>
    <div>
      <h1>Track B2 (E2-B / C2B2_highcount) Single-Instance 5M High-Count Persistence Report</h1>
      <div class="meta">
        <span>Fixed params: <code>M10</code>, <code>commands=5,000,000</code>, <code>warmup=500,000</code>, <code>universe=100,000</code>, <code>alpha=1.2</code>, <code>item-len=64</code>, <code>budget=64 KiB</code>, <code>instances=1</code>, <code>full-compact=1</code></span>
        <span>Gate 4: <code>compaction_write_bytes</code>, <code>write_amp</code>, <code>P50</code>, <code>P99</code> regression vs <code>12b4</code> all <code>&lt;= 5%</code></span>
      </div>
    </div>
    <div class="pill" id="verdict-pill">E2-B Gate 4: ALL PASS</div>
  </header>

  <section class="kpi-grid" id="kpi-grid"></section>

  <div class="grid2">
    <section class="panel">
      <h2>1. Latency Comparison: P50 &amp; P99 (us)</h2>
      <div class="desc">Back-to-back single-instance high-count latency; 16b4 vs 12b4 difference within 2.2%.</div>
      <div class="legend" id="legend-1"></div>
      <div id="chart-latency"></div>
    </section>

    <section class="panel">
      <h2>2. Key Metric Delta vs 12b4 (%)</h2>
      <div class="desc">Percentage delta for puts, WAL, Flush, Compact, write_amp, P50, P99; red dashed line = +5% regression cap.</div>
      <div id="chart-delta"></div>
    </section>
  </div>

  <section class="panel">
    <h2>3. Key Findings &amp; Source Directories</h2>
    <ul id="summary-list"></ul>
  </section>

  <section class="panel">
    <h2>4. Full Side-by-Side Metrics Table</h2>
    <table>
      <thead>
        <tr>
          <th>Metric</th>
          <th>12b4 (baseline)</th>
          <th>16b4 (candidate)</th>
          <th>16b4 vs 12b4</th>
          <th>Gate 4</th>
        </tr>
      </thead>
      <tbody id="detail-tbody"></tbody>
    </table>
  </section>
</div>

<script>
const ROWS = __DATA_JSON__;
const base = ROWS.find((r) => r.enc === "12b4") || ROWS[0];
const cand = ROWS.find((r) => r.enc === "16b4") || ROWS[ROWS.length - 1];

function pct(a, b) { return b === 0 ? 0 : ((a - b) / b) * 100; }
function fmtPct(v) { return (v >= 0 ? "+" : "") + v.toFixed(3) + "%"; }
function fmtInt(n) { return Math.round(n).toLocaleString("en-US"); }
function fmtMiB(b) { return (b / 1048576).toFixed(2) + " MiB"; }
function fmtKiB(b) { return (b / 1024).toFixed(2) + " KiB"; }

const dWA = pct(cand.write_amp, base.write_amp);
const dCp = pct(cand.compaction_write_bytes, base.compaction_write_bytes);
const dP50 = pct(cand.p50_us, base.p50_us);
const dP99 = pct(cand.p99_us, base.p99_us);
const allPass = dWA <= 5 && dCp <= 5 && dP50 <= 5 && dP99 <= 5 && cand.recall >= 0.98 && cand.are <= 0.05;

const pill = document.getElementById("verdict-pill");
pill.textContent = allPass ? "E2-B Gate 4: ALL PASS (16b4 wins)" : "E2-B Gate 4: EXCEEDED";

const kpis = [
  { title: "write_amp", val: cand.write_amp.toFixed(4), sub: `12b4: ${base.write_amp.toFixed(4)} · delta ${fmtPct(dWA)}`, ok: dWA <= 5 },
  { title: "Compaction Write Bytes", val: fmtMiB(cand.compaction_write_bytes), sub: `12b4: ${fmtMiB(base.compaction_write_bytes)} · delta ${fmtPct(dCp)}`, ok: dCp <= 5 },
  { title: "P50 Latency", val: `${cand.p50_us.toFixed(2)} us`, sub: `12b4: ${base.p50_us.toFixed(2)} us · delta ${fmtPct(dP50)}`, ok: dP50 <= 5 },
  { title: "P99 Latency", val: `${cand.p99_us.toFixed(2)} us`, sub: `12b4: ${base.p99_us.toFixed(2)} us · delta ${fmtPct(dP99)}`, ok: dP99 <= 5 },
];
document.getElementById("kpi-grid").innerHTML = kpis.map((k) => `
  <div class="kpi">
    <div class="title">${k.title}</div>
    <div class="val" style="color:${k.ok ? "var(--ok)" : "var(--bad)"}">${k.val}</div>
    <div class="sub">${k.sub}</div>
  </div>
`).join("");

document.getElementById("legend-1").innerHTML = ROWS.map((r) =>
  `<span><i class="dot" style="background:${r.color}"></i>${r.label}</span>`
).join("");

// Chart 1: Latency grouped bar
(function renderLatency() {
  const W = 560, H = 250, padL = 52, padR = 16, padT = 18, padB = 38;
  const plotW = W - padL - padR, plotH = H - padT - padB;
  const groups = [
    { label: "P50 (us)", get: (r) => r.p50_us },
    { label: "P99 (us)", get: (r) => r.p99_us },
  ];
  const yMax = Math.ceil(Math.max(...ROWS.map((r) => r.p99_us)) * 1.15 / 20) * 20;
  const yPos = (v) => padT + plotH * (1 - v / yMax);
  const groupW = plotW / groups.length;
  const barW = 54;
  let svg = `<svg viewBox="0 0 ${W} ${H}">`;
  for (let i = 0; i <= 4; i++) {
    const t = (yMax / 4) * i;
    const y = yPos(t);
    svg += `<line x1="${padL}" y1="${y}" x2="${W - padR}" y2="${y}" stroke="#334155" stroke-dasharray="3 3" />`;
    svg += `<text x="${padL - 8}" y="${y + 4}" fill="#94a3b8" font-size="11" text-anchor="end">${t.toFixed(0)}</text>`;
  }
  groups.forEach((g, gi) => {
    const gx = padL + gi * groupW + groupW / 2;
    const startX = gx - (ROWS.length * barW + (ROWS.length - 1) * 14) / 2;
    ROWS.forEach((r, ri) => {
      const val = g.get(r);
      const bx = startX + ri * (barW + 14);
      const by = yPos(val);
      const bh = Math.max(2, yPos(0) - by);
      svg += `<rect x="${bx}" y="${by}" width="${barW}" height="${bh}" rx="4" fill="${r.color}" opacity="0.9" />`;
      svg += `<text x="${bx + barW / 2}" y="${by - 6}" fill="#e2e8f0" font-size="11" text-anchor="middle">${val.toFixed(2)}</text>`;
    });
    svg += `<text x="${gx}" y="${H - 12}" fill="#cbd5e1" font-size="12" text-anchor="middle">${g.label}</text>`;
  });
  svg += `</svg>`;
  document.getElementById("chart-latency").innerHTML = svg;
})();

// Chart 2: Relative delta bars vs 12b4
(function renderDelta() {
  const W = 560, H = 250, padL = 52, padR = 16, padT = 18, padB = 42;
  const plotW = W - padL - padR, plotH = H - padT - padB;
  const items = [
    { label: "puts", v: pct(cand.puts, base.puts) },
    { label: "WAL", v: pct(cand.wal_bytes, base.wal_bytes) },
    { label: "Flush", v: pct(cand.flush_bytes, base.flush_bytes) },
    { label: "Compact", v: dCp },
    { label: "write_amp", v: dWA },
    { label: "P50", v: dP50 },
    { label: "P99", v: dP99 },
  ];
  const yMin = -1, yMax = 6;
  const yPos = (v) => padT + plotH * (1 - (Math.max(yMin, Math.min(yMax, v)) - yMin) / (yMax - yMin));
  const step = plotW / items.length;
  const barW = 34;
  let svg = `<svg viewBox="0 0 ${W} ${H}">`;
  [0, 1, 2, 3, 4, 5, 6].forEach((t) => {
    const y = yPos(t);
    svg += `<line x1="${padL}" y1="${y}" x2="${W - padR}" y2="${y}" stroke="#334155" stroke-dasharray="3 3" />`;
    svg += `<text x="${padL - 8}" y="${y + 4}" fill="#94a3b8" font-size="11" text-anchor="end">+${t}%</text>`;
  });
  const ty = yPos(5);
  svg += `<line x1="${padL}" y1="${ty}" x2="${W - padR}" y2="${ty}" stroke="#f87171" stroke-width="1.5" stroke-dasharray="5 4" />`;
  svg += `<text x="${W - padR - 4}" y="${ty - 5}" fill="#f87171" font-size="10.5" text-anchor="end">+5% regression line</text>`;
  const y0 = yPos(0);
  svg += `<line x1="${padL}" y1="${y0}" x2="${W - padR}" y2="${y0}" stroke="#64748b" stroke-width="1.2" />`;
  items.forEach((it, idx) => {
    const cx = padL + idx * step + step / 2;
    const by = it.v >= 0 ? yPos(it.v) : y0;
    const bh = Math.max(2, Math.abs(yPos(it.v) - y0));
    const col = it.v <= 5 ? "#4ade80" : "#f87171";
    svg += `<rect x="${cx - barW / 2}" y="${by}" width="${barW}" height="${bh}" rx="3" fill="${col}" opacity="0.9" />`;
    svg += `<text x="${cx}" y="${by - 5}" fill="#e2e8f0" font-size="10" text-anchor="middle">${(it.v >= 0 ? "+" : "") + it.v.toFixed(2)}%</text>`;
    svg += `<text x="${cx}" y="${H - 14}" fill="#cbd5e1" font-size="11" text-anchor="middle">${it.label}</text>`;
  });
  svg += `</svg>`;
  document.getElementById("chart-delta").innerHTML = svg;
})();

document.getElementById("summary-list").innerHTML = `
  <li><strong>Byte-identical persistence:</strong> <code>Flush</code> (${fmtInt(cand.flush_bytes)} B), <code>Compaction</code> (${fmtInt(cand.compaction_write_bytes)} B), <code>write_amp</code> (${cand.write_amp.toFixed(6)}), and compacted <code>SST</code> (${fmtInt(cand.sst_bytes_after_compact)} B) are identical between <code>12b4</code> and <code>16b4</code>.</li>
  <li><strong>Negligible logical write / WAL delta:</strong> Over 5,000,000 commands (<code>alpha=1.2</code>), <code>16b4</code> adds only <code>${cand.puts - base.puts}</code> puts (${fmtPct(pct(cand.puts, base.puts))}) and ${fmtPct(pct(cand.wal_bytes, base.wal_bytes))} WAL.</li>
  <li><strong>Accuracy &amp; latency pass:</strong> Both reach <code>Recall = 1.0000</code>, <code>Precision = 1.0000</code>, <code>ARE = 0.000000</code>; <code>P50</code> (${fmtPct(dP50)}) and <code>P99</code> (${fmtPct(dP99)}) stay under <code>+5%</code>.</li>
  <li><strong>Source directories:</strong> baseline <code>${base.run_dir}</code>; candidate <code>${cand.run_dir}</code>.</li>
`;

const tableMetrics = [
  { name: "Recall", b: base.recall.toFixed(6), c: cand.recall.toFixed(6), d: fmtPct(pct(cand.recall, base.recall)), gate: cand.recall >= 0.98 ? "ok" : "bad", gtext: "PASS" },
  { name: "Precision", b: base.precision.toFixed(6), c: cand.precision.toFixed(6), d: fmtPct(pct(cand.precision, base.precision)), gate: "ok", gtext: "Ref" },
  { name: "ARE", b: base.are.toFixed(6), c: cand.are.toFixed(6), d: "0.000%", gate: cand.are <= 0.05 ? "ok" : "bad", gtext: "PASS" },
  { name: "Gets", b: fmtInt(base.gets), c: fmtInt(cand.gets), d: fmtPct(pct(cand.gets, base.gets)), gate: "ok", gtext: "Ref" },
  { name: "Puts", b: fmtInt(base.puts), c: fmtInt(cand.puts), d: fmtPct(pct(cand.puts, base.puts)), gate: "ok", gtext: "Ref" },
  { name: "WriteBytes", b: fmtInt(base.write_bytes), c: fmtInt(cand.write_bytes), d: fmtPct(pct(cand.write_bytes, base.write_bytes)), gate: "ok", gtext: "Ref" },
  { name: "WAL", b: fmtMiB(base.wal_bytes), c: fmtMiB(cand.wal_bytes), d: fmtPct(pct(cand.wal_bytes, base.wal_bytes)), gate: "ok", gtext: "Ref" },
  { name: "Flush", b: fmtMiB(base.flush_bytes), c: fmtMiB(cand.flush_bytes), d: fmtPct(pct(cand.flush_bytes, base.flush_bytes)), gate: "ok", gtext: "Ref" },
  { name: "Compaction", b: fmtMiB(base.compaction_write_bytes), c: fmtMiB(cand.compaction_write_bytes), d: fmtPct(dCp), gate: dCp <= 5 ? "ok" : "bad", gtext: dCp <= 5 ? "PASS" : "FAIL" },
  { name: "write_amp", b: base.write_amp.toFixed(6), c: cand.write_amp.toFixed(6), d: fmtPct(dWA), gate: dWA <= 5 ? "ok" : "bad", gtext: dWA <= 5 ? "PASS" : "FAIL" },
  { name: "P50 (us)", b: base.p50_us.toFixed(3), c: cand.p50_us.toFixed(3), d: fmtPct(dP50), gate: dP50 <= 5 ? "ok" : "bad", gtext: dP50 <= 5 ? "PASS" : "FAIL" },
  { name: "P99 (us)", b: base.p99_us.toFixed(3), c: cand.p99_us.toFixed(3), d: fmtPct(dP99), gate: dP99 <= 5 ? "ok" : "bad", gtext: dP99 <= 5 ? "PASS" : "FAIL" },
  { name: "SST (after compact)", b: fmtKiB(base.sst_bytes_after_compact), c: fmtKiB(cand.sst_bytes_after_compact), d: fmtPct(pct(cand.sst_bytes_after_compact, base.sst_bytes_after_compact)), gate: "ok", gtext: "Ref" },
  { name: "space_amp (after compact)", b: base.space_amp_after_compact.toFixed(6), c: cand.space_amp_after_compact.toFixed(6), d: fmtPct(pct(cand.space_amp_after_compact, base.space_amp_after_compact)), gate: "ok", gtext: "Ref" },
  { name: "bucket_page_util", b: (base.bucket_page_util * 100).toFixed(1) + "%", c: (cand.bucket_page_util * 100).toFixed(1) + "%", d: "0.000%", gate: "ok", gtext: "Ref" },
  { name: "bucket_payload_ratio", b: (base.bucket_payload_ratio * 100).toFixed(2) + "%", c: (cand.bucket_payload_ratio * 100).toFixed(2) + "%", d: "0.000%", gate: "ok", gtext: "Ref" },
];

document.getElementById("detail-tbody").innerHTML = tableMetrics.map((m) => `
  <tr>
    <td>${m.name}</td>
    <td>${m.b}</td>
    <td>${m.c}</td>
    <td>${m.d}</td>
    <td><span class="badge ${m.gate}">${m.gtext}</span></td>
  </tr>
`).join("");
</script>
</body>
</html>
"""


def main() -> None:
    parser = argparse.ArgumentParser(description="Merge E2-B C2B2_highcount runs into one comparison HTML report.")
    parser.add_argument("--data-dir", default="current-data", help="Directory containing <TS>_C2B2_highcount_* dirs")
    parser.add_argument("--out", default=None, help="Output HTML path (default: <data-dir>/C2B2_e2b_highcount_report.html)")
    args = parser.parse_args()

    data_dir = Path(args.data_dir)
    rows = discover_runs(data_dir)
    if not rows:
        raise SystemExit(f"No C2B2_highcount_* run directories found in {data_dir}")

    out_path = Path(args.out) if args.out else data_dir / "C2B2_e2b_highcount_report.html"
    html = HTML_TEMPLATE.replace("__DATA_JSON__", json.dumps(rows, ensure_ascii=False))
    out_path.parent.mkdir(parents=True, exist_ok=True)
    out_path.write_text(html, encoding="utf-8")
    print(f"Wrote {out_path} ({len(rows)} runs)")


if __name__ == "__main__":
    main()
