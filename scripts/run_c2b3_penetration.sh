#!/usr/bin/env bash
# Track B3 (C2B3): Multi-instance concurrent cache-penetration benchmark runner
#
# Basis:
#   - C2B2 analysis (pruned M3/M11; retained M1,M10,M4,H1,H3,H10)
#   - C2B2 1024B page report (HK 1024B write amp too high; test 1024B on CC only)
#   - Production title parameters: item-len = 64 B (median) / 128 B (long), commands = 5,000,000
#
# Usage:
#   ./scripts/run_c2b3_penetration.sh [options]
#
# Options:
#   --only=1,2,3       Run only specified groups (1..6, default 1,2,3,4,5,6; 6 is E2-A 16b4 check)
#   --cc-encoding=<M>  CC encoding for group 6 (E2-A, default 16b4)
#   --commands=<N>     Benchmark commands (default 5000000)
#   --warmup=<N>       Warmup commands (default 500000)
#   --instances=<N>    Number of TopK instances (default 2000)
#   --threads=<N>      Concurrent worker threads (default 8)
#   --dry-run          Print commands without executing
#   -h, --help         Show help

set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
MVP_DIR="$(cd "${SCRIPT_DIR}/../.." && pwd)"
BENCH_SH="${SCRIPT_DIR}/topk_bench_en.sh"
STATS_ENV="${MVP_DIR}/run_plan_stats.env"
PARSE_LOG_PY="${SCRIPT_DIR}/parse_rocksdb_log_en.py"
PLOT_B3_PY="${SCRIPT_DIR}/plot_c2b3_penetration_html.py"
DATA_DIR="${MVP_DIR}/current-data"

ONLY="1,2,3,4,5,6"
E2A_ENCODING="16b4"
COMMANDS=5000000
WARMUP=500000
UNIVERSE=100000
ALPHA=1.0
TOPK_K=100
BUDGET=65536
INSTANCES=2000
THREADS=8
BLOCK_CACHE_MB=64
WRITE_BUFFER_MB=16
DRY_RUN=0

usage() {
  sed -n '2,19p' "$0" | sed 's/^# \{0,1\}//'
}

while [[ $# -gt 0 ]]; do
  case "$1" in
    --only=*)        ONLY="${1#*=}"; shift ;;
    --cc-encoding=*) E2A_ENCODING="${1#*=}"; shift ;;
    --commands=*)    COMMANDS="${1#*=}"; shift ;;
    --warmup=*)    WARMUP="${1#*=}"; shift ;;
    --instances=*) INSTANCES="${1#*=}"; shift ;;
    --threads=*)   THREADS="${1#*=}"; shift ;;
    --dry-run)     DRY_RUN=1; shift ;;
    -h|--help)     usage; exit 0 ;;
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
  echo "[C2B3] ${title}"
  echo "========================================================================"
  if [[ "${DRY_RUN}" -eq 1 ]]; then
    printf '  %q \\\n' "$@"
    echo "  # (dry-run)"
  else
    "$@"
  fi
}

COMMON_ARGS=(
  --commands="${COMMANDS}"
  --warmup="${WARMUP}"
  --universe="${UNIVERSE}"
  --alpha="${ALPHA}"
  --k="${TOPK_K}"
  --budget="${BUDGET}"
  --instances="${INSTANCES}"
  --threads="${THREADS}"
  --block-cache-mb="${BLOCK_CACHE_MB}"
  --write-buffer-mb="${WRITE_BUFFER_MB}"
  --no-wal-archive
  --no-drop-caches
  --fresh
  --no-smoke
  -y
)

# Group 1: median title primary point (64 B, write-heavy), 6 retained layouts from B2
if should_run 1; then
  run_group "Group 1/6: Median title (64B, write-heavy, M1/M10/M4/H1/H3/H10)" \
    "${BENCH_SH}" "${STATS_ENV}" \
    --exp=C2B3_title64_wh \
    --cases=M1,M10,M4,H1,H3,H10 \
    --item-len=64 \
    --workload=write-heavy \
    --cc-encoding=12b4 \
    --cc-maxloop=0 \
    "${COMMON_ARGS[@]}"
fi

# Group 2: CC 1024 B page size cache-penetration check
if should_run 2; then
  run_group "Group 2/6: CC 1024B page size (64B, write-heavy, M1/M10)" \
    "${BENCH_SH}" "${STATS_ENV}" \
    --exp=C2B3_title64_wh_p1024 \
    --cases=M1,M10 \
    --page-size=1024 \
    --item-len=64 \
    --workload=write-heavy \
    --cc-encoding=12b4 \
    --cc-maxloop=0 \
    "${COMMON_ARGS[@]}"
fi

# Group 3: CC encoding latency check (16b-narrow ml=1 vs M10 12b4 ml=0)
if should_run 3; then
  run_group "Group 3/6: CC encoding latency (64B, write-heavy, M10 16b-narrow ml=1)" \
    "${BENCH_SH}" "${STATS_ENV}" \
    --exp=C2B3_title64_wh_enc16bn_ml1 \
    --cases=M10 \
    --item-len=64 \
    --workload=write-heavy \
    --cc-encoding=16b-narrow \
    --cc-maxloop=1 \
    "${COMMON_ARGS[@]}"
fi

# Group 4: long title upper bound (128 B, write-heavy)
if should_run 4; then
  run_group "Group 4/6: Long title (128B, write-heavy, M1/M10/H1/H3/H10)" \
    "${BENCH_SH}" "${STATS_ENV}" \
    --exp=C2B3_title128_wh \
    --cases=M1,M10,H1,H3,H10 \
    --item-len=128 \
    --workload=write-heavy \
    --cc-encoding=12b4 \
    --cc-maxloop=0 \
    "${COMMON_ARGS[@]}"
fi

# Group 5: read-heavy cache penetration (64 B, read-heavy)
if should_run 5; then
  run_group "Group 5/6: Read-heavy penetration (64B, read-heavy, M1/M10/H1/H3/H10)" \
    "${BENCH_SH}" "${STATS_ENV}" \
    --exp=C2B3_title64_rh \
    --cases=M1,M10,H1,H3,H10 \
    --item-len=64 \
    --workload=read-heavy \
    --cc-encoding=12b4 \
    --cc-maxloop=0 \
    "${COMMON_ARGS[@]}"
fi

# Group 6: E2-A winning encoding check (M10, 16b4, ml=0 vs 12b4 ml=0)
if should_run 6; then
  run_group "Group 6/6: E2-A encoding penetration (64B, write-heavy, M10 ${E2A_ENCODING} ml=0)" \
    "${BENCH_SH}" "${STATS_ENV}" \
    --exp="C2B3_title64_wh_enc_${E2A_ENCODING}_ml0" \
    --cases=M10 \
    --item-len=64 \
    --workload=write-heavy \
    --cc-encoding="${E2A_ENCODING}" \
    --cc-maxloop=0 \
    "${COMMON_ARGS[@]}"
fi

echo
echo "========================================================================"
echo "[C2B3] Aggregating RocksDB LOG stats and generating HTML report"
echo "========================================================================"
if [[ "${DRY_RUN}" -eq 1 ]]; then
  echo "  python3 ${PARSE_LOG_PY} ${DATA_DIR}/*_C2B3_* --csv ${DATA_DIR}/C2B3_rocksdb_log_stats.csv"
  echo "  python3 ${PLOT_B3_PY} --data-dir ${DATA_DIR}"
else
  shopt -s nullglob
  c2b3_dirs=("${DATA_DIR}"/*_C2B3_*)
  shopt -u nullglob
  if [[ ${#c2b3_dirs[@]} -gt 0 ]]; then
    python3 "${PARSE_LOG_PY}" "${c2b3_dirs[@]}" --csv "${DATA_DIR}/C2B3_rocksdb_log_stats.csv" || true
    python3 "${PLOT_B3_PY}" --data-dir "${DATA_DIR}"
  else
    echo "No *_C2B3_* result directories found under ${DATA_DIR}; skipping aggregation." >&2
  fi
fi
