#!/bin/bash
# ldir_sf_busy, DEVICE rows: the probe is the CXL DEVICE (port 1 of the traffic
# generator walking a walker family -- CHA X's set-half 0 inside one 1 GiB
# window -- under TGEN_MODE_SERIALIZE), and the question is the same as the
# host rows': when every request in the machine is aimed at that CHA, does the
# device's forward have to queue?
#
# Design doc:   doc/specs/2026-08-21-ldir-sf-busy-ds.zh.md (v2; §3.2, §3.4, §8.5)
# Execution:    doc/specs/2026-08-23-ldir-sf-busy-device-rows-plan.zh.md
#               doc/specs/2026-08-24-ldir-sf-busy-victim-owner-plan.zh.md (the v2 axis)
# Results:      doc/opened_issues/ldir_sf_busy/README.md
# Figures:      doc/writing/plots/mod_sf/bwlat/
#
# THE THREE PRECONDITIONS OF ds §4.3 STEP 0 are evidence pointers, not checks
# this script can make: (a) the walker bitstream is on the part (BAR2 TIMESTAMP
# 0x2026_0822_0529, TGEN_WALK_ID 0x0018_3306_1001_574B -- the probe reads both
# and refuses otherwise), (b) M2 passed (M2_LOG), (c) M3's G0 calibrated the
# PRQ witness (M3_DIR).  Both paths go into every run's manifest.  Defaults
# below are the 2026-08-23 runs; re-point them after any re-flash.
#
# WHAT DIFFERS FROM run_sfb_host.sh:
#   - the home node needs ONE 1 GiB hugepage (the walker window) on top of the
#     2 MiB pool; this script reserves it;
#   - the BAR must be armed (setpci COMMAND); a disarmed BAR reads all-ones
#     and the walker ID gate would report "no walker" for the wrong reason;
#   - --victim-cpu is the BSTAT POLLER's core (the row's default, off the
#     holder socket), not a probe core;
#   - --cha-rel same_set is refused on device rows (ds §12 sizes unsettled).
#
# THE LINE SPELLING (ds §2, §3.4) is run_sfb_host.sh's, word for word:
#     <press_sf>.<who>[:<press_release>]
# with `who` in host | xsock | dev, `home` accepted as v1's spelling of host,
# and the release suffix naming how an `alloc` entry leaves the snoop filter:
#
#     fwd.host  alloc.host        a home-socket core is the requester
#     fwd.xsock alloc.xsock       the requester sits on the OTHER socket
#     fwd.dev                     the DEVICE (port 0, RdShared) hits and forwards
#     alloc.dev:victim            the device inserts and the SF victimises the
#                                 DEVICE'S OWN entry (the v2 axis cell)
#     alloc.dev:cleanevict        the same insert, released by the DCOH's
#                                 CleanEvict -- the no-victim control (v1's
#                                 `alloc.dev`, whose data is reused)
#
# On a DEVICE row an `*.dev` line drives BOTH ports: port 1 is the probe's ring
# and port 0 is the pressure.  The run directory is named from the RESOLVED
# tuple, so a v2 re-run never lands on top of a v1 run.
#
# Usage -- REFRESH SUDO, THEN RUN AS YOURSELF (sudo drops your variables):
#   sudo -v && python/experiments/ldir_sf_busy/run_sfb_dev.sh --calib   # lists + G7 + G12 shadow, no cell
#   sudo -v && python/experiments/ldir_sf_busy/run_sfb_dev.sh --smoke   # 1 rep, rungs 0 + 20, pass 1
#   sudo -v && python/experiments/ldir_sf_busy/run_sfb_dev.sh           # the device campaign
#   ROWS="sfb_interD_nc sfb_interD_c sfb_interCD_nc sfb_interCD_c" \
#   SFB_LINES="fwd.host fwd.xsock alloc.host alloc.xsock" \
#       sudo -v && python/experiments/ldir_sf_busy/run_sfb_dev.sh      # the full device matrix
#   sudo -v && python/experiments/ldir_sf_busy/run_sfb_dev.sh --quick   # ds §4.1 quick campaign
#   M2_LOG=... M3_DIR=... MAP=...                                       # override the evidence pointers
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
#   PINWAYS=<P>           --pin-ways       v2.1's host pin pool (ds §14): 22 on
#                                          alloc.dev:victim, 21 on its pinfit
#                                          twin.  REQUIRED on those two lines.
#   PINGIBS=<x>           --pin-gib-s      that pool's rate (default 5); 0 =
#                                          spawned but parked (the static-pin
#                                          point of ds §14.5 step 3)
set -u
cd "$(dirname "$0")/../../.."

# A campaign is long and its first visible output comes minutes in, so the one
# mistake worth catching BEFORE the locks is "my variables did not arrive".
if [ "$(id -u)" = 0 ] && [ -z "${SUDO_ENV_OK:-}" ]; then
  echo "NOTE: this script is running as root.  If you set SFB_LINES / ROWS /"
  echo "      RELS / REPS / RUNGS in front of a plain \`sudo\`, THEY WERE"
  echo "      DROPPED and the DEFAULT campaign is about to run.  Re-run as"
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
# Phase lengths.  Env-overridable since device_tracked_driver (ds 2026-08-25
# §3.3): a `serialize` arena has TIMES = 2^24 - 2^k and stops by itself after
# ~2 s, so that campaign needs warmup + window < 1.7 s.
SOLO_S="${SOLO_S:-1.0}"; WARMUP_S="${WARMUP_S:-1.0}"; WINDOW_S="${WINDOW_S:-2.0}"; RECOV_S="${RECOV_S:-1.0}"
CAMPAIGN=""

case "$MODE" in
  --calib) ROWS="${ROWS:-sfb_interD_nc}"; LINES="${SFB_LINES:-fwd.host}"
           REPS=1; RUNGS="0"; PASSES="1"
           BASE="${BASE:-log/ldir_sf_busy/devcalib_${TS}}" ;;
  # ds §4.3 step 3, the QUEUE SMOKE: one line, the two ends of the ladder, one
  # rep, all four passes.  Read three things out of check_sfb.py before
  # spending a campaign: G10 (the pressure really concentrated), the rung-0
  # reject/insert floor, and G1 (the probe is still reading a forward).
  --smoke) ROWS="${ROWS:-sfb_interD_nc}"; LINES="${SFB_LINES:-fwd.host}"
           REPS=1; RUNGS="${RUNGS:-0 20}"; PASSES="${PASSES:-1}"
           BASE="${BASE:-log/ldir_sf_busy/devsmoke_${TS}}" ;;
  # ds §4.1's QUICK (demo) campaign: 16 reps, pass 1 only, three rungs, and all
  # four phases cut to a quarter.  It answers ONE question -- is the top-rung
  # Delta p50 different between the two victim_owners -- and ds §9 item 15 puts
  # its PMON columns out of bounds for any figure: a 0.5 s window is still over
  # the counter minimum, but its relative noise is not a 2 s window's.
  #
  # THE THREE RUNGS ARE PER GENERATOR and come from ds §11 item 6, not from
  # here; sfb_quick_rungs() below is that table and refuses anything not in it.
  --quick) ROWS="${ROWS:-sfb_interD_nc}"; LINES="${SFB_LINES:-fwd.dev}"
           REPS="${REPS:-16}"; RUNGS="${RUNGS:-}"; PASSES="${PASSES:-1}"
           SOLO_S=0.25; WARMUP_S=0.25; WINDOW_S=0.5; RECOV_S=0.25
           CAMPAIGN=quick
           BASE="${BASE:-log/ldir_sf_busy/quick_${TS}}" ;;
  # ds §4.1's campaign 1: one row, the two `home` lines, the full ladder.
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
  *)       ROWS="${ROWS:-sfb_interD_nc}"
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
# default, which on the interCD rows is a pool of S0 cores (the home socket's).
# ADDED 2026-08-25 for the v2.3 census (update ds §6.1 block C3): D4 needs the
# SAME offered bandwidth from a QUARTER as many cores, and the pool population
# is the only knob that changes the in-flight request count without changing
# the bytes.  run_sfb_host.sh has had this spelling since v2 -- the two runners
# must not grow two dialects of one knob.
POOL="${POOL:-}"
# The v2 per-line overrides (ds §3.4).  Empty = "the line spelling decides"
# for OWNER / SITE / RELEASE, and "the probe's own default" for the rest --
# HINT defaults to RdOwn and ARENA / BANDK to the ds §3.1 sizes, which the
# probe holds because they differ per (press_sf, victim_owner, press_release).
OWNER="${OWNER:-}"; SITE="${SITE:-}"; HINT="${HINT:-}"
RELEASE="${RELEASE:-}"; ARENA="${ARENA:-}"; BANDK="${BANDK:-}"
# v2.1's pin construction (ds §14).  Same spelling and same defaults as
# run_sfb_host.sh -- a second dialect of one knob is how a campaign ends up
# measuring something other than what its log line says.
PINWAYS="${PINWAYS:-}"; PINGIBS="${PINGIBS:-}"
# EXTRA_FLAGS is appended VERBATIM to the probe command (device_tracked_driver:
# --arena-port / --arena-mode / --poke-us / --poke-cpu / --clst).  Word-split
# on purpose.
EXTRA_FLAGS="${EXTRA_FLAGS:-}"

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
  # THE PIN LINES HAVE THEIR OWN LADDER, two orders lower: they are bounded by
  # how fast the host pin pool can keep its entries younger than the device's,
  # not by the device.  ds §14.5 sets it at 0 1 2 5 10 20 Mop/s with 20 as the
  # top rung not expected to saturate; a quick campaign takes its ends and
  # middle.
  case "$1.$2:${3:-}" in
    alloc.dev:victim|alloc.dev:pinfit) echo "0 5 20"; return 0 ;;   # ds §14.5
  esac
  case "$1.$2" in                      # $1 = press_sf, $2 = victim_owner
    alloc.dev)  echo "0 50 150" ;;     # Mop/s, device port 0
    fwd.dev)    echo "0 25 100" ;;     # Mop/s, device port 0
    alloc.host) echo "0 1 2.5" ;;      # GiB/s, the one-CHA cold-read pool
    fwd.host)   echo "0 10 40" ;;      # GiB/s, the pair pool (ds §11 item 6, v2.1)
    *) return 1 ;;
  esac
}

# Resolve every line ONCE, before the locks: a typo in the seventh word of
# SFB_LINES should not be found 40 minutes into a campaign.  (Unlike the host
# runner there is nothing to decide here -- the probe on these rows IS the
# device, so the BAR, the evidence pointers and the 1 GiB window are taken
# unconditionally below.)
for LINE in $LINES; do
  sfb_parse_line "$LINE" || exit 1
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
# silently re-programs the counters under this one.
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
# at 0x0140).  0x0146 keeps the two parity/SERR bits it had.
sudo -n setpci -s "$BDF" COMMAND=0x0146
echo "[bar] $BDF COMMAND=$(setpci -s "$BDF" COMMAND)"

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
    HINT_R=""
    if [ "$OWN_R" = dev ]; then
      HINT_R="$HINT"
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
    # See run_sfb_host.sh for the reasoning; the resolution is identical, and
    # it is identical ON PURPOSE -- the two scripts run the same two lines on
    # different rows.  A `victim` line without a pin pool is v2's construction,
    # which this machine has measured not to exist (ins/op 1.99, the DCOH
    # releasing its own lines), so it is refused rather than read as a result.
    PINW_R=""; PING_R=""; ARENA_R="$ARENA"; BANDK_R="$BANDK"
    if [ "$SF" = alloc ] && [ "$OWN_R" = dev ] \
       && { [ "$REL_R" = victim ] || [ "$REL_R" = pinfit ]; }; then
      PINW_R="$PINWAYS"
      if [ -z "$PINW_R" ]; then
        echo "REFUSED: line '$LINE' needs PINWAYS (ds §14.5): 22 for the"
        echo "         victim line, 21 for its pinfit twin."
        RC=2; break 2
      fi
      PING_R="${PINGIBS:-5}"
      [ -z "$ARENA_R" ] && ARENA_R=128     # 128 / K=32 = 4 per set (ds §14.3)
      [ -z "$BANDK_R" ] && BANDK_R=32
    elif [ -n "$PINWAYS" ]; then
      echo "[cfg] PINWAYS=$PINWAYS ignored on $LINE: the pin pool is v2.1's"
      echo "      alloc.dev:victim / alloc.dev:pinfit construction only"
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
    OUT=$BASE/${ROW}__${SF}_${OWNTAG}${REL_R:+_$REL_R}${INGRESS:+_$INGRESS}
    echo "=== $ROW  $SF.$OWNTAG${REL_R:+:$REL_R}  owner=$OWN_R site=$SITE_R" \
         "hint=${HINT_R:-probe default} arena=${ARENA_R:-probe default}" \
         "bandk=${BANDK_R:-probe default}" \
         "${PINW_R:+pin=${PINW_R}ways@${PING_R}GiB/s}  rel=$RELS" \
         "rungs=${RUNGS_L:-the probe default for this press_sf}  reps=$REPS" \
         "passes=$PASSES  Wa=${WA:-probe default}  K=${K:-probe default}" \
         "pool=${POOL:-row default}" \
         "extra=${EXTRA_FLAGS:-none}" \
         "-> $OUT ==="
    EXTRA=""
    [ "$MODE" = "--calib" ] && EXTRA="--calib-only"
    # THE WALKER WINDOW: one 1 GiB hugepage on the row's HOME node (interD = 1,
    # interCD = 0).  bw_alloc falls back to 2 MiB pages silently and the probe
    # then REFUSES (a family needs one contiguous 1 GiB page), so reserve it
    # here; the kernel may need a few seconds of compaction on a busy node.
    case "$ROW" in sfb_interCD*) HNODE=0 ;; *) HNODE=1 ;; esac
    HP1G=/sys/devices/system/node/node$HNODE/hugepages/hugepages-1048576kB
    if [ "$(cat $HP1G/free_hugepages)" -lt 1 ]; then
      echo 2 | sudo -n tee $HP1G/nr_hugepages >/dev/null
      sleep 2
    fi
    echo "[hugepages] node $HNODE 1 GiB: $(cat $HP1G/nr_hugepages) reserved, $(cat $HP1G/free_hugepages) free"
    sudo -n $PROBE --row "$ROW" --out-dir "$OUT" \
        --walk-map "$MAP" --bdf "$BDF" --m2-log "$M2_LOG" --m3-dir "$M3_DIR" \
        --press-sf "$SF" --victim-owner "$OWN_R" --press-site "$SITE_R" \
        --cha-rel "$RELS" ${INGRESS:+--ingress-side "$INGRESS"} \
        --pmon-passes "$PASSES" \
        ${POOL:+--pressure-cpus "$POOL"} \
        ${HINT_R:+--dev-hint "$HINT_R"} \
        ${REL_R:+--press-release "$REL_R"} \
        ${ARENA_R:+--arena-lines "$ARENA_R"} ${BANDK_R:+--arena-band-k "$BANDK_R"} \
        ${PINW_R:+--pin-ways "$PINW_R"} ${PING_R:+--pin-gib-s "$PING_R"} \
        ${RUNGS_L:+--victim-targets "$RUNGS_L"} ${WA:+--wa-blocks "$WA"} \
        ${K:+--same-set-k "$K"} --reps "$REPS" \
        --solo-s "$SOLO_S" --warmup-s "$WARMUP_S" \
        --sample-window-s "$WINDOW_S" --recovery-s "$RECOV_S" \
        ${CAMPAIGN:+--campaign "$CAMPAIGN"} \
        --strict $EXTRA $EXTRA_FLAGS \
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
echo "[bmc] $(sudo -n ipmitool sel list 2>/dev/null | tail -2 | tr '\n' ';')"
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
