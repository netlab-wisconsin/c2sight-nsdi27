#!/usr/bin/env python3
"""
File: python/experiments/host_bw_lat/reduce_selfload_qchain.py
Author: Peichen Guo

The host self-load QUEUE-CHAIN census's reducer.
Design spec (methodology authority, frozen schemas in sections 7.3 / 7.3b):
    doc/specs/2026-09-04-selfload-queue-chain-ds.zh.md
Twin reducer (same shape, same clock constants):
    reduce_selfload_ladder.py

WHAT IT JOINS.  One run directory per (kernel, arm, CHA group); the perf-side
programming rides ON those runs, so one directory carries a CHA group AND an
M2M set AND -- on Path 4 -- an M3UPI/UPI set.  The join key is (kernel, arm,
N), N being `press_threads_active`.

EVERY PAIR IS TAKEN FROM THE RUN THAT CARRIES IT, and which run that is comes
from the ROW, never from the directory name: the CHA pairs dispatch on the
`cha_group` column, the M2M pairs on `m2m_set`, the M3UPI/UPI pairs on
`upi_set`, the core pairs on `vcore_set` / `press_set`.  A directory renamed by
hand therefore cannot silently relabel a counter.

A pair the run list programs twice on one arm (ds section 4.2: every M2M set
appears at least twice) is REPRODUCED, not averaged blind: each run's own
median over repetitions is taken first, then the median across runs, and the
relative spread between them goes in qchain_pairs.csv's `spread` column (ds
section 11 item 5).

THE THREE TABLES.
  qchain_summary.csv  one row per (kernel, arm, N) -- ds section 7.3
  qchain_pairs.csv    one row per (kernel, arm, N, pair) -- the long format
  qchain_burst.csv    one row per (arm, N, k) -- ds section 7.3b

NO PANDAS, NO NUMPY.  tests/unit/README.md: the rig's Python is fragile and
the reducers must run on it.  csv + statistics + array, nothing else -- the
two-segment fit in knee_fit() is three normal equations solved by hand.

Usage:
    reduce_selfload_qchain.py --stamp 20260904_120000 [--phase0]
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

KERNELS = ["rd", "nt"]            # the `wb` kernel is not in this ds
ARMS = ["s1mem", "s0mem"]         # s1mem = Path 2, s0mem = Path 4
# The class window each kernel is timed in: one opcode class per kernel.
CLASS_GROUP = {"rd": "tor_drd", "nt": "tor_wcilf"}
# Every --cha-group the run list (ds section 4.2) can produce a directory for.
CHA_GROUPS = ["occ", "ingress", "tor_drd", "tor_wcilf",
              "cms_rx_ad", "cms_rx_bl", "cms_tx_h_ad", "cms_tx_v_ad",
              "cms_tx_h_bl", "cms_tx_v_bl", "cms_crd",
              "torq_remote", "torq_wbq"]

# ---- clocks (ds section 5.1).  THE SAME VALUES AS reduce_selfload_ladder.py's
# same-named constants -- tests/unit/test_selfload_qchain.py asserts equality,
# because two reducers that disagree about the uncore clock produce two
# different pictures of one machine.
U = 2.3        # uncore GHz (CHA / CMS / M2M / M3UPI), MSR 0x620 = 0x17
DCLK = 2.4     # iMC DCLK GHz, DDR5-4800
LINE = 64.0
STALL_MULT = 3.0
# UPI LL is NOT on the uncore clock: it runs on the link's own "kfclks" and
# the set carries a CLOCKTICKS slot so the window can convert itself.

# Box counts, needed only where a CYCLE counter must become a FRACTION.
# The CSV columns are socket sums (ds section 7.2), so the denominator is
# boxes x window x clock.
M2M_BOXES = 4        # ds section 7.2: "the home socket's four boxes summed"
UPI_BOXES = 3        # ds section 9 danger 18: uncore_upi_N is a LINK, all 3
# WPQ_NO_REG_CRD.CHN0 only.  See the comment beside m2m_wpq_nocrd_frac: this
# host's M2M has one populated channel, and the CHN1 counter free-runs at
# about half the box clock instead of reading zero the way every other .CH1
# event does.
M2M_WPQ_CHANNELS = 1
CMS_CRD_RINGS = 2     # the AD and the BL credit-stall counters

# ---- the identity gates (ds section 5.2 G-ident / G-ident-load)
IDENT_TOL_PARKED = 0.15
IDENT_TOL_LOADED = 0.10
G_CHAIN_SLACK = 1.15   # G-chain: sum_visible <= 1.15 x p50.  Recorded only

# The frozen summary schema, ds section 7.3, in ITS order.  Do not reorder and
# do not insert -- a reader diffing this list against the ds must see it match.
COLS = ["kernel", "arm", "threads", "point", "ach_total_gib_s",
        "ach_press_gib_s", "probe_gib_s",
        "p25", "p50", "p75", "p95", "stall_frac", "core_ns",
        "vc_res_ns", "vc_ins_per_sample", "vc_fb_full_frac",
        "vc_bound_stores_frac",
        "press_res_ns", "press_ins_per_line", "press_fb_full_frac",
        "press_bound_stores_frac",
        "cms_tx_h_ad_res", "cms_tx_v_ad_res", "cms_tx_h_bl_res",
        "cms_tx_v_bl_res",
        "cms_rx_ad_res", "cms_rx_bl_res", "cms_rx_ad_x_res",
        "cms_rx_bl_x_res", "cms_crd_stall_frac",
        "irq_res", "rej_per_ins", "class_res", "class_ins_op",
        "m2m_rxc_ad_res", "m2m_tracker_res", "m2m_wr_posted_res",
        "m2m_wr_nonposted_res",
        "m2m_tracker_ins_op", "m2m_wr_posted_ins_op",
        "m2m_wr_nonposted_ins_op", "m2m_wpq_nocrd_frac",
        "wpq_res_ns", "rpq_res_ns", "cas_rd_op", "cas_wr_op", "dir_lk_op",
        "dir_up_op",
        "m3_rxc_adreq_res", "m3_rxc_blwb_res", "m3_rxc_adreq_ins_op",
        "m3_rxc_blwb_ins_op",
        "m3_flq_ad_req_res", "m3_flq_ad_rsp_home_res", "m3_flq_bl_wb_res",
        "m3_flq_bl_ncb_res",
        "upi_txl_res", "upi_rxl_home_res", "m3_cms_home_bl_res",
        "rrq_res", "wbq_res", "rrq_ins_op", "wbq_ins_op",
        "m2m_home_tracker_res", "m2m_home_wr_posted_res",
        "m2m_home_wr_nonposted_res", "wpq_home_res_ns",
        "wc_pull_ns", "wc_k_knee", "wc_slope_below", "wc_slope_above",
        "ident_fail", "sum_visible_ns", "gap_ns", "ncells", "nvalid",
        # --- appended 2026-09-04 (author): the probe's MEAN latency, the
        # per-cell `lat_mean_ns` medianed over repetitions like p50.  The
        # figures' probe tick reads it; `gap_ns` above stays p50-based as the
        # ds defines it, the _chain sheet derives its own residual from this.
        "mean"]

PAIR_COLS = ["kernel", "arm", "threads", "pair", "box", "res_ns", "ins_op",
             "ident_expect", "ident_ok", "spread", "source_run"]

BURST_COLS = ["arm", "threads", "k", "burst_p25", "burst_p50", "burst_p75",
              "burst_p95", "burst_count", "all_req_per_burst", "gate_burst",
              "wc_k_knee", "wc_slope_below", "wc_slope_above", "wc_pull_ns",
              "fit_sse", "knee_open"]


# --------------------------------------------------------------- null-safe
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


def add(a, b):
    """a + b over columns that may be absent.  None + x is x, so a set whose
    second channel was never programmed still yields its first channel."""
    if a is None:
        return b
    if b is None:
        return a
    return a + b


def fmt(v):
    if v is None:
        return ""
    if isinstance(v, float):
        return "%.4f" % v
    return v


# ------------------------------------------------------------ pure functions
def residency(occ, ins, hz):
    """A queue's mean residency in NANOSECONDS.

    sum(occupancy) / sum(inserts) is the mean depth-time in the box's own
    ticks; dividing by the box's clock turns it into time.  @hz is that clock
    in HERTZ -- the module's U and DCLK constants are in GHz to match the twin
    reducer, so multiply by 1e9 at the call site.

    None whenever an input is missing or a divisor is zero.  An absent column
    is not a zero: a queue nobody programmed measured nothing, and reporting
    0 ns for it would put a real segment on a bar chart at length zero."""
    if occ is None or ins in (None, 0, 0.0) or hz in (None, 0, 0.0):
        return None
    return (occ / ins) / hz * 1e9


def identity(ins_co, ins_po, samples):
    """Inserts per probe sample at the PARKED rung (ds section 5.2 G-ident).

    The press_only window at N = 0 carries the ambient and nothing else, so
    the difference between the two windows is the probe's own insert count.
    Pairs with no press_only twin column pass ins_po = 0, which makes this the
    raw count per sample -- correct at N = 0 for the same reason."""
    if ins_co is None or samples in (None, 0, 0.0):
        return None
    return (ins_co - (ins_po or 0.0)) / samples


def ident_ok(v, expect, tol):
    """Does a measured identity sit within @tol of what ds section 5.1 says?

    ABSOLUTE tolerance, because the expectation is a count: "1 per line" with
    tol 0.15 admits 0.85..1.15, and "0 per line" admits -0.15..0.15.  None
    when the pair has no expectation (the ds records it rather than judging
    it) or when nothing was measured -- neither is a failure."""
    if expect is None or v is None:
        return None
    return abs(v - expect) <= tol


def upi_clock_hz(clockticks, window_s, nbox=UPI_BOXES):
    """The UPI link layer's own clock, in Hz (ds section 5.1, gate G-clk).

    The LL box counts in "kfclks", not in uncore ticks, so the set carries a
    CLOCKTICKS slot and the window converts itself.  The CSV column is the SUM
    over that handle's boxes (ds section 9 danger 18: uncore_upi_N indexes a
    LINK, and all three are summed), so the per-box rate divides by @nbox --
    the occupancy and inserts in the same row are summed the same way, and a
    residency built from a 3x clock would be 3x too short."""
    if clockticks is None or window_s in (None, 0, 0.0) or not nbox:
        return None
    return clockticks / window_s / nbox


def knee_fit(ks, p50s):
    """Two connected straight segments over the k list (ds section 7.3b).

    THE MODEL.  y = a + b1 * min(k, K) + b2 * max(0, k - K): one intercept and
    two slopes, continuous at the knee, three free parameters.  The knee K is
    restricted to a k that was actually measured, so the search is a loop over
    the list and each candidate is an ordinary three-parameter least squares.
    The candidate with the smallest SSE wins; ties keep the earlier k.

    WHY THE KNEE IS THE ANSWER.  Below K the burst costs k times the single-
    line issue cost; above K a store must wait for the oldest write-combining
    buffer to be pulled, so the burst advances at the recycle rate and the
    slope becomes (WC lifetime / K).  Hence wc_pull_ns = slope_above * K.

    A KNEE AT EITHER END OF THE LIST IS NOT A KNEE: it means the list did not
    bracket the structure (ds section 5.2 G-burst, section 11 item 7).  Those
    fits return knee_open = 1 and the caller must leave the wc_* columns
    empty.

    Returns None when fewer than three points survive, else a dict:
    knee, slope_below, slope_above, pull_ns, sse, knee_open."""
    pts = [(float(k), float(y)) for k, y in zip(ks, p50s)
           if k is not None and y is not None]
    if len(pts) < 3:
        return None
    pts.sort()
    xs = [p[0] for p in pts]
    ys = [p[1] for p in pts]
    best = None
    for K in xs:
        basis = [(1.0, min(x, K), max(0.0, x - K)) for x in xs]
        coef = _lstsq3(basis, ys)
        if coef is None:
            continue
        sse = 0.0
        for (b0, b1, b2), y in zip(basis, ys):
            e = coef[0] * b0 + coef[1] * b1 + coef[2] * b2 - y
            sse += e * e
        if best is None or sse < best[0] - 1e-12:
            best = (sse, K, coef)
    if best is None:
        return None
    sse, K, coef = best
    return {"knee": K, "slope_below": coef[1], "slope_above": coef[2],
            "pull_ns": coef[2] * K, "sse": sse,
            "knee_open": 1 if (K == xs[0] or K == xs[-1]) else 0}


def _lstsq3(basis, ys):
    """Least squares for three columns, by the normal equations.

    A candidate knee at either end of the k list makes one column constant or
    identically zero, so the 3x3 is SINGULAR by construction there.  A pivot
    that vanishes therefore pins its coefficient at 0 and the fit continues
    with the remaining columns -- which is exactly the degenerate model (one
    straight line) that candidate stands for.  Refusing it instead would drop
    the two candidates whose whole job is to report `knee_open`."""
    m = [[0.0] * 4 for _ in range(3)]
    for b, y in zip(basis, ys):
        for i in range(3):
            for j in range(3):
                m[i][j] += b[i] * b[j]
            m[i][3] += b[i] * y
    scale = max(abs(m[i][j]) for i in range(3) for j in range(3)) or 1.0
    eps = 1e-9 * scale
    piv = [-1, -1, -1]
    row = 0
    for col in range(3):
        best, bi = eps, -1
        for i in range(row, 3):
            if abs(m[i][col]) > best:
                best, bi = abs(m[i][col]), i
        if bi < 0:
            continue                      # column is degenerate: coefficient 0
        m[row], m[bi] = m[bi], m[row]
        d = m[row][col]
        for j in range(col, 4):
            m[row][j] /= d
        for i in range(3):
            if i != row and m[i][col]:
                fct = m[i][col]
                for j in range(col, 4):
                    m[i][j] -= fct * m[row][j]
        piv[col] = row
        row += 1
    return [m[piv[c]][3] if piv[c] >= 0 else 0.0 for c in range(3)]


# ------------------------------------------------------- the pair dictionary
# ds section 5.1's two tables, one row per (occupancy, inserts) pair.  Fields:
#   name   the pair's name, used in qchain_pairs.csv and in `ident_fail`
#   box    which PMU it lives on -- the label a caption must carry
#   col    the result.csv column that says which run carries it
#   val    the value that column must have ("__class__" = this kernel's class
#          window, "__any__" = every run measures it)
#   get    (occ, ins, clock_hz) out of one row
#   res    the summary column its residency goes in
#   ins    the summary column its inserts-per-line goes in, or None
#   den    the denominator for `ins_op`: the socket's delivered lines, the
#          probe's samples, or the pressure's delivered lines
def _cha(r):
    """Any CHA/CMS group: slots 0/1 are the residency pair on the REQUESTER
    socket, always, whatever --cha-group selected (the probe's own comment at
    host_bw_lat_probe.c's witness_delta)."""
    return f(r, "tor_occupancy"), f(r, "tor_inserts"), U * 1e9


def _cha_home(r):
    """The same two slots read on the HOME socket -- the only place a Path 4
    RRQ/WBQ residency exists."""
    return f(r, "tor_occupancy_home"), f(r, "tor_inserts_home"), U * 1e9


def _cha_x(r):
    """CHA X's own tile: co_run minus a line-scaled press_only (ds section 5.2
    G-ident, "the CMS tile pairs are judged on the CHA X difference")."""
    o, i = xdiff(r)
    return o, i, U * 1e9


def _slots(prefix, occ, ins, clk="uncore"):
    """A perf-side pair built from the four slot columns of one set.

    @occ and @ins are lists of slot indices to SUM: a two-channel M2M queue is
    one queue measured twice, so CH0 + CH1 over CH0 + CH1 is its residency."""
    def g(r):
        o = None
        for s in occ:
            o = add(o, f(r, "%s%d" % (prefix, s)))
        i = None
        for s in ins:
            i = add(i, f(r, "%s%d" % (prefix, s)))
        return o, i, _clock(r, clk)
    return g


def _clock(r, clk):
    if clk == "uncore":
        return U * 1e9
    if clk == "dclk":
        return DCLK * 1e9
    if clk == "core":
        khz = f(r, "vcore_khz")
        return khz * 1e3 if khz else None
    if clk in ("upi_r", "upi_h"):
        # SLOT 2 of the upi_ll set is THAT HANDLE's own CLOCKTICKS: both its
        # handles are {occupancy, inserts, CLOCKTICKS} (ds part 2 Task 4
        # step 2).  The link layer is not on the uncore clock, so using U here
        # would be wrong by whatever ratio the link happens to run at.
        return upi_clock_hz(f(r, "%s2" % clk), f(r, "window_s"))
    return None


def _vcore(r):
    """The probe core's pair.  Under `offcore` slots 0/1 are
    OFFCORE_REQUESTS_OUTSTANDING / OFFCORE_REQUESTS.DEMAND_DATA_RD and the
    ratio is a residency.  Under `store` there IS NO outstanding event for
    streaming stores on Golden Cove (ds section 5.1 row 1'), so slot 0 is a
    COUNT (ALL_REQUESTS) and the pair yields no residency at all -- the burst
    probe is the only core-side lifetime for `nt`."""
    if (r.get("vcore_set") or "") == "store":
        return None, f(r, "vcore_offc_occ"), _clock(r, "core")
    return f(r, "vcore_offc_occ"), f(r, "vcore_offc_ins"), _clock(r, "core")


def _press(r):
    """The pressure cores' pair, summed over the N released cores, same set as
    the probe core's (ds section 3 item 2)."""
    if (r.get("press_set") or "") == "store":
        return None, f(r, "press_c0"), _clock(r, "core")
    return f(r, "press_c0"), f(r, "press_c1"), _clock(r, "core")


PAIRS = [
    # name, box, col, val, get, res, ins, den
    ("vcore", "core", "vcore_set", ("offcore", "store"), _vcore,
     "vc_res_ns", "vc_ins_per_sample", "samples"),
    ("press", "core", "press_set", ("offcore", "store"), _press,
     "press_res_ns", "press_ins_per_line", "press"),

    ("cms_tx_h_ad", "cms", "cha_group", ("cms_tx_h_ad",), _cha,
     "cms_tx_h_ad_res", None, "ops"),
    ("cms_tx_v_ad", "cms", "cha_group", ("cms_tx_v_ad",), _cha,
     "cms_tx_v_ad_res", None, "ops"),
    ("cms_tx_h_bl", "cms", "cha_group", ("cms_tx_h_bl",), _cha,
     "cms_tx_h_bl_res", None, "ops"),
    ("cms_tx_v_bl", "cms", "cha_group", ("cms_tx_v_bl",), _cha,
     "cms_tx_v_bl_res", None, "ops"),
    ("cms_rx_ad", "cms", "cha_group", ("cms_rx_ad",), _cha,
     "cms_rx_ad_res", None, "ops"),
    ("cms_rx_bl", "cms", "cha_group", ("cms_rx_bl",), _cha,
     "cms_rx_bl_res", None, "ops"),
    ("cms_rx_ad_x", "cms", "cha_group", ("cms_rx_ad",), _cha_x,
     "cms_rx_ad_x_res", None, "samples"),
    ("cms_rx_bl_x", "cms", "cha_group", ("cms_rx_bl",), _cha_x,
     "cms_rx_bl_x_res", None, "samples"),

    ("irq", "cha", "cha_group", ("ingress",), _cha, "irq_res", None, "ops"),
    ("class", "cha", "cha_group", "__class__", _cha,
     "class_res", "class_ins_op", "ops"),
    ("rrq", "cha", "cha_group", ("torq_remote",), _cha_home,
     "rrq_res", "rrq_ins_op", "ops"),
    ("wbq", "cha", "cha_group", ("torq_wbq",), _cha_home,
     "wbq_res", "wbq_ins_op", "ops"),

    ("m2m_rxc_ad", "m2m", "m2m_set", ("rxc_wpqcrd",),
     _slots("m2m_s", [0], [1]), "m2m_rxc_ad_res", None, "ops"),
    # The two-channel M2M sets interleave the channels, NOT the event kinds:
    # ds part 2 Task 4 step 1 programs them {OCC.CH0, INS.CH0, OCC.CH1,
    # INS.CH1}, so the occupancy is slots 0 and 2 and the inserts 1 and 3.
    # One queue measured on two channels is still one queue: sum, then divide.
    ("m2m_tracker", "m2m", "m2m_set", ("tracker",),
     _slots("m2m_s", [0, 2], [1, 3]),
     "m2m_tracker_res", "m2m_tracker_ins_op", "ops"),
    ("m2m_wr_posted", "m2m", "m2m_set", ("wr_posted",),
     _slots("m2m_s", [0, 2], [1, 3]),
     "m2m_wr_posted_res", "m2m_wr_posted_ins_op", "ops"),
    ("m2m_wr_nonposted", "m2m", "m2m_set", ("wr_nonposted",),
     _slots("m2m_s", [0, 2], [1, 3]),
     "m2m_wr_nonposted_res", "m2m_wr_nonposted_ins_op", "ops"),

    # THE iMC HANDLE PROGRAMS ONE DIRECTION, NOT BOTH.  host_bw_lat_probe
    # opens bw_imc_queue_open() for a read probe and bw_imc_queue_open_wr()
    # for a write one, so on an `rd` run the WPQ columns are the four counters
    # nobody programmed and on an `nt` run the RPQ columns are.  They read
    # back as literal 0, and 0/0 is not a residency -- residency() would take
    # occ=0.0 (a real float) over ins=0 and return None only because the
    # DIVISOR is zero, which is the right answer for the wrong reason.  Gating
    # on the kernel says it for the right one, and keeps a future non-zero
    # ambient in the unprogrammed pair from becoming a bar segment.
    ("rpq", "imc", "pressure_dir", ("rd",),
     lambda r: (f(r, "rpq_occupancy"), f(r, "rpq_inserts"), DCLK * 1e9),
     "rpq_res_ns", None, "ops"),
    ("wpq", "imc", "pressure_dir", ("wr", "wb"),
     lambda r: (f(r, "wpq_occupancy"), f(r, "wpq_inserts"), DCLK * 1e9),
     "wpq_res_ns", None, "ops"),

    # m3_rxc programs {OCC.AD_REQ, INS.AD_REQ, OCC.BL_WB, INS.BL_WB} -- the
    # pairs are adjacent, one class per pair (ds part 2 Task 4 step 2).
    ("m3_rxc_adreq", "m3upi", "upi_set", ("m3_rxc",),
     _slots("upi_r", [0], [1]),
     "m3_rxc_adreq_res", "m3_rxc_adreq_ins_op", "ops"),
    ("m3_rxc_blwb", "m3upi", "upi_set", ("m3_rxc",),
     _slots("upi_r", [2], [3]),
     "m3_rxc_blwb_res", "m3_rxc_blwb_ins_op", "ops"),
    ("m3_flq_ad_req", "m3upi", "upi_set", ("m3_flq_ad",),
     _slots("upi_r", [0], [1]), "m3_flq_ad_req_res", None, "ops"),
    ("m3_flq_ad_rsp_home", "m3upi", "upi_set", ("m3_flq_ad",),
     _slots("upi_h", [0], [1]), "m3_flq_ad_rsp_home_res", None, "ops"),
    # THE BL FLOW QUEUE'S SLOTS ARE NOT {OCC, INS, OCC, INS} (ds section 12
    # deviation A).  The manual gives one class name different bits in the
    # inserts table (2-407) and the occupancy table (2-408) and perf
    # transcribes 2-407 verbatim, so which bit carries a write is a
    # MEASUREMENT.  Each set therefore programs ONE occupancy -- the counter-0
    # restriction allows no more -- and THREE inserts bits:
    #     slot 0  OCCUPANCY on this set's bit  (wb -> bit 1, ncb -> bit 2)
    #     slot 1  INSERTS bit 0
    #     slot 2  INSERTS bit 1
    #     slot 3  INSERTS bit 2
    # The residency below pairs the occupancy with the inserts of the SAME
    # bit, which is the only self-consistent reading; the three
    # inserts-per-line candidates go out beside it as their own pair rows, and
    # the identity gate is what says which bit the write actually used.
    # Between the two sets, bit 1 and bit 2 each get an occupancy, so whichever
    # bit wins has a residency measured for it.
    ("m3_flq_bl_wb", "m3upi", "upi_set", ("m3_flq_bl_wb",),
     _slots("upi_r", [0], [2]), "m3_flq_bl_wb_res", None, "ops"),
    ("m3_flq_bl_ncb", "m3upi", "upi_set", ("m3_flq_bl_ncb",),
     _slots("upi_r", [0], [3]), "m3_flq_bl_ncb_res", None, "ops"),
    # The three candidates, inserts only -- no occupancy, so no residency:
    # these rows exist to be judged, not summed.  They are read from the `wb`
    # set's run; the `ncb` run repeats them and the median rule folds the two.
    ("m3_flq_bl_ins_b0", "m3upi", "upi_set", ("m3_flq_bl_wb",),
     _slots("upi_r", [], [1]), None, "m3_flq_bl_ins_b0_op", "ops"),
    ("m3_flq_bl_ins_b1", "m3upi", "upi_set", ("m3_flq_bl_wb",),
     _slots("upi_r", [], [2]), None, "m3_flq_bl_ins_b1_op", "ops"),
    ("m3_flq_bl_ins_b2", "m3upi", "upi_set", ("m3_flq_bl_wb",),
     _slots("upi_r", [], [3]), None, "m3_flq_bl_ins_b2_op", "ops"),
    ("upi_txl", "upi", "upi_set", ("upi_ll",),
     _slots("upi_r", [0], [1], "upi_r"), "upi_txl_res", None, "ops"),
    ("upi_rxl_home", "upi", "upi_set", ("upi_ll",),
     _slots("upi_h", [0], [1], "upi_h"), "upi_rxl_home_res", None, "ops"),
    # m3_cms_home is ONE occupancy (BL, slot 0) with its inserts in slot 1;
    # slot 2 is the AD inserts as a volume figure and slot 3 a cycle count.
    # A second occupancy is not programmed -- the CMS counter restriction is
    # undocumented and this repo's rule is one per program.
    ("m3_cms_home_bl", "m3upi", "upi_set", ("m3_cms_home",),
     _slots("upi_h", [0], [1]), "m3_cms_home_bl_res", None, "ops"),
]

PAIR_BY_NAME = {p[0]: p for p in PAIRS}
RES_COL = {p[0]: p[5] for p in PAIRS}

# ds section 5.1's last column: how many times a pair should insert per line.
# None = the ds RECORDS this pair rather than judging it.
#
# THE TxR ROWS ARE None ON PURPOSE.  ds section 5.1 row 4 prints "1 for nt,
# 0 for rd" for the BL egress pairs, but section 5.2's G-ident row overrides
# it: "of the CMS tile pairs only RxR is judged, on the CHA X difference; TxR
# is recorded".  A source tile's egress is a socket sum over every tile, and
# what fraction of requests take the horizontal leg is a mesh-topology
# property this campaign does not measure (section 10 item 2), so an
# expectation of exactly 1 there would fail for a reason that is not a fault.
# Part 1 wins over part 2, so the numbers stay in this comment.
IDENT = {
    ("vcore", "rd"): 1.0,          # one demand read per sample
    ("vcore", "nt"): 1.0,          # ALL_REQUESTS once per sample = no re-issue
    ("press", "rd"): 1.0,          # inserts ~ delivered lines
    ("press", "nt"): 1.0,
    ("cms_tx_h_ad", "rd"): None, ("cms_tx_h_ad", "nt"): None,
    ("cms_tx_v_ad", "rd"): None, ("cms_tx_v_ad", "nt"): None,
    ("cms_tx_h_bl", "rd"): None, ("cms_tx_h_bl", "nt"): None,
    ("cms_tx_v_bl", "rd"): None, ("cms_tx_v_bl", "nt"): None,
    ("cms_rx_ad", "rd"): None, ("cms_rx_ad", "nt"): None,
    ("cms_rx_bl", "rd"): None, ("cms_rx_bl", "nt"): None,
    ("cms_rx_ad_x", "rd"): 1.0,    # one request at the destination tile
    ("cms_rx_ad_x", "nt"): 1.0,
    ("cms_rx_bl_x", "rd"): 0.0,    # a read's data is the RETURN leg
    ("cms_rx_bl_x", "nt"): 1.0,
    ("irq", "rd"): 1.0, ("irq", "nt"): 1.0,
    ("class", "rd"): 1.0, ("class", "nt"): 1.0,
    ("m2m_rxc_ad", "rd"): 1.0, ("m2m_rxc_ad", "nt"): 1.0,
    ("m2m_tracker", "rd"): 1.0, ("m2m_tracker", "nt"): 1.0,
    # WHICH of posted / non-posted carries the write IS THE MEASUREMENT
    # (ds section 6 item 5), so `nt` has no expectation to judge.
    ("m2m_wr_posted", "rd"): 0.0, ("m2m_wr_posted", "nt"): None,
    ("m2m_wr_nonposted", "rd"): 0.0, ("m2m_wr_nonposted", "nt"): None,
    # The iMC queues keep their own gate (G-cas) and the frozen summary has no
    # per-line column for them, so their count is recorded in qchain_pairs.csv
    # and judged nowhere here.
    ("rpq", "rd"): None, ("rpq", "nt"): None,
    ("wpq", "rd"): None, ("wpq", "nt"): None,
    ("m3_rxc_adreq", "rd"): 1.0, ("m3_rxc_adreq", "nt"): None,
    ("m3_rxc_blwb", "rd"): 0.0, ("m3_rxc_blwb", "nt"): None,
    ("m3_flq_ad_req", "rd"): 1.0, ("m3_flq_ad_req", "nt"): None,
    ("m3_flq_ad_rsp_home", "rd"): 1.0, ("m3_flq_ad_rsp_home", "nt"): 1.0,
    ("m3_flq_bl_wb", "rd"): None, ("m3_flq_bl_wb", "nt"): None,
    ("m3_flq_bl_ncb", "rd"): None, ("m3_flq_bl_ncb", "nt"): None,
    # THE THREE BL FLOW-QUEUE CANDIDATES (ds section 12 deviation A).  No
    # expectation on either kernel, and that is the point: the ds sets out to
    # MEASURE which bit carries a write, so an expectation here would decide
    # it in advance.  On `rd` nothing should cross on BL at all and all three
    # should read ~0; on `nt` exactly one should read ~1 per line, and that
    # one names the class.
    ("m3_flq_bl_ins_b0", "rd"): None, ("m3_flq_bl_ins_b0", "nt"): None,
    ("m3_flq_bl_ins_b1", "rd"): None, ("m3_flq_bl_ins_b1", "nt"): None,
    ("m3_flq_bl_ins_b2", "rd"): None, ("m3_flq_bl_ins_b2", "nt"): None,
    ("upi_txl", "rd"): None, ("upi_txl", "nt"): None,
    ("upi_rxl_home", "rd"): None, ("upi_rxl_home", "nt"): None,
    ("m3_cms_home_bl", "rd"): None, ("m3_cms_home_bl", "nt"): None,
    ("rrq", "rd"): 1.0, ("rrq", "nt"): None,
    ("wbq", "rd"): None, ("wbq", "nt"): 1.0,
}


def sum_visible(row, kernel, arm):
    """ds section 7.3's summing rule, WORD FOR WORD -- and its nesting.

        core_ns
      + cms_tx(source tile, the class that carries THIS kernel's request)
      + cms_rx(destination tile, same class)
      + irq_res + class_res
      + [after the TOR: m2m_rxc_ad + max(wr_posted, wr_nonposted) for `nt`;
         nothing for `rd`, whose RPQ wait is already inside the TOR]
      + [Path 4: m3_rxc + m3_flq + upi + m3_cms_home + the return
         m3_flq_ad_rsp]

    The class that carries the request is AD for `rd` (the request goes out,
    the data comes back) and BL for `nt` (the write carries its data), which
    is what the identity column of ds section 5.1 rows 4 and 6 says.

    BOTH EGRESS DIRECTIONS ARE ADDED, and the ds's `cms_tx(source tile)` is
    singular, so this is a reading and not a transcription.  A mesh hop turns
    once -- a request leaves its stop vertically and then horizontally, or the
    other way -- so it queues at BOTH egresses and pays both.  The alternative
    reading, that a request takes one or the other, would need the split ds
    section 10 item 2 says is a topology property this experiment only
    records.  If the reading is wrong it inflates `sum_visible`, which is the
    ONE direction G-chain can see: it fires at 1.15x p50, and ds section 6
    item 1 requires the new segments to be small at the control points.  A
    G-chain failure on the controls means this line, not the counters.

    THE HOME SIDE OF PATH 4 IS NOT ADDED.  Its RRQ, WBQ, M2M and WPQ all live
    INSIDE the requester's TOR entry, so adding them would count the same
    nanoseconds twice.  On the s0mem arm the M2M and iMC handles are opened on
    the home socket, so the `m2m_*` and `wpq_res_ns` columns ARE the home
    side's -- which is exactly why the M2M term is gated on the arm and not
    only on the kernel.

    A pair named in the row's `ident_fail` is skipped (ds section 11 item 4:
    drop it, keep running, do not tune the encoding to make it pass).

    THIS RULE IS A PRE-REGISTERED HYPOTHESIS, checked afterwards by G-chain
    and ds section 6 item 1.  G-chain can only catch a term added twice; it
    cannot see a term left out (ds section 10 item 5)."""
    fail = set(x for x in (row.get("ident_fail") or "").split(";") if x)
    seen = [False]
    total = [0.0]

    def take(name, col=None):
        if name is not None and name in fail:
            return
        v = row.get(col or RES_COL[name])
        if isinstance(v, float):
            total[0] += v
            seen[0] = True

    take(None, "core_ns")
    if kernel == "rd":
        for p in ("cms_tx_h_ad", "cms_tx_v_ad", "cms_rx_ad"):
            take(p)
    else:
        for p in ("cms_tx_h_bl", "cms_tx_v_bl", "cms_rx_bl"):
            take(p)
    take("irq")
    take("class")

    if kernel == "nt" and arm == "s1mem":
        take("m2m_rxc_ad")
        wr = [row.get(RES_COL[p]) for p in ("m2m_wr_posted",
                                            "m2m_wr_nonposted")
              if p not in fail]
        wr = [v for v in wr if isinstance(v, float)]
        if wr:
            total[0] += max(wr)
            seen[0] = True

    if arm == "s0mem":
        take("m3_rxc_adreq" if kernel == "rd" else "m3_rxc_blwb")
        take("m3_flq_ad_req" if kernel == "rd" else "m3_flq_bl_wb")
        take("upi_txl")
        take("upi_rxl_home")
        take("m3_cms_home_bl")
        take("m3_flq_ad_rsp_home")

    return total[0] if seen[0] else None


# ------------------------------------------------------------------ the join
def run_dir(root, kernel, arm, stamp, group, phase0=False):
    tag = "p0_" if phase0 else ""
    return os.path.join(root, "log", "host_bw_lat",
                        f"qchain_{kernel}_{arm}_{stamp}_{tag}{group}")


def burst_dir(root, arm, stamp, phase0=False):
    tag = "_p0" if phase0 else ""
    return os.path.join(root, "log", "host_bw_lat",
                        f"qchain_burst_nt_{arm}_{stamp}{tag}")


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


def points_of(man):
    """rung -> the ds section 4.1 point name, from the manifest's
    `chain_points` beside the ladder it was passed with."""
    pts = (man.get("chain_points") or "").split(",")
    rungs = (man.get("threads_ladder") or "").split(",")
    out = {}
    for r, p in zip(rungs, pts):
        try:
            out[int(r.strip())] = p.strip()
        except ValueError:
            continue
    return out


# ------------------------------------------------------------------ histogram
def load_hist(run, cell_tag, pass_name="co_run"):
    """One trimmed 1 ns histogram: bins 0..n-2 are nanoseconds and the LAST
    value is the >= 262 144 ns overflow count."""
    p = os.path.join(run, "raw_datadir", f"{cell_tag}.{pass_name}.hist.u32")
    if not os.path.exists(p):
        return None, 0
    a = array.array("I")
    try:
        with open(p, "rb") as fh:
            raw = fh.read()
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
    """(N, rep) -> the sample-record stem, from raw_datadir/index.txt.

    The stem carries the CELL ORDINAL, which result.csv does not, and counting
    rows to rebuild it desynchronises the moment one cell fails."""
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


# --------------------------------------------------------------- CHA X tile
def scale(r):
    """The two windows' pressure ratio. 0 at the parked rung, where the
    press_only window measured the ambient and nothing else."""
    po = f(r, "po_press_lines")
    pb = f(r, "pressure_completed_bytes")
    if not po or pb is None:
        return 0.0
    return (pb / LINE) / po


def _x_slot(r, slot):
    """CHA X's co_run slot.  Schema 10 writes it twice -- once as `x_s*_co`
    and once as `cms_tile_x_s*`, so a CMS run is not read through `ingress`
    semantics -- and either name is accepted here."""
    v = f(r, "cms_tile_x_s%d" % slot)
    return v if v is not None else f(r, "x_s%d_co" % slot)


def xdiff(r):
    """CHA X's occupancy and inserts, co_run minus a line-scaled press_only.

    The scaling puts the two windows on the same delivered-line footing, so a
    pressure that ran a few percent faster without the probe beside it does
    not leak into the difference."""
    co_o, co_i = _x_slot(r, 0), _x_slot(r, 1)
    po_o, po_i = f(r, "x_s0_po"), f(r, "x_s1_po")
    if None in (co_o, co_i, po_o, po_i):
        return None, None
    s = scale(r)
    d_o, d_i = co_o - po_o * s, co_i - po_i * s
    if d_i <= 0:
        return None, None
    return d_o, d_i


# Failure markers a cell's `notes` can carry (twin ds section 5.2).
_FAILED = ("_fail;", "cov=", "recovery_open", "overlap=", "no_level_witness",
           "park_timeout", "probe_stop_timeout", "no_percha",
           "pacing_error", "over_delivery", "g_press active=",
           "no_solo_cas_witness", "no_victim_witness")


def usable(r):
    """Is this cell's measurement good?  `valid == 1`, plus the one documented
    exception the twin reducer carries: a cell whose only complaint is the
    retired `probe_shallow cas_wr/line` solo-pass DRAM witness."""
    if r.get("valid") == "1":
        return True
    n = r.get("notes") or ""
    if "probe_shallow cas_wr" not in n:
        return False
    return not any(m in n for m in _FAILED)


def ops_of(r):
    """The lines the socket delivered in the co_run window, probe included.
    Every per-line ratio divides by it."""
    pb = f(r, "pressure_completed_bytes")
    pl = f(r, "probe_lines")
    return ((pb / LINE) if pb is not None else 0.0) + (pl or 0.0)


def _den(r, kind):
    if kind == "samples":
        return f(r, "hist_samples")
    if kind == "press":
        pb = f(r, "pressure_completed_bytes")
        return (pb / LINE) if pb else None
    return ops_of(r)


def _matches(pair, r, kernel):
    """Does this row carry this pair?  The ROW says so, not the directory."""
    col, val = pair[2], pair[3]
    if col == "__any__":
        return True
    got = r.get(col) or ""
    if val == "__class__":
        return got == CLASS_GROUP[kernel]
    return got in val


def collect(root, kernel, arm, stamp, phase0):
    """Everything one (kernel, arm) contributes, keyed by rung.

    acc[N]["pairs"][pair][run] = [one value per repetition]  -- kept per run so
    a pair the run list programmed twice can be reproduced rather than blended.
    """
    acc = {}
    meta = {}
    missing = []
    for g in CHA_GROUPS:
        d = run_dir(root, kernel, arm, stamp, g, phase0)
        rows = read_rows(d)
        if not rows:
            if g == "occ":
                missing.append(d)
            continue
        base = os.path.basename(d)
        man = read_manifest(d)
        meta.setdefault("points", {}).update(points_of(man))
        for key in ("probe_cha", "probe_cha_home", "family_m",
                    "cha_active_s1"):
            if man.get(key) is not None:
                meta.setdefault(key, man.get(key))
        for r in rows:
            if r.get("ladder_mode") != "threads":
                continue
            if (r.get("probe_op") or "") == "nt_burst":
                continue          # the burst run has its own table
            n = f(r, "press_threads_active")
            if n is None:
                continue
            n = int(n)
            e = acc.setdefault(n, {"pairs": {}, "scalar": {}})
            # ncells / nvalid count CELLS, not (cell x group) pairs: every
            # group re-measured the same rung.  `occ` is the canonical group.
            if g == "occ":
                e.setdefault("ncells", []).append(1)
            if not usable(r):
                continue
            if g == "occ":
                e.setdefault("nvalid", []).append(1)
                rep = int(f(r, "rep") or 0)
                stem = hist_index(d).get((n, rep))
                if stem:
                    e.setdefault("hist_files", []).append((d, stem))

            sc = e["scalar"]
            for key, col in (("ach_total_gib_s", "achieved_total_gib_s"),
                             ("ach_press_gib_s", "achieved_bw_gib_s"),
                             ("probe_gib_s", "probe_gib_s"),
                             ("p25", "lat_p25_ns"), ("p50", "lat_p50_ns"),
                             ("p75", "lat_p75_ns"), ("p95", "lat_p95_ns"),
                             ("mean", "lat_mean_ns")):
                v = f(r, col)
                if v is not None:
                    sc.setdefault(key, []).append(v)

            _scalars(r, g, sc, meta)

            for p in PAIRS:
                if not _matches(p, r, kernel):
                    continue
                occ, ins, hz = p[4](r)
                res = residency(occ, ins, hz)
                den = _den(r, p[7])
                if n == 0:
                    io = identity(ins, _ins_po(p[0], r), f(r, "hist_samples"))
                else:
                    io = div(ins, den)
                if res is None and io is None:
                    continue
                slot = e["pairs"].setdefault(p[0], {}).setdefault(
                    base, {"res": [], "ins": []})
                if res is not None:
                    slot["res"].append(res)
                if io is not None:
                    slot["ins"].append(io)
    return acc, meta, missing


def _ins_po(pair, r):
    """The press_only insert count a pair can be differenced against.

    ONLY the pressure cores have one in schema 10 (`press_po_c*`); the CHA X
    tile pairs subtract theirs inside xdiff().  Every other pair is a SOCKET
    SUM with no press_only twin column, so its parked identity is the raw
    count per sample -- correct at N = 0, where the probe is the only traffic,
    and that is the only rung G-ident judges."""
    if pair == "press":
        # The inserts slot moves with the set: slot 0 is ALL_REQUESTS under
        # `store`, slot 1 is OFFCORE_REQUESTS.DEMAND_DATA_RD under `offcore`.
        slot = 0 if (r.get("press_set") or "") == "store" else 1
        return f(r, "press_po_c%d" % slot)
    return 0.0


def _scalars(r, g, sc, meta):
    """The columns that are counts or cycle fractions rather than pairs."""
    ops = ops_of(r)
    ti = f(r, "tor_inserts")
    if g == "ingress":
        v = div(f(r, "cha_ev2"), ti)
        if v is not None:
            sc.setdefault("rej_per_ins", []).append(v)
    if g == "cms_crd":
        # A CYCLE counter becomes a fraction only against the cycles the same
        # boxes could have counted.  The set has no CLOCKTICKS slot (ds
        # section 7.3 asks for one and section 5.1 does not program one), so
        # the denominator is the PINNED uncore clock times the window times
        # the active CHA count from the manifest, and the two rings (AD, BL)
        # are averaged.
        cyc = add(f(r, "cha_ev2"), f(r, "cha_ev3"))
        nbox = meta.get("cha_active_s1")
        w = f(r, "window_s")
        if cyc is not None and nbox and w:
            sc.setdefault("cms_crd_stall_frac", []).append(
                cyc / (CMS_CRD_RINGS * float(nbox) * w * U * 1e9))
    if (r.get("m2m_set") or "") == "rxc_wpqcrd":
        # CHANNEL 0 ONLY, and it is a measurement that says so.  This host's
        # M2M boxes have one populated channel: TRACKER_*.CH1 and
        # WR_TRACKER_*.CH1 both read a flat 0, but WPQ_NO_REG_CRD.CHN1 does
        # NOT -- measured 2026-09-04, 18.3e9 in one second against CHN0's
        # 2.9e9, which is about half of every M2M box's clock and does not
        # move with load.  A counter for a channel that is not there is
        # free-running, so summing the two would peg the fraction near 0.5 in
        # every cell and the gate would read "starved" everywhere.
        #
        # The polarity of the surviving half is ALSO unsettled: perf's NAME
        # says NO_REG_CRD but its own DESCRIPTION says "M2M->iMC WPQ Cycles
        # w/Credits - Regular".  So this column is a RATE, not a verdict --
        # it may not be quoted as "starved" until an A/B settles which way it
        # points (recorded in the results doc's blind spots).
        cyc = f(r, "m2m_s2")
        w = f(r, "window_s")
        if cyc is not None and w:
            sc.setdefault("m2m_wpq_nocrd_frac", []).append(
                cyc / (M2M_BOXES * w * U * 1e9))
    for key, col in (("cas_rd_op", "imc_cas_rd"), ("cas_wr_op", "imc_cas_wr")):
        v = div(f(r, col), ops)
        if v is not None:
            sc.setdefault(key, []).append(v)
    # THE LEGACY m2m_* COLUMNS ARE THE `dir` SET'S SLOTS, and only that set's.
    # The probe gates them the same way, so on a current run this test is
    # redundant -- it is here for the run directories a PRE-FIX probe wrote,
    # where `m2m_dir_lookup` on a `tracker` run carries TRACKER_OCCUPANCY.CH0
    # and reduces to ~27 directory lookups per line instead of ~1.  Eight of
    # every ten P2 runs are not `dir`, so pooling them decides the median.
    # A schema-9 row has no m2m_set column at all and IS a dir row.
    if (r.get("m2m_set") or "dir") == "dir":
        for key, col in (("dir_lk_op", "m2m_dir_lookup"),
                         ("dir_up_op", "m2m_dir_update")):
            v = div(f(r, col), ops)
            if v is not None:
                sc.setdefault(key, []).append(v)
    # The core-side blocked-cycle fractions, both windows, `store` set only.
    clk = f(r, "vcore_clk")
    if (r.get("vcore_set") or "") == "store" and clk:
        for key, col in (("vc_fb_full_frac", "vcore_offc_ins"),
                         ("vc_bound_stores_frac", "vcore_l1d_pend")):
            v = div(f(r, col), clk)
            if v is not None:
                sc.setdefault(key, []).append(v)
    if (r.get("press_set") or "") == "store":
        pclk = f(r, "press_c2")
        for key, col in (("press_fb_full_frac", "press_c1"),
                         ("press_bound_stores_frac", "press_c3")):
            v = div(f(r, col), pclk)
            if v is not None:
                sc.setdefault(key, []).append(v)


# ------------------------------------------------------------------- burst
def collect_burst(root, arm, stamp, phase0):
    """(N, k) -> the burst run's medians over repetitions."""
    d = burst_dir(root, arm, stamp, phase0)
    rows = read_rows(d)
    acc = {}
    for r in rows:
        if (r.get("probe_op") or "") != "nt_burst":
            continue
        if not usable(r):
            continue
        n = f(r, "press_threads_active")
        k = f(r, "burst_k")
        if n is None or k is None or k < 0:
            continue
        e = acc.setdefault((int(n), int(k)), {})
        for key, col in (("burst_p25", "lat_p25_ns"),
                         ("burst_p50", "lat_p50_ns"),
                         ("burst_p75", "lat_p75_ns"),
                         ("burst_p95", "lat_p95_ns"),
                         ("burst_count", "burst_count")):
            v = f(r, col)
            if v is not None:
                e.setdefault(key, []).append(v)
        # G-burst's first condition: ALL_REQUESTS per burst must be k, or the
        # same line was written twice / the stores were merged.
        v = div(f(r, "vcore_offc_occ"), f(r, "burst_count"))
        if v is not None:
            e.setdefault("all_req_per_burst", []).append(v)
    return acc


def reduce_burst(root, arm, stamp, phase0):
    """qchain_burst.csv rows, plus (N -> fit) for the summary wc_* columns."""
    acc = collect_burst(root, arm, stamp, phase0)
    rows, fits = [], {}
    for n in sorted({n for n, _ in acc}):
        ks = sorted(k for nn, k in acc if nn == n)
        p50 = [med(acc[(n, k)].get("burst_p50", [])) for k in ks]
        fit = knee_fit(ks, p50)
        fits[n] = fit
        for k in ks:
            e = acc[(n, k)]
            ar = med(e.get("all_req_per_burst", []))
            row = {"arm": arm, "threads": n, "k": k,
                   "burst_count": med(e.get("burst_count", [])),
                   "all_req_per_burst": ar,
                   "gate_burst": ("" if ar is None else
                                  (1 if abs(ar - k) <= 0.10 * k else 0))}
            for key in ("burst_p25", "burst_p50", "burst_p75", "burst_p95"):
                row[key] = med(e.get(key, []))
            if fit:
                row["wc_k_knee"] = fit["knee"]
                row["wc_slope_below"] = fit["slope_below"]
                row["wc_slope_above"] = fit["slope_above"]
                row["fit_sse"] = fit["sse"]
                row["knee_open"] = fit["knee_open"]
                # A knee at either end of the k list did not bracket the
                # structure, so the LIFETIME it would imply is not reported --
                # only the flag that says to extend the list.
                row["wc_pull_ns"] = (None if fit["knee_open"]
                                     else fit["pull_ns"])
            rows.append(row)
    return rows, fits


# ------------------------------------------------------------------- output
def reduce_all(root, stamp, phase0, out_dir):
    summary, pairs, burst = [], [], []
    report = []
    fits = {}
    for arm in ARMS:
        b, fit = reduce_burst(root, arm, stamp, phase0)
        burst += b
        fits[arm] = fit
    for kernel in KERNELS:
        for arm in ARMS:
            acc, meta, missing = collect(root, kernel, arm, stamp, phase0)
            if missing:
                report.append(f"  (missing {kernel}/{arm}: {missing[0]})")
            if not acc:
                continue
            base = med(acc.get(0, {}).get("scalar", {}).get("p50", []))
            thr = base * STALL_MULT if base else None
            core = None
            rows = []
            for n in sorted(acc):
                row, prow = _one_rung(kernel, arm, n, acc[n], meta, thr)
                rows.append(row)
                pairs += prow
            # `Core` is measured ONCE, at the parked rung, and copied to every
            # rung (ds section 2's definition of the visible sum).  The twin
            # measured that the core's own pipeline does not move with N, and
            # nothing in this campaign can re-measure it under load: at a
            # loaded rung the X difference has no resolution (twin ds section
            # 5.2 G-cha 3).
            if rows and rows[0]["threads"] == 0:
                core = _core_ns(rows[0])
            for row in rows:
                row["core_ns"] = core
                row["sum_visible_ns"] = sum_visible(row, kernel, arm)
                p50 = row.get("p50")
                if isinstance(p50, float) and isinstance(
                        row["sum_visible_ns"], float):
                    row["gap_ns"] = p50 - row["sum_visible_ns"]
                if kernel == "nt":
                    fit = fits.get(arm, {}).get(row["threads"])
                    if fit and not fit["knee_open"]:
                        row["wc_pull_ns"] = fit["pull_ns"]
                        row["wc_k_knee"] = fit["knee"]
                        row["wc_slope_below"] = fit["slope_below"]
                        row["wc_slope_above"] = fit["slope_above"]
            summary += rows
    os.makedirs(out_dir, exist_ok=True)
    paths = []
    for name, cols, data in (("qchain_summary.csv", COLS, summary),
                             ("qchain_pairs.csv", PAIR_COLS, pairs),
                             ("qchain_burst.csv", BURST_COLS, burst)):
        p = os.path.join(out_dir, name)
        with open(p, "w", newline="") as fh:
            w = csv.DictWriter(fh, fieldnames=cols, extrasaction="ignore")
            w.writeheader()
            for r in data:
                w.writerow({k: fmt(r.get(k)) for k in cols})
        paths.append(p)
    return summary, pairs, burst, paths, report


def _core_ns(row):
    """p50 minus the two CHA waits, at the parked rung (twin ds section 7.3).

    A NEGATIVE Core IS NOT A NUMBER, IT IS A FAILED SUBTRACTION: the probe's
    p50 has its empty-fence frame subtracted and the residencies do not, so
    the two are only on the same baseline to within that frame.  Left empty
    rather than emitted as a plausible-looking negative segment."""
    p50, irq, cls = row.get("p50"), row.get("irq_res"), row.get("class_res")
    if not all(isinstance(v, float) for v in (p50, irq, cls)):
        return None
    v = p50 - irq - cls
    return v if v >= 0.0 else None


def _one_rung(kernel, arm, n, e, meta, thr):
    """One summary row and its long-format pair rows."""
    sc = e["scalar"]
    # EVERY frozen column exists on every row, even when nothing measured it:
    # a caller that reads row["m3_flq_bl_wb_res"] on a Path 2 row must get
    # None, not a KeyError, because "this arm has no such queue" is an answer.
    row = {c: None for c in COLS}
    row.update({"kernel": kernel, "arm": arm, "threads": n,
                "point": meta.get("points", {}).get(n, ""),
                "ncells": len(e.get("ncells", [])),
                "nvalid": len(e.get("nvalid", []))})
    for key in ("ach_total_gib_s", "ach_press_gib_s", "probe_gib_s",
                "p25", "p50", "p75", "p95", "mean", "rej_per_ins", "cas_rd_op",
                "cas_wr_op", "dir_lk_op", "dir_up_op", "cms_crd_stall_frac",
                "m2m_wpq_nocrd_frac", "vc_fb_full_frac",
                "vc_bound_stores_frac", "press_fb_full_frac",
                "press_bound_stores_frac"):
        row[key] = med(sc.get(key, []))
    if thr:
        fr = []
        for d, tag in e.get("hist_files", []):
            c, ov = load_hist(d, tag)
            v = hist_stall(c, ov, thr)
            if v is not None:
                fr.append(v)
        row["stall_frac"] = med(fr)

    tol = IDENT_TOL_PARKED if n == 0 else IDENT_TOL_LOADED
    failed, prows = [], []
    for name, per_run in sorted(e["pairs"].items()):
        p = PAIR_BY_NAME[name]
        # Each run's own median over repetitions first, then the median across
        # runs: the two runs are REPLICATES of one measurement (ds section 4.2)
        # and their disagreement is a result, not something to average away.
        rv = [med(v["res"]) for v in per_run.values() if v["res"]]
        iv = [med(v["ins"]) for v in per_run.values() if v["ins"]]
        res, io = med(rv), med(iv)
        spread = None
        if len(rv) > 1 and res:
            spread = (max(rv) - min(rv)) / abs(res)
        expect = IDENT.get((name, kernel))
        if name == "press" and n == 0:
            # THE PARKED RUNG HAS NO PRESSURE, so "one insert per delivered
            # line" is not a claim about anything.  Judging it would put
            # `press` in ident_fail on every parked row of the campaign for a
            # reason that is the rung's definition, not a fault.
            expect = None
        ok = ident_ok(io, expect, tol)
        if ok is False:
            failed.append(name)
        if res is not None:
            row[p[5]] = res
        if p[6] and io is not None:
            row[p[6]] = io
        prows.append({"kernel": kernel, "arm": arm, "threads": n,
                      "pair": name, "box": p[1], "res_ns": res, "ins_op": io,
                      "ident_expect": expect,
                      "ident_ok": ("" if ok is None else (1 if ok else 0)),
                      "spread": spread,
                      "source_run": ";".join(sorted(per_run))})
    row["ident_fail"] = ";".join(failed)
    # On Path 4 the M2M and iMC handles are opened on the HOME socket, so the
    # same numbers get a second name that says which side of the link they are
    # on.  The requester-side names keep the values a reader of one row needs;
    # the `_home` names are what a Path 4 caption must quote.
    if arm == "s0mem":
        for src, dst in (("m2m_tracker_res", "m2m_home_tracker_res"),
                         ("m2m_wr_posted_res", "m2m_home_wr_posted_res"),
                         ("m2m_wr_nonposted_res",
                          "m2m_home_wr_nonposted_res"),
                         ("wpq_res_ns", "wpq_home_res_ns")):
            if row.get(src) is not None:
                row[dst] = row[src]
    return row, prows


# -------------------------------------------------------------------- report
def print_table(rows):
    """The operator's view: one line per rung, the numbers that say whether
    the chain closed."""
    hdr = ("kern arm    N  point       total   probe     p50  visible"
           "     gap  chain valid")
    print(hdr)
    print("-" * len(hdr))
    for r in rows:
        def g(k, w=7, p=1):
            v = r.get(k)
            return (("%*.*f" % (w, p, v)) if isinstance(v, float)
                    else " " * (w - 1) + "-")
        sv, p50 = r.get("sum_visible_ns"), r.get("p50")
        chain = "-"
        if isinstance(sv, float) and isinstance(p50, float):
            chain = "ok" if sv <= G_CHAIN_SLACK * p50 else "OVER"
        print("%-4s %-6s %2d %-10s %s %s %s %s %s %6s %d/%d" % (
            r["kernel"], r["arm"], r["threads"], r.get("point") or "-",
            g("ach_total_gib_s"), g("probe_gib_s"), g("p50"),
            g("sum_visible_ns"), g("gap_ns"), chain,
            r["nvalid"], r["ncells"]))


def phase0_report(rows, pairs, burst):
    """ds section 4.4's six questions, answered from the two rungs."""
    print("\n=== phase 0 gates (ds section 4.4) ===")
    bad = [p for p in pairs if p["ident_ok"] == 0 and p["threads"] == 0]
    print("  1. G-ident at N = 0: %s" %
          ("PASS" if not bad else "FAIL " +
           ";".join(sorted({p["pair"] for p in bad}))))
    print("  2. G-mux: read `m2m_mux_frac` / `upi_mux_frac` in result.csv "
          "-- this reducer does not gate a handle it cannot see")
    print("  3. M3UPI / UPI are NOT opened on Path 2; the first Path 4 run "
          "checks them")
    for r in rows:
        if r["threads"] != 0:
            continue
        print("  4. %s/%s parked: p50=%s visible=%s gap=%s ns" % (
            r["kernel"], r["arm"], fmt(r.get("p50")) or "-",
            fmt(r.get("sum_visible_ns")) or "-", fmt(r.get("gap_ns")) or "-"))
    for b in burst:
        if b["threads"] == 0 and b.get("knee_open") is not None:
            print("  5. burst %s N=0: knee=%s open=%s all_req/burst=%s" % (
                b["arm"], fmt(b.get("wc_k_knee")) or "-",
                b.get("knee_open"), fmt(b.get("all_req_per_burst")) or "-"))
            break
    top = [r for r in rows if r["threads"] == 31]
    for r in top:
        print("  6. %s/%s N=31 achieved_total=%s GiB/s -- compare with the "
              "threads ladder's phase 0 top rung (3 %% band)" % (
                  r["kernel"], r["arm"], fmt(r.get("ach_total_gib_s")) or "-"))


def main(argv=None):
    p = argparse.ArgumentParser(description=__doc__.split("\n")[4])
    p.add_argument("--stamp", required=True)
    p.add_argument("--root", default=REPO)
    p.add_argument("--phase0", action="store_true")
    p.add_argument("--out", default="")
    a = p.parse_args(argv)

    root = os.path.abspath(a.root)
    out = a.out or os.path.join(root, "log", "host_bw_lat",
                                f"qchain_{a.stamp}_analysis")
    rows, pairs, burst, paths, report = reduce_all(root, a.stamp, a.phase0,
                                                   out)
    for line in report:
        print(line)
    if not rows:
        print("REFUSED: no threads-mode rows found -- nothing to reduce",
              file=sys.stderr)
        return 1
    print_table(rows)
    if a.phase0:
        phase0_report(rows, pairs, burst)
    print("\nwrote %s (%d rungs, %d pair rows, %d burst rows)" %
          (paths[0], len(rows), len(pairs), len(burst)))
    return 0


if __name__ == "__main__":
    sys.exit(main())
