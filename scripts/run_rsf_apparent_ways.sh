#!/usr/bin/env bash
# scripts/run_rsf_apparent_ways.sh — the RSF apparent-way campaign, one click.
#
# Implements doc/specs/done/2026-08-16-rsf-apparent-ways-ds.zh.md:
#   Stage A — the stride footprint sweep (does the RSF crossing move with
#             observed PA bucket coverage?)
#   Stage B — the reset-gated conflict-group shrink (apparent ways; starts
#             with the reset gate, the shrink comes after the gate passes).
# Every arm is one `bin/re_rsf_probe` --out-dir; the analyzer
# (python/re/analyze_rsf_ways.py) merges the arm CSVs into the stage and
# suite verdicts and runs as the INVOKING user (matplotlib is a --user
# install).
#
# usage: sudo ./scripts/run_rsf_apparent_ways.sh [smoke|stride|reset-gate|victim-scan|attack|conflict|full]
#
#   smoke       build + HDM stride1/2 + DRAM stride1/2, reps 3 (Stage A first
#               round; the §8 step-4 stop check)
#   stride      Stage A full set: strides 1/2/4/8/3/17 + the A/B/A repeat,
#               reps 7
#   reset-gate  Stage B 64-victim batch reset gate smoke (HDM arm + DRAM
#               twin; batch_reset_failed does NOT stop — the scan follows)
#   victim-scan Stage B single-victim reset stability scan (spec §4.4)
#   attack      victim-scan + fixed attack sets, no shrink (spec §4.5);
#               reuses an existing scan CSV in the same run dir
#   conflict    4-stable-target conflict shrink   [implemented after the
#               attack gate passes — spec §8 step 10]
#   full        Stage A + scan + attack + 16-target shrink  [same]
#
# RUN_DIR=<dir> reuses an existing run dir (a second stage can continue where
# the first left off, e.g. the attack mode over a manual victim scan).
#
# Output: doc/writing/appendix/bg_spr_coherence/re_tests/results/<ts>_rsf_apparent_ways/
#   README.md manifest.json              provenance + environment snapshot
#   stage_a_stride/<label>/              per-arm out-dirs (report.txt, csv/,
#                                         raw/, per-arm manifest)
#   stage_b_reset_gate/<label>/
#   stage_b_victim_scan/hdm_scan/
#   stage_b_attack/<label>/
#   stage_b_conflict/                    (the Stage B step, later)
#   verdict.json summary.md              the analyzer's suite verdict
set -u

MODE=${1:-smoke}
REPO=$(cd "$(dirname "$0")/.." && pwd)
cd "$REPO"
BIN=bin/re_rsf_probe
ANALYZER=python/re/analyze_rsf_ways.py
RESULTS=doc/writing/appendix/bg_spr_coherence/re_tests/results
TS=$(date +%Y%m%d_%H%M%S)
RUN=${RUN_DIR:-$RESULTS/${TS}_rsf_apparent_ways}

# Topology defaults (spec §2): remote socket 0 caches, home/device socket 1.
VIC_CPU=${VIC_CPU:-4}
FILL_CPU=${FILL_CPU:-5}
VICTIMS=${VICTIMS:-64}
SLOW_NS=${SLOW_NS:-400}          # fixed threshold: 184 ns survivor < 400 < ~1000 ns refetch
MAXN=${MAXN:-786432}             # 48 MiB touched, the spec's aggregate size
SWEEP=0,65536,131072,196608,262144,294912,327680,360448,393216,458752,524288,655360,786432
DRAM_NODE=${DRAM_NODE:-1}        # the spec's remote host-DRAM control home
RESET_LINES=${RESET_LINES:-1572864}   # 96 MiB reset pool

case "$MODE" in
  smoke)       REPS=${REPS:-3}; STRIDES="1 2";     ABA=""; GATE=0; SCAN=0; ATTACK=0; CONFLICT=0 ;;
  stride)      REPS=${REPS:-7}; STRIDES="1 2 4 8 3 17"; ABA=1; GATE=0; SCAN=0; ATTACK=0; CONFLICT=0 ;;
  reset-gate)  REPS=${REPS:-7}; STRIDES="";        ABA=""; GATE=1; SCAN=0; ATTACK=0; CONFLICT=0 ;;
  victim-scan) REPS="-"; STRIDES=""; GATE=0; SCAN=1; ATTACK=0; CONFLICT=0 ;;
  attack)      REPS="-"; STRIDES=""; GATE=0; SCAN=1; ATTACK=1; CONFLICT=0 ;;
  conflict)    REPS="-"; STRIDES=""; GATE=0; SCAN=0; ATTACK=0; CONFLICT=1; CTARGETS=${CTARGETS:-4} ;;
  full)        REPS="-"; STRIDES=""; GATE=0; SCAN=0; ATTACK=0; CONFLICT=1; CTARGETS=${CTARGETS:-16} ;;
  *) fail "usage: $0 [smoke|stride|reset-gate|victim-scan|attack|conflict|full]" ;;
esac

say(){ printf '\n\033[1;36m== %s\033[0m\n' "$*"; }
fail(){ printf '\033[1;31mFAIL: %s\033[0m\n' "$*" >&2; exit 1; }

[ "$(id -u)" -eq 0 ] || fail "needs root (pagemap, msr, mlock, wrmsr) — run with sudo"
make re_rsf_probe >/dev/null || fail "build failed"

# HDM node: the CXL target_node first, else a CPU-less node with memory.
HDM=$(cat /sys/bus/cxl/devices/region*/target_node 2>/dev/null | head -n1)
if [ -z "$HDM" ]; then
  for n in /sys/devices/system/node/node*; do
    [ -s "$n/cpulist" ] || continue
    [ -z "$(cat "$n/cpulist")" ] || continue
    mem=$(awk '/MemTotal/{print $2}' "$n/meminfo" 2>/dev/null)
    if [ -n "$mem" ] && [ "$mem" -gt 0 ]; then HDM=${n##*node}; break; fi
  done
fi
[ -n "$HDM" ] || fail "no CXL HDM node found — device off bus or not enumerated"

# TRAP 11b: one experiment / one CHA-PMON owner at a time (the FPGA is a
# singleton and this run streams HDM for minutes).
if ps -eo cmd | grep -Ev 'grep|run_rsf_apparent_ways' | grep -qE \
     'coh_runner|re_cache_geom_probe|re_local_sf|re_rsf|bw_run|bw_sweep|dcoh_dir_probe|cacheline_state_latency|flush_walk_probe|cha_hash_probe|tgen_test|clst_mon|coh_matrix'; then
  ps -eo pid,cmd | grep -Ev 'grep|run_rsf_apparent_ways' | grep -E \
     'coh_runner|re_cache_geom_probe|re_local_sf|re_rsf|bw_run|bw_sweep|dcoh_dir_probe|cacheline_state_latency|flush_walk_probe|cha_hash_probe|tgen_test|clst_mon|coh_matrix'
  fail "another experiment is running — it would contend for the CHA PMON and the SF state"
fi

# TRAP 2: our tools exit leaving the uncore freeze bit set, which silences
# every programmable uncore counter. Always write it, never just check it.
modprobe msr 2>/dev/null
wrmsr -p 0 0x2ff0 0  || fail "wrmsr freeze-clear failed on package 0"
wrmsr -p 32 0x2ff0 0 || fail "wrmsr freeze-clear failed on package 1"

# Hugepages: plat_buf_alloc hard-fails on a short pool (no silent 4K
# downgrade), so a short pool is a hard stop here too. Peak per node = the
# largest single arm (stride 17: MAXN*17*64 B; the attack's stride_8 pool is
# 384 MiB) + the reset pool (gate/scan/attack modes).
peak_stride=1
for s in $STRIDES; do [ "$s" -gt "$peak_stride" ] && peak_stride=$s; done
fill_bytes=$((MAXN * peak_stride * 64))
{ [ "$ATTACK" -eq 1 ] || [ "$CONFLICT" -eq 1 ]; } && [ $((786432 * 8 * 64)) -gt "$fill_bytes" ] && fill_bytes=$((786432 * 8 * 64))
reset_bytes=0
{ [ "$GATE" -eq 1 ] || [ "$SCAN" -eq 1 ] || [ "$CONFLICT" -eq 1 ]; } && reset_bytes=$((RESET_LINES * 64))
need=$(( (fill_bytes + reset_bytes + 2097151) / 2097152 + 2 ))
for n in "$HDM" "$DRAM_NODE"; do
  g2=/sys/devices/system/node/node$n/hugepages/hugepages-2048kB
  [ -d "$g2" ] || fail "node$n has no 2MiB hugepage control"
  free=$(cat "$g2/free_hugepages")
  if [ "$free" -lt "$need" ]; then
    say "node$n: $free free 2MiB pages < $need — reserving"
    echo "$need" > "$g2/nr_hugepages" 2>/dev/null || true
    free=$(cat "$g2/free_hugepages")
    [ "$free" -ge "$need" ] || fail "node$n has $free free 2MiB pages, need $need — reserve with: echo $need > $g2/nr_hugepages"
  fi
done

mkdir -p "$RUN/stage_a_stride" "$RUN/stage_b_reset_gate" "$RUN/stage_b_victim_scan" "$RUN/stage_b_attack" "$RUN/stage_b_conflict"
say "run dir $RUN   mode=$MODE  hdm_node=$HDM  reps=$REPS  slow-ns=$SLOW_NS"

# arm_a <label> <node> <stride> <victim-cpu> <fill-cpu>  — one Stage A sweep.
# --max-footprint-lines covers the span exactly, per the spec's §3.3 commands.
arm_a(){
  local label=$1 node=$2 stride=$3 vic=$4 fill=$5
  local out=$RUN/stage_a_stride/$label
  say "$label — node $node, stride $stride"
  $BIN --capacity --label "$label" --victim-node "$node" --fill-node "$node" \
       --victim-cpu "$vic" --fill-cpu "$fill" \
       --victims "$VICTIMS" --reps "$REPS" --page 2M --slow-ns "$SLOW_NS" \
       --bi-pmon --fill-stride-lines "$stride" \
       --max-lines "$MAXN" --max-footprint-lines $((MAXN * stride)) \
       --sweep "$SWEEP" --out-dir "$out"
  [ $? -eq 0 ] || fail "$label run failed"
}

# gate_arm <label> <node> — one Stage B reset-gate home (HDM main / DRAM twin).
gate_arm(){
  local label=$1 node=$2
  local out=$RUN/stage_b_reset_gate/$label
  say "$label — node $node, reset gate"
  $BIN --ways-reset-gate --rsf-reset saturate --label "$label" \
       --victim-node "$node" --fill-node "$node" \
       --victim-cpu "$VIC_CPU" --fill-cpu "$FILL_CPU" \
       --victims "$VICTIMS" --reps "$REPS" --page 2M --slow-ns "$SLOW_NS" \
       --bi-pmon --fill-stride-lines 1 \
       --max-lines "$MAXN" --reset-lines "$RESET_LINES" \
       --reset-page 2M --reset-clflush 1 \
       --out-dir "$out"
  [ $? -eq 0 ] || fail "$label run failed"
}

if [ -n "$STRIDES" ]; then
  for s in $STRIDES; do arm_a "hdm_stride$s" "$HDM" "$s" "$VIC_CPU" "$FILL_CPU"; done
  for s in $STRIDES; do arm_a "dram_stride$s" "$DRAM_NODE" "$s" "$VIC_CPU" "$FILL_CPU"; done
  [ -n "$ABA" ] && arm_a "hdm_stride1_b" "$HDM" 1 "$VIC_CPU" "$FILL_CPU"
  # The spec's optional local/device-socket HDM twin (§3.3): it should NOT
  # show the remote-RSF cap; LOCAL_TWIN=1 turns it on.
  if [ -n "${LOCAL_TWIN:-}" ]; then
    arm_a local_hdm_stride1 "$HDM" 1 45 46
    arm_a local_hdm_stride2 "$HDM" 2 45 46
  fi
fi
if [ "$GATE" -eq 1 ]; then
  gate_arm hdm_gate "$HDM"
  gate_arm dram_gate "$DRAM_NODE"
fi

# ---- Stage B: the single-victim scan and the fixed attack oracle ----

scan_csv=$RUN/stage_b_victim_scan/hdm_scan/csv/rsf_victim_scan.csv

scan_arm(){
  if [ -f "$scan_csv" ]; then
    say "victim scan CSV already present — reusing $scan_csv"
    return 0
  fi
  local out=$RUN/stage_b_victim_scan/hdm_scan
  say "victim scan — node $HDM, ${VIC_CANDIDATES:-1024} candidates x ${SCAN_REPS:-63} reps (+${CONFIRM_REPS:-127} confirm)"
  $BIN --ways-victim-scan --rsf-reset saturate --label hdm_scan \
       --victim-node "$HDM" --fill-node "$HDM" \
       --victim-cpu "$VIC_CPU" --fill-cpu "$FILL_CPU" \
       --victim-candidates "${VIC_CANDIDATES:-1024}" --scan-reps "${SCAN_REPS:-63}" \
       --confirm-reps "${CONFIRM_REPS:-127}" \
       --reset-lines "$RESET_LINES" --reset-page 2M --slow-ns "$SLOW_NS" \
       --out-dir "$out"
  [ $? -eq 0 ] || fail "victim scan failed"
}

# attack_arm <label> <node> <victim-id> <sets>  — one victim, fixed sets.
# The gate sets here are empty + the three aggregate sizes + the power-of-2
# strides; the 2M pool covers the stride_8 span (384 MiB). The same-offset /
# random sets belong to the conflict-search phase (1G pool), spec §4.7.
attack_arm(){
  local label=$1 node=$2 vid=$3 sets=$4
  local out=$RUN/stage_b_attack/$label
  say "$label — victim $vid, node $node, sets: $sets"
  $BIN --ways-attack --rsf-reset saturate --label "$label" \
       --victim-node "$node" --fill-node "$node" \
       --victim-cpu "$VIC_CPU" --fill-cpu "$FILL_CPU" \
       --attack-victim "$vid" --attack-reps "${ATTACK_REPS:-63}" \
       --attack-sets "$sets" --attack-pool-page 2M \
       --victim-candidates "${VIC_CANDIDATES:-1024}" \
       --reset-lines "$RESET_LINES" --reset-page 2M --slow-ns "$SLOW_NS" \
       --out-dir "$out"
  [ $? -eq 0 ] || fail "$label failed"
}

if [ "$SCAN" -eq 1 ]; then
  scan_arm
  [ -f "$scan_csv" ] || fail "victim scan produced no CSV — single_victim_gate_failed (§9 stop)"
fi

if [ "$ATTACK" -eq 1 ]; then
  stable_ids=$(python3 -c "
import csv
rows = list(csv.DictReader(open('$scan_csv')))
print(' '.join(r['victim_id'] for r in rows if int(r['stable']) >= 1))")
  [ -n "$stable_ids" ] || fail "no stable victims in the scan — single_victim_gate_failed (§9 stop: < 4 stable)"
  say "stable victims: $stable_ids"
  atk_sets="empty,aggregate_20m,aggregate_32m,aggregate_48m,stride_2,stride_4,stride_8"
  n=0
  for vid in $stable_ids; do
    [ "$n" -ge "${ATTACK_MAX_VICTIMS:-16}" ] && break
    attack_arm "hdm_attack_v$vid" "$HDM" "$vid" "$atk_sets"
    n=$((n + 1))
  done
  # DRAM twin: the first 4 stable victims, the aggregate gate sets only.
  n=0
  for vid in $stable_ids; do
    [ "$n" -ge "${DRAM_ATTACK_VICTIMS:-4}" ] && break
    attack_arm "dram_attack_v$vid" "$DRAM_NODE" "$vid" "empty,aggregate_48m"
    n=$((n + 1))
  done
fi

# ---- Stage B: the conflict search + shrink (spec §4.6-4.8) ----
# One process per invocation, on purpose: the victim's stability certificate
# is per-PA, so the in-process scan -> attack -> shrink chain keeps the PA.
conflict_arm(){
  local label=$1 node=$2
  local pool=1G
  local g1=/sys/devices/system/node/node$node/hugepages/hugepages-1048576kB
  if [ -d "$g1" ]; then
    local free1=$(cat "$g1/free_hugepages")
    if [ "$free1" -lt 1 ]; then
      say "node$node: reserving 1 x 1 GiB hugepage for the candidate pool"
      echo 1 > "$g1/nr_hugepages" 2>/dev/null || true
      free1=$(cat "$g1/free_hugepages")
      [ "$free1" -ge 1 ] || { say "node$node: 1 GiB reservation failed — explicit 2M pool (weaker construction)"; pool=2M; }
    fi
  else
    pool=2M
  fi
  local out=$RUN/stage_b_conflict/$label
  say "$label — node $node, $CTARGETS targets, pool page $pool"
  $BIN --ways-conflict --rsf-reset saturate --label "$label" \
       --victim-node "$node" --fill-node "$node" \
       --victim-cpu "$VIC_CPU" --fill-cpu "$FILL_CPU" \
       --victim-candidates "${VIC_CANDIDATES:-1024}" \
       --conflict-targets "$CTARGETS" --conflict-reps "${CONFLICT_REPS:-10}" \
       --conflict-scan-reps 63 --conflict-initial-max 16384 \
       --conflict-pool-page "$pool" \
       --reset-lines "$RESET_LINES" --reset-page 2M --slow-ns "$SLOW_NS" \
       --out-dir "$out"
  [ $? -eq 0 ] || fail "$label failed"
}

if [ "$CONFLICT" -eq 1 ]; then
  conflict_arm hdm_conflict "$HDM"
fi

# provenance: command lines + machine snapshot. The per-arm manifests carry
# the same argv machine-readably; this is the one-page human version.
{
  echo "# ${TS}_rsf_apparent_ways — one-click run (mode $MODE)"
  echo
  echo "host: $(hostname)   kernel: $(uname -r)   date: $(date)"
  echo
  echo "## NUMA topology"
  numactl -H 2>/dev/null || true
  echo
  echo "## HDM node"
  grep MemTotal "/sys/devices/system/node/node$HDM/meminfo" || true
  echo
  echo "## command lines"
  for a in "$RUN"/stage_a_stride/*/ "$RUN"/stage_b_reset_gate/*/ \
           "$RUN"/stage_b_victim_scan/*/ "$RUN"/stage_b_attack/*/ \
           "$RUN"/stage_b_conflict/*/; do
    [ -d "$a" ] || continue
    grep -m1 '"argv"' "$a/manifest.json" || true
  done
  echo
  echo "## analyzer"
  echo "python3 $ANALYZER $RUN"
} > "$RUN/README.md"

python3 - "$RUN/manifest.json" "$MODE" "$HDM" <<'PYEOF'
import json
import platform
import subprocess
import sys


def f(*args):
    r = subprocess.run(args, capture_output=True, text=True)
    return r.stdout.strip()


out, mode, hdm = sys.argv[1], sys.argv[2], sys.argv[3]
try:
    with open(f"/sys/devices/system/node/node{hdm}/meminfo") as fh:
        hdm_mem = [l for l in fh if l.startswith("MemTotal")][0].strip()
except (OSError, IndexError):
    hdm_mem = "unknown"
payload = {
    "suite": "rsf_apparent_ways",
    "mode": mode,
    "hostname": platform.node(),
    "kernel": platform.release(),
    "date": f("date"),
    "numa": f("numactl", "-H"),
    "hdm_node": int(hdm),
    "hdm_meminfo": hdm_mem,
    "lscpu": f("lscpu"),
}
with open(out, "w") as fh:
    json.dump(payload, fh, indent=2)
    fh.write("\n")
PYEOF
[ -s "$RUN/manifest.json" ] || fail "manifest.json write failed"

# The analyzer is matplotlib-adjacent and lives in the invoking user's
# --user site-packages; run it as that user, not as root.
say "analyzing"
if [ -n "${SUDO_USER:-}" ]; then
  chown -R "$SUDO_USER:$SUDO_USER" "$RUN" || fail "cannot hand run dir to $SUDO_USER"
  sudo -u "$SUDO_USER" python3 "$ANALYZER" "$RUN" || fail "analyzer failed"
else
  python3 "$ANALYZER" "$RUN" || fail "analyzer failed"
fi

say "done — results in $RUN"
echo "  verdict: $(python3 -c "import json;print(json.load(open('$RUN/verdict.json'))['verdict'])")"
echo "  see:     $RUN/summary.md"
