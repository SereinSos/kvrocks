#!/usr/bin/env bash
# Step 2 Track A (C2A): Accuracy subspace and 5M high-count collision stress runner
#
# Runs entirely on the in-memory stub (build/topk_sim_bench):
#   Group 1 (C2A_grid):      5 budgets x 4 universes x 7 schemes = 140 runs (1M cmds)
#   Group 2 (C2A_alpha):     2 universes x 3 alphas x (HK + 6 CC encodings x 2 maxloop) = 78 runs (1M cmds)
#   Group 3 (C2A_highcount): 2 budgets x 2 alphas x 3 encodings (12b4, 16b4, 16b4-24) = 12 runs (5M cmds)
#
# Usage:
#   ./scripts/run_c2a_accuracy.sh [options]
#
# Options:
#   --only=1,2,3       Run only specified groups (default: 1,2,3)
#   --mem-bin=<path>   Path to in-memory topk_sim_bench (default: <mvp>/build/topk_sim_bench)
#   --data-dir=<path>  Output root directory (default: <mvp>/current-data)
#   --no-plot          Skip HTML report generation
#   --dry-run          Print commands without executing
#   -h, --help         Show help

set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
MVP_DIR="$(cd "${SCRIPT_DIR}/.." && pwd)"
MEM_BIN="${MVP_DIR}/build/topk_sim_bench"
DATA_DIR="${MVP_DIR}/current-data"
ONLY="1,2,3"
DO_PLOT=1
DRY_RUN=0

for arg in "$@"; do
  case "${arg}" in
    --only=*) ONLY="${arg#*=}" ;;
    --mem-bin=*) MEM_BIN="${arg#*=}" ;;
    --data-dir=*) DATA_DIR="${arg#*=}" ;;
    --no-plot) DO_PLOT=0 ;;
    --dry-run) DRY_RUN=1 ;;
    -h|--help)
      sed -n '2,18p' "$0" | sed 's/^# \{0,1\}//'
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

if [[ "${DRY_RUN}" -eq 0 && ! -x "${MEM_BIN}" ]]; then
  echo "Error: in-memory binary not found or not executable: ${MEM_BIN}" >&2
  echo "Build it first or pass --mem-bin=/path/to/topk_sim_bench." >&2
  exit 1
fi

if should_run 1; then
  OUT_DIR="${DATA_DIR}/C2A_grid"
  echo "[C2A] Group 1/3: C2A_grid main grid (5 budgets x 4 universes x 7 schemes = 140 runs)"
  run_cmd mkdir -p "${OUT_DIR}"
  for budget in 512 4096 16384 65536 262144; do
    for universe in 10000 100000 500000 1000000; do
      run_cmd "${MEM_BIN}" \
        --cases=H1 --commands=1000000 --warmup=100000 \
        --universe="${universe}" --alpha=1.0 --item-len=13 \
        --workload=write-heavy --budget="${budget}" --k=100 \
        --seed=42 --latency=0 \
        --out="${OUT_DIR}/C2A_grid_b${budget}_u${universe}_H1.csv"

      for enc in 8b 16b 16b-narrow 12b4 16b4 16b4-24; do
        run_cmd "${MEM_BIN}" \
          --cases=M1 --commands=1000000 --warmup=100000 \
          --universe="${universe}" --alpha=1.0 --item-len=13 \
          --workload=write-heavy --budget="${budget}" --k=100 \
          --cc-encoding="${enc}" --cc-maxloop=0 --seed=42 --latency=0 \
          --out="${OUT_DIR}/C2A_grid_b${budget}_u${universe}_M1_${enc}.csv"
      done
    done
  done
  if [[ "${DO_PLOT}" -eq 1 && -f "${SCRIPT_DIR}/plot_c2a_grid_html.py" ]]; then
    run_cmd python3 "${SCRIPT_DIR}/plot_c2a_grid_html.py" --input-dir "${OUT_DIR}"
  fi
fi

if should_run 2; then
  OUT_DIR="${DATA_DIR}/C2A_alpha"
  echo "[C2A] Group 2/3: C2A_alpha skewness & maxloop sweep (78 runs, budget=64 KiB)"
  run_cmd mkdir -p "${OUT_DIR}"
  for universe in 100000 1000000; do
    for alpha in 0.6 1.0 1.4; do
      run_cmd "${MEM_BIN}" \
        --cases=H1 --commands=1000000 --warmup=100000 \
        --universe="${universe}" --alpha="${alpha}" --item-len=13 \
        --workload=write-heavy --budget=65536 --k=100 \
        --seed=42 --latency=0 \
        --out="${OUT_DIR}/C2A_alpha_u${universe}_a${alpha}_H1.csv"

      for enc in 8b 16b 16b-narrow 12b4 16b4 16b4-24; do
        for ml in 0 1; do
          run_cmd "${MEM_BIN}" \
            --cases=M1 --commands=1000000 --warmup=100000 \
            --universe="${universe}" --alpha="${alpha}" --item-len=13 \
            --workload=write-heavy --budget=65536 --k=100 \
            --cc-encoding="${enc}" --cc-maxloop="${ml}" --seed=42 --latency=0 \
            --out="${OUT_DIR}/C2A_alpha_u${universe}_a${alpha}_M1_${enc}_ml${ml}.csv"
        done
      done
    done
  done
  if [[ "${DO_PLOT}" -eq 1 && -f "${SCRIPT_DIR}/plot_c2a_alpha_html.py" ]]; then
    run_cmd python3 "${SCRIPT_DIR}/plot_c2a_alpha_html.py" --input-dir "${OUT_DIR}"
  fi
fi

if should_run 3; then
  OUT_DIR="${DATA_DIR}/C2A_highcount"
  echo "[C2A] Group 3/3: C2A_highcount 5M high-count collision stress (12 runs)"
  run_cmd mkdir -p "${OUT_DIR}"
  for budget in 16384 65536; do
    for alpha in 1.0 1.2; do
      for enc in 12b4 16b4 16b4-24; do
        run_cmd "${MEM_BIN}" \
          --cases=M1 --commands=5000000 --warmup=500000 \
          --universe=100000 --alpha="${alpha}" --item-len=13 \
          --workload=write-heavy --budget="${budget}" --k=100 \
          --cc-encoding="${enc}" --cc-maxloop=0 --seed=42 --latency=0 \
          --out="${OUT_DIR}/C2A_hc_b${budget}_a${alpha}_M1_${enc}.csv"
      done
    done
  done
  if [[ "${DO_PLOT}" -eq 1 && -f "${SCRIPT_DIR}/plot_c2a_highcount_html.py" ]]; then
    run_cmd python3 "${SCRIPT_DIR}/plot_c2a_highcount_html.py" --input-dir "${OUT_DIR}"
  fi
fi

echo "[C2A] Done. Outputs under: ${DATA_DIR}/C2A_*"
