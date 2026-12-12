#!/usr/bin/env python3
"""Analyzer for `bin/re_addr_map_probe` — the SPR address-decomposition nail.

Plan: doc/writing/appendix/bg_spr_coherence/re_tests/specs/sf_set_index_nail.md
Owner of results: doc/opened_issues/spr_pa_mapping_and_llc_sf_sharing.md

It reads only the machine surfaces the probe writes (csv/*.csv plus the
`PT key=value` lines) and produces four verdicts:

  slice_map   Is the measured PA->CHA delta table XOR-linear, i.e. is
              `cha_of(pa)` a pure computation over this 1 GiB window?
  set_index   Do the three eviction arms agree that the set index is the bit
              range the probe tested? forward must evict, and BOTH controls
              (same slice / other set, and same set / other slice) must stay
              at zero. The controls are the load-bearing half: they are hard
              zeros under any replacement policy, while the forward curve's
              shape is policy-dependent.
  ways        The per-set apparent associativity, read two ways: the KNEE
              (smallest N that evicts) and, because random replacement would
              smear a knee into a ramp, an exponential fit
              p(N) = 1 - exp(-(N - theta) / N_fit).  A runs test over the
              per-rep outcome sequence at the knee says which read-out is the
              honest one -- a deterministic step needs no fit.
  census      The validity gate: the victim must start as one SF/ED entry in
              E state (LLC_LOOKUP.SF_E ~ 1 against a floor of 0), and every
              pressure line must do the same, or the ramp was not measuring
              ED occupancy.

`--selftest` runs the pure functions against synthetic tables and needs no
run directory, no root and no hardware.
"""
from __future__ import annotations

import json
import math
import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
from re_common import parse_pt, pt_lines_in, read_csv  # noqa: E402

CTRL_MAX_PCT = 5.0      # a control above this is not a control any more
FWD_MIN_PCT = 90.0      # the forward arm must reach this somewhere


# ------------------------------------------------------------ slice map ----

def slice_map_verdict(pts: list[dict]) -> dict:
    """Linearity of the PA->CHA delta table, from the phase=slice_scan PT."""
    scan = [p for p in pts if p.get("phase") == "slice_scan"]
    if not scan:
        return {"verdict": "no_slice_scan"}
    s = scan[-1]
    deltas = {int(p["bit"]): int(p["delta"])
              for p in pts if p.get("phase") == "slice_delta"}
    tested, ok = int(s.get("lin_tested", 0)), int(s.get("lin_ok", 0))
    linear = bool(s.get("linear")) and tested > 0 and ok == tested
    return {
        "verdict": "xor_linear" if linear else
                   ("not_linear" if tested else "untested"),
        "base_pa": s.get("base_pa"),
        "base_cha": int(s.get("base_cha", -1)),
        "nslice": int(s.get("nslice", 0)),
        "compositions_ok": ok,
        "compositions_tested": tested,
        "deltas": {str(k): deltas[k] for k in sorted(deltas)},
    }


# ------------------------------------------------------ set index arms -----

def arm_curves(rows: list[dict]) -> dict:
    """{victim: {arm: {N: evict_pct}}} from csv/set_nail.csv."""
    out: dict = {}
    for r in rows:
        v = int(r["victim_id"])
        out.setdefault(v, {}).setdefault(str(r["arm"]), {})[int(r["n"])] = \
            float(r["evict_pct"])
    return out


def knee(curve: dict) -> int | None:
    """Smallest N whose evict_pct >= FWD_MIN_PCT, or None."""
    for n in sorted(curve):
        if curve[n] >= FWD_MIN_PCT:
            return n
    return None


def fit_exp(curve: dict) -> dict:
    """Least-squares fit of p(N) = 1 - exp(-(N - theta)/N_fit) on 0<p<1.

    Under RANDOM replacement the eviction probability grows smoothly with the
    number of congruent lines held, and the fitted N_fit is the apparent
    associativity. Under LRU it is a step, only one or two points sit strictly
    between 0 and 1, and the fit is unidentifiable -- which is why this
    returns `points` and the caller reports the knee instead when it is small.

    theta is taken as the largest N still at 0 %; the remaining single
    parameter is solved in closed form by averaging -ln(1-p) over the usable
    points.
    """
    pts = [(n, curve[n] / 100.0) for n in sorted(curve) if n > 0]
    usable = [(n, p) for n, p in pts if 0.0 < p < 1.0]
    zeros = [n for n, p in pts if p <= 0.0]
    theta = max(zeros) if zeros else 0
    if not usable:
        return {"n_fit": None, "theta": theta, "points": 0}
    acc = [(n - theta) / -math.log(1.0 - p) for n, p in usable if n > theta]
    if not acc:
        return {"n_fit": None, "theta": theta, "points": len(usable)}
    return {"n_fit": sum(acc) / len(acc), "theta": theta, "points": len(usable)}


def runs_test_z(seq: str) -> dict:
    """Wald-Wolfowitz runs test over a 0/1 outcome string.

    Z near 0 means the outcomes are ordered like independent coin flips
    (random replacement, or plain noise); Z very negative means they are
    CLUSTERED (the machine drifted mid-measurement). A degenerate sequence
    (all 0 or all 1) has no randomness to test and is reported as
    `deterministic` -- which for this experiment is the interesting answer.
    """
    n1 = seq.count("1")
    n0 = seq.count("0")
    n = n0 + n1
    if n == 0:
        return {"verdict": "empty", "z": None, "runs": None, "n": 0}
    if n0 == 0 or n1 == 0:
        return {"verdict": "deterministic", "z": None, "runs": 1, "n": n,
                "p1": n1 / n}
    runs = 1 + sum(1 for a, b in zip(seq, seq[1:]) if a != b)
    mu = 1.0 + 2.0 * n0 * n1 / n
    var = (2.0 * n0 * n1 * (2.0 * n0 * n1 - n)) / (n * n * (n - 1.0))
    z = (runs - mu) / math.sqrt(var) if var > 0 else 0.0
    return {"verdict": "clustered" if z <= -2.0 else
                       ("alternating" if z >= 2.0 else "coinflip"),
            "z": z, "runs": runs, "n": n, "p1": n1 / n}


def read_seq_csv(path: Path) -> list[dict]:
    """csv/ramp_seq.csv, WITHOUT numeric coercion of the outcome column.

    re_common.read_csv() coerces every cell that parses as a number, and a
    31-rep all-hit sequence is the string "1111111111111111111111111111111"
    -- which parses as 1.1e30 and destroys exactly the ordering the runs test
    exists to read. So this column is read as text.
    """
    import csv as _csv
    out: list[dict] = []
    if not path.is_file():
        return out
    with open(path, newline="") as f:
        for r in _csv.DictReader(f):
            out.append({
                "arm": r.get("arm", ""),
                "victim_id": int(r.get("victim_id", "0") or 0),
                "n": int(r.get("n", "0") or 0),
                "reps": int(r.get("reps", "0") or 0),
                "seq": (r.get("seq") or "").strip(),
            })
    return out


def set_index_verdict(rows: list[dict], seqs: list[dict]) -> dict:
    """Per-victim arm verdicts plus the pooled way read-out."""
    curves = arm_curves(rows)
    seq_at = {(str(s["arm"]), int(s["victim_id"]), int(s["n"])): str(s["seq"])
              for s in seqs}
    per: list[dict] = []
    for v in sorted(curves):
        arms = curves[v]
        fwd = arms.get("forward", {})
        a = arms.get("ctrl_a_same_slice_diff_set", {})
        b = arms.get("ctrl_b_same_set_diff_slice", {})
        k = knee(fwd)
        rec = {
            "victim_id": v,
            "empty_pct": fwd.get(0, 0.0),
            "fwd_max_pct": max(fwd.values()) if fwd else 0.0,
            "ctrl_a_max_pct": max(a.values()) if a else None,
            "ctrl_b_max_pct": max(b.values()) if b else None,
            "knee": k,
            "fit": fit_exp(fwd),
        }
        if k is not None:
            rec["runs_at_knee"] = runs_test_z(seq_at.get(("forward", v, k), ""))
            rec["runs_below_knee"] = runs_test_z(
                seq_at.get(("forward", v, k - 1), ""))
        rec["ok"] = bool(
            rec["empty_pct"] <= CTRL_MAX_PCT
            and rec["fwd_max_pct"] >= FWD_MIN_PCT
            and (rec["ctrl_a_max_pct"] is not None
                 and rec["ctrl_a_max_pct"] <= CTRL_MAX_PCT)
            and (rec["ctrl_b_max_pct"] is not None
                 and rec["ctrl_b_max_pct"] <= CTRL_MAX_PCT))
        per.append(rec)

    knees = [r["knee"] for r in per if r["knee"] is not None]
    ok = [r for r in per if r["ok"]]
    judged = [r for r in per
              if r.get("runs_at_knee", {}).get("verdict") not in (None, "empty")]
    det = bool(judged) and all(
        r["runs_at_knee"]["verdict"] == "deterministic"
        and r.get("runs_below_knee", {}).get("verdict") == "deterministic"
        for r in judged)
    replacement = ("deterministic" if det
                   else ("unknown_no_sequences" if not judged
                         else "stochastic_or_noisy"))
    verdict = ("set_index_confirmed" if per and len(ok) == len(per)
               else ("no_victims" if not per else "not_confirmed"))
    return {
        "verdict": verdict,
        "victims_ok": len(ok),
        "victims_run": len(per),
        "knee_min": min(knees) if knees else None,
        "knee_max": max(knees) if knees else None,
        "knee_all_equal": bool(knees) and min(knees) == max(knees),
        "replacement": replacement,
        "ways_readout": "knee" if det else "fitted_n",
        "per_victim": per,
    }


# --------------------------------------------------------- the bit scan ----

def bit_scan_verdict(rows: list[dict]) -> dict:
    """Which PA bits move the set, from the C_b / C_v arm pair per bit.

    C_b is the positive control: a group rebuilt for v_b's OWN (set, slice)
    must always evict it. C_v holds v's set on v_b's slice, so it evicts v_b
    exactly when flipping the bit did NOT change the set. Bits where C_v goes
    to zero ARE the set index -- including any HIGH bit that does so, which
    would mean a bit hashed into the set index.
    """
    per: dict = {}
    for r in rows:
        b = int(r["bit"])
        per.setdefault(b, {})[str(r["arm"])] = {
            "pct": float(r["evict_pct"]),
            "same_set_pred": int(r["same_set_pred"]),
        }
    in_set, tag, bad = [], [], []
    for b in sorted(per):
        cb = per[b].get("C_b", {}).get("pct")
        cv = per[b].get("C_v", {}).get("pct")
        pred = per[b].get("C_v", {}).get("same_set_pred")
        if cb is None or cv is None or cb < FWD_MIN_PCT:
            bad.append(b)          # positive control failed: says nothing
            continue
        moved = cv <= CTRL_MAX_PCT
        (in_set if moved else tag).append(b)
        if pred is not None and moved == bool(pred):
            bad.append(b)          # measurement disagrees with the hypothesis
    contiguous = bool(in_set) and in_set == list(range(min(in_set), max(in_set) + 1))
    return {
        "verdict": ("bits_agree" if in_set and not bad and contiguous
                    else ("no_bit_scan" if not per else "disagreement")),
        "set_index_bits": in_set,
        "tag_or_slice_bits": tag,
        "set_lo": min(in_set) if in_set else None,
        "set_hi": max(in_set) if in_set else None,
        "nsets": (1 << (max(in_set) - min(in_set) + 1)) if in_set else None,
        "contiguous": contiguous,
        "disagreeing_bits": bad,
    }


# ------------------------------------------------------------- census ------

def census_verdict(rows: list[dict]) -> dict:
    """The private-E start-state gate, per spec section 5c."""
    def mean(sel, key):
        v = [float(r[key]) for r in rows if str(r["role"]) == sel]
        return (sum(v) / len(v)) if v else None

    n_press = sum(1 for r in rows if str(r["role"]) == "pressure")
    miss = sum(1 for r in rows if str(r["role"]) == "pressure"
               and (r["sf_e"] + r["sf_s"] + r["llc_e"] + r["llc_s"]) == 0)
    vic_sf_e = mean("victim", "sf_e")
    pr_sf_e = mean("pressure", "sf_e")
    fl = mean("floor", "sf_e")
    ok = (vic_sf_e is not None and vic_sf_e >= 0.9
          and pr_sf_e is not None and pr_sf_e >= 0.9
          and (fl or 0.0) <= 0.1 and miss == 0)
    return {
        "verdict": "private_e_confirmed" if ok else
                   ("no_census" if not rows else "gate_failed"),
        "victim_sf_e": vic_sf_e,
        "pressure_sf_e": pr_sf_e,
        "pressure_llc_e": mean("pressure", "llc_e"),
        "pressure_llc_s": mean("pressure", "llc_s"),
        "floor_sf_e": fl,
        "pressure_lines": n_press,
        "pressure_lookup_misses": miss,
    }


# -------------------------------------------------------------- render -----

def summary_text(p: dict) -> str:
    sm, si, bs, cn = p["slice_map"], p["set_index"], p["bit_scan"], p["census"]
    L = ["# re_addr_map — SPR address decomposition\n"]
    L.append(f"\n**verdict: {p['verdict']}**\n")
    L.append("\n## slice map (PA -> CHA)\n")
    L.append(f"- {sm['verdict']}, {sm.get('compositions_ok')}/"
             f"{sm.get('compositions_tested')} compositions matched")
    L.append(f"- window base pa {sm.get('base_pa')}, base_cha "
             f"{sm.get('base_cha')}, {sm.get('nslice')} slices observed")
    L.append("\n## set index\n")
    L.append(f"- {si['verdict']}: {si['victims_ok']}/{si['victims_run']} victims")
    L.append(f"- knee {si['knee_min']}..{si['knee_max']} congruent lines "
             f"({'identical across victims' if si['knee_all_equal'] else 'varies'})")
    L.append(f"- replacement looks **{si['replacement']}**; ways read from the "
             f"{si['ways_readout']}")
    for r in si["per_victim"]:
        f = r["fit"]
        L.append(f"  - victim {r['victim_id']}: knee={r['knee']} "
                 f"empty={r['empty_pct']:.0f}% fwd_max={r['fwd_max_pct']:.0f}% "
                 f"ctrlA={r['ctrl_a_max_pct']}% ctrlB={r['ctrl_b_max_pct']}% "
                 f"fit_n={f['n_fit']} (theta={f['theta']}, "
                 f"{f['points']} intermediate points)")
    L.append("\n## set-index bits\n")
    L.append(f"- {bs['verdict']}: set index = PA[{bs['set_hi']}:{bs['set_lo']}]"
             f" ({bs['nsets']} sets)" if bs.get("set_lo") is not None
             else f"- {bs['verdict']}")
    L.append(f"- tag / slice bits: {bs.get('tag_or_slice_bits')}")
    if bs.get("disagreeing_bits"):
        L.append(f"- BITS THAT DISAGREE with the hypothesis: "
                 f"{bs['disagreeing_bits']}")
    L.append("\n## census gate\n")
    L.append(f"- {cn['verdict']}: victim SF_E={cn['victim_sf_e']}, "
             f"pressure SF_E={cn['pressure_sf_e']}, floor SF_E={cn['floor_sf_e']}, "
             f"{cn['pressure_lookup_misses']}/{cn['pressure_lines']} lookup misses")
    L.append("")
    return "\n".join(L)


def analyze(run: Path) -> dict:
    pts = [parse_pt(l) for l in pt_lines_in(run)]
    sm = slice_map_verdict(pts)
    si = set_index_verdict(read_csv(run / "csv" / "set_nail.csv"),
                           read_seq_csv(run / "csv" / "ramp_seq.csv"))
    bs = bit_scan_verdict(read_csv(run / "csv" / "bit_scan.csv"))
    cn = census_verdict(read_csv(run / "csv" / "census.csv"))
    ok = (sm["verdict"] == "xor_linear"
          and si["verdict"] == "set_index_confirmed"
          and bs["verdict"] == "bits_agree"
          and cn["verdict"] == "private_e_confirmed")
    return {
        "suite": "addr_map",
        "verdict": "address_decomposition_nailed" if ok else "incomplete",
        "slice_map": sm, "set_index": si, "bit_scan": bs, "census": cn,
    }


# ------------------------------------------------------------ selftest -----

def _selftest() -> int:
    # runs test: a hard step is deterministic at both N, a coin flip is not
    assert runs_test_z("1" * 31)["verdict"] == "deterministic"
    assert runs_test_z("0" * 31)["verdict"] == "deterministic"
    assert runs_test_z("0101010101010101")["verdict"] == "alternating"
    assert runs_test_z("0000000011111111")["verdict"] == "clustered"
    assert runs_test_z("")["verdict"] == "empty"

    # knee + fit on a synthetic hard step at 25
    step = {n: (0.0 if n < 25 else 100.0) for n in range(0, 49)}
    assert knee(step) == 25
    assert fit_exp(step)["points"] == 0        # nothing to fit: it is a step

    # a synthetic RANDOM-replacement ramp must fit back to its own N
    soft = {n: 0.0 for n in range(0, 13)}
    for n in range(13, 49):
        soft[n] = 100.0 * (1.0 - math.exp(-(n - 12) / 20.0))
    f = fit_exp(soft)
    assert f["theta"] == 12, f
    assert abs(f["n_fit"] - 20.0) < 0.5, f

    # arms: forward evicts, both controls flat -> confirmed
    rows = []
    for n, p in step.items():
        rows.append({"arm": "forward", "victim_id": 7, "n": n, "evict_pct": p})
        rows.append({"arm": "ctrl_a_same_slice_diff_set", "victim_id": 7,
                     "n": n, "evict_pct": 0.0})
        rows.append({"arm": "ctrl_b_same_set_diff_slice", "victim_id": 7,
                     "n": n, "evict_pct": 0.0})
    seqs = [{"arm": "forward", "victim_id": 7, "n": 25, "seq": "1" * 31},
            {"arm": "forward", "victim_id": 7, "n": 24, "seq": "0" * 31}]
    v = set_index_verdict(rows, seqs)
    assert v["verdict"] == "set_index_confirmed", v
    assert v["knee_min"] == 25 and v["replacement"] == "deterministic", v

    # a leaky control must NOT confirm
    bad = [dict(r) for r in rows]
    for r in bad:
        if r["arm"] == "ctrl_b_same_set_diff_slice" and r["n"] == 40:
            r["evict_pct"] = 60.0
    assert set_index_verdict(bad, seqs)["verdict"] == "not_confirmed"

    # bit scan: 6..16 move the set, 17..29 do not
    brows = []
    for b in range(6, 30):
        moved = b <= 16
        brows.append({"bit": b, "arm": "C_b", "evict_pct": 100.0,
                      "same_set_pred": 0 if moved else 1})
        brows.append({"bit": b, "arm": "C_v", "evict_pct": 0.0 if moved else 100.0,
                      "same_set_pred": 0 if moved else 1})
    bv = bit_scan_verdict(brows)
    assert bv["verdict"] == "bits_agree" and bv["set_lo"] == 6 \
        and bv["set_hi"] == 16 and bv["nsets"] == 2048, bv

    # a high bit hashed into the set index must be flagged, not swallowed
    hashed = [dict(r) for r in brows]
    for r in hashed:
        if r["bit"] == 22 and r["arm"] == "C_v":
            r["evict_pct"] = 0.0
    hv = bit_scan_verdict(hashed)
    assert 22 in hv["set_index_bits"] and hv["verdict"] == "disagreement", hv

    # census gate
    crows = [{"role": "floor", "sf_e": 0, "sf_s": 0, "llc_e": 0, "llc_s": 0},
             {"role": "victim", "sf_e": 1, "sf_s": 0, "llc_e": 0, "llc_s": 0}]
    crows += [{"role": "pressure", "sf_e": 1, "sf_s": 0, "llc_e": 0, "llc_s": 0}
              for _ in range(24)]
    assert census_verdict(crows)["verdict"] == "private_e_confirmed"
    crows[5]["sf_e"] = 0
    assert census_verdict(crows)["verdict"] == "gate_failed"

    # the sequence column must survive as TEXT, not become 1.1e30
    import tempfile, os as _os
    with tempfile.TemporaryDirectory() as d:
        p = Path(d) / "ramp_seq.csv"
        p.write_text("arm,victim_id,n,reps,seq\n"
                     "forward,7,25,31," + "1" * 31 + "\n"
                     "forward,7,24,31," + "0" * 31 + "\n")
        got = read_seq_csv(p)
        assert got[0]["seq"] == "1" * 31, got
        v2 = set_index_verdict(rows, got)
        assert v2["replacement"] == "deterministic", v2
        assert v2["ways_readout"] == "knee", v2
        _os.path.exists(p)
    assert set_index_verdict(rows, [])["replacement"] == "unknown_no_sequences"

    print("analyze_addr_map selftest: OK")
    return 0


def main(argv: list[str]) -> int:
    if "--selftest" in argv:
        return _selftest()
    if not argv:
        print("usage: analyze_addr_map.py <run-dir> | --selftest",
              file=sys.stderr)
        return 2
    run = Path(argv[0])
    if not run.is_dir():
        print(f"not a directory: {run}", file=sys.stderr)
        return 1
    payload = analyze(run)
    (run / "verdict.json").write_text(json.dumps(payload, indent=2) + "\n")
    text = summary_text(payload)
    (run / "summary.md").write_text(text)
    print(text)
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
