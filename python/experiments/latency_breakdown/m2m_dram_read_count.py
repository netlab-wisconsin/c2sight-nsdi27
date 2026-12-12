#!/usr/bin/env python3
"""m2m_dram_read_count — does the home re-read DRAM after the snoop response?

Question (S_R analysis, corner S1.S0_S.CXL_R-shared = 572 ns): the home S1 reads
its DRAM (dir rides the data read) and snoops the S0 S-holder over UPI. The
snoop response (RspS) carries NO data. Does the home then (a) release the data
it already buffered — one DRAM read — or (b) fetch the line again — two reads?

Instrument: M2M IMC_READS (event 0x24) on the home socket — the mesh->MC read
command count, one per home memory fetch. This is the live replacement for the
dead CHA proxy 0x59 (events 7-10), and unlike iMC CAS it excludes scrub/refresh.
Per-socket via `perf stat -a --per-socket`, all 4 M2M boxes summed (the 8192
test lines interleave across all MCs).

Four-arm differential (bin/imc_cas_corner, home S1 = node 1, host-DRAM):
  dev_sfmiss   : I-holder,  RdCurr    (corner S1.CXL_R-nc,      412 ns)
  xsock_nc     : S0-holder, RdCurr    (corner S1.S0_S.CXL_R-nc, 412 ns) — home
                 never waits on the snoop -> holder adds no read; this pair
                 prices the holder-arm background (re-warm refetches, cosharer).
  dev_i_shared : I-holder,  RdShared  (corner S1.CXL_R-shared,    537 ns)
  xsock_dir    : S0-holder, RdShared  (corner S1.S0_S.CXL_R-shared, 572 ns) —
                 the +35 ns snoop-response wait lives here.
  verdict = (xsock_dir - dev_i_shared) - (xsock_nc - dev_sfmiss)
            ~ 0   -> one read (home buffers data across the snoop wait)
            ~ +1x -> the home re-reads DRAM after RspS
The built-in dev_avg_ns per arm is the corner-construction check (expect
~412/412/537/572; ~D_int 120 would mean device-cache hits are polluting).

Needs: root, BAR armed (done here), quiet machine. Clears PMON freeze MSR;
disables prefetchers (0x1a4=0x2f incl. AMP bit5) on the touching cores.
Usage: sudo python3 python/experiments/latency_breakdown/m2m_dram_read_count.py [ops_M] [reps] [outdir]
"""
import subprocess, sys, time, os, datetime

BDF = "0000:bd:00.1"
NODE = 1                  # home = S1 host DRAM
NLINES = 8192             # 512 KB: fits holder L2, thrashes the DCOH cache
CPU_HOLDER, CPU_COSHARER = 4, 6      # S0 cores (S0 = cpus 0-31)
CPU_QUIET = 36                       # S1 core for the no-holder arms
MIB, CAS_BYTES = 1024.0 * 1024.0, 64.0

M2M_EVS = [f"uncore_m2m_{i}/event=0x24,umask={u}/"
           for i in range(4) for u in ("0x304", "0x308")]   # IMC_READS.ALL / .TO_DDR_AS_MEM
IMC_EVS = ["uncore_imc/cas_count_read/", "uncore_imc/cas_count_write/"]
EVENTS = ",".join(M2M_EVS + IMC_EVS)

ARMS = [  # (mode, cpu, cosharer)
    ("idle",         CPU_QUIET,  -1),
    ("dev_sfmiss",   CPU_QUIET,  -1),
    ("xsock_nc",     CPU_HOLDER, CPU_COSHARER),
    ("dev_i_shared", CPU_QUIET,  -1),
    ("xsock_dir",    CPU_HOLDER, CPU_COSHARER),
]


def sh(cmd, **kw):
    return subprocess.run(cmd, capture_output=True, text=True, **kw)


def clear_freeze():
    for cpu in ("0", "32"):
        sh(["sudo", "wrmsr", "-p", cpu, "0x2ff0", "0"])


def set_prefetch(cpus, val):
    prev = {}
    for c in cpus:
        r = sh(["sudo", "rdmsr", "-p", str(c), "0x1a4"])
        prev[c] = r.stdout.strip() if r.returncode == 0 else None
        sh(["sudo", "wrmsr", "-p", str(c), "0x1a4", val])
    return prev


def restore_prefetch(prev):
    for c, v in prev.items():
        sh(["sudo", "wrmsr", "-p", str(c), "0x1a4", "0x" + v if v and not v.startswith("0x") else (v or "0x0")])


def run_arm(mode, ops_m, cpu, cosharer, dump_path):
    cmd = ["sudo", "perf", "stat", "-a", "--per-socket", "-x", ",", "-e", EVENTS, "--",
           "sudo", "bin/imc_cas_corner", mode, str(ops_m), str(cpu), str(NODE),
           BDF, str(NLINES)]
    if cosharer >= 0:
        cmd.append(str(cosharer))
    t0 = time.monotonic()
    p = subprocess.run(cmd, capture_output=True, text=True)
    wall = time.monotonic() - t0
    with open(dump_path, "w") as f:
        f.write(p.stderr + "\n--- stdout ---\n" + p.stdout)

    res = {"wall": wall, "ops": 0, "dev_avg_ns": -1.0, "err": None,
           "m2m_all": {"S0": 0.0, "S1": 0.0}, "m2m_ddr": {"S0": 0.0, "S1": 0.0},
           "imc_rd": {"S0": 0.0, "S1": 0.0}, "imc_wr": {"S0": 0.0, "S1": 0.0}}
    try:
        res["ops"] = int(p.stdout.strip().splitlines()[-1])
    except (ValueError, IndexError):
        res["err"] = f"no ops on stdout (rc={p.returncode})"
    for line in p.stderr.splitlines():
        if line.startswith("# mode="):
            for tok in line.split():
                if tok.startswith("dev_avg_ns="):
                    res["dev_avg_ns"] = float(tok.split("=")[1])
            continue
        f = line.split(",")
        if len(f) < 5 or f[0] not in ("S0", "S1"):
            continue
        try:
            val = float(f[2])
        except ValueError:
            continue
        sock = f[0]
        if "uncore_m2m" in line and "0x304" in line:
            res["m2m_all"][sock] += val
        elif "uncore_m2m" in line and "0x308" in line:
            res["m2m_ddr"][sock] += val
        elif "cas_count_read" in line:
            res["imc_rd"][sock] += val * MIB / CAS_BYTES
        elif "cas_count_write" in line:
            res["imc_wr"][sock] += val * MIB / CAS_BYTES
    return res


def main():
    ops_m = float(sys.argv[1]) if len(sys.argv) > 1 else 2.0
    reps = int(sys.argv[2]) if len(sys.argv) > 2 else 2
    stamp = datetime.date.today().strftime("%Y%m%d")
    outdir = sys.argv[3] if len(sys.argv) > 3 else f"log/events_verify/{stamp}_m2m_read_count"
    os.makedirs(outdir, exist_ok=True)

    sh(["sudo", "setpci", "-s", BDF, "COMMAND=0x006"])       # arm the BAR
    clear_freeze()
    prev_pf = set_prefetch([CPU_HOLDER, CPU_COSHARER, CPU_QUIET], "0x2f")

    print(f"# m2m_dram_read_count: ops={ops_m}M/arm reps={reps} node={NODE} "
          f"nlines={NLINES} holder=cpu{CPU_HOLDER}+{CPU_COSHARER}(S0) -> {outdir}")
    print(f"# {'arm':13s} {'rep':>3s} {'ops':>9s} {'devns':>6s} {'wall':>6s} "
          f"{'m2m_all/op S1':>13s} {'m2m_ddr/op S1':>13s} {'imcCAS/op S1':>12s} {'m2m_all/s S0':>12s}")

    rows = []
    try:
        for rep in range(reps):
            for mode, cpu, cosh in ARMS:
                r = run_arm(mode, ops_m, cpu, cosh, f"{outdir}/{mode}_r{rep}.perf")
                ops = max(r["ops"], 1)
                per = lambda d: d["S1"] / ops
                rows.append((mode, rep, r))
                flag = f"  !! {r['err']}" if r["err"] else ""
                print(f"  {mode:13s} {rep:3d} {r['ops']:9d} {r['dev_avg_ns']:6.0f} "
                      f"{r['wall']:6.2f} {per(r['m2m_all']):13.3f} {per(r['m2m_ddr']):13.3f} "
                      f"{r['imc_rd']['S1']/ops:12.3f} {r['m2m_all']['S0']/r['wall']:12.0f}{flag}")
    finally:
        restore_prefetch(prev_pf)

    # aggregate over reps
    agg = {}
    for mode, _, r in rows:
        if r["err"] or r["ops"] <= 0:
            continue
        agg.setdefault(mode, []).append(r)
    perop = {}
    for mode, rs in agg.items():
        perop[mode] = sum(x["m2m_all"]["S1"] for x in rs) / sum(x["ops"] for x in rs)

    csv = os.path.join(outdir, "m2m_read_count.csv")
    with open(csv, "w") as f:
        f.write("arm,rep,ops,dev_avg_ns,wall_s,m2m_all_S1,m2m_ddr_S1,imc_cas_rd_S1,"
                "imc_cas_wr_S1,m2m_all_S0\n")
        for mode, rep, r in rows:
            f.write(f"{mode},{rep},{r['ops']},{r['dev_avg_ns']:.1f},{r['wall']:.3f},"
                    f"{r['m2m_all']['S1']:.0f},{r['m2m_ddr']['S1']:.0f},"
                    f"{r['imc_rd']['S1']:.0f},{r['imc_wr']['S1']:.0f},"
                    f"{r['m2m_all']['S0']:.0f}\n")

    need = ("dev_sfmiss", "xsock_nc", "dev_i_shared", "xsock_dir")
    if all(m in perop for m in need):
        d_nc = perop["xsock_nc"] - perop["dev_sfmiss"]
        d_sh = perop["xsock_dir"] - perop["dev_i_shared"]
        verdict = d_sh - d_nc
        base = perop["dev_i_shared"]
        print()
        print(f"  per-op S1 M2M reads: I-nc={perop['dev_sfmiss']:.3f}  holder-nc={perop['xsock_nc']:.3f}"
              f"  I-shared={perop['dev_i_shared']:.3f}  holder-shared={perop['xsock_dir']:.3f}")
        print(f"  holder premium: nc={d_nc:+.3f}  shared={d_sh:+.3f}")
        print(f"  VERDICT (shared premium - nc background) = {verdict:+.3f} reads/op"
              f"  [{verdict/base:+.0%} of the one-read baseline {base:.3f}]")
        print("   ~0 -> ONE read, home buffers data across the snoop wait; ~+1x -> home RE-READS after RspS")
        with open(csv, "a") as f:
            f.write(f"# perop_verdict,{verdict:.4f},baseline,{base:.4f}\n")
    print(f"-> wrote {csv}")


if __name__ == "__main__":
    main()
