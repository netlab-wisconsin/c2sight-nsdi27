#!/usr/bin/env python3
"""Report the 32c1t campaign, keeping modes and counter windows separate."""
import argparse
import csv
import hashlib
import json
import math
import statistics
from collections import Counter
from pathlib import Path

from plot_host_ws_knee import (build_summary, fnum, schema3_checks,
                               schema3_knee_bw, write_summary)


def mean(rows, key):
    vals = [v for r in rows if math.isfinite(v := fnum(r.get(key)))]
    return statistics.mean(vals) if vals else float("nan")


def report(root):
    root = Path(root).resolve()
    campaign = json.loads((root / "campaign.json").read_text())
    manifest = json.loads((root / "main/manifest.json").read_text())
    with (root / "main/result.csv").open() as f:
        allrows = list(csv.DictReader(f))
    out = root / "analysis"
    out.mkdir(exist_ok=True)
    result = {"campaign_rc": campaign["rc"], "restore_ok": campaign.get("restore_ok"),
              "passes": {}, "report_sha256": hashlib.sha256(Path(__file__).read_bytes()).hexdigest()}
    lines = ["# 32 cores × 1 thread, unpaced host working-set sweep", "",
             f"Source: `{root}/main/result.csv`.", "",
             "Host load BW counts executed load bytes, including cache hits. "
             "It is not DRAM BW. H2D/op is a measured-window proxy; lat/bw cells are separate.", "",
             f"Capture rc={campaign['rc']}; hardware state restored={campaign.get('restore_ok')}.", ""]
    for name, suffix in (("main", ""), ("cha_witness", "_cha")):
        if suffix:
            rows = [dict(r, arm=r["arm"].removesuffix(suffix)) for r in allrows if r["arm"].endswith(suffix)]
        else:
            rows = [r for r in allrows if not r["arm"].endswith("_cha")]
        if not rows: continue
        m = dict(manifest, reps=3 if suffix else manifest["reps"])
        summary = build_summary(rows, name)
        checks = schema3_checks(rows, summary, m)
        knee, note = schema3_knee_bw(rows, summary)
        flags = Counter(flag for r in rows for flag in r.get("gate_flags", "").split(";") if flag)
        co = [r for r in rows if r["arm"] == "co"]
        bw = [r for r in co if r["mode"] == "bw"]
        solo = [r for r in rows if r["arm"].startswith("solo")]
        cpus = {r["host_cpu_list"] for r in rows}
        mappings = []
        for cpu in sorted({int(c) for s in cpus for c in s.split(",")}):
            t = Path(f"/sys/devices/system/cpu/cpu{cpu}/topology")
            mappings.append({"cpu": cpu, "socket": int((t / "physical_package_id").read_text()),
                             "core": int((t / "core_id").read_text())})
        topology_ok = len(cpus) == 1 and len(mappings) == 32 and len({(r["socket"], r["core"]) for r in mappings}) == 32
        checks.append((topology_ok, "11. CPU list stable; 32 distinct physical cores (sysfs checked after capture)"))
        quantization = max((float(r["host_progress_quantum_bytes"]) * int(r["host_threads"]) /
                            float(r["host_measure_load_bytes"]) for r in co), default=0)
        # One publication quantum at each endpoint bounds the difference
        # error by one quantum per worker (unknown phases, same count unit).
        result["passes"][name] = {
            "n_rows": len(rows), "n_co": len(co), "n_solo": len(solo),
            "n_ws": len(summary), "knee_bytes": knee, "knee_note": note,
            "checks": [{"ok": bool(ok), "text": msg} for ok, msg in checks],
            "gate_flags": dict(flags), "cpu_topology": mappings,
            "host_endpoint_quantization_bound_frac": quantization,
            "solo_bw_gib_s": mean([r for r in solo if r["mode"] == "bw"], "bw_gib_s"),
            "solo_latency_ns": mean([r for r in solo if r["mode"] == "lat"], "latency_ns_avg"),
            "bw_points": summary,
        }
        write_summary(summary, out / f"{name}_summary.csv")
        lines += [f"## {name}", "", f"{len(co)} co cells; {len(solo)} solo cells; {len(summary)} W points.",
                  f"Bandwidth knee: {note}. Gate flags: {dict(flags)}.",
                  f"Host progress endpoint quantization bound: ≤{quantization:.3%}.", "",
                  "| W MiB/core | host GiB/s (bw cell) | H2D Mreq/s (bw) | H2D/op % (bw) | device HW GiB/s | wall GiB/s | drop vs solo % | AXI ns (bw) | mean inflight | AR stall % | serialized ns |",
                  "|---|---|---|---|---|---|---|---|---|---|---|"]
        for s in summary:
            lines.append(f"| {s['host_ws_bytes']/2**20:g} | {s['host_load_gib_s_mean']:.2f} | "
                         f"{s['h2d_req_s_mean']/1e6:.4f} | {100*s['h2d_req_per_op_mean']:.4f} | "
                         f"{s['bw_gib_s_mean']:.4f} | {s['device_bw_wall_gib_s_mean']:.4f} | "
                         f"{100*(1-s['bw_vs_solo_mean']):.3f} | {s['device_bw_axi_mean_ns_mean']:.2f} | "
                         f"{s['bstat_rd_inflight_mean']:.2f} | {100*s['bstat_ar_stall_frac_mean']:.5f} | "
                         f"{s['latency_ns_mean']:.2f} |")
        if suffix:
            lines += ["", "CHA rates use their own shutter duration. Net = co rate − matched-mode solo rate.", "",
                      "| W MiB/core | mode | SF_EVICTION raw M/s | SF_EVICTION net M/s | LLC_VICTIMS net M/s |", "|---|---|---|---|---|"]
            cha_rows = []
            for w in sorted({r["host_ws_bytes"] for r in co}, key=int):
                for mode in ("lat", "bw"):
                    work = [r for r in co if r["host_ws_bytes"] == w and r["mode"] == mode]
                    idle = [r for r in solo if r["mode"] == mode]
                    def rate(rs, key):
                        vals = [float(r[key]) / float(r["cha_measure_seconds"]) for r in rs
                                if fnum(r.get("cha_measure_seconds")) > 0 and math.isfinite(fnum(r.get(key)))]
                        return statistics.mean(vals) if vals else float("nan")
                    sf, sf_idle = rate(work, "cha_sf_evict"), rate(idle, "cha_sf_evict")
                    llc = rate(work, "cha_llc_victims") - rate(idle, "cha_llc_victims")
                    cha_rows.append(dict(ws_bytes=int(w), mode=mode, sf_evict_s=sf,
                                         sf_evict_net_s=sf-sf_idle, llc_victims_net_s=llc))
                    lines.append(f"| {int(w)/2**20:g} | {mode} | {sf/1e6:.3f} | {(sf-sf_idle)/1e6:.3f} | {llc/1e6:.3f} |")
            result["passes"][name]["cha_rates"] = cha_rows
        lines += [""] + [f"- {'PASS' if ok else 'FAIL'}: {msg}" for ok, msg in checks] + [""]
    lines += ["## Limits", "",
              "The host walk/counting semantics differ from the earlier 64-thread runs. "
              "Historical reported host GiB/s is not a matched-load control.", "",
              "A flat bandwidth curve near the single-port issue ceiling does not establish that "
              "the HMC's native peak bandwidth is unchanged. BSTAT describes the AXI boundary, "
              "not every internal DCOH queue.", "",
              "The complete make-check log has unrelated profile-data / mapping-artifact / DRAM dry-run failures; "
              "see log/sf_cliff_two_sided/20260912_172810_32c1t_validation/. "
              "Do not interpret make -i's final banner as a clean pass."]
    (out / "report.md").write_text("\n".join(lines) + "\n")
    (out / "report.json").write_text(json.dumps(result, indent=2, allow_nan=True) + "\n")
    print(out / "report.md")
    return result


if __name__ == "__main__":
    ap = argparse.ArgumentParser()
    ap.add_argument("campaign")
    report(ap.parse_args().campaign)
