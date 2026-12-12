"""Run the C²Sight artifact from saved measurements, without a test machine."""
import argparse
import json
import os
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile

sys.dont_write_bytecode = True
from workflows import ROOT, REGISTRY, REDUCERS, selected, prepare, sha256, summary, version


def check_inputs():
    registered = {name for job in REGISTRY["jobs"].values() for name in job["inputs"]}
    if registered != set(REGISTRY["sha256"]):
        raise ValueError("Incomplete input registry")
    for name, expected in REGISTRY["sha256"].items():
        if sha256(ROOT / name) != expected:
            raise ValueError(f"Input hash mismatch for {name}")
    print(f"Checked {len(registered)} renderer inputs.")
    from check_claims import check
    print(f"Checked {len(check())} numeric anchors.")
    if (ROOT / "SHA256SUMS").exists():
        subprocess.run(["sha256sum", "--check", "--quiet", "SHA256SUMS"], cwd=ROOT, check=True)
        print("Checked SHA256SUMS.")


def check_pdf(path, panel):
    from pypdf import PdfReader

    reader = PdfReader(path)
    if len(reader.pages) != 1:
        raise ValueError(f"Expected one page in {path}")
    text = "".join(reader.pages[0].extract_text().split())
    for label in panel["expected_text"]:
        if "".join(label.split()) not in text:
            raise ValueError(f"Missing {label!r} in {path}")


def selection(command, number):
    figures = REGISTRY["figures"]
    if command == "all":
        return list(figures)
    if command == "smoke":
        return ["11"]
    if command != "figure" or number not in figures:
        raise ValueError("Invalid figure selection")
    return [number]


def panels(command, number):
    for n in selection(command, number):
        for label, panel in REGISTRY["figures"][n]["panels"].items():
            yield f"{n}({label})" if label != "whole" else n, n, panel


def panel_entry(output, n, panel, key):
    if panel["level"] == "reference":
        return {"status": "reference", "source": f"paper, Figure {key} (external)"}
    dest = Path(f"figure-{n}") / Path(panel["pdf"]).name
    check_pdf(output / dest, panel)
    return {"status": "pass", "level": panel["level"],
            "file": str(dest), "sha256": sha256(output / dest)}


def verify(output, expect=None):
    report = output / "coverage.json"
    run = json.loads(report.read_text())
    command, number = run["command"], run["figure"]
    if command not in ("all", "smoke", "figure") or (command != "figure" and number is not None):
        raise ValueError("Invalid run type")
    if expect and (number or command) != expect:
        raise ValueError(f"Expected {expect}, got {number or command}")
    if run["version"] != version():
        raise ValueError("Stale report for a different version of the artifact")
    expected = {key: panel_entry(output, n, panel, key)
                for key, n, panel in panels(command, number)}
    if not expected or run["panels"] != expected:
        raise ValueError("Missing, failed or changed panels")
    checks = {name: prepare(name, output, verify=True) for name in selected(command, number)}
    if checks != run["analyses"] or (output / "REPORT.md").read_text() != summary(run):
        raise ValueError("Missing, failed or changed analysis or summary")
    print(f"Verified {number or command} results listed in {report}.")


def render(work, output, name, targets, analyses):
    job = REGISTRY["jobs"][name]
    script = work / job["script"]
    derived = {}
    for reducer, owners in REDUCERS.items():
        if name in owners:
            if analyses[reducer]["status"] != "pass":
                raise ValueError(f"Required analysis failed: {reducer}")
            derived.update(analyses[reducer]["tables"])
    for source in job["inputs"]:
        dest = work / source
        dest.parent.mkdir(parents=True, exist_ok=True)
        if source in derived:
            shutil.copyfile(output / "derived" / source, dest)
            if sha256(dest) != derived[source]:
                raise ValueError(f"Changed reduction for {source}")
        else:
            shutil.copyfile(ROOT / source, dest)
    for _, _, panel in targets:
        (work / panel["pdf"]).parent.mkdir(parents=True, exist_ok=True)
    log = output / "logs" / f"{name}.log"
    log.parent.mkdir(exist_ok=True)
    env = dict(os.environ, MPLBACKEND="Agg", MPLCONFIGDIR=str(work.parent / "matplotlib"),
               OPENBLAS_NUM_THREADS="1")
    env.pop("PYTHONPATH", None)
    with log.open("w") as stream:
        result = subprocess.run([sys.executable, "-B", ROOT / "artifact/render.py", script, *job["args"]],
                                cwd=script.parent, env=env, stdout=stream, stderr=subprocess.STDOUT)
    if result.returncode:
        raise RuntimeError(f"{name} exited {result.returncode}, see {log}")


def execute(command, number, output):
    output.mkdir(parents=True, exist_ok=True)
    results = {}
    (output / "coverage.json").unlink(missing_ok=True)
    analyses = {}
    run = {"command": command, "figure": number, "version": version(),
           "panels": results, "analyses": analyses}
    jobs = {}
    for key, n, panel in panels(command, number):
        if panel["level"] == "reference":
            results[key] = {"status": "reference", "source": f"paper, Figure {key} (external)"}
        else:
            jobs.setdefault(panel["job"], []).append((key, n, panel))
    for name in selected(command, number):
        try:
            analyses[name] = prepare(name, output)
            print(f"Analysis {name} passed.")
        except Exception as exc:
            analyses[name] = {"status": "fail", "error": str(exc)}
            print(f"{name} failed. {exc}", file=sys.stderr)
    with tempfile.TemporaryDirectory() as tmp:
        for name, targets in jobs.items():
            print(f"Rendering {name}", flush=True)
            work = Path(tmp) / name
            try:
                render(work, output, name, targets, analyses)
                for key, n, panel in targets:
                    source = work / panel["pdf"]
                    dest = Path(f"figure-{n}") / source.name
                    (output / dest).parent.mkdir(exist_ok=True)
                    shutil.copyfile(source, output / dest)
                    results[key] = panel_entry(output, n, panel, key)
            except Exception as exc:
                print(f"{name} failed. {exc}", file=sys.stderr)
                for key, _, _ in targets:
                    results.setdefault(key, {"status": "fail", "error": str(exc)})
    report = output / "coverage.json"
    (output / "REPORT.md").write_text(summary(run))
    report.write_text(json.dumps(run, indent=2) + "\n")
    for status in ("pass", "reference", "fail"):
        print(status, sum(r["status"] == status for r in results.values()), "panels")
    print(report)
    return int(any(r.get("status") == "fail" for r in [*results.values(), *analyses.values()]))


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("command", choices=("smoke", "figure", "all", "verify", "inputs"))
    parser.add_argument("number", nargs="?", choices=REGISTRY["figures"])
    parser.add_argument("--output", type=Path, default=ROOT / "output")
    parser.add_argument("--expect", choices=["smoke", "all", *REGISTRY["figures"]],
                        help="require this command or figure number during verification")
    args = parser.parse_args()
    if args.expect and args.command != "verify":
        parser.error("Only verify accepts --expect")
    if (args.command == "figure") != (args.number is not None):
        parser.error("Only 'figure' takes a required figure number")
    check_inputs()
    if args.command == "inputs":
        return 0
    if args.command == "verify":
        verify(args.output, args.expect)
        return 0
    return execute(args.command, args.number, args.output)


if __name__ == "__main__":
    try:
        sys.exit(main())
    except Exception as error:
        sys.exit(f"Artifact check failed. {error}")
