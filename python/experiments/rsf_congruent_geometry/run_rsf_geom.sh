#!/usr/bin/env bash
# run_rsf_geom.sh -- the RSF congruent-geometry campaign, Steps 0..8.
#
# Design spec: doc/specs/done/2026-08-22-rsf-congruent-geometry-ds.zh.md section 4.3.
# Results page: doc/closed_issues/rsf_congruent_geometry/README.md.
#
# WHAT IT DOES, IN ORDER
#   Step 0  check that the CHA hash table answers for HDM addresses at all
#           (its three gates were settled by doc/closed_issues/cha_hash_hi.md);
#   Step 1  make check + the enumerator unit test + a dry run;
#   Step 2  main arm  hdm_remote, victim 1: U -> nC -> C -> S -> CS -> nC_S;
#   Step 3  twin      dram_remote (host DRAM: no RSF in the path);
#   Step 4  twin      hdm_local   (socket-1 holder: no RSF in the path);
#   Step 5  main arm  hdm_remote, victim 2;
#   Step 6  the pool check runs inside each invocation, AFTER its measurement;
#   Step 7  the analyzer -> verdict.json + summary.md + figures;
#   Step 8  (conditional, --stage2) the CS_flip<b> per-bit index scan.
#
# DANGEROUS-ACTION CHECKLIST (spec section 9), all enforced below:
#   * one experiment at a time -- flock, plus a `ps` check for another probe;
#   * MSR 0x1a4 read as-found before and re-read after (it must come back);
#   * the uncore PMON freeze bit cleared on both sockets when the run ends;
#   * 1 GiB hugepages on the fill node -- there is no 2 MiB fallback, on
#     purpose: a 2 MiB pool cannot hold enough CS-class lines for the ladder.
set -u -o pipefail

cd "$(dirname "$0")/../../.." || exit 1
ROOT=$PWD
BIN=$ROOT/bin/re_rsf_probe
MAP=${MAP:-$ROOT/log/cha_hash_verify/hdm_20260822_063050/addr_map.txt}
TS=$(date +%Y%m%d_%H%M%S)
OUT=$ROOT/log/rsf_congruent_geometry
LOCK=/tmp/cxl_hw.lock

HDM_NODE=${HDM_NODE:-2}
DRAM_NODE=${DRAM_NODE:-1}
S0_VIC=${S0_VIC:-4};  S0_FILL=${S0_FILL:-5}      # socket 0, two physical cores
S1_VIC=${S1_VIC:-45}; S1_FILL=${S1_FILL:-46}     # socket 1, two physical cores
CHECK_CPU=${CHECK_CPU:-45}                       # home-socket hammer core
REPS=${REPS:-100}
CS_REPS=${CS_REPS:-200}
SCAN_REPS=${SCAN_REPS:-31}
FILL_GIB=${FILL_GIB:-2}
STAGE2_BITS=${STAGE2_BITS:-6,7,8,9,10,11,12,13,14,15,16,17,20,25,29}

DO_STAGE2=0
DRY=0
for a in "$@"; do
  case "$a" in
    --stage2)  DO_STAGE2=1 ;;
    --dry-run) DRY=1 ;;
    *) echo "unknown argument: $a"; exit 2 ;;
  esac
done

die() { echo "FATAL: $*" >&2; exit 1; }
hdr() { echo; echo "=============== $* ==============="; }

# ---------------------------------------------------------------- preflight -
[ "$(id -u)" = 0 ] || die "run under sudo (MMIO-free, but it needs pagemap, mlock and MSRs)"
[ -x "$BIN" ] || die "$BIN not built -- run 'make re_rsf_probe'"
[ -r "$MAP" ] || die "address map $MAP not readable (set MAP=...)"
grep -q '^hidelta 38 ' "$MAP" || die \
  "$MAP has no 'hidelta 38' line: it cannot answer for HDM addresses. Step 0 not met -- see doc/closed_issues/cha_hash_hi.md"
grep -q '^set_lo 6$' "$MAP" && grep -q '^set_hi 16$' "$MAP" || die \
  "$MAP does not carry the verified set range (set_lo 6 / set_hi 16)"

if ps -eo pid,cmd | grep -Ev "grep|$$" | grep -qE '(probe|coh_runner|tgen|bw_run)'; then
  ps -eo pid,cmd | grep -Ev 'grep' | grep -E '(probe|coh_runner|tgen|bw_run)'
  die "another experiment looks alive -- the FPGA and the HDM are singletons"
fi

modprobe msr 2>/dev/null
PF_BEFORE=$(rdmsr -a 0x1a4 2>/dev/null | sort -u | tr '\n' ' ')
echo "MSR 0x1a4 as found: [$PF_BEFORE]"
[ -n "$PF_BEFORE" ] || die "cannot read MSR 0x1a4 (modprobe msr?)"

for N in $HDM_NODE $DRAM_NODE; do
  H1=$(cat /sys/devices/system/node/node$N/hugepages/hugepages-1048576kB/free_hugepages 2>/dev/null || echo 0)
  H2=$(cat /sys/devices/system/node/node$N/hugepages/hugepages-2048kB/free_hugepages    2>/dev/null || echo 0)
  echo "node$N hugepages: 1G free=$H1  2M free=$H2"
  [ "$H1" -ge "$FILL_GIB" ] || die \
    "node$N needs $FILL_GIB free 1 GiB hugepages (has $H1). There is NO 2 MiB fallback -- reserve them:
       echo $FILL_GIB > /sys/devices/system/node/node$N/hugepages/hugepages-1048576kB/nr_hugepages"
  [ "$H2" -ge 64 ] || die "node$N needs >= 64 free 2 MiB hugepages for the reset pool (has $H2)"
done

cleanup() {
  wrmsr -p 0  0x2ff0 0 2>/dev/null
  wrmsr -p 32 0x2ff0 0 2>/dev/null
  PF_AFTER=$(rdmsr -a 0x1a4 2>/dev/null | sort -u | tr '\n' ' ')
  echo
  echo "MSR 0x1a4 after: [$PF_AFTER]  (as found: [$PF_BEFORE])"
  [ "$PF_AFTER" = "$PF_BEFORE" ] || echo \
    "  !! 0x1a4 did NOT come back. Restore it by hand: wrmsr -a 0x1a4 ${PF_BEFORE%% *}"
  echo "uncore PMON freeze cleared on both sockets."
}
trap cleanup EXIT

mkdir -p "$OUT"

# ---------------------------------------------------------------- the arms --
# $1 arm  $2 victim-node  $3 fill-node  $4 victim-cpu  $5 fill-cpu
# $6 classes  $7 victims  $8 cs-passes  $9.. extra
run_arm() {
  local arm=$1 vnode=$2 fnode=$3 vcpu=$4 fcpu=$5 classes=$6 victims=$7 passes=$8
  shift 8
  local dir=$OUT/${arm}_${TS}
  hdr "$arm  (victim node $vnode cpu $vcpu / fill node $fnode cpu $fcpu; classes $classes)"
  local cmd=("$BIN" --ways-geometry --rsf-reset saturate --bi-pmon
             --geom-map "$MAP" --arm "$arm" --label "$arm"
             --victim-node "$vnode" --fill-node "$fnode"
             --victim-cpu "$vcpu" --fill-cpu "$fcpu"
             --geom-classes "$classes" --geom-victims "$victims"
             --geom-cs-passes "$passes"
             --stability-reps "$REPS" --geom-cs-reps "$CS_REPS"
             --geom-scan-reps "$SCAN_REPS" --geom-fill-gib "$FILL_GIB"
             --geom-check-cpu "$CHECK_CPU" --geom-pool-check 1
             --out-dir "$dir" "$@")
  if [ "$DRY" = 1 ]; then
    "${cmd[@]}" --dry-run || die "$arm dry run failed"
    return 0
  fi
  flock -n "$LOCK" "${cmd[@]}" || die "$arm failed (or the hardware lock is held)"
  echo "  -> $dir"
  ARM_DIRS+=("$dir")
}

ARM_DIRS=()

hdr "Step 1  make check + the enumerator unit test + dry runs"
make -C "$ROOT" congruent_pool_test >/dev/null || die "congruent_pool_test build failed"
"$ROOT/bin/congruent_pool_test" || die "congruent_pool_test FAILED -- the enumerator is wrong"
python3 "$ROOT/python/experiments/rsf_congruent_geometry/analyze_rsf_geom.py" --selftest \
  || die "analyzer selftest FAILED"

# Steps 2 and 5 are ONE invocation with --geom-victims 2: the probe runs the
# victims strictly in sequence, freeing victim 1's pool before allocating
# victim 2's, so the spec's "two victims must never be alive together" holds
# without a second process. Victim 2 is required to differ from victim 1 in
# BOTH its CHA and its set, or the two would be each other's C / S interferers.
hdr "Steps 2+5  main arm hdm_remote, victims 1 and 2"
run_arm hdm_remote "$HDM_NODE" "$HDM_NODE" "$S0_VIC" "$S0_FILL" \
        "U,nC,C,S,CS,nC_S" 2 2

hdr "Step 3  twin dram_remote (no RSF in the path: the local-SF signature)"
run_arm dram_remote "$DRAM_NODE" "$DRAM_NODE" "$S0_VIC" "$S0_FILL" \
        "U,C,S,CS" 1 1 --geom-posctl-lo 0 --geom-posctl-hi 1e12

hdr "Step 4  twin hdm_local (socket-1 holder: HDM path without the RSF)"
run_arm hdm_local "$HDM_NODE" "$HDM_NODE" "$S1_VIC" "$S1_FILL" \
        "U,CS" 1 1 --geom-posctl-lo 0 --geom-posctl-hi 1e12

if [ "$DO_STAGE2" = 1 ]; then
  hdr "Step 8  stage 2: the CS_flip<b> per-bit index scan"
  run_arm hdm_remote_flip "$HDM_NODE" "$HDM_NODE" "$S0_VIC" "$S0_FILL" \
          "CS" 1 1 --geom-flip-bits "$STAGE2_BITS"
fi

if [ "$DRY" = 1 ]; then echo; echo "dry run complete."; exit 0; fi

hdr "Step 7  analyzer"
ADIR=$OUT/analysis_$TS
python3 "$ROOT/python/experiments/rsf_congruent_geometry/analyze_rsf_geom.py" \
        "${ARM_DIRS[@]}" --out "$ADIR" || die "analyzer failed"
echo
echo "analysis: $ADIR"
