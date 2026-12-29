#!/usr/bin/env python3
"""Compare two sg_bench_rocksdb CSV files across RocksDB versions (EXP-B4)."""

import csv
import sys
from collections import defaultdict

METRICS = [
    ("wal_MiB", True),           # (col, lower_is_better)
    ("flush_MiB", True),
    ("compact_MiB", True),
    ("sst_KiB", True),
    ("compacted_sst_MiB", True),
    ("p50_us", True),
    ("p99_us", True),
    ("throughput_Kps", False),
]


def load_rows(path):
    rows = {}
    version = "?"
    with open(path, newline="", encoding="utf-8") as f:
        for r in csv.DictReader(f):
            version = r.get("rocksdb_version", version)
            key = (r["suite"], r["case"], r["k"], r["batch"], r["algorithm"])
            rows[key] = r
    return version, rows


def parse_float(val):
    if val is None or val == "":
        return None
    try:
        return float(val)
    except ValueError:
        return None


def main():
    if len(sys.argv) != 3:
        print(f"Usage: {sys.argv[0]} <base.csv> <target.csv>", file=sys.stderr)
        return 2

    v_base, base = load_rows(sys.argv[1])
    v_tgt, tgt = load_rows(sys.argv[2])
    common = sorted(set(base.keys()) & set(tgt.keys()))

    print(f"=== RocksDB Version Comparison: {v_base} -> {v_tgt} ===")
    print(f"Common rows matched: {len(common)}\n")

    print("| Suite | Case | k | B | Algorithm | Metric | "
          f"{v_base} | {v_tgt} | Delta% |")
    print("| --- | --- | --- | --- | --- | --- | ---: | ---: | ---: |")

    groups = defaultdict(list)
    for key in common:
        suite, case, k, batch, algo = key
        groups[(suite, case, k, batch)].append(algo)
        rb, rt = base[key], tgt[key]
        for col, _ in METRICS:
            vb = parse_float(rb.get(col))
            vt = parse_float(rt.get(col))
            if vb is None or vt is None:
                continue
            if vb == 0.0:
                delta_str = "0.0%" if vt == 0.0 else "n/a"
            else:
                delta = 100.0 * (vt - vb) / vb
                delta_str = f"{delta:+.1f}%"
            print(f"| {suite} | {case} | {k or '-'} | {batch or '-'} | {algo} | "
                  f"{col} | {vb:.2f} | {vt:.2f} | {delta_str} |")

    print("\n=== Ranking Stability Check ===")
    flips = 0
    for gkey, algos in sorted(groups.items()):
        if len(algos) < 2:
            continue
        suite, case, k, batch = gkey
        for col, lower_better in [("wal_MiB", True), ("p99_us", True), ("throughput_Kps", False)]:
            b_vals, t_vals = [], []
            for a in algos:
                vb = parse_float(base[(suite, case, k, batch, a)].get(col))
                vt = parse_float(tgt[(suite, case, k, batch, a)].get(col))
                if vb is not None and vt is not None:
                    b_vals.append((vb, a))
                    t_vals.append((vt, a))
            if len(b_vals) < 2:
                continue
            b_order = [a for _, a in sorted(b_vals, reverse=not lower_better)]
            t_order = [a for _, a in sorted(t_vals, reverse=not lower_better)]
            status = "SAME" if b_order == t_order else "FLIPPED"
            if status == "FLIPPED":
                flips += 1
            print(f"[{status}] Suite {suite} {case} (k={k or '-'}, B={batch or '-'}) {col}: "
                  f"{v_base}={b_order} vs {v_tgt}={t_order}")

    print(f"\nTotal ranking flips: {flips}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
