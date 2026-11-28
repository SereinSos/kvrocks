#!/usr/bin/env bash
# Step 2 Track B2 (C2B2): Single-instance RocksDB inflection points, 1024 B page size, and 5M high-count persistence
#
# Includes four experiment groups (all embedded RocksDB with --full-compact=1):
#   Group 1: P1-P6 x (write-heavy, read-heavy) Pareto front layouts (M1,M10,M4,M11,H1,H3,H10; M3 sampled at P5 wh)
#   Group 2: 1024 B page-size comparison at P2, P3, P5 write-heavy (M1,M10,H1,H10)
#   Group 3: CC encoding latency check at P2 write-heavy (16b-narrow ml=1 vs baseline)
#   Group 4: E2-B 5M high-count back-to-back persistence (12b4 vs 16b4 on M10, alpha=1.2, item-len=64)
#
# Usage:
#   ./scripts/run_c2b2_rocksdb.sh [options]
#
# Options:
#   --only=1,2,3,4     Run only specified groups (default: 1,2,3,4)
#   --cc-encoding=<M>  CC encoding for groups 1-2 (default: 16b4)
#   --commands=<N>     Commands for groups 1-3 (default: 1000000)
#   --warmup=<N>       Warmup for groups 1-3 (default: 100000)
#   --no-plot          Skip summary HTML report generation
#   --dry-run          Print commands without executing
#   -h, --help         Show help

set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
MVP_DIR="$(cd "${SCRIPT_DIR}/.." && pwd)"
BENCH_SH="${SCRIPT_DIR}/topk_bench_en.sh"
PLAN_STATS="${MVP_DIR}/run_plan_stats.env"
DATA_DIR="${MVP_DIR}/current-data"

ONLY="1,2,3,4"
CC_ENCODING="16b4"
COMMANDS=1000000
WARMUP=100000
DO_PLOT=1
DRY_RUN=0

for arg in "$@"; do
  case "${arg}" in
    --only=*) ONLY="${arg#*=}" ;;
    --cc-encoding=*) CC_ENCODING="${arg#*=}" ;;
    --commands=*) COMMANDS="${arg#*=}" ;;
    --warmup=*) WARMUP="${arg#*=}" ;;
    --no-plot) DO_PLOT=0 ;;
    --dry-run) DRY_RUN=1 ;;
    -h|--help)
      sed -n '2,20p' "$0" | sed 's/^# \{0,1\}//'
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

POINTS=(
  "P1:10:13"
  "P2:100:13"
  "P3:100:128"
  "P4:500:13"
  "P5:1000:13"
  "P6:1000:256"
)

if should_run 1; then
  echo "[C2B2] Group 1/4: Single-instance RocksDB P1-P6 x (write-heavy, read-heavy)"
  for entry in "${POINTS[@]}"; do
    IFS=':' read -r pid k_val len_val <<< "${entry}"
    for wl in write-heavy read-heavy; do
      wl_tag="wh"
      [[ "${wl}" == "read-heavy" ]] && wl_tag="rh"
      cases="M1,M10,M4,M11,H1,H3,H10"
      [[ "${pid}" == "P5" && "${wl}" == "write-heavy" ]] && cases="M1,M3,M10,M4,M11,H1,H3,H10"
      run_cmd "${BENCH_SH}" "${PLAN_STATS}" \
        --exp="C2B2_${pid}_${wl_tag}" \
        --cases="${cases}" \
        --commands="${COMMANDS}" --warmup="${WARMUP}" \
        --universe=100000 --alpha=1.0 \
        --k="${k_val}" --item-len="${len_val}" --workload="${wl}" \
        --budget=65536 --cc-encoding="${CC_ENCODING}" --cc-maxloop=0 \
        --instances=1 --threads=1 --full-compact=1 \
        --rocksdb --no-wal-archive --fresh -y
    done
  done
fi

if should_run 2; then
  echo "[C2B2] Group 2/4: 1024 B page-size comparison (P2, P3, P5 write-heavy)"
  for entry in "P2:100:13" "P3:100:128" "P5:1000:13"; do
    IFS=':' read -r pid k_val len_val <<< "${entry}"
    run_cmd "${BENCH_SH}" "${PLAN_STATS}" \
      --exp="C2B2_${pid}_wh_p1024" \
      --cases=M1,M10,H1,H10 \
      --commands="${COMMANDS}" --warmup="${WARMUP}" \
      --universe=100000 --alpha=1.0 \
      --k="${k_val}" --item-len="${len_val}" --workload=write-heavy \
      --budget=65536 --cc-encoding="${CC_ENCODING}" --cc-maxloop=0 \
      --page-size=1024 --instances=1 --threads=1 --full-compact=1 \
      --rocksdb --no-wal-archive --fresh -y
  done
fi

if should_run 3; then
  echo "[C2B2] Group 3/4: CC encoding latency check (P2 write-heavy, 16b-narrow ml=1)"
  run_cmd "${BENCH_SH}" "${PLAN_STATS}" \
    --exp="C2B2_P2_wh_enc16bn_ml1" \
    --cases=M10 \
    --commands="${COMMANDS}" --warmup="${WARMUP}" \
    --universe=100000 --alpha=1.0 \
    --k=100 --item-len=13 --workload=write-heavy \
    --budget=65536 --cc-encoding=16b-narrow --cc-maxloop=1 \
    --instances=1 --threads=1 --full-compact=1 \
    --rocksdb --no-wal-archive --fresh -y
fi

if should_run 4; then
  echo "[C2B2] Group 4/4: E2-B single-instance 5M high-count persistence (12b4 vs 16b4 on M10)"
  for enc in 12b4 16b4; do
    run_cmd "${BENCH_SH}" "${PLAN_STATS}" \
      --exp="C2B2_highcount_a1.2_${enc}" \
      --cases=M10 \
      --commands=5000000 --warmup=500000 \
      --universe=100000 --alpha=1.2 \
      --k=100 --item-len=64 --workload=write-heavy \
      --budget=65536 --cc-encoding="${enc}" --cc-maxloop=0 \
      --instances=1 --threads=1 --full-compact=1 \
      --rocksdb --no-wal-archive --fresh -y
  done
fi

if [[ "${DO_PLOT}" -eq 1 ]]; then
  if [[ -f "${SCRIPT_DIR}/plot_c2b2_rocksdb_html.py" ]]; then
    run_cmd python3 "${SCRIPT_DIR}/plot_c2b2_rocksdb_html.py" --data-dir "${DATA_DIR}"
  fi
  if [[ -f "${SCRIPT_DIR}/plot_e2b_highcount_html.py" ]] && should_run 4; then
    run_cmd python3 "${SCRIPT_DIR}/plot_e2b_highcount_html.py" --data-dir "${DATA_DIR}"
  fi
fi

echo "[C2B2] Done. Outputs under: ${DATA_DIR}"
