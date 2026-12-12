#!/bin/bash
# dcoh_set_assoc: how many lines of ONE host snoop-filter set can the DCOH
# (the vendor CXL IP's host-memory cache) hold at the same time?
#
# Design doc:   doc/specs/2026-08-24-dcoh-set-assoc-ds.zh.md  -- the authority
# Results:      doc/opened_issues/dcoh_set_assoc/README.md
# Experiment:   src/experiments/dcoh_set_assoc/README.md
#
# THE SHAPE, in one paragraph (ds §3).  One invocation drives the device's
# port 0 around a walker family of exactly 2^k lines that all live in the SAME
# host SF set -- same CHA X, same PA[16:6] -- and reads CHA X's PRQ insert rate
# per device op.  If the DCOH can hold all 2^k lines, a lap costs one insert
# per op (the compulsory miss) or none at all once they are resident; if it
# cannot, every lap re-misses AND sends a CleanEvict, and the ratio goes to 2.
# Sweeping k = 0..8 brackets N*, the largest family the DCOH holds.  The whole
# point is §1.1: N* < 26 means the device physically CANNOT fill a 25-way host
# SF set, and ldir_sf_busy's `alloc.dev(victim)` cell is not constructible.
#
# WHAT THIS SCRIPT IS NOT.  It is not an ldir_sf_busy campaign and its rows
# must never be mixed with one (ds §10 item 9): `press_release` is `assoc`,
# G14 is recorded and not judged, and extract_sfb.py must not be pointed at
# log/dcoh_set_assoc/.
#
# Usage -- REFRESH SUDO, THEN RUN AS YOURSELF (sudo drops your variables):
#   sudo -v && python/experiments/dcoh_set_assoc/run_assoc.sh --calib  # lists + G7 + CHA X, no cell
#   sudo -v && python/experiments/dcoh_set_assoc/run_assoc.sh --smoke  # 1 round, k in 0 2 4, RdShared
#   sudo -v && python/experiments/dcoh_set_assoc/run_assoc.sh          # the main matrix (ds §4)
#   sudo -v && KS="4 5" HINTS=RdShared ROUNDS=3 RUNGS="0 25" \
#       python/experiments/dcoh_set_assoc/run_assoc.sh --extra         # ds §4 addendum 1 (E6)
#   sudo -v && BAND=1 KS="3 4 5" RELS=diff \
#       python/experiments/dcoh_set_assoc/run_assoc.sh --extra         # ds §4 addendum 2
#
# KNOBS (all optional):
#   CHA_X=<n>     pin CHA X.  Unset = one --calib-only run picks it and every
#                 invocation below is then pinned to THAT slice -- the k ladder
#                 is only a ladder if every rung sits in the same SF set.
#   BAND=<Y>      --same-set-band, the exact set inside set-half 1 (default 0)
#   KS="0 1 .. 8" the arena ladder, as exponents
#   HINTS="RdShared RdOwn"     port 0's CXL.cache intent
#   RUNGS="0 10"  port 0's Mop/s rungs.  Rung 0 IS the PRQ ambient baseline and
#                 ds §5.2 subtracts it, so never drop it.
#   ROUNDS=3      how many times the WHOLE ladder is walked.  This is the ds
#                 §4 rep axis and it is deliberately the OUTERMOST loop: three
#                 reps taken back to back inside one k could not tell a cliff
#                 from a drift.
#   PASSES=1,4,5  the PMON passes (1 base, 4 sf_state, 5 PRQ witness)
set -u
cd "$(dirname "$0")/../../.."

if [ "$(id -u)" = 0 ] && [ -z "${SUDO_ENV_OK:-}" ]; then
  echo "NOTE: running as root.  KS / HINTS / ROUNDS / CHA_X set in front of a"
  echo "      plain \`sudo\` WERE DROPPED.  Re-run as"
  echo "        sudo -v && VARS=... python/experiments/dcoh_set_assoc/run_assoc.sh"
  echo "      Continuing in 10 s -- Ctrl-C now if that is not what you meant."
  sleep 10
fi

PROBE=bin/home_interf_probe
TS=$(date +%Y%m%d_%H%M)
MODE="${1:-full}"
BDF="${BDF:-0000:bd:00.1}"
M2_LOG="${M2_LOG:-log/smoke/tgen_walk_shadow_20260823_091452.txt}"
M3_DIR="${M3_DIR:-log/device_cha_set_walker/20260823_092110_m3}"
MAP="${MAP:-log/cha_hash_verify/full64_20260822_032209/addr_map.txt}"

# THE ROW IS NOT A KNOB (ds §3.1).  The device's SF entries exist only in the
# snoop filter of the socket the device attaches to, so home MUST be LS; and
# the host probe is here only to give dev_ops_per_s a denominator, which is
# why the row is the HOST-probe one and port 1 is never armed.
ROW=sfb_intraC
# The IP's build parameter, read out of the .ip file and RECORDED (ds §8).  N*
# is a property of a geometry, and the geometry is a build option.
SLICES="${SLICES:-$(grep -A 3 'parameterId="NUM_OF_SLICES"' \
  fpga/cxl_monitor/intel_rtile_cxl_top_0_ed/intel_rtile_cxl_top_cxltyp2_ed.ip \
  | grep -oP '(?<=<ipxact:value>)[0-9]+' | head -1)}"

BAND="${BAND:-0}"
RELS="${RELS:-same}"
# ds §4's phases: the quick campaign's, because `ins/op` is a RATIO of two
# rates measured in one 0.5 s window and G-G (three rounds, range <= 0.15) is
# what prices its noise.  ldir_sf_busy's "quick PMON columns may not reach a
# figure" rule is about pooling LATENCY samples and does not transfer.
SOLO_S=0.25; WARMUP_S=0.25; WINDOW_S=0.5; RECOV_S=0.25

case "$MODE" in
  --calib) KS="${KS:-3}"; HINTS="${HINTS:-RdShared}"; ROUNDS=1
           RUNGS="${RUNGS:-0}"; PASSES="${PASSES:-1}"
           BASE="${BASE:-log/dcoh_set_assoc/calib_${TS}}" ;;
  --smoke) KS="${KS:-0 2 4}"; HINTS="${HINTS:-RdShared}"; ROUNDS="${ROUNDS:-1}"
           RUNGS="${RUNGS:-0 10}"; PASSES="${PASSES:-5}"
           BASE="${BASE:-log/dcoh_set_assoc/smoke_${TS}}" ;;
  --extra) KS="${KS:?--extra needs KS=}"; HINTS="${HINTS:-RdShared}"
           ROUNDS="${ROUNDS:-3}"; RUNGS="${RUNGS:-0 10}"
           PASSES="${PASSES:-1,4,5}"
           BASE="${BASE:-log/dcoh_set_assoc/extra_${TS}}" ;;
  full)    KS="${KS:-0 1 2 3 4 5 6 7 8}"; HINTS="${HINTS:-RdShared RdOwn}"
           ROUNDS="${ROUNDS:-3}"; RUNGS="${RUNGS:-0 10}"
           PASSES="${PASSES:-1,4,5}"
           BASE="${BASE:-log/dcoh_set_assoc/assoc_${TS}}" ;;
  *) echo "usage: $0 [--calib|--smoke|--extra|full]"; exit 2 ;;
esac

# ---- exclusivity (ds §9 item 1) ------------------------------------------
# Two locks and a clear WINDOW, copied from run_sfb_dev.sh because they guard
# the same three singletons: the traffic generator's FSM, the CLST monitor's
# static counters, and -- the one that bites hardest -- the uncore PMON.
# plat_cha_program() REPROGRAMS EVERY CHA BOX ON BOTH SOCKETS and the global
# freeze bit (MSR 0x2ff0) is package-scoped, so "I will use a different CHA"
# is not isolation: a second probe silently re-programs this one's counters
# and opens its shutter mid-window.  Waiting is the only correct behaviour.
LOCK=log/dcoh_set_assoc/.script.lock
RIGLOCK=log/gdir_bw_lat/.rig.lock          # the box-wide lock the others take
RIG_BINS='^(bw_run|device_bw_lat_p|coh_runner|home_interf_pro|tgen_test|tgen_walk_shado|walker_probe|cacheline_state|host_bw_lat_pro|host_hdm_bw_lat|sf_evict_ack_pr|sf_knee_lifetim)$'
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
mkdir -p "$(dirname "$LOCK")"
exec 9>"$LOCK" || exit 1
flock -n 9 || { echo "another copy of this script holds the lock; exiting"; exit 0; }
mkdir -p "$(dirname "$RIGLOCK")"
exec 8>"$RIGLOCK" || exit 1
if ! flock -n 8; then echo "[rig] another run holds $RIGLOCK -- waiting"; flock 8; fi
echo "[rig] rig lock acquired (pid $$)"
wait_for_rig || exit 1

# ---- hygiene (ds §9) ------------------------------------------------------
AS_FOUND=$(sudo -n rdmsr -a 0x1a4 | sort -u | tr '\n' ' ')
echo "[msr] 0x1a4 as-found: $AS_FOUND"
TENANTS=$(ps -eo comm= | grep -E "$RIG_BINS" | sort -u | tr '\n' ' ')
echo "[ps] rig binaries running: ${TENANTS:-(none)}"
FREE_GB=$(df -BG --output=avail log | tail -1 | tr -dc '0-9')
if [ "${FREE_GB:-0}" -lt 10 ]; then
  echo "REFUSED: less than 10 GB free on log/ -- the sample sink will not arm."
  exit 1
fi
for f in "$MAP" "$M2_LOG" "$M3_DIR"; do
  [ -e "$f" ] || { echo "REFUSED: $f does not exist (MAP= / M2_LOG= / M3_DIR= to re-point)"; exit 1; }
done
[ -n "$SLICES" ] || { echo "REFUSED: NUM_OF_SLICES not found in the .ip -- pass SLICES=<n> (ds §8)"; exit 1; }
echo "[map] $MAP"; echo "[ip] NUM_OF_SLICES=$SLICES"
sudo -n setpci -s "$BDF" COMMAND=0x0146
echo "[bar] $BDF COMMAND=$(setpci -s "$BDF" COMMAND)"
HP1G=/sys/devices/system/node/node1/hugepages/hugepages-1048576kB
if [ "$(cat $HP1G/free_hugepages)" -lt 1 ]; then
  echo 2 | sudo -n tee $HP1G/nr_hugepages >/dev/null; sleep 2
fi
echo "[hugepages] node 1 1 GiB: $(cat $HP1G/nr_hugepages) reserved, $(cat $HP1G/free_hugepages) free"

mkdir -p "$BASE"

# ---- one invocation -------------------------------------------------------
# $1 out-dir  $2 hint  $3 arena lines  $4 rungs  $5 extra flags
run_cell() {
  local out="$1" hint="$2" lines="$3" rungs="$4"; shift 4
  sudo -n $PROBE --row "$ROW" --out-dir "$out" \
      --walk-map "$MAP" --bdf "$BDF" --m2-log "$M2_LOG" --m3-dir "$M3_DIR" \
      --press-sf alloc --victim-owner dev --press-site home \
      --press-release assoc \
      --dev-hint "$hint" \
      --arena-lines "$lines" --arena-band-k 1 --same-set-band "$BAND" \
      --num-of-slices "$SLICES" \
      ${CHA_X:+--cha-x "$CHA_X"} \
      --cha-rel "$RELS" --pmon-passes "$PASSES" \
      --victim-targets "$rungs" --reps 1 \
      --solo-s "$SOLO_S" --warmup-s "$WARMUP_S" \
      --sample-window-s "$WINDOW_S" --recovery-s "$RECOV_S" \
      --campaign quick --strict "$@" \
      2>&1 | tee "$out.log" \
      | grep -E "^\[cell|^\[sfb|^\[cfg|^\[plan\] this|^\[row|REFUSED|WARN|warn|strict"
  return "${PIPESTATUS[0]}"
}

# ---- step 0: PIN CHA X ----------------------------------------------------
# `auto` picks the slice with the most lines in THIS allocation, so two
# invocations can land on two different slices -- and then the k ladder is not
# a ladder, it is nine unrelated families.  One --calib-only run picks, every
# rung below is pinned to what it picked, and the manifest of every run says
# which slice the number belongs to (ds §10 item 1).
if [ -z "${CHA_X:-}" ]; then
  echo "=== step 0: picking CHA X (--calib-only) ==="
  run_cell "$BASE/calib_chax" "RdShared" 8 "0" --calib-only
  CHA_X=$(grep -oP '(?<="cha_x": )[0-9]+' "$BASE/calib_chax/manifest.json" | head -1)
  [ -n "$CHA_X" ] || { echo "REFUSED: could not read cha_x from the calibration manifest"; exit 1; }
  echo "[cha] pinned CHA X = $CHA_X for the whole campaign"
fi
[ "$MODE" = "--calib" ] && { echo "=== DONE (calibration only): $BASE, CHA X = $CHA_X ==="; exit 0; }

# ---- the matrix (ds §4): round -> k ascending -> hint ---------------------
RC=0
for round in $(seq 1 "$ROUNDS"); do
  for k in $KS; do
    LINES=$((1 << k))
    for hint in $HINTS; do
      OUT="$BASE/r${round}__${hint}__k${k}"
      echo "=== round $round  k=$k ($LINES lines)  hint=$hint  CHA X=$CHA_X" \
           "band=$BAND  rungs=\"$RUNGS\"  passes=$PASSES -> $OUT ==="
      run_cell "$OUT" "$hint" "$LINES" "$RUNGS"
      RC=$?
      sync
      echo "--- round $round k=$k $hint exit $RC ---"
      # THREE KINDS OF NON-ZERO, and only one of them stops the campaign.
      #
      #   rc 3   --strict saw a gate bit somewhere in this invocation's six
      #          cells.  That is PER-CELL information: gate_flags is in the
      #          CSV and analyze_assoc.py marks those rows `invalid` (ds §5.3).
      #          Nine rungs x two hints x three rounds is 54 invocations, and
      #          stopping the ladder because one rung's rate gate fired would
      #          throw away every rung after it -- including the ones that
      #          bracket N*.
      #   k > m_full  the set constraint leaves only so many free bits inside
      #          the 1 GiB window, so the ladder simply ENDS (ds §3.2): the
      #          rung is `absent`, not failed, and the round moves on.
      #   anything else  the run never started -- a refusal, a missing map, a
      #          disarmed BAR.  ds §4 wants that fixed before the next rung.
      if [ "$RC" = "3" ]; then
        echo "[gate] round $round k=$k $hint set a gate bit (--strict rc 3)."
        echo "       Kept: the cells are in the CSV and analyze_assoc.py"
        echo "       reads gate_flags per row (ds §5.3)."
        RC=0
      elif [ "$RC" != "0" ]; then
        if grep -q "but the family has" "$OUT.log" 2>/dev/null; then
          echo "[absent] k=$k is above m_full for this family -- recorded as"
          echo "         absent (ds §3.2) and the ladder stops here this round."
          RC=0; break
        fi
        echo "STOP: round $round k=$k $hint exited $RC.  Fix the cause; do not run on."
        break 3
      fi
    done
  done
done

echo "[msr] 0x1a4 after: $(sudo -n rdmsr -a 0x1a4 | sort -u | tr '\n' ' ') (as-found: $AS_FOUND)"
# The uncore freeze the tools can leave behind (project memory: the 0x2ff0
# gotcha).  Clearing it costs nothing and a leaked freeze makes the NEXT
# session's perf read zeros for reasons it cannot see.
sudo -n wrmsr -p 0 0x2ff0 0 2>/dev/null; sudo -n wrmsr -p 32 0x2ff0 0 2>/dev/null
echo "[bmc] $(sudo -n ipmitool sel list 2>/dev/null | tail -2 | tr '\n' ';')"
echo "=== DONE: $BASE (rc $RC) ==="
echo
echo "Next:  python3 python/experiments/dcoh_set_assoc/analyze_assoc.py $BASE"
exit "$RC"
