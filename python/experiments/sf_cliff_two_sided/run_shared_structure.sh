#!/usr/bin/env bash
# The hardware half of the ED/TD shared-structure experiment
# (doc/specs/2026-08-18-ed-td-shared-structure-plan.zh.md, Tasks 7-10).
#
# The question: are the snoop filter (ED) and the LLC tag array (TD) a hard
# partition, do they share F floating ways, or are they one pool?  The answer
# is the SLOPE of one tracker's capacity crossing against how full the OTHER
# tracker was prefilled.  So every arm here is "several runs at different
# prefill levels, otherwise identical" -- one run per prefill level, because
# the prefill level is a whole-run property, not a per-cell one.
#
# Every step is its own probe session.  NO `set -e`: a refusal in one step
# (preflight, a gate, a busy BAR) must not throw away the steps that could
# still have run, so each records its own rc and the roll-up prints at the end.
#
# Crash discipline (CLAUDE.md): this box loses the last ~30 s of page cache
# when DIMMA1 takes it down, so this script lives in the repo, never /tmp, and
# every step ends with `sync`.
#
# Usage:  sudo bash python/experiments/sf_cliff_two_sided/run_shared_structure.sh <step> [out-root]
#   steps: t7 | q1 | q3b | q3 | qread | armT | armE
set -uo pipefail
STEP="${1:?usage: run_shared_structure.sh <t7|q1|q3b|q3|qread|armT|armE> [out-root]}"
ROOT="${2:-log/sf_shared}"
PROBE=bin/sf_knee_lifetime_clst_probe
TS="$(date +%Y%m%d_%H%M%S)"
declare -a RESULTS=()

# Socket 1 / node 1 host-only.  Socket 0 was qualified and REJECTED on
# 2026-08-19: it sustains 1.27M LLC victims/s at idle because every
# interactive process on this box is scheduled on node 0, and that ambient
# snoop-filter pressure back-invalidates the victim out of the holder's L2
# during the exposure window (W=0 frac_priv 0.00 instead of 0.99).  See
# log/sf_shared/diag_socket0_20260819/README.md.  --no-device still earns its
# keep here: it frees the campaign from the FPGA singleton.
S1=(--no-device --host-node 1 --host-mem-node 1 --host-socket 1 --device-node 1)
# Frozen across every arm: the allocation, the victim, the prefetch bracket.
# The MB/CHA axis is only comparable across runs that got the same chunking
# (measured 300x at 2.75 MB/CHA), hence --host-contiguous-range everywhere.
COMMON=(--host-page-size 1G --host-contiguous-range --host-max-ws-per-core 4032K
        --victim-window 256K --exposure-s 5 --reps 3 --cal-reps 3
        --no-prefetch --pin-uncore)

# MB/CHA = W_per_core_MiB * pairs/chas = * 29/34 (analyze_sf_ed_td.py:73).
# So a rung in MB/CHA needs W_per_core = MB/CHA * 1.1724.  The published
# cliffs are TD 2.37 and ED 3.25 MB/CHA, i.e. 2845K and 3902K per core --
# a ladder has to reach 3902K to see the ED cliff at all.
#   2500K=2.08  2753K=2.29  3004K=2.50  3255K=2.71  3506K=2.92
#   3757K=3.13  3890K=3.24  3961K=3.30  4032K=3.36   (MB/CHA)
LADDER=0,2500K,2753K,3004K,3255K,3506K,3757K,3890K,3961K,4032K

# The 00:07 2026-08-19 reboot cleared every 1G pool and node 1's 2M pool, and
# CLAUDE.md keeps node 1 at zero pages between runs as a DIMMA1 mitigation.
# Reserve for the run, hand them straight back.  A victim that silently falls
# back to 4 KiB pages scatters its 4096 lines over 64 physical pages, collides
# in a handful of L2 sets and evicts itself -- indistinguishable from the
# effect this experiment measures.  hp_check refuses rather than measure that.
# EXACTLY ONE 2 MiB page, and that is the whole point, not a frugality.
# MEASURED 2026-08-19: with 16 pages free the victim gets a different physical
# page every run, and the 50% crossing scatters by 1.66 MB/CHA (sd 0.71, n=4)
# at pressure that is otherwise identical to 0.1% in bandwidth and 1-2% in the
# CHA counters.  The victim is 4096 lines; WHICH SF sets they land in decides
# whether the pressure stream collides with them, and that is set by the page's
# PA.  With one page free the victim has no choice, the same PA comes back
# across reserve/release cycles, and three identical runs put the crossing at
# 2.734 / 2.734 / 2.734 -- range 0.001 MB/CHA.  Arms T and E measure a SLOPE
# ACROSS RUNS, so this is what makes them possible at all.
hp_take () {
    echo 1 | tee /sys/devices/system/node/node1/hugepages/hugepages-2048kB/nr_hugepages >/dev/null
    echo 4  | tee /sys/devices/system/node/node1/hugepages/hugepages-1048576kB/nr_hugepages >/dev/null
    local m2 m1
    m2=$(cat /sys/devices/system/node/node1/hugepages/hugepages-2048kB/free_hugepages)
    m1=$(cat /sys/devices/system/node/node1/hugepages/hugepages-1048576kB/free_hugepages)
    echo "[hugepages] node1 2M free=$m2 1G free=$m1"
    [ "$m2" -eq 1 ] && [ "$m1" -ge 2 ]
}
hp_give_back () {
    echo 0 | tee /sys/devices/system/node/node1/hugepages/hugepages-2048kB/nr_hugepages >/dev/null
    echo 0 | tee /sys/devices/system/node/node1/hugepages/hugepages-1048576kB/nr_hugepages >/dev/null
    echo "[hugepages] node1 released"
}
# The manifest does not record hugetlb, so the alignment of the victim's PA is
# the only post-hoc proof it got a real 2 MiB page.  Check it every run.
hp_check () {
    python3 - "$1" <<'EOF'
import json,sys
d=json.load(open(sys.argv[1]+"/manifest.json"))
pa=int(d["victim_pa_base"])
ok = pa % (2<<20) == 0
print(f"[hugepages] victim_pa_base={pa} 2M-aligned={ok}")
sys.exit(0 if ok else 1)
EOF
}

run () {            # run <name> <probe args...>
    local name="$1"; shift
    local out="$ROOT/${name}_$TS"
    echo "=== $name -> $out"
    mkdir -p "$out"
    if ! hp_take; then
        echo "REFUSED: node 1 hugepage reservation failed; not measuring a 4 KiB victim"
        hp_give_back
        RESULTS+=("$name rc=hugepages $out")
        return 1
    fi
    "$PROBE" "$@" --out-dir "$out" 2>&1 | tee "$out/stdout.log"
    local rc=${PIPESTATUS[0]}
    hp_check "$out" || { echo "REFUSED (post-hoc): victim was NOT on a 2 MiB page"; rc=99; }
    hp_give_back
    sync
    RESULTS+=("$name rc=$rc $out")
    echo "=== $name rc=$rc"
    return $rc
}

case "$STEP" in
# ---- Task 7 (re-sited): qualify socket 1 and replicate both cliffs ---------
# Task 7 was written for socket 0 and socket 0 failed its gate.  Re-sited here
# it does the same two jobs: prove the venue clears the gate under --no-device,
# and measure the zero-prefill rung that is the f_SF=0 / f_TD=0 point BOTH arms
# are a slope against.  The ladder straddles the published TD and ED cliffs.
t7)
    run s1_baseline "${S1[@]}" "${COMMON[@]}" \
        --host-ws-list "$LADDER" \
        --variants host_e,host_m,host_llc --pressure-mode read --prefill none
    ;;
# ---- Task 8: Phase Q, does each pressure stream hit only ONE tracker? ------
# Census on the PRESSURE set, not the victim.  Q1 must pass: Arm T's whole
# logic is "demote pressure touches TD and not ED".
q1)
    run q1_demote "${S1[@]}" "${COMMON[@]}" --reps 2 \
        --host-ws-list 0,1801K,3001K,3842K \
        --variants host_llc --pressure-mode demote --prefill none \
        --census-target pressure
    ;;
q3b)
    run q3b_block "${S1[@]}" "${COMMON[@]}" --reps 2 \
        --host-ws-list 0,1801K,3001K,3842K \
        --variants host_e --pressure-mode block_cycle --prefill none \
        --census-target pressure
    ;;
q3)
    run q3_nta "${S1[@]}" "${COMMON[@]}" --reps 2 \
        --host-ws-list 0,1801K,3001K,3842K \
        --variants host_e --pressure-mode nta --prefill none \
        --census-target pressure
    ;;
# ---- Run-to-run reproducibility control (added 2026-08-19) ----------------
# Arm T and Arm E each measure a SLOPE ACROSS RUNS -- one run per prefill
# level -- so the whole method rests on two identical runs putting the crossing
# in the same place.  s1_baseline_20260819_010714 and ab_nodev_20260819_012907
# disagreed by ~0.5 MB/CHA on the same binary, same venue, 20 min apart, with
# s1_baseline showing the EARLIER cliff at the LOWER measured pressure.  The
# victim is a freshly allocated 2 MiB page every run, and its PA sets how the
# 4096 lines spread over CHAs and SF sets.  This step runs the identical
# command N times so the crossing's run-to-run spread can be measured and
# compared against the slope the arms are trying to resolve.
repro)
    run "repro${REPRO_I:-1}" "${S1[@]}" "${COMMON[@]}" --reps 2 \
        --host-ws-list 0,2825K,3394K,3607K,3677K,3748K,3819K,3890K \
        --variants host_e,host_llc --pressure-mode read --prefill none
    ;;
qread)
    run qread_ctl "${S1[@]}" "${COMMON[@]}" --reps 2 \
        --host-ws-list 0,1801K,3001K,3842K \
        --variants host_e --pressure-mode read --prefill none \
        --census-target pressure
    ;;
*)
    echo "unknown step: $STEP"; exit 2
    ;;
esac

echo
echo "===== roll-up ====="
printf '%s\n' "${RESULTS[@]}"
