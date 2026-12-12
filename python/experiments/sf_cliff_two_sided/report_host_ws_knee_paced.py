#!/usr/bin/env python3
"""Tabulate one fixed-rate host_ws_knee campaign and judge E1-E5 / E0.

Design spec: doc/specs/2026-09-11-fixed-rate-ws-rerun-ds.zh.md §6 (the
expected shapes, written before the run).  Results owner:
doc/opened_issues/fixed_rate_ws_rerun/README.md, Part A.

    python3 python/experiments/sf_cliff_two_sided/report_host_ws_knee_paced.py \
        log/sf_cliff_two_sided/<stamp>_paced

Writes <campaign>/campaign_report.md and prints it.  Reads only the run
directories' result.csv / manifest.json and campaign.json; never re-gates a
cell.

TWO ONSET RULES, KEPT APART.  `knee (frozen)` is plan §7's rule, imported
from plot_host_ws_knee.py: baseline = the valid points at W <= 2 MiB.  It
assumes those rungs are undamaged; when the damage starts below 2 MiB the
baseline absorbs it and the rule answers "no knee" although the latency has
more than quadrupled.  `onset (solo)` is a SUPPLEMENTARY rule, labelled as
such wherever it is printed: the first W whose median serialized latency
exceeds the ladder's own solo median by max(5 ns, 3 x the solo cells'
stdev), confirmed by the next rung.  It is what the tables below use to
compare ladders; it never overwrites the frozen verdict.
"""
import csv
import json
import math
import os
import statistics
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
from plot_host_ws_knee import build_summary, knee_latency, knee_bw  # noqa: E402

MIB = 2 ** 20
OLD_BAND = (3.5, 3.75)          # the 2026-08-14 knee band (spec check 12, E4)
E1_BAND = (3.25, 3.75)          # spec E1


def fnum(v):
    try:
        return float(v)
    except (TypeError, ValueError):
        return float("nan")


def med(xs):
    xs = [x for x in xs if x == x]
    return statistics.median(xs) if xs else float("nan")


def ladder(run_dir):
    rows = list(csv.DictReader(open(os.path.join(run_dir, "result.csv"))))
    man = {}
    mp = os.path.join(run_dir, "manifest.json")
    if os.path.isfile(mp):
        man = json.load(open(mp))
    ok = [r for r in rows if r["rc"] == "0"]
    solo_lat = [fnum(r["latency_ns_avg"]) for r in ok
                if r["arm"].startswith("solo") and r["mode"] == "lat"]
    solo_bw = [fnum(r["bw_gib_s"]) for r in ok
               if r["arm"].startswith("solo") and r["mode"] == "bw"]
    pts = {}
    for r in ok:
        if r["arm"] != "co":
            continue
        w = int(r["host_ws_bytes"])
        p = pts.setdefault(w, {"lat": [], "bw": [], "h2d": [], "host": [],
                               "minw": [], "ratio": [], "ok": 0, "sat": 0,
                               "n": 0})
        p["n"] += 1
        p["host"].append(fnum(r["host_gib_s"]))
        p["minw"].append(fnum(r["host_min_worker_gib_s"]))
        if r.get("host_rate_ratio"):
            p["ratio"].append(fnum(r["host_rate_ratio"]))
        p["ok"] += r.get("rate_ok") == "1"
        p["sat"] += r.get("host_saturated") == "1"
        if r["mode"] == "lat":
            p["lat"].append(fnum(r["latency_ns_avg"]))
            if r["h2d_per_op"] != "":
                p["h2d"].append(fnum(r["h2d_per_op"]))
        else:
            p["bw"].append(fnum(r["bw_gib_s"]))
    summ = build_summary(rows, os.path.basename(run_dir))
    k_lat, k_note = knee_latency(summ)
    k_bw, _ = knee_bw(summ)
    s_med = med(solo_lat)
    s_sd = statistics.stdev(solo_lat) if len(solo_lat) > 1 else 0.0
    thr = s_med + max(5.0, 3.0 * s_sd)
    ws = sorted(pts)
    hot = [med(pts[w]["lat"]) > thr for w in ws]
    onset = next((ws[i] for i in range(len(ws) - 1) if hot[i] and hot[i + 1]),
                 None)
    return {"name": os.path.basename(run_dir), "rows": rows, "manifest": man,
            "pts": pts, "solo_lat": s_med, "solo_sd": s_sd,
            "solo_bw": med(solo_bw), "knee_frozen": k_lat,
            "knee_note": k_note, "knee_bw": k_bw, "onset": onset,
            "onset_thr": thr, "summary": summ}


def mib(b):
    return "none" if b is None else "%g" % (b / MIB)


def table(L):
    out = ["| W MiB/core | lat ns (med) | vs solo | H2D/op (lat) | bw GiB/s | "
           "host GiB/s | rate ratio | ok/sat/n |",
           "|---|---|---|---|---|---|---|---|"]
    for w in sorted(L["pts"]):
        p = L["pts"][w]
        lat = med(p["lat"])
        r = ("%.3f-%.3f" % (min(p["ratio"]), max(p["ratio"]))
             if p["ratio"] else "-")
        out.append("| %.2f | %.1f | %.2f | %.3f | %.3f | %.1f | %s | %d/%d/%d |"
                   % (w / MIB, lat, lat / L["solo_lat"], med(p["h2d"]),
                      med(p["bw"]), med(p["host"]), r, p["ok"], p["sat"],
                      p["n"]))
    return "\n".join(out)


def main():
    camp = os.path.abspath(sys.argv[1])
    cj = json.load(open(os.path.join(camp, "campaign.json")))
    Ls = {}
    for st in cj.get("steps", []):
        d = os.path.join(camp, st["name"])
        if os.path.isfile(os.path.join(d, "result.csv")):
            Ls[st["name"]] = ladder(d)

    def pick(prefix):
        return next((v for k, v in Ls.items() if k.startswith(prefix)), None)

    A0, A1, A1b = pick("A0_"), pick("A1_"), pick("A1b_")
    A2, A3, A4 = pick("A2_"), pick("A3_"), pick("A4_")

    lines = ["# host_ws_knee fixed-rate campaign -- %s" % os.path.basename(camp),
             "",
             "Generated by `report_host_ws_knee_paced.py` from `result.csv` / "
             "`campaign.json`; nothing re-gated.  Spec: "
             "`doc/specs/2026-09-11-fixed-rate-ws-rerun-ds.zh.md`.",
             "",
             "`knee (frozen)` is plan §7's rule (baseline = W <= 2 MiB). "
             "`onset (solo)` is a SUPPLEMENTARY rule: first W whose median "
             "latency exceeds the solo median by max(5 ns, 3 sd), confirmed by "
             "the next rung.",
             "",
             "| ladder | offered | prefetch | solo lat ns | solo bw GiB/s | "
             "knee (frozen) | onset (solo) | lat @4 MiB | vs solo @4 |",
             "|---|---|---|---|---|---|---|---|---|"]
    for name, L in Ls.items():
        m = L["manifest"]
        tgt = m.get("host_rate_gib_s_target", "?")
        top = max(L["pts"]) if L["pts"] else None
        lat4 = med(L["pts"][top]["lat"]) if top else float("nan")
        lines.append("| %s | %s | %s | %.2f | %.4f | %s | %s | %.1f | %.2f |"
                     % (name, "unpaced" if tgt in (-1, "-1", None) else
                        "%g GiB/s" % tgt, m.get("host_prefetch", "?"),
                        L["solo_lat"], L["solo_bw"], mib(L["knee_frozen"]),
                        mib(L["onset"]), lat4, lat4 / L["solo_lat"]))
    lines.append("")
    if cj.get("admission"):
        c = cj["admission"][0]
        lines.append("Admission (from A0): worker floor %.3f GiB/s, R=192 "
                     "needs %.3f/worker <= %.3f -> %s."
                     % (c["worker_floor_gib_s"], c["R_per_worker"],
                        0.8 * c["worker_floor_gib_s"], c["ok"]))
    if A1b:
        top = max(A1b["pts"])
        f = med(A1b["pts"][top]["minw"])
        lines.append("Admission recomputed from A1b's 4 MiB co cells (healthy "
                     "device): floor %.3f GiB/s, 0.8 x = %.3f; R=192 needs "
                     "3.000 -> %s; R=96 needs 1.500 -> %s."
                     % (f, 0.8 * f, 3.0 <= 0.8 * f, 1.5 <= 0.8 * f))
    lines.append("")
    for name, L in Ls.items():
        lines += ["## %s" % name, "",
                  "solo %.2f ns (sd %.2f), onset threshold %.1f ns; frozen "
                  "knee note: %s" % (L["solo_lat"], L["solo_sd"],
                                     L["onset_thr"], L["knee_note"]),
                  "", table(L), ""]

    # ---- spec §6, one line each -------------------------------------------
    def verdict(tag, text, ok, ev):
        lines.append("| %s | %s | **%s** | %s |" % (
            tag, text, "n/a" if ok is None else
            ("SUPPORTED" if ok else "NOT SUPPORTED"), ev))

    lines += ["## Expected shapes (spec §6)", "",
              "| # | expected | verdict | evidence |", "|---|---|---|---|"]
    if A2:
        low = [w for w in A2["pts"] if w <= 2 * MIB]
        same = all(abs(med(A2["pts"][w]["lat"]) - A2["solo_lat"]) < 1.0
                   and med(A2["pts"][w]["h2d"]) < 0.01 for w in low)
        on = A2["onset"]
        verdict("E1", "A2 equals solo at W <= 2 MiB (H2D 0), knee in "
                "3.25-3.75", same and on is not None and
                E1_BAND[0] <= on / MIB <= E1_BAND[1],
                "onset (solo) %s MiB/core; lat at 2.0 = %.1f ns, H2D %.3f"
                % (mib(on), med(A2["pts"][2 * MIB]["lat"]),
                   med(A2["pts"][2 * MIB]["h2d"])))
    if A2 and A3:
        ws = sorted(A2["pts"])
        i2 = ws.index(A2["onset"]) if A2["onset"] in ws else None
        i3 = ws.index(A3["onset"]) if A3["onset"] in ws else None
        top = ws[-1]
        d2, d3 = (med(A2["pts"][top]["lat"]) / A2["solo_lat"],
                  med(A3["pts"][top]["lat"]) / A3["solo_lat"])
        verdict("E2", "A3's onset within one rung of A2's; A3's 4 MiB "
                "damage smaller", None if i2 is None or i3 is None else
                (abs(i2 - i3) <= 1 and d3 < d2),
                "onset A2 %s / A3 %s MiB/core; x solo at 4 MiB A2 %.2f / "
                "A3 %.2f" % (mib(A2["onset"]), mib(A3["onset"]), d2, d3))
    for L in (A2, A3):
        if not L:
            continue
        agg = [x for w in L["pts"] for x in L["pts"][w]["host"]]
        n = sum(p["n"] for p in L["pts"].values())
        nok = sum(p["ok"] for p in L["pts"].values())
        verdict("E3", "%s: host_gib_s spread <= 10 %%, every rate_ok = 1"
                % L["name"], (max(agg) / min(agg) <= 1.10 and nok == n),
                "host %.1f-%.1f GiB/s (max/min %.4f), rate_ok %d/%d"
                % (min(agg), max(agg), max(agg) / min(agg), nok, n))
    if A1:
        on = A1["onset"]
        verdict("E4", "A1 (prefetch on, unpaced) reproduces the 2026-08-14 "
                "knee band %s MiB/core" % (OLD_BAND,),
                on is not None and OLD_BAND[0] <= on / MIB <= OLD_BAND[1],
                "frozen knee %s; onset (solo) %s MiB/core"
                % (mib(A1["knee_frozen"]), mib(on)))
    for L in (A2, A3):
        if not L:
            continue
        bws = [med(p["bw"]) for p in L["pts"].values()]
        verdict("E5", "%s: device open-loop bandwidth flat (max/min <= 1.05)"
                % L["name"], max(bws) / min(bws) <= 1.05,
                "%.3f-%.3f GiB/s" % (min(bws), max(bws)))
    if A1b and A2:
        ws = sorted(A2["pts"])
        a, b = A1b["onset"], A2["onset"]
        apart = (a in ws and b in ws and abs(ws.index(a) - ws.index(b)) > 1)
        verdict("E0", "the paced onset and the unpaced (prefetch-off) onset "
                "sit in DIFFERENT bands (> 1 rung apart)",
                None if a is None or b is None else apart,
                "onset A1b %s / A2 %s MiB/core; lat at the A1b onset rung: "
                "A1b %.1f vs A2 %.1f ns"
                % (mib(a), mib(b),
                   med(A1b["pts"][a]["lat"]) if a else float("nan"),
                   med(A2["pts"][a]["lat"]) if a and a in A2["pts"]
                   else float("nan")))
    text = "\n".join(lines) + "\n"
    print(text)
    out = os.path.join(camp, "campaign_report.md")
    try:
        with open(out, "w") as f:
            f.write(text)
        print("wrote", out)
    except OSError as e:
        print("could not write %s: %s" % (out, e), file=sys.stderr)


if __name__ == "__main__":
    main()
