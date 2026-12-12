#!/usr/bin/env python3
"""Analyze the RSF apparent-way campaign runs (spec
2026-08-16-rsf-apparent-ways-ds.zh.md).

Input: a run root ($RUN) containing
  stage_a_stride/<arm>/     --capacity sweeps with csv/rsf_capacity.csv. The
                            CSV label column names the arm: hdm_stride<S>,
                            dram_stride<S>, local_hdm_stride<S>, and
                            hdm_stride<S>_b for the A/B/A repeat.
  stage_b_reset_gate/<arm>/ --ways-reset-gate out-dirs with
                            csv/rsf_reset_gate.csv (hdm_gate / dram_gate).
  stage_b_conflict/...      the Stage B conflict search (a later step; when
                            present its verdict becomes the suite verdict).

Outputs:
  $RUN/stage_a_stride/{verdict.json,summary.md}
  $RUN/stage_b_reset_gate/{verdict.json,summary.md}
  $RUN/{verdict.json,summary.md}   the suite verdict (top-level 'verdict')

Stage A verdicts (spec §3.4):
  stride_scaled | no_stride_signal | generic_effect | inconclusive
Gate verdicts (spec §4.3): reset_passed | reset_failed
Suite verdicts (spec §6): direct_apparent_ways | aggregate_stride_apparent |
  rsf_cap_only | generic_effect | reset_failed | candidate_construction_failed |
  inconclusive

Usage:
    python3 python/re/analyze_rsf_ways.py $RUN
"""
from __future__ import annotations

import json
import re
import sys
from pathlib import Path

from re_common import find_subdirs, parse_pt, pt_lines_in, read_csv

# crossing detection is shared with the capacity analyzer; its cross_MiB reads
# the touched_MiB column (fallback: the old runs' plain MiB).
from analyze_rsf import capacity_crossing  # noqa: E402


# ---------------------------------------------------------------------------
# data loading
# ---------------------------------------------------------------------------


def _load_capacity(sub: Path) -> list[dict]:
    rows = read_csv(sub / "csv" / "rsf_capacity.csv")
    if rows:
        return rows
    # PT-line fallback (map the C tool's PT key names onto the CSV columns).
    rows = [parse_pt(line) for line in pt_lines_in(sub)]
    for r in rows:
        if "slow" in r and "slow_pct" not in r:
            r["slow_pct"] = r["slow"]
    return rows


def _arm_meta(sub: Path, rows: list[dict]) -> tuple[str, str, int | None]:
    """(label, kind, stride) — kind from the label, stride from the CSV.

    kind: hdm (remote-socket HDM main), dram (host-DRAM twin),
    local_hdm (device-socket HDM twin). The runner owns the labels, so the
    label IS the classification; the stride comes from the fill_stride_lines
    CSV column (label regex as fallback).
    """
    label = next((str(r["label"]) for r in rows if "label" in r), sub.name)
    if label.startswith("local_hdm"):
        kind = "local_hdm"
    elif label.startswith("hdm"):
        kind = "hdm"
    elif label.startswith("dram"):
        kind = "dram"
    else:
        kind = "unknown"
    stride = None
    for r in rows:
        if "fill_stride_lines" in r:
            stride = int(float(r["fill_stride_lines"]))
            break
    if stride is None:
        m = re.search(r"stride(\d+)", label)
        if m:
            stride = int(m.group(1))
    return label, kind, stride


def _cross_summary(c: dict | None) -> dict | None:
    if not c:
        return None
    out = {"cross_MiB": round(float(c["cross_MiB"]), 2)}
    if c.get("prev_MiB") is not None:
        out["bracket_MiB"] = [round(float(c["prev_MiB"]), 2),
                              round(float(c["cross_MiB"]), 2)]
    return out


# ---------------------------------------------------------------------------
# pure verdict logic
# ---------------------------------------------------------------------------


def stage_a_verdict(arms: dict[str, dict]) -> dict:
    """Verdict across Stage-A stride arms (spec §3.4).

    arms: {name: {"kind", "stride", "crossing"}} — crossing from
    capacity_crossing (touched_MiB). stride_scaled needs all five: >=2 HDM
    strides cross; no DRAM twin crosses below 48 MiB; no local-HDM twin
    crosses; some power-of-2 stride moves the crossing >= 1.6x; the A/B/A
    repeat agrees within 20%.
    """
    notes: list[str] = []
    crossings = {n: _cross_summary(a["crossing"])
                 for n, a in arms.items() if a["crossing"]}
    for n in sorted(crossings):
        notes.append(f"{n}: crosses at {crossings[n]['cross_MiB']} MiB touched")
    for n, a in sorted(arms.items()):
        if not a["crossing"]:
            notes.append(f"{n} ({a['kind']}): no crossing in ladder")

    hdm = {n: a for n, a in arms.items() if a["kind"] == "hdm"}
    dram = {n: a for n, a in arms.items() if a["kind"] == "dram"}
    local = {n: a for n, a in arms.items() if a["kind"] == "local_hdm"}
    unknown = sorted(n for n, a in arms.items() if a["kind"] == "unknown")
    if unknown:
        notes.append(f"unclassified arms (label does not match): {unknown}")

    # per-stride HDM crossings; ratio of each power-of-2 stride vs stride 1.
    by_stride: dict[int, list[float]] = {}
    for a in hdm.values():
        if a["stride"] and a["crossing"]:
            by_stride.setdefault(int(a["stride"]), []).append(
                float(a["crossing"]["cross_MiB"]))
    ratios: dict[str, float] = {}
    if by_stride.get(1):
        s1v = min(by_stride[1])
        for s in (2, 4, 8, 16):
            if s in by_stride:
                ratios[f"stride{s}_vs_1"] = round(s1v / min(by_stride[s]), 2)
    pow2_ratio_ok = any(v >= 1.6 for v in ratios.values())

    # A/B/A: every repeated stride pair must agree within 20%.
    aba_ok: bool | None = None
    if any(len(v) >= 2 for v in by_stride.values()):
        aba_ok = True
        for s, vs in by_stride.items():
            if len(vs) >= 2 and abs(vs[-1] - vs[0]) > 0.2 * vs[0]:
                aba_ok = False
                notes.append(f"A/B/A repeat at stride {s} drifted > 20%")

    hdm_cross_strides = sorted({int(a["stride"]) for a in hdm.values()
                                if a["crossing"] and a["stride"]})
    dram_cross = {n: float(a["crossing"]["cross_MiB"]) for n, a in dram.items()
                  if a["crossing"]}
    local_cross = {n: float(a["crossing"]["cross_MiB"]) for n, a in local.items()
                   if a["crossing"]}

    if any(m < 48.0 for m in dram_cross.values()):
        verdict = "generic_effect"
        notes.append("a DRAM control crosses below 48 MiB: generic effect, not RSF")
    elif local_cross:
        verdict = "generic_effect"
        notes.append("the local-HDM twin matches the HDM main: not remote-RSF-specific")
    elif not hdm_cross_strides:
        verdict = "inconclusive"
        notes.append("HDM main does not cross the ladder")
    elif len(hdm_cross_strides) < 2:
        verdict = "inconclusive"
        notes.append(f"only stride {hdm_cross_strides} crosses — need >= 2 strides")
    elif not pow2_ratio_ok:
        verdict = "no_stride_signal"
        notes.append("HDM crosses but the crossing does not move with stride "
                     f"(ratios {ratios or {}}) — cap exists, this stride set "
                     "did not change observed bucket coverage")
    elif aba_ok is False:
        verdict = "inconclusive"
        notes.append("stride signal present but the A/B/A repeat drifted > 20%")
    elif aba_ok is None:
        verdict = "inconclusive"
        notes.append("stride signal present but no A/B/A repeat arm ran")
    else:
        verdict = "stride_scaled"
    return {"suite": "rsf_ways", "mode": "stage_a", "verdict": verdict,
            "crossings": crossings, "ratios": ratios, "notes": notes}


def gate_verdict(arms: dict[str, dict]) -> dict:
    """Verdict across the Stage-B BATCH reset-gate arms (spec §4.3).

    arms: {name: {"kind": "hdm"|"dram", "rows": [...rsf_reset_gate.csv rows]}}.
    Pass: HDM empty slow_pct <= 5 (both ABA sub-runs), aggregate >= 80 (both),
    same-class drift <= 15 pp, and the DRAM twin shows no RSF-like aggregate
    slow_pct (< 50). A missing DRAM twin fails the gate — it is the negative
    control, not optional.

    Since the 2026-08-16 revision this is a SMOKE only: batch_reset_failed
    means "the 64-victim batch baseline is dirty", which forces the
    single-victim scan (§4.4) — it is no longer a Stage-B stop.
    """
    def slow_of(rows, case):
        return sorted(float(r["slow_pct"]) for r in rows
                      if str(r.get("case")) == case)

    hdm_rows = [r for a in arms.values() if a["kind"] == "hdm" for r in a["rows"]]
    dram_rows = [r for a in arms.values() if a["kind"] == "dram" for r in a["rows"]]
    notes: list[str] = []
    e = slow_of(hdm_rows, "empty")
    g = slow_of(hdm_rows, "aggregate")
    if len(e) < 2 or len(g) < 2:
        return {"suite": "rsf_ways", "mode": "reset_gate", "verdict": "batch_reset_failed",
                "conditions": {}, "notes":
                [f"missing gate rows: empty={len(e)} aggregate={len(g)} "
                 "(need the full empty/aggregate/empty/aggregate sequence)"]}

    ok_empty = max(e) <= 5.0
    ok_agg = min(g) >= 80.0
    drift_e = abs(e[1] - e[0])
    drift_a = abs(g[1] - g[0])
    ok_aba = drift_e <= 15.0 and drift_a <= 15.0
    dram_agg = slow_of(dram_rows, "aggregate")
    ok_dram = bool(dram_agg) and max(dram_agg) < 50.0

    conditions = {"empty_le_5": bool(ok_empty), "aggregate_ge_80": bool(ok_agg),
                  "aba_drift_le_15pp": bool(ok_aba), "dram_twin_clean": bool(ok_dram)}
    values = {"hdm_empty_slow": e, "hdm_aggregate_slow": g,
              "dram_aggregate_slow": dram_agg}
    notes.append(f"HDM empty={e} aggregate={g} (drift {drift_e:.1f}/{drift_a:.1f} pp)")
    if not dram_rows:
        notes.append("no DRAM twin arm — the gate's negative control is missing")
    else:
        notes.append(f"DRAM twin aggregate={dram_agg} (< 50 = clean)")
    if not ok_empty:
        notes.append("empty_after_reset slow_pct > 5%: the reset leaves victims cold")
    if not ok_agg:
        notes.append("aggregate_after_reset slow_pct < 80%: no aggregate pressure")
    if not ok_aba:
        notes.append("ABA drift > 15 pp: the saturated background is not repeatable")
    if not ok_dram:
        notes.append("DRAM twin shows RSF-like slow_pct: not an RSF-specific gate")
    verdict = "batch_reset_passed" if all(conditions.values()) else "batch_reset_failed"
    return {"suite": "rsf_ways", "mode": "reset_gate", "verdict": verdict,
            "conditions": conditions, "values": values, "notes": notes}


def victim_scan_verdict(rows: list[dict]) -> dict:
    """Verdict across the single-victim reset stability scan (spec §4.4).

    rows: rsf_victim_scan.csv rows; the stable column is 0 (unstable),
    1 (stable, <= 5 %), 2 (strong-stable, <= 1 %).
      pass:   >= 16 stable AND >= 8 strong-stable
      weak:   4-15 stable (or >= 16 stable but < 8 strong) — 4-target pilot only
      failed: < 4 stable — Stage B stops (reset_failed)
    """
    if not rows:
        return {"suite": "rsf_ways", "mode": "victim_scan", "verdict": "single_victim_gate_failed",
                "notes": ["no scan rows"], "counts": {}}
    # a killed run can leave a partial trailing row (missing fields) — drop it.
    rows = [r for r in rows if r.get("stable") is not None
            and r.get("victim_id") not in (None, "")]
    if not rows:
        return {"suite": "rsf_ways", "mode": "victim_scan", "verdict": "single_victim_gate_failed",
                "notes": ["no complete scan rows"], "counts": {}}
    n_stable = sum(1 for r in rows if int(r.get("stable", 0)) >= 1)
    n_strong = sum(1 for r in rows if int(r.get("stable", 0)) >= 2)
    n_confirm = sum(1 for r in rows if int(r.get("stable", 0)) >= 1
                    and int(r.get("rep_count", 0)) > 100)   # 63 + 127 confirm
    counts = {"scanned": len(rows), "stable": n_stable, "strong_stable": n_strong,
              "confirmed": n_confirm}
    notes = [f"scanned {len(rows)} victims: {n_stable} stable (<=5%), "
             f"{n_strong} strong-stable (<=1%), {n_confirm} confirmed at 63+127 reps"]
    if n_stable >= 16 and n_strong >= 8:
        verdict = "single_victim_gate_pass"
    elif n_stable >= 4:
        verdict = "single_victim_gate_weak"
        if n_stable >= 16:
            notes.append(">= 16 stable but < 8 strong — the strong cut may be "
                         "unattainable; 4-target pilot only")
        else:
            notes.append("4-15 stable victims — 4-target pilot only, no 16-target campaign")
    else:
        verdict = "single_victim_gate_failed"
        notes.append("< 4 stable victims after the full scan: lazy-state reset "
                     "is not controllable for single victims either")
    return {"suite": "rsf_ways", "mode": "victim_scan", "verdict": verdict,
            "counts": counts, "notes": notes}


def attack_verdict(arms: dict[str, dict]) -> dict:
    """Verdict across the fixed attack oracle (spec §4.5).

    arms: {name: {"kind": "hdm"|"dram", "rows": [...rsf_attack.csv rows]}}.
    The HDM side passes when SOME stable victim meets all four: empty <= 5,
    an attack set >= 80, attack - empty >= 60 pp, and the victim's own empty
    anchor <= 5. The DRAM twin must stay <= 5 on every attack row.
    """
    hdm_rows = [r for a in arms.values() if a["kind"] == "hdm" for r in a["rows"]]
    dram_rows = [r for a in arms.values() if a["kind"] == "dram" for r in a["rows"]]
    notes: list[str] = []

    by_victim: dict[str, dict] = {}
    for r in hdm_rows:
        v = str(r.get("victim_id", "?"))
        d = by_victim.setdefault(v, {"sets": {}})
        d["sets"][str(r.get("set"))] = r

    ok_victims: list[str] = []
    for v, d in sorted(by_victim.items()):
        empty = d["sets"].get("empty")
        if empty is None:
            notes.append(f"victim {v}: no empty anchor row")
            continue
        e = float(empty.get("slow_pct", 100.0))
        hits = [(s, float(r.get("slow_pct", 0.0)), float(r.get("delta_pp", 0.0)))
                for s, r in d["sets"].items() if s != "empty"
                and float(r.get("slow_pct", 0.0)) >= 80.0
                and float(r.get("delta_pp", 0.0)) >= 60.0]
        ok = e <= 5.0 and bool(hits)
        notes.append(f"victim {v}: empty={e:.1f}%"
                     + (f" attack sets passing: {[h[0] for h in hits]}" if hits
                        else " no set reaches 80% with 60 pp delta"))
        if ok:
            ok_victims.append(v)
    if not by_victim:
        notes.append("no HDM attack rows")

    dram_clean = bool(dram_rows) and all(float(r.get("slow_pct", 100.0)) <= 5.0
                                         for r in dram_rows if str(r.get("set")) != "empty")
    if not dram_rows:
        notes.append("no DRAM twin attack rows — the negative control is missing")
    else:
        worst = max((float(r.get("slow_pct", 0.0)) for r in dram_rows), default=0.0)
        notes.append(f"DRAM twin worst attack slow_pct = {worst:.1f}% (<= 5 = clean)")

    conditions = {"hdm_attack_ok": bool(ok_victims), "dram_twin_clean": bool(dram_clean)}
    verdict = "attack_gate_passed" if all(conditions.values()) else "attack_gate_failed"
    return {"suite": "rsf_ways", "mode": "attack", "verdict": verdict,
            "conditions": conditions,
            "passing_victims": ok_victims,
            "victims": sorted(by_victim.keys()),
            "notes": notes}


def conflict_verdict(rows: list[dict]) -> dict:
    """Verdict across the conflict search + shrink (spec §4.6-4.8, §6).

    rows: rsf_conflict_targets.csv rows; per-target verdicts ok (a small
    1-minimal group), aggregate_capacity, shrink_unstable, empty_noisy,
    attack_gate_failed. The direct gate: >= 8 valid (ok) targets, median
    pairwise way spread <= 25 %, and every target's empty <= 5.
    """
    if not rows:
        return {"suite": "rsf_ways", "mode": "conflict", "verdict": "candidate_construction_failed",
                "notes": ["no conflict target rows"], "counts": {}}
    counts: dict[str, int] = {}
    for r in rows:
        v = str(r.get("verdict", "?"))
        counts[v] = counts.get(v, 0) + 1
    oks = sorted(int(float(r["min_group"])) for r in rows
                 if str(r.get("verdict")) == "ok" and r.get("min_group"))
    notes = [f"{counts.get(k, 0)} x {k}" for k in sorted(counts)]
    bad_empty = [str(r.get("target_id")) for r in rows
                 if float(r.get("empty_pct", 0.0)) > 5.0]
    if bad_empty:
        notes.append(f"targets with empty > 5%: {bad_empty}")

    spread: float | None = None
    if len(oks) >= 2:
        med = oks[len(oks) // 2]
        spread = max(med - oks[0], oks[-1] - med) / float(med) * 100.0
        notes.append(f"apparent ways of ok targets: {oks} (spread {spread:.0f}%)")

    if len(oks) >= 8 and spread is not None and spread <= 25.0 and not bad_empty:
        verdict = "direct_apparent_ways"
    elif len(oks) >= 1:
        verdict = "inconclusive"
        notes.append(f"only {len(oks)} valid target(s) — the direct gate needs >= 8")
    elif counts.get("aggregate_capacity", 0) >= 1:
        verdict = "candidate_construction_failed"
        notes.append("no shrink found a small 1-minimal group — aggregate "
                     "capacity scale only (the §7 attack-oracle wording applies)")
    elif counts.get("attack_gate_failed", 0) == len(rows):
        verdict = "attack_gate_failed"
    else:
        verdict = "candidate_construction_failed"
    apparent_ways = oks[len(oks) // 2] if oks else None
    return {"suite": "rsf_ways", "mode": "conflict", "verdict": verdict,
            "counts": counts,
            "apparent_ways": apparent_ways,
            "min_groups": oks,
            "spread_pct": round(spread, 1) if spread is not None else None,
            "notes": notes}


def suite_of(stage_a_verdict: str | None, gate_verdict: str | None,
             scan_verdict: str | None, attack_verdict: str | None) -> str:
    """The suite-level verdict (spec §6) from the stage verdicts alone.

    Stage A stable is a valuable result even when Stage B fails (spec §0), so
    a stage-A finding outranks the Stage-B verdicts. The direct-way verdicts
    come from stage_b_conflict, which replaces this mapping once it exists.
    """
    if stage_a_verdict == "stride_scaled":
        return "aggregate_stride_apparent"
    if stage_a_verdict == "no_stride_signal":
        return "rsf_cap_only"
    if stage_a_verdict == "generic_effect":
        return "generic_effect"
    if scan_verdict == "single_victim_gate_failed":
        return "single_victim_gate_failed"
    if attack_verdict == "attack_gate_failed":
        return "attack_gate_failed"
    if gate_verdict == "batch_reset_failed" and scan_verdict is None:
        return "batch_reset_failed"
    return "inconclusive"


# ---------------------------------------------------------------------------
# plotting (diagnostic only — paper figures come from doc/writing/plots/)
# ---------------------------------------------------------------------------


def _plot_stride(stage_a: Path, arms: dict[str, dict]) -> None:
    try:
        import matplotlib
        matplotlib.use("Agg")
        import matplotlib.pyplot as plt
    except ImportError:
        return
    fig, ax = plt.subplots(figsize=(7, 4))
    for name in sorted(arms):
        rows = [r for r in arms[name].get("rows", []) if "slow_pct" in r]
        if not rows:
            continue
        rows = sorted(rows, key=lambda r: float(r.get("N", 0)))
        ax.plot([float(r.get("touched_MiB", r.get("MiB", 0))) for r in rows],
                [float(r.get("slow_pct", 0)) for r in rows],
                "-o", ms=3, lw=1, label=name)
    ax.axhline(50, color="#e41a1c", ls="--", lw=1, label="50 % slow")
    ax.set_xlabel("fill touched footprint (MiB)")
    ax.set_ylabel("slow victim re-reads %")
    ax.set_title("RSF apparent-way Stage A: victim vote vs stride coverage")
    ax.legend(fontsize=7)
    fig.tight_layout()
    figdir = stage_a / "fig"
    figdir.mkdir(exist_ok=True)
    fig.savefig(figdir / "rsf_ways_stride.png", dpi=150)
    plt.close(fig)


def _write(path: Path, text: str) -> None:
    path.write_text(text)


def _stage_a_summary(payload: dict) -> str:
    lines = [f"- verdict: **{payload['verdict']}**"]
    for n in sorted(payload.get("crossings", {})):
        c = payload["crossings"][n]
        bracket = "..".join(f"{m:.1f}" for m in c.get("bracket_MiB", []))
        lines.append(f"- {n}: crosses at {c['cross_MiB']} MiB touched"
                     + (f" (bracket {bracket} MiB)" if bracket else ""))
    if payload.get("ratios"):
        lines.append("- ratios vs stride 1: " + ", ".join(
            f"{k} = {v}" for k, v in payload["ratios"].items()))
    for n in payload.get("notes", []):
        lines.append(f"- {n}")
    return "\n".join(lines) + "\n"


def _gate_summary(payload: dict) -> str:
    lines = [f"- verdict: **{payload['verdict']}**"]
    for n in payload.get("notes", []):
        lines.append(f"- {n}")
    return "\n".join(lines) + "\n"


# ---------------------------------------------------------------------------
# main
# ---------------------------------------------------------------------------


def analyze(run: Path) -> int:
    run = Path(run)
    found = False

    stage_a = run / "stage_a_stride"
    arms_a: dict[str, dict] = {}
    stage_a_payload: dict | None = None
    for sub in find_subdirs(stage_a, ""):
        rows = _load_capacity(sub)
        if not rows:
            continue
        label, kind, stride = _arm_meta(sub, rows)
        arms_a[label] = {"kind": kind, "stride": stride,
                         "crossing": capacity_crossing(rows), "rows": rows}
        found = True
    if arms_a:
        stage_a_payload = stage_a_verdict(arms_a)
        _write(stage_a / "verdict.json", json.dumps(stage_a_payload, indent=2) + "\n")
        _write(stage_a / "summary.md",
               "# rsf_ways stage A — stride footprint\n\n" + _stage_a_summary(stage_a_payload))
        _plot_stride(stage_a, arms_a)

    gate = run / "stage_b_reset_gate"
    arms_g: dict[str, dict] = {}
    gate_payload: dict | None = None
    for sub in find_subdirs(gate, ""):
        rows = read_csv(sub / "csv" / "rsf_reset_gate.csv")
        if not rows:
            rows = [parse_pt(line) for line in pt_lines_in(sub)]
        label, kind, _ = _arm_meta(sub, rows)
        arms_g[label] = {"kind": kind, "rows": rows}
        found = True
    if arms_g:
        gate_payload = gate_verdict(arms_g)
        _write(gate / "verdict.json", json.dumps(gate_payload, indent=2) + "\n")
        _write(gate / "summary.md",
               "# rsf_ways stage B — reset gate\n\n" + _gate_summary(gate_payload))

    scan = run / "stage_b_victim_scan"
    scan_rows: list[dict] = []
    scan_payload: dict | None = None
    for sub in find_subdirs(scan, ""):
        rows = read_csv(sub / "csv" / "rsf_victim_scan.csv")
        if not rows:
            rows = [parse_pt(line) for line in pt_lines_in(sub)]
        scan_rows.extend(rows)
        found = True
    if scan_rows:
        scan_payload = victim_scan_verdict(scan_rows)
        _write(scan / "verdict.json", json.dumps(scan_payload, indent=2) + "\n")
        _write(scan / "summary.md",
               "# rsf_ways stage B — single-victim scan\n\n" + _gate_summary(scan_payload))

    attack = run / "stage_b_attack"
    arms_atk: dict[str, dict] = {}
    attack_payload: dict | None = None
    for sub in find_subdirs(attack, ""):
        rows = read_csv(sub / "csv" / "rsf_attack.csv")
        if not rows:
            rows = [parse_pt(line) for line in pt_lines_in(sub)]
        label, kind, _ = _arm_meta(sub, rows)
        arms_atk[label] = {"kind": kind, "rows": rows}
        found = True
    if arms_atk:
        attack_payload = attack_verdict(arms_atk)
        _write(attack / "verdict.json", json.dumps(attack_payload, indent=2) + "\n")
        _write(attack / "summary.md",
               "# rsf_ways stage B — fixed attack\n\n" + _gate_summary(attack_payload))

    conflict = run / "stage_b_conflict"
    conflict_payload: dict | None = None
    conflict_rows: list[dict] = []
    for sub in find_subdirs(conflict, ""):
        rows = read_csv(sub / "csv" / "rsf_conflict_targets.csv")
        if not rows:
            rows = [parse_pt(line) for line in pt_lines_in(sub)
                    if "verdict=" in line]
        conflict_rows.extend(rows)
        found = True
    if conflict_rows:
        conflict_payload = conflict_verdict(conflict_rows)
        _write(conflict / "verdict.json", json.dumps(conflict_payload, indent=2) + "\n")
        _write(conflict / "summary.md",
               "# rsf_ways stage B — conflict search + shrink\n\n" + _gate_summary(conflict_payload))
    elif (conflict / "verdict.json").is_file():
        try:
            conflict_payload = json.loads((conflict / "verdict.json").read_text())
            found = True
        except (OSError, ValueError):
            conflict_payload = None

    if not found:
        print(f"no stage_a_stride / stage_b_reset_gate / stage_b_victim_scan / "
              f"stage_b_attack / stage_b_conflict content under {run}")
        return 1

    # the suite verdict: stage_b_conflict (the direct-way result) wins when it
    # exists; otherwise map the stage verdicts (§6).
    if conflict_payload is not None:
        suite_verdict = str(conflict_payload.get("verdict", "inconclusive"))
    else:
        suite_verdict = suite_of(
            stage_a_payload["verdict"] if stage_a_payload else None,
            gate_payload["verdict"] if gate_payload else None,
            scan_payload["verdict"] if scan_payload else None,
            attack_payload["verdict"] if attack_payload else None)
    suite = {"suite": "rsf_ways", "verdict": suite_verdict,
             "stage_a": stage_a_payload,
             "reset_gate": gate_payload,
             "victim_scan": scan_payload,
             "attack": attack_payload,
             "conflict": conflict_payload,
             "notes": ([f"stage A: {stage_a_payload['verdict']}"]
                       if stage_a_payload else []) +
                      ([f"batch reset gate: {gate_payload['verdict']}"]
                       if gate_payload else []) +
                      ([f"victim scan: {scan_payload['verdict']}"]
                       if scan_payload else []) +
                      ([f"attack: {attack_payload['verdict']}"]
                       if attack_payload else []) +
                      (["stage B conflict search not yet run — its verdict "
                        "would supersede this one"]
                       if conflict_payload is None and attack_payload is not None
                       and attack_payload["verdict"] == "attack_gate_passed" else [])}
    _write(run / "verdict.json", json.dumps(suite, indent=2) + "\n")
    lines = ["# rsf_ways — summary\n", f"\n- verdict: **{suite_verdict}**"]
    if stage_a_payload:
        lines.append(f"\n## stage A ({stage_a_payload['verdict']})\n\n"
                     + _stage_a_summary(stage_a_payload))
    if gate_payload:
        lines.append(f"\n## batch reset gate ({gate_payload['verdict']})\n\n"
                     + _gate_summary(gate_payload))
    if scan_payload:
        lines.append(f"\n## victim scan ({scan_payload['verdict']})\n\n"
                     + _gate_summary(scan_payload))
    if attack_payload:
        lines.append(f"\n## attack ({attack_payload['verdict']})\n\n"
                     + _gate_summary(attack_payload))
    if conflict_payload:
        lines.append(f"\n## conflict ({conflict_payload['verdict']})\n\n"
                     + _gate_summary(conflict_payload))
    _write(run / "summary.md", "\n".join(lines))
    print(f"verdict: {suite_verdict}")
    return 0


def main(argv: list[str]) -> int:
    if len(argv) != 2:
        print(__doc__)
        return 2
    return analyze(Path(argv[1]))


if __name__ == "__main__":
    sys.exit(main(sys.argv))
