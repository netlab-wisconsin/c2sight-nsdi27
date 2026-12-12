#!/usr/bin/env python3
"""Analysis and figures for the HDM ACCESS bandwidth family (host corners).

    Owner doc : doc/opened_issues/bandwidth/hdm_access.md
    Plan      : doc/specs/2026-08-10-hdm-access-bw-plan.md
    Input     : the bw.csv written by
                `bw_sweep.py --cases HDM. --out-dir log/bw_hdm_v1`

WHAT THIS READS, AND WHY IT IS A RATIO TOOL

    The family has two axes and they answer two different questions:

    COLD IS THE DEFAULT; HOT IS A LABELLED SPECIAL CASE.

      coldsat  THREADS is the axis, at a cache-free 512 MiB, every cell one
               flushed pass (--cold-pass).  This is the saturation result.
      cold     SIZE is the axis, 2-256 MiB, likewise cold.  Flat is the
               expected shape: the memory rate does not depend on how big the
               working set is once nothing is cached.
      sat      the HOT twin of coldsat: threads at 256 MiB with the plain
      knee*    re-read loop, and the HOT size ladders.  These measure host
               cache RESIDENCY, not a memory rate - which is a real question
               (it is what showed the Remote-SF socket asymmetry) but is not
               interchangeable with the cold families.  Every header and
               figure they produce says HOT.

    Every HDM row has same-socket, same-thread, same-size DRAM twins, and the
    headline figure is the RATIO to those twins rather than the bare GiB/s.
    That is not decoration: a bare GiB/s here is under-determined, because the
    host-side plumbing (core count, prefetchers, LLC, UPI) sits in series with
    the CXL.mem path and moves with every one of those knobs.  Dividing by a
    twin that differs ONLY in where the line lives cancels it.

    The same reasoning appears in analyze_source_curves.py's ratio_report for
    the device rows.  This is its host-side counterpart.

Usage:
    python3 python/bandwidth/analyze_hdm_access.py log/bw_hdm_v1 [--no-plots]
"""
import argparse
import csv
import os
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from bw_sweep import parse_notes, fmt_size          # noqa: E402  (path first)

MiB = 1024 * 1024

# The repo palette (python/bandwidth/plot_bw.py), which is the validated
# reference categorical palette.  Colour follows the TARGET - the entity under
# test - and never the rank of a series, so a filtered chart never repaints.
C_BLUE, C_ORANGE, C_AQUA = "#2a78d6", "#eb6834", "#1baf7a"
INK, INK_SOFT = "#0b0b0b", "#52514e"
DPI = 150

TARGET_ORDER = ["hdm", "dram_s1", "dram_s0"]
TARGET_STYLE = {          # colour,   marker, linestyle
    "hdm":     (C_BLUE,   "o", "-"),
    "dram_s1": (C_ORANGE, "s", "--"),
    "dram_s0": (C_AQUA,   "^", ":"),
}
TARGET_LABEL = {"hdm": "HDM (node 2)", "dram_s1": "DRAM s1", "dram_s0": "DRAM s0"}
ARM_LABEL = {"rd": "read", "wr": "write (cacheable)", "wrnt": "write (non-temporal)"}
ARM_ORDER = ["rd", "wr", "wrnt"]

# The measured Remote-SF residency cap for remote-socket HDM
# (doc/opened_issues/hdm_remote_socket_cache_cap.md).  Drawn as a reference
# line, never as a fitted result.
REMOTE_SF_CAP_MIB = 18
# Sapphire Rapids Xeon Gold 6438Y+: 60 MiB shared L3 per socket, 2 MiB private
# L2 per core. Both are drawn as reference lines because the knee ladder walks
# straight through them, and a fall at a cache edge is not a Remote-SF result.
LLC_MIB = 60
L2_PER_CORE_MIB = 2


class Cell(object):
    """One measured cell, with its case name already decomposed."""

    __slots__ = ("name", "family", "socket", "target", "arm", "threads",
                 "ws", "mops", "gibs", "duty", "notes", "cold_us")

    def __init__(self, row):
        self.name = row["case"]
        parts = self.name.split(".")
        # HDM.sat.s1.hdm.rd.t8   /   HDM.knee.s0.hdm.rd
        self.family = parts[1]
        self.socket = int(parts[2][1:])
        self.target = parts[3]
        self.arm = parts[4]
        self.notes = parse_notes(row.get("notes", ""))
        self.threads = int(self.notes.get("threads", 0))
        self.ws = int(row["working_set_bytes"])
        self.mops = float(row["complete_mops"])
        self.gibs = float(row["equiv_gibs"])
        self.duty = float(self.notes.get("duty", 1.0))
        # Cold-pass rows only. The timed section brackets two phase barriers,
        # so a short pass reads LOW; this is the number that says whether a
        # given cell cleared that floor. 0.0 on every hot row.
        self.cold_us = float(self.notes.get("cold_pass_us", 0.0))


def load(csv_path):
    cells = []
    with open(csv_path) as f:
        for row in csv.DictReader(f):
            if not row.get("case", "").startswith("HDM."):
                continue
            try:
                cells.append(Cell(row))
            except (ValueError, KeyError, IndexError) as exc:
                print("[warn] skipping %r: %s" % (row.get("case"), exc))
    return cells


def _median(xs):
    xs = sorted(xs)
    n = len(xs)
    return xs[n // 2] if n % 2 else 0.5 * (xs[n // 2 - 1] + xs[n // 2])


def index(cells, family, stat="first"):
    """{(socket, target, arm, threads, ws): gibs} for one family.

    stat="first" is the DEFAULT and it is a correctness choice, not a
    convenience one.  The Remote SF is lazily maintained, so every repeat of a
    cell starts on a filter more polluted by the previous one: three
    back-to-back passes of the knee4 ladder averaged 57.8 -> 43.4 -> 38.5
    GiB/s, monotonically down.  A median over those repeats therefore reports
    the pollution, not the capacity.  The first pass is the cleanest filter the
    experiment ever sees, so it is the estimator for a capacity.

    "median" and "max" stay available for the families that are not capacity
    measurements and for quantifying the spread itself.
    """
    acc = {}
    for c in cells:
        if c.family != family:
            continue
        acc.setdefault((c.socket, c.target, c.arm, c.threads, c.ws),
                       []).append(c.gibs)
    pick = {"first": lambda v: v[0], "median": _median, "max": max}[stat]
    return {k: pick(v) for k, v in acc.items()}


def index_spread(cells, family):
    """{key: (n, min, max)} - how much the repeats of each cell disagreed."""
    acc = {}
    for c in cells:
        if c.family != family:
            continue
        acc.setdefault((c.socket, c.target, c.arm, c.threads, c.ws),
                       []).append(c.gibs)
    return {k: (len(v), min(v), max(v)) for k, v in acc.items()}


# ---------------------------------------------------------------------------
# report
# ---------------------------------------------------------------------------

def sat_report(cells, out, family="sat"):
    idx = index(cells, family, stat="median")
    threads = sorted({c.threads for c in cells if c.family == family})
    if not threads:
        return
    out.append("")
    out.append("=" * 78)
    ws = fmt_size(next(c.ws for c in cells if c.family == family))
    if family == "coldsat":
        out.append("SATURATION [COLD] - threads vs bandwidth, %s working set" % ws)
        out.append("Every point is one flushed pass: every byte came from memory.")
    else:
        out.append("SATURATION [HOT - RESIDENCY, NOT A MEMORY RATE] - %s" % ws)
        out.append("The worker RE-READS its slice for the whole window, so wherever")
        out.append("the host cache can hold this working set the number is CACHE")
        out.append("bandwidth under the target's name. 256 MiB is NOT enough to")
        out.append("rule that out on this part (0.85 iMC CAS/op). Read the COLD")
        out.append("saturation above for the memory rate; read this for residency.")
    out.append("=" * 78)
    out.append("")
    out.append("Every value GiB/s.  ratio = HDM / DRAM on the SAME socket,")
    out.append("thread count and size, so the host-side plumbing divides out.")
    for sock in (1, 0):
        for arm in ARM_ORDER:
            rows = []
            for t in threads:
                vals = {}
                for tgt in TARGET_ORDER:
                    k = [key for key in idx
                         if key[0] == sock and key[1] == tgt and key[2] == arm
                         and key[3] == t]
                    if k:
                        vals[tgt] = idx[k[0]]
                if vals:
                    rows.append((t, vals))
            if not rows:
                continue
            out.append("")
            out.append("-- socket %d, %s %s" % (sock, ARM_LABEL[arm],
                                                "(local HDM)" if sock == 1
                                                else "(remote HDM, crosses UPI)"))
            out.append("   %-8s %10s %10s %10s   %10s %10s"
                       % ("threads", "HDM", "DRAM s1", "DRAM s0",
                          "HDM/s1", "HDM/s0"))
            for t, v in rows:
                def f(x):
                    return "%10.2f" % x if x is not None else "%10s" % "-"

                h = v.get("hdm")
                d1 = v.get("dram_s1")
                d0 = v.get("dram_s0")
                r1 = "%10.3f" % (h / d1) if (h and d1) else "%10s" % "-"
                r0 = "%10.3f" % (h / d0) if (h and d0) else "%10s" % "-"
                out.append("   %-8d %s %s %s   %s %s"
                           % (t, f(h), f(d1), f(d0), r1, r0))
            # The saturation verdict: where does the curve stop climbing?
            hdm = [(t, v["hdm"]) for t, v in rows if "hdm" in v]
            if len(hdm) >= 2:
                peak_t, peak = max(hdm, key=lambda p: p[1])
                knee_t = next((t for t, g in hdm if g >= 0.95 * peak), peak_t)
                out.append("   peak %.2f GiB/s at %d threads; within 5%% of peak "
                           "from %d threads" % (peak, peak_t, knee_t))
            if family == "coldsat":
                # The witness rides the DRAM rows (an HDM row is behind
                # CXL.mem, not behind this socket's memory controller). A write
                # cell is only a WRITE number if cas_wr/op is ~1.0; a read cell
                # is only a memory number if cas_rd/op is ~1.0.
                wit = []
                for t, _ in rows:
                    for c in cells:
                        if (c.family == family and c.socket == sock
                                and c.arm == arm and c.threads == t
                                and c.target == "dram_s1"):
                            rd = c.notes.get("imc_cas_rd_per_op")
                            wr = c.notes.get("imc_cas_wr")
                            ops = c.mops * 1e6 * float(c.notes.get("hw_s", 0) or 0)
                            if rd is not None and ops > 0:
                                wit.append((t, float(rd), float(wr) / ops))
                            break
                if wit:
                    out.append("   witness (dram_s1): "
                               + "  ".join("t%d rd=%.2f wr=%.2f" % w for w in wit))
                # The conductor spin-waits on the phase barrier INSIDE the
                # timed pass, so where it sits is part of the measurement.
                # cond_cpu = -1 means no free cpu at all; cond_cpu >= 64 on
                # this part means an SMT SIBLING (socket 0 = 0-31,64-95;
                # socket 1 = 32-63,96-127), i.e. it shares a physical core
                # with a worker. Both make the cell a lower bound.
                lb = []
                for t, _ in rows:
                    for c in cells:
                        if (c.family == family and c.socket == sock
                                and c.arm == arm and c.threads == t):
                            cc = int(c.notes.get("cold_cond_cpu", "-1"))
                            if cc < 0 or cc >= 64:
                                lb.append((t, cc))
                            break
                if lb:
                    out.append("   LOWER BOUND at threads %s: the spin-waiting "
                               "conductor had no free physical core (cpu %s) "
                               "and shared one with a worker"
                               % (",".join(str(t) for t, _ in lb),
                                  ",".join(str(cc) for _, cc in lb)))


def coldsat_vs_sat(cells, out):
    """The two instruments side by side, cell for cell.

    Same socket, target, arm and thread count; the only differences are the
    working set (256 -> 512 MiB) and the instrument (re-read -> one flushed
    pass). A large ratio is therefore a measure of how much of the HOT cell
    was HOST CACHE - not a disagreement between two valid memory numbers, and
    not a reason to discard the hot cell: residency is what it measures.
    """
    hot = index(cells, "sat", stat="median")
    cold = index(cells, "coldsat", stat="median")
    if not hot or not cold:
        return
    out.append("")
    out.append("=" * 78)
    out.append("HOT (HDM.sat, 256 MiB re-read)  vs  COLD (HDM.coldsat, 512 MiB)")
    out.append("=" * 78)
    out.append("hot/cold > 1 measures how much of the HOT cell was CACHE.")
    out.append("Expected ~1 wherever the row could not hold its window anyway:")
    out.append("socket 0 on HDM (Remote SF caps it at ~18 MiB) and every")
    out.append("non-temporal write (a streaming store never allocates).")
    out.append("")
    out.append("  %-6s %-8s %-5s %10s %10s %9s" % ("socket", "target", "arm",
                                                   "hot", "cold", "hot/cold"))
    for sock in (1, 0):
        for tgt in TARGET_ORDER:
            for arm in ARM_ORDER:
                hs = [v for k, v in hot.items()
                      if k[0] == sock and k[1] == tgt and k[2] == arm]
                cs = [v for k, v in cold.items()
                      if k[0] == sock and k[1] == tgt and k[2] == arm]
                if not hs or not cs:
                    continue
                h, c = max(hs), max(cs)
                out.append("  %-6d %-8s %-5s %10.2f %10.2f %9.2fx"
                           % (sock, tgt, arm, h, c, h / c if c else 0.0))


def knee_report(cells, out, family="knee"):
    """A HOT family. Its y-axis above the knee is host cache bandwidth."""
    idx = index(cells, family)
    sizes = sorted({c.ws for c in cells if c.family == family})
    if not sizes:
        return
    nthr = next((c.threads for c in cells if c.family == family), 0)
    spread = index_spread(cells, family)
    out.append("")
    out.append("=" * 78)
    out.append("REMOTE-SF RESIDENCY PROBE [HOT] - working set vs served "
               "rate, %d threads" % nthr)
    out.append("=" * 78)
    out.append("")
    out.append("!! THIS LADDER IS A RESIDENCY PROBE, NOT A CXL.mem BANDWIDTH")
    out.append("!! CURVE.  Every point re-reads its working set for 3 s with")
    out.append("!! ordinary temporal loads, so a set that fits in cache is")
    out.append("!! served BY CACHE and the y-axis there is host cache")
    out.append("!! bandwidth.  That is deliberate - it is what makes the")
    out.append("!! curve sensitive to how many lines the socket can KEEP -")
    out.append("!! but no plateau here is a CXL number.  The CXL.mem")
    out.append("!! bandwidth result is the COLD saturation family above,")
    out.append("!! where every point is one flushed pass and nothing is")
    out.append("!! cached at all - 4x the LLC does NOT achieve that here.")
    out.append("")
    out.append("The ~%d MiB cap is a RESIDENCY result "
               "(hdm_remote_socket_cache_cap.md);" % REMOTE_SF_CAP_MIB)
    out.append("this is the first bandwidth-instrument view of it.  Socket 1 is the")
    out.append("negative control - the cap is socket-asymmetric, so only the")
    out.append("socket REMOTE to the device should show anything here.  DRAM s1")
    out.append("is the memory-type control: remote host DRAM is NOT capped, so")
    out.append("if both fall together the effect is not the Remote SF.")
    out.append("")
    out.append("READ THIS LADDER AGAINST TWO CACHE EDGES, not one:")
    out.append("  aggregate private L2 = %d threads x 2 MiB = %d MiB"
               % (nthr, nthr * 2))
    out.append("  shared LLC           = %d MiB" % LLC_MIB)
    out.append("A fall that appears on ALL FOUR curves at the same size is a")
    out.append("cache edge.  Only a fall that is specific to HDM-on-socket-0 is")
    out.append("evidence for the Remote SF.")
    for sock in (0, 1):
        rows = []
        for ws in sizes:
            v = {}
            for tgt in ("hdm", "dram_s1"):
                k = [key for key in idx
                     if key[0] == sock and key[1] == tgt and key[4] == ws]
                if k:
                    v[tgt] = idx[k[0]]
            if v:
                rows.append((ws, v))
        if not rows:
            continue
        out.append("")
        out.append("-- socket %d %s" % (sock, "(REMOTE to the device - the corner"
                                        " under test)" if sock == 0
                                        else "(LOCAL - negative control)"))
        out.append("   %-10s %10s %10s %10s   %10s %s"
                   % ("window", "lines", "HDM", "DRAM s1", "HDM/DRAM",
                      "repeats (staleness)"))
        for ws, v in rows:
            h, d = v.get("hdm"), v.get("dram_s1")
            mark = "  <- ~Remote-SF cap" if ws == REMOTE_SF_CAP_MIB * MiB else ""
            sp = spread.get((sock, "hdm", "rd", nthr, ws))
            spt = ("%dx, later passes %.1f-%.1f" % sp) if sp and sp[0] > 1 else ""
            out.append("   %-10s %10d %10s %10s   %10s %s%s"
                       % (fmt_size(ws), ws // 64,
                          "%10.2f" % h if h else "-",
                          "%10.2f" % d if d else "-",
                          "%10.3f" % (h / d) if (h and d) else "-",
                          spt, mark))
        # Localize the knee on the corner under test as a BAND, from the
        # ratio: the last size still holding >= 0.9 of its control and the
        # first size at or under half.  Reported for socket 0 only - on the
        # negative control the band, if the code even finds one, is the LLC
        # edge and would be misread as a cap.
        if sock == 0:
            ratios = [(ws, v["hdm"] / v["dram_s1"]) for ws, v in rows
                      if v.get("hdm") and v.get("dram_s1")]
            flat = [ws for ws, r in ratios if r >= 0.9]
            drop = [ws for ws, r in ratios if r <= 0.5]
            if flat and drop and min(drop) > max(flat):
                lo, hi = max(flat), min(drop)
                out.append("   knee band: holds >= 0.9x control through %s; "
                           "at or under 0.5x from %s"
                           % (fmt_size(lo), fmt_size(hi)))
                # A snoop filter is a fixed structure, so the capacity that
                # matters is an ENTRY COUNT, not a byte size - and an entry
                # tracks one 64 B line.  Bracketing in lines is what makes the
                # result comparable across page sizes and thread counts.
                out.append("   => tracked-line capacity is between %d and %d "
                           "lines (%.0f-%.0f Ki entries)"
                           % (lo // 64, hi // 64,
                              lo / 64.0 / 1024, hi / 64.0 / 1024))
                for p2 in (2 ** k for k in range(14, 22)):
                    if lo // 64 <= p2 <= hi // 64:
                        out.append("   (a power-of-two structure of %d entries "
                                   "= %s fits this bracket)"
                                   % (p2, fmt_size(int(p2 * 64))))


def staleness_report(cells, out, family="knee4"):
    """Successive passes over the same ladder, in run order.

    This is a RESULT, not a diagnostic: a fixed hardware structure re-measured
    under identical conditions should give the same answer, and this one does
    not.  It degrades monotonically with how much HDM the socket has touched
    before, which is what "lazily maintained" predicts.
    """
    per_rep = {}
    for c in cells:
        if c.family != family or c.socket != 0 or c.target != "hdm":
            continue
        per_rep.setdefault(c.ws, []).append(c.gibs)
    if not per_rep or max(len(v) for v in per_rep.values()) < 2:
        return
    nrep = max(len(v) for v in per_rep.values())
    out.append("")
    out.append("=" * 78)
    out.append("REMOTE-SF STALENESS - the same ladder, run %d times "
               "back to back" % nrep)
    out.append("=" * 78)
    out.append("")
    out.append("Identical cells, identical order, nothing else on the socket.")
    out.append("A fixed structure should repeat; this one decays, which is the")
    out.append("lazy-maintenance behaviour (a removed copy leaves its entry;")
    out.append("only capacity back-invalidation reclaims it).")
    out.append("")
    out.append("   %-10s %s" % ("window",
                                " ".join("%8s" % ("pass %d" % (i + 1))
                                         for i in range(nrep))))
    means = [0.0] * nrep
    n = 0
    for ws in sorted(per_rep):
        v = per_rep[ws]
        if len(v) < nrep:
            continue
        n += 1
        for i in range(nrep):
            means[i] += v[i]
        out.append("   %-10s %s" % (fmt_size(ws),
                                    " ".join("%8.1f" % x for x in v[:nrep])))
    if n:
        out.append("   %-10s %s" % ("MEAN",
                                    " ".join("%8.1f" % (m / n) for m in means)))
        out.append("")
        out.append("   Consequence for every capacity number in this document:")
        out.append("   an ASCENDING ladder biases capacity DOWN, because each")
        out.append("   size is measured on a filter the smaller sizes already")
        out.append("   polluted.  knee5 walks the same sizes largest-first as")
        out.append("   the control.")


COLD_PASS_US_FLOOR = 50.0   # under this the two phase barriers are material


def cold_report(cells, out):
    """The cold ladder: every point a real memory fetch, at every size.

    This is the family that exists because of what the knee ladders are NOT.
    A knee cell re-reads its slice for the whole window, so once the working
    set fits in cache the number is CACHE bandwidth wearing the target's name:
    in log/bw_hdm_v1 at 2 threads, 2 MiB reads 279 GiB/s on the HDM row and
    253 on its DRAM twin, and both are L2.  A cold cell flushes the window and
    times exactly one pass, so the rate is what the MEMORY served.

    The two families answer different questions and the report keeps them
    apart on purpose: knee = how much the socket can KEEP, cold = how fast it
    is SERVED when nothing is kept.
    """
    fam = [c for c in cells if c.family == "cold"]
    if not fam:
        return
    idx = index(cells, "cold", stat="median")
    spread = index_spread(cells, "cold")
    sizes = sorted({c.ws for c in fam})
    threads = sorted({c.threads for c in fam})

    out.append("")
    out.append("=" * 78)
    out.append("COLD LADDER - one flushed pass per point (--cold-pass)")
    out.append("=" * 78)
    out.append("Every measured byte is fetched from memory at EVERY size. The")
    out.append("flush phase is outside the timed window; cold_pass_us is the")
    out.append("timed pass length, and a pass under %.0f us is barrier-bound"
               % COLD_PASS_US_FLOOR)
    out.append("and reads LOW (flagged below, not silently averaged in).")

    for t in threads:
        out.append("")
        out.append("-- %d threads, GiB/s (median of %d pass(es)) ------------------"
                   % (t, max([spread[k][0] for k in spread if k[3] == t] or [1])))
        out.append("  %-8s %10s %10s %8s | %10s %10s %8s"
                   % ("window", "s0->HDM", "s0->DRAM1", "ratio",
                      "s1->HDM", "s1->DRAM1", "ratio"))
        for ws in sizes:
            row = ["  %-8s" % fmt_size(ws)]
            for sock in (0, 1):
                vals = {}
                for tgt in ("hdm", "dram_s1"):
                    k = (sock, tgt, "rd", t, ws)
                    vals[tgt] = idx.get(k)
                for tgt in ("hdm", "dram_s1"):
                    row.append("%10s" % ("%.2f" % vals[tgt] if vals[tgt] is not None
                                         else "-"))
                if vals["hdm"] is not None and vals["dram_s1"]:
                    row.append("%8.3f" % (vals["hdm"] / vals["dram_s1"]))
                else:
                    row.append("%8s" % "-")
                if sock == 0:
                    row.append(" |")
            out.append(" ".join(row))

    # The headline the family was built to deliver: flat means the whole fall
    # of the hot ladder was host cache, not the memory path.
    out.append("")
    out.append("SHAPE - max/min over the ladder per row (1.0 = perfectly flat):")
    for t in threads:
        for sock in (0, 1):
            for tgt in ("hdm", "dram_s1"):
                v = [idx[k] for k in sorted(idx) if k[0] == sock and k[1] == tgt
                     and k[3] == t]
                if len(v) < 2 or min(v) <= 0:
                    continue
                out.append("  t%-3d s%d->%-8s  %6.2f .. %6.2f GiB/s   span %.2fx"
                           % (t, sock, tgt, min(v), max(v), max(v) / min(v)))

    # Same size, same threads, same memory: hot / cold. This is the number
    # that says how much of a knee-family reading was cache.
    hot = index(cells, "knee3")
    if hot:
        out.append("")
        out.append("HOT / COLD at the same point (knee3 vs cold, 2 threads):")
        out.append("  %-8s %12s %12s %10s | %12s %12s %10s"
                   % ("window", "s0 HDM hot", "s0 HDM cold", "hot/cold",
                      "s0 DRAM hot", "s0 DRAM cold", "hot/cold"))
        for ws in sizes:
            cells_row = ["  %-8s" % fmt_size(ws)]
            ok = False
            for tgt in ("hdm", "dram_s1"):
                h = hot.get((0, tgt, "rd", 2, ws))
                c = idx.get((0, tgt, "rd", 2, ws))
                cells_row.append("%12s" % ("%.2f" % h if h else "-"))
                cells_row.append("%12s" % ("%.2f" % c if c else "-"))
                cells_row.append("%10s" % ("%.1fx" % (h / c) if h and c else "-"))
                if h and c:
                    ok = True
                if tgt == "hdm":
                    cells_row.append(" |")
            if ok:
                out.append(" ".join(cells_row))

    # Where the cold ladder lands against a number measured by a DIFFERENT
    # instrument. The saturation family streams 256 MiB with no flushing at
    # all, so agreement there is a genuine cross-check of the cold mode.
    sat = index(cells, "sat")
    if sat:
        out.append("")
        out.append("COLD vs the SATURATION family at 256 MiB. This is NOT a")
        out.append("consistency check - it is the measurement that retracted the")
        out.append("saturation headline. 256 MiB is 4x the LLC but NOT cache-free:")
        out.append("a scan-resistant LLC keeps a resident subset under a cyclic")
        out.append("read stream (iMC witness: 0.85 CAS/op at 256 MiB, 0.94 only by")
        out.append("768 MiB). A large negative delta below therefore measures how")
        out.append("much of that sat cell was CACHE. Where a row could not hold")
        out.append("anything - socket 0 on HDM, capped at ~18 MiB by the Remote SF")
        out.append("- the two agree to a few percent, which is the control:")
        big = max(sizes)
        for t in threads:
            for sock in (0, 1):
                for tgt in ("hdm", "dram_s1"):
                    c = idx.get((sock, tgt, "rd", t, big))
                    s = sat.get((sock, tgt, "rd", t, 256 * MiB))
                    if c and s:
                        out.append("  t%-3d s%d->%-8s  cold %6.2f  sat %6.2f  "
                                   "%+.1f %%" % (t, sock, tgt, c, s,
                                                 100.0 * (c / s - 1.0)))

    # Repeat drift. The knee family decays monotonically pass over pass (the
    # Remote SF is lazily maintained, so an ascending ladder pollutes itself),
    # which is why its estimator is stat="first". A cold ladder flushes its own
    # window every round, so it should NOT decay - and that has to be shown,
    # not assumed, because if it does decay the median above is meaningless.
    passes = max([spread[k][0] for k in spread] or [1])
    if passes > 1:
        out.append("")
        out.append("REPEAT DRIFT - mean over the whole ladder, pass by pass")
        out.append("(the knee family falls 57.8 -> 43.4 -> 38.5 here; a flushed")
        out.append("ladder has no filter state to pollute, so flat is the")
        out.append("expected and required answer):")
        acc = {}
        for c in fam:
            acc.setdefault((c.socket, c.target, c.threads), []).append((c.ws, c.gibs))
        bypass = {}
        for key, vals in acc.items():
            per = {}
            for ws, g in vals:
                per.setdefault(ws, []).append(g)
            n = min(len(v) for v in per.values())
            bypass[key] = [_median([per[ws][i] for ws in per]) for i in range(n)]
        for key in sorted(bypass):
            v = bypass[key]
            out.append("  s%d->%-8s t%-3d  %s   spread %.1f %%"
                       % (key[0], key[1], key[2],
                          "  ".join("%6.2f" % x for x in v),
                          100.0 * (max(v) - min(v)) / max(v) if max(v) else 0.0))

    slow = sorted([c for c in fam if 0 < c.cold_us < COLD_PASS_US_FLOOR],
                  key=lambda c: c.cold_us)
    out.append("")
    out.append("BARRIER GATE: %d of %d cold cells ran a pass under %.0f us%s"
               % (len(slow), len(fam), COLD_PASS_US_FLOOR,
                  " - those rates are LOWER bounds:" if slow else "."))
    for c in slow[:8]:
        out.append("    %-34s ws=%-6s %.1f us/pass  %.2f GiB/s"
                   % (c.name, fmt_size(c.ws), c.cold_us, c.gibs))


def sanity_report(cells, out):
    """Anything that would make a number above not mean what it says."""
    out.append("")
    out.append("=" * 78)
    out.append("SANITY")
    out.append("=" * 78)
    bad_duty = [c for c in cells if c.duty < 0.99]
    # knee3 runs on 4 KiB pages BY DESIGN (exact odd-MiB sizes); everything
    # else must be on 2 MiB hugetlb.  The check is against the family policy,
    # not against one global page size.
    fine = ("knee3", "knee4", "knee5")
    small_pg = [c for c in cells
                if (c.family in fine and c.notes.get("hp") != "4K")
                or (c.family not in fine and (c.notes.get("hp") != "2M"
                                              or c.notes.get("hugetlb") != "1"))]
    wrong_node = [c for c in cells
                  if c.target == "hdm" and c.notes.get("node") != "2"]
    out.append("cells                : %d" % len(cells))
    out.append("duty < 0.99          : %d %s"
               % (len(bad_duty), [c.name for c in bad_duty[:5]] or ""))
    out.append("not 2 MiB hugetlb    : %d %s"
               % (len(small_pg), [c.name for c in small_pg[:5]] or ""))
    out.append("hdm row off node 2   : %d %s"
               % (len(wrong_node), [c.name for c in wrong_node[:5]] or ""))
    out.append("")
    out.append("BLIND SPOTS of this measurement, stated so the numbers are not")
    out.append("over-read:")
    out.append("  * The host stream is the only actor.  These figures say")
    out.append("    nothing about what HDM delivers while the DEVICE is also")
    out.append("    streaming - that is a contention experiment, not this one.")
    out.append("  * The 64 KiB HDM$ (2 slices x 32 KB, direct-mapped) may serve")
    out.append("    a small share of host reads.  At 4 MiB and above that is")
    out.append("    noise, but it is not zero.")
    out.append("  * --setup none means the buffer starts on freshly-faulted")
    out.append("    pages and the stream establishes its own state.  These are")
    out.append("    steady-state numbers, not initial-state ones.")
    out.append("  * equiv_gibs counts 64 B per op.  The DCOH moves HDM DRAM at")
    out.append("    128 B granularity, so MEDIA-side traffic is not this number.")
    out.append("  * Bandwidth only.  Nothing here may be converted into a")
    out.append("    latency claim (bw = concurrency / latency, and")
    out.append("    the concurrency term is invisible to both instruments).")


# ---------------------------------------------------------------------------
# figures
# ---------------------------------------------------------------------------

def _style_ax(ax, xlabel, ylabel):
    ax.grid(True, alpha=0.3, linewidth=0.7, color="#c9c8c3")
    ax.set_axisbelow(True)
    for side in ("top", "right"):
        ax.spines[side].set_visible(False)
    for side in ("left", "bottom"):
        ax.spines[side].set_color("#c9c8c3")
    ax.tick_params(colors=INK_SOFT, labelsize=9)
    ax.set_xlabel(xlabel, fontsize=9.5, color=INK_SOFT)
    ax.set_ylabel(ylabel, fontsize=9.5, color=INK_SOFT)


def plot_saturation(cells, path, family="sat"):
    import matplotlib
    matplotlib.use("Agg")
    import matplotlib.pyplot as plt

    idx = index(cells, family, stat="median")
    threads = sorted({c.threads for c in cells if c.family == family})
    if not threads:
        return None
    fig, axarr = plt.subplots(2, 3, figsize=(15.0, 8.2), sharex=True)
    ymax = max([v for v in idx.values()] or [1]) * 1.14
    for r, sock in enumerate((1, 0)):
        for c, arm in enumerate(ARM_ORDER):
            ax = axarr[r][c]
            for tgt in TARGET_ORDER:
                xs, ys = [], []
                for t in threads:
                    k = [key for key in idx if key[0] == sock and key[1] == tgt
                         and key[2] == arm and key[3] == t]
                    if k:
                        xs.append(t)
                        ys.append(idx[k[0]])
                if not xs:
                    continue
                color, marker, ls = TARGET_STYLE[tgt]
                ax.plot(xs, ys, color=color, marker=marker, linestyle=ls,
                        linewidth=2.0, markersize=8, markeredgecolor="white",
                        markeredgewidth=1.2, label=TARGET_LABEL[tgt])
                # Direct label on the last point: identity is never colour
                # alone, and it is the relief the palette's contrast WARN asks
                # for on the aqua slot.
                ax.annotate("%.0f" % ys[-1], (xs[-1], ys[-1]),
                            textcoords="offset points", xytext=(6, 2),
                            fontsize=8, color=INK_SOFT)
            ax.set_xscale("log", base=2)
            ax.set_xticks(threads)
            ax.set_xticklabels([str(t) for t in threads])
            ax.set_ylim(0, ymax)
            _style_ax(ax, "threads" if r == 1 else "",
                      "bandwidth (GiB/s)" if c == 0 else "")
            ax.set_title("socket %d %s - %s"
                         % (sock, "(HDM local)" if sock == 1 else "(HDM remote)",
                            ARM_LABEL[arm]), fontsize=10.5, color=INK)
            if r == 0 and c == 0:
                ax.legend(frameon=False, fontsize=9, loc="upper left")
    if family == "coldsat":
        fig.suptitle("COLD saturation - x = THREADS, working set FIXED at "
                     "512 MiB (cache-free); one flushed pass per point, "
                     "every byte from memory", fontsize=13.5, color=INK)
    else:
        fig.suptitle("HOT - x = THREADS, working set FIXED at 256 MiB, "
                     "RE-READ for 3 s. This is RESIDENCY, not a memory rate: "
                     "the socket-1 rows are host CACHE (hdm_access.md §5)",
                     fontsize=13.5, color="#a03020")
    fig.tight_layout(rect=(0, 0, 1, 0.965))
    fig.savefig(path, dpi=DPI)
    plt.close(fig)
    return path


def knee_band(cells, family, sock=0):
    """(last size holding >= 0.9x its control, first size at or under 0.5x).

    Returned in MiB, or None when the curve never leaves its control - which
    is the expected answer on the socket-1 negative control and is why the
    band is drawn on one panel rather than both.
    """
    idx = index(cells, family)
    sizes = sorted({c.ws for c in cells if c.family == family})
    pairs = []
    for ws in sizes:
        h = [idx[k] for k in idx if k[0] == sock and k[1] == "hdm" and k[4] == ws]
        d = [idx[k] for k in idx if k[0] == sock and k[1] == "dram_s1"
             and k[4] == ws]
        if h and d and d[0]:
            pairs.append((ws / float(MiB), h[0] / d[0]))
    flat = [x for x, r in pairs if r >= 0.9]
    drop = [x for x, r in pairs if r <= 0.5]
    if not flat or not drop or min(drop) <= max(flat):
        return None
    return max(flat), min(drop)


def plot_knee(cells, path, family="knee"):
    import matplotlib
    matplotlib.use("Agg")
    import matplotlib.pyplot as plt

    idx = index(cells, family)
    sizes = sorted({c.ws for c in cells if c.family == family})
    if not sizes:
        return None
    nthr = next((c.threads for c in cells if c.family == family), 0)
    hp = next((c.notes.get("hp") for c in cells if c.family == family), "?")
    l2_edge = nthr * L2_PER_CORE_MIB
    # The edge that reconciles this figure with the saturation one: a control
    # row stays cache-fed until the working set passes EVERYTHING the socket
    # can hold, which is the shared LLC plus every worker's private L2 - not
    # the LLC alone.
    budget = LLC_MIB + l2_edge
    band = knee_band(cells, family, sock=0)

    fig, axarr = plt.subplots(1, 2, figsize=(13.4, 5.4), sharey=True)
    vals = [v for v in idx.values() if v > 0]
    ymax, ymin = max(vals) * 1.9, min(vals) * 0.40
    for i, sock in enumerate((0, 1)):
        ax = axarr[i]
        # The measured knee band, drawn only on the corner under test.  This
        # is the RESULT; the 18 MiB line further down is a prior result from a
        # different instrument and the two must not be confusable.
        if band and sock == 0:
            # A fall whose flat side ends AT the aggregate-L2 edge cannot be
            # separated from that cache edge - which is the whole reason the
            # 8-thread ladder was re-run at 2 threads.  Drawing it as a
            # "measured knee" would reproduce the confound this family exists
            # to document, so the figure names it instead.
            confounded = band[0] <= l2_edge
            ax.axvspan(band[0], band[1], lw=0, alpha=0.10,
                       color="#c9c8c3" if confounded else C_BLUE)
            if confounded:
                ax.annotate("fall coincides with the L2 edge\n"
                            "-> CONFOUNDED, not a cap\n(see the 2-thread ladder)",
                            (band[1], ymax * 0.30), fontsize=8, color=INK_SOFT,
                            ha="left", fontweight="bold")
            else:
                ax.annotate("measured knee\n%.0f-%.0f MiB" % band,
                            (band[1], ymax * 0.42), fontsize=8, color=C_BLUE,
                            ha="left", fontweight="bold")
        for x, lab in ((l2_edge, "aggregate L2\n%d x 2 MiB" % nthr),
                       (budget, "LLC + L2\n%d MiB" % budget)):
            if sizes[0] / float(MiB) <= x <= sizes[-1] / float(MiB):
                ax.axvline(x, color="#c9c8c3", linestyle=(0, (1, 3)),
                           linewidth=1.2)
                ax.annotate(lab, (x, ymin * 1.04), fontsize=7.5,
                            color=INK_SOFT, ha="right" if x >= LLC_MIB
                            else "left")
        if budget > sizes[-1] / float(MiB) and len(sizes) > 12:
            ax.annotate("LLC + L2 = %d MiB\nis BEYOND this ladder:\n"
                        "the controls are still\ncache-fed at the right edge"
                        % budget,
                        (sizes[-1] / float(MiB), ymin * 1.04), fontsize=7.5,
                        color=INK_SOFT, ha="right")
        lo_m, hi_m = sizes[0] / float(MiB), sizes[-1] / float(MiB)
        if lo_m <= REMOTE_SF_CAP_MIB <= hi_m:
            ax.axvline(REMOTE_SF_CAP_MIB, color=INK_SOFT, linestyle=(0, (2, 3)),
                       linewidth=1.4)
            if i == 0:
                ax.annotate("~%d MiB: PRIOR residency result,\nnot measured here"
                            % REMOTE_SF_CAP_MIB,
                            (REMOTE_SF_CAP_MIB, ymax * 0.80), fontsize=7.5,
                            color=INK_SOFT, ha="center",
                            bbox=dict(boxstyle="round,pad=0.3", fc="#fcfcfb",
                                      ec="#c9c8c3", lw=0.8))
        for tgt in ("hdm", "dram_s1"):
            xs, ys = [], []
            for ws in sizes:
                k = [key for key in idx if key[0] == sock and key[1] == tgt
                     and key[4] == ws]
                if k:
                    xs.append(ws / float(MiB))
                    ys.append(idx[k[0]])
            if not xs:
                continue
            color, marker, ls = TARGET_STYLE[tgt]
            ax.plot(xs, ys, color=color, marker=marker, linestyle=ls,
                    linewidth=2.0, markersize=7, markeredgecolor="white",
                    markeredgewidth=1.1, label=TARGET_LABEL[tgt], zorder=3)
            # Direct-label the floor each curve settles on - the number the
            # §3.4 reconciliation turns on, and the relief the palette's
            # contrast check asks for.
            ax.annotate("%.1f" % ys[-1], (xs[-1], ys[-1]),
                        textcoords="offset points", xytext=(5, -1),
                        fontsize=7.5, color=color, fontweight="bold")
        ax.set_xscale("log", base=2)
        ax.set_yscale("log")
        # Label a readable subset: both ends, the decade-ish anchors, and the
        # edges this figure argues about.  A 25-point ladder cannot label
        # every step on a log axis without the labels merging.
        if len(sizes) <= 12:
            ticks = sizes
        else:
            want = {sizes[0], sizes[-1], l2_edge * MiB, budget * MiB}
            want |= {m * MiB for m in (8, 12, 16, 24, 32, 64, 128)}
            ticks = [w for w in sizes if w in want] or sizes
        ax.set_xticks([w / float(MiB) for w in ticks])
        ax.set_xticklabels([fmt_size(w) for w in ticks], fontsize=8,
                           rotation=45, ha="right")
        yt = [t for t in (8, 16, 32, 66, 128, 256, 512, 1024)
              if ymin <= t <= ymax]
        ax.set_yticks(yt)
        ax.set_yticklabels([str(t) for t in yt], fontsize=8)
        ax.minorticks_off()
        ax.set_ylim(ymin, ymax)
        _style_ax(ax, "working set",
                  "served rate (GiB/s, log scale)\n"
                  "cache-fed above the knee" if i == 0 else "")
        ax.set_title("socket %d %s" % (sock,
                                       "- REMOTE to the device (corner under test)"
                                       if sock == 0 else "- LOCAL (negative control)"),
                     fontsize=10.5, color=INK)
        if i == 0:
            ax.legend(frameon=False, fontsize=9,
                      loc="lower left" if len(sizes) <= 12 else "upper right")
    fig.suptitle("Remote-SF cap - RESIDENCY probe (not a CXL.mem bandwidth "
                 "curve): host reads, %d threads, %s pages" % (nthr, hp),
                 fontsize=12.5, color=INK)
    fig.tight_layout(rect=(0, 0, 1, 0.94))
    fig.savefig(path, dpi=DPI)
    plt.close(fig)
    return path


def _cold_series(idx, sock, tgt, thr, sizes):
    xs, ys = [], []
    for ws in sizes:
        v = idx.get((sock, tgt, "rd", thr, ws))
        if v:
            xs.append(ws / float(MiB))
            ys.append(v)
    return xs, ys


def _cold_panel(ax, idx, sock, thr, sizes, l2_edge, label_last=True):
    """One socket x one thread count: the HDM row and its DRAM twin."""
    for tgt in ("hdm", "dram_s1"):
        xs, ys = _cold_series(idx, sock, tgt, thr, sizes)
        if not xs:
            continue
        color, marker, ls = TARGET_STYLE[tgt]
        ax.plot(xs, ys, color=color, marker=marker, linestyle=ls,
                linewidth=2.0, markersize=8, markeredgecolor="white",
                markeredgewidth=1.2, label=TARGET_LABEL[tgt])
        if label_last:
            ax.annotate("%.1f" % ys[-1], (xs[-1], ys[-1]),
                        textcoords="offset points", xytext=(6, -2),
                        fontsize=8.5, color=INK_SOFT, fontweight="bold")
    # The two host cache edges. On a hot ladder the curve bends at them; on a
    # cold one it must not, and drawing them on BOTH panels is what makes that
    # the visible claim rather than an assertion in the caption.
    for edge, txt in ((l2_edge, "aggregate L2"), (LLC_MIB, "LLC %d MiB" % LLC_MIB)):
        if edge and min(sizes) / MiB <= edge <= max(sizes) / MiB:
            ax.axvline(edge, color="#c9c8c3", linestyle=":", linewidth=1.2)
            ax.annotate(txt, (edge, 1.0), xycoords=("data", "axes fraction"),
                        textcoords="offset points", xytext=(3, -11),
                        fontsize=7.5, color=INK_SOFT)


def plot_cold_vs_hot(cells, path):
    """The answer to 'why is there a plateau at 2-4 MiB'.

    Left column: the hot ladder, where a cache-resident working set is served
    by cache and HDM is indistinguishable from DRAM. Right column: the same
    sizes with one flushed pass each. Same y-axis across all four panels, so
    the ~30x that the left column's plateau is worth is a visible height.
    """
    import matplotlib
    matplotlib.use("Agg")
    import matplotlib.pyplot as plt

    cold = index(cells, "cold", stat="median")
    hot = index(cells, "knee3")
    if not cold:
        return None
    thr = 2 if any(k[3] == 2 for k in cold) else sorted({k[3] for k in cold})[0]
    csizes = sorted({k[4] for k in cold if k[3] == thr})
    hsizes = sorted({k[4] for k in hot if k[3] == thr}) if hot else []
    if not hsizes:
        return None
    l2_edge = thr * L2_PER_CORE_MIB

    fig, axarr = plt.subplots(2, 2, figsize=(14.0, 8.6), sharey=True)
    allv = [v for k, v in list(cold.items()) + list(hot.items()) if k[3] == thr]
    ylo, yhi = min(allv) * 0.6, max(allv) * 1.6

    for r, sock in enumerate((1, 0)):
        for c, (idx, sizes, what) in enumerate((
                (hot, hsizes, "HOT - worker re-reads its slice for 3 s"),
                (cold, csizes, "COLD - flush, then ONE timed pass"))):
            ax = axarr[r][c]
            _cold_panel(ax, idx, sock, thr, sizes, l2_edge, label_last=(c == 1))
            ax.set_xscale("log", base=2)
            ax.set_yscale("log", base=2)
            ax.set_ylim(ylo, yhi)
            ticks = [2, 4, 8, 16, 32, 64, 128, 256]
            ax.set_xticks(ticks)
            ax.set_xticklabels(["%dM" % t for t in ticks])
            ax.set_yticks([8, 16, 32, 64, 128, 256])
            ax.set_yticklabels(["8", "16", "32", "64", "128", "256"])
            _style_ax(ax, "working set" if r == 1 else "",
                      "GiB/s (log)" if c == 0 else "")
            ax.set_title("socket %d %s  -  %s"
                         % (sock, "LOCAL to the device" if sock == 1
                            else "REMOTE to the device", what),
                         fontsize=10.5, color=INK)
            if r == 0 and c == 0:
                ax.legend(frameon=False, fontsize=9, loc="lower left")
    fig.suptitle("HOT vs COLD, x = WORKING SET at %d threads: the hot "
                 "ladder's plateau is host CACHE, not CXL.mem" % thr,
                 fontsize=13.5, color=INK)
    fig.tight_layout(rect=(0, 0, 1, 0.955))
    fig.savefig(path, dpi=DPI)
    plt.close(fig)
    return path


def plot_cold_threads(cells, path):
    """The cold ladder with THREADS as the second axis.

    A cold single pass has far less memory-level parallelism than a
    cache-resident re-read, so the socket asymmetry only opens up once enough
    cores are pulling - which is why this axis is here and not a repeat.
    """
    import matplotlib
    matplotlib.use("Agg")
    import matplotlib.pyplot as plt

    idx = index(cells, "cold", stat="median")
    if not idx:
        return None
    threads = sorted({k[3] for k in idx})
    sizes = sorted({k[4] for k in idx})
    allv = list(idx.values())
    ylo, yhi = min(allv) * 0.6, max(allv) * 1.7

    fig, axarr = plt.subplots(2, len(threads), figsize=(5.0 * len(threads), 8.6),
                              sharey=True, squeeze=False)
    for r, sock in enumerate((1, 0)):
        for c, thr in enumerate(threads):
            ax = axarr[r][c]
            _cold_panel(ax, idx, sock, thr, sizes, thr * L2_PER_CORE_MIB)
            ax.set_xscale("log", base=2)
            ax.set_yscale("log", base=2)
            ax.set_ylim(ylo, yhi)
            ticks = [2, 4, 8, 16, 32, 64, 128, 256]
            ax.set_xticks(ticks)
            ax.set_xticklabels(["%dM" % t for t in ticks])
            ax.set_yticks([4, 8, 16, 32, 64, 128])
            ax.set_yticklabels(["4", "8", "16", "32", "64", "128"])
            _style_ax(ax, "working set" if r == 1 else "",
                      "GiB/s (log)" if c == 0 else "")
            ax.set_title("socket %d %s  -  %d threads"
                         % (sock, "LOCAL" if sock == 1 else "REMOTE", thr),
                         fontsize=10.5, color=INK)
            if r == 0 and c == 0:
                ax.legend(frameon=False, fontsize=9, loc="lower left")
    fig.suptitle("COLD size ladder - x = WORKING SET, thread count FIXED per "
                 "panel; one flushed pass per point. NOTE the x axis differs "
                 "from the saturation figures (x = threads there)",
                 fontsize=13.5, color=INK)
    fig.tight_layout(rect=(0, 0, 1, 0.955))
    fig.savefig(path, dpi=DPI)
    plt.close(fig)
    return path


def plot_ratio(cells, path):
    """HDM / same-socket DRAM, the figure that survives host-side plumbing."""
    import matplotlib
    matplotlib.use("Agg")
    import matplotlib.pyplot as plt

    idx = index(cells, "sat")
    threads = sorted({c.threads for c in cells if c.family == "sat"})
    if not threads:
        return None
    fig, ax = plt.subplots(figsize=(9.6, 5.6))
    # Colour is the ENTITY (socket), style the arm - so a socket keeps its hue
    # across all three arms.
    sock_color = {1: C_BLUE, 0: C_ORANGE}
    arm_ls = {"rd": "-", "wr": "--", "wrnt": ":"}
    arm_marker = {"rd": "o", "wr": "s", "wrnt": "^"}
    for sock in (1, 0):
        for arm in ARM_ORDER:
            xs, ys = [], []
            for t in threads:
                kh = [k for k in idx if k[0] == sock and k[1] == "hdm"
                      and k[2] == arm and k[3] == t]
                kd = [k for k in idx if k[0] == sock and k[1] == "dram_s1"
                      and k[2] == arm and k[3] == t]
                if kh and kd and idx[kd[0]]:
                    xs.append(t)
                    ys.append(idx[kh[0]] / idx[kd[0]])
            if not xs:
                continue
            ax.plot(xs, ys, color=sock_color[sock], marker=arm_marker[arm],
                    linestyle=arm_ls[arm], linewidth=2.0, markersize=8,
                    markeredgecolor="white", markeredgewidth=1.2,
                    label="socket %d - %s" % (sock, ARM_LABEL[arm]))
    ax.axhline(1.0, color=INK_SOFT, linewidth=1.2, linestyle=(0, (2, 3)))
    ax.annotate("parity with DRAM s1", (threads[0], 1.0),
                textcoords="offset points", xytext=(2, 5), fontsize=8,
                color=INK_SOFT)
    ax.set_xscale("log", base=2)
    ax.set_xticks(threads)
    ax.set_xticklabels([str(t) for t in threads])
    _style_ax(ax, "threads", "HDM bandwidth / DRAM s1 bandwidth")
    ax.set_title("HDM relative to same-socket DRAM (256 MiB, host actor)",
                 fontsize=12.5, color=INK)
    ax.legend(frameon=False, fontsize=8.5, ncol=2)
    fig.tight_layout()
    fig.savefig(path, dpi=DPI)
    plt.close(fig)
    return path


def main(argv=None):
    ap = argparse.ArgumentParser(description=__doc__,
                                 formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("run_dir", help="the sweep out-dir, e.g. log/bw_hdm_v1")
    ap.add_argument("--merge", action="append", default=[], metavar="DIR_OR_CSV",
                    help="additional run dir (or bw.csv) to fold in. The cold "
                         "ladder and the hot knee ladders are separate runs, "
                         "and the hot/cold comparison needs both in one table. "
                         "Repeatable; later files append, so pass the passes in "
                         "the order they ran (index(stat='first') depends on it).")
    ap.add_argument("--no-plots", action="store_true")
    args = ap.parse_args(argv)

    csv_path = os.path.join(args.run_dir, "bw.csv")
    if not os.path.exists(csv_path):
        print("no such CSV: %s" % csv_path)
        return 2
    cells = load(csv_path)
    for extra in args.merge:
        p = extra if extra.endswith(".csv") else os.path.join(extra, "bw.csv")
        if not os.path.exists(p):
            print("[warn] --merge %s: no such CSV, skipped" % p)
            continue
        n = len(cells)
        cells += load(p)
        print("[analyze_hdm_access] merged %d cell(s) from %s"
              % (len(cells) - n, p))
    if not cells:
        print("no HDM.* cells in %s" % csv_path)
        return 2

    out = ["HDM ACCESS BANDWIDTH - host corners (H-LS, H-RS)",
           "run: %s" % os.path.abspath(args.run_dir),
           "plan: doc/specs/2026-08-10-hdm-access-bw-plan.md"]
    sat_report(cells, out, "coldsat")
    coldsat_vs_sat(cells, out)
    sat_report(cells, out, "sat")
    knee_report(cells, out, "knee")
    knee_report(cells, out, "knee2")
    knee_report(cells, out, "knee3")
    knee_report(cells, out, "knee4")
    knee_report(cells, out, "knee5")
    staleness_report(cells, out, "knee4")
    cold_report(cells, out)
    sanity_report(cells, out)
    text = "\n".join(out) + "\n"

    rpt = os.path.join(args.run_dir, "analysis.txt")
    with open(rpt, "w") as f:
        f.write(text)
    print(text)
    print("[analyze_hdm_access] report -> %s" % rpt)

    if not args.no_plots:
        pdir = os.path.join(args.run_dir, "plots")
        os.makedirs(pdir, exist_ok=True)
        figs = [(lambda c, p: plot_saturation(c, p, "coldsat"),
                 "hdm_coldsat.png"),
                (lambda c, p: plot_saturation(c, p, "sat"),
                 "hdm_saturation_HOT.png"),
                (lambda c, p: plot_knee(c, p, "knee"),
                 "hdm_remote_sf_knee_8t.png"),
                (lambda c, p: plot_knee(c, p, "knee2"),
                 "hdm_remote_sf_knee_2t.png"),
                (lambda c, p: plot_knee(c, p, "knee3"),
                 "hdm_remote_sf_knee_2t_fine.png"),
                (lambda c, p: plot_knee(c, p, "knee4"),
                 "hdm_remote_sf_cap_ascending.png"),
                (lambda c, p: plot_knee(c, p, "knee5"),
                 "hdm_remote_sf_cap_descending.png"),
                (lambda c, p: plot_ratio(c, p), "hdm_vs_dram_ratio.png"),
                (lambda c, p: plot_cold_vs_hot(c, p), "hdm_cold_vs_hot.png"),
                (lambda c, p: plot_cold_threads(c, p), "hdm_cold_threads.png")]
        for fn, name in figs:
            try:
                p = fn(cells, os.path.join(pdir, name))
                if p:
                    print("[analyze_hdm_access] figure -> %s" % p)
            except ImportError:
                print("[analyze_hdm_access] matplotlib missing; run as non-root "
                      "(it is a --user install)")
                break
    return 0


if __name__ == "__main__":
    sys.exit(main())
