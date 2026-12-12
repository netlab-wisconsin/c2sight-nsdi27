#!/usr/bin/env bash
# Phase C — the three controls that turn Experiment B's headline from a
# latency signature into a mechanism.
#
#   C1  host-footprint THRESHOLD ladder. B only has two host arms (2 and
#       4 MiB/core) and they differ in everything at once. This walks
#       1 -> 8 MiB/core at the two device windows that matter (256 KiB = pure
#       DCOH hit, 4 MiB = pure miss) and finds where the effect starts. The
#       prediction, if the mechanism is host L2 eviction churn, is a knee at
#       the 2 MiB L2 edge and nothing below it.
#
#   C2  PLACEMENT. Same 4 MiB/core pressure, moved two ways:
#         far socket   cpus 0-31 + dram:0 -- no socket-1 SF, LLC or iMC load
#         far memory   cpus 32-63 + dram:0 -- socket-1 SF and LLC load kept,
#                      the DRAM traffic moved off the device's socket
#       Together they separate "the device's socket got busy" from "the
#       device's socket's memory got busy".
#
#   C3  THE WITNESS. perf on the CXL.cache H2D request channel counts the
#       snoops the host actually sends to the device, per device op. C3a
#       repeats the pilot properly; C3b walks the device-window axis, where the
#       back-invalidation model predicts snoops/op tracks how many lines the
#       device is holding.
#
# NO `set -e`. Every step is a separate device session and any one of them can
# be refused by preflight_exclusive() if someone else takes the BAR -- which is
# exactly what happened on the first attempt. Aborting the script there would
# throw away the steps that could still have run, so each step records its own
# rc and the script reports a roll-up at the end.
#
# Usage:  sudo bash python/experiments/sf_cliff_two_sided/run_phase_c.sh <OUT_DIR>
set -uo pipefail
OUT="${1:?usage: run_phase_c.sh <out-dir>}"
BDF="${BDF:-0000:bd:00.1}"
SWEEP=python/experiments/sf_cliff_two_sided/dev_victim_sweep.py
WITNESS=python/experiments/sf_cliff_two_sided/h2d_snoop_witness.py
declare -a RESULTS=()

step () {           # step <name> <logfile> <cmd...>
    local name="$1" log="$2"; shift 2
    echo "### $name"
    setpci -s "$BDF" COMMAND=0x006 || true
    "$@" > "$log" 2>&1
    local rc=$?
    RESULTS+=("$name rc=$rc")
    echo "    $name rc=$rc  (log: $log)"
    if [ $rc -ne 0 ]; then tail -6 "$log"; fi
    python3 scripts/dev_ready.py "$BDF" || true
}

step C1_hostf "$OUT/C1_hostf.log" \
  python3 "$SWEEP" --reps 2 --label hostf \
    --hints shared,nc --windows 262144,4194304 \
    --host-fs 1048576,2097152,2621440,3145728,4194304,8388608 \
    --out-dir "$OUT/C1_hostf"

step C2a_farsock "$OUT/C2a_farsock.log" \
  python3 "$SWEEP" --reps 2 --label farsock \
    --hints shared --windows 262144 --host-fs 4194304 \
    --host-cpus 0-31 --host-target dram:0 \
    --out-dir "$OUT/C2a_farsock"

step C2b_farmem "$OUT/C2b_farmem.log" \
  python3 "$SWEEP" --reps 2 --label farmem \
    --hints shared --windows 262144 --host-fs 4194304 \
    --host-cpus 32-63 --host-target dram:0 \
    --out-dir "$OUT/C2b_farmem"

step C3a_h2d "$OUT/C3a_h2d.log" \
  python3 "$WITNESS" --hint shared --window 262144 --mode lat \
    --host-fs 2097152,4194304 --reps 3 \
    --out-dir "$OUT/C3a_h2d"

for W in 65536 1048576 4194304; do
  step "C3b_h2d_w${W}" "$OUT/C3b_h2d_w${W}.log" \
    python3 "$WITNESS" --hint shared --window "$W" --mode lat \
      --host-fs 4194304 --reps 2 \
      --out-dir "$OUT/C3b_h2d_w${W}"
done

echo
echo "=== phase C roll-up ==="
printf '%s\n' "${RESULTS[@]}"
python3 scripts/dev_ready.py "$BDF" || true
echo "PHASE_C_DONE $OUT"
