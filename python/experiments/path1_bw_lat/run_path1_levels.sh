#!/bin/bash
# path1 by-cache-level interference matrix, HOST actor, both directions -- v2.
#
# v2 (2026-08-20): the interferer is a DIFFERENT PHYSICAL CORE on the victim's
# socket, at every level and in every condition.  v1 put it on the victim's
# SMT sibling for L1/L2, which shares the L1d and L2 and so generates no
# cross-core coherence event at all: those rows measured capacity, not the
# LDir (the socket's CHA snoop filter), and the LDir is the point.  This is
# path1's counterpart of the GDir (home in-memory directory) conflict path2
# builds: another agent touching the line the victim is hitting, with the
# conflict resolved by the tracking structure the level lives under.
#
#   panel      2   intraC (S1 core -> S1 home) and interC (S1 core -> S0 home)
#   level      3   L1 / L2 / LLC, selected by --ring-bytes (sizes MEASURED
#                  2026-08-20: 32K 1.3 ns l1; 1M 3.9 ns l2 0.955; 8M 22.8 ns l3 0.780)
#   condition  5   none + {unrel,ring} x {rd,wr}
#              -> 30 drawn runs, plus 6 xsnp witness runs (ring_wr only).
#
# THREE THINGS ARE HELD IDENTICAL ACROSS THE 15 CELLS OF A PANEL:
#   the pressure workers (cpus 33-40, 4 MiB each)   -- they are the x axis;
#   the interferer pool  (cpus 41-48, 8 threads)    -- same cores, same rate,
#                                                      same wave granularity;
#   the package clock point: `none` is the SAME pool PARKED, so all three
#     colours sit on the 3.4 GHz all-core turbo point.  v1's pool-free `none`
#     ran at 4.0 GHz and its 1.3 vs 1.5 ns gap at L1 was the clock, not an
#     effect (levels_20260820_0721/*_none keeps that control; not drawn).
#
# `--interf-group parked` and NOT `--interf-target 0`: target 0 under a real
# group's name would put a no-interference cell on disk labelled `unrel_rd`,
# which the probe refuses on purpose.  `parked` starts the pool on the same
# cores and never releases it -- the threads spin at the go loop and touch
# nothing -- and says `parked` in the CSV.
#
# WAVE GRANULARITY: --interf-chunk-lines $CHUNK.  At hi_interf's default 256
# lines/thread the 8-thread pool bursts 128 KiB every 61 us at 2 GiB/s, which
# invalidates a 512-line L1 ring whole and then leaves it alone; the victim's
# p50 reads 1.5 ns while its mean reads 4.7 and p95 25 (0721 ctl_*_L1_ring_wr).
# 16 lines = 8 KiB every 3.8 us: the same rate, smooth enough for a 0.77 us
# sample to see.  MEASURED at L1 on 2026-08-20 (smoke_xcore_20260820_1716):
# p50 40.1 ns at zero load with achieved 2.0004 GiB/s, p50 within 8 % of the
# mean.  Compare only against runs with the same CHUNK.
#
# --pin-freq is ON by default and this campaign relies on it (v1 header).
set -u
cd "$(dirname "$0")/../../.."
BIN=bin/host_bw_lat_probe
CPUS="32:96,33:97,34:98,35:99,36:100,37:101,38:102,39:103,40:104"
POOL="41-48"; ITHR=8
CHUNK=16                      # settled by the smoke above; 64 was the fallback
TARGETS="0,25,75,150,unpaced"
TS=$(date +%Y%m%d_%H%M)
BASE=log/path1_bw_lat/levels_xcore_${TS}
mkdir -p "$BASE"

run_cell () {   # $1 name  $2 memnode  $3 ring  $4 cond  $5 vcore-set (levels|xsnp)
  local OUT=$BASE/$1
  [ -f "$OUT/result.csv" ] && { echo "  skip (done) $1"; return 0; }
  local GROUP RATE
  case "$4" in
    none)                              GROUP=parked; RATE=0.0 ;;   # pool up, never released
    unrel_rd|unrel_wr|ring_rd|ring_wr) GROUP=$4;     RATE=2.0 ;;
    *) echo "bad cond $4"; return 1 ;;
  esac
  echo "=== $1 ==="
  sudo -n $BIN --out-dir "$OUT" \
      --host-socket 1 --host-node 1 --mem-node "$2" \
      --victim-cpu 32 --pressure-cpus "$CPUS" \
      --expect hit --hit-vcore "$5" --ring-bytes "$3" --ws-per-core 4M \
      --hops 512 --samples 16000 --targets "$TARGETS" \
      --interf-group "$GROUP" --interf-cpus "$POOL" --interf-threads $ITHR \
      --interf-target "$RATE" --interf-chunk-lines $CHUNK \
      --reps 3 --sample-window-s 2.0 --warmup-s 2.0 \
      2>&1 | tee "$OUT.log" | grep -E "^\[co\]|^\[unpaced\]|^\[interf\]|REFUSED|WARNING"
  sync    # a hard reset eats the last ~30 s of page cache (CLAUDE.md)
}

# ---- the 30 drawn cells ----------------------------------------------------
for ROW in intraC:1 interC:0; do
  NAME=${ROW%%:*}; MEMNODE=${ROW##*:}
  for LV in L1:32K L2:1M LLC:8M; do
    LEVEL=${LV%%:*}; RING=${LV##*:}
    for G in none unrel_rd ring_rd unrel_wr ring_wr; do
      run_cell "${NAME}_${LEVEL}_${G}" "$MEMNODE" "$RING" "$G" levels
    done
  done
done

# ---- xsnp witness: WHERE the victim's loads came from under ring_wr -------
# MEM_LOAD_L3_HIT_RETIRED.XSNP_FWD per hop = the HitM forwards from the
# writer's cache, i.e. the LDir-mediated core-to-core transfers.  The levels
# set's L3_HIT does NOT count these (0721: co_l3 = 0.003 while p50 doubled),
# so the witness is a separate run.  Not drawn; quoted in the caption.
for ROW in intraC:1 interC:0; do
  NAME=${ROW%%:*}; MEMNODE=${ROW##*:}
  for LV in L1:32K L2:1M LLC:8M; do
    LEVEL=${LV%%:*}; RING=${LV##*:}
    run_cell "xsnp_${NAME}_${LEVEL}_ring_wr" "$MEMNODE" "$RING" ring_wr xsnp
  done
done

echo "=== ALL DONE: $BASE ==="
