#!/usr/bin/env python3
"""Extract the last STATISTICS dump from RocksDB LOG files and summarize MemTable, Block Cache, and SST level hits.

Prerequisite: set `rocksdb.stats_dump_period_sec > 0` in kvrocks.conf so RocksDB
periodically dumps statistics into `db/<case>/LOG`.
Counts accumulate from DB open (including warmup and RESERVE), so values are approximate.

Usage:
  parse_rocksdb_log_en.py <exp_dir | db/<case>_dir | LOG_file> ... [--csv OUTPUT_PATH]

Examples:
  parse_rocksdb_log_en.py topk-simulator/mvp/current-data/S2-4s_1M_100_12b4_ml0_i2000_t8_bc64M
  parse_rocksdb_log_en.py topk-simulator/mvp/current-data/S4-1_* --csv /tmp/s4_stats.csv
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
    """Return (dump_time, {ticker: count}); return (None, {}) if no STATISTICS block is found."""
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
                # End of STATISTICS block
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
    """Accept an experiment dir, db dir, db/<case> dir, or LOG file; return [(case_dir, [LOG files...])]."""
    if path.is_file():
        return [(path.parent, [path])]
    if (path / "LOG").is_file():
        return [(path, logs_in(path))]
    db = path / "db" if (path / "db").is_dir() else path
    return [(d, logs_in(d)) for d in sorted(db.iterdir()) if d.is_dir() and (d / "LOG").is_file()]


def logs_in(case_dir: Path):
    # Prefer active LOG, then archived LOG.old.* sorted by newest mtime first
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
    ap.add_argument("--csv", type=Path, help="Also write summary rows to a CSV file")
    args = ap.parse_args()

    rows = []
    missing = []
    for p in args.paths:
        if not p.exists():
            print(f"Error: path does not exist: {p}", file=sys.stderr)
            return 1
        found = find_case_dirs(p)
        if not found:
            print(f"Warning: no case directory containing LOG found under {p}", file=sys.stderr)
        for case_dir, logs in found:
            row, ok = summarize(case_dir, logs)
            (rows if ok else missing).append(row)

    for row in missing:
        print(
            f"Warning: no STATISTICS block found in LOG for {row['exp_dir']}/{row['case']} "
            "(stats_dump_period_sec may be 0, or the run finished before the first dump interval)",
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
        print(f"Wrote CSV to {args.csv}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
