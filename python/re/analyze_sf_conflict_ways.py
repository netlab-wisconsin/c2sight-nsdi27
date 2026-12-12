#!/usr/bin/env python3
"""Analyze the sf-conflict-ways run (specs/local_sf_conflict_ways_probe.md §14).

Input: a run root $RUN holding one or more subdirs named sf_conflict_ways*
(each an exp_* --out-dir of `bin/re_cache_geom_probe --mode sf-conflict-ways`),
each with csv/sf_conflict_targets.csv:

    target_id,page_mode,pool_size,initial_order,initial_stride,initial_K,
    initial_evict_pct,final_N,final_evict_pct,minus1_evict_pct,
    empty_evict_pct,hot_ns,llc_ns,cold_ns,drop_threshold_ns,verdict

Per-target verdicts: ok | empty_noisy | candidate_construction_failed |
shrink_unstable | final_unstable | helper_l2_cap_exceeded | confounded |
aggregate_pressure_hit (the 16384..96 MiB aggregate ladder evicted the
victim after the per-set search failed; NO apparent-way claim) |
aggregate_capacity (the aggregate ladder hit, but the chunked shrink
stalled at a capacity-scale group — the eviction is capacity-driven, no
per-set way count; final_N carries the stalled size).

The suite verdict (spec §9), computed from the target rows:

    ok        at least 8 ok targets, modal_N above the confound floor, no
              helper-L2 cap violations, and >= 70 % of USABLE targets'
              final_N within modal_N +/- 1
    aggregate_pressure
              at least one aggregate_pressure_hit target and no ok targets:
              the per-set construction failed but aggregate SF pressure
              evicts the victim; the payload carries the first-K knee
              stats (ladder rungs only, not a fitted knee)
    aggregate_capacity
              at least one aggregate_capacity target and no ok targets:
              even the chunked shrink could not reduce the aggregate hit
              group below a capacity-scale size — the eviction is
              capacity-driven, no per-set way count is claimed
    confounded          modal_N <= confound_N (16: the L2 way count) or any
                        helper_l2_cap_exceeded target
    candidate_construction_failed
                        more than half the targets could not construct a
                        stable evicting group (construction failures +
                        helper-L2 cap targets)
    inconclusive        everything else (spread too wide, too few usable
                        targets, no rows)

"Usable" targets = a final measurement exists and minimality held
(verdict ok or confounded). modal_N is the modal of the OK targets'
final_N (smallest mode on ties). Only CSVs and PT lines are parsed, never
human tables. When the suite verdict is not `ok` the apparent ways are NOT
reported — modal_N still appears in the payload for the audit trail, with
a note saying it is not a claim.

The per-subdir verdict.json + summary.md are written per suite dir, and the
final payload is written at $RUN's top level (this run dir belongs to
sf_conflict_ways alone, like analyze_local_sf_cha_dist).

Usage:
    python3 python/re/analyze_sf_conflict_ways.py $RUN
"""
from __future__ import annotations

import json
import sys
from collections import Counter
from pathlib import Path

from re_common import append_subdir_summary, find_subdirs, read_csv

SUITE = "cache_geom"
MODE = "sf_conflict_ways"

# final_N <= 16 cannot be told apart from the holder's own 16-way L2
# (spec §9 "confound threshold"); mirrors FCW_CONFOUND_N in the C tool.
CONFOUND_N = 16

# the aggregate ladder's eviction bar and the line size (mirrors the C
# defaults --evict-threshold-pct and LINE)
AGG_EVICT_BAR = 90.0
LINE_BYTES = 64

TARGET_VERDICTS = (
    "ok",
    "empty_noisy",
    "candidate_construction_failed",
    "shrink_unstable",
    "final_unstable",
    "helper_l2_cap_exceeded",
    "confounded",
    "aggregate_pressure_hit",
    "aggregate_capacity",
)


# ---------------------------------------------------------------------------
# pure statistics (unit-testable on synthetic rows)
# ---------------------------------------------------------------------------


def modal_of(vals: list[int]) -> int | None:
    """The modal value; ties break toward the SMALLEST value (the same rule
    the C tool's suite line uses, so both stay in lockstep)."""
    if not vals:
        return None
    return min(Counter(vals).most_common(), key=lambda p: (-p[1], p[0]))[0]


def confound_n_for(rows: list[dict], default: int = CONFOUND_N) -> int:
    """0 for a pure llc candidate-state campaign: the victim holds no
    private copy (cldemoted), so a final N <= 16 is the LLC answer, not a
    16-way-L2 confound. The default applies to sf/mixed campaigns."""
    if rows and all(r.get("candidate_state") == "llc" for r in rows):
        return 0
    return default


def candidate_state_of(rows: list[dict]) -> str:
    """'llc', 'sf', or 'mixed' over the rows' candidate_state column.
    A missing column reads as 'sf' — the column was added 2026-08-14 and
    everything written before it is an sf campaign."""
    states = {str(r.get("candidate_state") or "sf") for r in rows}
    if states == {"llc"}:
        return "llc"
    if states == {"sf"}:
        return "sf"
    return "mixed"


def usable_targets(rows: list[dict]) -> list[dict]:
    """Spec §9: a final measurement exists and minimality held — verdict
    ok or confounded (every other final verdict means the N is not a usable
    apparent-way estimate)."""
    return [r for r in rows
            if r.get("final_N", 0) and r.get("verdict") in ("ok", "confounded")]


def agg_targets(rows: list[dict]) -> list[dict]:
    """Targets that fell through to the aggregate ladder (verdict
    aggregate_pressure_hit): initial_K is the first ladder rung at full
    eviction, initial_evict_pct its eviction rate."""
    return [r for r in rows if r.get("verdict") == "aggregate_pressure_hit"]


def agg_knee_stats(rows: list[dict]) -> dict:
    """First-K eviction stats over the aggregate-pressure targets: the
    modal/min/max knee rung in lines and MiB, and the worst knee eviction
    rate. Empty dict when there are no aggregate targets."""
    aggs = agg_targets(rows)
    if not aggs:
        return {}
    ks = [int(r["initial_K"]) for r in aggs if r.get("initial_K")]
    if not ks:
        return {}
    return {
        "aggregate_pressure_targets": len(aggs),
        "agg_knee_K_modal": modal_of(ks),
        "agg_knee_K_min": min(ks),
        "agg_knee_K_max": max(ks),
        "agg_knee_MiB_modal": round(modal_of(ks) * LINE_BYTES / 2 ** 20, 1),
        "agg_knee_MiB_min": round(min(ks) * LINE_BYTES / 2 ** 20, 1),
        "agg_knee_MiB_max": round(max(ks) * LINE_BYTES / 2 ** 20, 1),
        "agg_evict_pct_min": min(
            float(r.get("initial_evict_pct", 0.0) or 0.0) for r in aggs),
    }


def agg_stride_knees(attempt_rows: list[dict]) -> dict[int, dict]:
    """Per-stride summary of the aggregate ladder rows
    (phase == "initial_large" in csv/sf_conflict_attempts.csv): for each
    stride, the first K rung at >= AGG_EVICT_BAR eviction and the
    final-rung rate. {stride: {"knee_K", "max_K", "max_K_pct"}}."""
    per: dict[int, dict[int, float]] = {}
    for r in attempt_rows:
        if r.get("phase") != "initial_large":
            continue
        try:
            s, K, p = int(r["stride"]), int(r["K"]), float(r["evict_pct"])
        except (KeyError, ValueError):
            continue
        per.setdefault(s, {})[K] = p
    out = {}
    for s, d in per.items():
        hits = [K for K, p in d.items() if p >= AGG_EVICT_BAR]
        out[s] = {
            "knee_K": min(hits) if hits else None,
            "max_K": max(d),
            "max_K_pct": d[max(d)],
        }
    return out


def agg_stride_table_text(knees: dict[int, dict]) -> str:
    """The markdown per-stride knee table for the summary, or ""."""
    if not knees:
        return ""
    lines = [
        "",
        f"aggregate ladder per stride (first rung >= {AGG_EVICT_BAR:.0f} % "
        "eviction, and the final-rung rate):",
        "",
        "| stride | knee_K | knee MiB | final K | final evict % |",
        "|---|--:|--:|--:|--:|",
    ]
    for s in sorted(knees):
        e = knees[s]
        knee = e["knee_K"]
        lines.append(
            f"| {s} | {knee if knee is not None else '—'} | "
            f"{round(knee * LINE_BYTES / 2 ** 20, 1) if knee is not None else '—'} | "
            f"{e['max_K']} | {e['max_K_pct']:.0f} |")
    max_top = max(e["max_K"] for e in knees.values())
    if any(e["max_K"] < max_top for e in knees.values()):
        lines.append("")
        lines.append("(strides whose final K stops below the top rung ran out "
                     "of the 1 GiB backing page — addressable lines = "
                     "2^24 / stride; large-stride rows are geometry-limited, "
                     "not a physics result)")
    return "\n".join(lines) + "\n"


def suite_verdict(rows: list[dict], confound_n: int = CONFOUND_N) -> dict:
    """The spec §9 suite verdict over the per-target rows.

    Returns the payload dict (suite/mode/verdict/modal_N/... counts/notes).
    """
    total = len(rows)
    counts = Counter(str(r.get("verdict", "?")) for r in rows)
    usable = usable_targets(rows)
    ok_ns = [int(r["final_N"]) for r in rows if r.get("verdict") == "ok"]
    modal = modal_of(ok_ns)
    helper_cap = counts.get("helper_l2_cap_exceeded", 0)
    agg = counts.get("aggregate_pressure_hit", 0)
    agg_cap = counts.get("aggregate_capacity", 0)
    nmin = min(int(r["final_N"]) for r in usable) if usable else None
    nmax = max(int(r["final_N"]) for r in usable) if usable else None
    within = (sum(1 for r in usable
                  if modal is not None and abs(int(r["final_N"]) - modal) <= 1)
              if usable else 0)
    spread_pct = (100.0 * within / len(usable)) if usable else 0.0

    if (counts.get("ok", 0) >= 8 and usable and modal is not None
            and modal > confound_n and helper_cap == 0 and spread_pct >= 70.0):
        verdict = "ok"
    elif agg > 0 and counts.get("ok", 0) == 0:
        verdict = "aggregate_pressure"
    elif agg_cap > 0 and counts.get("ok", 0) == 0:
        verdict = "aggregate_capacity"
    elif (modal is not None and modal <= confound_n) or helper_cap > 0:
        verdict = "confounded"
    elif (counts.get("candidate_construction_failed", 0) + helper_cap
          > total / 2):
        verdict = "candidate_construction_failed"
    else:
        verdict = "inconclusive"

    notes: list[str] = [
        "1-minimal conflict groups; not a PA hash derivation",
        "apparent ways only",
    ]
    if verdict not in ("ok",):
        notes.append(f"apparent ways NOT reported (suite verdict {verdict})")
    if verdict == "aggregate_pressure":
        notes.append("per-set 1-minimal construction failed up to 16384; "
                     "aggregate SF pressure evicts the victim — this is NOT "
                     "an apparent-way count")
        notes.append("knee K = the first LADDER RUNG at the eviction bar, "
                     "not a fitted knee")
    if verdict == "aggregate_capacity":
        notes.append("the aggregate ladder hit, but the chunked shrink "
                     "stalled at a capacity-scale group — the eviction is "
                     "capacity-driven, no per-set way count is claimed")
    if agg > 0 and verdict != "aggregate_pressure":
        notes.append(f"{agg} aggregate_pressure_hit target(s) excluded from "
                     f"the apparent-way analysis")
    agg_ok = [r for r in rows
              if r.get("verdict") in ("ok", "confounded")
              and r.get("initial_order") == "stride_addr_aggregate"]
    if agg_ok:
        notes.append(f"{len(agg_ok)} usable target(s) were reduced from the "
                     f"aggregate ladder (uncapped start) — apparent ways "
                     f"from an aggregate start, same L2-confound caveats")
    if helper_cap:
        notes.append(f"{helper_cap} target(s) exceeded the helper L2 caps "
                     f"(12 per suspected set / 1.5 MiB per helper) — "
                     f"the measurement is L2-confounded")
    if verdict == "ok":
        notes.append(f"{within}/{len(usable)} usable targets within "
                     f"modal_N +/- 1 ({spread_pct:.0f} %)")
    if modal is not None and modal <= confound_n and total:
        notes.append(f"modal_N {modal} sits at or below the {confound_n}-way "
                     f"L2 confound floor")

    return {
        "suite": SUITE,
        "mode": MODE,
        "verdict": verdict,
        "modal_N": modal,
        "N_min": nmin,
        "N_max": nmax,
        "ok_targets": counts.get("ok", 0),
        "total_targets": total,
        "candidate_failed_targets": counts.get("candidate_construction_failed", 0),
        "empty_noisy_targets": counts.get("empty_noisy", 0),
        "shrink_unstable_targets": counts.get("shrink_unstable", 0),
        "final_unstable_targets": counts.get("final_unstable", 0),
        "helper_l2_cap_targets": helper_cap,
        "confounded_targets": counts.get("confounded", 0),
        "aggregate_capacity_targets": agg_cap,
        **agg_knee_stats(rows),
        "notes": notes,
    }


def _summary_text(payload: dict) -> str:
    lines = [f"- verdict: **{payload['verdict']}**"]
    m = payload.get("modal_N")
    if m is not None:
        lines.append(f"- modal_N: {m} (N_min={payload.get('N_min')}, "
                     f"N_max={payload.get('N_max')})")
    lines.append(f"- ok targets: {payload['ok_targets']} / "
                 f"{payload['total_targets']}")
    if payload.get("candidate_state"):
        lines.append(f"- candidate state: {payload['candidate_state']}")
    if payload.get("aggregate_pressure_targets"):
        lines.append(
            f"- aggregate-pressure targets: "
            f"{payload['aggregate_pressure_targets']} / "
            f"{payload['total_targets']}  (knee K_modal="
            f"{payload['agg_knee_K_modal']} = "
            f"{payload['agg_knee_MiB_modal']} MiB, range "
            f"{payload['agg_knee_MiB_min']}–{payload['agg_knee_MiB_max']} "
            f"MiB; worst knee evict {payload['agg_evict_pct_min']:.0f} %)")
    for key, label in (
        ("candidate_failed_targets", "construction failures"),
        ("helper_l2_cap_targets", "helper L2 cap"),
        ("empty_noisy_targets", "empty-noisy"),
        ("shrink_unstable_targets", "shrink-unstable"),
        ("final_unstable_targets", "final-unstable"),
        ("confounded_targets", "confounded"),
        ("aggregate_capacity_targets", "aggregate-capacity (no small core)"),
    ):
        n = payload.get(key, 0)
        if n:
            lines.append(f"- {label}: {n}")
    for note in payload.get("notes", []) or []:
        lines.append(f"- {note}")
    return "\n".join(lines) + "\n"


def _write(path: Path, text: str) -> None:
    with open(path, "w") as f:
        f.write(text)


# ---------------------------------------------------------------------------
# driver
# ---------------------------------------------------------------------------


def main(argv: list[str]) -> int:
    if len(argv) != 1:
        print(f"usage: {sys.argv[0]} $RUN", file=sys.stderr)
        return 1
    run = Path(argv[0])
    if not run.is_dir():
        print(f"no such run dir: {run}", file=sys.stderr)
        return 1

    subdirs = find_subdirs(run, "sf_conflict_ways")
    if not subdirs and (run / "csv" / "sf_conflict_targets.csv").is_file():
        subdirs = [run]   # $RUN is itself a suite --out-dir
    if not subdirs:
        print(f"no sf_conflict_ways* subdirs (with csv) under {run}",
              file=sys.stderr)
        return 1

    all_rows: list[dict] = []
    all_attempts: list[dict] = []
    for sub in subdirs:
        rows = read_csv(sub / "csv" / "sf_conflict_targets.csv")
        if not rows:
            print(f"warn: no target rows in {sub}", file=sys.stderr)
        payload = suite_verdict(rows, confound_n=confound_n_for(rows))
        payload["candidate_state"] = candidate_state_of(rows)
        attempts = read_csv(sub / "csv" / "sf_conflict_attempts.csv")
        stride_text = agg_stride_table_text(agg_stride_knees(attempts))
        if sub != run:
            _write(sub / "verdict.json", json.dumps(payload, indent=2) + "\n")
            append_subdir_summary(sub, _summary_text(payload) + stride_text)
        all_rows.extend(rows)
        all_attempts.extend(attempts)

    # the top level belongs to sf_conflict_ways alone (cha_dist style)
    payload = suite_verdict(all_rows, confound_n=confound_n_for(all_rows))
    payload["candidate_state"] = candidate_state_of(all_rows)
    _write(run / "verdict.json", json.dumps(payload, indent=2) + "\n")
    _write(run / "summary.md",
           "# sf_conflict_ways — summary\n\n" + _summary_text(payload)
           + agg_stride_table_text(agg_stride_knees(all_attempts)))
    print(f"verdict: {payload['verdict']}  modal_N={payload['modal_N']}  "
          f"ok {payload['ok_targets']}/{payload['total_targets']}")
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
