#!/usr/bin/env python3
"""
device_bw_lat admission split -- run directories -> adm_split.csv + adm_verdict.md.

Design: doc/specs/done/2026-08-21-device-bw-lat-admission-split-ds.zh.md (§2 terms,
§5 gates, §6 verdict rules, §7 frozen columns).

Per valid cell row (probe columns, all from ONE end-of-batch BSTAT snapshot):

    adm_wait_ns      = p1_ar_stall   / p1_ar_fire_bat * 2.5   the victim's AR
                                                               admission wait
    lat_bat_mean_ns  = bat_cycles    / p1_ar_fire_bat * 2.5   same frame
    post_adm_ns      = lat_bat_mean_ns - adm_wait_ns
    adm_share        = p1_ar_stall   / p1_ar_valid
    p0_ar_stall_share= p0_ar_stall   / p0_ar_valid  (0 when the stream is off)

A row is dropped when valid != 1, adm_identity_ok != 1 (p1_ar_valid must equal
p1_ar_stall + p1_ar_fire_bat exactly -- AXI leaves no third kind of valid
cycle) or p1_ar_fire_bat == 0.  Dropped-for-identity rows are COUNTED per
cell (n_identity_bad): one is a glitch, all of them is a wrong BSTAT slot.

This script re-derives nothing the probe already judged: `valid` is the
probe's verdict.  lat_p50_ns (kept-window median) is carried through for the
ds §5 G-C reconciliation but is NOT used in post_adm_ns, which must stay in
the whole-batch frame with adm_wait_ns (ds §10 blind spot 1).
"""
import argparse
import csv
import json
import pathlib
import statistics
import sys

NS_PER_CYCLE = 2.5

SUMMARY_COLS = [
    "row", "stream_hint", "victim_hint", "kind", "rate_mops_target",
    "n_valid", "n_identity_bad",
    "achieved_mops_median",
    "lat_p50_ns_median", "lat_bat_mean_ns_median",
    "adm_wait_ns_median", "adm_wait_ns_min", "adm_wait_ns_max",
    "post_adm_ns_median", "adm_share_median",
    "rd_inflight_max_median", "p0_ar_stall_share_median",
]

# ds §6, made numeric (plan Task 4).
FLAT_FRAC = 0.25        # growth under 25 % of the solo value: nothing to split
DOOR_FRAC = 0.8         # >= this share of the growth at the AR door -> A
INSIDE_FRAC = 0.2       # <= this share -> B
DRAG_HI = 2.0           # lat(unpaced)/lat(off) >= -> dragged
DRAG_LO = 1.2           # <= -> not dragged


def _f(row, key, default=0.0):
    try:
        return float(row.get(key, default))
    except (TypeError, ValueError):
        return default


def derive(row):
    """One result.csv row -> derived dict, or None if the row is unusable."""
    if int(_f(row, "valid")) != 1 or int(_f(row, "adm_identity_ok")) != 1:
        return None
    fire = _f(row, "p1_ar_fire_bat")
    if fire <= 0:
        return None
    stall = _f(row, "p1_ar_stall")
    valid = _f(row, "p1_ar_valid")
    p0v = _f(row, "p0_ar_valid")
    adm = stall / fire * NS_PER_CYCLE
    lat = _f(row, "bat_cycles") / fire * NS_PER_CYCLE
    return {
        "adm_wait_ns": adm,
        "lat_bat_mean_ns": lat,
        "post_adm_ns": lat - adm,
        "adm_share": (stall / valid) if valid > 0 else 0.0,
        "p0_ar_stall_share": (_f(row, "p0_ar_stall") / p0v) if p0v > 0 else 0.0,
    }


def _argv_opt(argv, flag, default):
    for i, a in enumerate(argv):
        if a == flag and i + 1 < len(argv):
            return argv[i + 1]
        if a.startswith(flag + "="):
            return a.split("=", 1)[1]
    return default


def reduce_run(run_dir):
    run_dir = pathlib.Path(run_dir)
    man = json.loads((run_dir / "manifest.json").read_text())
    argv = man.get("argv", [])
    # The manifest's resolved `hint` (ds §7) beats re-parsing argv: it is
    # what the probe actually resolved `inherit`/defaults into.
    stream_hint = man.get("hint") or _argv_opt(argv, "--hint", "shared")
    with open(run_dir / "result.csv", newline="") as fh:
        reader = csv.DictReader(fh)
        if "adm_identity_ok" not in (reader.fieldnames or []):
            raise SystemExit(
                f"{run_dir}: pre-admission-split schema (no adm_identity_ok "
                "column) -- this script only reads runs taken with the "
                "2026-08-21 probe")
        rows = list(reader)
    by_rate = {}
    for r in rows:
        by_rate.setdefault(_f(r, "rate_mops_target"), []).append(r)
    out = []
    for rate in sorted(by_rate):
        grp = by_rate[rate]
        derived = [(r, derive(r)) for r in grp]
        kept = [(r, d) for r, d in derived if d is not None]
        n_bad = sum(1 for r in grp
                    if int(_f(r, "valid")) == 1 and int(_f(r, "adm_identity_ok")) != 1)
        victim_hint = grp[0].get("victim_hint", stream_hint)
        cell = {
            "row": grp[0]["row"], "stream_hint": stream_hint,
            "victim_hint": victim_hint,
            "kind": "same" if victim_hint == stream_hint else "cross",
            "rate_mops_target": rate,
            "n_valid": len(kept), "n_identity_bad": n_bad,
        }
        # ds §5.2 G-A': slot/frame sanity WARNs, from the kept rows' raw
        # columns.  These catch a wrong BSTAT slot that the G-A identity
        # (VALID == STALL + FIRE) cannot: the identity holds for every port
        # and channel, so reading port 0's slot instead of port 1's still
        # passes it.
        warns = []
        is_off = (rate == -1.0)
        if is_off:
            for r, _ in kept:
                p0v, p1v = _f(r, "p0_ar_valid"), _f(r, "p1_ar_valid")
                if not (p0v == 0 and p1v > 0):
                    warns.append(
                        f"WARN slot: off cell has p0_ar_valid={p0v:.0f} "
                        f"p1_ar_valid={p1v:.0f} (expected stream idle, "
                        "victim firing)")
                    break
        for r, _ in kept:
            fire_bat = _f(r, "p1_ar_fire_bat")
            fire_kept = _f(r, "p1_ar_fire")
            if fire_bat < fire_kept:
                warns.append(
                    f"WARN frame: p1_ar_fire_bat {fire_bat:.0f} < "
                    f"kept-window p1_ar_fire {fire_kept:.0f}")
                break
        if not kept:
            for c in SUMMARY_COLS:
                cell.setdefault(c, float("nan"))
            cell["warns"] = warns
            out.append(cell)
            continue
        med = statistics.median
        cell.update({
            "achieved_mops_median": med(_f(r, "achieved_mops") for r, _ in kept),
            "lat_p50_ns_median": med(_f(r, "lat_p50_ns") for r, _ in kept),
            "lat_bat_mean_ns_median": med(d["lat_bat_mean_ns"] for _, d in kept),
            "adm_wait_ns_median": med(d["adm_wait_ns"] for _, d in kept),
            "adm_wait_ns_min": min(d["adm_wait_ns"] for _, d in kept),
            "adm_wait_ns_max": max(d["adm_wait_ns"] for _, d in kept),
            "post_adm_ns_median": med(d["post_adm_ns"] for _, d in kept),
            "adm_share_median": med(d["adm_share"] for _, d in kept),
            "rd_inflight_max_median": med(_f(r, "rd_inflight_max") for r, _ in kept),
            "p0_ar_stall_share_median": med(d["p0_ar_stall_share"] for _, d in kept),
        })
        if is_off:
            lbm = cell["lat_bat_mean_ns_median"]
            lp50 = cell["lat_p50_ns_median"]
            ratio = (lbm / lp50) if lp50 else float("inf")
            if not (0.5 <= ratio <= 2):
                warns.append(f"WARN frame: lat_bat_mean/lat_p50 = {ratio:.3f}")
        cell["warns"] = warns
        out.append(cell)
    return out


def verdict(cells):
    """ds §6: one line per (row, stream_hint, victim_hint), from its `off`
    (rate -1) and unpaced (rate 0) cells."""
    combos = {}
    dup_msgs = {}
    for c in cells:
        key = (c["row"], c["stream_hint"], c["victim_hint"])
        rate = c["rate_mops_target"]
        d = combos.setdefault(key, {})
        if rate in d:
            # ds §7: a combo run twice (re-covering the same corner) is not
            # silently absorbed -- the last cell wins the numbers, but the
            # verdict row says so.
            row, s, v = key
            dup_msgs.setdefault(key, []).append(
                f"WARN duplicate: {row} {s}/{v} rate {rate} appears in "
                "more than one run -- last one wins")
        d[rate] = c
    out = []
    for (row, s, v), by_rate in sorted(combos.items()):
        dup_flag = "; ".join(dup_msgs.get((row, s, v), []))
        off, unp = by_rate.get(-1.0), by_rate.get(0.0)
        if off is None or unp is None:
            continue
        n_off, n_unp = off.get("n_valid", 0), unp.get("n_valid", 0)
        if n_off == 0 or n_unp == 0:
            # ds §5.2 G-A: an identity failure halts analysis, it is not
            # absorbed into a confident-looking C/dragged verdict on NaNs.
            out.append({
                "row": row, "stream_hint": s, "victim_hint": v,
                "kind": "same" if s == v else "cross",
                "lat_off_ns": float("nan"), "lat_unpaced_ns": float("nan"),
                "delta_ns": float("nan"),
                "adm_wait_unpaced_ns": float("nan"),
                "post_adm_growth_ns": float("nan"),
                "q1_label": "no_data", "drag_ratio": float("nan"),
                "q2_label": "no_data",
                "n_valid_off": n_off, "n_valid_unpaced": n_unp,
                "flag": dup_flag,
            })
            continue
        l0, l1 = off["lat_bat_mean_ns_median"], unp["lat_bat_mean_ns_median"]
        delta = l1 - l0
        adm = unp["adm_wait_ns_median"]
        post_growth = unp["post_adm_ns_median"] - off["post_adm_ns_median"]
        frac = (adm / delta) if delta != 0 else float("inf")
        if delta < FLAT_FRAC * l0:
            q1 = "flat"
        else:
            q1 = "A" if frac >= DOOR_FRAC else "B" if frac <= INSIDE_FRAC else "C"
        ratio = l1 / l0 if l0 > 0 else float("inf")
        q2 = ("dragged" if ratio >= DRAG_HI else
              "not_dragged" if ratio <= DRAG_LO else "ambiguous")
        # ds §7: adm_wait cannot legitimately exceed the total growth --
        # frac > 1.2 or a negative post_adm growth means label A (if it was
        # even reached) is self-contradictory, so flag it instead of
        # printing a quiet A.
        if post_growth < 0 or frac > 1.2:
            a_flag = (
                f"FLAG: adm_wait exceeds the total growth (frac={frac:.2f}, "
                f"post_adm growth={post_growth:.1f} ns) -- label A is "
                "self-contradictory")
        else:
            a_flag = ""
        flag = "; ".join(x for x in (dup_flag, a_flag) if x)
        out.append({
            "row": row, "stream_hint": s, "victim_hint": v,
            "kind": "same" if s == v else "cross",
            "lat_off_ns": l0, "lat_unpaced_ns": l1, "delta_ns": delta,
            "adm_wait_unpaced_ns": adm, "post_adm_growth_ns": post_growth,
            "q1_label": q1, "drag_ratio": ratio, "q2_label": q2,
            "n_valid_off": n_off, "n_valid_unpaced": n_unp,
            "flag": flag,
        })
    return out


def _write_md(path, verdicts, runs, cells):
    lines = ["# Admission split — verdict (ds 2026-08-21 §6)", "",
             "Runs:", *[f"- `{r}`" for r in runs], "",
             "| row | stream / victim | kind | n off | n unp | lat off (ns) | lat unpaced (ns) | Δ (ns) "
             "| adm_wait @unpaced (ns) | post_adm growth (ns) | Q1 | drag × | Q2 |",
             "|---|---|---|---:|---:|---:|---:|---:|---:|---:|---|---:|---|"]
    for v in verdicts:
        lines.append(
            f"| {v['row']} | {v['stream_hint']} / {v['victim_hint']} | {v['kind']} "
            f"| {v['n_valid_off']} | {v['n_valid_unpaced']} "
            f"| {v['lat_off_ns']:.1f} | {v['lat_unpaced_ns']:.1f} | {v['delta_ns']:.1f} "
            f"| {v['adm_wait_unpaced_ns']:.1f} | {v['post_adm_growth_ns']:.1f} "
            f"| {v['q1_label']} | {v['drag_ratio']:.2f} | {v['q2_label']} |")
    lines += ["", "Q1: A = at the AR door (adm_wait >= 80 % of Δ), B = inside "
              "(<= 20 %), C = both, flat = Δ < 25 % of the solo value.",
              "Q2: dragged = lat(unpaced)/lat(off) >= 2.0, not_dragged <= 1.2.",
              "no_data = one side of the pair has no valid, identity-clean rows "
              "(ds §5.2 G-A) -- fix the run before reading anything else on "
              "that line."]
    # ds §5.2 G-A' / §7: the WARN (slot/frame sanity) and FLAG (self-
    # contradicting A, duplicate combo) lines, collected under one heading.
    lines += ["", "### Warnings", ""]
    warn_lines = []
    for c in cells:
        for w in c.get("warns", []):
            warn_lines.append(
                f"- `{c.get('_run_dir', c['row'])}` {c['row']} "
                f"{c['stream_hint']}/{c['victim_hint']} "
                f"rate={c['rate_mops_target']}: {w}")
    for v in verdicts:
        if v.get("flag"):
            warn_lines.append(
                f"- `{v['row']}` {v['stream_hint']}/{v['victim_hint']}: "
                f"{v['flag']}")
    lines += warn_lines if warn_lines else ["None"]
    path.write_text("\n".join(lines) + "\n")


def main(argv=None):
    ap = argparse.ArgumentParser(description=__doc__.split("\n")[1])
    ap.add_argument("runs", nargs="+")
    ap.add_argument("--out", required=True)
    a = ap.parse_args(argv)
    out = pathlib.Path(a.out)
    out.mkdir(parents=True, exist_ok=True)
    cells = []
    for r in a.runs:
        for c in reduce_run(r):
            c["_run_dir"] = str(r)
            cells.append(c)
    with open(out / "adm_split.csv", "w", newline="") as fh:
        w = csv.DictWriter(fh, fieldnames=SUMMARY_COLS, extrasaction="ignore")
        w.writeheader()
        w.writerows(cells)
    vs = verdict(cells)
    _write_md(out / "adm_verdict.md", vs, a.runs, cells)
    for c in cells:
        for w in c.get("warns", []):
            print(f"{c['_run_dir']} {c['row']} "
                  f"{c['stream_hint']}/{c['victim_hint']} "
                  f"rate={c['rate_mops_target']}: {w}")
    for v in vs:
        print(f"{v['row']:10s} {v['stream_hint']:>6s}/{v['victim_hint']:<6s} "
              f"Δ={v['delta_ns']:8.1f} adm={v['adm_wait_unpaced_ns']:8.1f} "
              f"Q1={v['q1_label']:4s} drag={v['drag_ratio']:6.2f} Q2={v['q2_label']} "
              f"n={v['n_valid_off']}/{v['n_valid_unpaced']}")
        if v.get("flag"):
            print(f"  {v['flag']}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
