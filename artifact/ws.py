"""Figure 4(b) host replay. --project is for maintainers with original logs."""
import argparse
import csv
import hashlib
import io
import json
from pathlib import Path
import sys
import tempfile

ROOT = Path(__file__).resolve().parents[1]
DATA = Path("doc/writing/plots/overview/ws_hierarchy/data")
sys.path.insert(0, str(ROOT / DATA.parent))
import extract_ws_hierarchy_data as extractor

FIELDS = ("note", "mode", "per_thread", "threads", "share_window", "imc_cas_rd_per_op", "rep")
CAMPAIGNS = ("20260903_045219", "20260903_p256_512")


def project(source, target):
    metadata = json.loads((ROOT / DATA / "provenance.json").read_text())
    target.mkdir(parents=True, exist_ok=True)
    for campaign in CAMPAIGNS:
        file = source / campaign / "host_bw.csv"
        digest = metadata["sources_sha256"][f"log/ws_hierarchy/{campaign}/host_bw.csv"]
        if hashlib.sha256(file.read_bytes()).hexdigest() != digest:
            raise ValueError(f"Unrecognized working-set campaign {campaign}")
        with file.open(newline="") as src, (target / f"ws_{campaign}.csv").open("x", newline="") as out:
            writer = csv.writer(out, lineterminator="\n")
            writer.writerow(("topology", "equiv_gibs", "notes"))
            for row in csv.DictReader(src):
                notes = extractor.notes(row)
                if notes["err"] != "0" or notes["note"] != "wsh_bw":
                    raise ValueError("Bad host sweep")
                writer.writerow((row["topology"], row["equiv_gibs"],
                                 ";".join(f"{k}={notes[k]}" for k in FIELDS)))


def analyze(work=None):
    seen = set()
    with tempfile.TemporaryDirectory() as tmp:
        runs = []
        for campaign in CAMPAIGNS:
            path = ROOT / "artifact/raw" / f"ws_{campaign}.csv"
            with path.open(newline="") as src:
                for row in csv.DictReader(src):
                    notes = extractor.notes(row)
                    key = (row["topology"], notes["per_thread"], notes["mode"], notes["rep"])
                    if key in seen or notes["rep"] not in ("1", "2", "3"):
                        raise ValueError(f"Invalid repetition {key}")
                    seen.add(key)
            folder = Path(tmp) / campaign
            folder.mkdir()
            (folder / "host_bw.csv").write_bytes(path.read_bytes())
            runs.append(folder)
        rows = extractor.reduce_host_bw(runs)
    if len(seen) != 144 or len(rows) != 48 or any(r["gate"] != "ok" or r["n"] != 3 for r in rows):
        raise ValueError("Invalid host working-set coverage")
    output = io.StringIO()
    writer = csv.DictWriter(output, fieldnames=rows[0].keys())
    writer.writeheader()
    writer.writerows(rows)
    table = DATA / "host_bw.csv"
    if output.getvalue().splitlines() != (ROOT / table).read_text().splitlines():
        raise ValueError("Host working-set points differ from the frozen table")
    if work is not None:
        dest = work / table
        if dest.resolve() != work.resolve() / table or dest.samefile(ROOT / table):
            raise ValueError("Expected a private renderer tree")
        dest.write_bytes(output.getvalue().encode())
    return {"repetitions": len(seen), "host_points": len(rows), "device": "frozen",
            "host_GB_s": {r["label"] + "/" + r["mode"] + "/" + str(r["ws_bytes"]):
                          r["gbs_median"] for r in rows}}


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--project", type=Path, nargs=2, metavar=("LOG_ROOT", "DEST"))
    args = parser.parse_args()
    if args.project:
        project(*args.project)
    else:
        print(json.dumps(analyze(), indent=2))
