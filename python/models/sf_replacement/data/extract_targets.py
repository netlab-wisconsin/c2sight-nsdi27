#!/usr/bin/env python3
"""Extract the ground-truth validation dataset for the local-SF replacement model.

Reads the raw run artifacts (manifest.json + result.csv) of five measurement
runs and emits ONE json file holding validation targets A-E from
`doc/opened_issues/sf_replacement_policy_model.md` section 4, with the source
run directory and CSV column recorded next to every number.

Stdlib only (csv, json, math, statistics, argparse, os).  Deterministic: no
randomness, no wall-clock in the output, all dicts emitted with sorted keys.

Run:
    python3 python/models/sf_replacement/data/extract_targets.py \
        --repo-root /path/to/CXLCacheCoherence \
        --out python/models/sf_replacement/data/validation_targets.json
"""

from __future__ import annotations

import argparse
import csv
import json
import math
import os
import statistics

# --------------------------------------------------------------------------
# Constants.  Every one of these is a modelling choice; keep them visible.
# --------------------------------------------------------------------------

# Device closed-loop refresh period: 4096 lines x 120 ns/op.
# Source: doc/opened_issues/local_sf_capacity_cross_rig.md section 4.1.
T_REFRESH_S = 4096 * 120e-9  # 491.52e-6 s; the doc quotes it as 491.5 us.
T_REFRESH_S_DOC = 491.5e-6   # the literal divisor the doc's table used.

# One-shot exposure window, seconds (probe --exposure-s 5).
T_EXPOSURE_S = 5.0

# Number of CHAs on mnode3 with SNC off.  Source: parent doc section 2.
N_CHA = 32

# The one-shot probe uses 31 pressure cores (the victim holder's SMT pair is
# excluded), so MB/CHA = host_ws_mib_per_core * 31 / 32.  The closed-loop probe
# uses all 32, so MB/CHA = host_ws_bytes / 1 MiB.
MIB = 1024.0 * 1024.0

# --------------------------------------------------------------------------
# Run registry.  run_key -> (relative dir, kind)
# --------------------------------------------------------------------------

ONESHOT_RUNS = [
    # (run_key, relative dir, doc label)
    ("runA_contig",
     "log/sf_oneshot_ab/20260818_042150_states_contig",
     "Run A - 4 variants, contiguous 128 MiB pressure buffer (parent 6.6)"),
    ("runB_frag",
     "log/sf_oneshot_ab/20260818_041305_states",
     "Run B - 4 variants, fragmented 2 MiB-chunk pressure buffer (parent 6.6)"),
    ("ab_dev_vs_host",
     "log/sf_oneshot_ab/20260818_034554",
     "device-vs-host A/B, 2.0-4.0 MB/CHA, reps 3 (parent 6.5)"),
    ("ab_lowrungs",
     "log/sf_oneshot_ab/20260818_035121_lowrungs",
     "device-vs-host A/B, low rungs 2.25-2.75, reps 2 (parent 6.5)"),
]

CLOSED_LOOP_RUN = (
    "closed_loop_D",
    "log/sf_cliff_two_sided/20260817_195532/D_host_ws_knee_chapmon",
    "host_ws_knee closed-loop RdShared hit loop + CHA PMON (parent 6.3)",
)

# Manifest keys worth carrying into the output for every run.
MANIFEST_KEYS = [
    "exp", "experiment", "date", "hostname", "kernel", "git_sha",
    "schema_version", "argv",
    "host_node", "host_mem_node", "host_socket", "device_node",
    "host_physical_cores", "host_threads", "host_threads_per_core",
    "host_page_size_bytes", "host_contiguous_range",
    "host_pressure_pa_base", "host_pressure_range_bytes",
    "host_pressure_chunk_bytes",
    "victim_pa_base", "victim_window_bytes", "victim_lines",
    "device_window_bytes", "device_lines", "device_target", "device_hint",
    "exposure-s", "reps", "variants", "victim_arm", "victim-arm",
    "pressure_pairs", "holder_cpu", "pa_disjoint", "hdm_node",
    "host_range_policy", "host-range-policy", "host_layout",
    "host_ws_start_bytes", "host_ws_end_bytes", "host_ws_step_bytes",
    "host-ws-list", "host-max-ws-per-core",
    "cha_active_total", "cha_active_host_socket",
    "m_lat", "m_bw", "host_warmup_s",
    "bar_command", "bar_armed", "preflight_ok", "pmon_frozen_on_entry",
    "uncore_pinned", "pin-uncore",
]


# --------------------------------------------------------------------------
# Helpers
# --------------------------------------------------------------------------

def r6(x):
    """Round a float for stable JSON output."""
    if x is None:
        return None
    if isinstance(x, int):
        return x
    if math.isinf(x) or math.isnan(x):
        return None
    return float(f"{x:.6g}")


def read_manifest(path):
    with open(path, "r", encoding="utf-8") as fh:
        return json.load(fh)


def read_csv(path):
    with open(path, "r", encoding="utf-8", newline="") as fh:
        return list(csv.DictReader(fh))


def rung_label(mb):
    """Snap a computed MB/CHA to its nominal 0.25-step rung label."""
    return f"{round(mb * 4.0) / 4.0:.2f}"


def mean_or_none(xs):
    xs = [x for x in xs if x is not None]
    return statistics.fmean(xs) if xs else None


def variant_key(row):
    """device_s / device_e / host_e / host_m, or plain device/host on the
    older schema-2 runs that used --victim-arm both (no victim_state column)."""
    arm = (row.get("victim_arm") or "").strip()
    state = (row.get("victim_state") or "").strip()
    return f"{arm}_{state}" if state else arm


# --------------------------------------------------------------------------
# One-shot extraction
# --------------------------------------------------------------------------

def load_oneshot(repo_root, run_key, reldir, label):
    d = os.path.join(repo_root, reldir)
    man = read_manifest(os.path.join(d, "manifest.json"))
    rows = read_csv(os.path.join(d, "result.csv"))

    cells = []
    for row in rows:
        ws = int(row["host_ws_bytes"])
        mib_per_core = float(row["host_ws_mib_per_core"])
        # 31 pressure cores spread over 32 CHAs.
        mb_per_cha = ws / MIB * 31.0 / 32.0
        hit = float(row["probe_hit_rate"])
        seed = int(row["seed_lines"])
        survivors = int(round(hit * seed))
        cells.append({
            "cha_exp_llc_victims": int(row["cha_exp_llc_victims"]),
            "cha_exp_sf_evict": int(row["cha_exp_sf_evict"]),
            "cha_exp_sf_lookup_e": int(row["cha_exp_sf_lookup_e"]),
            "cha_exp_sf_lookup_s": int(row["cha_exp_sf_lookup_s"]),
            "drop_pct": r6((1.0 - hit) * 100.0),
            "exposure_clst_host_s_to_i": int(row["exposure_clst_host_s_to_i"]),
            "exposure_clst_host_valid_to_i": int(row["exposure_clst_host_valid_to_i"]),
            "exposure_s": float(row["exposure_s"]),
            "host_gib_s": r6(float(row["host_gib_s"])),
            "host_ws_bytes": ws,
            "host_ws_mib_per_core": mib_per_core,
            "losses": seed - survivors,
            "mb_per_cha_exact": r6(mb_per_cha),
            "order_index": int(row["order_index"]),
            "probe1_median_cycles": float(row["probe1_median_cycles"]),
            "probe2_median_cycles": float(row["probe2_median_cycles"]),
            "probe_hit_rate": float(row["probe_hit_rate"]),
            "probe_unit": row["probe_unit"],
            "rep": int(row["rep"]),
            "rung_mb_per_cha": rung_label(mb_per_cha),
            "seed_lines": seed,
            "sf_evict_per_s": r6(int(row["cha_exp_sf_evict"]) / float(row["exposure_s"])),
            "survivors": survivors,
            "valid": int(row["valid"]),
            "variant": variant_key(row),
            "victim_arm": (row.get("victim_arm") or ""),
            "victim_state": (row.get("victim_state") or ""),
        })
    cells.sort(key=lambda c: (c["rung_mb_per_cha"], c["variant"], c["rep"],
                             c["order_index"]))
    return {
        "dir": reldir,
        "label": label,
        "manifest": {k: man[k] for k in MANIFEST_KEYS if k in man},
        "n_cells": len(cells),
        "cells": cells,
    }


# --------------------------------------------------------------------------
# Closed-loop extraction
# --------------------------------------------------------------------------

def load_closed_loop(repo_root, run_key, reldir, label):
    d = os.path.join(repo_root, reldir)
    man = read_manifest(os.path.join(d, "manifest.json"))
    rows = read_csv(os.path.join(d, "result.csv"))

    cells = []
    for row in rows:
        ws = int(row["host_ws_bytes"])
        # 32 pressure cores over 32 CHAs -> MB/CHA == MB/core.
        mb_per_cha = ws / MIB
        h2d = float(row["h2d_per_op"])
        cells.append({
            "arm": row["arm"],
            "bw_gib_s": r6(float(row["bw_gib_s"])),
            "cha_llc_victims": int(row["cha_llc_victims"]),
            "cha_sf_evict": int(row["cha_sf_evict"]),
            "cha_sf_lookup_e": int(row["cha_sf_lookup_e"]),
            "cha_sf_lookup_s": int(row["cha_sf_lookup_s"]),
            "device_completed_ops": int(row["device_completed_ops"]),
            "device_lines": int(row["device_lines"]),
            "device_wall_seconds": r6(float(row["device_wall_seconds"])),
            "h2d_cxlcm": int(row["h2d_cxlcm"]),
            "h2d_cxldp": int(row["h2d_cxldp"]),
            "h2d_per_op": h2d,
            "host_gib_s": r6(float(row["host_gib_s"])),
            "host_ws_bytes": ws,
            "latency_ns_avg": r6(float(row["latency_ns_avg"])),
            "mb_per_cha_exact": r6(mb_per_cha) if ws else 0.0,
            "mode": row["mode"],
            "p_refreshed_per_s": r6(h2d / T_REFRESH_S_DOC),
            "rc": int(row["rc"]),
            "rep": int(row["rep"]),
            "rung_mb_per_cha": rung_label(mb_per_cha) if ws else "solo",
        })
    cells.sort(key=lambda c: (c["arm"], c["host_ws_bytes"], c["mode"], c["rep"]))
    return {
        "dir": reldir,
        "label": label,
        "manifest": {k: man[k] for k in MANIFEST_KEYS if k in man},
        "n_cells": len(cells),
        "cells": cells,
    }


# --------------------------------------------------------------------------
# Target A: one-shot drop %, per (run, variant, rung), mean + per-rep
# --------------------------------------------------------------------------

def target_A(oneshot):
    out = {}
    for run_key, run in sorted(oneshot.items()):
        per_run = {}
        for c in run["cells"]:
            per_run.setdefault(c["variant"], {}).setdefault(
                c["rung_mb_per_cha"], []).append(c)
        entry = {}
        for var in sorted(per_run):
            entry[var] = {}
            for rung in sorted(per_run[var]):
                cs = sorted(per_run[var][rung], key=lambda c: c["rep"])
                drops = [c["drop_pct"] for c in cs]
                entry[var][rung] = {
                    "drop_pct_mean": r6(statistics.fmean(drops)),
                    "drop_pct_per_rep": [
                        {"rep": c["rep"], "order_index": c["order_index"],
                         "drop_pct": c["drop_pct"],
                         "probe_hit_rate": c["probe_hit_rate"]}
                        for c in cs],
                    "drop_pct_max": r6(max(drops)),
                    "drop_pct_min": r6(min(drops)),
                    "mb_per_cha_exact": cs[0]["mb_per_cha_exact"],
                    "n_reps": len(cs),
                }
        out[run_key] = {
            "source_dir": run["dir"],
            "source_columns": ["probe_hit_rate", "host_ws_bytes",
                               "victim_arm", "victim_state", "rep"],
            "formula": "drop_pct = (1 - probe_hit_rate) * 100",
            "x_formula": "mb_per_cha = host_ws_bytes / 1MiB * 31/32",
            "by_variant": entry,
        }
    return out


# --------------------------------------------------------------------------
# Target B: survivor COUNTS out of seed_lines (= victim_lines)
# --------------------------------------------------------------------------

def target_B(oneshot):
    out = {}
    for run_key, run in sorted(oneshot.items()):
        per_run = {}
        for c in run["cells"]:
            per_run.setdefault(c["variant"], {}).setdefault(
                c["rung_mb_per_cha"], []).append(c)
        entry = {}
        for var in sorted(per_run):
            entry[var] = {}
            for rung in sorted(per_run[var]):
                cs = sorted(per_run[var][rung], key=lambda c: c["rep"])
                sv = [c["survivors"] for c in cs]
                entry[var][rung] = {
                    "seed_lines": cs[0]["seed_lines"],
                    "survivors_per_rep": [
                        {"rep": c["rep"], "order_index": c["order_index"],
                         "survivors": c["survivors"],
                         "probe_hit_rate": c["probe_hit_rate"]}
                        for c in cs],
                    "survivors_min": min(sv),
                    "survivors_max": max(sv),
                    "survivors_mean": r6(statistics.fmean(sv)),
                    "all_exactly_zero": all(s == 0 for s in sv),
                }
        out[run_key] = {
            "source_dir": run["dir"],
            "source_columns": ["probe_hit_rate", "seed_lines"],
            "formula": "survivors = round(probe_hit_rate * seed_lines)",
            "by_variant": entry,
        }

    # The specific doc claim to confirm or refute.
    runA = out.get("runA_contig", {}).get("by_variant", {})
    dev_cells = []
    for var in ("device_e", "device_s"):
        for rung in ("2.75", "3.00"):
            node = runA.get(var, {}).get(rung)
            if node:
                for rec in node["survivors_per_rep"]:
                    dev_cells.append({"variant": var, "rung": rung, **rec})
    host_cells = []
    for var in ("host_e", "host_m"):
        for rung in ("2.75", "3.00"):
            node = runA.get(var, {}).get(rung)
            if node:
                for rec in node["survivors_per_rep"]:
                    host_cells.append({"variant": var, "rung": rung, **rec})

    dev_vals = [c["survivors"] for c in dev_cells]
    host_vals = [c["survivors"] for c in host_cells]
    out["doc_claim_check"] = {
        "claim": ("parent 6.6 / model 4-B: device survivors are exactly "
                  "0/4096 in all four cells at 2.75 and 3.00 (Run A), host "
                  "survivors 878-1507/4096 at the same rungs"),
        "device_claim_verdict": ("CONFIRMED" if dev_vals and all(v == 0 for v in dev_vals)
                                 else "REFUTED"),
        "device_cells": sorted(dev_cells, key=lambda c: (c["rung"], c["variant"], c["rep"])),
        "device_n_cells": len(dev_vals),
        "host_cells": sorted(host_cells, key=lambda c: (c["rung"], c["variant"], c["rep"])),
        "host_survivors_min": min(host_vals) if host_vals else None,
        "host_survivors_max": max(host_vals) if host_vals else None,
        "host_range_claim_verdict": (
            "CONFIRMED" if host_vals and min(host_vals) == 878 and max(host_vals) == 1507
            else "REFUTED"),
        "source_dir": out["runA_contig"]["source_dir"],
    }
    return out


# --------------------------------------------------------------------------
# Target C: closed-loop h2d_per_op -> p_refreshed, plus lat / SF_EVICTION /
# LLC_VICTIMS, per MB/CHA
# --------------------------------------------------------------------------

def target_C(cl):
    by = {}
    for c in cl["cells"]:
        if c["arm"] != "co":
            continue
        by.setdefault(c["rung_mb_per_cha"], {}).setdefault(c["mode"], []).append(c)

    rungs = {}
    for rung in sorted(by):
        node = {}
        for mode in sorted(by[rung]):
            cs = sorted(by[rung][mode], key=lambda c: c["rep"])
            h2d = [c["h2d_per_op"] for c in cs]
            node[mode] = {
                "bw_gib_s_mean": r6(mean_or_none([c["bw_gib_s"] for c in cs])),
                "cha_llc_victims_mean": r6(mean_or_none([c["cha_llc_victims"] for c in cs])),
                "cha_sf_evict_mean": r6(mean_or_none([c["cha_sf_evict"] for c in cs])),
                "cha_sf_lookup_e_mean": r6(mean_or_none([c["cha_sf_lookup_e"] for c in cs])),
                "h2d_per_op_mean": r6(statistics.fmean(h2d)),
                "h2d_per_op_per_rep": [{"rep": c["rep"], "h2d_per_op": c["h2d_per_op"]}
                                       for c in cs],
                "host_gib_s_mean": r6(mean_or_none([c["host_gib_s"] for c in cs])),
                "lat_ns_mean": r6(mean_or_none([c["latency_ns_avg"] for c in cs])),
                "n_reps": len(cs),
                "p_refreshed_per_s": r6(statistics.fmean(h2d) / T_REFRESH_S_DOC),
            }
        # the doc's 6.3 table reads the lat-mode rows
        primary = node.get("lat", {})
        node["_primary_mode"] = "lat"
        node["summary"] = {
            "cha_llc_victims": primary.get("cha_llc_victims_mean"),
            "cha_sf_evict": primary.get("cha_sf_evict_mean"),
            "cha_sf_lookup_e": primary.get("cha_sf_lookup_e_mean"),
            "h2d_per_op": primary.get("h2d_per_op_mean"),
            "lat_ns": primary.get("lat_ns_mean"),
            "p_refreshed_per_s": primary.get("p_refreshed_per_s"),
        }
        rungs[rung] = node

    solo = {}
    for c in cl["cells"]:
        if c["arm"] == "co":
            continue
        solo.setdefault(c["arm"], {}).setdefault(c["mode"], []).append(c)
    solo_out = {}
    for arm in sorted(solo):
        solo_out[arm] = {}
        for mode in sorted(solo[arm]):
            cs = solo[arm][mode]
            solo_out[arm][mode] = {
                "bw_gib_s_mean": r6(mean_or_none([c["bw_gib_s"] for c in cs])),
                "lat_ns_mean": r6(mean_or_none([c["latency_ns_avg"] for c in cs])),
                "n_reps": len(cs),
            }

    return {
        "source_dir": cl["dir"],
        "source_columns": ["h2d_per_op", "latency_ns_avg", "cha_sf_evict",
                           "cha_llc_victims", "cha_sf_lookup_e", "bw_gib_s",
                           "host_ws_bytes", "arm", "mode", "rep"],
        "t_refresh_s": T_REFRESH_S_DOC,
        "t_refresh_s_exact": r6(T_REFRESH_S),
        "formula": "p_refreshed = h2d_per_op / 491.5e-6 s",
        "x_formula": "mb_per_cha = host_ws_bytes / 1MiB (32 pressure cores, 32 CHAs)",
        "note": ("the probe emits one lat-mode and one bw-mode cell per rung; "
                 "parent 6.3 reads the lat-mode rows, mirrored under 'summary'"),
        "by_rung": rungs,
        "solo_reference": solo_out,
    }


# --------------------------------------------------------------------------
# Target D: recency ratio p_stale / p_refreshed
# --------------------------------------------------------------------------

def target_D(oneshot, tC):
    """p_stale = -ln(1 - drop) / T_exposure.  When drop == 1.0 exactly the
    log diverges, so report a FLOOR using the detector's resolution: the
    smallest observable non-zero survival is 1 line out of seed_lines, i.e.
    drop_max_observable = 1 - 1/seed_lines -> p_stale >= ln(seed_lines)/T."""
    out = {"formula_p_stale": "p_stale = -ln(1 - drop) / 5 s",
           "formula_floor": ("drop == 1.0 -> p_stale >= ln(seed_lines)/5 s "
                             "= ln(4096)/5 = 1.66355 /s (detector resolution "
                             "is 1 surviving line out of 4096)"),
           "formula_ratio": "recency_ratio = p_stale / p_refreshed",
           "p_refreshed_source_dir": tC["source_dir"],
           "t_exposure_s": T_EXPOSURE_S,
           "by_run": {}}

    p_ref = {}
    for rung, node in tC["by_rung"].items():
        v = node["summary"]["p_refreshed_per_s"]
        if v is not None and v > 0.0:
            p_ref[rung] = v

    for run_key, run in sorted(oneshot.items()):
        per_run = {}
        for c in run["cells"]:
            per_run.setdefault(c["variant"], {}).setdefault(
                c["rung_mb_per_cha"], []).append(c)
        entry = {}
        for var in sorted(per_run):
            entry[var] = {}
            for rung in sorted(per_run[var]):
                cs = per_run[var][rung]
                seed = cs[0]["seed_lines"]
                drop = statistics.fmean(c["drop_pct"] for c in cs) / 100.0
                floored = drop >= 1.0
                if floored:
                    p_stale = math.log(seed) / T_EXPOSURE_S
                else:
                    p_stale = -math.log(1.0 - drop) / T_EXPOSURE_S
                rec = {
                    "drop_mean": r6(drop),
                    "is_floor": floored,
                    "p_stale_per_s": r6(p_stale),
                    "seed_lines": seed,
                }
                if rung in p_ref:
                    rec["p_refreshed_per_s"] = p_ref[rung]
                    rec["recency_ratio"] = r6(p_stale / p_ref[rung])
                    rec["recency_ratio_is_floor"] = floored
                else:
                    rec["p_refreshed_per_s"] = None
                    rec["recency_ratio"] = None
                    rec["recency_ratio_is_floor"] = floored
                    rec["note"] = "no closed-loop rung at this MB/CHA"
                entry[var][rung] = rec
        out["by_run"][run_key] = {"source_dir": run["dir"], "by_variant": entry}
    return out


# --------------------------------------------------------------------------
# Target E: host-arm saturation at high rungs
# --------------------------------------------------------------------------

def target_E(oneshot):
    out = {"definition": ("host-arm drop % at the highest rungs each run "
                          "reached; the model must NOT drive the host victim "
                          "to 100 %"),
           "by_run": {}}
    for run_key, run in sorted(oneshot.items()):
        host_cells = [c for c in run["cells"] if c["victim_arm"] == "host"]
        if not host_cells:
            continue
        rungs = sorted({c["rung_mb_per_cha"] for c in host_cells})
        top = rungs[-1]
        high = [r for r in rungs if float(r) >= 3.25] or [top]
        node = {}
        for rung in high:
            byvar = {}
            for c in host_cells:
                if c["rung_mb_per_cha"] != rung:
                    continue
                byvar.setdefault(c["variant"], []).append(c)
            for var in sorted(byvar):
                cs = sorted(byvar[var], key=lambda c: c["rep"])
                node.setdefault(rung, {})[var] = {
                    "drop_pct_mean": r6(statistics.fmean(c["drop_pct"] for c in cs)),
                    "drop_pct_per_rep": [{"rep": c["rep"], "drop_pct": c["drop_pct"]}
                                         for c in cs],
                    "survivors_per_rep": [{"rep": c["rep"], "survivors": c["survivors"]}
                                          for c in cs],
                    "cha_exp_sf_evict_mean": r6(statistics.fmean(
                        c["cha_exp_sf_evict"] for c in cs)),
                    "seed_lines": cs[0]["seed_lines"],
                }
        out["by_run"][run_key] = {
            "source_dir": run["dir"],
            "highest_rung": top,
            "high_rungs": node,
            "saturates_to_100pct": any(
                v["drop_pct_mean"] >= 100.0
                for rung in node.values() for v in rung.values()),
        }
    return out


# --------------------------------------------------------------------------
# Aggregated per-rung pressure context (SF_EVICTION etc.), all variants
# --------------------------------------------------------------------------

def pressure_context(oneshot):
    out = {}
    for run_key, run in sorted(oneshot.items()):
        per_rung = {}
        for c in run["cells"]:
            per_rung.setdefault(c["rung_mb_per_cha"], []).append(c)
        node = {}
        for rung in sorted(per_rung):
            cs = per_rung[rung]
            dev = [c for c in cs if c["victim_arm"] == "device"]
            host = [c for c in cs if c["victim_arm"] == "host"]
            node[rung] = {
                "n_cells": len(cs),
                "host_ws_bytes": cs[0]["host_ws_bytes"],
                "host_ws_mib_per_core": cs[0]["host_ws_mib_per_core"],
                "mb_per_cha_exact": cs[0]["mb_per_cha_exact"],
                "exposure_s": cs[0]["exposure_s"],
                "seed_lines": cs[0]["seed_lines"],
                "host_gib_s_mean_all": r6(statistics.fmean(c["host_gib_s"] for c in cs)),
                "cha_exp_sf_evict_mean_all": r6(statistics.fmean(
                    c["cha_exp_sf_evict"] for c in cs)),
                "cha_exp_sf_evict_mean_device_arm": r6(statistics.fmean(
                    c["cha_exp_sf_evict"] for c in dev)) if dev else None,
                "cha_exp_sf_evict_mean_host_arm": r6(statistics.fmean(
                    c["cha_exp_sf_evict"] for c in host)) if host else None,
                "cha_exp_sf_evict_per_s_mean_all": r6(statistics.fmean(
                    c["sf_evict_per_s"] for c in cs)),
                "cha_exp_sf_evict_per_s_mean_device_arm": r6(statistics.fmean(
                    c["sf_evict_per_s"] for c in dev)) if dev else None,
                "cha_exp_llc_victims_mean_all": r6(statistics.fmean(
                    c["cha_exp_llc_victims"] for c in cs)),
                "exposure_clst_host_s_to_i_mean_device_arm": r6(statistics.fmean(
                    c["exposure_clst_host_s_to_i"] for c in dev)) if dev else None,
            }
        out[run_key] = {"source_dir": run["dir"], "by_rung": node}
    return out


# --------------------------------------------------------------------------
# main
# --------------------------------------------------------------------------

def main():
    ap = argparse.ArgumentParser(description=__doc__,
                                 formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--repo-root", required=True,
                    help="repo root that contains log/ and doc/")
    ap.add_argument("--out", required=True, help="output JSON path")
    args = ap.parse_args()

    root = os.path.abspath(args.repo_root)

    oneshot = {}
    for key, reldir, label in ONESHOT_RUNS:
        oneshot[key] = load_oneshot(root, key, reldir, label)

    ck, creldir, clabel = CLOSED_LOOP_RUN
    cl = load_closed_loop(root, ck, creldir, clabel)

    tC = target_C(cl)

    doc = {
        "schema": "sf_replacement_validation_targets/1",
        "generated_by": "python/models/sf_replacement/data/extract_targets.py",
        "owning_doc": "doc/opened_issues/sf_replacement_policy_model.md",
        "parent_doc": "doc/opened_issues/local_sf_capacity_cross_rig.md",
        "constants": {
            "n_cha": N_CHA,
            "t_exposure_s": T_EXPOSURE_S,
            "t_refresh_s_doc": T_REFRESH_S_DOC,
            "t_refresh_s_exact": r6(T_REFRESH_S),
            "oneshot_pressure_cores": 31,
            "closed_loop_pressure_cores": 32,
            "victim_lines": 4096,
        },
        "runs": {
            **{k: {"dir": v["dir"], "label": v["label"],
                   "kind": "one_shot", "n_cells": v["n_cells"],
                   "manifest": v["manifest"]}
               for k, v in sorted(oneshot.items())},
            ck: {"dir": cl["dir"], "label": cl["label"],
                 "kind": "closed_loop", "n_cells": cl["n_cells"],
                 "manifest": cl["manifest"]},
        },
        "targets": {
            "A_oneshot_drop_pct": target_A(oneshot),
            "B_survivor_counts": target_B(oneshot),
            "C_closed_loop": tC,
            "D_recency_ratio": target_D(oneshot, tC),
            "E_host_saturation": target_E(oneshot),
        },
        "pressure_context": pressure_context(oneshot),
        "cells": {
            **{k: v["cells"] for k, v in sorted(oneshot.items())},
            ck: cl["cells"],
        },
    }

    outp = args.out if os.path.isabs(args.out) else os.path.join(root, args.out)
    os.makedirs(os.path.dirname(outp), exist_ok=True)
    with open(outp, "w", encoding="utf-8") as fh:
        json.dump(doc, fh, indent=2, sort_keys=True)
        fh.write("\n")
    print(f"wrote {outp}")
    print(f"  runs: {len(doc['runs'])}, "
          f"one-shot cells: {sum(len(oneshot[k]['cells']) for k in oneshot)}, "
          f"closed-loop cells: {len(cl['cells'])}")


if __name__ == "__main__":
    main()
