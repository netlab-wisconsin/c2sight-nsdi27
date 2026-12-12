"""Recompute Fig. 8 and 14 curve medians from per-repetition measurements."""
import csv
import itertools
import math
import statistics
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "python/experiments/dram_rw_bwlat"))
from reduce_dram_rw_bwlat import apply_reducer_gates, gate_names

RUN = "formal_20260901_201502_rev2b"
# As in extract_probe_pressure.py, disagreements between counter passes
# disqualify queue evidence, but do not invalidate the base latency bracket.
PASS_MATCH_BITS = 0x080 | 0x200000


def read_rows(path):
    with path.open(newline="") as f:
        return list(csv.DictReader(f))


def analyze(work=None):
    rows = read_rows(ROOT / "artifact/raw/imc_base.csv")
    extra = apply_reducer_gates(rows)
    cells = {r["logical_cell_id"]: r for r in rows}
    if len(cells) != 672 or len(rows) != len(cells):
        raise ValueError("Expected 672 unique base measurements")
    seen = set()
    comparisons = {}
    rejected = {}
    admitted = plotted = 0
    for path, probe, pressure in itertools.product(("path2", "path4"), *[("read", "write")] * 2):
        panel = f"probe_{probe}_pressure_{pressure}"
        table = Path("doc/writing/plots/mod_imc") / path / "data" / f"{panel}_points.csv"
        points = read_rows(ROOT / table)
        if len(points) != 28:
            raise ValueError(f"Incomplete panel {path}/{panel}")
        for point in points:
            ids = point["source_cell_ids"].split()
            if point["source_run"] != RUN or len(set(ids)) != 3 or seen.intersection(ids):
                raise ValueError(f"Bad provenance for {ids}")
            seen.update(ids)
            keep = []
            if {cells[k]["rep"] for k in ids} != {"0", "1", "2"}:
                raise ValueError(f"Incomplete repetitions for {ids}")
            for key in ids:
                r = cells[key]
                if (r["figure"], r["probe_dir"], r["pressure_dir"], r["line_id"], r["rate_level"]) != (
                        path, probe, pressure, point["line_id"], point["rate_level"]):
                    raise ValueError(f"Mismatched cell {key}")
                if (r["pass_id"], r["imc_rel"], r["probe_path"]) != (
                        "ladder.base", point["imc_rel"], point["probe_path"]):
                    raise ValueError(f"Mismatched arm for {key}")
                mask = (int(r["gate_mask"], 16) | extra[id(r)]) & ~PASS_MATCH_BITS
                if mask:
                    rejected[key] = gate_names(mask) or hex(mask)
                else:
                    if not all(math.isfinite(float(r[col])) for col in ("pressure_dram_gbps", "delta_latency_ns")):
                        raise ValueError(f"Invalid measurement for {key}")
                    keep.append(r)
            if len(keep) != int(point["n_admitted"]) or (len(keep) >= 2) != (point["admitted"] == "1"):
                raise ValueError(f"Admission mismatch for {ids}")
            admitted += len(keep)
            point.update(n_admitted=len(keep), admitted=int(len(keep) >= 2))
            plotted += point["admitted"]
            if not keep:
                point.update(dlat_med_ns="", bw_med_gbps="")
                continue
            # Delta was recorded before the separate solo/loaded fields were
            # rounded. Aggregate the per-rep differences, not two medians.
            delta = round(statistics.median(float(r["delta_latency_ns"]) for r in keep), 4)
            bw = 0 if point["rate_level"] == "parked" else round(statistics.median(
                float(r["pressure_dram_gbps"]) for r in keep), 4)
            if (delta, bw) != (float(point["dlat_med_ns"]), float(point["bw_med_gbps"])):
                raise ValueError(f"Frozen median mismatch for {ids}")
            point.update(dlat_med_ns=delta, bw_med_gbps=bw)
            if len(keep) >= 2 and point["rate_level"] == "0.95" and probe == "read":
                key = f"{path}/{pressure}/{point['probe_path']}"
                comparisons.setdefault(key, {})[point["imc_rel"]] = {"GB/s": bw, "ns": delta}
        if work is not None:
            target = work / table
            if target.resolve() != work.resolve() / table or target.samefile(ROOT / table):
                raise ValueError("Expected an isolated iMC renderer tree")
            with target.open("w", newline="") as stream:
                writer = csv.DictWriter(stream, fieldnames=points[0].keys())
                writer.writeheader()
                writer.writerows(points)
    if seen != cells.keys():
        raise ValueError("Unconsumed base measurements")
    for pair in comparisons.values():
        pair["same_minus_other_ns"] = round(pair["same_imc"]["ns"] - pair["different_imc"]["ns"], 4)
    if (admitted, plotted, comparisons["path2/read/IntraC"]["same_minus_other_ns"]) != (
            646, 220, 214.1568):
        raise ValueError("Unexpected iMC coverage or contrast")
    return {"run": RUN, "plotted_points": plotted, "rejected": rejected, "cells": len(seen), "admitted_cells": admitted,
            "curve_points": len(seen) // 3, "read_probe_at_0.95": comparisons}
