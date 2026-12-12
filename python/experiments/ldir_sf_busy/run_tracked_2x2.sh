#!/bin/bash
# device_tracked_driver -- the five arms of ds 2026-08-25-device-tracked-driver §4
# on the v2.1 pin construction (P = 22, 128-line arena, sfb_intraC), each a
# separate run_sfb_dev.sh invocation with its own EXTRA_FLAGS.
#
# Design doc:  doc/specs/2026-08-25-device-tracked-driver-ds.zh.md
# Execution:   doc/specs/2026-08-25-device-tracked-driver-plan.zh.md
# Results:     doc/opened_issues/device_cached_not_tracked/README.md
#
# Usage:  sudo -v && python/experiments/ldir_sf_busy/run_tracked_2x2.sh [TS]
#         (NOT as root: run_sfb_dev.sh drops env under a plain sudo)
#
# It takes the two locks and the 60 s all-clear ONCE, then drives
# run_sfb_dev.sh as SFB_CAMPAIGN_DRIVER so the inner script skips them.
# --strict makes every `victim` cell exit 3 (G14/G10 correctly flag "claimed
# victim, 0 inserts" -- ds §9 item 8); that is bookkeeping, and this script
# goes on to the next arm.  Any OTHER non-zero exit stops the campaign.
set -u
cd "$(dirname "$0")/../../.."
TS="${1:-$(date +%Y%m%d_%H%M)}"
BASE_ALL=log/ldir_sf_busy/tracked2x2_$TS
LOG=$BASE_ALL/driver.log
mkdir -p "$BASE_ALL"

# ---- the locks, copied from run_sfb_dev.sh (keep the 15-char names) ---------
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

# ---- the five arms (ds §4 order) --------------------------------------------
POKE="--poke-us 200 --poke-cpu 62"
ARMS=(
  "p0_pressure|--arena-port 0 --arena-mode pressure --clst $POKE"
  "p1_serialize|--arena-port 1 --arena-mode serialize --clst $POKE"
  "p0_serialize|--arena-port 0 --arena-mode serialize --clst $POKE"
  "p1_pressure|--arena-port 1 --arena-mode pressure --clst $POKE"
  "p0_pressure_nofilt|--arena-port 0 --arena-mode pressure --clst --clst-nofilter $POKE"
)
RC_ALL=0
for arm in "${ARMS[@]}"; do
  name="${arm%%|*}"; flags="${arm#*|}"
  echo "=== arm $name : $flags ===" | tee -a "$LOG"
  SFB_CAMPAIGN_DRIVER=run_tracked_2x2 \
  ROWS=sfb_intraC SFB_LINES=alloc.dev:victim RELS=same REPS=1 RUNGS="0 10" PASSES=4,5 \
  PINWAYS=22 PINGIBS=5 \
  SOLO_S=0.5 WARMUP_S=0.3 WINDOW_S=1.0 RECOV_S=0.5 \
  BASE="$BASE_ALL/$name" EXTRA_FLAGS="$flags" \
  python/experiments/ldir_sf_busy/run_sfb_dev.sh 2>&1 | tee -a "$LOG"
  rc=${PIPESTATUS[0]}
  sync
  echo "--- arm $name exit $rc ---" | tee -a "$LOG"
  if [ "$rc" != 0 ] && [ "$rc" != 3 ]; then
    echo "STOP: arm $name exited $rc (not the G14/G10 exit 3) -- fix before the next arm" | tee -a "$LOG"
    RC_ALL=$rc; break
  fi
done
AFTER=$(sudo -n rdmsr -a 0x1a4 | sort -u | tr '\n' ' ')
echo "[msr] 0x1a4 after: $AFTER (as-found: $AS_FOUND)" | tee -a "$LOG"
[ "$AFTER" = "$AS_FOUND" ] || echo "WARN: 0x1a4 changed -- restore with: sudo wrmsr -a 0x1a4 <as-found>" | tee -a "$LOG"
echo "[done] $BASE_ALL" | tee -a "$LOG"
exit $RC_ALL
