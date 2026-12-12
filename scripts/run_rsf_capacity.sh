#!/usr/bin/env bash
# scripts/run_rsf_capacity.sh — the Remote-SF capacity sweep, four arms.
#
# Answers "how many entries does the host Remote Snoop Filter have?" by the
# per-line vote: hold V victim lines on one socket-0 core, fill N OTHER lines
# from a second socket-0 core, re-read the victims.  A victim whose entry was
# reclaimed had to be back-invalidated first, so it refetches across CXL.mem
# ~5x slower than one that survived.
#
# WHY FOUR ARMS AND NOT ONE
#
#   hdm_2m      the measurement.  2 MiB pages => the fill is PA-contiguous =>
#               every set of a physically-indexed tracker fills uniformly =>
#               the transition is one way wide and the crossing is a NUMBER.
#   hdm_4k      the same ladder on 4 KiB pages.  This is not a spare copy: it
#               is the control for the claim above.  If the 4 KiB curve is a
#               ramp and the 2 MiB curve is a cliff, the old bracket was a
#               layout artifact.  If both are cliffs at the same N, the page
#               size never mattered and the smear has another cause.
#   dram_s1_2m  remote host DRAM.  Same socket, same fill size, same LLC
#               pressure, no Remote SF.  This is what rules out "a big fill
#               evicts the victim from the LLC" as the mechanism.
#   dram_s0_2m  local host DRAM.  Same, one UPI hop closer.
#   hdm_2m_sparse
#               THE SAME ARM AS hdm_2m, REACHED THROUGH FEWER LADDER STEPS.
#               Measured 2026-08-11: at a FIXED N = 262144 lines the eviction
#               rate is 4.1% when the ladder walks there through six
#               intermediate points and 44.5-46.9% when it jumps there
#               directly -- same binary, same buffer, same victim and fill
#               cores, same N.  A crossing point that moves 10x with the path
#               taken to reach it is not a property of the tracker, so this arm
#               is not a nicety: without it, any single number this sweep
#               reports is unfalsifiable.  Both HDM arms share one ladder for
#               every point they have in common.
#
# EVERY ARM SHARES ONE --slow-ns.  The tool's auto-threshold is
# hot + 0.6*(cold-hot), which is derived per arm and therefore lands somewhere
# different on HDM than on DRAM -- so the "% evicted" columns of two arms
# computed that way are not on the same scale and must not be plotted on one
# axis.  Fixing it makes them comparable; 400 ns sits between the ~184 ns
# survivor and the ~1000 ns CXL.mem refetch.
set -u

OUT=${OUT:-log/rsf_capacity_v2}
BIN=bin/dcoh_dir_probe
VIC_CPU=${VIC_CPU:-4}      # socket 0
FILL_CPU=${FILL_CPU:-5}    # socket 0, a different physical core
VICTIMS=${VICTIMS:-64}     # the tool caps at 64; more victims = finer vote
REPS=${REPS:-6}
SLOW_NS=${SLOW_NS:-400}

# Ladder in 64 B lines (16384 lines = 1.00 MiB exactly).  Dense through the
# 16-32 MiB region where the old 25%-threshold bracket (18.0-18.5 MiB) and the
# old 50% crossing (22.3 MiB) both live, coarse on either side.
SWEEP=0,65536,131072,196608,262144,294912,327680,360448,393216,458752,524288,655360,786432
# The history arm: THE SAME ENDPOINTS, four steps instead of thirteen.  Every N
# here also appears in SWEEP, so the two curves are compared point-for-point
# and the only difference is what was touched before each point.
SWEEP_SPARSE=0,262144,524288,786432
MAXN=800000                # 48.8 MiB => 25 x 2 MiB hugepages per arm

say(){ printf '\n\033[1;36m== %s\033[0m\n' "$*"; }
fail(){ printf '\033[1;31mFAIL: %s\033[0m\n' "$*" >&2; exit 1; }

[ "$(id -u)" -eq 0 ] || fail "needs root (pagemap, msr, mlock)"
[ -x "$BIN" ] || fail "$BIN missing — run 'make dcoh_dir_probe'"

# TRAP 11b: one CHA-PMON owner at a time, and this run streams HDM for minutes.
if ps -eo cmd | grep -Ev 'grep|run_rsf_capacity' | grep -qE 'bw_run|bw_sweep|coh_runner|cacheline_state_latency|flush_walk_probe|cha_hash_probe'; then
  ps -eo pid,cmd | grep -Ev 'grep|run_rsf_capacity' | grep -E 'bw_run|bw_sweep|coh_runner|cacheline_state_latency|flush_walk_probe|cha_hash_probe'
  fail "another experiment is running — it would contend for the CHA PMON and the HDM path"
fi

# TRAP 2: our own tools exit leaving the uncore freeze bit set, which makes
# every programmable uncore counter read a silent 0.  Always write it, never
# just check it — the bit reads 0 while the counters are still dead.
modprobe msr 2>/dev/null
wrmsr -p 0 0x2ff0 0  || fail "wrmsr freeze-clear failed on package 0"
wrmsr -p 32 0x2ff0 0 || fail "wrmsr freeze-clear failed on package 1"

# plat_buf_alloc FAILS rather than downgrading to 4 KiB, so a short pool is a
# hard stop here rather than a silently smeared curve.
need=$(( MAXN * 64 / 2097152 + 2 ))
for n in 0 1 2; do
  free=$(cat /sys/devices/system/node/node$n/hugepages/hugepages-2048kB/free_hugepages)
  [ "$free" -ge "$need" ] || fail "node$n has $free x 2MiB hugepages, need $need"
done

mkdir -p "$OUT"
say "out $OUT  victims=$VICTIMS reps=$REPS slow-ns=$SLOW_NS  need ${need}x2MiB/node"

# arm: <label> <node> <page> [ladder]
arm(){
  local label=$1 node=$2 page=$3 ladder=${4:-$SWEEP}
  say "$label — node $node, $page pages, $(tr ',' '\n' <<<"$ladder" | wc -l) points"
  $BIN --label "$label" --victim-node "$node" --fill-node "$node" \
       --victim-cpu "$VIC_CPU" --fill-cpu "$FILL_CPU" \
       --victims "$VICTIMS" --reps "$REPS" --max-lines "$MAXN" \
       --page "$page" --slow-ns "$SLOW_NS" --bi-pmon \
       --sweep "$ladder" 2>&1 | tee "$OUT/$label.log"
  [ "${PIPESTATUS[0]}" -eq 0 ] || fail "$label"
}

arm hdm_2m         2 2M
arm hdm_4k         2 4K
arm dram_s1_2m     1 2M
arm dram_s0_2m     0 2M
arm hdm_2m_sparse  2 2M "$SWEEP_SPARSE"

say "done — plot with (as NON-root, matplotlib is a --user install):"
echo "  python3 python/experiments/remote_sf/plot_rsf_capacity.py $OUT"
