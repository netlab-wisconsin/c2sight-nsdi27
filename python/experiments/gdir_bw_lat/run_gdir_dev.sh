#!/bin/bash
# run_gdir_dev — the GDir bw-lat device campaign (two panels).
#
# Spec: doc/specs/2026-08-21-gdir-bwlat-ds.zh.md §3.1 rows gdir_interD /
#       gdir_interCD.  Plan: doc/specs/2026-08-21-gdir-bwlat-plan.zh.md §4.
# Results: doc/opened_issues/gdir_bw_lat/README.md
#
# WHAT IS NEW HERE AND WHAT IS SALVAGED.  Only `shared` is measured.  The
# `unrel` curve for both rows already exists -- the `none` group of the
# 2026-08-20 p2_none_{nc,shared}_d__s{0,1}dram_20260820_1804 runs is port 0
# streaming a region DISJOINT from port 1's, which is exactly this mode
# (ds §3.2) -- and reduce_gdir.py salvages it read-only.
#
# EACH --rates ENTRY IS k, THE COVERAGE DENOMINATOR, NOT A RATE.  Port 0 is
# configured once per cell and cannot chase port 1's cursor, so the lead is
# held by arithmetic: stride k x 64 B at 1/k of port 1's own unloaded issue
# rate makes both cursors advance through the address space at the same speed,
# and coverage is exactly 1/k.  `off` must come first -- that cell IS the
# calibration of port 1's unloaded rate.
#
# THE TWO HINTS ARE AN EFFECT AND ITS CONTROL, not two flavours.
#   --hint shared  RdShared: port 0 ALLOCATES, so a covered line is in the
#                  DCOH when port 1 arrives.  This is the curve.
#   --hint nc      RdCurr: port 0 allocates nothing, so covering a line leaves
#                  no device copy behind.  The negative control -- if this one
#                  also moves, the effect is not device-cache residency.
#
# THE LEAD IS 1024 LINES (64 KiB) AND THAT NUMBER IS LOAD-BEARING.  The DCOH
# holds roughly 4096 lines.  A lead of one 2 MiB block would be 32768 lines,
# so every covered line would be evicted from the DCOH again long before port 1
# reached it and the `shared` curve would be flat BY CONSTRUCTION.  The lead
# ladder in step 2 is what turns that reasoning into a measurement.
#
# Usage:
#   sudo -v && ./python/experiments/gdir_bw_lat/run_gdir_dev.sh 0    # smoke
#   sudo -v && ./python/experiments/gdir_bw_lat/run_gdir_dev.sh      # 1 2
set -u
cd "$(dirname "$0")/../../.."
S=$(date +%Y%m%d_%H%M)
L=log/gdir_bw_lat
mkdir -p "$L"
LOG=$L/dev_campaign_$S.log
say() { echo "[$(date +%H:%M:%S)] $*" | tee -a "$LOG"; }

BDF=0000:bd:00.1
# k CAPPED AT 8, not 32.  Port 0's rate is probe/k, and a BSTAT shutter here is
# ~9.5 us: at k=16 port 0 fires ~1.5 ops per window and the probe's own
# drop_no_antag filter throws away 46 % of the windows (2026-08-21 smoke).  The
# dose axis stops where the instrument does.
RATES="off,1,2,4,8"
LEAD=4096
# A SHORT CELL IS THE CURE FOR LEAD DRIFT.  The two cursors are open-loop, and
# the smoke measured them drifting 0.22-0.30 % of the walk -- so a 2048-line
# lead survives ~700 k lines and a 20000-window cell walks 467 k.  2000 windows
# is ~19 ms and ~47 k lines, where the drift is ~140 lines.
WINDOWS=1500
REPS=3

exec 9>"$L/.rig.lock" || { echo "cannot create $L/.rig.lock"; exit 1; }
if ! flock -n 9; then say "another run holds the rig lock -- waiting"; flock 9; fi
say "rig lock acquired (pid $$)"
while true; do
    n=$(pgrep -a -f "bin/(device_bw_lat_probe|home_interf_probe|coh_runner|host_bw_lat_probe|host_hdm_bw_lat_probe|tgen_test)" \
        | grep -vc -- "--dry-run" || true)
    [ "${n:-0}" -eq 0 ] && break
    say "waiting: $n foreign probe(s) still running"; sleep 15
done
# THE BAR MUST BE ARMED OR EVERY MMIO SILENTLY READS ZERO (CLAUDE.md gotcha).
sudo -n setpci -s $BDF COMMAND=0x006
say "BAR COMMAND armed on $BDF: $(sudo -n setpci -s $BDF COMMAND)"

run_one() {   # row  hint  press_mode  rates  tag  [extra...]
    local row=$1 hint=$2 mode=$3 rates=$4 tag=$5; shift 5
    local d=$L/dev_gdir_${row}_${hint}_${mode}_${tag}_$S
    say "-> $row hint=$hint $mode rates=[$rates] lead=$LEAD"
    sudo -n ./bin/device_bw_lat_probe --bdf $BDF --row "$row" --hint "$hint" \
        --press-mode "$mode" --press-lead-lines $LEAD --rates "$rates" \
        --max-windows $WINDOWS --reps $REPS --out-dir "$d" "$@" \
        > "$d.stdout.log" 2>&1
    local rc=$?
    say "   rc=$rc  $d"
    [ $rc -eq 0 ] || say "   !! non-zero exit; see $d.stdout.log"
}

STEPS="${*:-1 2}"
for step in $STEPS; do
case $step in
0)  say "== step 0: SMOKE, one row, one rep, both hints =="
    REPS=1
    run_one gdir_interD shared shared "off,1,4,8" smoke
    run_one gdir_interD nc     shared "off,1,4,8" smoke
    REPS=3
    ;;
1)  say "== step 1: shared, both rows, both hints =="
    run_one gdir_interD  shared shared "$RATES" main
    run_one gdir_interD  nc     shared "$RATES" main
    run_one gdir_interCD shared shared "$RATES" main
    run_one gdir_interCD nc     shared "$RATES" main
    ;;
2)  say "== step 2: the LEAD ladder -- THE device result, not a control =="
    # Step 1's coverage ladder moves only on the ALLOCATING hint, and the
    # smoke says what bounds it: the DCOH holds ~4096 lines and port 1 installs
    # one line per read, so a line port 0 touched more than a DCOH-worth of
    # lines ago has been evicted by port 1 itself before port 1 gets there.
    # The question the device panel can actually answer is therefore how CLOSE
    # the third party has to be, and this ladder answers it.
    #
    # A SHORT CELL IS MANDATORY BELOW ~4096 LINES.  Holding a small lead
    # open-loop needs the drift to stay under it, and the drift is ~8 % of the
    # walk on the allocating hint -- port 1 SPEEDS UP when the effect lands,
    # which is the effect eating its own lead.  500 windows is ~6 k lines, so a
    # 1024-line lead survives; 1500 windows at lead 512 did not (that cell is
    # recorded invalid rather than dropped, and its lead columns say why).
    OLDW=$WINDOWS
    for l in 1024 2048 6144; do
        LEAD=$l; WINDOWS=500
        run_one gdir_interD shared shared "off,2" lead$l
        run_one gdir_interD nc     shared "off,2" lead$l
    done
    LEAD=4096; WINDOWS=$OLDW
    ;;
3)  say "== step 3: the RATE-MATCHED unrel control (the one the salvage cannot give) =="
    # THE CONFOUND THIS EXISTS TO KILL.  Step 2 finds port 1 getting faster
    # even at a lead of 6144 lines with a 500-window cell -- a cell in which
    # port 1 walks ~6000 lines and therefore NEVER REACHES a line port 0
    # touched.  So at least part of the `shared` effect is not same-address at
    # all: it is what a second ALLOCATING stream does to port 1 regardless of
    # where it points.
    #
    # The salvaged `unrel` curves cannot control for it: their lowest rung is
    # 5 Mops/s and the `shared` cells run port 0 at probe/k, which is 0.6-1.2.
    # So run `unrel` at the matched rate, at both cell lengths, and subtract.
    OLDW=$WINDOWS
    for w in 500 1500; do
        WINDOWS=$w
        run_one gdir_interD shared unrel "off,0.59" ratectl_w$w
        run_one gdir_interD nc     unrel "off,1.22" ratectl_w$w
    done
    WINDOWS=$OLDW
    ;;
*)  say "unknown step $step" ;;
esac
done
say "done"
