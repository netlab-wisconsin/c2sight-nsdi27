"""Replay the paced Local SF sweep and the 1024-line host-pressure controls."""
import csv
import json
from collections import Counter, defaultdict
from math import isclose, isfinite
from pathlib import Path
from statistics import mean, median, stdev

ROOT = Path(__file__).resolve().parents[1]
RAW = ROOT / "artifact/raw"
PLOTS = Path("doc/writing/plots/mod_sf")
KNEE = PLOTS / "knee/data/host_ws_knee_paced.csv"
PRESSURE = PLOTS / "bwlat/data/summary_sfb.csv"
PROBES = ("interD_c", "interCD_c")
REFUSE = 0x400 | 0x008 | 0x200000 | 0x80000 | 0x1000000


def read_rows(path):
    with path.open(newline="") as f:
        return list(csv.DictReader(f))


def reduce_knee(rows):
    groups = defaultdict(list)
    seen = set()
    for r in rows:
        size = int(r["host_ws_bytes"])
        arm = r["arm"]
        key = size, arm, r["mode"], int(r["rep"])
        if (key in seen or key[2] not in ("lat", "bw") or key[3] not in range(1, 6)
                or r["run_id"] != "A2_paced_r192" or r["rc"] != "0" or r["bstat_ok"] != "1"
                or r["device_hint"] != "shared" or int(r["device_window_bytes"]) != 262144
                or r["host_range_policy"] != "per_core_shared_by_smt_even_odd_lines"
                or float(r["host_rate_gib_s_target"]) != 192 or r["host_prefetch"] != "off"):
            raise ValueError(f"Invalid knee cell {key}")
        seen.add(key)
        if arm == "co":
            if (size not in range(1 << 20, (4 << 20) + 1, 1 << 18)
                    or not 0.99 <= float(r["overlap_frac"]) <= 1
                    or (r["rate_ok"], r["host_saturated"]) != ("1", "0")):
                raise ValueError(f"Invalid paced cell {key}")
        elif arm not in ("solo_before", "solo_after") or size:
            raise ValueError(f"Invalid solo cell {key}")
        groups[size].append(r)
    if len(seen) != 150:
        raise ValueError("Incomplete paced sweep")
    solo = median(float(r["latency_ns_avg"]) for r in groups.pop(0) if r["mode"] == "lat")
    points = {}
    for size, cells in sorted(groups.items()):
        def values(field, mode=None):
            return [float(r[field]) for r in cells if mode is None or mode == r["mode"]]
        lat = values("latency_ns_avg", "lat")
        bw = values("bw_gib_s", "bw")
        h2d = values("h2d_per_op", "lat")
        ratios = values("host_rate_ratio")
        points[size] = dict(host_ws_mib=size / 2**20, n_lat=len(lat), n_bw=len(bw),
                            latency_ns_mean=mean(lat), latency_ns_median=median(lat),
                            latency_ns_stdev=stdev(lat), bw_gib_s_mean=mean(bw),
                            bw_gib_s_median=median(bw), bw_gib_s_stdev=stdev(bw),
                            h2d_lat_per_op_mean=mean(h2d), h2d_lat_per_op_min=min(h2d),
                            h2d_lat_per_op_max=max(h2d), h2d_bw_per_op_mean=mean(values("h2d_per_op", "bw")),
                            host_gib_s_mean=mean(values("host_gib_s")), latency_vs_solo=mean(lat)/solo,
                            host_rate_ratio_min=min(ratios), host_rate_ratio_max=max(ratios),
                            valid=1, n_rate_ok=len(cells), n_saturated=0)
    return points


def quartiles(counts):
    n = sum(counts.values())
    ranks = [int(q * (n - 1) + 0.5) for q in (0.25, 0.5, 0.75)]
    seen = 0
    result = []
    for ps in sorted(counts):
        seen += counts[ps]
        while len(result) < 3 and seen > ranks[len(result)]:
            result.append(float(f"{ps / 1000:.2f}"))
    return result


def reduce_pressure(rows):
    groups = defaultdict(list)
    seen = set()
    for r in rows:
        probe = r["row"].removeprefix("sfb_")
        op = {"fwd": "lookup", "alloc": "alloc"}.get(r["press_sf"])
        key = probe, op, r["cha_rel"], float(r["press_target_gib_s"])
        cell = key, int(r["rep"]), int(r["pmon_pass"])
        if (cell in seen or probe not in PROBES or not op or key[2] not in ("same", "diff")
                or cell[1] not in range(3) or cell[2] not in range(1, 6)
                or r["run_id"] != f'{r["row"]}__{r["press_sf"]}_host'
                or r["press_release"] != ("victim" if op == "alloc" else "")
                or (r["victim_owner"], r["press_site"], r["ring_lines"]) != ("host", "home", "1024")):
            raise ValueError(f"Invalid pressure cell {cell}")
        seen.add(cell)
        groups[key].append(r)
    if len(seen) != 720 or len(groups) != 64:
        raise ValueError("Incomplete pressure sweep")
    points = {}
    for key, cells in sorted(groups.items()):
        pool = Counter()
        kept = []
        gate = 0
        for r in cells:
            flags = int(r["gate_flags"])
            if flags & REFUSE:
                continue
            gate |= flags
            kept.append(r)
            total = 0
            for pair in r["bins_ps"].split():
                ps, count = map(int, pair.split(":"))
                if ps <= 0 or count <= 0:
                    raise ValueError(f"Invalid histogram {key}")
                pool[ps] += count
                total += count
            if not total or total != int(r["probe_samples"]):
                raise ValueError(f"Sample count mismatch {key}")
        rates = [float(r["press_achieved_gib_s"]) for r in kept]
        if not rates or not all(isfinite(x) and x >= 0 for x in rates):
            raise ValueError(f"Invalid pressure rates {key}")
        q25, q50, q75 = quartiles(pool)
        points[key] = dict(press_bytes_per_s=round(median(rates) * 2**30),
                           p25_ns=q25, p50_ns=q50, p75_ns=q75, n_samples=sum(pool.values()),
                           cells=len(kept), cells_dropped=len(cells)-len(kept), gate_flags=gate,
                           reps=len({r["rep"] for r in kept}), passes=len({r["pmon_pass"] for r in kept}))
    return points


def update(rows, table, points, verify):
    seen = set()
    for r in rows:
        if table == KNEE:
            key = int(r["host_ws_bytes"])
        else:
            if (r["row"] not in PROBES or r["ring_lines"] != "1024" or r["victim_owner"] != "host"
                    or r["campaign_kind"] != "normal" or r["press_site"] != "home"):
                continue
            key = r["row"], r["press_sf"], r["cha_rel"], float(r["press_target_gib_s"])
            if (r["rung"] == "0") != (key[-1] == 0):
                raise ValueError(f"Invalid baseline {key}")
        if key not in points or key in seen:
            raise ValueError(f"Unexpected SF point {key}")
        seen.add(key)
        for field, value in points[key].items():
            if verify and not isclose(float(r[field]), value, rel_tol=0, abs_tol=1e-12):
                raise ValueError(f"Frozen SF {field} mismatch for {key}")
            r[field] = str(value)
    if seen != points.keys():
        raise ValueError(f"Incomplete SF table {table}")


def analyze(work=None):
    knee = reduce_knee(read_rows(RAW / "sf_knee.csv"))
    pressure = reduce_pressure(read_rows(RAW / "sf_pressure.csv"))
    for table, points in ((KNEE, knee), (PRESSURE, pressure)):
        update(read_rows(ROOT / table), table, points, True)
        if work is not None:
            target = Path(work).resolve() / table
            if not target.is_file():
                continue
            if not target.resolve().is_relative_to(Path(work).resolve()) or target.samefile(ROOT / table):
                raise ValueError("SF replay requires an isolated copy")
            rows = read_rows(target)
            update(rows, table, points, False)
            with target.open("w", newline="") as f:
                writer = csv.DictWriter(f, fieldnames=list(rows[0]))
                writer.writeheader()
                writer.writerows(rows)
    curves = defaultdict(list)
    for (probe, op, rel, target), point in pressure.items():
        baseline = pressure[probe, op, rel, 0]["p50_ns"]
        curves[f"{probe}/{op}/{rel}"].append(dict(
            target_gib_s=target, added_ns=round(point["p50_ns"] - baseline, 2), **point))
    return dict(knee=list(knee.values()), pressure=dict(curves),
                pressure_points=len(pressure), dropped=sum(p["cells_dropped"] for p in pressure.values()))


if __name__ == "__main__":
    print(json.dumps(analyze(), indent=2, allow_nan=False))
