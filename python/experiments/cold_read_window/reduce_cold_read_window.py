#!/usr/bin/env python3
"""reduce_cold_read_window.py -- one run directory -> the ds §7 artifacts.

    python3 python/experiments/cold_read_window/reduce_cold_read_window.py \
        log/cold_read_window/<stamp>

Reads what run_cold_read_window.py left under <run>/raw/ (replays.jsonl plus
one bin/bw_run --cold-out directory per replay) and writes, in <run>/:

  result.csv       ds §7 schema 1: one row per (cell, rep, mode, phase)
  counters.csv     ds §7 schema 1: one row per (cell, rep, phase, pmu, box, event)
  phase_sums.csv   DERIVED, not a frozen schema: the socket sums of counters.csv
                   per (cell, rep, phase, event), with the background fraction.
                   It is what report.txt and the gates read.
  gates.json       every gate verdict, per row and per stage
  report.txt       gates first, then per stage / home / threads / phase: every
                   repeat and the median (ds §7)

Methodology authority: doc/specs/2026-09-11-cold-read-window-ds.zh.md. The
gate numbers below are that document's §5.3 and nothing else; when the two
disagree the ds wins and this file is the bug.

Vocabulary (ds §2): phase in flush / flush_tail / read / read_tail / cycle;
`none` is the matched no-PMON construction, mode = timing_only. Every per-op
number divides a NET count (WORK - IDLE x work_window / idle_window) by
read_ops of the same replay; the flush phase also by flush_ops. A rate per
second uses that event's own counter_window_s, never read_s.

WINDOW LENGTH. `window_ns` is the counted length of an event's windows: the
conductor's clock between the two gate writes under the freeze switch, the
perf enabled delta under the ioctl switch. Under freeze, perf's enabled_ns
spans whole rounds (the events never stop), so it is the multiplexing
witness only and must never scale anything. Summaries written before the
field existed carry enabled_ns alone, which was the window under ioctl.

PAIRED REPLAYS (ds §4 B2). One B2 process alternates a boundary value by
round parity and reports two ARMS: `base` (even rounds, 200 us) and `alt` (odd
rounds). Each arm becomes its own cell -- `<cell>.base` / `<cell>.alt`, with
that arm's settle/drain in the row -- so the frozen §7 schema holds unchanged.
The revised G5 (ds §5.3) is the median over repeats of the WITHIN-process
difference alt - base, and it is what B_boundary_stable reports once B2 has
run; B's cross-process G5 stays in gates.json as B_crossprocess_stable.
"""

import csv
import json
import math
import pathlib
import statistics
import sys

SCHEMA = 1

RESULT_COLS = [
    "schema", "run_id", "cell_id", "rep", "mode", "phase", "requester_socket",
    "home_socket", "threads", "ws_bytes", "page_bytes", "flush_settle_us",
    "read_drain_us", "rounds", "read_ops", "flush_ops", "read_s", "flush_s",
    "flush_tail_s", "read_tail_s", "cycle_s", "counter_window_s",
    "edge_overhead_s", "read_bw_GBs", "gate_mask", "valid",
]
COUNTER_COLS = [
    "schema", "run_id", "cell_id", "rep", "phase", "pmu", "socket", "box",
    "event", "work_raw", "idle_raw", "work_window_s", "idle_window_s",
    "net_count", "per_read_op", "per_flush_op", "work_enabled_ns",
    "work_running_ns", "idle_enabled_ns", "idle_running_ns",
    "min_window_running_frac", "available",
]
SUM_COLS = [
    "run_id", "stage", "cell_id", "rep", "phase", "attempt", "switch", "pmu",
    "event", "work_raw", "idle_raw", "work_window_s", "idle_window_s",
    "net_count", "per_read_op", "per_flush_op", "bg_frac", "boxes", "available",
]

PHASES = ("flush", "flush_tail", "read", "read_tail", "cycle")
KEY_EVENTS = (
    ("imc", "CAS_COUNT.RD"), ("imc", "CAS_COUNT.WR"),
    ("m2m", "DIRECTORY_LOOKUP.ANY"), ("m2m", "DIRECTORY_UPDATE.ANY"),
    ("m2m", "IMC_READS.ALL"), ("m2m", "IMC_WRITES.ALL"),
)
SHORT = {
    ("imc", "CAS_COUNT.RD"): "cas_rd", ("imc", "CAS_COUNT.WR"): "cas_wr",
    ("m2m", "DIRECTORY_LOOKUP.ANY"): "dir_lk",
    ("m2m", "DIRECTORY_UPDATE.ANY"): "dir_up",
    ("m2m", "IMC_READS.ALL"): "m2m_rd", ("m2m", "IMC_WRITES.ALL"): "m2m_wr",
}
# ds §5.3 G3: "读事件的背景" -- the read-side events whose IDLE share decides a
# rerun. Applied to the phases where a read event is the measured quantity; a
# tail's WORK read count is near zero by construction, so its background share
# is reported, never gated (the ds §8 implementation record).
READ_EVENTS = (("imc", "CAS_COUNT.RD"), ("m2m", "IMC_READS.ALL"))
G3_PHASES = ("flush", "read", "cycle")

G_BITS = {"G1": 1, "G2": 2, "G3": 4, "G4": 8, "G5": 16, "G6": 32, "G7": 64}
G1_MIN_FRAC = 0.99
G3_MAX_BG = 0.05
G4_MAX_REL = 0.05
G5_ABS, G5_REL, G5_BW_REL = 0.02, 0.05, 0.05
G5_GATED_ALT = 2000          # ds §5.3 revised G5: only the 200 <-> 2000 pairs gate
G6_ABS, G6_REL = 0.02, 0.05
G6_NEEDS = {"flush", "read", "cycle"}   # without these G6 is not computable
HP_2M = 2 << 20
ARM_KEYS = {"base": ("work", "idle"), "alt": ("work_alt", "idle_alt")}


# ---------------------------------------------------------------- pure math --

def net_count(work_raw, idle_raw, work_s, idle_s):
    """ds §7: work_raw - idle_raw x work_window_s / idle_window_s. None when
    either raw is missing or the IDLE window has no length -- a derived value
    without a valid IDLE stays blank, it is never dressed up as 0."""
    if work_raw is None or idle_raw is None:
        return None
    if idle_s is None or work_s is None or idle_s <= 0:
        return None
    return float(work_raw) - float(idle_raw) * float(work_s) / float(idle_s)


def win_s(acc):
    """The counted window of one accumulator, in seconds (see WINDOW LENGTH)."""
    return acc.get("window_ns", acc["enabled_ns"]) / 1e9


def ratio(a, b):
    if a is None or b is None or b == 0:
        return None
    return float(a) / float(b)


def med(xs):
    xs = [x for x in xs if x is not None and not (isinstance(x, float) and math.isnan(x))]
    return statistics.median(xs) if xs else None


def within(a, b, abs_tol, rel_tol):
    """|a - b| <= max(abs_tol, rel_tol x max(|a|, |b|)); None if either is
    missing (a gate that cannot be computed does not pass)."""
    if a is None or b is None:
        return None
    return abs(a - b) <= max(abs_tol, rel_tol * max(abs(a), abs(b)))


def g6_check(phase_vals, cycle_val):
    """ds §5.3 G6 for one event: the sum of the per-phase event/read-op values
    against the cycle's. @phase_vals maps phase -> value (None = not sampled or
    not run). Returns (ok, sum, phases_used). ok is None when the cycle value or
    every phase value is missing."""
    used = [p for p in PHASES[:4] if phase_vals.get(p) is not None]
    if cycle_val is None or not used:
        return None, None, used
    s = sum(phase_vals[p] for p in used)
    return abs(s - cycle_val) <= max(G6_ABS, G6_REL * abs(cycle_val)), s, used


def g5_check(ref, alt):
    """ds §5.3 G5 (cross-process, stage B) for one axis at one home. @ref /
    @alt: dicts with medians 'cas_wr', 'dir_up' (event per read-op, read phase)
    and 'bw' (read_bw_GBs). Returns (ok, detail)."""
    det = {}
    ok = True
    for k in ("cas_wr", "dir_up"):
        w = within(ref.get(k), alt.get(k), G5_ABS, G5_REL)
        det[k] = {"ref": ref.get(k), "alt": alt.get(k), "ok": w}
        ok = ok and bool(w)
    rb, ab = ref.get("bw"), alt.get("bw")
    bw_ok = None if (rb is None or ab is None or rb <= 0) else abs(ab - rb) / rb <= G5_BW_REL
    det["bw"] = {"ref": rb, "alt": ab, "ok": bw_ok}
    return ok and bool(bw_ok), det


def g5_paired_check(pairs):
    """ds §5.3 revised G5 for one (home, axis, alt value). @pairs: one dict per
    repeat, with the WITHIN-process arm values {'cas_wr': (base, alt),
    'dir_up': (base, alt), 'bw': (base, alt)} -- bw from the paired no-PMON
    construction. The difference is taken inside each process first, then the
    median over repeats; the tolerance uses the larger of the two arms'
    medians. Returns (ok, detail)."""
    det = {}
    ok = True
    for k in ("cas_wr", "dir_up"):
        vals = [p[k] for p in pairs if p.get(k) and None not in p[k]]
        if not vals:
            det[k] = {"ok": None}
            ok = False
            continue
        d = med([a - b for b, a in vals])
        mb, ma = med([b for b, _ in vals]), med([a for _, a in vals])
        tol = max(G5_ABS, G5_REL * max(abs(mb), abs(ma)))
        det[k] = {"base_med": mb, "alt_med": ma, "diff_med": d, "tol": tol,
                  "n": len(vals), "ok": abs(d) <= tol}
        ok = ok and det[k]["ok"]
    bws = [p["bw"] for p in pairs if p.get("bw") and None not in p["bw"] and p["bw"][0] > 0]
    if bws:
        r = med([a / b - 1.0 for b, a in bws])
        det["bw"] = {"ratio_minus_1_med": r, "n": len(bws), "ok": abs(r) <= G5_BW_REL}
        ok = ok and det["bw"]["ok"]
    else:
        det["bw"] = {"ok": None}
        ok = False
    return ok, det


# ------------------------------------------------------------- one replay ----

def arm_view(summary, arm):
    """The part of a (paired) summary one arm owns, shaped like an unpaired
    summary: counters keyed work/idle, and the arm's own round count, read
    ops, read time and bandwidth. arm '' = the summary itself (unpaired)."""
    if not arm:
        return summary
    a = summary["arms"][arm]
    wk, ik = ARM_KEYS[arm]
    v = dict(summary)
    v["counters"] = [dict(c, work=c[wk], idle=c[ik]) for c in summary.get("counters", [])
                     if wk in c and ik in c]
    for k in ("rounds", "idle_rounds", "read_ops", "flush_ops", "read_s",
              "read_bw_GBs", "settle_us", "drain_us"):
        v[k] = a[k]
    v["windows_work"] = a.get("windows_work", a["rounds"])
    v["windows_idle"] = a.get("windows_idle", a["idle_rounds"])
    return v


def event_sums(summary):
    """Socket sums per (pmu, event) of one (arm of a) summary. The NET of the
    sum is the sum of the per-box NETs, each scaled by its own windows."""
    out = {}
    for c in summary.get("counters", []):
        key = (c["pmu"], c["event"])
        s = out.setdefault(key, {"work_raw": 0, "idle_raw": 0, "work_win": [],
                                 "idle_win": [], "net": 0.0, "net_ok": True,
                                 "boxes": 0, "available": True,
                                 "min_frac": None})
        w, i = c["work"], c["idle"]
        s["boxes"] += 1
        s["work_raw"] += w["raw"]
        s["idle_raw"] += i["raw"]
        s["work_win"].append(win_s(w))
        s["idle_win"].append(win_s(i))
        n = net_count(w["raw"], i["raw"], win_s(w), win_s(i) if i["windows"] else 0.0)
        if n is None:
            s["net_ok"] = False
        else:
            s["net"] += n
        avail = bool(c["available"]) and not w["bad_windows"] and not i["bad_windows"]
        s["available"] = s["available"] and avail
        for f in (w["min_frac"], i["min_frac"]):
            if f is not None:
                s["min_frac"] = f if s["min_frac"] is None else min(s["min_frac"], f)
    for s in out.values():
        s["work_s"] = statistics.mean(s["work_win"]) if s["work_win"] else None
        s["idle_s"] = statistics.mean(s["idle_win"]) if s["idle_win"] else None
        if not s["net_ok"]:
            s["net"] = None
        # The IDLE share, scaled to the WORK windows: how much of the raw
        # count the ambient traffic alone would have produced.
        if s["work_raw"] and s["idle_s"]:
            s["bg_frac"] = s["idle_raw"] * s["work_s"] / s["idle_s"] / s["work_raw"]
        else:
            s["bg_frac"] = None
    return out


def background(summary):
    """The worst READ_EVENTS background share of one replay (G3); a paired
    replay is judged on its worse arm."""
    arms = list(summary["arms"]) if summary.get("paired") and summary.get("arms") else [""]
    vals = []
    for arm in arms:
        sums = event_sums(arm_view(summary, arm))
        vals += [sums[k]["bg_frac"] for k in READ_EVENTS if k in sums]
    vals = [v for v in vals if v is not None]
    return max(vals) if vals else None


def g1_ok(summary):
    """ds G1 recomputed from the counters, not taken from bw_run's flag: every
    counter available, every window clean and live, no multiplexing, and --
    under the freeze switch -- the gate proven at open. A paired summary's
    windows are split over both arms; they must add up to the rounds."""
    cs = summary.get("counters", [])
    if not cs:
        return False
    if summary.get("switch", "ioctl") == "freeze" and \
            not (summary.get("switch_check") or {}).get("ok"):
        return False
    kinds = ("work", "idle", "work_alt", "idle_alt") if summary.get("paired") else ("work", "idle")
    for c in cs:
        if not c["available"]:
            return False
        if sum(c[k]["windows"] for k in kinds if k.startswith("work")) != summary["windows_work"]:
            return False
        if sum(c[k]["windows"] for k in kinds if k.startswith("idle")) != summary["windows_idle"]:
            return False
        for k in kinds:
            a = c[k]
            if a["bad_windows"]:
                return False
            if a["windows"] and (a["min_frac"] is None or a["min_frac"] < G1_MIN_FRAC):
                return False
            if a["windows"] and (a["enabled_ns"] <= 0 or win_s(a) <= 0):
                return False
    return summary.get("ioctl_short", 1) == 0


def g2_ok(summary):
    """Every READ segment completed the whole set, and one window per round."""
    if summary.get("short_rounds", 1) != 0 or summary.get("rounds", 0) < 1:
        return False
    if summary.get("read_ops") != summary["rounds"] * summary["ws_bytes"] // 64:
        return False
    if summary.get("mode") == "pmon":
        return (summary["windows_work"] == summary["rounds"] and
                summary["windows_idle"] == summary["idle_rounds"])
    return True


def g7_ok(summary, rec):
    """Placement, pages, prefetchers, clocks (ds §3 / G7)."""
    why = []
    if summary.get("hugetlb") != 1 or summary.get("page_bytes") != HP_2M:
        why.append("pages")
    if summary.get("buf_node") != summary.get("home_socket"):
        why.append("node")
    if any(p != summary.get("requester_socket") for p in summary.get("cpu_pkg", [])):
        why.append("worker_pkg")
    if len(set(zip(summary.get("cpu_pkg", []), summary.get("cpu_core", [])))) != \
            summary.get("threads"):
        why.append("smt")
    if summary.get("cond_pkg") != summary.get("requester_socket") and \
            summary.get("threads") != 32:
        why.append("conductor_off_socket")
    if not rec.get("prefetch_ok", False):
        why.append("prefetch")
    if not rec.get("uncore_ok", False):
        why.append("uncore")
    return not why, why


# --------------------------------------------------------------- the index ---

def load_index(run_dir):
    p = pathlib.Path(run_dir) / "raw" / "replays.jsonl"
    recs = []
    if not p.exists():
        return recs
    with open(p) as f:
        for line in f:
            line = line.strip()
            if line:
                recs.append(json.loads(line))
    return recs


def load_summary(run_dir, rec):
    if not rec.get("dir"):
        return None
    p = pathlib.Path(run_dir) / rec["dir"] / "summary.json"
    if not p.exists():
        return None
    with open(p) as f:
        return json.load(f)


def choose_attempts(recs, summaries):
    """One replay per (stage, cell, rep, phase, mode): the first attempt with
    rc 0 that passes G3 where G3 applies, else the last attempt. Every attempt
    stays on disk; the choice and the attempt count are reported."""
    groups = {}
    for i, r in enumerate(recs):
        k = (r["stage"], r["cell_id"], r["rep"], r["phase"], r["mode"])
        groups.setdefault(k, []).append(i)
    chosen = {}
    for k, idxs in groups.items():
        pick = idxs[-1]
        for i in idxs:
            s = summaries[i]
            if recs[i].get("rc") != 0 or s is None:
                continue
            if recs[i]["mode"] == "pmon" and recs[i]["phase"] in G3_PHASES:
                bg = background(s)
                if bg is None or bg > G3_MAX_BG:
                    continue
            pick = i
            break
        chosen[k] = (pick, len(idxs))
    return chosen


# ------------------------------------------------------------------ reduce ---

def fmt(v, nd=6):
    if v is None:
        return ""
    if isinstance(v, bool):
        return "1" if v else "0"
    if isinstance(v, int):
        return str(v)
    if isinstance(v, float):
        if math.isnan(v):
            return ""
        return ("%%.%dg" % (nd + 3)) % v
    return str(v)


def cell_id(stage, home, threads, settle, drain, axis=None, alt=None):
    base = "%s.h%d.t%d.s%d.d%d" % (stage, home, threads, settle, drain)
    if axis == "settle":
        return base + ".as%d" % alt
    if axis == "drain":
        return base + ".ad%d" % alt
    return base


def expand(d):
    """A chosen replay -> one entry per arm. An unpaired replay is its own
    single arm; a paired one becomes <cell>.base and <cell>.alt, each with the
    arm's settle/drain, so every downstream table and gate is per arm."""
    r, s = d["rec"], d["sum"]
    if s is None or not s.get("paired") or not s.get("arms"):
        return [dict(d, arm="", cell=r["cell_id"], view=s,
                     settle=r["settle"], drain=r["drain"])]
    out = []
    for arm in ("base", "alt"):
        v = arm_view(s, arm)
        out.append(dict(d, arm=arm, cell="%s.%s" % (r["cell_id"], arm), view=v,
                        settle=v["settle_us"], drain=v["drain_us"]))
    return out


def reduce_run(run_dir):
    run_dir = pathlib.Path(run_dir)
    run_id = run_dir.name
    recs = load_index(run_dir)
    summaries = [load_summary(run_dir, r) if r["mode"] in ("pmon", "timing_only")
                 else None for r in recs]
    chosen = choose_attempts(recs, summaries)

    rows, crows, srows = [], [], []
    per = []           # one dict per chosen replay, for the gates and report
    for k, (i, natt) in sorted(chosen.items(), key=lambda kv: kv[1][0]):
        r, s = recs[i], summaries[i]
        d = {"rec": r, "sum": s, "attempts": natt, "mask": 0, "why": []}
        per.append(d)
        if r["mode"] == "pmon" and s is not None:
            d["bg"] = background(s)
            if not g1_ok(s):
                d["mask"] |= G_BITS["G1"]; d["why"].append("G1")
            if not g2_ok(s):
                d["mask"] |= G_BITS["G2"]; d["why"].append("G2")
            if r["phase"] in G3_PHASES and (d["bg"] is None or d["bg"] > G3_MAX_BG):
                d["mask"] |= G_BITS["G3"]; d["why"].append("G3")
        elif r["mode"] == "timing_only" and s is not None:
            if not g2_ok(s):
                d["mask"] |= G_BITS["G2"]; d["why"].append("G2")
        if s is not None:
            ok7, why7 = g7_ok(s, r)
            if not ok7:
                d["mask"] |= G_BITS["G7"]; d["why"].append("G7:" + "+".join(why7))
        if r["mode"] in ("pmon", "timing_only") and (s is None or r.get("rc") != 0):
            d["failed"] = True

    # Per ARM from here on: an unpaired replay is one arm, a B2 replay two.
    arms = []
    for d in per:
        for e in expand(d):
            if e["rec"]["mode"] == "pmon" and e["view"] is not None:
                e["sums"] = event_sums(e["view"])
            arms.append(e)

    # ---- G4: PMON vs no-PMON read bandwidth, per (stage, cell, phase) -------
    bw = {}
    for e in arms:
        r, v = e["rec"], e["view"]
        if v is None or e.get("failed"):
            continue
        bw.setdefault((r["stage"], e["cell"]), {}).setdefault(r["phase"], []).append(v["read_bw_GBs"])
    g4 = {}
    for key, ph in bw.items():
        ref = med(ph.get("none", []))
        for p, xs in ph.items():
            if p == "none":
                continue
            m = med(xs)
            ok = None if (ref is None or m is None or ref <= 0) else abs(m - ref) / ref <= G4_MAX_REL
            g4[(key, p)] = {"pmon_med": m, "timing_med": ref, "ok": ok}
    for e in arms:
        r = e["rec"]
        if r["mode"] != "pmon":
            continue
        v = g4.get(((r["stage"], e["cell"]), r["phase"]))
        if (v is None or not v["ok"]) and "G4" not in e["why"]:
            e["mask"] |= G_BITS["G4"]; e["why"].append("G4")

    # ---- per-op medians over reps, per (stage, cell, phase, event) ----------
    perop = {}
    for e in arms:
        r = e["rec"]
        if r["mode"] != "pmon" or "sums" not in e or e.get("failed"):
            continue
        for ev in KEY_EVENTS:
            x = e["sums"].get(ev)
            val = ratio(x["net"], e["view"]["read_ops"]) if x else None
            perop.setdefault((r["stage"], e["cell"], r["phase"], ev), []).append(val)
    perop_med = {k: med(v) for k, v in perop.items()}

    # ---- G6: sum of phases vs cycle, per (stage, cell) on the medians -------
    cells = {}
    for e in arms:
        r = e["rec"]
        if r["mode"] in ("pmon", "not_sampled"):
            cells.setdefault((r["stage"], e["cell"]), set()).add(r["phase"])
    g6 = {}
    for (st, cell), phs in cells.items():
        # G6 needs the two phases that carry the traffic AND the cycle to
        # compare them with. A tail that was not run (stage C without
        # --c-tails) is left out of the sum and named in `phases`; a tail
        # recorded as not_sampled (0 us) contributes nothing by definition.
        # Without flush, read and cycle the check is NOT COMPUTABLE -- it
        # neither passes nor fails (smoke and B2 sample no flush).
        if not G6_NEEDS <= phs:
            g6[(st, cell)] = {"ok": None, "events": {}, "complete": False,
                              "why": "needs %s; has %s" % (sorted(G6_NEEDS), sorted(phs))}
            continue
        res = {}
        allok = True
        for ev in KEY_EVENTS:
            pv = {p: perop_med.get((st, cell, p, ev)) for p in PHASES[:4]}
            ok, ssum, used = g6_check(pv, perop_med.get((st, cell, "cycle", ev)))
            res[SHORT[ev]] = {"ok": ok, "sum": ssum,
                              "cycle": perop_med.get((st, cell, "cycle", ev)),
                              "phases": used}
            if ok is not True:
                allok = False
        g6[(st, cell)] = {"ok": allok, "events": res,
                          "complete": all(p in phs for p in PHASES)}
    for e in arms:
        r = e["rec"]
        if r["mode"] != "pmon":
            continue
        v = g6.get((r["stage"], e["cell"]))
        if v is not None and v["ok"] is False and "G6" not in e["why"]:
            e["mask"] |= G_BITS["G6"]; e["why"].append("G6")

    # ---- G5, cross-process: stage B, per home, both axes -------------------
    g5 = {}
    b_bw = {}
    for e in arms:
        r, v = e["rec"], e["view"]
        if r["stage"] != "B" or r["mode"] != "pmon" or r["phase"] != "read" or v is None:
            continue
        b_bw.setdefault(e["cell"], []).append(v["read_bw_GBs"])

    def bpoint(home, settle, drain):
        cell = cell_id("B", home, 16, settle, drain)
        return {"cas_wr": perop_med.get(("B", cell, "read", ("imc", "CAS_COUNT.WR"))),
                "dir_up": perop_med.get(("B", cell, "read", ("m2m", "DIRECTORY_UPDATE.ANY"))),
                "bw": med(b_bw.get(cell, []))}

    cross_stable = None
    if any(e["rec"]["stage"] == "B" for e in arms):
        for home in (0, 1):
            ref = bpoint(home, 200, 200)
            ok_s, det_s = g5_check(ref, bpoint(home, 2000, 200))
            ok_d, det_d = g5_check(ref, bpoint(home, 200, 2000))
            g5["h%d" % home] = {"settle_axis": {"ok": ok_s, **det_s},
                                "drain_axis": {"ok": ok_d, **det_d},
                                "ok": ok_s and ok_d}
        cross_stable = all(v["ok"] for v in g5.values())
        for e in arms:
            r = e["rec"]
            if r["stage"] == "B" and r["mode"] == "pmon" and "G5" not in e["why"]:
                if not g5.get("h%d" % r["home"], {}).get("ok"):
                    e["mask"] |= G_BITS["G5"]; e["why"].append("G5")

    # ---- G5, paired (the revised gate): stage B2, within each process -------
    g5p = {}
    pair_rows = {}
    for d in per:
        r, s = d["rec"], d["sum"]
        if r["stage"] != "B2" or s is None or d.get("failed") or not s.get("paired"):
            continue
        key = (r["home"], r.get("axis"), r.get("alt"))
        p = pair_rows.setdefault(key, {}).setdefault(r["rep"], {})
        if r["mode"] == "timing_only":
            p["bw"] = (s["arms"]["base"]["read_bw_GBs"], s["arms"]["alt"]["read_bw_GBs"])
        elif r["mode"] == "pmon" and r["phase"] == "read":
            vb, va = arm_view(s, "base"), arm_view(s, "alt")
            sb, sa = event_sums(vb), event_sums(va)
            for k, ev in (("cas_wr", ("imc", "CAS_COUNT.WR")),
                          ("dir_up", ("m2m", "DIRECTORY_UPDATE.ANY"))):
                b_ = ratio(sb[ev]["net"], vb["read_ops"]) if ev in sb else None
                a_ = ratio(sa[ev]["net"], va["read_ops"]) if ev in sa else None
                p[k] = (b_, a_)
            p["bw_pmon"] = (vb["read_bw_GBs"], va["read_bw_GBs"])
    paired_stable = None
    if pair_rows:
        gated = []
        for (home, axis, alt), reps in sorted(pair_rows.items(), key=lambda kv: str(kv[0])):
            ok, det = g5_paired_check(list(reps.values()))
            det["per_rep"] = {str(k): v for k, v in sorted(reps.items())}
            g5p["h%d.%s.%s" % (home, axis, alt)] = {"home": home, "axis": axis, "alt": alt,
                                                    "gated": alt == G5_GATED_ALT,
                                                    "ok": ok, **det}
            if alt == G5_GATED_ALT:
                gated.append(ok)
        paired_stable = bool(gated) and all(gated) and len(gated) == 4
        for e in arms:
            r = e["rec"]
            if r["stage"] == "B2" and r["mode"] == "pmon" and "G5" not in e["why"]:
                v = g5p.get("h%d.%s.%s" % (r["home"], r.get("axis"), r.get("alt")))
                if v is not None and v["gated"] and not v["ok"]:
                    e["mask"] |= G_BITS["G5"]; e["why"].append("G5")
    stable = paired_stable if paired_stable is not None else cross_stable

    # ---- rows ---------------------------------------------------------------
    for e in arms:
        r, v = e["rec"], e["view"]
        base = {"schema": SCHEMA, "run_id": run_id, "cell_id": e["cell"],
                "rep": r["rep"], "requester_socket": 1, "home_socket": r["home"],
                "threads": r["threads"], "ws_bytes": r.get("ws_bytes", 512 << 20),
                "page_bytes": HP_2M, "flush_settle_us": e["settle"],
                "read_drain_us": e["drain"]}
        if r["mode"] == "not_sampled":
            rows.append({**base, "mode": "work", "phase": r["phase"],
                         "gate_mask": "", "valid": "not_sampled"})
            continue
        if r["mode"] == "legacy":
            L = r.get("legacy", {})
            rows.append({**base, "mode": "legacy", "phase": "cycle",
                         "page_bytes": HP_2M if L.get("hugetlb") == 1 else "",
                         "rounds": L.get("cold_rounds"),
                         "read_ops": L.get("completed_ops"),
                         "flush_ops": L.get("completed_ops"),
                         "read_s": L.get("cold_read_s"),
                         "flush_s": L.get("cold_flush_s"),
                         "cycle_s": L.get("cold_wall_s"),
                         "counter_window_s": L.get("cold_wall_s"),
                         "read_bw_GBs": ratio(64 * (L.get("completed_ops") or 0) / 1e9,
                                              L.get("cold_read_s")),
                         "gate_mask": 0 if r.get("rc") == 0 else "",
                         "valid": 1 if r.get("rc") == 0 else 0})
            for ev, key in ((("imc", "CAS_COUNT.RD"), "imc_cas_rd"),
                            (("imc", "CAS_COUNT.WR"), "imc_cas_wr")):
                n = L.get(key)
                crows.append({"schema": SCHEMA, "run_id": run_id,
                              "cell_id": e["cell"], "rep": r["rep"],
                              "phase": "cycle", "pmu": ev[0], "socket": r["home"],
                              "box": "all", "event": ev[1],
                              "net_count": n,
                              "per_read_op": ratio(n, L.get("completed_ops")),
                              "per_flush_op": ratio(n, L.get("completed_ops")),
                              "available": 1 if (n is not None and L.get("imc_net") == 1) else 0})
            continue
        if v is None:
            rows.append({**base, "mode": "work" if r["mode"] == "pmon" else r["mode"],
                         "phase": r["phase"], "gate_mask": "", "valid": 0})
            continue
        valid = 1 if (e["mask"] == 0 and not e.get("failed")) else 0
        whole = e["arm"] == ""
        segs = {"rounds": v["rounds"], "read_ops": v["read_ops"],
                "flush_ops": v["flush_ops"], "read_s": v["read_s"],
                # The per-segment totals of a paired process are not split by
                # arm; they stay blank on the arm rows rather than mislabelled.
                "flush_s": v["flush_s"] if whole else None,
                "flush_tail_s": v["flush_tail_s"] if whole else None,
                "read_tail_s": v["read_tail_s"] if whole else None,
                "cycle_s": v["cycle_s"] if whole else None,
                "edge_overhead_s": v["edge_s"] if whole else None,
                "read_bw_GBs": v["read_bw_GBs"]}
        if r["mode"] == "timing_only":
            rows.append({**base, **segs, "mode": "timing_only", "phase": "none",
                         "gate_mask": e["mask"], "valid": valid})
            continue
        win_w = [win_s(c["work"]) for c in v["counters"]]
        win_i = [win_s(c["idle"]) for c in v["counters"]]
        rows.append({**base, **segs, "mode": "work", "phase": r["phase"],
                     "counter_window_s": statistics.mean(win_w) if win_w else None,
                     "gate_mask": e["mask"], "valid": valid})
        rows.append({**base, "mode": "idle", "phase": r["phase"],
                     "rounds": v["idle_rounds"], "read_ops": 0, "flush_ops": 0,
                     "read_s": v["idle_read_s"] if whole else None,
                     "flush_s": v["idle_flush_s"] if whole else None,
                     "flush_tail_s": v["idle_flush_tail_s"] if whole else None,
                     "read_tail_s": v["idle_read_tail_s"] if whole else None,
                     "cycle_s": v["idle_wall_s"] if whole else None,
                     "counter_window_s": statistics.mean(win_i) if win_i else None,
                     "edge_overhead_s": v["idle_edge_s"] if whole else None,
                     "gate_mask": e["mask"], "valid": valid})
        for c in v["counters"]:
            w, i = c["work"], c["idle"]
            ws, is_ = win_s(w), win_s(i)
            n = net_count(w["raw"], i["raw"], ws, is_ if i["windows"] else 0.0)
            fr = [f for f in (w["min_frac"], i["min_frac"]) if f is not None]
            crows.append({"schema": SCHEMA, "run_id": run_id,
                          "cell_id": e["cell"], "rep": r["rep"],
                          "phase": r["phase"], "pmu": c["pmu"],
                          "socket": c["socket"], "box": c["box_id"],
                          "event": c["event"], "work_raw": w["raw"],
                          "idle_raw": i["raw"], "work_window_s": ws,
                          "idle_window_s": is_, "net_count": n,
                          "per_read_op": ratio(n, v["read_ops"]),
                          "per_flush_op": ratio(n, v["flush_ops"]),
                          "work_enabled_ns": w["enabled_ns"],
                          "work_running_ns": w["running_ns"],
                          "idle_enabled_ns": i["enabled_ns"],
                          "idle_running_ns": i["running_ns"],
                          "min_window_running_frac": min(fr) if fr else None,
                          "available": 1 if (c["available"] and not w["bad_windows"]
                                             and not i["bad_windows"]) else 0})
        for ev, x in sorted(e["sums"].items()):
            srows.append({"run_id": run_id, "stage": r["stage"],
                          "cell_id": e["cell"], "rep": r["rep"],
                          "phase": r["phase"], "attempt": r.get("attempt", 0),
                          "switch": v.get("switch", "ioctl"),
                          "pmu": ev[0], "event": ev[1], "work_raw": x["work_raw"],
                          "idle_raw": x["idle_raw"], "work_window_s": x["work_s"],
                          "idle_window_s": x["idle_s"], "net_count": x["net"],
                          "per_read_op": ratio(x["net"], v["read_ops"]),
                          "per_flush_op": ratio(x["net"], v["flush_ops"]),
                          "bg_frac": x["bg_frac"], "boxes": x["boxes"],
                          "available": 1 if x["available"] else 0})

    def write_csv(name, cols, rs):
        with open(run_dir / name, "w", newline="") as f:
            wr = csv.writer(f)
            wr.writerow(cols)
            for x in rs:
                wr.writerow([fmt(x.get(c)) for c in cols])

    write_csv("result.csv", RESULT_COLS, rows)
    write_csv("counters.csv", COUNTER_COLS, crows)
    write_csv("phase_sums.csv", SUM_COLS, srows)

    switches = sorted({d["sum"].get("switch", "ioctl") for d in per
                       if d["sum"] is not None and d["rec"]["mode"] == "pmon"})
    gates = {
        "schema": SCHEMA, "run_id": run_id, "switches": switches,
        "thresholds": {"G1_min_running_frac": G1_MIN_FRAC, "G3_max_bg": G3_MAX_BG,
                       "G3_phases": list(G3_PHASES), "G4_max_rel": G4_MAX_REL,
                       "G5": [G5_ABS, G5_REL, G5_BW_REL], "G5_gated_alt": G5_GATED_ALT,
                       "G6": [G6_ABS, G6_REL]},
        "replays": [{"stage": e["rec"]["stage"], "cell_id": e["cell"],
                     "rep": e["rec"]["rep"], "mode": e["rec"]["mode"],
                     "phase": e["rec"]["phase"], "attempts": e["attempts"],
                     "dir": e["rec"].get("dir"), "mask": e["mask"], "why": e["why"],
                     "bg": e.get("bg"), "failed": bool(e.get("failed"))} for e in arms],
        "G4": [{"stage": k[0][0], "cell_id": k[0][1], "phase": k[1], **v}
               for k, v in sorted(g4.items())],
        "G5": g5, "B_crossprocess_stable": cross_stable,
        "G5_paired": g5p, "B2_paired_stable": paired_stable,
        # What stage C is gated on: the revised, paired G5 once B2 has run
        # (ds §4 revision); before that, B's cross-process verdict.
        "B_boundary_stable": stable,
        "G6": [{"stage": k[0], "cell_id": k[1], **v} for k, v in sorted(g6.items())],
    }
    with open(run_dir / "gates.json", "w") as f:
        json.dump(gates, f, indent=1, default=str)

    report = build_report(run_id, arms, perop_med, g4, g5, cross_stable, g5p,
                          paired_stable, g6, stable, switches)
    with open(run_dir / "report.txt", "w") as f:
        f.write(report)
    return gates, report


# ------------------------------------------------------------------ report ---

def build_report(run_id, arms, perop_med, g4, g5, cross_stable, g5p, paired_stable,
                 g6, stable, switches):
    L = []
    L.append("cold_read_window report -- run %s" % run_id)
    L.append("ds: doc/specs/2026-09-11-cold-read-window-ds.zh.md  (numbers live in "
             "doc/closed_issues/hdm_access.md, never in the ds)")
    L.append("counter switch(es) in this run: %s" % (", ".join(switches) or "none"))
    L.append("")
    L.append("== GATES (ds §5.3) ==")
    n_by = {}
    for e in arms:
        if e["rec"]["mode"] in ("pmon", "timing_only"):
            st = e["rec"]["stage"]
            n_by.setdefault(st, [0, 0, {}])
            n_by[st][0] += 1
            if e["mask"] or e.get("failed"):
                n_by[st][1] += 1
            for w in e["why"]:
                g = w.split(":")[0]
                n_by[st][2][g] = n_by[st][2].get(g, 0) + 1
    for st, (n, nbad, by) in sorted(n_by.items()):
        L.append("  stage %-6s %3d arm-rows, %3d with a failed gate %s" %
                 (st, n, nbad, " ".join("%s=%d" % kv for kv in sorted(by.items()))))
    retried = {(e["rec"]["stage"], e["rec"]["cell_id"], e["rec"]["rep"], e["rec"]["phase"])
               for e in arms if e["attempts"] > 1}
    if retried:
        L.append("  G3 reruns: %d replay(s) needed more than one attempt" % len(retried))
    for e in arms:
        if e.get("failed") and e["arm"] in ("", "base"):
            L.append("  FAILED replay: %s %s rep%s %s rc=%s" %
                     (e["rec"]["stage"], e["rec"]["cell_id"], e["rec"]["rep"],
                      e["rec"]["phase"], e["rec"].get("rc")))
    bad4 = [(k, v) for k, v in sorted(g4.items()) if v["ok"] is not True]
    L.append("  G4 (PMON vs timing_only read bw, <= %.0f%%): %d of %d (cell, phase) fail" %
             (100 * G4_MAX_REL, len(bad4), len(g4)))
    for (key, p), v in bad4[:40]:
        L.append("      %s %s %s: pmon %s vs timing %s GB/s" %
                 (key[0], key[1], p, fmt(v["pmon_med"], 4), fmt(v["timing_med"], 4)))
    bad6 = [(k, v) for k, v in sorted(g6.items()) if v["ok"] is False]
    na6 = [k for k, v in sorted(g6.items()) if v["ok"] is None]
    L.append("  G6 (sum of phases vs cycle, per read-op): %d of %d cells fail, "
             "%d not computable (no flush / read / cycle to compare)" %
             (len(bad6), len(g6), len(na6)))
    for (st, cell), v in sorted(g6.items()):
        if v["ok"] is not None and v.get("events"):
            used = next(iter(v["events"].values()))["phases"]
            if len(used) < 4:
                L.append("      %s %s: summed phases %s (the others were not run)" %
                         (st, cell, "+".join(used)))
    for (st, cell), v in bad6[:40]:
        ev = ", ".join("%s sum=%s cycle=%s" % (k, fmt(x["sum"], 3), fmt(x["cycle"], 3))
                       for k, x in v["events"].items() if x["ok"] is not True)
        L.append("      %s %s: %s" % (st, cell, ev))
    if g5:
        L.append("  G5 cross-process (stage B, 200 -> 2000 us): %s" %
                 ("STABLE" if cross_stable else "NOT STABLE"))
        for h, v in sorted(g5.items()):
            for ax in ("settle_axis", "drain_axis"):
                a = v[ax]
                L.append("      %s %s ok=%s cas_wr %s->%s dir_up %s->%s bw %s->%s" %
                         (h, ax, a["ok"], fmt(a["cas_wr"]["ref"], 3), fmt(a["cas_wr"]["alt"], 3),
                          fmt(a["dir_up"]["ref"], 3), fmt(a["dir_up"]["alt"], 3),
                          fmt(a["bw"]["ref"], 4), fmt(a["bw"]["alt"], 4)))
    if g5p:
        L.append("  G5 paired (stage B2, within-process alt - base; gated on the 2000 us "
                 "pairs): %s" % ("STABLE" if paired_stable else "NOT STABLE"))
        for k, v in sorted(g5p.items(), key=lambda kv: (kv[1]["home"], kv[1]["axis"], -kv[1]["alt"])):
            cw, du, bw = v.get("cas_wr", {}), v.get("dir_up", {}), v.get("bw", {})
            L.append("      h%d %-6s 200<->%-4d %-6s ok=%s  cas_wr %s->%s (d=%s, tol %s)  "
                     "dir_up d=%s  bw ratio-1=%s" %
                     (v["home"], v["axis"], v["alt"], "gated" if v["gated"] else "info",
                      v["ok"], fmt(cw.get("base_med"), 3), fmt(cw.get("alt_med"), 3),
                      fmt(cw.get("diff_med"), 3), fmt(cw.get("tol"), 3),
                      fmt(du.get("diff_med"), 3), fmt(bw.get("ratio_minus_1_med"), 3)))
    L.append("  stage C gate (B_boundary_stable): %s" %
             ({True: "STABLE -- C may run", False: "NOT STABLE -- do not start C; "
               "record and revise (ds §4)", None: "not decided"}[stable]))
    L.append("")
    L.append("Per-op values are NET (WORK - IDLE) / read_ops of the same replay (arm).")
    L.append("CAS_RD/read_op near 1 is a result to explain, not a gate (ds §5.3).")
    L.append("win_ms = mean counted window per box; edge_ms = the replay's summed hook time.")
    L.append("")

    by_cell = {}
    for e in arms:
        r = e["rec"]
        by_cell.setdefault((r["stage"], r["home"], r["threads"], e["cell"]), []).append(e)
    order_ph = {p: i for i, p in enumerate(("none",) + PHASES)}
    for key in sorted(by_cell):
        st, home, thr, cell = key
        es = by_cell[key]
        L.append("== %s  home=%d (%s)  threads=%d  settle=%sus  drain=%sus ==" %
                 (cell, home, "far" if home == 0 else "near", thr,
                  es[0]["settle"], es[0]["drain"]))
        L.append("  %-11s %3s %2s %8s %7s %7s %7s %7s %7s %7s %6s %9s %8s %4s" %
                 ("phase", "rep", "at", "rd_GB/s", "cas_rd", "cas_wr", "dir_lk", "dir_up",
                  "m2m_rd", "m2m_wr", "bg%", "win_ms", "edge_ms", "mask"))
        for e in sorted(es, key=lambda x: (order_ph.get(x["rec"]["phase"], 9), x["rec"]["rep"])):
            r, v = e["rec"], e["view"]
            if r["mode"] == "not_sampled":
                L.append("  %-11s %3s %2s  not_sampled (0 us tail)" % (r["phase"], r["rep"], ""))
                continue
            if r["mode"] == "legacy":
                Lg = r.get("legacy", {})
                L.append("  %-11s %3s %2s %8s cas_rd/op(wall incl flush)=%s cas_wr=%s" %
                         ("legacy", r["rep"], "", fmt(ratio(64 * (Lg.get("completed_ops") or 0) / 1e9,
                                                            Lg.get("cold_read_s")), 4),
                          fmt(ratio(Lg.get("imc_cas_rd"), Lg.get("completed_ops")), 4),
                          fmt(ratio(Lg.get("imc_cas_wr"), Lg.get("completed_ops")), 4)))
                continue
            if v is None:
                L.append("  %-11s %3s %2s  (no summary, rc=%s)" % (r["phase"], r["rep"],
                                                                 e["attempts"], r.get("rc")))
                continue
            vals = []
            for ev in KEY_EVENTS:
                x = e.get("sums", {}).get(ev)
                vals.append(fmt(ratio(x["net"], v["read_ops"]), 3) if x else "")
            win = ""
            if v.get("counters"):
                win = fmt(statistics.mean(win_s(c["work"]) for c in v["counters"]) * 1e3, 4)
            L.append("  %-11s %3s %2s %8s %7s %7s %7s %7s %7s %7s %6s %9s %8s %4s" %
                     ((r["phase"], r["rep"], e["attempts"], fmt(v["read_bw_GBs"], 4)) +
                      tuple(vals) +
                      (fmt(100 * e["bg"], 2) if e.get("bg") is not None else "",
                       win, fmt(v["edge_s"] * 1e3, 4) if e["arm"] == "" else "", e["mask"])))
        for p in PHASES:
            xs = [perop_med.get((st, cell, p, ev)) for ev in KEY_EVENTS]
            if all(x is None for x in xs):
                continue
            bws = [e["view"]["read_bw_GBs"] for e in es
                   if e["rec"]["phase"] == p and e["view"] is not None]
            L.append("  %-11s %3s %2s %8s %7s %7s %7s %7s %7s %7s" %
                     ((p, "med", "", fmt(med(bws), 4)) + tuple(fmt(x, 3) for x in xs)))
        tb = [e["view"]["read_bw_GBs"] for e in es
              if e["rec"]["mode"] == "timing_only" and e["view"] is not None]
        if tb:
            L.append("  %-11s %3s %2s %8s" % ("none", "med", "", fmt(med(tb), 4)))
        fl = [e for e in es if e["rec"]["phase"] == "flush" and e.get("sums")]
        if fl:
            parts = []
            for ev in KEY_EVENTS:
                val = med([ratio(e["sums"][ev]["net"], e["view"]["flush_ops"])
                           for e in fl if ev in e["sums"]])
                parts.append("%s=%s" % (SHORT[ev], fmt(val, 3)))
            L.append("  flush per flush_op (median): " + " ".join(parts))
        L.append("")
    return "\n".join(L) + "\n"


def main(argv=None):
    argv = sys.argv[1:] if argv is None else argv
    if len(argv) != 1:
        print(__doc__)
        return 2
    gates, report = reduce_run(argv[0])
    sys.stdout.write(report)
    return 0


if __name__ == "__main__":
    sys.exit(main())
