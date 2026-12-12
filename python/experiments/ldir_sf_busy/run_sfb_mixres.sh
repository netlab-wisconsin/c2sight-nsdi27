#!/bin/bash
# ldir_sf_busy, THE MIXTURE-RESIDENT LINE: one host cold-read pool inserting
# into K = 512 snoop-filter sets, and a CXL device family that FITS the DCOH
# living in those same sets.  Three arms per rung, one variable between them.
#
# The question (mixture-resident ds §1.3): when the host pool takes the
# device's snoop-filter entry -- a back-invalidation over the CXL link -- does
# the bystander pay anything, and how large can the device's share of the
# victims be made on this hardware?
#
# Design doc:   doc/specs/2026-08-26-sfb-mixture-resident-ds.zh.md
# Results:      doc/opened_issues/sfb_mixture_resident/README.md
# Figures:      doc/writing/plots/mod_sf/bwlat/
#
# WHAT DIFFERS FROM run_sfb_mix.sh (the v1 byte-ratio line, whose device half
# was thrashing -- mixture-line ds §-1):
#   - the device family FITS: --arena-band-k 512 --arena-band-bits 2045 gives
#     512 SF sets 1:1 onto 512 DCOH buckets, and --arena-lines 2048 puts
#     N_dev = 4 lines in each = exactly W.  G23 refuses at calibration if that
#     arithmetic does not come out;
#   - the host pool is confined to the SAME 512 sets (the probe derives
#     64 lines/set x K by itself), so the two owners actually meet;
#   - the device runs CLOSED-LOOP (--arena-mode serialize), so its t_op is a
#     latency and dev_miss_frac is the back-invalidation rate.  There is no r
#     and no commanded device rate;
#   - THREE ARMS interleaved inside the rung (--mix-arm), and the reading is
#     one arm minus another at the same rung.  No additive prediction, no
#     same-day anchors: host_only IS the baseline, in the same run;
#   - --clst is ALLOWED (serialize composes with the trace ring, unlike
#     TGEN_MODE_PRESSURE);
#   - --pass34-all.  The probe's default runs passes 3/4 at the first, middle
#     and last rung only, because on the parent line they are attribution and
#     not the result.  HERE PASS 4 IS A RESULT: sf_evict_per_s is f_dev_lb's
#     denominator and the thing E6 compares across arms, so a 3-of-7 sample
#     would leave the device's victim share undrawn over most of the ladder.
#     It also keeps every rung's cell mix identical, which is what the arm
#     differencing assumes.
#
# Usage -- REFRESH SUDO, THEN RUN AS YOURSELF (sudo drops your variables):
#   sudo -v && python/experiments/ldir_sf_busy/run_sfb_mixres.sh --calib
#   sudo -v && python/experiments/ldir_sf_busy/run_sfb_mixres.sh --smoke
#   sudo -v && python/experiments/ldir_sf_busy/run_sfb_mixres.sh
#   ARMS=host_only,resident sudo -v && ... run_sfb_mixres.sh   # drop the control
set -u
cd "$(dirname "$0")/../../.."

if [ "$(id -u)" = 0 ] && [ -z "${SUDO_ENV_OK:-}" ]; then
  echo "NOTE: running as root.  Variables set in front of a plain \`sudo\` were"
  echo "      DROPPED.  Use: sudo -v && VARS=... python/.../run_sfb_mixres.sh"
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
RELS="${RELS:-same,diff}"
ARMS="${ARMS:-host_only,resident,nonres}"

# ---- the construction (ds §3.1).  These five belong together: K x N_dev is
# the family, and --arena-band-bits is what makes one band set one DCOH
# bucket.  Change one and G23 refuses at calibration rather than at read time.
BAND_K="${BAND_K:-512}"
BAND_BITS="${BAND_BITS:-2045}"
ARENA_LINES="${ARENA_LINES:-2048}"      # / BAND_K = N_dev = 4 = W
NONRES_MULT="${NONRES_MULT:-4}"         # the control's family = 4 x W per bucket
DEV_HINT="${DEV_HINT:-RdOwn}"

# ---- dcoh_geometry's two reference times (ds §5.4).  READ FROM THE JSON, not
# typed: dev_miss_frac interpolates between them, so a stale pair silently
# rescales this line's only device-side reading.
GEOM="${GEOM:-log/dcoh_geometry/geom_20260825_161026/geometry.json}"
if [ ! -f "$GEOM" ]; then
  echo "REFUSED: $GEOM does not exist -- t_hit / t_cold have no source"; exit 1
fi
GEOM_HINT=$(echo "$DEV_HINT" | tr 'A-Z' 'a-z')
case "$GEOM_HINT" in rdown) GKEY=owned ;; rdshared) GKEY=shared ;;
                     *) echo "REFUSED: no geometry key for --dev-hint $DEV_HINT"; exit 1 ;; esac
read -r T_HIT T_COLD T_THRASH <<EOF
$(python3 -c "
import json,sys
g=json.load(open('$GEOM'))['$GKEY']
print(g['t_hit'], g['t_cold'], g['t_thrash'])")
EOF
echo "[geom] $GEOM [$GKEY]: t_hit=$T_HIT t_cold=$T_COLD t_thrash=$T_THRASH ns"

# ---- phases.  serialize's TIMES is finite (2^24 - 2^k), so the window must
# not be so long that the engine runs out early and the wall-clock average
# stops being a latency -- the probe divides by p0_busy_s for exactly that
# reason (mixture_pressure ds §5.3), and these are that ds's values.
SOLO_S="${SOLO_S:-0.5}"; WARMUP_S="${WARMUP_S:-0.3}"
WINDOW_S="${WINDOW_S:-1.0}"; RECOV_S="${RECOV_S:-0.5}"

case "$MODE" in
  # G-M3 / G23 / the two histograms only: no traffic, no counters.  Read the
  # calibration log before spending a campaign -- every refusal this line has
  # is arithmetic that happens here.
  --calib)   REPS=1; RUNGS="0"; PASSES="1"
             BASE="${BASE:-log/ldir_sf_busy/mixrescalib_${TS}}" ;;
  # Both ends of the ladder, one rep: G-R1 (rung 0 resident = t_hit) and G-R2
  # (nonres = thrash) are the two verdicts to read before the campaign.
  --smoke)   REPS="${REPS:-1}"; RUNGS="${RUNGS:-0 2.5}"; PASSES="${PASSES:-1,4,5}"
             RELS="${RELS:-same}"
             BASE="${BASE:-log/ldir_sf_busy/mixressmoke_${TS}}" ;;
  *)         REPS="${REPS:-3}"; RUNGS="${RUNGS:-0 0.25 0.5 1 1.5 2 2.5}"
             PASSES="${PASSES:-1,4,5}"
             BASE="${BASE:-log/ldir_sf_busy/mixres_${TS}}" ;;
esac
EXTRA_FLAGS="${EXTRA_FLAGS:-}"

# ---- exclusivity gate (ds §9 item 1) --------------------------------------
# The same three rules as every other runner here: match on `ps -eo comm=`
# (15 bytes, so full names match NOTHING), hold an flock for the script's whole
# life, and require the rig CLEAR FOR A WHOLE WINDOW.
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
# The walker window: one 1 GiB hugepage on the row's home node.  It is ALSO
# the pool the host arena is cut from, which is why the probe excludes BOTH
# families' lines from it (ds §3.1) -- the two owners must meet in a shared
# SET, never on a shared LINE.
case "$ROW" in sfb_interCD*) HNODE=0 ;; *) HNODE=1 ;; esac
HP1G=/sys/devices/system/node/node$HNODE/hugepages/hugepages-1048576kB
if [ "$(cat $HP1G/free_hugepages)" -lt 1 ]; then
  echo 2 | sudo -n tee $HP1G/nr_hugepages >/dev/null; sleep 2
fi
echo "[hugepages] node $HNODE 1 GiB: $(cat $HP1G/nr_hugepages) reserved, $(cat $HP1G/free_hugepages) free"

mkdir -p "$BASE"
OUT=$BASE/${ROW}__alloc_mixres
echo "=== $ROW alloc.mix arms=$ARMS rel=$RELS rungs=\"$RUNGS\"" \
     "reps=$REPS passes=$PASSES -> $OUT ==="
EXTRA=""
[ "$MODE" = "--calib" ] && EXTRA="--calib-only"
# shellcheck disable=SC2086
sudo -n $PROBE --row "$ROW" --out-dir "$OUT" \
    --walk-map "$MAP" --bdf "$BDF" --m2-log "$M2_LOG" --m3-dir "$M3_DIR" \
    --press-sf alloc --victim-owner mix --press-site home \
    --mix-arm "$ARMS" \
    --arena-band-k "$BAND_K" --arena-band-bits "$BAND_BITS" \
    --arena-lines "$ARENA_LINES" --mix-nonres-mult "$NONRES_MULT" \
    --arena-mode serialize --arena-port 0 --dev-hint "$DEV_HINT" \
    --t-hit-ns "$T_HIT" --t-cold-ns "$T_COLD" --dcoh-geom-src "$GEOM" \
    --cha-rel "$RELS" --pmon-passes "$PASSES" --pass34-all \
    --victim-targets "$RUNGS" --reps "$REPS" \
    --solo-s "$SOLO_S" --warmup-s "$WARMUP_S" \
    --sample-window-s "$WINDOW_S" --recovery-s "$RECOV_S" \
    --strict $EXTRA $EXTRA_FLAGS 2>&1 | tee "$OUT.log" \
  | grep -E "^\[cell|^\[sfb|^\[cfg|^\[plan\] this|^\[plan\] MIX|^\[row|REFUSED|WARN|warn|strict|G-R|G23"
RC=${PIPESTATUS[0]}
sync
echo "--- $ROW alloc.mixres exit $RC ---"
[ "$MODE" = "--calib" ] || python3 "$CHECK" "$OUT" || true
echo "[msr] 0x1a4 after: $(sudo -n rdmsr -a 0x1a4 | sort -u | tr '\n' ' ') (as-found: $AS_FOUND)"
echo "[bmc] $(sudo -n ipmitool sel list 2>/dev/null | tail -2 | tr '\n' ';')"
[ -z "$DRIVER" ] && echo "=== DONE: $BASE ==="

if [ "$MODE" != "--calib" ] && [ -z "$DRIVER" ]; then
cat <<EOF

+------------------------------------------------------------------------+
| SAVE THE RAW DATA NOW.  (RUNBOOK.md section 7)                          |
+------------------------------------------------------------------------+

     mkdir -p /path/to/archive/ldir_sf_busy
     cp -a $BASE /path/to/archive/ldir_sf_busy/

  then read the arms:

     python3 python/experiments/ldir_sf_busy/check_sfb.py $BASE/*/

EOF
fi
exit "${RC:-1}"
