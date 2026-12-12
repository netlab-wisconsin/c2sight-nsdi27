#!/usr/bin/env python3
"""
check_densify -- gates G-D1 and G-D2 for a `densify` run, before it is pooled.

Design doc (the methodology authority):
  doc/specs/2026-08-26-ldir-sf-busy-densify-ds.zh.md  -- §3 (the merge rule),
  §5 (these two gates)

WHY THIS EXISTS.  A densify run is the SAME line with extra rungs, taken on a
different day, and `extract_sfb.py` merges it into the original curve by
(line key, target) without asking whether the two runs are comparable.  They
are comparable only if the machine was the same machine, and the two things
that say so are:

  G-D1  anchor drift: the densify run's rung-0 p50 must be within 3 ns of the
        original's, per cha_rel.  Rung 0 is the baseline every Delta on the
        curve is taken against; if it moved, every Delta moved with it.

  G-D2  overlap: on each rung the two runs SHARE, their Deltas (each against
        its own rung 0) must agree to max(3 ns, 20 %).  G-D1 says the offset
        is the same; G-D2 says the SLOPE is.  A run can pass the first and
        fail the second, and that is the interesting failure: same baseline,
        different response, which means the construction changed.

Neither gate is about noise in the new points.  They are about whether the new
points may be drawn on the same line as the old ones at all.

USAGE
  python3 python/experiments/ldir_sf_busy/check_densify.py \
      --new  log/ldir_sf_busy/dense_<TS>/<row>__<sf>_<owner> \
      --old  doc/writing/plots/mod_sf/bwlat/data/summary_sfb.csv \
      --row intraC --sf fwd --owner host [--release ''] [--md]
"""
import argparse
import csv
import os
import sys
from collections import defaultdict

ANCHOR_NS = 3.0          # G-D1
OVERLAP_ABS_NS = 3.0     # G-D2
OVERLAP_REL = 0.20       # G-D2


def med(v):
    v = sorted(v)
    return v[len(v) // 2] if v else None


def new_curve(run):
    """cha_rel -> {target: median co_p50}, straight out of a run's result.csv."""
    acc = defaultdict(lambda: defaultdict(list))
    with open(os.path.join(run, "result.csv")) as fh:
        for r in csv.DictReader(fh):
            try:
                t = float(r["press_target_gib_s"])
                p = float(r["co_p50_ns"])
            except (KeyError, ValueError):
                continue
            if (r.get("gate_flags") or "0") not in ("0", "0x0", ""):
                continue          # a gated cell is not a point
            acc[r["cha_rel"]][t].append(p)
    return {rel: {t: med(v) for t, v in d.items()} for rel, d in acc.items()}


def old_curve(csv_path, row, sf, owner, release, site):
    """The frozen curve for ONE line.

    press_site IS part of the line key.  `alloc.host` and `alloc.xsock` share
    (row, press_sf, victim_owner, press_release) and differ only here, and the
    xsock line is FLAT where the home line rises by microseconds -- so a key
    without it silently compares a densify run against the wrong curve and
    reports a 3 us "slope change" that is really two different experiments.
    """
    acc = defaultdict(dict)
    with open(csv_path) as fh:
        for r in csv.DictReader(fh):
            if (r["row"], r["press_sf"], r["victim_owner"],
                    r["press_release"], r.get("press_site") or "home") \
                    != (row, sf, owner, release, site):
                continue
            try:
                acc[r["cha_rel"]][float(r["press_target_gib_s"])] = float(r["p50_ns"])
            except ValueError:
                continue
    return acc


def judge(new, old):
    """-> (verdict rows, ok)."""
    rows, ok = [], True
    for rel in sorted(set(new) & set(old)):
        n0, o0 = new[rel].get(0.0), old[rel].get(0.0)
        if n0 is None or o0 is None:
            rows.append((rel, "rung 0", "-", "-", "-", "NO ANCHOR"))
            ok = False
            continue
        d = n0 - o0
        good = abs(d) <= ANCHOR_NS
        ok = ok and good
        rows.append((rel, "rung 0 (G-D1)", "%.1f" % o0, "%.1f" % n0,
                     "%+.1f" % d, "pass" if good else "FAIL"))
        for t in sorted(set(new[rel]) & set(old[rel])):
            if t == 0.0:
                continue
            dn, do = new[rel][t] - n0, old[rel][t] - o0
            diff = dn - do
            lim = max(OVERLAP_ABS_NS, OVERLAP_REL * abs(do))
            good = abs(diff) <= lim
            ok = ok and good
            rows.append((rel, "overlap %g (G-D2)" % t, "%+.1f" % do,
                         "%+.1f" % dn, "%+.1f (lim %.1f)" % (diff, lim),
                         "pass" if good else "FAIL"))
    return rows, ok


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--new", required=True, help="the densify run directory")
    ap.add_argument("--old", default="doc/writing/plots/mod_sf/bwlat/"
                                     "data/summary_sfb.csv")
    ap.add_argument("--row", required=True, help="e.g. intraC (no sfb_ prefix)")
    ap.add_argument("--sf", required=True, help="alloc | fwd")
    ap.add_argument("--owner", required=True, help="host | dev | mix")
    ap.add_argument("--release", default="", help="victim | cleanevict | ''")
    ap.add_argument("--site", default="home", help="home | xsock -- PART OF THE "
                    "LINE KEY: alloc.host and alloc.xsock differ only here")
    ap.add_argument("--md", action="store_true")
    a = ap.parse_args()

    new = new_curve(a.new)
    old = old_curve(a.old, a.row, a.sf, a.owner, a.release, a.site)
    if not old:
        print("REFUSED: no line %s x %s.%s%s site=%s in %s"
              % (a.row, a.sf, a.owner, (":" + a.release) if a.release else "",
                 a.site, a.old))
        return 2
    rows, ok = judge(new, old)

    hdr = ("rel", "gate", "old", "new", "diff", "verdict")
    if a.md:
        print("| " + " | ".join(hdr) + " |")
        print("|" + "---|" * len(hdr))
        for r in rows:
            print("| " + " | ".join(r) + " |")
    else:
        print("%-6s %-22s %10s %10s %18s  %s" % hdr)
        for r in rows:
            print("%-6s %-22s %10s %10s %18s  %s" % r)

    new_pts = sorted({t for rel in new for t in new[rel]
                      if t not in old.get(rel, {})})
    print("\nnew rungs this run adds: %s"
          % (", ".join("%g" % t for t in new_pts) or "(none)"))
    print("VERDICT: %s -- %s"
          % ("PASS" if ok else "FAIL",
             "the two runs may be pooled into one line (ds §3)" if ok else
             "DO NOT POOL.  Find the cause first (ds §5)"))
    return 0 if ok else 1


if __name__ == "__main__":
    sys.exit(main())
