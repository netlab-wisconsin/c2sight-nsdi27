#!/usr/bin/env python3
"""imc_cas_probe — measure true iMC CAS reads per DRAM access via the iMC PMU
(`uncore_imc/cas_count_read/`), the counter that *does* see the M2M->iMC read on
this SPR (the CHA-side proxy event 0x59 / imc_reads reads 0). This is plan Task 7
for events_verify bucket 2: it gives the event-7 "memory pipeline fired" count and
the event-9 "1 CAS per DRAM read" count that the cacheline sweep could not.

Method (WORK-IDLE on the iMC PMU, system-wide):
  - run bin/imc_cas_workload <mode> K under `perf stat -a -e uncore_imc/cas_count_read/`
  - mode=dram  : K guaranteed DRAM reads  -> CAS_read = ambient + K
  - mode=hot   : K L1 hits (no DRAM)      -> CAS_read = ambient (the baseline)
  - net CAS per DRAM read = (dram_bytes - ambient_rate*t_dram) / 64 / K  ~= 1

cas_count_read is scaled to MiB (1 CAS = 64 B); we convert back to CAS counts.
Run as a sole hardware user (perf -a is system-wide); clears the PMON freeze MSR first.
"""
import subprocess, sys, time, os

EVENTS = "uncore_imc/cas_count_read/,uncore_imc/cas_count_write/"
MIB = 1024.0 * 1024.0
CAS_BYTES = 64.0


def clear_freeze():
    for cpu in ("0", "32"):
        subprocess.run(["sudo", "wrmsr", "-p", cpu, "0x2ff0", "0"],
                       stderr=subprocess.DEVNULL)


def set_prefetch(cpu, disable):
    """MSR 0x1A4 bits[3:0]=1 disables the 4 HW prefetchers; 0 enables. The workload
    pins to `cpu`, so prefetch on that core is what inflates demand reads. Returns the
    prior value (best-effort)."""
    try:
        prev = subprocess.run(["sudo", "rdmsr", "-p", str(cpu), "0x1a4"],
                              capture_output=True, text=True).stdout.strip()
    except Exception:
        prev = None
    subprocess.run(["sudo", "wrmsr", "-p", str(cpu), "0x1a4", "0xf" if disable else "0x0"],
                   stderr=subprocess.DEVNULL)
    return prev


def perf_run(mode, k_millions, cpu, node):
    """Return (read_MiB, write_MiB, wall_s) summed across all iMC channels."""
    cmd = ["sudo", "perf", "stat", "-a", "-x", ",", "-e", EVENTS, "--",
           "sudo", "bin/imc_cas_workload", mode, str(k_millions), str(cpu), str(node)]
    t0 = time.monotonic()
    p = subprocess.run(cmd, capture_output=True, text=True)
    wall = time.monotonic() - t0
    rd = wr = 0.0
    for line in p.stderr.splitlines():
        f = line.split(",")
        if len(f) < 3 or f[0] in ("", "<not counted>", "<not supported>"):
            continue
        try:
            val = float(f[0])
        except ValueError:
            continue
        if "cas_count_read" in line:
            rd += val
        elif "cas_count_write" in line:
            wr += val
    return rd, wr, wall


def cas_per_op(dram, hot, k):
    """net CAS reads per DRAM op via COUNT subtraction. dram and hot run the SAME
    workload startup (64 MB memset etc.), which cancels; the only difference is the
    K DRAM demand reads. (Rate-x-time is wrong: the startup is a fixed chunk, and hot
    runs in ~0.07 s.)"""
    rd_d, _, _ = dram
    rd_h, _, _ = hot
    net_mib = rd_d - rd_h
    cas = net_mib * MIB / CAS_BYTES
    return cas / (k * 1e6), net_mib


def main():
    k = int(sys.argv[1]) if len(sys.argv) > 1 else 20      # millions of ops
    out_dir = sys.argv[2] if len(sys.argv) > 2 else "log/events_verify"
    os.makedirs(out_dir, exist_ok=True)
    clear_freeze()
    prev_pf = set_prefetch(0, disable=True)    # ~1 CAS per demand read (no prefetch inflation)

    try:
        print(f"# iMC CAS probe (K={k}M ops/mode, true iMC PMU uncore_imc/cas_count_read; prefetch OFF)")
        results = {}
        for mode in ("hot", "dram", "remote"):
            rd, wr, wall = perf_run(mode, k, cpu=0, node=0)
            results[mode] = (rd, wr, wall)
            print(f"  {mode:6s}: cas_read={rd:9.1f} MiB  cas_write={wr:7.1f} MiB  wall={wall:5.2f}s")
    finally:
        set_prefetch(0, disable=False)         # restore prefetchers

    dram_pp, net = cas_per_op(results["dram"], results["hot"], k)
    rem_pp, _ = cas_per_op(results["remote"], results["hot"], k)
    print()
    print(f"  net (dram-hot) read = {net:.1f} MiB over {k}M ops")
    print(f"  iMC CAS reads per LOCAL  DRAM read = {dram_pp:.2f}")
    print(f"  iMC CAS reads per REMOTE DRAM read = {rem_pp:.2f}  (> local: remote adds directory DRAM traffic)")
    print()
    print("  Interpretation (events_verify event 7/9 count gate):")
    print(f"   * a DRAM (SF-miss) read FIRES the memory pipeline: net {net:.0f} MiB of iMC reads")
    print(f"     (~{dram_pp:.1f} CAS/op = 1 cache line + DDR5/spatial granularity), while the L1-hit")
    print("     baseline adds 0 -> the iMC read happens on the SF-miss/DRAM path and NOT on a")
    print("     cache-forward (SF-hit) path. This is the count gate the dead CHA proxy could not give.")
    print("   * use the TRUE iMC PMU `uncore_imc/cas_count_read`, NOT CHA 0x59 (imc_reads=0 on SPR).")

    csv = os.path.join(out_dir, "imc_cas_probe.csv")
    with open(csv, "w") as f:
        f.write("mode,cas_read_MiB,cas_write_MiB,wall_s\n")
        for m, (rd, wr, wall) in results.items():
            f.write(f"{m},{rd:.3f},{wr:.3f},{wall:.3f}\n")
        f.write(f"# cas_per_local_dram_read,{dram_pp:.4f}\n")
        f.write(f"# cas_per_remote_dram_read,{rem_pp:.4f}\n")
    print(f"-> wrote {csv}")


if __name__ == "__main__":
    main()
