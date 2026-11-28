#!/usr/bin/env bash
# ==============================================================================
# Vortex comparison benchmark
# Measures execution time and slowdown factor across different allocation rates,
# optionally against another tool given as a command prefix:
#   REF_TOOL="<tool> <args>" tests/bench_compare.sh
# ==============================================================================
set -euo pipefail

DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
LIB="$DIR/bin/libvortex.so"
BIN="$DIR/bin/bench_workload"
REPS="${REPS:-3}"
REF_TOOL="${REF_TOOL:-}"
OUT="$(mktemp -u /tmp/vortex_compare_bench_XXXXXX.json)"
trap 'rm -f "$OUT"' EXIT

[ -f "$LIB" ] && [ -x "$BIN" ] || { echo "Run 'make' first."; exit 1; }

best() {
    local b=""
    for _ in $(seq "$REPS"); do
        local t
        t=$("$@" 2>/dev/null | tail -1)
        b=$(awk -v a="$b" -v t="$t" 'BEGIN{ if (a=="" || t<a) print t; else print a }')
    done
    echo "$b"
}

vx() { env LD_PRELOAD="$LIB" VORTEX_OUTPUT="$OUT" VORTEX_VERBOSE=0 "$@"; }
# shellcheck disable=SC2086
ref() { $REF_TOOL "$@"; }

echo "=============================================================================="
echo "          Vortex Comparison Benchmark (Single Thread Workload)"
echo "=============================================================================="
echo "Machine: $(nproc) CPU(s)"
if [ -n "$REF_TOOL" ]; then
    echo "Reference tool: $REF_TOOL"
else
    echo "Reference tool: not set (set REF_TOOL to compare; column will show N/A)"
fi
echo "Best of $REPS runs per data point."
echo

echo "| Work / Alloc | Native Time | Vortex (Full) | Vortex (--sample 16) | Reference tool | Vortex Speedup vs Reference |"
echo "|---|---|---|---|---|---|"

for W in 200 1000 5000 20000; do
    N=100000
    # calibrate natively, same iterations for every tool
    IT=$("$BIN" 0 "$W")
    t_nat=$(best "$BIN" "$N" "$W" "$IT")
    t_vortex=$(best vx "$BIN" "$N" "$W" "$IT")
    t_sample=$(best vx VORTEX_SAMPLE=16 "$BIN" "$N" "$W" "$IT")

    if [ -n "$REF_TOOL" ]; then
        t_ref=$(best ref "$BIN" "$N" "$W" "$IT")
        awk -v w="$W" -v nat="$t_nat" -v vx="$t_vortex" -v smp="$t_sample" -v rf="$t_ref" 'BEGIN{
            printf "| %s ns | %.3fs (1.0x) | %.3fs (%.1fx) | %.3fs (%.1fx) | %.3fs (%.1fx) | **%.1fx faster** |\n",
                   w, nat, vx, vx/nat, smp, smp/nat, rf, rf/nat, rf/vx
        }'
    else
        awk -v w="$W" -v nat="$t_nat" -v vx="$t_vortex" -v smp="$t_sample" 'BEGIN{
            printf "| %s ns | %.3fs (1.0x) | %.3fs (%.1fx) | %.3fs (%.1fx) | N/A | N/A |\n",
                   w, nat, vx, vx/nat, smp, smp/nat
        }'
    fi
done

echo
echo "Every tool runs the same fixed amount of computation (calibrated natively)."
