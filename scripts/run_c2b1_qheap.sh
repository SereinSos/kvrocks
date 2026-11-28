#!/usr/bin/env bash
# Step 2 Track B1 (C2B1_qheap): Logical I/O & 1 MiB guard screening across Q_heap points P1-P6
#
# Runs on the in-memory stub (build/topk_sim_bench) over 6 Q_heap points x 2 read/write mixes:
#   P1: k=10,   item-len=13  (~0.3 KiB)
#   P2: k=100,  item-len=13  (~3.0 KiB)
#   P3: k=100,  item-len=128 (~14.5 KiB)
#   P4: k=500,  item-len=13  (~14.6 KiB)
#   P5: k=1000, item-len=13  (~29.3 KiB)
#   P6: k=1000, item-len=256 (~275 KiB)
#
# Usage:
#   ./scripts/run_c2b1_qheap.sh [options]
#
# Options:
#   --cc-encoding=<M>  CC bucket encoding (default: 16b4)
#   --mem-bin=<path>   Path to in-memory topk_sim_bench (default: <mvp>/build/topk_sim_bench)
#   --out-dir=<path>   Output directory (default: <mvp>/current-data/C2B1_qheap)
#   --no-plot          Skip HTML report generation
#   --dry-run          Print commands without executing
#   -h, --help         Show help

set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
MVP_DIR="$(cd "${SCRIPT_DIR}/.." && pwd)"
MEM_BIN="${MVP_DIR}/build/topk_sim_bench"
OUT_DIR="${MVP_DIR}/current-data/C2B1_qheap"
CC_ENCODING="16b4"
DO_PLOT=1
DRY_RUN=0

for arg in "$@"; do
  case "${arg}" in
    --cc-encoding=*) CC_ENCODING="${arg#*=}" ;;
    --mem-bin=*) MEM_BIN="${arg#*=}" ;;
    --out-dir=*) OUT_DIR="${arg#*=}" ;;
    --no-plot) DO_PLOT=0 ;;
    --dry-run) DRY_RUN=1 ;;
    -h|--help)
      sed -n '2,21p' "$0" | sed 's/^# \{0,1\}//'
      exit 0
      ;;
    *)
      echo "Unknown option: ${arg}" >&2
      exit 1
      ;;
  esac
done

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

CASES="M1,M3,M4,M6,M10,M11,H1,H3,H4,H6,H10,H11"
POINTS=(
  "P1:10:13"
  "P2:100:13"
  "P3:100:128"
  "P4:500:13"
  "P5:1000:13"
  "P6:1000:256"
)

echo "[C2B1] Scanning P1-P6 x (write-heavy, read-heavy), cases=${CASES}, cc-encoding=${CC_ENCODING}"
run_cmd mkdir -p "${OUT_DIR}"

for entry in "${POINTS[@]}"; do
  IFS=':' read -r pid k_val len_val <<< "${entry}"
  for wl in write-heavy read-heavy; do
    wl_tag="wh"
    [[ "${wl}" == "read-heavy" ]] && wl_tag="rh"
    run_cmd "${MEM_BIN}" \
      --cases="${CASES}" \
      --commands=200000 --warmup=20000 --universe=100000 --alpha=1.0 \
      --k="${k_val}" --item-len="${len_val}" --workload="${wl}" \
      --budget=65536 --cc-encoding="${CC_ENCODING}" --cc-maxloop=0 \
      --seed=42 --latency=0 \
      --out="${OUT_DIR}/C2B1_${pid}_${wl_tag}_${CC_ENCODING}.csv"
  done
done

if [[ "${DO_PLOT}" -eq 1 && -f "${SCRIPT_DIR}/plot_c2b1_qheap_html.py" ]]; then
  run_cmd python3 "${SCRIPT_DIR}/plot_c2b1_qheap_html.py" --input-dir "${OUT_DIR}"
fi

echo "[C2B1] Done. Outputs under: ${OUT_DIR}"
