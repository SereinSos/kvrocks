#!/usr/bin/env bash
# Step 4 (C4): Multi-seed stability and 10M-command stress confirmation runner
#
# Goal:
#   Validate recommended M10 (Bucket-Page{512} + Heap-Fixed) against
#   baselines M1 (CC Heap-Blob) and H10 (HK best):
#   Group 1: Multi-seed stability (default seeds=42,101,202, commands=5,000,000, item-len=64)
#   Group 2: 10M-command stress confirmation (commands=10,000,000, warmup=1,000,000, item-len=64)
#
# Usage:
#   ./scripts/run_c4_confirm.sh [options]
#
# Options:
#   --only=1,2            Run only specified groups (1=multi-seed, 2=10M stress, default 1,2)
#   --seeds=42,101,202    Comma-separated seeds for Group 1 (pass --seeds=101,202 to reuse B3 seed=42)
#   --seed-cmds=<N>       Group 1 commands (default 5000000)
#   --seed-warmup=<N>     Group 1 warmup (default 500000)
#   --cases=M10,M1,H10    Cases to confirm (default M10,M1,H10)
#   --item-len=<B>        Item length in bytes (default 64)
#   --dry-run             Print commands without executing
#   -h, --help            Show help

set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
MVP_DIR="$(cd "${SCRIPT_DIR}/../.." && pwd)"
BENCH_SH="${SCRIPT_DIR}/topk_bench_en.sh"
STATS_ENV="${MVP_DIR}/run_plan_stats.env"
PARSE_LOG_PY="${SCRIPT_DIR}/parse_rocksdb_log_en.py"
PLOT_C4_PY="${SCRIPT_DIR}/plot_c4_confirm_html.py"
DATA_DIR="${MVP_DIR}/current-data"

ONLY="1,2"
SEEDS="42,101,202"
SEED_CMDS=5000000
SEED_WARMUP=500000
CASES="M10,M1,H10"
ITEM_LEN=64
DRY_RUN=0

usage() {
  sed -n '2,21p' "$0" | sed 's/^# \{0,1\}//'
}

while [[ $# -gt 0 ]]; do
  case "$1" in
    --only=*)        ONLY="${1#*=}"; shift ;;
    --seeds=*)       SEEDS="${1#*=}"; shift ;;
    --seed-cmds=*)   SEED_CMDS="${1#*=}"; shift ;;
    --seed-warmup=*) SEED_WARMUP="${1#*=}"; shift ;;
    --cases=*)       CASES="${1#*=}"; shift ;;
    --item-len=*)    ITEM_LEN="${1#*=}"; shift ;;
    --dry-run)       DRY_RUN=1; shift ;;
    -h|--help)       usage; exit 0 ;;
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

run_group() {
  local title="$1"
  shift
  echo
  echo "========================================================================"
  echo "[C4] ${title}"
  echo "========================================================================"
  if [[ "${DRY_RUN}" -eq 1 ]]; then
    printf '  %q \\\n' "$@"
    echo "  # (dry-run)"
  else
    "$@"
  fi
}

BASE_ARGS=(
  --cases="${CASES}"
  --universe=100000
  --alpha=1.0
  --k=100
  --item-len="${ITEM_LEN}"
  --workload=write-heavy
  --budget=65536
  --cc-encoding=12b4
  --cc-maxloop=0
  --instances=2000
  --threads=8
  --block-cache-mb=64
  --write-buffer-mb=16
  --no-wal-archive
  --no-drop-caches
  --fresh
  --no-smoke
  -y
)

# Group 1: Multi-seed cache-penetration stability
if should_run 1; then
  IFS=',' read -ra SEED_ARR <<< "${SEEDS}"
  for sd in "${SEED_ARR[@]}"; do
    run_group "Group 1 (Multi-seed): seed=${sd}, commands=${SEED_CMDS}, item-len=${ITEM_LEN}B, cases=${CASES}" \
      "${BENCH_SH}" "${STATS_ENV}" \
      --exp="C4_seed${sd}_title${ITEM_LEN}_wh" \
      --commands="${SEED_CMDS}" \
      --warmup="${SEED_WARMUP}" \
      --seed="${sd}" \
      "${BASE_ARGS[@]}"
  done
fi

# Group 2: 10M-command stress confirmation
if should_run 2; then
  run_group "Group 2 (10M stress): commands=10000000, warmup=1000000, seed=42, item-len=${ITEM_LEN}B, cases=${CASES}" \
    "${BENCH_SH}" "${STATS_ENV}" \
    --exp="C4_10M_title${ITEM_LEN}_wh" \
    --commands=10000000 \
    --warmup=1000000 \
    --seed=42 \
    "${BASE_ARGS[@]}"
fi

echo
echo "========================================================================"
echo "[C4] Aggregating RocksDB LOG stats and generating confirmation report"
echo "========================================================================"
if [[ "${DRY_RUN}" -eq 1 ]]; then
  echo "  python3 ${PARSE_LOG_PY} ${DATA_DIR}/*_C4_* --csv ${DATA_DIR}/C4_rocksdb_log_stats.csv"
  echo "  python3 ${PLOT_C4_PY} --data-dir ${DATA_DIR}"
else
  shopt -s nullglob
  c4_dirs=("${DATA_DIR}"/*_C4_*)
  shopt -u nullglob
  if [[ ${#c4_dirs[@]} -gt 0 ]]; then
    python3 "${PARSE_LOG_PY}" "${c4_dirs[@]}" --csv "${DATA_DIR}/C4_rocksdb_log_stats.csv" || true
    python3 "${PLOT_C4_PY}" --data-dir "${DATA_DIR}"
  else
    echo "No *_C4_* result directories found under ${DATA_DIR}; skipping aggregation." >&2
  fi
fi
