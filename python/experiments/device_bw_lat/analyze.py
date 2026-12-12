#!/usr/bin/env python3
"""
device_bw_lat — run directories -> one summary row per rate cell.

Reads every `result.csv` given on the command line, keeps only the rows the
probe marked valid, groups them by the CELL'S PROGRAMMED RATE (not by a
bandwidth bin: unlike the host probes, this probe's x axis is already a
controlled ladder, so there is nothing to re-bin) and writes:

    <out>/summary_<row>.csv

with the column names the merged plot script expects, so a device row drops
into `doc/writing/plots/host_bw_lat_curve_merged/data/` beside the two host
rows without a schema translation step.

WHAT THIS SCRIPT DOES NOT DO: it does not re-derive validity. The probe's
`valid` column and `invalid_reason` are the authority; re-judging here would
let the figure and the run disagree about which cells exist.

A run taken with --trace-rates also carries TRACED cells: rows with
`traced=1`, whose latency does not come from the BSTAT window at all but from
the device's own event frames. Those rows are excluded from the curve (their
windowed columns are zero by construction) and reduced separately into
`<out>/trace_<row>.csv`, one line per traced cell.

TWO KINDS OF SPREAD, AND THEY ARE NOT INTERCHANGEABLE.  `lat_p50_ns_p25/p75`
are quartiles ACROSS THE 3 REPETITIONS of one rate cell: they measure whether
the median repeats, and on an unsaturated rung they collapse to well under a
percent.  `lat_samp_p25/p75_ns` are quartiles ACROSS THE ~20 000 WINDOW
SAMPLES the cell actually measured, pooled over those same repetitions: they
measure how wide the latency distribution is.  A figure that wants an error
bar on a latency point wants the second one.  The sample columns are empty for
every run taken before 2026-08-20, because until the sparse-histogram sink
landed the samples were free()d unread -- see
doc/opened_issues/sample_data_discarded.md.

Usage:
    python3 analyze.py log/device_bw_lat/<run>/ [more runs...] [--out DIR]
"""

import argparse
import csv
import json
import os
import statistics
import sys

sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)),
                                "..", "..", "lib"))
import run_samples                                            # noqa: E402
import sample_pool                                            # noqa: E402


# The published columns. `solo_p50_ns_median` is the zero-load anchor of the
# row (the cell whose antagonist was unpaced-off), repeated on every line so a
# consumer can normalise without carrying a second table.
OUT_COLS = [
    "rate_mops_target",
    "achieved_bw_gb_s_median", "achieved_bw_gb_s_p25", "achieved_bw_gb_s_p75",
    "lat_p50_ns_median", "lat_p50_ns_p25", "lat_p50_ns_p75",
    "lat_p95_ns_median", "lat_p95_ns_p25", "lat_p95_ns_p75",
    # Sample-level, pooled over the cell's valid repetitions. Empty on a run
    # that kept no distributions. `lat_samp_n` is how many window samples the
    # three numbers stand on -- a collapsed n is the one thing that would make
    # them untrustworthy and nothing else in the row would show it.
    "lat_samp_p25_ns", "lat_samp_p50_ns", "lat_samp_p75_ns", "lat_samp_n",
    "lat_little_ns_median",
    "solo_p50_ns_median", "delta_p50_ns_median",
    "win_kept_median", "imc_cas_rd_per_op_median",
    "n_valid",
]

# The traced cells. One line per (rate, rep) — NOT aggregated across reps,
# because a traced cell is already thousands of ops and the thing a reader
# needs to see per rep is whether its coverage held.
TRACE_COLS = [
    "rate_mops_target", "rep", "valid", "invalid_reason",
    "bw_total_gb_s", "trace_vic_mops",
    # The segments. `media_*` is the device's own media service time, measured
    # per op on the HDM AXI bus and available under load. `pre`/`post`/`total`
    # come from the TGEN frame and exist ONLY on the solo cell: a two-port
    # launch is refused while the trace runs, so a loaded cell starts the
    # trace after the launch and leaves the TGEN frame off entirely.
    "media_p50_ns", "media_p25_ns", "media_p75_ns", "media_n",
    "pre_p50_ns", "post_p50_ns", "total_p50_ns",
    # The residual the bar is actually about: total minus the two legs the
    # frames resolve. Solo only, and it is a SUBTRACTION, not a measurement.
    "resid_p50_ns",
    # The drop witnesses. `hdm_cov` below 1.0 is either a dropping ring or a
    # device-cache hit and the column cannot tell which; `media_unmatched` and
    # `cap_lost` are the corroborating counts. Read all three or none.
    "hdm_cov", "media_unmatched", "cap_lost",
    "hdm_ar", "hdm_r", "hdm_aw", "hdm_b", "d_p1_ar",
    # The host's view of the same cell, if a --cha-group was running. Slot
    # names depend on the group and are in the run's report.txt; socket 1 is
    # the device socket.
    "cha_group", "cha_s1_ev0", "cha_s1_ev1", "cha_s1_ev2", "cha_s1_ev3",
    "cha_s0_ev0", "cha_s0_ev1", "cha_s0_ev2", "cha_s0_ev3",
]


def pct(vals, q):
    """Nearest-rank percentile of an unsorted list, the repo's definition."""
    if not vals:
        return 0.0
    s = sorted(vals)
    k = max(0, min(len(s) - 1, int(round(q * (len(s) - 1)))))
    return s[k]


def fnum(row, key, default=0.0):
    """Read a float column that may be absent (schema v1 runs) or empty."""
    v = row.get(key)
    if v is None or v == "":
        return default
    try:
        return float(v)
    except ValueError:
        return default


def write_trace(out_dir, row_tag, rows):
    """One line per traced cell. Returns the output path, or None if this row
    has no traced cells."""
    traced = [r for r in rows if r.get("traced") == "1"]
    if not traced:
        return None

    def key(r):
        return (float(r["rate_mops_target"]), int(r["rep"]))

    path = os.path.join(out_dir, f"trace_{row_tag}.csv")
    with open(path, "w", newline="") as fh:
        w = csv.writer(fh)
        w.writerow(TRACE_COLS)
        for r in sorted(traced, key=key):
            total = fnum(r, "total_p50_ns")
            media = fnum(r, "media_p50_ns")
            pre = fnum(r, "pre_p50_ns")
            post = fnum(r, "post_p50_ns")
            # Only closes on a cell that has the TGEN frame, i.e. solo. A
            # loaded cell has no `total`, so there is nothing to subtract
            # from and the residual is left empty rather than computed
            # against a zero that would print as a large negative number.
            resid = "" if total <= 0.0 else round(total - pre - media - post, 1)
            w.writerow([
                r["rate_mops_target"], r["rep"], r["valid"],
                r.get("invalid_reason", "-"),
                r["bw_total_gb_s"], r.get("trace_vic_mops", ""),
                r.get("media_p50_ns", ""), r.get("media_p25_ns", ""),
                r.get("media_p75_ns", ""), r.get("media_n", ""),
                r.get("pre_p50_ns", ""), r.get("post_p50_ns", ""),
                r.get("total_p50_ns", ""), resid,
                r.get("hdm_cov", ""), r.get("media_unmatched", ""),
                r.get("cap_lost", ""),
                r.get("hdm_ar", ""), r.get("hdm_r", ""), r.get("hdm_aw", ""),
                r.get("hdm_b", ""), r.get("p1_ar_fire", ""),
                r.get("cha_group", "-"),
                r.get("cha_s1_ev0", ""), r.get("cha_s1_ev1", ""),
                r.get("cha_s1_ev2", ""), r.get("cha_s1_ev3", ""),
                r.get("cha_s0_ev0", ""), r.get("cha_s0_ev1", ""),
                r.get("cha_s0_ev2", ""), r.get("cha_s0_ev3", ""),
            ])
    return path


def read_rows(run_dir):
    path = os.path.join(run_dir, "result.csv")
    if not os.path.exists(path):
        sys.exit(f"no result.csv in {run_dir}")
    with open(path, newline="") as fh:
        return list(csv.DictReader(fh)), path


# The probe writes `lat_ps` -- PICOSECONDS per op, chosen so plat_dist_q_u64
# sorts integers exactly and a ~500 ns latency keeps three significant digits
# (device_bw_lat_probe.c:856). Everything published is ns.
PS_PER_NS = 1000.0

# How far the recomputed p50 may sit from the PRINTED one before the join is
# called wrong.  Two terms, both derived, neither chosen:
#
#   print   result.csv writes lat_p50_ns with "%.1f"
#           (device_bw_lat_probe.c:1730), so the printed value is already
#           rounded to 0.1 ns -- half of that is unavoidable.
#   quantum the sink stores a SPARSE HISTOGRAM and doubles `unit` until a wide
#           span fits PLAT_SAMPLES_MAX_BINS. Hist.percentile returns the bin's
#           LOWER EDGE, so a correct recomputation is systematically low by up
#           to one quantum. These rows keep unit=1 ps in practice, but the term
#           belongs in the bound rather than in a comment: a future run with a
#           wider span would otherwise fail the check for being stored
#           correctly.
#
# The quantum term is per-record, so the bound is computed per comparison.
P50_PRINT_HALF_ULP_NS = 0.05 + 1e-9


def p50_bound_ns(hist):
    """Largest honest gap between the recomputed p50 and the printed one."""
    return hist.unit / PS_PER_NS + P50_PRINT_HALF_ULP_NS


def read_samples(run_dir):
    """(row, rep, cell, rate) -> that cell's measured-pass histogram.

    Two filters, both required rather than tidy.  `pass=measured` drops the
    warm pass, which is a DIFFERENT distribution on the same cell and does not
    feed the curve.  `src=dist_q_u64` drops the second capture of the SAME
    array: the probe calls plat_dist_q_u64 and plat_dist_u64 back to back and
    the sink records both, so keeping both would double every count.

    A run with no sink returns {} and every sample column comes out empty --
    which is the honest answer for every run taken before 2026-08-20.
    """
    out = {}
    for h in run_samples.Run(run_dir).hists(src="dist_q_u64"):
        f = sample_pool.label_fields(h.label)
        if f.get("pass") != "measured":
            continue
        try:
            key = (f["row"], int(f["rep"]), int(f["cell"]),
                   round(float(f["rate"]), 1))
        except (KeyError, ValueError):
            continue
        out[key] = h
    return out


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("runs", nargs="+")
    ap.add_argument("--out", default=None,
                    help="output directory (default: <first run>/analysis)")
    args = ap.parse_args()

    out_dir = args.out or os.path.join(args.runs[0], "analysis")
    os.makedirs(out_dir, exist_ok=True)

    by_row = {}
    sources = []
    # The join check.  A histogram is attached to a result row by
    # (row, rep, cell, rate); if that join were wrong the sample columns would
    # still look plausible, so every attached record's OWN p50 is compared
    # against the p50 the probe printed for that same row.  Hist.percentile
    # uses plat_stats.c's own rank rule, so the only slack allowed is the
    # printed value's rounding -- see P50_PRINT_HALF_ULP_NS.
    join = {"attached": 0, "unmatched": 0, "p50_agree": 0, "p50_differ": 0,
            "worst_ns": 0.0}
    for run in args.runs:
        rows, path = read_rows(run)
        samp = read_samples(run)
        sources.append({"run_dir": run, "rows": len(rows),
                        "sample_records": len(samp)})
        for r in rows:
            h = None
            # A TRACED cell must never be joined.  Its label is still in force
            # when ticks_quartiles() summarises the HDM media ticks, so that
            # cell's last dist_q_u64 record is media service time, not
            # latency -- and it would overwrite the real one.  Traced cells are
            # excluded from the curve anyway (their windowed columns are zero
            # by construction), so skipping them here costs nothing.
            if r.get("traced") == "1":
                r["__samp__"] = None
                continue
            try:
                h = samp.get((r["row"], int(r["rep"]), int(r["cell"]),
                              round(float(r["rate_mops_target"]), 1)))
            except (KeyError, ValueError):
                h = None
            r["__samp__"] = h
            if h is None:
                if samp:
                    join["unmatched"] += 1
            else:
                join["attached"] += 1
                d = abs(h.percentile(0.50) / PS_PER_NS
                        - fnum(r, "lat_p50_ns"))
                if d <= p50_bound_ns(h):
                    join["p50_agree"] += 1
                else:
                    join["p50_differ"] += 1
                    join["worst_ns"] = max(join["worst_ns"], d)
            by_row.setdefault(r["row"], []).append(r)
    if join["attached"]:
        print("samples: %d records joined, %d result rows unmatched, "
              "p50 agrees on %d / differs on %d (worst %.4f ns)"
              % (join["attached"], join["unmatched"], join["p50_agree"],
                 join["p50_differ"], join["worst_ns"]))
        if join["p50_differ"]:
            sys.exit("samples: the histogram attached to a cell does not "
                     "reproduce that cell's printed lat_p50_ns -- the join is "
                     "wrong and the sample columns would be mislabelled.")

    written = []
    traces = []
    for row_tag, rows in sorted(by_row.items()):
        tpath = write_trace(out_dir, row_tag, rows)
        if tpath:
            ntr = sum(1 for r in rows if r.get("traced") == "1")
            nbad = sum(1 for r in rows
                       if r.get("traced") == "1" and r["valid"] != "1")
            traces.append({"row": row_tag, "csv": tpath,
                           "traced_cells": ntr, "invalid": nbad})
            print(f"{row_tag}: {ntr} traced cells ({nbad} invalid) -> {tpath}")

        # A traced cell's windowed columns are zero by construction (no
        # sampling loop runs inside one), so it must never reach the curve.
        rows = [r for r in rows if r.get("traced") != "1"]
        if not rows:
            continue
        valid = [r for r in rows if r["valid"] == "1"]
        dropped = len(rows) - len(valid)

        # The zero-load anchor: the cell the probe ran with no antagonist. It
        # is flagged by a negative programmed rate.
        solo = [float(r["lat_p50_ns"]) for r in valid
                if float(r["rate_mops_target"]) < 0]
        solo_p50 = statistics.median(solo) if solo else float("nan")

        by_rate = {}
        for r in valid:
            by_rate.setdefault(float(r["rate_mops_target"]), []).append(r)

        out_path = os.path.join(out_dir, f"summary_{row_tag}.csv")
        with open(out_path, "w", newline="") as fh:
            w = csv.writer(fh)
            w.writerow(OUT_COLS)
            for rate in sorted(by_rate):
                g = by_rate[rate]
                bw = [float(r["bw_total_gb_s"]) for r in g]
                p50 = [float(r["lat_p50_ns"]) for r in g]
                p95 = [float(r["lat_p95_ns"]) for r in g]
                lit = [float(r["lat_little_ns"]) for r in g]
                wk = [float(r["win_kept"]) for r in g]
                cas = [float(r["imc_cas_rd_per_op"]) for r in g]
                med_p50 = statistics.median(p50)
                # Pool the reps' SAMPLES, do not average their percentiles:
                # the point stands on one distribution measured three times,
                # not on three distributions.
                hs = [r["__samp__"] for r in g if r.get("__samp__")]
                if hs:
                    (q25, q50, q75), sn = sample_pool.percentiles(
                        hs, [0.25, 0.50, 0.75])
                    samp_cols = [q25 / PS_PER_NS, q50 / PS_PER_NS,
                                 q75 / PS_PER_NS, sn]
                else:
                    samp_cols = ["", "", "", ""]
                w.writerow([
                    rate,
                    statistics.median(bw), pct(bw, 0.25), pct(bw, 0.75),
                    med_p50, pct(p50, 0.25), pct(p50, 0.75),
                    statistics.median(p95), pct(p95, 0.25), pct(p95, 0.75),
                    *samp_cols,
                    statistics.median(lit),
                    solo_p50, med_p50 - solo_p50,
                    statistics.median(wk), statistics.median(cas),
                    len(g),
                ])
        written.append({"row": row_tag, "csv": out_path,
                        "cells": len(by_rate), "valid": len(valid),
                        "dropped_invalid": dropped,
                        "solo_p50_ns": solo_p50})
        print(f"{row_tag}: {len(by_rate)} rate cells, {len(valid)} valid rows, "
              f"{dropped} dropped, solo p50 {solo_p50:.1f} ns -> {out_path}")

    with open(os.path.join(out_dir, "provenance.json"), "w") as fh:
        json.dump({"sources": sources, "outputs": written,
                   "traces": traces, "sample_join": join}, fh, indent=2)


if __name__ == "__main__":
    main()
