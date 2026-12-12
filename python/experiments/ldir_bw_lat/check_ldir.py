#!/usr/bin/env python3
"""
check_ldir -- read a ldir_bw_lat run directory (schema 3) and say, per gate,
how many cells failed it, plus the per-rung table the smoke is read from.

Design doc (the methodology authority):
  doc/specs/2026-08-21-ldir-bwlat-ds.zh.md  §5 (the gates), §4.3 step 2 (what
  the smoke must show before a campaign is spent).

WHY SEPARATE FROM --strict.  --strict makes the probe exit non-zero if any
gate fired, which a campaign script branches on, but it says "0x4400" and
nothing else.  To act on a failure an operator needs WHICH gate, on WHICH
cells, and by how much -- and for the smoke, the per-rung medians of the
quantities the ds asks to read (G3 press_achieved, G4 press_cover, the
forward fractions, co_p50).

SCHEMA 3 ONLY.  A schema-2 run (h_* / p1_* rows) is refused here; use
python/experiments/path1_bw_lat/check_p1_l2f.py for those.  A salvaged
`unrel` directory (salvage_unrel.py) IS schema 3 and is accepted.

Usage:
  python3 check_ldir.py <run-dir> [<run-dir> ...]

Exit code: 0 if every gate passed in every directory, 1 otherwise.
"""

import csv
import json
import os
import sys

# gate_flags bit -> (name, meaning).  Mirrors hi_plan.h (schema-2 bits plus
# the 2026-08-21 bits shared by the GDir and LDir rows).  A bit added there
# and not here shows up as "bit 0x...." rather than being dropped.
HI_GATES = [
    (0x001,   "OVERSHOOT",       "interferer achieved > 1.05 x target"),
    (0x002,   "SATURATED",       "interferer achieved < 0.90 x target"),
    (0x004,   "G5 EXHAUSTED",    "extent ran out before the window closed"),
    (0x008,   "FEW_SAMPLES",     "samples < --min-samples"),
    (0x010,   "OVERRUN",         "ahead sweeper was overtaken"),
    (0x020,   "COVERAGE",        "ahead sweep did not reach the final block"),
    (0x040,   "NO_RECOVERY",     "recovery p50 left the band around solo"),
    (0x080,   "PRESS_OVR",       "pressure achieved > 1.05 x target"),
    (0x100,   "PARK_TIMEOUT",    "a pool did not park; its counters are suspect"),
    (0x200,   "G1 NO_FORWARD",   "fwd/hop below threshold on an `unrel` cell"),
    (0x400,   "G2 HOLDER_LATE",  "the probe entered a block the holders had not finished"),
    (0x800,   "G3 PAIR_RATE",    "pressure outside [0.95, 1.05] of target"),
    (0x1000,  "PAIR_TORN",       "a pair consumer read a buffer being written"),
    (0x2000,  "G3 PRESS_RATE",   "pressure outside [0.95, 1.05] of target (gdir pool)"),
    (0x4000,  "G4 COVER",        "unrel covered something / shared covered nothing"),
    (0x8000,  "PRESS_LATE",      "gdir pressure pool was late (n/a on ldir rows)"),
    (0x10000, "PRESS_DUP",       "gdir pressure touched a line twice (n/a on ldir rows)"),
]
FORGIVEN = 0x002          # SATURATED alone is what --strict itself forgives
COVER_ORDER_TOL = 0.01    # ds §5 G4, shared half; mirrors HI_COVER_ORDER_TOL
SPREAD_MAX = 1.10         # G5 of path1 v3: reported on ldir rows, not counted


def fnum(s, default=float("nan")):
    try:
        return float(s)
    except (TypeError, ValueError):
        return default


def median(xs):
    xs = sorted(x for x in xs if x == x)
    if not xs:
        return float("nan")
    n = len(xs)
    return xs[n // 2] if n % 2 else 0.5 * (xs[n // 2 - 1] + xs[n // 2])


def rung_key(vt):
    return -1.0 if vt < 0 else vt


def rung_name(vt):
    return "unpaced" if vt < 0 else ("%g" % vt)


def check(run):
    path = os.path.join(run, "result.csv")
    with open(path) as fh:
        rows = list(csv.DictReader(fh))
    if not rows:
        return 1, ["  no data rows"]
    if any(r.get("schema_version") != "3" for r in rows):
        return 1, ["  not a schema-3 run -- use check_p1_l2f.py for h_*/p1_* rows"]
    try:
        man = json.load(open(os.path.join(run, "manifest.json")))
    except (OSError, ValueError):
        man = {}
    tol = float(man.get("gate_cover_order_tol", COVER_ORDER_TOL))
    out = []
    bad = 0

    # ---- gate bits -------------------------------------------------------
    counts = {}
    known = 0
    for bit, _n, _w in HI_GATES:
        known |= bit
    for r in rows:
        g = int(fnum(r.get("gate_flags"), 0))
        if g & ~FORGIVEN:
            bad += 1
        for bit, name, _why in HI_GATES:
            if g & bit:
                counts[name] = counts.get(name, 0) + 1
        if g & ~known:
            k = "bit 0x%x" % (g & ~known)
            counts[k] = counts.get(k, 0) + 1
    for bit, name, why in HI_GATES:
        if counts.get(name):
            out.append("  %-16s %4d cell(s)   %s" % (name, counts[name], why))
    for k, v in sorted(counts.items()):
        if k.startswith("bit 0x"):
            out.append("  %-16s %4d cell(s)   UNKNOWN gate bit" % (k, v))

    # ---- G4 shared half: cover non-decreasing along each (op, rep) ladder -
    modes = {r.get("press_mode") for r in rows}
    if "shared" in modes:
        ladders = {}
        for r in rows:
            if r.get("press_mode") != "shared":
                continue
            key = (r.get("press_op"), r.get("rep"))
            ladders.setdefault(key, []).append(
                (rung_key(fnum(r.get("press_target_gib_s"))),
                 fnum(r.get("press_cover")), int(fnum(r.get("cell_seq"), 0))))
        g4 = 0
        for key, pts in sorted(ladders.items()):
            pts.sort(key=lambda t: t[2])           # plan order = cell_seq
            for (v0, c0, _), (v1, c1, _) in zip(pts, pts[1:]):
                if c0 != c0 or c1 != c1:
                    continue
                # the ladder is sorted by rung in plan order, so rung 0
                # (parked, cover 0) comes first and `unpaced` last
                if c1 + tol < c0:
                    g4 += 1
                    out.append("  G4 press_cover fell %.4f -> %.4f (rung %s -> %s, op=%s rep=%s)"
                               % (c0, c1, rung_name(v0), rung_name(v1), key[0], key[1]))
        bad += g4
        if not g4:
            out.append("  G4 press_cover is non-decreasing along every (op, rep) ladder (tol %.2f)" % tol)

    # ---- G5, reported only (ds §5 has no rep-spread gate; shared widens) --
    trip = {}
    for r in rows:
        k = (r.get("press_mode"), r.get("press_op"), rung_key(fnum(r.get("press_target_gib_s"))))
        trip.setdefault(k, []).append(fnum(r.get("co_p50_ns")))
    wide = []
    for k, v in sorted(trip.items()):
        v = [x for x in v if x == x and x > 0]
        if len(v) >= 2 and max(v) / min(v) > SPREAD_MAX:
            wide.append("%s/%s/%s %.3f" % (k[0], k[1], rung_name(k[2]), max(v) / min(v)))
    if wide:
        out.append("  info: rep spread > %.2f on %d triple(s): %s" % (SPREAD_MAX, len(wide), "; ".join(wide)))

    # ---- the smoke table ---------------------------------------------------
    out.append("  %-6s %-3s %-8s %9s %9s %8s %8s %8s %8s %8s %8s %7s" % (
        "mode", "op", "rung", "achieved", "stall", "cover", "cov_an",
        "fwd", "none", "dram", "co_p50", "n"))
    for k in sorted(trip.keys(), key=lambda t: (t[0], t[1], t[2] if t[2] >= 0 else 1e9)):
        rs = [r for r in rows
              if (r.get("press_mode"), r.get("press_op"),
                  rung_key(fnum(r.get("press_target_gib_s")))) == k]
        def med(col):
            return median([fnum(r.get(col)) for r in rs])
        out.append("  %-6s %-3s %-8s %9.3f %9.4f %8.4f %8.4f %8.4f %8.4f %8.4f %8.1f %7d" % (
            k[0], k[1], rung_name(k[2]), med("press_achieved_gib_s"),
            med("press_stall_frac"), med("press_cover"), med("press_cover_analytic"),
            med("fwd_frac_fwd"), med("fwd_frac_none"), med("fwd_frac_dram"),
            med("co_p50_ns"), len(rs)))

    late = sum(int(fnum(r.get("holder_late_blocks"), 0)) for r in rows)
    out.append("  G2 holder_late_blocks, summed over cells: %d" % late)
    # The probe core's clock canary (2026-08-21): a hot-loop floor measured
    # at thread start.  It separated runs with different numbers of awake
    # cores (21 vs 24-25 ns) before any latency did; two runs of one row that
    # differ here are not comparable at rung 0.
    rf = man.get("victim_ramp_floor_ns")
    if rf is not None:
        out.append("  probe ramp floor: %s ns (compare across runs of one row "
                   "before reading a rung-0 difference)" % rf)
    out.append("  %d cell(s), BAD = %d" % (len(rows), bad))
    return bad, out


def main(argv):
    if not argv:
        sys.exit(__doc__.strip())
    total = 0
    for run in argv:
        run = run.rstrip("/")
        if not os.path.isdir(run) or not os.path.exists(os.path.join(run, "result.csv")):
            print("%s: no result.csv" % run)
            total += 1
            continue
        bad, lines = check(run)
        print("%s:" % run)
        print("\n".join(lines))
        total += bad
    return 1 if total else 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
