#!/usr/bin/env bash
# 第 4 步（C4）多种子稳定性与 10M 压轴高保真确认一键执行脚本
#
# 目标：
#   对最终推荐方案 M10（CC 12b4, ml=0 + Bucket-Page{512} + Heap-Fixed）与
#   核心基线 M1（CC Heap-Blob）、H10（HK 最优代表）执行：
#   组 1：多种子穿盘稳定性复核（默认 seeds=42,101,202，commands=5,000,000，item-len=64）
#   组 2：10M 压轴穿盘对照（commands=10,000,000，warmup=1,000,000，item-len=64）
#
# 用法：
#   ./scripts/ch/run_c4_confirm.sh [选项]
#
# 选项：
#   --only=1,2            只运行指定分组（1=多种子复核，2=10M 压轴，默认 1,2）
#   --seeds=42,101,202    组 1 随机种子列表（逗号分隔；如已跑 B3 seed=42 可传 --seeds=101,202）
#   --seed-cmds=<N>       组 1 命令数（默认 5000000）
#   --seed-warmup=<N>     组 1 预热数（默认 500000）
#   --cases=M10,M1,H10    待确认方案列表（默认 M10,M1,H10）
#   --item-len=<B>        标题长度（默认 64）
#   --dry-run             只打印将执行的命令，不实际运行
#   -h, --help            显示帮助

set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
MVP_DIR="$(cd "${SCRIPT_DIR}/../.." && pwd)"
BENCH_SH="${SCRIPT_DIR}/topk_bench.sh"
STATS_ENV="${MVP_DIR}/run_plan_stats.env"
PARSE_LOG_PY="${SCRIPT_DIR}/parse_rocksdb_log.py"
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
      echo "未知参数: $1" >&2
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

# 组 1：多种子穿盘稳定性复核
if should_run 1; then
  IFS=',' read -ra SEED_ARR <<< "${SEEDS}"
  for sd in "${SEED_ARR[@]}"; do
    run_group "组 1（多种子复核）：seed=${sd}, commands=${SEED_CMDS}, item-len=${ITEM_LEN}B, cases=${CASES}" \
      "${BENCH_SH}" "${STATS_ENV}" \
      --exp="C4_seed${sd}_title${ITEM_LEN}_wh" \
      --commands="${SEED_CMDS}" \
      --warmup="${SEED_WARMUP}" \
      --seed="${sd}" \
      "${BASE_ARGS[@]}"
  done
fi

# 组 2：10M 压轴穿盘对照
if should_run 2; then
  run_group "组 2（10M 压轴对照）：commands=10000000, warmup=1000000, seed=42, item-len=${ITEM_LEN}B, cases=${CASES}" \
    "${BENCH_SH}" "${STATS_ENV}" \
    --exp="C4_10M_title${ITEM_LEN}_wh" \
    --commands=10000000 \
    --warmup=1000000 \
    --seed=42 \
    "${BASE_ARGS[@]}"
fi

echo
echo "========================================================================"
echo "[C4] 汇总 RocksDB LOG 统计与生成确认报告"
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
    echo "未在 ${DATA_DIR} 找到 *_C4_* 结果目录，跳过汇总。" >&2
  fi
fi
