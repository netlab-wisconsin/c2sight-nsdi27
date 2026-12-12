#!/usr/bin/env python3
"""Read a --hitme-setcount run directory and say what it measured.

Design spec: doc/specs/2026-08-22-hitme-set-count-ds.zh.md.
Results index: doc/opened_issues/hitme_set_count/README.md.

WHAT THIS REFUSES TO PRINT, AND WHY. The unit is *apparent conflict classes
per CHA*: what the eviction oracle's conflict relation distinguishes. It is not
a count of HitMe sets -- any structure that shares an index with HitMe makes the
same relation -- and it is never multiplied by the setxways way count into a
capacity. Both refusals are the spec's, not this script's taste.

The class count is printed only when the run's own verdict allows it. In
particular a phase-B run whose `alive_rate` fell below its gate has not shown
that a filled class ever presented cliff-many entries, so its "the victim
survived" rows cannot exclude aliasing and are reported as what they are.

No root, no hardware: it reads the CSVs and manifest.json a run already wrote.
"""

import csv
import json
import os
import sys


def _rows(path):
    if not os.path.exists(path):
        return []
    with open(path, newline="") as f:
        return list(csv.DictReader(f))


def _f(row, key, default=float("nan")):
    try:
        return float(row[key])
    except (KeyError, TypeError, ValueError):
        return default


def phase_a(rows, out):
    bits = [r for r in rows if r["arm"] in ("flip", "self") and r["phase"] == "A"]
    if not bits:
        return None
    by_bit = {}
    for r in bits:
        by_bit.setdefault(int(r["bit"]), {})[r["arm"]] = r
    out.append("## Phase A -- the hi bits\n")
    out.append("| bit | flip evict% | self evict% | yield | verdict | folded into |")
    out.append("|---|---|---|---|---|---|")
    h_a = folded = amb = broken = 0
    for b in sorted(by_bit):
        fl = by_bit[b].get("flip")
        se = by_bit[b].get("self")
        if fl is None:
            continue
        v = fl["verdict"]
        h_a += v == "bit_inindex"
        folded += v == "folded"
        amb += v == "ambiguous"
        broken += v == "flip_build_broken"
        out.append("| %d | %.1f | %.1f | %.3f | %s | %s |" % (
            b, _f(fl, "evict_pct"),
            _f(se, "evict_pct") if se is not None else float("nan"),
            _f(fl, "yield"), v, fl["fold_bit"]))
    out.append("")
    out.append("h_A = %d in-index bits (%d folded into an existing index bit, "
               "%d ambiguous, %d build-broken)\n" % (h_a, folded, amb, broken))

    a0 = [r for r in rows if r["phase"] == "A0"]
    if a0:
        out.append("### A0 -- the random-draw K ladder (the non-linearity net)\n")
        out.append("| K | " + " | ".join(r["K"] for r in a0) + " |")
        out.append("|---|" + "---|" * len(a0))
        out.append("| evict% | " + " | ".join("%.1f" % _f(r, "evict_pct")
                                              for r in a0) + " |")
        out.append("")
        out.append("Compare against the setxways ascending-prefix ladder at the "
                   "same target. Same cliff => no function of the high bits, "
                   "linear or not, is in the index. A diluted ramp => there is "
                   "one, and the per-bit table above is where to look.\n")

    bp2 = [r for r in rows if r["phase"] == "Abp2" and r["arm"] == "flip"]
    if bp2:
        dis = [r["bit"] for r in bp2
               if by_bit.get(int(r["bit"]), {}).get("flip", {}).get("verdict")
               not in (None, r["verdict"])]
        out.append("Second basepoint (set %s): %d bits measured, %s\n" % (
            bp2[0]["basepoint_set"], len(bp2),
            "ALL AGREE with the first" if not dis
            else "DISAGREES on bits " + ",".join(dis)))
    return h_a, folded, amb, broken


def phase_b(rows, orc, out, fill_k):
    if not rows:
        return
    out.append("## Phase B -- the complement fill\n")
    out.append("| arm | own_k | sets filled | planned | built | evict% | yield | verdict |")
    out.append("|---|---|---|---|---|---|---|---|")
    short = 0
    for r in rows:
        built, planned = r["n_lines_built"], r["n_lines_planned"]
        if built != planned:
            short += 1
        out.append("| %s | %s | %s | %s | %s | %.1f | %.3f | %s |" % (
            r["arm"], r["own_k"], r["n_sets_filled"], planned, built,
            _f(r, "evict_pct"), _f(r, "yield"), r["verdict"]))
    out.append("")
    if short:
        out.append("**fill_count_gate FAILED on %d row(s): built != planned. "
                   "Phase B is void -- a truncated fill reads as 'no alias', "
                   "which is the headline result.**\n" % short)

    if orc:
        alive = [_f(r, "alive_rate") for r in orc]
        mean = sum(alive) / len(alive)
        live = mean * fill_k if fill_k else float("nan")
        out.append("### B3 -- the allocation-side cross-check\n")
        out.append("alive_rate = %.3f over %d (rep, group) rows, i.e. **%.1f "
                   "LIVE entries per filled class** at fill_k = %s.\n"
                   % (mean, len(alive), live, fill_k))
        if mean < 0.90:
            out.append("`fill_alloc_gate` FAILED (< 0.90). A filled class that "
                       "holds fewer entries than the setxways cliff cannot "
                       "displace the victim even if it DOES share its physical "
                       "set, so this run's surviving `fill_other_only` rows "
                       "cannot exclude aliasing. Report them as arms, not as a "
                       "result.\n")


def phase_c(rows, out):
    if not rows:
        return
    out.append("## Phase C -- across windows\n")
    out.append("| arm | cand window | hi_xor_mask | K | evict% | verdict |")
    out.append("|---|---|---|---|---|---|")
    for r in rows:
        out.append("| %s | %s | %s | %s | %.1f | %s |" % (
            r["arm"], r["cand_window"], r["hi_xor_mask"], r["K"],
            _f(r, "evict_pct"), r["verdict"]))
    out.append("")
    out.append("A flat `xwin_flip` with an evicting `xwin_self` says only that "
               "AT LEAST ONE bit of that pair's `hi_xor_mask` is in the index: "
               "the mask is the kernel's, not ours.\n")


def main(argv):
    if len(argv) != 2:
        print(__doc__)
        print("usage: analyze_hitme_setcount.py <run-dir>", file=sys.stderr)
        return 2
    d = argv[1]
    csvd = os.path.join(d, "csv")
    man = {}
    try:
        with open(os.path.join(d, "manifest.json")) as f:
            man = json.load(f)
    except OSError:
        pass
    try:
        with open(os.path.join(d, "verdict.json")) as f:
            ver = json.load(f)
    except OSError:
        ver = {}

    out = ["# HitMe set count -- %s\n" % os.path.basename(os.path.abspath(d))]
    out.append("spec: doc/specs/2026-08-22-hitme-set-count-ds.zh.md\n")
    out.append("The unit below is **apparent conflict classes per CHA**, not "
               "HitMe sets, and it is not multiplied into a capacity.\n")
    out.append("verdict = **%s**  (phases %s, target CHA %s set %s, "
               "fill_k %s, reset scope %s)\n" % (
                   ver.get("verdict", "?"), ver.get("phases", "?"),
                   ver.get("target_cha", "?"), ver.get("target_set", "?"),
                   ver.get("fill_k", "?"), man.get("reset_scope", "?")))

    a = phase_a(_rows(os.path.join(csvd, "hitme_setcount_hibits.csv")), out)
    phase_b(_rows(os.path.join(csvd, "hitme_setcount_fill.csv")),
            _rows(os.path.join(csvd, "hitme_setcount_fill_oracle.csv")),
            out, ver.get("fill_k", 0))
    phase_c(_rows(os.path.join(csvd, "hitme_setcount_xwin.csv")), out)

    n = ver.get("apparent_classes_per_cha")
    if n:
        out.append("## apparent_classes_per_cha = %d = 2^(%d + h_A %d + h_C %d)\n"
                   % (n, ver.get("set_index_bits", 0), ver.get("h_a", 0),
                      ver.get("h_c", 0)))
    else:
        out.append("## No class count\n")
        out.append("The run's verdict is `%s`, so `apparent_classes_per_cha` is "
                   "not reported. The tables above are the measurement.\n"
                   % ver.get("verdict", "?"))
    if a and a[0] == 0 and a[3] == 0:
        out.append("Phase A alone bounds the index from one side: no bit above "
                   "`PA[16]` inside a 1 GiB window participates, so the "
                   "geometry is not FINER than the set-index domain. Closing "
                   "the other side needs phase B at a fill depth its own "
                   "alive_rate accepts, and `PA[30+]` needs phase C.\n")
    print("\n".join(out))
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv))
