#!/usr/bin/env python3
"""
extract_gdir -- freeze the gdir_bw_lat runs into the CSVs plot_gdir_bwlat.py
draws from.

Design doc (the methodology authority):
  doc/specs/2026-08-21-gdir-bwlat-ds.zh.md
Results owner:
  doc/opened_issues/gdir_bw_lat/README.md
Twin, whose column names and reduction rules this file copies so the two sets
can be read side by side (ds §10):
  doc/writing/plots/_archive/path1/bwlat/extract_ldir.py

WHAT IT READS.

  host, new       log/gdir_bw_lat/gdir_<row>_<mode>_<op>_20260821_1656/
                  (schema 3: shared_rd, shared_wr, unrel_wr)
  host, salvaged  log/home_interference/p2_h_*_20260820_1814/, group == "none"
                  (schema 1) -- that group IS the `unrel_rd` curve (ds §3.2)
  device, new     log/gdir_bw_lat/dev_gdir_*_shared_*/ (per port-1 hint)
  device, salvaged log/device_bw_lat_interf/p2_none_*_20260820_1804/

THE I-BAR IS SAMPLE-LEVEL AND THERE IS NO FALLBACK.  `co_samp_p25/p75_ns` are
pooled from the run's sparse-histogram sink over the rung's repetitions, using
python/lib/sample_pool.py -- the same module and the same nearest-rank rule the
LDir set uses, so one I-bar means the same thing on both families' figures.  A
cell whose sink kept nothing gets EMPTY columns; the plot script refuses to
substitute the across-rep quartiles, which are a different and roughly 50x
narrower quantity.

TWO x AXES, AND THEY ARE NOT INTERCHANGEABLE.  This is the whole reason the
figure set splits each panel in two:

  `unrel`  x = the pressure's achieved bandwidth, 0..128 GiB/s.  Structural
           load: disjoint addresses, the ordinary loaded-latency curve.
  `shared` x = press_cover, 0..1.  The pressure walks the probe's OWN lines, and
           at-most-once caps its rate at the probe's own extent rate (0.57 /
           0.36 / 0.15 GiB/s on the three host rows), so its bandwidth axis is
           200x shorter and carries no information the coverage axis does not.
           Coverage is the DOSE and is what that curve is a function of.

WHICH CELLS ARE REFUSED.  G2 (the pressure was late), G4 (the mode did not do
what its name says) and the at-most-once bug gate mean the cell is not a
measurement of this path, so it is dropped and provenance.json names the gap.
SATURATION IS NOT A REFUSAL: a generator that could not reach its rung because
it hit a physical ceiling -- `unrel_wr` tops out at 53.4 GiB/s of line touches,
because a write is an RFO plus a writeback and that is already 106 GiB/s at the
iMC -- is an ordinary endpoint, and the x axis is the ACHIEVED rate anyway.
Runs taken before 2026-08-21 17:30 raise the rate bit in both directions, so
the direction is recovered from the data (achieved < target = saturation).

Usage:
  python3 extract_gdir.py            # everything
  python3 extract_gdir.py --host     # host panels only
"""

import argparse
import csv
import glob
import json
import math
import os
import subprocess
import sys
from datetime import datetime, timezone

HERE = os.path.dirname(os.path.abspath(__file__))
REPO = os.path.abspath(os.path.join(HERE, "..", "..", "..", "..", ".."))
sys.path.insert(0, os.path.join(REPO, "python", "lib"))
import run_samples                                             # noqa: E402
import sample_pool                                             # noqa: E402

DATA = os.path.join(HERE, "data")
LOG = os.path.join(REPO, "log")

# ── the panels ───────────────────────────────────────────────────────────────
# `new` is a glob under log/gdir_bw_lat/; `salvage` is the 2026-08-20 run whose
# `none` group is the unrel_rd curve.  Pinned by path, never discovered: "the
# newest run of this row" is how a campaign silently starts reading a different
# machine state.
HOST_PANELS = [
    dict(key="intraC", row="gdir_intraC", title="IntraC",
         new="gdir_bw_lat/gdir_intraC_%s_%s_20260821_1656",
         salvage="home_interference/p2_h_s1dram_20260820_1814"),
    dict(key="interC", row="gdir_interC", title="InterC",
         new="gdir_bw_lat/gdir_interC_%s_%s_20260821_1656",
         salvage="home_interference/p2_h_s0dram_far_20260820_1814"),
    dict(key="hdm", row="gdir_hdm", title="Host->HDM",
         new="gdir_bw_lat/gdir_hdm_%s_%s_20260821_1656",
         salvage="home_interference/p2_h_hdm_20260820_1814"),
]

# The device port-1 hint is a CHANNEL, not a curve: `c` (RdShared) allocates in
# the DCOH and is the one that can benefit; `nc` (RdCurr) allocates nothing and
# is the negative control.  The probe spells them `shared` and `nc` on --hint.
DEV_PANELS = [
    dict(key="interD", row="gdir_interD", title="InterD",
         shared="gdir_bw_lat/dev_gdir_gdir_interD_%s_shared_rep7_20260821_1743",
         shared_alt="gdir_bw_lat/dev_gdir_gdir_interD_%s_shared_main_20260821_1738",
         salvage="device_bw_lat_interf/p2_none_%s_d__s1dram_20260820_1804"),
    dict(key="interCD", row="gdir_interCD", title="InterC/D",
         shared="gdir_bw_lat/dev_gdir_gdir_interCD_%s_shared_rep7_20260821_1743",
         shared_alt="gdir_bw_lat/dev_gdir_gdir_interCD_%s_shared_main_20260821_1738",
         salvage="device_bw_lat_interf/p2_none_%s_d__s0dram_20260820_1804"),
]
HINT_DIR = {"c": "shared", "nc": "nc"}      # curve tag -> the probe's --hint

HOST_COLS = [
    "row", "curve", "press_mode", "press_op", "rung",
    "press_target_gib_s",
    "press_achieved_gib_s_median",
    "press_achieved_gib_s_p25", "press_achieved_gib_s_p75",
    "press_cover_median", "press_cover_analytic_median",
    "co_p50_ns_median", "co_p50_ns_p25", "co_p50_ns_p75",
    "co_samp_p25_ns", "co_samp_p50_ns", "co_samp_p75_ns", "co_samp_n",
    "co_p95_ns_median", "solo_p50_ns_median", "delta_p50_ns_median",
    "probe_samples_median", "probe_achieved_gib_s_median",
    "imc_rd_gib_median", "imc_cas_rd_per_op_median",
    "press_late_blocks_sum", "press_dup_lines_sum",
    "reps", "gate_flags", "run_ids",
]
DEV_COLS = [
    "row", "curve", "hint", "rung", "press_k",
    "achieved_bw_gb_s_median", "achieved_bw_gb_s_p25", "achieved_bw_gb_s_p75",
    "press_cover_median",
    "lat_p50_ns_median", "lat_p50_ns_p25", "lat_p50_ns_p75",
    "lat_samp_p25_ns", "lat_samp_p50_ns", "lat_samp_p75_ns", "lat_samp_n",
    "lat_p95_ns_median", "press_lead_min_b_median", "win_kept_median",
    "reps", "invalid", "run_ids",
    # appended 2026-09-04 (author): the device probe's per-run MEAN latency
    # (result.csv lat_mean_ns, FPGA frame), medianed over the rung's reps
    # like lat_p50_ns_median.  The path figures' `Dev W` curve draws it.
    "lat_mean_ns_median"]

# hi_plan.h.  SATURATED (0x02) is an endpoint, never a refusal.
G_SATURATED = 0x02
G_PRESS_RATE = 0x2000
G_COVER = 0x4000
G_PRESS_LATE = 0x8000
G_PRESS_DUP = 0x10000
GATE_NAMES = {G_COVER: "G4 cover", G_PRESS_LATE: "G2 press-late",
              G_PRESS_DUP: "at-most-once broken", G_PRESS_RATE: "G3 overshoot"}


def fnum(s, default=float("nan")):
    try:
        return float(s)
    except (TypeError, ValueError):
        return default


def _sorted(xs):
    return sorted(x for x in xs if x == x)


def median(xs):
    xs = _sorted(xs)
    if not xs:
        return float("nan")
    n = len(xs)
    return xs[n // 2] if n % 2 else 0.5 * (xs[n // 2 - 1] + xs[n // 2])


def pct(xs, q):
    """Linear-interpolation percentile, identical to extract_ldir.py and to
    device_bw_lat/analyze.py, so the two families' quartiles mean the same
    thing when the figures sit side by side."""
    xs = _sorted(xs)
    if not xs:
        return float("nan")
    if len(xs) == 1:
        return xs[0]
    pos = q * (len(xs) - 1)
    lo = int(pos)
    hi = min(lo + 1, len(xs) - 1)
    return xs[lo] + (xs[hi] - xs[lo]) * (pos - lo)


def f(v, nd=4):
    return "" if v != v else ("%.*f" % (nd, v))


def manifest(run):
    with open(os.path.join(run, "manifest.json")) as fh:
        return json.load(fh)


def ticks_to_ns_per_hop(ticks, tpn, hops):
    """The probe's own arithmetic, truncation included: hi_dist() does
    host_tsc_to_ns(q) / hops and host_tsc_to_ns casts to uint64 first."""
    return int(ticks / tpn) / float(hops)


def read_host_samples(run, want_pass="co_run"):
    """(cell_seq, rep) -> (histogram, hops) for each cell's co_run pass."""
    out = {}
    try:
        recs = run_samples.Run(run).hists(src="dist_q_u64")
    except (OSError, ValueError, KeyError):
        return out
    for h in recs:
        fl = sample_pool.label_fields(h.label)
        if fl.get("pass") != want_pass:
            continue
        try:
            out[(int(fl["cell"]), int(fl["rep"]))] = (h, int(fl["hops"]))
        except (KeyError, ValueError):
            continue
    return out


def read_dev_samples(run):
    """(cell, rep) -> histogram for each device cell's `measured` pass.

    The device probe labels its passes `pass=measured` / `pass=warm`; only the
    measured one is the cell.  Its values are picoseconds, not TSC ticks.
    """
    out = {}
    try:
        recs = run_samples.Run(run).hists()
    except (OSError, ValueError, KeyError):
        return out
    for h in recs:
        fl = sample_pool.label_fields(h.label)
        if fl.get("pass") not in (None, "measured"):
            continue
        try:
            out[(int(fl["cell"]), int(fl["rep"]))] = h
        except (KeyError, ValueError):
            continue
    return out


def gate_verdict(gate, achieved, target):
    """"" if the cell is usable, else why not."""
    rest = gate & ~G_SATURATED
    if rest & G_PRESS_RATE and achieved == achieved and target:
        # runs before 2026-08-21 17:30 raised this bit in both directions
        if achieved < target:
            rest &= ~G_PRESS_RATE
    if not rest:
        return ""
    return " + ".join(n for b, n in GATE_NAMES.items() if rest & b) or \
        "gate 0x%x" % gate


# ── host ─────────────────────────────────────────────────────────────────────
def load_host_new(run):
    """Schema-3 rows of one gdir run, each tagged with its pooled histogram."""
    csv_path = os.path.join(run, "result.csv")
    if not os.path.exists(csv_path):
        return []
    man = manifest(run)
    tpn = float(man.get("tsc_per_ns", "2.0"))
    samp = read_host_samples(run)
    rows = []
    for r in csv.DictReader(open(csv_path)):
        key = (int(fnum(r["cell_seq"], -1)), int(fnum(r["rep"], -1)))
        h = samp.get(key)
        r["__samp__"] = (h[0], tpn, h[1]) if h else None
        r["__run__"] = os.path.basename(run)
        rows.append(r)
    return rows


def load_host_salvage(run):
    """The 2026-08-20 `none` group, mapped onto schema-3 names.

    Three admission checks, exactly the ones ds §3.2 lists: the group must be
    `none`, the retired interferer must have delivered nothing, and the cell
    must carry no gate bits.  A cell that fails any of them is not silently
    rescaled -- it is left out and provenance.json says so.
    """
    csv_path = os.path.join(run, "result.csv")
    if not os.path.exists(csv_path):
        return [], ["MISSING %s" % csv_path]
    man = manifest(run)
    tpn = float(man.get("tsc_per_ns", "2.0"))
    samp = read_host_samples(run)
    rows, gaps = [], []
    for r in csv.DictReader(open(csv_path)):
        if r.get("group") != "none":
            continue
        if fnum(r.get("interf_achieved_gib_s"), 0.0) != 0.0:
            gaps.append("salvage %s cell %s: interferer delivered %s"
                        % (os.path.basename(run), r["cell_seq"],
                           r["interf_achieved_gib_s"]))
            continue
        if (r.get("gate_flags") or "0") != "0":
            gaps.append("salvage %s cell %s: gate_flags=%s"
                        % (os.path.basename(run), r["cell_seq"],
                           r["gate_flags"]))
            continue
        key = (int(fnum(r["cell_seq"], -1)), int(fnum(r["rep"], -1)))
        h = samp.get(key)
        rows.append({
            "cell_seq": r["cell_seq"], "rep": r["rep"],
            "press_mode": "unrel", "press_op": "rd",
            "press_target_gib_s": r["victim_target_gib_s"],
            "press_achieved_gib_s": r["victim_achieved_gib_s"],
            "press_cover": "0.0", "press_cover_analytic": "0.0",
            "co_p50_ns": r["co_p50_ns"], "co_p95_ns": r["co_p95_ns"],
            "solo_p50_ns": r["solo_p50_ns"],
            "delta_p50_ns": r["delta_p50_ns"],
            "probe_samples": r["samples"], "probe_achieved_gib_s": "",
            "imc_rd_gib": r.get("imc_rd_gib", ""),
            "imc_cas_rd_per_op": "",
            "press_late_blocks": "", "press_dup_lines": "",
            "gate_flags": r["gate_flags"],
            "__samp__": (h[0], tpn, h[1]) if h else None,
            "__run__": os.path.basename(run),
        })
    return rows, gaps


def curve_name(mode, op):
    return "%s_%s" % (mode, op)


def reduce_host(panel, rows, gaps):
    cells = {}
    for r in rows:
        key = (r["press_mode"], r["press_op"], fnum(r["press_target_gib_s"]))
        cells.setdefault(key, []).append(r)

    out = []
    for (mode, op, vt), rs in sorted(cells.items(),
                                     key=lambda kv: (kv[0][0], kv[0][1], kv[0][2])):
        gate = 0
        for r in rs:
            gate |= int(fnum(r["gate_flags"], 0) or 0)
        ach = [fnum(r["press_achieved_gib_s"]) for r in rs]
        why = gate_verdict(gate, median(ach), vt)
        if why:
            gaps.append("%s / %s / rung %g: dropped, %s (gate 0x%x)"
                        % (panel["row"], curve_name(mode, op), vt, why, gate))
            continue
        co = [fnum(r["co_p50_ns"]) for r in rs]
        hs = [r["__samp__"] for r in rs if r.get("__samp__")]
        if hs:
            tpn, hops = hs[0][1], hs[0][2]
            (q25, q50, q75), sn = sample_pool.percentiles(
                [h for h, _, _ in hs], [0.25, 0.50, 0.75])
            samp = {"co_samp_p25_ns": "%.1f" % ticks_to_ns_per_hop(q25, tpn, hops),
                    "co_samp_p50_ns": "%.1f" % ticks_to_ns_per_hop(q50, tpn, hops),
                    "co_samp_p75_ns": "%.1f" % ticks_to_ns_per_hop(q75, tpn, hops),
                    "co_samp_n": str(sn)}
        else:
            samp = {"co_samp_p25_ns": "", "co_samp_p50_ns": "",
                    "co_samp_p75_ns": "", "co_samp_n": ""}
            gaps.append("%s / %s / rung %g: no sample histogram, I-bar omitted"
                        % (panel["row"], curve_name(mode, op), vt))
        rec = dict(
            row=panel["row"], curve=curve_name(mode, op),
            press_mode=mode, press_op=op,
            rung=("parked" if vt == 0 else ("unpaced" if vt < 0 else "%g" % vt)),
            press_target_gib_s="%g" % vt,
            press_achieved_gib_s_median=f(median(ach)),
            press_achieved_gib_s_p25=f(pct(ach, 0.25)),
            press_achieved_gib_s_p75=f(pct(ach, 0.75)),
            press_cover_median=f(median([fnum(r["press_cover"]) for r in rs])),
            press_cover_analytic_median=f(
                median([fnum(r.get("press_cover_analytic")) for r in rs])),
            co_p50_ns_median=f(median(co), 1),
            co_p50_ns_p25=f(pct(co, 0.25), 1),
            co_p50_ns_p75=f(pct(co, 0.75), 1),
            co_p95_ns_median=f(median([fnum(r["co_p95_ns"]) for r in rs]), 1),
            solo_p50_ns_median=f(median([fnum(r["solo_p50_ns"]) for r in rs]), 1),
            delta_p50_ns_median=f(median([fnum(r["delta_p50_ns"]) for r in rs]), 1),
            probe_samples_median=f(median([fnum(r["probe_samples"]) for r in rs]), 0),
            probe_achieved_gib_s_median=f(
                median([fnum(r.get("probe_achieved_gib_s")) for r in rs])),
            imc_rd_gib_median=f(median([fnum(r.get("imc_rd_gib")) for r in rs])),
            imc_cas_rd_per_op_median=f(
                median([fnum(r.get("imc_cas_rd_per_op")) for r in rs])),
            press_late_blocks_sum=str(int(sum(
                fnum(r.get("press_late_blocks"), 0) or 0 for r in rs))),
            press_dup_lines_sum=str(int(sum(
                fnum(r.get("press_dup_lines"), 0) or 0 for r in rs))),
            reps=str(len(rs)), gate_flags="0x%x" % gate,
            run_ids=" ".join(sorted({r["__run__"] for r in rs})),
        )
        rec.update(samp)
        out.append(rec)
    return out


# ── device ───────────────────────────────────────────────────────────────────
def reduce_dev(panel, hint_tag, curve, run, gaps):
    csv_path = os.path.join(run, "result.csv")
    if not os.path.exists(csv_path):
        gaps.append("MISSING %s" % csv_path)
        return []
    samp = read_dev_samples(run)
    rows = list(csv.DictReader(open(csv_path)))
    cells = {}
    for r in rows:
        if curve == "unrel" and r.get("interf_group") not in (None, "", "none"):
            continue
        k = fnum(r.get("rate_mops_target"))
        cells.setdefault(k, []).append(r)
    out = []
    for rate, rs in sorted(cells.items()):
        bad = [r for r in rs if r.get("valid") != "1"]
        if bad and len(bad) == len(rs):
            gaps.append("%s / %s / %s / rate %g: all %d reps invalid (%s)"
                        % (panel["row"], curve, hint_tag, rate, len(rs),
                           bad[0].get("invalid_reason", "?")[:60]))
            continue
        rs = [r for r in rs if r.get("valid") == "1"]
        bw = [fnum(r["bw_antag_gb_s"]) for r in rs]
        lat = [fnum(r["lat_p50_ns"]) for r in rs]
        hs = [samp.get((int(fnum(r["cell"], -1)), int(fnum(r["rep"], -1))))
              for r in rs]
        hs = [h for h in hs if h is not None]
        if hs:
            (q25, q50, q75), sn = sample_pool.percentiles(
                hs, [0.25, 0.50, 0.75])
            # PICOSECONDS -> ns.  device_bw_lat_probe's sink stores its latency
            # distribution in ps (sample_pool's own docstring says so), while
            # every column beside it is ns; leaving the conversion out put
            # 807500 in a column named _ns and the I-bar came out 1000x the
            # panel's whole y range, which errorbar caught as a negative yerr.
            sp = {"lat_samp_p25_ns": "%.1f" % (q25 / 1000.0),
                  "lat_samp_p50_ns": "%.1f" % (q50 / 1000.0),
                  "lat_samp_p75_ns": "%.1f" % (q75 / 1000.0),
                  "lat_samp_n": str(sn)}
        else:
            sp = {"lat_samp_p25_ns": "", "lat_samp_p50_ns": "",
                  "lat_samp_p75_ns": "", "lat_samp_n": ""}
        rec = dict(
            row=panel["row"], curve=curve, hint=hint_tag,
            rung=("off" if rate == -1.0 else "%g" % rate),
            press_k=str(int(fnum(rs[0].get("press_k"), 0) or 0)),
            achieved_bw_gb_s_median=f(median(bw)),
            achieved_bw_gb_s_p25=f(pct(bw, 0.25)),
            achieved_bw_gb_s_p75=f(pct(bw, 0.75)),
            press_cover_median=f(median([fnum(r.get("press_cover")) for r in rs])),
            lat_p50_ns_median=f(median(lat), 1),
            lat_p50_ns_p25=f(pct(lat, 0.25), 1),
            lat_p50_ns_p75=f(pct(lat, 0.75), 1),
            lat_p95_ns_median=f(median([fnum(r["lat_p95_ns"]) for r in rs]), 1),
            lat_mean_ns_median=f(median([fnum(r["lat_mean_ns"]) for r in rs]), 1),
            press_lead_min_b_median=f(
                median([fnum(r.get("press_lead_min_b")) for r in rs]), 0),
            win_kept_median=f(median([fnum(r["win_kept"]) for r in rs]), 0),
            reps=str(len(rs)), invalid=str(len(bad)),
            run_ids=os.path.basename(run))
        rec.update(sp)
        out.append(rec)
    return out


def write_csv(path, cols, rows):
    os.makedirs(os.path.dirname(path), exist_ok=True)
    with open(path, "w", newline="") as fh:
        w = csv.DictWriter(fh, fieldnames=cols, extrasaction="ignore")
        w.writeheader()
        for r in rows:
            w.writerow({c: r.get(c, "") for c in cols})


def git_sha():
    try:
        return subprocess.check_output(
            ["git", "-C", REPO, "rev-parse", "--short", "HEAD"]).decode().strip()
    except (OSError, subprocess.CalledProcessError):
        return "unknown"


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--host", action="store_true")
    ap.add_argument("--dev", action="store_true")
    a = ap.parse_args()
    do_host = a.host or not a.dev
    do_dev = a.dev or not a.host

    gaps = []
    prov = dict(
        generated_utc=datetime.now(timezone.utc).isoformat(timespec="seconds"),
        git_sha=git_sha(), host_rows={}, dev_rows={}, gaps=gaps,
        note=("unrel_rd (host) and unrel (device) are SALVAGED read-only from "
              "the 2026-08-20 runs; everything else is 2026-08-21. The I-bar "
              "is the sample-level p25-p75 pooled over the rung's reps."))

    if do_host:
        for p in HOST_PANELS:
            rows, g = load_host_salvage(os.path.join(LOG, p["salvage"]))
            gaps.extend(g)
            for mode, op in (("shared", "rd"), ("shared", "wr"), ("unrel", "wr")):
                run = os.path.join(LOG, p["new"] % (mode, op))
                if not os.path.isdir(run):
                    gaps.append("MISSING run %s" % run)
                    continue
                rows.extend(load_host_new(run))
            recs = reduce_host(p, rows, gaps)
            write_csv(os.path.join(DATA, "summary_%s.csv" % p["row"]),
                      HOST_COLS, recs)
            by = {}
            for r in recs:
                by.setdefault(r["curve"], set()).update(r["run_ids"].split())
            prov["host_rows"][p["row"]] = dict(
                rungs=len(recs),
                run_ids_by_curve={k: sorted(v) for k, v in by.items()})
            print("%-14s %d rungs -> data/summary_%s.csv"
                  % (p["key"], len(recs), p["row"]))

    if do_dev:
        for p in DEV_PANELS:
            for tag, hint in HINT_DIR.items():
                # ONE RUN PER FIGURE.  The `main` pass carries the full
                # coverage ladder for BOTH hints; the 7-rep pass exists only
                # for k in {2,4} and only for the allocating hint, so drawing
                # it would put two different runs on one axes and make the two
                # curves incomparable.  It is recorded in provenance and
                # quoted in the text as the precision check it is.
                run = os.path.join(LOG, p["shared_alt"] % hint)
                if not os.path.isdir(run):
                    run = os.path.join(LOG, p["shared"] % hint)
                recs = reduce_dev(p, tag, "shared_rd", run, gaps)
                write_csv(os.path.join(DATA, "shared_rd",
                                       "summary_%s_%s.csv" % (tag, p["row"])),
                          DEV_COLS, recs)
                sal = os.path.join(LOG, p["salvage"] % hint)
                urecs = reduce_dev(p, tag, "unrel_rd", sal, gaps)
                write_csv(os.path.join(DATA, "unrel_rd",
                                       "summary_%s_%s.csv" % (tag, p["row"])),
                          DEV_COLS, urecs)
                rep7 = os.path.join(LOG, p["shared"] % hint)
                prov["dev_rows"].setdefault(p["row"], {})[tag] = dict(
                    shared_run=os.path.basename(run), shared_rungs=len(recs),
                    unrel_run=os.path.basename(sal), unrel_rungs=len(urecs),
                    confirm_7rep=(os.path.basename(rep7)
                                  if os.path.isdir(rep7) else None))
                print("%-14s hint=%-2s shared %d rungs, unrel %d rungs"
                      % (p["key"], tag, len(recs), len(urecs)))

    os.makedirs(DATA, exist_ok=True)
    with open(os.path.join(DATA, "provenance.json"), "w") as fh:
        json.dump(prov, fh, indent=1, sort_keys=True)
    print("\n%d gap(s) recorded in data/provenance.json" % len(gaps))
    for g in gaps[:12]:
        print("   " + g)
    if len(gaps) > 12:
        print("   ... %d more" % (len(gaps) - 12))
    return 0


if __name__ == "__main__":
    sys.exit(main())
