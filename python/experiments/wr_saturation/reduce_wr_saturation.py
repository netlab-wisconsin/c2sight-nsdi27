#!/usr/bin/env python3
"""Reduce a wr_saturation run into one row per (row, series, kernel/hint, x).

ds: doc/specs/2026-09-02-wr-saturation-ds.zh.md
Results doc: doc/opened_issues/wr_saturation/README.md

Reads every <run>/<batch>/p<rep>/bw.csv, parses bw_run's `notes` key=value
tail, medians across reps, and applies the ds §5 gates.  Writes
<run>/analysis/summary.csv and prints the table.
"""
import argparse, csv, glob, json, os, statistics as st, sys

REPO = os.path.abspath(os.path.join(os.path.dirname(__file__), "..", "..", ".."))


def notes(s):
    d = {}
    for kv in (s or "").split(";"):
        if "=" in kv:
            k, v = kv.split("=", 1)
            d[k] = v
    return d


def fnum(d, k, default=None):
    try:
        return float(d[k])
    except (KeyError, TypeError, ValueError):
        return default


def parse_case(case):
    """WRSAT.<batch>.<series>[.<place>].<kernel|hint>.<x>  ->  dict."""
    p = case.split(".")
    if p[0] != "WRSAT":
        return None
    batch, series = p[1], p[2]
    if batch == "host_dram":
        return {"batch": batch, "row": "host_dram", "series": series,
                "variant": p[3], "x": int(p[4][1:]), "xname": "threads"}
    if batch in ("host_corem", "host_shard", "smoke") and p[-1].startswith("t"):
        return {"batch": batch, "row": "host_corem", "series": series,
                "variant": p[3], "x": int(p[-1][1:]), "xname": "threads"}
    # ds rev 2 (§10): the `owned` batches are device core-M cells with the
    # same case shape, so they reduce as `dev_corem` rows and their `variant`
    # comes out as split/owned or shard/owned.  Listed here rather than
    # matched by prefix, so a typo in a batch name still fails loudly.
    if batch in ("dev_corem", "dev_shard", "smoke",
                 "dev_owned", "dev_owned_shard", "smoke_owned"):
        return {"batch": batch, "row": "dev_corem", "series": series,
                "variant": "%s/%s" % (p[3], p[4]), "x": int(p[5][1:]),
                "xname": "rate_cap_mops"}
    return None


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--run", required=True)
    a = ap.parse_args()
    run = os.path.abspath(a.run)

    acc = {}
    nrow = 0
    for f in sorted(glob.glob(os.path.join(run, "*", "p*", "bw.csv"))):
        for r in csv.DictReader(open(f, newline="")):
            k = parse_case(r["case"])
            if not k:
                continue
            nrow += 1
            n = notes(r["notes"])
            key = (k["row"], k["batch"], k["series"], k["variant"], k["x"])
            e = acc.setdefault(key, {"k": k, "v": {}})
            def put(name, val):
                if val is not None:
                    e["v"].setdefault(name, []).append(val)
            put("gibs", fnum({"g": r["equiv_gibs"]}, "g"))
            put("mops", fnum({"m": r["complete_mops"] or r["issue_mops"]}, "m"))
            put("cas_rd_op", fnum(n, "imc_cas_rd_per_op"))
            cw, ops = fnum(n, "imc_cas_wr"), fnum({"o": r["completed_ops"]}, "o")
            if cw is not None and ops:
                put("cas_wr_op", cw / ops)
            cr = fnum(n, "imc_cas_rd")
            if cr is not None and ops:
                put("cas_rd_op2", cr / ops)
            put("duty", fnum(n, "duty"))
            put("skew", fnum(n, "cold_skew") or fnum(n, "skew"))
            put("placed", fnum(n, "src_placed_frac"))
            put("fwd_op", fnum(n, "fwd_per_op"))
            put("p50", fnum({"p": r["p50_issue_complete_ns"]}, "p"))

    def med(e, k):
        v = e["v"].get(k)
        return st.median(v) if v else None

    COLS = ["row", "batch", "series", "variant", "xname", "x", "reps",
            "gibs", "mops", "cas_rd_op", "cas_wr_op", "duty", "skew",
            "placed", "fwd_op", "p50_ns", "gate"]
    out = os.path.join(run, "analysis")
    os.makedirs(out, exist_ok=True)
    w = csv.writer(open(os.path.join(out, "summary.csv"), "w", newline=""))
    w.writerow(COLS)
    print("%-11s %-11s %-7s %-14s %6s %5s %8s %9s %8s %8s %6s %6s  %s" %
          ("row", "batch", "series", "variant", "x", "reps", "GiB/s",
           "Mops/s", "casRd/op", "casWr/op", "duty", "skew", "gate"))
    for key in sorted(acc, key=lambda t: (t[0], t[1], t[2], t[3], t[4])):
        e = acc[key]
        k = e["k"]
        gibs, mops = med(e, "gibs"), med(e, "mops")
        crd = med(e, "cas_rd_op2")
        if crd is None:
            crd = med(e, "cas_rd_op")
        cwr, duty, skew = med(e, "cas_wr_op"), med(e, "duty"), med(e, "skew")
        placed, fwd, p50 = med(e, "placed"), med(e, "fwd_op"), med(e, "p50")
        gates = []
        if k["row"] == "host_dram":
            if k["variant"] == "nt":
                gates.append("G_NT:" + ("ok" if cwr and 0.85 <= cwr <= 1.20
                                        else "FAIL"))
            else:
                gates.append("G_RFO:" + ("ok" if (crd and crd >= 0.85 and
                                                 cwr and cwr >= 0.85) else "FAIL"))
            if skew is not None:
                gates.append("G_SKEW:" + ("ok" if skew >= 0.90 else "FAIL"))
        else:
            gates.append("G_FWD:" + ("ok" if (crd is not None and crd <= 0.10)
                                     else "FAIL"))
            if placed is not None:
                gates.append("G_PLACE:" + ("ok" if placed >= 0.999 else "FAIL"))
        g = ",".join(gates)
        w.writerow([k["row"], k["batch"], k["series"], k["variant"], k["xname"],
                    k["x"], len(e["v"].get("gibs", [])),
                    *["" if v is None else "%.4f" % v
                      for v in (gibs, mops, crd, cwr, duty, skew, placed, fwd, p50)],
                    g])
        f = lambda v, w_=8, p=2: (" " * (w_ - 1) + "-") if v is None else \
            ("%*.*f" % (w_, p, v))
        print("%-11s %-11s %-7s %-14s %6d %5d %s %s %s %s %s %s  %s" %
              (k["row"], k["batch"], k["series"], k["variant"], k["x"],
               len(e["v"].get("gibs", [])), f(gibs), f(mops, 9, 1),
               f(crd, 8, 3), f(cwr, 8, 3), f(duty, 6, 3), f(skew, 6, 3), g))
    print("\nrows parsed=%d cells=%d -> %s/summary.csv" % (nrow, len(acc), out))


if __name__ == "__main__":
    sys.exit(main())
