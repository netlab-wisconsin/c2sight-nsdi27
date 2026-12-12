#!/bin/bash
# path1 -- the MECHANISM ladder: where does the victim's load come from once a
# third party has invalidated its line?
#
# The latency figure says a write conflict costs +25 to +36 ns and that the
# cost does not depend on where the line is homed.  This run says why: it
# programs the victim core's retired-load SOURCE counters
# (MEM_LOAD_L3_HIT_RETIRED.*) instead of the level counters, so a load served
# by a cross-core HitM snoop is counted as such rather than vanishing from
# both L3_HIT and L3_MISS.
#
# Read the four co_*_per_hop columns as:
#   co_l1 = XSNP_FWD    (HitM out of another core's cache)
#   co_l2 = XSNP_NO_FWD
#   co_l3 = XSNP_NONE   (a plain L3 hit, no snoop)
#   co_miss = L3_MISS   (reached memory)
# The CSV keeps the generic slot names; manifest `vcore_set` says which set ran.
#
# NEEDS A QUIET MACHINE.  The first version of this measurement was taken while
# another sweep held cpus 36-51, overlapping this pool's 41-48.
set -u
cd "$(dirname "$0")/../../.."
BIN=bin/host_bw_lat_probe
CPUS="32:96,33:97,34:98,35:99,36:100,37:101,38:102,39:103,40:104"
TARGETS="0,25,75,150,unpaced"
TS=$(date +%Y%m%d_%H%M)
BASE=log/path1_bw_lat/xsnp_${TS}

for ROW in intraC:1 interC:0; do
  NAME=${ROW%%:*}; MEMNODE=${ROW##*:}
  for G in none ring_rd ring_wr; do
    if [ "$G" = "none" ]; then IARGS=""; else
      IARGS="--interf-cpus 41-48 --interf-target 2.0 --interf-threads 8"; fi
    OUT=$BASE/${NAME}_${G}
    echo "=== $NAME / $G ==="
    sudo -n $BIN --out-dir "$OUT" \
        --host-socket 1 --host-node 1 --mem-node "$MEMNODE" \
        --victim-cpu 32 --pressure-cpus "$CPUS" \
        --expect hit --hit-vcore xsnp --ring-bytes 8M --ws-per-core 4M \
        --hops 512 --samples 16000 --targets "$TARGETS" \
        --interf-group $G $IARGS \
        --reps 3 --sample-window-s 2.0 --warmup-s 2.0 \
        2>&1 | tee "$OUT.log" | grep -E "^\[co\]|^\[unpaced\]|REFUSED"
    sync
  done
done
echo "=== ALL DONE: $BASE ==="
