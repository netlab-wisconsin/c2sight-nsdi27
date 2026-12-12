#!/usr/bin/env python3
"""freeze_i_bars.py - freeze the figure's FOUR no-holder bars into data/i_segments.csv.

Since 2026-09-01 every bar of gdir_lat_breakdown is an I-state (nobody holds
the line) read, so this script freezes the whole figure and there is no second
source any more:

    Path 2   IntraC    S1.S1_R           home = the requester's own socket
             InterD    S1.CXL_R-shared
    Path 4   InterC    S0.S1_R           home = the FAR socket, so the request
             InterC/D  S0.CXL_R-shared   crosses UPI and pays a second CHA visit

ALL FOUR NAMES ARE THE REQUESTER->HOME AXIS, the one the rest of the paper uses:
IntraC crosses nothing, InterC crosses UPI to the far home, InterD crosses CXL
to the device requester, and InterC/D crosses both.  A repeated-label cut was
drawn on 2026-09-01 (both halves labelled InterC / InterC/D) and the user
reverted it the same day -- "这 2 个图的 y 轴应该还是 intraC interD interC
interCD".

The two dirty-holder bars this figure used to draw (S1.S0_M.S1_R and
S1.S0_M.CXL_R-shared, from the August fwd_hitme_breakdown run) MOVED to
../../path1/breakdown/ on 2026-09-01, user request, and
the fwd freeze moved with them -- extract_fwd_data.py, data/fwd_segments.csv,
data/fwd_result.csv and data/provenance.json all live in that directory now.
The two figures split along the mechanism: forwarded reads (a core holds the
line) there, memory reads (nobody does) here.

The four bars come from ONE run, the June cacheline_state_lat sweep, which is
where this repo's I corners have always lived.  Every drawn segment is a canon
value or a run-internal differential:

    TOR Insertion 22, UPI Cross 64, GDir Lkup 67
                                 canon, imported from reduce_fwd_hitme
                                 (T_LLC / T_UPI / H_DRAM), so the number lives
                                 in one place.  (The 22 segment was named
                                 LDir Lkup until 2026-09-01; the lookup names
                                 are strips now, see the figure log.)
    HMC Lkup 120                 S1.CXL_E.CXL_R-nc, the device self-hit endpoint
    CXL Cross 168                S1.S1_S.CXL_R-nc - HMC Lkup - T_LLC
    HMC Fill 127                 S1.S1_S.CXL_R-shared - S1.S1_S.CXL_R-nc

Those three device differentials are derived HERE from the June sweep, and
asserted against the August run's own derivation (read back out of the moved
freeze) so the two runs are still known to agree everywhere they overlap --
which is what lets the twin figure's device bars stand beside these.

DROPPED, as everywhere in this family: the core pipeline stall (22) and the
L1/L2 lookup (3) are out of the bar and out of the total.  A host bar therefore
drops 25 and a device bar drops 3, exactly as reduce_fwd_hitme.BARS does.

WRITE BARS (added 2026-09-02, figures work order F2).  Each of the four read
bars gained a store to the same line, frozen into data/i_write_segments.csv +
data/provenance_i_write.json.  Since D8c (2026-09-02, user) a DEVICE store is
not one bar but THREE, one per D2H write opcode:

    hint      D2H opcode    what the DCOH keeps    where the data lands
    nc_push   ItoMWr        nothing                host LLC, Modified
    nc        WOWrInvF      nothing                memory
    owned     RdOwnNoData   the line, Modified     the DCOH host cache

    Path 2   IntraC W               S1.S1_W               137 ns full
             InterD ItoMWr          S1.CXL_W-nc_push      455
             InterD WOWrInvF        S1.CXL_W-nc           485
             InterD RdOwnNoData     S1.CXL_W-owned        477
    Path 4   InterC W               S0.S1_W               195
             InterC/D ItoMWr        S0.CXL_W-nc_push      570
             InterC/D WOWrInvF      S0.CXL_W-nc           607
             InterC/D RdOwnNoData   S0.CXL_W-owned        595

THE MODEL RECIPE (understanding/log.md D8 / D8c, work order F2).  Nobody holds
the line, so a host store is an RFO: it pays the read's segments plus the
OWNERSHIP GRANT, canon `T_own` = 18 ns (event 28).  A device write does not
allocate the read's HMC Fill; what it carries instead is the opcode's own
tail, and D8c prices all three from CANON, fitting nothing new here:

    ItoMWr       Dev Data Push 56 (the anchor, see below)
    WOWrInvF     Dev Data Push 56 + Mem Wr 50 (event 11-12: one exposed DRAM
                 write, req->ack, the commit its ExtCmp waits for)
    RdOwnNoData  HMC Install 85 (event 19 T_fill) INSTEAD of the push: the
                 device installs the line and sends no data, so there is
                 nothing to push

The home still reads memory on all of them, so GDir Lkup stays at the read's
67.

    IntraC W              TOR 22 + GDir 67 + Own 18                     = 107
    InterD ItoMWr         N + Push 56                                   = 433
    InterD WOWrInvF       N + Push 56 + Mem Wr 50                       = 483
    InterD RdOwnNoData    N + HMC Install 85                            = 462
    InterC W              TOR 22 + UPI 64 + TOR 22 + GDir 67 + Own 18   = 193
    InterC/D ItoMWr       F + Push 56                                   = 519
    InterC/D WOWrInvF     F + Push 56 + Mem Wr 50                       = 569
    InterC/D RdOwnNoData  F + HMC Install 85                            = 548

      N = HMC 120 + CXL 168 + TOR 22 + GDir 67                      = 377
      F = HMC 120 + CXL 168 + TOR 22 + UPI 64 + TOR 22 + GDir 67    = 463

DEV DATA PUSH (named 2026-09-02, user; it was the unnamed red block).  The
device-side tail of a push write: the host answers an ItoMWr with one
GO_WritePull (CXL 4.0 transaction layer s3.2.4.2.11, table 3-23 -- no ExtCmp,
no separate GO), then the DCOH pulls the 64 B out of the AXI write buffer,
sends it D2H and returns B, waiting for nothing more.  The write twin of HMC
Fill.  It is NOT this figure's number: the canon is priced on the twin's
anchor bar, S1.S1_M.CXL_W-nc_push (path1/breakdown/extract_write_data.py,
407 - 3 - 348 = 56), re-derived here from the same June run and asserted
equal, the way the three read differentials are.  On this figure's two device
write bars it is a TEST, not a fit: the residual each leaves is printed
below.

HEIGHT CONVENTION: the read bars' (2026-09-02, user).  A host bar drops 25, a
device bar 3, read and write alike; D8's uniform 25 was written on a wrong
premise and is withdrawn.  --dev-drop is kept for the audit table only.

Usage:  python3 freeze_i_bars.py                 # device drop 3
        python3 freeze_i_bars.py --dev-drop 25   # D8's old height, audit only
"""
from __future__ import annotations

import argparse
import csv
import hashlib
import importlib.util
import json
import pathlib
import subprocess

_ap = argparse.ArgumentParser()
_ap.add_argument("--dev-drop", type=float, default=3.0,
                 help="ns removed from the DEVICE WRITE bars' drawn height "
                      "(3, like the device read bars; 25 was D8's old "
                      "convention, kept for the audit table only)")
_args = _ap.parse_args()

HERE = pathlib.Path(__file__).resolve().parent
REPO = HERE.parents[4]
RUN = REPO / "results/cacheline_state_lat_20260615_new_s_construction"
OUT = HERE / "data"
# the August fwd_hitme_breakdown freeze, for the cross-run check only.  It
# moved to the path-1 figure with the two dirty-holder bars (2026-09-01).
FWD = (HERE.parents[1] / "path1" / "breakdown"
       / "data" / "fwd_segments.csv")
# the twin's write freeze, which owns the Dev Data Push canon (anchor bar
# InterD W of the M family); read back for the cross-figure check
TWIN_W = FWD.parent / "write_segments.csv"

# the canon lives in ONE place, the reducer -- this script imports it rather
# than re-typing 22, 64 and 67 (repo rule: one bookkeeping per number)
_spec = importlib.util.spec_from_file_location(
    "reduce_fwd_hitme",
    REPO / "python" / "experiments" / "fwd_hitme_breakdown" / "reduce_fwd_hitme.py")
red = importlib.util.module_from_spec(_spec)
_spec.loader.exec_module(red)

# ── the June sweep's medians ────────────────────────────────────────────────
meas = {}
for f in ("chart_I_R.csv", "chart_S_R.csv", "chart_E_R.csv", "chart_I_W.csv",
          "chart_M_R.csv", "chart_M_W.csv"):
    with open(RUN / "chart" / f, newline="") as fh:
        for r in csv.DictReader(fh):
            try:
                meas[r["corner"]] = float(r["median_ns"])
            except (KeyError, ValueError):
                continue

# ── the three device segment values, derived from THIS run ──────────────────
# Same three differentials the path-1 figure derives; they used to be read out
# of the August freeze and are now computed here, because this figure no longer
# holds that freeze.
d_int = meas["S1.CXL_E.CXL_R-nc"]                                       # 120
link = meas["S1.S1_S.CXL_R-nc"] - d_int - red.T_LLC                     # 168
install = meas["S1.S1_S.CXL_R-shared"] - meas["S1.S1_S.CXL_R-nc"]       # 127
# Dev Data Push, re-derived from the twin's anchor bar in THIS run (the M
# family's push write minus the device drop minus the four segments it shares
# with the read above it) and asserted against the twin's frozen value.
DEV_DROP = 3
push = (meas["S1.S1_M.CXL_W-nc_push"] - DEV_DROP
        - (d_int + link + red.T_LLC + red.T_SNP))                       # 56

# The two runs must still agree on the values they share.  The twin figure
# draws HMC Lkup / CXL Cross / HMC Fill from the August run on bars that sit
# beside these ones in the same float, so a drift would put two different
# numbers under one name.  Assert it rather than assume it.
aug = {}
with open(FWD, newline="") as fh:
    for r in csv.DictReader(fh):
        if r["bar"] == "InterC/D GDir":
            aug[r["bucket"]] = float(r["ns"])
for bucket, want in (("hmc_rd", d_int), ("link", link), ("hmc_fill", install)):
    assert aug[bucket] == want, (
        f"the June sweep and the August fwd_hitme_breakdown run disagree on "
        f"{bucket}: {want} here vs {aug[bucket]} in {FWD} -- the two figures "
        f"of this float would draw two different numbers under one name")
twin_push = None
with open(TWIN_W, newline="") as fh:
    for r in csv.DictReader(fh):
        if r["bar"] == "InterD ItoMWr" and r["bucket"] == "push":
            twin_push = float(r["ns"])
assert twin_push == push, (
    f"Dev Data Push: {push} derived here vs {twin_push} frozen by the twin "
    f"({TWIN_W}) -- run the twin's extract_write_data.py first, or the two "
    f"figures would draw two different numbers under one name")

# ── the four bars ───────────────────────────────────────────────────────────
# dropped_ns: host 25 = core stall 22 + L1/L2 3; device 3 = L1/L2 only.  Same
# values as reduce_fwd_hitme.BARS, for the same reason.
#
# TWO `tor` SEGMENTS ON THE PATH-4 BARS, and that is the whole difference
# between the two groups: a far home means the request lands at the requester's
# own CHA first (a miss), crosses UPI, and opens a SECOND TOR transaction at
# the home.  Only a REQUEST crossing pays that second insertion.  The order of
# the rows in the CSV is the order they are drawn, so it matters.
# THE DEVICE READ BARS ARE NAMED BY OPCODE since 2026-09-03 (user: "put
# rdowned on the plot"): "<requester> <opcode>", the write bars' convention,
# because a device requester now has TWO read bars.  The plot script splits
# the name on its first space; a host read bar has no opcode and stays "R".
# RdOwn = the `owned` read hint on a miss (fpga_spec.md s4.5): data comes back
# and the DCOH installs in E.  SAME RECIPE AS RdShared, no new segment and no
# fit -- the snoop changes class without changing price (events 24 / 21, the
# rule the write bars lean on) and event 19 prices install-in-E at 80 against
# T_fill 85, inside one segment's noise.  Whatever RdOwn costs over or under
# RdShared lands in the residual block.  SHAPE WRITTEN BEFORE DRAWING: Path 2
# -33 beside RdShared's -30 (540 vs 537 full); Path 4 -4 beside +1 (597 vs 592).
# ── the D2C relay premium (2026-09-04, author's decision) ───────────────────
# `H_DRAM` = 67 is a HOST-measured constant: what a CORE's memory access costs.
# A core gets Direct2Core -- the M2M returns the line straight to the requesting
# tile and skips the home CHA -- and the device does not, so the device's fill
# has to be relayed by the home.  Measured on this host
# (log/d2c_return_path/v1_20260904, results README s2.5b): M2M `DIRECT2CORE`
# taken reads 0.995/op on a host DRAM read and 0.012/op on the device's, and the
# device's memory exposure is 62 ns against the host's 32 on the same run.
# So a device bar is priced 30 ns above the host constant.
#
# THIS IS A HYPOTHESIS, NOT A MEASURED SEGMENT, and every bar that carries it is
# STARRED on the figure and in the caption.  What is measured is the 30 ns and
# the D2C asymmetry.  What is ASSUMED is that the 30 ns IS the missing relay.
# The one clean discriminator -- the host with D2C denied, anchor unchanged --
# is not runnable with today's tools (results README s0 and s7): the only lever
# for denying D2C also puts the home CHA on the critical path for a snoop, so
# the two cannot be separated.  The author's reading (2026-09-04) is that the
# relay exposes more than a mesh route -- the TOR entry also has to queue for a
# response -- and that 30 ns is a reasonable size for that.
#
# WHICH BARS.  Only the device bars that actually DRAW a `gdir` segment:
# RdShared, RdOwn and ItoMWr -- and, since 2026-09-04 (ninth round), only on
# PATH 2.  `RdOwnNoData` has no bar (folded into RdOwn,
# device_write_opcodes/README.md) and `WOWrInvF` is drawn UNDIVIDED under
# `unexplained`, its segment model withdrawn as a claim, so pricing a withdrawn
# model with a hypothesis would mean nothing.  Both keep the host constant;
# their `model` column is therefore on a DIFFERENT basis from the starred bars,
# which is recorded in log.md rather than papered over.
#
# NEAR HOME ONLY (2026-09-04, ninth round, author: "path4 device 的 97ns 的 dram
# read 改回 67ns").  The premium came off the three Path-4 device bars and the
# far-home bars are back on the host constant 67.  Path 4's home is on the OTHER
# socket, so the line leaves the M2M onto UPI whoever asked for it: there is no
# Direct2Core shortcut for the far host bar either, and `H_DRAM` = 67 is
# therefore already the right basis on that path.  Pricing a relay there would
# have charged the device for a shortcut nobody on Path 4 gets.  The three
# Path-2 bars keep it, so this file still draws `gdir` at two lengths and the
# star still fires -- see the star note in plot_gdir_lat_breakdown.py.
D2C_RELAY = 30
H_DRAM_DEV = red.H_DRAM + D2C_RELAY          # 67 -> 97, NEAR HOME ONLY

_dev_near = [("hmc_rd", d_int), ("link", link), ("tor", red.T_LLC),
             ("gdir", H_DRAM_DEV), ("hmc_fill", install)]
_dev_far = [("hmc_rd", d_int), ("link", link), ("tor", red.T_LLC),
            ("upi", red.T_UPI), ("tor", red.T_LLC), ("gdir", red.H_DRAM),
            ("hmc_fill", install)]
BARS = [
    ("IntraC", 2, "S1.S1_R", 25,
     [("tor", red.T_LLC), ("gdir", red.H_DRAM)]),
    ("InterD RdShared", 2, "S1.CXL_R-shared", 3, list(_dev_near)),
    ("InterD RdOwn", 2, "S1.CXL_R-owned", 3, list(_dev_near)),
    ("InterC", 4, "S0.S1_R", 25,
     [("tor", red.T_LLC), ("upi", red.T_UPI), ("tor", red.T_LLC),
      ("gdir", red.H_DRAM)]),
    ("InterC/D RdShared", 4, "S0.CXL_R-shared", 3, list(_dev_far)),
    ("InterC/D RdOwn", 4, "S0.CXL_R-owned", 3, list(_dev_far)),
]

rows = []
for name, path, corner, dropped, segs in BARS:
    model = sum(ns for _, ns in segs)
    measured = meas[corner] - dropped
    for bucket, ns in segs:
        rows.append(dict(bar=name, path=path, corner=corner, bucket=bucket,
                         ns=round(ns), parallel=0, model=round(model),
                         measured=round(measured),
                         residual=round(model - measured),
                         dropped_ns=dropped,
                         measured_full=round(meas[corner])))

cols = ["bar", "path", "corner", "bucket", "ns", "parallel", "model",
        "measured", "residual", "dropped_ns", "measured_full"]
with open(OUT / "i_segments.csv", "w", newline="") as fh:
    w = csv.DictWriter(fh, fieldnames=cols)
    w.writeheader()
    for r in rows:
        w.writerow(r)

(OUT / "provenance_i.json").write_text(json.dumps(dict(
    bars=[b[0] for b in BARS],
    corners=[b[2] for b in BARS],
    paths={"Path 2": ["S1.S1_R", "S1.CXL_R-shared", "S1.CXL_R-owned"],
           "Path 4": ["S0.S1_R", "S0.CXL_R-shared", "S0.CXL_R-owned"]},
    run_dir=str(RUN.relative_to(REPO)),
    measured_from="chart/chart_I_R.csv median_ns, minus dropped_ns",
    segments_from=("canon reduce_fwd_hitme.T_LLC / T_UPI / H_DRAM; hmc_rd, "
                   "link and hmc_fill derived from this run's own "
                   "S1.CXL_E.CXL_R-nc / S1.S1_S.CXL_R-nc / "
                   "S1.S1_S.CXL_R-shared"),
    cross_run_check=("hmc_rd / link / hmc_fill agree with the August "
                     "fwd_hitme_breakdown freeze now held by "
                     "path1/breakdown/data/"),
    git_sha=subprocess.run(["git", "rev-parse", "HEAD"], capture_output=True,
                           text=True, cwd=REPO).stdout.strip()), indent=1))

# ── the four WRITE bars ─────────────────────────────────────────────────────
# T_own = 18, canon event 28 (event_latency.md s5: host RFO 16-24 ns, canon 18).
# It has no home in reduce_fwd_hitme, whose bars are all reads, so it is
# declared here -- the ONE place this figure's write model lives.
T_OWN = 18
# D8c: the three device write opcodes, in legend / drawing order.
OPCODES = [("ItoMWr", "nc_push"), ("WOWrInvF", "nc"), ("RdOwnNoData", "owned")]


def dev_segs(opcode, far):
    """Spec: understanding/log.md D8c.  Shared segments (the read bar's, no
    HMC Fill), then the opcode's tail: push 56 / push 56 + Mem Wr 50 /
    HMC Install 85."""
    segs = [("hmc_rd", d_int), ("link", link), ("tor", red.T_LLC)]
    if far:
        segs += [("upi", red.T_UPI), ("tor", red.T_LLC)]
    # the premium goes on the DRAWN device bars only, and only on the NEAR home
    # (ninth round); WOWrInvF is undivided and RdOwnNoData has no bar, so both
    # keep the host constant on either path (see D2C_RELAY)
    segs.append(("gdir", H_DRAM_DEV if (opcode == "ItoMWr" and not far)
                 else red.H_DRAM))
    if opcode == "ItoMWr":
        segs.append(("push", push))
    elif opcode == "WOWrInvF":
        segs += [("push", push), ("mem_wr", red.T_MEMWR)]
    else:
        segs.append(("hmc_install", red.T_FILL))
    return segs


W_BARS = [("IntraC W", 2, "IntraC", "W", "S1.S1_W", 25,
           [("tor", red.T_LLC), ("gdir", red.H_DRAM), ("own", T_OWN)])]
W_BARS += [(f"InterD {op}", 2, "InterD", op, f"S1.CXL_W-{h}", _args.dev_drop,
            dev_segs(op, False)) for op, h in OPCODES]
W_BARS.append(("InterC W", 4, "InterC", "W", "S0.S1_W", 25,
               [("tor", red.T_LLC), ("upi", red.T_UPI), ("tor", red.T_LLC),
                ("gdir", red.H_DRAM), ("own", T_OWN)]))
W_BARS += [(f"InterC/D {op}", 4, "InterC/D", op, f"S0.CXL_W-{h}", _args.dev_drop,
            dev_segs(op, True)) for op, h in OPCODES]
wrows = []
for name, path, requester, opcode, corner, dropped, segs in W_BARS:
    model = sum(ns for _, ns in segs)
    measured = meas[corner] - dropped
    for bucket, ns in segs:
        wrows.append(dict(bar=name, requester=requester, opcode=opcode,
                          path=path, corner=corner, bucket=bucket,
                          ns=round(ns), parallel=0, model=round(model),
                          measured=round(measured),
                          residual=round(model - measured),
                          dropped_ns=round(dropped),
                          measured_full=round(meas[corner])))
# the write CSV carries two columns the read one does not (D8c); the read
# freeze above keeps `cols` unchanged.
wcols = ["bar", "requester", "opcode"] + cols[1:]
with open(OUT / "i_write_segments.csv", "w", newline="") as fh:
    w = csv.DictWriter(fh, fieldnames=wcols)
    w.writeheader()
    for r in wrows:
        w.writerow(r)
_src = RUN / "chart" / "chart_I_W.csv"
(OUT / "provenance_i_write.json").write_text(json.dumps(dict(
    bars=[b[0] for b in W_BARS],
    corners=[b[4] for b in W_BARS],
    spec="understanding/log.md D8c",
    opcodes=[op for op, _ in OPCODES],
    canon=dict(mem_wr=red.T_MEMWR, hmc_install=red.T_FILL, push=push,
               own=T_OWN),
    run_dir=str(RUN.relative_to(REPO)),
    sources=[dict(path=str(_src.relative_to(REPO)),
                  sha256=hashlib.sha256(_src.read_bytes()).hexdigest())],
    measured_from="chart/chart_I_W.csv median_ns, minus dropped_ns",
    segments_from=("canon reduce_fwd_hitme.T_LLC / T_UPI / H_DRAM plus "
                   "T_own = 18 (event_latency.md s5 event 28) and the two "
                   "D8c device-write segments T_MEMWR = 50 (event 11-12) / "
                   "T_FILL = 85 (event 19); hmc_rd and link derived from "
                   "this run's own read corners; push re-derived from this "
                   "run's S1.S1_M.CXL_W-nc_push and asserted against the "
                   "twin's write_segments.csv"),
    dev_data_push=dict(ns=push, canon_owner=str(TWIN_W.relative_to(REPO)),
                       recipe="S1.S1_M.CXL_W-nc_push - 3 - (hmc_rd + link + "
                              "T_LLC + T_SNP)"),
    dev_drop_ns=_args.dev_drop, host_drop_ns=25,
    not_measured=("whether the DCOH looks its own cache up before a push "
                  "write -- HMC Lkup is drawn on the device write bars by "
                  "analogy with the read bars"),
    mapping_epoch=None,
    git_sha=subprocess.run(["git", "rev-parse", "HEAD"], capture_output=True,
                           text=True, cwd=REPO).stdout.strip()), indent=1))

seen = set()
for r in rows:
    if r["bar"] in seen:
        continue
    seen.add(r["bar"])
    print(f"  Path {r['path']}  {r['bar']:<8} {r['corner']:<16} "
          f"model {r['model']:>4} measured {r['measured']:>4} "
          f"residual {r['residual']:+d} "
          f"(full {r['measured_full']}, dropped {r['dropped_ns']})")
print(f"froze {len(BARS)} no-holder read bars -> {OUT / 'i_segments.csv'}")
seen = set()
for r in wrows:
    if r["bar"] in seen:
        continue
    seen.add(r["bar"])
    print(f"  Path {r['path']}  {r['bar']:<21} {r['corner']:<18} "
          f"model {r['model']:>4} measured {r['measured']:>4} "
          f"residual {r['residual']:+d} "
          f"(full {r['measured_full']}, dropped {r['dropped_ns']})")
print(f"froze {len(W_BARS)} write bars -> {OUT / 'i_write_segments.csv'}")
