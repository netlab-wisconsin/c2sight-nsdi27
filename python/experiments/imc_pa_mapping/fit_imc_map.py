#!/usr/bin/env python3
"""Fit PA -> imc_box over GF(2), validate it on a HOLDOUT window, and rebuild
the reachability table.

doc/specs/done/2026-08-27-imc-pa-mapping-ds.zh.md sections 3.5 and 5.2. The probe
measures; this script does the arithmetic that must not touch hardware:

  step 3  composition -- is the single-bit delta table actually a GF(2) model?
  step 4  interleave  -- if it is not, do modulo/division candidates fit?
  step 5  lookup      -- if nothing fits, keep the per-PA table and stop
                        guessing at a formula.

THE FIT IS OVER BOX-INDEX BITS. `imc_box` is a small integer, so the model is
one GF(2) system per bit of it:

    bit_k(box(pa)) = c_k  XOR  ( XOR over the set bits b of pa )  d_k[b]

solved by elimination over the measured (pa, imc_box) pairs in
`addr_imc_map.csv`. Solving per bit rather than per box is what makes the model
linear-algebraic at all: XOR on the box INDEX is only meaningful bitwise.

TWO THINGS THIS DELIBERATELY REFUSES TO DO, both inherited from
python/experiments/cha_hash_verify/fit_hi_delta.py, and for the same reasons:

  * EXTRAPOLATE. A PA bit that never varies across the measured lines is a free
    variable of the elimination. It is reported as unidentifiable and written
    as no `delta` entry at all, so a consumer that meets a PA setting that bit
    gets `unknown` instead of a plausible guess.
  * HIDE A PER-WINDOW CONSTANT. The fit runs per window AND over the union.
    "each window fits, the union does not" is a real shape -- it means the
    high bits carry something the low table cannot express -- and it is only
    visible by comparing the residuals.

G_MODEL_HOLDOUT (ds section 5.2): the accuracy bar is on a window that did NOT
train the model. A model scored on its own training lines is not evidence.

Usage:
    fit_imc_map.py <run_dir>                 # writes <run_dir>/imc_model.json
    fit_imc_map.py <run_dir> --holdout 2     # force which window is held out
    fit_imc_map.py --selftest
"""

import argparse
import csv
import json
import os
import sys
from collections import defaultdict

HOLDOUT_MIN = 0.99      # ds section 5.2 G_MODEL_HOLDOUT
NBIT = 64


# --------------------------------------------------------------- GF(2) fit --

def solve_gf2(rows, nvar):
    """Gaussian elimination over GF(2).

    `rows` is a list of (mask, rhs): mask is an int whose bit i means variable i
    appears in that equation, rhs is 0/1. Returns (solution, pivots, residual):

      solution  int bitmask, bit i = value of variable i (free vars = 0)
      pivots    set of variable indices that were pivots (i.e. IDENTIFIED)
      residual  equations the solution cannot reproduce

    A free variable is NOT an error -- it means the data never varied it. The
    caller must report it as unidentifiable, never solve it to 0 and use it.
    """
    work = [(m, r) for (m, r) in rows]
    pivot_of = {}
    for var in range(nvar):
        pr = None
        for i, (m, _r) in enumerate(work):
            if i in pivot_of.values():
                continue
            if (m >> var) & 1:
                pr = i
                break
        if pr is None:
            continue
        pivot_of[var] = pr
        pm, prr = work[pr]
        for i, (m, r) in enumerate(work):
            if i != pr and ((m >> var) & 1):
                work[i] = (m ^ pm, r ^ prr)

    sol = 0
    for var, ri in sorted(pivot_of.items(), reverse=True):
        m, r = work[ri]
        acc = r
        mm = m & ~(1 << var)
        while mm:
            b = mm & -mm
            i = b.bit_length() - 1
            acc ^= (sol >> i) & 1
            mm ^= b
        if acc:
            sol |= (1 << var)

    residual = 0
    for m, r in rows:
        acc = 0
        mm = m
        while mm:
            b = mm & -mm
            i = b.bit_length() - 1
            acc ^= (sol >> i) & 1
            mm ^= b
        if acc != r:
            residual += 1
    return sol, set(pivot_of.keys()), residual


def fit_low_table(rows, bit_lo, bit_hi, nbits_box, nwin):
    """Fit ONE shared PA[bit_lo..bit_hi] table plus a PER-WINDOW constant.

    `rows` is a list of (window_index, pa, imc_box). Variables, per bit k of the
    box index: one constant per window, then one per PA bit. Every equation
    carries exactly one window constant, so the shared table is fitted across
    all training windows at once while each window keeps its own offset.

    WHY THE CONSTANT IS PER WINDOW AND THE HIGH BITS ARE NOT VARIABLES. A 1 GiB
    hugepage pins PA[63:30], so within a window the high bits contribute a fixed
    offset and nothing else. Fitting them as individual variables needs windows
    that vary them one at a time; four hugepages vary five high bits together,
    so no individual high bit is identifiable and a fit that pretended otherwise
    would return `unknown` for every address. The per-window constant is the
    honest form of the same model, and it is the form the cross-window holdout
    below actually tests.
    """
    nvar = nwin + (bit_hi - bit_lo + 1)
    bits = []
    residual = 0
    for k in range(nbits_box):
        eqs = []
        for w, pa, box in rows:
            mask = 1 << w
            for i in range(bit_lo, bit_hi + 1):
                if (pa >> i) & 1:
                    mask |= 1 << (nwin + i - bit_lo)
            eqs.append((mask, (box >> k) & 1))
        sol, piv, res = solve_gf2(eqs, nvar)
        residual += res
        delta = {}
        unident = []
        for i in range(bit_lo, bit_hi + 1):
            v = nwin + i - bit_lo
            if v in piv:
                if (sol >> v) & 1:
                    delta[str(i)] = 1
            elif any((pa >> i) & 1 for _w, pa, _b in rows):
                # Never varied in the training data: identifying it would be a
                # guess, so it is reported and predict() refuses on it.
                unident.append(i)
        bits.append({
            "const": [(sol >> w) & 1 for w in range(nwin)],
            "delta": delta,
            "unidentified": unident,
        })
    return {"bits": bits, "bit_lo": bit_lo, "bit_hi": bit_hi,
            "nbits_box": nbits_box, "nwin": nwin,
            "train_residual": residual, "train_n": len(rows)}


def low_xor(bitmodel, pa):
    """XOR of the table over @pa's set bits, or None on an unidentified bit."""
    for b in bitmodel["unidentified"]:
        if (pa >> b) & 1:
            return None
    acc = 0
    for b_s in bitmodel["delta"]:
        if (pa >> int(b_s)) & 1:
            acc ^= 1
    return acc


def predict(model, pa, win=0, const=None):
    """Predict imc_box for @pa.

    @const overrides the fitted per-window constants -- that is how a HOLDOUT
    window is predicted: the shared table comes from the training windows and
    the one constant is re-derived from a single seed line of the held-out
    window (see derive_const). Returns None when a needed PA bit was never
    identified, which must be reported as `unknown`, NOT as a wrong answer."""
    box = 0
    for k, m in enumerate(model["bits"]):
        x = low_xor(m, pa)
        if x is None:
            return None
        c = m["const"][win] if const is None else const[k]
        box |= ((c ^ x) & 1) << k
    return box


def derive_const(model, pa, box):
    """The per-window constant implied by ONE measured (pa, box) line."""
    out = []
    for k, m in enumerate(model["bits"]):
        x = low_xor(m, pa)
        if x is None:
            return None
        out.append(((box >> k) & 1) ^ x)
    return out


def score(model, samples, win=0, const=None):
    """-> (correct, answered, unknown). `unknown` is never counted as wrong."""
    ok = n = unknown = 0
    for pa, box in samples:
        p = predict(model, pa, win=win, const=const)
        if p is None:
            unknown += 1
            continue
        n += 1
        ok += (p == box)
    return ok, n, unknown


# ------------------------------------------------------------ interleave ----

def fit_interleave(samples, nbox):
    """ds section 3.5 step 4: does a plain PA[hi:lo] % nbox reproduce the data?

    Tried only when the GF(2) fit fails, and reported with its own accuracy so
    a partial match cannot be mistaken for a model."""
    best = None
    for lo in range(6, 20):
        for width in range(1, 14):
            hi = lo + width - 1
            if hi > 30:
                continue
            ok = 0
            for pa, box in samples:
                if ((pa >> lo) & ((1 << width) - 1)) % nbox == box:
                    ok += 1
            acc = ok / len(samples) if samples else 0.0
            if best is None or acc > best["accuracy"]:
                best = {"name": "modulo", "lo": lo, "hi": hi,
                        "nbox": nbox, "accuracy": acc}
    return best


# ----------------------------------------------------------------- driver ---

def load_map_csv(path):
    """(window_id, socket-agnostic) -> list of (pa, imc_box), verified only."""
    per_win = defaultdict(list)
    meta = {}
    with open(path, newline="") as f:
        for row in csv.DictReader(f):
            if row["verified"] != "1":
                continue
            box = int(row["imc_box"])
            if box < 0:
                continue
            w = int(row["window_id"])
            per_win[w].append((int(row["pa"], 16), box))
            meta.setdefault(w, row["mapping_epoch"])
    return per_win, meta


def reachability_from_result(path):
    """count[socket][cha][imc_box] straight from result.csv, so the table can
    be rebuilt without re-running the probe."""
    tab = defaultdict(int)
    if not os.path.exists(path):
        return tab
    with open(path, newline="") as f:
        for row in csv.DictReader(f):
            if row["phase"] != "B" or int(row["gate_flags"], 16) != 0:
                continue
            box = int(row["dominant_box"])
            if box < 0:
                continue
            tab[(int(row["socket"]), int(row["cha_pred"]), box)] += 1
    return tab


def run(run_dir, holdout):
    map_csv = os.path.join(run_dir, "addr_imc_map.csv")
    per_win, meta = load_map_csv(map_csv)
    if not per_win:
        print("no verified lines in %s" % map_csv, file=sys.stderr)
        return 1

    boxes = sorted({b for s in per_win.values() for _, b in s})
    nbits_box = max(1, max(boxes).bit_length())
    wins = sorted(per_win)
    if holdout is None:
        holdout = wins[-1] if len(wins) > 1 else None

    out = {
        "mapping_epoch": meta.get(wins[0], ""),
        "boxes_seen": boxes,
        "windows": wins,
        "holdout_window": holdout,
        "per_window": {},
    }

    # --- per window: the low table alone, with a within-window holdout ------
    for w in wins:
        s = per_win[w]
        m = fit_low_table([(0, pa, b) for pa, b in s], 6, 29, nbits_box, 1)
        ok, n, unk = score(m, s)
        # A model scored on its own training lines proves only that it is
        # consistent. Split the window's lines and score the half that did not
        # train it -- inside one window that is a real generalisation test.
        cut = len(s) // 2
        hm = fit_low_table([(0, pa, b) for pa, b in s[:cut]], 6, 29, nbits_box, 1)
        hok, hn, hunk = score(hm, s[cut:])
        out["per_window"][str(w)] = {
            "n": len(s), "model": m,
            "train_accuracy": (ok / n) if n else 0.0, "train_unknown": unk,
            "split_holdout": {"n": hn, "unknown": hunk,
                              "accuracy": (hok / hn) if hn else 0.0},
        }

    # --- shared: ONE low table over every window, plus a per-window constant -
    rows = [(wins.index(w), pa, b) for w in wins for pa, b in per_win[w]]
    shared = fit_low_table(rows, 6, 29, nbits_box, len(wins))
    sok = sn = sunk = 0
    for i, w in enumerate(wins):
        a, b_, c_ = score(shared, per_win[w], win=i)
        sok += a; sn += b_; sunk += c_
    out["shared"] = {
        "model": shared, "n": len(rows),
        "train_accuracy": (sok / sn) if sn else 0.0, "train_unknown": sunk,
        "table_is_window_invariant": bool(shared["train_residual"] == 0),
    }

    # --- G_MODEL_HOLDOUT: the cross-window test the gate actually names -----
    #
    # Train the shared low table on every window BUT the holdout, then predict
    # the holdout window from that table plus ONE seed line of its own -- the
    # window constant is the only thing the holdout is allowed to contribute.
    # This is the statement worth testing: "the low table transfers to a window
    # it was not fitted on".
    if holdout is not None and len(wins) > 1:
        tw = [w for w in wins if w != holdout]
        trows = [(tw.index(w), pa, b) for w in tw for pa, b in per_win[w]]
        tm = fit_low_table(trows, 6, 29, nbits_box, len(tw))
        hs = per_win[holdout]
        seed_pa, seed_box = hs[0]
        const = derive_const(tm, seed_pa, seed_box)
        if const is None:
            out["holdout"] = {"testable": False,
                              "why": "the seed line sets a PA bit the training "
                                     "windows never identified"}
        else:
            hok, hn, hunk = score(tm, hs[1:], const=const)
            acc = (hok / hn) if hn else 0.0
            out["holdout"] = {
                "testable": True,
                "train_windows": tw, "test_window": holdout,
                "seed_pa": hex(seed_pa), "n": hn, "unknown": hunk,
                "accuracy": acc,
                "passed": bool(acc >= HOLDOUT_MIN and hn > 0),
            }
    else:
        out["holdout"] = {"testable": False,
                          "why": "fewer than two windows in the run"}

    ok_gate = out["holdout"].get("passed", False)
    if ok_gate:
        out["model_verdict"] = "gf2_xor"
    elif not out["holdout"].get("testable", False):
        out["model_verdict"] = "gf2_xor_untested"
    else:
        # ds section 3.5 step 4/5: withdraw the formula, try interleave, and
        # fall back to the per-PA table if that fails too.
        allsamp = [x for w in wins for x in per_win[w]]
        out["interleave"] = fit_interleave(allsamp, len(boxes))
        out["model_verdict"] = "empirical_lookup"

    # --- the human-readable form of the table -------------------------------
    if shared["train_residual"] == 0:
        terms = []
        for k, m in enumerate(shared["bits"]):
            bits_k = sorted(int(b) for b in m["delta"])
            terms.append({"box_bit": k, "pa_bits": bits_k})
        out["formula"] = {
            "note": "imc_box = sum_k 2^k * (const_k(window) XOR "
                    "XOR_{b in pa_bits_k} PA[b])",
            "terms": terms,
        }

    tab = reachability_from_result(os.path.join(run_dir, "result.csv"))
    out["reachability"] = [
        {"socket": s, "cha": c, "imc_box": b, "n": n}
        for (s, c, b), n in sorted(tab.items())
    ]
    # Question 3 of ds section 1, answered straight from the census.
    per_cha = defaultdict(set)
    for (s, c, b) in tab:
        per_cha[(s, c)].add(b)
    if per_cha:
        widths = sorted({len(v) for v in per_cha.values()})
        out["cha_imc_coupling"] = {
            "boxes_per_cha_min": widths[0],
            "boxes_per_cha_max": widths[-1],
            "n_boxes": len(boxes),
            "verdict": "bound_1to1" if widths[-1] == 1 else
                       ("independent" if widths[0] == len(boxes) else "partial"),
            "reachable_sets": sorted({tuple(sorted(v)) for v in per_cha.values()}),
        }

    dest = os.path.join(run_dir, "imc_model.json")
    with open(dest, "w") as f:
        json.dump(out, f, indent=2, sort_keys=True)
    print("wrote %s" % dest)
    print("  windows          %s" % wins)
    print("  boxes seen       %s" % boxes)
    for w in wins:
        d = out["per_window"][str(w)]
        h = d["split_holdout"]
        print("  win %-3d n=%-5d train_acc=%.4f residual=%d | split-holdout "
              "n=%d acc=%.4f unknown=%d"
              % (w, d["n"], d["train_accuracy"], d["model"]["train_residual"],
                 h["n"], h["accuracy"], h["unknown"]))
    print("  shared table     n=%d acc=%.4f residual=%d window_invariant=%s"
          % (out["shared"]["n"], out["shared"]["train_accuracy"],
             out["shared"]["model"]["train_residual"],
             out["shared"]["table_is_window_invariant"]))
    h = out["holdout"]
    if h.get("testable"):
        print("  G_MODEL_HOLDOUT  train %s -> win %s  n=%d acc=%.4f unknown=%d -> %s"
              % (h["train_windows"], h["test_window"], h["n"], h["accuracy"],
                 h["unknown"], "PASS" if h["passed"] else "FAIL"))
    else:
        print("  G_MODEL_HOLDOUT  NOT TESTABLE (%s)" % h.get("why", ""))
    if "formula" in out:
        for t in out["formula"]["terms"]:
            # A bit with NO PA terms is constant within a window -- on a
            # machine with half its channels unpopulated the low box-index bit
            # is exactly that, and printing a bare "PA" would look like a bug.
            rhs = (" ^ ".join("PA[%d]" % b for b in t["pa_bits"])
                   if t["pa_bits"] else "(constant within a window)")
            print("  box bit %d        %s" % (t["box_bit"], rhs))
    if "interleave" in out:
        i = out["interleave"]
        print("  interleave       PA[%d:%d] %% %d  acc=%.4f"
              % (i["hi"], i["lo"], i["nbox"], i["accuracy"]))
    print("  verdict          %s" % out["model_verdict"])
    if "cha_imc_coupling" in out:
        c = out["cha_imc_coupling"]
        print("  cha x imc        %s (%d..%d of %d boxes per CHA); reachable sets %s"
              % (c["verdict"], c["boxes_per_cha_min"], c["boxes_per_cha_max"],
                 c["n_boxes"], c["reachable_sets"]))
    return 0


# --------------------------------------------------------------- selftest ---

def selftest():
    fails = []

    def check(c, msg):
        if not c:
            fails.append(msg)

    # A synthetic 4-box XOR interleave plus a per-window offset. This is the
    # shape the rig actually has: one low table, one constant per hugepage.
    def synth(pa, off=0):
        lo = ((pa >> 6) ^ (pa >> 8) ^ (pa >> 14)) & 1
        hi = ((pa >> 7) ^ (pa >> 12)) & 1
        return (lo | (hi << 1)) ^ off

    W = [0x40000000, 0x80000000, 0xC0000000]
    OFF = [0, 3, 1]
    per_win = {i: [(W[i] ^ (j * 64), synth(W[i] ^ (j * 64), OFF[i]))
                   for j in range(1, 400)] for i in range(3)}

    # One window fits exactly and generalises to lines it never saw.
    m0 = fit_low_table([(0, pa, b) for pa, b in per_win[0]], 6, 29, 2, 1)
    check(m0["train_residual"] == 0, "XOR data must fit with residual 0")
    ok, n, unk = score(m0, per_win[0])
    check(ok == n and unk == 0, "fitted model must reproduce its own data")
    fresh = [(W[0] ^ ((j * 64) + 0x100000), synth(W[0] ^ ((j * 64) + 0x100000), 0))
             for j in range(1, 200)]
    ok, n, _ = score(m0, fresh)
    check(ok == n, "XOR model must generalise to unseen lines of the window")

    # The SHARED fit recovers one table plus three constants, residual 0.
    rows = [(w, pa, b) for w in range(3) for pa, b in per_win[w]]
    sh = fit_low_table(rows, 6, 29, 2, 3)
    check(sh["train_residual"] == 0,
          "one shared table + per-window constants must fit, residual %d"
          % sh["train_residual"])
    for w in range(3):
        ok, n, _ = score(sh, per_win[w], win=w)
        check(ok == n, "shared table must reproduce window %d" % w)

    # THE CROSS-WINDOW HOLDOUT: train on windows 0 and 1, seed the constant
    # from ONE line of window 2, predict the rest of window 2.
    trows = [(w, pa, b) for w in range(2) for pa, b in per_win[w]]
    tm = fit_low_table(trows, 6, 29, 2, 2)
    seed_pa, seed_box = per_win[2][0]
    const = derive_const(tm, seed_pa, seed_box)
    check(const is not None, "the seed line must be answerable")
    ok, n, unk = score(tm, per_win[2][1:], const=const)
    check(n > 0 and ok == n and unk == 0,
          "a transferable table must score 1.0 on a held-out window (%d/%d, %d unknown)"
          % (ok, n, unk))

    # A window whose table is DIFFERENT must fail that holdout, not pass it by
    # absorbing the difference into the constant.
    odd = [(W[2] ^ (j * 64), (((W[2] ^ (j * 64)) >> 9) & 3)) for j in range(1, 400)]
    const2 = derive_const(tm, odd[0][0], odd[0][1])
    ok, n, _ = score(tm, odd[1:], const=const2)
    check(n > 0 and ok < 0.99 * n,
          "a window with a different table must FAIL the holdout (%d/%d)" % (ok, n))

    # NON-linear data must NOT fit: residual > 0 is the whole point.
    def nonlin(pa):
        return ((pa >> 6) & 3) if ((pa >> 20) & 1) else (((pa >> 8) + 1) & 3)
    ns = [(0, 0x40000000 ^ (j * 64) ^ ((j % 3) << 20),
           nonlin(0x40000000 ^ (j * 64) ^ ((j % 3) << 20))) for j in range(1, 800)]
    nm = fit_low_table(ns, 6, 29, 2, 1)
    check(nm["train_residual"] > 0, "a non-XOR mapping must leave a residual")

    # A bit that never varies is UNIDENTIFIABLE, and predict() must refuse on it
    # rather than fold it into the constant.
    fixed = [(0, 0x40000000 | (1 << 25) | (j * 64), synth(0x40000000 | (1 << 25) | (j * 64)))
             for j in range(1, 300)]
    fm = fit_low_table(fixed, 6, 29, 2, 1)
    check(any(25 in b["unidentified"] for b in fm["bits"]),
          "a constant-1 bit is not identifiable from these equations")
    check(predict(fm, 0x40000000 | (1 << 25) | 64) is None,
          "an unidentified set bit must yield None, not a guess")

    # solve_gf2 on an inconsistent system reports the residual, not a lie.
    sol, piv, res = solve_gf2([(0b11, 0), (0b11, 1)], 2)
    check(res == 1, "inconsistent equations must leave residual 1, got %d" % res)

    if fails:
        for f in fails:
            print("FAIL: %s" % f, file=sys.stderr)
        return 1
    print("fit_imc_map selftest: all checks passed")
    return 0


def main():
    ap = argparse.ArgumentParser(description=__doc__,
                                 formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("run_dir", nargs="?", help="log/imc_pa_mapping/<stamp>")
    ap.add_argument("--holdout", type=int, default=None,
                    help="window_id to hold out of the fit (default: the last)")
    ap.add_argument("--selftest", action="store_true")
    a = ap.parse_args()
    if a.selftest:
        return selftest()
    if not a.run_dir:
        ap.error("run_dir is required unless --selftest")
    return run(a.run_dir, a.holdout)


if __name__ == "__main__":
    sys.exit(main())
