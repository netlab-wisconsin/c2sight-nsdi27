#!/bin/bash
# ldir_sf_busy CAMPAIGN 2: run the ds §4.4 table, one line at a time, into ONE
# campaign directory.
#
# Design doc (the methodology authority, written before any number):
#   doc/specs/2026-08-21-ldir-sf-busy-ds.zh.md          (v2 -- §4.4 IS this file)
# Execution sheet:
#   doc/specs/2026-08-24-ldir-sf-busy-victim-owner-plan.zh.md
# Results owner:
#   doc/opened_issues/ldir_sf_busy/README.md
#
# WHAT THIS SCRIPT IS.  run_sfb_host.sh and run_sfb_dev.sh each run ONE line
# (one probe invocation).  ds §4.4 says which lines campaign 2 consists of, and
# that table is the only thing this file adds: the fifteen QUICK lines and the
# twelve NORMAL ones, each dispatched to whichever of the two runners owns its
# probe row.  Everything else -- the placements, the ladders, the gates -- still
# comes from the row and the probe.
#
#   --quick   ds §4.4's quick column, 19 lines (15 + v2.1's four pinfit
#             twins, ds §14.5): 16 reps, pass 1, three rungs,
#             quarter-length phases, into log/ldir_sf_busy/quick_<TS>/.
#             It answers ONE question (is the top-rung Delta p50 different
#             between the two victim_owners) and ds §9 item 15 keeps its PMON
#             columns out of every figure.
#   (none)    ds §4.4's normal column, 16 lines (12 + v2.1's four pinfit
#             twins): 3 reps, all passes, the probe's
#             own ladder, into log/ldir_sf_busy/v2_<TS>/.
#
# THE TWO CAMPAIGNS ARE TWO DIRECTORIES ON PURPOSE (ds §4.4).  extract_sfb.py
# splits them by campaign directory and `campaign_kind` is in the summary's
# grouping key; a 0.5 s window and a 2 s window must never average together.
#
# WHY IT DRIVES THE OTHER TWO SCRIPTS INSTEAD OF THE PROBE.  A line is not just
# an argv: it is a 1 GiB walker window on the right node, a BAR that has to be
# armed, evidence pointers that go in the manifest, a check_sfb.py read
# afterwards, and a sync.  Those live in the two runners, and a third copy here
# would be the copy that drifts.  This script holds the campaign-level things a
# per-line runner cannot: the locks, ONE clear window per line, and one
# raw-data reminder at the end.  It passes SFB_CAMPAIGN_DRIVER so the children
# do not try to re-take the locks their parent is holding.
#
# Usage -- REFRESH SUDO, THEN RUN THIS SCRIPT AS YOURSELF:
#   sudo -v && python/experiments/ldir_sf_busy/run_sfb_v2.sh --quick
#   sudo -v && python/experiments/ldir_sf_busy/run_sfb_v2.sh
#
# `sudo -v` refreshes the credential; the probe runs under `sudo -n` inside the
# child scripts.  DO NOT put sudo in front of this script while also setting
# variables -- sudo resets the environment and your variables are dropped.
#
# Knobs (all optional, all forwarded to the children unchanged):
#   MAP= BDF= M2_LOG= M3_DIR=      the run's inputs and evidence pointers
#   BASE=                          a campaign directory of your own
#   CLEAR_S= WAIT_MAX_S=           the exclusivity window
#   REPS= RUNGS= RELS= WA= POOL=   override what the campaign column says
#   OWNER= SITE= HINT= RELEASE= ARENA= BANDK=   the ds §3.4 per-line knobs
# Overriding any of the last two groups makes the run something other than
# ds §4.4's campaign 2 -- say so in the campaign's log.md.
set -u
cd "$(dirname "$0")/../../.."

MODE="${1:-full}"
case "$MODE" in
  --quick|full) ;;
  *) echo "usage: run_sfb_v2.sh [--quick]"
     echo "  This script runs ds §4.4's campaign table.  For one line, or for"
     echo "  --calib / --smoke, call run_sfb_host.sh or run_sfb_dev.sh."
     exit 2 ;;
esac

TS=$(date +%Y%m%d_%H%M)
HOST_RUNNER=python/experiments/ldir_sf_busy/run_sfb_host.sh
DEV_RUNNER=python/experiments/ldir_sf_busy/run_sfb_dev.sh
CHECK=python/experiments/ldir_sf_busy/check_sfb.py
BDF="${BDF:-0000:bd:00.1}"
M2_LOG="${M2_LOG:-log/smoke/tgen_walk_shadow_20260823_091452.txt}"
M3_DIR="${M3_DIR:-log/device_cha_set_walker/20260823_092110_m3}"
MAP="${MAP:-log/cha_hash_verify/full64_20260822_032209/addr_map.txt}"

# ds §4.4, THE TABLE.  One line per row of it: `<probe row> <press_sf>.<who>[:<release>]`.
# The reuse column is not here -- those runs are already on disk and campaign 2
# does not re-take them; extract_sfb.py maps their schema 4 into the same
# summary (ds §7).  What IS here is every cell the ds marks 🆕 or 🔁.
#
# Order: grouped by probe row, because each line is a separate run that
# re-calibrates from scratch and a row change costs nothing extra.  The quick
# column leads with `intraC × alloc.host` for the reason ds §4.4 gives -- the
# demo figure compares a host victim against a device victim, so the host line
# must be measured the same day, on the same CHA X, as the device ones.
# A THIRD COLUMN, ADDED 2026-08-24: per-line environment for the child runner.
# v2.1 needs it because its two device lines differ ONLY in PINWAYS -- 22 makes
# the set overflow, 21 makes it fit -- and that difference cannot be spelled in
# the line word.  Everything else on a line still comes from the row and the
# spelling; this column is for a setting the ds attaches to the LINE.
#
# EVERY `alloc.dev:victim` NOW TRAVELS WITH ITS `:pinfit` TWIN, and they are
# adjacent on purpose: the twin is what proves the pin pool holds its ways
# (G16), so a victim line without its twin measured the same day, on the same
# CHA X, is a line nobody can check.
QUICK_TABLE="
sfb_intraC     alloc.host
sfb_intraC     fwd.dev
sfb_intraC     alloc.dev:victim   PINWAYS=22
sfb_intraC     alloc.dev:pinfit   PINWAYS=21
sfb_interD_nc  fwd.dev
sfb_interD_nc  alloc.dev:victim   PINWAYS=22
sfb_interD_nc  alloc.dev:pinfit   PINWAYS=21
sfb_interD_c   fwd.dev
sfb_interD_c   alloc.dev:victim   PINWAYS=22
sfb_interD_c   alloc.dev:pinfit   PINWAYS=21
sfb_interC     fwd.host
sfb_interC     alloc.host
sfb_interC     fwd.dev
sfb_interC     alloc.dev:victim   PINWAYS=22
sfb_interC     alloc.dev:pinfit   PINWAYS=21
sfb_interCD_nc fwd.host
sfb_interCD_nc alloc.host
sfb_interCD_c  fwd.host
sfb_interCD_c  alloc.host
"
# The normal column.  `alloc.dev:cleanevict` is the no-victim control (ds §11
# item 3: normal only, intraC and the flipped interC).  Every interC line is
# NEW GROUND, not a re-run: ds §3.7 v2.1 flipped that row's home to LS
# (probe S0, pressure S1), so v1's interC runs -- the two that failed AND the
# two xsock lines that landed -- belong to the retired orientation
# (`interC_v1`, ds §7) and are not comparable.
NORMAL_TABLE="
sfb_intraC     fwd.dev
sfb_intraC     alloc.dev:victim     PINWAYS=22
sfb_intraC     alloc.dev:pinfit     PINWAYS=21
sfb_intraC     alloc.dev:cleanevict
sfb_interD_nc  fwd.dev
sfb_interD_nc  alloc.dev:victim     PINWAYS=22
sfb_interD_nc  alloc.dev:pinfit     PINWAYS=21
sfb_interD_c   fwd.dev
sfb_interD_c   alloc.dev:victim     PINWAYS=22
sfb_interD_c   alloc.dev:pinfit     PINWAYS=21
sfb_interC     fwd.host
sfb_interC     alloc.host
sfb_interC     fwd.dev
sfb_interC     alloc.dev:victim     PINWAYS=22
sfb_interC     alloc.dev:pinfit     PINWAYS=21
sfb_interC     alloc.dev:cleanevict
"
# ds §14.12: the starting value is 5 GiB/s and the pin-rate smoke (ds §14.5
# step 3) settles the real one -- put THAT number here for a campaign, and say
# in the results index which smoke it came from.
PINGIBS="${PINGIBS:-5}"

if [ "$MODE" = "--quick" ]; then
  TABLE="$QUICK_TABLE"; CHILD_MODE="--quick"
  BASE="${BASE:-log/ldir_sf_busy/quick_${TS}}"
else
  TABLE="$NORMAL_TABLE"; CHILD_MODE=""
  BASE="${BASE:-log/ldir_sf_busy/v2_${TS}}"
fi
NLINE=$(echo "$TABLE" | grep -c '[^[:space:]]')
echo "[campaign] ${MODE#--} -- $NLINE lines of ds §4.4 -> $BASE"

# ---- exclusivity gate (ds §4.3 step 0, §9.3) -----------------------------
# The box hosts several sessions and the PMON boxes, the S1 cores and the FPGA
# are shared.  Three rules, all learned the hard way
# (project_shared_hw_exclusivity):
#   - match on `ps -eo comm=` against probe BINARY names, never on argv: a
#     pgrep -f pattern matches other WATCHERS too, and two watchers deadlock;
#   - hold an flock for the script's whole life, so a second copy exits at once
#     and the kernel releases the lock even on SIGKILL;
#   - require the rig to stay CLEAR FOR A WHOLE WINDOW, not one sample -- the
#     other session's campaign is a loop and it is idle between invocations.
#
# THIS CAMPAIGN NEEDS THE EXCLUSIVITY MORE THAN MOST.  It programs every CHA
# box on both sockets through plat_cha_t and opens the global PMON freeze
# around each measured window; a second tool doing the same thing does not
# fail, it silently re-programs the counters under this one.  Every row in the
# ds §4.4 table also drives the FPGA -- on sfb_intraC the pressure is port 0 --
# and the FPGA is a singleton (ds §9 item 3), so the walker binaries are in the
# pattern too.
# NOT IN /tmp.  This host runs fs.protected_regular=2, which forbids opening a
# regular file for writing inside a sticky world-writable directory when the
# opener is not the file's owner -- AND ROOT IS NOT EXEMPT.  So a /tmp lock
# created by an unprivileged run makes every later `sudo run_sfb_host.sh` die
# with "Permission denied" on this very line, which is a confusing way to lose
# a campaign.  log/ is an ordinary directory, so the rule does not apply; the
# rig lock below has always lived there for the same reason.
# THE LOCKS ARE TAKEN HERE AND HELD FOR THE WHOLE CAMPAIGN.  The children see
# SFB_CAMPAIGN_DRIVER and skip their own copy of this block; the two file
# descriptors stay open across every child, so a second campaign script exits
# at once and the kernel releases both even on SIGKILL.
LOCK=log/ldir_sf_busy/.script.lock
RIGLOCK=log/gdir_bw_lat/.rig.lock          # the box-wide lock the others take
# THE NAMES ARE TRUNCATED TO 15 CHARACTERS ON PURPOSE.  `ps -eo comm=` prints
# the kernel's comm field, which is TASK_COMM_LEN-1 = 15 bytes -- a running
# `home_interf_probe` shows up as `home_interf_pro`.  Anchored full names match
# NOTHING, so this gate silently passed while another campaign's probe was on
# the box.  Measured 2026-08-23: the pattern below scored 0 against a live
# home_interf_probe.  That is how a contaminated run gets past the one check
# that exists to stop it (doc/opened_issues/ldir_sf_busy/README.md).
# Keep every entry <= 15 chars.  The older device_bw_lat scripts always did.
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
mkdir -p "$(dirname "$LOCK")"
exec 9>"$LOCK" || exit 1
if ! flock -n 9; then
  echo "another copy of this script holds the lock; exiting"
  exit 0
fi
mkdir -p "$(dirname "$RIGLOCK")"
exec 8>"$RIGLOCK" || exit 1
if ! flock -n 8; then echo "[rig] another run holds $RIGLOCK -- waiting"; flock 8; fi
echo "[rig] rig lock acquired (pid $$)"
wait_for_rig || exit 1

# ---- hygiene (ds §4.3 step 0, §9) ----------------------------------------
# The probe brackets 0x1a4 itself (disable + atexit + SIGINT/SIGTERM restore),
# pins the uncore to 0x17 and pins every participating core's clock; the script
# only RECORDS the as-found state so the collector can prove it was restored.
#
# THE DISK CHECK IS A GATE, NOT A COURTESY (ds §5.3 G13).  exp_init arms the
# sparse-histogram sample sink, and when the disk is nearly full it REFUSES to
# arm and says so in the manifest -- that run has no sample-level quantiles,
# and the figure's p25/p75 have no substitute.
AS_FOUND=$(sudo -n rdmsr -a 0x1a4 | sort -u | tr '\n' ' ')
echo "[msr] 0x1a4 as-found: $AS_FOUND"
echo "[disk] $(df -h log | tail -1)"
FREE_GB=$(df -BG --output=avail log | tail -1 | tr -dc '0-9')
if [ "${FREE_GB:-0}" -lt 10 ]; then
  echo "REFUSED: less than 10 GB free on log/ -- the sample sink will not arm"
  echo "         and every cell would carry the G13 gate bit (ds §5.3)."
  exit 1
fi
if [ ! -r "$MAP" ]; then
  echo "REFUSED: --walk-map $MAP is not readable."
  echo "         It is the MEASURED PA->CHA map (ds §3.1) and must carry a"
  echo "         fitted high table (c0 >= 0); see doc/closed_issues/cha_hash_verify/."
  exit 1
fi
echo "[map] $MAP"
# The device preconditions.  Unconditional here: ds §4.4's table drives the
# device on every row it names -- on sfb_intraC the probe is a host core but
# the pressure is port 0, and ds §9 item 3 puts that run behind the same FPGA
# gate as a device row.
for f in "$M2_LOG" "$M3_DIR"; do
  if [ ! -e "$f" ]; then
    echo "REFUSED: $f does not exist.  It is the M2 log / M3 run dir this campaign"
    echo "         records as its ds §4.3 step 0 evidence (M2_LOG= / M3_DIR= to re-point)."
    exit 1
  fi
done
echo "[m2] $M2_LOG"; echo "[m3] $M3_DIR"
# The BAR: every MMIO read returns all-ones until COMMAND has Memory-Space +
# Bus-Master set, and a reboot or a re-flash clears them (this box comes back
# at 0x0140).  0x0146 is the ds §9 item 2 value 0x006 plus the two parity/SERR
# bits this box already had -- writing a bare 0x006 would clear them, which is
# a change to the machine nobody asked for.  The children re-arm it per line;
# doing it here too fails the campaign in the first second rather than the
# first minute.
sudo -n setpci -s "$BDF" COMMAND=0x0146
echo "[bar] $BDF COMMAND=$(setpci -s "$BDF" COMMAND)"

mkdir -p "$BASE"
RC=0
N=0
while read -r ROW LINE KNOBS; do
  [ -z "${ROW:-}" ] && continue
  case "$ROW" in \#*) continue ;; esac
  N=$((N+1))
  # ONE CLEAR WINDOW PER LINE, not one per campaign.  A normal campaign is
  # hours long; the box is shared, and the tenant that matters is the one that
  # starts at hour two.  The child's own gate is skipped (it would deadlock on
  # its parent's lock), so this is where that check has to happen.  Between
  # lines the rig really is idle -- the previous child has exited -- so the
  # window costs CLEAR_S per line and nothing else.
  if [ "$N" != 1 ]; then
    wait_for_rig || { RC=1; break; }
  fi
  case "$ROW" in
    sfb_interD_*|sfb_interCD_*) RUNNER=$DEV_RUNNER ;;   # the probe IS the device
    *)                          RUNNER=$HOST_RUNNER ;;  # a host core is the probe
  esac
  echo
  echo "########## [$N/$NLINE] $ROW  $LINE  ($(basename "$RUNNER")) ##########"
  # SFB_CAMPAIGN_DRIVER says "your parent holds both locks, has already waited
  # out a clear window, and will print the raw-data reminder once at the end".
  # It skips nothing else: the child still checks the disk, the map and the
  # evidence pointers, still reserves its 1 GiB window, still arms the BAR,
  # still runs check_sfb.py and still syncs.
  # SUDO_ENV_OK stops the child's 10-second "your variables were dropped"
  # warning from firing nine times when the campaign itself is run as root.
  # $KNOBS is the table's third column, unquoted so its VAR=val words split.
  # PINGIBS is a CAMPAIGN-wide setting rather than a per-line one: ds §14.5
  # step 3 measures ONE rate and every pin line then uses it, so overriding it
  # per line would put two constructions in one figure.
  env SFB_CAMPAIGN_DRIVER=run_sfb_v2.sh SUDO_ENV_OK=1 \
      BASE="$BASE" ROWS="$ROW" SFB_LINES="$LINE" \
      MAP="$MAP" BDF="$BDF" M2_LOG="$M2_LOG" M3_DIR="$M3_DIR" \
      PINGIBS="$PINGIBS" $KNOBS \
      bash "$RUNNER" $CHILD_MODE </dev/null
  RC=$?
  if [ "$RC" != "0" ]; then
    echo "STOP: [$N/$NLINE] $ROW $LINE exited $RC.  ds §4.3 says the gates must"
    echo "      be clean before the next line -- fix the cause, do not run on."
    echo "      To resume, run the remaining lines by hand into the SAME"
    echo "      campaign directory (each row goes to the runner that owns it):"
    echo "        BASE=$BASE ROWS=$ROW SFB_LINES=$LINE \\"
    echo "            $RUNNER ${CHILD_MODE:-}"
    break
  fi
done <<EOF
$TABLE
EOF

echo
echo "[msr] 0x1a4 after: $(sudo -n rdmsr -a 0x1a4 | sort -u | tr '\n' ' ') (as-found: $AS_FOUND)"
echo "[bmc] $(sudo -n ipmitool sel list 2>/dev/null | tail -2 | tr '\n' ';')"
echo "=== DONE: $BASE  ($N of $NLINE lines) ==="

# ---- the raw-data reminder (RUNBOOK §7) ----------------------------------
# PRINTED, NOT DONE FOR YOU, and that is deliberate: copying tens of GB and
# writing into a tracked directory are decisions with consequences, and this
# script already holds root.  What it can do is make the commands impossible to
# get wrong, with the campaign name already filled in.  The children stay quiet
# so this is the only copy.
#
# THE EXTRACTOR LINE IS DIFFERENT FOR A QUICK CAMPAIGN: it must not write
# data/, because the demo's numbers are not the paper's (ds §4.1, §9 item 15).
# --out-dir sends the summary somewhere else and plot_sfb.py --campaign quick
# reads it from there.
cat <<EOF

+------------------------------------------------------------------------+
| SAVE THE RAW DATA NOW.  Both steps.  (RUNBOOK.md section 7)             |
+------------------------------------------------------------------------+

  1. the whole campaign tree to the second disk:

     mkdir -p /path/to/archive/ldir_sf_busy
     cp -a $BASE /path/to/archive/ldir_sf_busy/
     diff -r $BASE \\
             /path/to/archive/ldir_sf_busy/$(basename "$BASE") \\
       && echo "COPY VERIFIED"

  2. the summary:
EOF
if [ "$MODE" = "--quick" ]; then
cat <<EOF

     Q=log/ldir_sf_busy/quick_summary_${TS}
     python3 doc/writing/plots/mod_sf/bwlat/extract_sfb.py --out-dir \$Q \\
             $BASE/*/
     python3 doc/writing/plots/mod_sf/bwlat/plot_sfb.py --campaign quick \\
             --data \$Q/summary_sfb.csv --out \$Q

     A QUICK CAMPAIGN DOES NOT WRITE data/ (ds §4.1): 16 short reps at three
     rungs answer one question and its PMON columns are noise-limited.  The
     demo figures carry the demo_ prefix and stay out of the paper.
EOF
else
cat <<EOF

     python3 doc/writing/plots/mod_sf/bwlat/extract_sfb.py --archive-full \\
             $BASE/*/ <the reused v1 run directories -- ds §4.4>
     git status --short doc/writing/plots/mod_sf/bwlat/data/
EOF
fi
cat <<EOF

  then read the gate tables:

     python3 $CHECK $BASE/*/

EOF
exit "${RC:-1}"
