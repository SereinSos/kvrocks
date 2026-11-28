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
    headerTitle: "图 1｜轨道 A（C2A_grid）精度主网格：7 种方案 × 20 点（柱状 Recall + 折线对数 ARE）",
    headerSub: "硬约束：Recall ≥ 0.98 且 ARE ≤ 0.05；16b4 与 16b4-24 达标 15 / 20，高于 HK（11 / 20）与 12b4（9 / 20）",
    extract: ({ byId, meta }) => ({
      panels: collectFromChildren(byId.get("charts-grid")),
      legendItems: meta.SCHEMES.map((s) => ({ label: s.label, color: s.color })),
      cols: 2,
    }),
  },
  {
    src: "02_C2A_alpha_light.html",
    dst: "02_C2A_alpha_light.svg",
    headerTitle: "图 2｜轨道 A（C2A_alpha）偏斜度与踢出循环上限对照（budget = 64 KiB, ml = 0 / 1）",
    headerSub: "ml = 0 下仅 16b4 与 16b4-24 达到 6 / 6 全达标，在 u = 1M, alpha = 0.6 将误差相对 12b4 缩小 998 倍",
    extract: ({ byId, meta }) => ({
      panels: collectFromChildren(byId.get("charts-grid")),
      legendItems: meta.SCHEMES.map((s) => ({ label: s.label, color: s.color })),
      cols: 2,
    }),
  },
  {
    src: "03_C2A_highcount_light.html",
    dst: "03_C2A_highcount_light.svg",
    headerTitle: "图 3｜轨道 A（E1-C / C2A_highcount）500 万高计数双热碰撞压力对照",
    headerSub: "commands = 5,000,000, universe = 100,000, ml = 0；16b4 与 16b4-24 全部 4 点达标且数值完全一致",
    extract: ({ byId, meta }) => ({
      panels: [
        { ...extractSvgParts(byId.get("chart-recall").innerHTML), title: "1. 精度对照：Recall（红线 0.98）", desc: "16b4 与 16b4-24 全为 1.0000" },
        { ...extractSvgParts(byId.get("chart-are").innerHTML), title: "2. 误差对照：ARE（log10，红线 0.05）", desc: "16 KiB 下消除 12b4 的百至千级 ARE 爆炸" },
        { ...extractSvgParts(byId.get("chart-dputs").innerHTML), title: "3. puts 相对 12b4 增幅（%）", desc: "最高仅 +0.137%（远低于 +5% 上限）" },
        { ...extractSvgParts(byId.get("chart-dwb").innerHTML), title: "4. write_bytes 相对 12b4 增幅（%）", desc: "最高仅 +0.324%（远低于 +5% 上限）" },
      ],
      legendItems: meta.SCHEMES.map((s) => ({ label: s.label, color: s.color })),
      cols: 2,
    }),
  },
  {
    src: "04_C2B2_rocksdb_light.html",
    dst: "04_C2B2_rocksdb_light.svg",
    headerTitle: "图 4｜轨道 B2（C2B2）单实例 RocksDB 拐点实测（柱状 WAL MiB + 折线 P99 延迟 us）",
    headerSub: "P1–P6（k = 10..1,000, item-len = 13..256 B）；长元素下 M10 将 WAL 压至 M1 的 1/12.3，M3 在 P5 尾延迟失控",
    extract: ({ byId, meta }) => ({
      panels: collectFromChildren(byId.get("main-charts")),
      legendItems: Object.entries(meta.CASE_META).map(([k, v]) => ({ label: v.label, color: v.color })),
      cols: 2,
    }),
  },
  {
    src: "05_C2B2_e2b_highcount_light.html",
    dst: "05_C2B2_e2b_highcount_light.svg",
    headerTitle: "图 5｜轨道 B2（E2-B）单实例 500 万高计数同场落盘对照（16b4 vs 12b4, M10）",
    headerSub: "alpha = 1.2, item-len = 64 B, full-compact = 1；Flush / Compaction / write_amp / SST 逐字节相等，延迟差 < 2.2%",
    extract: ({ byId }) => ({
      panels: [
        { ...extractSvgParts(byId.get("chart-latency").innerHTML), title: "1. P50 与 P99 延迟对照（us）", desc: "16b4 相对 12b4 差异在 2.2% 以内" },
        { ...extractSvgParts(byId.get("chart-delta").innerHTML), title: "2. 16b4 相对 12b4 核心指标变化（%）", desc: "全部核心指标远低于 +5% 劣化红线" },
      ],
      legendItems: [
        { label: "CC 12b4（基线，8/8/32/32）", color: "#0284c7" },
        { label: "CC 16b4（候选，8/8/16/32）", color: "#16a34a" },
      ],
      cols: 2,
    }),
  },
  {
    src: "06_C2B3_penetration_light.html",
    dst: "06_C2B3_penetration_light.svg",
    headerTitle: "图 6｜轨道 B3（C2B3）2,000 实例并发挤爆缓存对照（柱状 write_amp + 折线 P99 延迟 us）",
    headerSub: "instances = 2,000, threads = 8, block-cache = 64 MiB, 5M 命令；M10 在 64B/128B 写多穿盘下全面领先",
    extract: ({ byId, meta }) => ({
      panels: collectFromChildren(byId.get("charts-grid")),
      legendItems: Object.entries(meta.CASE_COLOR).map(([k, color]) => ({ label: k, color })),
      cols: 2,
    }),
  },
  {
    src: "07_C2B4_sparse_light.html",
    dst: "07_C2B4_sparse_light.svg",
    headerTitle: "图 7｜轨道 B4（C2B4）冷数据稀疏写入与 512 / 1024 / 2048 B 页规格对照",
    headerSub: "左：2,000 实例稀疏落盘（WAL MiB + 页利用率）；右：单 Key 稀疏梯度（WriteBytes + 页利用率）；512 B 页全面胜出",
    extract: ({ byId, meta }) => ({
      panels: collectFromChildren(byId.get("charts-grid")),
      legendItems: Object.entries(meta.CASE_COLOR).map(([k, color]) => ({ label: k, color })),
      cols: 2,
    }),
  },
  {
    src: "08_C4_confirm_light.html",
    dst: "08_C4_confirm_light.svg",
    headerTitle: "图 8｜第 4 步（C4）3 种子稳定性与 1,000 万命令穿盘压轴复核（柱状 Compaction MiB + 折线 P99 us）",
    headerSub: "3 种子 write_amp 极差仅 0.02；1,000 万命令下 M10 Compaction 仅为 M1 的 38.4%、H10 的 19.8%",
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
