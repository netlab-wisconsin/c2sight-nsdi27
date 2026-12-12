#!/usr/bin/env python3
"""Fit the PA->CHA hash ABOVE bit 29, over GF(2).

doc/specs/2026-08-22-cha-hash-verify-ds.zh.md section 3.1. `bin/cha_hash_verify
--mode windows` measures one line per 1 GiB window of installed DRAM and
divides out the low table, leaving

    base_cha(win) = c0  XOR  ( XOR over the set bits i of win )  hi_delta[30+i]

as a linear system over GF(2), one equation per covered window. This script
solves it.

Why the model has to be FITTED and not just read off: nothing forces the high
bits to be XOR at all. The 24-entry low table was measured one PA-bit flip at a
time inside a 1 GiB hugepage; above bit 29 there is no hugepage to flip bits
inside of, so the only evidence is the census, and the only statement the
census can make is "a linear model does / does not reproduce every window".
The residual count is therefore the whole result -- a fit with residual 0 over
229 windows says the hash is XOR up there; any nonzero residual says it is not,
and then a per-window table is the only correct representation.

Two things this deliberately refuses to do:

  * EXTRAPOLATE. A window bit that never varies over the covered windows is a
    free variable in the elimination. It is reported as unidentifiable and
    written as no `hidelta` line at all, so plat_addr_base_cha_of() returns -1
    for any PA that sets it rather than guessing.
  * HIDE A PER-SOCKET CONSTANT. The fit runs three times -- node 0 alone,
    node 1 alone, and the two together. "each node fits, the union does not"
    is a real possible shape (a SAD-level constant per memory range, H2' in
    the design doc), and it is only visible by comparing the three residuals.

Usage:
    fit_hi_delta.py --windows <run>/csv/windows.csv --out <run>/hi_delta.txt
    fit_hi_delta.py --selftest
"""

import argparse
import csv
import sys

WIN_SHIFT = 30
NVAR = 1 + 34          # intercept c0, then hi_delta[30..63]


def var_name(i):
    return "c0" if i == 0 else "hi_delta[%d]" % (WIN_SHIFT + i - 1)


def rows_from_windows(wins):
    """[(win_id, base_cha)] -> [(coefficient mask, rhs)] with var 0 = intercept."""
    out = []
    for win, base in wins:
        mask = 1                      # the intercept is always present
        for i in range(NVAR - 1):
            if win >> i & 1:
                mask |= 1 << (i + 1)
        out.append((mask, base))
    return out


def solve_gf2(rows):
    """Gaussian elimination over GF(2).

    The coefficient matrix is shared by all output bits, so the right-hand side
    is carried as an integer and combined with XOR: one elimination solves the
    whole 5-bit hash at once.

    Returns (solution list of NVAR ints, the set of variables that got a
    pivot, whether the system is inconsistent). A variable outside the pivot
    set is unidentifiable from these windows; its entry in the solution is the
    0 that pins the solution family, NOT a measurement, and render() drops it.
    """
    work = list(rows)
    pivot_of = {}                     # variable -> row index in `work`
    r = 0
    for v in range(NVAR):
        p = None
        for i in range(r, len(work)):
            if work[i][0] >> v & 1:
                p = i
                break
        if p is None:
            continue
        work[r], work[p] = work[p], work[r]
        mask_r, rhs_r = work[r]
        for i in range(len(work)):
            if i != r and (work[i][0] >> v & 1):
                work[i] = (work[i][0] ^ mask_r, work[i][1] ^ rhs_r)
        pivot_of[v] = r
        r += 1

    # An all-zero coefficient row with a nonzero rhs is an inconsistency: the
    # linear model cannot reproduce those windows at all.
    inconsistent = any(m == 0 and rhs != 0 for m, rhs in work)

    # Free variables are pinned to 0. That picks ONE representative of the
    # solution family, and it is the right one to CHECK the residual with: a
    # window bit that is 1 everywhere in the data is indistinguishable from the
    # intercept, so pinning it to 0 and letting c0 absorb it reproduces every
    # covered window exactly. It is NOT the right thing to PUBLISH -- render()
    # emits a `hidelta` line only for a variable that got a pivot, so an
    # unidentified bit reaches plat_addr_base_cha_of() as -1 and refuses to
    # answer rather than extrapolating the 0.
    sol = [0] * NVAR
    for _ in range(NVAR):
        for v, ri in pivot_of.items():
            mask, rhs = work[ri]
            val = rhs
            for w in range(NVAR):
                if w != v and (mask >> w & 1):
                    val ^= sol[w]
            sol[v] = val
    return sol, set(pivot_of), inconsistent


def predict(sol, win):
    v = sol[0]
    for i in range(NVAR - 1):
        if win >> i & 1:
            v ^= sol[i + 1]
    return v


def fit(wins, label):
    """wins: [(win_id, base_cha)]. Returns a dict describing the fit."""
    rows = rows_from_windows(wins)
    sol, pivots, inconsistent = solve_gf2(rows)
    bad = [(w, b, predict(sol, w)) for w, b in wins if predict(sol, w) != b]
    varying = set()
    for w, _ in wins:
        for i in range(NVAR - 1):
            if w >> i & 1:
                varying.add(i + 1)
    # A bit set in EVERY covered window is aliased with the intercept: the fit
    # can attribute the constant to either, so neither is separately known.
    always = {i for i in varying if all(w >> (i - 1) & 1 for w, _ in wins)}
    return {
        "label": label,
        "n": len(wins),
        "sol": sol,
        "pivots": pivots,
        "residual": len(bad),
        "bad": bad[:20],
        "inconsistent": inconsistent,
        "unidentifiable": sorted(v for v in range(NVAR) if v not in pivots),
        "aliased": sorted(always),
    }


def read_map_table(lines):
    """addr_map.txt lines -> (c0 or None, {bit: hidelta}). Other lines ignored."""
    c0, hi = None, {}
    for ln in lines:
        t = ln.split()
        if len(t) == 2 and t[0] == "c0":
            c0 = int(t[1])
        elif len(t) == 3 and t[0] == "hidelta":
            hi[int(t[1])] = int(t[2])
    return c0, hi


def holdout(map_lines, wins):
    """Predict base_cha for held-out windows from a FROZEN table, up to one constant.

    For each window: pred = c0 XOR hidelta[b] over its set bits b that the table
    knows; r = base_cha_meas XOR pred. Bits the table does NOT know (e.g. 38 for
    HDM) are collected per window; the one-constant model is only meaningful if
    every window sets the same unknown bits, so that is checked and reported.
    """
    c0, hi = read_map_table(map_lines)
    if c0 is None:
        raise SystemExit("hold-out needs a map with a fitted c0")
    rows, patterns = [], set()
    for w, meas in wins:
        pred, unknown = c0, []
        for i in range(NVAR - 1):
            if w >> i & 1:
                b = WIN_SHIFT + i
                if b in hi:
                    pred ^= hi[b]
                else:
                    unknown.append(b)
        patterns.add(tuple(unknown))
        rows.append({"win_id": w, "base_cha_meas": meas, "pred_lo_hi": pred,
                     "r_win": meas ^ pred, "unknown": unknown})
    mixed = len(patterns) > 1
    # The constant is the MAJORITY residue; agreement is counted against it so a
    # single broken window reads as 15/16, not 0/16.
    from collections import Counter
    const = Counter(r["r_win"] for r in rows).most_common(1)[0][0] if rows else None
    for r in rows:
        r["agree"] = int(r["r_win"] == const and not mixed)
    return {"rows": rows, "n": len(rows), "n_agree": sum(r["agree"] for r in rows),
            "const": const, "mixed_unknown": mixed,
            "unknown_bits": sorted(set(b for p in patterns for b in p))}


def write_holdout_csv(path, h):
    with open(path, "w") as f:
        f.write("node,win_id,base_cha_meas,pred_lo_hi,r_win,hdm_const,agree\n")
        for r in h["rows"]:
            f.write("%s,%d,%d,%d,%d,%s,%d\n" % (
                r.get("node", ""), r["win_id"], r["base_cha_meas"], r["pred_lo_hi"],
                r["r_win"], "" if h["const"] is None else h["const"], r["agree"]))


def render(f, r):
    f.write("# fit %s: %d windows, residual %d%s\n" %
            (r["label"], r["n"], r["residual"],
             ", INCONSISTENT (no linear model fits)" if r["inconsistent"] else ""))
    f.write("%s c0 %d\n" % (r["label"], r["sol"][0]))
    for i in range(1, NVAR):
        if i in r["pivots"]:
            f.write("%s hidelta %d %d\n" % (r["label"], WIN_SHIFT + i - 1, r["sol"][i]))
    f.write("%s residual %d %d\n" % (r["label"], r["residual"], r["n"]))
    if r["unidentifiable"]:
        f.write("# %s unidentifiable (never varied over the covered windows): %s\n" %
                (r["label"], " ".join(var_name(v) for v in r["unidentifiable"])))
    if r["aliased"]:
        f.write("# %s aliased with c0 (set in EVERY covered window): %s\n" %
                (r["label"], " ".join(var_name(v) for v in r["aliased"])))
    for w, meas, pred in r["bad"]:
        f.write("# %s residual win %d measured %s fitted %s\n" %
                (r["label"], w, meas, pred))


def selftest():
    """Synthesise a linear table, recover it, then break one window on purpose.

    The second half is the part that matters: a fitter that silently absorbs a
    non-linear window into the free variables would pass the first half and
    still be useless, because the whole verdict this script produces is the
    residual count.
    """
    truth_c0 = 3
    truth = {30: 5, 31: 14, 32: 9, 33: 21, 34: 6, 35: 11, 36: 2, 37: 14}
    wins = []
    for w in range(256):
        v = truth_c0
        for b, d in truth.items():
            if w >> (b - WIN_SHIFT) & 1:
                v ^= d
        wins.append((w, v))
    r = fit(wins, "self")
    assert r["residual"] == 0, "clean linear table did not fit: %r" % r["residual"]
    assert r["sol"][0] == truth_c0, "c0 wrong: %r" % r["sol"][0]
    for b, d in truth.items():
        got = r["sol"][b - WIN_SHIFT + 1]
        assert got == d, "hi_delta[%d] = %r, want %d" % (b, got, d)

    # Bits above 37 never vary here, so they must come back WITHOUT a pivot --
    # i.e. never written to hi_delta.txt, so the C side returns -1 for a PA
    # that sets one instead of extrapolating.
    for b in range(38, 64):
        assert (b - WIN_SHIFT + 1) not in r["pivots"], \
            "bit %d never varied but got a pivot" % b

    # Now break one window. One flipped output bit in one window is exactly the
    # smallest non-linearity the census could see.
    broken = list(wins)
    broken[100] = (broken[100][0], broken[100][1] ^ 1)
    r2 = fit(broken, "self_broken")
    assert r2["residual"] > 0, "a non-linear window was absorbed instead of reported"

    # And a table with only two windows must NOT claim to know eight bits.
    r3 = fit(wins[:2], "self_sparse")
    assert len(r3["unidentifiable"]) > 20, "a 2-window fit claimed too much"
    # --- hold-out: predict 16 "HDM" windows (bit 38 set) from a DRAM-only table.
    # Truth has hi_delta[38] = 11; the DRAM table does not know bit 38, so the
    # prediction must come out equal to truth up to ONE shared constant (= 11 ^ 0).
    truth38 = dict(truth); truth38[38] = 11
    hdm = []
    for w in range(0x102, 0x112):
        v = truth_c0
        for b, d in truth38.items():
            if w >> (b - WIN_SHIFT) & 1:
                v ^= d
        hdm.append((w, v))
    dram_lines = ["c0 %d" % truth_c0] + ["hidelta %d %d" % (b, d) for b, d in truth.items()]
    h = holdout(dram_lines, hdm)
    assert h["n_agree"] == 16 and h["n"] == 16, "clean hold-out did not agree: %r" % h
    assert h["const"] == 11, "hdm_const %r, want 11" % h["const"]
    assert h["unknown_bits"] == [38], "unknown bits %r" % h["unknown_bits"]
    # Break one window: the constant must stop being shared.
    hdm_bad = list(hdm); hdm_bad[5] = (hdm_bad[5][0], hdm_bad[5][1] ^ 2)
    h2 = holdout(dram_lines, hdm_bad)
    assert h2["n_agree"] == 15, "a broken window was not reported: %r" % h2
    # Windows whose UNKNOWN-bit pattern differs cannot share one constant.
    h3 = holdout(dram_lines, hdm + [(0x002, truth_c0 ^ truth[31])])
    assert h3["mixed_unknown"], "mixed unknown-bit patterns were not flagged"
    # --mask: a 5-bit table masked to 4 bits fits with the top bit dropped.
    masked = [(w, v & 0xF) for w, v in wins]
    rm = fit(masked, "masked")
    assert rm["residual"] == 0 and all(x < 16 for x in rm["sol"]), "mask fit broke"

    print("fit_hi_delta selftest: OK "
          "(recovered c0 + 8 hi_delta entries from 256 windows; "
          "residual %d clean / %d broken; sparse fit reported %d "
          "unidentifiable variables)" %
          (r["residual"], r2["residual"], len(r3["unidentifiable"])))
    return 0


def main():
    ap = argparse.ArgumentParser(description=__doc__,
                                 formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--windows", help="csv/windows.csv from cha_hash_verify")
    ap.add_argument("--out", help="where to write hi_delta.txt")
    ap.add_argument("--map-in", help="addr_map.txt the low delta table came from")
    ap.add_argument("--map-out", help="write that map back out WITH the fitted high table")
    ap.add_argument("--holdout-node", help="node whose windows are PREDICTED from "
                    "--map-in (up to one constant) before being merged into the fit")
    ap.add_argument("--holdout-out", help="where to write holdout.csv")
    ap.add_argument("--mask", type=lambda s: int(s, 0), default=None,
                    help="AND base_cha with this before fitting (0xf on an SNC-on rig: "
                    "bit 4 is a node constant there, not an address function)")
    ap.add_argument("--selftest", action="store_true")
    a = ap.parse_args()
    if a.selftest:
        return selftest()
    if not a.windows:
        ap.error("--windows is required (or --selftest)")

    per_node = {}
    allw = []
    for row in csv.DictReader(open(a.windows)):
        if int(row["localized"]) != 1 or int(row["base_cha"]) < 0:
            continue
        w, b = int(row["win_id"]), int(row["base_cha"])
        if a.mask is not None:
            b &= a.mask
        per_node.setdefault(row["node"], []).append((w, b))
        allw.append((w, b))
    if not allw:
        print("no localized windows in %s" % a.windows, file=sys.stderr)
        return 1

    h = None
    if a.holdout_node is not None:
        if not a.map_in:
            ap.error("--holdout-node needs --map-in")
        held = per_node.get(a.holdout_node, [])
        if not held:
            print("no localized windows for hold-out node %s" % a.holdout_node, file=sys.stderr)
            return 1
        h = holdout(list(open(a.map_in)), held)
        for r in h["rows"]:
            r["node"] = a.holdout_node
        if a.holdout_out:
            write_holdout_csv(a.holdout_out, h)
        print("holdout node %s: %d/%d windows agree on const %s (unknown bits %s%s)" %
              (a.holdout_node, h["n_agree"], h["n"], h["const"], h["unknown_bits"],
               ", MIXED unknown-bit patterns" if h["mixed_unknown"] else ""))

    fits = [fit(v, "node%s" % k) for k, v in sorted(per_node.items())]
    fits.append(fit(allw, "all"))

    out = open(a.out, "w") if a.out else sys.stdout
    out.write("# hi_delta -- GF(2) fit of base_cha(win) over the covered 1 GiB "
              "windows\n")
    out.write("# base_cha(win) = c0 XOR ( XOR hidelta[b] over the set bits b of "
              "pa, b >= 30 )\n")
    for r in fits:
        render(out, r)
    if h is not None:
        out.write("holdout %d %d const %s\n" % (h["n_agree"], h["n"], h["const"]))
    if a.out:
        out.close()

    for r in fits:
        print("%-8s %4d windows  residual %d  unidentifiable %d" %
              (r["label"], r["n"], r["residual"], len(r["unidentifiable"])))
    combined = fits[-1]

    if a.map_out:
        if not a.map_in:
            ap.error("--map-out needs --map-in")
        # Only the COMBINED fit is written. A per-node fit is the wrong thing
        # to ship: node 1's windows all set PA[37], so that bit is aliased with
        # c0 there and the file would refuse every node-1 address. The combined
        # fit is also the one whose residual answers the question -- if it is
        # nonzero the high table is not a model and must not be published, so
        # this refuses rather than writing a table that does not reproduce its
        # own input.
        if combined["residual"] != 0:
            print("refusing --map-out: combined fit has %d residual window(s); "
                  "the high bits are not XOR-linear over the covered range"
                  % combined["residual"], file=sys.stderr)
            return 1
        kept = [ln for ln in open(a.map_in)
                if not ln.startswith(("hidelta", "c0 ", "hi_windows", "hi_residual"))]
        with open(a.map_out, "w") as f:
            f.writelines(kept)
            f.write("c0 %d\n" % combined["sol"][0])
            f.write("hi_windows %d\n" % combined["n"])
            f.write("hi_residual %d\n" % combined["residual"])
            for i in range(1, NVAR):
                if i in combined["pivots"]:
                    f.write("hidelta %d %d\n" % (WIN_SHIFT + i - 1, combined["sol"][i]))
        print("wrote %s (c0 %d, %d hidelta entries, %d windows, residual %d)" %
              (a.map_out, combined["sol"][0],
               len([i for i in combined["pivots"] if i]), combined["n"],
               combined["residual"]))
    return 0 if combined["residual"] == 0 else 0   # a residual is a RESULT, not an error


if __name__ == "__main__":
    sys.exit(main())
