# Benchmark & Visualization Scripts (SCOR Workflow Guide)

This directory contains the benchmark runners, RocksDB log parser, and offline HTML/SVG report generators used across the **5-step SCOR (Screening -> Characterization -> Optimization -> Confirmation)** experimental workflow documented in [../doc/topk-exploration-report.md](../doc/topk-exploration-report.md).

## 1. Script-to-SCOR Phase Mapping

| SCOR Phase | Track / Experiment | Runner / Utility Script | Plotting / Report Script | Verification Goal |
| --- | --- | --- | --- | --- |
| **All Phases (Core Harness)** | Shared execution, plotting & log parsing | `topk_bench_en.sh`<br>`parse_rocksdb_log_en.py` | `plot_bench_csv_en.py` | Orchestrates staged runs (`topk_sim_bench`), archives CSV/config outputs, parses RocksDB `LOG` `STATISTICS`, and renders generic offline HTML/SVG charts. |
| **Step 1 (S — Screening)** | `S1-inv-layout`, `S1-inv-enc`, `S1-prune-bblob`, `S1-prune-scan` | `run_s1_screening.sh` | `plot_bench_csv_en.py` | Verifies layout invariance, encoding write sensitivity, and structurally prunes `Bucket-Blob` (`M7`–`M9`, `H7`–`H9`) and `Heap-Slot + Scan` (`M2`/`M5`, `H2`/`H5`). |
| **Step 2 (C — Track A: Accuracy)** | `C2A_grid` (`budget x universe`, 20 pts) | `run_c2a_accuracy.sh --only=1` | `plot_c2a_grid_html.py`<br>`plot_c2a_triplet_3d_html.py` | Sweeps 6 `CC` bucket encodings vs. `HK` under hard constraints (`Recall >= 0.98`, `ARE <= 0.05`); `plot_c2a_triplet_3d_html.py` inspects the 3D Pareto/hypervolume trajectory. |
| **Step 2 (C — Track A: Skewness)** | `C2A_alpha` (`alpha x cc-maxloop`) | `run_c2a_accuracy.sh --only=2` | `plot_c2a_alpha_html.py`<br>`plot_c2a_triplet_3d_html.py` | Evaluates Zipf skewness `alpha in {0.6, 1.0, 1.4}` and compares `cc-maxloop = 0` vs. `1` across encodings. |
| **Step 2 (C — Track A: High-Count)** | `E1-C` / `C2A_highcount` (5M cmds) | `run_c2a_accuracy.sh --only=3` | `plot_c2a_highcount_html.py` | Stress-tests `16b4` / `16b4-24` vs. `12b4` under 5M-command high-count collisions (`Recall`, `ARE`, and `puts`/`write_bytes` delta `<= 5%`). |
| **Step 2 (C — Track B1: Logical Cost)** | `C2B1_qheap` (`P1`–`P6` x `wh`/`rh`) | `run_c2b1_qheap.sh` | `plot_c2b1_qheap_html.py` | Screens `1 MiB` single-record guard and extracts the logical-cost Pareto front (`write_bytes`, `gets + mget_keys`, `puts + deletes`) to advance into RocksDB. |
| **Step 2 (C — Track B2: Single-Instance RocksDB)** | `C2B2` (`P1`–`P6`, `1024 B` page, `enc16bn`) & `E2-B` (5M high-count persistence) | `run_c2b2_rocksdb.sh` | `plot_c2b2_rocksdb_html.py`<br>`plot_e2b_highcount_html.py` | Measures single-instance `WAL`, `Flush`, `Compaction`, `SA_compact`, and `P50`/`P99` inflection points; `plot_e2b_highcount_html.py` compares `16b4` vs. `12b4` persistence under 5M commands. |
| **Step 2 (C — Track B3: Multi-Instance Penetration)** | `C2B3` (2,000 instances, 8 threads, `64 MiB` cache, `64 B`/`128 B` items) | `run_c2b3_penetration.sh` | `plot_c2b3_penetration_html.py` | Runs 6 cache-penetration groups (median title, 1024 B page, `16b-narrow`, long title, read-heavy, `16b4` check) and aggregates RocksDB `LOG` stats. |
| **Step 2 (C — Track B4: Sparse Cold Keys)** | `C2B4` (`512` / `1024` / `2048 B` pages) | `run_c2b4_sparse.sh` | `plot_c2b4_sparse_html.py` | Runs Group 1 (in-memory single-key sparse gradient `n = 10..1000`) and Group 2 (2,000-instance sparse RocksDB persistence with `--full-compact=1`). |
| **Step 3 (O — Optimization) & Step 4 (R — Confirmation)** | `C4` (3 seeds `42/101/202` + 10M stress) | `run_c4_confirm.sh` | `plot_c4_confirm_html.py` | Confirms cross-seed stability (`M10` vs. `M1` / `H10`) and sustained 10M-command cache-penetration performance. |
| **Report Packaging** | Light-theme HTML & static SVG export | `render_light_reports.py` | `export_light_svgs.js` (Node.js + `jsdom`) | Converts dark interactive HTML reports into light-theme pages and exports the 8 static SVG figures in `../doc/images/`. |

## 2. Script Reference

### Core Harness & Log Parser
- **`topk_bench_en.sh`**: Main staged benchmark driver. Wraps `topk_sim_bench` (in-memory or embedded RocksDB), supports `--plan`, `--cases`, `--cc-encoding`, `--cc-maxloop`, `--page-size`, `--instances`, `--threads`, `--block-cache-mb`, `--write-buffer-mb`, `--full-compact`, `--resume`, and the `plot` subcommand.
- **`plot_bench_csv_en.py`**: Zero-dependency Python 3 script that reads one or more `results_*.csv` files and generates a standalone interactive HTML/SVG comparison report.
- **`parse_rocksdb_log_en.py`**: Parses the last `STATISTICS:` block from RocksDB `LOG` files across case directories, computing `memtable_hit_ratio`, `bc_data_hit_ratio`, and SST hit counts, with optional `--csv` export.

### Phase-Specific Execution Scripts (Full SCOR Coverage)
- **`run_s1_screening.sh`** (Step 1 Screening): Runs invariance checks (`S1-inv-layout`, `S1-inv-enc`) and extreme-corner structural pruning (`Bucket-Blob`, `Heap-Slot + Scan`) on the in-memory stub. Supports `--only=1..4`, `--mem-bin`, `--out-dir`, and `--dry-run`.
- **`run_c2a_accuracy.sh`** (Step 2 Track A): Runs `C2A_grid` (140 runs), `C2A_alpha` (78 runs), and `C2A_highcount` (12 runs at 5M commands) on the in-memory stub. Supports `--only=1..3`, `--mem-bin`, `--no-plot`, and `--dry-run`.
- **`run_c2b1_qheap.sh`** (Step 2 Track B1): Sweeps `P1`–`P6` x `write-heavy`/`read-heavy` across the 12 retained layouts on the in-memory stub for `1 MiB` guard and Pareto-front screening. Supports `--cc-encoding`, `--mem-bin`, `--no-plot`, and `--dry-run`.
- **`run_c2b2_rocksdb.sh`** (Step 2 Track B2): Runs single-instance embedded RocksDB sweeps for `P1`–`P6`, `1024 B` page comparison, `16b-narrow` latency check, and `E2-B` 5M high-count back-to-back persistence (`12b4` vs. `16b4`). Supports `--only=1..4`, `--cc-encoding`, `--commands`, `--warmup`, `--no-plot`, and `--dry-run`.
- **`run_c2b3_penetration.sh`** (Step 2 Track B3): Executes all 6 multi-instance cache-penetration benchmark groups via `topk_bench_en.sh`, then invokes `parse_rocksdb_log_en.py` and `plot_c2b3_penetration_html.py`. Supports `--only=1..6`, `--cc-encoding=<enc>`, `--commands`, `--warmup`, `--instances`, `--threads`, and `--dry-run`.
- **`run_c2b4_sparse.sh`** (Step 2 Track B4): Executes Group 1 (stub sparse gradient) and Group 2 (RocksDB 2,000-instance sparse writes) across `512 / 1024 / 2048 B` pages, then invokes `plot_c2b4_sparse_html.py`. Supports `--only=1,2` and `--dry-run`.
- **`run_c4_confirm.sh`** (Step 4 Confirmation): Executes Group 1 (multi-seed stability across `42, 101, 202`) and Group 2 (10M-command stress confirmation), then invokes `parse_rocksdb_log_en.py` and `plot_c4_confirm_html.py`. Supports `--only=1,2`, `--seeds=...`, `--cases=...`, and `--dry-run`.

### Phase-Specific Plotting & Report Packaging Scripts
- **Track A (Accuracy)**:
  - `plot_c2a_grid_html.py`: Generates the `budget x universe` Recall/ARE bar+line report and pass matrix.
  - `plot_c2a_alpha_html.py`: Generates the Zipf `alpha` and `cc-maxloop = 0 vs 1` report.
  - `plot_c2a_highcount_html.py`: Generates the 5M high-count collision stress report (`16b4` / `16b4-24` vs. `12b4`).
  - `plot_c2a_triplet_3d_html.py`: Generates the interactive 3D Canvas visualization of `(ARE, Recall, Precision)` vs. `(ARE, Recall, WriteBytes)` trajectories.
- **Track B (Storage Cost)**:
  - `plot_c2b1_qheap_html.py`: Generates the `Q_heap` (`P1`–`P6`) logical cost and Pareto front report.
  - `plot_c2b2_rocksdb_html.py`: Generates the single-instance RocksDB inflection, page-size (`512/1024/2048 B`), and encoding latency report.
  - `plot_e2b_highcount_html.py`: Generates the single-instance 5M high-count persistence comparison (`16b4` vs. `12b4` on `M10`).
  - `plot_c2b3_penetration_html.py`: Generates the 2,000-instance cache-penetration comparison report.
  - `plot_c2b4_sparse_html.py`: Generates the sparse multi-key RocksDB and single-key stub gradient report.
- **Step 4 (Confirmation)**:
  - `plot_c4_confirm_html.py`: Generates the multi-seed mean/range stability and 10M stress confirmation report.
- **Light-Theme & SVG Export**:
  - `render_light_reports.py`: Wraps generated dark HTML reports with a light-theme stylesheet and creates an index page.
  - `export_light_svgs.js`: Renders the light-theme HTML reports in headless `jsdom` (Node.js) and extracts standalone SVG figures for Markdown embedding.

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

# Render a generic report from any results_*.csv
./scripts/topk_bench_en.sh plot path/to/results.csv
```
