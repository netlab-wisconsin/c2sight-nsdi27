#!/bin/bash
# ldir_bw_lat, HOST rows: what does one LDir-resolved read (a line held M in
# ANOTHER core's L2, answered by a cache-to-cache forward) cost under load --
# where "load" is either disjoint traffic on the same path (`unrel`) or the
# same lines the probe is about to read (`shared`)?
#
# Design doc (the methodology authority):
#   doc/specs/2026-08-21-ldir-bwlat-ds.zh.md
# Execution plan:
#   doc/specs/done/2026-08-21-ldir-bwlat-plan.zh.md
# Results owner:
#   doc/opened_issues/ldir_bw_lat/README.md
#
# ONLY `shared` GOES ON THE MACHINE (ds §4.1).  The `unrel` curve is the path1
# v3 `none` group re-reduced read-only by salvage_unrel.py; this script never
# runs it.  If the two 0-rungs disagree by more than 3 % (ds §10.3) the row is
# re-run whole with --press-mode unrel, by hand, not by this script.
#
# EVERY PLACEMENT COMES FROM THE ROW (HI_ROWS in
# src/experiments/home_interference/home_interf_probe.c): probe cpu 36, the
# holder list, the consumer list, the retire thread's cpu.  This script names
# only what a campaign chooses: the rung ladder, the op list, the reps, the
# window, and --strict.
#
# Usage:
#   sudo python/experiments/ldir_bw_lat/run_ldir_host.sh --smoke      # ds §4.3 step 2
#   sudo python/experiments/ldir_bw_lat/run_ldir_host.sh              # the campaign
#   RUNGS="0 2 5 10 20 40 unpaced" sudo .../run_ldir_host.sh          # a shorter ladder
#   OPS=rd sudo .../run_ldir_host.sh --smoke                           # one op only
#
# --smoke is ds §4.3 step 2: ldir_intraC, shared_rd, rungs 0 and 10, 1 rep,
# --strict.  Read G2 (late = 0), G3 (achieved within 5 %), G4 (cover rises
# with the rung) out of check_ldir.py's table before spending a campaign.  Add
# `unpaced` to RUNGS to find the `shared` ceiling (ds §4.2: the ladder is cut
# where the ceiling is, the gates are not loosened).
set -u
cd "$(dirname "$0")/../../.."

PROBE=bin/home_interf_probe
CHECK=python/experiments/ldir_bw_lat/check_ldir.py
TS=$(date +%Y%m%d_%H%M)
MODE="${1:-full}"
STRICT="--strict"
# PRESS_MODE=unrel re-measures the `unrel` curve on the machine (ds §10.3: when
# the salvaged 0-rung and the new `shared` 0-rung disagree by more than 3 %, the
# row is re-run whole).  HOLDER_MODE overrides the probe's per-mode default
# (once under unrel, redirty under shared) -- the rung-0 control that separates
# the holder mode from the day.
PRESS_MODE="${PRESS_MODE:-shared}"
HOLDER_ARGS=""
[ -n "${HOLDER_MODE:-}" ] && HOLDER_ARGS="--holder-mode $HOLDER_MODE"

# RUNGS / OPS / ROWS may be given in the environment; the defaults differ
# between the smoke and the campaign.  The campaign ladder is path1 v3's
# calibrated one (8 pairs reach 83.5 GiB/s unpaced on p1_intraC); ds §4.2 says
# the `shared` ceiling comes from the smoke and the ladder is cut there.
case "$MODE" in
  --smoke) ROWS="${ROWS:-ldir_intraC}"; REPS=1
           RUNGS="${RUNGS:-0 10}"; OPS="${OPS:-rd}"
           BASE=log/ldir_bw_lat/smoke_${TS} ;;
  *)       ROWS="${ROWS:-ldir_intraC ldir_interC}"; REPS="${REPS:-3}"
           RUNGS="${RUNGS:-0 2 5 10 20 40 60 80 unpaced}"; OPS="${OPS:-rd,wr}"
           BASE=log/ldir_bw_lat/host_${TS} ;;
esac
if [ "$PRESS_MODE" = "unrel" ]; then
  OPS="rd"                                  # ds §2: unrel has one line
  BASE="${BASE/host_/unrel_}"; BASE="${BASE/smoke_/unrel_smoke_}"
  [ -n "${HOLDER_MODE:-}" ] && BASE="${BASE}_${HOLDER_MODE}"
fi

# ---- exclusivity gate (ds §4.3 step 0, §9.3) -----------------------------
# The box hosts several sessions and the FPGA / PMON / the S1 cores are shared.
# Three rules, all learned the hard way (project_shared_hw_exclusivity):
#   - match on `ps -eo comm=` against probe BINARY names, never on argv: a
#     pgrep -f pattern matches other WATCHERS too, and two watchers deadlock;
#   - hold an flock for the script's whole life, so a second copy exits at once
#     and the kernel releases the lock even on SIGKILL;
#   - require the rig to stay clear for a WHOLE WINDOW, not one sample -- the
#     other session's campaign is a loop and it is idle between invocations.
LOCK=/tmp/.ldir_bw_lat.lock
exec 9>"$LOCK" || exit 1
if ! flock -n 9; then
  echo "another copy of this script holds the lock; exiting"
  exit 0
fi
# The RIG lock the other campaigns on this box take (run_gdir_host.sh and, on
# 2026-08-21, a third session's prq sweep): one file, blocking wait, held for
# the script's whole life.  The ps-based clear window below is the fallback
# for a process that does not take it.
RIGLOCK=log/gdir_bw_lat/.rig.lock
mkdir -p "$(dirname "$RIGLOCK")"
exec 8>"$RIGLOCK" || exit 1
if ! flock -n 8; then echo "[rig] another run holds $RIGLOCK -- waiting"; flock 8; fi
echo "[rig] rig lock acquired (pid $$)"
RIG_BINS='^(bw_run|device_bw_lat_probe|coh_runner|home_interf_probe|tgen_test|cacheline_state_latency|host_bw_lat_probe|host_hdm_bw_lat_probe)$'
CLEAR_S=${CLEAR_S:-60}
WAIT_MAX_S=${WAIT_MAX_S:-0}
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
    sleep 5
    waited=$((waited+5))
    [ $((waited % 300)) = 0 ] && echo "[rig] still waiting, ${waited}s"
    if [ "$WAIT_MAX_S" != 0 ] && [ $waited -ge "$WAIT_MAX_S" ]; then
      echo "[rig] gave up after ${waited}s"; return 1
    fi
  done
}
wait_for_rig || exit 1

# ---- hygiene (ds §4.3 step 0, §9) ----------------------------------------
# The probe brackets 0x1a4 itself (disable + atexit + SIGINT/SIGTERM restore),
# pins the uncore to 0x17 and pins every participating core's clock; the
# script only RECORDS the as-found state so the collector can prove it was
# restored, and checks the disk (sample-level raw grows a campaign, ds §9.9).
AS_FOUND=$(sudo -n rdmsr -a 0x1a4 | sort -u | tr '\n' ' ')
echo "[msr] 0x1a4 as-found: $AS_FOUND"
echo "[disk] $(df -h log | tail -1)"
if grep -q 4000000 /sys/devices/system/cpu/cpu{32..63}/cpufreq/scaling_min_freq 2>/dev/null; then
  echo "[warn] a scaling_min_freq is pinned at 4000000 before this run -- a previous probe did not restore it"
fi

mkdir -p "$BASE"
for ROW in $ROWS; do
  OUT=$BASE/$ROW
  echo "=== $ROW -> $OUT ($PRESS_MODE, ops: $OPS, rungs: $RUNGS, reps: $REPS${HOLDER_MODE:+, holder $HOLDER_MODE}) ==="
  sudo -n $PROBE --row "$ROW" --out-dir "$OUT" \
      --press-mode "$PRESS_MODE" --press-op "$OPS" $HOLDER_ARGS \
      --victim-targets "$RUNGS" --reps "$REPS" \
      --solo-s 1.0 --warmup-s 1.0 --sample-window-s 2.0 --recovery-s 1.0 \
      --cha-group snoop $STRICT \
      2>&1 | tee "$OUT.log" | grep -E "^\[cell|^\[G4|^\[G5|^\[cfg|^\[pair|^\[row|^\[holder|REFUSED|WARN|strict"
  RC=${PIPESTATUS[0]}
  # sync after EVERY row: a hard reset eats the last ~30 s of page cache
  # (CLAUDE.md), and a campaign is the better part of an hour.
  sync
  echo "--- $ROW exit $RC ---"
  python3 "$CHECK" "$OUT" || true
  if [ "$RC" != "0" ]; then
    echo "STOP: $ROW exited $RC. ds §4.3 says BAD must be 0 before the next"
    echo "      row -- fix the cause, do not run on."
    break
  fi
done
echo "[msr] 0x1a4 after: $(sudo -n rdmsr -a 0x1a4 | sort -u | tr '\n' ' ') (as-found: $AS_FOUND)"
if grep -q 4000000 /sys/devices/system/cpu/cpu{32..63}/cpufreq/scaling_min_freq 2>/dev/null; then
  echo "[warn] scaling_min_freq left at 4000000 on some S1 core -- restore by hand"
fi
echo "=== DONE: $BASE ==="
exit "${RC:-1}"
