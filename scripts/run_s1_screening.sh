#!/usr/bin/env bash
# Step 1 (S — Screening): Invariance verification and extreme-corner structural pruning
#
# Runs entirely on the in-memory stub (build/topk_sim_bench):
#   Group 1 (S1-inv-layout): Verify accuracy invariance across all 22 layouts (M1..M11, H1..H11)
#   Group 2 (S1-inv-enc):    Verify logical write sensitivity across all 6 CC encodings (M1)
#   Group 3 (S1-prune-bblob):Extreme-corner pruning for Bucket-Blob at 4 KiB budget (M1,M7,H1,H7)
#   Group 4 (S1-prune-scan): Extreme-corner pruning for Heap-Slot + Scan (read-heavy k=10 & write-heavy k=1000)
#
# Usage:
#   ./scripts/run_s1_screening.sh [options]
#
# Options:
#   --only=1,2,3,4     Run only specified groups (default: 1,2,3,4)
#   --mem-bin=<path>   Path to in-memory topk_sim_bench (default: <mvp>/build/topk_sim_bench)
#   --out-dir=<path>   Output root directory (default: <mvp>/current-data/S1)
#   --dry-run          Print commands without executing
#   -h, --help         Show help

set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
MVP_DIR="$(cd "${SCRIPT_DIR}/.." && pwd)"
MEM_BIN="${MVP_DIR}/build/topk_sim_bench"
OUT_ROOT="${MVP_DIR}/current-data/S1"
ONLY="1,2,3,4"
DRY_RUN=0

for arg in "$@"; do
  case "${arg}" in
    --only=*) ONLY="${arg#*=}" ;;
    --mem-bin=*) MEM_BIN="${arg#*=}" ;;
    --out-dir=*) OUT_ROOT="${arg#*=}" ;;
    --dry-run) DRY_RUN=1 ;;
    -h|--help)
      sed -n '2,19p' "$0" | sed 's/^# \{0,1\}//'
      exit 0
      ;;
    *)
      echo "Unknown option: ${arg}" >&2
      exit 1
      ;;
  esac
done

should_run() { [[ ",${ONLY}," == *",$1,"* ]]; }

run_cmd() {
  if [[ "${DRY_RUN}" -eq 1 ]]; then
    printf '[DRY-RUN]'
    printf ' %q' "$@"
    printf '\n'
  else
    "$@"
  fi
}

if [[ "${DRY_RUN}" -eq 0 && ! -x "${MEM_BIN}" ]]; then
  echo "Error: in-memory binary not found or not executable: ${MEM_BIN}" >&2
  echo "Build it first or pass --mem-bin=/path/to/topk_sim_bench." >&2
  exit 1
fi

if should_run 1; then
  echo "[S1] Group 1/4: Invariance 1 — Layout independence of accuracy (M1..M11, H1..H11)"
  run_cmd mkdir -p "${OUT_ROOT}/01_inv_layout"
  run_cmd "${MEM_BIN}" \
    --cases=M1,M2,M3,M4,M5,M6,M7,M8,M9,M10,M11,H1,H2,H3,H4,H5,H6,H7,H8,H9,H10,H11 \
    --commands=200000 --warmup=20000 --universe=100000 --alpha=1.0 --item-len=13 \
    --workload=write-heavy --budget=65536 --k=100 --cc-encoding=16b4 --cc-maxloop=0 \
    --seed=42 --latency=0 \
    --out="${OUT_ROOT}/01_inv_layout/S1_inv_layout.csv"
fi

if should_run 2; then
  echo "[S1] Group 2/4: Invariance 2 — Encoding write sensitivity (6 CC encodings on M1)"
  run_cmd mkdir -p "${OUT_ROOT}/02_inv_enc"
  for enc in 8b 16b 16b-narrow 12b4 16b4 16b4-24; do
    run_cmd "${MEM_BIN}" \
      --cases=M1 --commands=200000 --warmup=20000 --universe=100000 --alpha=1.0 \
      --item-len=13 --workload=write-heavy --budget=65536 --k=100 \
      --cc-encoding="${enc}" --cc-maxloop=0 --seed=42 --latency=0 \
      --out="${OUT_ROOT}/02_inv_enc/S1_inv_enc_${enc}.csv"
  done
fi

if should_run 3; then
  echo "[S1] Group 3/4: Extreme-corner pruning — Bucket-Blob at 4 KiB budget (M1,M7,H1,H7)"
  run_cmd mkdir -p "${OUT_ROOT}/03_elim_corner"
  run_cmd "${MEM_BIN}" \
    --cases=M1,M7,H1,H7 --commands=200000 --warmup=20000 --universe=100000 --alpha=1.0 \
    --item-len=13 --workload=write-heavy --budget=4096 --k=100 \
    --cc-encoding=16b4 --cc-maxloop=0 --seed=42 --latency=0 \
    --out="${OUT_ROOT}/03_elim_corner/S1_elim_bucket_blob.csv"
fi

if should_run 4; then
  echo "[S1] Group 4/4: Extreme-corner pruning — Heap-Slot + Scan (read-heavy k=10 & write-heavy k=1000)"
  run_cmd mkdir -p "${OUT_ROOT}/03_elim_corner"
  run_cmd "${MEM_BIN}" \
    --cases=M2,M3,M10,M5,M6,M11,H2,H3,H10,H5,H6,H11 \
    --commands=200000 --warmup=20000 --universe=100000 --alpha=1.0 \
    --item-len=13 --workload=read-heavy --budget=65536 --k=10 \
    --cc-encoding=16b4 --cc-maxloop=0 --seed=42 --latency=0 \
    --out="${OUT_ROOT}/03_elim_corner/S1_elim_heap_scan_read_k10.csv"

  run_cmd "${MEM_BIN}" \
    --cases=M2,M3,M10,M5,M6,M11,H2,H3,H10,H5,H6,H11 \
    --commands=200000 --warmup=20000 --universe=100000 --alpha=1.0 \
    --item-len=13 --workload=write-heavy --budget=65536 --k=1000 \
    --cc-encoding=16b4 --cc-maxloop=0 --seed=42 --latency=0 \
    --out="${OUT_ROOT}/03_elim_corner/S1_elim_heap_scan_write_k1000.csv"
fi

echo "[S1] Done. Outputs under: ${OUT_ROOT}"
