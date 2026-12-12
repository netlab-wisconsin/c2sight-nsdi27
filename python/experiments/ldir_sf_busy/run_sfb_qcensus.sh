#!/bin/bash
# ldir_sf_busy v2.5: THE QUEUE CENSUS -- six queues plus the TOR, counted whole,
# at two points on every line of the preview figure.
#
# Execution sheet (this file IS its section 5):
#   doc/specs/2026-08-26-sfb-queue-census-plan.zh.md
# Methodology authority:
#   doc/specs/2026-08-21-ldir-sf-busy-ds.zh.md         (v2: the roles, the gates)
#   doc/specs/2026-08-25-ldir-sf-busy-update-ds.zh.md  (v2.3: section 5's passes)
# Results owner:
#   doc/opened_issues/ldir_sf_busy/README.md, section "v2.5 queue census"
#
# WHAT IT IS FOR.  Twelve of the thirteen lines on sfb_preview.png have never
# had IRQ / IPQ / ISMQ / PRQ / RRQ / WBQ counted together, and six of them have
# never run a pass above 4 at all.  This measures, for every line, at rung 0 and
# at that line's own worst point, each queue's inserts, occupancy, rejects,
# retries and evictions -- so that a future "queue X is not the problem" rests
# on a reading rather than on the queue never having been looked at.
#
# TWO POINTS PER LINE, NOT A LADDER.  The middle of a curve costs rig time and
# answers nothing the ends do not.  Rung 0 is the line with the pressure off;
# the top point is where that line's p50 is highest.  Both are written down per
# line in the plan's section 5.1 and repeated in the tables below -- they are
# NOT recomputed here, because "the worst point" has to be the same point every
# time the census is re-run.
#
# THE PASS NUMBERS ARE THE PLAN'S PLUS THREE.  That sheet was written for
# 40..84; the attribution ds took 39..42 first, so every Q pass moved by
# exactly +3 -- 43..87, with the plan's unused 47 landing on 50.  Pass 14 is
# the RRQ TOR group and is reused rather than duplicated.
#
# TIER 1 AND TIER 2.  Tier 1 is the totals: each queue's occupancy, its insert
# twin, and both reject sets' ANY.  ANY is 0xFF -- the OR of all eight reason
# bits -- so a queue whose ANY reads zero has every bit zero and needs no tier
# 2 at all.  That is why tier 2 is driven by the tier-1 reading (TIER2= below)
# rather than run blind: skipping a zero queue loses nothing, and running every
# queue would add over an hour per line.
#
# ---- USAGE ---------------------------------------------------------------
#
#   sudo -v && python/experiments/ldir_sf_busy/run_sfb_qcensus.sh --block QA
#   sudo -v && ... --block QB      # the device-probe lines
#   sudo -v && ... --block QC      # the device-pressure lines (three flat ones)
#   sudo -v && ... --block ALL
#   DRYRUN=1 ... --block ALL       # print the table, run nothing, cost nothing
#
#   TIER2="Q1:1,43,55,56,57,58 Q3:1,49,67,68,69,70" ... --block QA
#                                  # the follow-up: only those IDs, only those
#                                  # passes, into <BASE>_t2
#
# `sudo -v` refreshes the credential; every command needing root runs `sudo -n`
# inside.  DO NOT put sudo in front of this script while also setting variables
# -- sudo resets the environment and they are dropped silently.
#
# ---- THE KNOBS -----------------------------------------------------------
#   BASE=                 a campaign directory of your own
#   PROBE=                a frozen binary (freeze it, record the md5)
#   TIER2="ID:passes ..."  the tier-2 follow-up, see above
#   MAP= BDF= M2_LOG= M3_DIR=   the run's inputs and evidence pointers
#   CLEAR_S= WAIT_MAX_S=  the exclusivity window
#   DRYRUN=1              print the table and the child command lines, run
#                         nothing.  The right way to check a table edit.
#
# ---- DANGEROUS ACTIONS ---------------------------------------------------
#   - 17 passes per cell means 17 whole-box CHA PMON reprogrammings per cell;
#     plat_cha_program() rewrites every box on BOTH sockets, so this script
#     holds the rig lock for its whole life and waits out a clear window
#     before every line.
#   - Blocks QB and QC drive the device: the BAR is armed per line.
#   - 0x1a4 is recorded as-found and restored by the probe's own atexit.
#   - --clst is NOT used: it would make every TGEN_MODE_PRESSURE launch fail
#     SILENTLY with zero device ops (project_clst_pressure_interlock).
#   - raw/pmon_passes.csv runs to ~100 MB per line here (68 CHA rows x 4 slots
#     x 17 passes x 200+ cells).  Check df before a block, not after.
set -u
cd "$(dirname "$0")/../../.."

BLOCK=""
while [ $# -gt 0 ]; do
  case "$1" in
    --block) BLOCK="${2:-}"; shift 2 ;;
    --block=*) BLOCK="${1#*=}"; shift ;;
    -h|--help) sed -n '2,66p' "$0"; exit 0 ;;
    *) echo "REFUSED: unknown argument '$1' (--block QA|QB|QC|ALL)"; exit 1 ;;
  esac
done
case "$BLOCK" in
  QA|QB|QC|ALL) ;;
  *) echo "REFUSED: --block QA|QB|QC|ALL is required"; exit 1 ;;
esac

HOST_RUNNER=python/experiments/ldir_sf_busy/run_sfb_host.sh
DEV_RUNNER=python/experiments/ldir_sf_busy/run_sfb_dev.sh
MAP="${MAP:-log/cha_hash_verify/full64_20260822_032209/addr_map.txt}"
BDF="${BDF:-0000:bd:00.1}"
M2_LOG="${M2_LOG:-log/smoke/tgen_walk_shadow_20260823_091452.txt}"
M3_DIR="${M3_DIR:-log/device_cha_set_walker/20260823_092110_m3}"
TS="$(date +%Y%m%d_%H%M)"
BASE="${BASE:-log/ldir_sf_busy/qcensus_${TS}}"
DRYRUN="${DRYRUN:-}"
TIER2="${TIER2:-}"

# ---- the plan's section 5.1 TABLE -----------------------------------------
# Columns:  ID | runner | ROW | SFB_LINE | knobs (VAR=val, space separated)
#
# THE TOP POINT PER LINE IS WRITTEN DOWN, NOT DERIVED.  Each RUNGS= second
# value is that line's highest-p50 rung as measured in
# doc/writing/plots/mod_sf/bwlat/data/summary_sfb.csv on 2026-08-26, and it
# is frozen here so a re-run of the census lands on the same cell.  The unit
# follows the line: host pressure is GiB/s, device pressure is Mop/s, and
# `unpaced` means "no pacing" in either.  Three of these lines are FLAT, and
# their top point is simply the top of the ladder -- that is the only choice
# with no judgement in it.
#
# PASS ORDER IS LOAD-BEARING.  1 and 4 come first in every list: they are the
# tenant canary and the U9 reproduction, and a line whose canary already
# disagrees with the 08-23/08-24 campaign has nothing to say about the new
# counters.  The Q passes follow, then 13 / 9 / 10, which already existed.
T1=1,4,43,44,45,46,47,48,49,14,51,52,53,54,13,9,10

read -r -d '' TABLE_QA <<EOF
Q1  host sfb_intraC    fwd.host              RUNGS="0 20"      RELS=same,diff REPS=3 PASSES=$T1
Q2  host sfb_intraC    alloc.host            RUNGS="0 2.5"     RELS=same,diff REPS=3 PASSES=$T1
Q3  host sfb_interC    fwd.host              RUNGS="0 10"      RELS=same,diff REPS=3 PASSES=$T1
Q4  host sfb_interC    alloc.host            RUNGS="0 2.5"     RELS=same,diff REPS=3 PASSES=$T1
EOF

read -r -d '' TABLE_QB <<EOF
Q5  dev  sfb_interCD_c alloc.host            RUNGS="0 2.5"     RELS=same,diff REPS=3 PASSES=$T1
Q6  dev  sfb_interD_c  alloc.dev:cleanevict  RUNGS="0 unpaced" RELS=same,diff REPS=3 PASSES=$T1
Q7  dev  sfb_interD_c  fwd.host              RUNGS="0 20"      RELS=same,diff REPS=3 PASSES=$T1
Q8  dev  sfb_interD_c  alloc.host            RUNGS="0 2.5"     RELS=same,diff REPS=3 PASSES=$T1
Q9  dev  sfb_interCD_c fwd.host              RUNGS="0 60"      RELS=same,diff REPS=3 PASSES=$T1
EOF

read -r -d '' TABLE_QC <<EOF
Q10 host sfb_intraC    alloc.dev:cleanevict  RUNGS="0 unpaced" RELS=same,diff REPS=3 PASSES=$T1
Q11 host sfb_interC    fwd.dev               RUNGS="0 unpaced" RELS=same,diff REPS=3 PASSES=$T1
Q12 host sfb_interC    alloc.dev:cleanevict  RUNGS="0 unpaced" RELS=same,diff REPS=3 PASSES=$T1
EOF

TABLE=""
case "$BLOCK" in
  QA)  TABLE="$TABLE_QA" ;;
  QB)  TABLE="$TABLE_QB" ;;
  QC)  TABLE="$TABLE_QC" ;;
  ALL) TABLE="$TABLE_QA
$TABLE_QB
$TABLE_QC" ;;
esac

# TIER2="ID:passes ID:passes ..." -- the follow-up run.  It keeps every knob of
# the named line except PASSES, so a tier-2 run is the same cells with different
# counters and never a different line, and it lands in its own directory so it
# cannot overwrite the tier-1 reading that chose it.  An ID may appear more
# than once (one entry per non-zero queue); each gets its own leaf, named after
# the first Q pass in its list.
if [ -n "$TIER2" ]; then
  SEL=""
  for ent in $TIER2; do
    id="${ent%%:*}"; ps="${ent#*:}"
    if [ "$id" = "$ent" ] || [ -z "$ps" ]; then
      echo "REFUSED: TIER2 entry '$ent' is not ID:passes"; exit 1
    fi
    row=$(printf '%s\n' "$TABLE" | awk -v want="$id" '$1==want')
    if [ -z "$row" ]; then
      echo "REFUSED: TIER2 names '$id', which is not in block $BLOCK"; exit 1
    fi
    sfx=$(printf '%s' "$ps" | tr ',' '\n' | awk '$1>=43 && $1<=87 {print; exit}')
    SEL="$SEL
$(printf '%s' "$row" | sed -E "s/PASSES=[^ ]*/PASSES=$ps/; s/^([^ ]+)/\1_t2q${sfx:-x}/")"
  done
  TABLE="$SEL"
  BASE="${BASE}_t2"
fi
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
echo "=== v2.5 QUEUE CENSUS, block $BLOCK: $NLINE lines -> $BASE ==="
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
  env SFB_CAMPAIGN_DRIVER=run_sfb_qcensus.sh SUDO_ENV_OK=1 \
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
