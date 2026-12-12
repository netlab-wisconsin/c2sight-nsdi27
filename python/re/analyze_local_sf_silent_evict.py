#!/usr/bin/env python3
"""Analyze the local-SF silent-eviction readout runs
(doc/writing/appendix/bg_spr_coherence/re_tests/specs/local_sf_silent_evict_readout.md).

Input: a run root $RUN with readout/ and calibration/ subdirs (one
--mode invocation's --out-dir each). Parses ONLY PT lines and CSVs.

The calibration gate (spec section 5) is a HARD requirement: the hT arm's
owner reread must stay on the private-hit rail (the seed genuinely holds
the victims), and at least one sT arm's reread must leave it (the thrash
genuinely evicts them). Without a passing gate no readout verdict is
issued — a readout cannot prove "silently evicted" from its own numbers.

The readout verdict (spec section 10) is decided per thrash size; the
smallest passing thrash size with a decidable verdict wins:

  - lazy_stale_entry: hT SF_E clearly above uT, sT SF_E near hT, sT
    latency closer to uT than to hT, cL SF_E near uT;
  - eager_cleanup:    same controls, but sT SF_E near uT;
  - calibration_failed / inconclusive otherwise.

Only PT lines and CSVs are parsed — no human tables.

Usage:
    python3 python/re/analyze_local_sf_silent_evict.py $RUN
"""
from __future__ import annotations

import sys
from pathlib import Path

from re_common import (append_subdir_summary, find_subdirs, parse_pt,
                       pt_lines_in, read_csv, write_verdict)

SUITE = "local_sf"
MODE = "silent_evict_readout"

CAL_HIT_MAX = 20.0   # sT owner reread must drop below this private-hit %
CAL_HT_HIT_MIN = 80.0  # the hT positive control must hold above this
SF_E_HT_MIN = 0.5      # hT SF_E/line must reach this to be a real rail
SF_E_RATIO_HT = 3.0    # hT SF_E must be this many x uT to be "clearly above"
SF_EV_LINE_MAX = 0.05  # capacity-eviction guard: SF_EVICTION per probe line


def _mean(vals) -> float:
    vals = [float(v) for v in vals]
    return sum(vals) / len(vals) if vals else float("nan")


def _median(vals) -> float:
    vals = sorted(float(v) for v in vals)
    if not vals:
        return float("nan")
    n = len(vals)
    return vals[n // 2] if n % 2 else (vals[n // 2 - 1] + vals[n // 2]) / 2.0


def _rows_by(rows: list[dict], key: str) -> dict[str, list[dict]]:
    out: dict[str, list[dict]] = {}
    for r in rows:
        out.setdefault(str(r.get(key)), []).append(r)
    return out


def calibration_gate(cal_rows: list[dict]) -> dict:
    """The owner-reread gate (spec section 5). Pure: rows in, dict out."""
    by_cls = _rows_by(cal_rows, "class")
    ht = [r for r in by_cls.get("hT", [])]
    st_by_t = _rows_by(by_cls.get("sT", []), "thrash_mib")
    ht_hit = 100.0 - _mean(r.get("owner_drop_pct", 0.0) for r in ht) if ht else None
    sT_hit: dict[str, float] = {}
    for t, rows in sorted(st_by_t.items(), key=lambda kv: float(kv[0])):
        sT_hit[t] = 100.0 - _mean(r.get("owner_drop_pct", 0.0) for r in rows)
    valid = [t for t, hit in sT_hit.items() if hit <= CAL_HIT_MAX]
    passed = bool(ht) and ht_hit is not None and ht_hit >= CAL_HT_HIT_MIN and bool(valid)
    return {
        "hT_owner_private_hit_pct": None if ht_hit is None else round(ht_hit, 1),
        "sT_owner_private_hit_pct": {t: round(v, 1) for t, v in sT_hit.items()},
        "valid_thrash": valid,
        "passed": passed,
    }


def _probe_class_rows(probe_rows: list[dict], cls: str,
                      thrash: str | None = None) -> list[dict]:
    rows = [r for r in probe_rows if str(r.get("class")) == cls]
    if thrash is not None:
        rows = [r for r in rows if str(r.get("thrash_mib")) == thrash]
    return rows


def probe_aggregate(probe_rows: list[dict]) -> dict:
    """Per-class aggregates: sf_e per line, latency p50, refs, sf_eviction.

    uT/hT/cL rows are pooled across ALL thrash sizes (their construction
    does not depend on the thrash); sT rows are pooled too — the per-thrash
    verdicts select their own sT rows from the caller.
    """
    out: dict[str, dict] = {}
    for cls in ("uT", "hT", "sT", "cL"):
        rows = _probe_class_rows(probe_rows, cls)
        if not rows:
            out[cls] = {}
            continue
        out[cls] = {
            "n_rows": len(rows),
            "sf_e": _mean(r.get("sf_e", 0.0) for r in rows),
            "snoop_sent": _mean(r.get("snoop_sent", 0.0) for r in rows),
            "sf_eviction": _mean(r.get("sf_eviction", 0.0) for r in rows),
            "llc_victims": _mean(r.get("llc_victims", 0.0) for r in rows),
            "lat_p50": _median(r.get("lat_p50_ns", 0.0) for r in rows),
            "lat_p90": _median(r.get("lat_p90_ns", 0.0) for r in rows),
            "drop_pct": _mean(r.get("drop_pct", 0.0) for r in rows),
            "hot": _median(r.get("hot_ns", 0.0) for r in rows),
            "llc": _median(r.get("llc_ns", 0.0) for r in rows),
            "cold": _median(r.get("cold_ns", 0.0) for r in rows),
        }
    return out


def _decide_one(agg: dict, sT: dict, thrash: str) -> tuple[str, list[str]]:
    """Verdict for ONE thrash size. Returns (verdict, notes).

    Two rails, because the 2026-08-15 readout showed LLC_LOOKUP.SF_E alone
    cannot carry the verdict on this die (see the spec's blind spots + the
    run README): a fresh line's memory fill reads ~0.9 SF_E/line and a
    held-E read ~2.0, so SF_E separates uT from hT — but a STALE entry
    reads like uT on SF_E while SNOOPS_SENT shows the read still took the
    held-E path (no fill-insert snoop). The snoop rail (uT ~1.0 insert-
    snoop/line, hT ~0) therefore decides "did the read find a live entry"
    independently of the SF_E counter.
    """
    notes: list[str] = []
    uT, hT, cL = agg.get("uT", {}), agg.get("hT", {}), agg.get("cL", {})
    if not all((uT, hT, sT, cL)):
        return "inconclusive", ["missing probe rows"]

    sf_u, sf_h, sf_s, sf_c = uT["sf_e"], hT["sf_e"], sT["sf_e"], cL["sf_e"]
    sn_u, sn_h, sn_s, sn_c = (uT["snoop_sent"], hT["snoop_sent"],
                              sT["snoop_sent"], cL["snoop_sent"])
    lat_u, lat_h, lat_s = uT["lat_p50"], hT["lat_p50"], sT["lat_p50"]

    # positive control: hT must rail above uT on SF_E, and the two classes
    # must separate on the snoop rail too (held = no insert, fill = insert)
    if sf_h < SF_E_HT_MIN or sf_h < sf_u + 0.5:
        return "inconclusive", [
            f"hT SF_E/line {sf_h:.3f} is not clearly above uT {sf_u:.3f} — "
            "the positive control did not rail (shutter? event encoding?)"]
    if sn_u < sn_h + 0.5:
        return "inconclusive", [
            f"snoop rail does not separate: uT {sn_u:.3f} vs hT {sn_h:.3f} "
            "insert-snoops/line — the fill/held discrimination has no rail"]

    # capacity guard: SF_EVICTION during the window fakes eager cleanup
    if sT.get("sf_eviction", 0.0) > SF_EV_LINE_MAX:
        notes.append(
            f"sT window shows {sT['sf_eviction']:.3f} SF_EVICTION/line — "
            "capacity evictions inside the window fake an eager signal")

    # latency rail (spec section 7): sT must sit closer to uT than to hT
    if abs(lat_h - lat_u) >= max(15.0, 0.15 * lat_u):
        lat_near_uT = abs(lat_s - lat_u) < abs(lat_s - lat_h)
        if not lat_near_uT:
            notes.append(
                f"sT latency {lat_s:.0f} ns tracks hT {lat_h:.0f} ns rather "
                f"than uT {lat_u:.0f} ns — victim not evicted, or the rails "
                "do not separate; try a larger thrash size")
    else:
        lat_near_uT = False
        notes.append(
            f"latency rails do not separate (uT {lat_u:.0f} vs hT {lat_h:.0f}"
            " ns) — the latency axis cannot corroborate the counters")

    # the cL controls must read like uT on BOTH rails
    cL_snp_clean = abs(sn_c - sn_u) <= 0.25
    cL_sf_clean = abs(sf_c - sf_u) <= 0.25
    if not cL_snp_clean or not cL_sf_clean:
        notes.append(
            f"cL control: snoop {sn_c:.3f} vs uT {sn_u:.3f}, sf_e {sf_c:.3f} "
            f"vs uT {sf_u:.3f} — the CLFLUSH control is not clean on one or "
            "both rails, so no strong lifecycle conclusion")

    # the snoop rail: fraction of sT reads that took the fresh-insert path
    ins = (sn_s / sn_u) if sn_u > 0.01 else None
    if ins is not None:
        notes.append(
            f"snoop rail: {100 * ins:.0f} % of sT reads took the fresh-"
            f"insert path (uT {sn_u:.2f}, hT {sn_h:.2f} insert-snoops/line)")

    sf_lazy = sf_s >= sf_h - 0.25          # sT SF_E tracks hT (spec's lazy test)
    sf_eager = sf_s <= sf_u + 0.25         # sT SF_E tracks uT (spec's eager test)

    if ins is not None and ins <= 0.5 and sf_lazy and lat_near_uT \
            and cL_snp_clean and cL_sf_clean:
        return "lazy_stale_entry", notes + [
            "both rails agree: most sT reads hit a live SF entry and their "
            "SF_E readout tracks hT"]
    if ins is not None and ins >= 0.75 and sf_eager and lat_near_uT \
            and cL_snp_clean and cL_sf_clean:
        return "eager_cleanup", notes + [
            "both rails agree: most sT reads took the fresh-insert path "
            "(entry gone) and their SF_E readout tracks uT"]
    if ins is not None and ins <= 0.5:
        return "inconclusive", notes + [
            f"rails conflict: {100 * ins:.0f} % of sT reads hit a live entry "
            "(the owner snoop fired, no data — the lazy-stale signature), "
            "but the SF_E readout tracks uT instead of hT — on this die the "
            "stale entry does not count SF_E the way a held entry does"]
    if ins is not None and ins >= 0.75 and sf_eager:
        return "inconclusive", notes + [
            "sT tracks uT on both rails, but the gone fraction scales with "
            "the thrash size — consistent with construction-time SF capacity "
            "churn from the thrash walk (SF_EVICTION is outside the PMON "
            "window), which is indistinguishable from eager cleanup here"]
    return "inconclusive", notes + [
        f"sT sits between the rails (sf_e {sf_s:.3f} vs uT {sf_u:.3f} / "
        f"hT {sf_h:.3f})"]


def silent_evict_verdict(cal_rows: list[dict], probe_rows: list[dict]) -> dict:
    """The full payload (spec section 10). Pure: CSVs in, payload out."""
    gate = calibration_gate(cal_rows)
    if not gate["passed"]:
        notes = []
        if not cal_rows:
            notes.append("no calibration.csv — run --mode calibration first")
        else:
            if gate["hT_owner_private_hit_pct"] is None:
                notes.append("calibration.csv has no hT arm rows")
            elif gate["hT_owner_private_hit_pct"] < CAL_HT_HIT_MIN:
                notes.append(
                    "hT owner reread left the private-hit rail "
                    f"({gate['hT_owner_private_hit_pct']}% < "
                    f"{CAL_HT_HIT_MIN}%) — the seed does not hold the victims")
            if not gate["valid_thrash"]:
                notes.append(
                    "no thrash size dropped the owner reread off the private "
                    "rail (need <= %d%% hits)" % CAL_HIT_MAX)
        return {
            "suite": SUITE, "mode": MODE, "verdict": "calibration_failed",
            "thrash_mib": None, "calibration": {
                "hT_owner_private_hit_pct":
                    gate["hT_owner_private_hit_pct"],
                "sT_owner_private_hit_pct":
                    gate["sT_owner_private_hit_pct"],
            },
            "probe": {},
            "notes": notes,
        }

    agg = probe_aggregate(probe_rows)
    if not agg.get("uT", {}) or not agg.get("hT", {}):
        return {
            "suite": SUITE, "mode": MODE, "verdict": "inconclusive",
            "thrash_mib": None,
            "calibration": {
                "hT_owner_private_hit_pct": gate["hT_owner_private_hit_pct"],
                "sT_owner_private_hit_pct": gate["sT_owner_private_hit_pct"],
            },
            "probe": {}, "notes": ["no probe.csv rows (run --mode readout)"],
        }

    # per-thrash decisions, smallest passing thrash wins
    per_t: dict[str, tuple[str, list[str]]] = {}
    for t in gate["valid_thrash"]:
        st_rows = _probe_class_rows(probe_rows, "sT", thrash=t)
        if not st_rows:
            per_t[t] = ("inconclusive", ["no sT probe rows for this thrash"])
            continue
        sT = {
            "sf_e": _mean(r.get("sf_e", 0.0) for r in st_rows),
            "snoop_sent": _mean(r.get("snoop_sent", 0.0) for r in st_rows),
            "sf_eviction": _mean(r.get("sf_eviction", 0.0) for r in st_rows),
            "llc_victims": _mean(r.get("llc_victims", 0.0) for r in st_rows),
            "lat_p50": _median(r.get("lat_p50_ns", 0.0) for r in st_rows),
            "lat_p90": _median(r.get("lat_p90_ns", 0.0) for r in st_rows),
            "drop_pct": _mean(r.get("drop_pct", 0.0) for r in st_rows),
        }
        per_t[t] = _decide_one(agg, sT, t)

    decided = {t: v for t, (v, _n) in per_t.items()
               if v in ("lazy_stale_entry", "eager_cleanup")}
    chosen = None
    if decided:
        chosen = sorted(decided, key=float)[0]   # smallest valid thrash
    verdict = decided[chosen] if chosen else "inconclusive"

    # the probe payload quotes the CHOSEN thrash's sT numbers
    sT_quoted = {}
    if chosen is not None:
        st_rows = _probe_class_rows(probe_rows, "sT", thrash=chosen)
        sT_quoted = {
            "sf_e": _mean(r.get("sf_e", 0.0) for r in st_rows),
            "snoop_sent": _mean(r.get("snoop_sent", 0.0) for r in st_rows),
            "lat_p50": _median(r.get("lat_p50_ns", 0.0) for r in st_rows),
        }

    notes = [f"thrash_mib {t}: {v}" + (f" — {'; '.join(n)}" if n else "")
             for t, (v, n) in sorted(per_t.items(), key=lambda kv: float(kv[0]))]
    if not decided and per_t:
        notes.append(
            "no thrash size reached a decidable verdict — the per-thrash "
            "lines above carry the failing condition (spec section 7)")
    notes.append(
        f"probe refs: hot {agg['uT']['hot']:.0f} / llc {agg['uT']['llc']:.0f}"
        f" / cold {agg['uT']['cold']:.0f} ns")

    probe_payload: dict = {}
    for cls, key in (("uT", "uT"), ("hT", "hT"), ("cL", "cL")):
        if not agg.get(cls):
            continue
        probe_payload[f"{key}_sf_e_per_line"] = round(agg[cls]["sf_e"], 3)
        probe_payload[f"{key}_snoop_per_line"] = round(
            agg[cls]["snoop_sent"], 3)
        probe_payload[f"{key}_lat_p50_ns"] = round(agg[cls]["lat_p50"], 1)
    if sT_quoted:
        probe_payload["sT_sf_e_per_line"] = round(sT_quoted["sf_e"], 3)
        probe_payload["sT_snoop_per_line"] = round(sT_quoted["snoop_sent"], 3)
        probe_payload["sT_lat_p50_ns"] = round(sT_quoted["lat_p50"], 1)

    return {
        "suite": SUITE, "mode": MODE, "verdict": verdict,
        "thrash_mib": int(float(chosen)) if chosen is not None else None,
        "calibration": {
            "hT_owner_private_hit_pct": gate["hT_owner_private_hit_pct"],
            "sT_owner_private_hit_pct": gate["sT_owner_private_hit_pct"],
        },
        "probe": probe_payload,
        "notes": notes,
    }


def _fig_sf_e(run: Path, probe_rows: list[dict], payload: dict) -> None:
    try:
        import matplotlib
        matplotlib.use("Agg")
        import matplotlib.pyplot as plt
    except Exception:
        return
    figdir = run / "fig"
    figdir.mkdir(exist_ok=True)
    agg = probe_aggregate(probe_rows)
    cls_order = ["uT", "hT", "sT", "cL"]
    labels, vals = [], []
    for cls in cls_order:
        if not agg.get(cls):
            continue
        labels.append(cls)
        vals.append(agg[cls]["sf_e"])
    if not vals:
        return
    fig, (ax1, ax2) = plt.subplots(1, 2, figsize=(10, 3.6))
    bars = ax1.bar(range(len(labels)), vals, color="tab:blue", alpha=0.85)
    ax1.set_xticks(range(len(labels)))
    ax1.set_xticklabels(labels)
    ax1.set_ylabel("LLC_LOOKUP.SF_E per probe line")
    ax1.set_title("SF_E lookup per line by class")
    for b, v in zip(bars, vals):
        ax1.text(b.get_x() + b.get_width() / 2, v, f"{v:.2f}", ha="center",
                 va="bottom", fontsize=8)
    ax1.set_ylim(0, max(vals) * 1.35)
    vals2 = [agg[cls]["snoop_sent"] for cls in cls_order if agg.get(cls)]
    bars2 = ax2.bar(range(len(labels)), vals2, color="tab:orange", alpha=0.85)
    ax2.set_xticks(range(len(labels)))
    ax2.set_xticklabels(labels)
    ax2.set_ylabel("SNOOPS_SENT.ALL per probe line")
    ax2.set_title("insert-snoop per line by class")
    for b, v in zip(bars2, vals2):
        ax2.text(b.get_x() + b.get_width() / 2, v, f"{v:.2f}", ha="center",
                 va="bottom", fontsize=8)
    ax2.set_ylim(0, max(vals2) * 1.35)
    fig.tight_layout()
    fig.savefig(figdir / "local_sf_silent_evict_sf_e.png", dpi=150)
    plt.close(fig)


def _fig_latency(run: Path, probe_rows: list[dict]) -> None:
    try:
        import matplotlib
        matplotlib.use("Agg")
        import matplotlib.pyplot as plt
    except Exception:
        return
    figdir = run / "fig"
    figdir.mkdir(exist_ok=True)
    agg = probe_aggregate(probe_rows)
    cls_order = ["uT", "hT", "sT", "cL"]
    samples, labels = [], []
    for cls in cls_order:
        rows = _probe_class_rows(probe_rows, cls)
        if not rows:
            continue
        samples.append([float(r.get("lat_p50_ns", 0.0)) for r in rows])
        labels.append(cls)
    if not samples:
        return
    fig, ax = plt.subplots(figsize=(5.5, 3.6))
    ax.boxplot(samples, labels=labels, widths=0.5)
    if agg.get("uT"):
        for name, ls in (("hot", "--"), ("llc", "-."), ("cold", ":")):
            y = agg["uT"].get(name, 0.0)
            ax.axhline(y, color="gray", ls=ls, lw=0.8, alpha=0.7)
        ax.text(0.02, agg["uT"]["cold"] + 3, "probe refs: hot/llc/cold",
                fontsize=7, color="gray")
    ax.set_ylabel("probe read p50 (ns), per-rep distribution")
    ax.set_title("local-SF readout: probe latency by class")
    fig.tight_layout()
    fig.savefig(figdir / "local_sf_silent_evict_latency.png", dpi=150)
    plt.close(fig)


# ---------------------------------------------------------------------------
# file discovery + main
# ---------------------------------------------------------------------------


def _read_mode_csv(sub: Path, name: str) -> list[dict]:
    return read_csv(sub / "csv" / name)


def analyze(run: Path) -> dict:
    # EXACT subdir names only: one calibration/ + one readout/ per run.
    # (Probe/scratch dirs like cal_v256 must not pool into the gate.)
    subs = [p for p in run.iterdir()
            if p.is_dir() and p.name in ("calibration", "readout")]
    cal_rows: list[dict] = []
    probe_rows: list[dict] = []
    for sub in subs:
        if sub.name == "calibration":
            cal_rows += _read_mode_csv(sub, "calibration.csv")
        else:
            probe_rows += _read_mode_csv(sub, "probe.csv")

    payload = silent_evict_verdict(cal_rows, probe_rows)
    write_verdict(run, None, payload)

    for sub in subs:
        text = f"mode subdir parsed: {sub.name} "
        if sub.name.startswith("calibration"):
            text += f"({len(cal_rows)} calibration rows)"
        else:
            text += f"({len(probe_rows)} probe rows)"
        append_subdir_summary(sub, text)

    _fig_sf_e(run, probe_rows, payload)
    _fig_latency(run, probe_rows)
    return payload


def main() -> int:
    if len(sys.argv) < 2:
        print("usage: analyze_local_sf_silent_evict.py $RUN", file=sys.stderr)
        return 2
    run = Path(sys.argv[1])
    if not run.is_dir():
        print(f"not a directory: {run}", file=sys.stderr)
        return 2
    payload = analyze(run)
    print(f"verdict: {payload['verdict']} "
          f"(thrash_mib={payload.get('thrash_mib')})")
    for n in payload.get("notes", []):
        print(f"  - {n}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
