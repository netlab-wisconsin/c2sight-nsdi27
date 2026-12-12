#!/usr/bin/env python3
"""Recipe B (t_devX §6.2/§6.6): TOR-residency recut, clean-vs-dirty controls.

Runs the 5 corners through bin/cacheline_state_latency --full and cuts the
end-to-end latency into requester-CHA residency (R_req, PASS_J), home-CHA RRQ
residency (R_home, PASS_K), their gap, and the requester front:

    R_req  = (tor_occ_drd / tor_ins_drd) / uncore_GHz   (ns)
    R_home = (tor_occ_rrq / tor_ins_rrq) / uncore_GHz   (ns)
    gap    = R_req - R_home
    front  = e2e - R_req

Decisive (§6.2): the +36 surplus on S1.CXL_S.S0_R over S1.CXL_M.S0_R lands in
R_home, gap, front, or nowhere. M is the primary control. Quiet box, uncore
pinned (doc §6.6).

Usage:  sudo python3 python/experiments/latency_breakdown/tor_recut.py [--uncore-ghz 2.3]
            [--pmon-reps 8] [--bin-dir bin] [--out-dir log] [--bdf BDF]
Self-test (no hardware):  python3 python/experiments/latency_breakdown/tor_recut.py --self-test
"""
import argparse, datetime, pathlib, re, subprocess, sys

# corner label -> cacheline_state_latency axis flags that build it
CORNERS = [
    ("S1.CXL_S.S0_R", ["--start-node", "CXL", "--start-state", "S", "--op-node", "S0"]),
    ("S1.CXL_M.S0_R", ["--start-node", "CXL", "--start-state", "M", "--op-node", "S0"]),
    ("S1.CXL_S.S1_R", ["--start-node", "CXL", "--start-state", "S", "--op-node", "S1"]),
    ("S1.CXL_M.S1_R", ["--start-node", "CXL", "--start-state", "M", "--op-node", "S1"]),
    ("S1.S0_I.S0_R",  ["--start-node", "S0",  "--start-state", "I", "--op-node", "S0"]),
]
EVENTS = ("tor_occ_drd", "tor_ins_drd", "tor_occ_rrq", "tor_ins_rrq")


def _mean(text, ev):
    """All-socket net mean for a PMON event from a 'PMON case=...' line. The
    token is 'ev=mean[min,max]'; 'ev_s0='/'ev_s1=' are skipped because we anchor
    on 'ev=' (literal '='). Returns float or None."""
    m = re.search(re.escape(ev) + r"=(-?[0-9.]+)\[", text)
    return float(m.group(1)) if m else None


def parse_case_stdout(text):
    """-> {'case','median_ns', <ev>:float...} from the binary's stdout."""
    out = {}
    mc = re.search(r"CASE case=(\S+).*?median_ns=(-?[0-9.]+)", text)
    if mc:
        out["case"] = mc.group(1)
        out["median_ns"] = float(mc.group(2))
    for ev in EVENTS:
        out[ev] = _mean(text, ev)
    return out


def compute_cuts(d, uncore_ghz):
    """-> {'R_req','R_home','gap','front'} in ns; None where inputs are missing."""
    def res(occ, ins):
        if occ is None or not ins:
            return None
        return (occ / ins) / uncore_ghz
    R_req = res(d.get("tor_occ_drd"), d.get("tor_ins_drd"))
    R_home = res(d.get("tor_occ_rrq"), d.get("tor_ins_rrq"))
    e2e = d.get("median_ns")
    gap = (R_req - R_home) if (R_req is not None and R_home is not None) else None
    front = (e2e - R_req) if (e2e is not None and R_req is not None) else None
    return {"R_req": R_req, "R_home": R_home, "gap": gap, "front": front}


def run_corner(args, label, flags, out_dir):
    sub = out_dir / label
    cmd = ([str(pathlib.Path(args.bin_dir) / "cacheline_state_latency"),
            "--home", "S1", "--op", "R", "--full", "--freq-pin", "on",
            "--pmon-reps", str(args.pmon_reps), "--bdf", args.bdf,
            "--out-dir", str(sub)] + flags)
    print("  run:", label, " ".join(flags))
    p = subprocess.run(cmd, capture_output=True, text=True)
    (out_dir / f"{label}.stdout").write_text(p.stdout)
    if p.returncode != 0:
        print(f"  [warn] {label} rc={p.returncode}; stderr tail:\n{p.stderr[-400:]}")
    return parse_case_stdout(p.stdout)


def fmt(x):
    return "   n/a" if x is None else f"{x:6.1f}"


SELFTEST_FIXTURE = (
    "PLAN case=S1.CXL_S.S0_R home=S1 ...\n"
    "PMON case=S1.CXL_S.S0_R pmon_reps=8 replay_samples=4096 "
    "tor_occ_drd=900.0[880,920] tor_occ_drd_s0=900.0[880,920] tor_occ_drd_s1=0.0[0,0] "
    "tor_ins_drd=10.0[10,10] tor_ins_drd_s0=10.0[10,10] tor_ins_drd_s1=0.0[0,0] "
    "tor_occ_rrq=864.0[850,880] tor_occ_rrq_s0=0.0[0,0] tor_occ_rrq_s1=864.0[850,880] "
    "tor_ins_rrq=10.0[10,10] tor_ins_rrq_s0=0.0[0,0] tor_ins_rrq_s1=10.0[10,10] "
    "top_socket=1 top_cha=5 top_cha_net=12.3\n"
    "CASE case=S1.CXL_S.S0_R home=S1 start_node=CXL start_state=S op_node=S0 op=R "
    "tests=64 iters=64 samples=4096 median_ns=493.0 status=OK\n"
)


def self_test():
    d = parse_case_stdout(SELFTEST_FIXTURE)
    assert d["case"] == "S1.CXL_S.S0_R", d
    assert d["median_ns"] == 493.0, d
    assert d["tor_occ_drd"] == 900.0 and d["tor_ins_drd"] == 10.0, d
    assert d["tor_occ_rrq"] == 864.0 and d["tor_ins_rrq"] == 10.0, d
    c = compute_cuts(d, 2.3)
    # R_req=(900/10)/2.3=39.13 ; R_home=(864/10)/2.3=37.57
    assert abs(c["R_req"] - 39.13) < 0.1, c
    assert abs(c["R_home"] - 37.57) < 0.1, c
    assert abs(c["gap"] - 1.57) < 0.1, c
    assert abs(c["front"] - (493.0 - 39.13)) < 0.1, c
    # missing-data path must not crash
    assert compute_cuts({"median_ns": 1.0}, 2.3)["R_req"] is None
    print("self-test OK")


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--self-test", action="store_true")
    ap.add_argument("--uncore-ghz", type=float, default=2.3)
    ap.add_argument("--pmon-reps", type=int, default=8)
    ap.add_argument("--bdf", default="0000:bd:00.1")
    ap.add_argument("--bin-dir", default="bin")
    ap.add_argument("--out-dir", default="log")
    args = ap.parse_args()
    if args.self_test:
        self_test(); return 0

    ts = datetime.datetime.now().strftime("%Y%m%d_%H%M%S")
    out_dir = pathlib.Path(args.out_dir) / f"t_devx_torrecut_{ts}"
    out_dir.mkdir(parents=True, exist_ok=True)
    subprocess.run(["setpci", "-s", args.bdf, "COMMAND=0x006"], check=False,
                   stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL, timeout=15)
    print(f"[tor_recut] {out_dir} uncore={args.uncore_ghz}GHz pmon_reps={args.pmon_reps}")

    rows = []
    for label, flags in CORNERS:
        d = run_corner(args, label, flags, out_dir)
        rows.append((label, d, compute_cuts(d, args.uncore_ghz)))

    hdr = f"{'corner':<16}{'e2e':>8}{'R_req':>8}{'R_home':>8}{'gap':>8}{'front':>8}"
    lines = [hdr, "-" * len(hdr)]
    for label, d, c in rows:
        lines.append(f"{label:<16}{fmt(d.get('median_ns')):>8}{fmt(c['R_req']):>8}"
                     f"{fmt(c['R_home']):>8}{fmt(c['gap']):>8}{fmt(c['front']):>8}")
    table = "\n".join(lines)
    print("\n" + table)
    (out_dir / "tor_recut_table.txt").write_text(table + "\n")

    def med(lbl):
        return next((d.get("median_ns") for l, d, _ in rows if l == lbl), None)
    try:
        s_extra = med("S1.CXL_S.S0_R") - med("S1.CXL_S.S1_R")
        m_extra = med("S1.CXL_M.S0_R") - med("S1.CXL_M.S1_R")
        print(f"\nclean_remote_extra = {s_extra:.1f} - {m_extra:.1f} = "
              f"{s_extra - m_extra:.1f} ns (expect ~36)")
    except TypeError:
        print("\n[warn] a corner median is missing; cannot compute clean_remote_extra")
    print(f"\nwrote {out_dir}/tor_recut_table.txt")
    print("REMINDER: clear uncore-freeze MSR: sudo wrmsr -p 0 0x2ff0 0 && sudo wrmsr -p 32 0x2ff0 0")
    return 0


if __name__ == "__main__":
    sys.exit(main())
