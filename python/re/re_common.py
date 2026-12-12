#!/usr/bin/env python3
"""Shared helpers for the python/re analyzers.

The analyzers parse ONLY two machine formats produced by the src/re C tools
(PLAN.md section 2):

  - `PT key=value ...` lines, in report.txt / raw/*.log
  - csv/*.csv files

No human tables are parsed, ever. This module holds the PT parser, the CSV
row readers, the run-dir discovery, and the tiny verdict-writing helpers the
three analyzers share.
"""
from __future__ import annotations

import csv
import glob
import json
import os
from pathlib import Path


def parse_pt(line: str) -> dict:
    """Parse one `PT k=v k=v ...` line into a dict.

    Values that look like numbers (int or float) become floats; everything
    else stays a string. Empty string -> {}.
    """
    line = line.strip()
    if line.startswith("PT "):
        line = line[3:]
    out: dict = {}
    for tok in line.split():
        if "=" not in tok:
            continue
        k, v = tok.split("=", 1)
        try:
            f = float(v)
            out[k] = f
        except ValueError:
            out[k] = v
    return out


def _num(v):
    """Coerce a CSV cell to float when possible (csv gives strings)."""
    try:
        return float(v)
    except (TypeError, ValueError):
        return v


def read_csv(path: Path) -> list[dict]:
    """Read a CSV file into a list of row dicts (str keys, coerced values).

    Returns [] when the file is missing — every verdict function treats
    "no data" as inconclusive, never as a positive finding.
    """
    rows: list[dict] = []
    if not path.is_file():
        return rows
    with open(path, newline="") as f:
        for r in csv.DictReader(f):
            rows.append({k: _num(v) for k, v in r.items() if k is not None})
    return rows


def pt_lines_in(dirpath: Path) -> list[str]:
    """Every PT line in the dir's report.txt and raw/*.log, in file order."""
    lines: list[str] = []
    for cand in [dirpath / "report.txt"] + sorted(glob.glob(str(dirpath / "raw" / "*.log"))):
        p = Path(cand)
        if not p.is_file():
            continue
        with open(p, errors="replace") as f:
            for line in f:
                if line.startswith("PT "):
                    lines.append(line)
    return lines


def find_subdirs(run: Path, prefix: str) -> list[Path]:
    """Run subdirs whose name starts with @prefix (e.g. 'rsf_capacity')."""
    if not run.is_dir():
        return []
    out = []
    for p in sorted(run.iterdir()):
        if p.is_dir() and p.name.startswith(prefix):
            out.append(p)
    return out


def hdm_node_from_sysfs() -> int | None:
    """The CPU-less NUMA node = the CXL HDM node, read from sysfs.

    Mirrors src/device/hdm_discover.c's second ladder rung: an online node
    with memory whose cpulist is empty (plus the cxl target_node when the
    driver exposes it). Returns None when no candidate exists — which is the
    honest answer on a host whose CXL device is not enumerated.
    """
    try:
        for reg in glob.glob("/sys/bus/cxl/devices/region*/target_node"):
            with open(reg) as f:
                return int(f.read().strip())
    except OSError:
        pass
    node_dir = "/sys/devices/system/node"
    if not os.path.isdir(node_dir):
        return None
    best = None
    for name in sorted(os.listdir(node_dir)):
        if not name.startswith("node"):
            continue
        nid_s = name[4:]
        if not nid_s.isdigit():
            continue
        try:
            with open(f"{node_dir}/{name}/cpulist") as f:
                if f.read().strip():
                    continue  # has CPUs -> ordinary host node
            with open(f"{node_dir}/{name}/meminfo") as f:
                for line in f:
                    if line.startswith("MemTotal:"):
                        kb = int(line.split()[1])
                        if kb > 0:
                            best = int(nid_s)
                        break
        except OSError:
            continue
    return best


def write_verdict(run: Path, subdir: Path | None, payload: dict) -> None:
    """Write verdict.json into @subdir (when given) and merge into @run's.

    The plan wants a verdict.json in every run dir AND a final one at $RUN;
    the $RUN one merges each suite's payload under its suite key. $RUN's
    summary.md is REGENERATED from the merged payloads on every call, so a
    re-run of any analyzer replaces the summary instead of duplicating it.
    """
    out = payload
    if subdir is not None and subdir.is_dir():
        with open(subdir / "verdict.json", "w") as f:
            json.dump(payload, f, indent=2)
            f.write("\n")
    final = run / "verdict.json"
    merged: dict = {}
    if final.is_file():
        try:
            merged = json.loads(final.read_text())
        except (OSError, ValueError):
            merged = {}
    suite = str(payload.get("suite", "unknown"))
    if payload.get("mode"):
        suite = f"{suite}/{payload['mode']}"
    merged[suite] = payload
    with open(final, "w") as f:
        json.dump(merged, f, indent=2)
        f.write("\n")
    lines = ["# spr_uncore_re — summary\n"]
    for suite, p in sorted(merged.items()):
        lines.append(f"\n## {suite}")
        v = p.get("verdict") or p.get("best_model") or "?"
        lines.append(f"\n- verdict: **{v}**")
        for key in _SUMMARY_KEYS:
            if key in p and p[key] is not None:
                v = p[key]
                if isinstance(v, float):
                    v = f"{v:.2f}"
                lines.append(f"- {key}: {v}")
        for n in p.get("notes", []) or []:
            lines.append(f"- {n}")
        lines.append("")
    (run / "summary.md").write_text("\n".join(lines))
    return out


def append_summary(run: Path, text: str) -> None:
    """Legacy append helper — kept for callers that want extra prose, but
    note it is OVERWRITTEN by the next write_verdict() call."""
    p = run / "summary.md"
    if not p.exists():
        p.write_text("# spr_uncore_re — summary\n\n")
    with open(p, "a") as f:
        f.write(text)


def append_subdir_summary(subdir: Path, text: str) -> None:
    """Write the per-subdir summary.md (the plan's per-run-dir layout).
    Overwrites — one section per analyzer run, no accumulation."""
    if subdir is None or not subdir.is_dir():
        return
    p = subdir / "summary.md"
    with open(p, "w") as f:
        f.write(f"# {subdir.name}\n\n")
        f.write(text)


# Interesting keys per payload, in display order (anything else is in
# `notes`). Only present keys are rendered.
_SUMMARY_KEYS = (
    "llc_ways_estimate",
    "sf_threshold",
    "best_model",
    "fit_score",
    "model_scores",
    "bracket_MiB",
    "threshold_crossing",
    "event29_stale_snoop_ns",
    "event30_install_ns",
    "victim_drop",
    "n_sig_cha",
    "hot_frac",
    "socket",
    "snoop",
    "lat_ns",
    "conditions",
)
