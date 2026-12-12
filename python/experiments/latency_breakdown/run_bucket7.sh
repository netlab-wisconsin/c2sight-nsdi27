#!/usr/bin/env bash
# run_bucket7.sh — event-14 CXL link-delay corner driver (Bucket 7).
#
# Runs the fixed event-14 corner set through cacheline_state_latency --trace so
# analyze_bucket7.py can cut REQ (TGEN issue -> CLST install beat) and RET
# (beat -> TGEN complete) in the 400 MHz FPGA frame, then bundle-subtract the
# host service to isolate the CXL.cache link+R-Tile round trip.
#
# Usage:
#   sudo python-free:  sudo bash run_bucket7.sh <out_dir> [tests] [iters]
#   e.g. census:  sudo bash run_bucket7.sh log/events_verify/20260706_bucket7/census 8 64
#        run:     sudo bash run_bucket7.sh log/events_verify/20260706_bucket7/run   16 64
#
# NOTE: the unified trace (REQ/RET source) is captured in clst_phase, whose op
# count = min(--iters, 64 lines/page). So ITERS drives how many device reads get
# traced (~half produce an install beat; the rest self-hit). TESTS drives only
# the separate timed-latency phase (median_ns cross-check). Use ITERS=64.
#
# Each corner lands in <out_dir>/<corner-dir>/ (own dir so the hint suffix is
# kept — case_name() drops it from the trace filename). Pre-flight follows the
# repo recipe: contention gate, BAR enable, freeze-MSR clear; the binary's
# --freq-pin on handles per-op core pinning + turbo ramp.
set -u

BDF=0000:bd:00.1
BIN=./bin/cacheline_state_latency
OUT=${1:?need out_dir}
TESTS=${2:-8}
ITERS=${3:-64}   # drives traced-op count (min(iters,64)); see header note
# S1 requester core for the host clean-S anchor: distinct from keeper (cpu_s1=32)
# and its two_core cosharer (34) so it snoops instead of hitting L1 (memory:
# project_diagonal_corner_opcpu_fix).
OP_CPU_S1=36

die(){ echo "FATAL: $*" >&2; exit 1; }

# ---- pre-flight ----------------------------------------------------------
echo "== pre-flight =="
BUSY=$(pgrep -af 'cacheline_state_latency|imc_cas|coh_runner|clst_monitor|tgen|cha_mon|tor_residency|dcoh_dir' | grep -v $$ | grep -v 'run_bucket7')
[ -n "$BUSY" ] && die "hardware busy:
$BUSY"
[ -x "$BIN" ] || die "missing $BIN (run: make cacheline_state_latency)"
setpci -s $BDF COMMAND=0x006 || die "BAR enable failed"
echo "BAR COMMAND now: $(setpci -s $BDF COMMAND)"
wrmsr -p 0 0x2ff0 0 2>/dev/null; wrmsr -p 32 0x2ff0 0 2>/dev/null
mkdir -p "$OUT"
echo "out_dir=$OUT tests=$TESTS iters=$ITERS"

# ---- corner set ----------------------------------------------------------
# name|extra flags (home/op/trace/freq-pin/out-dir added per corner)
run_corner(){
  local name="$1"; shift
  local dir="$OUT/$name"
  mkdir -p "$dir"
  echo "== corner $name =="
  # shellcheck disable=SC2086
  $BIN --home S1 --op-node "$OPNODE" --op R \
       --start-node "$SN" --start-state "$SS" \
       "$@" \
       --tests "$TESTS" --iters "$ITERS" --trace --freq-pin on \
       --bdf "$BDF" --out-dir "$dir" 2>&1 | tail -6
}

# Consistent S1-LOCAL matrix (device on S1, home S1) so the only axis that moves
# is data-source / caching. The link is isolated INSIDE the device frame:
#   link_rt ~= (device -nc SF-hit) - (device -nc self-hit D_int)   [no host anchor]
# because a host-core anchor mis-estimates the device's home service (census
# 2026-07-06: device DRAM-vs-forward penalty ~2x the host core's).
#
# --- DRAM-source device reads (nobody holds it -> SF miss -> DRAM) ---
OPNODE=CXL SN=S1 SS=I run_corner "S1.S1_I.CXL_R-nc"     --dev-rd-hint nc      # link + DRAM host, no install
OPNODE=CXL SN=S1 SS=I run_corner "S1.S1_I.CXL_R-shared" --dev-rd-hint shared  # + install (RdShared)
OPNODE=CXL SN=S1 SS=I run_corner "S1.S1_I.CXL_R-owned"  --dev-rd-hint owned   # + install (RdOwn)
# --- SF-hit device reads (S1 host cores hold Shared -> sibling forward, min host) ---
OPNODE=CXL SN=S1 SS=S run_corner "S1.S1_S.CXL_R-nc"     --dev-rd-hint nc     --s-construct two_core  # link + MIN host, no install  (KEY)
OPNODE=CXL SN=S1 SS=S run_corner "S1.S1_S.CXL_R-shared" --dev-rd-hint shared --s-construct two_core  # + install
# --- device self-hit control (device holds S, re-reads -> D_int, NO link) ---
OPNODE=CXL SN=CXL SS=S run_corner "S1.CXL_S.CXL_R-nc"   --dev-rd-hint nc

# --- host anchors (pure host ops; host TSC frame; document the host-vs-device
#     home-service asymmetry, NOT used as the device host_service proxy) ---
OPNODE=S1 SN=S1 SS=I run_corner "S1.S1_I.S1_R"
OPNODE=S1 SN=S1 SS=S run_corner "S1.S1_S.S1_R" --s-construct two_core --op-cpu "$OP_CPU_S1"

# ---- cleanup -------------------------------------------------------------
wrmsr -p 0 0x2ff0 0 2>/dev/null; wrmsr -p 32 0x2ff0 0 2>/dev/null
# hand the sudo-created run dir back to the invoking user so the (non-root)
# analyzer can write <out>/analysis/.
[ -n "${SUDO_USER:-}" ] && chown -R "$SUDO_USER":"$(id -gn "$SUDO_USER")" "$OUT" 2>/dev/null
echo "== done. analyze: python3 python/experiments/latency_breakdown/analyze_bucket7.py $OUT =="
