#!/usr/bin/env python3
"""reduce_gdir.py -- one tidy schema-3 table for the five GDir bw-lat panels.

Spec: doc/specs/2026-08-21-gdir-bwlat-ds.zh.md  (methodology authority)
Plan: doc/specs/done/2026-08-21-gdir-bwlat-plan.zh.md
Results: doc/opened_issues/gdir_bw_lat/README.md

IT READS THREE KINDS OF RUN AND WRITES ONE.

  1. SALVAGE (read-only).  The `unrel_rd` curve was already measured on
     2026-08-20 and is not re-run: the `none` group of the p2_* runs IS that
     curve -- pressure streaming a region disjoint from the probe's extent, at
     a commanded rate, with no third party (ds §3.2).  Every salvaged cell is
     checked against three conditions before it is admitted, and a cell that
     fails any of them is DROPPED with a reason rather than silently rescaled:
       group == "none",  interf_achieved_gib_s == 0,  gate_flags == 0.
  2. NEW HOST runs (schema 3): shared_rd / shared_wr / unrel_wr.
  3. NEW DEVICE runs: the device probe keeps its own CSV -- it carries forty
     device-only diagnostic columns its gates depend on -- so the mapping into
     schema-3 names happens here.

TWO UNITS TRAPS THIS FILE EXISTS TO ABSORB.

  * The device probe reports bandwidth in GB/s (decimal, /1e9); the host probe
    reports GiB/s (/2^30).  The tidy table is GiB/s throughout, so the device
    numbers are converted here and the raw value is kept beside them.
  * The two x axes are NOT the same quantity and must never be plotted on one
    pair of axes without saying so.  `unrel` is a structural load and runs to
    140 GiB/s; `shared` must touch each line at most once, which caps it at the
    PROBE's own extent rate (~0.57 / 0.36 / 0.15 GiB/s on the three host rows).
    The tidy table therefore also carries press_cover, which is the dose the
    `shared` curve is really a function of.

Usage:
  python3 python/experiments/gdir_bw_lat/reduce_gdir.py \
      --out log/gdir_bw_lat/tidy_gdir.csv
"""
import argparse
import csv
import glob
import json
import os
import sys

GIB = float(1 << 30)

# THE DECOMPOSITION IS ONLY CONDITIONED WHEN THE TWO TERMS ARE COMPARABLE.
# probe_cas_per_hop is (socket read CAS - the pressure's own lines) / probe
# hops.  When the pressure is 140x the probe's line rate -- which is every
# `unrel` rung above ~5 GiB/s -- that is a difference of two nearly equal large
# numbers divided by a small one, so a 1 % error in either term lands as a 140 %
# error in the answer, and the column duly goes NEGATIVE at the top of the
# unrel ladder.  That is arithmetic, not physics.  Emit it only while the
# pressure is within this factor of the probe, and leave it EMPTY otherwise
# rather than publishing a number whose error bar is bigger than itself.
CAS_DECOMP_MAX_RATIO = 3.0

# Gate bits (hi_plan.h).  SATURATED means the generator could not reach its
# commanded rung -- an ordinary ENDPOINT of a rung ladder, because the x axis
# is the achieved rate, not the target.  It is not a reason to drop a cell.
GATE_SATURATED = 0x02
GATE_PRESS_RATE = 0x2000


def gate_is_fatal(gate_flags, achieved, target):
    """Which gate bits mean 'do not use this cell'.

    Everything except SATURATED is fatal.  PRESS_RATE needs one extra step for
    the runs taken before 2026-08-21 17:30: that build raised PRESS_RATE in
    BOTH directions, so a cell that merely saturated -- `unrel_wr` above 53.4
    GiB/s, where the write ceiling is a fact about the iMC and not about the
    pacer -- carries the same bit as a runaway pacer.  Under target is
    saturation; over target is a broken pacer and stays fatal.
    """
    try:
        g = int(gate_flags or 0)
    except (TypeError, ValueError):
        return "gate_flags=%s" % gate_flags
    rest = g & ~GATE_SATURATED
    if rest == GATE_PRESS_RATE and achieved is not None and target:
        if achieved < target:
            rest = 0
    return "" if rest == 0 else "gate_flags=0x%x" % g

# --- the panels, and where each mode's data comes from -----------------------
# The salvage sources are pinned by PATH, not discovered, because "the newest
# run of this row" is exactly how a campaign silently starts reading a
# different machine state.
PANELS = {
    "gdir_intraC": dict(
        panel="Intra-C", kind="host",
        salvage="log/home_interference/p2_h_s1dram_20260820_1814"),
    "gdir_interC": dict(
        panel="Inter-C", kind="host",
        salvage="log/home_interference/p2_h_s0dram_far_20260820_1814"),
    "gdir_hdm": dict(
        panel="Host->HDM", kind="host",
        salvage="log/home_interference/p2_h_hdm_20260820_1814"),
    "gdir_interD": dict(
        panel="Inter-D", kind="dev",
        salvage="log/device_bw_lat_interf/p2_none_{hint}_d__s1dram_20260820_1804"),
    "gdir_interCD": dict(
        panel="Inter-C/D", kind="dev",
        salvage="log/device_bw_lat_interf/p2_none_{hint}_d__s0dram_20260820_1804"),
}

COLS = [
    "schema_version", "run_id", "row", "panel", "hint", "rep", "cell_seq",
    "press_mode", "press_op", "press_target_gib_s", "press_achieved_gib_s",
    "press_cover", "holder_mode",
    "probe_samples", "probe_achieved_gib_s",
    "solo_p50_ns", "co_p50_ns", "co_p25_ns", "co_p75_ns", "co_p95_ns",
    "co_p99_ns", "rec_p50_ns", "delta_p50_ns",
    "imc_rd_gib", "imc_wr_gib", "imc_cas_rd_per_op", "imc_cas_rd_per_swept",
    "probe_cas_per_hop",
    "extent_used_frac", "pf_0x1a4", "gate_flags",
    "press_late_blocks", "press_dup_lines",
    "source_run", "source_schema", "valid", "drop_reason",
]


def manifest_scalars(path):
    """(window_s, hops) for a run, FROM ITS OWN MANIFEST.

    Both are constants of a campaign, and both are divisors of
    probe_cas_per_hop -- so hard-coding either would silently rescale the one
    number the mechanism claim rests on if a later campaign changes it.
    """
    mf = os.path.join(path, "manifest.json")
    win, hops = 2.0, 512.0
    if os.path.exists(mf):
        try:
            m = json.load(open(mf))
            win = float(m.get("sample-window-s", win))
            hops = float(m.get("hops", hops))
        except (ValueError, OSError):
            pass
    return win, hops


def f(row, key, default=""):
    v = row.get(key, default)
    return v if v not in (None, "") else ""


def fnum(row, key):
    v = row.get(key, "")
    try:
        return float(v)
    except (TypeError, ValueError):
        return None


def salvage_host(path, row_name, panel, out, notes):
    """The 2026-08-20 `none` group -> unrel_rd.  Read-only; three checks."""
    csv_path = os.path.join(path, "result.csv")
    if not os.path.exists(csv_path):
        notes.append("MISSING salvage %s" % csv_path)
        return
    run_id = os.path.basename(path)
    win_s, hops = manifest_scalars(path)
    kept = dropped = 0
    for r in csv.DictReader(open(csv_path)):
        why = ""
        if r.get("group") != "none":
            continue                      # not a candidate at all, not a drop
        if fnum(r, "interf_achieved_gib_s") not in (0.0,):
            why = "interf_achieved != 0"
        else:
            why = gate_is_fatal(r.get("gate_flags"),
                                fnum(r, "victim_achieved_gib_s"),
                                fnum(r, "victim_target_gib_s"))
        # THE PROBE'S OWN DRAM TRAFFIC, separated from the pressure's.  The iMC
        # counter is socket-wide and cannot tell the two apart on its own, but
        # the pressure's line count IS known and every one of its touches is a
        # cold miss (its own gate G6 says so), so one subtraction gives the
        # quantity the hypothesis is about: does the PROBE still read memory?
        samples = fnum(r, "samples") or 0.0
        probe_lines = samples * hops
        imc_rd = fnum(r, "imc_rd_gib")
        press_bw = fnum(r, "victim_achieved_gib_s") or 0.0
        probe_cas = ""
        if imc_rd is not None and probe_lines > 0:
            press_lines = press_bw * GIB * win_s / 64.0
            cas = imc_rd * GIB / 64.0
            if press_lines <= CAS_DECOMP_MAX_RATIO * probe_lines:
                probe_cas = "%.4f" % ((cas - press_lines) / probe_lines)
        out.append(dict(
            schema_version="1->3", run_id=run_id, row=row_name, panel=panel,
            hint="", rep=f(r, "rep"), cell_seq=f(r, "cell_seq"),
            press_mode="unrel", press_op="rd",
            press_target_gib_s=f(r, "victim_target_gib_s"),
            press_achieved_gib_s=f(r, "victim_achieved_gib_s"),
            press_cover="0.0000", holder_mode="off",
            probe_samples=f(r, "samples"),
            probe_achieved_gib_s="",      # schema 1 did not record it
            solo_p50_ns=f(r, "solo_p50_ns"), co_p50_ns=f(r, "co_p50_ns"),
            co_p25_ns="", co_p75_ns="",   # SAMPLE-LEVEL IQR DOES NOT EXIST HERE
            co_p95_ns=f(r, "co_p95_ns"), co_p99_ns=f(r, "co_p99_ns"),
            rec_p50_ns=f(r, "rec_p50_ns"), delta_p50_ns=f(r, "delta_p50_ns"),
            imc_rd_gib=f(r, "imc_rd_gib"), imc_wr_gib=f(r, "imc_wr_gib"),
            imc_cas_rd_per_op="", imc_cas_rd_per_swept="",
            probe_cas_per_hop=probe_cas,
            extent_used_frac=f(r, "extent_used_frac"), pf_0x1a4=f(r, "pf_0x1a4"),
            gate_flags=f(r, "gate_flags"),
            press_late_blocks="", press_dup_lines="",
            source_run=run_id, source_schema=f(r, "schema_version", "1"),
            valid="0" if why else "1", drop_reason=why))
        if why:
            dropped += 1
        else:
            kept += 1
    notes.append("salvage %-14s %s: kept %d, dropped %d"
                 % (row_name, run_id, kept, dropped))


def salvage_dev(pattern, row_name, panel, out, notes):
    """The 2026-08-20 device `none` runs -> unrel_rd, one per victim hint."""
    for hint in ("nc", "shared"):
        path = pattern.format(hint=hint)
        csv_path = os.path.join(path, "result.csv")
        if not os.path.exists(csv_path):
            notes.append("MISSING salvage %s" % csv_path)
            continue
        run_id = os.path.basename(path)
        rows = list(csv.DictReader(open(csv_path)))
        # The `off` cell of each rep is this row's own solo anchor: no
        # antagonist at all.  delta is measured against THAT, per rep, never
        # against another rep's or another run's.
        solo = {}
        for r in rows:
            if fnum(r, "rate_mops_target") == -1.0:
                solo[r["rep"]] = fnum(r, "lat_p50_ns")
        kept = dropped = 0
        for r in rows:
            why = ""
            if r.get("interf_group") != "none":
                continue
            if (fnum(r, "interf_achieved_gib_s") or 0.0) != 0.0:
                why = "interf_achieved != 0"
            elif f(r, "valid") != "1":
                why = "probe marked invalid: %s" % f(r, "invalid_reason")
            s = solo.get(r["rep"])
            lat = fnum(r, "lat_p50_ns")
            gbs = fnum(r, "bw_antag_gb_s") or 0.0
            out.append(dict(
                schema_version="dev->3", run_id=run_id, row=row_name,
                panel=panel, hint=hint, rep=f(r, "rep"),
                cell_seq=f(r, "cell"), press_mode="unrel", press_op="rd",
                press_target_gib_s="", press_achieved_gib_s="%.4f" % (gbs * 1e9 / GIB),
                press_cover="0.0000", holder_mode="off",
                probe_samples=f(r, "win_kept"),
                probe_achieved_gib_s="%.4f" % ((fnum(r, "achieved_mops") or 0.0)
                                               * 1e6 * 64.0 / GIB),
                solo_p50_ns="%.2f" % s if s else "",
                co_p50_ns=f(r, "lat_p50_ns"), co_p25_ns="", co_p75_ns="",
                co_p95_ns=f(r, "lat_p95_ns"), co_p99_ns="", rec_p50_ns="",
                delta_p50_ns="%.2f" % (lat - s) if (s and lat) else "",
                imc_rd_gib="", imc_wr_gib="",
                imc_cas_rd_per_op=f(r, "imc_cas_rd_per_op"),
                imc_cas_rd_per_swept=f(r, "imc_cas_rd_per_swept"),
                probe_cas_per_hop="",
                extent_used_frac="", pf_0x1a4="", gate_flags="",
                press_late_blocks="", press_dup_lines="",
                source_run=run_id, source_schema="dev",
                valid="0" if why else "1", drop_reason=why))
            if why:
                dropped += 1
            else:
                kept += 1
        notes.append("salvage %-14s %s: kept %d, dropped %d"
                     % (row_name + "/" + hint, run_id, kept, dropped))


def load_new_host(path, out, notes):
    """A schema-3 home_interf_probe run: shared_rd / shared_wr / unrel_wr."""
    csv_path = os.path.join(path, "result.csv")
    rows = list(csv.DictReader(open(csv_path)))
    if not rows:
        notes.append("EMPTY %s" % csv_path)
        return
    row_name = rows[0]["row"]
    panel = PANELS.get(row_name, {}).get("panel", "?")
    run_id = os.path.basename(path)
    win_s, hops = manifest_scalars(path)
    kept = dropped = 0
    for r in rows:
        why = gate_is_fatal(r.get("gate_flags"),
                            fnum(r, "press_achieved_gib_s"),
                            fnum(r, "press_target_gib_s"))
        samples = fnum(r, "probe_samples") or 0.0
        probe_lines = samples * hops
        imc_rd = fnum(r, "imc_rd_gib")
        press_bw = fnum(r, "press_achieved_gib_s") or 0.0
        probe_cas = ""
        if imc_rd is not None and probe_lines > 0:
            press_lines = press_bw * GIB * win_s / 64.0
            if press_lines <= CAS_DECOMP_MAX_RATIO * probe_lines:
                probe_cas = "%.4f" % ((imc_rd * GIB / 64.0 - press_lines)
                                      / probe_lines)
        d = {c: f(r, c) for c in COLS if c in r}
        d.update(panel=panel, hint="", run_id=run_id, source_run=run_id,
                 source_schema="3", probe_cas_per_hop=probe_cas,
                 valid="0" if why else "1", drop_reason=why)
        out.append(d)
        dropped += 1 if why else 0
        kept += 0 if why else 1
    notes.append("new     %-14s %s: kept %d, dropped %d (%s/%s)"
                 % (row_name, run_id, kept, dropped,
                    rows[0]["press_mode"], rows[0]["press_op"]))


def load_new_dev(path, out, notes):
    """A device run with press_mode set (the gdir_* device rows)."""
    csv_path = os.path.join(path, "result.csv")
    rows = list(csv.DictReader(open(csv_path)))
    if not rows:
        notes.append("EMPTY %s" % csv_path)
        return
    row_name = rows[0]["row"]
    panel = PANELS.get(row_name, {}).get("panel", "?")
    run_id = os.path.basename(path)
    hint = ""
    mf = os.path.join(path, "manifest.json")
    if os.path.exists(mf):
        hint = json.load(open(mf)).get("hint", "")
    solo = {}
    for r in rows:
        if fnum(r, "rate_mops_target") == -1.0 or f(r, "press_k") in ("0", ""):
            if fnum(r, "bw_antag_gb_s") == 0.0:
                solo[r["rep"]] = fnum(r, "lat_p50_ns")
    kept = dropped = 0
    for r in rows:
        why = "" if f(r, "valid") == "1" else "probe invalid: %s" % f(r, "invalid_reason")
        s = solo.get(r["rep"])
        lat = fnum(r, "lat_p50_ns")
        gbs = fnum(r, "bw_antag_gb_s") or 0.0
        out.append(dict(
            schema_version="dev->3", run_id=run_id, row=row_name, panel=panel,
            hint=hint, rep=f(r, "rep"), cell_seq=f(r, "cell"),
            press_mode=f(r, "press_mode"), press_op="rd",
            press_target_gib_s=f(r, "rate_mops_target"),
            press_achieved_gib_s="%.4f" % (gbs * 1e9 / GIB),
            press_cover=f(r, "press_cover"), holder_mode="off",
            probe_samples=f(r, "win_kept"),
            probe_achieved_gib_s="%.4f" % ((fnum(r, "achieved_mops") or 0.0)
                                           * 1e6 * 64.0 / GIB),
            solo_p50_ns="%.2f" % s if s else "",
            co_p50_ns=f(r, "lat_p50_ns"), co_p25_ns="", co_p75_ns="",
            co_p95_ns=f(r, "lat_p95_ns"), co_p99_ns="", rec_p50_ns="",
            delta_p50_ns="%.2f" % (lat - s) if (s and lat) else "",
            imc_rd_gib="", imc_wr_gib="",
            imc_cas_rd_per_op=f(r, "imc_cas_rd_per_op"),
            imc_cas_rd_per_swept=f(r, "imc_cas_rd_per_swept"),
            probe_cas_per_hop="", extent_used_frac="", pf_0x1a4="",
            gate_flags="", press_late_blocks=f(r, "press_lead_min_b"),
            press_dup_lines="", source_run=run_id, source_schema="dev",
            valid="0" if why else "1", drop_reason=why))
        dropped += 1 if why else 0
        kept += 0 if why else 1
    notes.append("new dev %-14s %s: kept %d, dropped %d" % (row_name, run_id, kept, dropped))


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--out", default="log/gdir_bw_lat/tidy_gdir.csv")
    ap.add_argument("--host-glob", default="log/gdir_bw_lat/gdir_*_2026*")
    ap.add_argument("--dev-glob", default="log/gdir_bw_lat/dev_gdir_*_2026*")
    ap.add_argument("--no-salvage", action="store_true")
    a = ap.parse_args()

    out, notes = [], []
    if not a.no_salvage:
        for row, spec in PANELS.items():
            if spec["kind"] == "host":
                salvage_host(spec["salvage"], row, spec["panel"], out, notes)
            else:
                salvage_dev(spec["salvage"], row, spec["panel"], out, notes)
    for d in sorted(glob.glob(a.host_glob)):
        if os.path.isdir(d) and os.path.exists(os.path.join(d, "result.csv")):
            load_new_host(d, out, notes)
    for d in sorted(glob.glob(a.dev_glob)):
        if os.path.isdir(d) and os.path.exists(os.path.join(d, "result.csv")):
            load_new_dev(d, out, notes)

    os.makedirs(os.path.dirname(a.out) or ".", exist_ok=True)
    with open(a.out, "w", newline="") as fh:
        w = csv.DictWriter(fh, fieldnames=COLS, extrasaction="ignore")
        w.writeheader()
        for r in out:
            w.writerow({c: r.get(c, "") for c in COLS})
    for n in notes:
        print(n)
    print("wrote %d rows -> %s" % (len(out), a.out))
    bad = [r for r in out if r.get("valid") == "0"]
    if bad:
        print("%d rows marked invalid; reasons:" % len(bad))
        seen = {}
        for r in bad:
            seen[r["drop_reason"]] = seen.get(r["drop_reason"], 0) + 1
        for k, v in sorted(seen.items(), key=lambda kv: -kv[1]):
            print("   %5d  %s" % (v, k))
    return 0


if __name__ == "__main__":
    sys.exit(main())
