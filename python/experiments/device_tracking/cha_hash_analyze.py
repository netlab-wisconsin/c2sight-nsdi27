#!/usr/bin/env python3
"""Analyze a cha_hash_probe CSV: is the PA->CHA hash the same for device
(CXL.cache D2H) requests / device-tracking snoops as for host requests?

The probe's per-line verdicts are naive argmaxes; off-diagonal M3 cells are
polluted by per-round IPI kernel cachelines that hash to FIXED CHAs. Those
are PA-independent, so this script removes them as common mode: for each
(meas, socket, slot, cha) take the median across test lines, subtract, and
look at which CHA the residual selects per line. A real PA-hashed structure
tracks the host hash line by line; a fixed structure collapses to one CHA
for every line (and mostly vanishes in the residual).

Usage: python3 cha_hash_analyze.py /tmp/cha_hash_sweep.csv
"""

import csv
import statistics
import sys
from collections import defaultdict

SLOTS = ["tor_ia", "req_rd", "snp_sent", "dir_lkp"]


def load(path):
    # data[meas][line][socket][cha] = [tor_ia, req_rd, snp_sent, dir_lkp]
    data = defaultdict(lambda: defaultdict(lambda: defaultdict(dict)))
    with open(path) as f:
        for row in csv.DictReader(f):
            data[row["meas"]][int(row["line"])][int(row["socket"])][
                int(row["cha"])
            ] = [int(row[s]) for s in SLOTS]
    return data


def vec(data, meas, line, sock, slot):
    si = SLOTS.index(slot)
    cell = data[meas][line][sock]
    return {cha: v[si] for cha, v in cell.items()}


def argmax(d):
    if not d:
        return -1, 0
    cha = max(d, key=lambda c: d[c])
    return cha, d[cha]


def common_mode(data, meas, sock, slot, lines):
    """median across lines, per cha"""
    per_cha = defaultdict(list)
    for t in lines:
        for cha, v in vec(data, meas, t, sock, slot).items():
            per_cha[cha].append(v)
    return {cha: statistics.median(vs) for cha, vs in per_cha.items()}


def residual_argmax(data, meas, sock, slot, lines):
    """per-line argmax after subtracting the cross-line median"""
    cm = common_mode(data, meas, sock, slot, lines)
    out = {}
    for t in lines:
        v = vec(data, meas, t, sock, slot)
        res = {cha: v.get(cha, 0) - cm.get(cha, 0) for cha in v}
        out[t] = argmax(res)
    return out


def main():
    path = sys.argv[1] if len(sys.argv) > 1 else "/tmp/cha_hash_sweep.csv"
    data = load(path)
    lines = sorted(data["m1_s0"].keys())

    # --- host hash (reference) ---
    host = {0: {}, 1: {}}
    for s in (0, 1):
        for t in lines:
            host[s][t] = argmax(vec(data, f"m1_s{s}", t, s, "tor_ia"))[0]
    print("host hash   S0:", " ".join(f"{host[0][t]:02d}" for t in lines))
    print("host hash   S1:", " ".join(f"{host[1][t]:02d}" for t in lines))
    same = all(host[0][t] == host[1][t] for t in lines)
    print(f"S0 == S1 host hash: {'YES' if same else 'NO'}\n")

    # --- M2: device request path (home socket REQ_RD, raw argmax: clean) ---
    m2 = {}
    m2_match = 0
    for t in lines:
        c0, d0 = argmax(vec(data, "m2_dev", t, 0, "req_rd"))
        c1, d1 = argmax(vec(data, "m2_dev", t, 1, "req_rd"))
        home, cha, d = (0, c0, d0) if d0 >= d1 else (1, c1, d1)
        m2[t] = (home, cha, d)
        m2_match += cha == host[home][t]
    print("M2 dev req :", " ".join(f"{m2[t][1]:02d}" for t in lines))
    print(f"M2 match host hash: {m2_match}/{len(lines)} "
          f"(home=S{m2[lines[0]][0]}, signal {m2[lines[0]][2]})\n")

    # --- M3 cells: residual analysis ---
    for meas, sock, slot, label in [
        ("m3t_s0c0", 0, "snp_sent", "home dir entry  (S0 store, S0 count, test)"),
        ("m3t_s1c0", 0, "snp_sent", "home dir entry  (S1 store, S0 count, test)"),
        ("m3t_s1c0", 0, "req_rd",   "home RFO arrival(S1 store, S0 count, test)"),
        ("m3t_s0c1", 1, "snp_sent", "S1-side snoops  (S0 store, S1 count, test)"),
        ("m3d_s0c1", 1, "snp_sent", "S1-side snoops  (S0 store, S1 count, DIFF)"),
        ("m3d_s1c1", 1, "snp_sent", "S1-side snoops  (S1 store, S1 count, DIFF)"),
        ("m3t_s0c1", 1, "dir_lkp",  "S1 dir lookups  (S0 store, S1 count, test)"),
    ]:
        if meas not in data:
            continue
        ra = residual_argmax(data, meas, sock, slot, lines)
        raw = {t: argmax(vec(data, meas, t, sock, slot)) for t in lines}
        match = sum(ra[t][0] == host[sock][t] for t in lines)
        sig = statistics.median([ra[t][1] for t in lines])
        print(f"{label}  [{meas}/{slot} S{sock}]")
        print("  raw argmax :", " ".join(f"{raw[t][0]:02d}" for t in lines))
        print("  residual   :", " ".join(f"{ra[t][0]:02d}" for t in lines))
        print("  host hash  :", " ".join(f"{host[sock][t]:02d}" for t in lines))
        print(f"  residual matches host hash: {match}/{len(lines)} "
              f"(median residual peak {sig:.0f})\n")


if __name__ == "__main__":
    main()
