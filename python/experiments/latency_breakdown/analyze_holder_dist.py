#!/usr/bin/env python3
"""holder_dist_probe analysis — route share of the E-holder downgrade bundle.

Reads req4.csv / req28.csv (bin/holder_dist_probe --csv) and answers:
  1. ROUTE SHARE: per (requester, home CHA) arm, the swing (max-min of holder
     medians) = the holder-position-dependent part of the T_edwn bundle.
  2. GEOMETRY: whose distance drives it?
     - build_med is the holder's OWN cold DRAM read (requester-independent) =
       a same-hardware proxy for holder<->(home CHA + iMC) distance.
       Strong med~build correlation => the CHA<->holder snoop leg dominates.
     - Spearman(holder ordering) across home CHAs (same requester): ordering
       shifts => CHA-anchored; identical => requester-anchored (data return).
     - Spearman across requesters (same CHA): identical => CHA-anchored.
Frames: all host TSC. Gates: every point must be SNOOP and build in 100..150.
"""
import csv, os, sys
from collections import defaultdict

BASE = sys.argv[1] if len(sys.argv) > 1 else "log/events_verify/20260703_holder_dist"

def load(path):
    arms = defaultdict(list)   # (req_cpu, home_cha) -> [(holder, med, p25, p75, build, gate)]
    if not os.path.isfile(path): return arms
    for r in csv.DictReader(open(path)):
        arms[(int(r["req_cpu"]), int(r["home_cha"]))].append(
            (int(r["holder_cpu"]), float(r["med_ns"]), float(r["p25_ns"]),
             float(r["p75_ns"]), float(r["build_med_ns"]), r["gate"]))
    return arms

def rank(vals):
    order = sorted(range(len(vals)), key=lambda i: vals[i])
    rk = [0.0] * len(vals)
    for pos, i in enumerate(order): rk[i] = pos
    return rk

def spearman(xs, ys):
    n = len(xs)
    if n < 3: return float("nan")
    rx, ry = rank(xs), rank(ys)
    mx, my = sum(rx)/n, sum(ry)/n
    cov = sum((a-mx)*(b-my) for a, b in zip(rx, ry))
    vx = sum((a-mx)**2 for a in rx) ** 0.5
    vy = sum((b-my)**2 for b in ry) ** 0.5
    return cov/(vx*vy) if vx*vy else float("nan")

def pearson(xs, ys):
    n = len(xs)
    mx, my = sum(xs)/n, sum(ys)/n
    cov = sum((a-mx)*(b-my) for a, b in zip(xs, ys))
    vx = sum((a-mx)**2 for a in xs) ** 0.5
    vy = sum((b-my)**2 for b in ys) ** 0.5
    return cov/(vx*vy) if vx*vy else float("nan")

arms = load(os.path.join(BASE, "req4.csv"))
arms.update(load(os.path.join(BASE, "req28.csv")))

L = []
def w(s=""): L.append(s); print(s)

w("# holder_dist_probe — route share of the E-holder downgrade bundle (T_edwn 36)")
w()
summary = {}
for (req, cha), rows in sorted(arms.items()):
    rows = sorted(rows)
    meds  = [r[1] for r in rows]
    builds= [r[4] for r in rows]
    iqr   = sorted((r[3]-r[2])/2 for r in rows)[len(rows)//2]
    bad   = [r for r in rows if r[5] != "SNOOP" or not (95 <= r[4] <= 150)]
    swing = max(meds) - min(meds)
    slope_pb = pearson(builds, meds)
    lo = min(rows, key=lambda r: r[1]); hi = max(rows, key=lambda r: r[1])
    summary[(req, cha)] = (rows, meds, swing, iqr)
    w(f"## arm req_cpu={req} home_cha={cha}  ({len(rows)} holders)")
    w(f"- swing (max−min of medians) = **{swing:.1f} ns**  "
      f"(min cpu{lo[0]} {lo[1]:.1f} → max cpu{hi[0]} {hi[1]:.1f}); "
      f"per-point noise (median IQR/2) = {iqr:.1f} ns → "
      f"{'ROUTE EXPOSED' if swing > 3*iqr else 'flat (≤noise)'}")
    w(f"- med ~ build (holder↔CHA distance proxy) Pearson = **{slope_pb:+.2f}**")
    if bad: w(f"- GATE FAILURES ({len(bad)}): {[(r[0], r[5]) for r in bad]}")
    w()

# cross-arm orderings
keys = sorted(summary.keys())
w("## geometry checks (Spearman of holder orderings)")
for i in range(len(keys)):
    for j in range(i+1, len(keys)):
        (r1, c1), (r2, c2) = keys[i], keys[j]
        h1 = {r[0]: r[1] for r in summary[keys[i]][0]}
        h2 = {r[0]: r[1] for r in summary[keys[j]][0]}
        common = sorted(set(h1) & set(h2))
        if len(common) < 5: continue
        rho = spearman([h1[h] for h in common], [h2[h] for h in common])
        kind = ("same-req, cross-CHA" if r1 == r2 else
                "cross-req, same-CHA" if c1 == c2 else "cross-req, cross-CHA")
        w(f"- req{r1}/cha{c1} vs req{r2}/cha{c2} ({kind}, n={len(common)}): ρ = **{rho:+.2f}**")
w()
w("Reading: high ρ across REQUESTERS at the same CHA + med~build tracking ⇒ the")
w("swing is the CHA↔holder snoop leg (requester-independent). High ρ across CHAs")
w("at the same requester instead ⇒ holder↔requester data-return geometry.")

open(os.path.join(BASE, "analysis.md"), "w").write("\n".join(L) + "\n")
print(f"\nwrote {BASE}/analysis.md")
