"""Prepare measured inputs independently of rendering, then validate the run."""
import hashlib
import importlib
import json
import os
from pathlib import Path
import shutil
import tempfile

ROOT = Path(__file__).resolve().parents[1]
REGISTRY = json.loads((ROOT / "artifact/figures.json").read_text())
# Each reduction owns its tables. Only the listed jobs receive those copies.
REDUCERS = {
    "ws": ("ws",),
    "differential": ("pressure",),
    "device": ("saturation1", "saturation3"),
    "rsf": ("rsf", "tail"),
    "sf": ("knee", "sf1", "sf3"),
    "tor": ("latency1", "latency2", "latency3", "latency4", "saturation2", "saturation4"),
}
TABLES = {
    "ws": ["doc/writing/plots/overview/ws_hierarchy/data/host_bw.csv"],
    "differential": [p for p in REGISTRY["jobs"]["pressure"]["inputs"] if p.endswith(".csv")],
    "sf": ["doc/writing/plots/mod_sf/knee/data/host_ws_knee_paced.csv",
           "doc/writing/plots/mod_sf/bwlat/data/summary_sfb.csv"],
    "tor": ["doc/writing/plots/breakdown/path13/data/tor_residency.csv",
            "doc/writing/plots/breakdown/path24/data/tor_residency.csv",
            "doc/writing/plots/path2/saturation/data/host_selfload.csv"],
    "device": ["doc/writing/plots/path1/saturation/data/device_op_saturation.csv"],
    "rsf": [p for job in REDUCERS["rsf"] for p in REGISTRY["jobs"][job]["inputs"]
            if p.endswith(".csv")],
}


def sha256(path):
    with path.open("rb") as stream:
        return hashlib.file_digest(stream, "sha256").hexdigest()


def version():
    # Release checksums cover the full tree. Bind local reports to the actual
    # runner, registry, measurements and numeric anchors as well.
    files = [ROOT / "SHA256SUMS"] if (ROOT / "SHA256SUMS").is_file() else []
    for glob in ("*.py", "figures.json", "claims.csv", "raw/*", "fonts/*"):
        files.extend((ROOT / "artifact").glob(glob))
    digest = hashlib.sha256()
    for path in sorted(files):
        digest.update(f"{path.relative_to(ROOT)} {sha256(path)}\n".encode())
    return digest.hexdigest()


def selected(command, number):
    if command == "all":
        return ["query", *REDUCERS, "replacement"]
    if command == "smoke":
        return ["query", "differential", "rsf"]
    jobs = {p.get("job") for p in REGISTRY["figures"][number]["panels"].values()}
    if number == "12":
        return ["replacement"]
    return [name for name, owned in REDUCERS.items() if jobs.intersection(owned)]


def prepare(name, output, verify=False):
    """Recompute in a private tree. A skipped write must never pass as a reduction."""
    module = importlib.import_module(name)
    with tempfile.TemporaryDirectory() as tmp:
        work = Path(tmp)
        tables = TABLES.get(name, [])
        for path in tables:
            target = work / path
            target.parent.mkdir(parents=True, exist_ok=True)
            shutil.copyfile(ROOT / path, target)
            os.utime(target, (1, 1))
        data = module.analyze(work) if tables else module.analyze()
        result = json.dumps(data, indent=2, allow_nan=False) + "\n"
        report = output / f"{name}.json"
        if verify:
            if report.read_text() != result:
                raise ValueError(f"Changed analysis in {report}")
        else:
            report.write_text(result)
        hashes = {}
        for path in tables:
            source = work / path
            if source.stat().st_mtime == 1:
                raise ValueError(f"{name} did not write {path}")
            dest = output / "derived" / path
            if verify:
                if sha256(dest) != sha256(source):
                    raise ValueError(f"Changed table {dest}")
            else:
                dest.parent.mkdir(parents=True, exist_ok=True)
                shutil.copyfile(source, dest)
            hashes[path] = sha256(source)
        return {"status": "pass", "file": report.name, "sha256": sha256(report), "tables": hashes}


def summary(run):
    counts = {kind: sum(row["status"] == kind for row in run["panels"].values())
              for kind in ("pass", "reference", "fail")}
    lines = ["# C²Sight offline evaluation", "",
             f"Run `{run['command']}` · Figure selection `{run['figure'] or 'default'}`",
             "", f"Panels · {counts['pass']} passed · {counts['reference']} references · {counts['fail']} failed",
             "", "## Analyses", ""]
    for name, record in run["analyses"].items():
        detail = record.get("error") or f"[{name}.json]({name}.json) · {len(record['tables'])} derived tables"
        lines.append(f"- **{name}** {record['status']} · {detail}")
    lines.extend(["", "## Panels", "", "| Figure | Status | Evidence |", "|---|---|---|"])
    for panel, record in run["panels"].items():
        detail = record.get("error") or record.get("source")
        if not detail:
            detail = f"[{record['level']}]({record['file']})"
        lines.append(f"| {panel} | {record['status']} | {detail} |")
    lines.extend(["", "## Scope", ""])
    if "query" in run["analyses"]:
        lines.append("The saved query example tests PMON rejection. It does not establish a mechanism.")
    lines.extend([
                  "Measured reductions use saved records. See the README for fields retained from frozen tables.",
                  "Live state discrimination, CLST, PMON and FPGA collection require hardware and were not run.",
                  "References require the paper. See coverage.json for table paths and file digests.", ""])
    return "\n".join(lines)
