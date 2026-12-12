#!/bin/bash
# ldir_sf_busy, HOST rows: when EVERY request in the machine is aimed at one
# CHA, does a bystander that that CHA's snoop filter resolves have to queue?
#
# Design doc (the methodology authority, written before any number):
#   doc/specs/2026-08-21-ldir-sf-busy-ds.zh.md          (v2)
# Execution sheet for the v2 axis:
#   doc/specs/2026-08-24-ldir-sf-busy-victim-owner-plan.zh.md
# Results owner:
#   doc/opened_issues/ldir_sf_busy/README.md
# Figures:
#   doc/writing/plots/mod_sf/bwlat/
#
# WHAT ONE INVOCATION OF THE PROBE IS.  One LINE of the figure: a (row,
# press_sf, victim_owner, press_site, press_release) tuple, swept over rungs x
# reps x PMON passes, with --cha-rel carrying BOTH `same` and `diff` so the two
# are collected trial by trial (ds §4.1 -- `same` minus `diff` on
# TOR_OCCUPANCY is a primary signal, its unit is uncore cycles, and blocking
# the two would put minutes of drift inside the subtraction).  This script
# loops over the lines.
#
# EVERY PLACEMENT COMES FROM THE ROW (HI_ROWS in
# src/experiments/home_interference/home_interf_probe.c): the probe's cpu, the
# holder list, the pair layout for each requester, the cold-read pool, the
# `fwd.dev` pressure holder and the hammer core.  This script names only what a
# campaign chooses: which lines to run, the rung ladder, the reps, the passes,
# and --strict.
#
# THE LINE SPELLING (ds §2, §3.4).  A word of SFB_LINES is
#     <press_sf>.<who>[:<press_release>]
# and v2 splits v1's single `press_owner` axis in two: `victim_owner` (whose SF
# entry the filter back-invalidates when it victimises -- host or dev) and the
# NON-AXIS `press_site` (where a HOST requester sits -- home or xsock).
#
#     fwd.host              a home-socket consumer reads a pair-holder's M line
#     alloc.host            a home-socket cold-read pool, entry leaves by victim
#     fwd.xsock             the same consumer, seated on the OTHER socket (RRQ)
#     alloc.xsock           the same cold read, from the other socket (no alloc)
#     fwd.dev               the DEVICE (port 0, RdShared) hits and forwards
#     alloc.dev:victim      the device misses and inserts; the SF victimises the
#                           DEVICE'S OWN entry (the v2 axis cell)
#     alloc.dev:cleanevict  the same insert, released by the DCOH's CleanEvict
#                           instead -- the no-victim control (v1's `alloc.dev`)
#
# `home` is still accepted where `host` is written: it maps to the same pair
# (victim_owner=host, press_site=home) that the extractor maps a schema-4 run's
# `press_owner=home` to, so an old command line still runs.  The run directory
# is named from the RESOLVED pair, so a v2 re-run of an old line lands beside
# the v1 run rather than on top of it.
#
# THE DEVICE ROWS (sfb_interD_* / sfb_interCD_*, the CXL device as the PROBE)
# are run by run_sfb_dev.sh.  This script runs the HOST rows -- but since v2 a
# host row can still drive the device as the PRESSURE (port 0 only), so
# `OWNER=dev` / an `*.dev` line here pulls in the device preconditions too: the
# BAR, the M2/M3 evidence pointers, one 1 GiB hugepage for the walker window,
# and the FPGA names in the exclusivity gate (ds §9 item 3).
#
# Usage -- REFRESH SUDO, THEN RUN THIS SCRIPT AS YOURSELF:
#   sudo -v && python/experiments/ldir_sf_busy/run_sfb_host.sh --calib  # ds §4.3 step 2
#   sudo -v && python/experiments/ldir_sf_busy/run_sfb_host.sh --smoke  # ds §4.3 step 3
#   sudo -v && python/experiments/ldir_sf_busy/run_sfb_host.sh --quick  # ds §4.1 quick campaign
#   sudo -v && python/experiments/ldir_sf_busy/run_sfb_host.sh          # a normal line
#
# `sudo -v` refreshes the credential; every command that actually needs root
# runs as `sudo -n` inside.  DO NOT put sudo in front of the script when you
# are also setting variables -- `SFB_LINES=... sudo script` DROPS THEM (sudo
# resets the environment), and the script then runs the DEFAULT campaign while
# the log line says what you asked for.  That cost a 25-minute run on
# 2026-08-23.  If you must run the script itself as root, spell the variables
# out for sudo:  sudo env SFB_LINES=... ROWS=... ./run_sfb_host.sh
#   ROWS="sfb_intraC sfb_interC" \
#   SFB_LINES="fwd.host alloc.host fwd.xsock alloc.xsock" \
#       sudo .../run_sfb_host.sh                                   # the full host matrix
#
# THE VARIABLE IS SFB_LINES, NOT LINES, and the reason is not taste: in zsh
# LINES is a special INTEGER parameter (the terminal's row count), so
# `LINES="alloc.home" sudo ...` dies with "bad floating point constant" before
# this script is even reached.  The interactive shell here is zsh.
#   MAP=log/addr_map/.../addr_map.txt sudo .../run_sfb_host.sh     # a different map
#
# THE PER-LINE KNOBS, all optional, all overriding what the line spelling said
# (they exist because ds §4.3 step 3 changes ONE variable at a time when a gate
# does not pass -- first HINT=RdShared, then BANDK=64):
#   OWNER=host|dev        --victim-owner   who the pressure's requester is
#   SITE=home|xsock       --press-site     which socket a HOST requester sits on
#   HINT=RdOwn|RdShared   --dev-hint       the device pressure's CXL.cache hint
#   RELEASE=victim|cleanevict|flush        --press-release
#   ARENA=<lines>         --arena-lines    the pressure arena's size
#   BANDK=<K>             --arena-band-k   its K-set band inside set_half 1
#   PINWAYS=<P>           --pin-ways       v2.1's host pin pool (ds §14)
#   PINGIBS=<x>           --pin-gib-s      that pool's rate; 0 = spawned, parked
#
# v2.1's TWO PIN LINES (ds §14, execution sheet 2026-08-24-ldir-sf-busy-pin-plan):
#
#     alloc.dev:victim   PINWAYS=22 -- 22 host ways + the device's 4 lines per
#                        set is 26 against 25, so the snoop filter must choose,
#                        and the oldest entry is the device's (a DCOH hit never
#                        reaches the host to refresh it)
#     alloc.dev:pinfit   PINWAYS=21 -- 21 + 4 = 25 fits, so nothing is released:
#                        the TWIN CONTROL, and its near-zero insert rate is what
#                        proves the pin pool holds the ways it claims
#
# Both FORCE PINWAYS (there is no default that is not silently the other line)
# and both default ARENA=128 BANDK=32, which is exactly 4 device lines per set.
# PINGIBS is REQUIRED by the probe -- ds §14.5 step 3 measures it -- and this
# script defaults it to 5 only so a smoke command line stays short.
set -u
cd "$(dirname "$0")/../../.."

# A campaign is long and its first visible output comes minutes in, so the one
# mistake worth catching BEFORE the locks is "my variables did not arrive".
if [ "$(id -u)" = 0 ] && [ -z "${SUDO_ENV_OK:-}" ]; then
  echo "NOTE: this script is running as root.  If you set SFB_LINES / ROWS /"
  echo "      RELS / REPS / RUNGS in front of a plain \`sudo\`, THEY WERE"
  echo "      DROPPED and the DEFAULT campaign is about to run.  (The same"
  echo "      goes for PASSES / POOL / CHAX / CHAY / VCPU / VCORE / PROBE.)"
  echo "      Re-run as"
  echo "        sudo -v && VARS=... python/experiments/ldir_sf_busy/run_sfb_host.sh"
  echo "      or, to keep root, as"
  echo "        sudo env SUDO_ENV_OK=1 VARS=... python/.../run_sfb_host.sh"
  echo "      Continuing in 10 s -- Ctrl-C now if that is not what you meant."
  sleep 10
fi

PROBE="${PROBE:-bin/home_interf_probe}"   # PROBE= points a run at an isolated build (e.g. a worktree) while bin/ is being rebuilt
CHECK=python/experiments/ldir_sf_busy/check_sfb.py
TS=$(date +%Y%m%d_%H%M)
MODE="${1:-full}"
# The device preconditions (ds §4.3 step 0 (a)/(b)/(c)).  They are only
# consulted when a line's pressure is the device; defaults are the 2026-08-23
# evidence, the same ones run_sfb_dev.sh carries.  Re-point after any re-flash.
BDF="${BDF:-0000:bd:00.1}"
M2_LOG="${M2_LOG:-log/smoke/tgen_walk_shadow_20260823_091452.txt}"
M3_DIR="${M3_DIR:-log/device_cha_set_walker/20260823_092110_m3}"

# THE MAP IS AN INPUT, not a default worth guessing (ds §3.1).  It must be the
# one with a fitted HIGH TABLE -- the lists span tens of hugepages across many
# 1 GiB windows, and a window-limited map refuses all but one of them.  The
# probe checks that (G11) and refuses; this is only the default path.
MAP="${MAP:-log/cha_hash_verify/full64_20260822_032209/addr_map.txt}"

# The four phase seconds and the campaign tag.  They are variables because the
# quick campaign shortens all four (ds §4.1); every other mode keeps the values
# every run before 2026-08-24 used, so those runs stay comparable.
SOLO_S=1.0; WARMUP_S=1.0; WINDOW_S=2.0; RECOV_S=1.0
CAMPAIGN=""

case "$MODE" in
  --calib) ROWS="${ROWS:-sfb_intraC}"; LINES="${SFB_LINES:-fwd.host}"
           REPS=1; RUNGS="0"; PASSES="1"
           BASE="${BASE:-log/ldir_sf_busy/calib_${TS}}" ;;
  # ds §4.3 step 3, the QUEUE SMOKE: one line, the two ends of the ladder, one
  # rep, all four passes.  Read three things out of check_sfb.py before
  # spending a campaign: G10 (the pressure really concentrated), the rung-0
  # reject/insert floor, and G1 (the probe is still reading a forward).
  --smoke) ROWS="${ROWS:-sfb_intraC}"; LINES="${SFB_LINES:-fwd.host}"
           REPS=1; RUNGS="${RUNGS:-0 unpaced}"; PASSES="${PASSES:-1,2,3,4}"
           BASE="${BASE:-log/ldir_sf_busy/smoke_${TS}}" ;;
  # ds §4.1's QUICK (demo) campaign: 16 reps, pass 1 only, three rungs, and all
  # four phases cut to a quarter.  It answers ONE question -- is the top-rung
  # Delta p50 different between the two victim_owners -- and ds §9 item 15 puts
  # its PMON columns out of bounds for any figure: a 0.5 s window is still over
  # the counter minimum, but its relative noise is not a 2 s window's.
  #
  # THE THREE RUNGS ARE PER GENERATOR and come from ds §11 item 6, not from
  # here; sfb_quick_rungs() below is that table and refuses anything not in it.
  --quick) ROWS="${ROWS:-sfb_intraC}"; LINES="${SFB_LINES:-alloc.host}"
           REPS="${REPS:-16}"; RUNGS="${RUNGS:-}"; PASSES="${PASSES:-1}"
           SOLO_S=0.25; WARMUP_S=0.25; WINDOW_S=0.5; RECOV_S=0.25
           CAMPAIGN=quick
           BASE="${BASE:-log/ldir_sf_busy/quick_${TS}}" ;;
  # ds §4.1's normal campaign: one row, its lines, the full ladder.
  #
  # RUNGS IS EMPTY BY DEFAULT, and that is the fix for the wasted campaign of
  # 2026-08-22.  The two generators have ceilings two orders apart -- a `fwd`
  # pair stream reaches ~12 GiB/s, an `alloc` cold-read stream on ONE CHA
  # reaches 2.60 -- so one shared ladder spends 7 of its 9 rungs on duplicates
  # of whichever line is slower.  The PROBE owns the per-line default (see
  # cfg.victim_targets in home_interf_probe.c, where each ladder is written
  # down beside the measurement that set it); this script passes
  # --victim-targets only when a campaign deliberately overrides it.
  #
  # The directory is v2_<TS> since 2026-08-24: extract_sfb.py splits the quick
  # demo from the real campaign by the campaign directory, and mixing the two
  # under one name would mix a 0.5 s window with a 2 s one on the same figure.
  *)       ROWS="${ROWS:-sfb_intraC}"
           LINES="${SFB_LINES:-fwd.host alloc.host}"
           REPS="${REPS:-3}"
           RUNGS="${RUNGS:-}"
           PASSES="${PASSES:-1,2,3,4}"
           BASE="${BASE:-log/ldir_sf_busy/v2_${TS}}" ;;
esac
RELS="${RELS:-same,diff}"
# Wa, THE HOLDER'S LEAD, IN RING BLOCKS (ds §3.3).  Empty = the probe's own
# default (2).  It is here because ds §3.3 makes G2 -- `holder_late_blocks ==
# 0` -- the LOWER bound on Wa and the 512 KiB-per-holder L2 share the upper
# one, so a campaign that trips G2 raises Wa; it does not relax the gate.
# On this row a block is 1024 ring lines, so Wa=2 leaves each of the 11
# holders 11.6 KiB pending and Wa=8 leaves 47 KiB -- both far under the cap,
# and the probe REFUSES anything over it.
WA="${WA:-}"
# K, the WIDTH OF THE SET BAND for `cha_rel = same_set` (ds §12).  Empty = the
# probe's default (128).  K = 2048 IS `same`, so only 512 / 128 / 32 are new
# points; the axis is a dose, not a flag.  It has no effect unless RELS is
# exactly `same_set` -- the probe builds the band only when --cha-rel names
# that one value alone.  NOT to be confused with BANDK below: this K is the
# PROBE's band, BANDK is the pressure ARENA's (ds §3.4).
K="${K:-}"
# POOL, THE PRESSURE POOL'S CPU LIST (--pressure-cpus).  Empty = the row's own
# default (HI_ROWS, e.g. 37-52 on sfb_intraC).  A campaign sets it to sweep
# the pool POPULATION (ds §13.2, run_sfb_alloc_knee.sh): the cold-read pool is
# closed-loop, so past the one-CHA ceiling the achieved GiB/s stops moving and
# the pool size is the knob that keeps raising the ATTEMPTED insert rate.
POOL="${POOL:-}"
# CHAY, THE CONTROL CHA (--cha-y).  Empty = the probe's own `auto` pick (a CHA
# != X with the highest list yield, ds §4.2).  A number pins CHA Y, which is
# what the 2026-08-25 update ds Block A2 (U12, "how far does the alloc.host
# diff cost propagate") sweeps over 1 / 8 / 16 / 31.
CHAY="${CHAY:-}"
# CHAX, THE HOME CHA THE PROBE'S OWN LINE SITS ON (--cha-x).  Empty = the
# probe's own `auto` pick.  A number MOVES THE LINE, not the core: the walk map
# picks PAs by CHA, so any slice can be asked to be X.  That is the v2.4 egress
# ds's P3 (2026-08-26 §4.1): setting X to the probe's OWN tile takes the ring
# out of the request's path and separates "the cost is the trip across the
# mesh" from "the cost is getting onto the mesh at all".
# WHAT IT ALSO CHANGES (egress ds §10 item 2): the line's iMC channel and UPI
# route move with its CHA, so a Delta that vanishes reads as "related to the
# trip to X", never as "distance = N hops".
CHAX="${CHAX:-}"
# VCPU, THE PROBE'S CORE (--victim-cpu).  Empty = the row's own probe_cpu.
# THE EGRESS CAMPAIGN DOES NOT USE IT and that is a decision, not an omission
# (egress ds §2): moving the probe changes which L2s hold the ring, so its
# curve stops being comparable with every v2/v2.3 line already drawn.  It is
# wired up for gate G-T's fallback only -- if the tile scan cannot name one
# tile, the scan is repeated from another idle core (36 -> 60/62/63) and both
# answers are recorded.
VCPU="${VCPU:-}"
# VCORE, THE PROBE CORE'S EVENT SET (--vcore-set).  Empty = the row's own G1
# witness set.  `offcore` is egress ds section 13.3's P8: the four core counters
# carry OFFCORE_REQUESTS_OUTSTANDING / OFFCORE_REQUESTS / CLK / L1D_PEND
# instead of XSNP_*, so G1 is NOT judged in that run -- the campaign supplies
# it from a sibling xsnp arm in the same block (run_sfb_egress.sh P8).
VCORE="${VCORE:-}"
# The v2 per-line overrides (ds §3.4).  Empty = "the line spelling decides"
# for OWNER / SITE / RELEASE, and "the probe's own default" for the rest --
# HINT defaults to RdOwn and ARENA / BANDK to the ds §3.1 sizes, which the
# probe holds because they differ per (press_sf, victim_owner, press_release).
OWNER="${OWNER:-}"; SITE="${SITE:-}"; HINT="${HINT:-}"
RELEASE="${RELEASE:-}"; ARENA="${ARENA:-}"; BANDK="${BANDK:-}"
# v2.1's pin construction (ds §14).  Empty = "this line does not pin"; the two
# pin lines below fill them in and REFUSE if PINWAYS is missing.
PINWAYS="${PINWAYS:-}"; PINGIBS="${PINGIBS:-}"
# CLST=1 arms the device-side witness (--clst): it counts HOST -> DEVICE
# invalidations of the device family.  It is the only instrument that sees a
# back-invalidation -- every host-side counter here watches for the device's
# RE-FETCH, which does not happen if the device never noticed.  Device lines
# only; a process singleton, so it is opt-in.
CLST="${CLST:-}"; CLSTCPU="${CLSTCPU:-}"

# ---- the line spelling -> the v2 flags -----------------------------------
# Sets SF, L_WHO, L_OWNER, L_SITE, L_REL from one word of SFB_LINES.  Kept a
# function because run_sfb_dev.sh and run_sfb_v2.sh parse the same words and a
# second dialect of the same spelling is how a campaign ends up measuring
# something other than what its log line says.
sfb_parse_line() {
  local w="$1" rest who
  SF="${w%%.*}"
  case "$SF" in fwd|alloc) ;; *)
    echo "REFUSED: line '$w': press_sf must be fwd or alloc (ds §2)"; return 1 ;;
  esac
  rest="${w#*.}"
  who="${rest%%:*}"
  L_REL=""
  [ "$who" != "$rest" ] && L_REL="${rest#*:}"
  case "$who" in
    # `home` is v1's spelling of the same requester; ds §7's schema 4 -> 5
    # mapping sends it to exactly this pair, so the two agree by construction.
    host|home) L_OWNER=host; L_SITE=home ;;
    xsock)     L_OWNER=host; L_SITE=xsock ;;
    dev)       L_OWNER=dev;  L_SITE=home ;;
    *) echo "REFUSED: line '$w': the requester must be host|xsock|dev"
       echo '         (v2 spelling, ds §2 -- "home" is accepted for host)'
       return 1 ;;
  esac
  L_WHO="$who"
  return 0
}

# ds §11 item 6: the three rungs a QUICK line uses, per generator.  The top one
# is "the highest rung not expected to saturate", NOT `unpaced`.  A line the ds
# does not list gets NO default -- a rung invented here would put an unsourced
# number under a figure, so the script stops and asks for RUNGS= instead.
sfb_quick_rungs() {
  # $1 = press_sf, $2 = victim_owner, $3 = press_release (may be empty).
  #
  # THE PIN LINES HAVE THEIR OWN LADDER and it is two orders lower, because
  # they are a different construction: v2's alloc.dev ran a 2048-line arena and
  # was bounded by the device, while v2.1's runs 128 lines that the DCOH HOLDS,
  # and the ceiling is instead how fast the host pin pool can keep its entries
  # younger than the device's.  ds §14.5 sets that ladder at 0 1 2 5 10 20
  # Mop/s and says 20 is the top rung not expected to saturate; the three a
  # quick campaign takes are its ends and its middle.
  case "$1.$2:${3:-}" in
    alloc.dev:victim|alloc.dev:pinfit) echo "0 5 20"; return 0 ;;   # ds §14.5
  esac
  case "$1.$2" in
    alloc.dev)  echo "0 50 150" ;;     # Mop/s, device port 0
    fwd.dev)    echo "0 25 100" ;;     # Mop/s, device port 0
    alloc.host) echo "0 1 2.5" ;;      # GiB/s, the one-CHA cold-read pool
    fwd.host)   echo "0 10 40" ;;      # GiB/s, the pair pool (ds §11 item 6, v2.1)
    *) return 1 ;;
  esac
}

# Resolve every line ONCE, before the locks: a typo in the seventh word of
# SFB_LINES should not be found 40 minutes into a campaign.  The pass also
# answers "does this run touch the device at all", which decides the BAR, the
# evidence pointers and the 1 GiB window below.
NEED_DEV=0
for LINE in $LINES; do
  sfb_parse_line "$LINE" || exit 1
  [ "${OWNER:-$L_OWNER}" = dev ] && NEED_DEV=1
done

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
# THIS ROW NEEDS THE EXCLUSIVITY MORE THAN MOST.  It programs every CHA box on
# both sockets through plat_cha_t and opens the global PMON freeze around each
# measured window; a second tool doing the same thing does not fail, it
# silently re-programs the counters under this one.  Since v2 the host rows
# also drive the FPGA (port 0 is the pressure), and the FPGA is a singleton --
# ds §9 item 3 -- so the walker binaries are in the pattern here too.
# NOT IN /tmp.  This host runs fs.protected_regular=2, which forbids opening a
# regular file for writing inside a sticky world-writable directory when the
# opener is not the file's owner -- AND ROOT IS NOT EXEMPT.  So a /tmp lock
# created by an unprivileged run makes every later `sudo run_sfb_host.sh` die
# with "Permission denied" on this very line, which is a confusing way to lose
# a campaign.  log/ is an ordinary directory, so the rule does not apply; the
# rig lock below has always lived there for the same reason.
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
# run_sfb_v2.sh runs the ds §4.4 table by calling this script once per line.
# It already holds both locks and already waited out one clear window, so
# re-taking them here would deadlock on its own lock and then spend 60 s per
# line proving the box is idle while its own probe is between invocations.
# NOTHING ELSE is skipped: the disk, map and evidence checks below are cheap
# and idempotent, and they are what a per-line failure needs to have run.
DRIVER="${SFB_CAMPAIGN_DRIVER:-}"
if [ -z "$DRIVER" ]; then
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
else
  echo "[rig] driven by $DRIVER, which holds the locks and the clear window"
fi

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
# The device preconditions, only when a line's pressure IS the device.  A host
# row with a host pressure never touches the FPGA and must not need the BAR.
if [ "$NEED_DEV" = 1 ]; then
  for f in "$M2_LOG" "$M3_DIR"; do
    if [ ! -e "$f" ]; then
      echo "REFUSED: $f does not exist.  It is the M2 log / M3 run dir this run records"
      echo "         as its ds §4.3 step 0 evidence (M2_LOG= / M3_DIR= to re-point)."
      exit 1
    fi
  done
  echo "[m2] $M2_LOG"; echo "[m3] $M3_DIR"
  # The BAR: every MMIO read returns all-ones until COMMAND has Memory-Space +
  # Bus-Master set, and a reboot or a re-flash clears them (this box comes back
  # at 0x0140).  0x0146 is the ds §9 item 2 value 0x006 plus the two
  # parity/SERR bits this box already had -- writing a bare 0x006 would clear
  # them, which is a change to the machine nobody asked for.
  sudo -n setpci -s "$BDF" COMMAND=0x0146
  echo "[bar] $BDF COMMAND=$(setpci -s "$BDF" COMMAND)"
fi

mkdir -p "$BASE"
RC=0
for ROW in $ROWS; do
  for LINE in $LINES; do
    sfb_parse_line "$LINE" || { RC=2; break 2; }
    OWN_R="${OWNER:-$L_OWNER}"; SITE_R="${SITE:-$L_SITE}"
    # The release: the line's `:suffix` first, then RELEASE= as an override.
    # A `fwd` pressure allocates nothing, so it releases nothing and the probe
    # REFUSES the flag there.  Written in the line, that is an operator error
    # worth stopping for; carried in RELEASE= across a mixed line list, it is
    # just not applicable to this word.
    REL_R="${RELEASE:-$L_REL}"
    if [ "$SF" != alloc ] && [ -n "$REL_R" ]; then
      if [ -n "$L_REL" ]; then
        echo "REFUSED: line '$LINE': press_release applies to alloc only"
        echo "         (a fwd pressure allocates nothing -- ds §2)"
        RC=2; break 2
      fi
      REL_R=""
    fi
    # --dev-hint names the device pressure's CXL.cache hint, so it is only
    # meaningful with victim_owner=dev (ds §2).  Say so rather than passing it
    # and letting the probe refuse a whole campaign over an inert flag.
    HINT_R=""; DEVOPT=""
    if [ "$OWN_R" = dev ]; then
      HINT_R="$HINT"; DEVOPT=1
    elif [ -n "$HINT" ]; then
      echo "[cfg] HINT=$HINT ignored on $LINE: --dev-hint is device pressure only"
    fi
    # A BARE `alloc.dev` CHANGED MEANING IN v2 AND LOOKS IDENTICAL.  In v1 it
    # WAS the CleanEvict control; hi_sfb_release_for() now defaults a device
    # `alloc` to the capacity VICTIM (ds §3.4), and the arena shrinks to 2048
    # lines inside a K=32 band with it.  RUNBOOK §8 still prints the v1 word,
    # so say which of the two lines is about to run rather than letting the
    # operator find out from the CSV afterwards.
    if [ "$SF" = alloc ] && [ "$OWN_R" = dev ] && [ -z "$REL_R" ]; then
      echo "[cfg] $LINE has no release suffix: a device alloc defaults to"
      echo "      :victim (ds §3.4).  v1's no-victim control is :cleanevict."
    fi
    # ---- v2.1's PIN CONSTRUCTION (ds §14) --------------------------------
    # The two pin lines carry three settings that are NOT the probe's own
    # defaults -- P, the 128-line/K=32 arena, and the pool's rate -- and all
    # three are per LINE, not per campaign.  A `victim` line run WITHOUT them
    # is v2's construction, which this machine has measured not to exist
    # (ins/op 1.99, the DCOH releasing its own lines), so it is refused by
    # name rather than run and read as a result.
    PINW_R=""; PING_R=""; ARENA_R="$ARENA"; BANDK_R="$BANDK"
    if [ "$SF" = alloc ] && [ "$OWN_R" = dev ] \
       && { [ "$REL_R" = victim ] || [ "$REL_R" = pinfit ]; }; then
      PINW_R="$PINWAYS"
      if [ -z "$PINW_R" ]; then
        echo "REFUSED: line '$LINE' needs PINWAYS (ds §14.5): 22 for the"
        echo "         victim line, 21 for its pinfit twin.  Without a pin"
        echo "         pool a device alloc cannot make the snoop filter"
        echo "         victimise at all -- the DCOH runs out of its own"
        echo "         capacity first (dcoh_set_assoc: N* in [4,8))."
        RC=2; break 2
      fi
      PING_R="${PINGIBS:-5}"
      # ds §14.3: 128 lines over a K=32 band is exactly 4 per set, the largest
      # power of two under the measured N*.  Overridable, and hi_sfb_pin_check
      # refuses the combinations that do not add up.
      [ -z "$ARENA_R" ] && ARENA_R=128
      [ -z "$BANDK_R" ] && BANDK_R=32
    elif [ -n "$PINWAYS" ]; then
      echo "[cfg] PINWAYS=$PINWAYS ignored on $LINE: the pin pool is v2.1's"
      echo "      alloc.dev:victim / alloc.dev:pinfit construction only"
    fi
    # The CLST witness: device pressure only (there is no device state to
    # change without one), and it is worth saying so rather than passing an
    # inert flag the probe would refuse.
    CLST_R=""
    if [ -n "$CLST" ] && [ "$CLST" != 0 ]; then
      if [ "$OWN_R" = dev ]; then CLST_R=1
      else echo "[cfg] CLST=$CLST ignored on $LINE: --clst needs a device pressure"
      fi
    fi
    # The rungs.  Quick takes ds §11 item 6's three; everything else leaves the
    # ladder to the probe unless RUNGS= overrode it.
    RUNGS_L="$RUNGS"
    if [ "$MODE" = "--quick" ] && [ -z "$RUNGS_L" ]; then
      if ! RUNGS_L=$(sfb_quick_rungs "$SF" "$OWN_R" "$REL_R"); then
        echo "REFUSED: ds §11 item 6 gives quick rungs for alloc.dev, fwd.dev"
        echo "         and alloc.host only -- $SF.$OWN_R is not in that table."
        echo "         Pass RUNGS=\"0 <mid> <top>\" to say which three, and put"
        echo "         the reason in the campaign's log.md."
        RC=2; break 2
      fi
    fi
    # The directory carries the RESOLVED tuple, not the word that was typed: a
    # v2 re-run of `fwd.home` is `..._fwd_host` and lands beside the v1 run
    # instead of colliding with it (extract_sfb.py names archived samples
    # <campaign>__<run_id> and run_id is this basename).
    OWNTAG="$OWN_R"; [ "$OWN_R" = host ] && [ "$SITE_R" = xsock ] && OWNTAG=xsock
    OUT=$BASE/${ROW}__${SF}_${OWNTAG}${REL_R:+_$REL_R}
    echo "=== $ROW  $SF.$OWNTAG${REL_R:+:$REL_R}  owner=$OWN_R site=$SITE_R" \
         "hint=${HINT_R:-probe default} arena=${ARENA_R:-probe default}" \
         "bandk=${BANDK_R:-probe default}" \
         "${PINW_R:+pin=${PINW_R}ways@${PING_R}GiB/s}  rel=$RELS" \
         "rungs=${RUNGS_L:-the probe default for this press_sf}  reps=$REPS" \
         "passes=$PASSES  Wa=${WA:-probe default}  K=${K:-probe default}" \
         "pool=${POOL:-row default}  cha_y=${CHAY:-auto}" \
         "cha_x=${CHAX:-auto}  victim_cpu=${VCPU:-row default}" \
         "vcore=${VCORE:-row} -> $OUT ==="
    EXTRA=""
    [ "$MODE" = "--calib" ] && EXTRA="--calib-only"
    # THE WALKER WINDOW: one 1 GiB hugepage on the row's HOME node (ds §8.5 (1)
    # -- both ports share it).  bw_alloc falls back to 2 MiB pages silently and
    # the probe then REFUSES (a family needs one contiguous 1 GiB page), so
    # reserve it here; the kernel may need a few seconds of compaction.
    # BOTH host rows are homed on node 1 since ds §3.7 v2.1 (2026-08-24):
    # sfb_interC flipped its home to LS, so a device pressure is legal on it
    # and its window sits on node 1 like sfb_intraC's.  (sfb_interCD stays on
    # node 0 and is run_sfb_dev.sh's business.)
    if [ "$OWN_R" = dev ]; then
      HNODE=1
      HP1G=/sys/devices/system/node/node$HNODE/hugepages/hugepages-1048576kB
      if [ "$(cat $HP1G/free_hugepages)" -lt 1 ]; then
        echo 2 | sudo -n tee $HP1G/nr_hugepages >/dev/null
        sleep 2
      fi
      echo "[hugepages] node $HNODE 1 GiB: $(cat $HP1G/nr_hugepages) reserved, $(cat $HP1G/free_hugepages) free"
    fi
    sudo -n $PROBE --row "$ROW" --out-dir "$OUT" \
        --walk-map "$MAP" \
        ${DEVOPT:+--bdf "$BDF" --m2-log "$M2_LOG" --m3-dir "$M3_DIR"} \
        --press-sf "$SF" --victim-owner "$OWN_R" --press-site "$SITE_R" \
        --cha-rel "$RELS" \
        --pmon-passes "$PASSES" \
        ${HINT_R:+--dev-hint "$HINT_R"} \
        ${REL_R:+--press-release "$REL_R"} \
        ${ARENA_R:+--arena-lines "$ARENA_R"} ${BANDK_R:+--arena-band-k "$BANDK_R"} \
        ${PINW_R:+--pin-ways "$PINW_R"} ${PING_R:+--pin-gib-s "$PING_R"} \
        ${CLST_R:+--clst} ${CLSTCPU:+--clst-cpu "$CLSTCPU"} \
        ${RUNGS_L:+--victim-targets "$RUNGS_L"} ${WA:+--wa-blocks "$WA"} \
        ${K:+--same-set-k "$K"} ${POOL:+--pressure-cpus "$POOL"} ${CHAY:+--cha-y "$CHAY"} \
        ${CHAX:+--cha-x "$CHAX"} ${VCPU:+--victim-cpu "$VCPU"} \
        ${VCORE:+--vcore-set "$VCORE"} \
        --reps "$REPS" \
        --solo-s "$SOLO_S" --warmup-s "$WARMUP_S" \
        --sample-window-s "$WINDOW_S" --recovery-s "$RECOV_S" \
        ${CAMPAIGN:+--campaign "$CAMPAIGN"} \
        --strict $EXTRA \
        2>&1 | tee "$OUT.log" \
        | grep -E "^\[cell|^\[sfb|^\[cfg|^\[plan\] this|^\[row|REFUSED|WARN|warn|strict"
    RC=${PIPESTATUS[0]}
    # sync after EVERY line: a hard reset eats the last ~30 s of page cache
    # (CLAUDE.md), and a campaign is the better part of an hour.
    sync
    echo "--- $ROW $SF.$OWNTAG${REL_R:+:$REL_R} exit $RC ---"
    [ "$MODE" = "--calib" ] || python3 "$CHECK" "$OUT" || true
    if [ "$RC" != "0" ]; then
      echo "STOP: $ROW $SF.$OWNTAG exited $RC.  ds §4.3 says the gates must be"
      echo "      clean before the next line -- fix the cause, do not run on."
      break 2
    fi
  done
done
echo "[msr] 0x1a4 after: $(sudo -n rdmsr -a 0x1a4 | sort -u | tr '\n' ' ') (as-found: $AS_FOUND)"
# Under run_sfb_v2.sh the base is the whole CAMPAIGN's directory and this
# script ran one line of it, so the campaign runner says DONE, not this one.
[ -z "$DRIVER" ] && echo "=== DONE: $BASE ==="

# ---- the raw-data reminder (RUNBOOK §7) ----------------------------------
# PRINTED, NOT DONE FOR YOU, and that is deliberate: copying tens of GB and
# writing into a tracked directory are decisions with consequences, and this
# script already holds root.  What it can do is make the two commands
# impossible to get wrong, with the campaign name already filled in.
#
# Both are REQUIRED before a campaign counts as finished.  log/ is not in git
# and raw_data/ is ignored by name wherever it sits, so until these run, every
# latency sample this campaign measured exists in exactly one place: one
# directory, on one disk, of a machine other people also use.
#
# run_sfb_v2.sh prints it once for the whole campaign directory, so a run it
# drives stays quiet -- nine copies of the same banner is how the one that
# matters gets scrolled past.
if [ "$MODE" != "--calib" ] && [ -z "$DRIVER" ]; then
cat <<EOF

+------------------------------------------------------------------------+
| SAVE THE RAW DATA NOW.  Both steps.  (RUNBOOK.md section 7)             |
+------------------------------------------------------------------------+

  1. the whole run tree to the second disk:

     mkdir -p /path/to/archive/ldir_sf_busy
     cp -a $BASE /path/to/archive/ldir_sf_busy/
     diff -r $BASE \
             /path/to/archive/ldir_sf_busy/$(basename "$BASE") \
       && echo "COPY VERIFIED"

EOF
# STEP 2 IS NOT THE SAME COMMAND FOR A QUICK CAMPAIGN (ds §4.1, §9 item 15).
# 16 short reps at three rungs answer ONE question and their PMON columns are
# 0.5 s windows, so they must not reach data/ -- that directory is the paper
# figure's frozen input.  --out-dir puts the summary somewhere else instead.
# run_sfb_v2.sh --quick prints exactly this pair for the whole campaign.
if [ "$CAMPAIGN" = quick ]; then
cat <<EOF

  2. the summary, OUT OF TREE -- a quick campaign does NOT write data/:

     Q=log/ldir_sf_busy/quick_summary_${TS}
     python3 doc/writing/plots/mod_sf/bwlat/extract_sfb.py --out-dir \$Q \\
             $BASE/*/
     python3 doc/writing/plots/mod_sf/bwlat/plot_sfb.py --campaign quick \\
             --data \$Q/summary_sfb.csv --out \$Q
EOF
else
cat <<EOF

  2. the samples into the figure directory, IN GIT (--archive-full is what
     makes the figure re-derivable without this machine, and it is off by
     default):

     python3 doc/writing/plots/mod_sf/bwlat/extract_sfb.py --archive-full \\
             $BASE/*/
     git status --short doc/writing/plots/mod_sf/bwlat/data/
EOF
fi
cat <<EOF

  then read the gate tables:

     python3 python/experiments/ldir_sf_busy/check_sfb.py $BASE/*/

EOF
fi
exit "${RC:-1}"
