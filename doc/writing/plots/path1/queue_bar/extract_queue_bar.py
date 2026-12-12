#!/usr/bin/env python3
"""Freeze the queue-bar segments for all four paths.

Figure work order 2026-09-02 F5; segment table: doc/writing/understanding/log.md §3.3.

One row per (path, bar, segment).  Every row carries its own source, because
the four bars of one figure come from four different runs and the caption has
to say so.

Sources, all read ONCE here and never by the plot script:

  P1 host read   path1/bwlat/data/summary_ldir_intraC.csv  (unrel)
  P1 device read path1/bwlat/data/unrel/summary_nc_ldir_interD.csv
  P2 host read   _archive/path2_bw_lat_curve/data/breakdown_segments.csv  (dram)
  P2 device read _archive/path2_bw_lat_curve/data/device_decomp.csv
                 + doc/closed_issues/device_bw_lat/README.md (the `shared`
                   s1dram row) + log/device_bw_lat_adm (PRQ TOR residency)
  P3 host read   path1/bwlat/data/summary_ldir_interC.csv  (unrel)
  P3 device read path1/bwlat/data/unrel/summary_nc_ldir_interCD.csv
  P4 host read   log/host_bw_lat/decomp_s0mem_20260902_e2b_analysis/decomp_summary.csv  (E2)
  P4 device read doc/closed_issues/device_bw_lat/README.md (`nc` s0dram row)

  P2 / P4 host write  log/host_bw_lat/wbladder_s{1,0}mem_20260903_analysis
                 -- the SAME-OP self-load (--pressure-dir wb), which replaced
                 the NT-store pressure on 2026-09-03.  See the WRITE bars
                 section below for why that swap is what makes these bars
                 splittable.

The two DEVICE write bars are not frozen yet; the plot script draws the bars it
finds.

Usage:  python3 doc/writing/plots/path1/queue_bar/extract_queue_bar.py
"""
from __future__ import annotations

import csv
import datetime
import hashlib
import json
import os
import subprocess
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
PLOTS = os.path.dirname(os.path.dirname(HERE))
REPO = os.path.abspath(os.path.join(PLOTS, "..", "..", ".."))
ARCH = os.path.join(PLOTS, "_archive")
#: the LDir self-load freeze left the archive in the 2026-09-02 path/module
#: reorganisation -- it is Path 1 and Path 3's own bwlat figure now.
LDIR = os.path.join(PLOTS, "path1", "bwlat")
DATA = os.path.join(HERE, "data")

U_GHZ = 2.3        # uncore, MSR 0x620 = 0x1717 (the probe pins it)
DCLK_GHZ = 2.4     # iMC DCLK, DDR5-4800 assumption -- see the E2 blind spots

SRC = {}           # path -> {file: sha256}


def sha(path):
    h = hashlib.sha256()
    with open(path, "rb") as fh:
        for b in iter(lambda: fh.read(1 << 16), b""):
            h.update(b)
    return h.hexdigest()


def note_src(tag, path):
    SRC.setdefault(tag, {})[os.path.relpath(path, REPO)] = sha(path)


def rows_of(path):
    with open(path, newline="") as fh:
        return list(csv.DictReader(fh))


# --------------------------------------------------------------- P1 / P3 ---
def ldir_host_bar(path_id, csv_name, ceiling_note):
    """A flat host read bar: the whole loaded p50 is `unloaded`, the growth is
    `Other`.  ldir's probe reports no window decomposition, and the growth is
    1-2 ns, so inventing segments for it would be dishonest -- the flatness IS
    the result."""
    f = os.path.join(LDIR, "data", csv_name)
    note_src(path_id, f)
    parked = top = None
    for r in rows_of(f):
        if r["curve"] != "unrel":
            continue
        if r["rung"] == "parked":
            parked = r
        ach = float(r["press_achieved_gib_s_median"])
        if top is None or ach > float(top["press_achieved_gib_s_median"]):
            top = r
    solo = float(parked["co_p50_ns_median"])
    load = float(top["co_p50_ns_median"])
    x = float(top["press_achieved_gib_s_median"]) * 1.073741824   # GiB/s -> GB/s
    return [
        dict(segment="unloaded", ns=solo, kind="unloaded"),
        dict(segment="other", ns=max(0.0, load - solo), kind="added"),
    ], dict(total_ns=load, unloaded_ns=solo, load_gb_s=x,
            p25_ns=float(top["co_samp_p25_ns"]), p75_ns=float(top["co_samp_p75_ns"]),
            source=os.path.relpath(f, REPO), note=ceiling_note)


def ldir_dev_bar(path_id, csv_name, note):
    """The device read bar on the core-M paths.  The plateau rung, NOT the
    unpaced one: at rate_mops_target = 0 the generator is unpaced and the
    latency (3632 / 3438 ns) is the ISSUE ENGINE starving, not the path
    queueing -- ldir_bw_lat's own README says so.  The plateau is the highest
    PACED rung."""
    f = os.path.join(LDIR, "data", "unrel", csv_name)
    note_src(path_id, f)
    rr = rows_of(f)
    solo = [r for r in rr if float(r["rate_mops_target"]) < 0][0]
    paced = [r for r in rr if float(r["rate_mops_target"]) > 0]
    top = max(paced, key=lambda r: float(r["achieved_bw_gb_s_median"]))
    s = float(solo["lat_p50_ns_median"])
    l = float(top["lat_p50_ns_median"])
    return [
        dict(segment="unloaded", ns=s, kind="unloaded"),
        dict(segment="other", ns=max(0.0, l - s), kind="added"),
    ], dict(total_ns=l, unloaded_ns=s,
            load_gb_s=float(top["achieved_bw_gb_s_median"]),
            p25_ns=float(top["lat_samp_p25_ns"]), p75_ns=float(top["lat_samp_p75_ns"]),
            source=os.path.relpath(f, REPO), note=note)


# -------------------------------------------------------------------- P2 ---
# P2 and P4 share ONE recipe and ONE instrument.  Both are host_bw_lat_probe
# runs taken on 2026-09-02 with the prefetchers OFF, four CHA groups each:
#   log/host_bw_lat/decomp_s1mem_20260902_e2b_*   P2 (S1 cores, S1 memory)
#   log/host_bw_lat/decomp_s0mem_20260902_e2b_*   P4 (S1 cores, S0 memory)
# The archived P2 breakdown (2026-08-18, prefetch ON, 407.6 ns) is superseded:
# putting it beside a prefetch-OFF P4 bar would compare two machine states.
#
# The segment recipe is the archived figure's, unchanged:
#   Core       solo p50 - solo TOR Svc
#   IRQ        loaded RxC.IRQ residency - solo
#   TOR Svc    the solo TOR residency, taken from the AGGREGATE-IA pair when
#              the demand-class solo exceeds the victim-only offcore bound
#              (it does on both paths: 166.2 > 130.6 and 104.5 > 90.4), which
#              is the archived figure's own rule
#   TOR Queue  loaded demand-class TOR residency - solo TOR Svc, minus any
#              nested inner window
#   Home RRQ   P4 only: the ADDED home-CHA RRQ residency, nested inside the
#              requester's TOR window
#   RPQ        the ADDED iMC read-pending-queue residency, nested inside that
#   Other      the remainder, so the stack closes on the measured p50
def _decomp(prefix):
    f = os.path.join(REPO, "log", "host_bw_lat",
                     "decomp_%s_20260902_e2b_analysis" % prefix,
                     "decomp_summary.csv")
    rr = {float(r["target"]): r for r in rows_of(f)}
    return f, rr[0.0], rr[-1.0]


def _host_bar(prefix, tag, nested_home, note):
    f, solo, top = _decomp(prefix)
    note_src(tag, f)
    g = lambda r, k: float(r[k])
    p50 = g(top, "p50")
    tor_svc = g(solo, "ia_res")            # the victim-bounded solo residency
    core = g(solo, "p50") - tor_svc
    irq = g(top, "ing_res") - g(solo, "ing_res")
    tor_all = g(top, "drd_res") - tor_svc  # everything added inside the TOR
    segs = [dict(segment="core", ns=core, kind="unloaded"),
            dict(segment="irq", ns=irq, kind="added"),
            dict(segment="tor_svc", ns=tor_svc, kind="unloaded")]
    rpq = g(top, "rpq_res_ns") - g(solo, "rpq_res_ns")
    if nested_home:
        home = g(top, "rrq_res") - g(solo, "rrq_res")
        segs += [dict(segment="tor_q", ns=tor_all - home, kind="added"),
                 dict(segment="home_rrq", ns=home - rpq, kind="added"),
                 dict(segment="rpq", ns=rpq, kind="added")]
    else:
        segs += [dict(segment="tor_q", ns=tor_all - rpq, kind="added"),
                 dict(segment="rpq", ns=rpq, kind="added")]
    rest = p50 - sum(s["ns"] for s in segs)
    # `Other` is DEFINED as the remainder so the stack closes.  A NEGATIVE
    # remainder means the class-aggregate windows over-cover the victim's own
    # p50; it is recorded in the note rather than drawn, because a negative
    # segment cannot be stacked and hiding it would be worse.
    segs.append(dict(segment="other", ns=max(0.0, rest), kind="added"))
    if rest < -0.05:
        note = note + "; segments OVER-cover the p50 by %.1f ns (%.1f %%)" % (
            -rest, -rest / p50 * 100.0)
    return segs, dict(total_ns=p50, unloaded_ns=g(solo, "p50"),
                      load_gb_s=g(top, "ach_gib_s") * 1.073741824,
                      source=os.path.relpath(f, REPO), note=note)


# ---- the WRITE bars (SAME-OP, 2026-09-03) ---------------------------------
# THE PRESSURE IS NOW THE PROBE'S OWN OPERATION, and that is what makes these
# bars splittable at all.  Until 2026-09-03 the write pressure was a full-line
# NT store stream while the probe timed a CLFLUSH writeback -- two different
# requests, so every CHA window in the run described the NT stores and none of
# it could be attributed to the probe.  `--pressure-dir wb` makes each of the
# 31 workers do the probe's loop instead (seed a 64-line sub-batch dirty with
# ordinary stores, MFENCE, flush it back, MFENCE), so one opcode filter now
# picks out one kind of request everywhere in the run.
#
#   ds       doc/specs/2026-09-03-wr-selfload-sameop-ds.zh.md (+ revision 1)
#   results  doc/opened_issues/wr_selfload/README.md section 2e
#   runs     log/host_bw_lat/wbladder_s{1,0}mem_20260903_*
#
# THE SEGMENT RECIPE, and how it differs from the read bar's:
#
#   Core     parked p50 minus the parked CLFlush-class window.  On the parked
#            rung that window's TOR inserts equal the victim's sample count
#            EXACTLY (14 336 = 14 336, six of six reps), so it is the probe
#            and nothing else -- the only group in the run of which that is
#            true.  The read bar also subtracts its parked ingress window;
#            this one must NOT, because the parked IRQ window is ambient
#            (1.7 M inserts against the probe's 14 336) and subtracting it
#            drives Core negative.  So the probe's own pre-TOR wait is inside
#            this Core figure.  ds revision 1 item 2.
#   IRQ      the loaded ingress residency, in full -- 0.2-0.4 ns, because at
#            this kernel's ceiling nothing is waiting at the CHA door.
#   TOR Svc  the loaded CLFlush-class window.  There is no TOR Queue segment
#            because the window does not grow: 91.1 -> 86.6 ns on Path 2 and
#            215.1 -> 209.4 on Path 4, i.e. it falls slightly.
#   Home WBQ Path 4 only, nested inside TOR Svc and subtracted out of it, the
#            way the read bar nests Home RRQ.  A far writeback arrives at the
#            home CHA on the WBQ at 1.003 inserts per flushed line.  NESTING IS
#            ASSUMED, not witnessed: the requester's entry is taken to be open
#            while the home handles the write.
#
# NO WPQ SEGMENT, and that is a measurement.  The knees variant of this figure
# draws the iMC write-pending queue AFTER the TOR and adds it to the total, on
# the event-11 reading that a write's TOR entry ends at the WPQ-accept ack.
# Under the same-op load that overshoots the probe's own p50 by 58 % on Path 2
# (160.0 against 101.0) and 20 % on Path 4.  Without it the stack closes to
# within 1.1 % on both paths.  So the WPQ's 60 / 47 ns sits behind the point
# where the probe's MFENCE retires, not in front of it.
#
# THE NT-STORE BARS ARE NOT DELETED, they are superseded: the runs stay in
# log/ and section 2b of the results doc still owns them.  They answer
# "what does a writeback cost while 31 cores stream NT stores past it", which
# is a different question from this figure's.
def _wb_decomp(prefix):
    f = os.path.join(REPO, "log", "host_bw_lat",
                     "wbladder_%s_20260903_analysis" % prefix,
                     "wr_decomp_summary.csv")
    rr = {float(r["target"]): r for r in rows_of(f)}
    return f, rr[0.0], rr[-1.0]


def _write_bar(prefix, tag, nested_home, note):
    """Core + IRQ + TOR of the average writeback at this path's write ceiling.

    Read `total_ns` against `probe p50` in the note before quoting a segment:
    the stack is built from class windows (means, Little's law) and the p50 is
    one sample of the same traffic, so agreeing to ~1 % is the evidence that
    the class really is the probe's request.
    """
    f, solo, top = _wb_decomp(prefix)
    note_src(tag, f)
    g = lambda r, k: float(r[k]) if r[k] not in ("", None) else 0.0
    core = g(solo, "core_ns")
    irq, tor = g(top, "ing_res"), g(top, "clf_res")
    segs = [dict(segment="core", ns=core, kind="unloaded"),
            dict(segment="irq", ns=irq, kind="added")]
    home = g(top, "wbq_res") if nested_home else 0.0
    segs.append(dict(segment="tor_svc", ns=tor - home, kind="added"))
    if home > 0.0:
        segs.append(dict(segment="home_wbq", ns=home, kind="added"))
    total = core + irq + tor
    p50 = g(top, "p50")
    ev = ("Core %.1f = parked p50 %.1f - parked CLFlush window %.1f (that "
          "window's inserts ARE the probe's samples, 1.000); IRQ %.1f -> "
          "%.2f ns; CLFlush-class TOR %.1f -> %.1f (it does not grow); "
          "stack %.1f vs probe p50 %.1f (%+.1f %%).  iMC WPQ %.0f -> %.0f ns "
          "is NOT added: it overshoots the p50.  Opcode identity at the "
          "ceiling: %.3f CLFlush inserts and %.3f RFO inserts per flushed "
          "line" %
          (core, g(solo, "p50"), g(solo, "clf_res"), g(solo, "ing_res"),
           irq, g(solo, "clf_res"), tor, total, p50,
           100.0 * (total / p50 - 1.0) if p50 else 0.0,
           g(solo, "wpq_res_ns"), g(top, "wpq_res_ns"),
           g(top, "clf_ins_op"), g(top, "rfo_ins_op")))
    if home > 0.0:
        ev += ("; home WBQ %.1f ns at %.3f inserts/line, drawn nested inside "
               "TOR Svc" % (home, g(top, "wbq_ins_op2")))
    return segs, dict(total_ns=total, unloaded_ns=g(solo, "p50"),
                      load_gb_s=g(top, "ach_gib_s") * 1.073741824,
                      p25_ns=g(top, "p25"), p75_ns=g(top, "p75"),
                      stall_frac=g(top, "stall_frac"),
                      source=os.path.relpath(f, REPO), note=note + " | " + ev)


def p2_write_bar():
    return _write_bar(
        "s1mem", "path2", False,
        "host_bw_lat_probe --pressure-dir wb --victim-op write, prefetch OFF, "
        "2026-09-03 (same-op self-load). NOT BIMODAL: 0.06 % of samples past "
        "3x the parked p50, against 83 % under the old NT-store pressure. The "
        "near path puts no writes on the home's WBQ. THE CEILING IS THE "
        "INSTRUCTION'S: CLFLUSH is architecturally ordered, so 31 cores reach "
        "only 15.8 GiB/s -- a seventh of the NT ceiling -- and this bar is "
        "the shape of the path up to that load, not above it")


def p4_write_bar():
    return _write_bar(
        "s0mem", "path4", True,
        "same instrument as the P2 write bar. The home segment is the WBQ, "
        "not the RRQ. NOT BIMODAL: 0.05 % stalled. The far kernel moves THREE "
        "media operations per flushed line -- one RFO read, one data write and "
        "one home DIRECTORY write (m2m_dir_update 1.008/line, cas_wr 2.00), "
        "which the near path does not pay at all")


def p2_host_bar():
    return _host_bar("s1mem", "path2", False,
                     "host_bw_lat_probe, prefetch OFF, 2026-09-02; the home "
                     "is the requester's own socket, so there is no separate "
                     "home window to nest")


def p2_dev_bar():
    f = os.path.join(ARCH, "path2_bw_lat_curve", "data", "device_decomp.csv")
    note_src("path2", f)
    # Unloaded split, FPGA frame: pre-media 325 + device 238 = 562.5 on the HDM
    # row.  The host-DRAM `shared` row has no such split, so the bar carries
    # its own unloaded total un-split and the host-side PRQ TOR window as the
    # only located segment.
    solo, load = 876.7, 13184.0          # device_bw_lat README, d__s1dram shared
    prq = 58.4                            # log/device_bw_lat_adm/torocc_20260821_1653
    return [
        dict(segment="unloaded", ns=solo, kind="unloaded"),
        dict(segment="host_prq", ns=prq, kind="added"),
        dict(segment="inside_dev", ns=load - solo - prq, kind="added"),
    ], dict(total_ns=load, unloaded_ns=solo, load_gb_s=8.2,
            source="doc/closed_issues/device_bw_lat/README.md",
            note="RdShared, d__s1dram; host PRQ TOR residency 58.4 ns "
                 "(solo 60.7) does not grow, so the rest is inside the device IP")


# -------------------------------------------------------------------- P4 ---
def p4_host_bar():
    return _host_bar("s0mem", "path4", True,
                     "host_bw_lat_probe, prefetch OFF, 2026-09-02 (E2); the "
                     "home CHA's RRQ window and the home iMC's RPQ window are "
                     "nested inside the requester CHA's TOR window and are "
                     "subtracted out of it")


def p4_dev_bar():
    return [
        dict(segment="unloaded", ns=452.1, kind="unloaded"),
        dict(segment="other", ns=474.0 - 452.1, kind="added"),
    ], dict(total_ns=474.0, unloaded_ns=452.1, load_gb_s=25.7,
            source="doc/closed_issues/device_bw_lat/README.md",
            note="RdCurr (nc), d__s0dram, ONE port: 25.7 GB/s is the "
                 "generator's own single-port ceiling, so this bar is a "
                 "lower bound on how flat the path is")


# ---- the Path 2 HDM bar --------------------------------------------------
# NOT a fifth path.  Decision 5 (a) of the round-2 work order gives host reads
# of device HDM no slot of their own; they ride here, as a second `Host R` bar
# on Path 2, because the question they answer is Path 2's -- what does an
# uncached read cost at its own ceiling -- with the medium swapped.
#
# THIS BAR IS OLDER AND DIFFERENTLY CONFIGURED THAN THE OTHER THREE, and the
# running text has to say so (decision D7 keeps it out of the caption):
#   * 2026-08-18, `log/host_hdm_bw_lat/decomp1_{occ,ingress,tor_drd}`, whose
#     manifests carry NO `prefetch` key at all -- the flag did not exist yet,
#     so the hardware prefetchers were ON.  Every other bar in this figure is
#     a prefetch-OFF run.
#   * its `cas` and `rpq` COUNTS are inside the iMC counter-multiplexing bug's
#     blast radius (figure_plan 9, G-K); the residencies this bar is built
#     from are ratios and are not.  No count from this run is drawn.
# The frozen segment table already exists -- the archived path2 curve figure
# built it -- so this reads it rather than re-deriving it.
HDM_SEG_MAP = {"base": "core", "ingress": "irq", "tor_svc": "tor_svc",
               "tor_q": "tor_q"}
HDM_INTO_OTHER = ("intr", "unattr")   # 32.0 + 925.4 ns


def p2_hdm_bar():
    f = os.path.join(ARCH, "path2_bw_lat_curve", "data",
                     "breakdown_segments.csv")
    note_src("path2", f)
    rows = [r for r in rows_of(f) if r["medium"] == "hdm"]
    solo = [r for r in rows if r["bar"] == "Solo"]
    top = [r for r in rows if r["bar"] != "Solo"]
    if not solo or not top:
        raise SystemExit("REFUSED: breakdown_segments.csv lost its hdm rows")
    p50 = float(top[0]["measured_p50_ns"])
    unloaded = float(solo[0]["measured_p50_ns"])
    segs, other = [], 0.0
    for key in ("base", "ingress", "tor_svc", "tor_q"):
        hit = [r for r in top if r["bucket"] == key]
        if hit:
            segs.append(dict(segment=HDM_SEG_MAP[key], ns=float(hit[0]["ns"]),
                             kind="unloaded" if key in ("base", "tor_svc")
                                  else "added"))
    for key in HDM_INTO_OTHER:
        other += sum(float(r["ns"]) for r in top if r["bucket"] == key)
    segs.append(dict(segment="other", ns=other, kind="added"))
    closed = sum(s["ns"] for s in segs)
    if abs(closed - p50) > 0.05:
        raise SystemExit("REFUSED: the hdm stack sums to %.2f, not the "
                         "measured %.2f" % (closed, p50))
    return segs, dict(
        total_ns=p50, unloaded_ns=unloaded,
        load_gb_s=16.5487 * 1.073741824,
        source=os.path.relpath(f, REPO),
        note="host read of device HDM in host bias, 2026-08-18 decomp1 "
             "(log/host_hdm_bw_lat/decomp1_*).  PREFETCHERS ON -- those "
             "manifests predate the --prefetch flag, and every other bar here "
             "is prefetch OFF.  `intr` 32.0 and `unattr` 925.4 ns are folded "
             "into Other.  There is no RPQ segment: the iMC witness is DRAM "
             "only.  Counts from this run are inside the iMC mux bug; the "
             "residencies it is built from are ratios and are not")


BARS = {
    1: [("Host R", "host", ldir_host_bar, ("path1", "summary_ldir_intraC.csv",
                                           "unrel, 0 -> 83.2 GiB/s")),
        ("Dev R", "device", ldir_dev_bar, ("path1", "summary_nc_ldir_interD.csv",
                                           "RdCurr, plateau rung"))],
    2: [("Host R", "host", p2_host_bar, None),
        ("Host R (HDM)", "host", p2_hdm_bar, None),
        ("Host W", "host", p2_write_bar, None),
        ("Dev R", "device", p2_dev_bar, None)],
    3: [("Host R", "host", ldir_host_bar, ("path3", "summary_ldir_interC.csv",
                                           "unrel, 0 -> 36.3 GiB/s")),
        ("Dev R", "device", ldir_dev_bar, ("path3", "summary_nc_ldir_interCD.csv",
                                           "RdCurr, plateau rung"))],
    4: [("Host R", "host", p4_host_bar, None),
        ("Host W", "host", p4_write_bar, None),
        ("Dev R", "device", p4_dev_bar, None)],
}

COLS = ["path", "bar", "actor", "segment", "kind", "ns", "total_ns",
        "unloaded_ns", "load_gb_s", "p25_ns", "p75_ns", "stall_frac",
        "source", "note"]


def main():
    os.makedirs(DATA, exist_ok=True)
    # F16: the iMC dual-handle audit (doc/opened_issues/host_bw_lat/
    # imc_mux_audit.md).  Only ONE bar here reaches an affected run -- the P2
    # HDM bar, through the archived breakdown, whose source runs are
    # log/host_hdm_bw_lat/decomp1_{occ,ingress,tor_drd} of 2026-08-18.  The
    # segments it draws are TOR residencies, which are same-handle ratios and
    # survive the bug exactly; nothing on this figure is an absolute iMC
    # count.  The three e2b / wrdecomp families are post-fix and publish
    # imc_mux_frac ~ 0.66667.
    imc_mux = {
        "audit": "doc/opened_issues/host_bw_lat/imc_mux_audit.md",
        "affected_runs_cited": [
            "log/host_hdm_bw_lat/decomp1_occ",
            "log/host_hdm_bw_lat/decomp1_ingress",
            "log/host_hdm_bw_lat/decomp1_tor_drd"],
        "reached_by": "the P2 `Host R (HDM)` bar, via "
                      "_archive/path2_bw_lat_curve/data/breakdown_segments.csv",
        "factor": 1.5,
        "factor_is": "a model; raw/ never recorded the perf timing fields",
        "drawn_here": "NOTHING affected.  Every segment of that bar is a TOR "
                      "or ingress residency (occupancy / inserts inside one "
                      "handle), which the audit measures as invariant to four "
                      "significant figures across the fix",
        "fixed_runs_cited": [
            "log/host_bw_lat/decomp_s1mem_20260902_e2b_* (imc_mux_frac 0.66669)",
            "log/host_bw_lat/decomp_s0mem_20260902_e2b_* (0.66667)",
            "log/host_bw_lat/wbladder_s1mem_20260903_* (0.66673)",
            "log/host_bw_lat/wbladder_s0mem_20260903_* (0.66674)"],
    }
    prov = {"imc_mux_estimate": imc_mux,
            "generated_utc": datetime.datetime.utcnow().isoformat() + "Z",
            "script": os.path.relpath(os.path.abspath(__file__), REPO),
            "uncore_ghz": U_GHZ, "imc_dclk_ghz_assumed": DCLK_GHZ,
            "work_order": "doc/writing/plots/_archive/2026-09-02-understanding-rev-figures-work-order.zh.md F5",
            "sources": {}}
    try:
        prov["git_sha"] = subprocess.run(
            ["git", "-C", REPO, "rev-parse", "--short", "HEAD"],
            capture_output=True, text=True).stdout.strip()
        prov["git_dirty"] = bool(subprocess.run(
            ["git", "-C", REPO, "status", "--porcelain"],
            capture_output=True, text=True).stdout.strip())
    except Exception:
        prov["git_sha"] = "unknown"

    for p, bars in BARS.items():
        out = os.path.join(DATA, "segments_path%d.csv" % p)
        with open(out, "w", newline="") as fh:
            w = csv.DictWriter(fh, COLS)
            w.writeheader()
            for label, actor, fn, args in bars:
                segs, meta = fn(*args) if args else fn()
                for s in segs:
                    w.writerow({"path": p, "bar": label, "actor": actor,
                                "segment": s["segment"], "kind": s["kind"],
                                "ns": "%.2f" % s["ns"],
                                "total_ns": "%.2f" % meta["total_ns"],
                                "unloaded_ns": "%.2f" % meta["unloaded_ns"],
                                "load_gb_s": "%.2f" % meta["load_gb_s"],
                                "p25_ns": ("%.2f" % meta["p25_ns"]
                                           if "p25_ns" in meta else ""),
                                "p75_ns": ("%.2f" % meta["p75_ns"]
                                           if "p75_ns" in meta else ""),
                                "stall_frac": ("%.4f" % meta["stall_frac"]
                                               if "stall_frac" in meta else ""),
                                "source": meta["source"], "note": meta["note"]})
        print("wrote %s" % os.path.relpath(out, REPO))
    prov["sources"] = SRC
    with open(os.path.join(DATA, "provenance.json"), "w") as fh:
        json.dump(prov, fh, indent=2)
    print("wrote %s" % os.path.relpath(os.path.join(DATA, "provenance.json"), REPO))


if __name__ == "__main__":
    sys.exit(main())
