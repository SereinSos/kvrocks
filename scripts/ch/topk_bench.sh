#!/usr/bin/env bash
# TopK 模拟器 All-in-One 实测脚本（配型管理 + 分段运行 + 自动绘图）
# 内部依赖同目录 plot_bench_csv.py 渲染离线交互式 HTML 报告。

set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
MVP_DIR="${SCRIPT_DIR}"
while [[ "${MVP_DIR}" != "/" && ! -f "${MVP_DIR}/bench_main.cc" ]]; do
  MVP_DIR="$(dirname "${MVP_DIR}")"
done
if [[ ! -f "${MVP_DIR}/bench_main.cc" ]]; then
  MVP_DIR="$(cd "${SCRIPT_DIR}/../.." && pwd)"
fi
ROOT_DIR="$(cd "${MVP_DIR}/../.." && pwd)"
PY_PLOT="${SCRIPT_DIR}/plot_bench_csv.py"

ROCKSDB_BIN="${ROOT_DIR}/kvrocks-cuckoo-pr3567/build/topk_sim_bench"
MEM_BIN="${MVP_DIR}/build/topk_sim_bench"
DEFAULT_PLAN="${MVP_DIR}/run_plan_full.env"
DEFAULT_NON_BLOB_CASES="M1,M2,M3,M4,M5,M6,H1,H2,H3,H4,H5,H6"
DEFAULT_SKIP_CASES="M7,M8,M9,M10,M11,M12,M13,H7,H8,H9,H10,H11,H12,H13"

TMP_CONF=""
cleanup() {
  if [[ -n "${TMP_CONF}" && -f "${TMP_CONF}" ]]; then
    rm -f "${TMP_CONF}"
  fi
}
trap cleanup EXIT

usage() {
  cat <<EOF
用法:
  $(basename "$0") [PLAN_FILE] [选项]
  $(basename "$0") plot [CSV文件或目录 ...] [-o HTML路径] [-t 标题]

实验选项:
  --cases=<C1,C2,...>    正向指定待跑方案（如 M1,H1；优先于 --skip）
  --skip=<C1,C2,...>     反向跳过指定方案（默认跳过 ${DEFAULT_SKIP_CASES}）
  --commands=<N>         覆盖主命令总数 TOTAL_COMMANDS
  --warmup=<N>           覆盖预热命令数 WARMUP_COMMANDS
  --universe=<N>         覆盖不同元素总数 UNIVERSE_SIZE
  --alpha=<D>            覆盖 Zipf 偏斜参数 ZIPF_ALPHA
  --item-len=<BYTES>     覆盖生成元素定长字节数 ITEM_LEN（默认 13）
  --workload=<MODE>      覆盖读写比例 WORKLOAD（write-heavy=90/5/4/1 | read-heavy=10/40/40/10）
  --budget=<BYTES>       覆盖计数数组内存预算 MEMORY_BUDGET
  --k=<N>                覆盖榜单长度 TOPK_K
  --seed=<N>             覆盖随机种子 SEED
  --cc-encoding=<MODE>   CC 桶编码：8b | 16b | 16b-narrow | 12b4 | 16b4 | 16b4-24
  --cc-maxloop=<N>       CC 踢出最大循环次数 maxloop（默认 0）
  --instances=<N>        单台 Kvrocks 上的 TopK Key 数量（默认 1；多 Key 穿盘推荐 2000）
  --threads=<N>          并发工作线程数（旁路，默认 1；模拟 Kvrocks workers 8 推荐 8）
  --page-size=<BYTES>    覆盖 Bucket-Page 单页字节数 PAGE_SIZE（默认 0 不覆写；16..16384 且为 16 的倍数）
  --full-compact=<0|1>   压测结束后是否执行全量 CompactRange 采集空间放大下界 FULL_COMPACT（默认 0）
  --block-cache-mb=<MB>  覆盖 rocksdb.block_cache_size（MiB，留空沿用 kvrocks.conf；多 Key 推荐 64）
  --write-buffer-mb=<MB> 覆盖 rocksdb.write_buffer_size（MiB，留空沿用 kvrocks.conf；多实例推荐 16）
  --rocksdb / --mem      强制使用嵌入式 RocksDB 版或内存版二进制

运行控制:
  --exp=<ID>             实验编号（如 S1-1、S2-2a），仅限字母、数字、点、下划线、连字符；
                         指定后结果目录为 current-data/<时间戳>_<ID>_<参数标签>/，不指定时为 current-data/<时间戳>_run_staged_<参数标签>/
  --no-wal-archive       关闭主从历史 WAL 归档（默认，生成临时 conf）
  --keep-wal-archive     保留原 kvrocks.conf 的历史 WAL 归档
  --resume               断点续跑（已存在单组 CSV 则跳过）
  --fresh                覆盖重跑（清理本次标签对应的旧目录与 CSV）
  --plot / --no-plot     结束后是否自动生成 HTML 报告（默认开启）
  -y, --yes              非交互模式，按当前配置直接开跑
  -h, --help             显示此帮助信息

示例:
  $(basename "$0")
  $(basename "$0") --cases=M1,H1 --commands=1000000 --warmup=100000 --k=100 \\
    --cc-encoding=16b-narrow --cc-maxloop=1 --no-wal-archive --fresh -y
  $(basename "$0") plot
  $(basename "$0") plot topk-simulator/mvp/results_1M_100.csv -t "16Byte CC vs HK"
EOF
}

run_plot_subcommand() {
  if [[ ! -f "${PY_PLOT}" ]]; then
    echo "错误：未找到绘图模块 ${PY_PLOT}" >&2
    exit 1
  fi

  local inputs=()
  local output=""
  local title=""
  while [[ $# -gt 0 ]]; do
    case "$1" in
      -o|--output)
        [[ $# -lt 2 ]] && { echo "错误：$1 需要路径参数" >&2; exit 1; }
        output="$2"; shift 2 ;;
      --output=*) output="${1#*=}"; shift ;;
      -t|--title)
        [[ $# -lt 2 ]] && { echo "错误：$1 需要标题参数" >&2; exit 1; }
        title="$2"; shift 2 ;;
      --title=*) title="${1#*=}"; shift ;;
      -h|--help)
        cat <<EOF
用法: $(basename "$0") plot [CSV文件或目录 ...] [-o HTML路径] [-t 标题]
不传输入路径时，自动选取 ${MVP_DIR}/current-data/*/results_*.csv（或 ${MVP_DIR}/results_*.csv）中最新的一份。
EOF
        exit 0 ;;
      -*)
        echo "错误：plot 子命令未知选项 $1" >&2; exit 1 ;;
      *)
        inputs+=("$1"); shift ;;
    esac
  done

  if [[ "${#inputs[@]}" -eq 0 ]]; then
    local latest=""
    latest="$(ls -t "${MVP_DIR}"/current-data/*/results_*.csv 2>/dev/null | grep -vE '/results_[MH][0-9]+_' | head -n 1 || true)"
    [[ -z "${latest}" ]] && latest="$(ls -t "${MVP_DIR}"/results_*.csv 2>/dev/null | head -n 1 || true)"
    if [[ -z "${latest}" ]]; then
      echo "错误：未指定输入 CSV，且 current-data/ 与 ${MVP_DIR} 下未找到汇总 results_*.csv。" >&2
      exit 1
    fi
    inputs=("${latest}")
    echo "未指定输入，自动选择最新 CSV：${latest}"
  fi

  local first_base
  first_base="$(basename "${inputs[0]}" .csv)"
  local first_dir
  first_dir="$(dirname "${inputs[0]}")"
  [[ -z "${output}" ]] && output="${first_dir}/bench_report_${first_base}.html"
  [[ -z "${title}" ]] && title="TopK 模拟器实测报告（${first_base}）"

  python3 "${PY_PLOT}" --input "${inputs[@]}" --output "${output}" --title "${title}"
  exit 0
}

# 子命令分发：plot
if [[ "${1:-}" == "plot" ]]; then
  shift
  run_plot_subcommand "$@"
fi

# CLI 参数解析
PLAN_FILE="${DEFAULT_PLAN}"
NON_INTERACTIVE=0
CLI_CASES=""
CLI_SKIP=""
CLI_COMMANDS=""
CLI_WARMUP=""
CLI_UNIVERSE=""
CLI_ALPHA=""
CLI_ITEM_LEN=""
CLI_WORKLOAD=""
CLI_BUDGET=""
CLI_TOPK_K=""
CLI_SEED=""
CLI_CC_ENCODING=""
CLI_CC_MAXLOOP=""
CLI_INSTANCES=""
CLI_THREADS=""
CLI_PAGE_SIZE=""
CLI_FULL_COMPACT=""
CLI_BLOCK_CACHE_MB=""
CLI_WRITE_BUFFER_MB=""
CLI_EXP=""
CLI_USE_ROCKSDB=-1
CLI_KEEP_WAL=-1
CLI_RESUME=-1
CLI_PLOT=-1

while [[ $# -gt 0 ]]; do
  case "$1" in
    --cases=*) CLI_CASES="${1#*=}"; shift ;;
    --cases)   CLI_CASES="$2"; shift 2 ;;
    --skip=*)  CLI_SKIP="${1#*=}"; shift ;;
    --skip)    CLI_SKIP="$2"; shift 2 ;;
    --commands=*) CLI_COMMANDS="${1#*=}"; shift ;;
    --warmup=*)   CLI_WARMUP="${1#*=}"; shift ;;
    --universe=*) CLI_UNIVERSE="${1#*=}"; shift ;;
    --alpha=*)    CLI_ALPHA="${1#*=}"; shift ;;
    --item-len=*) CLI_ITEM_LEN="${1#*=}"; shift ;;
    --workload=*) CLI_WORKLOAD="${1#*=}"; shift ;;
    --budget=*)   CLI_BUDGET="${1#*=}"; shift ;;
    --k=*)        CLI_TOPK_K="${1#*=}"; shift ;;
    --seed=*)     CLI_SEED="${1#*=}"; shift ;;
    --cc-encoding=*) CLI_CC_ENCODING="${1#*=}"; shift ;;
    --cc-maxloop=*)  CLI_CC_MAXLOOP="${1#*=}"; shift ;;
    --instances=*)       CLI_INSTANCES="${1#*=}"; shift ;;
    --threads=*)         CLI_THREADS="${1#*=}"; shift ;;
    --page-size=*)       CLI_PAGE_SIZE="${1#*=}"; shift ;;
    --full-compact=*)    CLI_FULL_COMPACT="${1#*=}"; shift ;;
    --block-cache-mb=*)  CLI_BLOCK_CACHE_MB="${1#*=}"; shift ;;
    --write-buffer-mb=*) CLI_WRITE_BUFFER_MB="${1#*=}"; shift ;;
    --exp=*)             CLI_EXP="${1#*=}"; shift ;;
    --rocksdb)          CLI_USE_ROCKSDB=1; shift ;;
    --mem)              CLI_USE_ROCKSDB=0; shift ;;
    --keep-wal-archive) CLI_KEEP_WAL=1; shift ;;
    --no-wal-archive)   CLI_KEEP_WAL=0; shift ;;
    --resume)           CLI_RESUME=1; shift ;;
    --fresh)            CLI_RESUME=0; shift ;;
    --plot)             CLI_PLOT=1; shift ;;
    --no-plot)          CLI_PLOT=0; shift ;;
    # 向后兼容已移除选项的关闭开关
    --no-drop-caches|--no-smoke|--no-pause) shift ;;
    -y|--yes)           NON_INTERACTIVE=1; shift ;;
    -h|--help)          usage; exit 0 ;;
    -*)
      echo "错误：未知选项 $1" >&2
      usage >&2
      exit 1 ;;
    *)
      PLAN_FILE="$1"; shift ;;
  esac
done

if [[ -n "${CLI_EXP}" && ! "${CLI_EXP}" =~ ^[A-Za-z0-9._-]+$ ]]; then
  echo "错误：--exp 只能包含字母、数字、点、下划线和连字符：'${CLI_EXP}'" >&2
  exit 1
fi

ask_yn() {
  local prompt="$1"
  local default="$2" # Y or N
  local hint="[Y/n]"
  [[ "${default}" == "N" ]] && hint="[y/N]"
  local ans=""
  while true; do
    read -r -p "${prompt} ${hint}: " ans
    ans="${ans:-${default}}"
    case "${ans}" in
      [Yy]|[Yy][Ee][Ss]) return 0 ;;
      [Nn]|[Nn][Oo]) return 1 ;;
      *) echo "请输入 y 或 n。" ;;
    esac
  done
}

# 用法: ask_choice <标题> <当前值> <allow_other: 1|0> "<值>|<说明>" ...
# 菜单与提示走 stderr，选中值走 stdout；直接回车保持当前值。
ask_choice() {
  local title="$1"
  local current="$2"
  local allow_other="$3"
  shift 3

  local vals=()
  local labels=()
  local item v l
  for item in "$@"; do
    v="${item%%|*}"
    l="${item#*|}"
    vals+=("${v}")
    labels+=("${l}")
  done

  local letters=(A B C D E F G H I J)
  local n="${#vals[@]}"
  local cur_disp="${current:-默认(留空)}"
  local i mark

  echo >&2
  echo "${title} [当前: ${cur_disp}]" >&2
  for ((i = 0; i < n; i++)); do
    mark=""
    [[ "${vals[i]}" == "${current}" ]] && mark=" *"
    echo "  ${letters[i]}) ${labels[i]}${mark}" >&2
  done
  if [[ "${allow_other}" -eq 1 ]]; then
    echo "  O) Other（自定义输入）" >&2
  fi

  local ans="" up="" custom=""
  while true; do
    read -r -p "选择 [回车保持当前]: " ans
    if [[ -z "${ans}" ]]; then
      printf '%s' "${current}"
      return 0
    fi
    up="$(trim_upper "${ans}")"
    for ((i = 0; i < n; i++)); do
      if [[ "${up}" == "${letters[i]}" ]]; then
        printf '%s' "${vals[i]}"
        return 0
      fi
    done
    if [[ "${allow_other}" -eq 1 && ( "${up}" == "O" || "${up}" == "OTHER" ) ]]; then
      read -r -p "请输入自定义值 [回车保持当前 ${cur_disp}]: " custom
      if [[ -z "${custom}" ]]; then
        printf '%s' "${current}"
      else
        printf '%s' "${custom}"
      fi
      return 0
    fi
    echo "无效选择，请输入选项字母$([[ "${allow_other}" -eq 1 ]] && echo '或 O')，或直接回车保持当前值。" >&2
  done
}

trim_upper() {
  local s="$1"
  s="${s#"${s%%[![:space:]]*}"}"
  s="${s%"${s##*[![:space:]]}"}"
  printf '%s' "${s}" | tr '[:lower:]' '[:upper:]'
}

format_scale_tag() {
  local n="$1"
  if [[ "${n}" =~ ^[0-9]+$ ]]; then
    if (( n >= 1000000 && n % 1000000 == 0 )); then
      printf '%dM' "$((n / 1000000))"
      return
    elif (( n >= 1000 && n % 1000 == 0 )); then
      printf '%dK' "$((n / 1000))"
      return
    fi
  fi
  printf '%s' "${n}"
}

validate_cc_encoding() {
  case "$1" in
    8b|16b|16b-narrow|12b4|16b4|16b4-24) return 0 ;;
    *)
      echo "错误：不支持的 CC 编码 '$1'（可选：8b | 16b | 16b-narrow | 12b4 | 16b4 | 16b4-24）" >&2
      exit 1 ;;
  esac
}

# 默认配置兜底值
ALL_CASES="M1,M2,M3,M4,M5,M6,M7,M8,M9,M10,M11,M12,M13,H1,H2,H3,H4,H5,H6,H7,H8,H9,H10,H11,H12,H13"
TOTAL_COMMANDS=1000000
UNIVERSE_SIZE=100000
ZIPF_ALPHA="1.0"
ITEM_LEN=13
WORKLOAD="write-heavy"
MEMORY_BUDGET=65536
TOPK_K=100
SEED=42
WARMUP_COMMANDS=100000
RUN_CALIBRATION=1
COLLECT_LATENCY=1
USE_ROCKSDB=1
KVROCKS_CONF="${ROOT_DIR}/kvrocks-cuckoo-pr3567/kvrocks.conf"
CC_ENCODING="16b"
CC_MAXLOOP=0
ENV_PAGE_SIZE="${PAGE_SIZE-}"
ENV_FULL_COMPACT="${FULL_COMPACT-}"

NUM_INSTANCES=1
NUM_THREADS=1
PAGE_SIZE=0
FULL_COMPACT=0
BLOCK_CACHE_MB=""
WRITE_BUFFER_MB=""
KEEP_WAL_ARCHIVE=0

PLAN_LOADED=0
if [[ -f "${PLAN_FILE}" ]]; then
  # shellcheck disable=SC1090
  source "${PLAN_FILE}"
  PLAN_LOADED=1
fi

# 应用 CLI 覆盖
[[ -n "${CLI_COMMANDS}" ]] && TOTAL_COMMANDS="${CLI_COMMANDS}"
[[ -n "${CLI_WARMUP}" ]] && WARMUP_COMMANDS="${CLI_WARMUP}"
[[ -n "${CLI_UNIVERSE}" ]] && UNIVERSE_SIZE="${CLI_UNIVERSE}"
[[ -n "${CLI_ALPHA}" ]] && ZIPF_ALPHA="${CLI_ALPHA}"
[[ -n "${CLI_ITEM_LEN}" ]] && ITEM_LEN="${CLI_ITEM_LEN}"
[[ -n "${CLI_WORKLOAD}" ]] && WORKLOAD="${CLI_WORKLOAD}"
[[ -n "${CLI_BUDGET}" ]] && MEMORY_BUDGET="${CLI_BUDGET}"
[[ -n "${CLI_TOPK_K}" ]] && TOPK_K="${CLI_TOPK_K}"
[[ -n "${CLI_SEED}" ]] && SEED="${CLI_SEED}"
[[ -n "${CLI_CC_ENCODING}" ]] && CC_ENCODING="${CLI_CC_ENCODING}"
[[ -n "${CLI_CC_MAXLOOP}" ]] && CC_MAXLOOP="${CLI_CC_MAXLOOP}"
[[ -n "${ENV_PAGE_SIZE}" ]] && PAGE_SIZE="${ENV_PAGE_SIZE}"
[[ -n "${ENV_FULL_COMPACT}" ]] && FULL_COMPACT="${ENV_FULL_COMPACT}"
[[ -n "${CLI_INSTANCES}" ]] && NUM_INSTANCES="${CLI_INSTANCES}"
[[ -n "${CLI_THREADS}" ]] && NUM_THREADS="${CLI_THREADS}"
[[ -n "${CLI_PAGE_SIZE}" ]] && PAGE_SIZE="${CLI_PAGE_SIZE}"
[[ -n "${CLI_FULL_COMPACT}" ]] && FULL_COMPACT="${CLI_FULL_COMPACT}"
[[ -n "${CLI_BLOCK_CACHE_MB}" ]] && BLOCK_CACHE_MB="${CLI_BLOCK_CACHE_MB}"
[[ -n "${CLI_WRITE_BUFFER_MB}" ]] && WRITE_BUFFER_MB="${CLI_WRITE_BUFFER_MB}"
[[ "${CLI_USE_ROCKSDB}" -ne -1 ]] && USE_ROCKSDB="${CLI_USE_ROCKSDB}"
[[ "${CLI_KEEP_WAL}" -ne -1 ]] && KEEP_WAL_ARCHIVE="${CLI_KEEP_WAL}"

# 计算当前待跑方案列表
compute_case_lists() {
  local raw_cases="$1"
  local raw_skip="$2"
  SKIP_ARR=()
  if [[ -n "${raw_skip}" ]]; then
    IFS=',' read -r -a _raw_skip <<< "${raw_skip}"
    for _it in "${_raw_skip[@]}"; do
      _norm="$(trim_upper "${_it}")"
      [[ -n "${_norm}" ]] && SKIP_ARR+=("${_norm}")
    done
  fi

  CASE_ARR=()
  SKIPPED_ARR=()
  IFS=',' read -r -a _raw_cases <<< "${raw_cases}"
  for _rc in "${_raw_cases[@]}"; do
    _c="$(trim_upper "${_rc}")"
    [[ -z "${_c}" ]] && continue
    local _is_skip=0
    for _sk in "${SKIP_ARR[@]+"${SKIP_ARR[@]}"}"; do
      if [[ "${_sk}" == "${_c}" ]]; then
        _is_skip=1
        break
      fi
    done
    if [[ "${_is_skip}" -eq 1 ]]; then
      SKIPPED_ARR+=("${_c}")
    else
      CASE_ARR+=("${_c}")
    fi
  done
}

if [[ -n "${CLI_CASES}" ]]; then
  SELECTED_RAW_CASES="${CLI_CASES}"
  ACTIVE_SKIP=""
elif [[ -n "${CLI_SKIP}" ]]; then
  SELECTED_RAW_CASES="${ALL_CASES}"
  ACTIVE_SKIP="${CLI_SKIP}"
else
  SELECTED_RAW_CASES="${ALL_CASES}"
  ACTIVE_SKIP="${DEFAULT_SKIP_CASES}"
fi

compute_case_lists "${SELECTED_RAW_CASES}" "${ACTIVE_SKIP}"

save_plan_file() {
  cat > "${PLAN_FILE}" <<EOF
# Generated by topk_bench.sh
RUN_CALIBRATION=${RUN_CALIBRATION}
ALL_CASES="${ALL_CASES}"
TOTAL_COMMANDS=${TOTAL_COMMANDS}
UNIVERSE_SIZE=${UNIVERSE_SIZE}
ZIPF_ALPHA=${ZIPF_ALPHA}
ITEM_LEN=${ITEM_LEN}
WORKLOAD=${WORKLOAD}
MEMORY_BUDGET=${MEMORY_BUDGET}
TOPK_K=${TOPK_K}
SEED=${SEED}
WARMUP_COMMANDS=${WARMUP_COMMANDS}
COLLECT_LATENCY=${COLLECT_LATENCY}
CC_ENCODING="${CC_ENCODING}"
CC_MAXLOOP=${CC_MAXLOOP}
NUM_INSTANCES=${NUM_INSTANCES}
NUM_THREADS=${NUM_THREADS}
PAGE_SIZE=${PAGE_SIZE}
FULL_COMPACT=${FULL_COMPACT}
BLOCK_CACHE_MB="${BLOCK_CACHE_MB}"
WRITE_BUFFER_MB="${WRITE_BUFFER_MB}"
KEEP_WAL_ARCHIVE=${KEEP_WAL_ARCHIVE}
USE_ROCKSDB=${USE_ROCKSDB}
KVROCKS_CONF="${KVROCKS_CONF}"
EOF
  echo "已写回配型文件：${PLAN_FILE}"
}

echo "============================================================"
echo "  TopK 模拟器 All-in-One 实测脚本 (topk_bench.sh)"
echo "============================================================"
if [[ "${PLAN_LOADED}" -eq 1 ]]; then
  echo "已加载配型：${PLAN_FILE}"
else
  echo "未找到配型文件，使用内置默认配置（目标路径：${PLAN_FILE}）"
fi

MODE_LABEL="内存模拟版 (${MEM_BIN})"
[[ "${USE_ROCKSDB}" -eq 1 ]] && MODE_LABEL="RocksDB 嵌入式 (${ROCKSDB_BIN})"
WAL_LABEL="保留（使用原 kvrocks.conf）"
[[ "${KEEP_WAL_ARCHIVE}" -eq 0 ]] && WAL_LABEL="关闭（临时 conf: wal_ttl=0, wal_size=0）"
RUN_CASES_STR="$(IFS=','; echo "${CASE_ARR[*]-}")"
SKIPPED_CASES_STR="$(IFS=','; echo "${SKIPPED_ARR[*]-}")"
SCALE_TAG="$(format_scale_tag "${TOTAL_COMMANDS}")"

echo
echo "当前生效配置："
echo "  [模式]   ${MODE_LABEL}"
echo "  [方案]   待跑 ${#CASE_ARR[@]} 组：${RUN_CASES_STR:-无}${SKIPPED_CASES_STR:+（已跳过 ${SKIPPED_CASES_STR}）}"
echo "  [负载]   commands=${TOTAL_COMMANDS} (${SCALE_TAG}), warmup=${WARMUP_COMMANDS}, universe=${UNIVERSE_SIZE}, alpha=${ZIPF_ALPHA}, item_len=${ITEM_LEN}B, workload=${WORKLOAD}, k=${TOPK_K}"
echo "  [部署]   keys=${NUM_INSTANCES}（总工作集约 $((NUM_INSTANCES * MEMORY_BUDGET / 1024)) KiByte）, threads=${NUM_THREADS}, memory_budget=${MEMORY_BUDGET} Byte ($((MEMORY_BUDGET / 1024)) KiByte)"
echo "  [CC旁支] encoding=${CC_ENCODING}, maxloop=${CC_MAXLOOP}"
echo "  [页规格] PAGE_SIZE=${PAGE_SIZE}, FULL_COMPACT=${FULL_COMPACT}"
if [[ "${USE_ROCKSDB}" -eq 1 ]]; then
  echo "  [存储]   历史 WAL 归档=${WAL_LABEL}, block_cache=${BLOCK_CACHE_MB:-默认(4096)} MiB, write_buffer=${WRITE_BUFFER_MB:-默认(64)} MiB"
fi
echo

# 交互修改配置
if [[ "${NON_INTERACTIVE}" -eq 0 ]]; then
  if ask_yn "是否修改上述配置?" "N"; then
    echo
    echo "--- [1/3] 修改实验参数（输入选项字母，直接回车保持当前值，* 为当前项）---"

    USE_ROCKSDB="$(ask_choice "1. 运行模式" "${USE_ROCKSDB}" 0 \
      "1|RocksDB 嵌入式" \
      "0|内存模拟版")"

    cat <<'EOF'

  全部可选方案一览（CC: M1–M13 / HK: H1–H13，共 26 组）：
    M1  / H1  : Bucket-Page{512}  + Heap-Blob
    M2  / H2  : Bucket-Page{512}  + Heap-Slot + Scan
    M3  / H3  : Bucket-Page{512}  + Heap-Slot + Index
    M4  / H4  : Bucket-Page{2048} + Heap-Blob
    M5  / H5  : Bucket-Page{2048} + Heap-Slot + Scan
    M6  / H6  : Bucket-Page{2048} + Heap-Slot + Index
    M7  / H7  : Bucket-Blob       + Heap-Blob
    M8  / H8  : Bucket-Blob       + Heap-Slot + Scan
    M9  / H9  : Bucket-Blob       + Heap-Slot + Index
    M10 / H10 : Bucket-Page{512}  + Heap-Fixed (CC:tail=8B, HK:tail=4B)
    M11 / H11 : Bucket-Page{2048} + Heap-Fixed (CC:tail=8B, HK:tail=4B)
    M12 / H12 : Bucket-Page{1024} + Heap-Blob
    M13 / H13 : Bucket-Page{1024} + Heap-Fixed (CC:tail=8B, HK:tail=4B)
EOF

    _cases_in="$(ask_choice "2. 待跑方案 CASES" "${RUN_CASES_STR}" 1 \
      "M1,H1|M1,H1（主力对比，2 组）" \
      "M1,M2,M3,H1,H2,H3|M1–M3,H1–H3（512B 页全 Heap 布局，6 组）" \
      "${DEFAULT_NON_BLOB_CASES}|M1–M6,H1–H6（全部非 Blob 布局，12 组）" \
      "M1,M7|M1,M7（Bucket-Page vs Bucket-Blob，2 组）" \
      "M1,M2,M3,H1,H3|M1,M2,M3,H1,H3（读主导布局对照，5 组）" \
      "M1,M10,M11,H1,H10,H11|M1,M10,M11,H1,H10,H11（Heap-Fixed 对照，6 组）" \
      "M1,M12,M4,M10,M13,M11,H1,H12,H4,H10,H13,H11|M1/M12/M4 + M10/M13/M11 + HK（512B/1024B/2048B 三档页对照，12 组）")"
    if [[ "$(trim_upper "${_cases_in}")" == "ALL" ]]; then
      SELECTED_RAW_CASES="${DEFAULT_NON_BLOB_CASES}"
      ACTIVE_SKIP=""
    else
      SELECTED_RAW_CASES="${_cases_in}"
      ACTIVE_SKIP=""
    fi
    compute_case_lists "${SELECTED_RAW_CASES}" "${ACTIVE_SKIP}"

    TOTAL_COMMANDS="$(ask_choice "3. 主命令数 TOTAL_COMMANDS" "${TOTAL_COMMANDS}" 1 \
      "200000|200K（Blob 对照常用）" \
      "1000000|1M（标准主力）" \
      "10000000|10M（穿盘极限）")"

    WARMUP_COMMANDS="$(ask_choice "4. 预热命令数 WARMUP_COMMANDS" "${WARMUP_COMMANDS}" 1 \
      "20000|20K（配 200K）" \
      "100000|100K（标准）" \
      "200000|200K（read-heavy 推荐）" \
      "0|0（不预热）")"

    UNIVERSE_SIZE="$(ask_choice "5. 不同元素总数 UNIVERSE_SIZE" "${UNIVERSE_SIZE}" 1 \
      "10000|10K" \
      "100000|100K（默认）" \
      "1000000|1M")"

    ZIPF_ALPHA="$(ask_choice "6. Zipf 偏斜度 ZIPF_ALPHA" "${ZIPF_ALPHA}" 1 \
      "0.8|0.8（较分散热点）" \
      "1.0|1.0（典型热榜，默认）" \
      "1.2|1.2（极集中热点）" \
      "0.0|0.0（均匀分布）")"

    ITEM_LEN="$(ask_choice "7. 元素定长字节数 ITEM_LEN" "${ITEM_LEN}" 1 \
      "13|13 B（CAIDA 默认）" \
      "64|64 B（UUID / 设备号）" \
      "128|128 B（URL / 搜索词）")"

    WORKLOAD="$(ask_choice "8. 读写比例 WORKLOAD" "${WORKLOAD}" 0 \
      "write-heavy|write-heavy（写主导 90/5/4/1）" \
      "read-heavy|read-heavy（读主导 10/40/40/10）")"

    TOPK_K="$(ask_choice "9. 榜单长度 TOPK_K" "${TOPK_K}" 1 \
      "10|10（小榜单）" \
      "100|100（标准榜单）" \
      "500|500（中大榜单拐点）" \
      "1000|1000（大榜单拐点）")"

    MEMORY_BUDGET="$(ask_choice "10. 单实例内存预算 MEMORY_BUDGET" "${MEMORY_BUDGET}" 1 \
      "448|448 B（RedisBloom 默认）" \
      "512|512 B（极小等字节）" \
      "16384|16 KiB（轻量档）" \
      "65536|64 KiB（标准主力）" \
      "131072|128 KiB（高精档）")"

    NUM_INSTANCES="$(ask_choice "11. 单机 TopK Key 数 NUM_INSTANCES" "${NUM_INSTANCES}" 1 \
      "1|1（单实例）" \
      "2000|2000（多 Key 穿盘）")"

    NUM_THREADS="$(ask_choice "12. 并发工作线程数 NUM_THREADS" "${NUM_THREADS}" 1 \
      "1|1（单线程）" \
      "8|8（模拟 Kvrocks workers）" \
      "32|32 线程" \
      "64|64 线程")"

    CC_ENCODING="$(ask_choice "13. CC 桶编码 CC_ENCODING" "${CC_ENCODING}" 0 \
      "8b|8b（8B/4槽 8b-fp）" \
      "16b|16b（16B/3槽 16b-fp）" \
      "16b-narrow|16b-narrow（16B/3槽 窄首槽）" \
      "12b4|12b4（16B/4槽 12b-fp，主力）" \
      "16b4|16b4（16B/4槽 16b-fp，8/8/16/32）" \
      "16b4-24|16b4-24（16B/4槽 16b-fp，8/8/24/24）")"

    CC_MAXLOOP="$(ask_choice "14. CC 踢出循环上限 CC_MAXLOOP" "${CC_MAXLOOP}" 1 \
      "0|0（不循环踢出，默认）" \
      "1|1（对照）")"

    PAGE_SIZE="$(ask_choice "15. Bucket-Page 页规格覆写 PAGE_SIZE (Byte)" "${PAGE_SIZE}" 1 \
      "0|0（不覆写，沿用各方案默认页规格）" \
      "512|512 B" \
      "1024|1024 B" \
      "2048|2048 B" \
      "4096|4096 B")"

    FULL_COMPACT="$(ask_choice "16. 压测结束全量 CompactRange (FULL_COMPACT)" "${FULL_COMPACT}" 0 \
      "0|0（关闭，默认）" \
      "1|1（开启，采集空间放大下界）")"

    if [[ "${USE_ROCKSDB}" -eq 1 ]]; then
      BLOCK_CACHE_MB="$(ask_choice "17. RocksDB block_cache_size (MiB)" "${BLOCK_CACHE_MB}" 1 \
        "|沿用 kvrocks.conf 默认（4096 MiB）" \
        "64|64 MiB（2000 Key 穿盘推荐）")"

      WRITE_BUFFER_MB="$(ask_choice "18. RocksDB write_buffer_size (MiB)" "${WRITE_BUFFER_MB}" 1 \
        "|沿用 kvrocks.conf 默认（64 MiB）" \
        "16|16 MiB（多实例推荐）")"

      _wal_def="N"
      [[ "${KEEP_WAL_ARCHIVE}" -eq 1 ]] && _wal_def="Y"
      if ask_yn "保留主从历史 WAL 归档 (archive/*.log)?" "${_wal_def}"; then
        KEEP_WAL_ARCHIVE=1
      else
        KEEP_WAL_ARCHIVE=0
      fi
    fi

    if ask_yn "将以上修改写回 ${PLAN_FILE}?" "N"; then
      save_plan_file
    fi
  fi
fi

validate_cc_encoding "${CC_ENCODING}"

if [[ "${#CASE_ARR[@]}" -eq 0 ]]; then
  echo "错误：待跑方案为空，请检查 --cases / --skip 配置。" >&2
  exit 1
fi

BIN="${MEM_BIN}"
[[ "${USE_ROCKSDB}" -eq 1 ]] && BIN="${ROCKSDB_BIN}"
if [[ ! -x "${BIN}" ]]; then
  echo "错误：未找到可执行文件 ${BIN}" >&2
  exit 1
fi

# 准备 RocksDB 临时 conf（若关闭历史 WAL 归档）
EFFECTIVE_CONF=""
WAL_MODE_DESC="未启用 RocksDB（无 WAL）"
if [[ "${USE_ROCKSDB}" -eq 1 ]]; then
  if [[ -z "${KVROCKS_CONF:-}" || ! -f "${KVROCKS_CONF}" ]]; then
    echo "错误：RocksDB 模式下未找到 kvrocks.conf：${KVROCKS_CONF:-<空>}" >&2
    exit 1
  fi
  if [[ "${KEEP_WAL_ARCHIVE}" -eq 0 || -n "${BLOCK_CACHE_MB}" || -n "${WRITE_BUFFER_MB}" ]]; then
    TMP_CONF="$(mktemp "${TMPDIR:-/tmp}/kvrocks_override.XXXXXX.conf")"
    awk -v no_wal="$((1 - KEEP_WAL_ARCHIVE))" -v bc="${BLOCK_CACHE_MB}" -v wb="${WRITE_BUFFER_MB}" '
      no_wal == 1 && /^[[:space:]]*rocksdb\.wal_ttl_seconds[[:space:]]/   { print "rocksdb.wal_ttl_seconds 0"; seen_ttl=1; next }
      no_wal == 1 && /^[[:space:]]*rocksdb\.wal_size_limit_mb[[:space:]]/ { print "rocksdb.wal_size_limit_mb 0"; seen_size=1; next }
      bc != "" && /^[[:space:]]*rocksdb\.block_cache_size[[:space:]]/     { print "rocksdb.block_cache_size " bc; seen_bc=1; next }
      wb != "" && /^[[:space:]]*rocksdb\.write_buffer_size[[:space:]]/    { print "rocksdb.write_buffer_size " wb; seen_wb=1; next }
      { print }
      END {
        if (no_wal == 1 && !seen_ttl)  print "rocksdb.wal_ttl_seconds 0"
        if (no_wal == 1 && !seen_size) print "rocksdb.wal_size_limit_mb 0"
        if (bc != "" && !seen_bc)      print "rocksdb.block_cache_size " bc
        if (wb != "" && !seen_wb)      print "rocksdb.write_buffer_size " wb
      }
    ' "${KVROCKS_CONF}" > "${TMP_CONF}"
    EFFECTIVE_CONF="${TMP_CONF}"
    WAL_MODE_DESC="$([[ "${KEEP_WAL_ARCHIVE}" -eq 0 ]] && echo "关闭历史 WAL 归档" || echo "保留历史 WAL 归档")（临时 conf：block_cache=${BLOCK_CACHE_MB:-默认} MiB, write_buffer=${WRITE_BUFFER_MB:-默认} MiB）"
  else
    EFFECTIVE_CONF="${KVROCKS_CONF}"
    WAL_MODE_DESC="保留历史 WAL 归档（${KVROCKS_CONF}）"
  fi
fi

# 运行控制项
if [[ "${NON_INTERACTIVE}" -eq 1 ]]; then
  SKIP_EXISTING=$([[ "${CLI_RESUME}" -ne -1 ]] && echo "${CLI_RESUME}" || echo 0)
  DO_PLOT=$([[ "${CLI_PLOT}" -ne -1 ]] && echo "${CLI_PLOT}" || echo 1)
else
  echo
  echo "--- [2/3] 运行控制 ---"
  if [[ "${CLI_RESUME}" -ne -1 ]]; then
    SKIP_EXISTING="${CLI_RESUME}"
  elif ask_yn "若单组 CSV 已存在则跳过（断点续跑）?" "N"; then
    SKIP_EXISTING=1
  else
    SKIP_EXISTING=0
  fi

  if [[ "${CLI_PLOT}" -ne -1 ]]; then
    DO_PLOT="${CLI_PLOT}"
  else
    DO_PLOT=1
  fi
fi

CONF_ARGS=()
[[ -n "${EFFECTIVE_CONF}" ]] && CONF_ARGS=(--conf="${EFFECTIVE_CONF}")

# 构造运行标签（默认 16b+ml0 时为 <scale>_<k>；指定非默认旁支时自动追加后缀）
SCALE_TAG="$(format_scale_tag "${TOTAL_COMMANDS}")"
VARIANT_SUFFIX=""
if [[ "${CC_ENCODING}" != "16b" || -n "${CLI_CC_ENCODING}" ]]; then
  VARIANT_SUFFIX="${VARIANT_SUFFIX}_${CC_ENCODING}"
fi
if [[ "${CC_MAXLOOP}" != "0" || -n "${CLI_CC_MAXLOOP}" ]]; then
  VARIANT_SUFFIX="${VARIANT_SUFFIX}_ml${CC_MAXLOOP}"
fi
if [[ "${MEMORY_BUDGET}" != "65536" ]]; then
  if (( MEMORY_BUDGET >= 1024 && MEMORY_BUDGET % 1024 == 0 )); then
    VARIANT_SUFFIX="${VARIANT_SUFFIX}_b$((MEMORY_BUDGET / 1024))K"
  else
    VARIANT_SUFFIX="${VARIANT_SUFFIX}_b${MEMORY_BUDGET}B"
  fi
fi
if [[ "${ZIPF_ALPHA}" != "1.0" && "${ZIPF_ALPHA}" != "1" ]]; then
  VARIANT_SUFFIX="${VARIANT_SUFFIX}_a${ZIPF_ALPHA}"
fi
if [[ "${ITEM_LEN}" != "13" ]]; then
  VARIANT_SUFFIX="${VARIANT_SUFFIX}_len${ITEM_LEN}"
fi
if [[ "${WORKLOAD}" == "read-heavy" ]]; then
  VARIANT_SUFFIX="${VARIANT_SUFFIX}_rh"
fi
if [[ "${NUM_INSTANCES}" != "1" ]]; then
  VARIANT_SUFFIX="${VARIANT_SUFFIX}_i${NUM_INSTANCES}"
fi
if [[ "${NUM_THREADS}" != "1" ]]; then
  VARIANT_SUFFIX="${VARIANT_SUFFIX}_t${NUM_THREADS}"
fi
if [[ "${PAGE_SIZE}" != "0" ]]; then
  VARIANT_SUFFIX="${VARIANT_SUFFIX}_p${PAGE_SIZE}"
fi
if [[ -n "${BLOCK_CACHE_MB}" ]]; then
  VARIANT_SUFFIX="${VARIANT_SUFFIX}_bc${BLOCK_CACHE_MB}M"
fi

RUN_TAG="${SCALE_TAG}_${TOPK_K}${VARIANT_SUFFIX}"
RUN_TS="$(date +%Y%m%d_%H%M%S)"
STAGE_DIR="${MVP_DIR}/run_staged"
CURRENT_DATA_DIR="${MVP_DIR}/current-data"
if [[ -n "${CLI_EXP}" ]]; then
  RUN_TAG="${CLI_EXP}_${RUN_TAG}"
  FINAL_DIR="${CURRENT_DATA_DIR}/${RUN_TS}_${RUN_TAG}"
else
  FINAL_DIR="${CURRENT_DATA_DIR}/${RUN_TS}_run_staged_${RUN_TAG}"
fi
STAGE_MERGED_CSV="${STAGE_DIR}/results_${RUN_TAG}.csv"
FINAL_MERGED_CSV="${FINAL_DIR}/results_${RUN_TAG}.csv"
REPORT_HTML="${FINAL_DIR}/bench_report_${RUN_TAG}.html"
RUN_CASES_STR="$(IFS=','; echo "${CASE_ARR[*]}")"

echo
echo "--- [3/3] 执行计划确认 ---"
echo "  实验编号    : ${CLI_EXP:-未指定}"
echo "  运行标签    : ${RUN_TAG}"
echo "  待跑方案(${#CASE_ARR[@]}) : ${RUN_CASES_STR}"
echo "  负载与部署  : universe=${UNIVERSE_SIZE}, alpha=${ZIPF_ALPHA}, item_len=${ITEM_LEN}B, workload=${WORKLOAD}, keys=${NUM_INSTANCES}（总工作集 $((NUM_INSTANCES * MEMORY_BUDGET / 1024)) KiByte）, threads=${NUM_THREADS}"
echo "  CC 旁支     : encoding=${CC_ENCODING}, maxloop=${CC_MAXLOOP}"
echo "  页规格与压缩: PAGE_SIZE=${PAGE_SIZE}, FULL_COMPACT=${FULL_COMPACT}"
echo "  WAL 策略    : ${WAL_MODE_DESC}"
echo "  DB 保留     : 保留在 ${FINAL_DIR}/db/<case>/（与 CSV 并列）"
echo "  暂存目录    : ${STAGE_DIR}/"
echo "  归档目录    : ${FINAL_DIR}/（出图前自动重命名移入）"
echo "  合并总表    : ${FINAL_MERGED_CSV}"
[[ "${DO_PLOT}" -eq 1 ]] && echo "  HTML 报告   : ${REPORT_HTML}"

if [[ "${NON_INTERACTIVE}" -eq 0 ]]; then
  if ! ask_yn "确认开始执行?" "Y"; then
    echo "已取消。"
    exit 0
  fi
fi

if [[ "${SKIP_EXISTING}" -eq 0 ]]; then
  rm -rf "${STAGE_DIR}"
fi
mkdir -p "${STAGE_DIR}"

# 断点续跑时若归档目录已存在历史单组 CSV 与 DB，先复制回 run_staged 供跳过复用
if [[ "${SKIP_EXISTING}" -eq 1 && -d "${FINAL_DIR}" ]]; then
  cp -n "${FINAL_DIR}"/results_*.csv "${STAGE_DIR}/" 2>/dev/null || true
  if [[ -d "${FINAL_DIR}/db" ]]; then
    mkdir -p "${STAGE_DIR}/db"
    cp -rn "${FINAL_DIR}/db"/* "${STAGE_DIR}/db/" 2>/dev/null || true
  fi
fi

STAGE_DB_DIR=""
if [[ "${USE_ROCKSDB}" -eq 1 ]]; then
  STAGE_DB_DIR="${STAGE_DIR}/db"
  mkdir -p "${STAGE_DB_DIR}"
fi

HEADER_WRITTEN=0

for idx in "${!CASE_ARR[@]}"; do
  c="${CASE_ARR[idx]}"
  case_tag="${c}_${RUN_TAG}"
  case_csv="${STAGE_DIR}/results_${case_tag}.csv"
  echo
  echo ">>> [$((idx + 1))/${#CASE_ARR[@]}] 准备运行 ${case_tag}"

  if [[ "${SKIP_EXISTING}" -eq 1 && -f "${case_csv}" ]]; then
    echo "跳过 ${case_tag}：已存在 ${case_csv}"
  else
    DB_ARGS=()
    if [[ -n "${STAGE_DB_DIR}" ]]; then
      rm -rf "${STAGE_DB_DIR}/${c}"
      DB_ARGS=(--db-dir="${STAGE_DB_DIR}" --keep-db="1")
    fi
    "${BIN}" \
      ${CONF_ARGS[@]+"${CONF_ARGS[@]}"} \
      ${DB_ARGS[@]+"${DB_ARGS[@]}"} \
      --cases="${c}" \
      --commands="${TOTAL_COMMANDS}" \
      --warmup="${WARMUP_COMMANDS}" \
      --universe="${UNIVERSE_SIZE}" \
      --alpha="${ZIPF_ALPHA}" \
      --item-len="${ITEM_LEN}" \
      --workload="${WORKLOAD}" \
      --budget="${MEMORY_BUDGET}" \
      --k="${TOPK_K}" \
      --seed="${SEED}" \
      --cc-encoding="${CC_ENCODING}" \
      --cc-maxloop="${CC_MAXLOOP}" \
      --instances="${NUM_INSTANCES}" \
      --threads="${NUM_THREADS}" \
      --page-size="${PAGE_SIZE}" \
      --full-compact="${FULL_COMPACT}" \
      --calibrate="${RUN_CALIBRATION}" \
      --latency="${COLLECT_LATENCY}" \
      --out="${case_csv}"
  fi

  if [[ -f "${case_csv}" ]]; then
    if [[ "${HEADER_WRITTEN}" -eq 0 ]]; then
      cat "${case_csv}" > "${STAGE_MERGED_CSV}"
      HEADER_WRITTEN=1
    else
      tail -n +2 "${case_csv}" >> "${STAGE_MERGED_CSV}"
    fi
  fi
done

# 出图前将 run_staged/ 重命名移入 current-data/
mkdir -p "${CURRENT_DATA_DIR}"
rm -rf "${FINAL_DIR}"
mv "${STAGE_DIR}" "${FINAL_DIR}"
echo
echo "已将结果目录移至：${FINAL_DIR}"

if [[ "${DO_PLOT}" -eq 1 && -f "${FINAL_MERGED_CSV}" && -f "${PY_PLOT}" ]]; then
  echo "正在生成 HTML 可视化报告..."
  python3 "${PY_PLOT}" \
    --input "${FINAL_MERGED_CSV}" \
    --output "${REPORT_HTML}" \
    --title "TopK 模拟器实测报告（${RUN_TAG}，CC=${CC_ENCODING}, maxloop=${CC_MAXLOOP}）"
fi

echo
echo "============================================================"
echo "  全部完成"
echo "  结果目录  : ${FINAL_DIR}/"
echo "  合并 CSV  : ${FINAL_MERGED_CSV}"
[[ "${USE_ROCKSDB}" -eq 1 ]] && echo "  DB 目录   : ${FINAL_DIR}/db/"
[[ "${DO_PLOT}" -eq 1 ]] && echo "  HTML 报告 : ${REPORT_HTML}"
echo "============================================================"
