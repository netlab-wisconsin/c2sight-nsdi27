#!/bin/bash
# path1 v3, DEVICE rows: what does one CXL.cache read of a line held M in a
# HOST core's L2 cost, as the device's own offered load rises?
#
# Design doc (the methodology authority):
#   doc/specs/2026-08-20-path1-l2-forward-bwlat-ds.zh.md
# Results owner:
#   doc/opened_issues/path1_bw_lat/README.md  (v3 section)
#
# THE SHAPE.  Port 1 is the serialized victim, port 0 is the load, and the
# host contributes two pools the device knows nothing about: a HOLDER pool
# that writes each victim line just before port 1 reaches it, and a RE-DIRTY
# pool that keeps port 0's small active set host-M at every rate rung.  Both
# placements come from --row (DBL_ROWS in
# src/experiments/device_bw_lat/device_bw_lat_probe.c), so this script names
# only the campaign's own choices.
#
# TWO HINT LINES PER ROW, AND THEY DIFFER ONLY IN WHAT PORT 1 DOES.
#   nc  RdCurr    -- no DCOH allocation
#   c   RdShared  -- the device takes a copy
# Port 0 is ALWAYS nc, whichever line is running: an allocating pressure
# engine would also fill the 256 KiB DCOH and the `c` line would be measuring
# DCOH pressure on top of the forwarding (ds §3.5, blind spot 9).
#
# BEFORE RUNNING (ds §7 step 0):
#   ps -ef | grep -E "coh_runner|tgen|bw_run|_probe"    -> empty (the FPGA is a
#                                                          singleton -- two
#                                                          processes wedge it)
#   sudo setpci -s 0000:bd:00.1 COMMAND=0x006           -> BAR armed
# (The DIMMA1 / d__hdm_db preconditions that used to be listed here are gone:
#  the host resets are the device's Device Bias implementation, and node-1 DRAM
#  is ordinary memory. --row d__hdm_db is still refused by the probe, but this
#  script never drives it.)
# d1_interD reads node-1 DRAM and the probe prints the DIMMA1 protocol for it.
#
# Usage:
#   sudo python/experiments/path1_bw_lat/run_p1_l2f_dev.sh
#   sudo python/experiments/path1_bw_lat/run_p1_l2f_dev.sh --smoke
#
# --smoke is ds §7 step 5: d1_interD, nc, --interf-group none, the `off` rung
# alone, 1 rep.  What it is for is G6 -- imc_cas_rd_per_op at the zero-load
# anchor -- which decides whether the device is really being served by a host
# core's L2 or is quietly reading DRAM.  The second half of that step (port 0
# unpaced, to find the real top of the x axis) is the `--ceiling` mode below:
# the single-port ceiling may be capped by snoop-response throughput rather
# than by the AXI handshake, and that number is not knowable in advance.
set -u
cd "$(dirname "$0")/../../.."

PROBE=bin/device_bw_lat_probe
CHECK=python/experiments/path1_bw_lat/check_p1_l2f.py
TS=$(date +%Y%m%d_%H%M)
BDF=${BDF:-0000:bd:00.1}

# NOTE: GRPS, not GROUPS -- see run_p1_l2f_host.sh; GROUPS is a bash
# special variable and an assignment to it is silently ignored.
GRPS="none unrel_rd unrel_wr inwin_rd inwin_wr"
RATES="off,25,50,100,200,300,0"
HINTS="nc shared"
ROWS="d1_interD d1_interCD"
REPS=3
MODE="${1:-full}"

# --max-windows caps a cell near 200 ms at its default 20000, which is what
# path2's device panels were taken with and therefore what the CAMPAIGN must
# keep.  The G6 witness is not a curve point, so the smoke buys a ~2 s window
# instead: the ratio it measures is time-invariant, but its counting error is
# not.
EXTRA=""
case "$MODE" in
  --smoke)   ROWS="d1_interD"; GRPS="none"; HINTS="nc"; RATES="off"
             REPS=1; EXTRA="--max-windows 200000"
             BASE=log/path1_bw_lat/l2f_dev_smoke_${TS} ;;
  --ceiling) ROWS="d1_interD"; GRPS="none"; HINTS="nc"; RATES="0"
             REPS=1; BASE=log/path1_bw_lat/l2f_dev_ceiling_${TS} ;;
  # Fill the Inter-D panel. Its four interference groups were never taken (the
  # probe used to refuse a host interferer pool on a node-1 row) and its `c`
  # baseline was discarded after another session drove the same device during
  # it. Nine invocations: nc x 4 groups, c x 5. Merge with the existing
  # d1_interD_nc_none directory at extract time.
  --fill-interD) ROWS="d1_interD"; BASE=log/path1_bw_lat/l2f_dev_fill_${TS} ;;
  *)         BASE=log/path1_bw_lat/l2f_dev_${TS} ;;
esac

# ---- exclusivity gate --------------------------------------------------
# The FPGA is a singleton (TGEN FSM / CLST / uncore PMON) and this box hosts
# more than one session. Two processes driving it corrupt both runs and have
# wedged it past every software reset. Three rules, all learned the hard way
# and all in project_shared_hw_exclusivity:
#   - match on `ps -eo comm=` against probe BINARY names, never on argv: a
#     pgrep -f pattern matches other WATCHERS too, and two watchers deadlock;
#   - hold an flock for the script's whole life, so a second copy exits at once
#     and the kernel releases the lock even on SIGKILL;
#   - require the rig to stay clear for a WHOLE WINDOW, not one sample -- the
#     other session's campaign is a loop and it is idle between invocations.
LOCK=/tmp/.p1_l2f_dev.lock
exec 9>"$LOCK" || exit 1
if ! flock -n 9; then
  echo "another copy of this script holds the lock; exiting"
  exit 0
fi

RIG_BINS='^(bw_run|device_bw_lat_probe|coh_runner|home_interf_probe|tgen_test|cacheline_state_latency)$'
CLEAR_S=${CLEAR_S:-60}      # the rig must stay clear this long
WAIT_MAX_S=${WAIT_MAX_S:-0} # 0 = wait forever
wait_for_rig() {
  local t0 clear=0 waited=0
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

echo "[bar] arming the PCIe COMMAND register (memory space + bus master)"
sudo -n setpci -s "$BDF" COMMAND=0x006

# The node-1 skip that used to live here is GONE (2026-08-20). It existed
# because the probe refused a host interferer pool on a node-1 row as a DIMMA1
# hazard. That hazard is void -- the host resets are the device's Device Bias
# implementation (doc/opened_issues/hdm_db_nc_host_reset.md) -- and the probe's
# refusal has been removed. Both device rows now run all five groups.

mkdir -p "$BASE"
for ROW in $ROWS; do
  for HINT in $HINTS; do
    for G in $GRPS; do
      # The CSV's `c` line is --hint shared; the directory keeps the paper's
      # name for it, because RdShared is a READ opcode and what the hint
      # actually selects is whether the device ALLOCATES.
      TAG=$([ "$HINT" = "shared" ] && echo c || echo nc)
      if [ "$MODE" = "--fill-interD" ] && [ "$TAG" = "nc" ] && [ "$G" = "none" ]; then
        echo "--- skip $ROW/$TAG/$G: already measured (l2f_dev_20260820_2347)"
        continue
      fi
      OUT=$BASE/${ROW}_${TAG}_${G}
      echo "=== $ROW hint=$TAG group=$G -> $OUT ==="
      IARGS=""
      [ "$G" != "none" ] && IARGS="--interf-group $G --interf-target 2.0"
      sudo -n $PROBE --bdf "$BDF" --row "$ROW" --out-dir "$OUT" \
          --hint "$HINT" --rates "$RATES" --reps "$REPS" \
          --duration-s 2.0 --cha-group prq $IARGS $EXTRA \
          2>&1 | tee "$OUT.log" | grep -E "^\[cell|^\[l2f|^\[interf|^\[buf|REFUSED|INVALID|DIMMA1"
      RC=${PIPESTATUS[0]}
      sync
      python3 "$CHECK" "$OUT" || true
      if [ "$RC" != "0" ]; then
        echo "STOP: $ROW/$TAG/$G exited $RC"
        exit "$RC"
      fi
    done
  done
done
echo "=== ALL DONE: $BASE ==="
