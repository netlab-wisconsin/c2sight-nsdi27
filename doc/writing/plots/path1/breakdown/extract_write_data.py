#!/usr/bin/env python3
"""extract_write_data.py - freeze the eight WRITE corners of the June sweep into data/.

D8c: THREE DEVICE WRITE BARS PER PATH (2026-09-02, user; spec
doc/writing/understanding/log.md D8c).  A device write is not one opcode.  The
three write hints the traffic generator can express reach the host as three
different D2H opcodes, and they price differently, so each path draws all
three instead of only the push:

  hint      D2H opcode    what the DCOH keeps    where the data lands
  nc_push   ItoMWr        nothing                host LLC, Modified
  nc        WOWrInvF      nothing                memory
  owned     RdOwnNoData   the line, Modified     the DCOH host cache

The recipes use CANON ONLY -- nothing new is fitted here.  WOWrInvF is the
push bar plus ONE MORE CXL Cross 168 on Path 1 (the ExtCmp round trip, below),
with Mem Wr 50 (event 11-12: one DRAM write, req->ack) hung UNDER the bar as a
parallel strip that starts after the snoop; on Path 3 the second round trip is
hidden under the far snoop and only the strip is added.  RdOwnNoData is the
push bar with Dev Data Push replaced by HMC Install 85 (event 19 T_fill: the
device installs the line, and because it sends no data there is no push).
Whatever is left over stays the unnamed red block, exactly as D8 decided.

THE ExtCmp ROUND TRIP (D8d, 2026-09-03, the user's hypothesis; log.md sixth
round).  A WOWrInvF is the one device write with TWO host->device messages: a
FastGO_WritePull, then, once the write is complete in memory, an ExtCmp (CXL
4.0 trans-layer s3.2.4.2.17-18, s3.2.4.5.6).  The timed op ends at the ExtCmp,
because every June device write carries a Write Barrier (device_arm.c:
SERIALIZE | FENCE_WRITES; traffic_generator.h: a plain write's B fires at DCOH
commit, the barrier stalls until the write completes).  ItoMWr gets only a
GO_WritePull.  So after the push the WOWrInvF bar carries a second
data-and-ExtCmp round trip, drawn as a second CXL Cross at the read's canon
168, and the memory writes -- the holder's write-back and the device's line,
cas_wr/op 2.00 in wr_saturation s3 -- run under it, off the critical path.
WHY PATH 1 ONLY: with no local-SF hit the host sends the FastGO at request
arrival and the round trip overlaps the directory read (Path 2: nc - nc_push
= 30) or the far snoop (Path 3: 15); with a local-SF hit the FastGO waits for
the snoop and the round trip is serial (Path 1: 118 clean holder, 153 dirty).
EXPECTED SHAPE, WRITTEN BEFORE DRAWING: Path 1 model 572 against 557
measured, i.e. 15 OVER (red slashes: a response-class round trip is a little
shorter than the read's 168); Path 3 468 against 542, -74, the same order as
ItoMWr's -59 and RdOwnNoData's -52, the far-holder excess all three share.

The twin of extract_fwd_data.py, for the write bars added on 2026-09-02
(figures work order F1).  The read bars of this figure come from two runs; the
write bars come from ONE, the June cacheline_state_lat sweep, whose
chart/chart_M_W.csv holds the full medians of a store to a line a core holds
Modified.

WHAT IS FROZEN, AND WHY IT IS A FREEZE AND NOT A LOOKUP.  Repo rule: a plot
script reads only data/, never results/ or log/, so that re-reducing a run
cannot silently move a paper figure.  This script therefore writes the whole
per-segment table -- the model recipe included -- into data/write_segments.csv
and records the run, the file sha256 and the git sha in
data/provenance_write.json.

THE MODEL RECIPE (understanding/log.md D8, figures work order F1).  A write to
a line a core holds M costs what the read costs: the home CHA visit is the same
visit, and the snoop changes from SnpData to SnpInv without changing price
(event_latency.md s5, events 24 / 21).  There is NO T_own on these bars -- the
ownership grant is the I-state RFO premium (event 28) and it belongs to the
twin's I-state bars, not here.  The device push write (nc_push = ItoMWr) does
not allocate in the device's host-memory cache, so it has NO HMC Fill; what it
has instead is the DEV DATA PUSH, below.

  IntraC W               S1.S1_M.S1_W            TOR 22 + Snp 38          =  60
  InterD ItoMWr          S1.S1_M.CXL_W-nc_push   D + Dev Data Push 56     = 404
  InterD WOWrInvF        S1.S1_M.CXL_W-nc        D + push 56 + CXL 168    = 572  (+ Mem Wr 50 strip)
  InterD RdOwnNoData     S1.S1_M.CXL_W-owned     D + HMC Install 85       = 433
  InterC W               S1.S0_M.S1_W            TOR 22 + UPI 64 + Snp 38 = 124
  InterC/D ItoMWr        S1.S0_M.CXL_W-nc_push   F + GDir Update 50 + Dev Data Push 56 = 518
  InterC/D WOWrInvF      S1.S0_M.CXL_W-nc        F + GDir Update 50 + push 56          = 518  (+ Mem Wr 50 strip)
  InterC/D RdOwnNoData   S1.S0_M.CXL_W-owned     F + GDir Update 50 + HMC Install 85   = 547

GDir UPDATE (D8i, 2026-09-03, user: "put an extra ~50ns GDir update in path3
rdshared rdownnodata wowrinvf and itomwr").  On Path 3 the far holder's dirty
line -- and the directory bits that ride on it -- is written to memory after
the snoop returns and BEFORE the host answers the device, on all three device
writes: the home CHA issues one more iMC write per op with an M holder than
with an E holder (Sep-03 calibrated 1.00 / 2.20 / 1.00 against 0.03 / 1.03 /
0.01 for RdOwnNoData / WOWrInvF / ItoMWr; July-20 agrees), the write costs the
device +38 / +40 / +40 ns over the E twin in this June sweep (+35 / +40 / +40
write-alone on Sep-03), and it sits inside the home's PRQ residency (+43 / +36
/ +52).  Drawn at the canon price of one exposed DRAM write, 50 (event 11-12,
reduce_fwd_hitme.T_DIRUPD == T_MEMWR), NOT fitted; the bucket key is gdir_upd
and the legend says "GDir Update".  Path 1 gets none: with a same-socket
holder ItoMWr / RdOwnNoData keep the dirty line in the LLC (wr_saturation s3,
cas_wr/op 0.003 / 0.005) and the M premium is not uniform.  Evidence, run by
run: doc/opened_issues/path3_holder_writeback.md.
EXPECTED SHAPE, WRITTEN BEFORE DRAWING: Path 3 residuals fall from +52 / +74 /
+59 to +2 / +24 / +9, i.e. each about 10 under its E twin's (+12 / +36 / +19
against the model without the update) -- the canon 50 against the measured
35-40.  The Mem Wr strip on Path 3 now starts where the GDir Update ends, not
where the snoop ends: the device's own line is written after the holder's.

    D = HMC 120 + CXL 168 + TOR 22 + Snp 38             = 348
    F = HMC 120 + CXL 168 + TOR 22 + UPI 64 + Snp 38    = 412

DEV DATA PUSH (named 2026-09-02, user, second round of F1; it was the unnamed
red block until then).  The device-side tail of a push write.  The host
answers an ItoMWr with ONE message, GO_WritePull (CXL 4.0 transaction layer
s3.2.4.2.11 and table 3-23: no ExtCmp, no separate GO), and once it arrives
the DCOH pulls the 64 B out of the AXI write buffer, sends it on the D2H data
channel and returns B; nothing comes back from the host for the data.  It is
the write twin of HMC Fill -- the device's own work after the host has
answered -- and it is priced from the SAME June run on the ANCHOR bar
InterD ItoMWr, the way HMC Lkup is priced from the self-hit endpoint:

    push = S1.S1_M.CXL_W-nc_push - DEV_DROP - (HMC 120 + CXL 168 + TOR 22 + Snp 38)
         = 407 - 3 - 348 = 56

so the anchor bar's residual is 0 by construction and every other device write
bar (here and in the twin) TESTS the value.  Cross-check, independent
of the drop: HMC Fill 127 - (InterD R 477 - InterD ItoMWr 407) = 57, asserted to
agree within 2 ns.
What it is NOT: a write-back of the holder's dirty line to DRAM.  The
wr_saturation results count 0.003 memory writes per ItoMWr against core-M
lines (2.00 per WOWrInvF), and the write-back shows up in this corner's nc
twin instead (WOWrInvF 560 ns): the nc-minus-nc_push gap is 30 ns with no
holder (P2, 485 vs 455) and 153 with an M holder.

HMC Lkup ON A PUSH WRITE IS AN ASSUMPTION, NOT A MEASUREMENT (work order F1).
Whether the DCOH looks its own cache up before pushing a full line out has not
been measured; the segment is drawn the way the read bar draws it and it is
listed on its own line of the bookkeeping table so the author can strike it.

THE HEIGHT CONVENTION IS THE READ BARS' (2026-09-02, user, second round).
A host bar drops 25 (core stall 22 + L1/L2 lookup 3) and a device bar drops
3, read and write alike, because a device request pays no core pipeline
stall.  D8's uniform 25 rested on a wrong premise (that the read bars drop 25
everywhere) and is withdrawn; --dev-drop survives for the audit table only,
and the push canon is always priced with the fixed DEV_DROP = 3.

Usage:
    python3 extract_write_data.py                    # the June run, device drop 3
    python3 extract_write_data.py --dev-drop 25      # D8's old height, audit only
"""
import argparse
import csv
import hashlib
import importlib.util
import json
import pathlib
import subprocess

HERE = pathlib.Path(__file__).resolve().parent
REPO = HERE.parents[4]
RUN_REL = "results/cacheline_state_lat_20260615_new_s_construction"

# the canon lives in ONE place, the reducer -- this script imports the two
# D8c segment values rather than re-typing them (repo rule: one bookkeeping
# per number).  Spec: doc/writing/understanding/log.md D8c
_spec = importlib.util.spec_from_file_location(
    "reduce_fwd_hitme",
    REPO / "python" / "experiments" / "fwd_hitme_breakdown" / "reduce_fwd_hitme.py")
red = importlib.util.module_from_spec(_spec)
_spec.loader.exec_module(red)

# canon event values (doc/opened_issues/event_latency.md s5), identical to the
# ones plot_path1_breakdown.build_bars() draws on the read bars.
T_TOR, T_SNP, T_UPI = 22, 38, 64

# host bars drop the core pipeline stall (22) + the L1/L2 lookup (3); device
# bars drop only the 3.  Same values as the read bars (reduce_fwd_hitme.BARS).
HOST_DROP = 25
DEV_DROP = 3


def _medians(name):
    out = {}
    with open(REPO / RUN_REL / "chart" / name, newline="") as fh:
        for row in csv.DictReader(fh):
            try:
                out[row["corner"]] = float(row["median_ns"])
            except (KeyError, ValueError):
                continue
    return out


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--dev-drop", type=float, default=DEV_DROP,
                    help="ns removed from the DEVICE write bars' drawn height "
                         "(3, like the device read bars; 25 was D8's old "
                         "convention, kept for the audit table only)")
    a = ap.parse_args()

    w = _medians("chart_M_W.csv")
    r = {}
    for f in ("chart_S_R.csv", "chart_E_R.csv", "chart_M_R.csv"):
        r.update(_medians(f))

    # the two device-internal values, derived from the SAME June run the read
    # bars derive them from (plot_path1_breakdown.build_bars), so the write
    # bars cannot carry a different 120 / 168 than the read bar above them.
    hmc_rd = r["S1.CXL_E.CXL_R-nc"]                                  # 120
    link = r["S1.S1_S.CXL_R-nc"] - hmc_rd - T_TOR                    # 168
    assert (hmc_rd, link) == (120.0, 168.0), (hmc_rd, link)

    # DEV DATA PUSH, priced on the anchor bar InterD W with the FIXED device
    # drop (never the flag): the write's device-side tail is what the anchor
    # bar leaves after the four segments it shares with the read bar above it.
    # See the module docstring.
    push = (w["S1.S1_M.CXL_W-nc_push"] - DEV_DROP
            - (hmc_rd + link + T_TOR + T_SNP))                          # 56
    # cross-check, drop-independent: the read/write differential inside the M
    # family, with the read's own tail (HMC Fill, shared - nc in the M family)
    install_m = r["S1.S1_M.CXL_R-shared"] - r["S1.S1_M.CXL_R-nc"]     # 127
    push_alt = install_m - (r["S1.S1_M.CXL_R-shared"]
                            - w["S1.S1_M.CXL_W-nc_push"])              # 57
    assert push == 56.0 and abs(push - push_alt) <= 2.0, (push, push_alt)

    # D8c: the three device write opcodes, in legend / drawing order.
    OPCODES = [("ItoMWr", "nc_push"), ("WOWrInvF", "nc"), ("RdOwnNoData", "owned")]

    def dev_segs(opcode, cross_upi):
        """The device write bar's serial segments and its parallel strips.
        The four (five, far) serial segments it shares with the read bar above
        it, then the opcode's own tail:
          ItoMWr       Dev Data Push 56 (the anchor, D8)
          WOWrInvF     Dev Data Push 56, then on Path 1 a second CXL Cross 168
                       (the data-and-ExtCmp round trip, D8d); Mem Wr 50 is a
                       PARALLEL strip on both paths (event 11-12: the memory
                       writes run under the round trip, off the critical path)
          RdOwnNoData  HMC Install 85 (event 19 T_fill: install without data;
                       the device sends no data, so no push)
        Returns (serial segments, parallel strips); only the former sum to
        the model.
        """
        segs = [("hmc_rd", hmc_rd), ("link", link), ("tor", T_TOR)]
        par = []
        if cross_upi:
            segs.append(("upi", T_UPI))
        segs.append(("snp", T_SNP))
        if cross_upi:
            # D8i: the far holder's dirty line goes to memory before the
            # device is released -- a serial GDir Update after the snoop
            # returns, on every Path-3 device bar.  See the module docstring.
            segs.append(("gdir_upd", red.T_DIRUPD))
        if opcode == "ItoMWr":
            segs.append(("push", push))
        elif opcode == "WOWrInvF":
            segs.append(("push", push))
            if not cross_upi:
                segs.append(("link", link))          # the ExtCmp round trip
            par.append(("mem_wr", red.T_MEMWR))
        else:
            segs.append(("hmc_install", red.T_FILL))
        return segs, par

    bars = [
        # name, path, requester, opcode-or-W, corner, frame,
        # (serial segments, parallel strips), drop
        ("IntraC W", 1, "IntraC", "W", "S1.S1_M.S1_W", "host TSC",
         ([("tor", T_TOR), ("snp", T_SNP)], []), HOST_DROP),
    ]
    for opcode, hint in OPCODES:
        bars.append((f"InterD {opcode}", 1, "InterD", opcode,
                     f"S1.S1_M.CXL_W-{hint}", "device clock",
                     dev_segs(opcode, False), a.dev_drop))
    bars.append(("InterC W", 3, "InterC", "W", "S1.S0_M.S1_W", "host TSC",
                 ([("tor", T_TOR), ("upi", T_UPI), ("snp", T_SNP)], []),
                 HOST_DROP))
    for opcode, hint in OPCODES:
        bars.append((f"InterC/D {opcode}", 3, "InterC/D", opcode,
                     f"S1.S0_M.CXL_W-{hint}", "device clock",
                     dev_segs(opcode, True), a.dev_drop))

    out = HERE / "data"
    out.mkdir(exist_ok=True)
    rows = []
    for name, path, requester, opcode, corner, frame, (segs, par), drop in bars:
        full = w[corner]
        meas = full - drop
        model = sum(ns for _, ns in segs)        # a parallel strip never sums
        for bucket, ns, parallel in ([(k, v, 0) for k, v in segs]
                                     + [(k, v, 1) for k, v in par]):
            rows.append(dict(bar=name, requester=requester, opcode=opcode,
                             path=path, corner=corner, frame=frame,
                             source_run=RUN_REL.split("/")[-1],
                             bucket=bucket, ns=f"{ns:.0f}", parallel=parallel,
                             model=f"{model:.0f}", measured=f"{meas:.0f}",
                             residual=f"{model - meas:+.0f}",
                             dropped_ns=f"{drop:.0f}",
                             measured_full=f"{full:.0f}"))
    cols = ["bar", "requester", "opcode", "path", "corner", "frame",
            "source_run", "bucket", "ns", "parallel", "model", "measured",
            "residual", "dropped_ns", "measured_full"]
    with open(out / "write_segments.csv", "w", newline="") as fh:
        wtr = csv.DictWriter(fh, fieldnames=cols)
        wtr.writeheader()
        for row in rows:
            wtr.writerow(row)

    src = REPO / RUN_REL / "chart" / "chart_M_W.csv"
    sha = hashlib.sha256(src.read_bytes()).hexdigest()
    (out / "provenance_write.json").write_text(json.dumps(dict(
        run_id="cacheline_state_lat_20260615_new_s_construction",
        run_dir=RUN_REL,
        git_sha=subprocess.run(["git", "rev-parse", "HEAD"], capture_output=True,
                               text=True, cwd=REPO).stdout.strip(),
        sources=[dict(path=f"{RUN_REL}/chart/chart_M_W.csv", sha256=sha)],
        spec="understanding/log.md D8c + D8d (the ExtCmp round trip, 2026-09-03)",
        wowrinvf_recipe=dict(
            path1="push 56 + CXL Cross 168 (the data-and-ExtCmp round trip); "
                  "Mem Wr 50 as a parallel strip from the end of Snp",
            path3="GDir Update 50 (D8i) + push 56; Mem Wr 50 as a parallel "
                  "strip from the end of the GDir Update; the round trip is "
                  "hidden under the far snoop and not drawn"),
        opcodes=["ItoMWr", "WOWrInvF", "RdOwnNoData"],
        canon=dict(mem_wr=red.T_MEMWR, hmc_install=red.T_FILL, push=push,
                   gdir_upd=red.T_DIRUPD),
        gdir_update=dict(
            ns=red.T_DIRUPD, bars="the three Path-3 device write bars (and "
            "InterC/D RdShared via reduce_fwd_hitme); not RdOwn, not the "
            "host bars, not Path 1",
            recipe="canon event 11-12 (one exposed DRAM write), not fitted",
            evidence="doc/opened_issues/path3_holder_writeback.md",
            named="2026-09-03, user (D8i)"),
        derived_from_read_charts=dict(
            hmc_rd=hmc_rd, link=link,
            note="run-internal differentials, identical to the read bars'"),
        segments_from="extract_write_data.py (canon event_latency.md s5)",
        dev_data_push=dict(
            ns=push, anchor_bar="InterD ItoMWr", anchor_corner="S1.S1_M.CXL_W-nc_push",
            recipe="full - DEV_DROP(3) - (hmc_rd + link + T_TOR + T_SNP)",
            cross_check_ns=push_alt,
            cross_check=("install_m - (S1.S1_M.CXL_R-shared - "
                         "S1.S1_M.CXL_W-nc_push), drop-independent"),
            named="2026-09-02, user (was the unnamed residual block)"),
        dev_drop_ns=a.dev_drop, host_drop_ns=HOST_DROP,
        mapping_epoch=None), indent=1))
    print(f"froze {len(bars)} write bars -> {out/'write_segments.csv'}")
    for name, path, requester, opcode, corner, frame, (segs, par), drop in bars:
        model = sum(ns for _, ns in segs)
        print(f"  {name:<21} P{path} full {w[corner]:>5.0f} - {drop:>2.0f} = "
              f"{w[corner]-drop:>5.0f}  model {model:>4.0f}  "
              f"residual {model-(w[corner]-drop):+5.0f}")


if __name__ == "__main__":
    main()
