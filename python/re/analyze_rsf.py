#!/usr/bin/env python3
"""Analyze the Remote-SF re-test runs (PLAN.md section 7).

Input: a run root ($RUN) containing rsf_capacity*/, rsf_lazy*/,
rsf_location*/ and rsf_optime*/ subdirs (the migration's modes). Each
subdir has csv/*.csv and/or PT lines in report.txt / raw/*.log.

Capacity arms are grouped per subdir; an arm is classified HDM vs DRAM from
the run's report.txt victim/fill node line against the sysfs HDM node. The
verdict reports a threshold-crossing BRACKET, never an entry count — unless
a single-CHA/IDLE counter fit reaches R^2 >= 0.8 (none of the current
outputs do, so this is always the bracket path today).

Usage:
    python3 python/re/analyze_rsf.py $RUN
"""
from __future__ import annotations

import re
import sys
from pathlib import Path

from re_common import (append_subdir_summary, find_subdirs,
                       hdm_node_from_sysfs, parse_pt, pt_lines_in, read_csv,
                       write_verdict)

# ---------------------------------------------------------------------------
# pure verdict logic
# ---------------------------------------------------------------------------


def capacity_crossing(rows: list[dict]) -> dict | None:
    """First N whose slow_pct >= 50, reported as the crossing BRACKET.

    rows: label,N,touched_MiB,span_MiB,fill_stride_lines,page,mean_ns,...
    per ladder point (older runs wrote the column as plain 'MiB'). Returns
    None when the curve never crosses (no cap in range) or has no rows.
    Never converts the bracket into an entry count.
    """
    rows = [r for r in rows if "slow_pct" in r]
    if not rows:
        return None
    rows = sorted(rows, key=lambda r: float(r.get("N", 0)))

    def mib_of(r):
        if "touched_MiB" in r:
            return float(r["touched_MiB"])
        return float(r.get("MiB", 0.0))

    prev = None
    for r in rows:
        if float(r["slow_pct"]) >= 50.0:
            return {"cross_N": int(r.get("N", 0)),
                    "cross_MiB": mib_of(r),
                    "prev_N": prev[0] if prev else None,
                    "prev_MiB": prev[1] if prev else None,
                    "slow_pct_at_cross": float(r["slow_pct"]),
                    "n_points": len(rows)}
        prev = (int(r.get("N", 0)), mib_of(r))
    return None


def arm_kind(sub: Path, hdm_node: int | None) -> str:
    """'hdm' / 'dram' / 'unknown' from the report's victim/fill node line."""
    for cand in [sub / "report.txt"] + sorted(sub.glob("raw/*.log")):
        if not cand.is_file():
            continue
        try:
            with open(cand, errors="replace") as f:
                text = f.read()
        except OSError:
            continue
        m = re.search(r"victim\(cpu=(\d+),node=(-?\d+)\).*fill\(cpu=(\d+),node=(-?\d+)\)",
                      text)
        if m:
            vic_node = int(m.group(2))
            fill_node = int(m.group(4))
            if hdm_node is not None and vic_node == hdm_node and fill_node == hdm_node:
                return "hdm"
            if hdm_node is not None and vic_node != hdm_node and fill_node != hdm_node:
                return "dram"
            return "mixed"
    return "unknown"


def rsf_capacity_verdict(arms: list[tuple[Path, str, dict | None]]) -> dict:
    """Verdict across capacity arms.

    arms: (subdir, kind, crossing). hdm_only_cap requires the HDM arm to
    cross AND every present DRAM arm not to. hdm_only_evidence = an HDM arm
    crossed but no DRAM control ran. no_cap = the HDM arm never crossed.
    """
    hdm_cross = [c for _, k, c in arms if k == "hdm" and c]
    dram = [(s, c) for s, k, c in arms if k == "dram"]
    dram_cross = [c for _, c in dram if c]
    notes = []
    for sub, kind, c in arms:
        where = "crosses at" if c else "no crossing in range"
        detail = f"{c['cross_MiB']:.1f} MiB (bracket "
        detail += f"{c['prev_MiB']:.1f}..{c['cross_MiB']:.1f} MiB)" if c else ""
        notes.append(f"{kind} arm {sub.name}: {where} {detail}".rstrip())

    if not hdm_cross:
        verdict = "no_cap"
    elif dram and not dram_cross:
        verdict = "hdm_only_cap"
    elif not dram:
        verdict = "hdm_only_evidence"
        notes.append("no DRAM control arm present — the plan's §7.1 verdict "
                     "needs one; re-run with --fill-node <host DRAM>")
    else:
        verdict = "dram_also_capped"
        notes.append("a DRAM control also crosses: generic effect, not a "
                     "Remote-SF-specific cap")
    crossing = hdm_cross[0] if hdm_cross else None
    return {"suite": "rsf", "mode": "capacity", "verdict": verdict,
            "threshold_crossing": crossing,
            "bracket_MiB": (crossing["prev_MiB"], crossing["cross_MiB"])
            if crossing and crossing.get("prev_MiB") is not None else None,
            "arms": [k for _, k, _ in arms],
            "notes": notes}


def rsf_lazy_verdict(rows: list[dict]) -> dict:
    """The plan's three conditions for lazy maintenance.

    (1) hT is a snoop rail clearly above the uT floor (positive control);
    (2) cL AND sT sit on the snoop rail (entry survives both a coherent
        CLFLUSH and a silent eviction);
    (3) cL and sT latencies are SLOW (device refetch), not fast forwards.
    All three must hold to write lazy; anything else is not_lazy /
    inconclusive (a failed positive control is inconclusive, not a finding).
    """
    by_cls = {str(r.get("class")): r for r in rows if r.get("class") in
              ("uT", "cL", "hT", "sT")}
    if len(by_cls) < 4:
        return {"suite": "rsf", "mode": "lazy", "verdict": "inconclusive",
                "notes": [f"only classes {sorted(by_cls)} present — need all "
                          "four (uT/cL/hT/sT)"]}
    lo = float(by_cls["uT"].get("snoop_per_probe", 0.0))
    hi = float(by_cls["hT"].get("snoop_per_probe", 0.0))
    rail = lo + 0.5 * (hi - lo)
    lat_lo = float(by_cls["uT"].get("lat_med_ns", 0.0))
    lat_hi = float(by_cls["hT"].get("lat_med_ns", 0.0))
    fast_cut = lat_hi + 0.5 * (lat_lo - lat_hi)

    def entry(r):
        v = r.get("entry_present")
        if v is not None:
            return bool(v)
        return float(r.get("snoop_per_probe", 0.0)) >= rail

    def copy(r):
        v = r.get("copy_present")
        if v is not None:
            return bool(v)
        return float(r.get("lat_med_ns", 0.0)) <= fast_cut

    c1 = hi - lo >= 0.5
    c2 = entry(by_cls["cL"]) and entry(by_cls["sT"])
    c3 = (not copy(by_cls["cL"])) and (not copy(by_cls["sT"]))
    notes = [f"uT={lo:.2f} hT={hi:.2f} (rail cut {rail:.2f})",
             f"lat uT={lat_lo:.0f} hT={lat_hi:.0f} ns (fast cut {fast_cut:.0f})"]
    if not c1:
        verdict = "inconclusive"
        notes.append("positive control failed: hT not clearly above uT")
    elif c2 and c3:
        verdict = "lazy"
    elif c2 and not c3:
        verdict = "inconclusive"
        notes.append("entries survive but the copies do too (latency fast) — "
                     "not the stale-entry signature")
    else:
        verdict = "not_lazy"
    return {"suite": "rsf", "mode": "lazy", "verdict": verdict,
            "snoop": {k: float(by_cls[k].get("snoop_per_probe", 0.0))
                      for k in ("uT", "cL", "hT", "sT")},
            "lat_ns": {k: float(by_cls[k].get("lat_med_ns", 0.0))
                       for k in ("uT", "cL", "hT", "sT")},
            "conditions": {"rail_positive": bool(c1),
                           "entries_survive": bool(c2),
                           "copies_gone": bool(c3)},
            "notes": notes}


def rsf_location_verdict(rows: list[dict]) -> dict:
    """distributed iff >= 6 significant CHAs and the hottest holds < 50 %."""
    per_socket: dict[int, list[dict]] = {}
    for r in rows:
        per_socket.setdefault(int(r.get("socket", -1)), []).append(r)
    if not per_socket:
        return {"suite": "rsf", "mode": "location", "verdict": "inconclusive",
                "notes": ["no per-CHA rows"]}
    best = None
    for sock, rr in per_socket.items():
        tot = sum(max(float(r.get("delta_snoop", 0.0)), 0.0) for r in rr)
        if tot <= 0:
            continue
        sig = sum(1 for r in rr if float(r.get("delta_snoop", 0.0)) >= 0.02 * tot)
        hot = max((float(r.get("delta_snoop", 0.0)) for r in rr), default=0.0) / tot
        cand = {"socket": sock, "total": tot, "n_sig_cha": sig, "hot_frac": hot}
        if best is None or tot > best["total"]:
            best = cand
    if best is None:
        return {"suite": "rsf", "mode": "location", "verdict": "inconclusive",
                "notes": ["zero total snoops on both sockets"]}
    verdict = "distributed" if (best["n_sig_cha"] >= 6 and best["hot_frac"] < 0.5) \
        else "concentrated"
    return {"suite": "rsf", "mode": "location", "verdict": verdict,
            "socket": best["socket"], "n_sig_cha": best["n_sig_cha"],
            "hot_frac": round(best["hot_frac"], 3),
            "notes": [f"significant CHAs {best['n_sig_cha']} on socket "
                      f"{best['socket']}, hottest {100*best['hot_frac']:.0f} %"]}


def rsf_optime_summary(rows: list[dict]) -> dict:
    """Recompute events 29/30 from the per-op CSV (op,cls,idx,ns)."""
    med: dict[tuple[str, str], float] = {}
    for r in rows:
        op = str(r.get("op", ""))
        cls = str(r.get("cls", ""))
        if op.startswith("op") and cls in ("uT", "cL", "hT", "sT"):
            med.setdefault((op, cls), []).append(float(r.get("ns", 0.0)))
    if not med:
        return {"suite": "rsf", "mode": "optime", "verdict": "no_data",
                "notes": ["no per-op rows"]}
    out = {}
    for k, v in med.items():
        v.sort()
        out[f"{k[0]}_{k[1]}"] = v[len(v) // 2]
    e29 = out.get("opB_S1read_sT", 0) - out.get("opB_S1read_uT", 0)
    e30 = out.get("opA_S0read_uT", 0) - out.get("opA_S0read_sT", 0)
    return {"suite": "rsf", "mode": "optime", "verdict": "summary",
            "event29_stale_snoop_ns": round(e29, 1),
            "event30_install_ns": round(e30, 1),
            "medians_ns": {k: round(v, 1) for k, v in out.items()},
            "notes": ["event 29 = opB sT-uT (stale-entry snoop); "
                      "event 30 = opA uT-sT (first-touch insert premium)"]}


# ---------------------------------------------------------------------------
# data loading + plots
# ---------------------------------------------------------------------------


def _load(sub: Path, csv_name: str) -> list[dict]:
    rows = read_csv(sub / "csv" / csv_name)
    if rows:
        return rows
    # PT-line fallback: map the C tools' PT key names onto the CSV columns.
    rows = [parse_pt(line) for line in pt_lines_in(sub)]
    for r in rows:
        if "slow" in r and "slow_pct" not in r:
            r["slow_pct"] = r["slow"]
        if "cls" in r and "class" not in r:
            r["class"] = r["cls"]
        if "s0_ipq" in r and "snoop_per_probe" not in r:
            r["snoop_per_probe"] = r["s0_ipq"]
        if "s1_read_ns" in r and "lat_med_ns" not in r:
            r["lat_med_ns"] = r["s1_read_ns"]
    return rows


def _plot_capacity(arms: list[tuple[Path, str, dict | None]]) -> None:
    try:
        import matplotlib
        matplotlib.use("Agg")
        import matplotlib.pyplot as plt
    except ImportError:
        return
    fig, ax = plt.subplots(figsize=(7, 4))
    for sub, kind, _ in arms:
        rows = _load(sub, "rsf_capacity.csv")
        if not rows:
            continue
        rows = sorted(rows, key=lambda r: float(r.get("N", 0)))
        ax.plot([float(r.get("MiB", 0)) for r in rows],
                [float(r.get("slow_pct", 0)) for r in rows],
                "-o", ms=3, lw=1, label=f"{sub.name} ({kind})")
    ax.axhline(50, color="#e41a1c", ls="--", lw=1, label="50 % slow")
    ax.set_xlabel("fill working set (MiB)")
    ax.set_ylabel("slow victim re-reads %")
    ax.set_title("Remote-SF capacity: victim vote vs fill size")
    ax.legend(fontsize=7)
    fig.tight_layout()
    for sub, _, _ in arms:
        figdir = sub / "fig"
        figdir.mkdir(exist_ok=True)
        fig.savefig(figdir / "rsf_capacity_latency.png", dpi=150)
    plt.close(fig)


# ---------------------------------------------------------------------------
# main
# ---------------------------------------------------------------------------


def analyze(run: Path) -> int:
    hdm_node = hdm_node_from_sysfs()
    found = False

    cap_dirs = find_subdirs(run, "rsf_capacity")
    if cap_dirs:
        found = True
        arms = []
        for sub in cap_dirs:
            rows = _load(sub, "rsf_capacity.csv")
            crossing = capacity_crossing(rows)
            arms.append((sub, arm_kind(sub, hdm_node), crossing))
        res = rsf_capacity_verdict(arms)
        write_verdict(run, cap_dirs[0], res)
        _plot_capacity(arms)

    lazy_dirs = find_subdirs(run, "rsf_lazy")
    if lazy_dirs:
        found = True
        sub = lazy_dirs[0]
        res = rsf_lazy_verdict(_load(sub, "rsf_lazy.csv"))
        write_verdict(run, sub, res)
        append_subdir_summary(sub, "## rsf lazy\n\n- verdict: " + res["verdict"] + "\n")

    loc_dirs = find_subdirs(run, "rsf_location")
    if loc_dirs:
        found = True
        sub = loc_dirs[0]
        res = rsf_location_verdict(_load(sub, "rsf_location.csv"))
        write_verdict(run, sub, res)
        append_subdir_summary(sub, "## rsf location\n\n- verdict: " + res["verdict"] + "\n")

    opt_dirs = find_subdirs(run, "rsf_optime")
    if opt_dirs:
        found = True
        sub = opt_dirs[0]
        res = rsf_optime_summary(_load(sub, "rsf_optime.csv"))
        write_verdict(run, sub, res)
        append_subdir_summary(sub, "## rsf optime\n\n"
                              "- event 29: " + str(res.get("event29_stale_snoop_ns")) + " ns\n"
                              "- event 30: " + str(res.get("event30_install_ns")) + " ns\n")

    if not found:
        print(f"no rsf subdirs (rsf_capacity*/rsf_lazy*/rsf_location*/rsf_optime*) under {run}")
        return 1
    return 0


def main(argv: list[str]) -> int:
    if len(argv) != 2:
        print(__doc__)
        return 2
    return analyze(Path(argv[1]))


if __name__ == "__main__":
    sys.exit(main(sys.argv))
