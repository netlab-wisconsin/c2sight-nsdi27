#!/bin/bash
# The 2x2 control for the Inter-C L2 residency effect (2026-08-20).
#
# THE OBSERVATION, restated 2026-08-20 after the first version of it was wrong.
#
# The probe samples back to back until it reaches --samples, then sleeps 20 ms
# between bursts of 64 (HBL_VICTIM_THROTTLE_S) so its injection rate stays a
# few percent of the window.  Split a pass at that threshold and every cell is
# slower afterwards, but one is catastrophically so -- means before vs after,
# reproducible to two decimals across all three repetitions:
#
#   victim cpu 32 (S1), --mem-node 0  (remote)   4.70 -> 16.97 ns   3.61x
#   victim cpu 32 (S1), --mem-node 1  (local)    5.11 ->  5.35      1.05x
#   the same victim at LLC residency             22.85 -> 26.82     1.18x
#   the same victim at L1 residency               1.53 ->  1.94     1.27x
#
# So: A 20 ms IDLE COSTS A REMOTELY-HOMED L2-RESIDENT RING ITS PLACE, AND A
# LOCALLY-HOMED ONE KEEPS IT.  L2 is the level that can lose: L1 refills in no
# time and an LLC-resident victim is already there.
#
# WHAT THIS IS NOT.  An earlier version of this script called it a steady-state
# residency property -- "a remotely-homed line loses ~14 % of its L2 hits" --
# on the strength of MEM_LOAD_RETIRED.L3_HIT at 0.148 per hop against 0.006,
# reproducible to three decimals across two campaigns.  Those counter values
# are real and that reproducibility is real, and both are still a property of
# the THROTTLE: restricted to the pre-throttle samples the two panels are
# identical (sample p25-p75 of 0.04 ns each).  Reproducible did not mean
# correct; it meant the artefact was deterministic.  log.md section 9.9.
#
# RULED OUT for the surviving effect: L2 set conflicts.  Both rings are 1 MiB
# inside a SINGLE 2 MiB hugepage (bw_alloc: chunks=1 hugetlb=1; both PA0
# 2 MiB-aligned), so a contiguous 1 MiB covers all 2048 L2 sets eight times
# over in both cases and the set mapping is identical by construction.
# --ring-seed cannot test it either: the seed changes the traversal order, not
# the L2 footprint.
#
# WHAT THIS RUNS.  The two arms above are already measured; this adds the two
# that separate the remaining explanations, by moving the VICTIM to socket 0
# and sweeping the memory node underneath it:
#
#   arm            victim cpu   mem-node   home     predicts if "remote home"
#   s1_local  (*)  32 (S1)      1          local    0.006     [have it]
#   s1_remote (*)  32 (S1)      0          remote   0.148     [have it]
#   s0_local       0  (S0)      0          local    0.006
#   s0_remote      0  (S0)      1          remote   0.148
#
# READING IT.  Compare the POST-THROTTLE mean of each arm against its own
# pre-throttle mean; the ratio is the quantity, not the raw latency.  If both
# socket-0 arms match their socket-1 counterparts (remote ~3.6x, local ~1.05x)
# the variable is REMOTE HOME and the effect belongs to the coherence topology.
# If the two socket-0 arms instead read alike, the variable is NODE 0's MEMORY
# and distance is irrelevant.  Any third pattern means neither, and it stays
# open.  Split with python/lib/run_samples.py: Run.hbl_pass(..., pre_throttle).
#
# The two (*) arms are re-measured here rather than quoted, so all four numbers
# come from one boot, one binary and one hugepage pool.
#
# Cheap on purpose: `none` only, 0 and 150 GiB/s only, 3 reps -- the effect is
# in the no-interference cell and does not need the interferer at all.
set -u
cd "$(dirname "$0")/../../.."
BIN=bin/host_bw_lat_probe
TS=$(date +%Y%m%d_%H%M)
BASE=log/path1_bw_lat/interc_l2_home_2x2_${TS}
mkdir -p "$BASE"
RUNLOG=$BASE/run.log
say() { echo "[2x2] $(date -Is) $*" | tee -a "$RUNLOG"; }

# ── the queue: the same lock and the same pgrep gate path2's runner takes ────
# One experiment at a time is a hard rule here (CLAUDE.md): two sessions wedged
# this FPGA past all software recovery on 2026-08-08.  flock covers scripts
# that take it; the pgrep loop covers any probe started without it.
LOCK=log/home_interference/.rig.lock
mkdir -p "$(dirname "$LOCK")"
exec 9>"$LOCK" || { echo "cannot create $LOCK"; exit 1; }
if ! flock -n 9; then
    say "another run holds $LOCK -- queuing behind it"
    flock 9
fi
say "lock acquired (pid $$)"
waited=0
while true; do
    n=$(pgrep -c -f "bin/(device_bw_lat_probe|home_interf_probe|coh_runner|host_bw_lat_probe|host_hdm_bw_lat_probe|tgen_test)" || true)
    [ "${n:-0}" -eq 0 ] && break
    [ $((waited % 300)) -eq 0 ] && say "waiting: $n foreign probe(s) still running"
    sleep 15; waited=$((waited + 15))
done
[ $waited -gt 0 ] && say "rig free after ${waited}s"

say "df: $(df -Ph . | awk 'NR==2 {print $4" free ("$5" used)"}')"
say "rasdaemon before:"; sudo -n ras-mc-ctl --errors 2>&1 | tee -a "$RUNLOG"

# S1 victim: cpu 32, pressure 33-40 (its own socket).
# S0 victim: cpu 0,  pressure 1-8   (mirror, same relative position).
run_arm () {   # $1 name  $2 socket  $3 victim-cpu  $4 pressure-pairs  $5 mem-node
    local OUT=$BASE/$1
    [ -f "$OUT/result.csv" ] && { say "skip (done) $1"; return 0; }
    say "=== $1  socket=$2 victim=$3 mem-node=$5 ==="
    sudo -n $BIN --out-dir "$OUT" \
        --host-socket "$2" --host-node "$2" --mem-node "$5" \
        --victim-cpu "$3" --pressure-cpus "$4" \
        --expect hit --ring-bytes 1M --ws-per-core 4M \
        --hops 512 --samples 16000 --targets 0,150 \
        --interf-group none \
        --reps 3 --sample-window-s 2.0 --warmup-s 2.0 \
        2>&1 | tee "$OUT.log" | grep -E "^\[co\]|^\[bw_alloc\] victim-ring|REFUSED|WARNING"
    sync
}

S1P="32:96,33:97,34:98,35:99,36:100,37:101,38:102,39:103,40:104"
S0P="0:64,1:65,2:66,3:67,4:68,5:69,6:70,7:71,8:72"

run_arm s1_local  1 32 "$S1P" 1
run_arm s1_remote 1 32 "$S1P" 0
run_arm s0_local  0  0 "$S0P" 0
run_arm s0_remote 0  0 "$S0P" 1

say "rasdaemon after:"; sudo -n ras-mc-ctl --errors 2>&1 | tee -a "$RUNLOG"
say "0x1a4: $(sudo -n rdmsr -a 0x1a4 | sort -u | tr '\n' ' ')  (want only 20)"
say "=== ALL DONE: $BASE ==="
