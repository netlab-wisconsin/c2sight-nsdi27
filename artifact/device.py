"""Replay the paired device reads in Figures 5 and 9 from active-frame counts."""
import csv
import json
from math import isfinite
from pathlib import Path
from statistics import median

ROOT = Path(__file__).resolve().parents[1]
RUN = "20260909_2315_paths"
TABLE = Path("doc/writing/plots/path1/saturation/data/device_op_saturation.csv")
READS = ROOT / "artifact/raw/device_reads.csv"
PATHS = {"P1": "InterD", "P3": "InterC/D"}
OPS = {"rd_nc": ("RdC", "RdCurr"), "rd_shared": ("RdS", "RdShared")}
WINDOWS = {"shard": 2 << 20, "split": 16 << 20}
PAYLOAD = 64


def read_rows(path):
    with path.open(newline="") as f:
        return list(csv.DictReader(f))


def reduce_reads(rows):
    rates = {}
    for row in rows:
        path, op, placement, rep = (row[k] for k in ("path", "op", "placement", "rep"))
        case = f"DOS.paths.{path}.{op}.p2.r0.{placement}.rep{rep}"
        if (path not in PATHS or op not in OPS or placement not in WINDOWS
                or rep not in ("1", "2", "3") or case != row["case_id"]
                or (row["ports"], row["rung_mops"], row["loops"], row["rounds"]) != ("2", "0", "1", "50")
                or int(row["window_bytes"]) != WINDOWS[placement]):
            raise ValueError(f"Unexpected device configuration for {case}")
        done = float(row["completed_ops"])
        active = float(row["active_s"])
        if ((row["valid"], row["rc"], row["gate"]) != ("1", "0", "")
                or not float(row["issued_ops"]) == done == WINDOWS[placement] * 50 // PAYLOAD
                or not isfinite(active) or active <= 0):
            raise ValueError(f"Invalid device measurement for {case}")
        rate = done / active / 1e6
        if not isfinite(rate) or rate != float(row["achieved_mops"]) or rate * (PAYLOAD / 1000) != float(row["gb_s"]):
            raise ValueError(f"Inconsistent device rate for {case}")
        group = rates.setdefault((path, op, placement), {})
        if rep in group:
            raise ValueError(f"Duplicate repetition {case}")
        group[rep] = rate

    points = {}
    for path in PATHS:
        for op in OPS:
            for placement in WINDOWS:
                key = (path, op, placement)
                group = rates.get(key, {})
                if len(group) != 3:
                    raise ValueError(f"Missing device repetition for {key}")
                values = [group[str(i)] for i in (1, 2, 3)]
                mid = median(values)
                points[key] = dict(mops_min=min(values), mops_max=max(values),
                                   mops_median=mid, gbs_median=mid * (PAYLOAD / 1000),
                                   rep_gbs=[v * (PAYLOAD / 1000) for v in values])
    return points


def update_table(rows, points, *, verify):
    seen = set()
    for row in rows:
        if row["op"] not in OPS:
            continue
        path, op, placement = row["path"], row["op"], row["placement"]
        key = (path, op, placement)
        if (key not in points or key in seen or row["figure"] != path[1:]
                or row["series"] != PATHS[path] or (row["label"], row["opcode"]) != OPS[op]
                or row["run_dir"] != f"log/device_op_saturation/{RUN}"
                or int(row["window_bytes"]) != WINDOWS[placement]
                or (row["ports"], row["rung_mops"], row["reps"], row["valid_reps"]) != ("2", "0", "3", "3")):
            raise ValueError(f"Unexpected device table row for {key}")
        seen.add(key)
        for field in ("mops_min", "mops_max", "mops_median", "gbs_median"):
            value = points[key][field]
            if verify and float(row[field]) != value:
                raise ValueError(f"Frozen device {field} mismatch for {key}")
            row[field] = str(value)
    if seen != points.keys():
        raise ValueError("Incomplete device table")


def analyze(work=None):
    points = reduce_reads(read_rows(READS))
    update_table(read_rows(ROOT / TABLE), points, verify=True)
    if work is not None:
        work = Path(work).resolve()
        target = work / TABLE
        if target.is_file():
            if not target.resolve().is_relative_to(work) or target.samefile(ROOT / TABLE):
                raise ValueError("Device renderer requires an isolated table copy")
            rows = read_rows(target)
            update_table(rows, points, verify=False)
            with target.open("w", newline="") as f:
                writer = csv.DictWriter(f, fieldnames=list(rows[0]))
                writer.writeheader()
                writer.writerows(rows)

    return {"run": RUN, "payload_bytes": PAYLOAD, "rep_order": [1, 2, 3],
            "measurements": len(points) * 3, "groups": len(points),
            "reads": {f"{path}/{placement}/{OPS[op][1]}": point
                      for (path, op, placement), point in points.items()}}


if __name__ == "__main__":
    print(json.dumps(analyze(), indent=2, allow_nan=False))
