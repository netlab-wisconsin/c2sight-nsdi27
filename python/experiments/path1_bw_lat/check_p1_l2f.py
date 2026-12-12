#!/usr/bin/env python3
"""
check_p1_l2f — read a path1 v3 run directory and say, per gate, how many cells
failed it.

Design doc (the methodology authority, written before any number existed):
  doc/specs/2026-08-20-path1-l2-forward-bwlat-ds.zh.md  §5

WHY THIS EXISTS SEPARATELY FROM --strict.  --strict tells the probe to exit
non-zero if any gate fired, which is the right thing for a campaign script to
branch on, but it says "0x401" and nothing else.  ds §7 step 4 requires BAD = 0
before the next row starts, and to act on a non-zero BAD an operator needs to
know WHICH gate, on WHICH cells, and by how much.  That is what this prints.

It also recomputes G5 (the three repetitions' co_p50 must span at most 1.10)
from the CSV.  The probe computes it too and reports it, but only over the
cells of ONE invocation; recomputing here lets a row assembled from several
run directories be checked as one.

BOTH FAMILIES.  A host run directory carries HI_CSV_HEADER (schema 2), a device
run directory carries DBL_CSV_HEADER; they share no column names, so the
format is detected from the header rather than from the path.

Usage:
  python3 check_p1_l2f.py <run-dir> [<run-dir> ...]

Exit code: 0 if every gate passed in every directory, 1 otherwise.
"""

import csv
import json
import os
import sys

# gate_flags bit -> (name, one-line meaning).  Mirrors hi_plan.h; a bit added
# there and not here shows up as "bit 0x...." rather than being dropped.
HI_GATES = [
    (0x001, "OVERSHOOT",    "interferer achieved > 1.05 x target"),
    (0x002, "SATURATED",    "interferer achieved < 0.90 x target"),
    (0x004, "EXHAUSTED",    "extent ran out before the window closed"),
    (0x008, "FEW_SAMPLES",  "samples < --min-samples"),
    (0x010, "OVERRUN",      "ahead sweeper was overtaken"),
    (0x020, "COVERAGE",     "ahead sweep did not reach the final block"),
    (0x040, "NO_RECOVERY",  "recovery p50 left the band around solo"),
    (0x080, "PRESS_OVR",    "pressure achieved > 1.05 x target"),
    (0x100, "PARK_TIMEOUT", "a pool did not park; its counters are suspect"),
    (0x200, "G1 NO_FORWARD", "fwd/hop below the threshold on a `none` cell"),
    (0x400, "G2 HOLDER_LATE", "the probe entered a block the holders had not"
                              " finished"),
    (0x800, "G3 PAIR_RATE", "pair pressure outside [0.95, 1.05] of target"),
    (0x1000, "PAIR_TORN",   "a pair consumer read a buffer being written"),
]

# ds §5.  Kept here as literals AND read back from the manifest when it carries
# them, so a threshold changed in the C never disagrees with this silently.
FWD_MIN_DEFAULT = 0.80
SPREAD_MAX_DEFAULT = 1.10

# SATURATED alone is the expected shape at a high interferer target and is what
# --strict itself forgives (hi_plan.h), so it is reported and not counted BAD.
FORGIVEN = 0x002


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


def manifest(run):
    try:
        with open(os.path.join(run, "manifest.json")) as fh:
            return json.load(fh)
    except (OSError, ValueError):
        return {}


def check_host(run, rows, man):
    """-> (bad, lines).  The path1 v3 host rows, HI_CSV_HEADER schema 2."""
    out = []
    fwd_min = float(man.get("gate_fwd_per_hop_min", FWD_MIN_DEFAULT))
    spread_max = float(man.get("gate_rep_spread_max", SPREAD_MAX_DEFAULT))
    bad = 0

    counts = {}
    for r in rows:
        g = int(fnum(r.get("gate_flags"), 0))
        if g & ~FORGIVEN:
            bad += 1
        for bit, name, _why in HI_GATES:
            if g & bit:
                counts[name] = counts.get(name, 0) + 1
        known = 0
        for bit, _n, _w in HI_GATES:
            known |= bit
        if g & ~known:
            counts["bit 0x%x" % (g & ~known)] = \
                counts.get("bit 0x%x" % (g & ~known), 0) + 1

    for bit, name, why in HI_GATES:
        if counts.get(name):
            out.append("  %-16s %4d cell(s)   %s"
                       % (name, counts[name], why))
    for k, v in sorted(counts.items()):
        if k.startswith("bit 0x"):
            out.append("  %-16s %4d cell(s)   UNKNOWN gate bit -- hi_plan.h "
                       "gained one and this script did not" % (k, v))

    # G1, reported as a distribution rather than a count: the threshold is
    # provisional (ds §5) and the useful thing before it settles is where the
    # `none` cells actually landed.
    fwd = [fnum(r.get("fwd_per_hop")) for r in rows if r.get("group") == "none"]
    fwd = [x for x in fwd if x == x]
    if fwd:
        out.append("  G1 fwd/hop on `none`: min %.3f  median %.3f  max %.3f "
                   "(threshold %.2f, %d cell(s))"
                   % (min(fwd), median(fwd), max(fwd), fwd_min, len(fwd)))
    else:
        out.append("  G1 fwd/hop: NO DATA -- the victim-core counters did not "
                   "open, so nothing witnesses that these are forwards")

    late = sum(int(fnum(r.get("holder_late_blocks"), 0)) for r in rows)
    out.append("  G2 holder_late_blocks, summed over cells: %d" % late)

    share = {r.get("holder_share_kib") for r in rows if r.get("holder_share_kib")}
    if share:
        out.append("  holder share per core: %s KiB (ds §2 cap 512)"
                   % ", ".join(sorted(share)))

    stall = [fnum(r.get("pair_stall_frac")) for r in rows]
    stall = [x for x in stall if x == x]
    if stall:
        out.append("  G3 pair stall fraction: median %.4f  max %.4f "
                   "(large = the pair HOLDERS set the x axis, not the pacer)"
                   % (median(stall), max(stall)))

    # G5, recomputed here so a row assembled from several directories can be
    # checked as one.
    triples = {}
    for r in rows:
        p50 = fnum(r.get("co_p50_ns"))
        if p50 != p50 or p50 <= 0:
            continue
        key = (r.get("group"), r.get("victim_target_gib_s"),
               r.get("interf_target_gib_s"))
        triples.setdefault(key, []).append(p50)
    worst, worst_key, nbad = 1.0, None, 0
    for key, v in triples.items():
        if len(v) < 2:
            continue
        sp = max(v) / min(v)
        if sp > worst:
            worst, worst_key = sp, key
        if sp > spread_max:
            nbad += 1
    out.append("  G5 rep spread: %d triple(s) over %.2f; worst %.3f%s"
               % (nbad, spread_max, worst,
                  (" at %s" % (worst_key,)) if worst_key else ""))
    bad += nbad
    return bad, out


def check_dev(run, rows, _man):
    """-> (bad, lines).  The path1 v3 device rows, DBL_CSV_HEADER."""
    out = []
    bad = 0
    invalid = [r for r in rows if r.get("valid") not in ("1", 1)]
    if invalid:
        bad += len(invalid)
        why = {}
        for r in invalid:
            why[r.get("invalid_reason", "?")] = \
                why.get(r.get("invalid_reason", "?"), 0) + 1
        for k, v in sorted(why.items(), key=lambda kv: -kv[1]):
            out.append("  INVALID %4d cell(s)   %s" % (v, k))

    over = sum(int(fnum(r.get("hold_overruns"), 0)) for r in rows)
    out.append("  G2 hold_overruns, summed over cells: %d" % over)

    # G6 lives on the zero-load anchor only (the socket-wide counter cannot
    # separate the victim from port 0 and the re-dirty pool once they run),
    # and it is normalised by the HOLDER's swept lines, not by device ops --
    # see judge_cell() in device_bw_lat_probe.c for why the spec's
    # `cas_rd/device_op < 0.35` is inert on these rows.
    anchor = [r for r in rows if abs(fnum(r.get("rate_mops_target"), 0) + 1.0) < 1e-9]
    if anchor:
        cas = [fnum(r.get("imc_cas_rd_per_swept")) for r in anchor]
        cas = [x for x in cas if x == x]
        raw = [fnum(r.get("imc_cas_rd_per_op")) for r in anchor]
        raw = [x for x in raw if x == x]
        if cas:
            out.append("  G6 imc_cas_rd per SWEPT LINE at the `off` rung: "
                       "min %.3f median %.3f max %.3f over %d cell(s)"
                       % (min(cas), median(cas), max(cas), len(cas)))
            out.append("     forward + ambient ~= 1.7; DRAM after a forced "
                       "writeback ~= 2.7. Threshold 2.2, derived from a "
                       "contemporaneous cold-DRAM control (2026-08-20: "
                       "d__s1dram no-holder read 1.671 CAS/op, so ambient is "
                       "0.671 and the holder's own RFO is the other 1.0).")
            out.append("     d1_interCD is RECORD-ONLY -- both answers are "
                       "results there (ds §3.5).")
        if raw:
            out.append("     (raw imc_cas_rd/device_op median %.3f -- the "
                       "spec's form; the holder pool's own RFO is 1 CAS/line "
                       "by construction, so this cannot discriminate)"
                       % median(raw))
    else:
        out.append("  G6: no `off` rung in this directory, nothing to judge")

    rd = [fnum(r.get("redirty_lines"), 0) for r in rows
          if abs(fnum(r.get("rate_mops_target"), 0) + 1.0) > 1e-9]
    if rd:
        out.append("  re-dirty lines per loaded cell: median %.0f "
                   "(0 would mean the pressure was NOT host-held)" % median(rd))
    return bad, out


def check_run(run):
    path = os.path.join(run, "result.csv")
    if not os.path.exists(path):
        print("%s: no result.csv" % run)
        return 1
    with open(path) as fh:
        rows = list(csv.DictReader(fh))
    if not rows:
        print("%s: result.csv has no data rows" % run)
        return 1
    man = manifest(run)

    is_host = "gate_flags" in rows[0]
    is_dev = "rate_mops_target" in rows[0]
    print("== %s (%d cells, %s) ==" % (run, len(rows),
                                       "host" if is_host else
                                       "device" if is_dev else "UNKNOWN"))
    if is_host:
        if not man.get("l2f_row"):
            print("  NOTE: manifest says this is not a path1 v3 row; only the "
                  "generic gates below apply.")
        bad, lines = check_host(run, rows, man)
    elif is_dev:
        bad, lines = check_dev(run, rows, man)
    else:
        print("  unrecognised schema")
        return 1
    for l in lines:
        print(l)
    print("  BAD = %d" % bad)
    return 1 if bad else 0


def main(argv):
    if len(argv) < 2:
        sys.exit(__doc__.strip())
    rc = 0
    for run in argv[1:]:
        rc |= check_run(run)
    return rc


if __name__ == "__main__":
    sys.exit(main(sys.argv))
