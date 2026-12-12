#!/usr/bin/env python3
"""
imc_cas_corner_probe.py — Part A of device_dram_residual_mesh_route.md.

Drives bin/imc_cas_corner under `perf stat -a -e uncore_imc/cas_count_read/` to
price the DRAM CAS reads per op for four corners, and answers: does a device read
fire a DRAM CAS on an SF *hit* (speculation / no-forward), or only on an SF miss?

  idle         : ambient baseline (L1-only spin)
  host_sfmiss  : host demand DRAM  (sanity; expect ~2 CAS/op)
  dev_sfmiss   : device RdCurr -> DRAM        (corner b; expect ~2 CAS/op)
  dev_sfhit    : device RdCurr, host holds    (corner a; THE TEST)
  m_holder     : device installs M, host reads   (bucket-6 DRAM-home CAS gate)
  e_holder     : device installs E, host reads   (m_holder control)
  xsock_dir    : S0 host holds S, S1 device RdShared -> directory write to DRAM
  xsock_remote : pre-shared cross-socket (no new transition) -> non-dir CAS floor

Verdict:
  dev_sfhit CAS/op ~= dev_sfmiss  -> the home reads DRAM even on an SF hit
                                     (speculation / no cache-forward) -> (a) alive
  dev_sfhit CAS/op ~= 0           -> SF hit forwards from cache, no DRAM
                                     -> nothing to speculate-lose -> (a) refuted

Usage:
  # legacy: run the default 4 verdict modes
  sudo python3 imc_cas_corner_probe.py [ops_millions] [out_dir] [cpu] [node]
  # bucket-3/6: run one (or a comma list of) named mode(s); each mode may be
  # suffixed @S1 (default) or @HDM, e.g. "m_holder@HDM". cpu/node left unset fall
  # back to per-mode defaults: S1 for holders/dev, S0+node0 for xsock_*.
  sudo python3 imc_cas_corner_probe.py <mode[@home][,mode...]> [out_dir] [cpu] [node]

Note: uncore_imc CAS counts the HOST memory controllers only. For @HDM the line's
DRAM is the device FPGA HDM (writeback crosses CXL.mem, invisible to host iMC ~=
ambient) -- use the hdm_monitor AW-beat trace (Task 4) for the HDM-DRAM gate.
"""
import os
import subprocess
import sys
import time

EVENTS = "uncore_imc/cas_count_read/,uncore_imc/cas_count_write/"
MIB = 1024.0 * 1024.0
CAS_BYTES = 64.0
BDF = "0000:bd:00.1"
# Default Part-A verdict run (host vs device SF hit/miss).
DEFAULT_MODES = ["idle", "host_sfmiss", "dev_sfmiss", "dev_sfhit"]
# Every mode bin/imc_cas_corner knows (Task 2 m_holder/e_holder DRAM-home CAS gate
# + Task 3 xsock_dir/xsock_remote directory-write CAS gate). Same perf events.
ALL_MODES = DEFAULT_MODES + ["m_holder", "e_holder", "xsock_dir", "xsock_remote"]


def clear_freeze():
    for cpu in ("0", "32"):
        subprocess.run(["sudo", "wrmsr", "-p", cpu, "0x2ff0", "0"],
                       stderr=subprocess.DEVNULL)


def set_prefetch(cpu, disable):
    subprocess.run(["sudo", "wrmsr", "-p", str(cpu), "0x1a4", "0xf" if disable else "0x0"],
                   stderr=subprocess.DEVNULL)


def enable_bar():
    subprocess.run(["sudo", "setpci", "-s", BDF, "COMMAND=0x006"],
                   stderr=subprocess.DEVNULL)


def perf_run(mode, k, cpu, node, home="S1", nlines=8192, cosharer=None):
    """Run one corner under perf; return (rd_MiB, wr_MiB, wall_s, ops, dev_ns).

    Always passes all 8 positionals so the C tool's argv[8]=home is reachable
    (argv[8] requires argv[6]=nlines and argv[7]=cosharer to be present)."""
    if cosharer is None:
        cosharer = cpu + 2
    cmd = ["sudo", "perf", "stat", "-a", "-x", ",", "-e", EVENTS, "--",
           "sudo", "bin/imc_cas_corner", mode, str(k), str(cpu), str(node),
           BDF, str(nlines), str(cosharer), home]
    t0 = time.monotonic()
    p = subprocess.run(cmd, capture_output=True, text=True)
    wall = time.monotonic() - t0
    rd = wr = 0.0
    ops = 0
    dev_ns = -1.0
    for line in p.stdout.splitlines():
        line = line.strip()
        if line.isdigit():
            ops = int(line)
    for line in p.stderr.splitlines():
        if line.startswith("# mode="):
            for tok in line.split():
                if tok.startswith("dev_avg_ns="):
                    dev_ns = float(tok.split("=", 1)[1])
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
    return rd, wr, wall, ops, dev_ns


# The CXL device is fixed on socket 1, so a cross-socket directory write (xsock_*)
# needs the host holder + home line on socket 0; every other mode runs on the S1
# device socket. These are the defaults when cpu/node are not given on the cmd line.
XSOCK_MODES = ("xsock_dir", "xsock_remote")


def mode_defaults(mode):
    """(cpu, node) default for a mode when not overridden on the command line."""
    if mode in XSOCK_MODES:
        return 0, 0            # S0 core + S0 DRAM (cross-socket vs the S1 device)
    return 32, 1              # S1 device-socket core + S1 DRAM


def main():
    # Optional leading mode selector: one mode or a comma list, each optionally
    # suffixed @S1 / @HDM (e.g. "m_holder@HDM"). When present, ops uses the
    # default and the remaining positionals shift to [out_dir, cpu, node]; a cpu
    # or node left unset falls back to the PER-MODE default (S1 device-socket core
    # for holders/dev, S0 core + node 0 for the cross-socket xsock_* modes).
    args = sys.argv[1:]
    sel = None

    def parse_tok(t):
        m, _, h = t.partition("@")
        return m, (h or "S1")

    if args and all(parse_tok(t)[0] in ALL_MODES and parse_tok(t)[1] in ("S1", "HDM")
                    for t in args[0].split(",")):
        sel = [parse_tok(t) for t in args[0].split(",")]
        args = args[1:]

    if sel is not None:
        plan = sel                                              # [(mode, home), ...]
        k = 10                                                  # millions of ops
        out_dir = args[0] if len(args) > 0 else "log/events_verify"
        cpu_ovr = int(args[1]) if len(args) > 1 else None       # None -> per-mode
        node_ovr = int(args[2]) if len(args) > 2 else None
    else:
        plan = [(m, "S1") for m in DEFAULT_MODES]
        k = float(args[0]) if len(args) > 0 else 10             # millions of ops
        out_dir = args[1] if len(args) > 1 else "log/events_verify"
        cpu_ovr = int(args[2]) if len(args) > 2 else None
        node_ovr = int(args[3]) if len(args) > 3 else None
    os.makedirs(out_dir, exist_ok=True)

    # Resolve per-mode (cpu, node); collect the cores whose prefetch to gate.
    resolved = []
    cores = set()
    for mode, home in plan:
        dc, dn = mode_defaults(mode)
        c = cpu_ovr if cpu_ovr is not None else dc
        n = node_ovr if node_ovr is not None else dn
        resolved.append((mode, home, c, n))
        cores.add(c)
        cores.add(c + 2)
    modes = [m for m, _h in plan]

    clear_freeze()
    enable_bar()
    for c in sorted(cores):
        set_prefetch(c, True)
    rows = []
    try:
        for mode, home, c, n in resolved:
            rd, wr, wall, ops, dev_ns = perf_run(mode, k, c, n, home=home)
            cas_op = (rd * MIB / CAS_BYTES) / ops if ops else float("nan")
            rows.append((mode, rd, wr, wall, ops, dev_ns, cas_op))
            print(f"{mode:12s} home={home:3s} cpu={c:>2d} node={n}  "
                  f"rd={rd:9.1f} MiB  wall={wall:5.2f}s  ops={ops:>10d}  "
                  f"dev_ns={dev_ns:6.1f}  CAS/op={cas_op:6.3f}")
    finally:
        for c in sorted(cores):
            set_prefetch(c, False)
        clear_freeze()

    d = {r[0]: r for r in rows}
    amb = ((d["idle"][1] * MIB / CAS_BYTES) / d["idle"][4]
           if "idle" in d and d["idle"][4] else 0.0)
    print("\n=== CAS/op (raw) ===")
    for m in modes:
        print(f"  {m:12s} {d[m][6]:6.3f}")
    print(f"\n  ambient(idle) CAS/op = {amb:.3f}")
    if "dev_sfmiss" in d and "dev_sfhit" in d:
        miss = d["dev_sfmiss"][6]
        hit = d["dev_sfhit"][6]
        print(f"  dev_sfmiss = {miss:.3f}   dev_sfhit = {hit:.3f}   "
              f"miss-hit = {miss - hit:.3f}")
        print(f"  (device read ns: sfmiss {d['dev_sfmiss'][5]:.0f}  sfhit {d['dev_sfhit'][5]:.0f}"
              f"  -> sfhit faster confirms the forward)")
        print("\n=== VERDICT (Part A) ===")
        if hit < 0.5 * miss and hit < 1.0:
            print(f"  dev_sfhit CAS/op ({hit:.2f}) << dev_sfmiss ({miss:.2f}) -> SF HIT FORWARDS")
            print("  from cache, the home does NOT read DRAM on a hit. No speculative DRAM")
            print("  read to lose -> hypothesis (a) speculation-gap is REFUTED / not the residual.")
        elif hit > 0.7 * miss:
            print(f"  dev_sfhit CAS/op ({hit:.2f}) ~= dev_sfmiss ({miss:.2f}) -> the home reads")
            print("  DRAM even on an SF hit (speculation / no cache-forward) -> (a) is ALIVE,")
            print("  a real flat per-op term independent of the mesh route.")
        else:
            print(f"  dev_sfhit CAS/op ({hit:.2f}) is partial vs dev_sfmiss ({miss:.2f}); report both.")

    # write-CAS/op for the bucket-3/6 gates (the read-side CAS/op is column [6]).
    def wr_op(m):
        r = d.get(m)
        return (r[2] * MIB / CAS_BYTES) / r[4] if r and r[4] else float("nan")

    if "m_holder" in d and "e_holder" in d:
        print("\n=== Bucket-6 DRAM-home CAS gate (m_holder vs e_holder) ===")
        print(f"  m_holder  rd/op={d['m_holder'][6]:6.3f}  wr/op={wr_op('m_holder'):6.3f}")
        print(f"  e_holder  rd/op={d['e_holder'][6]:6.3f}  wr/op={wr_op('e_holder'):6.3f}")
        print("  expect m_holder rd/op DOWN (dirty snoop-forward) and wr/op UP "
              "(writeback) vs e_holder, after subtracting idle ambient.")
    if "xsock_dir" in d and "xsock_remote" in d:
        dwr = wr_op("xsock_dir") - wr_op("xsock_remote")
        print("\n=== Bucket-3 directory-write CAS gate (xsock_dir vs xsock_remote) ===")
        print(f"  xsock_dir    wr/op={wr_op('xsock_dir'):6.3f}")
        print(f"  xsock_remote wr/op={wr_op('xsock_remote'):6.3f}")
        print(f"  directory write/op = xsock_dir - xsock_remote = {dwr:.3f}  "
              "(expect ~1/op, still > 0 after idle subtraction)")

    tags = [m if h == "S1" else "%s-%s" % (m, h) for m, h in plan]
    fname = ("imc_cas_corner_%s.csv" % "_".join(tags)) if sel is not None \
        else "imc_cas_corner.csv"
    csv = os.path.join(out_dir, fname)
    with open(csv, "w") as f:
        f.write("mode,cas_read_MiB,cas_write_MiB,wall_s,ops,dev_avg_ns,cas_per_op\n")
        for r in rows:
            f.write("%s,%.3f,%.3f,%.3f,%d,%.1f,%.4f\n" % r)
    print(f"\nwrote {csv}")


if __name__ == "__main__":
    main()
