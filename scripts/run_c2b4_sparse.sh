#!/usr/bin/env bash
# Track B4 (C2B4): Page size and sparse cold-key benchmark runner
#
# Includes two experiment groups:
#   Group 1: Single-key sparse gradient sweep (in-memory stub, n in {10, 50, 200, 1000} x page-size in {512, 1024, 2048})
#   Group 2: Multi-key sparse persistence (RocksDB, instances=2000, commands=100000, warmup=0, item-len=64, full-compact=1)
#
# Usage:
#   ./scripts/run_c2b4_sparse.sh [options]
#
# Options:
#   --only=1,2      Run only specified groups (1=stub gradient, 2=RocksDB sparse multi-key, default 1,2)
#   --dry-run       Print commands without executing
#   -h, --help      Show help

set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
MVP_DIR="$(cd "${SCRIPT_DIR}/../.." && pwd)"
MEM_BIN="${MVP_DIR}/build/topk_sim_bench"
BENCH_SH="${SCRIPT_DIR}/topk_bench_en.sh"
PLOT_B4_PY="${SCRIPT_DIR}/plot_c2b4_sparse_html.py"
DATA_DIR="${MVP_DIR}/current-data"
MEM_OUT_DIR="${DATA_DIR}/C2B4_sparse_mem"

ONLY="1,2"
DRY_RUN=0

usage() {
  sed -n '2,15p' "$0" | sed 's/^# \{0,1\}//'
}

while [[ $# -gt 0 ]]; do
  case "$1" in
    --only=*)  ONLY="${1#*=}"; shift ;;
    --dry-run) DRY_RUN=1; shift ;;
    -h|--help) usage; exit 0 ;;
    *)
      echo "Unknown option: $1" >&2
      usage >&2
      exit 1
      ;;
  esac
done

should_run() {
  local gid="$1"
  [[ ",${ONLY}," == *",${gid},"* ]]
}

run_cmd() {
  if [[ "${DRY_RUN}" -eq 1 ]]; then
    printf '  %q \\\n' "$@"
    echo "  # (dry-run)"
  else
    "$@"
  fi
}

# Group 1: Single-key sparse gradient sweep (in-memory stub)
if should_run 1; then
  echo
  echo "========================================================================"
  echo "[C2B4] Group 1/2: Single-key sparse gradient sweep (stub, n=10/50/200/1000 x ps=512/1024/2048)"
  echo "========================================================================"
  if [[ "${DRY_RUN}" -eq 0 ]]; then
    mkdir -p "${MEM_OUT_DIR}"
  fi
  for n in 10 50 200 1000; do
    for ps in 512 1024 2048; do
      run_cmd "${MEM_BIN}" \
        --cases=M1,M10,H1,H10 \
        --page-size="${ps}" \
        --commands="${n}" --warmup=0 --universe="${n}" --alpha=1.0 \
        --k=100 --item-len=64 --workload=write-heavy --budget=65536 \
        --cc-encoding=12b4 --cc-maxloop=0 --seed=42 --latency=0 \
        --out="${MEM_OUT_DIR}/C2B4_mem_n${n}_p${ps}.csv"
    done
  done
fi

# Group 2: Multi-key sparse persistence (RocksDB)
if should_run 2; then
  echo
  echo "========================================================================"
  echo "[C2B4] Group 2/2: Multi-key sparse persistence (RocksDB, instances=2000, commands=100000, ps=512/1024/2048)"
  echo "========================================================================"
  for ps in 512 1024 2048; do
    run_cmd "${BENCH_SH}" \
      --exp="C2B4_sparse_p${ps}" \
      --cases=M1,M10,H1,H10 \
      --page-size="${ps}" \
      --commands=100000 --warmup=0 --universe=100000 --alpha=1.0 \
      --k=100 --item-len=64 --workload=write-heavy --budget=65536 \
      --cc-encoding=12b4 --cc-maxloop=0 \
      --instances=2000 --threads=8 --block-cache-mb=64 --write-buffer-mb=16 \
      --full-compact=1 --no-wal-archive --no-drop-caches --fresh --no-smoke -y
  done
fi

echo
echo "========================================================================"
echo "[C2B4] Generating offline HTML report"
echo "========================================================================"
run_cmd python3 "${PLOT_B4_PY}" --data-dir "${DATA_DIR}"
