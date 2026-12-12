#!/bin/bash
# ldir_sf_busy v2.4, THE EGRESS PATCH: the two questions the v2.3 census left
# standing outside the CHA, and the counters that can see out there.
#
# Design doc (the methodology authority, written before any number):
#   doc/specs/2026-08-26-ldir-sf-busy-egress-ds.zh.md   (v2.4 -- §4 IS this file)
# Parent docs:
#   doc/specs/2026-08-21-ldir-sf-busy-ds.zh.md          (v2: the roles, the gates)
#   doc/specs/2026-08-25-ldir-sf-busy-update-ds.zh.md   (v2.3: the queue census)
# Results owner:
#   doc/opened_issues/ldir_sf_busy/README.md, section "v2.4 egress"
#
# WHAT THIS SCRIPT IS.  run_sfb_host.sh and run_sfb_dev.sh each run ONE line
# (one probe invocation).  This file is v2.4's §4 table and nothing else: which
# lines, at which rungs, with which passes, in which order.  Every placement
# still comes from the row, and every gate still comes from the probe.
#
# THE TWO QUESTIONS, and which block answers which:
#
#   Q-B (block P).  On `sfb_intraC x alloc.host x diff`, a bystander whose line
#   is not on the saturated slice still pays ~50 ns at the top rung.  The
#   census excluded everything inside CHA X and everything inside CHA Y, and
#   showed the cost tracks the NUMBER of same-socket pressure cores rather than
#   the bytes (U11).  What is left is one segment: from the probe core's own
#   mesh stop to CHA X's door.  P1 finds which tile the probe core sits on, P2
#   reads that tile's egress, P3 moves the LINE onto that same tile so the
#   request never crosses the mesh.
#
#   Q-D (block D).  On `sfb_interCD_c x alloc.host x same`, a device read is
#   held for microseconds inside home CHA X's RRQ TOR entry, after allocation,
#   while a CORE read on the same queue under the same storm pays tens of ns.
#   The census's one moving counter was CHA X's own horizontal egress -- and it
#   was never run on the core line, so there is no control.  D1 and D2 are that
#   control: the SAME nine passes, the same home, the same storm, four points.
#
# ---- USAGE ---------------------------------------------------------------
#
#   sudo -v && python/experiments/ldir_sf_busy/run_sfb_egress.sh P1
#   sudo -v && python/experiments/ldir_sf_busy/run_sfb_egress.sh P2
#   sudo -v && CHAX=<T_probe> CHAY=<other> \
#              python/experiments/ldir_sf_busy/run_sfb_egress.sh P3
#   sudo -v && python/experiments/ldir_sf_busy/run_sfb_egress.sh D
#
# `sudo -v` refreshes the credential; every command that needs root runs as
# `sudo -n` inside.  DO NOT put sudo in front of the script while also setting
# variables -- sudo resets the environment and the variables are dropped
# silently (that cost a 25-minute run on 2026-08-23).  To run the script itself
# as root:  sudo env SUDO_ENV_OK=1 CHAX=... ./run_sfb_egress.sh P3
#
# P1 -> P2 -> P3 IS AN ORDER, NOT A PREFERENCE.  P1's output is P3's input: a
# person reads the tile scan, checks gate G-T (exactly one non-holder tile
# whose AD inserts match the probe's request rate to within 15 %, second
# candidate under half of it), and passes that CHA id as CHAX=.  There is no
# way to automate that step honestly -- G-T is a judgement about whether the
# identification is unique, and a script that picked the argmax would return an
# answer even when the scan says nothing.
#
# ROOT= PUTS SEVERAL BLOCKS IN ONE CAMPAIGN DIRECTORY, which is what ds §7
# asks for (egress_P_<ts>/P{1,2,3}).  Without it each block makes its own.
#
# ---- THE KNOBS -----------------------------------------------------------
#   ROOT=<dir>     the campaign directory (default log/ldir_sf_busy/egress_<B>_<TS>)
#   CHAX=<id>      REQUIRED by P3: the CHA the probe's line is moved onto
#   CHAY=<id>      P3's control slice; must be neither T_probe nor a holder tile
#   REPS=<n>       overrides the block's rep count (P2/P3 3, P1 1, D1 1, D2 3)
#   RUNGS="..."    overrides the block's rung ladder
#   PASSES=a,b,c   overrides the block's pass list
#   CLEAR_S=<s>    the rig clear window (default 60)
#
# ---- DANGEROUS ACTIONS (ds §9) -------------------------------------------
#   - The BAR is armed here and again per line; block D drives the device.
#   - The CHA PMON is a box-wide singleton: plat_cha_program() rewrites every
#     box on BOTH sockets, so this script takes the rig lock and requires the
#     box to stay clear for a whole window before it starts.
#   - 0x1a4 is RECORDED as-found and restored by the probe's own atexit /
#     SIGINT handler.  This script only prints it before and after.
#   - --clst is NOT used anywhere in v2.4.  It starts the trace ring, and the
#     device refuses every TGEN_MODE_PRESSURE launch while that ring runs --
#     the cell then completes SILENTLY with zero device ops
#     (project_clst_pressure_interlock).
#   - Output goes to log/ only.
set -u
cd "$(dirname "$0")/../../.."

if [ "$(id -u)" = 0 ] && [ -z "${SUDO_ENV_OK:-}" ]; then
  echo "NOTE: this script is running as root.  If you set ROOT / CHAX / CHAY /"
  echo "      REPS in front of a plain \`sudo\`, THEY WERE DROPPED.  Re-run as"
  echo "        sudo -v && VARS=... python/experiments/ldir_sf_busy/run_sfb_egress.sh <block>"
  echo "      or, to keep root, as"
  echo "        sudo env SUDO_ENV_OK=1 VARS=... python/.../run_sfb_egress.sh <block>"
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

  # P1 -- FIND THE PROBE'S TILE.  ONE cell group, at rung 0, on the `diff`
  # relation.  At rung 0 the only requesters on S1 are the probe (one read per
  # p50, ~15 M/s) and the eleven holder threads, so the tile whose AD egress
  # inserts match the probe's rate and is NOT a holder tile is T_probe.
  #
  # PASS 37 IS WHY THIS BLOCK CAN CONCLUDE ANYTHING.  Nothing published maps a
  # core to one of a mesh stop's two CMS agents.  Pass 21 counts both (so it
  # cannot read zero for a busy tile) and pass 37 splits them, so the answer
  # "the core injects on agent N" is on the record instead of assumed -- gate
  # G-AB.  Pass 35 is the slot A/B, run here because a census pass's occupancy
  # slot is only trustworthy if it counts where it was put.
  P1) RELS=diff;  RUNGS="${RUNGS:-0}"
      PASSES="${PASSES:-1,20,21,35,37}"
      TABLE="P1 sfb_intraC alloc.host ${REPS:-1} -"
      NEEDS_CHAX=0 ;;

  # P2 -- READ THAT TILE'S EGRESS, against the core-count control.
  #
  # THE LADDER IS "0 2.0 2.5" AND THE MIDDLE RUNG IS THE POINT.  ds §4.1 asks
  # for 0 and 2.5, but the 4-core cell is a NEGATIVE CONTROL and a negative
  # control is only a control if it offers the same load: U11 (results index)
  # measured the core-count effect at a fixed PACED 2.0 GiB/s precisely
  # because four cold-read workers cannot be shown to reach 2.5 on one slice
  # (the 16-core pool's own ceiling is 2.60).  So 2.0 is carried on both pool
  # sizes as the load-matched pair, and 2.5 is carried as well so the 16-core
  # cell reproduces every earlier v2 / v2.3 reading of this line (gate U9).
  #
  # Pass 17 is the tile's INGRESS, the control for pass 20/21's egress: a tile
  # that is full in both directions is congested, one that is full only on the
  # way out is being starved of injection.
  P2) RELS=diff;  RUNGS="${RUNGS:-0 2.0 2.5}"
      PASSES="${PASSES:-1,17,20,21}"
      TABLE="P2_pool16 sfb_intraC alloc.host ${REPS:-3} -
P2_pool4  sfb_intraC alloc.host ${REPS:-3} 37-40"
      NEEDS_CHAX=0 ;;

  # P3 -- MOVE THE LINE ONTO THE PROBE'S OWN TILE.  --cha-x changes which PAs
  # the probe reads, not which core reads them, so the roles, the holder pool
  # and the pressure pool are untouched and the curve stays comparable.
  # If Delta diff goes to zero, the cost was the trip across the mesh; if it
  # does not, the cost is at the injection point or inside the core.
  #
  # WHAT IT ALSO MOVES (ds §10 item 2): the line's iMC channel and its UPI
  # route follow its CHA.  A Delta that vanishes reads as "related to the trip
  # to X" and never as "distance = N hops".
  P3) RELS=diff;  RUNGS="${RUNGS:-0 2.5}"
      PASSES="${PASSES:-1,20,21}"
      TABLE="P3 sfb_intraC alloc.host ${REPS:-3} -"
      NEEDS_CHAX=1 ;;

  # P5 -- THE TWO LEGS P3 DOES NOT MOVE.  Not in ds §4; it comes out of the
  # v2.4 results section, which named it the cheapest untried measurement
  # bearing on Q-B.
  #
  # WHY IT IS THE NEXT ONE TO RUN.  P2 showed the probe's own mesh-stop egress
  # is never full and never starved, and P3 showed the cost survives with the
  # home slice on the probe's own tile.  Both of those are about the AD REQUEST
  # leg.  But the probe's read is answered by a FORWARD (fwd/hop 1.01), so two
  # more legs cross the mesh on every one of its reads and neither moved in P3,
  # because the holder pool did not move: the snoop out to the holder on the IV
  # ring, and its response back on AK.  Pass 19 counts them at the mesh stop
  # (RxR occupancy / inserts / credit-starvation) and pass 25 counts the two
  # rings' utilisation.  Block B of the v2.3 census ran 1,2,3,4,6,7,9,11,17,23,26
  # -- neither 19 nor 25 has ever been run on this line.
  #
  # THE CORE-COUNT CONTRAST IS THE DISCRIMINATOR, not the rung.  U11 and P2 both
  # show the cost needs 16 cores and vanishes at 4 while the load on the
  # saturated slice is identical.  So anything that CARRIES the cost must differ too:
  # a reading that is the same at 16 and 4 cores cannot be the mechanism, no
  # matter how large it is.  Hence both pool sizes, at the same two rungs.
  #
  # WHAT IT CANNOT SAY (ds §10 item 28): the *_RING_*_IN_USE events count
  # packets PASSING THROUGH a tile as well as ones it sources or sinks, so they
  # are a utilisation figure and never a latency.
  P5) RELS=diff; RUNGS="${RUNGS:-0 2.5}"
      PASSES="${PASSES:-1,19,25}"
      TABLE="P5_pool16 sfb_intraC alloc.host ${REPS:-3} -
P5_pool4  sfb_intraC alloc.host ${REPS:-3} 37-40"
      NEEDS_CHAX=0 ;;

  # P6 -- THE LAST MESH LEG: BL, THE DATA RETURN.  Not in ds §4 either; ds §12.3
  # records it beside P5.
  #
  # After P2, P3 and P5 the exclusion list covers CHA X's internals, CHA Y's,
  # distress, bounces, the probe tile's AD egress, the AD request's trip to the
  # home slice, the IV snoop leg and the AK response leg.  BL is the one leg of
  # a forward that no run on this line has ever counted: the holder's data comes
  # back to the probe on it, and like IV and AK it did NOT move in P3, because
  # the holder pool did not move.
  #
  # Pass 18 is BL at the mesh stop's ingress (occupancy, inserts, credit
  # starvation) and pass 22 is the BL egress, horizontal and vertical.  Same
  # discriminator as P5: the reading must DIFFER between 16 and 4 pressure cores
  # at matched load, or it cannot be the mechanism.
  #
  # Pass 22's two vertical slots were BL_AG0-only until 2026-08-26 and are now
  # both-agent, the same defect pass 21 carried.  Running this block against the
  # old encoding could have returned a flat zero for a saturated data egress.
  P6) RELS=diff; RUNGS="${RUNGS:-0 2.5}"
      PASSES="${PASSES:-1,18,22}"
      TABLE="P6_pool16 sfb_intraC alloc.host ${REPS:-3} -
P6_pool4  sfb_intraC alloc.host ${REPS:-3} 37-40"
      NEEDS_CHAX=0 ;;

  # P7 -- THE PROBE'S OWN WAIT IN CHA X's IRQ (egress ds section 13).  After
  # P2/P3/P5 the results doc still listed "the BL return leg" and "the core"
  # as the two places left.  P6 closed the first by direct reading, and
  # re-reading pass 6 closes it a second way: the probe's tid'd TOR entry
  # lives from acceptance at X until AFTER the data reached the core, so the
  # snoop out, the data back and the data to the probe are all INSIDE the
  # window that grew by ~nothing.  What is left is BEFORE the entry exists,
  # and the IRQ is the one queue on that path with no tid'd reading: pass 11
  # is a class average the holders' RFO stream dominates.
  #
  # Pass 38 is pass 11's occupancy under pass 6's FILTER0.  Pass 6 runs in the
  # SAME session so the TOR window comes from the same cells, and the criterion
  # is the core count (ds section 12.3): whatever carries the cost has to differ
  # between 16 pressure cores and 4.
  P7) RELS=diff; RUNGS="${RUNGS:-0 2.5}"
      PASSES="${PASSES:-1,6,38}"
      TABLE="P7_pool16 sfb_intraC alloc.host ${REPS:-3} -
P7_pool4  sfb_intraC alloc.host ${REPS:-3} 37-40"
      NEEDS_CHAX=0 ;;

  # P8 -- THE CORE FRAME (ds section 13.3, the P4 the egress ds deferred).
  # The probe core's four core-PMU counters carry OFFCORE_REQUESTS_OUTSTANDING
  # / OFFCORE_REQUESTS / CLK / L1D_PEND instead of the XSNP set, via
  # --vcore-set offcore (the `_vc<set>` tag suffix carries it per row).  That
  # run cannot judge G1, so the third row is the SAME cells with the xsnp set
  # and pass 1 only: the forwarding witness, in the same lock window.
  # Per-cell: offcore window = e0/e1 core cycles, L1 window = e3/e1, core Hz
  # = e2 / phase_window_s (egress_read.py does the arithmetic).
  P8) RELS=diff; RUNGS="${RUNGS:-0 2.5}"
      PASSES="${PASSES:-1,6}"
      TABLE="P8_pool16_vcoffcore sfb_intraC alloc.host ${REPS:-3} -
P8_pool4_vcoffcore  sfb_intraC alloc.host ${REPS:-3} 37-40
P8_g1_vcxsnp        sfb_intraC alloc.host 1 -"
      NEEDS_CHAX=0 ;;

  # P3C -- WHY DOES CHA 4 REJECT 300x MORE THAN CHA 0?  Added 2026-08-26 after
  # P3 came back with chaX_rej_per_ins = 0.69 on a `diff` cell where the clean
  # value on CHA 0 is 0.002.  check_sfb.py raises that as ANOTHER TENANT?, and
  # on the evidence available inside P3 the question cannot be answered: P3 ran
  # passes 1, 20 and 21, and the reject REASON is pass 2.
  #
  # TWO READINGS FIT AND THEY HAVE OPPOSITE CONSEQUENCES.  Either a second
  # tenant was on the box during P3 -- in which case P3's counters are not ours
  # and the run is void -- or CHA 4 simply rejects differently from CHA 0 under
  # the same offered load, in which case P3 stands.  Three facts already favour
  # the second (P1 and P2 bracket P3 inside one lock and both read 0.002 on
  # CHA 0; the reject COUNT falls with the probe's own insert rate rather than
  # sitting at a fixed background level; the rig lock was held throughout), but
  # "favours" is not "shows".
  #
  # SO THIS BLOCK IS AN A/B IN ONE SESSION: the same line, the same rungs, the
  # same passes, run once with the probe's line on CHA 4 and once on CHA 0.  If
  # CHA 4 rejects more than CHA 0 in the SAME session, it is the slice and not a
  # tenant, and pass 2 says by which reason (SF_VICTIM / LLC_OR_SF_WAY /
  # PA_MATCH / ANY0).  If both come back at 0.002, P3's reading was contaminated
  # and P3 must be re-run.
  P3C) RELS=diff; RUNGS="${RUNGS:-0 2.5}"
       PASSES="${PASSES:-1,2}"
       TABLE="P3C_x4 sfb_intraC alloc.host ${REPS:-3} -
P3C_x0 sfb_intraC alloc.host ${REPS:-3} -"
       NEEDS_CHAX=0 ;;

  # D -- THE HOME SIDE, DEVICE READ AGAINST CORE READ.  FOUR POINTS, and that
  # is the user's decision of 2026-08-26, not a shortcut: `diff` is not run
  # because v2.3 already measured it flat on both lines, and the ladder is the
  # two ends only.
  #
  # THE NINE PASSES ARE ONE QUESTION EACH, all in the same window as pass 14's
  # TOR_OCCUPANCY.RRQ -- the residency they are trying to explain:
  #   1   the reproduction gate (U9) and the per-op denominator
  #   14  TOR_OCCUPANCY.RRQ, the wait itself
  #   4   DIR_LOOKUP / DIR_UPDATE / SF_EVICTION
  #   15  did home SNOOP the holder, and did anything come back with data
  #   36  what came back with NO data, whether home read the iMC, and which
  #       pipeline wrote the directory                      (v2.4, new)
  #   16  the snoop filter's slow allocation path
  #   13  how much of the TOR is the victim storm's own evictions
  #   20  home CHA X's horizontal egress -- the census's ONE moving counter,
  #       which until now had no core-line control
  #   21  its vertical egress, both CMS agents                (v2.4, fixed)
  #
  # D1 IS ONE REP, D2 IS THREE.  D1's readings are 90 %-scale egress
  # occupancies and a microsecond-scale residency, where rep noise is not the
  # limit; D2 is the control and carries the reps.  D2 runs second so a device
  # row cannot leave the FPGA in a state the host row then measures.
  D)  RELS=same;  RUNGS="${RUNGS:-0 2.5}"
      PASSES="${PASSES:-1,14,4,15,36,16,13,20,21}"
      TABLE="D1 sfb_interCD_c alloc.host ${REPS:-1} -
D2 sfb_interC   alloc.host ${REPS:-3} -"
      NEEDS_CHAX=0 ;;

  *) echo "usage: $0 P1|P2|P3|P3C|P5|P6|P7|P8|D"
     echo
     echo "  P1  find the probe core's tile      (ds §4.1, gates G-T / G-AB)"
     echo "  P2  read that tile's egress         (ds §4.1, P-H1 / P-H2)"
     echo "  P3  move the line onto that tile    (ds §4.1, needs CHAX=)"
     echo "  D   home egress + how home served   (ds §4.2, D-H1..D-H3)"
     echo "  P3C is P3's canary A/B: the same line on CHA 4 and CHA 0, with the"
     echo "      reject REASON (pass 2), to tell a tenant from a slice."
     echo "  P5  the IV snoop leg and the AK response leg -- the two legs P3"
     echo "      does not move -- at 16 and at 4 pressure cores."
     echo "  P6  the BL data-return leg, the last mesh leg never counted."
     echo "  P7  the probe's own wait in CHA X's IRQ (pass 38, tid) at 16 / 4 cores"
     echo "  P8  the core frame: offcore / L1 windows on the probe core (--vcore-set offcore)"
     echo
     echo "P1 -> P2 -> P3 is an order: P1's tile is P3's CHAX."
     echo "D3 (the host memory-path control) is NOT in this script -- see the"
     echo "ds §11 note: neither of its two candidate constructions gives the"
     echo "probe a line that is cold on EVERY sample, so it is not runnable"
     echo "as specified."
     exit 2 ;;
esac

# P3 cannot be run without the tile P1 measured, and it must not be run with a
# guess: the whole reading of P3 is "the line is now on the probe's OWN tile",
# so a wrong CHAX produces a perfectly ordinary run of a different experiment.
CHAX="${CHAX:-}"; CHAY="${CHAY:-}"
if [ "$NEEDS_CHAX" = 1 ] && [ -z "$CHAX" ]; then
  echo "REFUSED: block $BLOCK needs CHAX=<T_probe>, the tile P1 identified."
  echo "         Read it out of P1's raw/pmon_passes.csv (pass 20 + 21, socket 1,"
  echo "         cha_role=other) and check gate G-T before passing it:"
  echo "           - exactly ONE non-holder tile within 15 % of the probe's"
  echo "             request rate, and the second candidate under half of it;"
  echo "           - the holder tiles are the eleven cpus in 32-35,53-59."
  echo "         Pass CHAY= as well: a slice that is neither T_probe nor a"
  echo "         holder tile, so the control relation stays a control."
  exit 2
fi

ROOT="${ROOT:-log/ldir_sf_busy/egress_${BLOCK%%[0-9]*}_${TS}}"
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
echo "=== v2.4 EGRESS, block $BLOCK: $NLINE line(s) -> $ROOT ==="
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
  # P3C is the only block whose two lines differ by --cha-x, and the table has
  # no column for it.  The tag carries it: `..._x<N>` means "put the probe's
  # line on CHA N".  Kept to this block so no other table row can pick up a
  # cha_x from its name by accident.
  CHAX_R="$CHAX"
  case "$BLOCK.$TAG" in
    P3C.*_x[0-9]*) CHAX_R="${TAG##*_x}" ;;
  esac
  # P8 is the only block whose rows differ by --vcore-set; the tag carries it
  # the way P3C's carries --cha-x.  `xsnp` means "the row's own set", so it is
  # passed as empty and the probe takes its default.
  VCORE_R=""
  case "$BLOCK.$TAG" in
    P8.*_vc*) VCORE_R="${TAG##*_vc}"; [ "$VCORE_R" = xsnp ] && VCORE_R="" ;;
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
    echo "           ROOT=log/ldir_sf_busy/egress_${BLOCK}_\$(date +%Y%m%d_%H%M) $0 $BLOCK"
    RC=2
    break 2
  done
  echo
  echo "########## [$N/$NLINE] $TAG  $ROW  $LINE  reps=$NREP" \
       "pool=${POOL:-row default}  cha_x=${CHAX_R:-auto}" \
       "vcore=${VCORE_R:-row}" \
       "($(basename "$RUNNER")) ##########"
  # SFB_CAMPAIGN_DRIVER says "your parent holds both locks and has already
  # waited out a clear window".  It skips nothing else: the child still checks
  # the disk, the map and the evidence, reserves its 1 GiB walker window, arms
  # the BAR, runs check_sfb.py and syncs.
  env SFB_CAMPAIGN_DRIVER=run_sfb_egress.sh SUDO_ENV_OK=1 \
      BASE="$ROOT/$TAG" ROWS="$ROW" SFB_LINES="$LINE" \
      MAP="$MAP" BDF="$BDF" M2_LOG="$M2_LOG" M3_DIR="$M3_DIR" \
      RELS="$RELS" RUNGS="$RUNGS" PASSES="$PASSES" REPS="$NREP" \
      POOL="$POOL" CHAX="$CHAX_R" CHAY="$CHAY" VCORE="$VCORE_R" \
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

if [ "$BLOCK" = P1 ] && [ "$RC" = 0 ]; then
cat <<EOF

+------------------------------------------------------------------------+
| NEXT: read T_probe out of P1, by hand, before running P3.              |
+------------------------------------------------------------------------+
  python3 doc/writing/plots/mod_sf/bwlat/extract_sfb_passes.py $ROOT \\
      --out-dir $ROOT/data

  Then in $ROOT/data/census_pass20.csv and census_pass21.csv, socket 1:
    - the eleven HOLDER tiles are whichever slices the cpus 32-35,53-59 sit
      on -- they carry the RFO stream and are NOT candidates;
    - T_probe is the remaining tile whose horizontal + vertical AD inserts per
      second land within 15 % of the probe's own request rate (result.csv's
      p50 gives that rate: 1 / p50);
    - gate G-T fails unless the second candidate is under half of it.  If it
      fails, re-scan from another idle core (VCPU=60 / 62 / 63) and record
      every answer.
  census_pass37.csv says which CMS agent that tile injects on (gate G-AB:
  AG0 or AG1 must be nonzero, and together they must be the same order of
  magnitude as the horizontal inserts).
EOF
fi

if [ "$RC" = 0 ]; then
cat <<EOF

+------------------------------------------------------------------------+
| SAVE THE RAW DATA NOW.  (RUNBOOK.md section 7)                          |
+------------------------------------------------------------------------+
  rsync -a --info=progress2 $ROOT/ \\
      /path/to/archive/ldir_sf_busy/$(basename "$ROOT")/
  python3 doc/writing/plots/mod_sf/bwlat/extract_sfb_passes.py $ROOT \\
      --out-dir $ROOT/data
EOF
fi
exit "$RC"
