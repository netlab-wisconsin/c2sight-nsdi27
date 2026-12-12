#!/bin/bash
# path1 (cache-hit) bandwidth-latency curves, host actor, read direction.
#
# path2 measures a victim whose every hop reaches memory.  path1 holds the
# victim's ring INSIDE the cache and asks the same question: what does the
# latency of a cache HIT do as the achieved bandwidth on that path rises?
#
# Sizing is set by one hard constraint of this machine (2 MiB L2/core,
# 60 MiB L3/socket): a pressure worker only generates LLC traffic if its
# private stripe exceeds its own L2, and 31 workers x >2 MiB cannot fit in
# 60 MiB.  So path1 uses FEWER, FATTER workers -- 8 x 4 MiB = 32 MiB, plus
# the victim's 8 MiB ring = 40 MiB, comfortably LLC-resident.  The proof
# that the pressure really is LLC-served is that 8 cores deliver ~216 GiB/s,
# well above the 124.6 GiB/s that all 31 cores reach against DRAM (path2).
#
# Rows differ ONLY in where the memory is homed.  A sustained cache hit never
# consults the home, so the three curves are EXPECTED to overlap; that
# overlap is the result, and the home distance is expected to reappear only
# once an interferer invalidates a resident line (Phase 4).
set -u
cd "$(dirname "$0")/../../.."
BIN=bin/host_bw_lat_probe
HDMBIN=bin/host_hdm_bw_lat_probe
CPUS="32:96,33:97,34:98,35:99,36:100,37:101,38:102,39:103,40:104"
TARGETS="0,10,25,50,75,100,150,200,unpaced"
TS=$(date +%Y%m%d_%H%M)
BASE=log/path1_bw_lat/host_read_${TS}

# Three rows, differing ONLY in where the victim's lines are homed.
#   intraC   host DRAM node 1   LS cores -> LS home        host_bw_lat_probe
#   interC   host DRAM node 0   LS cores -> RS home        host_bw_lat_probe
#   interD   device HDM         LS cores -> HDM            host_hdm_bw_lat_probe
#
# interD needs the OTHER binary: host_bw_lat_probe refuses --mem-node 2
# ("not a DRAM node").  It also needs the FPGA -- BAR armed, and the FPGA is a
# singleton, so check `ps` before starting.  Under --expect hit that probe
# additionally SKIPS its flush witness pass, which would CLFLUSH away the very
# residency being measured, and gates on chase AR/hop ~ 0 instead.
for ROW in intraC interC interD; do
  OUT=$BASE/$ROW
  echo "=== $ROW -> $OUT ==="
  case $ROW in
    intraC) ARGS="--mem-node 1" ; PROBE=$BIN ;;
    interC) ARGS="--mem-node 0" ; PROBE=$BIN ;;
    interD) ARGS=""             ; PROBE=$HDMBIN ;;   # target node auto-discovered
  esac
  sudo -n $PROBE --out-dir "$OUT" \
      --host-socket 1 --host-node 1 $ARGS \
      --victim-cpu 32 --pressure-cpus "$CPUS" \
      --expect hit --ring-bytes 8M --ws-per-core 4M \
      --hops 512 --samples 16000 --targets "$TARGETS" \
      --reps 3 --sample-window-s 2.0 --warmup-s 2.0 \
      2>&1 | tee "$OUT.log" | grep -E "^\[co\]|^\[unpaced\]|REFUSED"
  sync   # a hard reset eats the last ~30 s of page cache (CLAUDE.md)
done
echo "=== ALL DONE: $BASE ==="
