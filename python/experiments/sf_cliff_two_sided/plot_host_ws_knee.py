#!/usr/bin/env python3
"""Analyzer for bin/host_ws_knee_probe — the host per-core WS knee vs the
device 256 KiB RdShared hit-loop.

Implements doc/opened_issues/sf_cliff_two_sided/host_ws_knee_device_hit_loop_plan.zh.md
sections 6.3 (summary.csv), 7 (main figure + knee text) and 8 (sanity checks)
exactly.  Run from the run directory (the one containing result.csv):

    python3 python/experiments/sf_cliff_two_sided/plot_host_ws_knee.py \
        --csv log/sf_cliff_two_sided/<ts>/D_host_ws_knee/result.csv \
        [--manifest log/sf_cliff_two_sided/<ts>/D_host_ws_knee/manifest.json]

The machine-readable CSV is result.csv (the exp_init artifact contract,
CLAUDE.md); the plan document's "raw.csv" name was updated to match.
Outputs next to the CSV: summary.csv, figure_host_ws_knee.png/pdf,
knee_report.txt, knee_report.json, and prints the knee text and the sanity
checks.

THE FIXED-RATE ADDITIONS (schema 2, spec
doc/specs/2026-09-11-fixed-rate-ws-rerun-ds.zh.md §5.1): checks 9-11 and
four summary columns. On a paced run a W point whose co cell missed its
offered rate WITHOUT being `saturated` is not a fixed-rate measurement, so
the point is marked invalid. `host_saturated` is decided OFFLINE by
run_host_ws_knee_paced.py; this analyzer only reads the column. On a
schema-1 run or an unpaced ladder the three checks are "not applicable",
which passes. Check 12 (the A1 knee band) lives in the driver.
"""

import argparse
import csv
import json
import math
import os
import sys

MIB = 2 ** 20

SUMMARY_HEADER = ("schema_version,run_id,host_ws_bytes,host_ws_kib,"
                  "n_lat,n_bw,latency_ns_mean,latency_ns_median,"
                  "latency_ns_stdev,bw_gib_s_mean,bw_gib_s_median,"
                  "bw_gib_s_stdev,host_gib_s_mean,h2d_per_op_mean,valid,"
                  # spec 2026-09-11 §7.1: appended, empty on an unpaced run
                  "host_rate_ratio_min,host_rate_ratio_max,n_rate_ok,"
                  "n_saturated,host_load_gib_s_mean,h2d_req_s_mean,h2d_req_per_op_mean,"
                  "device_bw_wall_gib_s_mean,device_hw_duty_mean,"
                  "device_bw_axi_mean_ns_mean,bstat_ar_stall_frac_mean,"
                  "h2d_lat_req_per_op_mean,h2d_lat_req_s_mean,host_lat_load_gib_s_mean,"
                  "bstat_rd_inflight_mean,bw_vs_solo_mean")


def _mean(xs):
    return sum(xs) / len(xs) if xs else float("nan")


def _stdev(xs):
    if len(xs) < 2:
        return 0.0
    m = _mean(xs)
    return math.sqrt(sum((x - m) ** 2 for x in xs) / (len(xs) - 1))


def _median(xs):
    s = sorted(xs)
    n = len(s)
    if n == 0:
        return float("nan")
    if n % 2:
        return s[n // 2]
    return (s[n // 2 - 1] + s[n // 2]) / 2.0


def load_raw(path):
    """Read result.csv into a dict of lists keyed by column name (strings kept
    raw; numeric columns converted)."""
    with open(path, newline="") as f:
        rd = csv.DictReader(f)
        cols = rd.fieldnames
        rows = list(rd)
    return cols, rows


def fnum(v):
    """float() of a raw CSV cell; nan for empty."""
    try:
        return float(v)
    except (TypeError, ValueError):
        return float("nan")


def is_paced(r):
    """A schema-2 co row with a positive offered rate. A schema-1 row has no
    `host_rate_gib_s_target` column and reads as unpaced."""
    return fnum(r.get("host_rate_gib_s_target", "-1")) > 0


def build_summary(rows, run_id):
    """Plan 6.3: one row per host W point, co/rc==0/overlap>=0.99 only."""
    for r in rows:
        if r["arm"] == "co" and r["mode"] == "bw":
            ref = solo_reference(r, rows, "bw_gib_s")
            r["bw_vs_solo"] = fnum(r["bw_gib_s"]) / ref if ref > 0 else float("nan")
    by_w = {}
    for r in rows:
        if r["arm"] != "co":
            continue
        if int(r["rc"]) != 0:
            continue
        try:
            ov = float(r["overlap_frac"])
        except ValueError:
            ov = -1.0
        if ov < 0.99:
            continue
        if r["bstat_ok"] and int(r["bstat_ok"]) != 1:
            continue
        if "bstat_invalid" in r.get("gate_flags", ""):
            continue
        w = int(r["host_ws_bytes"])
        by_w.setdefault(w, []).append(r)

    summary = []
    for w in sorted(by_w):
        rows_w = by_w[w]
        lat = [fnum(r["latency_ns_avg"]) for r in rows_w if r["mode"] == "lat"]
        bw = [fnum(r["bw_gib_s"]) for r in rows_w if r["mode"] == "bw"]
        hg = [fnum(r["host_gib_s"]) for r in rows_w]
        schema = max(int(r.get("schema_version", "2")) for r in rows_w)
        bwrows = [r for r in rows_w if r["mode"] == "bw"]
        latrows = [r for r in rows_w if r["mode"] == "lat"]
        def values(rs, key):
            return [v for r in rs if math.isfinite(v := fnum(r.get(key, "")))]
        hload = values(bwrows, "host_load_gib_s")
        h2dr = values(bwrows, "h2d_req_s")
        h2dnew = values(bwrows, "h2d_req_per_op")
        # Historical column keeps its historical whole-cell, mixed-mode
        # meaning. Schema-3 measured-window witnesses have their own names.
        h2d = values(rows_w, "h2d_per_op")
        wallbw = values(bwrows, "device_bw_wall_gib_s")
        duty = values(bwrows, "device_hw_duty")
        occrows = [r for r in bwrows if r.get("bstat_inflight_underflow", "0") == "0"
                   and "inflight_underflow" not in r.get("gate_flags", "")]
        axilat = values(occrows, "device_bw_axi_mean_ns")
        inflight = [fnum(r["bstat_rd_inflight_acc"]) / fnum(r["bstat_cycles"])
                    for r in occrows if fnum(r.get("bstat_cycles", "")) > 0]
        stalls = []
        for r in bwrows:
            valid, stall = fnum(r.get("bstat_ar_valid_p1", "")), fnum(r.get("bstat_ar_stall_p1", ""))
            if valid > 0:
                stalls.append(stall / valid)
        n_lat, n_bw = len(lat), len(bw)
        valid = 1 if (n_lat >= 3 and n_bw >= 3) else 0
        # Spec 2026-09-11 §5.1 check 9: a paced point is a fixed-rate
        # measurement only if every co cell delivered its offered rate or is
        # `saturated` (drawn hollow). Anything else invalidates the point.
        paced = [r for r in rows_w if is_paced(r)]
        ratios = [fnum(r["host_rate_ratio"]) for r in paced
                  if r.get("host_rate_ratio", "") != ""]
        n_rate_ok = sum(1 for r in paced if r.get("rate_ok", "") == "1")
        n_sat = sum(1 for r in paced if r.get("rate_ok", "") != "1"
                    and r.get("host_saturated", "") == "1")
        if paced and n_rate_ok + n_sat != n_lat + n_bw:
            valid = 0
        summary.append({
            "schema_version": schema,
            "run_id": run_id,
            "host_ws_bytes": w,
            "host_ws_kib": w // 1024,
            "n_lat": n_lat,
            "n_bw": n_bw,
            "latency_ns_mean": _mean(lat),
            "latency_ns_median": _median(lat),
            "latency_ns_stdev": _stdev(lat),
            "bw_gib_s_mean": _mean(bw),
            "bw_gib_s_median": _median(bw),
            "bw_gib_s_stdev": _stdev(bw),
            "host_gib_s_mean": _mean(hg),
            "h2d_per_op_mean": _mean(h2d),
            "host_load_gib_s_mean": _mean(hload),
            "h2d_req_s_mean": _mean(h2dr),
            "h2d_req_per_op_mean": _mean(h2dnew),
            "device_bw_wall_gib_s_mean": _mean(wallbw),
            "device_hw_duty_mean": _mean(duty),
            "device_bw_axi_mean_ns_mean": _mean(axilat),
            "bstat_ar_stall_frac_mean": _mean(stalls),
            "h2d_lat_req_per_op_mean": _mean(values(latrows, "h2d_req_per_op")),
            "h2d_lat_req_s_mean": _mean(values(latrows, "h2d_req_s")),
            "host_lat_load_gib_s_mean": _mean(values(latrows, "host_load_gib_s")),
            "bstat_rd_inflight_mean": _mean(inflight),
            "bw_vs_solo_mean": _mean(values(bwrows, "bw_vs_solo")),
            "valid": valid,
            # EMPTY, not 0, on an unpaced run: "not asked" is not "failed".
            "host_rate_ratio_min": min(ratios) if ratios else "",
            "host_rate_ratio_max": max(ratios) if ratios else "",
            "n_rate_ok": n_rate_ok if paced else "",
            "n_saturated": n_sat if paced else "",
        })
    return summary


def solo_reference(row, rows, key):
    anchors = {r["arm"]: r for r in rows if r["rep"] == row["rep"]
               and r["mode"] == row["mode"] and r["rc"] == "0"
               and r["arm"] in ("solo_before", "solo_after")}
    if len(anchors) != 2:
        return float("nan")
    a, b = anchors["solo_before"], anchors["solo_after"]
    # Interpolate in wall time when timestamps are available; fixtures and
    # legacy artifacts without timestamps use the recorded cell order.
    from datetime import datetime
    def pos(r):
        try:
            return datetime.fromisoformat(r["started_utc"].replace("Z", "+00:00")).timestamp()
        except (KeyError, ValueError):
            return fnum(r.get("order_index", "0"))
    x0, x1, x = pos(a), pos(b), pos(row)
    t = min(1, max(0, (x - x0) / (x1 - x0))) if x1 > x0 else 0.5
    return fnum(a[key]) * (1 - t) + fnum(b[key]) * t


def schema3_checks(rows, summary, manifest):
    """Measurement gates only. A surprising curve shape is not a failure."""
    co = [r for r in rows if r["arm"] == "co"]
    solo = [r for r in rows if r["arm"] in ("solo_before", "solo_after")]
    checks = []
    def check(n, ok, msg):
        checks.append((bool(ok), f"{n}. {msg}"))
    expected_tpc = int((manifest or {}).get("host_threads_per_core", 1))
    check(1, co and all(int(r["host_threads"]) == 32 * expected_tpc and
                        int(r["host_physical_cores"]) == 32 for r in co),
          f"32 physical cores x {expected_tpc} worker(s)")
    check(2, co and all(r.get("host_walk_version") == "exact_prefix_v1" and
                        int(r["host_total_ws_bytes"]) == 32 * int(r["host_ws_bytes"]) for r in co),
          "exact-prefix walk and total footprint = 32 * W")
    check(3, all(r["rc"] == "0" and r["bstat_ok"] == "1" and
                 "bstat_invalid" not in r.get("gate_flags", "") and
                 int(r["device_completed_ops"]) == int(r["device_lines"]) * int(r["device_loops"])
                 for r in rows), "completed operations and BSTAT identities")
    check(4, co and all(fnum(r["host_measure_min_worker_bytes"]) > 0 and
                        "worker_imbalance" not in r.get("gate_flags", "") for r in co),
          "every worker advanced; min/mean worker >= 0.7")
    check(5, co and all(fnum(r["overlap_frac"]) >= 0.99 for r in co),
          "host/device overlap >= 99%")
    check(6, co and all(math.isfinite(fnum(r.get("h2d_req_per_op"))) and
                        "window_mismatch" not in r.get("gate_flags", "") for r in co),
          "measured H2D window matched within 5% (proxy gate only)")
    check(7, co and all(r.get("bstat_inflight_underflow") == "0" for r in co),
          "no inflight underflow (occupancy/AXI-latency gate only)")
    drift_ok = True
    for rep in sorted({r["rep"] for r in co}):
        for mode, key in (("lat", "latency_ns_avg"), ("bw", "bw_gib_s")):
            vals = [fnum(r[key]) for r in solo if r["rep"] == rep and r["mode"] == mode]
            limit = max(5, 0.05 * min(vals)) if vals and mode == "lat" else (0.03 * min(vals) if vals else 0)
            drift_ok &= len(vals) == 2 and max(vals) - min(vals) <= limit
    check(8, solo and drift_ok, "before/after solo drift within 3% BW; max(5 ns,5%) latency")
    check(9, solo and all(90 <= fnum(r["latency_ns_avg"]) <= 150 if r["mode"] == "lat"
                         else 0.9 * 23.5657 <= fnum(r["bw_gib_s"]) <= 1.05 * 23.84186 for r in solo),
          "solo agrees with the established HMC-hit floor (120 ns / 23.5657 GiB/s)")
    min_reps = min(3, int((manifest or {}).get("reps", 3)))
    check(10, summary and all(s["n_lat"] >= min_reps and s["n_bw"] >= min_reps for s in summary),
          f"at least {min_reps} valid rep(s)/mode/W")
    return checks


def schema3_knee_bw(rows, summary):
    solos = [fnum(r["bw_gib_s"]) for r in rows if r["arm"] in ("solo_before", "solo_after")
             and r["mode"] == "bw" and r["rc"] == "0"]
    threshold = max(0.03, 3 * _stdev(solos) / _mean(solos)) if solos else float("nan")
    points = sorted(summary, key=lambda s: s["host_ws_bytes"])
    for a, b in zip(points, points[1:]):
        if a["valid"] and b["valid"] and all(s["bw_vs_solo_mean"] < 1 - threshold for s in (a, b)):
            return a["host_ws_bytes"], f"drop from interpolated solo > {threshold:.2%} at consecutive W"
    return None, f"no consecutive-W drop > {threshold:.2%} from interpolated solo"


def knee_latency(summary, baseline_max=2 * MIB):
    """Plan 7: first W where latency rises above baseline by
    max(5 ns, 3 * baseline_stdev) for two consecutive W points."""
    base = [s for s in summary if s["valid"] and s["host_ws_bytes"] <= baseline_max]
    if len(base) < 2:
        return None, "baseline needs >= 2 valid W <= 2 MiB (have %d)" % len(base)
    bmean = _mean([s["latency_ns_mean"] for s in base])
    bstd = _stdev([s["latency_ns_mean"] for s in base])
    thresh = max(5.0, 3.0 * bstd)
    pts = [s for s in summary if s["valid"] and s["host_ws_bytes"] > baseline_max]
    pts = sorted(pts, key=lambda s: s["host_ws_bytes"])
    for i in range(len(pts) - 1):
        if (pts[i]["latency_ns_mean"] > bmean + thresh and
                pts[i + 1]["latency_ns_mean"] > bmean + thresh):
            return pts[i]["host_ws_bytes"], \
                "baseline %.1f ns (stdev %.2f), threshold %.2f ns" % (bmean, bstd, thresh)
    return None, "baseline %.1f ns (stdev %.2f), threshold %.2f ns — no knee" % (bmean, bstd, thresh)


def knee_bw(summary, baseline_max=2 * MIB):
    """Plan 7: first W where bw drops below baseline by
    max(3 %, 3 * baseline_stdev) for two consecutive W points."""
    base = [s for s in summary if s["valid"] and s["host_ws_bytes"] <= baseline_max]
    if len(base) < 2:
        return None, "baseline needs >= 2 valid W <= 2 MiB (have %d)" % len(base)
    bmean = _mean([s["bw_gib_s_mean"] for s in base])
    bstd = _stdev([s["bw_gib_s_mean"] for s in base])
    thresh = max(0.03 * bmean, 3.0 * bstd)
    pts = [s for s in summary if s["valid"] and s["host_ws_bytes"] > baseline_max]
    pts = sorted(pts, key=lambda s: s["host_ws_bytes"])
    for i in range(len(pts) - 1):
        if (pts[i]["bw_gib_s_mean"] < bmean - thresh and
                pts[i + 1]["bw_gib_s_mean"] < bmean - thresh):
            return pts[i]["host_ws_bytes"], \
                "baseline %.3f GiB/s (stdev %.4f), threshold %.4f GiB/s" % (bmean, bstd, thresh)
    return None, "baseline %.3f GiB/s (stdev %.4f), threshold %.4f GiB/s — no knee" % (bmean, bstd, thresh)


def sanity_checks(rows, summary, manifest):
    """Plan 8, in order.  Returns a list of (ok: bool, text: str)."""
    if any(r.get("schema_version") == "3" for r in rows):
        return schema3_checks(rows, summary, manifest)
    out = []
    # Manifest is written only when the run closes cleanly (plat_report_close);
    # a crashed run has no manifest.json, so fall back to the result.csv columns.
    first = rows[0] if rows else {}
    host_threads = (manifest or {}).get("host_threads_per_core") or \
        (int(first["host_threads"]) if first.get("host_threads", "").isdigit() else None)
    npairs = (manifest or {}).get("host_physical_cores") or \
        (int(first["host_physical_cores"]) if first.get("host_physical_cores", "").isdigit() else None)
    policy = (manifest or {}).get("host_layout") or \
        next((r["host_range_policy"] for r in rows if r["host_range_policy"]), "")
    # 1. schema 3 accepts the explicitly requested 32 x 1 construction;
    # schema 1/2 remains readable as the historical 32 x 2 construction.
    if manifest is not None:
        ok = (host_threads in (1, 2) and npairs == 32)
        note = "manifest: %s x %s" % (host_threads, npairs)
    else:
        ok = (host_threads in (32, 64) and npairs == 32)
        note = "no manifest (crashed run) — result.csv: %s threads x %s cores" \
            % (host_threads, npairs)
    out.append((ok, "1. 32 physical cores with one or two workers/core (%s)" % note))
    # 2. range policy.
    ok = policy in ("fixed_4MiB_per_physical_core_prefix_sweep",
                    "fixed_per_physical_core_exact_prefix") or \
        "per_core_shared_by_smt_even_odd_lines" in (policy or "") or \
        "per_core_exact_prefix" in (policy or "")
    out.append((ok, "2. host_range_policy is a complete per-core prefix "
                    "policy (recorded: %r)" % policy))
    # 3. every worker must be moving: per cell, the slowest worker's rate
    #    against the per-worker mean of the same cell (host_gib_s is the
    #    64-thread aggregate; comparing min_worker to it directly is wrong
    #    by a factor of host_threads and fails on every healthy row).
    worst = []
    for r in rows:
        if r["arm"] != "co" or int(r["rc"]) != 0:
            continue
        agg = fnum(r["host_gib_s"])
        threads = int(r["host_threads"]) if r["host_threads"] else 64
        if agg > 0 and threads > 0:
            worst.append(fnum(r["host_min_worker_gib_s"]) / (agg / threads))
    ratio = min(worst) if worst else float("nan")
    out.append((ratio >= 0.7,
                "3. min(host_min_worker_gib_s) / (host_gib_s/host_threads) "
                "per co cell >= 0.7 (worst point %.3f)" % ratio))
    # 4. W <= 2 MiB latency close to solo anchors.
    solo_lat = [fnum(r["latency_ns_avg"]) for r in rows
                if r["arm"].startswith("solo") and r["mode"] == "lat" and int(r["rc"]) == 0]
    base_lat = [s["latency_ns_mean"] for s in summary
                if s["valid"] and s["host_ws_bytes"] <= 2 * MIB]
    if solo_lat and base_lat:
        sm = _median(solo_lat)
        bm = _mean(base_lat)
        gap = bm - sm
        ok = gap < max(10.0, 0.25 * sm)
        out.append((ok, "4. W<=2MiB latency %.1f ns vs solo anchor median %.1f ns "
                        "(gap %.1f ns)" % (bm, sm, gap)))
    else:
        out.append((False, "4. cannot compare W<=2MiB latency to solo anchors "
                           "(solo rows: %d, baseline points: %d)" % (len(solo_lat), len(base_lat))))
    # 5. 4 MiB/core latency above 2 MiB/core (direction check).
    lat_2m = [s["latency_ns_mean"] for s in summary
              if s["valid"] and s["host_ws_bytes"] == 2 * MIB]
    lat_4m = [s["latency_ns_mean"] for s in summary
              if s["valid"] and s["host_ws_bytes"] == 4 * MIB]
    if lat_2m and lat_4m:
        ok = lat_4m[0] > lat_2m[0]
        out.append((ok, "5. latency at 4 MiB/core (%.1f ns) above 2 MiB/core "
                        "(%.1f ns)" % (lat_4m[0], lat_2m[0])))
    else:
        out.append((False, "5. need valid points at both 2 MiB and 4 MiB "
                           "(got %d / %d)" % (len(lat_2m), len(lat_4m))))
    # 6. h2d_per_op near 0 at ~2 MiB, rising after the knee.
    h2d_2m = [s["h2d_per_op_mean"] for s in summary
              if s["valid"] and s["host_ws_bytes"] == 2 * MIB]
    h2d_4m = [s["h2d_per_op_mean"] for s in summary
              if s["valid"] and s["host_ws_bytes"] == 4 * MIB]
    if h2d_2m and h2d_4m and not (math.isnan(h2d_2m[0]) and math.isnan(h2d_4m[0])):
        ok = (math.isnan(h2d_2m[0]) or h2d_2m[0] < 0.05) and \
            (not math.isnan(h2d_4m[0])) and h2d_4m[0] > (h2d_2m[0] if not math.isnan(h2d_2m[0]) else 0)
        out.append((ok, "6. h2d_per_op at 2 MiB (%.4f) ~0 and rising at 4 MiB "
                        "(%.4f)" % (h2d_2m[0], h2d_4m[0])))
    elif h2d_2m and h2d_4m:
        out.append((True, "6. h2d witness has no records (all empty) — "
                          "check skipped per plan 8.6"))
    else:
        out.append((False, "6. need h2d records at both 2 MiB and 4 MiB "
                           "(got %r / %r)" % (h2d_2m, h2d_4m)))
    # 7. device_completed_ops == device_lines * device_loops on rc==0 rows.
    bad = []
    for r in rows:
        if int(r["rc"]) != 0:
            continue
        try:
            expect = int(r["device_lines"]) * int(r["device_loops"])
        except (ValueError, KeyError):
            continue
        if int(r["device_completed_ops"]) != expect:
            bad.append((r["rep"], r["mode"], r["device_completed_ops"], expect))
    out.append((not bad, "7. device_completed_ops == device_lines*device_loops "
                         "on all rc==0 rows (%d mismatches: %s)" % (len(bad), bad[:3])))
    # 8. device_window_bytes is 262144 everywhere.
    badwin = sorted({r["device_window_bytes"] for r in rows})
    ok = badwin == ["262144"] or badwin == ["262144"] and all(
        int(r["device_window_bytes"]) == 262144 for r in rows)
    out.append((ok, "8. device_window_bytes == 262144 on every row (saw: %s)" % badwin))

    # ---- spec 2026-09-11 fixed-rate-ws-rerun §5.1, checks 9-11 -----------
    # Each is "not applicable = pass" on an unpaced ladder or a schema-1 run.
    paced = [r for r in rows if r["arm"] == "co" and int(r["rc"]) == 0
             and is_paced(r)]
    # 9. every paced co cell delivered its offered rate, or is saturated.
    bad = [(r["host_ws_bytes"], r["rep"], r["mode"], r.get("host_rate_ratio"))
           for r in paced if r.get("rate_ok", "") != "1"
           and r.get("host_saturated", "") != "1"]
    out.append((not bad,
                "9. rate_ok == 1 (or host_saturated == 1) on every paced co "
                "cell (%d paced, %d failures: %s)" % (len(paced), len(bad),
                                                      bad[:3])))
    # 10. the offered rate is FIXED across W: aggregate spread <= 10 %.
    agg = [fnum(r["host_gib_s"]) for r in paced if fnum(r["host_gib_s"]) > 0]
    spread = (max(agg) / min(agg)) if agg else float("nan")
    out.append((not paced or spread <= 1.10,
                "10. host_gib_s max/min across the paced ladder <= 1.10 "
                "(%.3f)" % spread))
    # 11. the admission certificate is in the manifest (paced runs only).
    adm = (manifest or {}).get("host_rate_admission")
    out.append((not paced or bool(isinstance(adm, dict) and adm.get("ok")),
                "11. host_rate_admission present and ok (%r)" % (adm,)))
    return out


def write_summary(summary, path):
    with open(path, "w", newline="") as f:
        f.write(SUMMARY_HEADER + "\n")
        w = csv.DictWriter(f, fieldnames=SUMMARY_HEADER.split(","))
        for s in summary:
            w.writerow({k: s.get(k) for k in SUMMARY_HEADER.split(",")})


def make_figure(summary, out_dir, knee_lat, knee_bw):
    import matplotlib
    matplotlib.use("Agg")
    import matplotlib.pyplot as plt

    pts = [s for s in summary if s["valid"]]
    x = [s["host_ws_bytes"] / MIB for s in pts]
    fig, axes = plt.subplots(2, 2, figsize=(11, 7), sharex=True)
    panels = [
        ("host load (GiB/s)", "host_load_gib_s_mean", "tab:purple"),
        ("H2D requests/s", "h2d_req_s_mean", "tab:orange"),
        ("device BW (GiB/s)", "bw_gib_s_mean", "tab:blue"),
        ("AR stall fraction", "bstat_ar_stall_frac_mean", "tab:green"),
    ]
    for ax, (label, key, color) in zip(axes.flat, panels):
        ys = [s.get(key, float("nan")) for s in pts]
        # schema 1/2 has no measured-window host load; retain its whole-cell
        # field solely for backwards-compatible viewing.
        if key == "host_load_gib_s_mean" and all(math.isnan(y) for y in ys):
            ys = [s["host_gib_s_mean"] for s in pts]
            label = "host load (whole-cell GiB/s)"
        ax.plot(x, ys, "o-", color=color, ms=5)
        ax.axvline(2.0, color="0.75", lw=1, ls="--")
        ax.set_ylabel(label)
        ax.grid(True, alpha=0.3)
    if any(s.get("schema_version") == 3 for s in pts):
        axes[0, 0].lines[0].set_label("bw cell")
        axes[0, 0].plot(x, [s["host_lat_load_gib_s_mean"] for s in pts], "s--",
                         color="0.45", label="lat cell", ms=4)
        axes[0, 1].lines[0].set_label("bw cell")
        axes[0, 1].plot(x, [s["h2d_lat_req_s_mean"] for s in pts], "s--",
                         color="0.45", label="lat cell", ms=4)
        axes[1, 0].lines[0].set_label("hardware frame")
        axes[1, 0].errorbar(x, [s["bw_gib_s_mean"] for s in pts],
                           yerr=[s["bw_gib_s_stdev"] for s in pts],
                           fmt="none", ecolor="tab:blue", capsize=3)
        axes[1, 0].plot(x, [s["device_bw_wall_gib_s_mean"] for s in pts], "s--",
                         color="tab:cyan", label="wall frame", ms=4)
        stall = [s["bstat_ar_stall_frac_mean"] for s in pts]
        if stall and all(math.isfinite(v) and v == 0 for v in stall):
            axes[1, 1].set_ylim(0, 1)
            axes[1, 1].text(0.03, 0.94, "AR stall = 0 at all W", va="top",
                            transform=axes[1, 1].transAxes, fontsize=9)
        occ = axes[1, 1].twinx()
        occ.plot(x, [s["bstat_rd_inflight_mean"] for s in pts], "s--",
                 color="tab:brown", label="mean inflight", ms=4)
        occ.set_ylabel("mean reads inflight (bw cell)", color="tab:brown")
        for ax in axes.flat:
            if ax.get_legend_handles_labels()[1]: ax.legend(fontsize=8)
    axes[1, 0].set_xlabel("host working set per physical core (MiB)")
    axes[1, 1].set_xlabel("host working set per physical core (MiB)")
    fig.suptitle("host WS vs 256 KiB RdShared victim (BW panels use bw cells)")
    fig.tight_layout()

    caption = ("Host load includes cache hits; device: 256 KiB RdShared loop, port 1. "
               "BW error bars: ±1 SD across reps; dashed vertical: 2 MiB/core.")
    fig.text(0.01, 0.005, caption, fontsize=8, color="0.3")
    fig.savefig(os.path.join(out_dir, "figure_host_ws_knee.png"), dpi=150)
    fig.savefig(os.path.join(out_dir, "figure_host_ws_knee.pdf"))
    plt.close(fig)
    if any(s.get("schema_version") == 3 for s in pts):
        fig, ax = plt.subplots(figsize=(7, 4))
        ax.errorbar(x, [s["latency_ns_mean"] for s in pts],
                    yerr=[s["latency_ns_stdev"] for s in pts], fmt="o-",
                    label="serialized cell mean", color="tab:red")
        ax.plot(x, [s["device_bw_axi_mean_ns_mean"] for s in pts], "s-",
                label="concurrent cell AXI mean (BSTAT)", color="tab:blue")
        ax.set(xlabel="host working set per physical core (MiB)", ylabel="latency (ns)")
        ax.grid(alpha=0.3)
        ax.legend()
        fig.tight_layout()
        fig.savefig(os.path.join(out_dir, "device_latency_modes.png"), dpi=160)
        fig.savefig(os.path.join(out_dir, "device_latency_modes.pdf"))
        plt.close(fig)
    plt.close(fig)


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--csv", "--raw", dest="csv_path", required=True,
                    help="path to result.csv (the raw cell rows)")
    ap.add_argument("--manifest", default=None, help="path to manifest.json")
    ap.add_argument("--out-dir", default=None,
                    help="where to write outputs (default: result.csv's dir)")
    args = ap.parse_args()

    out_dir = args.out_dir or os.path.dirname(os.path.abspath(args.csv_path))
    cols, rows = load_raw(args.csv_path)
    rows = [r for r in rows if not r.get("arm", "").endswith("_cha")]
    if "arm" not in cols:
        sys.exit("result.csv has no 'arm' column — wrong file or old schema?")
    manifest = None
    if args.manifest:
        with open(args.manifest) as f:
            manifest = json.load(f)
    run_id = (manifest or {}).get("run_id") or \
        os.path.basename(os.path.dirname(os.path.abspath(args.csv_path)))

    summary = build_summary(rows, run_id)
    write_summary(summary, os.path.join(out_dir, "summary.csv"))

    knee_lat_bytes, lat_note = knee_latency(summary)
    knee_bw_bytes, bw_note = knee_bw(summary)
    if any(r.get("schema_version") == "3" for r in rows):
        knee_bw_bytes, bw_note = schema3_knee_bw(rows, summary)
    try:
        make_figure(summary, out_dir, knee_lat_bytes, knee_bw_bytes)
        fig_note = "figure_host_ws_knee.png/pdf"
    except ImportError as e:
        # A missing matplotlib (root cannot import the --user install) must
        # not cost the run its summary, knee and checks.
        fig_note = "figure SKIPPED (%s)" % e
        print("[plot_host_ws_knee] %s" % fig_note, file=sys.stderr)

    checks = sanity_checks(rows, summary, manifest)

    lines = []
    lines.append("knee_latency_bytes = %s" % (knee_lat_bytes if knee_lat_bytes else "none"))
    lines.append("  (%s)" % lat_note)
    lines.append("knee_bw_bytes = %s" % (knee_bw_bytes if knee_bw_bytes else "none"))
    lines.append("  (%s)" % bw_note)
    if knee_lat_bytes and knee_bw_bytes and knee_lat_bytes != knee_bw_bytes:
        lines.append("knees disagree — trust latency (open-loop bw can hide "
                     "DCOH misses; plan section 7)")
    lines.append("")
    lines.append("sanity checks:")
    for ok, text in checks:
        lines.append("[%s] %s" % ("PASS" if ok else "FAIL", text))
    report = "\n".join(lines)
    print(report)
    with open(os.path.join(out_dir, "knee_report.txt"), "w") as f:
        f.write(report + "\n")
    # The same verdicts, machine-readable, for run_host_ws_knee_paced.py's
    # campaign.json. The text above stays the human copy.
    with open(os.path.join(out_dir, "knee_report.json"), "w") as f:
        json.dump({
            "run_id": run_id,
            "paced": any(is_paced(r) for r in rows if r["arm"] == "co"),
            "knee_latency_bytes": knee_lat_bytes,
            "knee_latency_note": lat_note,
            "knee_bw_bytes": knee_bw_bytes,
            "knee_bw_note": bw_note,
            "valid_points": sum(1 for s in summary if s["valid"]),
            "w_points": len(summary),
            "checks": [{"n": text.split(".", 1)[0], "ok": bool(ok),
                        "text": text} for ok, text in checks],
        }, f, indent=2)
    print("summary.csv / %s / knee_report.txt / knee_report.json written "
          "to %s" % (fig_note, out_dir))


if __name__ == "__main__":
    main()
