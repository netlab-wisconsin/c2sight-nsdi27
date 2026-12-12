#!/usr/bin/env python3
"""Score a cha_hash_verify run against the gates and hypotheses it was designed with.

doc/specs/2026-08-22-cha-hash-verify-ds.zh.md sections 5 (V1-V5) and 6 (H1-H6).
The design doc wrote every criterion down BEFORE the run; this reads the run's
CSVs and answers each one, so "the hash checks out" is a table with a line per
claim instead of a sentence.

Two rules it follows on purpose:

  * A gate and a hypothesis are different things. A gate (V*) asks whether the
    RUN is usable -- too many unlocalized lines and the numbers mean nothing.
    A hypothesis (H*) asks what the machine did. A failed gate makes the H rows
    unreadable, so it is reported first and separately.
  * `unlocalized` is never counted as a mismatch. A line the PMON argmax could
    not resolve is a line with no measurement, not a line that disagreed; the
    two are separate columns everywhere, and conflating them would let noise
    masquerade as a broken model (or, worse, hide a real one).

Usage:
    check_cha_hash_verify.py --run log/cha_hash_verify/<run> [--hi-delta <f>]
                             [--dev-csv <dev_vs_model.csv>]...
    check_cha_hash_verify.py --selftest
"""

import argparse
import csv
import os
import sys

V1_UNLOCALIZED_MAX = 0.01     # V1: <= 1 % of lines unlocalized
V3_COVERAGE_MIN = 0.90        # V3: >= 90 % of a node's windows covered
PHANTOM_FIRST = 32            # V2: any CHA id >= this is a finding


def read(path):
    if not os.path.exists(path):
        return []
    with open(path) as f:
        return list(csv.DictReader(f))


def frac(num, den):
    return (float(num) / den) if den else 0.0


def read_dev(paths):
    rows = []
    for p in paths or []:
        rows += read(p)
    return rows


def score(run, hi_delta_path=None, dev_paths=None):
    """Returns (gates, hypotheses, facts) -- each a list of (id, ok, text)."""
    wins = read(os.path.join(run, "csv", "windows.csv"))
    rnd = read(os.path.join(run, "csv", "random.csv"))
    req = read(os.path.join(run, "csv", "requester.csv"))
    home = read(os.path.join(run, "csv", "requester_home.csv"))

    gates, hyps, facts = [], [], []

    # ---- V1: localization rate, over every arm that hammers a line ---------
    unloc = tot = 0
    for rows in (wins, rnd):
        for r in rows:
            tot += 1
            unloc += int(r["localized"]) == 0
    for r in req:
        for c in ("cha_s0", "cha_s1"):
            tot += 1
            unloc += int(r[c]) < 0
    gates.append(("V1", frac(unloc, tot) <= V1_UNLOCALIZED_MAX,
                  "unlocalized %d / %d = %.3f %% (gate <= %.0f %%)" %
                  (unloc, tot, 100 * frac(unloc, tot), 100 * V1_UNLOCALIZED_MAX)))

    # ---- V2: phantom CHAs -------------------------------------------------
    phantom = [r["pa"] for r in rnd
               if int(r["localized"]) and int(r["cha_meas"]) >= PHANTOM_FIRST]
    phantom += [("win %s" % r["win_id"]) for r in wins
                if int(r["localized"]) and int(r["cha_meas"]) >= PHANTOM_FIRST]
    gates.append(("V2", True,      # never a pass/fail, always a report
                  "CHA >= %d seen on %d line(s)%s" %
                  (PHANTOM_FIRST, len(phantom),
                   (": " + ", ".join(phantom[:5])) if phantom else "")))

    # ---- V3: window coverage ----------------------------------------------
    # The denominator is the node's own PA span in 1 GiB units, taken from the
    # windows the run actually saw: min..max of that node's win_id. It is a
    # LOWER bound on the node's true span, so the coverage it reports is an
    # upper bound -- stated here rather than left for the reader to assume.
    per_node = {}
    for r in wins:
        per_node.setdefault(r["node"], []).append(int(r["win_id"]))
    for node, ws in sorted(per_node.items()):
        span = max(ws) - min(ws) + 1
        cov = frac(len(ws), span)
        gates.append(("V3.n%s" % node, cov >= V3_COVERAGE_MIN,
                      "node %s covered %d of %d windows in span %d..%d = %.1f %% "
                      "(gate >= %.0f %%)" %
                      (node, len(ws), span, min(ws), max(ws), 100 * cov,
                       100 * V3_COVERAGE_MIN)))

    # ---- V4: every mismatch was re-measured -------------------------------
    bad_reps = [r for r in rnd if int(r["mismatch"]) and int(r["reps"]) < 2]
    gates.append(("V4", not bad_reps,
                  "%d mismatch(es) recorded, %d of them on a single hammer "
                  "(gate: 0)" % (sum(int(r["mismatch"]) for r in rnd),
                                 len(bad_reps))))

    # ---- H1: the low delta table predicts every random line ---------------
    mism = sum(int(r["mismatch"]) for r in rnd)
    loc = sum(int(r["localized"]) for r in rnd)
    hyps.append(("H1", mism == 0,
                 "predict-then-measure: %d mismatch in %d localized line(s) "
                 "across %d window(s)" %
                 (mism, loc, len({r["win_id"] for r in rnd}))))

    # ---- H2 / H2': the high table ----------------------------------------
    if hi_delta_path and os.path.exists(hi_delta_path):
        res = {}
        for ln in open(hi_delta_path):
            p = ln.split()
            if len(p) == 4 and p[1] == "residual":
                res[p[0]] = (int(p[2]), int(p[3]))
        allr = res.get("all")
        pern = {k: v for k, v in res.items() if k.startswith("node")}
        if allr:
            hyps.append(("H2", allr[0] == 0,
                         "combined GF(2) fit over %d windows: residual %d" %
                         (allr[1], allr[0])))
            split_ok = all(v[0] == 0 for v in pern.values())
            hyps.append(("H2'", True,
                         "per-node fits: %s -- %s" %
                         (", ".join("%s residual %d/%d" % (k, v[0], v[1])
                                    for k, v in sorted(pern.items())),
                          "no per-socket constant (the combined fit closes too)"
                          if allr[0] == 0 and split_ok else
                          "SPLIT: each node fits but the union does not, i.e. "
                          "one constant per memory range")))
    else:
        hyps.append(("H2", None, "no hi_delta.txt given -- run fit_hi_delta.py"))

    # ---- H3: both sockets apply the same function ------------------------
    both = [r for r in req if int(r["cha_s0"]) >= 0 and int(r["cha_s1"]) >= 0]
    same = sum(int(r["same_host"]) for r in both)
    hyps.append(("H3", bool(both) and same == len(both),
                 "requester-side CHA agrees on %d of %d line(s) resolved from "
                 "both sockets" % (same, len(both))))

    # ---- H4: the device arm (tier 2, may be absent) ----------------------
    # Its rows come from dev_arm_vs_model.py, not from requester.csv: the
    # device measurement is cha_hash_probe's, and scoring it against the model
    # is a separate step. cha_dev in requester.csv stays empty in a host-only
    # run and is not filled with -1 -- an absent measurement is not a failed one.
    dev = read_dev(dev_paths)
    dloc = [r for r in dev if int(r["localized"])]
    dmatch = sum(int(r["match"]) for r in dev)
    hyps.append(("H4", None if not dev else bool(dloc and dmatch == len(dloc)),
                 "device requester arm: %d of %d localized line(s) match the "
                 "model across %d window(s)" %
                 (dmatch, len(dloc), len({r["win_id"] for r in dev}))
                 if dev else "device requester arm: not run (needs the FPGA)"))

    # ---- H5: nothing lands on a phantom slice ----------------------------
    hyps.append(("H5", not phantom,
                 "%d line(s) on CHA >= %d" % (len(phantom), PHANTOM_FIRST)))

    # ---- facts worth carrying out of the run -----------------------------
    if wins:
        bases = [int(r["base_cha"]) for r in wins if int(r["localized"])]
        facts.append(("base_cha range", None,
                      "%d .. %d over %d windows%s" %
                      (min(bases), max(bases), len(bases),
                       " -- bit 4 of the slice id is never set by a PA bit "
                       "above 29" if max(bases) < 16 else "")))
    hsame = sum(int(r["same_home"]) for r in home) if home else 0
    if home:
        facts.append(("home CHA requester-invariance", hsame == len(home),
                      "the home slice agreed between the two requesters on "
                      "%d of %d line(s)" % (hsame, len(home))))
    return gates, hyps, facts


def render(gates, hyps, facts):
    bad = 0
    for title, rows in (("GATES (is the run usable?)", gates),
                        ("HYPOTHESES (what did the machine do?)", hyps),
                        ("FACTS", facts)):
        print("\n== %s ==" % title)
        for name, ok, text in rows:
            mark = "  ?  " if ok is None else (" PASS" if ok else " FAIL")
            if ok is False:
                bad += 1
            print("%-6s %s  %s" % (name, mark, text))
    print("\nverdict: %s" % ("ALL PASS" if bad == 0 else "%d FAILED" % bad))
    return bad


def selftest():
    import tempfile
    d = tempfile.mkdtemp()
    os.makedirs(os.path.join(d, "csv"))

    def w(name, hdr, rows):
        with open(os.path.join(d, "csv", name), "w") as f:
            f.write(hdr + "\n")
            for r in rows:
                f.write(",".join(str(x) for x in r) + "\n")

    # A clean run: 4 windows, 8 random lines, 2 requester lines, no mismatch.
    w("windows.csv",
      "node,win_id,win_base_pa,probe_pa,cha_meas,margin_win,margin_runner,base_cha,localized",
      [(0, i, 0, 0, 3, 1500, 5, 3, 1) for i in range(4)])
    w("random.csv",
      "node,win_id,pa,cha_pred,cha_meas,margin_win,margin_runner,localized,mismatch,reps",
      [(0, i % 4, 0, 3, 3, 1500, 5, 1, 0, 1) for i in range(8)])
    w("requester.csv",
      "node,win_id,pa,cha_s0,cha_s1,cha_dev,m_s0,m_s1,m_dev,same_host,same_dev",
      [(0, 0, 0, 7, 7, "", 1500, 1500, "", 1, "")] * 2)
    w("requester_home.csv",
      "node,win_id,pa,home_sock,cha_home_from_s0,cha_home_from_s1,same_home",
      [(0, 0, 0, 0, 3, 3, 1)] * 2)
    g, h, f = score(d)
    assert all(ok is not False for _, ok, _ in g), g
    assert dict((n, ok) for n, ok, _ in h)["H1"] is True
    assert dict((n, ok) for n, ok, _ in h)["H3"] is True
    assert dict((n, ok) for n, ok, _ in h)["H5"] is True

    # One real mismatch measured on a single hammer must trip BOTH H1 and V4 --
    # they are different failures (the model is wrong / the run did not
    # re-measure before believing it) and a checker that reports only one of
    # them hides half the story.
    w("random.csv",
      "node,win_id,pa,cha_pred,cha_meas,margin_win,margin_runner,localized,mismatch,reps",
      [(0, 0, 0, 3, 9, 1500, 5, 1, 1, 1)] +
      [(0, i % 4, 0, 3, 3, 1500, 5, 1, 0, 1) for i in range(7)])
    g, h, _ = score(d)
    assert dict((n, ok) for n, ok, _ in h)["H1"] is False
    assert dict((n, ok) for n, ok, _ in g)["V4"] is False

    # An unlocalized line is NOT a mismatch: H1 must stay clean while V1 moves.
    w("random.csv",
      "node,win_id,pa,cha_pred,cha_meas,margin_win,margin_runner,localized,mismatch,reps",
      [(0, 0, 0, 3, -1, 100, 90, 0, 0, 1)] * 8)
    g, h, _ = score(d)
    assert dict((n, ok) for n, ok, _ in h)["H1"] is True, "unlocalized became a mismatch"
    assert dict((n, ok) for n, ok, _ in g)["V1"] is False, "V1 ignored the unlocalized lines"

    # A phantom slice must trip V2's report and H5.
    w("random.csv",
      "node,win_id,pa,cha_pred,cha_meas,margin_win,margin_runner,localized,mismatch,reps",
      [(0, 0, 0, 33, 33, 1500, 5, 1, 0, 1)] * 8)
    _, h, _ = score(d)
    assert dict((n, ok) for n, ok, _ in h)["H5"] is False

    print("check_cha_hash_verify selftest: OK (clean run passes; a mismatch "
          "trips H1 and V4; an unlocalized line trips V1 but NOT H1; a CHA 33 "
          "trips H5)")
    return 0


def main():
    ap = argparse.ArgumentParser(description=__doc__,
                                 formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--run", help="a log/cha_hash_verify/<run> directory")
    ap.add_argument("--hi-delta", help="hi_delta.txt from fit_hi_delta.py "
                                       "(default <run>/hi_delta.txt)")
    ap.add_argument("--dev-csv", action="append",
                    help="dev_vs_model_*.csv from dev_arm_vs_model.py; repeatable")
    ap.add_argument("--selftest", action="store_true")
    a = ap.parse_args()
    if a.selftest:
        return selftest()
    if not a.run:
        ap.error("--run is required (or --selftest)")
    hd = a.hi_delta or os.path.join(a.run, "hi_delta.txt")
    return 1 if render(*score(a.run, hd, a.dev_csv)) else 0


if __name__ == "__main__":
    sys.exit(main())
