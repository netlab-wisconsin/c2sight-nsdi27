#!/bin/bash
# scripts/hdm_device_smoke.sh - the guarded ladder before any device->HDM sweep.
# Author: Peichen Guo <pguo36@wisc.edu>
#
# WHY THIS EXISTS.  A device request at an HDM physical address must carry
# target_hdm=1 (a{r,w}user[5]).  Misdriving that bit wedges the DCOH MSHR, and
# only a power cycle recovers it - not a TGEN soft reset, not a DVSEC CXL
# reset, not a PCIe reset, not sysfs remove+rescan.
# So the capability is never exercised straight from a sweep: this ladder walks
# 1 op -> 64 lines -> 4 KiB open loop, and re-checks that the FSM came back to
# idle between every step.  If a step wedges, it wedges with one outstanding
# request instead of sixty million.
#
# The bit itself is not this script's business: bw_run derives it from the
# buffer's verified physical location (bw_buf_pa_within_node) and refuses any
# buffer it cannot prove is wholly inside the HDM node's window.  This script
# only controls HOW MUCH traffic is exposed to that path, and in what order.
#
# RUN WITH AN OPERATOR PRESENT.  If the ladder stops with DEVICE_READY=0 that
# survives `bin/tgen_test --reset-only`, the machine needs a physical power
# cycle before anything else touches the device.
#
# Usage: sudo bash scripts/hdm_device_smoke.sh [BDF]
set -u

BDF="${1:-0000:bd:00.1}"
BIN=bin/bw_run
LOGDIR="log/hdm_smoke_$(date +%Y%m%d_%H%M%S)"
mkdir -p "$LOGDIR"

say()  { printf '\n=== %s ===\n' "$*"; }
fail() { printf '\nSMOKE FAILED: %s\n' "$*"; exit 1; }

gate() {   # gate <label>
  if ! python3 scripts/dev_ready.py "$BDF"; then
    fail "$1: the TGEN FSM did not come back to idle.
  Try: sudo bin/tgen_test $BDF --reset-only
  If DEVICE_READY stays 0 through the whole ladder, POWER CYCLE the host
  before running anything else against this device."
  fi
}

say "preflight"
# One TGEN task FSM, one set of CLST counters, one uncore PMON freeze bit: a
# second driver corrupts both runs and can wedge the DCOH past every software
# recovery.  This is the cheap half of a power-cycle bet.
if pgrep -x bw_run >/dev/null || pgrep -x cacheline_state_l >/dev/null \
   || pgrep -x coh_runner >/dev/null || pgrep -x tgen_test >/dev/null; then
  fail "another process is already driving the shared hardware"
fi
setpci -s "$BDF" COMMAND=0x006 || fail "cannot arm the BAR"
gate "preflight"

common=(--actor device --target hdm --allow-device-hdm
        --hp 2M --max-times 262144 --csv "$LOGDIR/smoke.csv")

# EVERY HINT GETS ITS OWN LADDER, and that is the point rather than tidiness.
# `nc` (RdCurr) never allocates, so it exercises neither the HDM cache nor the
# DCOH's allocation path; `shared` (RdShared) and `owned` (RdOwn) do, at an HDM
# address, through state machines a passing `nc` ladder says nothing about.
# Walking each of them one request at a time first is the whole safety argument.
#
# WRITES GET THE SAME LADDER, SEPARATELY.  A passing read ladder says nothing
# about the write path: `wr:nc` is WOWrInvF (a posted write-invalidate that
# never allocates), `wr:owned` is RdOwnNoData followed by a Modified fill, and
# `wr:nc_push` is ItoMWr, which pushes the line at the HOST rather than the
# HDM.  Those are three more DCOH state machines and a different AXI channel
# (AW/W/B instead of AR/R), so they are walked one request at a time too.
# nc_push at an HDM address is the least-exercised combination in the whole
# matrix - it is deliberately last.
ladder() {   # ladder <dir> <hint>
  # THREE STATEMENTS, NOT ONE.  Under `set -u`, bash 5.2 makes every name in a
  # single `local` declaration unset FIRST and only then runs the assignments
  # left to right, so `local dir="$1" tag="$dir.$hint"` aborts the script with
  # "dir: unbound variable" before a single request is issued.  This is the
  # mandatory pre-sweep safety ladder for device->HDM work, so a shell-level
  # failure here is not cosmetic: it is the check that does not run.
  local dir="$1"
  local hint="$2"
  local tag="$dir.$hint"

  say "$tag - ONE serialized op at an HDM PA"
  step=$((step + 1))
  $BIN "${common[@]}" --dir "$dir" --hint "$hint" --setup none --ws-bytes 2M \
       --window-bytes 64 --loops 1 --serialize \
       --case "HDMSMOKE.$tag.1op" 2>&1 | tee "$LOGDIR/step${step}_${dir}_${hint}_1op.log"
  [ "${PIPESTATUS[0]}" -eq 0 ] || fail "$tag: 1 op"
  gate "after $tag 1 op"

  say "$tag - 64 serialized ops (one 4 KiB page of lines)"
  step=$((step + 1))
  $BIN "${common[@]}" --dir "$dir" --hint "$hint" --setup none --ws-bytes 2M \
       --window-bytes 4096 --loops 1 --serialize \
       --case "HDMSMOKE.$tag.64line" 2>&1 | tee "$LOGDIR/step${step}_${dir}_${hint}_64line.log"
  [ "${PIPESTATUS[0]}" -eq 0 ] || fail "$tag: 64 lines"
  gate "after $tag 64 lines"

  say "$tag - 4 KiB open loop, 100 passes, HDM-cache flush first"
  step=$((step + 1))
  $BIN "${common[@]}" --dir "$dir" --hint "$hint" --setup cold_hdm --ws-bytes 2M \
       --window-bytes 4096 --loops 100 --imc \
       --case "HDMSMOKE.$tag.openloop" 2>&1 | tee "$LOGDIR/step${step}_${dir}_${hint}_open.log"
  [ "${PIPESTATUS[0]}" -eq 0 ] || fail "$tag: open loop"
  gate "after $tag open loop"
}

step=0
for hint in nc shared owned; do
  ladder rd "$hint"
done
for hint in nc owned nc_push; do
  ladder wr "$hint"
done

# One large-window cell last. Not about the opcode - about the ALLOCATION path:
# every step above walks a 4 KiB window, and the sweep walks up to 64 MiB across
# a multi-chunk hugetlb buffer whose every chunk has to pass the PA proof.
say "final - 8 MiB open loop, rd nc, multi-chunk buffer"
$BIN "${common[@]}" --dir rd --hint nc --setup cold_hdm --ws-bytes 8M \
     --window-bytes 8M --loops 20 --imc \
     --case HDMSMOKE.rd.nc.8M 2>&1 | tee "$LOGDIR/step_final_rd_8M.log"
[ "${PIPESTATUS[0]}" -eq 0 ] || fail "final (8 MiB read)"
gate "after the 8 MiB read cell"

# The write twin of the same cell. Same argument as the read one - the multi-
# chunk allocation path - but it is the first time the WRITE path sees a buffer
# whose chunks are not one contiguous run, so it gets its own step.
say "final - 8 MiB open loop, wr nc, multi-chunk buffer"
$BIN "${common[@]}" --dir wr --hint nc --setup cold_hdm --ws-bytes 8M \
     --window-bytes 8M --loops 20 --imc \
     --case HDMSMOKE.wr.nc.8M 2>&1 | tee "$LOGDIR/step_final_wr_8M.log"
[ "${PIPESTATUS[0]}" -eq 0 ] || fail "final (8 MiB write)"
gate "after the 8 MiB write cell"

say "SMOKE PASSED"
echo "Three read hints (nc/shared/owned) and three write hints (nc/owned/nc_push)"
echo "each answered at 1 op, 64 ops and 4 KiB open loop, plus an 8 MiB multi-chunk"
echo "cell per direction, and the FSM returned to idle after every step."
echo "Logs: $LOGDIR"
echo
echo "Next (operator still present):"
echo "  sudo python3 python/bandwidth/bw_sweep.py --phase P2 --allow-device-hdm \\"
echo "       --out-dir log/bw_srcurve_p2 --no-plots"
