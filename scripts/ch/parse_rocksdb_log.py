#!/usr/bin/env python3
"""从 RocksDB LOG 中提取最后一次 STATISTICS 输出，汇总 MemTable / Block Cache / SST 层级命中情况。

前提：kvrocks.conf 中 rocksdb.stats_dump_period_sec > 0（RocksDB 按该周期把统计写入 db/<case>/LOG）。
计数从 DB 打开时开始累计，包含预热段和 RESERVE，只能作为近似值。

用法:
  parse_rocksdb_log.py <实验目录|db/<case> 目录|LOG 文件> ... [--csv 输出路径]

示例:
  parse_rocksdb_log.py topk-simulator/mvp/current-data/S2-4s_1M_100_12b4_ml0_i2000_t8_bc64M
  parse_rocksdb_log.py topk-simulator/mvp/current-data/S4-1_* --csv /tmp/s4_stats.csv
"""

import argparse
import csv
import re
import sys
from pathlib import Path

TICKER_RE = re.compile(r"^\s*(rocksdb\.[\w.]+) COUNT : (\d+)\s*$")
LOG_LINE_RE = re.compile(r"^\d{4}/\d{2}/\d{2}-\d{2}:\d{2}:\d{2}")
MARKER = "STATISTICS:"

TICKERS = {
    "memtable_hit": "rocksdb.memtable.hit",
    "memtable_miss": "rocksdb.memtable.miss",
    "bc_data_hit": "rocksdb.block.cache.data.hit",
    "bc_data_miss": "rocksdb.block.cache.data.miss",
    "bc_index_hit": "rocksdb.block.cache.index.hit",
    "bc_index_miss": "rocksdb.block.cache.index.miss",
    "bc_filter_hit": "rocksdb.block.cache.filter.hit",
    "bc_filter_miss": "rocksdb.block.cache.filter.miss",
    "l0_hit": "rocksdb.l0.hit",
    "l1_hit": "rocksdb.l1.hit",
    "l2andup_hit": "rocksdb.l2andup.hit",
}

FIELDS = (
    ["exp_dir", "case", "dump_time"]
    + list(TICKERS.keys())
    + ["memtable_hit_ratio", "bc_data_hit_ratio", "sst_hit_total"]
)


def parse_last_statistics(log_path: Path):
    """返回 (dump_time, {ticker: count})；没有 STATISTICS 时返回 (None, {})。"""
    dump_time = None
    tickers = {}
    current = None
    current_time = None
    with log_path.open("r", errors="replace") as f:
        for line in f:
            if MARKER in line and LOG_LINE_RE.match(line):
                current = {}
                current_time = line.split()[0]
                continue
            if current is None:
                continue
            m = TICKER_RE.match(line)
            if m:
                current[m.group(1)] = int(m.group(2))
                continue
            if LOG_LINE_RE.match(line):
                # STATISTICS 块结束
                if current:
                    tickers, dump_time = current, current_time
                current = None
    if current:
        tickers, dump_time = current, current_time
    return dump_time, tickers


def ratio(hit, miss):
    total = hit + miss
    return f"{hit / total:.6f}" if total else ""


def find_case_dirs(path: Path):
    """接受实验目录、db 目录、db/<case> 目录或 LOG 文件，返回 [(case_dir, [LOG 文件...])]。"""
    if path.is_file():
        return [(path.parent, [path])]
    if (path / "LOG").is_file():
        return [(path, logs_in(path))]
    db = path / "db" if (path / "db").is_dir() else path
    return [(d, logs_in(d)) for d in sorted(db.iterdir()) if d.is_dir() and (d / "LOG").is_file()]


def logs_in(case_dir: Path):
    # 当前 LOG 优先，其次按修改时间倒序的 LOG.old.*
    olds = sorted(case_dir.glob("LOG.old.*"), key=lambda p: p.stat().st_mtime, reverse=True)
    return [case_dir / "LOG"] + olds


def summarize(case_dir: Path, logs):
    dump_time, tickers = None, {}
    for log in logs:
        dump_time, tickers = parse_last_statistics(log)
        if tickers:
            break
    exp_dir = case_dir.parent.parent.name if case_dir.parent.name == "db" else case_dir.parent.name
    row = {"exp_dir": exp_dir, "case": case_dir.name, "dump_time": dump_time or ""}
    if not tickers:
        return row, False
    for key, name in TICKERS.items():
        row[key] = tickers.get(name, 0)
    row["memtable_hit_ratio"] = ratio(row["memtable_hit"], row["memtable_miss"])
    row["bc_data_hit_ratio"] = ratio(row["bc_data_hit"], row["bc_data_miss"])
    row["sst_hit_total"] = row["l0_hit"] + row["l1_hit"] + row["l2andup_hit"]
    return row, True


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("paths", nargs="+", type=Path)
    ap.add_argument("--csv", type=Path, help="同时把结果写入 CSV")
    args = ap.parse_args()

    rows = []
    missing = []
    for p in args.paths:
        if not p.exists():
            print(f"错误：路径不存在：{p}", file=sys.stderr)
            return 1
        found = find_case_dirs(p)
        if not found:
            print(f"警告：{p} 下没有找到含 LOG 的 case 目录", file=sys.stderr)
        for case_dir, logs in found:
            row, ok = summarize(case_dir, logs)
            (rows if ok else missing).append(row)

    for row in missing:
        print(
            f"警告：{row['exp_dir']}/{row['case']} 的 LOG 里没有 STATISTICS"
            "（stats_dump_period_sec 可能为 0，或运行时间短于一个输出周期）",
            file=sys.stderr,
        )
    if not rows:
        return 1

    head = ["exp_dir", "case", "memtable_hit_ratio", "bc_data_hit_ratio",
            "memtable_hit", "memtable_miss", "bc_data_hit", "bc_data_miss",
            "l0_hit", "l1_hit", "l2andup_hit"]
    widths = [max(len(h), *(len(str(r.get(h, ""))) for r in rows)) for h in head]
    print("  ".join(h.ljust(w) for h, w in zip(head, widths)))
    for r in rows:
        print("  ".join(str(r.get(h, "")).ljust(w) for h, w in zip(head, widths)))

    if args.csv:
        with args.csv.open("w", newline="") as f:
            w = csv.DictWriter(f, fieldnames=FIELDS)
            w.writeheader()
            w.writerows(rows)
        print(f"已写入 {args.csv}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
