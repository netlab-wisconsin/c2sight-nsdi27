#!/bin/bash
# path1 v3, HOST rows: what does one read of a line held M in ANOTHER core's
# L2 cost, as a function of how much of that same forwarding traffic the rest
# of the socket is doing?
#
# Design doc (the methodology authority):
#   doc/specs/2026-08-20-path1-l2-forward-bwlat-ds.zh.md
# Results owner:
#   doc/opened_issues/path1_bw_lat/README.md  (v3 section)
#
# WHAT IS DIFFERENT FROM v1/v2, IN ONE SENTENCE.  v1/v2 let the probe loop its
# OWN ring, so it hit its own L1/L2/LLC; v3 puts a holder pool on the extent
# ahead of the probe, so every line it reaches is dirty in a different core's
# L2 and the read is a cache-to-cache forward.  There is no L1/L2/LLC axis any
# more -- the only thing that changes between the two rows is which socket
# holds the line.
#
# EVERY PLACEMENT COMES FROM THE ROW.  --row p1_intraC / p1_interC carry the
# probe cpu, the holder list, the interferer list and the pair layout
# (HI_ROWS in src/experiments/home_interference/home_interf_probe.c), so this
# script names only the things a campaign chooses: the pressure ladder, the
# groups, the reps and the window.
#
# BEFORE RUNNING (ds §7 step 0), and none of it is optional:
#   ps -ef | grep -E "coh_runner|tgen|bw_run|_probe"    -> empty
#   sudo rdmsr -a 0x1a4                                 -> record the as-found
# The probe brackets 0x1a4 itself (plat_cpu_prefetch_disable + atexit +
# SIGINT/SIGTERM), pins the uncore to 0x17, and pins every participating core's
# clock, so this script adds no MSR handling of its own.
#
# Usage:
#   sudo python/experiments/path1_bw_lat/run_p1_l2f_host.sh [rungs]
#   sudo python/experiments/path1_bw_lat/run_p1_l2f_host.sh --smoke
#
# --smoke is ds §7 step 2: one row, --groups none, two rungs, 1 rep, --strict.
# Read G1 (fwd_per_hop), G2 (holder_late_blocks) and G3 (pair_achieved) out of
# it before spending a campaign.  A G1 below the threshold means the holder
# share or Wa is wrong -- move THOSE, not the threshold (ds §7 step 2).
set -u
cd "$(dirname "$0")/../../.."

PROBE=bin/home_interf_probe
CHECK=python/experiments/path1_bw_lat/check_p1_l2f.py
TS=$(date +%Y%m%d_%H%M)

# NOTE: GRPS, not GROUPS -- GROUPS is a bash SPECIAL VARIABLE
# (the caller's group ids). Assigning to it is silently ignored and
# "--groups $GROUPS" then expands to a gid, which the probe REFUSES.
GRPS="none,unrel_rd,unrel_wr,inwin_rd,inwin_wr"
# CALIBRATED 2026-08-20 (ds §7 step 3, log/path1_bw_lat/l2f_calib_2216):
# 8 pairs deliver 83.5 GiB/s unpaced on p1_intraC, and every paced rung landed
# inside 0.5 % of its target with a stall fraction of 0.0000.  The ladder
# therefore runs 0 -> 80 in eight steps and ends on `unpaced`, which is the
# generator's own limit rather than a number.  Pass a replacement as $1.
RUNGS="${1:-0 2 5 10 20 40 60 80 unpaced}"
SMOKE=0
if [ "${1:-}" = "--smoke" ]; then SMOKE=1; RUNGS="0 10"; fi

if [ "$SMOKE" = "1" ]; then
  ROWS="p1_intraC"
  REPS=1
  GRPS="none"
  BASE=log/path1_bw_lat/l2f_smoke_${TS}
else
  ROWS="p1_intraC p1_interC"
  REPS=3
  BASE=log/path1_bw_lat/l2f_host_${TS}
fi

mkdir -p "$BASE"
for ROW in $ROWS; do
  OUT=$BASE/$ROW
  echo "=== $ROW -> $OUT (rungs: $RUNGS) ==="
  sudo -n $PROBE --row "$ROW" --out-dir "$OUT" \
      --groups "$GRPS" \
      --victim-targets "$RUNGS" \
      --reps "$REPS" \
      --solo-s 1.0 --warmup-s 1.0 --sample-window-s 2.0 --recovery-s 1.0 \
      --cha-group snoop \
      --strict \
      2>&1 | tee "$OUT.log" | grep -E "^\[cell|^\[G5|^\[cfg|^\[pair|^\[row|REFUSED|WARN|strict"
  RC=${PIPESTATUS[0]}
  # sync after EVERY row: a hard reset eats the last ~30 s of page cache
  # (CLAUDE.md), and this campaign is hours long.
  sync
  echo "--- $ROW exit $RC ---"
  python3 "$CHECK" "$OUT" || true
  if [ "$RC" != "0" ]; then
    echo "STOP: $ROW exited $RC. ds §7 step 4 says BAD must be 0 before the"
    echo "      next row -- fix the cause, do not run on."
    exit "$RC"
  fi
done
echo "=== ALL DONE: $BASE ==="
