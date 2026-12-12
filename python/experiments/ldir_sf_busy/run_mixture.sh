#!/bin/bash
# mixture_pressure -- the four cells of ds 2026-08-26-mixture-pressure §4: a
# device family that is REALLY resident in the DCOH, competing for the ways of
# one host snoop-filter set with a host pin pool.
#
# Design doc:  doc/specs/2026-08-26-mixture-pressure-ds.zh.md
# Parents:     doc/specs/2026-08-21-ldir-sf-busy-ds.zh.md §14 (the pin construction)
#              doc/specs/2026-08-25-device-tracked-driver-ds.zh.md (poke, G19/G21)
# Results:     doc/opened_issues/device_cached_not_tracked/README.md §13
#
# Usage:  sudo -v && python/experiments/ldir_sf_busy/run_mixture.sh [TS]
#         (NOT as root: run_sfb_dev.sh drops env under a plain sudo)
#
# THE CELLS, AND WHY THE ORDER IS THE ORDER (ds §4).  Cells 1 and 2 are ONE
# command: `resident_check` is not a separate run, it is G22 read out of the
# victim run BEFORE its snoop-filter columns are read.  That ordering is the
# whole lesson of the two failures this experiment already had -- both produced
# a complete, clean, entirely meaningless CSV -- so this script STOPS on a
# failed G22 rather than going on to the twin.
#
#   1+2  victim   128 lines / P = 22 / band-bits 2045   22 + 4 = 26 > 25 ways
#   3    pinfit   128 lines / P = 21 / band-bits 2045   21 + 4 = 25, fits
#   4    nonres   128 lines / P = 22 / band-bits 0      the band collapses
#
# Cell 4 is the NEGATIVE CONTROL and it is MEANT to fail G22: one word differs
# from cell 2 (--arena-band-bits 2045 -> 0) and t_op should jump from the hit
# region to t_thrash.  Its exit 3 is expected; every other arm's is not.
#
# ADDED AFTER THE FIRST RUN (ds §4.1).  The first run showed that a steady-
# state pin pool HITS and a snoop filter only picks a victim on an INSERT, so
# cell 2 never made the filter choose.  Two cells push P ALONE over the ways so
# the pool itself must insert every lap -- the P ladder of
# device_cached_not_tracked §2, placed for the first time on a family the
# device really holds:
#
#   5    over26   128 lines / P = 26 / band-bits 2045   P alone > 25
#   6    over32   128 lines / P = 32 / band-bits 2045   the ladder's steady churn
#
# On these two G22 is a SIGNAL, not a gate: an evicted device must refetch
# from the host, so t_op leaving 120 ns is the measurement.  The driver reads
# G22 and goes on.  ds §5.5 judges them, each against pinfit.
#
# ONLY="pinfit over26 over32" runs a subset (pinfit is re-run beside the over
# cells so the twin is contemporaneous, not borrowed from the first campaign).
#
# It takes the two locks and the 60 s all-clear ONCE, then drives
# run_sfb_dev.sh as SFB_CAMPAIGN_DRIVER so the inner script skips them.
set -u
cd "$(dirname "$0")/../../.."
TS="${1:-$(date +%Y%m%d_%H%M)}"
BASE_ALL=log/ldir_sf_busy/mixture_$TS
LOG=$BASE_ALL/driver.log
CHECK=python/experiments/ldir_sf_busy/check_mixture.py
mkdir -p "$BASE_ALL"

# ---- the locks, copied from run_tracked_2x2.sh (keep the 15-char names) -----
LOCK=log/ldir_sf_busy/.script.lock
RIGLOCK=log/gdir_bw_lat/.rig.lock
RIG_BINS='^(bw_run|device_bw_lat_p|coh_runner|home_interf_pro|tgen_test|tgen_walk_shado|walker_probe|cacheline_state|host_bw_lat_pro|host_hdm_bw_lat|sf_evict_ack_pr|sf_knee_lifetim)$'
CLEAR_S=${CLEAR_S:-60}
wait_for_rig() {
  local clear=0 waited=0
  while :; do
    if ps -eo comm= | grep -qE "$RIG_BINS"; then
      [ $clear -gt 0 ] && echo "[rig] busy again after ${clear}s clear; restarting the window"
      clear=0
    else
      clear=$((clear+5))
      [ $clear -ge "$CLEAR_S" ] && { echo "[rig] clear for ${clear}s -- taking it"; return 0; }
    fi
    sleep 5; waited=$((waited+5))
    [ $((waited % 300)) = 0 ] && echo "[rig] still waiting, ${waited}s"
  done
}
exec 9>"$LOCK" || exit 1
flock -n 9 || { echo "another ldir_sf_busy script holds $LOCK; exiting"; exit 0; }
exec 8>"$RIGLOCK" || exit 1
flock -n 8 || { echo "[rig] another run holds $RIGLOCK -- waiting"; flock 8; }
echo "[rig] rig lock acquired (pid $$)"
wait_for_rig || exit 1

AS_FOUND=$(sudo -n rdmsr -a 0x1a4 | sort -u | tr '\n' ' ')
echo "[msr] 0x1a4 as-found: $AS_FOUND" | tee "$LOG"

# ds §3.4: the poke is the SECOND, independent judge -- a host store to a line
# the device holds must show up in CLST as valid -> I if the device is tracked.
# Core 62 is free on sfb_intraC; 63 stays empty (ds §3.5).
POKE="--poke-us 200 --poke-cpu 62"
# ds §3.3: serialize is the only mode --clst tolerates (issue §11) AND the only
# one whose rate is a latency (issue §1).  port 0 is v2.1's, measured equal to
# port 1 (issue §11).
DRIVE="--arena-mode serialize --arena-port 0 --clst"

# name | pin-ways | arena-band-bits | expect
#   resident: G22 must pass or the campaign STOPS (ds §4)
#   thrash:   G22 is expected to fail (cell 4, the negative control)
#   over:     G22 is read and reported, never a stop (ds §4.1)
ARMS_ALL=(
  "victim|22|2045|resident"
  "pinfit|21|2045|resident"
  "nonres|22|0|thrash"
  "over26|26|2045|over"
  "over32|32|2045|over"
  # ds §4.2, the mixture plan: the P ladder between the two edges
  "p23|23|2045|over"
  "p24|24|2045|over"
  "p25|25|2045|over"
  "p28|28|2045|over"
)
ONLY="${ONLY:-victim pinfit nonres}"
# ds §5.6: PASSES=1,4,5 adds the pricing pass (TOR_OCCUPANCY.IA / TOR_INSERTS.IA
# on CHA X, uncore pinned) so an OVER cell's rung 10 - rung 0 occupancy can be
# read as the TOR-time a device victim costs the CHA.  4,5 is the ds §5.1 set.
PASSES="${PASSES:-4,5}"
echo "[passes] $PASSES" | tee -a "$LOG"
ARMS=()
for arm in "${ARMS_ALL[@]}"; do
  n="${arm%%|*}"
  case " $ONLY " in *" $n "*) ARMS+=("$arm") ;; esac
done
[ ${#ARMS[@]} -gt 0 ] || { echo "ONLY='$ONLY' selects no arm"; exit 2; }
echo "[arms] ${ARMS[*]}" | tee -a "$LOG"

run_arm() {   # $1 name  $2 pinways  $3 bandbits  $4 line
  local name="$1" pinw="$2" bits="$3" line="$4"
  echo "=== cell $name : --pin-ways $pinw --arena-band-bits $bits  ($line) ===" | tee -a "$LOG"
  SFB_CAMPAIGN_DRIVER=run_mixture \
  ROWS=sfb_intraC SFB_LINES="$line" RELS=same REPS=3 RUNGS="0 10" PASSES="$PASSES" \
  HINT=RdOwn ARENA=128 BANDK=32 PINWAYS="$pinw" PINGIBS=5 \
  SOLO_S=0.5 WARMUP_S=0.3 WINDOW_S=1.0 RECOV_S=0.5 \
  BASE="$BASE_ALL/$name" \
  EXTRA_FLAGS="--arena-band-bits $bits $DRIVE $POKE" \
  python/experiments/ldir_sf_busy/run_sfb_dev.sh 2>&1 | tee -a "$LOG"
  return "${PIPESTATUS[0]}"
}

RC_ALL=0
for arm in "${ARMS[@]}"; do
  IFS='|' read -r name pinw bits expect <<< "$arm"
  case "$name" in
    pinfit) LINE=alloc.dev:pinfit ;;
    *)      LINE=alloc.dev:victim ;;
  esac
  run_arm "$name" "$pinw" "$bits" "$LINE"
  rc=$?
  sync
  echo "--- cell $name exit $rc ---" | tee -a "$LOG"
  # --strict exits 3 on any gate bit, and a `victim` cell's G14/G10 fire by
  # construction (issue §9 item 8), so 3 is bookkeeping here as it is in
  # run_tracked_2x2.sh.  Anything else is the rig and stops the campaign.
  if [ "$rc" != 0 ] && [ "$rc" != 3 ]; then
    echo "STOP: cell $name exited $rc (not the G14/G10 exit 3)" | tee -a "$LOG"
    RC_ALL=$rc; break
  fi
  # ---- G22 FIRST (ds §4).  On cells 1-3 a non-resident family voids the
  # whole cell, and reading its snoop-filter numbers is exactly what issue §12
  # did.  On cell 4 non-residency IS the measurement.
  python3 "$CHECK" --g22 "$BASE_ALL/$name" 2>&1 | tee -a "$LOG"
  g22=${PIPESTATUS[0]}
  if [ "$expect" = resident ] && [ "$g22" != 0 ]; then
    echo "STOP: cell $name FAILED G22 -- the device is not holding the arena," | tee -a "$LOG"
    echo "      so its SF numbers are not about a device-held line (ds §4, §6 E1)." | tee -a "$LOG"
    echo "      Do NOT read cell 2's snoop-filter columns.  Next step is E1's:" | tee -a "$LOG"
    echo "      check G23's arithmetic in the manifest, then try --arena-lines 64." | tee -a "$LOG"
    RC_ALL=1; break
  fi
  if [ "$expect" = over ]; then
    if [ "$g22" = 0 ]; then
      echo "NOTE: cell $name (P alone > 25) is still RESIDENT -- the device kept its hits" | tee -a "$LOG"
    else
      echo "NOTE: cell $name (P alone > 25) LEFT the hit region -- ds §5.5 decides whether" | tee -a "$LOG"
      echo "      that is the filter evicting the device (needs CLST) or the pool's own cost." | tee -a "$LOG"
    fi
  fi
  if [ "$expect" = thrash ] && [ "$g22" = 0 ]; then
    echo "WARN: cell $name was expected to THRASH and did not (ds §6 E2)." | tee -a "$LOG"
    echo "      PA[7]'s kernel property may not hold on this part -- re-measure" | tee -a "$LOG"
    echo "      dcoh_geometry before reading anything else in this campaign." | tee -a "$LOG"
  fi
done

AFTER=$(sudo -n rdmsr -a 0x1a4 | sort -u | tr '\n' ' ')
echo "[msr] 0x1a4 after: $AFTER (as-found: $AS_FOUND)" | tee -a "$LOG"
[ "$AFTER" = "$AS_FOUND" ] || echo "WARN: 0x1a4 changed -- restore with: sudo wrmsr -a 0x1a4 <as-found>" | tee -a "$LOG"

echo "=== ds §5.4 ===" | tee -a "$LOG"
python3 "$CHECK" "$BASE_ALL" 2>&1 | tee -a "$LOG"
python3 python/experiments/ldir_sf_busy/summarize_tracked.py "$BASE_ALL" 2>&1 | tee -a "$LOG"
echo "[done] $BASE_ALL" | tee -a "$LOG"
exit $RC_ALL
