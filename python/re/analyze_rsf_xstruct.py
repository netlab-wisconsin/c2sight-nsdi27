#!/usr/bin/env python3
"""Analyze the RSF cross-structure re-test runs (PLAN.md section 9).

Input: a run root ($RUN) containing rsf_vs_llc*/ and rsf_vs_hitme*/ subdirs
(one per fill arm: HDM pressure + DRAM same-traffic controls). Each subdir
has csv/rsf_vs_llc.csv or csv/rsf_vs_hitme.csv.

The verdict rules are the plan's §9 rules, enforced strictly:
  - an arm without the DRAM controls is INCONCLUSIVE, never "separate";
  - an HDM arm whose RSF pressure witness never engages is INCONCLUSIVE;
  - LLC/HitMe victims dropping under BOTH the HDM and a DRAM control is
    generic traffic / aggregate pressure, i.e. inconclusive, not shared.

Usage:
    python3 python/re/analyze_rsf_xstruct.py $RUN
"""
from __future__ import annotations

import sys
from pathlib import Path

from re_common import (append_subdir_summary, find_subdirs,
                       parse_pt, pt_lines_in, read_csv, write_verdict)

# ---------------------------------------------------------------------------
# pure verdict logic
# ---------------------------------------------------------------------------


def _ladder(rows: list[dict], col: str) -> list[tuple[float, float]]:
    out = []
    for r in rows:
        if col in r and "N" in r:
            out.append((float(r["N"]), float(r[col])))
    out.sort()
    return out


def xstruct_verdict(arms: list[tuple[str, list[dict], str]]) -> dict:
    """Shared verdict engine for both cross-structure modes.

    arms: (fill_kind, csv rows, signal) where signal names the victim column:
      rsf-vs-llc   -> "llc_victim_survive_pct" (survive falls when shared)
      rsf-vs-hitme -> "warm_survive_pct"       (hit rate falls when shared)
    The HDM arm must also show its RSF pressure witness engaging
    (rsf_victim_evict_pct rising) or the whole run is inconclusive.
    """
    by_kind: dict[str, list[dict]] = {}
    for kind, rows, _ in arms:
        by_kind[kind] = rows
    if "fill_hdm" not in by_kind:
        return {"verdict": "inconclusive",
                "notes": ["no HDM-pressure arm present"]}
    dram_kinds = sorted(k for k in by_kind if k != "fill_hdm")

    def survivor_drop(kind: str, col: str) -> float | None:
        lad = _ladder(by_kind[kind], col)
        if len(lad) < 2:
            return None
        return lad[0][1] - lad[-1][1]   # start minus end: positive = fell

    def pressure_engaged(kind: str) -> bool:
        lad = _ladder(by_kind[kind], "rsf_victim_evict_pct")
        return bool(lad) and lad[-1][1] >= 30.0

    signal = arms[0][2]
    notes: list[str] = []
    hdm_pressure = pressure_engaged("fill_hdm")
    hdm_drop = survivor_drop("fill_hdm", signal)
    notes.append(f"fill_hdm: pressure witness "
                 f"{'engaged' if hdm_pressure else 'NOT engaged'}, "
                 f"victim drop {hdm_drop if hdm_drop is None else round(hdm_drop, 1)}")
    if not hdm_pressure:
        return {"verdict": "inconclusive",
                "notes": notes + ["HDM arm's RSF pressure never engaged "
                                  "(rsf_victim_evict_pct < 30 % at max N) — "
                                  "no shared/separate claim is licensed"]}
    if hdm_drop is None or hdm_drop < 25.0:
        # victims flat under real pressure -> separate, but only licensed
        # with at least one DRAM control present (the plan's rule)
        if dram_kinds:
            notes.append(f"victims flat under HDM pressure (drop "
                         f"{hdm_drop if hdm_drop is None else round(hdm_drop, 1)} "
                         f"< 25) -> separate capacity pool")
            return {"verdict": "separate",
                    "victim_drop": None if hdm_drop is None else round(hdm_drop, 1),
                    "notes": notes}
        return {"verdict": "inconclusive",
                "notes": notes + ["victims flat but NO DRAM control arm ran — "
                                  "the plan requires the control before "
                                  "'separate' can be written"]}
    # HDM pressure drops the victims: is it RSF-specific?
    dram_drops = [(k, survivor_drop(k, signal)) for k in dram_kinds]
    for k, d in dram_drops:
        notes.append(f"{k}: victim drop {d if d is None else round(d, 1)}")
    significant = [d for _, d in dram_drops if d is not None and d >= 25.0]
    if significant:
        return {"verdict": "generic_confound",
                "victim_drop": round(hdm_drop, 1),
                "notes": notes + ["a DRAM same-traffic control also drops the "
                                  "victims: generic traffic / aggregate "
                                  "pressure, NOT evidence of a shared "
                                  "structure"]}
    if not dram_kinds:
        return {"verdict": "inconclusive",
                "victim_drop": round(hdm_drop, 1),
                "notes": notes + ["HDM-only drop but NO DRAM control arm ran "
                                  "— the plan requires the control"]}
    return {"verdict": "shared",
            "victim_drop": round(hdm_drop, 1),
            "notes": notes}


def rsf_vs_llc_verdict(arms: list[tuple[str, list[dict]]]) -> dict:
    return {"suite": "rsf_xstruct", "mode": "rsf_vs_llc",
            **xstruct_verdict([(k, r, "llc_victim_survive_pct") for k, r in arms])}


def rsf_vs_hitme_verdict(arms: list[tuple[str, list[dict]]]) -> dict:
    return {"suite": "rsf_xstruct", "mode": "rsf_vs_hitme",
            **xstruct_verdict([(k, r, "warm_survive_pct") for k, r in arms])}


# ---------------------------------------------------------------------------
# data loading + plots
# ---------------------------------------------------------------------------


def _load(sub: Path, csv_name: str) -> list[dict]:
    rows = read_csv(sub / "csv" / csv_name)
    if rows and all("rsf_victim_evict_pct" in r for r in rows):
        return rows
    pt_rows = [parse_pt(line) for line in pt_lines_in(sub)]
    return pt_rows or rows


def _arm_kind(rows: list[dict]) -> str:
    kinds = {str(r.get("fill_kind")) for r in rows}
    return kinds.pop() if len(kinds) == 1 else "mixed"


def _plot(arms: list[tuple[str, list[dict]]], signal: str, outdir: Path) -> None:
    try:
        import matplotlib
        matplotlib.use("Agg")
        import matplotlib.pyplot as plt
    except ImportError:
        return
    fig, ax = plt.subplots(figsize=(7, 4))
    for kind, rows in arms:
        lad = _ladder(rows, signal)
        if lad:
            ax.plot([x / 1048576.0 * 64 for x, _ in lad], [y for _, y in lad],
                    "-o", ms=3, lw=1, label=kind)
    ax.set_xlabel("fill N (MiB)")
    ax.set_ylabel(signal)
    ax.set_title(signal)
    ax.legend(fontsize=8)
    fig.tight_layout()
    figdir = outdir / "fig"
    figdir.mkdir(exist_ok=True)
    fig.savefig(figdir / f"{signal}.png", dpi=150)
    plt.close(fig)


# ---------------------------------------------------------------------------
# main
# ---------------------------------------------------------------------------


def analyze(run: Path) -> int:
    found = False
    for prefix, csv_name, verdict_fn, signal, label in (
        ("rsf_vs_llc", "rsf_vs_llc.csv", rsf_vs_llc_verdict,
         "llc_victim_survive_pct", "rsf vs llc"),
        ("rsf_vs_hitme", "rsf_vs_hitme.csv", rsf_vs_hitme_verdict,
         "warm_survive_pct", "rsf vs hitme"),
    ):
        dirs = find_subdirs(run, prefix)
        if not dirs:
            continue
        found = True
        arms = []
        for sub in dirs:
            rows = _load(sub, csv_name)
            arms.append((_arm_kind(rows), rows))
        res = verdict_fn(arms)
        write_verdict(run, dirs[0], res)
        _plot(arms, signal, dirs[0])
        append_subdir_summary(dirs[0], f"## {label}\n\n- verdict: {res['verdict']}\n")


    if not found:
        print(f"no rsf_xstruct subdirs (rsf_vs_llc*/rsf_vs_hitme*) under {run}")
        return 1
    return 0


def main(argv: list[str]) -> int:
    if len(argv) != 2:
        print(__doc__)
        return 2
    return analyze(Path(argv[1]))


if __name__ == "__main__":
    sys.exit(main(sys.argv))
