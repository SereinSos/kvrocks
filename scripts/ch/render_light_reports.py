#!/usr/bin/env python3
"""Render standalone light-theme copies of the 8 core HTML reports without modifying existing files."""

from __future__ import annotations

import argparse
import re
from pathlib import Path

REPORTS = [
    {
        "src": "C2A_grid/C2A_grid_report.html",
        "dst": "01_C2A_grid_light.html",
        "section": "5.1 精度主网格",
        "title": "轨道 A（C2A_grid）精度主网格对照（7 方案 × 20 点）",
        "highlight": "16b4 与 16b4-24 达标 15 / 20，在 4 KiB 与 16 KiB 全面反超 12b4 与 HK",
    },
    {
        "src": "C2A_alpha/C2A_alpha_report.html",
        "dst": "02_C2A_alpha_light.html",
        "section": "5.1 偏斜度与 maxloop",
        "title": "轨道 A（C2A_alpha）偏斜度与踢出循环上限对照",
        "highlight": "ml = 0 下仅 16b4 与 16b4-24 达到 6 / 6，u = 1M / alpha = 0.6 误差降 998 倍",
    },
    {
        "src": "C2A_highcount/C2A_highcount_report.html",
        "dst": "03_C2A_highcount_light.html",
        "section": "5.1 高计数双热压力",
        "title": "轨道 A（E1-C / C2A_highcount）500 万高计数双热碰撞压力",
        "highlight": "16b4 与 16b4-24 全部 4 点达标且数值一致，相对 12b4 写入增幅 ≤ +0.32%",
    },
    {
        "src": "C2B2_rocksdb_report.html",
        "dst": "04_C2B2_rocksdb_light.html",
        "section": "5.3.1 单实例拐点",
        "title": "轨道 B2（C2B2）单实例 RocksDB 拐点与页大小对照",
        "highlight": "长元素下 M10 将 WAL 压至 1/12.3，M3 尾延迟失控，512 B 优于 1024 / 2048 B",
    },
    {
        "src": "C2B2_e2b_highcount_report.html",
        "dst": "05_C2B2_e2b_highcount_light.html",
        "section": "5.3.2 高计数背靠背落盘",
        "title": "轨道 B2（E2-B）单实例 500 万高计数背靠背落盘对照（16b4 vs 12b4）",
        "highlight": "Flush / Compaction / write_amp / SST 逐字节相等，P50 / P99 变化均 < 2.2%",
    },
    {
        "src": "C2B3_penetration_report.html",
        "dst": "06_C2B3_penetration_light.html",
        "section": "5.4 多实例并发穿盘（主图）",
        "title": "轨道 B3（C2B3）2,000 实例并发挤爆缓存实测对照",
        "highlight": "M10 Compaction 仅为 H10 的 1/5.8、M1 的 35.8%，CacheHit 最高、P99 最低",
    },
    {
        "src": "C2B4_sparse_report.html",
        "dst": "07_C2B4_sparse_light.html",
        "section": "5.5 稀疏冷数据页大小",
        "title": "轨道 B4（C2B4）冷数据稀疏写入与 512 / 1024 / 2048 B 页对照",
        "highlight": "512 B 页在稀疏态全面胜出，M10 相对 H10 的 WAL 少 3.85×、P99 快 2.06×",
    },
    {
        "src": "C4_confirm_report.html",
        "dst": "08_C4_confirm_light.html",
        "section": "6.2 多种子与 1,000 万压轴复核",
        "title": "第 4 步（C4）3 种子稳定性与 1,000 万命令穿盘压轴复核",
        "highlight": "3 种子 write_amp 极差仅 0.02，1,000 万命令下 M10 Compaction 仅为 H10 的 19.8%",
    },
]

# Publication-grade light palette (Tailwind 600-level accents + clean slate light neutrals).
HEX_MAP = {
    # Dark surfaces & borders -> light surfaces & borders
    "#0f172a": "#ffffff",  # body overridden below to #f8fafc; SVG circle core becomes pure #ffffff
    "#1e293b": "#ffffff",
    "#172033": "#f1f5f9",
    "#0b1220": "#f1f5f9",
    "#020617": "#ffffff",
    "#334155": "#e2e8f0",
    "#475569": "#94a3b8",
    # Light text & lines -> dark text & lines
    "#e2e8f0": "#0f172a",
    "#f8fafc": "#0f172a",
    "#cbd5e1": "#334155",
    "#94a3b8": "#475569",
    # Neon dark-mode accents -> crisp high-contrast light-mode accents
    "#38bdf8": "#0284c7",
    "#4ade80": "#16a34a",
    "#2dd4bf": "#0d9488",
    "#fb923c": "#ea580c",
    "#facc15": "#d97706",
    "#a78bfa": "#7c3aed",
    "#f472b6": "#db2777",
    "#f87171": "#dc2626",
}

RGBA_REPLACEMENTS = [
    (r"rgba\(\s*74\s*,\s*222\s*,\s*128\s*,\s*0\.16\s*\)", "rgba(22, 163, 74, 0.12)"),
    (r"rgba\(\s*74\s*,\s*222\s*,\s*128\s*,\s*0\.4\s*\)", "rgba(22, 163, 74, 0.35)"),
    (r"rgba\(\s*248\s*,\s*113\s*,\s*113\s*,\s*0\.16\s*\)", "rgba(220, 38, 38, 0.12)"),
    (r"rgba\(\s*250\s*,\s*204\s*,\s*21\s*,\s*0\.16\s*\)", "rgba(217, 119, 6, 0.14)"),
    (r"rgba\(\s*56\s*,\s*189\s*,\s*248\s*,\s*0\.14\s*\)", "rgba(2, 132, 199, 0.12)"),
    (r"rgba\(\s*148\s*,\s*163\s*,\s*184\s*,\s*0\.14\s*\)", "rgba(15, 23, 42, 0.06)"),
    (r"rgba\(\s*148\s*,\s*163\s*,\s*184\s*,\s*0\.06\s*\)", "rgba(15, 23, 42, 0.03)"),
    (r"rgba\(\s*0\s*,\s*0\s*,\s*0\s*,\s*0\.5\s*\)", "rgba(15, 23, 42, 0.14)"),
]

LIGHT_EXTRA_CSS = """
/* Light-theme polish injected by render_light_reports.py */
:root { --bg: #f8fafc; --card: #ffffff; --card-alt: #f1f5f9; --border: #e2e8f0; --text: #0f172a; --muted: #475569; }
body { background: #f8fafc !important; color: #0f172a !important; }
.card, .panel, .kpi, .toolbar, .control-bar, .summary-box {
  background: #ffffff !important;
  border-color: #e2e8f0 !important;
  box-shadow: 0 1px 2px rgba(15, 23, 42, 0.05);
}
.kpi-grid { grid-template-columns: repeat(auto-fit, minmax(185px, 1fr)) !important; }
.tooltip {
  background: #ffffff !important;
  color: #0f172a !important;
  border: 1px solid #cbd5e1 !important;
  box-shadow: 0 8px 24px rgba(15, 23, 42, 0.14) !important;
}
code { background: #f1f5f9 !important; color: #0f172a !important; border-color: #cbd5e1 !important; }
select, input, .toggle-btn, .legend-btn {
  background: #ffffff !important;
  color: #0f172a !important;
  border-color: #cbd5e1 !important;
}
.toggle-btn.active {
  background: rgba(2, 132, 199, 0.12) !important;
  border-color: #0284c7 !important;
  color: #0369a1 !important;
}
@media print {
  body { background: #ffffff !important; padding: 12px !important; }
  .card, .panel, .kpi { box-shadow: none !important; break-inside: avoid; }
}
"""

HEX_RE = re.compile(r"#[0-9a-fA-F]{6}\b")

OLD_C2A_GRID_FINDINGS_RE = re.compile(
    r"findingsEl\.innerHTML = `.*?`;",
    re.DOTALL,
)

NEW_C2A_GRID_FINDINGS = """findingsEl.innerHTML = `
  <li><strong>CC 内部编码裁定：<code>16b4</code> 与 <code>16b4-24</code> 达标率最高（15 / 20）。</strong>在生产基准 <code>64 KiB</code> 下，6 种 CC 编码跨 4 档唯一数的达标情况为：${cc64Pass.join("、")}。<code>16b4</code> 与 <code>16b4-24</code> 在全部 <code>16 KiB</code>（4/4）、<code>64 KiB</code>（4/4）、<code>256 KiB</code>（4/4）以及 <code>4 KiB</code>（3/4）点位均达标。</li>
  <li><strong><code>16 KiB</code> 过渡预算全面消除 <code>12b4</code> 冲突并反超 <code>H1</code>。</strong>在 <code>16 KiB</code> 下，<code>12b4</code> 在 <code>100K / 500K / 1M</code> 的 ARE 高达 <code>82.0 / 7.68 / 74.7</code>，<code>H1</code> 在 <code>1M</code> 未达标（<code>Recall = 0.95, ARE = 0.0558</code>），而 <code>16b4</code> 与 <code>16b4-24</code> 全部保持 <code>Recall = 1.00, ARE ≤ 0.00051</code>。</li>
  <li><strong>小预算表现：<code>4 KiB</code> 新增 3 个达标点，<code>512 B</code> 全部未达标。</strong><code>16b4</code> 与 <code>16b4-24</code> 在 <code>4 KiB</code> 的 <code>10K / 100K / 1M</code> 均达标（仅 <code>500K</code> 为 <code>Recall = 0.95</code>）；<code>512 B</code> 下无方案达标，但 <code>16b4</code> 的 ARE 较 <code>12b4</code> 低 10 至 20 倍。</li>
  <li><strong>阶段 2 承接结论：</strong>结合 E1-B（<code>ml = 0</code> 下 6/6 全达标）与 E1-C（<code>5M</code> 高计数下 <code>16b4</code> 与 <code>16b4-24</code> 数值完全一致），优先选定 <strong><code>16b4</code></strong>（最高档支持 <code>2^32 - 1</code> 且全原生字节对齐）作为默认 CC 编码。</li>
`;"""


def convert_to_light(html: str, is_c2a_grid: bool = False) -> str:
    # Single-pass hex replacement prevents cascading substitutions (e.g., #0f172a -> #ffffff vs #e2e8f0 -> #0f172a).
    def repl_hex(match: re.Match[str]) -> str:
        val = match.group(0).lower()
        return HEX_MAP.get(val, match.group(0))

    # Avoid mutating the embedded JSON data payload (contains no hex colors, but split cleanly to be safe).
    out = HEX_RE.sub(repl_hex, html)

    for pat, repl in RGBA_REPLACEMENTS:
        out = re.sub(pat, repl, out)

    # Make bar fill opacity crisper on light background and gridlines clearly visible.
    out = out.replace('fill-opacity="0.34"', 'fill-opacity="0.58"')
    out = out.replace('fill-opacity="0.38"', 'fill-opacity="0.58"')
    out = out.replace('stroke="#e2e8f0" stroke-width="1" opacity="0.55"', 'stroke="#cbd5e1" stroke-width="1" opacity="0.85"')
    out = out.replace('stroke="#e2e8f0" stroke-dasharray="3 3"', 'stroke="#cbd5e1" stroke-dasharray="3 3"')

    if is_c2a_grid:
        out = OLD_C2A_GRID_FINDINGS_RE.sub(NEW_C2A_GRID_FINDINGS, out, count=1)

    # Inject light theme polish CSS right before </style>.
    out = out.replace("</style>", LIGHT_EXTRA_CSS + "\n</style>", 1)

    # Update HTML <title> tag with light indicator.
    out = out.replace("</title>", "（浅色版）</title>", 1)
    return out


def render_index(out_dir: Path, items: list[dict]) -> Path:
    cards = []
    for idx, item in enumerate(items, 1):
        cards.append(
            f"""
      <a class="card-link" href="{item['dst']}">
        <div class="card-top">
          <span class="num">图 {idx}</span>
          <span class="sec">{item['section']}</span>
        </div>
        <h2>{item['title']}</h2>
        <p>{item['highlight']}</p>
        <div class="foot">打开浅色报告 → <code>{item['dst']}</code></div>
      </a>"""
        )

    index_html = f"""<!DOCTYPE html>
<html lang="zh-CN">
<head>
<meta charset="UTF-8" />
<meta name="viewport" content="width=device-width, initial-scale=1.0" />
<title>TopK 实测结论图表合集（浅色版）</title>
<style>
  * {{ box-sizing: border-box; }}
  body {{
    margin: 0; padding: 32px 24px; background: #f8fafc; color: #0f172a;
    font-family: -apple-system, BlinkMacSystemFont, "Segoe UI", Roboto, "PingFang SC", "Microsoft YaHei", sans-serif;
    line-height: 1.6;
  }}
  .wrap {{ max-width: 1120px; margin: 0 auto; }}
  header {{ border-bottom: 1px solid #e2e8f0; padding-bottom: 16px; margin-bottom: 24px; }}
  h1 {{ margin: 0 0 8px; font-size: 24px; }}
  .sub {{ color: #475569; font-size: 14px; margin: 0; }}
  .grid {{ display: grid; grid-template-columns: repeat(2, minmax(0, 1fr)); gap: 16px; }}
  @media (max-width: 820px) {{ .grid {{ grid-template-columns: 1fr; }} }}
  .card-link {{
    display: block; text-decoration: none; color: inherit; background: #ffffff;
    border: 1px solid #e2e8f0; border-radius: 12px; padding: 18px 20px;
    box-shadow: 0 1px 3px rgba(15, 23, 42, 0.05); transition: border-color .15s, box-shadow .15s;
  }}
  .card-link:hover {{ border-color: #0284c7; box-shadow: 0 6px 18px rgba(2, 132, 199, 0.12); }}
  .card-top {{ display: flex; justify-content: space-between; align-items: center; margin-bottom: 8px; }}
  .num {{
    font-size: 12px; font-weight: 700; color: #0369a1;
    background: rgba(2, 132, 199, 0.1); padding: 2px 10px; border-radius: 999px;
  }}
  .sec {{ font-size: 12px; color: #475569; font-weight: 600; }}
  h2 {{ margin: 0 0 6px; font-size: 16px; color: #0f172a; }}
  p {{ margin: 0 0 12px; font-size: 13.5px; color: #334155; }}
  .foot {{ font-size: 12px; color: #0284c7; }}
  code {{ background: #f1f5f9; padding: 1px 6px; border-radius: 4px; color: #0f172a; }}
</style>
</head>
<body>
<div class="wrap">
  <header>
    <h1>Apache Kvrocks TopK 实测结论图表合集（浅色版）</h1>
    <p class="sub">对应文档 <code>doc/18-final.md</code> 全部核心结论；独立浅色白底版本，未改动原深色报告与 CSV 数据。</p>
  </header>
  <section class="grid">
    {''.join(cards)}
  </section>
</div>
</body>
</html>
"""
    index_path = out_dir / "index.html"
    index_path.write_text(index_html, encoding="utf-8")
    return index_path


def main() -> None:
    parser = argparse.ArgumentParser(description="Generate standalone light-theme HTML reports.")
    parser.add_argument("--data-dir", default="current-data", help="Root data directory containing original HTML reports")
    parser.add_argument("--out-dir", default="current-data/light_reports", help="Output directory for light-theme HTML files")
    args = parser.parse_args()

    data_dir = Path(args.data_dir)
    out_dir = Path(args.out_dir)
    out_dir.mkdir(parents=True, exist_ok=True)

    for item in REPORTS:
        src_path = data_dir / item["src"]
        if not src_path.exists():
            raise SystemExit(f"Missing source HTML: {src_path}")
        raw = src_path.read_text(encoding="utf-8")
        light = convert_to_light(raw, is_c2a_grid=(item["dst"] == "01_C2A_grid_light.html"))
        dst_path = out_dir / item["dst"]
        dst_path.write_text(light, encoding="utf-8")
        print(f"Wrote {dst_path} ({len(light):,} chars)")

    idx = render_index(out_dir, REPORTS)
    print(f"Wrote {idx}")


if __name__ == "__main__":
    main()
