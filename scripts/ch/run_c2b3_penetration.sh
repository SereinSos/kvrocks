#!/usr/bin/env bash
# 轨道 B3（C2B3）多实例并发穿盘一键执行脚本
#
# 依据：
#   - current-data/C2B2_analysis.md（淘汰 M3/M11，留存 M1,M10,M4,H1,H3,H10）
#   - current-data/C2B2_p1024_report.md（HK 1024B 写放大过高，仅 CC 侧补测 1024B）
#   - 真实标题场景参数：item-len = 64 B（中位）/ 128 B（长标题上界），commands = 5,000,000
#
# 用法：
#   ./scripts/ch/run_c2b3_penetration.sh [选项]
#
# 选项：
#   --only=1,2,3       只运行指定分组（1..6，默认 1,2,3,4,5,6；6 为 E2-A 16b4 穿盘对照）
#   --cc-encoding=<M>  组 6（E2-A）使用的 CC 编码（默认 16b4）
#   --commands=<N>     压测主命令数（默认 5000000）
#   --warmup=<N>       预热命令数（默认 500000）
#   --instances=<N>    多实例 Key 数（默认 2000）
#   --threads=<N>      并发线程数（默认 8）
#   --dry-run          只打印将执行的命令，不实际运行
#   -h, --help         显示帮助

set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
MVP_DIR="$(cd "${SCRIPT_DIR}/../.." && pwd)"
BENCH_SH="${SCRIPT_DIR}/topk_bench.sh"
STATS_ENV="${MVP_DIR}/run_plan_stats.env"
PARSE_LOG_PY="${SCRIPT_DIR}/parse_rocksdb_log.py"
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

# 组 1：中位标题主点（64 B, write-heavy），跑 B2 留存的 6 组主力布局
if should_run 1; then
  run_group "组 1/5：中位标题主点 (64B, write-heavy, M1/M10/M4/H1/H3/H10)" \
    "${BENCH_SH}" "${STATS_ENV}" \
    --exp=C2B3_title64_wh \
    --cases=M1,M10,M4,H1,H3,H10 \
    --item-len=64 \
    --workload=write-heavy \
    --cc-encoding=12b4 \
    --cc-maxloop=0 \
    "${COMMON_ARGS[@]}"
fi

# 组 2：CC 1024 B 页规格穿盘对照（验证页数减半 128->64 对多实例缓存命中率的影响）
if should_run 2; then
  run_group "组 2/5：CC 1024B 页规格穿盘对照 (64B, write-heavy, M1/M10)" \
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

# 组 3：CC 编码穿盘延迟对照（16b-narrow ml=1 vs 组 1 的 M10 12b4 ml=0）
if should_run 3; then
  run_group "组 3/5：CC 编码穿盘延迟对照 (64B, write-heavy, M10 16b-narrow ml=1)" \
    "${BENCH_SH}" "${STATS_ENV}" \
    --exp=C2B3_title64_wh_enc16bn_ml1 \
    --cases=M10 \
    --item-len=64 \
    --workload=write-heavy \
    --cc-encoding=16b-narrow \
    --cc-maxloop=1 \
    "${COMMON_ARGS[@]}"
fi

# 组 4：长标题上界点（128 B, write-heavy），验证长标题穿盘时 M10 与 H3 的写放大降幅
if should_run 4; then
  run_group "组 4/5：长标题上界点 (128B, write-heavy, M1/M10/H1/H3/H10)" \
    "${BENCH_SH}" "${STATS_ENV}" \
    --exp=C2B3_title128_wh \
    --cases=M1,M10,H1,H3,H10 \
    --item-len=128 \
    --workload=write-heavy \
    --cc-encoding=12b4 \
    --cc-maxloop=0 \
    "${COMMON_ARGS[@]}"
fi

# 组 5：读多穿盘对照（64 B, read-heavy），核验 M10/H3 的 LIST 尾延迟
if should_run 5; then
  run_group "组 5/6：读多穿盘对照 (64B, read-heavy, M1/M10/H1/H3/H10)" \
    "${BENCH_SH}" "${STATS_ENV}" \
    --exp=C2B3_title64_rh \
    --cases=M1,M10,H1,H3,H10 \
    --item-len=64 \
    --workload=read-heavy \
    --cc-encoding=12b4 \
    --cc-maxloop=0 \
    "${COMMON_ARGS[@]}"
fi

# 组 6：E2-A 胜出编码穿盘主点对照（M10, 16b4, ml=0 vs 组 1 的 M10 12b4 ml=0）
if should_run 6; then
  run_group "组 6/6：E2-A 穿盘主点对照 (64B, write-heavy, M10 ${E2A_ENCODING} ml=0)" \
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
echo "[C2B3] 汇总 RocksDB LOG 统计与生成 HTML 报告"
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
    echo "未在 ${DATA_DIR} 找到 *_C2B3_* 结果目录，跳过汇总。" >&2
  fi
fi
