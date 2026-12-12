#!/bin/bash
# run_gdir_host — the GDir bw-lat host campaign (three panels).
#
# Spec: doc/specs/2026-08-21-gdir-bwlat-ds.zh.md (methodology authority)
# Plan: doc/specs/2026-08-21-gdir-bwlat-plan.zh.md (the three judgements below)
# Results: doc/opened_issues/gdir_bw_lat/README.md
#
# WHAT IT RUNS, AND WHAT IT DELIBERATELY DOES NOT.
#
#   shared_rd / shared_wr   NEW.  The pressure pool walks the probe's own
#                           extent, a fixed Wa=2 blocks ahead of it.  This is
#                           the same-address curve, and its x axis is a DOSE:
#                           press_cover rises with the rung and saturates at 1.
#   unrel_wr                NEW.  The structural-load write control (ds §11.2).
#   unrel_rd                NOT RUN.  It already exists: the `none` group of
#                           the 2026-08-20 p2_* runs IS this curve -- pressure
#                           streaming a disjoint region at a commanded rate,
#                           no third party (ds §3.2).  reduce_gdir.py salvages
#                           it read-only; nothing here re-measures it.
#
# THE TWO LADDERS ARE ON DIFFERENT SCALES AND THAT IS PHYSICS, NOT AN OVERSIGHT.
# `shared` must touch each line AT MOST ONCE -- a second touch is a hit in the
# pressure core's own cache, which would inflate the achieved GiB/s that IS the
# x axis (gate G6).  At-most-once caps the pressure at the PROBE's own extent
# rate, measured on this rig as 0.574 / 0.361 / 0.148 GiB/s for the three rows
# (2026-08-20 p2 extent_used_frac, confirmed by the 2026-08-21 smoke).  So the
# `shared` rungs below run 0..0.95 x that, while `unrel` runs 0..140.  The
# `shared` rungs are picked to land press_cover on an even ladder from 0 to 1.
#
# WHY unrel_wr USES 16 WORKERS AND shared USES 4.  unrel_wr's only job is to be
# comparable with the salvaged unrel_rd curve, so it copies that run's
# generator exactly: --pressure-cpus 37-52, --chunk-bytes 64K.  `shared` lives
# under 0.6 GiB/s, where sixteen wave-paced workers would deliver one burst per
# millisecond instead of a stream (the granularity trap path1 v2 hit), so the
# gdir rows default to four workers and a 16-line chunk.
#
# Usage:
#   sudo -v && ./python/experiments/gdir_bw_lat/run_gdir_host.sh          # all
#   sudo -v && ./python/experiments/gdir_bw_lat/run_gdir_host.sh 1 2      # steps
set -u
cd "$(dirname "$0")/../../.."
S=$(date +%Y%m%d_%H%M)
L=log/gdir_bw_lat
mkdir -p "$L"
LOG=$L/campaign_$S.log
say() { echo "[$(date +%H:%M:%S)] $*" | tee -a "$LOG"; }

WA=2                        # the LEAD DISTANCE in blocks (ds §2.4, plan §0.4)
REPS=3

# rung ladders, one per row.  `shared` = 0..0.95 x the probe's own extent rate.
SH_INTRAC="0 0.05 0.10 0.15 0.20 0.28 0.36 0.45 0.54"
SH_INTERC="0 0.03 0.06 0.09 0.13 0.17 0.22 0.28 0.34"
SH_HDM="0 0.012 0.025 0.037 0.05 0.07 0.09 0.115 0.14"
# `unrel` = the salvaged unrel_rd ladders, verbatim, so the read and write
# structural curves share an x axis.
UN_DRAM="0 2 5 10 20 30 40 50 60 70 80 90 100 110 120 130 140"
UN_HDM="0 1 2 4 6 8 10 12 14 16 18"

# ── the rig gate (ds §3.4 step 0) ────────────────────────────────────────────
# One experiment at a time on this box.  --dry-run invocations touch no
# hardware (make check runs a dozen), so they do not count.
exec 9>"$L/.rig.lock" || { echo "cannot create $L/.rig.lock"; exit 1; }
if ! flock -n 9; then say "another run holds the rig lock -- waiting"; flock 9; fi
say "rig lock acquired (pid $$)"
waited=0
while true; do
    n=$(pgrep -a -f "bin/(device_bw_lat_probe|home_interf_probe|coh_runner|host_bw_lat_probe|host_hdm_bw_lat_probe|tgen_test)" \
        | grep -vc -- "--dry-run" || true)
    [ "${n:-0}" -eq 0 ] && break
    [ $((waited % 60)) -eq 0 ] && say "waiting: $n foreign probe(s) still running"
    sleep 15; waited=$((waited + 15))
done
say "0x1a4 as-found: $(sudo -n rdmsr -a 0x1a4 2>/dev/null | sort -u | tr '\n' ' ')(the probe brackets it per-core; this is the record)"
say "disk free: $(df -h . | tail -1 | awk '{print $4}')"

run_one() {   # row  press_mode  press_op  rungs  [extra args...]
    local row=$1 mode=$2 op=$3 rungs=$4; shift 4
    local d=$L/${row}_${mode}_${op}_$S
    say "-> $row $mode/$op  rungs=[$rungs]"
    sudo -n ./bin/home_interf_probe --row "$row" --out-dir "$d" \
        --press-mode "$mode" --press-op "$op" --wa-blocks $WA \
        --victim-targets "$rungs" --reps $REPS "$@" \
        > "$d.stdout.log" 2>&1
    local rc=$?
    say "   rc=$rc  $d"
    [ $rc -eq 0 ] || say "   !! non-zero exit; see $d.stdout.log"
}

STEPS="${*:-1 2 3}"
for step in $STEPS; do
case $step in
1)  say "== step 1: shared_rd, three rows =="
    run_one gdir_intraC shared rd "$SH_INTRAC"
    run_one gdir_interC shared rd "$SH_INTERC"
    run_one gdir_hdm    shared rd "$SH_HDM"
    ;;
2)  say "== step 2: shared_wr, three rows =="
    run_one gdir_intraC shared wr "$SH_INTRAC"
    run_one gdir_interC shared wr "$SH_INTERC"
    run_one gdir_hdm    shared wr "$SH_HDM"
    ;;
3)  say "== step 3: unrel_wr, three rows (ds §11.2) =="
    run_one gdir_intraC unrel wr "$UN_DRAM" --pressure-cpus 37-52 --chunk-bytes 64K
    run_one gdir_interC unrel wr "$UN_DRAM" --pressure-cpus 37-52 --chunk-bytes 64K
    run_one gdir_hdm    unrel wr "$UN_HDM"  --pressure-cpus 37-52 --chunk-bytes 64K
    ;;
*)  say "unknown step $step" ;;
esac
done
say "0x1a4 after: $(sudo -n rdmsr -a 0x1a4 2>/dev/null | sort -u | tr '\n' ' ')(must be the as-found value, NOT 0)"
say "done"
