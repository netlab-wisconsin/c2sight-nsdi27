#!/usr/bin/env python3
"""Audit and summarize explicit tap rerun directories; never select failed runs."""
import argparse
from collections import Counter, defaultdict
import csv
import json
from pathlib import Path
from statistics import median


def main():
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("runs", nargs="+", type=Path)
    ap.add_argument("--out-dir", required=True, type=Path)
    a = ap.parse_args()
    root = Path(__file__).resolve().parents[3]
    if not a.out_dir.resolve().is_relative_to((root / "log").resolve()):
        ap.error("output must be under log/")
    rows, baselines, audit = [], [], []
    for run in a.runs:
        meta = json.loads((run / "manifest.json").read_text())
        assert meta.get("complete"), f"incomplete campaign: {run}"
        assert not meta["prefetch_restore_mismatch"] and meta["device_ready_after"]
        phase = meta["options"]["phase"]
        if phase == "baseline":
            for r in csv.DictReader((run / "baseline.csv").open()):
                notes = dict(p.split("=", 1) for p in r["notes"].split(";") if "=" in p)
                state = "I" if "COLD" in r["case"] else "M" if "RS_M" in r["case"] else "E"
                baselines.append(dict(state=state, readers=int(notes["threads"]),
                                      bw=float(r["complete_mops"]) * .064))
            continue
        for r in csv.DictReader((run / "summary.csv").open()):
            cell = run / r["label"]
            m = json.loads((cell / "manifest.json").read_text())
            assert m["valid"] and m["completed_bytes"] == (0 if phase == "idle" else m["rounds"] * m["window-bytes"])
            tap = int(r["tap"])
            passes = list(csv.DictReader((cell / "result.csv").open()))
            if tap:
                assert len(passes) == m["rounds"]
                assert m["cal_even_ar"] == 32 and m["cal_odd_ar"] == 0
                for p in passes:
                    assert p["valid"] == "1" and p["cap_lost"] == "0"
                    ev = list(csv.DictReader((cell / "raw" / ("pass_%03d.csv" % int(p["round"]))).open()))
                    counts = Counter(int(e["phase"]) for e in ev)
                    assert len(ev) == int(p["events"])
                    for index, key in enumerate(["ar", "r", "aw", "b"]):
                        assert counts[index] == int(p[key])
            row = dict(run=run.name, phase=phase, label=r["label"], state=r["state"],
                       readers=int(r["readers"]), offset=int(r["offset"]), tap=tap,
                       rep=int(r["rep"]), bw=float(r["active_bw_gb_s"]), rounds=m["rounds"])
            for key in ["ar", "aw", "r", "b"]:
                row[key] = sum(int(p[key]) for p in passes) if tap else None
            rows.append(row)
        audit.append(dict(run=run.name, cells=len(meta["cells"]), fpga_tag=meta["fpga_tag"],
                          prefetch_restored=True, device_ready=True))
    a.out_dir.mkdir(parents=True, exist_ok=True)
    (a.out_dir / "provenance.json").write_text(json.dumps(dict(runs=[str(p) for p in a.runs], audit=audit), indent=2))
    with (a.out_dir / "cells.csv").open("w") as f:
        w = csv.DictWriter(f, fieldnames=list(rows[0]))
        w.writeheader(); w.writerows(rows)
    groups = defaultdict(list)
    for r in rows:
        if r["phase"] == "main":
            groups[r["state"], r["readers"]].append(r)
    agg = []
    for (state, readers), g in sorted(groups.items()):
        bw = [r["bw"] for r in g]
        agg.append(dict(state=state, readers=readers, reps=len(g), median=median(bw),
                        minimum=min(bw), maximum=max(bw), spread_pct=(max(bw)-min(bw))/median(bw)*100,
                        rounds=sum(r["rounds"] for r in g), ar=sum(r["ar"] for r in g), aw=sum(r["aw"] for r in g)))
    with (a.out_dir / "aggregate.csv").open("w") as f:
        w = csv.DictWriter(f, fieldnames=list(agg[0])); w.writeheader(); w.writerows(agg)
    lines = ["# Tap rerun audit", "", "Rates are GB/s, medians of complete repetitions. Counts are captured events, not lossless totals.", "",
             "| readers | M | I | E |", "|---:|---:|---:|---:|"]
    for n in sorted({n for _, n in groups}):
        values = [median(r["bw"] for r in groups[s, n]) for s in ["M", "I", "E"]]
        lines.append(f"| {n} | " + " | ".join(f"{v:.3f}" for v in values) + " |")
    lines += ["", "## Captured request fingerprint", "", "| state | passes | AR | AW |", "|---|---:|---:|---:|"]
    for state in ["M", "I", "E"]:
        g = [r for r in rows if r["tap"] and r["state"] == state and r["phase"] != "idle"]
        lines.append(f"| {state} | {sum(r['rounds'] for r in g)} | {sum(r['ar'] for r in g)} | {sum(r['aw'] for r in g)} |")
    lines += ["", "## Original bw_run baseline", "", "| state | readers | original | tap main | ratio |", "|---|---:|---:|---:|---:|"]
    for state, n in sorted({(r["state"], r["readers"]) for r in baselines}):
        base = median(r["bw"] for r in baselines if (r["state"], r["readers"]) == (state, n))
        new = median(r["bw"] for r in groups[state, n])
        lines.append(f"| {state} | {n} | {base:.3f} | {new:.3f} | {new/base:.4f} |")
    twins = defaultdict(lambda: defaultdict(list))
    for r in rows:
        if r["phase"] == "twins": twins[r["state"], r["readers"]][r["tap"]].append(r["bw"])
    lines += ["", "## Tap on/off twins", "", "| state | readers | on | off | on/off |", "|---|---:|---:|---:|---:|"]
    for (s, n), g in sorted(twins.items()):
        on, off = median(g[1]), median(g[0])
        lines.append(f"| {s} | {n} | {on:.3f} | {off:.3f} | {on/off:.4f} |")
    lines += ["", "## Sampling locations", "", "| offset | state | passes | AR | AW |", "|---:|---|---:|---:|---:|"]
    for off, s in sorted({(r["offset"], r["state"]) for r in rows if r["tap"] and r["phase"] != "idle"}):
        g = [r for r in rows if r["tap"] and (r["offset"], r["state"]) == (off, s) and r["phase"] != "idle"]
        lines.append(f"| {off} | {s} | {sum(r['rounds'] for r in g)} | {sum(r['ar'] for r in g)} | {sum(r['aw'] for r in g)} |")
    lines += ["", "## Setup-only idle controls", ""]
    for r in rows:
        if r["phase"] == "idle":
            lines.append(f"{r['state']}: {r['rounds']} idle windows, AR={r['ar']}, AW={r['aw']}.")
    wide = [r for r in agg if r["spread_pct"] > 10]
    lines += ["", f"Main cells with >10% repetition spread: {wide}", "", f"Audited {len(rows)} cells; raw trace counts agree with every per-pass CSV row.",
              "All selected campaigns restored as-found prefetch MSRs and ended with DEVICE_READY=1.",
              "The aximm1 blind spot and BEAT_DONE loss preclude a complete AR/AW census or a no-media-read claim for M."]
    (a.out_dir / "report.md").write_text("\n".join(lines) + "\n")
    print("\n".join(lines))


if __name__ == "__main__":
    main()
