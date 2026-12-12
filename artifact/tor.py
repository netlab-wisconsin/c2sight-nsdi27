"""Replay requester TOR residence and the separate host read thread ladder."""
import csv
import json
from math import isfinite
from pathlib import Path
from statistics import median

ROOT = Path(__file__).resolve().parents[1]
RAW = ROOT / "artifact/raw"
PLOTS = Path("doc/writing/plots")
HOST = PLOTS / "path2/saturation/data/host_selfload.csv"
RUNS = {"RdCurr": "log/breakdown_tor_residency/rdcurr_matched_20260916",
        "RdShared": "log/breakdown_tor_residency/v2_matched_20260903"}
GROUPS = {"1": ("ingress", "occ", "tor_drd", "tor_own")}
GROUPS["0"] = (*GROUPS["1"], "torq_remote")
ARMS = {"1": "intra-socket", "0": "inter-socket"}
THREADS = (1, 2, 3, 4, 6, 8, 10, 12, 16, 20, 24, 31)
CORNERS = {"1": "S1.S1_M", "2": "S1.S0_I", "3": "S1.S0_M", "4": "S0.S0_I"}


def read(path):
    with path.open(newline="") as stream:
        reader = csv.DictReader(stream)
        rows = list(reader)
        if (not rows or len(set(reader.fieldnames)) != len(reader.fieldnames)
                or any(None in r or None in r.values() for r in rows)):
            raise ValueError(f"Malformed table {path}")
        return rows


def positive(value):
    x = float(value)
    if not isfinite(x) or x <= 0:
        raise ValueError(f"Invalid measurement {value}")
    return x


def corner(path, op):
    return CORNERS[path] + ".CXL_R-" + ("nc" if op == "RdCurr" else "shared")


def residency(rows):
    cells = {}
    for r in rows:
        path, op, rep = r["path"], r["opcode"], r["rep"]
        key = path, op, rep
        if (key in cells or path not in CORNERS or op not in RUNS or rep not in ("1", "2", "3")
                or r["corner"] != corner(path, op)
                or (r["class_req"], r["socket_req"], r["cha_index"], r["bucket_n"],
                    r["uncore_ghz"]) != ("PRQ_NON_IOSF", "S1", "15", "16", "2.3")
                or any(r[g] != "1" for g in ("gate_ins_req", "gate_clock", "gate_cha",
                       "gate_reject", "gate_latency", "instrument_ok_req", "quotable_req"))):
            raise ValueError(f"Unexpected or failed TOR sample {key}")
        inserts = positive(r["ins_req"])
        ns = positive(r["occ_req"]) / inserts / float(r["uncore_ghz"])
        cells[key] = round(ns, 3), inserts, positive(r["e2e_median_ns"])
    if len(cells) != 24:
        raise ValueError("Incomplete TOR repeats")
    points = {}
    for path in CORNERS:
        for op in RUNS:
            times, inserts, latency = zip(*(cells[path, op, rep] for rep in "123"))
            points[path, op] = dict(R_req_ns=median(times), R_req_lo_ns=min(times),
                                    R_req_hi_ns=max(times), ins_req=median(inserts),
                                    e2e_ns=median(latency))
    return points


def selfload(rows):
    remaining = {(node, group, str(n), rep) for node in GROUPS for group in GROUPS[node]
                 for n in THREADS for rep in "123"}
    pool = {(arm, str(n)): [] for arm in ARMS.values() for n in THREADS}
    excluded = []
    for r in rows:
        node, group, n, rep = key = (r["victim_node"], r["cha_group"], r["press_threads_active"], r["rep"])
        if key not in remaining or r["victim_socket"] != "1":
            raise ValueError(f"Unexpected or duplicate host sample {key}")
        remaining.remove(key)
        rate = positive(r["achieved_total_gib_s"])
        miss = positive(r["solo_l3_miss_per_hop"])
        if r["valid"] != str(int(miss >= 0.9)):
            raise ValueError(f"Host admission mismatch {key}")
        if r["valid"] == "1":
            pool[ARMS[node], n].append(rate)
        else:
            excluded.append(dict(arm=ARMS[node], threads=int(n), group=group,
                                 rep=int(rep), l3_misses_per_line=miss))
    if remaining:
        raise ValueError("Incomplete host repeats")
    points = {}
    for key, rates in pool.items():
        # Match the four-decimal GiB/s intermediate in selfload_summary.csv.
        mid = round(median(rates), 4)
        points[key] = dict(reps=len(rates), gib_s_median=mid,
                           gb_s_median=round(mid * 1.073741824, 4),
                           gb_s_min=round(min(rates) * 1.073741824, 4),
                           gb_s_max=round(max(rates) * 1.073741824, 4))
    return points, excluded


def check_table(path, points, work):
    rows = read(ROOT / path)
    seen = set()
    for row in rows:
        if path == HOST:
            if row["kernel"] != "rd":
                continue
            key = row["arm"], row["threads"]
        else:
            op = row["opcode"]
            if op not in RUNS:
                continue
            key = row["path"], op
            if (row["run_dir"] != RUNS[op] or row["instrument_ok_req"] != "1"
                    or row["corner"] != corner(row["path"], op)):
                raise ValueError(f"Unexpected TOR reference {key}")
        if key in seen or key not in points:
            raise ValueError(f"Unexpected or duplicate reference {key}")
        seen.add(key)
        for name, value in points[key].items():
            if float(row[name]) != value:
                raise ValueError(f"Frozen mismatch {key} {name}")
            row[name] = str(value)
    if seen != points.keys():
        raise ValueError(f"Incomplete reference {path}")
    if work is not None:
        target = (Path(work) / path).resolve()
        if not target.is_relative_to(Path(work).resolve()) or target.samefile(ROOT / path):
            raise ValueError("TOR requires isolated copies")
        with target.open("w", newline="") as stream:
            writer = csv.DictWriter(stream, rows[0].keys())
            writer.writeheader()
            writer.writerows(rows)


def analyze(work=None):
    points = residency(read(RAW / "tor_reads.csv"))
    rates, excluded = selfload(read(RAW / "tor_host.csv"))
    for paths in ("13", "24"):
        check_table(PLOTS / f"breakdown/path{paths}/data/tor_residency.csv",
                    {k: p for k, p in points.items() if k[0] in paths}, work)
    check_table(HOST, rates, work)
    return {
        "requester": {f"P{path}/{op}": p for (path, op), p in points.items()},
        "uncore_ghz": 2.3,
        "requester_reps_per_point": 3,
        "host_reads": {f"{arm}/{n}": p for (arm, n), p in rates.items()},
        "local_minus_remote_gb_s": {
            str(n): round(rates["intra-socket", str(n)]["gb_s_median"]
                          - rates["inter-socket", str(n)]["gb_s_median"], 4) for n in THREADS},
        "excluded_below_0.9_l3_misses_per_line": excluded,
        "frozen": "Other TOR fields, model segments, host CAS and occupancy counts, writes."
    }


if __name__ == "__main__":
    print(json.dumps(analyze(), indent=2, allow_nan=False))
