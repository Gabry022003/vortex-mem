#!/usr/bin/env bash
# Vortex overhead vs allocation rate (markdown table)
#
#   make bench                 # or:  tests/bench_overhead.sh
#   REPS=5 tests/bench_overhead.sh
#   WORKS="1000 5000" tests/bench_overhead.sh   # only some rows (ns of work per allocation)
#   GUARD_WORKS="" tests/bench_overhead.sh      # skip the guard-page table
set -euo pipefail

DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
LIB="$DIR/bin/libvortex.so"
BIN="$DIR/bin/bench_workload"
REPS="${REPS:-3}"
OUT="$(mktemp -u /tmp/vortex_bench_XXXXXX.json)"
trap 'rm -f "$OUT"' EXIT

[ -f "$LIB" ] && [ -x "$BIN" ] || { echo "Run 'make' first."; exit 1; }

# best of REPS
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

echo "Machine: $(nproc) CPU(s), $(grep -m1 'model name' /proc/cpuinfo | cut -d: -f2 | xargs)"
echo "Best of $REPS runs, single thread, one malloc+free per iteration."
echo
echo "| work between allocations | allocs/s (native) | Vortex (full stacks) | Vortex SAMPLE=16 | Vortex SAMPLE=64 |"
echo "|---|---|---|---|---|"

for W in ${WORKS:-0 200 1000 5000 20000}; do
    N=$(awk -v w="$W" 'BEGIN{ n=int(1e9/(w+150)); if(n<20000)n=20000; if(n>1000000)n=1000000; print n }')
    IT=$("$BIN" 0 "$W")   # same computation for every run (calibrated natively)
    t_nat=$(best "$BIN" "$N" "$W" "$IT")
    t_full=$(best vx "$BIN" "$N" "$W" "$IT")
    t_s16=$(best vx VORTEX_SAMPLE=16 "$BIN" "$N" "$W" "$IT")
    t_s64=$(best vx VORTEX_SAMPLE=64 "$BIN" "$N" "$W" "$IT")
    awk -v w="$W" -v n="$N" -v a="$t_nat" -v b="$t_full" -v c="$t_s16" -v d="$t_s64" 'BEGIN{
        rate=n/a;
        if (rate>=1e6) r=sprintf("%.1fM", rate/1e6); else r=sprintf("%.0fk", rate/1e3);
        printf "| %s ns | %s | %.2fx (%+.0f ns/alloc) | %.2fx (%+.0f ns/alloc) | %.2fx (%+.0f ns/alloc) |\n",
               w, r, b/a, (b-a)/n*1e9, c/a, (c-a)/n*1e9, d/a, (d-a)/n*1e9 }'
done

# guard pages cost per guarded allocation; GUARD_WORKS="" skips this table
GW="${GUARD_WORKS-1000 5000}"
if [ -n "$GW" ]; then
    echo
    echo "Guard pages (VORTEX_GUARD=N: 1 allocation out of N gets guard pages), same stack settings as the default run."
    echo
    echo "| work between allocations | allocs/s (native) | default | GUARD=1 | GUARD=16 | GUARD=100 |"
    echo "|---|---|---|---|---|---|"
    for W in $GW; do
        N=$(awk -v w="$W" 'BEGIN{ n=int(1e9/(w+150)); if(n<20000)n=20000; if(n>500000)n=500000; print n }')
        IT=$("$BIN" 0 "$W")
        t_nat=$(best "$BIN" "$N" "$W" "$IT")
        t_def=$(best vx "$BIN" "$N" "$W" "$IT")
        t_g1=$(best vx VORTEX_GUARD=1 "$BIN" "$N" "$W" "$IT")
        t_g16=$(best vx VORTEX_GUARD=16 "$BIN" "$N" "$W" "$IT")
        t_g100=$(best vx VORTEX_GUARD=100 "$BIN" "$N" "$W" "$IT")
        awk -v w="$W" -v n="$N" -v a="$t_nat" -v d="$t_def" -v b="$t_g1" -v c="$t_g16" -v e="$t_g100" 'BEGIN{
            rate=n/a;
            if (rate>=1e6) r=sprintf("%.1fM", rate/1e6); else r=sprintf("%.0fk", rate/1e3);
            printf "| %s ns | %s | %.2fx | %.2fx (%+.1f us/alloc vs default) | %.2fx | %.2fx |\n",
                   w, r, d/a, b/a, (b-d)/n*1e6, c/a, e/a }'
    done
fi
