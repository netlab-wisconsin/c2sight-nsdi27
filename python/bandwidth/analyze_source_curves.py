#!/usr/bin/env python3
"""analyze_source_curves - turn the source-located curve sweep into verdicts.

File:        python/bandwidth/analyze_source_curves.py
Author:      Peichen Guo <pguo36@wisc.edu>
Description:
    Reads the CSV produced by the SRC.* curve families in bw_sweep.py
    (doc/specs/done/2026-08-08-bw-source-located-curves-plan.md) and reports, per
    curve:

      plateau   the rate inside the band where the placement is still genuine,
                i.e. working set <= the named structure's capacity;
      knee      the largest working set that still holds >= 90 % of plateau,
                walking UP from the plateau point so a later recovery cannot
                be mistaken for the plateau continuing;
      tail      the rate above that capacity, and the signed step from plateau
                to tail - which may be POSITIVE.  A rising step is a result,
                not an error: if a snoop forward is slower than a DRAM read at
                these rates, overflowing the source raises throughput;
      witness   what the counters say actually served the data, independent of
                the row's name, at the three landmark sizes;
      clamp     for the allocating hints, whether the curve sits at the DCOH
                allocation clamp (~127 Mops/s) or below it.  Flat-at-the-clamp
                is itself the finding "this source is not the bottleneck";
                BELOW the clamp is the interesting case.

    THE RULE THIS FILE EXISTS TO ENFORCE.  A bandwidth number cannot say where
    its data came from - core L2, L3 and DRAM all look identical in GiB/s - so
    every point carries imc_cas_rd/op inline and every landmark carries the
    CHA location counters.  A curve whose witnesses contradict its row name is
    reported as a FAILED PLACEMENT and is never averaged into a plateau.

    Nothing here derives a bandwidth from a latency, and nothing collapses two
    curves on mechanism grounds; every verdict is measured-vs-measured
    (targeted-pressure replan §2-P5).

Usage:
    python3 python/bandwidth/analyze_source_curves.py --csv log/<run>/bw.csv \
        [--out log/<run>/source_curves.md]
"""
from __future__ import annotations

import argparse
import os
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from bw_sweep import parse_bw_csv, fmt_size          # noqa: E402

KiB, MiB = 1024, 1024 * 1024

# The DCOH allocation clamp, measured elsewhere in this project
# (bandwidth/rd_shared.md): one allocating transaction per ~7.9 ns.  Used only
# to LABEL a curve, never to replace a measurement.
CLAMP_MOPS = 127.0
CLAMP_TOL_PCT = 8.0

# How far apart two rates must be before the step across a knee is called real.
# Chosen from this rig's own repeat spread on identical cells, not from a
# significance ritual, and printed with every verdict so a reader can re-judge.
STEP_PCT = 10.0

# Per-row structural claims.  `capacity` is the size at which the placement can
# no longer be genuine, and it is a CLAIM about a named structure - testing it
# is the point of the run, so it is never used to filter data, only to say
# which band a plateau was taken from and where a knee was expected.
#
# `cas_valid` is the one field a reader must not skip. The CXL device is a
# socket-1 caching agent, so a dram:0-homed row is a REMOTE request at its home,
# and this platform issues a SPECULATIVE home DRAM read for remote requests
# (PREFCAM_INSERTS ~ IMC_READS 1:1). The CAS then fires whether or
# not the data actually came from DRAM, and imc_cas_rd/op stops being a location
# witness for that row. This run measured it directly: `s0_llc` @ 1 MiB read
# llc_clean 0.949/op AND cas 0.731/op — 1.68 services for one op, which only
# makes sense if the DRAM read was redundant. The socket-1 rows show no such
# excess (`s1_llc` @ 1 MiB: llc_clean 1.011 + cas 0.017 = 1.03).
#
# So: on s0_* rows the CHA LLC_LOOKUP counters are the witness and CAS is not.
ROW_META = {
    "s1_l2":   dict(struct="LS core private L2, M", capacity=2 * MiB,
                    witness="core", home=1, cas_valid=True),
    "s0_l2":   dict(struct="RS core private L2, M", capacity=2 * MiB,
                    witness="core", home=0, cas_valid=False),
    "s1_llc":  dict(struct="LS L3, clean (CLDEMOTE)", capacity=60 * MiB,
                    witness="llc", home=1, cas_valid=True),
    "s0_llc":  dict(struct="RS L3, clean (CLDEMOTE)", capacity=60 * MiB,
                    witness="llc", home=0, cas_valid=False),
    "s1_dram": dict(struct="LS DRAM, cold", capacity=None,
                    witness="dram", home=1, cas_valid=True),
    "s0_dram": dict(struct="RS DRAM, cold", capacity=None,
                    witness="dram", home=0, cas_valid=False),
    "hmc":     dict(struct="DCOH host-memory cache, 256 KiB 4-way",
                    capacity=256 * KiB, witness="onchip", home=1, cas_valid=True),
    "hdm":     dict(struct="HDM$ 64 KiB direct-mapped, then media",
                    capacity=64 * KiB, witness="nohostdram", home=None,
                    cas_valid=True),
}

ROW_ORDER = ["s1_l2", "s1_llc", "s1_dram", "s0_l2", "s0_llc", "s0_dram",
             "hmc", "hdm"]
HINTS = ["nc", "shared", "owned"]

# Sapphire Rapids private L2, per core.  The core-M rows are held by k cores on
# contiguous slices (bw_sweep SRC_CURVE_HOLDERS), so their capacity is k x this
# and NOT the single-core 2 MiB in ROW_META.  Runs from before 2026-08-10 carry
# no `holders` note and fall back to k = 1, so an old CSV still reads correctly.
L2_PER_CORE = 2 * MiB

# row -> capacity observed in this CSV; filled by load().
ROW_CAP_OBSERVED = {}


def row_capacity(row):
    """Capacity of the structure @row places into, for THIS run's holder count."""
    if row in ROW_CAP_OBSERVED:
        return ROW_CAP_OBSERVED[row]
    return ROW_META.get(row, {}).get("capacity")


# ---------------------------------------------------------------------------
# loading
# ---------------------------------------------------------------------------

def _f(kv, key):
    try:
        return float(kv[key])
    except (KeyError, TypeError, ValueError):
        return None


class Pt:
    """One measured cell of a source curve."""

    def __init__(self, r):
        kv = r.get("notes_kv", {})
        self.case = r.get("case", "")
        self.hint = r.get("hint", "")
        self.ws = int(r.get("working_set_bytes") or 0)
        self.mops = r.get("complete_mops")
        self.gibs = r.get("equiv_gibs")
        self.err = kv.get("err")
        self.row = kv.get("row", "?")
        self.source = kv.get("source", "?")
        self.measures = kv.get("measures", "?")
        self.holders = int(_f(kv, "holders") or 1)
        # What the holder actually placed, after the capacity cap.  < 1.0 means
        # this cell is a KNOWN mixture: that fraction of the window in the named
        # structure, the rest CLFLUSHed to I.
        self.placed_frac = _f(kv, "src_placed_frac")
        self.src_cap = kv.get("src_cap")
        self.cas_rd = _f(kv, "imc_cas_rd_per_op")
        self.imc_net = kv.get("imc_net")
        self.target_hdm = kv.get("target_hdm")
        self.hugetlb = kv.get("hugetlb")
        self.chunks = kv.get("chunks")
        # CHA witnesses; present only on the companion cells.
        self.sf_e = _f(kv, "pm_LLC_LOOKUP.SF_E_per_op")
        self.sf_s = _f(kv, "pm_LLC_LOOKUP.SF_S_per_op")
        self.sf_any = _f(kv, "pm_LLC_LOOKUP.SF_ANY_per_op")
        self.llc_m = _f(kv, "pm_LLC_LOOKUP.LLC_M_per_op")
        self.llc_s = _f(kv, "pm_LLC_LOOKUP.LLC_S_per_op")
        self.llc_e = _f(kv, "pm_LLC_LOOKUP.LLC_E_per_op")
        self.snp_lnd = _f(kv, "pm_SNOOP_RESP.LND_per_op")
        self.group = kv.get("pmon_group")

        base = self.case.split("#")[0]
        self.kind = ("witness" if "#" in self.case
                     else "repeat" if ".r@" in base
                     else "curve")
        self.curve = base.split(".r@")[0]

    @property
    def ok(self):
        return self.err in (None, "0") and self.mops is not None and self.mops > 0

    @property
    def sf(self):
        """Total SF hits per op, from whichever group happened to run."""
        if self.sf_any is not None:
            return self.sf_any
        if self.sf_e is None and self.sf_s is None:
            return None
        return (self.sf_e or 0.0) + (self.sf_s or 0.0)

    @property
    def llc_clean(self):
        if self.llc_s is None and self.llc_e is None:
            return None
        return (self.llc_s or 0.0) + (self.llc_e or 0.0)


class Curve:
    def __init__(self, name, row, hint):
        self.name, self.row, self.hint = name, row, hint
        self.pts, self.witness, self.repeat = [], [], []

    @property
    def meta(self):
        return ROW_META.get(self.row, {})

    def sorted_pts(self):
        return sorted(self.pts, key=lambda p: p.ws)


def load(csv_path):
    curves = {}
    other = []
    for raw in parse_bw_csv(csv_path):
        if not str(raw.get("case", "")).startswith("SRC."):
            other.append(raw)
            continue
        p = Pt(raw)
        stem = p.curve
        parts = stem.split(".")
        if len(parts) < 3:
            continue
        row, op = parts[1], parts[2]
        hint = op.replace("RD_", "").lower()
        c = curves.setdefault(stem, Curve(stem, row, hint))
        {"curve": c.pts, "witness": c.witness, "repeat": c.repeat}[p.kind].append(p)
        # Only the per-core structures scale with the holder count; the L3 rows
        # place into ONE shared cache however many cores do the placing.
        if row.endswith("_l2") and p.holders > 1:
            ROW_CAP_OBSERVED[row] = p.holders * L2_PER_CORE
    return curves, other


# ---------------------------------------------------------------------------
# per-curve statistics
# ---------------------------------------------------------------------------

def median(vals):
    v = sorted(x for x in vals if x is not None)
    if not v:
        return None
    n = len(v)
    return v[n // 2] if n % 2 else 0.5 * (v[n // 2 - 1] + v[n // 2])


def analyse(c):
    """plateau / knee / tail for one curve.  Returns a dict of plain values."""
    cap = row_capacity(c.row)
    pts = [p for p in c.sorted_pts() if p.ok]
    out = dict(n=len(pts), capacity=cap,
               plateau=None, plateau_ws=None, knee=None, tail=None,
               step_pct=None, clamp=None, note="")

    if not pts:
        out["note"] = "no valid points"
        return out

    band = [p for p in pts if cap is None or p.ws <= cap]
    if not band:
        # The ladder never sampled at or below the declared capacity, so this
        # row cannot show its own plateau on this ladder. Say so rather than
        # quietly promoting a post-knee point to "plateau".
        out["note"] = ("no point at or below the declared capacity "
                       "(%s) - plateau not measurable on this ladder"
                       % fmt_size(cap))
        band = pts

    top = max(band, key=lambda p: p.mops)
    out["plateau"], out["plateau_ws"] = top.mops, top.ws

    # Knee: walk UP from the plateau point while the rate holds >= 90 % of it.
    # Walking (rather than taking the global max ws that satisfies the test)
    # is what stops a curve that dips and recovers from reporting a knee past
    # the dip it actually has.
    knee = top.ws
    for p in pts:
        if p.ws <= top.ws:
            continue
        if p.mops >= 0.9 * top.mops:
            knee = p.ws
        else:
            break
    out["knee"] = knee

    above = [p for p in pts if cap is not None and p.ws > cap]
    if above:
        out["tail"] = median([p.mops for p in above])
        out["step_pct"] = 100.0 * (out["tail"] - out["plateau"]) / out["plateau"]

    if c.hint in ("shared", "owned"):
        # The informative band for an allocating hint starts above the DCOH
        # capacity: at or below 256 KiB every curve is a DCOH hit regardless of
        # the named source, so they all replicate the hmc row.
        inf = [p for p in pts if p.ws > 256 * KiB and (cap is None or p.ws <= cap)]
        m = median([p.mops for p in inf]) if inf else None
        if m is not None:
            d = 100.0 * (m - CLAMP_MOPS) / CLAMP_MOPS
            out["clamp"] = (m, d,
                            "at-clamp" if abs(d) <= CLAMP_TOL_PCT
                            else "BELOW clamp" if d < 0 else "above clamp")
    return out


# ---------------------------------------------------------------------------
# witnesses
# ---------------------------------------------------------------------------

def witness_label(p):
    """What the counters say served the data, independent of the row name."""
    cas_ok = ROW_META.get(p.row, {}).get("cas_valid", True)
    if p.cas_rd is None:
        bits = ["no-CAS"]
    elif not cas_ok:
        # Remote home: the DRAM read is speculative, so its presence proves
        # nothing about where the data came from. Say that, do not guess.
        bits = ["CAS-speculative(%.2f)" % p.cas_rd]
    else:
        bits = ["DRAM" if p.cas_rd >= 0.5 else
                "on-chip" if p.cas_rd <= 0.05 else "mixed"]
    sf, llc = p.sf, p.llc_clean
    if sf is not None and sf >= 0.5:
        # NOT necessarily a host core: the socket-1 snoop filter tracks the CXL
        # DEVICE as a local caching agent too. Only an `nc`
        # row can say "core", because RdCurr never allocates in the DCOH.
        bits.append("core" if p.hint == "nc" else "SFagent")
    if p.llc_m is not None and p.llc_m >= 0.5:
        bits.append("LLC-M")
    if llc is not None and llc >= 0.5:
        bits.append("LLC-clean")
    if p.snp_lnd is not None and p.snp_lnd >= 0.5:
        bits.append("fwd")
    return "+".join(bits)


def contradiction(row, p):
    """Does this point's witness disagree with the row's NAME?

    Three deliberate restraints, each of which stops a false alarm this run
    actually produced:

      1. A missing counter is never a contradiction. "Not measured" is not
         "measured zero".
      2. Above the row's declared capacity the placement is EXPECTED to fail —
         that is the knee the curve exists to find — so the on-chip tests only
         apply inside the genuine band. A cold-DRAM reading at 2 MiB on a
         256 KiB cache is the result, not a defect.
      3. On a remote-homed row imc_cas_rd is not a location witness at all
         (see ROW_META): the home fires a speculative DRAM read for a remote
         requester whether or not the data comes from DRAM. Those rows are
         judged on the CHA counters only.
    """
    meta = ROW_META.get(row, {})
    want = meta.get("witness")
    if not want:
        return None
    cap = row_capacity(row)
    cas_ok = meta.get("cas_valid", True)
    inside = (cap is None) or (p.ws <= cap)
    sf, llc = p.sf, p.llc_clean

    if want == "dram":
        # Only `nc` can hold a cold-DRAM row to that name. RdCurr never
        # allocates anywhere, so cold stays cold for the whole stream (measured:
        # 1.00 CAS/op at every size, 4 KiB..64 MiB, both sockets). An ALLOCATING
        # stream populates the DCOH below 256 KiB and — for `owned` — leaves its
        # evicted lines in the host LLC, so a low CAS there is a documented
        # property of the hint (bandwidth/rd_own.md), not a broken placement.
        if (p.hint == "nc" and cas_ok and p.cas_rd is not None
                and p.cas_rd < 0.5):
            return ("named a cold-DRAM source but only %.3f CAS/op reached DRAM"
                    % p.cas_rd)
        return None

    if want == "nohostdram":
        # An HDM buffer is behind the device, not behind a host memory
        # controller, so the host iMC counter should read ~0 by construction and
        # a real reading means the buffer was not where the row claims.
        # Only judge an AMBIENT-SUBTRACTED figure: on a short window bw_run
        # reports RAW CAS (imc_net=0), where a small positive value is just the
        # machine's background traffic divided by this cell's op count.
        if (p.imc_net == "1" and p.cas_rd is not None and p.cas_rd > 0.05):
            return ("an HDM row cannot produce host-DRAM CAS, yet %.3f CAS/op "
                    "were counted - the buffer was not where the row claims"
                    % p.cas_rd)
        return None

    if not inside:
        return None                 # past capacity: falling off is the finding

    if cas_ok and p.cas_rd is not None and p.cas_rd > 0.5:
        tail = ("the placement did not hold" if p.hint == "nc" else
                "the ALLOCATING stream consumed the placement — read the "
                "measures=initial repeat cell for this source, not this row")
        return ("named an on-chip source (%s) inside its own capacity, but "
                "%.3f CAS/op reached DRAM - %s" % (want, p.cas_rd, tail))
    if want == "core" and p.hint == "nc" and sf is not None and sf < 0.3:
        extra = ""
        if p.llc_m is not None and p.llc_m >= 0.5:
            extra = (" - the line is in the L3 in M (llc_m %.3f/op) instead, so "
                     "this is an LLC-M source, not a core forward" % p.llc_m)
        return ("named a core-resident source but socket SF hits are %.3f/op%s"
                % (sf, extra))
    if want == "llc":
        # The SF-says-core test is `nc`-only for the same reason the witness
        # label is: the socket-1 snoop filter tracks the CXL DEVICE as a local
        # caching agent, so on an allocating row an SF hit may be the device's
        # own entry. Reading that as "a host core still holds it" would flag
        # every healthy allocating row.
        if (p.hint == "nc" and llc is not None and llc < 0.3
                and sf is not None and sf > 0.5):
            return ("named a clean-LLC source but the line was still core-"
                    "resident (sf %.3f/op, llc_clean %.3f/op) - CLDEMOTE did "
                    "not take" % (sf, llc))
        if (llc is not None and llc < 0.3
                and (not cas_ok or (p.cas_rd is not None and p.cas_rd <= 0.05))):
            return ("named a clean-LLC source but no clean-L3 lookup fired "
                    "(llc_clean %.3f/op) - the placement decayed or never took"
                    % llc)
    return None


# Below this working set a cold cell's CAS witness is under-powered: the
# per-pass bracket costs a fixed few hundred ambient-window counts per rep
# (measured ~4-6k over 12 reps), so at < 49k ops (256 KiB x 12) the per-op
# reading is bracket-floor noise, not a placement verdict.  Points below the
# floor are never judged — shown as `~` in the grid, shaded in the figure.
COLD_CAS_WS_FLOOR = 256 * KiB

# How far a capped cell's measured CAS/op may sit from the 1 - placed_frac the
# cap predicts before the mixture is called wrong.  Wide on purpose: the placed
# prefix still decays under ambient pressure while the stream runs (a clean L3
# line has no owner defending it), so the prediction is a ceiling on the source
# side, and only a LARGE excess means the prefix was never placed at all.
COLD_CAS_MIX_TOL = 0.20


def cold_flag(row, p):
    """CAS-only witness check for an initial-state (cold) cell.

    Cold cells carry no CHA companion (bw_run refuses repeat+pmon), so the
    inline CAS bracket is the only witness. It differs from contradiction() in
    two ways, both because every measured pass is a first pass:

      * an ALLOCATING hint gets no exemption on a cold-DRAM row — the setup
        re-flushes before every pass, so a low CAS is a broken placement, not
        the documented steady-state LLC-absorption of `owned`;
      * on-chip rows are held to their name at every size inside their
        capacity, whatever the hint — a cold pass cannot have consumed itself.

    Above the declared capacity the placement is EXPECTED to fail; that
    fall-off is the knee the cold family exists to show, never a flag.
    Below COLD_CAS_WS_FLOOR the witness is bracket-floor noise: no verdict.
    """
    meta = ROW_META.get(row, {})
    if not meta.get("cas_valid", True) or p.cas_rd is None:
        return None                 # remote home / not measured: no verdict
    if p.ws < COLD_CAS_WS_FLOOR:
        return None                 # under-powered witness: no verdict
    want = meta.get("witness")
    cap = row_capacity(row)
    inside = (cap is None) or (p.ws <= cap)
    if want == "dram":
        if p.cas_rd < 0.5:
            return ("named cold-DRAM but only %.3f CAS/op reached DRAM on a "
                    "one-pass cold read" % p.cas_rd)
        return None
    if want in ("core", "llc", "onchip"):
        if inside and p.cas_rd > 0.5:
            return ("named an on-chip source (%s) inside its capacity, but "
                    "%.3f CAS/op reached DRAM on a one-pass cold read - the "
                    "placement did not hold" % (want, p.cas_rd))
        # Above capacity with the placement CAPPED, the corner is a declared
        # mixture rather than a failure, and that turns the witness into an
        # arithmetic check: the fraction of the window the holder refused to
        # place was CLFLUSHed to I, so exactly that fraction must reach DRAM.
        # This is the whole reason capping beats letting the head be evicted -
        # an uncapped overflow has no predicted CAS value to test against.
        if (not inside and p.placed_frac is not None
                and 0.0 < p.placed_frac < 1.0):
            want_cas = 1.0 - p.placed_frac
            if abs(p.cas_rd - want_cas) > COLD_CAS_MIX_TOL:
                return ("capped placement holds %.1f %% of the window, so %.3f "
                        "CAS/op should have reached DRAM, but %.3f did - the "
                        "placed prefix is not being served from %s"
                        % (100.0 * p.placed_frac, want_cas, p.cas_rd, want))
    return None


# ---------------------------------------------------------------------------
# report
# ---------------------------------------------------------------------------

def fmt_mops(v):
    return "   -   " if v is None else "%7.1f" % v


def fmt_pct(v):
    return "  -  " if v is None else "%+5.1f" % v


# Rows whose own capacity edge sits deep in the small-window region, where the
# per-task ramp depresses every absolute rate, so the plateau/knee machinery
# cannot resolve the edge and the only usable instrument is a ratio against a
# matched control.
#
# The control is the same device, the same generator, the same ladder, the same
# hint and the same task-count-per-op, differing ONLY in where the data lives.
# So the small-window ramp and drain artifacts divide out, and the ratio is
# readable an order of magnitude further down the ladder than an absolute rate.
RATIO_ROWS = {"hdm": "s1_dram"}

# A ratio this close to the control means the source is still serving at the
# control's rate, i.e. the placement is still entirely inside its structure.
RATIO_HIT = 0.95


def ratio_report(curves, out):
    if not any(curves.get("SRC.%s.RD_%s" % (r, h.upper()))
               for r in RATIO_ROWS for h in HINTS):
        return
    out.append("\n## Ratio against a matched control\n")
    out.append("For a source whose capacity edge lies deep in the small-window "
               "region, an absolute rate cannot show the knee: the per-task "
               "ramp artifact moves faster than the effect. "
               "The ratio to a matched control — same device, same generator, "
               "same ladder, same hint, differing only in where the line lives — "
               "divides that artifact out.\n")
    for row, ctrl_row in sorted(RATIO_ROWS.items()):
        cap = row_capacity(row)
        out.append("\n**`%s` vs `%s`** (declared capacity %s)\n"
                   % (row, ctrl_row, fmt_size(cap) if cap else "—"))
        out.append("| hint | ws | %s Mops/s | %s Mops/s | ratio |"
                   % (row, ctrl_row))
        out.append("|---|---|---|---|---|")
        for h in HINTS:
            c = curves.get("SRC.%s.RD_%s" % (row, h.upper()))
            k = curves.get("SRC.%s.RD_%s" % (ctrl_row, h.upper()))
            if not c or not k:
                continue
            ctrl = {p.ws: p for p in k.pts if p.ok}
            pairs = []
            for p in c.sorted_pts():
                q = ctrl.get(p.ws)
                if not (p.ok and q and q.mops):
                    continue
                pairs.append((p.ws, p.mops, q.mops, p.mops / q.mops))
                out.append("| %s | %s | %7.1f | %7.1f | %.3f |"
                           % (h, fmt_size(p.ws), p.mops, q.mops, pairs[-1][3]))
            if not pairs:
                continue
            # Walk UP from the smallest size and stop at the FIRST drop below
            # the threshold. Taking the largest qualifying size instead would
            # walk straight past the edge: above 256 KiB the CONTROL falls off
            # its own 256 KiB DCOH cliff, so the ratio climbs back through 1.0
            # to ~2.1 and a global scan would report the edge at 64 MiB.
            if pairs[0][3] < RATIO_HIT:
                # The ratio never starts at the control's rate, so this ruler
                # has no cache-hit regime on this source to leave. That is a
                # result, not a missing measurement.
                out.append("| | **edge** | | | _no hit regime on this ruler: the "
                           "ratio is already %.3f at the smallest size, so this "
                           "hint never serves from the cache_ |" % pairs[0][3])
                continue
            edge = pairs[0][0]
            for ws, _m, _q, r in pairs:
                if r >= RATIO_HIT:
                    edge = ws
                else:
                    break
            verdict = ("**matches** the declared capacity" if cap and edge == cap
                       else "does not match the declared %s" % fmt_size(cap)
                       if cap else "no capacity declared")
            out.append("| | **edge** | | | **last size still at >= %.2f of "
                       "control: %s — %s** |" % (RATIO_HIT, fmt_size(edge),
                                                 verdict))


def _cold_view(c):
    """A shallow Curve whose headline pts are the repeat (initial-state) cells,
    so analyse() and the grid machinery run unchanged on the cold family."""
    v = Curve(c.name, c.row, c.hint)
    v.pts = list(c.repeat)
    return v


def cold_report(curves, out):
    """The cold family: dense --repeat-with-setup ladders (bw_sweep
    --cold-curves).  Returns its flagged points in the same (name, ws, msg)
    shape the landmark-witness problems use."""
    cold = {n: _cold_view(c) for n, c in curves.items() if len(c.repeat) >= 4}
    if not cold:
        return []
    out.append("\n## Cold curves — the initial state at every size\n")
    out.append("Every point here is `--repeat-with-setup`: re-establish the "
               "source, stream ONE pass, repeat (after a discarded warm-up "
               "loop, `repeat_warmup_ms` in the notes). The placement is "
               "genuine at every size, whatever the hint — no measured pass is "
               "ever served from a previous pass's DCOH allocation. Where the "
               "working set outgrows the named structure the placement fails "
               "naturally; that fall-off IS the knee this family exists to "
               "show. Witness: the inline CAS bracket only (a cold cell cannot "
               "carry CHA counters — bw_run refuses repeat+pmon), so on "
               "remote-homed rows (`s0_*`) the location rests on construction "
               "alone.\n")

    out.append("\n### Cold plateau and knee per curve\n")
    out.append("| curve | source structure | declared cap | plateau Mops/s @ ws | "
               "knee | tail Mops/s | step % |")
    out.append("|---|---|---|---|---|---|---|")
    for row in ROW_ORDER:
        for hint in HINTS:
            v = cold.get("SRC.%s.RD_%s" % (row, hint.upper()))
            if not v:
                continue
            a = analyse(v)
            out.append("| `%s` [cold] | %s | %s | %s @ %s | %s | %s | %s |" % (
                v.name, v.meta.get("struct", "?"),
                fmt_size(a["capacity"]) if a["capacity"] else "—",
                fmt_mops(a["plateau"]),
                fmt_size(a["plateau_ws"]) if a["plateau_ws"] else "—",
                fmt_size(a["knee"]) if a["knee"] else "—",
                fmt_mops(a["tail"]), fmt_pct(a["step_pct"])))
            if a["note"]:
                out.append("| | | | | | | _%s_ |" % a["note"])

    out.append("\n### Where the data was actually served from (cold CAS witness)\n")
    out.append("`flip` is the first ladder size at which the one-pass CAS "
               "witness crosses 0.5/op, i.e. where the named placement stops "
               "holding the working set and the reads reach DRAM. On a "
               "cas-valid row this is the RESIDENCY edge of the named "
               "structure, measured on the device's own reads.\n")
    out.append("| curve | declared cap | witness flip (cas/op crosses 0.5) | "
               "cas/op before | cas/op after |")
    out.append("|---|---|---|---|---|")
    for row in ROW_ORDER:
        meta = ROW_META.get(row, {})
        if not meta.get("cas_valid", True):
            continue
        for hint in HINTS:
            v = cold.get("SRC.%s.RD_%s" % (row, hint.upper()))
            if not v:
                continue
            pts = [p for p in v.sorted_pts()
                   if p.ok and p.cas_rd is not None
                   and p.ws >= COLD_CAS_WS_FLOOR]
            if not pts:
                continue
            cap = row_capacity(row)
            flip = next((p for p in pts if p.cas_rd >= 0.5), None)
            before = [p for p in pts if flip is None or p.ws < flip.ws]
            if meta.get("witness") == "dram":
                verdict = ("all-DRAM at every size (anchor)"
                           if all(p.cas_rd >= 0.5 for p in pts)
                           else "**broken anchor: a size served on-chip**")
                out.append("| `%s` [cold] | — | %s | | |" % (v.name, verdict))
                continue
            out.append("| `%s` [cold] | %s | %s | %s | %s |" % (
                v.name, fmt_size(cap) if cap else "—",
                fmt_size(flip.ws) if flip else "never (to %s)"
                % fmt_size(pts[-1].ws),
                _n(before[-1].cas_rd) if before else "  -  ",
                _n(flip.cas_rd) if flip else "  -  "))

    out.append("\n### Cold CAS grid\n")
    out.append("`.` witness agrees with the row name, `X` contradicts it "
               "(cold_flag), `~` unjudged (below the %s witness floor, or "
               "0.05 < cas/op < 0.5 on an on-chip row inside its capacity), "
               "`s` remote-homed row where CAS is not a location witness.\n"
               % fmt_size(COLD_CAS_WS_FLOOR))
    ws_all = sorted({p.ws for v in cold.values() for p in v.pts})
    out.append("| curve | " + " | ".join(fmt_size(w) for w in ws_all) + " |")
    out.append("|---" * (len(ws_all) + 1) + "|")
    problems = []
    for row in ROW_ORDER:
        cas_ok = ROW_META.get(row, {}).get("cas_valid", True)
        for hint in HINTS:
            v = cold.get("SRC.%s.RD_%s" % (row, hint.upper()))
            if not v:
                continue
            by_ws = {p.ws: p for p in v.pts}
            cells = []
            for w in ws_all:
                p = by_ws.get(w)
                if p is None:
                    cells.append(" ")
                elif not cas_ok:
                    cells.append("s")
                elif p.ws < COLD_CAS_WS_FLOOR:
                    cells.append("~")     # under-powered witness, unjudged
                else:
                    bad = cold_flag(row, p)
                    if bad:
                        cells.append("X")
                        problems.append(("%s [cold]" % v.name, p.ws, bad))
                    elif (p.cas_rd is not None and 0.05 < p.cas_rd < 0.5
                          and ROW_META.get(row, {}).get("witness") != "dram"):
                        cells.append("~")
                    else:
                        cells.append(".")
            out.append("| `%s` | %s |" % (v.name, " | ".join(cells)))
    return problems


def report(curves, out):
    out.append("# Source-located bandwidth curves\n")
    out.append("Generated by `python/bandwidth/analyze_source_curves.py` from the "
               "`SRC.*` families of `bw_sweep.py`\n"
               "(plan: `doc/specs/done/2026-08-08-bw-source-located-curves-plan.md`).\n")
    out.append("`mops` is the HARDWARE frame — engine busy time — which is the honest "
               "device service rate.\n")

    # ---- plateau / knee table
    out.append("\n## Plateau and knee per curve\n")
    out.append("| curve | source structure | declared cap | plateau Mops/s @ ws | "
               "knee | tail Mops/s | step % | clamp verdict |")
    out.append("|---|---|---|---|---|---|---|---|")
    for row in ROW_ORDER:
        for hint in HINTS:
            name = "SRC.%s.RD_%s" % (row, hint.upper())
            c = curves.get(name)
            if not c or not c.pts:
                continue
            a = analyse(c)
            cap = a["capacity"]
            clamp = a["clamp"]
            out.append("| `%s` | %s | %s | %s @ %s | %s | %s | %s | %s |" % (
                name, c.meta.get("struct", "?"),
                fmt_size(cap) if cap else "—",
                fmt_mops(a["plateau"]),
                fmt_size(a["plateau_ws"]) if a["plateau_ws"] else "—",
                fmt_size(a["knee"]) if a["knee"] else "—",
                fmt_mops(a["tail"]), fmt_pct(a["step_pct"]),
                "%s (%.0f Mops/s, %+.1f %%)" % (clamp[2], clamp[0], clamp[1])
                if clamp else "—"))
            if a["note"]:
                out.append("| | | | | | | | _%s_ |" % a["note"])

    out.append("\n**Reading the step column.** It is the median rate above the "
               "declared capacity minus the plateau, as a percentage. A step "
               "beyond ±%.0f %% is treated as real. A POSITIVE step is an expected "
               "outcome, not an error: when a source path is slower than the DRAM "
               "path it falls back to, overflowing that source raises throughput.\n"
               % STEP_PCT)

    # ---- knee vs predicted capacity
    out.append("\n## Knee against the structure it is supposed to be\n")
    out.append("| curve | declared capacity | measured knee | verdict |")
    out.append("|---|---|---|---|")
    for row in ROW_ORDER:
        cap = row_capacity(row)
        for hint in HINTS:
            c = curves.get("SRC.%s.RD_%s" % (row, hint.upper()))
            if not c or not c.pts:
                continue
            a = analyse(c)
            knee, verdict = a["knee"], "—"
            if cap and knee:
                if knee >= cap and (a["step_pct"] is None
                                    or abs(a["step_pct"]) < STEP_PCT):
                    verdict = ("NO STEP at the declared capacity — this ruler "
                               "cannot see this structure")
                elif knee >= cap / 2 and knee <= cap * 2:
                    verdict = "matches the declared capacity (within 2x)"
                else:
                    verdict = "**does not match** — open issue"
            elif not cap:
                verdict = "anchor row, no capacity expected"
            out.append("| `%s` | %s | %s | %s |" % (
                c.name, fmt_size(cap) if cap else "—",
                fmt_size(knee) if knee else "—", verdict))

    # ---- witnesses
    out.append("\n## Location witnesses at the landmark sizes\n")
    out.append("A curve is only publishable if its witnesses agree with its name. "
               "`cas/op` ~ 1.0 means every op reached DRAM and ~0.0 means it never "
               "left the chip; the CHA columns say WHICH on-chip structure held it.\n")
    out.append("| curve | ws | group | cas/op | sf/op | llc_m/op | llc_clean/op | "
               "snp_lnd/op | witness says | rate |")
    out.append("|---|---|---|---|---|---|---|---|---|---|")
    problems = []
    for row in ROW_ORDER:
        for hint in HINTS:
            c = curves.get("SRC.%s.RD_%s" % (row, hint.upper()))
            if not c:
                continue
            for p in sorted(c.witness, key=lambda x: (x.ws, x.group or "")):
                bad = contradiction(row, p)
                out.append("| `%s` | %s | %s | %s | %s | %s | %s | %s | %s | %s |" % (
                    c.name, fmt_size(p.ws), p.group or "?",
                    _n(p.cas_rd), _n(p.sf), _n(p.llc_m), _n(p.llc_clean),
                    _n(p.snp_lnd), witness_label(p) + (" ⚠" if bad else ""),
                    fmt_mops(p.mops)))
                if bad:
                    problems.append((c.name, p.ws, bad))

    # ---- headline CAS, every point
    out.append("\n## Inline CAS witness on every curve point\n")
    out.append("One row per curve; `.` marks a point whose CAS witness agrees with "
               "the row name, `X` one that contradicts it, `~` a mixed reading, "
               "and `s` a point on a REMOTE-HOMED row, where the home's "
               "speculative DRAM read fires whether or not the data came from "
               "DRAM and CAS is therefore not a location witness at all.\n")
    out.append("| curve | " + " | ".join(fmt_size(w) for w in _all_ws(curves)) + " |")
    out.append("|---" * (len(_all_ws(curves)) + 1) + "|")
    for row in ROW_ORDER:
        for hint in HINTS:
            c = curves.get("SRC.%s.RD_%s" % (row, hint.upper()))
            if not c or not c.pts:
                continue
            by_ws = {p.ws: p for p in c.pts}
            cas_ok = ROW_META.get(row, {}).get("cas_valid", True)
            cells = []
            for w in _all_ws(curves):
                p = by_ws.get(w)
                if p is None:
                    cells.append(" ")
                elif not cas_ok:
                    # Remote-homed row: the home's speculative DRAM read fires
                    # regardless of the true source, so CAS says nothing here.
                    cells.append("s")
                elif contradiction(row, p):
                    cells.append("X")
                elif p.cas_rd is not None and 0.05 < p.cas_rd < 0.5:
                    cells.append("~")
                else:
                    cells.append(".")
            out.append("| `%s` | %s |" % (c.name, " | ".join(cells)))

    # ---- ratio to a matched control
    ratio_report(curves, out)

    # ---- initial vs steady
    rep = [(c, c.repeat) for c in curves.values() if c.repeat]
    if rep:
        out.append("\n## Initial state vs steady state\n")
        out.append("`--repeat-with-setup` re-establishes the source and measures ONE "
                   "pass, so it reports the state the corner is NAMED for. The steady "
                   "column is what a thousands-of-passes stream converged to. A large "
                   "gap means the steady-state row is a different corner wearing this "
                   "corner's name.\n")
        out.append("| curve | ws | initial Mops/s | steady Mops/s | delta % | "
                   "initial cas/op | steady cas/op |")
        out.append("|---|---|---|---|---|---|---|")
        for c, rs in sorted(rep, key=lambda t: t[0].name):
            by_ws = {p.ws: p for p in c.pts}
            for p in sorted(rs, key=lambda x: x.ws):
                s = by_ws.get(p.ws)
                d = (100.0 * (p.mops - s.mops) / s.mops
                     if s and s.mops else None)
                out.append("| `%s` | %s | %s | %s | %s | %s | %s |" % (
                    c.name, fmt_size(p.ws), fmt_mops(p.mops),
                    fmt_mops(s.mops if s else None), fmt_pct(d),
                    _n(p.cas_rd), _n(s.cas_rd if s else None)))

    # ---- the cold family, when a dense repeat ladder was run
    problems += cold_report(curves, out)

    # ---- problems last, so they are the thing left on screen
    out.append("\n## Placement failures and contradictions\n")
    if problems:
        out.append("These points must NOT be published as bandwidth for the source "
                   "in their name.\n")
        for name, ws, msg in problems:
            out.append("- `%s` @ %s: %s" % (name, fmt_size(ws), msg))
    else:
        out.append("None: every landmark witness agreed with its row name.")
    return problems


def _n(v):
    return "  -  " if v is None else "%6.3f" % v


def _all_ws(curves):
    """The union ladder across every curve.

    Deliberately NOT memoised on id(curves): a dict that has been garbage
    collected can have its id reused by a later one, which would silently serve
    one run's ladder for another's. There are only a few hundred points, so
    recomputing costs nothing worth that risk.
    """
    ws = set()
    for c in curves.values():
        ws |= {p.ws for p in c.pts}
    return sorted(ws)


def main(argv=None):
    ap = argparse.ArgumentParser(description=__doc__,
                                 formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--csv", required=True)
    ap.add_argument("--out", default=None,
                    help="markdown output path (default: alongside the CSV)")
    args = ap.parse_args(argv)

    curves, _ = load(args.csv)
    if not curves:
        print("no SRC.* curve rows in %s" % args.csv)
        return 1

    lines = []
    problems = report(curves, lines)
    text = "\n".join(lines) + "\n"

    out = args.out or os.path.join(os.path.dirname(os.path.abspath(args.csv)),
                                   "source_curves.md")
    with open(out, "w") as f:
        f.write(text)
    print(text)
    print("[analyze_source_curves] %d curves, %d contradiction(s) -> %s"
          % (len(curves), len(problems), out))
    return 0


if __name__ == "__main__":
    sys.exit(main())
