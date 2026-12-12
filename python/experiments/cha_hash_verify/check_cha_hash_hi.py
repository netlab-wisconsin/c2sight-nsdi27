#!/usr/bin/env python3
"""Verdicts for doc/specs/2026-08-22-cha-hash-hi-mechanism-ds.zh.md §5 (V1-V4, V8)
and §6 (H1-H4, H6). H5/H7/H8 are filled by hand (device arm, other rig, literature).

Usage:
  check_cha_hash_hi.py --dram-map <addr_map.txt> --scan-dir <dir> --run <dir> [--nail-dir <dir>]
  check_cha_hash_hi.py --selftest
"""
import argparse, csv, json, os, sys
from collections import Counter


def read_csv(p):
    return list(csv.DictReader(open(p))) if os.path.exists(p) else []


def read_delta(p):
    d = {}
    for ln in open(p):
        t = ln.split()
        if len(t) == 3 and t[0] == "delta":
            d[int(t[1])] = int(t[2])
    return d


def read_json(p):
    return json.load(open(p)) if os.path.exists(p) else {}


def h1(dram, scan):
    """H1: 24/24 identical. H1': only bit 4 differs. H1'': some low bit differs."""
    bits = sorted(b for b in range(6, 30) if b in dram and b in scan)
    diff = {b: dram[b] ^ scan[b] for b in bits if dram[b] != scan[b]}
    if len(bits) < 24:
        return "H1", False, "only %d/24 delta entries present in both maps" % len(bits)
    if not diff:
        return "H1", True, "24/24 delta entries identical (M1/M3 on bits 6-29)"
    if all(v == 16 for v in diff.values()):
        return "H1'", True, "differs ONLY in bit 4 on PA bits %s (M3 shape)" % sorted(diff)
    return "H1''", True, "differs in bits 0-3 on PA bits %s -> M2 shape, HDM has its own low table" % sorted(diff)


def score(a):
    out = []   # (id, ok, text)
    dram = read_delta(a.dram_map)
    scan = read_delta(os.path.join(a.scan_dir, "addr_map.txt")) if a.scan_dir else {}
    sv = read_json(os.path.join(a.scan_dir, "verdict.json")) if a.scan_dir else {}
    wins = read_csv(os.path.join(a.run, "csv", "windows.csv"))
    rnd = read_csv(os.path.join(a.run, "csv", "random.csv"))
    req = read_csv(os.path.join(a.run, "csv", "requester.csv"))
    home = read_csv(os.path.join(a.run, "csv", "requester_home.csv"))
    ho = read_csv(os.path.join(a.run, "holdout.csv"))

    # V1 localisation rate, per arm
    for name, rows in (("windows", wins), ("random", rnd)):
        n = len(rows); u = sum(int(r["localized"]) == 0 for r in rows)
        out.append(("V1_" + name, n > 0 and u <= max(1, n // 100), "%d/%d unlocalized" % (u, n)))
    # V2 phantom
    ph = [r for r in wins + rnd if int(r["cha_meas"]) >= 32]
    out.append(("V2", len(ph) == 0, "%d lines on CHA>=32" % len(ph)))
    # V3 coverage: 16 HDM windows 0x102..0x111, all localized
    have = {int(r["win_id"]) for r in wins if int(r["localized"]) == 1}
    want = set(range(0x102, 0x112))
    out.append(("V3", want <= have, "HDM windows localized %d/16, missing %s" %
                (len(want & have), sorted(hex(w) for w in want - have))))
    # V4 mismatch (3-rep confirmed rows only count; column `reps`)
    mm = [r for r in rnd if int(r["localized"]) == 1 and int(r["mismatch"]) == 1 and int(r["reps"]) >= 3]
    out.append(("V4", len(mm) == 0, "%d confirmed mismatch / %d localized" %
                (len(mm), sum(int(r["localized"]) == 1 for r in rnd))))
    # H1 from the scan
    if scan:
        out.append(h1(dram, scan))
        out.append(("H1_linear", sv.get("slice_map", {}).get("verdict") == "xor_linear",
                    "analyze_addr_map slice_map=%s" % sv.get("slice_map", {}).get("verdict")))
    # H2 hold-out
    if ho:
        ag = sum(int(r["agree"]) for r in ho)
        consts = Counter(r["hdm_const"] for r in ho)
        out.append(("H2", ag == len(ho) == 16, "%d/%d windows agree, const %s" % (ag, len(ho), dict(consts))))
        bc = Counter(int(r["base_cha_meas"]) for r in ho)
        out.append(("H2''_check", len(bc) > 1, "distinct base_cha over HDM windows: %d (1 would be M2's extreme)" % len(bc)))
    # H3 requester == home, joined on pa
    hm = {r["pa"]: r for r in home}
    n3 = ok3 = 0
    for r in req:
        h = hm.get(r["pa"])
        if not h or int(r["cha_s0"]) < 0 or int(r["cha_s1"]) < 0 or int(h["cha_home_from_s0"]) < 0:
            continue
        n3 += 1
        ok3 += (r["cha_s0"] == r["cha_s1"] == h["cha_home_from_s0"] == h["cha_home_from_s1"])
    out.append(("H3", n3 > 0 and ok3 == n3, "%d/%d lines cha_s0 == cha_s1 == home" % (ok3, n3)))
    # H4 all 32 slices reached, none >= 32
    seen = {int(r["cha_meas"]) for r in rnd if int(r["localized"]) == 1}
    out.append(("H4", seen == set(range(32)), "slices reached %d/32, max %s" % (len(seen & set(range(32))), max(seen) if seen else None)))
    # H6 / V5 from the nail dir
    if a.nail_dir:
        nv = read_json(os.path.join(a.nail_dir, "verdict.json"))
        rep = open(os.path.join(a.nail_dir, "report.txt")).read() if os.path.exists(os.path.join(a.nail_dir, "report.txt")) else ""
        out.append(("V5", "[INVALID]" not in rep, "helper self-witness %s" % ("FAILED" if "[INVALID]" in rep else "ok")))
        out.append(("H6", nv.get("set_index", {}).get("verdict") == "set_index_confirmed"
                    and nv.get("bit_scan", {}).get("verdict") == "bits_agree",
                    "set_index=%s bit_scan=%s" % (nv.get("set_index", {}).get("verdict"), nv.get("bit_scan", {}).get("verdict"))))
        out.append(("V8", True, "set_lo/set_hi may be carried without the 'HDM untested' note" if out[-1][1] else "keep the 'HDM untested' note on set_lo/set_hi"))
    return out


def render(rows):
    return "\n".join("%-10s %s  %s" % (i, "PASS" if ok else "FAIL", t) for i, ok, t in rows) + "\n"


def selftest():
    import tempfile
    d = tempfile.mkdtemp(); run = os.path.join(d, "run"); scan = os.path.join(d, "scan")
    os.makedirs(os.path.join(run, "csv")); os.makedirs(scan)
    dram = {b: (b * 7) % 32 for b in range(6, 30)}
    open(os.path.join(d, "dram.txt"), "w").write("".join("delta %d %d\n" % kv for kv in dram.items()))
    open(os.path.join(scan, "addr_map.txt"), "w").write("".join("delta %d %d\n" % kv for kv in dram.items()))
    json.dump({"slice_map": {"verdict": "xor_linear"}}, open(os.path.join(scan, "verdict.json"), "w"))
    def w(name, hdr, rows):
        with open(os.path.join(run, "csv", name), "w") as f:
            f.write(hdr + "\n"); f.writelines(",".join(map(str, r)) + "\n" for r in rows)
    w("windows.csv", "node,win_id,win_base_pa,probe_pa,cha_meas,margin_win,margin_runner,base_cha,localized",
      [(2, wid, 0, 0, wid & 31, 1500, 4, wid & 31, 1) for wid in range(0x102, 0x112)])
    w("random.csv", "node,win_id,pa,cha_pred,cha_meas,margin_win,margin_runner,localized,mismatch,reps",
      [(2, 0x102, i, i % 32, i % 32, 1500, 4, 1, 0, 1) for i in range(64)])
    w("requester.csv", "node,win_id,pa,cha_s0,cha_s1,cha_dev,m_s0,m_s1,m_dev,same_host,same_dev",
      [(2, 0x102, i, 5, 5, "", 9, 9, "", 1, "") for i in range(4)])
    w("requester_home.csv", "node,win_id,pa,home_sock,cha_home_from_s0,cha_home_from_s1,same_home",
      [(2, 0x102, i, 1, 5, 5, 1) for i in range(4)])
    with open(os.path.join(run, "holdout.csv"), "w") as f:
        f.write("node,win_id,base_cha_meas,pred_lo_hi,r_win,hdm_const,agree\n")
        f.writelines("2,%d,%d,%d,7,7,1\n" % (wid, wid & 31, (wid & 31) ^ 7) for wid in range(0x102, 0x112))
    a = argparse.Namespace(dram_map=os.path.join(d, "dram.txt"), scan_dir=scan, run=run, nail_dir=None)
    rows = score(a)
    by = {i: ok for i, ok, _ in rows}
    assert by["H1"] and by["V3"] and by["H2"] and by["H3"] and by["H4"], render(rows)
    # break the scan table in bit 2 of PA bit 20 -> H1'' must fire
    open(os.path.join(scan, "addr_map.txt"), "a").write("delta 20 %d\n" % (dram[20] ^ 4))
    rows = score(a); ids = [i for i, _, _ in rows]
    assert "H1''" in ids, render(rows)
    print("check_cha_hash_hi selftest: OK")
    return 0


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--dram-map"); ap.add_argument("--scan-dir"); ap.add_argument("--run"); ap.add_argument("--nail-dir")
    ap.add_argument("--selftest", action="store_true")
    a = ap.parse_args()
    if a.selftest:
        return selftest()
    if not (a.dram_map and a.run):
        ap.error("--dram-map and --run are required")
    rows = score(a)
    text = render(rows)
    sys.stdout.write(text)
    open(os.path.join(a.run, "verdict_hi.txt"), "w").write(text)
    return 0


if __name__ == "__main__":
    sys.exit(main())
