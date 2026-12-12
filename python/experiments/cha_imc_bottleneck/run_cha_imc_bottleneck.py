#!/usr/bin/env python3
"""run_cha_imc_bottleneck.py — the cha_imc_bottleneck campaign, phases 0-3.

Design spec (methodology authority):
    doc/specs/2026-08-28-cha-imc-bottleneck-ds.zh.md
Execution plan (the eight judgements that turned it into code):
    doc/specs/2026-08-28-cha-imc-bottleneck-plan.zh.md
Results index (the only place a measured number may be quoted from):
    doc/opened_issues/cha_imc_bottleneck/README.md

THE QUESTION.  A cold read that no cache can answer walks the requester, the
requester-side CHA, UPI, the HOME CHA, M2M, the iMC and the media.  Pointing
all of the pressure at one home CHA *and* one memory controller gives the
strongest knee and cannot say which of the two the waiting belongs to.  So the
pressure is placed four ways against one probe and the four loaded-latency
curves are compared AT EQUAL ACHIEVED SERVICE RATE.

THE FOUR PLACEMENTS (`loc_rel`, ds section 2).  The first letter is the home
CHA relation, the second the controller relation:

    SS   same home CHA X   same controller M    cha_mode = single
    SD   same home CHA X   different box D      cha_mode = single
    DS   companion set Y   same controller M    cha_mode = spread
    DD   companion set Y   different box D      cha_mode = spread

D is the lowest box in `reachable[X]` other than M, and
Y = { cha != X | reachable[cha][M] and reachable[cha][D] }.  A CHA reaches only
half of the controllers on this rig, so Y is always inside X's own half of the
CHA space; a hand-picked companion outside the computed Y is REFUSED by the
probe rather than silently producing an unreachable arm.  `SD` is the panel-(a)
partner of `SS` (same CHA, controller changes) and `DS` is the panel-(b)
partner (same controller, CHA changes); `DD` is the negative control and stays
out of the main figure.

THE RUNG LADDER (ds section 4.3).  Eight rungs, each a fraction of THAT
placement's own calibrated unpaced ceiling, plus the two sentinels:

    parked, 0.125, 0.25, 0.5, 0.75, 0.9, 1.0, unpaced

`parked` is not an idle machine.  The pressure workers exist and stay awake in
every rung; at `parked` they run BALLAST (a pure-ALU loop that never touches
the working set), so the active-core count -- and therefore the turbo bin -- is
identical in the solo and loaded windows (plan section 5).  That is what keeps
the ~2 ns idle-core turbo artifact this rig is known for out of
`delta_p50_ns`.

THE TWO COUNTER PASSES (plan section 1).  ds section 5.1 lists six counter
groups, but CHA, M2M and iMC are three independent boxes with three independent
four-counter budgets, so the six groups compress into TWO physical re-runs:

    base    CHA: HITME_LOOKUP / HITME_HIT / DIR_LOOKUP / CLOCKTICKS
            M2M: DIRECTORY_LOOKUP / IMC_READS / PREFCAM_INSERTS / PREFCAM_DROPS
            iMC: CAS_RD / CAS_WR / RPQ_INSERTS
    queue   CHA: TOR_OCCUPANCY(slot 0) / TOR_INSERTS / RxC_INSERTS / RxC_IRQ0_REJECT
            M2M: as base
            iMC: RPQ_OCC_PCH0 / RPQ_OCC_PCH1 / RPQ_INSERTS / WPQ_INSERTS

`base` alone is the formal tier; `{base, queue}` is the tier for Phase 0, for
the unpaced rung and for the three landmarks.  This runner therefore drives
`--pass both` in phases 0 and 3 and `--pass base` (overridable) in phase 2.

WHAT EACH PHASE RUNS
--------------------
phase 0  CONSTRUCTION SMOKE.  All four placements, the two ends of the ladder
         only, three reps, both counter passes:
             --rows SS,SD,DS,DD --rungs parked,unpaced --reps 3 --pass both
         It answers: are the four cells constructible at all, does every pool
         window pass its seed/shadow verification, do the `imc_vector` and the
         CHA census match the placement, does the pool avoid wrapping inside a
         window, and is the unpaced ceiling repeatable.  A `loc_rel` that
         cannot be built is dropped from the formal matrix and left BLANK in
         the figure (ds section 10 item 9) -- never redefined, never drawn as
         a zero.

phase 1  CEILING CALIBRATION.  The probe does this internally: it measures
         `--calib-reps` unpaced cells per placement and takes their median as
         that placement's ceiling.  So phase 1 is nothing more than a run with
         `--rungs unpaced --reps <calib-reps>`, after which this runner LIFTS
         the four numbers out of the run's own manifest.json, from the keys
             ceiling_gbps_SS  ceiling_gbps_SD  ceiling_gbps_DS  ceiling_gbps_DD
         and hands them to phase 2 as `--ceiling-gbps SS=..,SD=..,DS=..,DD=..`.
         A ceiling is a property of the placement AND of the pool geometry, so
         it is measured, never assumed, and never written into a spec.

phase 2  THE FORMAL LADDER.  Four placements x eight rungs x five reps, one
         seeded Latin square per rep so `loc_rel x rung` order differs between
         reps while the solo/loaded/solo triple of a cell is never split.  It
         runs with `--no-calib` and the phase-1 ceilings, so the ladder cannot
         silently re-calibrate against a different pool generation.  This
         runner REFUSES phase 2 when any requested row has no ceiling.

phase 3  LANDMARK DENSIFICATION.  `reduce_cha_imc_bottleneck.py --landmarks` picks the
         landmarks from the phase-2 tree by its own PRE-REGISTERED rule -- three
         kinds: MAX_SEPARATION (the bin where two curves are furthest apart),
         FIRST_KNEE (where the SS slope first exceeds its own opening slope by
         the frozen factor) and UNPACED (the top of each row's ladder) -- and
         this runner re-runs them at nine reps with both counter passes.  The
         points are chosen by the reducer, never by hand (ds section 4.4).

         Two conversions happen here, both deliberate and both recorded in the
         manifest.  First, the reducer's table names a BIN, i.e. an ACHIEVED
         GB/s, because the figure is plotted against achieved service and never
         against offered load; phase 3 has to command something, so a landmark
         becomes `frac = x_median_gbps / ceiling_gbps_<loc>` SNAPPED to the
         nearest fraction on this campaign's ladder.  The snap matters: the
         reducer derives its bin edges from `frac x ceiling`, so an off-ladder
         fraction could land the nine new reps in a NEIGHBOURING bin and
         densify a different point than the one that was selected.  Second, a
         MAX_SEPARATION row names one arm (`loc_rel = SS`) and its partner in
         the `key` column (`SS-DS`); this runner densifies BOTH arms, because a
         separation is a distance between two curves and leaving the other arm
         at five reps would leave the half it is measured against undersampled.

         The table is therefore not three rows -- UNPACED emits one per
         placement -- so the `(loc_rel, rung)` pairs are de-duplicated and
         `--max-landmarks` bounds the rig time.  If the reducer is absent, or
         produces no landmarks, phase 3 says so and is skipped rather than
         guessing a point.

WHAT THIS RUNNER GUARDS BEFORE IT TOUCHES ANYTHING
--------------------------------------------------
In this order, each one a hard REFUSAL rather than a warning:

  1. `bin/cha_imc_bottleneck_probe` is built.
  2. euid 0 -- the probe needs /dev/cpu/*/msr, /proc/self/pagemap and mlock.
     It never opens the BAR and never drives the FPGA (ds section 9).
  3. No other probe is live.  The CHA/M2M/iMC PMON is a singleton on this box
     (`plat_cha_program()` rewrites all 64 boxes on BOTH sockets), so "I will
     use another CHA" is not isolation.  `comm` is 15 bytes, so the patterns
     matched here are the TRUNCATED names, not the full ones.
  4. An flock on `log/cha_imc_bottleneck/.rig.lock`, waiting rather than failing.
  5. MSR 0x1a4 is UNIFORM across every online cpu.  A split machine means some
     cores prefetch and some do not, which makes every rate depend on which
     core a worker landed on; the usual cause is a probe that died before its
     per-core atexit restore ran.  The offending cpus are named.
  6. The PA -> imc_box model.  `<mapping-run>/imc_model.json` is read,
     `formula.terms` is converted into the `--imc-terms "b1|b2"` string the C
     probe takes, and the result must equal the ds section 3.1 set
     `8,14,22|8,11,17,25`.  A term set for box bit 0 is refused outright: this
     rig has four of eight controllers populated, box-index bit 0 is always 0,
     and a machine where it is not needs a different interleave model and a
     schema bump, not a wider default.
  7. The free hugepage inventory of the home node, both 1 GiB and 2 MiB.  When
     the requested `--arena-mib` does not fit, the exact sysfs command that
     would reserve the shortfall is PRINTED and the run REFUSES.  This runner
     never writes that file, never drops caches and never compacts a node.

The whole campaign is bracketed by the global MSR 0x1a4 prefetch bracket
(`python/lib/prefetch_msr.py`), because a per-process bracket would make each
probe read 0x2f as its own as-found value and restore the wrong thing.  The
as-found value is restored on every exit path -- normal, refused, Ctrl-C and
SIGTERM -- verified by re-reading, and the mismatch list goes in the manifest.
Restore writes the AS-FOUND value, never a constant: this host reads back 0x20.

Usage
-----
    # the whole campaign, defaults straight from the ds
    sudo python3 python/experiments/cha_imc_bottleneck/run_cha_imc_bottleneck.py \
        --out-dir log/cha_imc_bottleneck/campaign_$(date +%Y%m%d_%H%M) --phases 0,1,2,3

    # construction smoke only, on one placement pair, with a smaller arena
    sudo python3 python/experiments/cha_imc_bottleneck/run_cha_imc_bottleneck.py \
        --phases 0 --rows SS,SD --arena-mib 1024 --samples 128

    # what it would do: no root, no hardware, no lock (make check runs this shape)
    python3 python/experiments/cha_imc_bottleneck/run_cha_imc_bottleneck.py --dry-run --phases 0,1,2,3

Output: log/cha_imc_bottleneck/campaign_<ts>/
            manifest.json          this runner's campaign record
            console.log            everything printed below, verbatim
            phase0_smoke/          one probe run dir: manifest.json, result.csv,
            phase1_ceiling/          raw/cell.<seq>.<pass>.log,
            phase2_ladder/           raw/samples.<seq>.txt.gz, raw/imc_vectors.csv,
            phase3_lm<k>_<loc>_<rung>/  raw/pool_windows.csv, report.txt
"""

import argparse
import csv
import errno
import fcntl
import io
import json
import os
import re
import shlex
import signal
import subprocess
import sys
import time

REPO = os.path.abspath(os.path.join(os.path.dirname(__file__), "..", "..", ".."))
sys.path.insert(0, os.path.join(REPO, "python", "lib"))
from prefetch_msr import PrefetchBracket            # noqa: E402

RUNNER = "python/experiments/cha_imc_bottleneck/run_cha_imc_bottleneck.py"
BIN = os.path.join(REPO, "bin", "cha_imc_bottleneck_probe")
REDUCER = os.path.join(REPO, "python", "experiments", "cha_imc_bottleneck",
                       "reduce_cha_imc_bottleneck.py")
LOG_ROOT = os.path.join(REPO, "log", "cha_imc_bottleneck")
RIG_LOCK = os.path.join(LOG_ROOT, ".rig.lock")

# --- the matrix, ds section 2 and 4.3 --------------------------------------
ALL_ROWS = ["SS", "SD", "DS", "DD"]
DS_RUNGS = "parked,0.125,0.25,0.5,0.75,0.9,1.0,unpaced"
SMOKE_RUNGS = "parked,unpaced"
PASSES = ("base", "queue", "both")

# --- the PA -> imc_box model, ds section 3.1 verbatim -----------------------
# Mirrored in src/experiments/cha_imc_bottleneck/gd_map.h as GD_MAP_TERMS_DS.  The
# two must agree or G_IMC_MODEL fails and the run stops (plan section 7).
DS_IMC_TERMS = "8,14,22|8,11,17,25"
MODEL_BOX_BITS = 3                  # bit 0 carried, and must stay term-free

# --- defaults that match the C probe's own defaults -------------------------
DEFAULT_MAPPING_RUN = os.path.join(REPO, "log", "imc_pa_mapping", "20260901_040113")
DEFAULT_HOME_NODE = 0
DEFAULT_PROBE_CPU = 36              # requester socket (socket 1)
DEFAULT_CLASS_CPU = 4               # home socket, for the classifier + CHA hammer
DEFAULT_PRESS_CPUS = "37-52"
DEFAULT_CHA_X = 15
DEFAULT_IMC_BOX_M = 2
DEFAULT_ARENA_MIB = 2048
DEFAULT_SAMPLES = 256
DEFAULT_HOPS = 16
DEFAULT_POOL_PAGE = "1G"

# reps per phase.  --reps moves the FORMAL ladder only; the other three have
# their own flags so a smoke run cannot quietly change the formal count.
DEFAULT_SMOKE_REPS = 3
DEFAULT_CALIB_REPS = 3
DEFAULT_LADDER_REPS = 5
DEFAULT_LANDMARK_REPS = 9

PAGE_KB = {"1G": 1048576, "2M": 2048}

# The rig gate patterns.  `comm` is 15 BYTES on Linux, so `home_interf_probe`
# prints as `home_interf_pro` and a full-name pattern matches NOTHING.  These
# are substrings of the TRUNCATED comm, which is why none of them is longer
# than 15 characters.
PROBE_COMMS = (
    "home_interf_pro",     # home_interf_probe
    "cha_imc_bottl",       # cha_imc_bottleneck_probe
    "gdir_dram_bwla",      # pre-migration binary, still a rig conflict
    "device_bw_lat_",      # device_bw_lat_probe
    "coh_runner",
    "host_bw_lat_pro",     # host_bw_lat_probe
    "tgen_test",
    "imc_pa_map_prob",     # imc_pa_map_probe
)


# ------------------------------------------------------------------ pure --

def parse_phases(spec):
    """"0,1,2,3" -> [0, 1, 2, 3], sorted and de-duplicated.  PURE."""
    out = []
    for tok in str(spec).split(","):
        tok = tok.strip()
        if not tok:
            continue
        if tok not in ("0", "1", "2", "3"):
            raise SystemExit("REFUSED: unknown phase %r -- phases are 0,1,2,3" % tok)
        v = int(tok)
        if v not in out:
            out.append(v)
    if not out:
        raise SystemExit("REFUSED: --phases selected nothing")
    return sorted(out)


def parse_rows(spec):
    """"all" or a comma list of loc_rel names -> list in ALL_ROWS order.  PURE."""
    spec = (spec or "").strip()
    if spec in ("", "all"):
        return list(ALL_ROWS)
    want = [s.strip().upper() for s in spec.split(",") if s.strip()]
    bad = [w for w in want if w not in ALL_ROWS]
    if bad:
        raise SystemExit("REFUSED: unknown loc_rel %s -- the four are %s"
                         % (",".join(bad), ",".join(ALL_ROWS)))
    return [r for r in ALL_ROWS if r in want]


def rung_token(v):
    """A landmark rung from the reducer -> the token gd_rung_parse() takes.

    The C side spells the two sentinels as the negative fractions
    GD_RUNG_PARKED = -2.0 and GD_RUNG_UNPACED = -1.0, so a CSV that carries
    `pressure_target_frac` verbatim hands back a number, not a name.  PURE.
    """
    if isinstance(v, str):
        s = v.strip()
        if s.lower() in ("parked", "unpaced"):
            return s.lower()
        try:
            v = float(s)
        except ValueError:
            raise SystemExit("REFUSED: unreadable landmark rung %r" % v)
    v = float(v)
    if abs(v - (-2.0)) < 1e-9:
        return "parked"
    if abs(v - (-1.0)) < 1e-9:
        return "unpaced"
    if v < 0.0:
        raise SystemExit("REFUSED: negative landmark rung %g is neither "
                         "sentinel (-2 parked, -1 unpaced)" % v)
    return "%g" % v


def imc_terms_from_formula(terms, expect=DS_IMC_TERMS):
    """`formula.terms` from imc_model.json -> the --imc-terms "b1|b2" string.

    @terms: a list of {"box_bit": k, "pa_bits": [...]} as fit_imc_map.py writes
            it.  Box bit 0 must carry NO pa_bits: four of eight controllers are
            populated here, so the box index only ever uses bits 1 and 2.  A
            model that needs bit 0 is a different interleave and needs a schema
            bump (GD_SCHEMA_VERSION), not a wider parser.
    @expect: the ds section 3.1 set the C probe compiles in.  None disables the
            comparison, which only the selftest does.

    Returns the "b1|b2" string.  Raises SystemExit on any disagreement, and
    prints BOTH sets so the operator can see which one moved.  PURE.
    """
    if not isinstance(terms, list) or not terms:
        raise SystemExit("REFUSED: imc_model.json formula.terms is empty or "
                         "not a list -- this is not a fitted model")
    by_bit = {}
    for t in terms:
        try:
            k = int(t["box_bit"])
            bits = [int(b) for b in t.get("pa_bits", [])]
        except (KeyError, TypeError, ValueError):
            raise SystemExit("REFUSED: malformed formula.terms entry %r" % (t,))
        if k in by_bit:
            raise SystemExit("REFUSED: formula.terms names box bit %d twice" % k)
        by_bit[k] = sorted(set(bits))
    missing = [k for k in range(MODEL_BOX_BITS) if k not in by_bit]
    if missing:
        raise SystemExit("REFUSED: formula.terms has no entry for box bit(s) %s"
                         % ",".join(str(k) for k in missing))
    extra = [k for k in by_bit if k >= MODEL_BOX_BITS]
    if extra:
        raise SystemExit(
            "REFUSED: formula.terms carries box bit(s) %s beyond the %d this "
            "experiment models.  More than 8 controllers is a different "
            "interleave: bump GD_SCHEMA_VERSION and revise ds section 3.1 "
            "first." % (",".join(str(k) for k in sorted(extra)), MODEL_BOX_BITS))
    if by_bit[0]:
        raise SystemExit(
            "REFUSED: box index bit 0 has PA terms %s.\n"
            "  On this rig four of eight controllers are populated, so box bit "
            "0 is always 0 and gd_map refuses a term set for it "
            "(GD_MAP_BOXBITS / gd_map.h).\n"
            "  A mapping run where bit 0 moves is a DIFFERENT interleave.  Do "
            "not widen the parser: revise ds section 3.1 and bump "
            "GD_SCHEMA_VERSION." % ",".join(str(b) for b in by_bit[0]))
    got = "|".join(",".join(str(b) for b in by_bit[k]) for k in (1, 2))
    if expect is not None and got != expect:
        raise SystemExit(
            "REFUSED: the mapping run's XOR terms are not the ds section 3.1 "
            "set.\n"
            "  imc_model.json : %s\n"
            "  ds / gd_map.h  : %s\n"
            "  The C probe compiles in the ds set and G_IMC_MODEL stops the "
            "run when the two disagree.  Re-fit, or revise ds section 3.1 and "
            "bump GD_SCHEMA_VERSION -- never pass --imc-terms to paper over "
            "it." % (got, expect))
    return got


def foreign_probes(ps_text, self_pids=()):
    """The lines of `ps -eo pid,comm,args` that are another live probe.  PURE.

    Matches the TRUNCATED comm (PROBE_COMMS), not the args, so a `grep` for a
    probe name is not mistaken for the probe.  A `--dry-run` invocation touches
    no hardware -- `make check` runs a dozen -- so it does not count, and
    neither does this runner's own process tree.
    """
    hits = []
    for line in ps_text.splitlines()[1:]:
        parts = line.split(None, 2)
        if len(parts) < 2 or not parts[0].isdigit():
            continue
        pid, comm = int(parts[0]), parts[1]
        args = parts[2] if len(parts) > 2 else ""
        if pid in tuple(self_pids):
            continue
        if "--dry-run" in args or RUNNER in args or "run_cha_imc_bottleneck" in args:
            continue
        if not any(p in comm for p in PROBE_COMMS):
            continue
        hits.append(line.strip())
    return hits


def hugepage_shortfall(inventory, page, arena_mib):
    """How many more pages of @page the home node needs.  0 = it fits.  PURE."""
    kb = PAGE_KB[page]
    need = (int(arena_mib) * 1024 + kb - 1) // kb
    free = int(inventory.get(page, {}).get("free", 0))
    return need, max(0, need - free)


def build_steps(cfg):
    """The phase plan: one dict per probe invocation, in run order.  PURE.

    Phase 3 expands to one step per landmark at RUNTIME (the reducer picks
    them), so here it is a single placeholder with kind "landmarks".
    """
    steps = []
    for ph in cfg["phases"]:
        if ph == 0:
            steps.append({
                "phase": 0, "kind": "probe", "name": "phase0_smoke",
                "rows": list(ALL_ROWS),          # ds 4.1: ALL four, always
                "rungs": SMOKE_RUNGS,
                "reps": cfg["smoke_reps"],
                "pass": "both",                  # plan 1: Phase 0 tier
                "no_calib": True,                # the ladder has no fractions
                "needs_ceilings": False,
                "provides_ceilings": False,
            })
        elif ph == 1:
            steps.append({
                "phase": 1, "kind": "probe", "name": "phase1_ceiling",
                "rows": list(cfg["rows"]),
                "rungs": "unpaced",
                "reps": cfg["calib_reps"],
                "pass": "base",
                "no_calib": False,               # this IS the calibration
                "needs_ceilings": False,
                "provides_ceilings": True,
            })
        elif ph == 2:
            steps.append({
                "phase": 2, "kind": "probe", "name": "phase2_ladder",
                "rows": list(cfg["rows"]),
                "rungs": cfg["rungs"],
                "reps": cfg["ladder_reps"],
                "pass": cfg["pass"],
                "no_calib": True,                # ceilings come from phase 1
                "needs_ceilings": True,
                "provides_ceilings": False,
            })
        elif ph == 3:
            steps.append({
                "phase": 3, "kind": "landmarks", "name": "phase3_landmarks",
                "rows": list(cfg["rows"]),
                "rungs": None,                   # the reducer picks them
                "reps": cfg["landmark_reps"],
                "pass": "both",                  # plan 1: landmark tier
                "no_calib": True,
                "needs_ceilings": True,
                "provides_ceilings": False,
            })
    return steps


def probe_argv(cfg, step, out_dir, ceilings=None, rows=None, rungs=None):
    """The exact `bin/cha_imc_bottleneck_probe` command line for one step.  PURE."""
    rows = rows if rows is not None else step["rows"]
    rungs = rungs if rungs is not None else step["rungs"]
    argv = [
        BIN,
        "--out-dir", out_dir,
        "--label", step["name"],
        "--rows", ",".join(rows),
        "--rungs", rungs,
        "--reps", str(step["reps"]),
        "--pass", step["pass"],
        "--mapping-json", os.path.join(cfg["mapping_run"], "mapping.json"),
        "--reach-csv", os.path.join(cfg["mapping_run"], "reachability.csv"),
        "--imc-terms", cfg["imc_terms"],
        "--home-node", str(cfg["home_node"]),
        "--pool-page", cfg["pool_page"],
        "--arena-mib", str(cfg["arena_mib"]),
        "--samples", str(cfg["samples"]),
        "--hops", str(cfg["hops"]),
        "--probe-cpu", str(cfg["probe_cpu"]),
        "--press-cpus", cfg["press_cpus"],
        "--class-cpu", str(cfg["class_cpu"]),
        "--cha-x", str(cfg["cha_x"]),
        "--imc-box-m", str(cfg["imc_box_m"]),
        "--calib-reps", str(cfg["calib_reps"]),
    ]
    if step["no_calib"]:
        argv.append("--no-calib")
    if step["needs_ceilings"]:
        # Only rows that HAVE a measured ceiling.  A phase-3 `unpaced` landmark
        # is runnable with no ceiling at all -- the probe only needs one to turn
        # a fraction rung into a rate -- so a missing entry is dropped here
        # rather than crashing the step that does not need it.
        have = [r for r in rows if (ceilings or {}).get(r, 0.0) > 0.0]
        if have:
            argv += ["--ceiling-gbps",
                     ",".join("%s=%.6g" % (r, ceilings[r]) for r in have)]
    return argv


# ------------------------------------------------------------ the gates --

def gate_binary():
    if not os.path.exists(BIN):
        raise SystemExit("REFUSED: %s is not built -- run "
                         "`make cha_imc_bottleneck_probe`" % BIN)


def gate_root():
    if os.geteuid() != 0:
        raise SystemExit("REFUSED: needs root (/dev/cpu/*/msr for the PMON and "
                         "the 0x1a4 bracket, /proc/self/pagemap for the PA of "
                         "every pool line, mlock for the arena).")


def gate_no_other_probe():
    """One experiment at a time.  The CHA/M2M/iMC PMON is a singleton."""
    try:
        out = subprocess.run(["ps", "-eo", "pid,comm,args"],
                             capture_output=True, text=True, timeout=20).stdout
    except Exception as e:                                    # noqa: BLE001
        raise SystemExit("REFUSED: cannot run ps to check for a foreign probe "
                         "(%s).  The PMON is a singleton; running blind can "
                         "wedge the rig." % e)
    hits = foreign_probes(out, self_pids=(os.getpid(), os.getppid()))
    if hits:
        raise SystemExit(
            "REFUSED: another probe is live.  plat_cha_program() rewrites all "
            "64 CHA boxes on BOTH sockets, so a second driver silently "
            "reprograms this one's counters:\n  " + "\n  ".join(hits[:8]))


def acquire_rig_lock():
    """flock log/cha_imc_bottleneck/.rig.lock, WAITING rather than failing."""
    os.makedirs(LOG_ROOT, exist_ok=True)
    try:
        fd = os.open(RIG_LOCK, os.O_CREAT | os.O_RDWR, 0o664)
    except OSError as e:
        raise SystemExit("REFUSED: cannot create %s (%s)" % (RIG_LOCK, e))
    try:
        fcntl.flock(fd, fcntl.LOCK_EX | fcntl.LOCK_NB)
    except OSError as e:
        if e.errno not in (errno.EACCES, errno.EAGAIN):
            raise
        print("[rig] another campaign holds %s -- waiting" % RIG_LOCK)
        fcntl.flock(fd, fcntl.LOCK_EX)
    print("[rig] lock acquired (pid %d)" % os.getpid())
    return fd


def gate_msr_uniform(pf):
    """A split 0x1a4 invalidates the run before it starts.

    Some cores prefetch and some do not, so an achieved rate depends on WHICH
    core a worker landed on and the rung axis stops meaning offered load.  The
    shell equivalent of this check is `rdmsr -a 0x1a4 | sort -u`; the read here
    goes straight at /dev/cpu/*/msr so it cannot fail for want of msr-tools.
    """
    distinct = sorted(set(pf.saved.values()))
    if len(distinct) <= 1:
        return
    by_val = {}
    for cpu, v in pf.saved.items():
        by_val.setdefault(v, []).append(cpu)
    lines = ["  0x%x on %d cpu(s): %s" % (v, len(by_val[v]), sorted(by_val[v])[:24])
             for v in distinct]
    raise SystemExit(
        "REFUSED: MSR 0x1a4 is not uniform across the machine --\n"
        + "\n".join(lines)
        + "\n  A run taken on a split machine cannot be compared with "
          "anything.\n  The usual cause is a probe that died before its "
          "per-core atexit restore ran, which leaves exactly that probe's "
          "cpu list at 0x2f.\n  This host's baseline is 0x20.  Check that no "
          "live probe owns those cores, then repair with "
          "--repair-1a4 0x20.")


def load_imc_model(mapping_run):
    """Read <mapping-run>/imc_model.json -> (imc_terms, mapping_epoch, model).

    Also checks the two sibling artifacts the probe is about to be pointed at,
    because a missing reachability.csv is a much clearer failure here than
    twenty minutes into a pool build.
    """
    path = os.path.join(mapping_run, "imc_model.json")
    for need in (path,
                 os.path.join(mapping_run, "mapping.json"),
                 os.path.join(mapping_run, "reachability.csv")):
        if not os.path.exists(need):
            raise SystemExit("REFUSED: %s is missing -- --mapping-run must be a "
                             "completed log/imc_pa_mapping/<run> directory"
                             % need)
    with open(path) as f:
        model = json.load(f)
    terms = imc_terms_from_formula(model.get("formula", {}).get("terms"))
    epoch = model.get("mapping_epoch")
    if not epoch:
        raise SystemExit("REFUSED: %s has no mapping_epoch -- G_MAP_EPOCH has "
                         "nothing to check the pool against" % path)
    if not model.get("holdout", {}).get("passed", False):
        raise SystemExit("REFUSED: %s records a FAILED cross-window holdout.  "
                         "The model does not transfer between physical "
                         "windows, so every pool built from it is unlabelled."
                         % path)
    return terms, epoch, model


def read_hugepages(node):
    """{"1G": {"free": n, "nr": n, "path": ...}, "2M": {...}} for one node."""
    inv = {}
    for name, kb in PAGE_KB.items():
        base = ("/sys/devices/system/node/node%d/hugepages/hugepages-%dkB"
                % (node, kb))
        rec = {"path": base, "free": None, "nr": None}
        for key in ("free", "nr"):
            try:
                with open(os.path.join(base, "%s_hugepages" % key)) as f:
                    rec[key] = int(f.read().strip())
            except OSError:
                pass
        inv[name] = rec
    return inv


def gate_hugepages(node, page, arena_mib, inventory):
    """Report the inventory; refuse (with the reservation command) if it is short.

    This function NEVER writes nr_hugepages.  Reserving pages moves memory away
    from whatever else is running on this box, and that is the operator's call,
    not a campaign runner's.
    """
    print("[hugepages] node %d free inventory:" % node)
    for name in ("1G", "2M"):
        rec = inventory[name]
        free, nr = rec["free"], rec["nr"]
        if free is None:
            print("  %-3s  (no sysfs node -- %s)" % (name, rec["path"]))
            continue
        print("  %-3s  free %4d / nr %4d  = %7.1f MiB free"
              % (name, free, nr if nr is not None else -1,
                 free * PAGE_KB[name] / 1024.0))
    need, short = hugepage_shortfall(inventory, page, arena_mib)
    if short == 0:
        print("[hugepages] --arena-mib %d needs %d x %s: it fits"
              % (arena_mib, need, page))
        return
    rec = inventory[page]
    nr = rec["nr"] if rec["nr"] is not None else 0
    raise SystemExit(
        "REFUSED: --arena-mib %d needs %d x %s pages on node %d and only %s "
        "are free.\n"
        "  A (cha_id, imc_box) bucket is 1/64 of the arena here -- a CHA "
        "reaches two of the four controllers -- so a short arena wraps the "
        "pool inside a window and G_NO_REUSE fires on every cell.\n"
        "  Reserve them yourself (this runner never writes that file):\n"
        "    echo %d | sudo tee %s/nr_hugepages\n"
        "  or lower --arena-mib.  Nothing here drops caches or compacts a node."
        % (arena_mib, need, page, node,
           rec["free"] if rec["free"] is not None else "0",
           nr + short, rec["path"]))


# ------------------------------------------------------------- landmarks --
#
# reduce_cha_imc_bottleneck.py owns the pre-registered selection rule (ds section 4.4)
# and prints its answer as a CSV table on stdout under `--landmarks`, with the
# columns
#
#   landmark, key, loc_rel, bin_index, bin_center_gbps, x_median_gbps,
#   delta_p50_ns, value, n_reps, note
#
# THAT TABLE NAMES A BIN, NOT A RUNG.  Its x is an ACHIEVED bandwidth, because
# the whole figure is plotted against achieved service and never against
# offered load.  Phase 3 has to command something, so this runner converts each
# landmark back into the ladder rung whose bin it sits in:
#
#   UNPACED         -> the `unpaced` rung, directly.
#   anything else   -> frac = x_median_gbps / ceiling_gbps_<loc>, SNAPPED to the
#                      nearest fraction on this campaign's own ladder.
#
# The snap is not a rounding convenience.  The reducer derives its bin edges
# from `frac x ceiling` (bin_edges()), so a re-run at a fraction that is NOT on
# the ladder could land in a neighbouring bin and the nine extra reps would
# then densify a different point than the one that was selected.
#
# A MAX_SEPARATION row carries loc_rel = SS and a key like "SS-DS".  A
# separation is a distance between TWO curves, so this runner densifies both
# arms at that bin.  ds section 4.4 says the three landmark kinds each get 9
# reps; densifying only the SS arm would leave the other half of the comparison
# at 5, which is the half the separation is measured against.  The expansion is
# recorded in the manifest as part of the landmark list.
#
# The number of ROWS is therefore not three: UNPACED emits one row per
# placement.  The (loc_rel, rung) pairs are de-duplicated below, and
# --max-landmarks bounds the rig time.

_LM_LOC_COLS = ("loc_rel", "loc", "placement")
_LM_RUNG_COLS = ("pressure_target_frac", "rung", "target_frac", "frac")
_LM_X_COLS = ("x_median_gbps", "bin_center_gbps", "achieved_gbps")
_LM_KEY_RE = re.compile(r"^(SS|SD|DS|DD)-(SS|SD|DS|DD)$", re.IGNORECASE)


def parse_ladder(rungs_spec):
    """"parked,0.125,...,unpaced" -> [(token, fraction)] for the PACED rungs.

    The two sentinels are dropped: they are not fractions of anything, so a
    landmark can never snap onto them.  PURE.
    """
    out = []
    for tok in str(rungs_spec).split(","):
        tok = tok.strip()
        if not tok or tok.lower() in ("parked", "unpaced"):
            continue
        try:
            v = float(tok)
        except ValueError:
            raise SystemExit("REFUSED: unreadable rung %r in --rungs" % tok)
        if v <= 0.0:
            raise SystemExit("REFUSED: rung %r must be a positive fraction of "
                             "the ceiling" % tok)
        out.append((tok, v))
    return out


def snap_to_ladder(frac, ladder):
    """The ladder token closest to @frac.  None when the ladder is empty.  PURE."""
    if not ladder:
        return None
    return min(ladder, key=lambda t: abs(t[1] - frac))[0]


def read_landmark_rows(text):
    """The reducer's `--landmarks` CSV -> a list of dicts, in file order.  PURE.

    An unreadable header is an ERROR, never an empty list: silently producing
    zero landmarks would look exactly like "phase 2 had nothing clean", which
    is a completely different fact about the run.
    """
    if not text.strip():
        return []
    # csv.DictReader, not a split(","): the reducer's `note` column is a
    # sentence and is QUOTED, so a hand-rolled split shifts every field after
    # the first comma inside it.
    rd = csv.DictReader(io.StringIO(text))
    header = [h.strip() for h in (rd.fieldnames or [])]
    if not any(h in _LM_LOC_COLS for h in header):
        raise SystemExit(
            "REFUSED: the landmark table header %r has no placement column "
            "(%s).  Do not guess: reconcile this runner with "
            "reduce_cha_imc_bottleneck.py's LANDMARK_COLS."
            % (header, "/".join(_LM_LOC_COLS)))
    rows = []
    for rec in rd:
        rows.append({(k or "").strip(): (v or "").strip()
                     for k, v in rec.items() if k is not None})
    return rows


def landmark_pairs(rows, ceilings, ladder, say=print):
    """The reducer's landmark rows -> the (loc_rel, rung) pairs to re-run.  PURE
    apart from @say, which only reports what was dropped and why."""
    pairs = []

    def add(loc, rung):
        if (loc, rung) not in pairs:
            pairs.append((loc, rung))

    for r in rows:
        loc = ""
        for c in _LM_LOC_COLS:
            if r.get(c):
                loc = r[c].strip().upper()
                break
        if loc not in ALL_ROWS:
            continue
        kind = (r.get("landmark") or "").strip().upper()
        arms = [loc]
        m = _LM_KEY_RE.match((r.get("key") or "").strip())
        if m:
            arms = [m.group(1).upper(), m.group(2).upper()]

        if kind == "UNPACED":
            for a in arms:
                add(a, "unpaced")
            continue

        rung = None
        for c in _LM_RUNG_COLS:                 # an explicit rung wins outright
            if r.get(c) not in (None, ""):
                rung = rung_token(r[c])
                break
        if rung is not None:
            for a in arms:
                add(a, rung)
            continue

        x = None
        for c in _LM_X_COLS:
            try:
                x = float(r[c])
                break
            except (KeyError, TypeError, ValueError):
                continue
        if x is None:
            say("[phase3] landmark %s/%s has no achieved-x column -- skipped"
                % (kind or "?", loc))
            continue
        for a in arms:
            c = ceilings.get(a, 0.0)
            if c <= 0:
                say("[phase3] landmark %s at %.3f GB/s: no ceiling for %s in "
                    "this campaign, so it cannot be turned back into a rung -- "
                    "skipped" % (kind or "?", x, a))
                continue
            tok = snap_to_ladder(x / c, ladder)
            if tok is None:
                say("[phase3] landmark %s: the ladder has no paced rung to "
                    "snap onto -- skipped" % (kind or "?"))
                continue
            add(a, tok)
    return pairs


def find_landmarks(phase2_dir, ceilings, ladder, log_fh):
    """Run the reducer's --landmarks pass and read back its (loc, rung) pairs.

    Returns (pairs, source).  An empty list is a legitimate outcome and is
    reported, never treated as an error.
    """
    if not os.path.exists(REDUCER):
        print("[phase3] %s does not exist -- no landmarks, phase 3 skipped"
              % REDUCER)
        return [], "reducer-missing"
    argv = [sys.executable, REDUCER, phase2_dir, "--landmarks"]
    print("[phase3] %s" % shlex.join(argv))
    p = subprocess.run(argv, capture_output=True, text=True)
    log_fh.write("\n=== reduce --landmarks ===\n%s\n%s\n"
                 % (p.stderr or "", p.stdout or ""))
    log_fh.flush()
    if p.returncode == 1:
        # rc 1 is the reducer's "some cells were rejected by a gate" verdict,
        # not a crash.  Phase 2 rejecting cells is ordinary; it is exactly what
        # the gates are for, and the surviving cells still carry landmarks.
        print("[phase3] reducer rc=1 (cells were gate-rejected) -- continuing; "
              "read its report before trusting the densified points")
    elif p.returncode != 0:
        print("[phase3] reducer exited rc=%d -- no landmarks, phase 3 skipped"
              % p.returncode)
        return [], "reducer-rc-%d" % p.returncode

    rows, src = [], None
    if (p.stdout or "").strip():
        rows, src = read_landmark_rows(p.stdout), "reducer stdout"
    if not rows:
        csv_path = os.path.join(phase2_dir, "data", "landmarks.csv")
        if os.path.exists(csv_path):
            with open(csv_path) as f:
                rows, src = read_landmark_rows(f.read()), csv_path
    if not rows:
        print("[phase3] the reducer produced NO landmarks -- phase 3 skipped.  "
              "That normally means phase 2 left too few gate-clean cells to "
              "pick from; read its report.txt before re-running.")
        return [], "no-landmarks"
    pairs = landmark_pairs(rows, ceilings, ladder)
    if not pairs:
        print("[phase3] %d landmark row(s) but none could be turned into a "
              "runnable (loc_rel, rung) pair -- phase 3 skipped" % len(rows))
        return [], "no-runnable-pairs"
    return pairs, src


# ------------------------------------------------------------------ main --

def read_ceilings(run_dir, rows):
    """Lift `ceiling_gbps_<LOC>` out of a probe run's own manifest.json.

    The probe measures a placement's ceiling as the median of its unpaced
    calibration cells and records it there; this is the only place the number
    exists, and it is deliberately NOT in any spec (ds section 4.2).
    """
    path = os.path.join(run_dir, "manifest.json")
    try:
        with open(path) as f:
            m = json.load(f)
    except (OSError, ValueError) as e:
        print("[phase1] cannot read %s (%s) -- no ceilings" % (path, e))
        return {}
    out = {}
    for r in rows:
        v = m.get("ceiling_gbps_%s" % r)
        try:
            v = float(v)
        except (TypeError, ValueError):
            continue
        if v > 0:
            out[r] = v
    return out


def selftest():
    """Pure checks: no root, no hardware, no lock.  `make check` runs this."""
    fails = []

    def check(c, msg):
        if not c:
            fails.append(msg)

    def refuses(fn, msg):
        try:
            fn()
        except SystemExit:
            return
        fails.append(msg)

    # --- the phase plan builder ------------------------------------------
    cfg = {
        "phases": [0, 1, 2, 3], "rows": ["SS", "SD"], "rungs": DS_RUNGS,
        "pass": "base", "smoke_reps": DEFAULT_SMOKE_REPS,
        "calib_reps": DEFAULT_CALIB_REPS, "ladder_reps": DEFAULT_LADDER_REPS,
        "landmark_reps": DEFAULT_LANDMARK_REPS,
        "mapping_run": "/nowhere", "imc_terms": DS_IMC_TERMS,
        "home_node": 0, "pool_page": "1G", "arena_mib": 2048,
        "samples": 256, "hops": 16, "probe_cpu": 36, "press_cpus": "37-52",
        "class_cpu": 4, "cha_x": 15, "imc_box_m": 2,
    }
    steps = build_steps(cfg)
    check([s["phase"] for s in steps] == [0, 1, 2, 3],
          "build_steps must emit the phases in run order")
    s0, s1, s2, s3 = steps
    check(s0["rows"] == ALL_ROWS,
          "phase 0 runs ALL FOUR placements even when --rows narrows the rest")
    check(s0["rungs"] == SMOKE_RUNGS and s0["reps"] == 3 and s0["pass"] == "both",
          "phase 0 is --rungs parked,unpaced --reps 3 --pass both")
    check(s0["no_calib"] and not s0["needs_ceilings"],
          "phase 0 has no fraction rung, so it must not calibrate")
    check(s1["rungs"] == "unpaced" and s1["reps"] == cfg["calib_reps"]
          and not s1["no_calib"] and s1["provides_ceilings"],
          "phase 1 is the unpaced calibration run and it PROVIDES the ceilings")
    check(s2["rungs"] == DS_RUNGS and s2["reps"] == 5 and s2["needs_ceilings"]
          and s2["no_calib"],
          "phase 2 is the full ladder at 5 reps, with phase 1's ceilings and "
          "no re-calibration")
    check(s3["kind"] == "landmarks" and s3["reps"] == 9 and s3["pass"] == "both",
          "phase 3 is the landmark tier: 9 reps, both counter passes")
    check(s2["rows"] == ["SS", "SD"], "phase 2 honours --rows")
    check([s["phase"] for s in build_steps(dict(cfg, phases=[2]))] == [2],
          "a phase subset must build only that phase")
    check(parse_phases("2,0,2") == [0, 2], "parse_phases sorts and de-duplicates")
    refuses(lambda: parse_phases("4"), "phase 4 must be refused")
    check(parse_rows("all") == ALL_ROWS and parse_rows("dd,ss") == ["SS", "DD"],
          "parse_rows accepts `all` and normalises case and order")
    refuses(lambda: parse_rows("SX"), "an unknown loc_rel must be refused")

    # the argv the probe actually receives
    av = probe_argv(cfg, s2, "/tmp/x", ceilings={"SS": 12.5, "SD": 11.0})
    check("--no-calib" in av, "phase 2 must pass --no-calib")
    check(av[av.index("--ceiling-gbps") + 1] == "SS=12.5,SD=11",
          "the ceiling string must name every row of the step, in row order")
    check(av[av.index("--imc-terms") + 1] == DS_IMC_TERMS,
          "the resolved imc terms must reach the probe")
    check("--ceiling-gbps" not in probe_argv(cfg, s1, "/tmp/x"),
          "phase 1 has no ceiling to pass -- it measures one")
    check("--ceiling-gbps" not in probe_argv(cfg, s3, "/tmp/x", ceilings={},
                                             rows=["DD"], rungs="unpaced"),
          "an unpaced landmark with no ceiling must still build a command "
          "line: the probe only needs a ceiling to turn a FRACTION into a rate")
    av3 = probe_argv(cfg, s3, "/tmp/x", ceilings={"SS": 12.5, "DD": 0.0},
                     rows=["SS"], rungs="0.5")
    check(av3[av3.index("--ceiling-gbps") + 1] == "SS=12.5",
          "a landmark step names only its own placement's ceiling")

    # --- the imc-terms conversion ----------------------------------------
    good = [{"box_bit": 0, "pa_bits": []},
            {"box_bit": 1, "pa_bits": [8, 14, 22]},
            {"box_bit": 2, "pa_bits": [8, 11, 17, 25]}]
    check(imc_terms_from_formula(good) == DS_IMC_TERMS,
          "the ds formula must convert to %r" % DS_IMC_TERMS)
    shuffled = [good[2], good[0], {"box_bit": 1, "pa_bits": [22, 8, 14]}]
    check(imc_terms_from_formula(shuffled) == DS_IMC_TERMS,
          "term order in the json must not change the string")
    refuses(lambda: imc_terms_from_formula(
        [{"box_bit": 0, "pa_bits": [6]}] + good[1:]),
        "a term set for box bit 0 must be REFUSED, not widened")
    refuses(lambda: imc_terms_from_formula(
        [good[0], {"box_bit": 1, "pa_bits": [8, 14, 23]}, good[2]]),
        "terms that differ from the ds set must be refused")
    refuses(lambda: imc_terms_from_formula([good[0], good[1]]),
        "a model missing box bit 2 must be refused")
    refuses(lambda: imc_terms_from_formula(good + [{"box_bit": 3,
                                                    "pa_bits": [30]}]),
        "a fourth box bit (more than 8 controllers) must be refused")
    refuses(lambda: imc_terms_from_formula([]), "an empty term list is not a model")
    check(imc_terms_from_formula(
        [{"box_bit": 0, "pa_bits": []}, {"box_bit": 1, "pa_bits": [7]},
         {"box_bit": 2, "pa_bits": [9]}], expect=None) == "7|9",
        "with expect=None any (bit-0-free) model converts")

    # --- the truncated-comm patterns -------------------------------------
    check(all(len(p) <= 15 for p in PROBE_COMMS),
          "every rig-gate pattern must fit in the 15-byte comm: %s"
          % [p for p in PROBE_COMMS if len(p) > 15])
    ps = "\n".join([
        "    PID COMMAND         COMMAND",
        "   1000 home_interf_pro ./bin/home_interf_probe --row gdir_intraC",
        "   1001 cha_imc_bottl  ./bin/cha_imc_bottleneck_probe --out-dir log/x",
        "   1002 device_bw_lat_p ./bin/device_bw_lat_probe --row d__s1dram",
        "   1003 imc_pa_map_prob ./bin/imc_pa_map_probe --nodes 1",
        "   1004 coh_runner      ./bin/coh_runner --corner RAR.A.Hc.RD_NC.host",
        "   1005 host_bw_lat_pro ./bin/host_bw_lat_probe --dry-run",
        "   1006 grep            grep -F home_interf_probe",
        "   1007 python3         python3 " + RUNNER + " --phases 0",
        "   1008 tgen_test       ./bin/tgen_test --reset-only",
        "   1009 bash            -bash",
        "   4242 cha_imc_bottl  ./bin/cha_imc_bottleneck_probe --out-dir mine",
    ])
    hits = foreign_probes(ps, self_pids=(4242,))
    pids = sorted(int(h.split()[0]) for h in hits)
    check(pids == [1000, 1001, 1002, 1003, 1004, 1008],
          "the rig gate must catch the six truncated comms and nothing else "
          "(got %s)" % pids)
    check(foreign_probes("    PID COMMAND COMMAND") == [],
          "an empty ps listing is not a foreign probe")

    # --- rung tokens, the ladder snap and the landmark table --------------
    check(rung_token(-2.0) == "parked" and rung_token(-1.0) == "unpaced",
          "the two negative sentinels must map back to their names")
    check(rung_token("0.5") == "0.5" and rung_token(0.125) == "0.125",
          "a fraction rung must round-trip through the C spelling")
    check(rung_token(" Unpaced ") == "unpaced", "a named rung is accepted as-is")
    refuses(lambda: rung_token(-0.5), "a third negative sentinel must be refused")

    ladder = parse_ladder(DS_RUNGS)
    check([t for t, _ in ladder] == ["0.125", "0.25", "0.5", "0.75", "0.9", "1.0"],
          "parse_ladder must drop the two sentinels and keep the six fractions")
    check(snap_to_ladder(0.48, ladder) == "0.5"
          and snap_to_ladder(0.13, ladder) == "0.125"
          and snap_to_ladder(3.0, ladder) == "1.0",
          "a landmark must snap to the NEAREST rung of this campaign's ladder")
    check(snap_to_ladder(0.5, []) is None, "an all-sentinel ladder snaps nowhere")
    refuses(lambda: parse_ladder("parked,0.5,junk"), "a junk rung must be refused")
    refuses(lambda: parse_ladder("0"), "a zero rung is not a fraction of a ceiling")

    # reduce_cha_imc_bottleneck.py's LANDMARK_COLS, verbatim.  It names a BIN (an
    # achieved GB/s), never a rung, which is why the ceilings and the ladder
    # both have to come in here.
    lm_csv = (
        "landmark,key,loc_rel,bin_index,bin_center_gbps,x_median_gbps,"
        "delta_p50_ns,value,n_reps,note\n"
        "MAX_SEPARATION,SS-SD,SS,4,6.00,6.10,180.0,42.0,5,x\n"
        "MAX_SEPARATION,SS-DS,SS,4,6.00,6.10,180.0,40.0,5,x\n"
        "FIRST_KNEE,SS,SS,2,3.00,3.05,90.0,7.7,5,x\n"
        "UNPACED,unpaced,DD,7,12.0,11.8,50.0,11.8,5,x\n")
    rows = read_landmark_rows(lm_csv)
    check(len(rows) == 4 and rows[0]["loc_rel"] == "SS"
          and rows[3]["landmark"] == "UNPACED",
          "the reducer's CSV must parse into four landmark rows")
    ceil = {"SS": 12.2, "SD": 12.0, "DS": 12.1, "DD": 11.9}
    pairs = landmark_pairs(rows, ceil, ladder, say=lambda *_a, **_k: None)
    # 6.10/12.2 = 0.500 -> "0.5" ; 6.10/12.0 = 0.508 -> "0.5" ;
    # 6.10/12.1 = 0.504 -> "0.5" ; 3.05/12.2 = 0.250 -> "0.25"
    check(pairs == [("SS", "0.5"), ("SD", "0.5"), ("DS", "0.5"),
                    ("SS", "0.25"), ("DD", "unpaced")],
          "a separation must densify BOTH arms, a knee one, and UNPACED must "
          "come back as the unpaced rung: %r" % (pairs,))
    check(landmark_pairs(rows, {}, ladder, say=lambda *_a, **_k: None)
          == [("DD", "unpaced")],
          "with no ceilings every BIN landmark is dropped, but UNPACED needs "
          "no ceiling and survives")
    check(landmark_pairs(
        read_landmark_rows("landmark,loc_rel,pressure_target_frac\n"
                           "FIRST_KNEE,DS,0.75\n"),
        {}, ladder, say=lambda *_a, **_k: None) == [("DS", "0.75")],
        "an EXPLICIT rung column must win over the bin arithmetic")
    check(read_landmark_rows("") == [], "an empty landmark table is zero rows")
    # The reducer's `note` is a sentence with commas in it, and csv quotes it.
    quoted = ("landmark,key,loc_rel,x_median_gbps,note\n"
              "FIRST_KNEE,SS,SS,3.05,\"slope 7.7 ns per GB/s, 3.0 x the "
              "opening slope\"\n")
    qr = read_landmark_rows(quoted)
    check(len(qr) == 1 and qr[0]["x_median_gbps"] == "3.05"
          and qr[0]["note"].startswith("slope 7.7"),
          "a quoted comma inside `note` must not shift the other columns: %r"
          % (qr,))
    check(landmark_pairs(qr, {"SS": 12.2}, ladder,
                         say=lambda *_a, **_k: None) == [("SS", "0.25")],
          "3.05 / 12.2 = 0.25 must survive the quoted note")
    refuses(lambda: read_landmark_rows("landmark,key,value\nA,B,C\n"),
            "a landmark header with no placement column must be an ERROR, not "
            "silently zero landmarks")

    # --- hugepage arithmetic ----------------------------------------------
    inv = {"1G": {"free": 1, "nr": 2}, "2M": {"free": 418, "nr": 418}}
    check(hugepage_shortfall(inv, "1G", 2048) == (2, 1),
          "2048 MiB needs two 1 GiB pages and one is short")
    check(hugepage_shortfall(inv, "1G", 1024) == (1, 0),
          "1024 MiB fits in the one free 1 GiB page")
    check(hugepage_shortfall(inv, "1G", 1025) == (2, 1),
          "a partial page must round UP, not down")
    check(hugepage_shortfall(inv, "2M", 512) == (256, 0),
          "512 MiB of 2 MiB pages is 256 pages and they are free")
    check(hugepage_shortfall({"1G": {}}, "1G", 1024) == (1, 1),
          "a node with no readable inventory counts as zero free")

    if fails:
        print("SELFTEST FAILED (%d):" % len(fails))
        for m in fails:
            print("  - %s" % m)
        return 1
    print("selftest: OK (phase plan, probe argv, imc-terms conversion, "
          "truncated-comm gate, ladder snap, landmark table, hugepage "
          "arithmetic)")
    return 0


def main():
    ap = argparse.ArgumentParser(
        description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--out-dir", default=None,
                    help="campaign root (default log/cha_imc_bottleneck/campaign_<ts>)")
    ap.add_argument("--phases", default="0,1,2",
                    help="comma list of 0,1,2,3 (default 0,1,2 -- phase 3 needs "
                         "reduce_cha_imc_bottleneck.py to have picked landmarks)")
    ap.add_argument("--rows", default="all",
                    help="loc_rel list, `all` or a subset of %s.  Phase 0 always "
                         "runs all four: its job is to say which are "
                         "constructible." % ",".join(ALL_ROWS))
    ap.add_argument("--rungs", default=DS_RUNGS,
                    help="the phase-2 ladder (default the ds section 4.3 set)")
    ap.add_argument("--reps", type=int, default=DEFAULT_LADDER_REPS,
                    help="reps of the FORMAL ladder, phase 2 (default %d).  The "
                         "other tiers have their own flags so a smoke run "
                         "cannot move the formal count."
                         % DEFAULT_LADDER_REPS)
    ap.add_argument("--smoke-reps", type=int, default=DEFAULT_SMOKE_REPS)
    ap.add_argument("--calib-reps", type=int, default=DEFAULT_CALIB_REPS)
    ap.add_argument("--landmark-reps", type=int, default=DEFAULT_LANDMARK_REPS)
    ap.add_argument("--pass", dest="pass_", choices=PASSES, default="base",
                    help="counter pass for phase 2 (default base -- the formal "
                         "tier).  Phases 0 and 3 always run `both`.")
    ap.add_argument("--arena-mib", type=int, default=DEFAULT_ARENA_MIB,
                    help="pool arena, MiB (default %d)" % DEFAULT_ARENA_MIB)
    ap.add_argument("--pool-page", choices=("1G", "2M"), default=DEFAULT_POOL_PAGE)
    ap.add_argument("--home-node", type=int, default=DEFAULT_HOME_NODE,
                    help="NUMA node the pools are backed by (default %d)"
                         % DEFAULT_HOME_NODE)
    ap.add_argument("--samples", type=int, default=DEFAULT_SAMPLES,
                    help="probe samples per window (default %d)" % DEFAULT_SAMPLES)
    ap.add_argument("--hops", type=int, default=DEFAULT_HOPS,
                    help="dependent loads per sample (default %d)" % DEFAULT_HOPS)
    ap.add_argument("--probe-cpu", type=int, default=DEFAULT_PROBE_CPU)
    ap.add_argument("--press-cpus", default=DEFAULT_PRESS_CPUS)
    ap.add_argument("--class-cpu", type=int, default=DEFAULT_CLASS_CPU,
                    help="home-socket cpu for the seed classifier and the CHA "
                         "hammer (default %d)" % DEFAULT_CLASS_CPU)
    ap.add_argument("--cha-x", type=int, default=DEFAULT_CHA_X,
                    help="victim home CHA X (default %d)" % DEFAULT_CHA_X)
    ap.add_argument("--imc-box-m", type=int, default=DEFAULT_IMC_BOX_M,
                    help="victim imc_box M (default %d)" % DEFAULT_IMC_BOX_M)
    ap.add_argument("--mapping-run", default=DEFAULT_MAPPING_RUN,
                    help="log/imc_pa_mapping/<run> directory holding "
                         "imc_model.json, mapping.json and reachability.csv")
    ap.add_argument("--prefetch", choices=("off", "on"), default="off",
                    help="off (default) disables the HW prefetchers for the "
                         "whole campaign and restores the AS-FOUND 0x1a4 on "
                         "every exit path; on takes the run as found")
    ap.add_argument("--repair-1a4", default=None, metavar="HEX",
                    help="write this value to 0x1a4 on every cpu BEFORE reading "
                         "the as-found state, and make it what the bracket "
                         "restores.  For when the split-0x1a4 gate fires and no "
                         "live probe owns those cores.  Baseline here is 0x20.")
    ap.add_argument("--max-landmarks", type=int, default=0,
                    help="bound phase 3: keep at most this many (loc_rel, rung) "
                         "pairs, in the reducer's order (0 = all).  The "
                         "landmark TABLE is not three rows -- UNPACED emits one "
                         "per placement and a separation densifies both arms.")
    ap.add_argument("--timeout-s", type=int, default=0,
                    help="per-step subprocess timeout, 0 = none (default).  A "
                         "killed probe still restores its own MSRs, but it "
                         "leaves a half-written result.csv.")
    ap.add_argument("--dry-run", action="store_true",
                    help="print the phase plan and every command; take no lock, "
                         "read no MSR, touch no hardware")
    ap.add_argument("--selftest", action="store_true",
                    help="pure logic self-checks; no root, no hardware")
    args = ap.parse_args()

    if args.selftest:
        return selftest()

    phases = parse_phases(args.phases)
    rows = parse_rows(args.rows)

    cfg = {
        "phases": phases, "rows": rows, "rungs": args.rungs,
        "pass": args.pass_, "smoke_reps": args.smoke_reps,
        "calib_reps": args.calib_reps, "ladder_reps": args.reps,
        "landmark_reps": args.landmark_reps,
        "mapping_run": os.path.abspath(args.mapping_run),
        "imc_terms": DS_IMC_TERMS,          # replaced by the mapping artifact
        "home_node": args.home_node, "pool_page": args.pool_page,
        "arena_mib": args.arena_mib, "samples": args.samples, "hops": args.hops,
        "probe_cpu": args.probe_cpu, "press_cpus": args.press_cpus,
        "class_cpu": args.class_cpu, "cha_x": args.cha_x,
        "imc_box_m": args.imc_box_m,
    }
    steps = build_steps(cfg)
    ladder = parse_ladder(args.rungs)   # the paced rungs a landmark snaps onto

    ts = time.strftime("%Y%m%d_%H%M")
    out_dir = os.path.abspath(args.out_dir or
                              os.path.join(LOG_ROOT, "campaign_%s" % ts))

    print("=== cha_imc_bottleneck campaign ===")
    print("  phases     : %s" % ",".join(str(p) for p in phases))
    print("  rows       : %s   (phase 0 always runs all four)" % ",".join(rows))
    print("  ladder     : %s" % args.rungs)
    print("  victim     : CHA X=%d, imc_box M=%d, home node %d, requester cpu %d"
          % (args.cha_x, args.imc_box_m, args.home_node, args.probe_cpu))
    print("  pressure   : cpus %s" % args.press_cpus)
    print("  arena      : %d MiB of %s pages" % (args.arena_mib, args.pool_page))
    print("  window     : %d samples x %d dependent loads"
          % (args.samples, args.hops))
    print("  mapping    : %s" % cfg["mapping_run"])
    print("  out-dir    : %s" % out_dir)
    for s in steps:
        print("    phase %d  %-18s rows=%-11s rungs=%-42s reps=%d pass=%s"
              % (s["phase"], s["name"], ",".join(s["rows"]),
                 s["rungs"] if s["rungs"] else "<from the reducer>",
                 s["reps"], s["pass"]))

    # ---- gate 6 first among the pure ones: it needs no root and it decides
    # ---- what every command line below says.
    imc_terms, mapping_epoch, _model = load_imc_model(cfg["mapping_run"])
    cfg["imc_terms"] = imc_terms
    print("[mapping] epoch %s, imc terms %s" % (mapping_epoch, imc_terms))

    hp_inv = read_hugepages(args.home_node)

    if args.dry_run:
        print("\n[dry-run] hugepage inventory (reported, never reserved):")
        for name in ("1G", "2M"):
            print("  %-3s free %s / nr %s"
                  % (name, hp_inv[name]["free"], hp_inv[name]["nr"]))
        need, short = hugepage_shortfall(hp_inv, args.pool_page, args.arena_mib)
        print("  --arena-mib %d needs %d x %s -> %s"
              % (args.arena_mib, need, args.pool_page,
                 "fits" if short == 0 else "SHORT by %d (a real run REFUSES)"
                 % short))
        print("\n[dry-run] commands (ceilings shown as 0: phase 1 measures them):")
        fake = {r: 0.0 for r in ALL_ROWS}
        for s in steps:
            if s["kind"] == "landmarks":
                print("  " + shlex.join([sys.executable, REDUCER,
                                         os.path.join(out_dir, "phase2_ladder"),
                                         "--landmarks"]))
                print("    then one probe run per landmark pair: --rows "
                      "<loc> --rungs <rung> --reps %d --pass both  (the rung "
                      "is the ladder fraction nearest the landmark's achieved "
                      "x / that placement's ceiling)" % s["reps"])
                continue
            print("  " + shlex.join(probe_argv(
                cfg, s, os.path.join(out_dir, s["name"]), ceilings=fake)))
        return 0

    # ---- the gates, in order --------------------------------------------
    gate_binary()                                        # 1
    gate_root()                                          # 2
    gate_no_other_probe()                                # 3
    lock_fd = acquire_rig_lock()                         # 4  (held to exit)

    pf = PrefetchBracket()
    repaired = None
    if args.repair_1a4 is not None:
        want = int(args.repair_1a4, 0)
        pf.read_all()
        before = dict(pf.saved)
        for cpu, fd in pf.fds.items():
            os.pwrite(fd, want.to_bytes(8, "little"), 0x1A4)
            pf.saved[cpu] = want
        repaired = {"to": "0x%x" % want,
                    "cpus_changed": sorted(c for c, v in before.items()
                                           if v != want),
                    "values_before": sorted({"0x%x" % v for v in before.values()})}
        print("[msr] repaired 0x1a4 -> 0x%x on %d cpu(s) (was %s)"
              % (want, len(repaired["cpus_changed"]),
                 ",".join(repaired["values_before"])))
    else:
        pf.read_all()
    gate_msr_uniform(pf)                                 # 5
    print("[msr] 0x1a4 as-found: %s (uniform)" % pf.summary())

    gate_hugepages(args.home_node, args.pool_page,       # 7 (6 ran above)
                   args.arena_mib, hp_inv)

    os.makedirs(out_dir, exist_ok=True)
    console = open(os.path.join(out_dir, "console.log"), "a")

    manifest = {
        "tool": RUNNER,
        "started_utc": time.strftime("%Y-%m-%dT%H:%M:%SZ", time.gmtime()),
        "git_sha": subprocess.run(["git", "-C", REPO, "rev-parse", "HEAD"],
                                  capture_output=True, text=True).stdout.strip(),
        "argv": sys.argv,
        "out_dir": out_dir,
        "phases": phases,
        "rows": rows,
        "rungs": args.rungs,
        "reps": args.reps,                 # the FORMAL ladder count, phase 2
        "reps_by_tier": {"smoke": args.smoke_reps, "calib": args.calib_reps,
                         "ladder": args.reps, "landmark": args.landmark_reps},
        "pass": args.pass_,
        "mapping_run": cfg["mapping_run"],
        "mapping_epoch": mapping_epoch,
        "imc_terms": imc_terms,
        "msr_1a4_before_run": pf.summary(),
        "msr_1a4_repair": repaired,
        "machine": {
            "hostname": os.uname().nodename,
            "kernel": os.uname().release,
            "home_node": args.home_node,
            "requester_probe_cpu": args.probe_cpu,
            "pressure_cpus": args.press_cpus,
            "class_cpu": args.class_cpu,
            "cha_x": args.cha_x,
            "imc_box_m": args.imc_box_m,
            "arena_mib": args.arena_mib,
            "pool_page": args.pool_page,
            "samples": args.samples,
            "hops": args.hops,
            "prefetch": args.prefetch,
        },
        "hugepage_inventory": hp_inv,
        "steps": [],
        "interrupted_by_signal": None,
        "msr_1a4_restore_mismatch": None,
        "finished_utc": None,
    }

    def write_manifest():
        tmp = os.path.join(out_dir, "manifest.json.tmp")
        with open(tmp, "w") as f:
            json.dump(manifest, f, indent=2)
        os.replace(tmp, os.path.join(out_dir, "manifest.json"))

    write_manifest()

    def bail(signum, _frame):
        manifest["interrupted_by_signal"] = signum
        raise KeyboardInterrupt

    signal.signal(signal.SIGINT, bail)
    signal.signal(signal.SIGTERM, bail)

    def run_probe(step, name, rows_, rungs_, ceilings):
        """One cell-level subprocess, and the manifest write that follows it."""
        d = os.path.join(out_dir, name)
        os.makedirs(d, exist_ok=True)
        argv = probe_argv(cfg, step, d, ceilings=ceilings, rows=rows_,
                          rungs=rungs_)
        print("\n=== phase %d: %s ===" % (step["phase"], name))
        print("  " + shlex.join(argv))
        console.write("\n=== %s ===\n%s\n" % (name, shlex.join(argv)))
        console.flush()
        t0 = time.time()
        pf.dirty = True                 # a probe of ours is now live
        logp = os.path.join(out_dir, "%s.stdout.log" % name)
        with open(logp, "w") as lf:
            try:
                p = subprocess.run(argv, stdout=lf, stderr=subprocess.STDOUT,
                                   timeout=(args.timeout_s or None))
                rc_, to = p.returncode, False
            except subprocess.TimeoutExpired:
                rc_, to = -1, True
        el = time.time() - t0
        manifest["steps"].append({
            "phase": step["phase"], "name": name, "rows": rows_,
            "rungs": rungs_, "reps": step["reps"], "pass": step["pass"],
            "ceilings_gbps": ceilings, "argv": argv, "rc": rc_,
            "timed_out": to, "elapsed_s": round(el, 3),
            "out_dir": d, "stdout_log": logp,
        })
        write_manifest()                # AFTER every subprocess, not at the end
        print("  rc=%d  %.1fs  -> %s" % (rc_, el, d))
        if rc_ != 0:
            print("  !! non-zero exit; see %s" % logp)
        return rc_, d

    rc = 0
    try:
        if args.prefetch == "off":
            pf.arm()
            print("[msr] 0x1a4 armed to 0x2f on every online cpu (as found: %s)"
                  % pf.summary())
        else:
            print("[msr] --prefetch on: 0x1a4 left as found (%s).  Do NOT "
                  "compare this run's rates with a prefetch-off run."
                  % pf.summary())

        ceilings = {}
        phase2_dir = None
        for step in steps:
            if step["kind"] == "probe":
                if step["needs_ceilings"]:
                    missing = [r for r in step["rows"] if ceilings.get(r, 0) <= 0]
                    if missing:
                        raise SystemExit(
                            "REFUSED: phase %d has no ceiling for %s.  A "
                            "fraction rung is a fraction of THAT placement's "
                            "own measured ceiling, so run phase 1 in the same "
                            "campaign (--phases 1,%d)."
                            % (step["phase"], ",".join(missing), step["phase"]))
                srrc, d = run_probe(step, step["name"], step["rows"],
                                    step["rungs"],
                                    ceilings if step["needs_ceilings"] else None)
                if srrc != 0:
                    rc = 1
                if step["phase"] == 2:
                    phase2_dir = d
                if step["provides_ceilings"]:
                    got = read_ceilings(d, step["rows"])
                    ceilings.update(got)
                    manifest["steps"][-1]["ceilings_measured_gbps"] = got
                    write_manifest()
                    print("[phase1] ceilings (GB/s): %s"
                          % ", ".join("%s=%.2f" % (k, v)
                                      for k, v in sorted(got.items())))
                    short = [r for r in step["rows"] if got.get(r, 0) <= 0]
                    if short:
                        print("[phase1] NO ceiling for %s -- those placements "
                              "produced no unpaced rate.  ds section 4.1: a "
                              "loc_rel that cannot be built is dropped from "
                              "the formal matrix and left BLANK in the figure."
                              % ",".join(short))
                continue

            # phase 3: the reducer picks, we re-run
            if phase2_dir is None:
                phase2_dir = os.path.join(out_dir, "phase2_ladder")
            if not os.path.isdir(phase2_dir):
                print("[phase3] no phase-2 directory at %s -- skipped"
                      % phase2_dir)
                manifest["steps"].append({"phase": 3, "name": "phase3_landmarks",
                                          "skipped": "no-phase2-dir"})
                write_manifest()
                continue
            lms, src = find_landmarks(phase2_dir, ceilings, ladder, console)
            if args.max_landmarks and len(lms) > args.max_landmarks:
                print("[phase3] --max-landmarks %d: keeping the first %d of %d "
                      "pairs, in the reducer's own order"
                      % (args.max_landmarks, args.max_landmarks, len(lms)))
                lms = lms[:args.max_landmarks]
            manifest["steps"].append({"phase": 3, "name": "phase3_landmarks",
                                      "landmark_source": src,
                                      "landmarks": [list(x) for x in lms]})
            write_manifest()
            if not lms:
                continue
            print("[phase3] %d pair(s) from %s: %s"
                  % (len(lms), src,
                     ", ".join("%s@%s" % (a, b) for a, b in lms)))
            for k, (loc, rung) in enumerate(lms, 1):
                if rung not in ("parked", "unpaced") and ceilings.get(loc, 0) <= 0:
                    print("[phase3] skipping %s@%s: no ceiling for %s in this "
                          "campaign" % (loc, rung, loc))
                    continue
                name = "phase3_lm%d_%s_%s" % (k, loc, rung)
                srrc, _ = run_probe(step, name, [loc], rung, ceilings)
                if srrc != 0:
                    rc = 1
    except KeyboardInterrupt:
        print("\n[abort] interrupted -- restoring 0x1a4 and writing the manifest")
        rc = 130
    except SystemExit as e:
        print("\n%s" % e)
        rc = 2
    finally:
        pf.restore()
        bad = pf.verify()
        manifest["msr_1a4_restore_mismatch"] = bad
        manifest["finished_utc"] = time.strftime("%Y-%m-%dT%H:%M:%SZ",
                                                 time.gmtime())
        write_manifest()
        console.close()
        subprocess.run(["sync"])
        if bad:
            print("[ERROR] 0x1a4 not restored on %d cpu(s): %s"
                  % (len(bad), sorted(bad)[:8]))
            rc = rc or 1
        else:
            print("[msr] 0x1a4 restored to the as-found value on every cpu")
        try:
            fcntl.flock(lock_fd, fcntl.LOCK_UN)
            os.close(lock_fd)
        except OSError:
            pass

    # Hand the tree back: the run needs root, the reduce and the plots do not.
    uid, gid = os.environ.get("SUDO_UID"), os.environ.get("SUDO_GID")
    if uid and gid:
        for root, dirs, files in os.walk(out_dir):
            for nm in dirs + files:
                try:
                    os.chown(os.path.join(root, nm), int(uid), int(gid))
                except OSError:
                    pass
        try:
            os.chown(out_dir, int(uid), int(gid))
        except OSError:
            pass

    print("\n=== done: %s (rc=%d) ===" % (out_dir, rc))
    print("next: python3 python/experiments/cha_imc_bottleneck/reduce_cha_imc_bottleneck.py "
          "%s" % out_dir)
    return rc


if __name__ == "__main__":
    sys.exit(main())
