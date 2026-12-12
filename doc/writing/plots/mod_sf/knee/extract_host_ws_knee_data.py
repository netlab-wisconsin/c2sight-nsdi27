#!/usr/bin/env python3
"""Extract the host-WS-knee paper figure's frozen data from one run.

Contract: doc/writing/plots/mod_sf/knee/implementation_plan.md sections 3
and 5.  Reduces a host_ws_knee_probe result.csv to the per-W derived table
that plot_host_ws_knee.py draws, plus provenance.json.  Run as a normal user:

    python3 doc/writing/plots/mod_sf/knee/extract_host_ws_knee_data.py \
        --run-dir log/sf_cliff_two_sided/20260814_023231/D_host_ws_knee

Writes data/host_ws_knee.csv and data/provenance.json next to this script.

Fail loudly on (plan 5): fewer than 13 valid W points; a valid point with
fewer than 3 latency or 3 bandwidth reps; device_window_bytes not fixed at
262144 across the source rows; a knee that disagrees with an existing
provenance.json; h2d_lat_per_op_mean accidentally equal to the mixed
(lat+bw) h2d mean at the damage steps.

PACED MODE (spec doc/specs/2026-09-11-fixed-rate-ws-rerun-ds.zh.md §7.3):

    python3 doc/writing/plots/mod_sf/knee/extract_host_ws_knee_data.py \
        --run-dir-main log/sf_cliff_two_sided/<stamp>_paced/A2_paced_r192 \
        --run-dir-ctrl <A1 dir>,<A1b dir>,<A3 dir>

writes data/host_ws_knee_paced.csv (the paced main ladder: the columns above
plus host_rate_ratio_min/max, n_rate_ok, n_saturated),
data/host_ws_knee_paced_ctrl.csv (the control ladders, a `ladder` column
first: unpaced_pf_on / unpaced_pf_off / paced_r<R>) and
data/provenance_paced.json.  It NEVER touches data/host_ws_knee.csv or
data/provenance.json: a new freeze goes into new files (spec §7.3).  Every
fail-loud rule above applies to every ladder, plus one: on a paced ladder a W
point is valid only when each of its co cells delivered its offered rate or
is `saturated` (spec §5.1 check 9).
"""
import argparse
import csv
import datetime
import json
import math
import os
import sys

MIB = 2 ** 20
BASELINE_MAX_BYTES = 2 * MIB          # plan 3: knee baseline rows = co, W <= 2 MiB

HERE = os.path.dirname(os.path.abspath(__file__))
REPO = os.path.join(HERE, "..", "..", "..", "..", "..")
DATA_DIR = os.path.join(HERE, "data")

# The knee rule lives in the experiment's own analyzer (plan 3 specifies the
# same algorithm); one copy, imported here so the paper figure cannot drift
# from the run's analysis/ summary.
sys.path.insert(0, os.path.join(REPO, "python", "experiments", "sf_cliff_two_sided"))
from plot_host_ws_knee import knee_latency, knee_bw  # noqa: E402

REQUIRED_COLS = ["arm", "mode", "rc", "overlap_frac", "bstat_ok", "device_hint",
                 "device_window_bytes", "host_range_policy", "host_ws_bytes",
                 "latency_ns_avg", "bw_gib_s", "h2d_per_op", "host_gib_s"]

# Plan 3, verbatim; the predicate strings go into provenance.json.
FILTERS = [
    ('arm == "co"', lambda r: r["arm"] == "co"),
    ("rc == 0", lambda r: int(r["rc"]) == 0),
    ("overlap_frac >= 0.99", lambda r: fnum(r["overlap_frac"]) >= 0.99),
    ("bstat_ok is empty or bstat_ok == 1",
     lambda r: r["bstat_ok"] == "" or int(r["bstat_ok"]) == 1),
    ('device_hint == "shared"', lambda r: r["device_hint"] == "shared"),
    ("device_window_bytes == 262144",
     lambda r: int(r["device_window_bytes"]) == 262144),
    ('host_range_policy == "per_core_shared_by_smt_even_odd_lines"',
     lambda r: r["host_range_policy"] == "per_core_shared_by_smt_even_odd_lines"),
]

# host_gib_s_mean scope — plan 3: "Prefer both modes because host pressure is
# intended to wrap both cells."  Recorded in provenance so the choice is auditable.
HOST_GIBS_SCOPE = "both modes (all co rows at the W)"

OUT_HEADER = ("host_ws_bytes,host_ws_mib,n_lat,n_bw,latency_ns_mean,"
              "latency_ns_median,latency_ns_stdev,bw_gib_s_mean,bw_gib_s_median,"
              "bw_gib_s_stdev,h2d_lat_per_op_mean,h2d_lat_per_op_min,"
              "h2d_lat_per_op_max,h2d_bw_per_op_mean,host_gib_s_mean,"
              "latency_vs_solo,valid")

# Expected damage steps, MiB/core (plan 3's expected table).  The lat-only h2d
# must be ~2x the mixed (lat+bw) h2d there because the open-loop bw rows run
# ~32x more device ops; an extraction that mixes modes back in silently halves
# the slope denominator.
DAMAGE_STEPS_MIB = (2.75, 3.5, 3.75, 4.0)
MIXED_DILUTION_MIN = 1.5

# Spec 2026-09-11 §7.3: the paced freeze's own files and its four extra
# columns.  The control file carries the ladder name first.
PACED_CSV = "host_ws_knee_paced.csv"
PACED_CTRL_CSV = "host_ws_knee_paced_ctrl.csv"
PACED_PROV = "provenance_paced.json"
RATE_COLS = "host_rate_ratio_min,host_rate_ratio_max,n_rate_ok,n_saturated"
OUT_HEADER_PACED = OUT_HEADER + "," + RATE_COLS
CTRL_HEADER = "ladder," + OUT_HEADER_PACED


def fnum(v):
    try:
        return float(v)
    except (TypeError, ValueError):
        return float("nan")


def mean(xs):
    return sum(xs) / len(xs) if xs else float("nan")


def stdev(xs):
    if len(xs) < 2:
        return 0.0
    m = mean(xs)
    return math.sqrt(sum((x - m) ** 2 for x in xs) / (len(xs) - 1))


def median(xs):
    s = sorted(xs)
    if not s:
        return float("nan")
    n = len(s)
    return s[n // 2] if n % 2 else (s[n // 2 - 1] + s[n // 2]) / 2.0


def load_rows(csv_path):
    with open(csv_path, newline="") as f:
        rd = csv.DictReader(f)
        cols = rd.fieldnames
        rows = list(rd)
    return cols, rows


def build_table(rows, solo_latency_ns):
    """Plan 3: group filtered co rows by host_ws_bytes, one derived row per W."""
    by_w = {}
    for r in rows:
        by_w.setdefault(int(r["host_ws_bytes"]), []).append(r)

    groups = []
    for w in sorted(by_w):
        rows_w = by_w[w]
        lat = [fnum(r["latency_ns_avg"]) for r in rows_w if r["mode"] == "lat"]
        bw = [fnum(r["bw_gib_s"]) for r in rows_w if r["mode"] == "bw"]
        h2d_lat = [fnum(r["h2d_per_op"]) for r in rows_w
                   if r["mode"] == "lat" and r["h2d_per_op"] != ""]
        h2d_bw = [fnum(r["h2d_per_op"]) for r in rows_w
                  if r["mode"] == "bw" and r["h2d_per_op"] != ""]
        host = [fnum(r["host_gib_s"]) for r in rows_w]  # both modes, plan 3
        n_lat, n_bw = len(lat), len(bw)
        groups.append({
            "host_ws_bytes": w,
            "host_ws_mib": w / MIB,
            "n_lat": n_lat,
            "n_bw": n_bw,
            "latency_ns_mean": mean(lat),
            "latency_ns_median": median(lat),
            "latency_ns_stdev": stdev(lat),
            "bw_gib_s_mean": mean(bw),
            "bw_gib_s_median": median(bw),
            "bw_gib_s_stdev": stdev(bw),
            "h2d_lat_per_op_mean": mean(h2d_lat),
            "h2d_lat_per_op_min": min(h2d_lat) if h2d_lat else float("nan"),
            "h2d_lat_per_op_max": max(h2d_lat) if h2d_lat else float("nan"),
            "h2d_bw_per_op_mean": mean(h2d_bw),
            "host_gib_s_mean": mean(host),
            "latency_vs_solo": mean(lat) / solo_latency_ns if solo_latency_ns else float("nan"),
            "valid": 1 if (n_lat >= 3 and n_bw >= 3) else 0,
        })
        # Spec 2026-09-11 §5.1 check 9, the same rule as the run analyzer's
        # build_summary(): a paced point is a fixed-rate measurement only if
        # every co cell delivered its offered rate or is `saturated`.
        paced = [r for r in rows_w
                 if fnum(r.get("host_rate_gib_s_target", "-1")) > 0]
        if paced:
            ratios = [fnum(r["host_rate_ratio"]) for r in paced
                      if r.get("host_rate_ratio", "") != ""]
            n_ok = sum(1 for r in paced if r.get("rate_ok", "") == "1")
            n_sat = sum(1 for r in paced if r.get("rate_ok", "") != "1"
                        and r.get("host_saturated", "") == "1")
            groups[-1].update(
                host_rate_ratio_min=min(ratios) if ratios else float("nan"),
                host_rate_ratio_max=max(ratios) if ratios else float("nan"),
                n_rate_ok=n_ok, n_saturated=n_sat)
            if n_ok + n_sat != n_lat + n_bw:
                groups[-1]["valid"] = 0
        else:
            groups[-1].update(host_rate_ratio_min="", host_rate_ratio_max="",
                              n_rate_ok="", n_saturated="")
    return groups


def reduce_ladder(run_dir):
    """Spec 2026-09-11 §7.3: one ladder of the paced campaign, reduced and
    checked by the SAME rules as the 2026-08-14 freeze.  Exits loudly, naming
    the run, on any failure.  Returns (groups, provenance section)."""
    tag = os.path.basename(os.path.normpath(run_dir))
    csv_path = os.path.join(run_dir, "result.csv")
    if not os.path.isfile(csv_path):
        sys.exit("%s: no result.csv" % tag)
    cols, rows = load_rows(csv_path)
    missing = [c for c in REQUIRED_COLS if c not in cols]
    if missing:
        sys.exit("%s: result.csv missing required columns: %s"
                 % (tag, ", ".join(missing)))
    wins = {r["device_window_bytes"] for r in rows}
    if wins != {"262144"}:
        sys.exit("%s: device_window_bytes not fixed at 262144, saw %s"
                 % (tag, sorted(wins)))
    filtered = [r for r in rows if all(p(r) for _, p in FILTERS)]
    if not filtered:
        sys.exit("%s: no rows survive the filter" % tag)
    solo_lat = [fnum(r["latency_ns_avg"]) for r in rows
                if r["arm"] in ("solo_before", "solo_after") and r["mode"] == "lat"]
    solo_bw = [fnum(r["bw_gib_s"]) for r in rows
               if r["arm"] in ("solo_before", "solo_after") and r["mode"] == "bw"]
    solo_latency_ns = median(solo_lat)
    groups = build_table(filtered, solo_latency_ns)
    valid = [g for g in groups if g["valid"]]
    if len(valid) < 13:
        bad = [g["host_ws_mib"] for g in groups if not g["valid"]]
        sys.exit("%s: only %d valid W points, need >= 13 (invalid: %s)"
                 % (tag, len(valid), bad))
    short = [g["host_ws_mib"] for g in valid if g["n_lat"] < 3 or g["n_bw"] < 3]
    if short:
        sys.exit("%s: valid point(s) with < 3 reps: %s" % (tag, short))
    mixed_h2d = {}
    for r in filtered:
        if r["h2d_per_op"] != "":
            mixed_h2d.setdefault(int(r["host_ws_bytes"]), []).append(fnum(r["h2d_per_op"]))
    for g in valid:
        if g["host_ws_mib"] not in DAMAGE_STEPS_MIB:
            continue
        lat_only = g["h2d_lat_per_op_mean"]
        mixed = mean(mixed_h2d.get(g["host_ws_bytes"], []))
        if not math.isnan(lat_only) and not math.isnan(mixed) \
                and lat_only < MIXED_DILUTION_MIN * mixed:
            sys.exit("%s: h2d_lat_per_op_mean looks like the mixed mean at "
                     "%.2f MiB/core (%.4g vs %.4g)" % (tag, g["host_ws_mib"],
                                                       lat_only, mixed))
    knee_lat_bytes, lat_note = knee_latency(valid, BASELINE_MAX_BYTES)
    knee_bw_bytes, bw_note = knee_bw(valid, BASELINE_MAX_BYTES)

    manifest = {}
    mpath = os.path.join(run_dir, "manifest.json")
    if os.path.isfile(mpath):
        with open(mpath) as f:
            manifest = json.load(f)
    tgt = fnum(filtered[0].get("host_rate_gib_s_target", "-1"))
    pf = filtered[0].get("host_prefetch", "")
    ladder = ("paced_r%g" % tgt) if tgt > 0 else \
        ("unpaced_pf_%s" % pf if pf else "unpaced_20260814")
    co_ok = [r for r in rows if r["arm"] == "co" and int(r["rc"]) == 0]
    agg = [fnum(r["host_gib_s"]) for r in co_ok if fnum(r["host_gib_s"]) > 0]
    ratios = [fnum(r["host_rate_ratio"]) for r in co_ok
              if r.get("host_rate_ratio", "") != ""]
    damage = {}
    for g in valid:
        if g["latency_vs_solo"] > 1.02 and g["h2d_lat_per_op_mean"] > 0:
            damage[str(g["host_ws_mib"])] = {
                "latency_ns_mean": g["latency_ns_mean"],
                "h2d_lat_per_op_mean": g["h2d_lat_per_op_mean"],
                "slope_ns_per_snoop": (g["latency_ns_mean"] - solo_latency_ns)
                / g["h2d_lat_per_op_mean"]}
    section = {
        "ladder": ladder,
        "source_run_dir": os.path.abspath(run_dir),
        "source_csv": os.path.relpath(csv_path, REPO),
        "git_sha": manifest.get("git_sha"),
        "host_rate_gib_s_target": tgt if tgt > 0 else -1,
        "host_prefetch": pf or None,
        "msr_1a4_before_run": manifest.get("msr_1a4_before_run"),
        "host_rate_admission": manifest.get("host_rate_admission"),
        "row_counts": {"input": len(rows), "filtered_co": len(filtered),
                       "solo_lat_reps": len(solo_lat),
                       "solo_bw_reps": len(solo_bw),
                       "w_points": len(groups), "valid_points": len(valid)},
        "filters": [name for name, _ in FILTERS] + [
            "paced ladders: a W point is valid only if n_rate_ok + "
            "n_saturated == n_lat + n_bw (spec 2026-09-11 §5.1 check 9)"],
        "solo": {"solo_latency_ns_median": solo_latency_ns,
                 "solo_bw_gib_s_median": median(solo_bw)},
        "knee": {"baseline_max_bytes": BASELINE_MAX_BYTES,
                 "latency_bytes": knee_lat_bytes,
                 "latency_mib_core": (knee_lat_bytes / MIB) if knee_lat_bytes else None,
                 "latency_note": lat_note,
                 "bw_bytes": knee_bw_bytes, "bw_note": bw_note},
        # "The offered load was fixed at R" is quoted from HERE (spec §5.3):
        # the co cells' own aggregate, max/min across the whole ladder.
        "host_rate": {
            "host_gib_s_min": min(agg) if agg else None,
            "host_gib_s_max": max(agg) if agg else None,
            "host_gib_s_spread": (max(agg) / min(agg)) if agg else None,
            "host_rate_ratio_min": min(ratios) if ratios else None,
            "host_rate_ratio_max": max(ratios) if ratios else None,
            "n_rate_ok": sum(1 for r in co_ok if r.get("rate_ok") == "1"),
            "n_rate_fail": sum(1 for r in co_ok if r.get("rate_ok") == "0"),
            "n_saturated": sum(1 for r in co_ok
                               if r.get("host_saturated") == "1"),
        },
        "host_gib_s_scope": HOST_GIBS_SCOPE,
        "damage_slopes_ns_per_snoop": damage,
    }
    return groups, section


def write_rows(path, header, groups, ladder=None):
    with open(path, "w", newline="") as f:
        f.write(header + "\n")
        wtr = csv.DictWriter(f, fieldnames=header.split(","),
                             extrasaction="ignore")
        for g in groups:
            wtr.writerow(dict(g, ladder=ladder) if ladder else g)


def main_paced(main_dir, ctrl_dirs, out_dir=None):
    """Spec 2026-09-11 §7.3: freeze the paced campaign into NEW files.

    @out_dir defaults to this figure's data/.  A CANDIDATE freeze -- before
    the user has picked the run (plan, Global Constraints) -- goes under log/
    instead, so the paper's data/ is not touched until then."""
    DATA_DIR = out_dir or globals()["DATA_DIR"]
    groups, main_sec = reduce_ladder(main_dir)
    if not main_sec["host_rate_gib_s_target"] or main_sec["host_rate_gib_s_target"] <= 0:
        sys.exit("--run-dir-main must be a PACED ladder (host_rate_gib_s_target "
                 "> 0); %s is %s" % (main_dir, main_sec["ladder"]))
    ctrl = {}
    for d in ctrl_dirs:
        g, sec = reduce_ladder(d)
        if sec["ladder"] in ctrl or sec["ladder"] == main_sec["ladder"]:
            sys.exit("two ladders share the name %s" % sec["ladder"])
        ctrl[sec["ladder"]] = (g, sec)

    prov_path = os.path.join(DATA_DIR, PACED_PROV)
    if os.path.isfile(prov_path):
        with open(prov_path) as f:
            old = json.load(f)
        for name, sec in [("main", main_sec)] + [(k, v[1]) for k, v in ctrl.items()]:
            was = (old.get("main") if name == "main"
                   else old.get("ctrl", {}).get(name)) or {}
            wk, nk = was.get("knee", {}), sec["knee"]
            if was and (wk.get("latency_bytes"), wk.get("bw_bytes")) != \
                    (nk["latency_bytes"], nk["bw_bytes"]):
                sys.exit("%s: computed knee %s disagrees with the existing %s"
                         % (name, (nk["latency_bytes"], nk["bw_bytes"]),
                            PACED_PROV))

    os.makedirs(DATA_DIR, exist_ok=True)
    write_rows(os.path.join(DATA_DIR, PACED_CSV), OUT_HEADER_PACED, groups)
    with open(os.path.join(DATA_DIR, PACED_CTRL_CSV), "w", newline="") as f:
        f.write(CTRL_HEADER + "\n")
        wtr = csv.DictWriter(f, fieldnames=CTRL_HEADER.split(","),
                             extrasaction="ignore")
        for name, (g, _) in ctrl.items():
            for row in g:
                wtr.writerow(dict(row, ladder=name))
    prov = {
        "spec": "doc/specs/2026-09-11-fixed-rate-ws-rerun-ds.zh.md §7.3",
        "campaign_dir": os.path.dirname(os.path.abspath(main_dir)),
        "extract_script": os.path.relpath(os.path.abspath(__file__), REPO),
        "main": main_sec,
        "ctrl": {k: v[1] for k, v in ctrl.items()},
        "notes": [
            "data/host_ws_knee.csv and data/provenance.json (the 2026-08-14 "
            "free-running run) are untouched by this freeze.",
            "h2d counts bracket the whole cell (cold+warm+measured); slope "
            "denominators are mode=lat rows only.",
            "host_saturated was decided offline by run_host_ws_knee_paced.py "
            "against the unpaced prefetch-off ladder (spec §5.1).",
        ],
        "generated_utc": datetime.datetime.now(datetime.timezone.utc)
                           .isoformat(timespec="seconds"),
    }
    with open(prov_path, "w") as f:
        json.dump(prov, f, indent=2)
        f.write("\n")
    for name, sec in [("main " + main_sec["ladder"], main_sec)] + \
            [(k, v[1]) for k, v in ctrl.items()]:
        k = sec["knee"]["latency_mib_core"]
        hr = sec["host_rate"]
        print("%-24s knee %s MiB/core; host_gib_s %s-%s (spread %s); "
              "rate_ok %d, fail %d, saturated %d"
              % (name, k if k else "none",
                 "%.1f" % hr["host_gib_s_min"] if hr["host_gib_s_min"] else "-",
                 "%.1f" % hr["host_gib_s_max"] if hr["host_gib_s_max"] else "-",
                 "%.3f" % hr["host_gib_s_spread"] if hr["host_gib_s_spread"] else "-",
                 hr["n_rate_ok"], hr["n_rate_fail"], hr["n_saturated"]))
    for p in (PACED_CSV, PACED_CTRL_CSV, PACED_PROV):
        print("wrote %s" % os.path.relpath(os.path.join(DATA_DIR, p), REPO))


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--run-dir",
                    help="the 2026-08-14 figure: the run directory behind "
                         "data/host_ws_knee.csv")
    ap.add_argument("--run-dir-main",
                    help="spec 2026-09-11: the paced main ladder (A2)")
    ap.add_argument("--run-dir-ctrl", default="",
                    help="spec 2026-09-11: comma list of the control ladders "
                         "(A1, A1b, A3)")
    ap.add_argument("--out-dir", default=None,
                    help="paced freeze only: write here instead of data/ "
                         "(a candidate under log/ before the user picks "
                         "the run)")
    args = ap.parse_args()
    if bool(args.run_dir) == bool(args.run_dir_main):
        sys.exit("give exactly one of --run-dir (the 2026-08-14 freeze) or "
                 "--run-dir-main (the paced freeze, spec 2026-09-11)")
    if args.run_dir_main:
        return main_paced(args.run_dir_main,
                          [d for d in args.run_dir_ctrl.split(",") if d],
                          args.out_dir)

    csv_path = os.path.join(args.run_dir, "result.csv")
    manifest_path = os.path.join(args.run_dir, "manifest.json")
    if not os.path.isfile(csv_path):
        sys.exit("no result.csv at %s" % csv_path)

    cols, rows = load_rows(csv_path)
    missing = [c for c in REQUIRED_COLS if c not in cols]
    if missing:
        sys.exit("result.csv missing required columns: %s" % ", ".join(missing))

    # device_window_bytes fixed at 256 KiB across ALL source rows (plan 5).
    wins = {r["device_window_bytes"] for r in rows}
    if wins != {"262144"}:
        sys.exit("device_window_bytes not fixed at 262144, saw %s" % sorted(wins))

    filtered = [r for r in rows if all(p(r) for _, p in FILTERS)]
    if not filtered:
        sys.exit("no rows survive the filter")

    # Solo baselines (plan 3): median across solo reps, lat and bw.
    solo_lat = [fnum(r["latency_ns_avg"]) for r in rows
                if r["arm"] in ("solo_before", "solo_after") and r["mode"] == "lat"]
    solo_bw = [fnum(r["bw_gib_s"]) for r in rows
               if r["arm"] in ("solo_before", "solo_after") and r["mode"] == "bw"]
    solo_latency_ns = median(solo_lat)
    solo_bw_gib_s = median(solo_bw)

    groups = build_table(filtered, solo_latency_ns)
    valid = [g for g in groups if g["valid"]]

    # Plan 5 fail conditions 1-2.
    if len(valid) < 13:
        sys.exit("only %d valid W points, need >= 13" % len(valid))
    short = [g["host_ws_bytes"] / MIB for g in valid if g["n_lat"] < 3 or g["n_bw"] < 3]
    if short:
        sys.exit("valid point(s) with < 3 reps: %s" % short)

    # Plan 5 fail condition 5: lat-only h2d must not equal the mixed mean at
    # the damage steps (the bw rows dilute it ~2x by running 32x more ops).
    mixed_h2d = {}
    for r in filtered:
        if r["h2d_per_op"] != "":
            mixed_h2d.setdefault(int(r["host_ws_bytes"]), []).append(fnum(r["h2d_per_op"]))
    dilution_fail = []
    for g in valid:
        if g["host_ws_mib"] not in DAMAGE_STEPS_MIB:
            continue
        lat_only = g["h2d_lat_per_op_mean"]
        mixed = mean(mixed_h2d.get(g["host_ws_bytes"], []))
        if not math.isnan(lat_only) and not math.isnan(mixed) and lat_only < MIXED_DILUTION_MIN * mixed:
            dilution_fail.append((g["host_ws_mib"], lat_only, mixed))
    if dilution_fail:
        sys.exit("h2d_lat_per_op_mean looks like the mixed mean at the damage "
                 "steps (W, lat-only, mixed): %s" % dilution_fail)

    # Plan 3 knee rule (imported from the experiment analyzer).
    knee_lat_bytes, lat_note = knee_latency(valid, BASELINE_MAX_BYTES)
    knee_bw_bytes, bw_note = knee_bw(valid, BASELINE_MAX_BYTES)

    # Re-run guard (plan 5 fail condition 4).
    prov_path = os.path.join(DATA_DIR, "provenance.json")
    if os.path.isfile(prov_path):
        with open(prov_path) as f:
            old = json.load(f)
        old_knee = (old.get("knee", {}).get("latency_bytes"),
                    old.get("knee", {}).get("bw_bytes"))
        if old_knee != (knee_lat_bytes, knee_bw_bytes):
            sys.exit("computed knee %s disagrees with existing provenance %s"
                     % ((knee_lat_bytes, knee_bw_bytes), old_knee))

    os.makedirs(DATA_DIR, exist_ok=True)

    with open(os.path.join(DATA_DIR, "host_ws_knee.csv"), "w", newline="") as f:
        f.write(OUT_HEADER + "\n")
        wtr = csv.DictWriter(f, fieldnames=OUT_HEADER.split(","),
                             extrasaction="ignore")
        for g in groups:
            wtr.writerow(g)

    manifest = {}
    if os.path.isfile(manifest_path):
        with open(manifest_path) as f:
            manifest = json.load(f)

    damage_slopes = {}
    for g in valid:
        if g["host_ws_mib"] in DAMAGE_STEPS_MIB:
            damage_slopes[str(g["host_ws_mib"])] = {
                "latency_ns_mean": g["latency_ns_mean"],
                "h2d_lat_per_op_mean": g["h2d_lat_per_op_mean"],
                "slope_ns_per_snoop": ((g["latency_ns_mean"] - solo_latency_ns)
                                       / g["h2d_lat_per_op_mean"])
                if g["h2d_lat_per_op_mean"] else None,
            }

    prov = {
        "source_run_dir": os.path.abspath(args.run_dir),
        "source_csv": os.path.relpath(csv_path, REPO),
        "git_sha": manifest.get("git_sha"),
        "extract_script": os.path.relpath(os.path.abspath(__file__), REPO),
        "row_counts": {
            "input": len(rows),
            "filtered_co": len(filtered),
            "solo_lat_reps": len(solo_lat),
            "solo_bw_reps": len(solo_bw),
            "w_points": len(groups),
            "valid_points": len(valid),
        },
        "filters": [name for name, _ in FILTERS],
        "solo": {
            "solo_latency_ns_median": solo_latency_ns,
            "solo_bw_gib_s_median": solo_bw_gib_s,
        },
        "knee": {
            "baseline_max_bytes": BASELINE_MAX_BYTES,
            "latency_bytes": knee_lat_bytes,
            "latency_mib_core": (knee_lat_bytes / MIB) if knee_lat_bytes else None,
            "latency_note": lat_note,
            "bw_bytes": knee_bw_bytes,
            "bw_note": bw_note,
        },
        "host_gib_s_scope": HOST_GIBS_SCOPE,
        "damage_slopes_ns_per_snoop": damage_slopes,
        "notes": [
            "overlap_frac on co rows was patched to 1.0 in the source CSV "
            "(the shipped binary pre-dated the overlap column; see "
            "doc/opened_issues/sf_cliff_two_sided/host_ws_knee.md section 6).",
            "h2d counts bracket the whole cell (cold+warm+measured); the "
            "per-op slope divides the same bracketing out at every point.",
            "slope denominators are mode=lat rows only, never the mixed mean.",
        ],
        "generated_utc": datetime.datetime.now(datetime.timezone.utc)
                           .isoformat(timespec="seconds"),
    }
    with open(prov_path, "w") as f:
        json.dump(prov, f, indent=2)
        f.write("\n")

    # Audit table (plan 5): W/core, latency, bandwidth, h2d_lat/op, dlat/h2d.
    print("W/core   lat ns   bw GiB/s   h2d_lat/op   dlat/h2d_lat (ns/snoop)")
    for g in valid:
        slope = ((g["latency_ns_mean"] - solo_latency_ns) / g["h2d_lat_per_op_mean"]
                 if g["h2d_lat_per_op_mean"] else float("nan"))
        print("%-8.2f %-8.3f %-10.4f %-12.6g %s"
              % (g["host_ws_mib"], g["latency_ns_mean"], g["bw_gib_s_mean"],
                 g["h2d_lat_per_op_mean"], ("%.1f" % slope) if not math.isnan(slope) else "-"))
    print("knee_latency = %s MiB/core (%s)" % ((knee_lat_bytes / MIB) if knee_lat_bytes else "none",
                                               lat_note))
    print("knee_bw = %s (%s)" % (("none") if knee_bw_bytes is None else knee_bw_bytes / MIB, bw_note))
    for w_mib, s in damage_slopes.items():
        ok = s["slope_ns_per_snoop"] is not None and 440 <= s["slope_ns_per_snoop"] <= 490
        print("[%s] %s MiB/core slope %.1f ns/snoop (440-490 band)"
              % ("OK" if ok else "WARN", w_mib, s["slope_ns_per_snoop"]))
    print("wrote %s" % os.path.relpath(os.path.join(DATA_DIR, "host_ws_knee.csv"), REPO))
    print("wrote %s" % os.path.relpath(prov_path, REPO))


if __name__ == "__main__":
    main()
