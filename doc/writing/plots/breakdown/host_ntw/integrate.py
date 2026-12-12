"""Freeze four-path full/partial NTW samples for the research cut only.

NTWF = full64, NTW = low32. No segment budget/TOR is inferred from totals.
"""
import copy
import csv
import hashlib
import json
from pathlib import Path
from statistics import median

HERE = Path(__file__).resolve().parent
REPO = HERE.parents[4]
CAMPAIGN = "log/path1234_host_ntw/20260912_full_partial_v4"
FREEZE = HERE / "data/latency.json"
HOST_DISPLAY_DROP_NS = 25.0
PATHS = {1: "P1_M", 2: "P2_I", 3: "P3_M", 4: "P4_I"}


def sha(path):
    return hashlib.sha256(path.read_bytes()).hexdigest()


def freeze():
    root = REPO / CAMPAIGN
    campaign = json.loads((root / "manifest.json").read_text())
    audit = json.loads((root / "analysis/audit.json").read_text())
    assert campaign["status"] == "complete" and not audit["missing_cells"]
    result = dict(
        campaign=CAMPAIGN, campaign_manifest_sha256=sha(root / "manifest.json"),
        analysis=CAMPAIGN + "/analysis", design_spec=campaign["spec"],
        frozen_design_spec=CAMPAIGN + "/source_snapshot/" + campaign["spec"],
        source_verification=CAMPAIGN + "/source_verification/manifest.json",
        source_verification_sha256=sha(root / "source_verification/manifest.json"),
        analysis_audit_sha256=sha(root / "analysis/audit.json"),
        aggregation="median of all per-call corrected sample medians; retain extra reps",
        timer="one (NTW) or two (NTWF) 32 B NT stores + MFENCE; subtract same-call empty frame",
        display_drop_ns=HOST_DISPLAY_DROP_NS, tor_residency_ns=None,
        status="observations; five latency groups unstable; P3 N16 source gate unresolved",
        paths={})
    total = 0
    for path in PATHS.values():
        result["paths"][path] = {}
        for arm, width in (("NTWF", 64), ("NTW", 32)):
            records = sorted((r for r in campaign["records"] if r["phase"] == "lat"
                              and r["path"] == path and r["arm"] == arm),
                             key=lambda r: r["rep"])
            assert len(records) in (3, 5)
            assert len({r["rep"] for r in records}) == len(records)
            reps = []
            for record in records:
                # Manifest paths use the resolved /data log target; freeze portable repo paths.
                directory = Path(record["source"]).resolve()
                source = Path(CAMPAIGN) / directory.relative_to(root.resolve()) / "result.csv"
                f = REPO / source
                manifest = json.loads(f.with_name("manifest.json").read_text())
                assert not manifest["dry_run"] and manifest["preflight_ok"]
                assert manifest["path"] == path and manifest["payload_bytes"] == width
                rows = list(csv.DictReader(f.open()))
                assert len(rows) == 10240 and len({r["sample_id"] for r in rows}) == len(rows)
                assert {int(r["tsc_aux"]) & 4095 for r in rows} == {48}
                assert all(abs(float(r["raw_ns"]) - float(r["frame_p50_ns"])
                               - float(r["corrected_ns"])) < .001 for r in rows)
                frames = {float(r["frame_p50_ns"]) for r in rows}
                assert len(frames) == 1
                measured = median(float(r["corrected_ns"]) for r in rows)
                assert measured == record["corrected_p50_ns"]
                reps.append(dict(rep=record["rep"], samples=len(rows), source=str(source),
                                 sha256=sha(f), manifest_sha256=sha(f.with_name("manifest.json")),
                                 raw_p50_ns=median(float(r["raw_ns"]) for r in rows),
                                 frame_p50_ns=frames.pop(), corrected_p50_ns=measured))
                total += len(rows)
            values = [r["corrected_p50_ns"] for r in reps]
            measured = median(values)
            result["paths"][path][arm] = dict(
                reps=reps, payload_bytes=width, measured_ns=measured,
                display_ns=measured-HOST_DISPLAY_DROP_NS,
                rep_range_ns=[min(values), max(values)],
                unstable=(max(values)-min(values))/measured > .1)
    assert total == 348160
    result["samples"] = total
    FREEZE.write_text(json.dumps(result, indent=2) + "\n")
    return result


def observations():
    return json.loads(FREEZE.read_text())


def path1_hypothesis():
    model = json.loads((HERE / "data/path1_hypothesis.json").read_text())
    assert sum(s["ns"] for s in model["steps"]) == model["model_ns"]
    return model


def update_bars(bars, *, regime_dict):
    """Replace historical NT rows; add both widths immediately after host W."""
    data = observations()
    templates = {b["path"]: copy.deepcopy(b) for b in bars if b["opcode"] == "NTW"}
    out = []
    for existing in bars:
        if existing["opcode"] in ("NTW", "NTWF"):
            continue
        out.append(existing)
        path = existing["path"]
        if existing["opcode"] != "W" or path not in PATHS:
            continue
        for arm in ("NTW", "NTWF"):
            row = data["paths"][PATHS[path]][arm]
            # Only full64 may inherit the existing full-line candidate.
            modeled = arm == "NTWF" and (path == 1 or path in templates)
            b = copy.deepcopy(templates[path]) if modeled and path in templates else dict(
                name=existing["name"], kind="W", path=path, segs=[], par=[],
                strips=False, home_lkup=False, presplit=True)
            b.update(opcode=arm, bar=existing["name"] + " " + arm,
                     corner={1: "S1.S1_M.S1", 2: "S1.S1", 3: "S1.S0_M.S1", 4: "S0.S1"}[path] + "_" + arm,
                     frame=data["timer"], host_ntw=True, no_model=not modeled,
                     source_run=data["campaign"], source_record=row, tor_label="",
                     dropped_ns=data["display_drop_ns"])
            if modeled and path == 1:
                hypothesis = path1_hypothesis()
                b.update(segs=[(s["bucket"], s["ns"]) for s in hypothesis["steps"]],
                         hypothesis_record=hypothesis)
            b["model"] = sum(ns for _, ns in b["segs"]) if modeled else 0.
            meas, residual = row["display_ns"], b["model"] - row["display_ns"]
            b.update(meas={"GDir": meas} if regime_dict else meas,
                     resid={"GDir": residual} if regime_dict else residual,
                     meas_full={"GDir": row["measured_ns"]} if regime_dict else row["measured_ns"])
            # No historical TOR label or nested entry belongs to these new calls.
            for key in ("nt_res_ns", "nested_res_ns", "nested_rrq_ns", "nested_wbq_ns"):
                b[key] = None
            for key in ("nt_res_at", "nested_res_at", "nested_ins", "nested_run"):
                b[key] = ""
            out.append(b)
    return out


if __name__ == "__main__":
    data = freeze()
    for path, arms in data["paths"].items():
        for arm, row in arms.items():
            print(f"{path} {arm}: corrected {row['measured_ns']:g}; shown {row['display_ns']:g} ns")
