#!/bin/bash
# ldir_sf_busy v2.5, THE ATTRIBUTION PATCH: whose transaction is each of Q-D's
# per-op counters actually counting, and what does the holder answer with.
#
# Design doc (the methodology authority, written before any number):
#   doc/specs/2026-08-26-ldir-sf-busy-attribution-ds.zh.md   (v2.5 -- §4 IS this file)
# Parent docs:
#   doc/specs/2026-08-21-ldir-sf-busy-ds.zh.md          (v2: the roles, the gates)
#   doc/specs/2026-08-25-ldir-sf-busy-update-ds.zh.md   (v2.3: the queue census)
#   doc/specs/2026-08-26-ldir-sf-busy-egress-ds.zh.md   (v2.4: block D)
# Results owner:
#   doc/opened_issues/ldir_sf_busy/device_3us.md, section "E1-E5"
#
# WHY IT EXISTS.  Every op on `sfb_interCD_* x alloc.host x same` is TWO
# transactions at CHA X: the holder writes the ring line once per lap (a LOCAL
# request, through the IRQ) and then the requester reads it (a REMOTE request,
# through the RRQ).  v2.4's pass 36 read `SNOOPS_SENT.LOCAL` ~ 1 and
# `SNOOP_RESP_LOCAL.RSPI|RSPS` ~ 1 as "home snooped the holder for the device's
# read".  The guide (Table 2-121) defines `SNOOPS_SENT.LOCAL` as the snoops sent
# FOR A LOCAL REQUEST -- which is the holder's RFO, not the device's read.  Both
# readings are ~1/op either way, so no run to date can tell them apart.
#
# THE `nc` ROW DECIDES IT.  A device `RdCur` leaves no coherent copy behind, so
# the holder's next RFO has nothing to invalidate.  If the two counts are the
# holder's RFO they must COLLAPSE on `sfb_interCD_nc`; if they are the device's
# read they must stay at ~1.  Pass 36 has never been run on `nc`.
#
#   E1  attribution: `nc` against `c` against a core control, passes 39-42 --
#       RspFwd / RspCnflct / RspI / RspS split out one bit each, the OSB
#       broadcast counted from the sending side, and the HitMe rule witnessed.
#   E2  ISMQ: does the re-entry queue bounce under alloc.host and not under the
#       two storms the device does not pay for.  Pass 9 has never run on a
#       device line.
#
# E3 (`RdOwn`), E4 (`--probe-op ifetch`) and E5 (the iMC write queue) are in the
# ds but NOT in this file: ds §11 item 6 defers their execution sheet until E1
# has decided whether H-attr stands, because E1 can change how they are read.
#
# ---- USAGE ---------------------------------------------------------------
#
#   sudo -v && python/experiments/ldir_sf_busy/run_sfb_attr.sh E1
#   sudo -v && python/experiments/ldir_sf_busy/run_sfb_attr.sh E2
#
# `sudo -v` refreshes the credential; every command that needs root runs as
# `sudo -n` inside.  DO NOT put sudo in front of the script while also setting
# variables -- sudo resets the environment and the variables are dropped
# silently.  To run the script itself as root:
#   sudo env SUDO_ENV_OK=1 ROOT=... ./run_sfb_attr.sh E1
#
# ROOT= puts several blocks in one campaign directory (ds §7).  A block that has
# already completed into a ROOT is REFUSED rather than overwritten.
#
# ---- THE KNOBS -----------------------------------------------------------
#   ROOT=<dir>     the campaign directory (default log/ldir_sf_busy/attr_<B>_<TS>)
#   PROBE=<path>   a frozen binary (ds §4: freeze it, record the md5)
#   REPS=<n>       overrides the block's rep count
#   RUNGS="..."    overrides the block's rung ladder
#   PASSES=a,b,c   overrides the block's pass list
#   CHAY=<id>      the control slice, passed through unchanged
#   CLEAR_S=<s>    the rig clear window (default 60)
#
# ---- DANGEROUS ACTIONS (ds §9) -------------------------------------------
#   - Both blocks have device lines: the BAR is armed here and again per line.
#   - The CHA PMON is a box-wide singleton: plat_cha_program() rewrites every
#     box on BOTH sockets, so this script takes the rig lock and requires the
#     box to stay clear for a whole window before it starts.
#   - 0x1a4 is RECORDED as-found and restored by the probe's own atexit /
#     SIGINT handler.  This script only prints it before and after.
#   - --clst is NOT used.  It starts the trace ring, and the device refuses
#     every TGEN_MODE_PRESSURE launch while that ring runs -- the cell then
#     completes SILENTLY with zero device ops
#     (project_clst_pressure_interlock).
#   - The device uses port 1 only; no HDM, no Device Bias, no target_hdm bit.
#   - Output goes to log/ only.
set -u
cd "$(dirname "$0")/../../.."

if [ "$(id -u)" = 0 ] && [ -z "${SUDO_ENV_OK:-}" ]; then
  echo "NOTE: this script is running as root.  If you set ROOT / REPS / RUNGS /"
  echo "      PASSES / PROBE in front of a plain \`sudo\`, THEY WERE DROPPED."
  echo "      Re-run as"
  echo "        sudo -v && VARS=... python/experiments/ldir_sf_busy/run_sfb_attr.sh <block>"
  echo "      or, to keep root, as"
  echo "        sudo env SUDO_ENV_OK=1 VARS=... python/.../run_sfb_attr.sh <block>"
  echo "      Continuing in 10 s -- Ctrl-C now if that is not what you meant."
  sleep 10
fi

HOST_RUNNER=python/experiments/ldir_sf_busy/run_sfb_host.sh
DEV_RUNNER=python/experiments/ldir_sf_busy/run_sfb_dev.sh
TS=$(date +%Y%m%d_%H%M)
BLOCK="${1:-}"

BDF="${BDF:-0000:bd:00.1}"
M2_LOG="${M2_LOG:-log/smoke/tgen_walk_shadow_20260823_091452.txt}"
M3_DIR="${M3_DIR:-log/device_cha_set_walker/20260823_092110_m3}"
MAP="${MAP:-log/cha_hash_verify/full64_20260822_032209/addr_map.txt}"

# ---- the §4 tables -------------------------------------------------------
# Each row is:  TAG  ROW  LINE  REPS  POOL
# TAG names the sub-directory; POOL `-` means the row's own default pool.
# RELS / RUNGS / PASSES are per BLOCK, because within a block they are what
# makes the cells comparable.
case "$BLOCK" in

  # E1 -- ATTRIBUTION.  Three lines, one storm, `same` only, rungs 0 and 2.5.
  #
  # `nc` FIRST AND `c` SECOND IS THE WHOLE DESIGN.  The pair differs in one
  # thing: RdCur leaves no coherent copy, RdCode does.  So on `nc` the holder's
  # next RFO has nothing to invalidate, and every counter that belongs to THAT
  # transaction must collapse while every counter that belongs to the device's
  # read must not.  A difference between the two rows is the measurement; a
  # value on either row alone is not (ds §10 item 1: on this part a zero is
  # never proof that something did not happen).
  #
  # THE CORE LINE IS THE THIRD CONTROL, and it is the only one of the three
  # whose read IS forwarded, so it is where the response set must close to 1.0
  # (gate G-ATTR) and where HitMe must HIT (gate G-HM).  Three reps on it
  # because it is cheap; one on the device rows, as in v2.3 C2 and v2.4 D1.
  #
  # ONLY RUNG 0's PER-OP COLUMNS ARE READABLE (ds §10 item 2): at rung 2.5 the
  # pool's 42 M SF evictions/s swamp the device's ~0.7 M/s denominator.  Rung
  # 2.5 is run for slot 0's residency and for the closure trend, nothing else.
  E1) RELS=same; RUNGS="${RUNGS:-0 2.5}"
      PASSES="${PASSES:-1,14,15,36,39,40,41,42,33}"
      TABLE="E1_nc   sfb_interCD_nc alloc.host ${REPS:-1} -
E1_c    sfb_interCD_c  alloc.host ${REPS:-1} -
E1_core sfb_interC     alloc.host 3 -"
      ;;

  # E2 -- THE RE-ENTRY QUEUE.  Same row, three storms, `same` only.
  #
  # The surviving form of the priority hypothesis is a RETRY one: the IRQ's
  # ~12 retries per insert starve an entry that has to re-enter the pipeline,
  # and the queue that carries re-entry is the ISMQ.  Pass 9 counts its
  # rejects and retries and has never run on a device line.
  #
  # THE TWO CONTROL STORMS ARE THE SIGNATURE.  `alloc.xsock` and `fwd.host` are
  # both storms the device does NOT pay for, so if the ISMQ bounces under all
  # three the reading is about the storm and not about the device's cost.  The
  # rung-0 cells of the three lines are the SAME cell and must agree (G-ISMQ).
  #
  # ISMQ HAS NO INSERT OR OCCUPANCY EVENT on this part (Table 2-110 has no ISMQ
  # bit), so this block can say how often something bounced and never how long
  # anything waited.  Three zeroes would NOT refute the hypothesis -- they would
  # say the event cannot see it (ds §10 item 3).
  E2) RELS=same; RUNGS="${RUNGS:-0 2.5}"
      PASSES="${PASSES:-1,9,14}"
      TABLE="E2_alloc_host  sfb_interCD_c alloc.host  ${REPS:-3} -
E2_alloc_xsock sfb_interCD_c alloc.xsock ${REPS:-3} -
E2_fwd_host    sfb_interCD_c fwd.host    ${REPS:-3} -"
      ;;

  # F1 -- TAKE THE VICTIM AWAY (ablation ds section 2.1).  The same 16 cores,
  # the same arena, the same GiB/s, with each line CLFLUSHed after it is read
  # so the set never fills and no capacity victim is ever taken.  If the +3 us
  # goes with it, the victim is a necessary condition; if it survives, the
  # first of section 6.7's three conditions has to be rewritten.
  #
  # THE CONTROL RUNS IN THE SAME BLOCK, and that is not tidiness: the cell is
  # BIMODAL within one run (device_3us.md section 6.15), so a Delta compared
  # against another day's number is not a comparison.  Same frozen binary,
  # same hour, same pass list.
  #
  # PASS 5 AND 43 ARE WHY THIS BLOCK CAN CONCLUDE ANYTHING.  F1 may take away
  # two things at once -- the victim, and the IRQ reject storm the victim may
  # be causing -- and nobody has measured whether those are the same thing.
  # 5 and 43 keep `rej1/ins` in the record so the reading can say which.
  F1) RELS=same,diff; RUNGS="${RUNGS:-0 2.5}"
      PASSES="${PASSES:-1,5,14,43,54}"
      TABLE="F1_flush   sfb_interCD_c alloc.host ${REPS:-3} -
F1_victim  sfb_interCD_c alloc.host ${REPS:-3} -"
      ;;

  # F2 -- TAKE THE HOLDER AWAY (ablation ds section 2.2).  No holder pool at
  # all: the ring is never written, so every device read is served from memory
  # (directory read + data read) instead of by snooping an M holder.  If the
  # +3 us goes with it, the snoop leg is a necessary condition; if it
  # survives, a device request that only ever touches memory is still held,
  # H-snoop is out and H-WB (i) comes back.
  #
  # THE BASE MOVES, so only Deltas and the RRQ residency are readable here --
  # a holder-less op has no snoop leg to begin with (ds section 9 item 4).
  # Pass 36 / 4 / 33 are the witness that it really is a plain memory read:
  # one iMC read per RRQ insert, no snoops sent, no SF hits (gate G-F2).
  F2) RELS=same,diff; RUNGS="${RUNGS:-0 2.5}"
      PASSES="${PASSES:-1,14,36,4,33}"
      TABLE="F2_noholder  sfb_interCD_c alloc.host ${REPS:-3} -
F2_holder    sfb_interCD_c alloc.host ${REPS:-3} -"
      ;;

  # F3 -- CHANGE THE OPCODE (ablation ds section 2.3; it IS attribution ds's
  # E3).  Same requester, same door, same storm, a third opcode: port 1 asks
  # for RdOwn, the DCOH installs the line in E, and home sees InvOwn (0x504,
  # uncore guide Table 3-4 p348) instead of RdCode.  If the +3 us survives,
  # the opcode is not the variable and "the requester is the device" is the
  # whole of section 6.7's condition 3; if it collapses, the RdCur/RdCode
  # service path is, and a host core issuing RdCode (E4) is the next cut.
  #
  # THIS ROW IS THE ONE MOST LIKELY NOT TO RUN.  The holder must now invalidate
  # an E copy across the CXL link on every lap.  If G2 trips, the ds says
  # record "not executable" and do NOT add holder cores -- more holders would
  # change which L2s hold the ring and the row would stop being comparable.
  F3) RELS=same,diff; RUNGS="${RUNGS:-0 2.5}"
      PASSES="${PASSES:-1,14,29,30,31,36,39}"
      TABLE="F3_rdown   sfb_interCD_o alloc.host ${REPS:-3} -
F3_rdcode  sfb_interCD_c alloc.host ${REPS:-3} -"
      ;;

  *) echo "usage: $0 E1|E2|F1|F2|F3"
     echo
     echo "  E1  attribution: is the ~1/op snoop pair the holder's RFO or the"
     echo "      device's read?  nc vs c vs a core control, passes 39-42."
     echo "  E2  the ISMQ re-entry queue under three storms, two of which the"
     echo "      device does not pay for."
     echo "  F1  take the VICTIM away (--press-release flush) against a"
     echo "      same-session victim control (ablation ds section 2.1)."
     echo "  F2  take the HOLDER away (--holder-cpus none): every device read"
     echo "      served from memory, against a same-session holder control."
     echo "  F3  change the OPCODE (sfb_interCD_o, RdOwn -> InvOwn at home)"
     echo "      against the same-session RdCode line."
     echo
     echo "E3 (RdOwn), E4 (ifetch) and E5 (the iMC write queue) are in the ds"
     echo "but not in this script: ds section 11 item 6 defers their execution"
     echo "sheet until E1 has decided whether H-attr stands."
     exit 2 ;;
esac

CHAX="${CHAX:-}"; CHAY="${CHAY:-}"
ROOT="${ROOT:-log/ldir_sf_busy/attr_${BLOCK}_${TS}}"
NLINE=$(printf '%s\n' "$TABLE" | grep -cv '^[[:space:]]*$')

# ---- exclusivity gate (ds §9; project_shared_hw_exclusivity) --------------
# Three rules, all learned the hard way:
#   - match `ps -eo comm=` against probe BINARY names, TRUNCATED TO 15 BYTES
#     (comm is TASK_COMM_LEN-1 = 15, so `home_interf_probe` prints as
#     `home_interf_pro` and a full-name pattern matches NOTHING);
#   - hold an flock for the script's whole life, so a second copy exits at once
#     and the kernel releases it even on SIGKILL;
#   - require the rig to be CLEAR FOR A WHOLE WINDOW, because the other
#     session's campaign is a loop and is idle between invocations.
# NOT IN /tmp: this host runs fs.protected_regular=2, so a /tmp lock made by an
# unprivileged run makes every later sudo run die on the open.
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

# ---- hygiene (ds §9) -----------------------------------------------------
# The probe brackets 0x1a4 itself (disable, then restore on atexit and on
# SIGINT/SIGTERM) and pins the uncore and every participating core's clock.
# This script only RECORDS the as-found state so it can be shown restored.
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
  echo "REFUSED: --walk-map $MAP is not readable.  It is the MEASURED PA->CHA"
  echo "         map and must carry a fitted high table; without it --cha-x"
  echo "         cannot place the probe's line on a named slice at all."
  exit 1
fi
echo "[map] $MAP"
for f in "$M2_LOG" "$M3_DIR"; do
  if [ ! -e "$f" ]; then
    echo "REFUSED: $f does not exist.  It is the M2 log / M3 run dir this"
    echo "         campaign records as its evidence (M2_LOG= / M3_DIR= to re-point)."
    exit 1
  fi
done
echo "[m2] $M2_LOG"; echo "[m3] $M3_DIR"
# The BAR.  Every MMIO read returns all-ones until COMMAND has Memory-Space +
# Bus-Master set, and a reboot or re-flash clears them.  0x0146 is the ds's
# 0x006 plus the two parity/SERR bits this box already had -- a bare 0x006
# would clear them, which is a change to the machine nobody asked for.
sudo -n setpci -s "$BDF" COMMAND=0x0146
echo "[bar] $BDF COMMAND=$(setpci -s "$BDF" COMMAND)"

mkdir -p "$ROOT"
echo
echo "=== v2.5 ATTRIBUTION, block $BLOCK: $NLINE line(s) -> $ROOT ==="
echo "    rels=$RELS  rungs=\"$RUNGS\"  passes=$PASSES" \
     "${CHAX:+cha_x=$CHAX} ${CHAY:+cha_y=$CHAY}"

RC=0
N=0
while read -r TAG ROW LINE NREP POOL; do
  [ -z "${TAG:-}" ] && continue
  case "$TAG" in \#*) continue ;; esac
  N=$((N+1))
  # ONE CLEAR WINDOW PER LINE, not one per campaign: the tenant that matters is
  # the one that starts at minute twenty.  The child's own gate is skipped (it
  # would deadlock on its parent's lock), so this is where the check happens.
  [ "$N" != 1 ] && { wait_for_rig || { RC=1; break; } }
  case "$ROW" in
    sfb_interD_*|sfb_interCD_*) RUNNER=$DEV_RUNNER ;;   # the probe IS the device
    *)                          RUNNER=$HOST_RUNNER ;;  # a host core is the probe
  esac
  [ "$POOL" = "-" ] && POOL=""
  # No v2.5 block moves the probe's line or swaps the core-PMU set, so both
  # per-row hooks the egress runner carries are absent here on purpose: CHAX
  # is whatever the caller passed (normally empty = the probe's own default)
  # and the core PMU stays on the row's G1 witness set.
  CHAX_R="$CHAX"
  VCORE_R=""
  # F1 is the only block whose two lines differ by --press-release, and the
  # table has no column for it.  The tag carries it, the way P3C's carries
  # --cha-x in run_sfb_egress.sh.  `victim` is passed explicitly rather than
  # left empty: this block's whole point is that the two lines differ in that
  # one word, and a control that took a default would not say so in its
  # manifest.
  RELEASE_R=""
  case "$BLOCK.$TAG" in
    F1.*_flush)  RELEASE_R=flush ;;
    F1.*_victim) RELEASE_R=victim ;;
  esac
  # F2's two lines differ by --holder-cpus, which run_sfb_dev.sh has no knob
  # for; EXTRA_FLAGS is appended verbatim to the probe command line.  The
  # control passes nothing and takes the row's own pool.
  EXTRA_R=""
  case "$BLOCK.$TAG" in
    F2.*_noholder) EXTRA_R="--holder-cpus none" ;;
  esac
  # RE-RUNNING A BLOCK INTO A ROOT THAT ALREADY HOLDS IT OVERWRITES IT.  The
  # child builds its --out-dir from BASE, the row and the line, so the same
  # block with a DIFFERENT pass list lands on exactly the same path and the
  # earlier run's result.csv and raw/ are replaced in place.  That is how a
  # follow-up meant to ADD a counter silently destroys the reading it was
  # following up on -- caught 2026-08-26 with 13 seconds to spare, in the clear
  # window, on the P3C canary data.  A re-run belongs in its own ROOT.
  for existing in "$ROOT/$TAG"/*/result.csv; do
    [ -e "$existing" ] || continue
    echo "REFUSED: $ROOT/$TAG already holds a completed run:"
    echo "           $existing"
    echo "         Re-running this block here would overwrite it in place."
    echo "         Give the re-run its own campaign directory:"
    echo "           ROOT=log/ldir_sf_busy/attr_${BLOCK}_\$(date +%Y%m%d_%H%M) $0 $BLOCK"
    RC=2
    break 2
  done
  echo
  echo "########## [$N/$NLINE] $TAG  $ROW  $LINE  reps=$NREP" \
       "pool=${POOL:-row default}  cha_x=${CHAX_R:-auto}" \
       "vcore=${VCORE_R:-row}  release=${RELEASE_R:-line default}" \
       "extra=${EXTRA_R:-none}" \
       "($(basename "$RUNNER")) ##########"
  # SFB_CAMPAIGN_DRIVER says "your parent holds both locks and has already
  # waited out a clear window".  It skips nothing else: the child still checks
  # the disk, the map and the evidence, reserves its 1 GiB walker window, arms
  # the BAR, runs check_sfb.py and syncs.
  env SFB_CAMPAIGN_DRIVER=run_sfb_attr.sh SUDO_ENV_OK=1 \
      BASE="$ROOT/$TAG" ROWS="$ROW" SFB_LINES="$LINE" \
      MAP="$MAP" BDF="$BDF" M2_LOG="$M2_LOG" M3_DIR="$M3_DIR" \
      RELS="$RELS" RUNGS="$RUNGS" PASSES="$PASSES" REPS="$NREP" \
      POOL="$POOL" CHAX="$CHAX_R" CHAY="$CHAY" VCORE="$VCORE_R" \
      RELEASE="$RELEASE_R" EXTRA_FLAGS="$EXTRA_R" \
      bash "$RUNNER" </dev/null
  RC=$?
  if [ "$RC" != "0" ]; then
    echo "STOP: [$N/$NLINE] $TAG exited $RC.  The gates must be clean before the"
    echo "      next line -- fix the cause, do not run on.  To resume:"
    echo "        BASE=$ROOT/$TAG ROWS=$ROW SFB_LINES=$LINE RELS=$RELS \\"
    echo "        RUNGS=\"$RUNGS\" PASSES=$PASSES REPS=$NREP POOL=$POOL \\"
    echo "        VCORE=$VCORE_R \\"
    echo "            $RUNNER"
    break
  fi
done <<EOF
$TABLE
EOF

echo
echo "[msr] 0x1a4 after: $(sudo -n rdmsr -a 0x1a4 | sort -u | tr '\n' ' ') (as-found: $AS_FOUND)"
echo "[bmc] $(sudo -n ipmitool sel list 2>/dev/null | tail -2 | tr '\n' ';')"
echo "=== DONE: block $BLOCK -> $ROOT  ($N of $NLINE lines, rc=$RC) ==="
