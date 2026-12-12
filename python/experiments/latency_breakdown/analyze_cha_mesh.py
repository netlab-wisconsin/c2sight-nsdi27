#!/usr/bin/env python3
"""Analyze cha_mesh_probe output for Bucket 1 / events 2 + 6 (mesh route).

For each requester CSV (cha,n_lines,e2e_med_ns,e2e_mean_ns,residency_ns,
front_ns,tor_ins,uncore_mhz from bin/cha_mesh_probe):

  * fit e2e_med vs CHA index -> slope (ns per CHA-index step), intercept, R^2
  * near/far delta = max - min e2e_med across CHAs
  * SIGNAL vs FLAT gate: delta vs a jitter floor (default 3 ns; the host TSC
    bracket median is ~1 ns-stable on a pinned clock, see latency_refs r_nop)
  * if residency present: how the spread splits between the requester front-end
    (front = e2e_mean - R_req) and the home/memory side (R_req)

With >= 2 requester CSVs it cross-correlates their per-CHA e2e_med profiles. A
NEGATIVE correlation proves the gradient is requester-relative (the near/far
order flips with the core) => mesh route, not a per-CHA memory artifact.

NOTE: this yields a near/far delta and a per-CHA-index slope (a distance
PROXY), NOT a literal ns/hop — this part has no CHA->mesh-coordinate map, so
hops cannot be counted (event_06_mesh_route.md).

Usage: python3 python/experiments/latency_breakdown/analyze_cha_mesh.py LABEL=FILE [LABEL=FILE ...]
       python3 python/experiments/latency_breakdown/analyze_cha_mesh.py cpu0=a.csv cpu28=b.csv
"""
import sys, csv, math


def load(path):
    rows = []
    with open(path) as f:
        for r in csv.DictReader(f):
            rows.append({k: float(v) for k, v in r.items()})
    rows.sort(key=lambda d: d["cha"])
    return rows


def linfit(xs, ys):
    n = len(xs)
    mx, my = sum(xs) / n, sum(ys) / n
    sxx = sum((x - mx) ** 2 for x in xs)
    sxy = sum((x - mx) * (y - my) for x, y in zip(xs, ys))
    syy = sum((y - my) ** 2 for y in ys)
    slope = sxy / sxx if sxx else 0.0
    inter = my - slope * mx
    r2 = (sxy * sxy) / (sxx * syy) if sxx and syy else 0.0
    # residual std (jitter proxy after removing the linear trend)
    resid = [y - (inter + slope * x) for x, y in zip(xs, ys)]
    rstd = math.sqrt(sum(e * e for e in resid) / n) if n else 0.0
    return slope, inter, r2, rstd


def pearson(a, b):
    n = len(a)
    ma, mb = sum(a) / n, sum(b) / n
    num = sum((x - ma) * (y - mb) for x, y in zip(a, b))
    da = math.sqrt(sum((x - ma) ** 2 for x in a))
    db = math.sqrt(sum((y - mb) ** 2 for y in b))
    return num / (da * db) if da and db else 0.0


def main(argv):
    if len(argv) < 2 or "=" not in argv[1]:
        print(__doc__)
        return 2
    jitter = 3.0
    sets = {}
    for a in argv[1:]:
        if a.startswith("--jitter="):
            jitter = float(a.split("=", 1)[1]); continue
        label, path = a.split("=", 1)
        sets[label] = load(path)

    profiles = {}
    for label, rows in sets.items():
        chas = [r["cha"] for r in rows]
        med = [r["e2e_med_ns"] for r in rows]
        slope, inter, r2, rstd = linfit(chas, med)
        lo_i = min(range(len(med)), key=lambda i: med[i])
        hi_i = max(range(len(med)), key=lambda i: med[i])
        delta = med[hi_i] - med[lo_i]
        verdict = "SIGNAL" if delta > jitter and delta > 3 * rstd else \
                  ("WEAK" if delta > jitter else "FLAT")
        profiles[label] = {r["cha"]: r["e2e_med_ns"] for r in rows}
        print(f"\n=== requester {label}  ({len(rows)} CHAs) ===")
        print(f"  e2e_med: near CHA{int(chas[lo_i]):>2} = {med[lo_i]:.1f} ns"
              f"   far CHA{int(chas[hi_i]):>2} = {med[hi_i]:.1f} ns"
              f"   near/far delta = {delta:.1f} ns")
        print(f"  fit vs CHA index: slope = {slope:+.3f} ns/step   R^2 = {r2:.2f}"
              f"   residual jitter = {rstd:.2f} ns")
        print(f"  verdict: {verdict}  (delta {delta:.1f} vs jitter {jitter} "
              f"and 3x residual {3*rstd:.1f})")
        has_res = any(r.get("residency_ns", -1) > 0 for r in rows)
        if has_res:
            rr = [r["residency_ns"] for r in rows if r["residency_ns"] > 0]
            fr = [r["front_ns"] for r in rows if r["residency_ns"] > 0]
            crr = [r["cha"] for r in rows if r["residency_ns"] > 0]
            s_rr, _, r2_rr, _ = linfit(crr, rr)
            s_fr, _, r2_fr, _ = linfit(crr, fr)
            print(f"  split: R_req mean={sum(rr)/len(rr):.1f} ns "
                  f"(slope {s_rr:+.3f}, R^2 {r2_rr:.2f});  "
                  f"front mean={sum(fr)/len(fr):.1f} ns "
                  f"(slope {s_fr:+.3f}, R^2 {r2_fr:.2f})")

    labels = list(profiles)
    if len(labels) >= 2:
        print("\n=== cross-requester (requester-relativity) ===")
        for i in range(len(labels)):
            for j in range(i + 1, len(labels)):
                a, b = labels[i], labels[j]
                common = sorted(set(profiles[a]) & set(profiles[b]))
                va = [profiles[a][c] for c in common]
                vb = [profiles[b][c] for c in common]
                r = pearson(va, vb)
                tag = ("FLIP (requester-relative => mesh route)" if r < -0.2 else
                       "SAME order (per-CHA artifact?)" if r > 0.5 else "mixed")
                print(f"  {a} vs {b}: per-CHA e2e_med Pearson r = {r:+.2f}  -> {tag}")
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv))
