#!/bin/bash
# path1 Phase 3 -- the DEVICE row: what does a DCOH cache HIT cost as the
# device drives its own load up?
#
# The twin of device_bw_lat's four cold rows.  Held inside the device's own
# 256 KiB host-memory cache, so the victim's read is a device cache hit rather
# than a trip across the link to host DRAM.
#
# Prerequisites, all mandatory:
#   * the FPGA is a SINGLETON -- `ps -ef | grep -E "coh_runner|tgen|bw_run|_probe"`
#     must be empty before this starts;
#   * the BAR must be armed: sudo setpci -s 0000:bd:00.1 COMMAND=0x006
#   * a quiet machine.  The device reads host DRAM through the same memory
#     controllers a host sweep uses, so a concurrent host experiment moves the
#     x axis of this one.
#
# Sizing (see src/experiments/device_bw_lat/README.md):
#   --ws-bytes 192K  = 3072 lines, 3/4 of the 4096-line DCOH cache
#   --victim-frac 0.8 -> victim 2457 lines, antagonist 615 lines
# The large victim fraction is deliberate: the cell lasts exactly one victim
# pass, because the RTL refuses PRESSURE combined with SERIALIZE.
set -u
cd "$(dirname "$0")/../../.."
TS=$(date +%Y%m%d_%H%M)
BASE=log/path1_bw_lat/device_${TS}
RATES="off,5,25,60,120,200,0"

sudo -n setpci -s 0000:bd:00.1 COMMAND=0x006

# SMOKE FIRST.  --hit has never run on this hardware: the antagonist in
# TGEN_MODE_PRESSURE, the warm pass, and the inverted iMC gate are all new, and
# a refusal or a wedged DCOH costs an FPGA window either way.  One cell, one
# rate, one rep -- it either prints a valid cell or it names what broke.
SMOKE=$BASE/smoke
mkdir -p "$BASE"          # tee cannot create the directory, and a failed tee
                          # silently empties the check below
echo "=== smoke: one cell of d__s0dram --hit ==="
sudo -n bin/device_bw_lat_probe --row d__s0dram --hit \
    --ws-bytes 196608 --victim-frac 0.8 --rates "off" --reps 1 \
    --out-dir "$SMOKE" 2>&1 | tee "$SMOKE.log" | tail -20
# Judge the RESULT, not the log.  The probe writes result.csv itself; the log
# is a tee and a tee can fail for reasons that say nothing about the cell.
sudo -n chown -R "$(id -un)" "$BASE" 2>/dev/null
if ! awk -F, 'NR>1 && $0 ~ /,1,/ {ok=1} END{exit !ok}' "$SMOKE/result.csv" 2>/dev/null; then
  echo "=== SMOKE DID NOT PRODUCE A VALID CELL -- stopping before the ladder."
  echo "=== Read $SMOKE/result.csv (column `valid`) before re-running."
  exit 1
fi
echo "=== smoke ok ==="
sync

# d__s0dram ONLY, deliberately.
#
# d__s1dram targets host DRAM on node 1 -- the socket DIMMA1 lives on -- and
# the probe refuses that row without --allow-dimma1-risk (CLAUDE.md).  This is
# the FIRST time --hit has ever touched hardware, so the smallest step that
# answers "does device cache-hit mode work at all" is the right one, and it
# needs no DIMMA1 exposure: the remote-socket row exercises exactly the same
# DCOH cache.  Whether to add d__s1dram is a separate decision, to be taken
# after this row has produced a valid curve.
for ROW in d__s0dram; do
  OUT=$BASE/$ROW
  echo "=== $ROW -> $OUT ==="
  sudo -n bin/device_bw_lat_probe --row $ROW --hit \
      --ws-bytes 196608 --victim-frac 0.8 \
      --rates "$RATES" --reps 3 \
      --out-dir "$OUT" 2>&1 | tee "$OUT.log" | grep -E "^\[cell|REFUSED|FAILED|invalid"
  sync
done
echo "=== ALL DONE: $BASE ==="
