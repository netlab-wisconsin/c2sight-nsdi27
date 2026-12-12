#!/bin/bash
# ldir_sf_busy SUPPLEMENT `alloc-knee` (ds §13): draw the knee that campaign 1
# deliberately cut off.  Two sweeps, both `sfb_intraC x alloc.home x {same,diff}`:
#
#   A  RATE, dense around the one-CHA ceiling:  0 1.5 2 2.25 2.4 2.5 2.55 2.6
#      unpaced (the ceiling was measured once at 2.60 GiB/s and drifts, so the
#      last rungs are EXPECTED to carry HI_GATE_SATURATED -- ds §13.1 does not
#      relax G3).
#   B  POPULATION, at unpaced: --pressure-cpus x N in {4,8,12,16,19}.  The
#      cold-read pool is closed-loop, so achieved GiB/s pins at the ceiling and
#      N is what keeps raising the ATTEMPTED insert rate at CHA X; the knee
#      figure's x axis is chaX_ins_per_s * (1 + chaX_rej_per_ins), derived at
#      plot time (ds §13.3).  Each N re-anchors on its own rung 0 -- the parked
#      spinner count changes with N and so does the turbo bin
#      (project_idle_cores_turbo_artifact); compare deltas within one N only.
#
# Everything else -- the locks, the rig-clear window, the 0x1a4 bracket, the
# map gate, the per-line check_sfb.py -- is run_sfb_host.sh's and is NOT
# duplicated here; this script is only the loop (ds §13.4).
#
# Usage (same sudo rule as run_sfb_host.sh -- refresh, then run as yourself):
#   sudo -v && python/experiments/ldir_sf_busy/run_sfb_alloc_knee.sh
# Variables: ROWS (default sfb_intraC), REPS, PASSES, KNEE_RUNGS, NP_SWEEP.
set -u
cd "$(dirname "$0")"
HOST=./run_sfb_host.sh
TS=$(date +%Y%m%d_%H%M)

ROW="${ROWS:-sfb_intraC}"
KNEE_RUNGS="${KNEE_RUNGS:-0 1.5 2 2.25 2.4 2.5 2.55 2.6 unpaced}"
# ds §13.2: 4 / 8 / 12 / 16 / 19 workers.  61-63 are the only unassigned S1
# physical cores on the sfb_intraC row (probe 36, holder 32-35,53-59, hammer
# 60, pool 37-52); SMT siblings stay banned (ds §3.7), so 19 is the row's cap.
NP_SWEEP="${NP_SWEEP:-37-40 37-44 37-48 37-52 37-52,61-63}"

ncpus() {                       # "37-52,61-63" -> 19
  local n=0 part a b parts
  IFS=, read -ra parts <<<"$1"
  for part in "${parts[@]}"; do
    case "$part" in
      *-*) a=${part%-*}; b=${part#*-}; n=$((n + b - a + 1)) ;;
      *)   n=$((n + 1)) ;;
    esac
  done
  echo "$n"
}

echo "=== alloc-knee $TS: row=$ROW"
echo "===   sweep A rungs: $KNEE_RUNGS"
echo "===   sweep B pools: $NP_SWEEP (at rungs '0 unpaced')"

# ---- sweep A: the dense rate ladder at the row-default pool (16) ----------
ROWS="$ROW" SFB_LINES="alloc.home" RUNGS="$KNEE_RUNGS" \
  REPS="${REPS:-3}" PASSES="${PASSES:-1,2,3,4}" \
  BASE="log/ldir_sf_busy/knee_${TS}_rate" \
  "$HOST" || { echo "STOP: sweep A failed; sweep B not started."; exit 1; }

# ---- sweep B: the population ladder at unpaced ----------------------------
for POOL in $NP_SWEEP; do
  N=$(ncpus "$POOL")
  ROWS="$ROW" SFB_LINES="alloc.home" RUNGS="0 unpaced" POOL="$POOL" \
    REPS="${REPS:-3}" PASSES="${PASSES:-1,2,3,4}" \
    BASE="log/ldir_sf_busy/knee_${TS}_np${N}" \
    "$HOST" || { echo "STOP: sweep B failed at N=$N ($POOL)."; exit 1; }
done

echo "=== DONE: log/ldir_sf_busy/knee_${TS}_*  (extract with extract_sfb.py"
echo "===       --out-dir first; data/ stays frozen until the knee figure is"
echo "===       reviewed -- ds §13.4)"
