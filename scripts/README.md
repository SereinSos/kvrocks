# Benchmark & Visualization Scripts (SCOR Workflow Guide)

This directory contains the reusable benchmark harness, RocksDB log parser, generic HTML/SVG plotter, and full **5-step SCOR (Screening -> Characterization -> Optimization -> Confirmation)** execution scripts corresponding to [../doc/topk-exploration-report.md](../doc/topk-exploration-report.md).

> **Note on Phase-Specific Summary Plotting Scripts**
>
> Phase-specific multi-run summary plotters used during the original exploration to render the 8 static report figures in `../doc/images/` were **one-off report-generation artifacts** (with hardcoded experiment directory patterns and stage narratives) and are intentionally omitted from this MVP repository.
>
> For reproducible visualization, every RocksDB run via `topk_bench_en.sh` automatically invokes the reusable generic plotter `plot_bench_csv_en.py`, which renders an offline interactive HTML/SVG report with grouped column headers and accepts one or more `results_*.csv` files directly.

## 1. Script-to-SCOR Phase Mapping

| SCOR Phase | Track / Experiment | Script | Verification Goal |
| --- | --- | --- | --- |
| **All Phases (Core Harness)** | Shared execution, plotting & log parsing | `topk_bench_en.sh`<br>`plot_bench_csv_en.py`<br>`parse_rocksdb_log_en.py` | Orchestrates staged `topk_sim_bench` runs, archives CSV/config outputs, parses RocksDB `LOG` `STATISTICS`, and renders generic offline HTML/SVG reports with grouped column headers. |
| **Step 1 (S — Screening)** | `S1-inv-layout`, `S1-inv-enc`, `S1-prune-bblob`, `S1-prune-scan` | `run_s1_screening.sh` | Verifies layout invariance, encoding write sensitivity, and structurally prunes `Bucket-Blob` (`M7`–`M9`, `H7`–`H9`) and `Heap-Slot + Scan` (`M2`/`M5`, `H2`/`H5`) on the in-memory stub. |
| **Step 2 (C — Track A: Accuracy)** | `C2A_grid` (140 runs), `C2A_alpha` (78 runs), `C2A_highcount` (12 runs at 5M cmds) | `run_c2a_accuracy.sh` | Sweeps 6 `CC` bucket encodings vs. `HK` under hard constraints (`Recall >= 0.98`, `ARE <= 0.05`) across budget, universe, Zipf `alpha`, `cc-maxloop`, and 5M high-count stress. |
| **Step 2 (C — Track B1: Logical Cost)** | `C2B1_qheap` (`P1`–`P6` x `wh`/`rh`) | `run_c2b1_qheap.sh` | Screens the `1 MiB` single-record guard and collects logical I/O (`write_bytes`, `gets + mget_keys`, `puts + deletes`) across the 12 retained layouts on the in-memory stub. |
| **Step 2 (C — Track B2: Single-Instance RocksDB)** | `C2B2` (`P1`–`P6`, `1024 B` page, `enc16bn`) & `E2-B` (5M high-count persistence) | `run_c2b2_rocksdb.sh` | Measures single-instance embedded RocksDB `WAL`, `Flush`, `Compaction`, `SA_compact`, and `P50`/`P99` inflection points, plus back-to-back `16b4` vs. `12b4` persistence at 5M commands. |
| **Step 2 (C — Track B3: Multi-Instance Penetration)** | `C2B3` (2,000 instances, 8 threads, `64 MiB` cache, `64 B`/`128 B` items) | `run_c2b3_penetration.sh` | Runs 6 cache-penetration groups (median title, 1024 B page, `16b-narrow`, long title, read-heavy, `16b4` check) and aggregates RocksDB `LOG` stats. |
| **Step 2 (C — Track B4: Sparse Cold Keys)** | `C2B4` (`512` / `1024` / `2048 B` pages) | `run_c2b4_sparse.sh` | Runs Group 1 (in-memory single-key sparse gradient `n = 10..1000`) and Group 2 (2,000-instance sparse RocksDB persistence with `--full-compact=1`). |
| **Step 3 (O — Optimization) & Step 4 (R — Confirmation)** | `C4` (3 seeds `42/101/202` + 10M stress) | `run_c4_confirm.sh` | Confirms cross-seed stability (`M10` vs. `M1` / `H10`) and sustained 10M-command cache-penetration performance, then aggregates RocksDB `LOG` stats. |

## 2. Script Reference

### Core Harness, Generic Plotter & Log Parser
- **`topk_bench_en.sh`**: Main staged benchmark driver. Wraps `topk_sim_bench` (in-memory or embedded RocksDB), supports `--plan`, `--cases`, `--cc-encoding`, `--cc-maxloop`, `--page-size`, `--instances`, `--threads`, `--block-cache-mb`, `--write-buffer-mb`, `--full-compact`, `--resume`, and the `plot` subcommand.
- **`plot_bench_csv_en.py`**: Zero-dependency Python 3 script that reads one or more `results_*.csv` files and generates a standalone interactive HTML/SVG report with grouped column headers (`compact` / `full` views and sortable metrics).
- **`parse_rocksdb_log_en.py`**: Parses the last `STATISTICS:` block from RocksDB `LOG` files across case directories, computing `memtable_hit_ratio`, `bc_data_hit_ratio`, and SST hit counts, with optional `--csv` export.

### Full SCOR Phase Execution Scripts
- **`run_s1_screening.sh`** (Step 1): Invariance checks (`S1-inv-layout`, `S1-inv-enc`) and extreme-corner structural pruning (`Bucket-Blob`, `Heap-Slot + Scan`). Supports `--only=1..4`, `--mem-bin`, `--out-dir`, and `--dry-run`.
- **`run_c2a_accuracy.sh`** (Step 2 Track A): `C2A_grid` (140 runs), `C2A_alpha` (78 runs), and `C2A_highcount` (12 runs at 5M commands). Supports `--only=1..3`, `--mem-bin`, `--data-dir`, and `--dry-run`.
- **`run_c2b1_qheap.sh`** (Step 2 Track B1): `P1`–`P6` x `write-heavy`/`read-heavy` logical cost and `1 MiB` guard screening. Supports `--cc-encoding`, `--mem-bin`, `--out-dir`, and `--dry-run`.
- **`run_c2b2_rocksdb.sh`** (Step 2 Track B2): Single-instance embedded RocksDB `P1`–`P6`, `1024 B` page comparison, `16b-narrow` latency check, and `E2-B` 5M high-count persistence. Supports `--only=1..4`, `--cc-encoding`, `--commands`, `--warmup`, and `--dry-run`.
- **`run_c2b3_penetration.sh`** (Step 2 Track B3): 6 multi-instance cache-penetration groups + `parse_rocksdb_log_en.py` aggregation. Supports `--only=1..6`, `--cc-encoding`, `--commands`, `--warmup`, `--instances`, `--threads`, and `--dry-run`.
- **`run_c2b4_sparse.sh`** (Step 2 Track B4): Single-key sparse stub gradient + 2,000-instance sparse RocksDB persistence across `512 / 1024 / 2048 B` pages. Supports `--only=1,2` and `--dry-run`.
- **`run_c4_confirm.sh`** (Step 4 Confirmation): 3-seed stability (`42, 101, 202`) + 10M-command stress confirmation + `parse_rocksdb_log_en.py` aggregation. Supports `--only=1,2`, `--seeds`, `--cases`, and `--dry-run`.

## 3. Quick Usage Examples

```bash
# Dry-run all SCOR phases end-to-end
./scripts/run_s1_screening.sh --dry-run
./scripts/run_c2a_accuracy.sh --dry-run
./scripts/run_c2b1_qheap.sh --dry-run
./scripts/run_c2b2_rocksdb.sh --dry-run
./scripts/run_c2b3_penetration.sh --dry-run
./scripts/run_c2b4_sparse.sh --dry-run
./scripts/run_c4_confirm.sh --dry-run

# Render a standalone interactive HTML/SVG report from any results_*.csv
./scripts/topk_bench_en.sh plot path/to/results.csv
```
