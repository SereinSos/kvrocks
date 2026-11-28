#!/usr/bin/env bash
# TopK Simulator All-in-One Benchmark Script (plan management + staged runs + auto plotting)
# Depends on plot_bench_csv_en.py in the same directory to render offline interactive HTML reports.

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
PY_PLOT="${SCRIPT_DIR}/plot_bench_csv_en.py"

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
Usage:
  $(basename "$0") [PLAN_FILE] [OPTIONS]
  $(basename "$0") plot [CSV_OR_DIR ...] [-o HTML_PATH] [-t TITLE]

Experiment options:
  --cases=<C1,C2,...>    Explicitly specify cases to run (e.g. M1,H1; takes precedence over --skip)
  --skip=<C1,C2,...>     Cases to skip (default: ${DEFAULT_SKIP_CASES})
  --commands=<N>         Override TOTAL_COMMANDS
  --warmup=<N>           Override WARMUP_COMMANDS
  --universe=<N>         Override UNIVERSE_SIZE (distinct items)
  --alpha=<D>            Override Zipf skew parameter ZIPF_ALPHA
  --item-len=<BYTES>     Override fixed generated item length ITEM_LEN (default: 13)
  --workload=<MODE>      Override WORKLOAD (write-heavy=90/5/4/1 | read-heavy=10/40/40/10)
  --budget=<BYTES>       Override counter array MEMORY_BUDGET in bytes
  --k=<N>                Override TOPK_K
  --seed=<N>             Override random SEED
  --cc-encoding=<MODE>   CC bucket encoding: 8b | 16b | 16b-narrow | 12b4 | 16b4 | 16b4-24
  --cc-maxloop=<N>       CC kickout max loop count (default: 0)
  --instances=<N>        Number of TopK keys on one Kvrocks instance (default: 1; 2000 for multi-key pressure)
  --threads=<N>          Concurrent worker threads (default: 1; 8 to simulate Kvrocks workers)
  --page-size=<BYTES>    Override Bucket-Page size PAGE_SIZE in bytes (default: 0 = keep default; 16..16384, multiple of 16)
  --full-compact=<0|1>   Run full CompactRange after Flush for space-amp lower bound FULL_COMPACT (default: 0)
  --block-cache-mb=<MB>  Override rocksdb.block_cache_size in MiB (empty = use kvrocks.conf; 64 for multi-key)
  --write-buffer-mb=<MB> Override rocksdb.write_buffer_size in MiB (empty = use kvrocks.conf; 16 for multi-key)
  --rocksdb / --mem      Force embedded RocksDB or in-memory binary

Run control:
  --exp=<ID>             Experiment ID (e.g. S1-1, S2-2a; letters, digits, '.', '_', '-' only).
                         Output dir becomes current-data/<timestamp>_<ID>_<tag>/ instead of current-data/<timestamp>_run_staged_<tag>/
  --no-wal-archive       Disable historical WAL archiving via temporary conf (default)
  --keep-wal-archive     Keep historical WAL archiving from original kvrocks.conf
  --resume               Resume run (skip cases with existing per-case CSV)
  --fresh                Overwrite run (clear previous staged dir and CSVs)
  --plot / --no-plot     Generate HTML report automatically at the end (default: enabled)
  -y, --yes              Non-interactive mode; run immediately with current config
  -h, --help             Show this help message

Examples:
  $(basename "$0")
  $(basename "$0") --cases=M1,H1 --commands=1000000 --warmup=100000 --k=100 \\
    --cc-encoding=16b-narrow --cc-maxloop=1 --no-wal-archive --fresh -y
  $(basename "$0") plot
  $(basename "$0") plot topk-simulator/mvp/results_1M_100.csv -t "16Byte CC vs HK"
EOF
}

run_plot_subcommand() {
  if [[ ! -f "${PY_PLOT}" ]]; then
    echo "Error: plotting script not found: ${PY_PLOT}" >&2
    exit 1
  fi

  local inputs=()
  local output=""
  local title=""
  while [[ $# -gt 0 ]]; do
    case "$1" in
      -o|--output)
        [[ $# -lt 2 ]] && { echo "Error: $1 requires a path argument" >&2; exit 1; }
        output="$2"; shift 2 ;;
      --output=*) output="${1#*=}"; shift ;;
      -t|--title)
        [[ $# -lt 2 ]] && { echo "Error: $1 requires a title argument" >&2; exit 1; }
        title="$2"; shift 2 ;;
      --title=*) title="${1#*=}"; shift ;;
      -h|--help)
        cat <<EOF
Usage: $(basename "$0") plot [CSV_OR_DIR ...] [-o HTML_PATH] [-t TITLE]
When no input is given, picks the latest merged CSV under ${MVP_DIR}/current-data/*/results_*.csv (or ${MVP_DIR}/results_*.csv).
EOF
        exit 0 ;;
      -*)
        echo "Error: unknown plot option: $1" >&2; exit 1 ;;
      *)
        inputs+=("$1"); shift ;;
    esac
  done

  if [[ "${#inputs[@]}" -eq 0 ]]; then
    local latest=""
    latest="$(ls -t "${MVP_DIR}"/current-data/*/results_*.csv 2>/dev/null | grep -vE '/results_[MH][0-9]+_' | head -n 1 || true)"
    [[ -z "${latest}" ]] && latest="$(ls -t "${MVP_DIR}"/results_*.csv 2>/dev/null | head -n 1 || true)"
    if [[ -z "${latest}" ]]; then
      echo "Error: no input CSV specified, and no merged results_*.csv found under current-data/ or ${MVP_DIR}." >&2
      exit 1
    fi
    inputs=("${latest}")
    echo "No input specified; auto-selected latest CSV: ${latest}"
  fi

  local first_base
  first_base="$(basename "${inputs[0]}" .csv)"
  local first_dir
  first_dir="$(dirname "${inputs[0]}")"
  [[ -z "${output}" ]] && output="${first_dir}/bench_report_${first_base}.html"
  [[ -z "${title}" ]] && title="TopK Simulator Benchmark Report (${first_base})"

  python3 "${PY_PLOT}" --input "${inputs[@]}" --output "${output}" --title "${title}"
  exit 0
}

# Subcommand dispatch: plot
if [[ "${1:-}" == "plot" ]]; then
  shift
  run_plot_subcommand "$@"
fi

# CLI argument parsing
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
    # Backward-compatible no-op flags for removed options
    --no-drop-caches|--no-smoke|--no-pause) shift ;;
    -y|--yes)           NON_INTERACTIVE=1; shift ;;
    -h|--help)          usage; exit 0 ;;
    -*)
      echo "Error: unknown option: $1" >&2
      usage >&2
      exit 1 ;;
    *)
      PLAN_FILE="$1"; shift ;;
  esac
done

if [[ -n "${CLI_EXP}" && ! "${CLI_EXP}" =~ ^[A-Za-z0-9._-]+$ ]]; then
  echo "Error: --exp may only contain letters, digits, '.', '_', and '-': '${CLI_EXP}'" >&2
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
      *) echo "Please enter y or n." ;;
    esac
  done
}

# Usage: ask_choice <title> <current_val> <allow_other: 1|0> "<val>|<label>" ...
# Menu and prompts go to stderr; selected value goes to stdout. Press Enter to keep current.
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
  local cur_disp="${current:-default (empty)}"
  local i mark

  echo >&2
  echo "${title} [current: ${cur_disp}]" >&2
  for ((i = 0; i < n; i++)); do
    mark=""
    [[ "${vals[i]}" == "${current}" ]] && mark=" *"
    echo "  ${letters[i]}) ${labels[i]}${mark}" >&2
  done
  if [[ "${allow_other}" -eq 1 ]]; then
    echo "  O) Other (custom value)" >&2
  fi

  local ans="" up="" custom=""
  while true; do
    read -r -p "Select [Enter to keep current]: " ans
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
      read -r -p "Enter custom value [Enter to keep ${cur_disp}]: " custom
      if [[ -z "${custom}" ]]; then
        printf '%s' "${current}"
      else
        printf '%s' "${custom}"
      fi
      return 0
    fi
    echo "Invalid selection. Enter a letter$([[ "${allow_other}" -eq 1 ]] && echo ' or O'), or press Enter to keep current." >&2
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
      echo "Error: unsupported CC encoding '$1' (allowed: 8b | 16b | 16b-narrow | 12b4 | 16b4 | 16b4-24)" >&2
      exit 1 ;;
  esac
}

# Built-in default configuration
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

# Apply CLI overrides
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

# Compute active and skipped case lists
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
# Generated by topk_bench_en.sh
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
  echo "Saved plan file: ${PLAN_FILE}"
}

echo "============================================================"
echo "  TopK Simulator All-in-One Benchmark (topk_bench_en.sh)"
echo "============================================================"
if [[ "${PLAN_LOADED}" -eq 1 ]]; then
  echo "Loaded plan file: ${PLAN_FILE}"
else
  echo "Plan file not found; using built-in defaults (target path: ${PLAN_FILE})"
fi

MODE_LABEL="In-Memory Simulator (${MEM_BIN})"
[[ "${USE_ROCKSDB}" -eq 1 ]] && MODE_LABEL="Embedded RocksDB (${ROCKSDB_BIN})"
WAL_LABEL="Enabled (original kvrocks.conf)"
[[ "${KEEP_WAL_ARCHIVE}" -eq 0 ]] && WAL_LABEL="Disabled (temp conf: wal_ttl=0, wal_size=0)"
RUN_CASES_STR="$(IFS=','; echo "${CASE_ARR[*]-}")"
SKIPPED_CASES_STR="$(IFS=','; echo "${SKIPPED_ARR[*]-}")"
SCALE_TAG="$(format_scale_tag "${TOTAL_COMMANDS}")"

echo
echo "Effective configuration:"
echo "  [Mode]     ${MODE_LABEL}"
echo "  [Cases]    ${#CASE_ARR[@]} to run: ${RUN_CASES_STR:-none}${SKIPPED_CASES_STR:+ (skipped: ${SKIPPED_CASES_STR})}"
echo "  [Workload] commands=${TOTAL_COMMANDS} (${SCALE_TAG}), warmup=${WARMUP_COMMANDS}, universe=${UNIVERSE_SIZE}, alpha=${ZIPF_ALPHA}, item_len=${ITEM_LEN}B, workload=${WORKLOAD}, k=${TOPK_K}"
echo "  [Deploy]   keys=${NUM_INSTANCES} (total working set ~$((NUM_INSTANCES * MEMORY_BUDGET / 1024)) KiB), threads=${NUM_THREADS}, memory_budget=${MEMORY_BUDGET} B ($((MEMORY_BUDGET / 1024)) KiB)"
echo "  [CC]       encoding=${CC_ENCODING}, maxloop=${CC_MAXLOOP}"
echo "  [Page]     PAGE_SIZE=${PAGE_SIZE}, FULL_COMPACT=${FULL_COMPACT}"
if [[ "${USE_ROCKSDB}" -eq 1 ]]; then
  echo "  [Storage]  WAL archive=${WAL_LABEL}, block_cache=${BLOCK_CACHE_MB:-default(4096)} MiB, write_buffer=${WRITE_BUFFER_MB:-default(64)} MiB"
fi
echo

# Interactive configuration editor
if [[ "${NON_INTERACTIVE}" -eq 0 ]]; then
  if ask_yn "Modify the configuration above?" "N"; then
    echo
    echo "--- [1/3] Edit Parameters (enter option letter; press Enter to keep current; * = current) ---"

    USE_ROCKSDB="$(ask_choice "1. Execution mode" "${USE_ROCKSDB}" 0 \
      "1|Embedded RocksDB" \
      "0|In-Memory Simulator")"

    cat <<'EOF'

  Available Cases Catalog (CC: M1-M13 / HK: H1-H13, 26 cases total):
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

    _cases_in="$(ask_choice "2. Cases to run (CASES)" "${RUN_CASES_STR}" 1 \
      "M1,H1|M1,H1 (primary comparison, 2 cases)" \
      "M1,M2,M3,H1,H2,H3|M1-M3,H1-H3 (512B page + all heap layouts, 6 cases)" \
      "${DEFAULT_NON_BLOB_CASES}|M1-M6,H1-H6 (all non-blob layouts, 12 cases)" \
      "M1,M7|M1,M7 (Bucket-Page vs Bucket-Blob, 2 cases)" \
      "M1,M2,M3,H1,H3|M1,M2,M3,H1,H3 (read-heavy layout comparison, 5 cases)" \
      "M1,M10,M11,H1,H10,H11|M1,M10,M11,H1,H10,H11 (Heap-Fixed comparison, 6 cases)" \
      "M1,M12,M4,M10,M13,M11,H1,H12,H4,H10,H13,H11|M1/M12/M4 + M10/M13/M11 + HK (512B/1024B/2048B page comparison, 12 cases)")"
    if [[ "$(trim_upper "${_cases_in}")" == "ALL" ]]; then
      SELECTED_RAW_CASES="${DEFAULT_NON_BLOB_CASES}"
      ACTIVE_SKIP=""
    else
      SELECTED_RAW_CASES="${_cases_in}"
      ACTIVE_SKIP=""
    fi
    compute_case_lists "${SELECTED_RAW_CASES}" "${ACTIVE_SKIP}"

    TOTAL_COMMANDS="$(ask_choice "3. Total commands (TOTAL_COMMANDS)" "${TOTAL_COMMANDS}" 1 \
      "200000|200K (typical for Blob comparison)" \
      "1000000|1M (standard benchmark)" \
      "10000000|10M (high-volume stress test)")"

    WARMUP_COMMANDS="$(ask_choice "4. Warmup commands (WARMUP_COMMANDS)" "${WARMUP_COMMANDS}" 1 \
      "20000|20K (for 200K runs)" \
      "100000|100K (standard)" \
      "200000|200K (recommended for read-heavy)" \
      "0|0 (no warmup)")"

    UNIVERSE_SIZE="$(ask_choice "5. Distinct items (UNIVERSE_SIZE)" "${UNIVERSE_SIZE}" 1 \
      "10000|10K" \
      "100000|100K (default)" \
      "1000000|1M")"

    ZIPF_ALPHA="$(ask_choice "6. Zipf skew (ZIPF_ALPHA)" "${ZIPF_ALPHA}" 1 \
      "0.8|0.8 (broader hot set)" \
      "1.0|1.0 (typical hot-key distribution, default)" \
      "1.2|1.2 (heavily skewed)" \
      "0.0|0.0 (uniform)")"

    ITEM_LEN="$(ask_choice "7. Fixed item length in bytes (ITEM_LEN)" "${ITEM_LEN}" 1 \
      "13|13 B (CAIDA default)" \
      "64|64 B (UUID / device ID)" \
      "128|128 B (URL / search query)")"

    WORKLOAD="$(ask_choice "8. Read/write mix (WORKLOAD)" "${WORKLOAD}" 0 \
      "write-heavy|write-heavy (90/5/4/1)" \
      "read-heavy|read-heavy (10/40/40/10)")"

    TOPK_K="$(ask_choice "9. Top-K size (TOPK_K)" "${TOPK_K}" 1 \
      "10|10 (small)" \
      "100|100 (standard)" \
      "500|500 (medium-large crossover)" \
      "1000|1000 (large crossover)")"

    MEMORY_BUDGET="$(ask_choice "10. Per-instance memory budget (MEMORY_BUDGET)" "${MEMORY_BUDGET}" 1 \
      "448|448 B (RedisBloom default)" \
      "512|512 B (equal-byte minimal)" \
      "16384|16 KiB (lightweight)" \
      "65536|64 KiB (standard)" \
      "131072|128 KiB (high-accuracy)")"

    NUM_INSTANCES="$(ask_choice "11. Number of TopK keys (NUM_INSTANCES)" "${NUM_INSTANCES}" 1 \
      "1|1 (single instance)" \
      "2000|2000 (multi-key Block Cache pressure)")"

    NUM_THREADS="$(ask_choice "12. Worker threads (NUM_THREADS)" "${NUM_THREADS}" 1 \
      "1|1 (single-threaded)" \
      "8|8 (simulate Kvrocks workers)" \
      "32|32 threads" \
      "64|64 threads")"

    CC_ENCODING="$(ask_choice "13. CC bucket encoding (CC_ENCODING)" "${CC_ENCODING}" 0 \
      "8b|8b (8B / 4-slot / 8b-fp)" \
      "16b|16b (16B / 3-slot / 16b-fp)" \
      "16b-narrow|16b-narrow (16B / 3-slot / narrow slot 0)" \
      "12b4|12b4 (16B / 4-slot / 12b-fp, primary)" \
      "16b4|16b4 (16B / 4-slot / 16b-fp, 8/8/16/32)" \
      "16b4-24|16b4-24 (16B / 4-slot / 16b-fp, 8/8/24/24)")"

    CC_MAXLOOP="$(ask_choice "14. CC kickout maxloop (CC_MAXLOOP)" "${CC_MAXLOOP}" 1 \
      "0|0 (no kickout loop, default)" \
      "1|1 (comparison)")"

    PAGE_SIZE="$(ask_choice "15. Bucket-Page size override PAGE_SIZE (bytes)" "${PAGE_SIZE}" 1 \
      "0|0 (no override, keep case default)" \
      "512|512 B" \
      "1024|1024 B" \
      "2048|2048 B" \
      "4096|4096 B")"

    FULL_COMPACT="$(ask_choice "16. Full CompactRange after Flush (FULL_COMPACT)" "${FULL_COMPACT}" 0 \
      "0|0 (disabled, default)" \
      "1|1 (enabled, measure space-amp lower bound)")"

    if [[ "${USE_ROCKSDB}" -eq 1 ]]; then
      BLOCK_CACHE_MB="$(ask_choice "17. RocksDB block_cache_size (MiB)" "${BLOCK_CACHE_MB}" 1 \
        "|use kvrocks.conf default (4096 MiB)" \
        "64|64 MiB (recommended for 2000 keys)")"

      WRITE_BUFFER_MB="$(ask_choice "18. RocksDB write_buffer_size (MiB)" "${WRITE_BUFFER_MB}" 1 \
        "|use kvrocks.conf default (64 MiB)" \
        "16|16 MiB (recommended for multi-key)")"

      _wal_def="N"
      [[ "${KEEP_WAL_ARCHIVE}" -eq 1 ]] && _wal_def="Y"
      if ask_yn "Keep historical WAL archiving (archive/*.log)?" "${_wal_def}"; then
        KEEP_WAL_ARCHIVE=1
      else
        KEEP_WAL_ARCHIVE=0
      fi
    fi

    if ask_yn "Save these changes back to ${PLAN_FILE}?" "N"; then
      save_plan_file
    fi
  fi
fi

validate_cc_encoding "${CC_ENCODING}"

if [[ "${#CASE_ARR[@]}" -eq 0 ]]; then
  echo "Error: no cases selected; check --cases / --skip options." >&2
  exit 1
fi

BIN="${MEM_BIN}"
[[ "${USE_ROCKSDB}" -eq 1 ]] && BIN="${ROCKSDB_BIN}"
if [[ ! -x "${BIN}" ]]; then
  echo "Error: benchmark binary not found or not executable: ${BIN}" >&2
  exit 1
fi

# Prepare temporary RocksDB conf when overriding WAL archive or cache/buffer sizes
EFFECTIVE_CONF=""
WAL_MODE_DESC="RocksDB disabled (no WAL)"
if [[ "${USE_ROCKSDB}" -eq 1 ]]; then
  if [[ -z "${KVROCKS_CONF:-}" || ! -f "${KVROCKS_CONF}" ]]; then
    echo "Error: kvrocks.conf not found for RocksDB mode: ${KVROCKS_CONF:-<empty>}" >&2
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
    WAL_MODE_DESC="$([[ "${KEEP_WAL_ARCHIVE}" -eq 0 ]] && echo "Disabled WAL archive" || echo "Kept WAL archive") (temp conf: block_cache=${BLOCK_CACHE_MB:-default} MiB, write_buffer=${WRITE_BUFFER_MB:-default} MiB)"
  else
    EFFECTIVE_CONF="${KVROCKS_CONF}"
    WAL_MODE_DESC="Kept WAL archive (${KVROCKS_CONF})"
  fi
fi

# Run control options
if [[ "${NON_INTERACTIVE}" -eq 1 ]]; then
  SKIP_EXISTING=$([[ "${CLI_RESUME}" -ne -1 ]] && echo "${CLI_RESUME}" || echo 0)
  DO_PLOT=$([[ "${CLI_PLOT}" -ne -1 ]] && echo "${CLI_PLOT}" || echo 1)
else
  echo
  echo "--- [2/3] Run Control ---"
  if [[ "${CLI_RESUME}" -ne -1 ]]; then
    SKIP_EXISTING="${CLI_RESUME}"
  elif ask_yn "Skip cases with existing per-case CSV (resume mode)?" "N"; then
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

# Build run tag (<scale>_<k> for default 16b+ml0; append suffixes for non-default variants)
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
echo "--- [3/3] Execution Plan Summary ---"
echo "  Exp ID      : ${CLI_EXP:-none}"
echo "  Run Tag     : ${RUN_TAG}"
echo "  Cases (${#CASE_ARR[@]})  : ${RUN_CASES_STR}"
echo "  Workload    : universe=${UNIVERSE_SIZE}, alpha=${ZIPF_ALPHA}, item_len=${ITEM_LEN}B, workload=${WORKLOAD}, keys=${NUM_INSTANCES} (working set $((NUM_INSTANCES * MEMORY_BUDGET / 1024)) KiB), threads=${NUM_THREADS}"
echo "  CC Variant  : encoding=${CC_ENCODING}, maxloop=${CC_MAXLOOP}"
echo "  Page/Compact: PAGE_SIZE=${PAGE_SIZE}, FULL_COMPACT=${FULL_COMPACT}"
echo "  WAL Policy  : ${WAL_MODE_DESC}"
echo "  DB Retention: ${FINAL_DIR}/db/<case>/ (alongside CSVs)"
echo "  Staging Dir : ${STAGE_DIR}/"
echo "  Archive Dir : ${FINAL_DIR}/ (moved before plotting)"
echo "  Merged CSV  : ${FINAL_MERGED_CSV}"
[[ "${DO_PLOT}" -eq 1 ]] && echo "  HTML Report : ${REPORT_HTML}"

if [[ "${NON_INTERACTIVE}" -eq 0 ]]; then
  if ! ask_yn "Proceed with execution?" "Y"; then
    echo "Cancelled."
    exit 0
  fi
fi

if [[ "${SKIP_EXISTING}" -eq 0 ]]; then
  rm -rf "${STAGE_DIR}"
fi
mkdir -p "${STAGE_DIR}"

# In resume mode, copy prior per-case CSVs and DBs from archive dir back to run_staged/ for reuse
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
  echo ">>> [$((idx + 1))/${#CASE_ARR[@]}] Preparing ${case_tag}"

  if [[ "${SKIP_EXISTING}" -eq 1 && -f "${case_csv}" ]]; then
    echo "Skipping ${case_tag}: ${case_csv} already exists"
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

# Move run_staged/ into current-data/ before plotting
mkdir -p "${CURRENT_DATA_DIR}"
rm -rf "${FINAL_DIR}"
mv "${STAGE_DIR}" "${FINAL_DIR}"
echo
echo "Moved results directory to: ${FINAL_DIR}"

if [[ "${DO_PLOT}" -eq 1 && -f "${FINAL_MERGED_CSV}" && -f "${PY_PLOT}" ]]; then
  echo "Generating HTML report..."
  python3 "${PY_PLOT}" \
    --input "${FINAL_MERGED_CSV}" \
    --output "${REPORT_HTML}" \
    --title "TopK Simulator Benchmark Report (${RUN_TAG}, CC=${CC_ENCODING}, maxloop=${CC_MAXLOOP})"
fi

echo
echo "============================================================"
echo "  All Done"
echo "  Results Dir : ${FINAL_DIR}/"
echo "  Merged CSV  : ${FINAL_MERGED_CSV}"
[[ "${USE_ROCKSDB}" -eq 1 ]] && echo "  DB Dir      : ${FINAL_DIR}/db/"
[[ "${DO_PLOT}" -eq 1 ]] && echo "  HTML Report : ${REPORT_HTML}"
echo "============================================================"
