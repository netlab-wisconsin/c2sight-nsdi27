#!/usr/bin/env python3
"""
File: python/experiments/dualport_rerun/analyze_dualport.py
Author: Peichen Guo (pguo36@wisc.edu)

Fold the dual-port rerun CSVs into a pair table: report.txt-style text plus
pairs.json. The five diagnostic figures drawn from this same pair table live
in `test_dualport_figures.py` beside this file, not here.

WHAT A PAIR MEANS, because every number below is one.

A pair is the same corner at --ports 1 and --ports 2, differing in nothing
else: same lines, same order, same working set, same hint, same source setup.
The ratio is the whole result, and it has exactly three readings:

  ~2.0                         the old single-port number was the GENERATOR.
                               The real limit is above 800 Mops/s and still
                               unmeasured.
  ~1.0 with both ports stalling  a SHARED resource behind the ports.  This is
                               what the DCOH allocation clamp looks like.
  ~1.0 with neither stalling   a drain limit downstream of the ports.

A ratio near 2 therefore never means "this is the device's limit"; it means
the number that was published was not.

TWO WITNESSES GATE EVERY ROW, and neither substitutes for the other:
  imc_cas_rd_per_op   did the traffic reach DRAM?  Hit and miss differ by 3.1x,
                      so a bare Mops/s is under-determined without it.
  bstat_p*_ar_stall   was the generator the limiter?  Zero by construction on a
                      healthy `nc` read row; anything else there means the row
                      is about the HOST uncore, not about the ports.

Run as a NORMAL USER, not under sudo: matplotlib is a --user install here.

Usage:
    python3 python/experiments/dualport_rerun/analyze_dualport.py \
        log/dualport_rerun/E1E2_*/dualport.csv \
        log/dualport_rerun/E3E4E5_*/dualport.csv \
        [--out-dir log/dualport_rerun/analysis]
"""
from __future__ import annotations

import argparse
import json
import os
import sys

_HERE = os.path.dirname(os.path.abspath(__file__))
_REPO = os.path.abspath(os.path.join(_HERE, "..", "..", ".."))
sys.path.insert(0, os.path.join(_REPO, "python", "bandwidth"))

from bw_sweep import parse_bw_csv, parse_notes, fmt_size  # noqa: E402


# ---------------------------------------------------------------------------
# load
# ---------------------------------------------------------------------------

def load(paths):
    rows = []
    for p in paths:
        for r in parse_bw_csv(p):
            n = parse_notes(r.get("notes") or "")
            if not n.get("corner"):
                continue                       # not a dualport_sweep row
            rows.append({
                "corner": n["corner"], "phase": n.get("phase"),
                "ports": int(n.get("ports") or 0),
                "rep": int(n.get("rep") or 0),
                "case": r.get("case"), "hint": r.get("hint"),
                # `dir` is not a CSV column; recovered from the corner id this
                # sweep controls.
                "dir": "wr" if ".wr_" in (n["corner"] or "") else "rd",
                "size": _size_of(r, n),
                "mops": r.get("complete_mops"), "gibs": r.get("equiv_gibs"),
                "duty": _f(n.get("duty")), "err": n.get("err"),
                "cas_rd": _f(n.get("imc_cas_rd_per_op")),
                "cas_wr_tot": _f(n.get("imc_cas_wr")),
                "ops": r.get("completed_ops"),
                "p0": n.get("bstat_p0"),
                "bstat_ok": n.get("bstat_ok"),
                "ident": n.get("bstat_identities"),
                "p1_ar_stall": _f(n.get("bstat_p1_ar_stall_frac")),
                "p0_ar_stall": _f(n.get("bstat_p0_ar_stall_frac")),
                "p1_aw_stall": _f(n.get("bstat_p1_aw_stall_frac")),
                "p0_aw_stall": _f(n.get("bstat_p0_aw_stall_frac")),
                "p1_fire": _f(n.get("bstat_p1_ar_fire"))
                           or _f(n.get("bstat_p1_aw_fire")),
                "p0_fire": _f(n.get("bstat_p0_ar_fire"))
                           or _f(n.get("bstat_p0_aw_fire")),
                "bstat_cycles": _f(n.get("bstat_cycles")),
                "inflight": _f(n.get("bstat_rd_inflight_max")),
            })
    return rows


def _size_of(r, n):
    """The WORKING SET, which on a windowed row is the window and not the
    allocation.  Getting this wrong silently collapses a 9-point window ladder
    onto one 2 MiB point."""
    w = _f(n.get("window_bytes"))
    if w:
        return int(w)
    return int(r.get("working_set_bytes") or 0)


def _f(v):
    try:
        return float(v)
    except (TypeError, ValueError):
        return None


# ---------------------------------------------------------------------------
# pairing
# ---------------------------------------------------------------------------

def pair(rows):
    """(corner, size) -> {1: best row, 2: best row, ...}."""
    groups = {}
    for r in rows:
        groups.setdefault((r["corner"], r["size"]), {}) \
              .setdefault(r["ports"], []).append(r)

    out = []
    for (corner, size), byport in sorted(groups.items()):
        rec = {"corner": corner, "size": size,
               "hint": None, "dir": None, "phase": None}
        for p in (1, 2):
            pool = byport.get(p) or []
            clean = [r for r in pool if not flags(r)]
            # MAX over repeats.  Interference on this rig is one-sided: ambient
            # traffic, a cold clock and an un-ramped holder can only slow a run
            # down, never speed it past what the hardware allows.  So the max
            # is the least-contaminated observation rather than the luckiest,
            # and every repeat stays in the CSV for the spread.
            best = max(pool, key=lambda r: r["mops"] or 0) if pool else None
            bestc = max(clean, key=lambda r: r["mops"] or 0) if clean else None
            src = bestc or best
            rec["p%d" % p] = src
            rec["p%d_n" % p] = len(pool)
            rec["p%d_clean" % p] = len(clean)
            if src:
                rec["hint"] = src["hint"]
                rec["dir"] = src["dir"]
                rec["phase"] = src["phase"]
            # Spread across repeats, as a fraction of the max.  A pair whose
            # arms are stable to <1 % and a pair whose repeats disagree by 20 %
            # deserve different amounts of belief, and the max hides that.
            vals = [r["mops"] for r in pool if r["mops"]]
            rec["p%d_spread" % p] = ((max(vals) - min(vals)) / max(vals)
                                     if len(vals) > 1 and max(vals) else 0.0)
        a, b = rec.get("p1"), rec.get("p2")
        rec["ratio"] = ((b["mops"] / a["mops"])
                        if a and b and a["mops"] and b["mops"] else None)
        rec["flags"] = sorted({f for p in (1, 2)
                               for r in (byport.get(p) or []) for f in flags(r)})
        out.append(rec)
    return out


DUTY_MIN = 0.90
NC_STALL_MAX = 0.02
# WINDOW LADDERS ARE EXEMPT FROM THE DUTY GATE, and that is a property of the
# ladder rather than a concession.  One pass over a few-KiB window is one short
# TGEN task, so the host requeue gap between tasks dwarfs the device time and
# wall-frame duty falls to ~0.01 at the small end BY CONSTRUCTION.  What
# survives is complete_mops, the HARDWARE frame (completed ops over the
# engine's own busy cycles), which excludes the gap entirely — the same reason
# plot_bw.py draws the window-bend family hardware-frame only.  What must NOT
# be read on these rows is equiv_gibs, which is wall-frame.
LOW_DUTY_PHASES = {"E3", "F3"}


def flags(r):
    bad = []
    if r["err"] not in (None, "0"):
        bad.append("err=%s" % r["err"])
    if not r["mops"]:
        bad.append("no-rate")
    if (r["duty"] is not None and r["duty"] < DUTY_MIN
            and r["phase"] not in LOW_DUTY_PHASES):
        bad.append("duty=%.2f" % r["duty"])
    if r["bstat_ok"] == "0":
        bad.append("no-bstat")
    if r["ident"]:
        bad.append("bstat-identity-FAIL")
    if r["ports"] == 2 and r["p0"] and r["p0"] != "engaged":
        bad.append("p0=%s" % r["p0"])
    if r["hint"] == "nc" and r["dir"] == "rd":
        for k in ("p1_ar_stall", "p0_ar_stall"):
            if r[k] is not None and r[k] > NC_STALL_MAX:
                bad.append("%s=%.2f(not-gen-limited)" % (k, r[k]))
    if r["dir"] == "rd" and r["inflight"] is not None and r["inflight"] <= 8:
        bad.append("inflight<=8")
    return bad


def verdict(rec):
    """The three readings of a ratio, named."""
    ratio = rec["ratio"]
    if ratio is None:
        return "incomplete"
    b = rec.get("p2")
    stalls = [v for v in (b["p1_ar_stall"], b["p0_ar_stall"],
                          b["p1_aw_stall"], b["p0_aw_stall"])
              if v is not None] if b else []
    stalled = bool(stalls) and max(stalls) > 0.20
    if ratio >= 1.5:
        return "SCALES (old number was the generator)"
    if ratio <= 1.2 and stalled:
        return "SHARED resource behind the ports"
    if ratio <= 1.2:
        return "flat, ports not stalling (drain limit?)"
    return "partial x%.2f" % ratio


# ---------------------------------------------------------------------------
# text report
# ---------------------------------------------------------------------------

def report(pairs, out=sys.stdout):
    w = out.write
    w("%-24s %8s %4s %9s %9s %6s %11s  %-13s %s\n" %
      ("corner", "size", "dir", "p1 Mops", "p2 Mops", "x",
       "cas/op 1,2", "spread 1,2", "verdict / flags"))
    w("-" * 132 + "\n")
    for r in sorted(pairs, key=lambda x: (x["corner"], x["size"])):
        a, b = r.get("p1"), r.get("p2")
        w("%-24s %8s %4s %9s %9s %6s %11s  %-13s %s\n" %
          (r["corner"], fmt_size(r["size"]), r["dir"] or "-",
           "%.1f" % a["mops"] if a and a["mops"] else "-",
           "%.1f" % b["mops"] if b and b["mops"] else "-",
           "%.2f" % r["ratio"] if r["ratio"] else "-",
           "%s,%s" % (_c(a), _c(b)),
           "%.1f%%,%.1f%%" % (100 * r["p1_spread"], 100 * r["p2_spread"]),
           verdict(r) + ("  !! " + " ".join(r["flags"]) if r["flags"] else "")))


def _c(r):
    if not r:
        return "-"
    v = r["cas_rd"]
    return "%.2f" % v if v is not None else "-"


# ---------------------------------------------------------------------------

def main(argv=None):
    ap = argparse.ArgumentParser(description=__doc__,
                                 formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("csv", nargs="+")
    ap.add_argument("--out-dir",
                    default=os.path.join(_REPO, "log", "dualport_rerun",
                                         "analysis"))
    args = ap.parse_args(argv)

    rows = load(args.csv)
    if not rows:
        print("no dualport rows in %s" % ", ".join(args.csv))
        return 2
    pairs = pair(rows)
    os.makedirs(args.out_dir, exist_ok=True)

    report(pairs)
    with open(os.path.join(args.out_dir, "pairs.txt"), "w") as f:
        report(pairs, f)
    with open(os.path.join(args.out_dir, "pairs.json"), "w") as f:
        json.dump([{k: v for k, v in p.items()
                    if k not in ("p1", "p2")} |
                   {"p1_mops": p["p1"]["mops"] if p.get("p1") else None,
                    "p2_mops": p["p2"]["mops"] if p.get("p2") else None,
                    "verdict": verdict(p)}
                   for p in pairs], f, indent=1)
    print("\n%d rows -> %d pairs; %d pairs carry a flag"
          % (len(rows), len(pairs), sum(1 for p in pairs if p["flags"])))
    return 0


if __name__ == "__main__":
    sys.exit(main())
