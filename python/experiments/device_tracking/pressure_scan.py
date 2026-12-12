#!/usr/bin/env python3
"""Recipe C (t_devX §6.3/§6.6): does S1 memory pressure change t_devX?

For each pressure level: start bin/s1_mem_pressure (background, NUMA-bound to S1),
run the 4 corners through bin/cacheline_state_latency, stop pressure, parse the
TSC median latency (robust under load), and compute

    clean_remote_extra = (S1.CXL_S.S0_R - S1.CXL_S.S1_R)
                       - (S1.CXL_M.S0_R - S1.CXL_M.S1_R)

grows with pressure -> t_devX tied to M2M/iMC queueing / replay drain
flat                -> fixed home-response / protocol-join pipeline

Usage:
  sudo python3 python/experiments/device_tracking/pressure_scan.py [--levels idle,light,medium,heavy]
       [--reps 5] [--bin-dir bin] [--out-dir log] [--bdf BDF] [--cpu-s1 32]
Self-test (no hardware):
  python3 python/experiments/device_tracking/pressure_scan.py --self-test
"""
import argparse, datetime, pathlib, re, signal, statistics, subprocess, sys, time

CORNERS = [
    ("S1.CXL_S.S0_R", ["--start-node", "CXL", "--start-state", "S", "--op-node", "S0"]),
    ("S1.CXL_S.S1_R", ["--start-node", "CXL", "--start-state", "S", "--op-node", "S1"]),
    ("S1.CXL_M.S0_R", ["--start-node", "CXL", "--start-state", "M", "--op-node", "S0"]),
    ("S1.CXL_M.S1_R", ["--start-node", "CXL", "--start-state", "M", "--op-node", "S1"]),
]


def parse_median_ns(stdout):
    """-> float from the binary's 'CASE ... median_ns=X status=OK' line, or None."""
    m = re.search(r"CASE case=\S+.*?median_ns=(-?[0-9.]+)", stdout)
    return float(m.group(1)) if m else None


def clean_remote_extra(meds):
    """meds: {corner: median_ns} -> surplus float, or None if a corner missing."""
    try:
        s = meds["S1.CXL_S.S0_R"] - meds["S1.CXL_S.S1_R"]
        m = meds["S1.CXL_M.S0_R"] - meds["S1.CXL_M.S1_R"]
        return s - m
    except (KeyError, TypeError):
        return None


def run_corner(args, label, flags, out_dir, rep):
    sub = out_dir / f"{label}_r{rep}"
    cmd = ([str(pathlib.Path(args.bin_dir) / "cacheline_state_latency"),
            "--home", "S1", "--op", "R", "--freq-pin", "on", "--bdf", args.bdf,
            "--out-dir", str(sub)] + flags)
    p = subprocess.run(cmd, capture_output=True, text=True)
    (out_dir / f"{label}_r{rep}.stdout").write_text(p.stdout)
    return parse_median_ns(p.stdout)


def start_pressure(args, level):
    if level == "idle":
        return None
    cmd = [str(pathlib.Path(args.bin_dir) / "s1_mem_pressure"),
           "--level", level, "--cpu-base", str(args.cpu_s1), "--node", "1", "--sec", "0"]
    return subprocess.Popen(cmd, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)


def stop_pressure(proc):
    if proc is None:
        return
    proc.send_signal(signal.SIGTERM)
    try:
        proc.wait(timeout=10)
    except subprocess.TimeoutExpired:
        proc.kill()


def self_test():
    fix = ("PLAN case=S1.CXL_S.S0_R ...\nPMON case=S1.CXL_S.S0_R ...\n"
           "CASE case=S1.CXL_S.S0_R home=S1 start_node=CXL start_state=S op_node=S0 "
           "op=R tests=64 iters=64 samples=4096 median_ns=493.0 status=OK\n")
    assert parse_median_ns(fix) == 493.0
    assert parse_median_ns("no case here") is None
    meds = {"S1.CXL_S.S0_R": 493.0, "S1.CXL_S.S1_R": 393.0,
            "S1.CXL_M.S0_R": 412.0, "S1.CXL_M.S1_R": 340.0}
    # (493-393) - (412-340) = 100 - 72 = 28
    assert abs(clean_remote_extra(meds) - 28.0) < 1e-6
    assert clean_remote_extra({"S1.CXL_S.S0_R": 1.0}) is None
    print("self-test OK")


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--self-test", action="store_true")
    ap.add_argument("--levels", default="idle,light,medium,heavy")
    ap.add_argument("--reps", type=int, default=5)
    ap.add_argument("--bin-dir", default="bin")
    ap.add_argument("--out-dir", default="log")
    ap.add_argument("--bdf", default="0000:bd:00.1")
    ap.add_argument("--cpu-s1", type=int, default=32)
    args = ap.parse_args()
    if args.self_test:
        self_test(); return 0

    ts = datetime.datetime.now().strftime("%Y%m%d_%H%M%S")
    out_dir = pathlib.Path(args.out_dir) / f"t_devx_pressure_{ts}"
    out_dir.mkdir(parents=True, exist_ok=True)
    subprocess.run(["setpci", "-s", args.bdf, "COMMAND=0x006"], check=False)
    levels = args.levels.split(",")
    print(f"[pressure_scan] {out_dir} levels={levels} reps={args.reps}")

    summary = {}   # level -> {corner: median over reps}
    for level in levels:
        proc = start_pressure(args, level)
        time.sleep(1.0)   # let the load ramp
        (out_dir / level).mkdir(exist_ok=True)   # we write *_r*.stdout into here
        per = {c: [] for c, _ in CORNERS}
        try:
            for r in range(args.reps):
                for label, flags in CORNERS:
                    med = run_corner(args, label, flags, out_dir / level, r)
                    if med is not None:
                        per[label].append(med)
        finally:
            stop_pressure(proc)   # always stop the load, even if a corner run raises
        meds = {c: (statistics.median(v) if v else None) for c, v in per.items()}
        summary[level] = meds
        cre = clean_remote_extra(meds)
        print(f"  {level:>7}: " + " ".join(f"{c.split('.', 1)[1]}={meds[c]}" for c, _ in CORNERS)
              + f"  clean_remote_extra={cre}")

    lines = [f"{'level':<8}" + "".join(f"{c.split('.', 1)[1]:>14}" for c, _ in CORNERS)
             + f"{'clean_extra':>14}"]
    for level in levels:
        m = summary[level]; cre = clean_remote_extra(m)
        lines.append(f"{level:<8}"
                     + "".join(f"{('n/a' if m[c] is None else f'{m[c]:.1f}'):>14}" for c, _ in CORNERS)
                     + f"{('n/a' if cre is None else f'{cre:.1f}'):>14}")
    table = "\n".join(lines)
    print("\n" + table)
    (out_dir / "pressure_table.txt").write_text(table + "\n")
    print(f"\nwrote {out_dir}/pressure_table.txt")
    print("read: clean_remote_extra rising with level => t_devX tied to S1 M2M/iMC queueing (§6.3).")
    print("REMINDER: clear uncore-freeze MSR: sudo wrmsr -p 0 0x2ff0 0 && sudo wrmsr -p 32 0x2ff0 0")
    return 0


if __name__ == "__main__":
    sys.exit(main())
