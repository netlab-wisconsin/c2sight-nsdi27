"""Read one reduced run and print the tables the results doc quotes.

It prints what the reducer decided, never a new statistic: the numbers here are
`summary.csv` rows selected and laid out, so a table in
doc/opened_issues/hdm_host_bias_breakdown_refresh/ can be traced to one row.
A metric that did not pass its gates is printed WITH its gates rather than
dropped -- ds section 7 wants the failures visible, not tidied away.

stdlib only.
"""
import argparse
import csv
import pathlib
import sys
from collections import defaultdict

PLOT_ORDER = ["HDM.S0_I.CXL_R-nc", "HDM.S1_E.CXL_R-nc", "HDM.S1_M.CXL_R-nc",
              "HDM.S0_E.CXL_R-nc", "HDM.S0_M.CXL_R-nc", "HDM.S0_S.CXL_R-shared",
              "HDM.S0_M.CXL_R-shared", "HDM.S0_M.CXL_W-nc_push",
              "HDM.S0_M.CXL_W-nc"]


def load(run_dir):
    rows = []
    with (pathlib.Path(run_dir) / "summary.csv").open(newline="") as f:
        rows = list(csv.DictReader(f))
    return rows


def pick(rows, **kw):
    out = rows
    for k, v in kw.items():
        out = [r for r in out if r.get(k) == v]
    return out


def fmt(r, unit=""):
    if not r:
        return "-"
    est = r["estimate"]
    lo, hi = r["ci95_lo"], r["ci95_hi"]
    ci = f" [{lo}, {hi}]" if lo != "" else ""
    q = "" if r["quotable"] == "1" else f" !{r['gate_flags']}"
    return f"{est}{unit}{ci}{q}"


def main(argv=None):
    ap = argparse.ArgumentParser(description=__doc__,
                                 formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--run-dir", required=True)
    ap.add_argument("--all-cells", action="store_true",
                    help="every measured cell, not only the nine figure bars")
    a = ap.parse_args(argv)
    rows = load(a.run_dir)
    cells = {}
    for r in rows:
        cells.setdefault(r["cell_id"], r["case"])

    order = [c for c in sorted(cells) if not c.startswith("NULL")]
    if not a.all_cells:
        order = [c for c in order if cells[c] in PLOT_ORDER and c.startswith("H")]

    print(f"# {a.run_dir}")
    print()
    print(f"{'cell':6} {'case':26} {'e2e p50':>10} {'p25..p75':>16} "
          f"{'R_req(LS)':>16} {'R_snp(RS)':>16}")
    for cid in order:
        e = pick(rows, cell_id=cid, metric="e2e")
        p25 = pick(rows, cell_id=cid, metric="e2e_p25")
        p50 = pick(rows, cell_id=cid, metric="e2e_p50")
        p75 = pick(rows, cell_id=cid, metric="e2e_p75")
        rq = pick(rows, cell_id=cid, metric="R_req_PRQ")
        rs = pick(rows, cell_id=cid, metric="R_snp_IPQ")
        span = (f"{p25[0]['estimate']}..{p75[0]['estimate']}"
                if p25 and p75 else "-")
        print(f"{cid:6} {cells[cid]:26} "
              f"{(p50[0]['estimate'] if p50 else '-'):>10} {span:>16} "
              f"{fmt(rq[0] if rq else None):>16} {fmt(rs[0] if rs else None):>16}")

    print()
    print("counting metrics, per operation (blank = not measured in this pass set)")
    want = ["cha.osb_bcst", "cha.snoops_sent_all", "cha.tor_ins_ipq",
            "cha.tor_ins_rrq", "cha.tor_ins_prq", "cha.dir_lookup_snp",
            "cha.snp_bcst_local", "cha.snp_bcst_remote"]
    print(f"{'cell':6} {'sock':5} " + " ".join(f"{w.split('.')[1][:11]:>12}" for w in want))
    for cid in order:
        for sock in ("S1", "S0"):
            vals = []
            for w in want:
                r = pick(rows, cell_id=cid, metric=w, socket=sock)
                r = [x for x in r if x["cha"] != ""] or r
                vals.append(f"{r[0]['estimate']:>12}" if r else f"{'-':>12}")
            print(f"{cid:6} {sock:5} " + " ".join(vals))

    cov = pathlib.Path(a.run_dir) / "coverage.csv"
    if cov.exists():
        print()
        print("coverage by status:")
        by = defaultdict(int)
        with cov.open(newline="") as f:
            for r in csv.DictReader(f):
                by[r["status"]] += 1
        for k in sorted(by):
            print(f"  {k:22} {by[k]}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
