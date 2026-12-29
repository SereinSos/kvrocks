# SG-TopK `EXP-B0` ~ `EXP-B4` Tradeoff & Reproducibility Benchmark Guide

This document explains the purpose, design intent, and usage of the standalone embedded-RocksDB benchmark harness (`sg_bench_rocksdb.cc`) and helper scripts (`scripts/project`, `scripts/compare_rocksdb_versions.py`) added in the `topk-sg-rocksdb-bench` branch on top of the hardened SG-TopK baseline (`topk-sg-final`).

---

## 1. Summary of Changes vs. `topk-sg-final`

- **`CMakeLists.txt`**: Added `TOPK_SIM_STANDALONE_ROCKSDB` option and the `sg_bench_rocksdb` executable target linking directly against embedded `librocksdb` without requiring full Kvrocks server headers.
- **`sg_bench_rocksdb.cc`**: Standalone RocksDB benchmark harness implementing Suites 1–7 and the targeted **`EXP-B0` ~ `EXP-B4`** tradeoff experiments comparing `SG-TopK`, `M10` (Cuckoo Counter paged), `M1` (Cuckoo Counter blob), and `H10` (HeavyKeeper paged).
- **`scripts/project`**: Multi-build helper supporting `BUILD_DIR` and `ROCKSDB_DEPS` overrides (`configure-local`, `build`, `test`) for side-by-side RocksDB version builds.
- **`scripts/compare_rocksdb_versions.py`**: Automated CSV diff and algorithm-ranking inversion detector across RocksDB versions.

---

## 2. Intent & Design of `EXP-B0` ~ `EXP-B4`

Each experiment targets a specific engineering question or review concern raised before locking the Apache Kvrocks SG-TopK proposal:

| Experiment | Target Question | Core Design & Intent | Key Takeaway |
| --- | --- | --- | --- |
| **`EXP-B0`** | How do we make every benchmark run auditable and reproducible? | Parameterize harness CLI (suite filter, seed, DB root, CSV output), add safe temp-DB cleanup guards, and emit a RocksDB version/options environment banner. | Establishes a single, machine-readable measurement contract for all subsequent experiments. |
| **`EXP-B1`** | Do all baseline suites hold after the `P0-1`/`P0-2` fixes, with no missing baselines? | Close reproducibility gaps across Suite 2 (`H10` and 2M high-count workload), Suite 3 (`P4_wh` across all 4 algorithms), and Suite 6 (single-key vs. rotating-key logical writes and real RocksDB WAL). | Confirms SG-TopK retains its accuracy and WAL/Compaction lead after P0 fixes across dense, penetration, sparse, and rotating-hot workloads. |
| **`EXP-B2`** | Is SG-TopK still ahead under *strict equal total bytes* and *read-heavy* traffic (`1:4:1:4`)? | Charge raw item strings (`k × (item_len + 32 B)`) plus SG-TopK's `'H'+'D'` overhead (`k × 17 B`) against its cold sketch budget; break down read-heavy latency into `LIST` vs. cold `QUERY`. | SG-TopK keeps `Recall = 1.000` even with a smaller cold sketch; cold `QUERY` P50 is `3.3×–6.0×` faster than `M10`, while full `LIST` on large `k` + long items (`k=1000, 256 B`) is `1.3×–1.7×` slower due to `'V'` `MultiGet`. |
| **`EXP-B3`** | Where is the practical upper bound of `k` for production Kvrocks? | Sweep `k ∈ {1000, 5000, 10000}` across 3 isolated paths (`hot_hit`, `tail_update`, `cold_promote`) under single-item (`B=1`) and batched (`B=50`) commits. | `hot_hit` scales in `O(1)` (`548 B/op`), while `tail_update`/`cold_promote` are governed by `8 B × k` `'D'` directory rewrites. Recommends `k ≤ 1,000` for `B=1` and `k ≤ 5,000` for batched (`B ≥ 50`) workloads. |
| **`EXP-B4`** | Do I/O and latency rankings change across RocksDB upgrades (`10.10.1` vs. `11.8.1`)? | Build and run the shared subset against two RocksDB versions using `BUILD_DIR`/`ROCKSDB_DEPS`, then check deltas and ranking flips via `compare_rocksdb_versions.py`. | WAL and Compacted SST match within `0.0%–0.1%` across versions; also isolated Debug vs. `RelWithDebInfo` `librocksdb.a` linkage as the root cause of latency ranking flips (under `-O2 -DNDEBUG`, SG-TopK ranks #1 in P99 across single-instance, penetration, and sparse suites). |

---

## 3. Quick Start

### 3.1 Configure, Build, and Run Unit Tests

```bash
# Point ROCKSDB_DEPS to a local RocksDB build tree containing rocksdb-src/include and rocksdb-build/librocksdb.a
ROCKSDB_DEPS=../kvrocks/dryrun/_deps ./scripts/project configure-local
./scripts/project build
./scripts/project test
```

### 3.2 Run `EXP-B` Suites & Compare RocksDB Versions

```bash
# Inspect RocksDB version and build environment
./build/sg_bench_rocksdb --print-env

# Run a specific suite with CSV output (example: EXP-B3 capacity scaling)
./build/sg_bench_rocksdb --exp=b3 --out-csv=/tmp/exp_b3.csv

# Build a second RocksDB version in a separate directory and compare CSVs
BUILD_DIR=build_rdb10 ROCKSDB_DEPS=../kvrocks-topk-pr3242/build/_deps ./scripts/project configure-local
BUILD_DIR=build_rdb10 ./scripts/project build
./scripts/compare_rocksdb_versions.py /tmp/exp_b4_rdb10.csv /tmp/exp_b4_rdb11.csv
```
