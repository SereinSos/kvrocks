#!/usr/bin/env node
/**
 * Export standalone light-theme composite SVG images from current-data/light_reports/0*_light.html
 * so they can be embedded directly into Markdown documents via ![](path/to/chart.svg).
 * Does not modify any existing HTML/CSV/script files.
 */

const fs = require("fs");
const path = require("path");
const vm = require("vm");

const LIGHT_DIR = path.resolve("current-data/light_reports");
const OUT_DIR = path.join(LIGHT_DIR, "svg");
fs.mkdirSync(OUT_DIR, { recursive: true });

function makeMockDom() {
  const byId = new Map();
  function makeEl(tag, id = "") {
    const el = {
      tagName: tag.toUpperCase(),
      id,
      className: "",
      innerHTML: "",
      textContent: "",
      value: "all",
      checked: false,
      style: {},
      children: [],
      dataset: {},
      attributes: {},
      classList: {
        add() {},
        remove() {},
        toggle() {},
        contains() { return false; },
      },
      appendChild(child) {
        this.children.push(child);
        return child;
      },
      addEventListener() {},
      setAttribute(k, v) { this.attributes[k] = String(v); },
      getAttribute(k) { return this.attributes[k] ?? null; },
      querySelectorAll() { return []; },
      querySelector() { return null; },
    };
    if (id) byId.set(id, el);
    return el;
  }

  const document = {
    getElementById(id) {
      if (!byId.has(id)) makeEl("div", id);
      return byId.get(id);
    },
    createElement(tag) {
      return makeEl(tag);
    },
    querySelectorAll() {
      return [];
    },
    querySelector() {
      return makeEl("div");
    },
  };
  return { document, byId };
}

function escapeXml(s) {
  return String(s)
    .replace(/&/g, "&amp;")
    .replace(/</g, "&lt;")
    .replace(/>/g, "&gt;")
    .replace(/"/g, "&quot;");
}

function stripTags(html) {
  return String(html).replace(/<[^>]+>/g, "").replace(/\s+/g, " ").trim();
}

function extractSvgParts(htmlSnippet) {
  const m = htmlSnippet.match(/<svg\b([^>]*)>([\s\S]*?)<\/svg>/);
  if (!m) return null;
  const attrs = m[1];
  const inner = m[2];
  const vb = attrs.match(/viewBox="([^"]+)"/);
  let w = 620, h = 280;
  if (vb) {
    const parts = vb[1].trim().split(/[\s,]+/).map(Number);
    w = parts[2];
    h = parts[3];
  }
  const h2m = htmlSnippet.match(/<h2[^>]*>([\s\S]*?)<\/h2>/);
  const h3m = htmlSnippet.match(/<h3[^>]*>([\s\S]*?)<\/h3>/);
  const descm = htmlSnippet.match(/<div class="desc"[^>]*>([\s\S]*?)<\/div>/);
  return {
    title: stripTags(h2m ? h2m[1] : (h3m ? h3m[1] : "")),
    desc: stripTags(descm ? descm[1] : ""),
    w,
    h,
    inner,
  };
}

function runReport(fileName) {
  const fullPath = path.join(LIGHT_DIR, fileName);
  const html = fs.readFileSync(fullPath, "utf8");
  const scriptMatch = html.match(/<script>([\s\S]*)<\/script>/);
  if (!scriptMatch) throw new Error("No <script> in " + fileName);
  const { document, byId } = makeMockDom();
  const sandbox = {
    document,
    window: { innerWidth: 1400, innerHeight: 900 },
    console,
    Math,
    Number,
    String,
    Array,
    Object,
    Map,
    Set,
    JSON,
    RegExp,
    isNaN,
    isFinite,
    parseInt,
    parseFloat,
  };
  // Expose top-level consts if needed by wrapping script to return legend metadata
  const code = scriptMatch[1] + `
;globalThis.__EXPORT__ = {
  SCHEMES: typeof SCHEMES !== "undefined" ? SCHEMES : null,
  CASE_COLOR: typeof CASE_COLOR !== "undefined" ? CASE_COLOR : null,
  CASE_META: typeof CASE_META !== "undefined" ? CASE_META : null,
  PAGE_COLORS: typeof PAGE_COLORS !== "undefined" ? PAGE_COLORS : null,
};`;
  vm.runInNewContext(code, sandbox, { filename: fileName });
  return { html, byId, meta: sandbox.__EXPORT__ };
}

function buildCompositeSvg({ headerTitle, headerSub, legendItems, panels, cols = 2 }) {
  const outerPad = 20;
  const gap = 16;
  const cardPadX = 16;
  const cardPadTop = 14;
  const cardPadBot = 12;
  const titleBlockH = 38;

  const colW = Math.max(...panels.map((p) => p.w)) + cardPadX * 2;
  const actualCols = Math.min(cols, panels.length);
  const totalW = outerPad * 2 + actualCols * colW + (actualCols - 1) * gap;

  // Layout legend items with automatic wrapping so nothing overflows totalW
  const legendPositioned = [];
  let legendRows = 0;
  if (legendItems && legendItems.length) {
    legendRows = 1;
    let lx = outerPad;
    let ly = outerPad + 64;
    for (const item of legendItems) {
      const estW = [...item.label].reduce((acc, ch) => acc + (ch.charCodeAt(0) > 127 ? 12.5 : 7.2), 0);
      const itemW = 16 + estW + 18;
      if (lx > outerPad && lx + itemW > totalW - outerPad) {
        lx = outerPad;
        ly += 20;
        legendRows += 1;
      }
      legendPositioned.push({ ...item, x: lx, y: ly });
      lx += itemW;
    }
  }
  const headerH = legendRows > 0 ? 64 + legendRows * 20 + 6 : 62;

  // Compute row heights
  const rows = [];
  for (let i = 0; i < panels.length; i += actualCols) {
    rows.push(panels.slice(i, i + actualCols));
  }
  const rowHeights = rows.map((row) =>
    Math.max(...row.map((p) => cardPadTop + (p.title ? titleBlockH : 0) + p.h + cardPadBot))
  );
  const totalH =
    outerPad * 2 +
    headerH +
    rowHeights.reduce((a, b) => a + b, 0) +
    Math.max(0, rows.length - 1) * gap;

  const fontStack =
    "-apple-system, BlinkMacSystemFont, 'Segoe UI', Roboto, 'Noto Sans CJK SC', 'PingFang SC', 'Microsoft YaHei', sans-serif";

  let out = `<?xml version="1.0" encoding="UTF-8"?>\n`;
  out += `<svg xmlns="http://www.w3.org/2000/svg" width="${totalW}" height="${totalH}" viewBox="0 0 ${totalW} ${totalH}" style="font-family:${fontStack};">\n`;
  out += `  <rect x="0" y="0" width="${totalW}" height="${totalH}" fill="#f8fafc" rx="12" />\n`;
  out += `  <rect x="0.5" y="0.5" width="${totalW - 1}" height="${totalH - 1}" fill="none" stroke="#e2e8f0" rx="12" />\n`;

  // Header
  out += `  <text x="${outerPad}" y="${outerPad + 22}" fill="#0f172a" font-size="18" font-weight="700">${escapeXml(headerTitle)}</text>\n`;
  out += `  <text x="${outerPad}" y="${outerPad + 42}" fill="#475569" font-size="12.5">${escapeXml(headerSub)}</text>\n`;

  // Legend rows
  for (const item of legendPositioned) {
    out += `  <rect x="${item.x}" y="${item.y - 9}" width="11" height="11" rx="2.5" fill="${item.color}" />\n`;
    out += `  <text x="${item.x + 16}" y="${item.y}" fill="#334155" font-size="12" font-weight="500">${escapeXml(item.label)}</text>\n`;
  }

  // Panels
  let curY = outerPad + headerH;
  rows.forEach((row, ri) => {
    const rh = rowHeights[ri];
    row.forEach((p, ci) => {
      const cx = outerPad + ci * (colW + gap);
      out += `  <g transform="translate(${cx}, ${curY})">\n`;
      out += `    <rect x="0" y="0" width="${colW}" height="${rh}" rx="10" fill="#ffffff" stroke="#e2e8f0" stroke-width="1" />\n`;
      let svgY = cardPadTop;
      if (p.title) {
        out += `    <text x="${cardPadX}" y="${cardPadTop + 15}" fill="#0f172a" font-size="14" font-weight="600">${escapeXml(p.title)}</text>\n`;
        if (p.desc) {
          out += `    <text x="${cardPadX}" y="${cardPadTop + 31}" fill="#64748b" font-size="11">${escapeXml(p.desc)}</text>\n`;
        }
        svgY = cardPadTop + titleBlockH;
      }
      const svgX = Math.round((colW - p.w) / 2);
      out += `    <g transform="translate(${svgX}, ${svgY})">${p.inner}</g>\n`;
      out += `  </g>\n`;
    });
    curY += rh + gap;
  });

  out += `</svg>\n`;
  return out;
}

function collectFromChildren(container) {
  const panels = [];
  for (const child of container.children) {
    const part = extractSvgParts(child.innerHTML);
    if (part) panels.push(part);
  }
  return panels;
}

const specs = [
  {
    src: "01_C2A_grid_light.html",
    dst: "01_C2A_grid_light.svg",
    headerTitle: "Figure 1 | Track A (C2A_grid) Accuracy Grid: 7 Schemes x 20 Points (Bar: Recall, Line: log10 ARE)",
    headerSub: "Pass criteria: Recall >= 0.98 & ARE <= 0.05; 16b4 & 16b4-24 pass 15/20, ahead of HK (11/20) and 12b4 (9/20)",
    extract: ({ byId, meta }) => ({
      panels: collectFromChildren(byId.get("charts-grid")),
      legendItems: meta.SCHEMES.map((s) => ({ label: s.label, color: s.color })),
      cols: 2,
    }),
  },
  {
    src: "02_C2A_alpha_light.html",
    dst: "02_C2A_alpha_light.svg",
    headerTitle: "Figure 2 | Track A (C2A_alpha) Skewness & Max Kickout Loop Comparison (budget = 64 KiB, ml = 0 / 1)",
    headerSub: "At ml = 0, only 16b4 & 16b4-24 pass 6/6; at u = 1M, alpha = 0.6, ARE drops 998x vs 12b4",
    extract: ({ byId, meta }) => ({
      panels: collectFromChildren(byId.get("charts-grid")),
      legendItems: meta.SCHEMES.map((s) => ({ label: s.label, color: s.color })),
      cols: 2,
    }),
  },
  {
    src: "03_C2A_highcount_light.html",
    dst: "03_C2A_highcount_light.svg",
    headerTitle: "Figure 3 | Track A (E1-C / C2A_highcount) 5M High-Count Stress Comparison",
    headerSub: "commands = 5,000,000, universe = 100,000, ml = 0; 16b4 & 16b4-24 pass all 4 points with identical values",
    extract: ({ byId, meta }) => ({
      panels: [
        { ...extractSvgParts(byId.get("chart-recall").innerHTML), title: "1. Accuracy: Recall (red line = 0.98)", desc: "16b4 & 16b4-24 both 1.0000 across all points" },
        { ...extractSvgParts(byId.get("chart-are").innerHTML), title: "2. Error: ARE (log10, red line = 0.05)", desc: "Eliminates 12b4 100x-3500x ARE explosion at 16 KiB" },
        { ...extractSvgParts(byId.get("chart-dputs").innerHTML), title: "3. puts delta vs 12b4 (%)", desc: "Max +0.137% (well below +5% cap)" },
        { ...extractSvgParts(byId.get("chart-dwb").innerHTML), title: "4. write_bytes delta vs 12b4 (%)", desc: "Max +0.324% (well below +5% cap)" },
      ],
      legendItems: meta.SCHEMES.map((s) => ({ label: s.label, color: s.color })),
      cols: 2,
    }),
  },
  {
    src: "04_C2B2_rocksdb_light.html",
    dst: "04_C2B2_rocksdb_light.svg",
    headerTitle: "Figure 4 | Track B2 (C2B2) Single-Instance RocksDB Inflection Points (Bar: write_amp, Line: P99 us)",
    headerSub: "P1-P6 (k = 10..1,000, item-len = 13..256 B); M10 cuts WAL to 1/12.3 of M1 on long items; M3 P99 spikes at P5",
    extract: ({ byId, meta }) => ({
      panels: collectFromChildren(byId.get("main-charts")),
      legendItems: Object.entries(meta.CASE_META).map(([k, v]) => ({ label: v.label, color: v.color })),
      cols: 2,
    }),
  },
  {
    src: "05_C2B2_e2b_highcount_light.html",
    dst: "05_C2B2_e2b_highcount_light.svg",
    headerTitle: "Figure 5 | Track B2 (E2-B) Single-Instance 5M High-Count RocksDB Comparison (16b4 vs 12b4, M10)",
    headerSub: "alpha = 1.2, item-len = 64 B, full-compact = 1; Flush / Compaction / write_amp / SST byte-identical, latency diff < 2.2%",
    extract: ({ byId }) => ({
      panels: [
        { ...extractSvgParts(byId.get("chart-latency").innerHTML), title: "1. P50 & P99 Latency (us)", desc: "16b4 vs 12b4 difference within 2.2%" },
        { ...extractSvgParts(byId.get("chart-delta").innerHTML), title: "2. 16b4 vs 12b4 Key Metric Delta (%)", desc: "All key metrics well below +5% regression line" },
      ],
      legendItems: [
        { label: "CC 12b4 (baseline, 8/8/32/32)", color: "#0284c7" },
        { label: "CC 16b4 (candidate, 8/8/16/32)", color: "#16a34a" },
      ],
      cols: 2,
    }),
  },
  {
    src: "06_C2B3_penetration_light.html",
    dst: "06_C2B3_penetration_light.svg",
    headerTitle: "Figure 6 | Track B3 (C2B3) 2,000-Instance Cache Penetration (Bar: write_amp, Line: P99 us)",
    headerSub: "instances = 2,000, threads = 8, block-cache = 64 MiB, 5M cmds; M10 leads on 64B/128B write-heavy workloads",
    extract: ({ byId, meta }) => ({
      panels: collectFromChildren(byId.get("charts-grid")),
      legendItems: Object.entries(meta.CASE_COLOR).map(([k, color]) => ({ label: k, color })),
      cols: 2,
    }),
  },
  {
    src: "07_C2B4_sparse_light.html",
    dst: "07_C2B4_sparse_light.svg",
    headerTitle: "Figure 7 | Track B4 (C2B4) Sparse Cold-Key Writes & 512 / 1024 / 2048 B Page Sizes",
    headerSub: "Left: 2,000-instance sparse RocksDB (WAL MiB + page util); Right: single-key sparse gradient; 512 B page wins",
    extract: ({ byId, meta }) => ({
      panels: collectFromChildren(byId.get("charts-grid")),
      legendItems: Object.entries(meta.CASE_COLOR).map(([k, color]) => ({ label: k, color })),
      cols: 2,
    }),
  },
  {
    src: "08_C4_confirm_light.html",
    dst: "08_C4_confirm_light.svg",
    headerTitle: "Figure 8 | Step 4 (C4) 3-Seed Stability & 10M-Cmd Stress Confirmation (Bar: Compaction MiB, Line: P99 us)",
    headerSub: "3-seed write_amp range is 0.02; at 10M cmds, M10 Compaction is 38.4% of M1 and 19.8% of H10",
    extract: ({ byId, meta }) => ({
      panels: collectFromChildren(byId.get("charts-grid")),
      legendItems: ["M10", "M1", "H10"].map((k) => ({ label: k, color: meta.CASE_COLOR[k] })),
      cols: 2,
    }),
  },
];

for (const sp of specs) {
  const ctx = runReport(sp.src);
  const { panels, legendItems, cols } = sp.extract(ctx);
  if (!panels.length) throw new Error("No panels extracted for " + sp.src);
  const svg = buildCompositeSvg({
    headerTitle: sp.headerTitle,
    headerSub: sp.headerSub,
    legendItems,
    panels,
    cols,
  });
  const outPath = path.join(OUT_DIR, sp.dst);
  fs.writeFileSync(outPath, svg, "utf8");
  console.log(`Wrote ${path.relative(process.cwd(), outPath)} (${panels.length} panels, ${svg.length} chars)`);
}
