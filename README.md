# TopK Storage Layout Simulator MVP (C++20)

> **News**: Built on top of the hardened SG-TopK baseline (`topk-sg-final`), this branch adds the standalone embedded-RocksDB benchmark harness (`sg_bench_rocksdb.cc`), multi-build script (`scripts/project`), and RocksDB version comparison tool (`scripts/compare_rocksdb_versions.py`) implementing the **`EXP-B0` ~ `EXP-B4`** tradeoff and reproducibility experiments (equal-total-budget accuracy, read-heavy `LIST` vs. cold `QUERY`, `k` capacity scaling, and RocksDB version verification). See [doc/sg-topk-exp-b-guide.md](doc/sg-topk-exp-b-guide.md) for the intent of each `EXP-B` suite and usage instructions, and [doc/sg-topk-baseline-fixes-and-tests.md](doc/sg-topk-baseline-fixes-and-tests.md) for the underlying SG-TopK baseline fixes and unit tests.

A standalone C++20 simulator for evaluating Top-K data type designs in **Apache Kvrocks** under stateless-process, RocksDB-persisted constraints. It benchmarks **Cuckoo Counter (`CC`)** and **HeavyKeeper (`HK`)** across counter/heap storage layouts, bucket encodings, and cache-penetration workloads to measure logical KV cost, real RocksDB I/O and latency, and estimation accuracy.

Full benchmark results and design selection are documented in [doc/topk-exploration-report.md](doc/topk-exploration-report.md). Module APIs and call relationships are documented in [doc/api-and-call-graph.md](doc/api-and-call-graph.md), and the SCOR script guide is in [scripts/README.md](scripts/README.md).

---

## 1. Key Findings

- **Recommended Default (`CC`)**: **`M10` (`Bucket-Page{512} + Heap-Fixed`) + `16b4` encoding (`--cc-maxloop=0`)**
  - `16 B` bucket with 4 slots, naturally byte-aligned (`4 x 16-bit` fingerprints + `8 / 8 / 16 / 32-bit` tiered counters, max count `2^32 - 1`).
  - Passes **15 / 20** main accuracy-grid points (`Recall >= 0.98`, `ARE <= 0.05`), **6 / 6** Zipf skewness points at `ml = 0`, and **4 / 4** 5M high-count stress points.
  - Under 2,000-instance cache penetration (`64 MiB` Block Cache, 8 threads, 5M commands, `64 B` items), reduces Compaction writes to `1/5.8` of `H10` (`8.05 GiB` vs. `46.46 GiB`) and `35.8%` of `M1` (`22.52 GiB`), with `82.6%` Block Cache hit ratio.
- **Best `HK` Baseline**: **`H10` (`Bucket-Page{512} + Heap-Fixed`) + fixed `8 B` bucket (`32-bit` fp + `32-bit` count)**.

---

## 2. Directory Structure

```text
.
├── CMakeLists.txt             # C++20 standalone in-memory simulator & unit test build
├── bench_main.cc              # Main benchmark CLI (in-memory stub & embedded RocksDB)
├── main.cc                    # Compile-time matrix instantiation entry
├── kvrocks_stats.conf         # Kvrocks config with periodic RocksDB stats dump
├── run_plan_full.env          # Default benchmark plan configuration
├── run_plan_stats.env         # Plan configuration using kvrocks_stats.conf
├── common/                    # Shared infrastructure for CC and HK
│   ├── rocksdb_stub.h         # Lightweight RocksDB Status/Slice/WriteBatchBase stubs
│   ├── kv_adapter.h           # KVBackend concept, KVStats, IsolatedStorageSession, KvrocksKV
│   ├── layouts.h              # Geometry, BucketPage/BucketBlob/HeapBlob/HeapSlot/HeapFixed layouts
│   ├── heap_fixed.h           # Heap-Fixed HeapMeta codec and 64-bit item fingerprint
│   ├── topk_store.h           # TopKStore<KV, BL, HL, UseIndex> (per-command page cache & FlushTo)
│   ├── execute_topk.h         # Unified execution template for 7 TopK commands
│   └── trace_runner.h         # ZipfCommandStream, ExactTopKOracle, single/multi-instance runner
├── cc/                        # Cuckoo Counter implementation
│   ├── cc_metadata.h          # CCParams, CCMetadata, 6 CCBucketEncoding definitions
│   ├── cuckoo_counter.h       # CuckooCounter<Store> (Algorithms 1-4 and all bucket codecs)
│   └── cf_calibration.h       # CA-1 calibration against Kvrocks Cuckoo Filter (PR #3567)
├── hk/                        # HeavyKeeper implementation
│   ├── hk_metadata.h          # HKParams and HKMetadata
│   ├── heavy_keeper.h         # HeavyKeeper<Store> (Optimizations I & II, decay^count, min-heap)
│   ├── pr3242_layouts.h       # PR #3242 field-level subkey layouts (calibration only)
│   └── hk_calibration.h       # CA-2 calibration against PR #3242 (414 Gets / 18 Puts)
├── scripts/                   # Full SCOR benchmark runners, log parser, and generic plotter
│   ├── README.md              # Script-to-SCOR phase mapping and usage guide
│   ├── topk_bench_en.sh       # Core staged benchmark runner, archiver, and plotter
│   ├── plot_bench_csv_en.py   # Reusable offline HTML/SVG report generator (stdlib only)
│   ├── parse_rocksdb_log_en.py# RocksDB LOG statistics parser
│   ├── run_s1_screening.sh    # Step 1: invariance checks & extreme-corner pruning
│   ├── run_c2a_accuracy.sh    # Step 2 Track A: accuracy grid, alpha/maxloop, 5M stress
│   ├── run_c2b1_qheap.sh      # Step 2 Track B1: Q_heap P1-P6 logical cost & 1 MiB guard
│   ├── run_c2b2_rocksdb.sh    # Step 2 Track B2: single-instance RocksDB & E2-B 5M stress
│   ├── run_c2b3_penetration.sh# Step 2 Track B3: 2,000-instance cache-penetration runner
│   ├── run_c2b4_sparse.sh     # Step 2 Track B4: sparse cold-key & page-size runner
│   └── run_c4_confirm.sh      # Step 4: multi-seed & 10M confirmation runner
├── tests/                     # Unit tests (stage1..stage4)
│   ├── stage1_test.cc
│   ├── stage2_cc_test.cc
│   ├── stage3_hk_test.cc
│   └── stage4_heap_fixed_test.cc
└── doc/
    ├── topk-exploration-report.md  # Full exploration and benchmark report
    ├── api-and-call-graph.md       # Module API reference and call graph
    └── images/                     # 8 English SVG figures referenced by the report
```

---

## 3. Storage Layout Matrix

| CC ID | HK ID | Counter Layout (`'B'`) | Heap Layout (`'H'` / `'I'` / `'V'`) | Secondary Index |
| --- | --- | --- | --- | --- |
| `M1` | `H1` | `Bucket-Page{512}` | `Heap-Blob` | No |
| `M2` | `H2` | `Bucket-Page{512}` | `Heap-Slot` (linear scan) | No |
| `M3` | `H3` | `Bucket-Page{512}` | `Heap-Slot` | Yes |
| `M4` | `H4` | `Bucket-Page{2048}` | `Heap-Blob` | No |
| `M5` | `H5` | `Bucket-Page{2048}` | `Heap-Slot` (linear scan) | No |
| `M6` | `H6` | `Bucket-Page{2048}` | `Heap-Slot` | Yes |
| `M7` | `H7` | `Bucket-Blob` | `Heap-Blob` | No |
| `M8` | `H8` | `Bucket-Blob` | `Heap-Slot` (linear scan) | No |
| `M9` | `H9` | `Bucket-Blob` | `Heap-Slot` | Yes |
| `M10` | `H10` | `Bucket-Page{512}` | `Heap-Fixed` (`'H'` meta + `'V'` raw items) | No |
| `M11` | `H11` | `Bucket-Page{2048}` | `Heap-Fixed` (`'H'` meta + `'V'` raw items) | No |
| `M12` | `H12` | `Bucket-Page{1024}` | `Heap-Blob` | No |
| `M13` | `H13` | `Bucket-Page{1024}` | `Heap-Fixed` (`'H'` meta + `'V'` raw items) | No |

Supported `CC` bucket encodings (`--cc-encoding`): `8b`, `16b`, `16b-narrow`, `12b4`, `16b4` (recommended), and `16b4-24`.

---

## 4. Building and Running

### 4.1 Standalone In-Memory Build and Unit Tests

```bash
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build -j
ctest --test-dir build --output-on-failure
```

### 4.2 Running Benchmarks

In-memory accuracy / logical-cost run:

```bash
./build/topk_sim_bench \
  --cases=M1,M10,H1,H10 \
  --cc-encoding=16b4 --cc-maxloop=0 \
  --budget=65536 --k=100 --universe=100000 --commands=1000000 --alpha=1.0
```

Staged RocksDB benchmark with multi-instance cache penetration (requires `topk_sim_bench` built with `TOPK_SIM_USE_ROCKSDB=ON` against Kvrocks `engine::Storage`):

```bash
./scripts/topk_bench_en.sh \
  --cases=M1,M10,H10 --cc-encoding=16b4 --cc-maxloop=0 \
  --instances=2000 --block-cache-mb=64 --write-buffer-mb=16 \
  --no-wal-archive --fresh --no-smoke -y

# Generate offline HTML/SVG report from existing CSV results
./scripts/topk_bench_en.sh plot
```

> **Note**: Phase-specific multi-run summary plotting scripts used to produce the 8 static figures in `doc/images/` were one-off report-generation artifacts and are intentionally excluded from this repository. Use `plot_bench_csv_en.py` (or `topk_bench_en.sh plot`) for reusable per-run interactive HTML/SVG reports.

---

## 5. Verification & Calibration Gates

- **CA-1 (`cc/cf_calibration.h`)**: Validates `Bucket-Page` access and caching behavior against Kvrocks Cuckoo Filter (PR `#3567`).
- **CA-2 (`hk/hk_calibration.h`)**: Validates `HK` field-level access counts (`414` Gets, `18` Puts on the calibration sequence) against PR `#3242`.
- **`1 MiB` Record Guard (`common/layouts.h`)**: Pre-checks worst-case single-record size before execution and marks oversized layouts as `<case_id>_INVALID_1MiB`.
