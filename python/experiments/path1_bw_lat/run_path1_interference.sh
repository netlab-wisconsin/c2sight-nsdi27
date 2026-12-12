#!/bin/bash
# path1 Phase 4 -- the interference matrix, host actor, read direction.
#
# Three lines per row, which is what the figure draws:
#   none      the victim and its pressure, nothing else
#   unrel_rd  a third party reading its OWN arena  -- structural only
#   ring_wr   a third party WRITING random lines of the victim's own ring
#             -- the coherence traffic conflict
#
# ring_rd is taken too, as the control that separates the two: an interferer
# that READS the victim's lines only demotes them to S, so the hits survive
# and it must land on top of unrel_rd.  Measured 2026-08-20 at one point:
# none +1.4, unrel_rd +1.7, ring_rd +1.7, ring_wr +35.6 ns.
#
# `behind` has no path1 analogue and is deliberately absent -- a looping
# resident victim admits no same-region structure-only conflict.
#
# Rows intraC/interC only: the interferer is wired into host_bw_lat_probe,
# NOT yet into host_hdm_bw_lat_probe, so interD has no interference row yet.
set -u
cd "$(dirname "$0")/../../.."
BIN=bin/host_bw_lat_probe
CPUS="32:96,33:97,34:98,35:99,36:100,37:101,38:102,39:103,40:104"
ICPUS="41-48"
TARGETS="0,25,75,150,unpaced"
TS=$(date +%Y%m%d_%H%M)
BASE=log/path1_bw_lat/host_interf_${TS}

for ROW in intraC:1 interC:0; do
  NAME=${ROW%%:*}; MEMNODE=${ROW##*:}
  for G in none unrel_rd ring_rd ring_wr; do
    if [ "$G" = "none" ]; then IARGS=""; else
      IARGS="--interf-cpus $ICPUS --interf-target 2.0 --interf-threads 8"; fi
    OUT=$BASE/${NAME}_${G}
    echo "=== $NAME / $G -> $OUT ==="
    sudo -n $BIN --out-dir "$OUT" \
        --host-socket 1 --host-node 1 --mem-node "$MEMNODE" \
        --victim-cpu 32 --pressure-cpus "$CPUS" \
        --expect hit --ring-bytes 8M --ws-per-core 4M \
        --hops 512 --samples 16000 --targets "$TARGETS" \
        --interf-group $G $IARGS \
        --reps 3 --sample-window-s 2.0 --warmup-s 2.0 \
        2>&1 | tee "$OUT.log" | grep -E "^\[co\]|^\[unpaced\]|REFUSED"
    sync
  done
done
echo "=== ALL DONE: $BASE ==="
