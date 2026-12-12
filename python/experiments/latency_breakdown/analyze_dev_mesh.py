#!/usr/bin/env python3
"""
analyze_dev_mesh.py — device-DRAM-residual mesh test (Part B) analysis.

Reads two cha_mesh_probe --dev-read CSVs taken from two requester cores on the
SAME socket (home = that socket's DRAM, SF-miss). Each CSV has both a HOST column
(e2e_med_ns, TSC frame, anchored to the requesting core) and a DEVICE column
(dev_med_ns, FPGA frame, the device RdCurr AR->R, anchored to the fixed CXL bridge).

Discriminator (device_dram_residual_mesh_route.md §3, §6):
  (b) mesh route to the FIXED CXL-bridge tile:
        device dev_ns is SLOPED vs CHA index AND requester-(host-core)-INVARIANT
        (dev_ns from core A == from core B), while the HOST e2e gradient FLIPS.
  (a)/baseline:
        device dev_ns is FLAT vs CHA index.

Usage: analyze_dev_mesh.py A=fileA.csv B=fileB.csv
"""
import sys, csv, math


def load(path):
    rows = {}
    with open(path) as f:
        for r in csv.DictReader(f):
            rows[int(r["cha"])] = {k: float(v) for k, v in r.items()}
    return rows


def linfit(xs, ys):
    n = len(xs); sx = sum(xs); sy = sum(ys)
    sxx = sum(x * x for x in xs); sxy = sum(x * y for x, y in zip(xs, ys))
    d = n * sxx - sx * sx
    if d == 0:
        return 0.0, sy / n, 0.0, 0.0
    m = (n * sxy - sx * sy) / d; b = (sy - m * sx) / n
    ybar = sy / n
    ss_tot = sum((y - ybar) ** 2 for y in ys)
    ss_res = sum((y - (m * x + b)) ** 2 for x, y in zip(xs, ys))
    r2 = 1 - ss_res / ss_tot if ss_tot > 0 else 0.0
    return m, b, r2, math.sqrt(ss_res / n)


def pearson(a, b):
    n = len(a); ma = sum(a) / n; mb = sum(b) / n
    ca = [x - ma for x in a]; cb = [x - mb for x in b]
    num = sum(x * y for x, y in zip(ca, cb))
    da = math.sqrt(sum(x * x for x in ca)); db = math.sqrt(sum(x * x for x in cb))
    return num / (da * db) if da > 0 and db > 0 else 0.0


def main():
    args = {}
    for a in sys.argv[1:]:
        k, v = a.split("=", 1)
        args[k] = load(v)
    labels = list(args.keys())
    assert len(labels) == 2, "need exactly two LABEL=csv args"
    A, B = labels
    chas = sorted(set(args[A]) & set(args[B]))
    xs = [float(c) for c in chas]

    def col(lab, name):
        return [args[lab][c][name] for c in chas]

    print(f"=== {len(chas)} common CHAs; requester cores {A}, {B} (same socket) ===\n")
    for name, nice in [("e2e_med_ns", "HOST e2e_med (TSC frame, core-anchored)"),
                       ("dev_med_ns", "DEVICE RdCurr AR->R (FPGA frame, bridge-anchored)")]:
        print(f"-- {nice} --")
        for lab in labels:
            ys = col(lab, name)
            m, b, r2, jit = linfit(xs, ys)
            print(f"   {lab}: slope {m:+.3f} ns/step  R^2 {r2:.2f}  jitter {jit:.2f}  "
                  f"near(cha{chas[0]})={ys[0]:.1f} far(cha{chas[-1]})={ys[-1]:.1f}  span={ys[-1] - ys[0]:+.1f}")
        r = pearson(col(A, name), col(B, name))
        v = ("FLIP (requester-relative)" if r < -0.2
             else "INVARIANT (same profile)" if r > 0.5 else "uncorrelated")
        print(f"   cross-requester Pearson({A},{B}) = {r:+.2f}  -> {v}\n")

    print("-- does the device gradient follow a host core? --")
    for lab in labels:
        print(f"   {lab}: Pearson(dev, host-e2e) = {pearson(col(lab, 'dev_med_ns'), col(lab, 'e2e_med_ns')):+.2f}")
    print(f"   cross: Pearson(dev[{A}], host-e2e[{B}]) = {pearson(col(A, 'dev_med_ns'), col(B, 'e2e_med_ns')):+.2f}")

    print("\n=== VERDICT ===")
    dm_a = linfit(xs, col(A, "dev_med_ns")); dm_b = linfit(xs, col(B, "dev_med_ns"))
    dev_r = pearson(col(A, "dev_med_ns"), col(B, "dev_med_ns"))
    host_r = pearson(col(A, "e2e_med_ns"), col(B, "e2e_med_ns"))
    # The robust discriminator is REPRODUCIBILITY-ACROSS-REQUESTERS, not the
    # slope R^2: dev_ns is quantized to 2.5 ns (1 FPGA cycle), which depresses R^2
    # but not the cross-requester Pearson (it averages out). A FLAT residual (a)
    # would give dev cross-requester Pearson ~= 0 (no reproducible per-CHA shape).
    dev_structured = dev_r > 0.5            # reproducible per-CHA gradient
    devA = col(A, "dev_med_ns"); span_a = max(devA) - min(devA)
    near_cha = chas[devA.index(min(devA))]  # bridge-nearest CHA (min device latency)
    far_cha = chas[devA.index(max(devA))]
    print(f"  device reproducible per-CHA structure : cross-requester Pearson {dev_r:+.2f}  -> {'YES' if dev_structured else 'no (flat noise)'}")
    print(f"  device requester-invariant (no flip)  : same {dev_r:+.2f}  (a flat residual would give ~0)")
    print(f"  device gradient                        : slope {dm_a[0]:+.3f}/{dm_b[0]:+.3f} ns/step, span {span_a:.1f} ns (jitter {dm_a[3]:.1f})")
    print(f"  host requester flip                    : Pearson {host_r:+.2f}  -> {'FLIPS' if host_r < -0.2 else 'no flip'}")
    print(f"  bridge localization (min dev latency)  : near CHA {near_cha} ({min(devA):.0f} ns), far CHA {far_cha} ({max(devA):.0f} ns)")
    if dev_structured and host_r < -0.2:
        print("  => (b) CONFIRMED: the device read has a reproducible, requester-INVARIANT")
        print("     per-CHA gradient while the host gradient FLIPS. The device-DRAM residual's")
        print("     CHA-dependence is a mesh route to the FIXED CXL-bridge tile, not core-anchored.")
        print("     (A flat speculation/baseline offset (a) cannot produce this CHA structure.)")
    elif dev_r < 0.3 and span_a < 3 * dm_a[3]:
        print("  => (a)/baseline: device latency is FLAT / no reproducible CHA structure.")
    else:
        print("  => partial: device structure present but weak; report Pearson + span.")


main()
