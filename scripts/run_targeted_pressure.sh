#!/usr/bin/env bash
# Run the targeted-pressure bandwidth campaign end to end.
#
# Implements doc/specs/2026-08-08-bw-targeted-pressure-replan.md, in the
# priority order of its §9: P0 (the core-forward family and its baselines),
# then P1 (contention + the remaining source corners), then P2 (writes and the
# initial-state repeats).
#
# Phase order is deliberate.  P0 contains the smallest, highest-value cells and
# the baselines every later comparison is read against, so a run that is cut
# short still leaves a self-contained result rather than a set of corners with
# nothing to compare them to.
#
# PRECONDITION - EXCLUSIVE HARDWARE ACCESS.  There is one TGEN task FSM, one set
# of CLST counters and one uncore PMON freeze bit on this box.  bw_sweep.py
# refuses to start if another process is driving any of them; do not override
# that with --force-shared unless you know why.
#
# Usage: bash scripts/run_targeted_pressure.sh [outdir] [phases]
#   phases: any of "p0 p1 p2" (default: all three)
set -u

OUT=${1:-log/bw_targeted_pressure_$(date +%Y%m%d_%H%M%S)}
PHASES=${2:-"p0 p1 p2"}
BDF=0000:bd:00.1
SWEEP="python3 python/bandwidth/bw_sweep.py --bdf $BDF --out-dir $OUT --pmon"

# Every path below is repo-relative, so refuse to run from anywhere else rather
# than half-succeeding with a confusing "no such file".
if [ ! -x bin/bw_run ] || [ ! -f python/bandwidth/bw_sweep.py ]; then
    echo "[run] FATAL: run this from the repository root (bin/bw_run not found)."
    exit 2
fi

mkdir -p "$OUT"
echo "[run] out-dir $OUT"
echo "[run] phases  $PHASES"

# Leave the machine as we found it even on Ctrl-C or a kill. The PMON global
# freeze in particular is machine-wide: left set, every later perf-uncore read
# on this box silently returns 0, which is the single most confusing failure
# mode in this repo.
cleanup() {
    sudo wrmsr -p 0 0x2ff0 0 2>/dev/null
    sudo wrmsr -p 32 0x2ff0 0 2>/dev/null
}
trap 'echo "[run] interrupted - clearing the PMON freeze"; cleanup; exit 130' INT TERM
trap cleanup EXIT

# The PMON global freeze survives a crashed tool and silently zeroes every
# later uncore read on the machine, so clear it before anything starts.
sudo wrmsr -p 0 0x2ff0 0 2>/dev/null
sudo wrmsr -p 32 0x2ff0 0 2>/dev/null
sudo setpci -s $BDF COMMAND=0x006 >/dev/null 2>&1

health() {
    # A wedged generator turns every later cell into garbage, so check between
    # phases rather than discovering it in the analysis.
    #
    # Uses the READ-ONLY register check, not `tgen_test`: tgen_test is a smoke
    # test that DRIVES the generator, so using it as a health probe launches a
    # task on the very device whose health is in doubt, and its output format
    # differs between the healthy and wedged paths - which makes grepping it
    # unreliable in exactly the case that matters.
    sudo python3 scripts/dev_ready.py $BDF --quiet
}

if ! health; then
    echo "[run] WARNING: DEVICE_READY is not 1 before we start. Escalating."
    sudo ./bin/tgen_test $BDF --reset-only >"$OUT/pre_reset.log" 2>&1
    sudo setpci -s $BDF COMMAND=0x006 >/dev/null 2>&1
    sleep 3
    if ! health; then
        echo "[run] FATAL: device still wedged after the reset ladder."
        echo "[run] This needs a POWER CYCLE. Stopping."
        exit 1
    fi
fi
echo "[run] device healthy"

run_phase() {
    local name=$1 cases=$2
    echo "[run] ===== $name : $cases"
    # PIPESTATUS, not $?: piping into tee makes $? the status of TEE, so a
    # sweeper that REFUSED to start (exit 2 from the exclusivity preflight)
    # would look like a clean run that simply measured nothing.
    $SWEEP --cases "$cases" --no-plots 2>&1 | tee -a "$OUT/sweep_${name}.log"
    local rc=${PIPESTATUS[0]}
    if [ "$rc" -eq 2 ]; then
        echo "[run] FATAL: bw_sweep refused to start (another process is driving"
        echo "[run] the hardware). Stopping rather than corrupting both runs."
        exit 2
    fi
    [ "$rc" -ne 0 ] && echo "[run] WARNING: phase $name exited rc=$rc"
    if ! health; then
        echo "[run] device wedged after $name -> reset ladder"
        sudo ./bin/tgen_test $BDF --reset-only >>"$OUT/reset_${name}.log" 2>&1
        sudo setpci -s $BDF COMMAND=0x006 >/dev/null 2>&1
        sleep 3
        health || echo "[run] WARNING: still wedged; later phases will be garbage"
    fi
}

for p in $PHASES; do
  case $p in
    p0)
      # Baselines first: every later verdict is "corner vs baseline", and a
      # baseline measured in a different session is not a control.
      run_phase p0 "B.S1,B8.S1,BW.S1,A1.,A4.,A2." ;;
    p1)
      run_phase p1 "A3.,A5.,A8."
      echo "[run] ===== p1 : contention (C1 C1b C2 C3 C4)"
      python3 python/bandwidth/bw_contention.py --bdf $BDF \
          --out-dir "$OUT/contention" --reps 3 2>&1 | tee -a "$OUT/contention.log"
      crc=${PIPESTATUS[0]}
      [ "$crc" -eq 2 ] && { echo "[run] FATAL: bw_contention refused to start"; exit 2; }
      [ "$crc" -ne 0 ] && echo "[run] WARNING: contention exited rc=$crc"
      ;;
    p2)
      run_phase p2 "W1,W2,W3,A1r,A3r" ;;
    *) echo "[run] unknown phase $p" ;;
  esac
done

# Plot as NON-root: matplotlib is a --user install, so a sudo-launched plot step
# dies with ModuleNotFoundError.
if [ -f "$OUT/bw.csv" ]; then
    # plot_bw.py draws the size ladders; plot_targeted.py draws the corner
    # groups, which plot_bw.py does not know about and silently skips.
    python3 python/bandwidth/plot_bw.py --csv "$OUT/bw.csv" \
        --out-dir "$OUT/plots" 2>&1 | tail -3
    python3 python/bandwidth/plot_targeted.py --csv "$OUT/bw.csv" \
        --out-dir "$OUT/plots" 2>&1 | tail -5
    python3 python/bandwidth/analyze_targeted.py --csv "$OUT/bw.csv" \
        --out "$OUT/analysis.md"
fi

echo "[run] DONE -> $OUT"     # the EXIT trap clears the PMON freeze
