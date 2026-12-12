#!/bin/bash
# ldir_sf_busy, THE MIXTURE LINE: one cell, TWO alloc generators aimed at the
# same snoop-filter sets -- the 16-core host cold-read pool and the CXL
# device's port-0 walker -- at a fixed byte ratio r.
#
# The question (mixture-line ds §1): when both streams push on SF X at once,
# is the bystander's cost the SUM of what each costs alone on its own share,
# or does an insert that takes the OTHER owner's entry cost extra?
#
# Design doc:   doc/specs/2026-08-26-sfb-mixture-line-ds.zh.md
# Execution:    doc/specs/2026-08-26-sfb-mixture-line-plan.zh.md
# Results:      doc/opened_issues/sfb_mixture_line/README.md
# Figures:      doc/writing/plots/mod_sf/bwlat/
#
# WHAT DIFFERS FROM run_sfb_dev.sh / run_sfb_host.sh:
#   - one line only: sfb_intraC x alloc x mix x {same, diff};
#   - the RUNG is the HOST half's GiB/s (the pure alloc.host ladder, so the
#     additive prediction's host term never extrapolates); the device half's
#     Mop/s is solved from the rung and --mix-ratio;
#   - --clst is REFUSED by the probe (the CLST/PRESSURE interlock would run
#     the whole cell with 0 device ops -- ds §9 item 4);
#   - `--anchors` first runs the two PURE lines at two rungs each on the same
#     day (ds §4.3), because the two lines on the figure were taken on
#     different days and their rung-0 bases differ by ~4 ns -- most of this
#     line's +-5 ns resolution.
#
# Usage -- REFRESH SUDO, THEN RUN AS YOURSELF (sudo drops your variables):
#   sudo -v && python/experiments/ldir_sf_busy/run_sfb_mix.sh --calib
#   sudo -v && python/experiments/ldir_sf_busy/run_sfb_mix.sh --smoke
#   sudo -v && python/experiments/ldir_sf_busy/run_sfb_mix.sh --anchors
#   sudo -v && python/experiments/ldir_sf_busy/run_sfb_mix.sh
#   R=0.25 sudo -v && ... run_sfb_mix.sh        # the r ladder (ds §4.1)
set -u
cd "$(dirname "$0")/../../.."

if [ "$(id -u)" = 0 ] && [ -z "${SUDO_ENV_OK:-}" ]; then
  echo "NOTE: running as root.  Variables set in front of a plain \`sudo\` were"
  echo "      DROPPED.  Use: sudo -v && VARS=... python/.../run_sfb_mix.sh"
  sleep 5
fi

PROBE="${PROBE:-bin/home_interf_probe}"
CHECK=python/experiments/ldir_sf_busy/check_sfb.py
TS=$(date +%Y%m%d_%H%M)
MODE="${1:-full}"
BDF="${BDF:-0000:bd:00.1}"
ROW="${ROW:-sfb_intraC}"
M2_LOG="${M2_LOG:-log/smoke/tgen_walk_shadow_20260823_091452.txt}"
M3_DIR="${M3_DIR:-log/device_cha_set_walker/20260823_092110_m3}"
MAP="${MAP:-log/cha_hash_verify/full64_20260822_032209/addr_map.txt}"
R="${R:-0.5}"
RELS="${RELS:-same,diff}"

# ds §4.1's ladder: the HOST half's GiB/s, which is the pure alloc.host line's
# ladder to the rung.  The device half is solved from each rung and r.
SOLO_S="${SOLO_S:-1.0}"; WARMUP_S="${WARMUP_S:-1.0}"
WINDOW_S="${WINDOW_S:-2.0}"; RECOV_S="${RECOV_S:-1.0}"
CAMPAIGN=""

case "$MODE" in
  --calib)   REPS=1; RUNGS="0"; PASSES="1"
             BASE="${BASE:-log/ldir_sf_busy/mixcalib_${TS}}" ;;
  # The queue smoke: both ends of the ladder, one rep, the two passes that
  # witness the two halves (1 = the pool's IRQ, 5 = the device's PRQ).  Read
  # G-M1/G-M2 out of the cell logs before spending the campaign.
  --smoke)   REPS="${REPS:-1}"; RUNGS="${RUNGS:-0 1 2.5}"; PASSES="${PASSES:-1,5}"
             BASE="${BASE:-log/ldir_sf_busy/mixsmoke_${TS}}" ;;
  # ds §4.3's SAME-DAY ANCHORS: the two PURE lines, two rungs each, in this
  # run's own conditions.  They do not go into data/ -- they exist so G-M5 can
  # say how far the frozen curves' rung-0 bases have drifted.
  --anchors) REPS="${REPS:-3}"; RUNGS=""; PASSES="${PASSES:-1}"
             BASE="${BASE:-log/ldir_sf_busy/mixanchor_${TS}}" ;;
  *)         REPS="${REPS:-3}"; RUNGS="${RUNGS:-}"; PASSES="${PASSES:-1,4,5}"
             BASE="${BASE:-log/ldir_sf_busy/mix_${TS}}" ;;
esac
# The anchor run paths, recorded in the mixture run's manifest (ds §4.3).
ANCHOR_HOST="${ANCHOR_HOST:-}"
ANCHOR_DEV="${ANCHOR_DEV:-}"
EXTRA_FLAGS="${EXTRA_FLAGS:-}"

# ---- exclusivity gate (ds §9 item 1) --------------------------------------
# Same three rules as every other runner here, learned the same way: match on
# `ps -eo comm=` (15 bytes, so full names match NOTHING), hold an flock for the
# script's whole life, and require the rig CLEAR FOR A WHOLE WINDOW.
LOCK=log/ldir_sf_busy/.script.lock
RIGLOCK=log/gdir_bw_lat/.rig.lock
RIG_BINS='^(bw_run|device_bw_lat_p|coh_runner|home_interf_pro|tgen_test|tgen_walk_shado|walker_probe|cacheline_state|host_bw_lat_pro|host_hdm_bw_lat|sf_evict_ack_pr|sf_knee_lifetim)$'
CLEAR_S=${CLEAR_S:-60}
WAIT_MAX_S=${WAIT_MAX_S:-0}
wait_for_rig() {
  local clear=0 waited=0
  while :; do
    if ps -eo comm= | grep -qE "$RIG_BINS"; then
      [ $clear -gt 0 ] && echo "[rig] busy again after ${clear}s clear; restarting the window"
      clear=0
    else
      clear=$((clear+5))
      [ $clear -ge "$CLEAR_S" ] && { echo "[rig] clear for ${clear}s -- taking it"; return 0; }
    fi
    sleep 5
    waited=$((waited+5))
    [ $((waited % 300)) = 0 ] && echo "[rig] still waiting, ${waited}s"
    if [ "$WAIT_MAX_S" != 0 ] && [ $waited -ge "$WAIT_MAX_S" ]; then
      echo "[rig] gave up after ${waited}s"; return 1
    fi
  done
}
DRIVER="${SFB_CAMPAIGN_DRIVER:-}"
if [ -z "$DRIVER" ]; then
  mkdir -p "$(dirname "$LOCK")"
  exec 9>"$LOCK" || exit 1
  if ! flock -n 9; then echo "another copy of this script holds the lock; exiting"; exit 0; fi
  mkdir -p "$(dirname "$RIGLOCK")"
  exec 8>"$RIGLOCK" || exit 1
  if ! flock -n 8; then echo "[rig] another run holds $RIGLOCK -- waiting"; flock 8; fi
  echo "[rig] rig lock acquired (pid $$)"
  wait_for_rig || exit 1
else
  echo "[rig] driven by $DRIVER, which holds the locks and the clear window"
fi

# ---- hygiene (ds §9) ------------------------------------------------------
AS_FOUND=$(sudo -n rdmsr -a 0x1a4 | sort -u | tr '\n' ' ')
echo "[msr] 0x1a4 as-found: $AS_FOUND"
echo "[disk] $(df -h log | tail -1)"
FREE_GB=$(df -BG --output=avail log | tail -1 | tr -dc '0-9')
if [ "${FREE_GB:-0}" -lt 10 ]; then
  echo "REFUSED: less than 10 GB free on log/ -- the sample sink will not arm"
  exit 1
fi
for f in "$MAP" "$M2_LOG" "$M3_DIR"; do
  [ -e "$f" ] || { echo "REFUSED: $f does not exist"; exit 1; }
done
echo "[map] $MAP"; echo "[m2] $M2_LOG"; echo "[m3] $M3_DIR"
sudo -n setpci -s "$BDF" COMMAND=0x0146
echo "[bar] $BDF COMMAND=$(setpci -s "$BDF" COMMAND)"
# The walker window: one 1 GiB hugepage on the row's home node.  On a mixture
# line it is ALSO the scan pool the host arena is cut from, which is why the
# probe excludes the device family's own lines from it (ds §3.1).
case "$ROW" in sfb_interCD*) HNODE=0 ;; *) HNODE=1 ;; esac
HP1G=/sys/devices/system/node/node$HNODE/hugepages/hugepages-1048576kB
if [ "$(cat $HP1G/free_hugepages)" -lt 1 ]; then
  echo 2 | sudo -n tee $HP1G/nr_hugepages >/dev/null; sleep 2
fi
echo "[hugepages] node $HNODE 1 GiB: $(cat $HP1G/nr_hugepages) reserved, $(cat $HP1G/free_hugepages) free"

mkdir -p "$BASE"
RC=0

# ---- the two PURE lines, on the same day (ds §4.3) ------------------------
# NOT a second copy of the campaign: two rungs each, enough to say what this
# day's rung-0 base and one loaded point are for each generator.  The device
# anchor's Mop/s is the mixture's own top-rung device command, so the two are
# the same point of the same generator.
if [ "$MODE" = "--anchors" ]; then
  for L in host dev; do
    if [ "$L" = host ]; then
      OWN=host; ARUNGS="${AHOST_RUNGS:-0 2}"; XREL=""
    else
      OWN=dev;  ARUNGS="${ADEV_RUNGS:-0 33.554}"; XREL="--press-release cleanevict"
    fi
    OUT=$BASE/${ROW}__alloc_${OWN}_anchor
    echo "=== ANCHOR $ROW alloc.$OWN rungs=\"$ARUNGS\" -> $OUT ==="
    # shellcheck disable=SC2086
    sudo -n $PROBE --row "$ROW" --out-dir "$OUT" \
        --walk-map "$MAP" --bdf "$BDF" --m2-log "$M2_LOG" --m3-dir "$M3_DIR" \
        --press-sf alloc --victim-owner "$OWN" --press-site home \
        --cha-rel "$RELS" --pmon-passes "$PASSES" $XREL \
        --victim-targets "$ARUNGS" --reps "$REPS" \
        --solo-s "$SOLO_S" --warmup-s "$WARMUP_S" \
        --sample-window-s "$WINDOW_S" --recovery-s "$RECOV_S" \
        --strict $EXTRA_FLAGS 2>&1 | tee "$OUT.log" \
      | grep -E "^\[cell|^\[sfb|^\[cfg|^\[plan\] this|REFUSED|WARN|warn|strict"
    RC=${PIPESTATUS[0]}
    sync
    echo "--- ANCHOR alloc.$OWN exit $RC ---"
    python3 "$CHECK" "$OUT" || true
    [ "$RC" = 0 ] || break
  done
  echo "[msr] 0x1a4 after: $(sudo -n rdmsr -a 0x1a4 | sort -u | tr '\n' ' ') (as-found: $AS_FOUND)"
  echo "=== DONE: $BASE ==="
  echo "Pass these to the mixture run:"
  echo "  ANCHOR_HOST=$BASE/${ROW}__alloc_host_anchor ANCHOR_DEV=$BASE/${ROW}__alloc_dev_anchor"
  exit "${RC:-1}"
fi

# ---- the mixture line ------------------------------------------------------
OUT=$BASE/${ROW}__alloc_mix
echo "=== $ROW alloc.mix r=$R rel=$RELS rungs=\"${RUNGS:-the probe default}\"" \
     "reps=$REPS passes=$PASSES -> $OUT ==="
EXTRA=""
[ "$MODE" = "--calib" ] && EXTRA="--calib-only"
# shellcheck disable=SC2086
sudo -n $PROBE --row "$ROW" --out-dir "$OUT" \
    --walk-map "$MAP" --bdf "$BDF" --m2-log "$M2_LOG" --m3-dir "$M3_DIR" \
    --press-sf alloc --victim-owner mix --press-site home --mix-ratio "$R" \
    --cha-rel "$RELS" --pmon-passes "$PASSES" \
    ${RUNGS:+--victim-targets "$RUNGS"} --reps "$REPS" \
    ${ANCHOR_HOST:+--mix-anchor-host "$ANCHOR_HOST"} \
    ${ANCHOR_DEV:+--mix-anchor-dev "$ANCHOR_DEV"} \
    --solo-s "$SOLO_S" --warmup-s "$WARMUP_S" \
    --sample-window-s "$WINDOW_S" --recovery-s "$RECOV_S" \
    ${CAMPAIGN:+--campaign "$CAMPAIGN"} \
    --strict $EXTRA $EXTRA_FLAGS 2>&1 | tee "$OUT.log" \
  | grep -E "^\[cell|^\[sfb|^\[cfg|^\[plan\] this|^\[row|REFUSED|WARN|warn|strict|G-M"
RC=${PIPESTATUS[0]}
sync
echo "--- $ROW alloc.mix exit $RC ---"
[ "$MODE" = "--calib" ] || python3 "$CHECK" "$OUT" || true
echo "[msr] 0x1a4 after: $(sudo -n rdmsr -a 0x1a4 | sort -u | tr '\n' ' ') (as-found: $AS_FOUND)"
echo "[bmc] $(sudo -n ipmitool sel list 2>/dev/null | tail -2 | tr '\n' ';')"
[ -z "$DRIVER" ] && echo "=== DONE: $BASE ==="

if [ "$MODE" != "--calib" ] && [ -z "$DRIVER" ]; then
cat <<EOF

+------------------------------------------------------------------------+
| SAVE THE RAW DATA NOW.  Both steps.  (RUNBOOK.md section 7)             |
+------------------------------------------------------------------------+

  1. the whole run tree to the second disk:

     mkdir -p /path/to/archive/ldir_sf_busy
     cp -a $BASE /path/to/archive/ldir_sf_busy/

  2. the samples into the figure directory (APPEND ONLY -- the mixture line
     is a NEW line key, so nothing already in data/ moves):

     python3 doc/writing/plots/mod_sf/bwlat/extract_sfb.py --archive-full \\
             $BASE/*/

  then read the gate tables:

     python3 python/experiments/ldir_sf_busy/check_sfb.py $BASE/*/

EOF
fi
exit "${RC:-1}"
