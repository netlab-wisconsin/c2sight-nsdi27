"""Maintainer projection from the saved knee and four r10 host pressure runs."""
import csv
import hashlib
import json
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "python/lib"))
import run_samples
import sample_pool

KNEE = "log/sf_cliff_two_sided/20260911_173621_paced/A2_paced_r192"
R10 = "log/ldir_sf_busy/r10_20260826_2004"
K_FIELDS = """run_id arm mode rep host_ws_bytes rc overlap_frac bstat_ok device_hint
device_window_bytes host_range_policy host_rate_gib_s_target host_prefetch
rate_ok host_saturated host_rate_ratio host_gib_s latency_ns_avg bw_gib_s h2d_per_op""".split()
P_FIELDS = """run_id row press_sf victim_owner press_release press_site ring_lines
cha_rel press_target_gib_s rep pmon_pass cell_seq gate_flags press_achieved_gib_s
probe_samples bins_ps""".split()


def write(path, fields, rows):
    with path.open("x", newline="") as f:
        writer = csv.DictWriter(f, fields, extrasaction="ignore", lineterminator="\n")
        writer.writeheader()
        writer.writerows(rows)


def project(target):
    target.mkdir(parents=True, exist_ok=True)
    sources = {}
    def load(name, revision, files):
        base = ROOT / name
        manifest = json.loads((base / "manifest.json").read_text())
        if manifest["git_sha"] != revision:
            raise ValueError(name)
        sources[name] = {"git_sha": revision, "sha256": {
            p: hashlib.sha256((base / p).read_bytes()).hexdigest()
            for p in ["manifest.json", "result.csv", *files]}}
        with (base / "result.csv").open() as f:
            return list(csv.DictReader(f))

    knee = load(KNEE, "5787f751", [])
    pressure = []
    for probe in ("interD", "interCD"):
        for op in ("fwd", "alloc"):
            name = f"{R10}/{probe}_{op}/sfb_{probe}_c__{op}_host"
            rows = load(name, "d6636337", ["raw_data/samples.txt"])
            run = run_samples.Run(str(ROOT / name))
            capture, _, (dropped, _) = run.kept_samples()
            if capture != "on" or dropped or run.manifest["campaign_kind"] != "normal":
                raise ValueError(name)
            bins = {}
            for h in run.hists(src="dist_q_u64"):
                label = sample_pool.label_fields(h.label)
                if label.get("pass") != "co_run":
                    continue
                key = label["cell"], label["rep"]
                if key in bins or label["domain"] != "ps" or h.type != "u64":
                    raise ValueError(key)
                bins[key] = " ".join(f"{h.min + i*h.unit}:{n}" for i, n in h.bins)
            for row in rows:
                row["bins_ps"] = bins.pop((row["cell_seq"], row["rep"]))
            if bins:
                raise ValueError(name)
            pressure.extend(rows)
    write(target / "sf_knee.csv", K_FIELDS, knee)
    write(target / "sf_pressure.csv", P_FIELDS, pressure)
    with (target / "sf_sources.json").open("x") as f:
        print(json.dumps(dict(projected_by="artifact/project_sf.py", sources=sources), indent=2), file=f)


if __name__ == "__main__":
    project(Path(sys.argv[1]))
