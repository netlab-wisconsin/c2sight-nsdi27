#!/usr/bin/env bash
# run_sf_snc_compare.sh — one command, run it once per BIOS state.
#
# THE QUESTION (doc/opened_issues/local_sf_capacity_cross_rig.md):
#   The local-SF capacity probe cliffs on host-2 at 3.0 MB/CHA and
#   does NOT cliff on host-3 even at 5.0 MB/CHA touched — 75x to
#   1200x fewer SF_EVICTIONs at the same per-CHA load.  The silicon is
#   identical (same SKU, stepping, L2/L3 ways and sets, 32 CHAs/socket), so
#   the cause is in the five things that differ: SNC, SMT, microcode, BIOS,
#   kernel.  SNC is the one we can toggle, and mnode2 is the rig that can be
#   rebooted safely because it has no CXL device attached.
#
# HOW TO USE — run this TWICE on mnode2, changing ONE BIOS knob in between:
#
#   1) as-is (SNC on):        sudo bash scripts/run_sf_snc_compare.sh
#   2) reboot into BIOS, set SNC = Disable, change NOTHING ELSE
#      (X13: Advanced -> Chipset -> North Bridge -> Uncore Config -> SNC)
#   3) again (SNC off):       sudo bash scripts/run_sf_snc_compare.sh
#
# It detects the SNC state itself and names the output directory accordingly,
# so the two runs cannot overwrite each other.  Each run prints its own
# verdict at the end; send both.
#
#   STILL cliffs with SNC off -> SNC is irrelevant, the cause is
#                                microcode / BIOS / SMT / kernel.
#   NO cliff with SNC off     -> SNC itself changes SF behaviour, not just
#                                the CHA divisor.
#
# ~15 min per run.  Needs root (MSRs, mlock, pagemap).  Does NOT touch the
# FPGA and does not need one.
set -euo pipefail

cd "$(dirname "$0")/.."
REPO=$PWD

# ---- guards ---------------------------------------------------------------
[ "$(id -u)" -eq 0 ] || { echo "run me under sudo (MSRs + mlock)"; exit 1; }

if pgrep -x re_local_sf_capacity >/dev/null 2>&1 \
   || pgrep -x host_ws_knee_probe >/dev/null 2>&1 \
   || pgrep -x coh_runner >/dev/null 2>&1 \
   || pgrep -x bw_run >/dev/null 2>&1; then
  echo "REFUSED: another experiment is already running:"; pgrep -a -x \
    're_local_sf_capacity|host_ws_knee_probe|coh_runner|bw_run' || true
  exit 1
fi

modprobe msr 2>/dev/null || true

# ---- detect the BIOS state and the right target node ----------------------
# The node to put every buffer on is the NUMA node of package 1's first cpu.
# With SNC on that is a 16-CHA cluster (node 2 on this box); with SNC off it
# is the whole socket (node 1).  Deriving it beats hard-coding it, because
# the whole point of this script is that the topology changes underneath it.
NODE=$(lscpu -p=CPU,SOCKET,NODE | grep -v '^#' | awk -F, '$2==1{print $3; exit}')
NNODES=$(ls -d /sys/devices/system/node/node* 2>/dev/null | wc -l)
SMT=$(cat /sys/devices/system/cpu/smt/active 2>/dev/null || echo '?')
CPUS_IN_NODE=$(lscpu -p=CPU,NODE | grep -v '^#' | awk -F, -v n="$NODE" '$2==n{print $1}' | wc -l)

# 4 cpu-carrying NUMA nodes on a 2-socket box == SNC enabled.
NCPU_NODES=$(lscpu -p=NODE | grep -v '^#' | sort -u | wc -l)
if [ "$NCPU_NODES" -ge 4 ]; then SNC=on; else SNC=off; fi

# Holder cpu: a cpu of the target node, and NOT its first one (the socket's
# first core carries kernel/IRQ ambient worth 5-10 points of survival —
# host_sf_capacity.md s7).  Index 13 reproduces the historical cpu 45 in both
# BIOS states on this box.
HOLDER=$(lscpu -p=CPU,NODE | grep -v '^#' | awk -F, -v n="$NODE" '$2==n{print $1}' \
         | sed -n '14p')
[ -n "$HOLDER" ] || HOLDER=$(lscpu -p=CPU,NODE | grep -v '^#' \
         | awk -F, -v n="$NODE" '$2==n{print $1}' | tail -1)

TS=$(date +%Y%m%d_%H%M%S)
OUT=$REPO/log/sf_snc_compare/$(hostname)_snc-${SNC}_${TS}

echo "=============================================================="
echo " host        $(hostname)   kernel $(uname -r)"
echo " SNC         $SNC   (${NCPU_NODES} cpu-carrying NUMA nodes, ${NNODES} total)"
echo " SMT         $SMT"
echo " target node $NODE   (${CPUS_IN_NODE} cpus)   holder cpu $HOLDER"
echo " out         $OUT"
echo "=============================================================="

mkdir -p "$OUT"

# ---- 0. rig identity, so the run is self-describing -----------------------
bash scripts/rig_identity.sh > "$OUT/rig_identity.txt" 2>&1 || true

# ---- 1. build ------------------------------------------------------------
make -s re_local_sf_capacity

# ---- 2. the ladder -------------------------------------------------------
# IDENTICAL to the mnode3 run of 2026-08-17 so the two are comparable:
# 24 rungs to 160 MiB, 5 reps, all four arms.  160 MiB is 2x what the
# touched-footprint model needs to cliff with 32 CHAs, and 3.3x with 16.
LADDER=0,8M,16M,24M,32M,40M,48M,56M,64M,72M,80M,84M,88M,92M,96M,100M,104M,108M,112M,116M,120M,128M,144M,160M

echo; echo "--- e-only ladder (about 12 min) ---"
bin/re_local_sf_capacity --mode e-only \
  --node "$NODE" --socket 1 --holder-cpu "$HOLDER" \
  --e-steps "$LADDER" --reps 5 \
  --label "$(hostname)_snc${SNC}" \
  --out-dir "$OUT/e_only"

# ---- 3. how many CHAs actually carry this node's addresses ---------------
# This is the divisor for every per-CHA number, and it is exactly what SNC
# changes, so it is MEASURED in both states rather than assumed.
echo; echo "--- cha-dist (about 2 min) ---"
bin/re_local_sf_capacity --mode cha-dist \
  --node "$NODE" --socket 1 --holder-cpu "$HOLDER" \
  --cha-steps 0,64M,96M,128M,160M --reps 5 --ctrl main \
  --label "$(hostname)_snc${SNC}_chadist" \
  --out-dir "$OUT/cha_dist"

# ---- 4. verdict ----------------------------------------------------------
echo; echo "=============================================================="
python3 python/re/analyze_sf_snc_compare.py "$OUT" | tee "$OUT/verdict.txt"
echo "=============================================================="
echo
echo "results in $OUT"
echo "send back:  $OUT/verdict.txt  and  $OUT/rig_identity.txt"
echo "(the full CSVs are $OUT/e_only/csv/ and $OUT/cha_dist/csv/)"
