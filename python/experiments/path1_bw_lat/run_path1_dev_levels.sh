#!/bin/bash
# path1 by-cache-level interference matrix, DEVICE actor, both directions.
#
# This is the data behind doc/writing/plots/path1_bw_lat_curve's interD and
# interC/D panels.  The victim is the CXL device reading HOST DRAM, and the
# path1 question is: what does that read cost when a HOST CACHE, not memory, is
# the source?  So k host cores are made to hold the device's whole working set
# in a named level of their own hierarchy, and the device reads it from there.
#
#   panel      2   interD  (device -> node 1 host DRAM, holders on socket 1)
#                  interCD (device -> node 0 host DRAM, holders on socket 0)
#   level      3   L1 / L2 / LLC, set by the per-core slice (see LEVELS)
#   condition  5   none + {unrel,ring} x {rd,wr}
#              -> 30 runs.
#
# THE HINT IS nc AND THIS IS NOT NEGOTIABLE.  With an allocating hint the
# device caches the line on its first pass and answers itself from the DCOH
# after that, so the host placement stops being the source.  That is measured,
# not feared: under `shared` and `owned`, four different host placements return
# byte-identical rates in log/bw_srcurve_all.csv, with the knee at the DCOH's
# capacity instead of at any host cache's size.  device_bw_lat_probe refuses
# any other hint under --host-hold.
#
# THE LEVELS.  Sizes are the ones run_path1_device_marks.py established on
# 2026-08-20 against bw_host.c's own named capacities -- an earlier attempt set
# them from nominal cache sizes and every level failed its CAS witness:
#
#   L1   32 cores x  32 KiB =  1 MiB   host_dirty_split   (aggregate L1d is
#                                      32 x 48 KiB = 1.5 MiB, so 1 MiB fits
#                                      with slack)
#   L2   32 cores x 768 KiB = 24 MiB   host_dirty_split   (under BW_DIRTY_WARN
#                                      = 32 MiB, past which the earliest dirty
#                                      lines are written back before the last
#                                      are touched and "a core owns the set in
#                                      M" stops being true)
#   LLC   8 cores x   3 MiB = 24 MiB   host_llc_split     (bw_hold_auto_cap's
#                                      own comment records the MEASURED
#                                      residency edge of a clean placement as
#                                      24-32 MiB under ambient pressure; 48 MiB
#                                      gave cas/op 0.29)
#
# WHERE THE INTERFERER SITS, AND WHAT IT CANNOT BE.  On the host panels the
# rule is "for a private level the interferer must be a thread on the victim's
# own core", because there is exactly one victim core.  Here the placement is
# SPREAD OVER 32 HOLDER CORES by construction -- a single-core holder would
# make that core's snoop-response throughput the limit rather than the cache --
# so "the victim's own core" does not name anything.  The nearest available
# construction is used instead and it is not the same thing:
#
#   L1 / L2   the pool sits on the holders' SMT SIBLINGS (cpus 64-71 / 96-103),
#             which share the L1d and L2 of holder cores 0-7 / 32-39.  A
#             uniform draw over the whole region therefore lands same-core for
#             about 8/32 of its touches and cross-core for the rest.
#   LLC       the holders are only 8 cores, so the pool gets 8 real cores of
#             the same socket.  The LLC is shared; every core reaches it.
#
# Say this in the caption.  It is the one place where the device panels are not
# the same experiment as the host panels.
set -u
cd "$(dirname "$0")/../../.."
BIN=bin/device_bw_lat_probe
RATES="off,25,50,100,200,300,0"
TS=$(date +%Y%m%d_%H%M)
BASE=log/path1_bw_lat/dev_levels_${TS}
mkdir -p "$BASE"

seq_csv () { seq -s, "$1" "$2"; }

# --ws-bytes is PLAT_OPT_U64: a PLAIN integer, no K/M/G suffix.
run_cell () {   # $1 name  $2 row  $3 ws  $4 hold  $5 group  $6 icpus  $7 extra
  local OUT=$BASE/$1
  [ -f "$OUT/result.csv" ] && { echo "  skip (done) $1"; return 0; }
  local IARGS=""
  [ "$5" != "none" ] && IARGS="--interf-group $5 --interf-cpus $6 --interf-threads 8 --interf-target 2.0"
  echo "=== $1 ==="
  sudo -n $BIN --out-dir "$OUT" \
      --row "$2" --hint nc --ws-bytes "$3" --victim-frac 0.5 \
      --host-hold "$4" --rates "$RATES" --reps 3 $IARGS $7 \
      2>&1 | tee "$OUT.log" | grep -E "^\[cell|REFUSED|FAILED|fatal" | tail -25
  sync
}

# !!! THE HOLDER MUST SIT ON THE DEVICE'S OWN SOCKET (1), whatever node homes
# the memory.  The interCD row below does NOT do this and its results are a
# DRAM row, not a cache row -- see doc/opened_issues/path1_bw_lat/README.md
# section 9.2.1.  A 2x2 of {memory node} x {holder socket}
# (log/path1_bw_lat/holder_socket_20260820_1546) reads imc_cas_rd/op 0.09 and
# 0.16 for a socket-1 holder and 1.00 for a socket-0 one, whatever the home:
# a CXL device's RdCurr writes back a dirty line held on the socket it is NOT
# attached to, so that copy is destroyed by the device's own first read.
# BEFORE RE-RUNNING: change interCD's holder base from 0 to 32 (and its
# sibling base from 64 to 96), which turns the row into "far-HOMED memory whose
# copy lives near the device" -- the corner that is actually measurable.
#
# row : holder-cpu base : sibling base : llc-holder cpus : llc-interf cpus : extra
#   interCD  node 0, socket-0 holders 0-31, siblings 64-95
#   interD   node 1, socket-1 holders 32-63, siblings 96-127
#            d__s1dram sits behind the DIMMA1 refusal (CLAUDE.md).  This boot
#            has run NO d__hdm_db device traffic (the one journal hit is a
#            1-second guard check that only proved the refusal fires), and the
#            2026-08-19 decision re-enables s1dram on db-free boots.
for ROW in "interCD:d__s0dram:0:64:" "interD:d__s1dram:32:96:--allow-dimma1-risk"; do
  IFS=: read -r NAME ROWID HB SB EXTRA <<< "$ROW"
  H32=$(seq_csv "$HB" $((HB+31)))          # 32 holder cores
  H8=$(seq_csv "$HB" $((HB+7)))            # 8 holder cores for the LLC level
  SIB8=$(seq_csv "$SB" $((SB+7)))          # their SMT siblings
  POOL8=$(seq_csv $((HB+8)) $((HB+15)))    # 8 real cores, LLC level only

  for LV in "L1:1048576:host_dirty_split:32:$H32:$SIB8" \
            "L2:25165824:host_dirty_split:32:$H32:$SIB8" \
            "LLC:25165824:host_llc_split:8:$H8:$POOL8"; do
    IFS=: read -r LEVEL WS KIND K HOLDCPUS ICPUS <<< "$LV"
    HOLD="${KIND}:${K}:${HOLDCPUS}"
    # THE COLD CONTROL, one per level, not drawn.  It is what replaced the
    # iMC gate: the counter is socket-wide and this mode puts 32 dirtying
    # holder cores on that same controller, so it cannot tell a host-cache
    # source from a DRAM one -- measured, a "failing" host-held cell read
    # cas/op 2.25 while path2's genuine cold-DRAM cell reads 1.02.  The
    # evidence that the host cache IS the source is therefore this run: the
    # same cell shape with everything flushed, where the device provably
    # reaches memory.  Same window, same hint, same engine, one flag apart.
    run_cell "${NAME}_${LEVEL}_cold" "$ROWID" "$WS" "cold" "none" "" "$EXTRA"

    for G in none unrel_rd ring_rd unrel_wr ring_wr; do
      # The probe's group names are the home_interference ones; ring_* is this
      # figure set's name for "the interferer draws from the victim's own
      # region", which under --host-hold is what inwin_* becomes (the region is
      # host-cache-sized, so there is no sliding window left to define).
      case $G in
        ring_rd) PG=inwin_rd ;;
        ring_wr) PG=inwin_wr ;;
        *)       PG=$G ;;
      esac
      run_cell "${NAME}_${LEVEL}_${G}" "$ROWID" "$WS" "$HOLD" "$PG" "$ICPUS" "$EXTRA"
    done
  done
done

echo "=== ALL DONE: $BASE ==="
