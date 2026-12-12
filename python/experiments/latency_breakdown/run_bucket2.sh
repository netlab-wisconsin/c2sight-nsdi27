#!/usr/bin/env bash
# Bucket 2 — Home memory path (events 4, 7, 9, 26 + the event-9 count gate).
# Drives the existing cacheline_state_lat sweeper over the five-corner SF probe
# + local/remote OSB controls + the I-state DRAM-read base + a dirty-M count
# cross-check, home-CHA-localized (--cha-bucket + --pmon-cha-calib) so the iMC /
# OSB / SF counters are clean per-op. Then runs analyze_bucket2.py.
#
# HARDWARE-GATED: aborts if another hardware user is alive. Run alone.
set -euo pipefail
cd "$(dirname "$0")/../.."                      # -> repo root

BDF="${BDF:-0000:bd:00.1}"
OUT="log/events_verify/$(date +%Y%m%d)_bucket2"

# ---- exclusivity gate (do not collide with another PMON/device user) ----
for n in cacheline_state_latency tor_residency_probe coh_runner cha_monitor \
         cha_mon pld_clock_calib tgen_test tgen_run; do
  if pgrep -x "$n" >/dev/null 2>&1; then
    echo "ABORT: '$n' is running — another hardware user is active. Not starting." >&2
    exit 1
  fi
done

mkdir -p "$OUT"

# Five-corner SF probe (a,b,c,d,e) + controls (L,R) + dirty-M count check (mM).
# nc keeps device reads non-caching so install (T_fill) does not confound H_dram.
#   a S1.S1_S.CXL_R-nc  device, SF hit  (same socket)
#   b S1.S1_I.CXL_R-nc  device, SF miss (I -> DRAM)
#   c S0.S0_S.CXL_R-nc  device, SF hit  (far socket)
#   d S1.S1_S.S1_R      host,   SF hit  (cache forward, ~r_llc; NOT a DRAM read)
#   e S1.S1_I.S1_R      host,   SF miss (I -> DRAM)  == event-9 DRAM-read base
#   L S0.S0_I.S0_R      host,   local-home read  (OSB fires)
#   R S1.S0_I.S0_R      host,   remote-home read (no OSB)
#   mM S1.CXL_M.S1_R    host read of device-M    (skips the iMC read; count check)
CASES="S1.S1_S.CXL_R-nc,S1.S1_I.CXL_R-nc,S0.S0_S.CXL_R-nc,S1.S1_S.S1_R,S1.S1_I.S1_R,S0.S0_I.S0_R,S1.S0_I.S0_R,S1.CXL_M.S1_R"

echo "== Bucket 2 sweep -> $OUT =="
sudo python3 python/experiments/cacheline_latency/cacheline_state_lat_sweep.py \
  --case "$CASES" \
  --cha-bucket 8 --pmon-cha-calib --pmon-reps 15 \
  --tests 32 --dev-tests 16 --iters 64 \
  --bdf "$BDF" --out-dir "$OUT"

# the sweep ran as root -> hand the artifacts back to the user
sudo chown -R "$(id -un):$(id -gn)" "$OUT" 2>/dev/null || true

RUN="$(ls -dt "$OUT"/cacheline_state_lat_* 2>/dev/null | head -1)"
[ -n "$RUN" ] || { echo "ERROR: no run dir produced under $OUT" >&2; exit 1; }
echo "== analyzing $RUN =="
python3 python/experiments/latency_breakdown/analyze_bucket2.py "$RUN"
echo "== Bucket 2 complete: $RUN =="
