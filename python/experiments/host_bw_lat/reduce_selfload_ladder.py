#!/usr/bin/env python3
"""
File: python/experiments/host_bw_lat/reduce_selfload_ladder.py
Author: Peichen Guo

The host self-load THREAD ladder's reducer.
Design spec (methodology authority, frozen schema in section 7.3):
    doc/specs/2026-09-03-host-selfload-threads-ds.zh.md

WHAT IT JOINS.  One run directory per (kernel, arm, counter group); the rung
is the pressure thread count N, and the join key is (kernel, arm, N).  Every
group contributes the two or three columns only it can measure, and every
figure is the MEDIAN over that rung's repetitions -- never the mean, because
one descheduled cell must not move a rung.

THE TWO OWN-WINDOW ALGORITHMS.  The probe's own residency is computed twice:
  x_res    CHA X's counters in the co_run window minus its counters in a
           matched press_only window, the second scaled by the two windows'
           delivered-line ratio.  Needs no filter, works on the home side.
  own_res  the same pair under FILTER0.tid = the probe core, from a separate
           run.  MEASURED INVALID ON THIS PART -- see below.

ds section 6 item 4 expected the two to agree within 10 % and named the tid one
the authority.  The campaign of 2026-09-03 measured that the tid filter gates
TOR_INSERTS and does NOT gate TOR_OCCUPANCY (ratios 0.00044 and 0.38 against
the socket, from the same control register), so the tid pair cannot produce a
residency at all.  `own_res` and `own_ing_res` are still emitted RAW, because
the ratio between them and the unfiltered pair is the evidence for that
statement -- but they are not the probe's residency and `core_ns` is not built
from them.  What survives of the cross-check is `own_ins_frac`: an independent
count of the probe's own requests, which the filter does deliver.

NO PANDAS, NO NUMPY.  tests/unit/README.md: the rig's Python is fragile and
the reducers must run on it.  csv + statistics + array, nothing else.

Usage:
    reduce_selfload_ladder.py --stamp 20260903_120000 --arm s1mem [--phase0]
"""

import argparse
import array
import csv
import json
import os
import re
import statistics as st
import sys

REPO = os.path.dirname(os.path.dirname(os.path.dirname(
    os.path.dirname(os.path.abspath(__file__)))))

KERNELS = ["rd", "nt", "wb"]
# The class window each kernel is timed in: one opcode class per kernel, so a
# loaded-cell residency describes the request the probe actually issues.
CLASS_GROUP = {"rd": "tor_drd", "nt": "tor_wcilf", "wb": "tor_clflush"}
ALL_GROUPS = ["occ", "ingress", "tor_drd", "tor_clflush", "tor_rfo",
              "tor_wcilf", "tor_own", "irq_own", "torq_remote", "torq_wbq"]

U = 2.3        # uncore GHz, MSR 0x620 = 0x17 -- counter ticks -> ns
DCLK = 2.4     # iMC DCLK GHz, DDR5-4800
LINE = 64.0
STALL_MULT = 3.0

# The frozen summary schema (ds section 7.3).  APPEND ONLY.
# The ds's block, in ITS order, followed by the columns this reducer adds.
# Appending is the convention; inserting `core_src` in the middle would make a
# reader who diffs against the ds see every later column shifted.
COLS = ["kernel", "arm", "threads", "ach_total_gib_s", "ach_press_gib_s",
        "probe_gib_s", "p25", "p50", "p75", "p95", "stall_frac", "frame_ns",
        "delta", "ia_res", "ing_res", "rej_per_ins", "class_res",
        "class_ins_op", "x_res", "x_ins_frac", "x_ing_res", "own_res",
        "own_ins_frac", "own_ing_res", "core_ns", "rrq_res",
        "wbq_res", "wbq_ins_op", "rrq_ins_op", "xh_rrq_res", "xh_wbq_res",
        "rpq_res_ns", "wpq_res_ns", "cas_rd_op", "cas_wr_op", "dir_lk_op",
        "dir_up_op", "ncells", "nvalid",
        # --- appended: which algorithm core_ns came from, and the CHA-X
        # construction this arm actually used.
        "core_src", "probe_cha", "probe_cha_home", "family_m",
        # The AGGREGATE X difference, beside the class one.  For `nt` the two
        # are the same request; for `rd` and `wb` the aggregate also carries
        # the clean eviction / the seed's RFO, and their ratio is the
        # measurement that says so.
        "x_res_ia", "x_ins_ia_frac",
        # How many of `nvalid` carried valid = 0 and were recovered by the
        # documented solo-CAS exception in usable().  Non-zero says "this rung
        # depends on that decision"; it must never be silent.
        "nrecovered",
        # --- appended 2026-09-04 (author: the bw-lat curve and the queue-bar
        # tick draw the probe's MEAN, not its p50, so the two can be read
        # against counter bars that are means by construction).  The
        # per-cell `lat_mean_ns` (the probe's own arithmetic mean over every
        # sample in the co_run window), medianed over the rung's repetitions
        # exactly as p50 is.  The p25/p75 band stays sample-level.
        "mean"]


def f(r, k):
    """Null-safe float: an empty CSV cell is None, never 0.0."""
    v = r.get(k)
    try:
        return float(v) if v not in (None, "") else None
    except (TypeError, ValueError):
        return None


def med(v):
    return st.median(v) if v else None


def div(a, b):
    """a / b, or None when either side is missing or the divisor is zero."""
    if a is None or b in (None, 0, 0.0):
        return None
    return a / b


def run_dir(root, kernel, arm, stamp, group, phase0=False):
    tag = "p0_" if phase0 else ""
    return os.path.join(root, "log", "host_bw_lat",
                        f"selfload_{kernel}_{arm}_{stamp}_{tag}{group}")


def read_rows(path):
    """result.csv as dicts, or [] when the run is missing."""
    p = os.path.join(path, "result.csv")
    if not os.path.exists(p):
        return []
    with open(p, newline="") as fh:
        return list(csv.DictReader(fh))


def read_manifest(path):
    p = os.path.join(path, "manifest.json")
    if not os.path.exists(p):
        return {}
    try:
        with open(p) as fh:
            return json.load(fh)
    except (ValueError, OSError):
        return {}


# ------------------------------------------------------------------ histogram
def load_hist(run, cell_tag, pass_name="co_run"):
    """One trimmed 1 ns histogram.

    The probe writes bins 0..n-2 as nanoseconds and puts the >= 262 144 ns
    OVERFLOW count in the last slot (its index label says so).  Returns
    (counts, overflow) or (None, 0)."""
    p = os.path.join(run, "raw_datadir", f"{cell_tag}.{pass_name}.hist.u32")
    if not os.path.exists(p):
        return None, 0
    a = array.array("I")
    try:
        with open(p, "rb") as fh:
            raw = fh.read()
        # A run killed mid-write leaves a file whose length is not a multiple
        # of 4; array.frombytes raises ValueError on that.  Truncate to whole
        # values rather than crashing the whole campaign's reduction -- the
        # last partial value is one sample, and the alternative is no summary
        # at all.
        a.frombytes(raw[:len(raw) - (len(raw) % a.itemsize)])
    except (OSError, ValueError):
        return None, 0
    if sys.byteorder != "little":
        a.byteswap()
    if len(a) < 2:
        return None, 0
    return a[:-1], a[-1]


def hist_stall(counts, over, thr_ns):
    """The fraction of samples at or past @thr_ns. Overflow always counts."""
    if counts is None:
        return None
    total = sum(counts) + over
    if total == 0:
        return None
    lo = int(thr_ns)
    slow = over + (sum(counts[lo:]) if lo < len(counts) else 0)
    return slow / total


_HIST_INDEX_CACHE = {}


def hist_index(run):
    """(N, rep) -> the sample-record stem, read from raw_datadir/index.txt.

    The stem carries the CELL ORDINAL, which result.csv does not, and counting
    rows to rebuild it desynchronises the moment one cell fails and emits no
    row.  index.txt is the probe's own list of what it wrote, so it cannot
    disagree with the files on disk."""
    if run in _HIST_INDEX_CACHE:
        return _HIST_INDEX_CACHE[run]
    out = {}
    p = os.path.join(run, "raw_datadir", "index.txt")
    if os.path.exists(p):
        pat = re.compile(r"name=(c\d+\.n(\d+)\.rep(\d+))\.co_run\.hist\b")
        try:
            with open(p) as fh:
                for line in fh:
                    m = pat.search(line)
                    if m:
                        out[(int(m.group(2)), int(m.group(3)))] = m.group(1)
        except OSError:
            pass
    _HIST_INDEX_CACHE[run] = out
    return out


# ------------------------------------------------------------------ the join
def collect(root, kernel, arm, stamp, phase0):
    """Everything one (kernel, arm) pair contributes, keyed by rung."""
    acc = {}                 # N -> dict of lists
    meta = {}
    missing = []
    for g in ALL_GROUPS:
        d = run_dir(root, kernel, arm, stamp, g, phase0)
        rows = read_rows(d)
        if not rows:
            if g in ("occ",):
                missing.append(d)
            continue
        man = read_manifest(d)
        meta.setdefault("probe_cha", man.get("probe_cha"))
        meta.setdefault("probe_cha_home", man.get("probe_cha_home"))
        meta.setdefault("family_m", man.get("family_m"))
        # The cell ordinal the probe used for its sample-record stems: it
        # increments once per emitted cell, in emission order, from 1.
        for r in rows:
            if r.get("ladder_mode") != "threads":
                continue
            n = f(r, "press_threads_active")
            if n is None:
                continue
            n = int(n)
            e = acc.setdefault(n, {})
            # ncells / nvalid count CELLS, not (cell x group) pairs: a rung
            # ran once per repetition and every group re-measured that same
            # rung.  Counting them all would report 3 reps as 18.  `occ` is
            # the canonical group -- every arm and kernel has one.
            if g == "occ":
                e.setdefault("ncells", []).append(1)
            if not usable(r):
                continue
            if g == "occ":
                e.setdefault("nvalid", []).append(1)
                if r.get("valid") != "1":
                    e.setdefault("nrecovered", []).append(1)

            # --- the axes, from every group (they must agree; median them) --
            for key, col in (("ach_total_gib_s", "achieved_total_gib_s"),
                             ("ach_press_gib_s", "achieved_bw_gib_s"),
                             ("probe_gib_s", "probe_gib_s"),
                             ("p25", "lat_p25_ns"), ("p50", "lat_p50_ns"),
                             ("p75", "lat_p75_ns"), ("p95", "lat_p95_ns"),
                             ("mean", "lat_mean_ns"),
                             ("frame_ns", "probe_frame_ns"),
                             ("delta", "delta_p50_ns")):
                v = f(r, col)
                if v is not None:
                    e.setdefault(key, []).append(v)

            # ops = the lines the socket delivered in the co_run window,
            # probe included.  Every per-op ratio below divides by it.
            pb = f(r, "pressure_completed_bytes")
            pl = f(r, "probe_lines")
            ops = ((pb / LINE) if pb is not None else 0.0) + (pl or 0.0)

            ti = f(r, "tor_inserts")
            to = f(r, "tor_occupancy")
            res = div(div(to, ti), U)

            if g == "occ":
                if res is not None:
                    e.setdefault("ia_res", []).append(res)
                # The stall fraction needs this rung's histogram AND the N = 0
                # rung's p50, which is not known yet -- keep the file name.
                rep = int(f(r, "rep") or 0)
                stem = hist_index(d).get((n, rep))
                if stem:
                    e.setdefault("hist_files", []).append((d, stem))
            elif g == "ingress":
                if res is not None:
                    e.setdefault("ing_res", []).append(res)
                rej = div(f(r, "cha_ev2"), ti)
                if rej is not None:
                    e.setdefault("rej_per_ins", []).append(rej)
            elif g == CLASS_GROUP[kernel]:
                if res is not None:
                    e.setdefault("class_res", []).append(res)
                v = div(ti, ops)
                if v is not None:
                    e.setdefault("class_ins_op", []).append(v)
                # THE PROBE'S OWN REQUEST, and the reason it is taken here and
                # not from `occ`.  Phase 0 measured the AGGREGATE iA count on
                # CHA X at 2.04 per sample parked and 1.12 loaded for the rd
                # kernel: one demand read plus a clean L2 eviction that mostly
                # stops happening under load, because the CHA back-invalidates
                # the line first.  The aggregate residency is therefore a
                # load-dependent BLEND of two different waits.  The class
                # window counts the timed opcode, exactly once per sample, at
                # every rung -- so `x_res` is the read's wait and not a mix.
                xr_c = xdiff(r, "x", "s0", "s1")
                if xr_c is not None:
                    e.setdefault("x_res", []).append(xr_c / U)
                xi_c = xdiff_ins(r)
                v = div(xi_c, f(r, "hist_samples"))
                if v is not None:
                    e.setdefault("x_ins_frac", []).append(v)
            elif g == "tor_own":
                own = div(div(f(r, "own_s0"), f(r, "own_s1")), U)
                if own is not None:
                    e.setdefault("own_res", []).append(own)
                v = div(f(r, "own_s1"), f(r, "hist_samples"))
                if v is not None:
                    e.setdefault("own_ins_frac", []).append(v)
            elif g == "irq_own":
                own = div(div(f(r, "own_s0"), f(r, "own_s1")), U)
                if own is not None:
                    e.setdefault("own_ing_res", []).append(own)
            elif g == "torq_remote":
                rr = div(div(f(r, "tor_occupancy_home"),
                             f(r, "tor_inserts_home")), U)
                if rr is not None:
                    e.setdefault("rrq_res", []).append(rr)
                v = div(f(r, "tor_inserts_home"), ops)
                if v is not None:
                    e.setdefault("rrq_ins_op", []).append(v)
                xh = xdiff(r, "xh", "s0", "s1")
                if xh is not None:
                    e.setdefault("xh_rrq_res", []).append(xh / U)
            elif g == "torq_wbq":
                wb = div(div(f(r, "tor_occupancy_home"),
                             f(r, "tor_inserts_home")), U)
                if wb is not None:
                    e.setdefault("wbq_res", []).append(wb)
                v = div(f(r, "tor_inserts_home"), ops)
                if v is not None:
                    e.setdefault("wbq_ins_op", []).append(v)
                xh = xdiff(r, "xh", "s0", "s1")
                if xh is not None:
                    e.setdefault("xh_wbq_res", []).append(xh / U)

            # --- CHA X, from whichever group carries the pair -------------
            xr = xdiff(r, "x", "s0", "s1")
            if xr is not None:
                if g == "occ":
                    # The AGGREGATE difference, kept in its own column: it is
                    # every iA request the probe core put on X, which for the
                    # rd and wb kernels is more than the timed one.
                    e.setdefault("x_res_ia", []).append(xr / U)
                elif g == "ingress":
                    e.setdefault("x_ing_res", []).append(xr / U)
            if g == "occ":
                xi = xdiff_ins(r)
                v = div(xi, f(r, "hist_samples"))
                if v is not None:
                    e.setdefault("x_ins_ia_frac", []).append(v)

            # --- iMC / M2M, from every group (median over all of them) ----
            for key, num, den, clk in (
                    ("rpq_res_ns", "rpq_occupancy", "rpq_inserts", DCLK),
                    ("wpq_res_ns", "wpq_occupancy", "wpq_inserts", DCLK)):
                v = div(div(f(r, num), f(r, den)), clk)
                if v is not None:
                    e.setdefault(key, []).append(v)
            for key, col in (("cas_rd_op", "imc_cas_rd"),
                             ("cas_wr_op", "imc_cas_wr"),
                             ("dir_lk_op", "m2m_dir_lookup"),
                             ("dir_up_op", "m2m_dir_update")):
                v = div(f(r, col), ops)
                if v is not None:
                    e.setdefault(key, []).append(v)
    return acc, meta, missing


def xdiff(r, pfx, occ_slot, ins_slot):
    """CHA X's residency in TICKS: (occ_co - occ_po*s) / (ins_co - ins_po*s).

    s scales the press_only window onto the co_run window by the two windows'
    DELIVERED LINES, so a pressure that ran a few percent faster without the
    probe beside it does not leak into the difference."""
    co_o = r.get(f"{pfx}_{occ_slot}_co")
    po_o = r.get(f"{pfx}_{occ_slot}_po")
    co_i = r.get(f"{pfx}_{ins_slot}_co")
    po_i = r.get(f"{pfx}_{ins_slot}_po")
    if "" in (co_o, po_o, co_i, po_i) or None in (co_o, po_o, co_i, po_i):
        return None
    try:
        co_o, po_o, co_i, po_i = (float(co_o), float(po_o),
                                  float(co_i), float(po_i))
    except ValueError:
        return None
    s = scale(r)
    d_o = co_o - po_o * s
    d_i = co_i - po_i * s
    if d_i <= 0:
        return None
    return d_o / d_i


def xdiff_ins(r):
    """The difference's INSERT count alone -- G-cha 3's numerator."""
    co_i, po_i = r.get("x_s1_co"), r.get("x_s1_po")
    if co_i in (None, "") or po_i in (None, ""):
        return None
    try:
        return float(co_i) - float(po_i) * scale(r)
    except ValueError:
        return None


# Failure markers a cell's `notes` can carry.  `g_cas rd=... wr=...` and
# `g_own frac=...` are INFORMATIONAL and appear on valid cells too; only the
# `_fail;` suffix and these four names mean the cell was rejected.
_FAILED = ("_fail;", "cov=", "recovery_open", "overlap=", "no_level_witness",
           "park_timeout", "probe_stop_timeout", "no_percha",
           "pacing_error", "over_delivery", "g_press active=",
           "no_solo_cas_witness", "no_victim_witness")


def usable(r):
    """Is this cell's measurement good?

    Normally that is `valid == 1`.  The ONE documented exception is a cell
    whose only complaint is `probe_shallow cas_wr/line`, the write kernels'
    solo-pass DRAM witness.  That check was retired from the probe on
    2026-09-03 because it is noise -- the solo pass is ~1.5 ms and this box's
    iMC CAS counters are multiplexed, so the same operation measured 0.147 and
    2.302 in different cells -- and the same question is answered soundly by
    the 2 s co-run window, where G-cas reads 1.006-1.056 on exactly these
    cells and IS gated.

    Cells taken BEFORE that fix carry valid = 0 for that reason alone.  Their
    data is unaffected: re-running would produce the same numbers with a
    different flag.  Accepting them here recovers 75 of 1443 cells without a
    2.5-hour re-run, and the `notes` column still says what happened, so the
    decision is auditable rather than silent.  A cell that failed for ANY
    other reason is skipped as before."""
    if r.get("valid") == "1":
        return True
    n = r.get("notes") or ""
    if "probe_shallow cas_wr" not in n:
        return False
    return not any(m in n for m in _FAILED)


def scale(r):
    """The two windows' pressure ratio. 0 at the parked rung, where the
    press_only window measured the ambient and nothing else."""
    po = f(r, "po_press_lines")
    pb = f(r, "pressure_completed_bytes")
    if not po or pb is None:
        return 0.0
    return (pb / LINE) / po


# ------------------------------------------------------------------ output
def reduce_arm(root, arm, stamp, phase0, out_dir):
    rows = []
    report = []
    for kernel in KERNELS:
        acc, meta, missing = collect(root, kernel, arm, stamp, phase0)
        if missing:
            report.append(f"  (missing {kernel}: {missing[0]})")
        if not acc:
            continue
        # The stall threshold is THIS kernel and arm's parked p50, x3.
        base = med(acc.get(0, {}).get("p50", []))
        thr = base * STALL_MULT if base else None
        for n in sorted(acc):
            e = acc[n]
            sf = None
            if thr:
                fr = []
                for d, tag in e.get("hist_files", []):
                    c, ov = load_hist(d, tag)
                    v = hist_stall(c, ov, thr)
                    if v is not None:
                        fr.append(v)
                sf = med(fr)
            own = med(e.get("own_res", []))
            own_ing = med(e.get("own_ing_res", []))
            xres = med(e.get("x_res", []))
            xing = med(e.get("x_ing_res", []))
            p50 = med(e.get("p50", []))
            # core_ns = p50 - ingress wait - TOR wait.
            #
            # THE TID PAIR CANNOT SUPPLY EITHER WAIT ON THIS PART, and that is
            # a measurement, not an assumption.  From ONE control register with
            # tid_en set, at 31 pressure threads on Path 2:
            #     TOR_INSERTS.IA      tid 3.77e6  vs socket 8.52e9   ratio 0.00044
            #     TOR_OCCUPANCY.IA    tid 1.18e12 vs socket 3.09e12  ratio 0.38
            # The filter works on the INSERT event and does nothing to the
            # OCCUPANCY event -- 38 % of a 32-core socket is not one core.  At
            # the parked rung the two agree (0.975) only because the probe is
            # then the socket's only iA traffic, which is exactly how a filter
            # that does nothing looks when there is nothing to filter.
            #
            # So the residency comes from the X difference, always, and the tid
            # groups keep their real job: an independent count of the probe's
            # own INSERTS (own_ins_frac), which is valid and is what ds section
            # 6 item 4's cross-check reduces to on this hardware.
            if xres is not None and xing is not None and p50 is not None:
                core, src = p50 - xing - xres, "xdiff"
                # A NEGATIVE `Core` IS NOT A NUMBER, IT IS A FAILED
                # SUBTRACTION, and emitting it invites a bar chart with a
                # negative segment.  Two things make it happen here and both
                # are properties of the instrument, not of the machine:
                #   - the probe's p50 has its empty-fence FRAME subtracted and
                #     the TOR residency does not, so the two are not on the
                #     same baseline to within the frame (~22 ns);
                #   - at a loaded rung the ingress X difference has no
                #     resolution at all (measured up to 5 885 ns against a
                #     397 ns p50), because RxC_INSERTS counts pipeline passes
                #     rather than requests and the probe is ~3 % of the slice.
                # So the column is left EMPTY and core_src says which way it
                # failed, rather than carrying a plausible-looking negative.
                if core < 0.0:
                    core, src = None, "unclosed"
            else:
                core, src = None, "missing"
            rows.append({
                "kernel": kernel, "arm": arm, "threads": n,
                "ach_total_gib_s": med(e.get("ach_total_gib_s", [])),
                "ach_press_gib_s": med(e.get("ach_press_gib_s", [])),
                "probe_gib_s": med(e.get("probe_gib_s", [])),
                "p25": med(e.get("p25", [])), "p50": p50,
                "p75": med(e.get("p75", [])), "p95": med(e.get("p95", [])),
                "mean": med(e.get("mean", [])),
                "stall_frac": sf, "frame_ns": med(e.get("frame_ns", [])),
                "delta": med(e.get("delta", [])),
                "ia_res": med(e.get("ia_res", [])),
                "ing_res": med(e.get("ing_res", [])),
                "rej_per_ins": med(e.get("rej_per_ins", [])),
                "class_res": med(e.get("class_res", [])),
                "class_ins_op": med(e.get("class_ins_op", [])),
                "x_res": xres, "x_ins_frac": med(e.get("x_ins_frac", [])),
                "x_res_ia": med(e.get("x_res_ia", [])),
                "x_ins_ia_frac": med(e.get("x_ins_ia_frac", [])),
                "x_ing_res": xing, "own_res": own,
                "own_ins_frac": med(e.get("own_ins_frac", [])),
                "own_ing_res": own_ing, "core_ns": core, "core_src": src,
                "rrq_res": med(e.get("rrq_res", [])),
                "wbq_res": med(e.get("wbq_res", [])),
                "wbq_ins_op": med(e.get("wbq_ins_op", [])),
                "rrq_ins_op": med(e.get("rrq_ins_op", [])),
                "xh_rrq_res": med(e.get("xh_rrq_res", [])),
                "xh_wbq_res": med(e.get("xh_wbq_res", [])),
                "rpq_res_ns": med(e.get("rpq_res_ns", [])),
                "wpq_res_ns": med(e.get("wpq_res_ns", [])),
                "cas_rd_op": med(e.get("cas_rd_op", [])),
                "cas_wr_op": med(e.get("cas_wr_op", [])),
                "dir_lk_op": med(e.get("dir_lk_op", [])),
                "dir_up_op": med(e.get("dir_up_op", [])),
                "probe_cha": meta.get("probe_cha"),
                "probe_cha_home": meta.get("probe_cha_home"),
                "family_m": meta.get("family_m"),
                "ncells": len(e.get("ncells", [])),
                "nvalid": len(e.get("nvalid", [])),
                "nrecovered": len(e.get("nrecovered", [])),
            })
    os.makedirs(out_dir, exist_ok=True)
    path = os.path.join(out_dir, "selfload_summary.csv")
    with open(path, "w", newline="") as fh:
        w = csv.DictWriter(fh, fieldnames=COLS, extrasaction="ignore")
        w.writeheader()
        for r in rows:
            w.writerow({k: fmt(r.get(k)) for k in COLS})
    return rows, path, report


def fmt(v):
    if v is None:
        return ""
    if isinstance(v, float):
        return "%.4f" % v
    return v


def print_table(rows):
    """The operator's view: one line per rung, the four numbers that decide
    whether the campaign is working."""
    hdr = ("kern arm     N   total   press   probe     p25     p50     p75"
           "     p95  stall  x_frac own_fr   core valid")
    print(hdr)
    print("-" * len(hdr))
    for r in rows:
        def g(k, w=7, p=1):
            v = r.get(k)
            return (("%*.*f" % (w, p, v)) if isinstance(v, float)
                    else " " * (w - 1) + "-")
        print("%-4s %-6s %2d %s %s %s %s %s %s %s %s %s %s %s %d/%d" % (
            r["kernel"], r["arm"], r["threads"],
            g("ach_total_gib_s"), g("ach_press_gib_s"),
            "%7.3f" % r["probe_gib_s"] if isinstance(r["probe_gib_s"], float)
            else "      -",
            g("p25"), g("p50"), g("p75"), g("p95"),
            "%6.4f" % r["stall_frac"] if isinstance(r["stall_frac"], float)
            else "     -",
            "%7.3f" % r["x_ins_frac"] if isinstance(r["x_ins_frac"], float)
            else "      -",
            "%6.3f" % r["own_ins_frac"] if isinstance(r["own_ins_frac"], float)
            else "     -",
            g("core_ns", 6), r["nvalid"], r["ncells"]))


def phase0_report(rows):
    """ds section 4.3's six questions, answered from the two rungs."""
    print("\n=== phase 0 gates (ds section 4.3) ===")
    for r in rows:
        n = r["threads"]
        ok_cha = (isinstance(r["x_ins_frac"], float)
                  and 0.85 <= r["x_ins_frac"] <= 1.15)
        # G-own is a CROSS-CHECK, not a pass/fail: the tid pair can only be the
        # aggregate (occupancy is counter-0-only), and the aggregate is the
        # load-dependent quantity.  Reported beside the aggregate X difference,
        # which is the number it should agree with.
        ok_own = None
        # At the parked rung this IS gate G-cha 2 and it decides the cell.  At a
        # loaded rung it is gate G-cha 3, which the ds records rather than
        # gates: see its section 5.2 row for the measured reason.
        label = ("G-cha2=" + ("PASS" if ok_cha else "FAIL")) if n == 0 else \
                ("G-cha3(recorded)=" + ("in band" if ok_cha else "OUT of band"))
        print(f"  {r['kernel']:2s} N={n:<2d} {label}"
              f" (class x_ins_frac={fmt(r['x_ins_frac']) or '-'})  "
              f"agg: X={fmt(r['x_ins_ia_frac']) or '-'} "
              f"tid={fmt(r['own_ins_frac']) or '-'}  "
              f"total={fmt(r['ach_total_gib_s'])} GiB/s  "
              f"p50={fmt(r['p50'])} ns  frame={fmt(r['frame_ns'])} ns")
    print("  `class x_ins_frac` is the gate: the probe's own timed opcode on "
          "CHA X, one per sample by construction.")
    print("  `agg` is the aggregate iA count by the two algorithms (X "
          "difference / tid filter) -- NOT one per sample, and their spread "
          "is what ds section 6 item 4 compares.")


def main(argv=None):
    p = argparse.ArgumentParser(description=__doc__.split("\n")[3])
    p.add_argument("--stamp", required=True)
    p.add_argument("--arm", required=True, choices=["s1mem", "s0mem"])
    p.add_argument("--root", default=REPO)
    p.add_argument("--phase0", action="store_true")
    p.add_argument("--out", default="")
    a = p.parse_args(argv)

    root = os.path.abspath(a.root)
    tag = "_p0" if a.phase0 else ""
    out = a.out or os.path.join(root, "log", "host_bw_lat",
                                f"selfload_{a.arm}_{a.stamp}{tag}_analysis")
    rows, path, report = reduce_arm(root, a.arm, a.stamp, a.phase0, out)
    for line in report:
        print(line)
    if not rows:
        print("REFUSED: no threads-mode rows found -- nothing to reduce",
              file=sys.stderr)
        return 1
    print_table(rows)
    if a.phase0:
        phase0_report(rows)
    print(f"\nwrote {path} ({len(rows)} rungs)")
    return 0


if __name__ == "__main__":
    sys.exit(main())
