#!/usr/bin/env python3
"""Freeze the `rsf_ws_bwlat` **B-relative** read campaign into this `data/`.

File:        doc/writing/plots/mod_rsf/ws_bwlat/extract_rsf_ws_bw_lat.py
Author:      Peichen Guo <pguo36@wisc.edu>
Description:
    Run ONCE per promotion. `plot_rsf_ws_bw_lat.py` reads only `data/`, never
    `log/`, so the figure keeps rendering after a run directory is cleaned and
    a reviewer can see exactly which rows are behind each point.

      python3 extract_rsf_ws_bw_lat.py \
          --br log/rsf_ws_bwlat/sweepBR_read_20260829_195738_br_formal

    IT WRITES NEW FILES AND OVERWRITES NONE OF THE EXISTING ONES.  `data/`
    already holds the A+C and B-common freeze behind `preview.pdf`; those two
    campaigns bin their queue rows against ONE absolute ops/s ladder taken from
    the six-row minimum, and this one bins each row against its OWN calibrated
    ceiling.  The two x axes mean different things and a median may not be
    taken across them (patch section 6), so they do not share a file.

    WHAT IS SELECTED, and why it is not "all the rows":

      relative_load.csv
            `queue_load_admitted` rows of the `primary` pass, medianed per
            (queue row, rung) across repetitions.  That verdict -- NOT
            `perf_admitted` -- is the patch's section 4 rule: it tolerates a
            blind counter and a split pool, and it is fatal on G_QUEUE_RATE.
            `load_saturated` and `pool_split` cells are KEPT and counted in
            their own columns; dropping the saturated ones would delete the
            point at the row's own ceiling, which is the one the figure is
            about.
      relative_load_ceilings.csv
            the six per-row ceilings, the admitted calibration count behind
            each and the IQR/median that let it through (patch section 3.1).
      relative_load_residency.csv
            the two queue-residency witnesses, from their MATCHED passes and
            only where that counter is not blind.  Coverage is written out per
            row, because four of the six rows produce almost no RRQ traffic and
            "no coverage" must not be read as "measured and flat" (patch
            section 5.1, README blind spot 22).

    The reduction itself is imported from
    `python/experiments/rsf_ws_bwlat/reduce.py`, so the frozen numbers are by
    construction the same selection the run's own `analysis/` used.  There is
    deliberately no second expression for `queue_load_admitted` here.

Usage:
    python3 doc/writing/plots/mod_rsf/ws_bwlat/extract_rsf_ws_bw_lat.py \
        --br log/rsf_ws_bwlat/sweepBR_read_20260829_195738_br_formal
"""

import argparse
import csv
import datetime
import json
import os
import subprocess
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
# .../doc/writing/plots/mod_rsf/ws_bwlat -> the repo root is FIVE
# levels up, not four.
REPO = os.path.dirname(os.path.dirname(os.path.dirname(os.path.dirname(
    os.path.dirname(HERE)))))
sys.path.insert(0, os.path.join(REPO, "python", "experiments", "rsf_ws_bwlat"))

import reduce as R                                                # noqa: E402

# The three treatment anchors, then the three 28 MB controls, in RSWB_QROW
# order. The figure draws the first three; the controls go on the appendix
# sheet at the same scale.
ROWS = R.QROWS


def med_iqr(vals):
    v = sorted(x for x in vals if x is not None)
    if not v:
        return (None, None, None)
    return (R._med(v),) + R._iqr(v)


def main():
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument("--br", required=True, help="the BR run directory")
    ap.add_argument("--extra-cal", nargs="*", default=[],
                    help="further BR runs whose calibration cells belong on "
                         "the ceiling-stability panel (a row that refused to "
                         "calibrate produces no ladder, only these cells)")
    ap.add_argument("--out", default=os.path.join(HERE, "data"))
    a = ap.parse_args()

    rows = R.load(a.br)
    rel = [r for r in rows if R.is_relative(r)]
    if not rel:
        raise SystemExit(f"REFUSED: {a.br} has no B-relative rows. This "
                         f"extractor is for a --phase BR run only.")
    os.makedirs(a.out, exist_ok=True)

    # ---- relative_load.csv ----------------------------------------------
    p = os.path.join(a.out, "relative_load.csv")
    with open(p, "w", newline="") as f:
        w = csv.writer(f)
        w.writerow(["path_id", "ws_display_mb", "rung", "target_fraction",
                    "own_ceiling_mops",
                    "achieved_fraction_med", "achieved_fraction_q1",
                    "achieved_fraction_q3",
                    # The ABSOLUTE x of the bandwidth render: the run's own
                    # `achieved_line_gbps` (= achieved_mops * 64 B, SI GB/s),
                    # never re-derived here from achieved_fraction *
                    # own_ceiling_mops -- two expressions for one quantity is
                    # how the two disagree later.
                    "achieved_gbps_med", "achieved_gbps_q1",
                    "achieved_gbps_q3",
                    "p95_ns_med", "p95_ns_q1", "p95_ns_q3", "p95_over_floor",
                    # p50 carries its OWN across-repetition IQR and its own
                    # base ratio. The base is the LOWEST PACED RUNG of the
                    # same queue row, the same anchor `p95_over_floor` uses,
                    # so the two ratios are comparable.
                    "p50_ns_med", "p50_ns_q1", "p50_ns_q3", "p50_over_base",
                    "n_cells", "n_saturated", "n_pool_split"])
        for path, ws in ROWS:
            cells = R.relative_rows(rows, path, ws)
            byr = {}
            for r in cells:
                k = R._rung_key(r)
                if k is not None:
                    byr.setdefault(k, []).append(r)
            p95 = {k: R._med([r.get("sample_p95_ns") for r in v])
                   for k, v in byr.items()}
            p50 = {k: R._med([r.get("sample_p50_ns") for r in v])
                   for k, v in byr.items()}
            paced = sorted(k for k in byr if k != "U")
            floor = p95.get(paced[0]) if paced else None
            base50 = p50.get(paced[0]) if paced else None
            for k in paced + (["U"] if "U" in byr else []):
                v = byr[k]
                am, a1, a3 = med_iqr([r.get("achieved_fraction") for r in v])
                gm, g1, g3 = med_iqr([r.get("achieved_line_gbps") for r in v])
                lm, l1, l3 = med_iqr([r.get("sample_p95_ns") for r in v])
                mm, m1, m3 = med_iqr([r.get("sample_p50_ns") for r in v])
                w.writerow([
                    path, ws, "unpaced" if k == "U" else k,
                    "" if k == "U" else k,
                    R._med([r.get("own_ceiling_mops") for r in v]),
                    am, a1, a3, gm, g1, g3, lm, l1, l3,
                    (lm / floor) if (floor and lm) else "",
                    mm, m1, m3,
                    (mm / base50) if (base50 and mm) else "",
                    len(v), sum(1 for r in v if r.get("load_saturated")),
                    sum(1 for r in v if r.get("pool_split"))])
    print(f"  wrote {p}")

    # ---- relative_load_ceilings.csv -------------------------------------
    cals = R.own_ceilings(rows)
    p = os.path.join(a.out, "relative_load_ceilings.csv")
    with open(p, "w", newline="") as f:
        w = csv.writer(f)
        w.writerow(["path_id", "ws_display_mb", "n_admitted",
                    "own_ceiling_mops", "iqr_over_median"])
        for (path, ws), c in cals.items():
            w.writerow([path, ws, c["n"], c["median"], c["iqr_over_median"]])
    print(f"  wrote {p}")

    # ---- relative_load_residency.csv ------------------------------------
    # COVERAGE IS A COLUMN, not something a reader has to infer from a gap.
    p = os.path.join(a.out, "relative_load_residency.csv")
    with open(p, "w", newline="") as f:
        w = csv.writer(f)
        w.writerow(["path_id", "ws_display_mb", "witness", "rung",
                    "residency_ns_med", "n_rungs_non_blind", "n_rungs_total"])
        for path, ws in ROWS:
            for key, pid, bit in R.RESIDENCY:
                acc = R.relative_witness(rows, path, ws, key, pid, bit)
                cov = len(acc)
                for k in sorted(acc, key=lambda z: (z == "U", z)):
                    w.writerow([path, ws, key,
                                "unpaced" if k == "U" else k,
                                R._med(acc[k]), cov, 11])
    print(f"  wrote {p}")

    # ---- ceiling_cells.csv ----------------------------------------------
    # EVERY calibration cell of every row, admitted or not, from this run and
    # from any --extra-cal run. Subfigure (c) is drawn from it: the accepted
    # ceiling is a median over these, and a row whose spread is too wide to
    # produce one has to be visible as the spread itself.
    cells = []
    for src in [a.br] + list(a.extra_cal or []):
        rr = R.load(src) if src != a.br else rows
        tag = os.path.basename(os.path.abspath(src))
        for r in rr:
            if r.get("phase") != R.BR_CAL_PHASE:
                continue
            cells.append((r["path_id"], int(r["ws_display_mb"]), int(r["rep"]),
                          r.get("uniform_progress_mops"),
                          int(r.get("pool_split") or 0),
                          int(r.get("slow_worker_count") or 0),
                          int(R.uniform_admitted(r)), tag))
    p = os.path.join(a.out, "ceiling_cells.csv")
    with open(p, "w", newline="") as f:
        w = csv.writer(f)
        w.writerow(["path_id", "ws_display_mb", "rep", "uniform_progress_mops",
                    "pool_split", "slow_worker_count", "uniform_admitted",
                    "run"])
        for c in sorted(cells, key=lambda c: (c[1], c[7], c[2])):
            w.writerow(c)
    print(f"  wrote {p}  ({len(cells)} calibration cells)")

    # ---- provenance ------------------------------------------------------
    sha = subprocess.run(["git", "rev-parse", "--short", "HEAD"],
                         capture_output=True, text=True,
                         cwd=REPO).stdout.strip()
    adm = sum(1 for r in rel if R.queue_load_admitted(r["gate_mask"]))
    prov = {
        "git_sha": sha,
        "extracted_utc": datetime.datetime.now(
            datetime.timezone.utc).strftime("%Y-%m-%dT%H:%M:%SZ"),
        "run": {
            "dir": os.path.relpath(os.path.abspath(a.br), REPO),
            "rows": len(rows),
            "relative_rows": len(rel),
            "queue_load_admitted": adm,
            "load_saturated": sum(1 for r in rel if r.get("load_saturated")),
        },
        "schema_version": "5",
        "spec": "doc/specs/2026-08-29-rsf-ws-bwlat-queue-load-update-ds.zh.md",
        "selection": {
            "curve": "queue_load_admitted, pass_id == primary, median per "
                     "(queue row, rung); saturated and split cells KEPT",
            "ceilings": "median of uniform_perf_admitted balanced_unpaced "
                        "calibration cells (patch 3.1)",
            "residency": "matched pass, counter_blind bit clear, "
                         "queue_load_admitted",
        },
        "window": "--min-work-s 4 --max-work-s 8; the ds 3.6 floor of 2 s "
                  "cannot hold the four cache-resident rows steady "
                  "(patch 3.1, README blind spot 21)",
        "verdict_as_run": "H4-relative NOT SUPPORTED; frozen in the run's "
                          "analysis_asrun_20260830/",
    }
    p = os.path.join(a.out, "provenance_relative_load.json")
    with open(p, "w") as f:
        json.dump(prov, f, indent=2)
    print(f"  wrote {p}  (git {sha}, {adm}/{len(rel)} admitted)")


if __name__ == "__main__":
    main()
