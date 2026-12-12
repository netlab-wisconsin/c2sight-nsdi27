#!/usr/bin/env bash
# run_hdm_hostdir.sh — Probe A/C: HDM holder matrix + same-home host-DRAM controls.
# Root + idle device. Output under log/. Usage: sudo ./python/experiments/remote_sf/run_hdm_hostdir.sh
# Env overrides: BDF (default 0000:bd:00.1), BUCKET (home-CHA bucket lines, 8), REPS (pmon reps, 6).
set -u
BDF=${BDF:-0000:bd:00.1}; BIN=./bin/cacheline_state_latency
BUCKET=${BUCKET:-8}; REPS=${REPS:-6}
TS=$(date +%Y%m%d_%H%M%S); OUT=log/events_verify/${TS}_hdm_hostdir
PY=python/experiments/remote_sf
die(){ echo "ERROR: $*" >&2; exit 1; }
[ -x "$BIN" ] || die "make tests first"; [ "$(id -u)" = 0 ] || die "run as root"
setpci -s "$BDF" COMMAND=0x006 || die "BAR enable failed"
run(){ local d="$OUT/$1"; shift; mkdir -p "$d"
  echo "== run $d : $*"; "$BIN" --bdf "$BDF" --pmon-cha-calib --cha-bucket "$BUCKET" \
       --pmon-reps "$REPS" --out-dir "$d" "$@" > "$d/run.log" 2>&1 \
       && grep -q "^PMON case=" "$d/run.log" && echo "  ok" || echo "  FAIL $d (see run.log)"; }
# --- HDM arm: device reads HDM line in each host-holder state ---
run HDM_I    --home HDM --start-node CXL --start-state I --op-node CXL --op R --dev-rd-hint shared
run HDM_S0S  --home HDM --start-node S0  --start-state S --op-node CXL --op R --s-construct two_core
run HDM_S1S  --home HDM --start-node S1  --start-state S --op-node CXL --op R --s-construct two_core
run HDM_S0M  --home HDM --start-node S0  --start-state M --op-node CXL --op R
run HDM_S1M  --home HDM --start-node S1  --start-state M --op-node CXL --op R
# --- same-home host-DRAM controls: cross-socket host reader, same holder ---
run DRAM_S0S --home S0 --start-node S0 --start-state S --op-node S1 --op R --s-construct two_core
run DRAM_S1S --home S1 --start-node S1 --start-state S --op-node S0 --op R --s-construct two_core
run DRAM_S0M --home S0 --start-node S0 --start-state M --op-node S1 --op R
run DRAM_S1M --home S1 --start-node S1 --start-state M --op-node S0 --op R
echo "DONE -> $OUT"
echo "next: sudo chown -R \$(id -un):\$(id -gn) $OUT"
echo "      cd $PY && python3 analyze_hdm_hostdir.py ../../$OUT | tee ../../$OUT/probe_ac.txt"
