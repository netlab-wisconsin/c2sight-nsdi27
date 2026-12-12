"""Recompute both Figure 11 panels offline from projected primary cells."""
import csv
import io
import json
import math
import statistics
import sys
import tempfile
from collections import defaultdict
from pathlib import Path

from project_rsf import RUNS, fields

ROOT = Path(__file__).resolve().parents[1]
RAW = ROOT / "artifact/raw"
DATA = Path("doc/writing/plots/mod_rsf/ws_bwlat/data")
sys.path.insert(0, str(ROOT))
from python.experiments.rsf_ws_bwlat import reduce as R  # noqa: E402


def load(tag):
    # The experiment reader expects a campaign directory containing result.csv.
    source = RAW / f"rsf_{tag}.csv"
    with source.open(newline="") as f:
        reader = csv.DictReader(f)
        if reader.fieldnames != fields(tag):
            raise ValueError(f"{tag}: wrong columns")
        for r in reader:
            if (None in r or None in r.values() or not r["gate_mask"]
                    or r["uniform_perf_admitted"] not in ("0", "1")):
                raise ValueError(f"{tag}: malformed cell")
            for k, value in r.items():
                if k in ("logical_cell_id", "pass_id", "phase", "mode", "path_id",
                         "gate_mask", "queue_arm"):
                    continue
                if value and not math.isfinite(float(value)):
                    raise ValueError(f"{tag}: invalid {k}")
    with tempfile.TemporaryDirectory() as tmp:
        (Path(tmp) / "result.csv").write_bytes(source.read_bytes())
        try:
            rows = R.load(tmp)
        except SystemExit as error:
            raise ValueError(str(error)) from error
    if (len(rows) != RUNS[tag][2] or len({r["logical_cell_id"] for r in rows}) != len(rows)
            or len({(r["path_id"], r["ws_display_mb"], r["phase"], R._rung_key(r),
                     r["rep"]) for r in rows}) != len(rows)):
        raise ValueError(f"{tag}: duplicate or missing primary cells")
    for r in rows:
        if (r["pass_id"] != "primary" or int(r["schema_version"]) != (6 if tag == "fixed" else 4)
                or (r["phase"] == "BR" and (not R.is_relative(r)
                                            or r["queue_load_admitted"] is None))):
            raise ValueError(f"{tag}: invalid cell {r['logical_cell_id']}")
    return rows


def fixed(rows):
    groups = defaultdict(list)
    R.fixed_classify(rows)
    for r in rows:
        if r["mode"] == R.FIXED_MODE:
            if r["target_ops_s"] != 128_000_000:
                raise ValueError("Unexpected fixed rate")
            if r["fixed_admitted"]:
                groups[r["path_id"], int(r["ws_display_mb"])].append(r)
    result = []
    for path in ("s0_s0dram", "s0_s1dram", "s0_hdm", "s1_hdm"):
        for (p, ws), group in sorted(groups.items()):
            if path != p or len(group) < 3:
                continue
            point = [path, ws, len(group)]
            for field in ("sample_p50_ns", "uniform_progress_line_gbps"):
                values = [r[field] for r in group]
                bounds = R._iqr(values) if len(values) >= 4 else (min(values), max(values))
                point.extend(f"{v:.6g}" for v in (statistics.median(values), *bounds))
            result.append([*point, sum(r["fixed_saturated"] for r in group),
                           f"{group[0]['target_ops_s'] * 64 / 1e9:.6g}"])
    return result


def stats(group, field):
    values = [r[field] for r in group]
    return statistics.median(values), *R._iqr(values)


def ladder(rows, ceilings, unstable=False):
    result, summary = [], []
    for (path, ws), ceiling in ceilings.items():
        groups = defaultdict(list)
        for r in R.relative_rows(rows, path, ws):
            if r["own_ceiling_mops"] != ceiling:
                raise ValueError(f"Wrong ceiling for {path} {ws}")
            groups[R._rung_key(r)].append(r)
        high = low = 0
        for index, rung in enumerate(sorted(groups, key=lambda k: (k == "U", k))):
            group = groups[rung]
            selected = [r for r in group if not unstable or r["sample_p95_ns"] < 100]
            p95 = stats(selected, "sample_p95_ns")
            p50 = stats(group, "sample_p50_ns")
            if index == 0:
                base95, base50 = p95[0], p50[0]
            point = [path, ws, "unpaced" if rung == "U" else rung,
                     "" if rung == "U" else rung, ceiling,
                     *stats(group, "achieved_fraction"), *stats(group, "achieved_line_gbps"),
                     *p95, p95[0] / base95, *p50, p50[0] / base50, len(group),
                     sum(int(r["load_saturated"]) for r in group),
                     sum(int(r["pool_split"]) for r in group)]
            if unstable:
                point.append(len(group) - len(selected))
                high += len(group) - len(selected)
                low += len(selected)
            result.append(point)
        if "U" not in groups:
            raise ValueError(f"Missing endpoint for {path} {ws}")
        summary.append(dict(path=path, mib=ws, ceiling_mops=ceiling,
                            p50_base_ns=base50, p95_base_ns=base95,
                            unpaced_p50_ratio=p50[0] / base50, unpaced_p95_ratio=p95[0] / base95,
                            admitted=sum(map(len, groups.values())), rungs=len(groups)))
        if unstable:
            summary[-1].update(high=high, low=low)
    return result, summary


CURVE = """path_id ws_display_mb rung target_fraction own_ceiling_mops
achieved_fraction_med achieved_fraction_q1 achieved_fraction_q3
achieved_gbps_med achieved_gbps_q1 achieved_gbps_q3
p95_ns_med p95_ns_q1 p95_ns_q3 p95_over_floor
p50_ns_med p50_ns_q1 p50_ns_q3 p50_over_base n_cells n_saturated n_pool_split""".split()
HEADERS = {
    "relative_load.csv": CURVE,
    "relative_load_16mb_mean.csv": [*CURVE, "n_p95_highmode"],
    "relative_load_ceilings.csv": "path_id ws_display_mb n_admitted own_ceiling_mops iqr_over_median".split(),
    "ceiling_cells.csv": """path_id ws_display_mb rep uniform_progress_mops pool_split
                            slow_worker_count uniform_admitted run""".split(),
    "ws_fixed_r128.csv": """path_id ws_display_mb n p50_median p50_q1 p50_q3 bw_median
                            bw_q1 bw_q3 n_saturated target_line_gbps""".split(),
}


def checked_table(name, rows):
    reference = ROOT / DATA / name
    with reference.open(newline="") as f:
        expected = list(csv.reader(f))
    output = io.StringIO()
    csv.writer(output).writerows([HEADERS[name], *rows])
    actual = list(csv.reader(io.StringIO(output.getvalue())))
    if len(expected) != len(actual):
        raise ValueError(f"{name}: wrong row count")
    for i, (a, b) in enumerate(zip(actual, expected), 1):
        if a != b:
            raise ValueError(f"{name}:{i}: recomputed {a}, expected {b}")
    return output.getvalue()


def analyze(work=None):
    runs = {tag: load(tag) for tag in RUNS}
    cals = R.own_ceilings(runs["formal"])
    key = ("s0_hdm", 16)
    unstable = [R.own_ceilings(runs[tag])[key] for tag in ("pilot", "cal")]
    if any(c["ok"] for c in unstable) or not all(c["ok"] for c in cals.values()):
        raise ValueError("Unexpected calibration stability")
    rates = [r["uniform_progress_mops"] for r in runs["cal"]]
    supplied = round(statistics.mean(rates), 2)
    cells = []
    for tag in ("formal", "pilot", "cal"):
        for r in runs[tag]:
            if r["phase"] == R.BR_CAL_PHASE:
                cells.append([r["path_id"], int(r["ws_display_mb"]), int(r["rep"]),
                              r["uniform_progress_mops"], int(r["pool_split"]),
                              int(r["slow_worker_count"]), int(R.uniform_admitted(r)), RUNS[tag][0]])
    cells.sort(key=lambda c: (c[1], c[7], c[2]))
    formal, normal = ladder(runs["formal"], {k: cals[k]["median"] for k in R.QROWS})
    mean, special = ladder(runs["mean"], {key: supplied}, unstable=True)
    tables = {
        "ws_fixed_r128.csv": fixed(runs["fixed"]),
        "relative_load.csv": formal,
        "relative_load_16mb_mean.csv": mean,
        "relative_load_ceilings.csv": [[*k, c["n"], c["median"], c["iqr_over_median"]]
                                       for k, c in cals.items()],
        "ceiling_cells.csv": cells,
    }
    checked = {name: checked_table(name, rows) for name, rows in tables.items()}
    if work is not None:
        for name, content in checked.items():
            path = Path(work) / DATA / name
            if path.exists():
                if (path.resolve() != Path(work).resolve() / DATA / name
                        or path.samefile(ROOT / DATA / name)):
                    raise ValueError("Refusing to overwrite original RSF inputs")
                path.write_bytes(content.encode())
    return dict(primary_cells=sum(map(len, runs.values())), table_rows={k: len(v) for k, v in tables.items()},
                relative=normal, unstable_16_mib=dict(**special[0], pilot_and_calibration=unstable,
                    external_mean_mops=statistics.mean(rates), min_mops=min(rates), max_mops=max(rates)))


if __name__ == "__main__":
    print(json.dumps(analyze(), indent=2, allow_nan=False))
