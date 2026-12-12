#!/usr/bin/env bash
# run_hdm_dir_phases.sh — hardware reruns for the device-HDM-directory study.
# Covers Resolution-plan Phases 2.3 / 3 / 4 of doc/opened_issues/device_hdm_directory.md.
#
# REQUIRES: root + an IDLE FPGA/CXL device (no other process on the device, the CLST
#           monitor, or the freeze MSR). Build first: `make tests`.
# OUTPUT:   under log/ only (per CLAUDE.md). Hand-pick into results/ yourself.
# RUN FROM: repo root, e.g.  sudo ./python/experiments/latency_breakdown/run_hdm_dir_phases.sh phase23
#
# Usage: sudo ./python/experiments/latency_breakdown/run_hdm_dir_phases.sh [phase23|phase4|all]
#   phase23 : Phase 2.3 + 3 — 8 phase-stamped control corners, single page, I/S/M
#             holder matrix. THIS is the one that finalizes the per-op verdict.
#   phase4  : Phase 4 — eviction sweep (within one page; see the 64-line CEILING note).
#   all     : both.
#
# Env overrides: BDF (default 0000:bd:00.1), ITERS (default 8 lines/corner).
set -u

BDF=${BDF:-0000:bd:00.1}
ITERS=${ITERS:-8}
BIN=./bin/cacheline_state_latency
PY=python/experiments/latency_breakdown
ROOT=log/events_verify
# date is fine here (this is a shell script the user runs, not a workflow):
TS=$(date +%Y%m%d_%H%M%S)

die(){ echo "ERROR: $*" >&2; exit 1; }
[ -x "$BIN" ]      || die "missing $BIN — run 'make tests' from repo root first"
[ "$(id -u)" = 0 ] || die "must run as root (sudo) — MMIO/pagemap/msr need it"

enable_bar(){
  # The PCIe COMMAND reg must have Memory-Space + Bus-Master set or all MMIO is
  # silently dropped; a PCIe reset clears it, so re-arm before each phase.
  setpci -s "$BDF" COMMAND=0x006 || die "setpci BAR enable failed (BDF $BDF?)"
  echo "  BAR COMMAND now = 0x$(setpci -s "$BDF" COMMAND)"
}

# run one corner: $1=out dir, rest=cacheline_state_latency flags
run_corner(){
  local out="$1"; shift; mkdir -p "$out"
  echo "  run $(basename "$out") : $*"
  if "$BIN" --home HDM --trace --bdf "$BDF" --iters "$ITERS" --out-dir "$out" "$@" \
        > "$out/run.log" 2>&1; then
    grep -q "^PHASES case=" "$out/run.log" && echo "    ok (PHASES stamped)" \
      || echo "    ok (WARN: no PHASES line — old binary? rebuild)"
  else
    echo "    FAIL — see $out/run.log"; tail -3 "$out/run.log" | sed 's/^/      /'
  fi
}

phase23(){
  local OUT="$ROOT/${TS}_hdm_perop"
  echo "== Phase 2.3 + 3: phase-stamped single-page controls -> $OUT (iters=$ITERS) =="
  enable_bar
  # fresh device reads (I)
  run_corner "$OUT/f_I_nc"     --start-node CXL --start-state I --op-node CXL --op R --dev-rd-hint nc     --tests 1
  run_corner "$OUT/f_I_shared" --start-node CXL --start-state I --op-node CXL --op R --dev-rd-hint shared --tests 1
  # host-built shared, device read (S; socket 0 vs 1)
  run_corner "$OUT/s0_S"       --start-node S0  --start-state S --op-node CXL --op R --dev-rd-hint nc     --tests 1
  run_corner "$OUT/s1_S"       --start-node S1  --start-state S --op-node CXL --op R --dev-rd-hint nc     --tests 1
  # host-built modified, device read (M; the AW->AR writeback corner)
  run_corner "$OUT/s0_M"       --start-node S0  --start-state M --op-node CXL --op R --dev-rd-hint nc     --tests 1
  run_corner "$OUT/s1_M"       --start-node S1  --start-state M --op-node CXL --op R --dev-rd-hint nc     --tests 1
  # device-built state, host read (uses host_win windows)
  run_corner "$OUT/cxlS_s0r"   --start-node CXL --start-state S --op-node S0  --op R                      --tests 1
  run_corner "$OUT/cxlE_s0r"   --start-node CXL --start-state E --op-node S0  --op R                      --tests 1

  echo "== analyze (phase column should now read control/seed/measure, not '?') =="
  ( cd "$PY" && python3 analyze_hdm_perop.py --run "../../$OUT" ) | tee "$OUT/perop_analysis.txt"
  ( cd "$PY" && python3 hdm_perop_summary.py "../../$OUT" )
  echo
  echo "ACCEPTANCE: in each corner look at the MEASURE-phase op(s) only:"
  echo "  - same-line multi-AR in 'measure' tied to host-copy state (I<S<M) -> keeps H-inline-hidden"
  echo "  - extra ARs only in control/seed, or AW->AR only on M -> favors H-none/H-onchip"
  echo "Results in $OUT (perop_analysis.txt + chart/hdm_perop_brief.md)."
}

phase4(){
  local OUT="$ROOT/${TS}_hdm_evict"
  echo "== Phase 4: eviction sweep -> $OUT =="
  echo "   CEILING: clst_phase traces ONE page (<=64 lines); --multi-page does NOT"
  echo "   extend the trace. This sweeps --iters within 64 lines. To push PAST the"
  echo "   DCOH residency beyond 64 lines, clst_phase needs a multi-page trace"
  echo "   extension (code task) — not done here. If no knee shows by 64 lines,"
  echo "   conclude DCOH residency >= 64 lines and defer to that code change."
  enable_bar
  for N in 8 16 32 64; do
    ITERS="$N" run_corner "$OUT/lines_$N" \
      --start-node CXL --start-state M --op-node CXL --op R --dev-rd-hint nc --tests 1
  done
  echo "== analyze (watch O_AR/O_AW and any delayed same-line AW outside 'measure') =="
  for N in 8 16 32 64; do
    echo "== lines_$N =="; ( cd "$PY" && python3 analyze_hdm_perop.py "../../$OUT/lines_$N" )
  done | tee "$OUT/evict_analysis.txt"
  echo "Results in $OUT/evict_analysis.txt."
}

case "${1:-all}" in
  phase23) phase23 ;;
  phase4)  phase4 ;;
  all)     phase23; phase4 ;;
  *)       die "usage: sudo $0 [phase23|phase4|all]" ;;
esac
echo "DONE. Review under $ROOT/${TS}_*  — then hand-pick good runs into results/."
