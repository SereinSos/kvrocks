#!/usr/bin/env bash
# 轨道 B4（C2B4）Page 规格与稀疏写入一键执行脚本
#
# 包含两组实验：
#   组 1：稀疏单 Key 梯度扫描（内存桩，commands = universe ∈ {10, 50, 200, 1000} × page-size ∈ {512, 1024, 2048}）
#   组 2：稀疏多 Key 落盘实测（RocksDB，instances = 2000，commands = 100000，warmup = 0，item-len = 64，full-compact = 1）
#
# 用法：
#   ./scripts/ch/run_c2b4_sparse.sh [选项]
#
# 选项：
#   --only=1,2      只运行指定分组（1=内存桩梯度，2=RocksDB 稀疏多 Key，默认 1,2）
#   --dry-run       只打印将执行的命令，不实际运行
#   -h, --help      显示帮助

set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
MVP_DIR="$(cd "${SCRIPT_DIR}/../.." && pwd)"
MEM_BIN="${MVP_DIR}/build/topk_sim_bench"
BENCH_SH="${SCRIPT_DIR}/topk_bench.sh"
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

run_cmd() {
  if [[ "${DRY_RUN}" -eq 1 ]]; then
    printf '  %q \\\n' "$@"
    echo "  # (dry-run)"
  else
    "$@"
  fi
}

# 组 1：稀疏单 Key 梯度扫描（内存桩）
if should_run 1; then
  echo
  echo "========================================================================"
  echo "[C2B4] 组 1/2：稀疏单 Key 梯度扫描（内存桩，n=10/50/200/1000 × ps=512/1024/2048）"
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

# 组 2：稀疏多 Key 落盘实测（RocksDB）
if should_run 2; then
  echo
  echo "========================================================================"
  echo "[C2B4] 组 2/2：稀疏多 Key 落盘实测（RocksDB，instances=2000，commands=100000，ps=512/1024/2048）"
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
echo "[C2B4] 生成离线 HTML 报告"
echo "========================================================================"
run_cmd python3 "${PLOT_B4_PY}" --data-dir "${DATA_DIR}"
