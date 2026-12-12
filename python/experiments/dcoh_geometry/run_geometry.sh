#!/bin/bash
# dcoh_geometry: the DCOH host cache's geometry -- which PA bits pick a bucket,
# how many are XOR-folded, how many ways a bucket holds.
#
# Design doc:   doc/specs/2026-08-24-dcoh-geometry-ds.zh.md  -- the authority
# Results:      doc/opened_issues/dcoh_geometry/README.md
# Experiment:   src/experiments/dcoh_geometry/README.md
#
# PHASE-MAJOR (ds §4 as amended 2026-08-24): every phase runs its three rounds
# and every hint, THEN analyze_geometry.py reads them, THEN the next phase gets
# what it needs (T* -> bitscan, K* / bucket bits -> ladder / pairscan / wayscan).
#
# Usage -- REFRESH SUDO, THEN RUN AS YOURSELF:
#   sudo -v && python/experiments/dcoh_geometry/run_geometry.sh --smoke   # calib0 + triple + 3 bits, 1 round, shared+nc
#   sudo -v && python/experiments/dcoh_geometry/run_geometry.sh           # the whole ds §4 matrix
#   sudo -v && PHASES="wayscan" TSTAR=29,28,27 KSTAR=29,28,27,26,25,24 \
#       python/experiments/dcoh_geometry/run_geometry.sh --phase          # re-run one phase with given inputs
set -u
cd "$(dirname "$0")/../../.."

PROBE=bin/dcoh_geom_probe
ANALYZE=python/experiments/dcoh_geometry/analyze_geometry.py
# Second granularity (item 7, final review): a minute is not enough --
# --smoke and a re-run of one --phase inside the same minute used to collide
# on $BASE and silently merge two campaigns' rows into one directory.
TS=$(date +%Y%m%d_%H%M%S)
MODE="${1:-full}"
BDF="${BDF:-0000:bd:00.1}"
NODE="${NODE:-1}"
ROUNDS="${ROUNDS:-3}"
LAPS="${LAPS:-64}"
SEED="${SEED:-20260824}"
SLICES="${SLICES:-$(grep -A 3 'parameterId="NUM_OF_SLICES"' \
  fpga/cxl_monitor/intel_rtile_cxl_top_0_ed/intel_rtile_cxl_top_cxltyp2_ed.ip \
  | grep -oP '(?<=<ipxact:value>)[0-9]+' | head -1)}"

# HINTS is set per-mode below, not defaulted here: --smoke's default (shared
# nc) must win over a generic top-level default, or a plain `--smoke` run
# would silently run all three hints instead of the two the usage line above
# promises.
case "$MODE" in
  --smoke) PHASES="${PHASES:-calib0 triple bitscan}"; ROUNDS=1; HINTS="${HINTS:-shared nc}"
           BITS="${BITS:-6-8}"; BASE="${BASE:-log/dcoh_geometry/smoke_${TS}}" ;;
  --phase) PHASES="${PHASES:?--phase needs PHASES=}"; BITS="${BITS:-6-29}"
           HINTS="${HINTS:-shared owned nc}"
           BASE="${BASE:-log/dcoh_geometry/phase_${TS}}" ;;
  full)    PHASES="${PHASES:-calib0 triple bitscan ladder pairscan wayscan}"; BITS="${BITS:-6-29}"
           HINTS="${HINTS:-shared owned nc}"
           BASE="${BASE:-log/dcoh_geometry/geom_${TS}}" ;;
  *) echo "usage: $0 [--smoke|--phase|full]"; exit 2 ;;
esac

# item 7 (final review): a directory collision would otherwise silently
# merge two campaigns' rows -- refuse outright rather than guess which one
# the caller meant.
[ -e "$BASE" ] && { echo "REFUSED: $BASE exists"; exit 1; }

# ---- exclusivity (ds §9 item 1, G-F): copied from run_assoc.sh -----------------
LOCK=log/dcoh_geometry/.script.lock
RIGLOCK=log/gdir_bw_lat/.rig.lock
RIG_BINS='^(bw_run|device_bw_lat_p|coh_runner|home_interf_pro|tgen_test|tgen_walk_shado|walker_probe|dcoh_geom_probe|cacheline_state|host_bw_lat_pro|host_hdm_bw_lat|sf_evict_ack_pr|sf_knee_lifetim)$'
CLEAR_S=${CLEAR_S:-60}
wait_for_rig() {
  local clear=0 waited=0
  while :; do
    if ps -eo comm= | grep -qE "$RIG_BINS"; then clear=0; else clear=$((clear+5)); fi
    [ $clear -ge "$CLEAR_S" ] && { echo "[rig] clear for ${clear}s -- taking it"; return 0; }
    sleep 5; waited=$((waited+5))
    [ $((waited % 300)) = 0 ] && echo "[rig] still waiting, ${waited}s"
  done
}
mkdir -p "$(dirname "$LOCK")" "$(dirname "$RIGLOCK")"
exec 9>"$LOCK" || exit 1
flock -n 9 || { echo "another copy of this script holds the lock; exiting"; exit 0; }
exec 8>"$RIGLOCK" || exit 1
if ! flock -n 8; then echo "[rig] another run holds $RIGLOCK -- waiting"; flock 8; fi
wait_for_rig

# ---- hygiene setup (ds §9): record as-found values, reserve only what is missing ----
AS_FOUND=$(sudo -n rdmsr -a 0x1a4 | sort -u | tr '\n' ' ')
echo "[msr] 0x1a4 as-found: $AS_FOUND"
# item 9 (final review): the manifest gets this too (--ps-tenants, manifest
# only) -- compute it once here rather than re-running `ps` per probe call.
PSTENANTS="$(ps -eo comm= | grep -E "$RIG_BINS" | sort -u | tr '\n' ' ')"
PSTENANTS="${PSTENANTS% }"
[ -n "$PSTENANTS" ] || PSTENANTS="none"
echo "[ps] rig binaries running: ${PSTENANTS} (none expected)"
[ -n "$SLICES" ] || { echo "REFUSED: NUM_OF_SLICES not found in the .ip -- pass SLICES=<n>"; exit 1; }
echo "[ip] NUM_OF_SLICES=$SLICES"
sudo -n setpci -s "$BDF" COMMAND=0x0146
echo "[bar] $BDF COMMAND=$(setpci -s "$BDF" COMMAND)"
# ds §9 item 8 (amended 2026-08-24): this rig keeps a standing hugepage
# reservation for OTHER campaigns (2 pages, as-found on this box). Record the
# as-found nr_hugepages before touching anything; reserve one more ONLY if no
# free page exists; restore to as-found (never 0) at the end -- same rule as
# 0x1a4's "restore what you read", not a constant.
HP1G="/sys/devices/system/node/node${NODE}/hugepages/hugepages-1048576kB"
HP_ASFOUND=$(cat "$HP1G/nr_hugepages")
if [ "$(cat "$HP1G/free_hugepages")" -lt 1 ]; then
  echo $((HP_ASFOUND + 1)) | sudo -n tee "$HP1G/nr_hugepages" >/dev/null; sleep 2
fi
[ "$(cat "$HP1G/free_hugepages")" -ge 1 ] || { echo "REFUSED: no free 1 GiB hugepage on node $NODE (ds §9 item 8)"; exit 1; }
echo "[hugepages] as-found $HP_ASFOUND, now $(cat "$HP1G/nr_hugepages")"
mkdir -p "$BASE"
echo "$SLICES" > "$BASE/num_of_slices.txt"

# ---- machine hygiene on EVERY exit path (ds §9) --------------------------------
# msr read-back, PMON unfreeze, hugepage restore, BMC tail. `trap ... EXIT`
# fires on a plain fall-off-the-end exit, every `exit N` below (including the
# five STOP paths in the phase loop), a `set -u` error, and Ctrl-C -- so this
# is registered once, right here, after every as-found value above has been
# captured, and nowhere in the STOP paths do we need to remember to call it.
# Guarded so it (a) never runs twice and (b) never touches a resource whose
# as-found value it never actually recorded (e.g. a crash between here and
# the point AS_FOUND/HP_ASFOUND were set could never reach this trap anyway,
# but the per-variable guards keep hygiene() itself safe under `set -u` and
# safe against "restoring" something it never reserved).
HYGIENE_DONE=0
hygiene() {
  [ "$HYGIENE_DONE" = 1 ] && return
  HYGIENE_DONE=1
  if [ -n "${AS_FOUND:-}" ]; then
    echo "[msr] 0x1a4 after: $(sudo -n rdmsr -a 0x1a4 | sort -u | tr '\n' ' ') (as-found: $AS_FOUND)"
    # The uncore freeze the tools can leave behind (project memory: the 0x2ff0
    # gotcha). Clearing it costs nothing and a leaked freeze makes the NEXT
    # session's perf read zeros for reasons it cannot see.
    sudo -n wrmsr -p 0 0x2ff0 0 2>/dev/null; sudo -n wrmsr -p 32 0x2ff0 0 2>/dev/null
  fi
  if [ -n "${HP_ASFOUND:-}" ]; then
    echo "$HP_ASFOUND" | sudo -n tee "$HP1G/nr_hugepages" >/dev/null
    echo "[hugepages] as-found $HP_ASFOUND, now $(cat "$HP1G/nr_hugepages")"
  fi
  echo "[bmc] $(sudo -n ipmitool sel list 2>/dev/null | tail -2 | tr '\n' ';')"
}
trap hygiene EXIT

# ---- one probe invocation = one (phase, hint, round) --------------------------------
run_one() {   # $1 phase $2 hint $3 round  (+ extra flags)
  local phase="$1" hint="$2" round="$3"; shift 3
  local out="$BASE/r${round}__${hint}__${phase}"
  echo "=== $phase  hint=$hint  round=$round -> $out ==="
  sudo -n $PROBE --bdf "$BDF" --node "$NODE" --phase "$phase" --hint "$hint" --round "$round" \
      --laps "$LAPS" --seed "$SEED" --num-of-slices "$SLICES" --ps-tenants "$PSTENANTS" \
      --out-dir "$out" "$@" 2>&1 | tee "$out.log" \
      | grep -E '^\[cell|^\[window|^\[device|REFUSED|warn|error'
  return "${PIPESTATUS[0]}"
}

# final_analyze reads whatever the campaign directory holds so far, for every
# non-nc hint. Called at the normal end AND from every STOP path below: a
# partial campaign analyzes to `incomplete` (ds G-J), which is exactly the
# record we want instead of no record at all.
# item 8 (final review): pass the E8 reconcile through to the final analyze
# whenever the caller has given BOTH ASSOC_MASKS and ASSOC_BASE.
final_analyze() {
  local extra=()
  if [ -n "${ASSOC_MASKS:-}" ] && [ -n "${ASSOC_BASE:-}" ]; then
    extra=(--assoc-masks "$ASSOC_MASKS" --assoc-base "$ASSOC_BASE")
  fi
  for hint in $HINTS; do
    [ "$hint" = nc ] || python3 $ANALYZE "$BASE" --hint "$hint" "${extra[@]}"
  done
}

TSTAR="${TSTAR:-}"; KSTAR="${KSTAR:-}"; BBITS="${BBITS:-}"
RC=0
for phase in $PHASES; do
  for round in $(seq 1 "$ROUNDS"); do
    for hint in $HINTS; do
      case "$phase" in
        calib0|triple) run_one "$phase" "$hint" "$round" ;;
        bitscan)   [ -n "$TSTAR" ] || { echo "STOP: no T* (triple phase found none, or TSTAR= not given)"; final_analyze; exit 1; }
                   run_one "$phase" "$hint" "$round" --triple "$TSTAR" --bits "$BITS" ;;
        ladder)    [ -n "$KSTAR" ] || { echo "STOP: no K*"; final_analyze; exit 1; }
                   run_one "$phase" "$hint" "$round" --triple "$TSTAR" --kernel-bits "$KSTAR" ;;
        pairscan)  [ "$hint" = nc ] && continue
                   [ -n "$BBITS" ] || { echo "STOP: no bucket bits"; final_analyze; exit 1; }
                   run_one "$phase" "$hint" "$round" --triple "$TSTAR" --bucket-bits "$BBITS" ;;
        wayscan)   [ -n "$KSTAR" ] || { echo "STOP: no K*"; final_analyze; exit 1; }
                   run_one "$phase" "$hint" "$round" --triple "$TSTAR" --kernel-bits "$KSTAR" ;;
      esac
      RC=$?; sync
      if [ "$RC" = 3 ]; then echo "[gate] $phase/$hint/r$round had launch errors; rows carry gate_flags"; RC=0
      elif [ "$RC" != 0 ]; then echo "STOP: $phase/$hint/r$round exited $RC"; break 3; fi
    done
  done
  # phase-major: read what the next phase needs (shared is the verdict hint, ds §5.4)
  case "$phase" in
    calib0)  # G-C calib0 half (ds §5.3, amended 2026-08-24 final review, item
             # 2): a fail means the harness itself is broken for this hint --
             # flush timing, a rewritten hint, or a DCOH that never retains
             # under this mode -- so there is nothing downstream worth
             # running. nc is exempt: G-C's calib0 half is a hit-vs-miss
             # question and nc never hits by design.
             for hint in $HINTS; do
               [ "$hint" = nc ] && continue
               GC=$(python3 $ANALYZE "$BASE" --emit gc --hint "$hint")
               echo "[analyze] G-C calib0 $hint = $GC"
               if [ "$GC" = fail ]; then
                 echo "STOP: G-C failed for $hint (calib0 warm >= t_cold/2 -- flush timing, hint rewritten, or the DCOH does not retain under this mode)"
                 final_analyze; exit 1
               fi
             done ;;
    triple)  [ -n "$TSTAR" ] || TSTAR=$(python3 $ANALYZE "$BASE" --emit tstar --hint shared)
             echo "[analyze] T* = ${TSTAR:-<none>}" ;;
    bitscan) [ -n "$KSTAR" ] || KSTAR=$(python3 $ANALYZE "$BASE" --emit kernel-bits --hint shared)
             [ -n "$BBITS" ] || BBITS=$(python3 $ANALYZE "$BASE" --emit bucket-bits --hint shared)
             echo "[analyze] K* = $KSTAR ; bucket bits = $BBITS"
             # G-J (ds §5.3): K* needs 6 bits for a complete verdict, and
             # dcoh_geom_probe REFUSES --phase ladder/wayscan below 6/4 bits.
             # Catch the shortfall here, with the campaign's own reason, rather
             # than let the next phase launch and get a bare REFUSED.
             NKSTAR=0
             [ -n "$KSTAR" ] && NKSTAR=$(printf '%s' "$KSTAR" | tr ',' '\n' | grep -c '[0-9]')
             case " $PHASES " in
               *' ladder '*|*' wayscan '*)
                 if [ "$NKSTAR" -lt 6 ]; then
                   echo "STOP: K* has fewer than 6 bits -- spec G-J, verdict will be incomplete"
                   final_analyze; exit 1
                 fi ;;
             esac ;;
  esac
done

final_analyze
echo "=== DONE: $BASE (rc $RC) ==="
exit "$RC"
