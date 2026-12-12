#!/usr/bin/env bash
# scripts/run_sf_conflict_ways.sh — the local-SF apparent-way probe, one click.
#
# Implements specs/local_sf_conflict_ways_probe.md: build a stable 1-minimal
# local-SF conflict group per target by the eviction oracle and report the
# APPARENT way count (or an honest failure verdict). Runs
# `bin/re_cache_geom_probe --mode sf-conflict-ways` on the SNC cluster(s) of
# socket 1 and then the analyzer (as the invoking user, because matplotlib is
# a --user install).
#
# usage: sudo ./scripts/run_sf_conflict_ways.sh [smoke|node2|node3|full|large|llc]
#
#   smoke   node2, 4 targets — the spec §16 first round (few minutes)
#   node2   16 targets on node 2 (SNC cluster A of socket 1)
#   node3   16 targets on node 3 (SNC cluster B of socket 1)
#   full    node2 + node3, 16 targets each (the spec's final campaign)
#   large   node2 + node3, 16 targets each, PLUS the aggregate pressure
#           fallback ladder (--large-initial-max-lines 1572864 = 96 MiB,
#           uncapped stride rungs 16384..1572864) and --aggregate-shrink:
#           the hit group is chunk+shrunk toward a 1-minimal set and goes
#           through the final verification. Verdicts come out
#           ok/confounded (apparent ways from an aggregate start),
#           aggregate_capacity (no small core), or the gate verdicts.
#   llc     node2, 16 targets, the LLC negative-control construction:
#           --candidate-state llc with the victim inside the 1 GiB candidate
#           pool. The first candidate order is same_2m_offset, capped at
#           511 candidate lines after excluding the victim; this intentionally
#           tests and records why the SF 1G order/search method is not an
#           LLC-ways measurement on this SKU. The LLC drop cut rejects
#           90-110 ns slow-hit artifacts. This does NOT run the 96 MiB
#           aggregate ladder; use --mode llc-ways for the settled 15-16 LLC
#           ways result.
#
# The tool uses 1 GiB hugepages for the candidate pool. SF/large modes keep
# independent 2 MiB victim pages; llc mode puts the victim inside the 1 GiB
# pool. A missing 1 GiB page is a HARD FAIL here (the tool never silently
# downgrades); the script tries to reserve one, and if that fails it tells
# you to re-run with an explicit --page 2M (recorded as a weaker construction
# in the summary).
#
# Output: doc/writing/appendix/bg_spr_coherence/re_tests/results/<ts>_sf_conflict_ways/
#   sf_conflict_ways_node2/ …_node3/   per-arm out-dirs (CSVs, run.log,
#                                       manifest, per-arm verdict)
#   verdict.json summary.md            the aggregate suite verdict
set -u

MODE=${1:-smoke}
REPO=$(cd "$(dirname "$0")/.." && pwd)
cd "$REPO"
BIN=bin/re_cache_geom_probe
ANALYZER=python/re/analyze_sf_conflict_ways.py
RESULTS=doc/writing/appendix/bg_spr_coherence/re_tests/results
TS=$(date +%Y%m%d_%H%M%S)
RUN=$RESULTS/${TS}_sf_conflict_ways

say(){ printf '\n\033[1;36m== %s\033[0m\n' "$*"; }
fail(){ printf '\033[1;31mFAIL: %s\033[0m\n' "$*" >&2; exit 1; }

LARGE=""     # the aggregate-pressure ladder line count, empty = disabled
SHRINK=""    # --aggregate-shrink, empty = disabled
CSTATE=""    # --candidate-state sf|llc, empty = default (sf)
POOL_LINES=32768
INITIAL_MAX=16384
case "$MODE" in
  smoke) ARMS="2";        TARGETS=4 ;;
  node2) ARMS="2";        TARGETS=16 ;;
  node3) ARMS="3";        TARGETS=16 ;;
  full)  ARMS="2 3";      TARGETS=16 ;;
  large) ARMS="2 3";      TARGETS=16; LARGE=1572864; SHRINK=1 ;;
  llc)   ARMS="2";        TARGETS=16; CSTATE=llc; INITIAL_MAX=512 ;;
  *) fail "usage: $0 [smoke|node2|node3|full|large|llc]" ;;
esac

[ "$(id -u)" -eq 0 ] || fail "needs root (pagemap, msr, mlock, wrmsr) — run with sudo"
make re_cache_geom_probe >/dev/null || fail "build failed"

# TRAP 11b: one experiment / one CHA-PMON owner at a time.
if ps -eo cmd | grep -Ev 'grep|run_sf_conflict_ways' | grep -qE \
     'coh_runner|re_cache_geom_probe|re_local_sf_capacity|re_rsf|bw_run|bw_sweep|dcoh_dir_probe|cacheline_state_latency'; then
  ps -eo pid,cmd | grep -Ev 'grep|run_sf_conflict_ways' | grep -E \
     'coh_runner|re_cache_geom_probe|re_local_sf_capacity|re_rsf|bw_run|bw_sweep|dcoh_dir_probe|cacheline_state_latency'
  fail "another experiment is running — it would contend for the CHA PMON and the SF state"
fi

# TRAP 2: clear any leaked uncore freeze before measuring.
modprobe msr 2>/dev/null
wrmsr -p 0 0x2ff0 0 || true
wrmsr -p 32 0x2ff0 0 || true

# Hugepages per arm node: 1 x 1 GiB pool page + (targets + 2) x 2 MiB victim
# pages. plat_buf_alloc hard-fails on a short pool, so this is a hard stop
# here too, not a silent downgrade.
need_2m=$(( TARGETS + 2 ))
for N in $ARMS; do
  g1=/sys/devices/system/node/node$N/hugepages/hugepages-1048576kB
  g2=/sys/devices/system/node/node$N/hugepages/hugepages-2048kB
  [ -d "$g1" ] || fail "node$N has no 1G-hugepage control (kernel booted without 1G support?) — re-run explicitly with --page 2M (weaker construction)"
  free1=$(cat "$g1/free_hugepages")
  if [ "$free1" -lt 1 ]; then
    say "node$N: reserving 1 x 1 GiB hugepage"
    echo 1 > "$g1/nr_hugepages" || fail "cannot reserve a 1 GiB page on node$N — try: echo 1 > $g1/nr_hugepages"
    free1=$(cat "$g1/free_hugepages")
    [ "$free1" -ge 1 ] || fail "node$N still has no free 1 GiB page (fragmented?) — re-run explicitly with --page 2M (weaker construction)"
  fi
  free2=$(cat "$g2/free_hugepages")
  [ "$free2" -ge "$need_2m" ] || fail "node$N has $free2 free 2 MiB hugepages, need $need_2m — reserve with: echo $need_2m > $g2/nr_hugepages"
done

mkdir -p "$RUN"
say "run dir $RUN   mode=$MODE targets=$TARGETS"

# arm <node> <label> <holder-cpu> <helper-cpus>
# The helper lists are the cha-dist-validated 31-helper pools: any fewer and
# the group cannot be held live at the same per-helper L2 budget.
arm(){
  local node=$1 label=$2 holder=$3 helpers=$4
  local out=$RUN/sf_conflict_ways_$label
  say "$label — node $node, holder cpu$holder, helpers $helpers, $TARGETS targets"
  $BIN --mode sf-conflict-ways --socket 1 --node "$node" \
       --holder-cpu "$holder" --helper-cpus "$helpers" \
       --targets "$TARGETS" --page 1G --pool-lines "$POOL_LINES" \
       --initial-max "$INITIAL_MAX" \
       ${LARGE:+--large-initial-max-lines "$LARGE"} \
       ${SHRINK:+--aggregate-shrink "$SHRINK"} \
       ${CSTATE:+--candidate-state "$CSTATE"} \
       --out-dir "$out"
  [ $? -eq 0 ] || fail "$label run failed"
}

# The spec §16 command lines, one out-dir per arm so the analyzer merges them.
if echo "$ARMS" | grep -q 2; then arm 2 node2 45 32-44,46-63; fi
if echo "$ARMS" | grep -q 3; then arm 3 node3 55 32-54,56-63; fi

# provenance: the exact command lines, written by the runner (the manifest
# inside each out-dir already carries the same argv machine-readably).
{
  echo "# ${TS}_sf_conflict_ways — one-click run"
  echo
  echo "host: $(hostname)   kernel: $(uname -r)   date: $(date)"
  echo
  echo "## command lines"
  for a in $RUN/sf_conflict_ways_*; do
    [ -d "$a" ] || continue
    grep -m1 '"argv"' "$a/manifest.json" || true
  done
  echo
  echo "## analyzer"
  echo "python3 $ANALYZER $RUN"
} > "$RUN/README.md"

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
echo "  see:     $RUN/summary.md  and  $RUN/sf_conflict_ways_*/summary.md"
