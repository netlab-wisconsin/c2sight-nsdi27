#!/usr/bin/env python3
"""run_path1_c2c.py — how fast can an agent read a line out of ANOTHER core's L2.

This is path1 panel (d) as of 2026-08-20.  The panel it replaces asked "how
fast does each agent read its OWN cache" (three host curves over L1/L2/LLC plus
one device point on the DCOH).  Valid, but no path in it crossed a core, a
socket or the link -- and the device can never read "its own host-memory line",
so there was no coordinate the host and the device could be compared in.

Here every series is CROSS-AGENT.  The requester never moves: the same 16
physical cores of socket 1 issue both host curves, and the CXL device has only
the one link, which is also on socket 1.  The ONLY thing that changes between
IntraC and InterC, and between IntraD and InterD, is WHICH SOCKET holds the
copy.

    IntraC   16 socket-1 issuers  <- 16 socket-1 holders   (home node 1)
    InterC   16 socket-1 issuers  <- 16 socket-0 holders   (home node 0)
    IntraD   the CXL device       <- 16 socket-1 holders   (home node 1)
    InterD   the CXL device       <- 16 socket-0 holders   (home node 0)

Design doc: doc/specs/done/2026-08-20-path1-c2c-l2-bandwidth-plan.zh.md.
Figure:     doc/writing/plots/path1/saturation/.


Why one pass per round
----------------------
A cross-core read CONSUMES the state it measures.  An M line read by another
core is left in S, so pass 2 is an ordinary shared-line read reported under the
M corner's name.  That is not a hypothesis; it is what the old InterC row did
(log.md §1: L1 hit = 1.0000, iMC CAS/op = 0.0000 -- it was measuring the
issuer's own L1), and what the device 2x2 did on the far socket
(log/path1_bw_lat/holder_socket_20260820_1546: cas_rd/op = 0.998 on
mem0.hold0, with one write-back per line, i.e. the device's own first pass
destroyed the remote copy and the other 162 passes measured DRAM).

So every cell here is `--repeat-with-setup R`: R x (rebuild the holder state,
read it EXACTLY once).  Both actors.  A device batch without it silently
reproduces the multi-pass artifact above.


The core map is the whole design
--------------------------------
Holders and issuers are disjoint PHYSICAL cores.  An SMT sibling shares L1d and
L2, so an issuer on a holder's sibling would be reading its own cache: cpu48's
sibling is 112 and cpu32's is 96, so 32-47 and 48-63 have disjoint sibling
sets.  16 + 16 is what fits one 32-core socket, which is why the thread axis
stops at 16 and not at 24.

That also fills the socket, and the conductor has to go somewhere.  The parent
thread of a lockstep host cell spins hot for the whole timed pass, and
bw_park_parent()'s automatic pick is "the lowest free core of the workers' own
package" -- cpu 32, a HOLDER, the one core whose job is answering the issuers'
snoops.  Hence --conductor-cpu 31: off-package, so it disturbs neither actor,
and the SAME core for the near and the far cell, which nothing on socket 1
could be.  It costs one interconnect crossing per pass boundary, ~0.1 % of a
pass.


Witnesses, and what each one can say
------------------------------------
    iMC CAS/op       every cell.  ~0.00 = the data never reached DRAM,
                     ~1.00 = it all did.  Socket-wide, so another tenant
                     pollutes it; that is why it is not the only one.
    --core-set xsnp  IntraC.  MEM_LOAD_L3_HIT_RETIRED XSNP_FWD/NO_FWD/NONE.
                     The ONLY witness that separates "another core forwarded
                     it" from "the L3 had it" -- a cross-core snoop transfer
                     is counted under neither L3_HIT nor L3_MISS, so under
                     `levels` it shows up only as an unexplained shortfall.
    --core-set remote InterC.  MEM_LOAD_L3_MISS_RETIRED REMOTE_HITM/FWD/DRAM.
                     0xd2 counts only loads that stayed ON PACKAGE, so a
                     far-socket forward lands in none of the XSNP slots and
                     that set would report "no forward" for a run that is
                     nothing but forwards.

Both replace `--core-set levels` on the measured curves, and deliberately: the
four counters hold one set at a time, `levels` cannot answer "from a core or
from the L3", and its L1 share is uninterpretable here anyway -- the issuer
threads spin on the phase word while the holder rebuilds, and those spin loads
retire as L1 hits.  The xsnp/remote sets count no L1 hit at all, so they are
immune to it, and they carry L3_MISS in the same slot `levels` did.

READ THE SHARE, NOT THE PER-OP.  The read kernel issues two 32 B AVX2 loads per
64 B line, so a per-LINE event cannot reach 1.0 per op: the second load hits L1
and is not classified.  Measured ceiling ~0.81.  The gate is therefore
fwd / (fwd + no_fwd + none + l3_miss) -- the share of loads WHOSE SOURCE WAS
IDENTIFIED that came from another core -- which read 0.996 on the first live
IntraC cell.


Batches
-------
    host        the two curves, 5 thread counts, the source witness above
    host_cold   the negative control: --cold-pass, same instrument shape and
                thread count, source = memory.  This is NOT the plan's
                "--setup cold --repeat-with-setup", which is impossible by
                construction: a cold setup places nothing through a holder, so
                there is nothing to re-establish and rounds 2..R would read
                whatever round 1 left behind.  --cold-pass is the exact
                instrument-matched substitute -- same single timed pass, same
                barrier, opposite untimed half.
    dev         the two device points x an offered-load ladder.  The ladder is
                what earns the right to call a point a lower bound: without it
                `achieved / cap` has no meaning and `bound` vs `ceiling` cannot
                be decided.
    dev_cold    the same ladder with --setup cold: the DRAM floor under it.
    host_pf_on  prefetch-ON control at 1 and 16 threads.  The headline is
                prefetch OFF because every other host curve in this figure
                group is; ON says what the prefetchers are worth on this path.
                Runs in its OWN bracket, after the armed one is restored.
    smoke       the discriminating-power gate: 4 cells, 1 rep.  Run this FIRST
                and read it before committing to the campaign.

Usage
-----
    python3 .../run_path1_c2c.py --dry-run
    sudo python3 .../run_path1_c2c.py --batches smoke --out log/path1_bw_lat/c2c_<ts>
    sudo python3 .../run_path1_c2c.py --out log/path1_bw_lat/c2c_<ts>

Output: <out>/<batch>/p<rep>/bw.csv + raw/<case>.log, manifest.json at the top.
Check with check_c2c.py before extracting anything.
"""

import argparse
import json
import os
import signal
import subprocess
import sys
import time

REPO = os.path.abspath(os.path.join(os.path.dirname(__file__), "..", "..", ".."))
sys.path.insert(0, os.path.join(REPO, "python", "lib"))
from prefetch_msr import PrefetchBracket          # noqa: E402

BIN = os.path.join(REPO, "bin", "bw_run")
DEFAULT_BDF = "0000:bd:00.1"

KiB = 1024
MiB = 1024 * 1024

# --- the core map ----------------------------------------------------------
ISSUER_CPUS = list(range(48, 64))           # socket 1, 16 physical cores
HOLDERS = {"IntraC": list(range(32, 48)),   # socket 1, home node 1
           "InterC": list(range(0, 16)),    # socket 0, home node 0
           "IntraD": list(range(32, 48)),
           "InterD": list(range(0, 16))}
HOME = {"IntraC": 1, "InterC": 0, "IntraD": 1, "InterD": 0}
HOLDER_SOCKET = {"IntraC": 1, "InterC": 0, "IntraD": 1, "InterD": 0}
CONDUCTOR_CPU = 31                          # socket 0, neither issuer nor holder

# --- sizing ----------------------------------------------------------------
# 1 MiB per holder core, in ONE CONTIGUOUS slice.  Contiguous and not
# round-robin because this part's L2 is 2 MiB / 16-way = 2048 sets and the set
# index repeats every 128 KiB: under 1 KiB round robin core i touches only
# 2048/k of the sets and holds the same lines per set that ONE core walking the
# whole window would, so sharding buys zero aggregate residency (bw_host.h).
#
# 1 MiB and not 512 KiB: the pass has to outgrow the barrier.  Measured at 16
# threads, 2026-08-20 -- 16 MiB gives a 62 us pass at skew 0.93, 8 MiB gives
# 33 us.  The 512 KiB fallback in the plan was written expecting "几十 GB/s";
# the path actually reads ~250 GiB/s, so the pass is an order of magnitude
# shorter than planned and there is no room to shrink it.  Residency is not
# what forces the choice: xsnp_none_per_op was 0.002 at 1 MiB, i.e. the lines
# are in the cores, not in the LLC.
STRIPE = 1 * MiB
WINDOW = STRIPE * 16                        # 16 MiB
THREADS = [1, 2, 4, 6, 8, 10, 12, 14, 16]   # 6/10/12/14 added 2026-08-21
                                            # (user: finer steps on the
                                            # figure's x axis)

ROUNDS = 50                                 # --repeat-with-setup, both actors
WARMUP_MS = 1000                            # --repeat-warmup-ms: the package
                                            # serves the first seconds at a low
                                            # core/uncore clock, so a short cell
                                            # from idle measures the ramp
COLD_DURATION_MS = 2000                     # host_cold only (--cold-pass is
                                            # paced by a wall budget)
REPS = 3
WITNESS_THREADS = [1, 16]                   # the controls run at the ends only

# Aggregate offered load over the two AXI ports, Mops/s.  796 = 2 x 398, one
# request per PLD clock per port at 400 MHz -- the issue engine's own ceiling.
DEV_RUNGS = [100, 200, 400, 600, 700, 796]

CELL_TIMEOUT_S = 300
WAIT_POLL_S = 20
QUIET_POLLS = 3      # consecutive clear polls before starting (see wait_for_free)


def core_map(series, n_issuers, n_holders=None):
    """(holder cpus, issuer cpus) for a cell with @n_issuers threads.

    The 16 + 16 split is the design, and it is also the wall: socket 1 has 32
    physical cores, and past 16 issuers something has to give.  The rule here
    is holders = min(16, 32 - N), so the holder set SHRINKS from the high end
    (cpu 47 down) and the issuers take what it frees (cpu 40-47 at N = 24).
    The per-holder stripe stays 1 MiB, so the source is still an L2; what
    changes is the window (H MiB) and how many cores answer the snoops.  That
    second thing is a confound, and host_ext carries its own control for it:
    N = 16 run with 12 and with 8 holders, against the canonical 16.

    InterC's holders live on socket 0 and never crowd the issuers, so it COULD
    keep 16 at every N -- but then IntraC and InterC at N = 24 would differ in
    two things instead of one.  Same H on both, by construction.

    The issuer set for N <= 16 with 16 holders is exactly the old fixed list
    (48 .. 48+N-1), so every existing row is unchanged.
    """
    h = min(16, 32 - n_issuers) if n_holders is None else n_holders
    if h < 1 or n_issuers + h > 32:
        raise ValueError("%d issuers + %d holders do not fit 32 cores"
                         % (n_issuers, h))
    holders = (list(range(32, 32 + h)) if HOLDER_SOCKET[series] == 1
               else list(range(0, h)))
    issuers = list(range(32 + h, 64))[:n_issuers]
    return holders, issuers


def holder_setup(series, holder="dirty", cpus=None):
    """--setup string: k cores, one CONTIGUOUS slice each.

    "dirty" leaves the lines M in those cores' L2s.  M and not E/S because M is
    the only state that GUARANTEES a core-to-core forward; a clean line may be
    served by the LLC or by the home, and then "read it out of an L2" is not
    what the cell measured (plan D5).  Every drawn series uses this one.

    "llc" is the CLEAN placement -- flush, load, CLDEMOTE -- so the copy ends
    in the shared L3 with no core owning it.  Used only by the dev_llc probe
    batch, which reproduces path3's corner rather than this figure's.
    """
    if cpus is None:
        cpus = HOLDERS[series]
    # "shard" is the INTERLEAVED dirty placement (host_dirty_shard: every
    # k-th 1 KiB block to core i), used only by the dev_shard batch.  Same
    # cores, same lines, same state; only WHICH core answers a given line
    # changes, so a device walking the window linearly snoops all k holders
    # at once instead of one slice-holder at a time.
    kind = {"llc": "host_llc_split",
            "shard": "host_dirty_shard"}.get(holder, "host_dirty_split")
    return "%s:%d:%s" % (kind, len(cpus), ",".join(str(c) for c in cpus))


def target(series):
    """--target: home follows the holder (plan D6).

    The cost of that choice, and it has to be in the caption: IntraC -> InterC
    changes the home distance AND the snoop distance at once, so the gap
    between the two curves cannot be attributed to either alone.
    """
    return "dram:%d" % HOME[series]


def core_set(series):
    """Which data-source witness this series' loads can land in.

    Not a preference -- 0xd2 counts only loads that stayed on package, so on
    InterC the XSNP set is silent by construction.  See the module docstring.
    """
    return "xsnp" if series.startswith("Intra") else "remote"


# --- the matrix ------------------------------------------------------------
def build_cells(batches):
    cells = []

    def host_cell(batch, series, n, cold=False, pf="off"):
        c = {
            "batch": batch, "series": series, "actor": "host", "threads": n,
            "cold": cold, "prefetch": pf,
            # The cold control shares a batch with its hot twin in `smoke`, so
            # the suffix is part of the identity: two rows under one case name
            # are indistinguishable in the CSV, which is how a control gets
            # read as data.
            "case": "P1C2C.%s.%s.t%d%s" % (batch, series, n,
                                           ".cold" if cold else ""),
        }
        return c

    def dev_cell(batch, series, rung, setup_cold=False, hint="nc",
                 holder="dirty", window=None, tag=None):
        if tag is not None:
            case = "P1C2C.%s.%s.%s.r%d" % (batch, series, tag, int(rung))
        elif batch in ("dev_shared", "dev_llc"):
            case = "P1C2C.%s.%s.%s.r%d" % (batch, series, hint, int(rung))
        else:
            case = "P1C2C.%s.%s.r%d" % (batch, series, int(rung))
        return {
            "batch": batch, "series": series, "actor": "device",
            "rung": rung, "setup_cold": setup_cold, "prefetch": "off",
            "hint": hint, "holder": holder, "window": window, "tag": tag,
            "case": case,
        }

    if "smoke" in batches:
        # The gate.  Both hot cells and both cold controls, at the top of the
        # thread ladder where the pass is longest and the barrier cheapest.
        for series in ("IntraC", "InterC"):
            cells.append(host_cell("smoke", series, 16))
            cells.append(host_cell("smoke", series, 16, cold=True))
    if "host" in batches:
        for series in ("IntraC", "InterC"):
            for n in THREADS:
                cells.append(host_cell("host", series, n))
    if "host_ext" in batches:
        # The thread axis past the 16 + 16 wall (user, 2026-08-21: 12 / 16 /
        # 20 / 24).  Holders = min(16, 32 - N), see core_map().  t16 is not
        # re-run at 16 holders -- it is the existing row -- but IS run at 12
        # and 8 holders as the control for the holder-count confound.
        for series in ("IntraC", "InterC"):
            for n in (12, 20, 24):
                cells.append(dict(host_cell("host_ext", series, n),
                                  holders=min(16, 32 - n)))
            for h in (12, 8):
                c = host_cell("host_ext", series, 16)
                c["holders"] = h
                c["case"] = "P1C2C.host_ext.%s.t16.h%d" % (series, h)
                cells.append(c)
        # And the memory-source control at the new top of the axis.
        for series in ("IntraC", "InterC"):
            cells.append(dict(host_cell("host_ext", series, 24, cold=True),
                              holders=8))
    if "host_cold" in batches:
        for series in ("IntraC", "InterC"):
            for n in WITNESS_THREADS:
                cells.append(host_cell("host_cold", series, n, cold=True))
    if "dev" in batches:
        for series in ("IntraD", "InterD"):
            for r in DEV_RUNGS:
                cells.append(dev_cell("dev", series, r))
    if "dev_cold" in batches:
        for series in ("IntraD", "InterD"):
            for r in DEV_RUNGS:
                cells.append(dev_cell("dev_cold", series, r, setup_cold=True))
    if "dev_shared" in batches:
        # Does ONE PASS change what an ALLOCATING device read measures?
        # path3's log section 4 records that `shared` read imc_cas_rd/op
        # 0.96-1.00 -- identical to its own cold control -- where `nc` on the
        # same placement read 0.18/0.36.  The reading offered there was "a
        # clean host copy serves nc and not shared".  This plan's section 0.3
        # proposes a simpler one: `shared` allocates AND invalidates, so its
        # own first pass destroys the host copy and every later pass of a
        # multi-pass run measures DRAM -- exactly the artifact one pass per
        # round exists to remove.  Two rungs is enough to see it.
        for series in ("IntraD", "InterD"):
            for r in (400, 796):
                cells.append(dev_cell("dev_shared", series, r, hint="shared"))
    if "dev_llc" in batches:
        # The same question on path3's OWN placement: a CLEAN copy in the
        # socket's LLC (host_llc_split: flush, load, CLDEMOTE) rather than a
        # dirty one in 16 cores.  Both hints, so the nc-vs-shared comparison
        # path3 made is reproduced under one pass per round.
        #
        # Caveat that has to travel with the numbers: CLDEMOTE is
        # architecturally a HINT, and the witness that would prove the lines
        # really left the cores (CHA group src_clean) is refused under
        # --repeat-with-setup.  So this batch can compare the two hints on one
        # placement; it cannot prove the placement is what it is named.
        for hint in ("nc", "shared"):
            for r in (400, 796):
                cells.append(dev_cell("dev_llc", "IntraD", r, hint=hint,
                                      holder="llc"))
    if "dev_shard" in batches:
        # 2026-09-01: is the device's 482 Mops/s (30.8 GB/s) ceiling on the
        # core-M path a ONE-HOLDER-AT-A-TIME limit?  Under host_dirty_split
        # each holder owns a contiguous slice and the device walks the window
        # linearly with ~1300 lines (~83 KiB) in flight, so at any instant its
        # snoops land on one, at most two, holder cores.  host_dirty_shard
        # interleaves the same lines over the same cores in 1 KiB blocks, so
        # the same in-flight window spans every holder.  Same hint, same home
        # CHAs, same request count; only the holder concurrency changes.
        #   split16M  the figure's own cell, the anchor (1 MiB per core)
        #   split1M   contiguous, 64 KiB per core: the in-flight window now
        #             spans 1-2 holders -- a half-step, and the size-matched
        #             control for the two shard cells
        #   shard1M   interleaved, 64 KiB per core, 8 of 16 L2 ways per set
        #   shard2M   interleaved, 128 KiB per core, ALL 16 ways per set --
        #             the imc cas_rd/op witness says whether it still held
        # Both placements: IntraD (holders 32-47, home node 1) and InterD
        # (holders 0-15, home node 0), so the far path is answered too.
        # The shard windows are small because RR1K puts window/128Ki lines
        # in every set it touches regardless of k (bw_host.c BW_L2_SET_SPAN):
        # 16 MiB would place only 2 MiB and flush the rest, and the cell
        # would be 7/8 DRAM.  Predictions are in the plan doc's follow-up
        # section; the short passes (21-34 us at 1 MiB) carry a few percent
        # of pipeline fill/drain, which is why split1M is in the set.
        for tag, holder, win in (("split16M", "dirty", 16 * MiB),
                                 ("split1M", "dirty", 1 * MiB),
                                 ("shard1M", "shard", 1 * MiB),
                                 ("shard2M", "shard", 2 * MiB)):
            for series in ("IntraD", "InterD"):
                for r in (400, 600, 796):
                    cells.append(dev_cell("dev_shard", series, r, holder=holder,
                                          window=win, tag=tag))
    if "host_pf_on" in batches:
        for series in ("IntraC", "InterC"):
            for n in WITNESS_THREADS:
                cells.append(host_cell("host_pf_on", series, n, pf="on"))
    return cells


ALL_BATCHES = ["smoke", "host", "host_cold", "dev", "dev_cold", "host_pf_on",
               "dev_shared", "dev_llc", "host_ext", "dev_shard"]


def cell_argv(cell, csv_path, bdf):
    series = cell["series"]
    argv = [BIN, "--bdf", bdf, "--dir", "rd",
            "--target", target(series),
            "--ws-bytes", str(WINDOW), "--window-bytes", str(WINDOW),
            "--hp", "2M", "--imc",
            "--case", cell["case"], "--csv", csv_path]

    if cell["actor"] == "host":
        n = cell["threads"]
        hold_cpus, iss_cpus = core_map(series, n, cell.get("holders"))
        # The window is the holders' footprint: H x 1 MiB.  For every cell
        # with 16 holders that is the 16 MiB every earlier row used.
        win = STRIPE * len(hold_cpus)
        argv = [a if a != str(WINDOW) else str(win) for a in argv]
        argv += ["--actor", "host",
                 "--cpus", ",".join(str(c) for c in iss_cpus),
                 "--threads", str(n),
                 "--conductor-cpu", str(CONDUCTOR_CPU)]
        if cell["cold"]:
            # The negative control: same single timed pass, source = memory.
            # --setup none so it never opens the BAR -- a host-only control
            # must not be able to disturb the traffic generator.
            argv += ["--setup", "none", "--cold-pass",
                     "--duration-ms", str(COLD_DURATION_MS)]
        else:
            argv += ["--setup", holder_setup(series, cpus=hold_cpus),
                     "--repeat-with-setup", str(ROUNDS),
                     "--repeat-warmup-ms", str(WARMUP_MS)]
        argv += ["--core-pmon", "--core-set", core_set(series)]
    else:
        win = cell.get("window")
        if win:
            # dev_shard: a per-cell window (the shard placements must stay
            # inside one L2's worth of sets, see build_cells).
            argv = [a if a != str(WINDOW) else str(win) for a in argv]
        # nc = RdCurr: it neither allocates in the DCOH nor invalidates the
        # host copy, so it is the fastest way to read a host-held line AND the
        # only hint that leaves the source intact for the next round (plan D8).
        # Two ports because one is 398 Mops/s, which is the instrument's own
        # ceiling -- at one port no difference between the series could show.
        argv += ["--actor", "device", "--hint", cell.get("hint", "nc"),
                 "--ports", "2",
                 "--repeat-with-setup", str(ROUNDS),
                 "--repeat-warmup-ms", str(WARMUP_MS),
                 "--rate-mops", str(cell["rung"])]
        argv += ["--setup",
                 "cold" if cell["setup_cold"]
                 else holder_setup(series, cell.get("holder", "dirty"))]
    return argv


# --- gates -----------------------------------------------------------------
def live_probes():
    """Other people's experiments, by their process names.

    The FPGA is a singleton -- TGEN task FSM, CLST and PMON are static globals
    -- and two drivers have wedged it past every software recovery (CLAUDE.md).
    Host-only cells cannot wedge it, but they share the socket, and a tenant on
    the issuer cores turns a 251 GiB/s cell into a 2.6 GiB/s one: measured
    2026-08-20, skew 0.93 -> 0.009 on the identical command.
    """
    try:
        out = subprocess.run(["ps", "-eo", "pid,args"], capture_output=True,
                             text=True, timeout=20).stdout
    except Exception:
        return []
    me = str(os.getpid())
    hits = []
    for line in out.splitlines()[1:]:
        if not any(k in line for k in ("bw_run", "_probe", "coh_runner",
                                       "tgen_test", "run_p1_", "run_path")):
            continue
        if "run_path1_c2c" in line or "grep" in line or line.strip().startswith(me):
            continue
        hits.append(line.strip())
    return hits


def wait_for_free(max_wait_s, quiet_polls=QUIET_POLLS):
    """Block until no other experiment has been running for @quiet_polls polls.

    Waiting, not refusing.  A campaign that refuses has to be restarted by hand
    at exactly the right moment; one that waits simply starts when the box is
    free.  It still gives up eventually, because "nobody ever looked at it
    again" is the other way a run goes wrong.

    SUSTAINED quiet, and not one clear `ps`, because the thing being waited on
    is a CAMPAIGN and a campaign is a sequence of processes: between two of its
    cells there is a gap of a second or two in which the machine looks idle.
    Starting in that gap buys a collision for the whole run, which is the exact
    failure this gate exists to prevent.
    """
    t0 = time.time()
    announced = False
    quiet = 0
    while True:
        hits = live_probes()
        if not hits:
            quiet += 1
            if quiet >= quiet_polls:
                if announced:
                    print("[gate] machine quiet for %d polls (%.0f s waited); "
                          "starting" % (quiet, time.time() - t0))
                return
            if announced:
                print("[gate] quiet %d/%d ..." % (quiet, quiet_polls))
        else:
            if quiet:
                print("[gate] busy again after %d quiet poll(s); resetting" % quiet)
            quiet = 0
            if not announced:
                print("[gate] another experiment is live; waiting for the machine")
                announced = True
            for h in hits[:2]:
                print("       %s" % h[:150])
        if time.time() - t0 > max_wait_s:
            raise SystemExit("REFUSED: still busy after %.0f min" % (max_wait_s / 60.0))
        time.sleep(WAIT_POLL_S)


def ensure_free(max_wait_s):
    """The per-CELL check: free now, or wait for sustained quiet.

    Deliberately NOT wait_for_free() itself.  That one requires QUIET_POLLS
    consecutive clear polls, which costs (QUIET_POLLS - 1) x WAIT_POLL_S even
    on a completely idle machine -- 40 s per cell here, 84 minutes across a
    126-cell campaign, all of it sleeping.  The sustained-quiet rule exists to
    avoid STARTING inside another campaign's inter-cell gap; once this campaign
    is already running, the question is only "is anyone there right now", and
    the expensive answer is needed only when the answer is yes.
    """
    if not live_probes():
        return
    wait_for_free(max_wait_s)


def gate_ras():
    try:
        r = subprocess.run(["ras-mc-ctl", "--errors"], capture_output=True,
                           text=True, timeout=30)
    except Exception:
        print("[warn] ras-mc-ctl not available -- memory errors are invisible")
        return None
    txt = (r.stdout or "") + (r.stderr or "")
    for line in txt.splitlines():
        low = line.lower()
        if "error" in low and "no " not in low:
            print("[warn] rasdaemon: %s" % line.strip())
    return txt


def gate_db_free_boot():
    """The d__hdm_db row has hard-reset this host four times (CLAUDE.md), and
    every crash boot had run it shortly before dying.  This plan never touches
    HDM, but it does use dram:1, the row the DIMMA1 story was first pinned on,
    and the 2026-08-19 decision re-enabled that only on a db-free boot.  So
    check, and print what was found rather than deciding silently.
    """
    try:
        out = subprocess.run(["journalctl", "-b"], capture_output=True,
                             text=True, timeout=120).stdout
    except Exception:
        print("[warn] cannot read the journal -- db-free boot unverified")
        return None
    hits = [l for l in out.splitlines() if "d__hdm_db" in l]
    real = [l for l in hits if "--allow-hdm-db-nc-risk" in l]
    print("[gate] d__hdm_db mentions this boot: %d (%d with the risk override)"
          % (len(hits), len(real)))
    for l in hits[:4]:
        print("       %s" % l[-150:])
    if real:
        raise SystemExit("REFUSED: this boot has RUN d__hdm_db with the "
                         "override; the dram:1 rows are not re-enabled here.")
    return "\n".join(hits)[:4000]


def enable_bar(bdf):
    """Memory-Space + Bus-Master.  Without it every MMIO read returns 0 and
    every write is dropped, silently (CLAUDE.md)."""
    subprocess.run(["setpci", "-s", bdf, "COMMAND=0x006"], check=False)


def done_cases(csv_path):
    """Case names already in this pass's CSV, so a resumed run skips them."""
    if not os.path.exists(csv_path):
        return set()
    out = set()
    try:
        with open(csv_path) as f:
            for line in f:
                parts = line.split(",")
                if len(parts) > 1:
                    out.add(parts[0].strip().strip('"'))
    except OSError:
        pass
    return out


def main():
    ap = argparse.ArgumentParser(
        description=__doc__,
        formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--out", "--out-dir", dest="out_dir", default=None)
    ap.add_argument("--bdf", default=DEFAULT_BDF)
    ap.add_argument("--reps", type=int, default=REPS)
    ap.add_argument("--rounds", type=int, default=ROUNDS)
    ap.add_argument("--batches", default=",".join(ALL_BATCHES),
                    help="comma list of %s" % ",".join(ALL_BATCHES))
    ap.add_argument("--max-wait-min", type=float, default=180.0,
                    help="how long to wait for the machine to go idle before "
                         "giving up (default 180 min)")
    ap.add_argument("--repair-1a4", default=None, metavar="HEX",
                    help="write this to MSR 0x1a4 on every cpu before reading "
                         "the as-found state, and restore THAT.  Use it when "
                         "the split-0x1a4 gate fires.  Baseline here is 0x20.")
    ap.add_argument("--dry-run", action="store_true")
    args = ap.parse_args()

    globals()["ROUNDS"] = args.rounds

    batches = [b.strip() for b in args.batches.split(",") if b.strip()]
    unknown = set(batches) - set(ALL_BATCHES)
    if unknown:
        raise SystemExit("unknown batch(es): %s" % ",".join(sorted(unknown)))
    cells = build_cells(batches)
    if not cells:
        raise SystemExit("nothing to run")

    ts = time.strftime("%Y%m%d_%H%M")
    out_dir = args.out_dir or os.path.join(REPO, "log", "path1_bw_lat",
                                           "c2c_%s" % ts)

    # A smoke batch is a gate, not a data point: one pass of it, always.
    def reps_for(batch):
        return 1 if batch == "smoke" else args.reps

    total = sum(reps_for(c["batch"]) for c in cells)
    print("=== path1 c2c (cross-core L2 bandwidth) ===")
    print("  batches : %s" % ",".join(batches))
    print("  window  : %d MiB = 16 holders x %d KiB" % (WINDOW // MiB, STRIPE // KiB))
    print("  issuers : %s" % ",".join(str(c) for c in ISSUER_CPUS))
    print("  cond cpu: %d (off-package, neither issuer nor holder)" % CONDUCTOR_CPU)
    print("  rounds  : %d x (rebuild the holder, ONE timed pass)" % ROUNDS)
    print("  cells   : %d, %d runs with repeats" % (len(cells), total))
    print("  out-dir : %s" % out_dir)
    for series in ("IntraC", "InterC", "IntraD", "InterD"):
        print("    %-7s holders %2d-%-2d  home node %d  witness %s"
              % (series, HOLDERS[series][0], HOLDERS[series][-1], HOME[series],
                 core_set(series) if series.endswith("C") else "imc only"))

    if args.dry_run:
        seen = set()
        for c in cells:
            key = (c["batch"], c["actor"], c.get("cold"), c.get("setup_cold"),
                   c.get("holder"), c.get("window"))
            if key in seen:
                continue
            seen.add(key)
            print("\n[dry-run] %s:" % c["case"])
            print("  " + " ".join(cell_argv(c, "<csv>", args.bdf)))
        return 0

    if os.geteuid() != 0:
        raise SystemExit("REFUSED: needs root (MMIO via sysfs resourceN, "
                         "/proc/self/pagemap, mlock, /dev/cpu/*/msr).")
    if not os.path.exists(BIN):
        raise SystemExit("REFUSED: %s not built -- run `make bw_run`" % BIN)

    wait_for_free(args.max_wait_min * 60.0)
    ras = gate_ras()
    dbj = gate_db_free_boot()
    os.makedirs(out_dir, exist_ok=True)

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
                    "cpus_changed": sorted(c for c, v in before.items() if v != want),
                    "values_before": sorted({"0x%x" % v for v in before.values()})}
        print("[msr] repaired 0x1a4 -> 0x%x on %d cpu(s)"
              % (want, len(repaired["cpus_changed"])))
    else:
        pf.read_all()

    # A SPLIT 0x1a4 invalidates a bandwidth run before it starts: some cores
    # prefetch and some do not, so the rate depends on WHICH core a worker
    # landed on and the thread axis stops meaning thread count.
    distinct = sorted(set(pf.saved.values()))
    if len(distinct) > 1:
        by_val = {}
        for cpu, v in pf.saved.items():
            by_val.setdefault(v, []).append(cpu)
        raise SystemExit(
            "REFUSED: MSR 0x1a4 is not uniform across the machine --\n"
            + "\n".join("  0x%x on %d cpu(s): %s"
                        % (v, len(by_val[v]), sorted(by_val[v])[:24])
                        for v in distinct)
            + "\n  This host's baseline is 0x20; repair with --repair-1a4 0x20 "
              "after checking that no live probe owns those cores.")

    manifest = {
        "tool": "python/experiments/path1_bw_lat/run_path1_c2c.py",
        "design_doc": "doc/specs/done/2026-08-20-path1-c2c-l2-bandwidth-plan.zh.md",
        "started_utc": time.strftime("%Y-%m-%dT%H:%M:%SZ", time.gmtime()),
        "git_sha": subprocess.run(["git", "-C", REPO, "rev-parse", "HEAD"],
                                  capture_output=True, text=True).stdout.strip(),
        "argv": sys.argv,
        "bdf": args.bdf, "out_dir": out_dir,
        "reps": args.reps, "rounds": ROUNDS, "batches": batches,
        "issuer_cpus": ISSUER_CPUS, "holders": HOLDERS, "home": HOME,
        "conductor_cpu": CONDUCTOR_CPU,
        "stripe_bytes": STRIPE, "window_bytes": WINDOW,
        "threads": THREADS, "dev_rungs_mops": DEV_RUNGS,
        "warmup_ms": WARMUP_MS, "cold_duration_ms": COLD_DURATION_MS,
        "msr_1a4_before_run": pf.summary(),
        "msr_1a4_repair": repaired,
        "witness": {"IntraC": "core-set xsnp + imc",
                    "InterC": "core-set remote + imc",
                    "IntraD": "imc", "InterD": "imc"},
        "ras_mc_ctl_before": (ras or "").strip()[:4000],
        "journal_hdm_db_this_boot": dbj,
        "cells": [],
    }

    def write_manifest():
        with open(os.path.join(out_dir, "manifest.json"), "w") as f:
            json.dump(manifest, f, indent=2)

    def bail(signum, _frame):
        manifest["interrupted_by_signal"] = signum
        raise KeyboardInterrupt

    signal.signal(signal.SIGINT, bail)
    signal.signal(signal.SIGTERM, bail)

    rc = 0
    armed = False
    try:
        for batch in batches:
            bcells = [c for c in cells if c["batch"] == batch]
            if not bcells:
                continue
            want_pf_off = (bcells[0]["prefetch"] == "off")
            # The prefetch-ON control gets its OWN bracket, and it has to be a
            # separate one: a campaign that armed once and ran both would have
            # to write 0x1a4 mid-flight and could not restore the as-found
            # value if it died between the two.
            if want_pf_off and not armed:
                pf.arm()
                armed = True
                print("[msr] 0x1a4 armed to 0x2f (as found: %s)" % pf.summary())
            elif not want_pf_off and armed:
                pf.restore()
                armed = False
                print("[msr] 0x1a4 restored to %s for the prefetch-ON batch"
                      % pf.summary())

            if any(c["actor"] == "device" for c in bcells):
                enable_bar(args.bdf)

            for rep in range(1, reps_for(batch) + 1):
                pdir = os.path.join(out_dir, batch, "p%d" % rep)
                raw = os.path.join(pdir, "raw")
                os.makedirs(raw, exist_ok=True)
                csv_path = os.path.join(pdir, "bw.csv")
                already = done_cases(csv_path)
                print("\n=== %s pass %d/%d -> %s ==="
                      % (batch, rep, reps_for(batch), pdir))

                for i, cell in enumerate(bcells, 1):
                    if cell["case"] in already:
                        print("  [%3d/%3d] skip %s (already in this pass's CSV)"
                              % (i, len(bcells), cell["case"]))
                        continue
                    # Re-check BEFORE every cell, not just once at the start.
                    # The other session on this box runs its own campaigns, and
                    # one that starts mid-run would silently spoil every cell
                    # from that point on -- measured: a 251 GiB/s cell read
                    # 2.6 GiB/s with a tenant on the same socket.  Waiting a
                    # few minutes per cell beats re-running the campaign.
                    ensure_free(args.max_wait_min * 60.0)
                    argv = cell_argv(cell, csv_path, args.bdf)
                    log = os.path.join(raw, "%s.log" % cell["case"])
                    t0 = time.time()
                    pf.dirty = True
                    with open(log, "w") as lf:
                        lf.write("# " + " ".join(argv) + "\n")
                        lf.flush()
                        try:
                            p = subprocess.run(argv, stdout=lf,
                                               stderr=subprocess.STDOUT,
                                               timeout=CELL_TIMEOUT_S)
                            cell_rc, timed_out = p.returncode, False
                        except subprocess.TimeoutExpired:
                            cell_rc, timed_out = -1, True
                    el = time.time() - t0
                    manifest["cells"].append({
                        "batch": batch, "pass": rep, "index": i,
                        "case": cell["case"], "series": cell["series"],
                        "actor": cell["actor"],
                        "threads": cell.get("threads"),
                        "rung_mops": cell.get("rung"),
                        "rc": cell_rc, "timed_out": timed_out,
                        "elapsed_s": round(el, 3), "log": log,
                        "argv": argv,
                    })
                    print("  [%3d/%3d] %s %-30s %5.1fs%s"
                          % (i, len(bcells), "ok " if cell_rc == 0 else "FAIL",
                             cell["case"], el,
                             "" if cell_rc == 0 else "  rc=%d" % cell_rc))
                    if cell_rc != 0:
                        rc = 1
                    write_manifest()
                # A hard reset eats the last ~30 s of page cache (CLAUDE.md).
                subprocess.run(["sync"])
    except KeyboardInterrupt:
        print("\n[abort] interrupted -- restoring 0x1a4 and writing the manifest")
        rc = 130
    finally:
        pf.restore()
        bad = pf.verify()
        manifest["msr_1a4_restore_mismatch"] = bad
        manifest["finished_utc"] = time.strftime("%Y-%m-%dT%H:%M:%SZ", time.gmtime())
        write_manifest()
        subprocess.run(["sync"])
        if bad:
            print("[ERROR] 0x1a4 not restored on %d cpu(s): %s"
                  % (len(bad), sorted(bad)[:8]))
            rc = rc or 1
        else:
            print("[msr] 0x1a4 restored to the as-found value on every cpu")

    uid, gid = os.environ.get("SUDO_UID"), os.environ.get("SUDO_GID")
    if uid and gid:
        for root, dirs, files in os.walk(out_dir):
            for name in dirs + files:
                try:
                    os.chown(os.path.join(root, name), int(uid), int(gid))
                except OSError:
                    pass
        try:
            os.chown(out_dir, int(uid), int(gid))
        except OSError:
            pass

    print("\n=== done: %s (rc=%d) ===" % (out_dir, rc))
    print("next: python3 python/experiments/path1_bw_lat/check_c2c.py %s" % out_dir)
    return rc


if __name__ == "__main__":
    sys.exit(main())
