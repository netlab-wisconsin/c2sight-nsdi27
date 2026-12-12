#!/usr/bin/env bash
# Bucket 4 — Device-internal DCOH (events 18, 19; 15/16 verdicts).
# Device-only corners (op_node=CXL), timed in the FPGA frame. First calibrates the
# device clock (pld_clock_calib), then drives the sweeper over the device corner
# list (no --cha-bucket/--pmon-cha-calib: device-frame latency, host-CHA PMON is
# the blind spot — kept only for the boundary check). Then runs analyze_bucket4.py.
#
# HARDWARE-GATED: aborts if another hardware user is alive. Run alone.
set -euo pipefail
cd "$(dirname "$0")/../.."                      # -> repo root

BDF="${BDF:-0000:bd:00.1}"
OUT="log/events_verify/$(date +%Y%m%d)_bucket4"

for n in cacheline_state_latency tor_residency_probe coh_runner cha_monitor \
         cha_mon pld_clock_calib tgen_test tgen_run; do
  if pgrep -x "$n" >/dev/null 2>&1; then
    echo "ABORT: '$n' is running — another hardware user is active. Not starting." >&2
    exit 1
  fi
done

mkdir -p "$OUT"

# ---- device-frame clock calibration (global-contract artifact) ----
echo "== Bucket 4: PLD clock calibration =="
sudo setpci -s "$BDF" COMMAND=0x006 >/dev/null 2>&1 || true
sudo bin/pld_clock_calib --bdf "$BDF" --trials 12 --window-ms 100 \
  | tee "$OUT/clock_state.txt" || echo "WARN: pld_clock_calib failed (continuing)"

# Device-only corners (FPGA frame). nc=non-caching, shared/owned=caching install.
#   f1 HDM.CXL_I.CXL_R-shared  first-touch caching read (install)
#   f0 HDM.CXL_I.CXL_R-nc      first-touch non-caching  (no install)  <- event-19/18 base
#   fE HDM.CXL_I.CXL_R-owned   install in E (stability)
#   hS/hE/hM HDM.CXL_{S,E,M}.CXL_R-nc  self-held read across states (event 18 floor; 15 null)
#   wE/wM HDM.CXL_{E,M}.CXL_W-owned    self-held HDM write (event 18 commit)
#   d1 S1.CXL_I.CXL_R-shared   DRAM install (= T_fill + T_dir)
#   d0 S1.CXL_I.CXL_R-nc       DRAM non-caching
CASES="HDM.CXL_I.CXL_R-shared,HDM.CXL_I.CXL_R-nc,HDM.CXL_I.CXL_R-owned,HDM.CXL_S.CXL_R-nc,HDM.CXL_E.CXL_R-nc,HDM.CXL_M.CXL_R-nc,HDM.CXL_E.CXL_W-owned,HDM.CXL_M.CXL_W-owned,S1.CXL_I.CXL_R-shared,S1.CXL_I.CXL_R-nc"

echo "== Bucket 4 sweep -> $OUT =="
sudo python3 python/experiments/cacheline_latency/cacheline_state_lat_sweep.py \
  --case "$CASES" \
  --pmon-reps 6 --dev-tests 16 --iters 64 \
  --bdf "$BDF" --out-dir "$OUT"

sudo chown -R "$(id -un):$(id -gn)" "$OUT" 2>/dev/null || true

RUN="$(ls -dt "$OUT"/cacheline_state_lat_* 2>/dev/null | head -1)"
[ -n "$RUN" ] || { echo "ERROR: no run dir produced under $OUT" >&2; exit 1; }
cp -f "$OUT/clock_state.txt" "$RUN/clock_state.txt" 2>/dev/null || true
echo "== analyzing $RUN =="
python3 python/experiments/latency_breakdown/analyze_bucket4.py "$RUN"
echo "== Bucket 4 complete: $RUN =="
