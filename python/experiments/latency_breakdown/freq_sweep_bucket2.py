#!/usr/bin/env python3
"""freq_sweep_bucket2 — events 8 (iMC scheduling) + 9 (DRAM read) frequency-scaling
split. Pins the uncore ratio (MSR 0x620) at several frequencies, runs
tor_residency_probe --case local at each, and regresses the home-CHA TOR residency
(in CYCLES) against uncore GHz:

    residency_cyc = uncore_pipeline_cyc + DRAM_domain_ns * GHz

so the SLOPE = the GHz-independent DRAM-domain time (DDR media + DRAM-clock
scheduling = events 8+9 together; they cannot be split further without pinning the
DRAM clock, which this platform does not expose), and the INTERCEPT = the
uncore-pipeline cycles of the home leg (part of T_req/H_dram).

Run as the sole hardware user. Restores the uncore ratio on exit.
"""
import subprocess, sys, csv, os, statistics

UNCORE_MSR = "0x620"
# (ratio_value, label_GHz) — value sets min[14:8]=max[7:0]=ratio (100 MHz units)
RATIOS = [(0x0808, "0.8"), (0x0c0c, "1.2"), (0x1111, "1.7"), (0x1717, "2.3")]
CPUS = ("0", "32")


def rdmsr(cpu, reg):
    return subprocess.run(["sudo", "rdmsr", "-p", cpu, reg], capture_output=True, text=True).stdout.strip()


def wrmsr(cpu, reg, val):
    subprocess.run(["sudo", "wrmsr", "-p", cpu, reg, val], stderr=subprocess.DEVNULL)


def run_probe(tmp_csv):
    """Run the local residency probe; return mean (occ/ins) and mean (clk/wall_ns) over passes."""
    subprocess.run(["sudo", "bin/tor_residency_probe", "--case", "local",
                    "--k", "20000", "--passes", "4", "--csv", tmp_csv],
                   capture_output=True, text=True)
    rc, ghz, e2e = [], [], []
    with open(tmp_csv) as f:
        for r in csv.DictReader(f):
            if r["role"] != "req":
                continue
            ins = float(r["ins"]); occ = float(r["occ"])
            clk = float(r["clk"]); wall = float(r["wall_ns"])
            if ins > 0 and wall > 0:
                rc.append(occ / ins)
                ghz.append(clk / wall)
                e2e.append(float(r["e2e_mean_ns"]))
    return statistics.mean(rc), statistics.mean(ghz), statistics.mean(e2e)


def linfit(xs, ys):
    n = len(xs); xb = sum(xs)/n; yb = sum(ys)/n
    sxx = sum((x-xb)**2 for x in xs); sxy = sum((x-xb)*(y-yb) for x, y in zip(xs, ys))
    slope = sxy/sxx; intercept = yb - slope*xb
    ss_tot = sum((y-yb)**2 for y in ys)
    ss_res = sum((y-(slope*x+intercept))**2 for x, y in zip(xs, ys))
    r2 = 1 - ss_res/ss_tot if ss_tot > 0 else 1.0
    return slope, intercept, r2


def main():
    out_dir = sys.argv[1] if len(sys.argv) > 1 else "log/events_verify"
    os.makedirs(out_dir, exist_ok=True)
    saved = {c: rdmsr(c, UNCORE_MSR) for c in CPUS}
    rows = []
    try:
        for val, label in RATIOS:
            for c in CPUS:
                wrmsr(c, UNCORE_MSR, hex(val))
            rc, ghz, e2e = run_probe("/tmp/tor_freq.csv")
            rows.append((label, ghz, rc, rc/ghz, e2e))
            print(f"  pin {label} GHz -> measured {ghz:.3f} GHz | residency {rc:.1f} cyc "
                  f"= {rc/ghz:.1f} ns | e2e_mean {e2e:.1f} ns")
    finally:
        for c in CPUS:
            if saved[c]:
                wrmsr(c, UNCORE_MSR, "0x" + saved[c])
        print(f"  uncore restored: 0x620 -> 0x{saved[CPUS[0]]}")

    ghz = [r[1] for r in rows]; rcyc = [r[2] for r in rows]
    slope, intercept, r2 = linfit(ghz, rcyc)
    print()
    print(f"  regression residency_cyc = {intercept:.1f} cyc + {slope:.1f} ns * GHz   (R^2={r2:.3f})")
    print(f"  -> DRAM-domain time (events 8+9, GHz-independent) = SLOPE = **{slope:.1f} ns**")
    print(f"  -> home uncore-pipeline = INTERCEPT = {intercept:.1f} cyc "
          f"(= {intercept/2.3:.1f} ns @2.3GHz)")
    print()
    print("  Notes:")
    print(f"   * H_dram (~67 ns) = home uncore pipeline ({intercept/2.3:.0f} ns @2.3GHz) + DRAM domain ({slope:.0f} ns).")
    print("   * event 9 (pure DRAM media) vs event 8 (iMC scheduling) cannot be split further:")
    print("     both live in the DRAM clock domain and this platform cannot pin the DRAM clock.")
    print("     The slope bounds them TOGETHER as the DRAM-domain term.")

    csvp = os.path.join(out_dir, "freq_sweep_bucket2.csv")
    with open(csvp, "w") as f:
        f.write("pin_label,meas_ghz,residency_cyc,residency_ns,e2e_mean_ns\n")
        for r in rows:
            f.write(f"{r[0]},{r[1]:.4f},{r[2]:.2f},{r[3]:.2f},{r[4]:.2f}\n")
        f.write(f"# dram_domain_ns(slope),{slope:.2f}\n")
        f.write(f"# uncore_pipeline_cyc(intercept),{intercept:.2f}\n")
        f.write(f"# r2,{r2:.4f}\n")
    print(f"-> wrote {csvp}")


if __name__ == "__main__":
    main()
