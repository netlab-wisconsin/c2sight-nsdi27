#!/bin/bash
# ldir_sf_busy v2.3 QUEUE CENSUS: run ds §6.1's three blocks, one line at a
# time, into ONE campaign directory.
#
# Design doc (the methodology authority, written before any number):
#   doc/specs/2026-08-25-ldir-sf-busy-update-ds.zh.md    (§6.1 IS this file)
# Twin (everything not rewritten there still applies):
#   doc/specs/2026-08-21-ldir-sf-busy-ds.zh.md
# Results owner:
#   doc/opened_issues/ldir_sf_busy/README.md, section "v2.3 queue census"
#
# WHAT THIS SCRIPT IS.  run_sfb_host.sh and run_sfb_dev.sh each run ONE line.
# ds §6.1 says which lines the census consists of, and that table is the only
# thing this file adds -- exactly the relationship run_sfb_v2.sh has to ds §4.4,
# and the locking, the per-line clear window and the sudo handling are lifted
# from it unchanged rather than re-invented.
#
# THE THREE BLOCKS ANSWER DIFFERENT QUESTIONS AND ARE INDEPENDENT:
#
#   --block A   NEEDS NO NEW CODE.  Nine runs of passes 1-5 with two knobs
#               swept: the pressure pool's POPULATION at a fixed offered
#               bandwidth (A1), and WHICH CHA the storm is aimed at (A2).
#               They decide whether Q-B's trigger is the number of in-flight
#               core requests or the bytes, and how far the effect reaches --
#               i.e. the PRIOR for U5 (an active throttle) against U6 (mesh
#               backpressure).  ~40 min.
#
#   --block C   Q-D: why a device-initiated remote read is held at the home
#               CHA for microseconds while a core on the same path pays 9 ns.
#               CHEAPEST AND HIGHEST-SIGNAL of the three, and it depends on
#               none of the undocumented encodings, which is why ds §6.1 runs
#               it before block B.  ~50 min.
#
#   --block B   Q-A and Q-C: which SEGMENT inside CHA X the bystander waits
#               in, and whether the probe's own request is ever rejected.
#               Needs the tid passes and the pass-11 A/B.  ~2.6 h.
#
#   --block ABC runs A, then C, then B, in ds §6.1's execution order.
#
# WHY THE ORDER IS NOT A1..B5.  ds §6.1: Q-D first because it is cheap, its
# signal is 40x its noise, and it needs neither FILTER0 nor an undocumented
# umask; block A next-to-free; block B last because it is the long one and
# block A's result changes how its distress/bounce readings are read.
#
# Usage -- REFRESH SUDO, THEN RUN THIS SCRIPT AS YOURSELF:
#   sudo -v && python/experiments/ldir_sf_busy/run_sfb_census.sh --block A
#   sudo -v && python/experiments/ldir_sf_busy/run_sfb_census.sh --block C
#   sudo -v && python/experiments/ldir_sf_busy/run_sfb_census.sh --block B
#
# `sudo -v` refreshes the credential; the probe runs under `sudo -n` inside the
# child scripts.  DO NOT put sudo in front of this script while also setting
# variables -- sudo resets the environment and your variables are dropped.
#
# Knobs (all optional):
#   BASE=                 a campaign directory of your own
#   MAP= BDF= M2_LOG= M3_DIR=   the run's inputs and evidence pointers
#   CLEAR_S= WAIT_MAX_S=  the exclusivity window
#   TIER=1                block B only: the FIRST-TIER pass list per line
#                         (ds §5's cut-from-the-back order), ~25 min a line
#   DRYRUN=1              print the table and the child command lines, run
#                         nothing.  Costs no rig time and is the right way to
#                         check a table edit.
set -u
cd "$(dirname "$0")/../../.."

BLOCK=""
while [ $# -gt 0 ]; do
  case "$1" in
    --block) BLOCK="${2:-}"; shift 2 ;;
    --block=*) BLOCK="${1#*=}"; shift ;;
    -h|--help) sed -n '2,66p' "$0"; exit 0 ;;
    *) echo "REFUSED: unknown argument '$1' (--block A|B|C|ABC)"; exit 1 ;;
  esac
done
case "$BLOCK" in
  A|B|C|ABC) ;;
  *) echo "REFUSED: --block A|B|C|ABC is required"; exit 1 ;;
esac

HOST_RUNNER=python/experiments/ldir_sf_busy/run_sfb_host.sh
DEV_RUNNER=python/experiments/ldir_sf_busy/run_sfb_dev.sh
MAP="${MAP:-log/cha_hash_verify/full64_20260822_032209/addr_map.txt}"
BDF="${BDF:-0000:bd:00.1}"
M2_LOG="${M2_LOG:-log/smoke/tgen_walk_shadow_20260823_091452.txt}"
M3_DIR="${M3_DIR:-log/device_cha_set_walker/20260823_092110_m3}"
TS="$(date +%Y%m%d_%H%M)"
BASE="${BASE:-log/ldir_sf_busy/census_${TS}}"
DRYRUN="${DRYRUN:-}"
TIER="${TIER:-}"

# ---- ds §6.1's TABLE ------------------------------------------------------
# Columns:  ID | runner | ROW | SFB_LINE | knobs (VAR=val, space separated)
#
# THE POOLS ARE THE ROW'S OWN, TRUNCATED.  sfb_intraC's cold-read pool is
# cpus 37-52 (16 cores on socket 1) and sfb_interCD_*'s is 0-7,20-27 (16 on
# socket 0).  A1 and the N=4 lines take the FIRST N of that list, so the cores
# that stay are the same cores in every run of the sweep -- otherwise "fewer
# cores" would also mean "different cores", and the two cannot be told apart.
#
# THE PASS LISTS ARE ds §6.1's, verbatim.  Their ORDER matters and is kept:
# passes 1-4 (and 5 where the line needs it) run FIRST, because they are the
# TENANT CANARY -- they must reproduce the 08-23 / 08-24 campaign, and a run
# whose canary already disagrees has nothing to say about the new counters
# (gate U9).
#
# THE FIRST TIER (TIER=1) is ds §5's cut order, applied from the back: on the
# host lines it keeps the six direct discriminators plus the undocumented A/B,
# and on the Q-D lines it keeps the ten the ds calls tier one.
read -r -d '' TABLE_A <<'EOF'
A1_np4   host  sfb_intraC  alloc.host  RUNGS="0 2.0" POOL=37-40 RELS=same,diff REPS=3 PASSES=1
A1_np8   host  sfb_intraC  alloc.host  RUNGS="0 2.0" POOL=37-44 RELS=same,diff REPS=3 PASSES=1
A1_np12  host  sfb_intraC  alloc.host  RUNGS="0 2.0" POOL=37-48 RELS=same,diff REPS=3 PASSES=1
A1_np16  host  sfb_intraC  alloc.host  RUNGS="0 2.0" POOL=37-52 RELS=same,diff REPS=3 PASSES=1
A2_y1    host  sfb_intraC  alloc.host  RUNGS="0 2.5" CHAY=1  RELS=diff REPS=3 PASSES=1
A2_y8    host  sfb_intraC  alloc.host  RUNGS="0 2.5" CHAY=8  RELS=diff REPS=3 PASSES=1
A2_y16   host  sfb_intraC  alloc.host  RUNGS="0 2.5" CHAY=16 RELS=diff REPS=3 PASSES=1
A2_y31   host  sfb_intraC  alloc.host  RUNGS="0 2.5" CHAY=31 RELS=diff REPS=3 PASSES=1
A3_np4   host  sfb_intraC  alloc.host  RUNGS="0 unpaced" POOL=37-40 RELS=same,diff REPS=3 PASSES=1,2,3,4
EOF

read -r -d '' TABLE_C <<'EOF'
C4_req   dev   sfb_interCD_nc  alloc.host  RUNGS="0 2.5" INGRESS=req RELS=same,diff REPS=1 PASSES=1
C1       dev   sfb_interCD_nc  alloc.host  RUNGS="0 2 2.5" RELS=same,diff REPS=1 PASSES=1,2,3,4,5,14,29,30,32,33,34,20,22,27
C2       dev   sfb_interCD_c   alloc.host  RUNGS="0 2 2.5" RELS=same,diff REPS=1 PASSES=1,2,3,4,5,14,29,30,32,33,34,20,22,27
C3_np4   dev   sfb_interCD_nc  alloc.host  RUNGS="0 unpaced" POOL=0-3 RELS=same,diff REPS=1 PASSES=1,5,14
EOF

# B5 CARRIES C5.  ds §6.1 makes C5 "the B5 run with the Q-D passes appended"
# rather than a run of its own, because the core control has to be measured in
# the SAME cells as everything else on that line -- a separate run could land
# on a different CHA X (ds §10 item 12) and then "the core does not pay it"
# would be a comparison between two slices.
read -r -d '' TABLE_B <<'EOF'
B5_C5    host  sfb_interC  alloc.host              RUNGS="0 1 2.5" RELS=same,diff REPS=3 PASSES=1,2,3,4,26,23,17,14,29,30,32,33,34
B1       host  sfb_intraC  alloc.host              RUNGS="0 1 2.5" RELS=same,diff REPS=3 PASSES=1,2,3,4,26,23,17,6,7,11,9
B2_np4   host  sfb_intraC  alloc.host              RUNGS="0 unpaced" POOL=37-40 RELS=same,diff REPS=3 PASSES=1,2,3,4,26,23,17,6,7,11,9
B3       host  sfb_intraC  fwd.host                RUNGS="0 5 20" RELS=same,diff REPS=3 PASSES=1,2,3,4,26,23,17,6,11,9,19
B4       host  sfb_intraC  alloc.dev:cleanevict    RUNGS="0 50 150" RELS=same,diff REPS=3 PASSES=1,2,3,4,5,26,23,17,11
EOF
# TIER=1's shorter lists, by ID.  Same lines, fewer passes: ds §5's priority
# order says which go first when rig time is short, and cutting is done from
# the BACK of that order, never by dropping a line.
tier1_passes() {
  case "$1" in
    B5_C5)  echo "1,2,3,4,26,23,17,14,29,30,32,33,34" ;;   # already tier one
    B1)     echo "1,2,3,4,26,23,17,6,7,11,9" ;;
    B2_np4) echo "1,2,3,4,26,23,17,6,7,11,9" ;;
    B3)     echo "1,2,3,4,26,23,17,6,11,9" ;;
    B4)     echo "1,2,3,4,5,26,23,17,11" ;;
    *)      echo "" ;;
  esac
}

TABLE=""
case "$BLOCK" in
  A)   TABLE="$TABLE_A" ;;
  B)   TABLE="$TABLE_B" ;;
  C)   TABLE="$TABLE_C" ;;
  ABC) TABLE="$TABLE_A
$TABLE_C
$TABLE_B" ;;
esac
NLINE=$(printf '%s\n' "$TABLE" | grep -cve '^\s*$' -e '^#')

if [ -n "$DRYRUN" ]; then
  echo "=== DRY RUN: block $BLOCK, $NLINE lines, would go to $BASE ==="
  printf '%s\n' "$TABLE" | while read -r ID RUNNER ROW LINE KNOBS; do
    [ -z "${ID:-}" ] && continue
    case "$ID" in \#*) continue ;; esac
    echo "  [$ID] $ROW $LINE via run_sfb_${RUNNER}.sh  $KNOBS"
  done
  exit 0
fi

# ---- exclusivity (lifted from run_sfb_v2.sh; see its comments) ------------
# THE LOCKS ARE TAKEN HERE AND HELD FOR THE WHOLE CAMPAIGN.  The children see
# SFB_CAMPAIGN_DRIVER and skip their own copy of this block; the two file
# descriptors stay open across every child, so a second campaign script exits
# at once and the kernel releases both even on SIGKILL.
LOCK=log/ldir_sf_busy/.script.lock
RIGLOCK=log/gdir_bw_lat/.rig.lock
# THE NAMES ARE TRUNCATED TO 15 CHARACTERS ON PURPOSE.  `ps -eo comm=` prints
# the kernel's comm field, TASK_COMM_LEN-1 = 15 bytes, so a running
# `home_interf_probe` shows up as `home_interf_pro` and an anchored full name
# matches NOTHING.  Keep every entry <= 15 chars.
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

# ---- hygiene (ds §9) ------------------------------------------------------
# The probe brackets 0x1a4 itself; this only RECORDS the as-found state so the
# collector can prove it was restored.  A leaked 0x2f is INVISIBLE to the next
# probe (it records what it finds as "the original" and restores that), so the
# before/after pair below is the only place it can be caught.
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
  echo "REFUSED: --walk-map $MAP is not readable (the MEASURED PA->CHA map)."
  exit 1
fi
echo "[map] $MAP"
for f in "$M2_LOG" "$M3_DIR"; do
  if [ ! -e "$f" ]; then
    echo "REFUSED: $f does not exist (M2_LOG= / M3_DIR= to re-point)."
    exit 1
  fi
done
echo "[m2] $M2_LOG"; echo "[m3] $M3_DIR"
# 0x0146 = ds §9's 0x006 plus the two parity/SERR bits this box already had;
# a bare 0x006 would clear them, which is a change nobody asked for.
sudo -n setpci -s "$BDF" COMMAND=0x0146
echo "[bar] $BDF COMMAND=$(setpci -s "$BDF" COMMAND)"

mkdir -p "$BASE"
echo "=== v2.3 queue census, block $BLOCK: $NLINE lines -> $BASE ==="
RC=0
N=0
while read -r ID RUNNER ROW LINE KNOBS; do
  [ -z "${ID:-}" ] && continue
  case "$ID" in \#*) continue ;; esac
  N=$((N+1))
  # ONE CLEAR WINDOW PER LINE, not one per campaign: the box is shared and the
  # tenant that matters is the one that starts at hour two.
  if [ "$N" != 1 ]; then
    wait_for_rig || { RC=1; break; }
  fi
  if [ "$RUNNER" = dev ]; then R=$DEV_RUNNER; else R=$HOST_RUNNER; fi
  # TIER=1 rewrites only the PASSES= word of the knobs, and only for a line
  # that has a shorter tier-one list.  Every other knob is untouched, so a
  # tier-one run is the same cells with fewer passes -- never a different line.
  if [ -n "$TIER" ] && [ "$TIER" = 1 ]; then
    T1=$(tier1_passes "$ID")
    if [ -n "$T1" ]; then
      KNOBS=$(printf '%s' "$KNOBS" | sed -E "s/PASSES=[^ ]*/PASSES=$T1/")
    fi
  fi
  echo
  echo "########## [$N/$NLINE] $ID  $ROW  $LINE  ($(basename "$R")) ##########"
  echo "########## knobs: $KNOBS"
  # The per-line directory carries the census ID, so the eight sfb_intraC ×
  # alloc.host runs of block A do not collide on one name.  The children build
  # their own leaf under it from the resolved (press_sf, owner, release) tuple.
  # THE KNOBS ARE eval'd INTO AN ARRAY, not word-split.  Several of them carry
  # a value with a space in it -- RUNGS="0 2.0" is a ladder, not two knobs --
  # and a bare `$KNOBS` leaves the quotes in the word, so `env` is handed a
  # variable literally named `RUNGS="0` and dies with "No such file or
  # directory".  eval re-parses the quoting exactly as the shell would have.
  # It is safe here for one reason worth stating: $KNOBS comes from a here-doc
  # literal a few lines up in THIS file and from nowhere else -- no argv, no
  # environment, no file.  If that ever stops being true, this must stop being
  # an eval.
  eval "KNOB_ARR=($KNOBS)"
  env SFB_CAMPAIGN_DRIVER=run_sfb_census.sh SUDO_ENV_OK=1 \
      BASE="$BASE/$ID" ROWS="$ROW" SFB_LINES="$LINE" \
      MAP="$MAP" BDF="$BDF" M2_LOG="$M2_LOG" M3_DIR="$M3_DIR" \
      "${KNOB_ARR[@]}" \
      bash "$R" </dev/null
  RC=$?
  if [ "$RC" != "0" ]; then
    echo "STOP: [$N/$NLINE] $ID exited $RC.  The gates must be clean before the"
    echo "      next line -- fix the cause, do not run on.  To resume, run the"
    echo "      remaining lines by hand into the SAME campaign directory:"
    echo "        BASE=$BASE/<ID> ROWS=<row> SFB_LINES=<line> <knobs> $R"
    break
  fi
done <<EOF
$TABLE
EOF

echo
echo "[msr] 0x1a4 after: $(sudo -n rdmsr -a 0x1a4 | sort -u | tr '\n' ' ') (as-found: $AS_FOUND)"
echo "[bmc] $(sudo -n ipmitool sel list 2>/dev/null | tail -2 | tr '\n' ';')"
echo "=== DONE: block $BLOCK, $N of $NLINE lines -> $BASE ==="
echo
echo "Next (RUNBOOK §8c):"
echo "  1. archive:  rsync -a --info=progress2 $BASE/ /path/to/archive/ldir_sf_busy/$(basename "$BASE")/"
echo "               diff -r $BASE /path/to/archive/ldir_sf_busy/$(basename "$BASE") && echo VERIFIED"
echo "  2. extract:  python3 doc/writing/plots/mod_sf/bwlat/extract_sfb_passes.py $BASE"
echo "  3. read the readings against ds §6.2's U / D table, one row at a time."
exit $RC
