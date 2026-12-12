#!/usr/bin/env python3
"""Reduce the 16 MB mean-ceiling BR run into `data/relative_load_16mb_mean.csv`.

File:        doc/writing/plots/mod_rsf/ws_bwlat/extract_16mb_mean.py
Author:      Peichen Guo <pguo36@wisc.edu>
Description:
    `s0_hdm@16MB` has no measured ceiling (20 calibration cells span 456 to
    2767 Mop/s, data/ceiling_instability_16mb.csv), so the frozen extractor
    produces no ladder for it.  This run instead SUPPLIES the ceiling as the
    arithmetic mean of those 20 cells (1023.39 Mop/s, `--br-ceilings`), on
    the argument that under random RSF replacement every row's ceiling is a
    probabilistic quantity and 12/20/28 MB differ only in variance (user
    2026-08-30).  The reduction below is column-for-column the one
    `extract_rsf_ws_bw_lat.py` writes to relative_load.csv, kept in a
    SEPARATE file so the frozen six-row data is not touched.

    `own_ceiling_mops` in the output is the supplied mean, not a measurement.

    p95 IS BIMODAL PER REP (2026-08-30): every cell's p95 is either ~29 ns or
    ~600 ns, all five samples of one rep agree, and the mode is independent
    of the rung (rung 0.05 has two 600 ns reps, unpaced has none).  p50 is
    24-27 ns in every cell.  So the p95 columns are the LOW-MODE statistic
    (cells with sample_p95_ns < P95_HIGHMODE_NS), and `n_p95_highmode`
    counts the reps the rung lost to the ~600 ns mode.  A plain median of a
    2:2 rung gave 314 ns = 10.8x, a number no cell ever measured.

Usage:
    python3 extract_16mb_mean.py --br log/rsf_ws_bwlat/sweepBR_read_<ts>_br16mean
"""
import argparse, csv, json, os, sys, datetime
HERE = os.path.dirname(os.path.abspath(__file__))
REPO = os.path.abspath(os.path.join(HERE, *[".."] * 5))
sys.path.insert(0, os.path.join(REPO, "python", "experiments", "rsf_ws_bwlat"))
import reduce as R  # noqa: E402

P95_HIGHMODE_NS = 100.0   # nothing sits between ~29 and ~600 ns

def med_iqr(vals):
    v = sorted(x for x in vals if x is not None)
    return (None, None, None) if not v else (R._med(v),) + R._iqr(v)

def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--br", required=True)
    ap.add_argument("--out", default=os.path.join(HERE, "data"))
    a = ap.parse_args()
    rows = R.load(a.br)
    path, ws = "s0_hdm", 16
    cells = R.relative_rows(rows, path, ws)
    if not cells:
        raise SystemExit(f"REFUSED: no admitted B-relative cells for {path}@{ws} in {a.br}")
    byr = {}
    for r in cells:
        k = R._rung_key(r)
        if k is not None:
            byr.setdefault(k, []).append(r)
    def lowmode(v):
        return [r for r in v if (r.get("sample_p95_ns") or 0) < P95_HIGHMODE_NS]
    p95 = {k: R._med([r.get("sample_p95_ns") for r in lowmode(v)]) for k, v in byr.items()}
    p50 = {k: R._med([r.get("sample_p50_ns") for r in v]) for k, v in byr.items()}
    paced = sorted(k for k in byr if k != "U")
    floor, base50 = p95.get(paced[0]), p50.get(paced[0])
    p = os.path.join(a.out, "relative_load_16mb_mean.csv")
    with open(p, "w", newline="") as f:
        w = csv.writer(f)
        w.writerow(["path_id", "ws_display_mb", "rung", "target_fraction", "own_ceiling_mops",
                    "achieved_fraction_med", "achieved_fraction_q1", "achieved_fraction_q3",
                    "achieved_gbps_med", "achieved_gbps_q1", "achieved_gbps_q3",
                    "p95_ns_med", "p95_ns_q1", "p95_ns_q3", "p95_over_floor",
                    "p50_ns_med", "p50_ns_q1", "p50_ns_q3", "p50_over_base",
                    "n_cells", "n_saturated", "n_pool_split", "n_p95_highmode"])
        for k in paced + (["U"] if "U" in byr else []):
            v = byr[k]
            am, a1, a3 = med_iqr([r.get("achieved_fraction") for r in v])
            gm, g1, g3 = med_iqr([r.get("achieved_line_gbps") for r in v])
            lm, l1, l3 = med_iqr([r.get("sample_p95_ns") for r in lowmode(v)])
            mm, m1, m3 = med_iqr([r.get("sample_p50_ns") for r in v])
            w.writerow([path, ws, "unpaced" if k == "U" else k, "" if k == "U" else k,
                        R._med([r.get("own_ceiling_mops") for r in v]),
                        am, a1, a3, gm, g1, g3, lm, l1, l3,
                        (lm / floor) if (floor and lm) else "",
                        mm, m1, m3, (mm / base50) if (base50 and mm) else "",
                        len(v), sum(1 for r in v if r.get("load_saturated")),
                        sum(1 for r in v if r.get("pool_split")),
                        len(v) - len(lowmode(v))])
    print(f"  wrote {p}  ({len(cells)} admitted cells, {len(byr)} rungs)")
    prov = {"run": os.path.relpath(os.path.abspath(a.br), REPO),
            "extracted_utc": datetime.datetime.utcnow().strftime("%Y-%m-%dT%H:%M:%SZ"),
            "own_ceiling_mops": 1023.39,
            "ceiling_source": "MEAN of the 20 cells in ceiling_instability_16mb.csv, supplied via --br-ceilings; NOT measured in this run",
            "p95_statistic": f"LOW-MODE median: cells with sample_p95_ns < {P95_HIGHMODE_NS:g} ns; n_p95_highmode counts the ~600 ns reps",
            "rows_total": len(rows), "relative_admitted": len(cells)}
    with open(os.path.join(a.out, "provenance_16mb_mean.json"), "w") as f:
        json.dump(prov, f, indent=2)

if __name__ == "__main__":
    main()
