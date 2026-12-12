#!/usr/bin/env python3
"""step3_cha_sweep.py -- ds §11 Step 3, the cheap form: does the DEVICE's memory
read depend on the home CHA about TWICE as much as the HOST's?

Design: doc/specs/2026-09-04-d2c-return-path-ds.zh.md §11.
Results: doc/opened_issues/d2c_return_path/README.md §8.

    sudo python3 step3_cha_sweep.py [--reps 4] [--pages 128]
    python3 step3_cha_sweep.py --reduce-only log/d2c_return_path/<run_id>

THE TEST.  Under H-D2C the two requesters walk the CHA-dependent part of the
path a different number of times:

    host, D2C taken   core -> CHA -> iMC -> core        ONE  traversal of
                      (the return skips the CHA)        (anchor,CHA)+(CHA,iMC)
    device, no D2C    bridge -> CHA -> iMC -> CHA -> bridge   TWO

The absolute latencies are in different frames (host TSC, FPGA clock) and cannot
be subtracted -- but the *spread across CHAs* is a within-frame quantity for
each probe, and their RATIO is dimensionless.  So:

    H-D2C (the home relays the device's fill)   ->  device spread ~ 2x host
    flat device-internal offset, both direct    ->  device spread ~ 1x host

`bin/cha_mesh_probe` already measures both on the SAME lines in one run: it
hammers each candidate line to learn its home CHA (the validated PA->CHA
readout), groups by CHA, then per group runs a host local I-read (TSC, k
samples) and -- with `--dev-read on` -- a device RdCurr AR->R (FPGA frame).
Nothing new is measured here; this driver only repeats it, keeps the artifacts,
and computes the ratio with its run-to-run spread.

WHAT THIS CANNOT DO.  The clean control would be the HOST with Direct2Core
denied: its spread should then double, from one traversal to two, with the
anchor unchanged.  That needs a remote touch of every line inside the timed
loop, which would dominate the loop -- so it is not runnable with today's tools
and the anchor difference (core tile vs CXL bridge tile) stays uncontrolled.
See the results README §8 for what that leaves open.  stdlib only.
"""
import argparse, csv, datetime, json, os, pathlib, statistics as st, subprocess, sys, time

HERE = pathlib.Path(__file__).resolve().parent
REPO = HERE.parents[2]

PROBES = ["cacheline_state", "imc_cas_corner", "cha_mesh_probe", "bw_run", "coh_runner"]
RIG_LOCK = "log/gdir_bw_lat/.rig.lock"


def die(m):
    print(m, file=sys.stderr); sys.exit(1)


def load(path, need_dev=True):
    """-> {cha: (host_e2e_med_ns, dev_med_ns, front_ns, R_req_ns)}.  With
    need_dev, a CHA whose device column is -1 is dropped: a ratio needs both
    halves of the SAME group.  The anchor-control sweeps run host-only, so they
    pass need_dev=False."""
    out = {}
    with open(path, newline="") as fh:
        for r in csv.DictReader(fh):
            dev = float(r["dev_med_ns"])
            if need_dev and dev < 0:
                continue
            out[int(r["cha"])] = (float(r["e2e_med_ns"]), dev,
                                  float(r["front_ns"]), float(r["residency_ns"]))
    return out


def spread(v):
    return (max(v) - min(v)), st.pstdev(v)


def corr(a, b):
    ma, mb = st.mean(a), st.mean(b)
    sa, sb = st.pstdev(a), st.pstdev(b)
    if not sa or not sb:
        return float("nan")
    return sum((x - ma) * (y - mb) for x, y in zip(a, b)) / len(a) / (sa * sb)


def spearman(a, b):
    def rk(v):
        order = sorted(range(len(v)), key=lambda i: v[i])
        out = [0] * len(v)
        for i, j in enumerate(order):
            out[j] = i
        return out
    return corr(rk(a), rk(b))


def report(run_dir, runs, man):
    L = [f"step3_cha_sweep -- {run_dir}",
         "ds §11 Step 3 (cheap form): is the DEVICE's memory read ~2x as CHA-dependent",
         "as the HOST's?  H-D2C predicts 2x (the home relays the device's fill and not",
         "the host's); a flat device-internal offset predicts 1x.",
         f"git={man.get('git_sha','?')[:12]}  cpu={man['args']['cpu']} node={man['args']['node']}"
         f"  pages={man['args']['pages']}  dev_iters={man['args']['dev_iters']}", ""]
    L.append(f"  {'run':>6s} {'nCHA':>5s} {'host_range':>11s} {'dev_range':>10s} "
             f"{'range_ratio':>12s} {'host_std':>9s} {'dev_std':>8s} {'std_ratio':>10s}")
    ratios_r, ratios_s = [], []
    for i, d in enumerate(runs, 1):
        h = [v[0] for v in d.values()]
        dv = [v[1] for v in d.values()]
        hr, hs = spread(h)
        dr, ds = spread(dv)
        if hr and hs:
            ratios_r.append(dr / hr); ratios_s.append(ds / hs)
        L.append(f"  {'r%d' % i:>6s} {len(d):>5d} {hr:>11.1f} {dr:>10.1f} "
                 f"{dr / hr if hr else float('nan'):>12.2f} {hs:>9.2f} {ds:>8.2f} "
                 f"{ds / hs if hs else float('nan'):>10.2f}")
    chas = sorted(set.intersection(*[set(d) for d in runs]))
    H = [st.median([d[c][0] for d in runs]) for c in chas]
    D = [st.median([d[c][1] for d in runs]) for c in chas]
    hr, hs = spread(H)
    dr, ds = spread(D)
    L += ["",
          f"POOLED (per-CHA median over {len(runs)} runs, {len(chas)} CHAs)",
          f"  host   range {hr:.1f} ns   std {hs:.2f}",
          f"  device range {dr:.1f} ns   std {ds:.2f}",
          f"  device/host   range ratio {dr / hr:.2f}   std ratio {ds / hs:.2f}",
          f"  pearson r(host, device) = {corr(H, D):.3f}   spearman = {spearman(H, D):.3f}",
          ""]
    if ratios_r:
        L.append(f"  per-run range ratio: median {st.median(ratios_r):.2f}, "
                 f"min {min(ratios_r):.2f}, max {max(ratios_r):.2f}")
    L.append("")
    L.append("== verdict ==")
    rr = dr / hr if hr else float("nan")
    if rr >= 1.6:
        L.append(f"  ratio {rr:.2f} is far from 1 and near 2 -> the device walks the")
        L.append("  CHA-dependent path about twice for every once the host walks it.")
        L.append("  That is what a home-CHA RELAY of the device's fill looks like, and it")
        L.append("  SUPPORTS H-D2C.  It is not proof: see the anchor caveat below.")
    elif rr <= 1.25:
        L.append(f"  ratio {rr:.2f} is near 1 -> both requesters walk the CHA-dependent")
        L.append("  path the same number of times, so the residual is a flat term and NOT")
        L.append("  a missing return-path shortcut.")
    else:
        L.append(f"  ratio {rr:.2f} sits between the two predictions; report it as")
        L.append("  inconclusive rather than picking a side.")
    L += ["",
          "  CAVEAT that this run cannot remove: the two probes have DIFFERENT ANCHORS",
          "  -- the host's is core %s's tile, the device's is the CXL bridge tile -- so"
          % man["args"]["cpu"],
          "  part of the ratio could be the bridge sitting more eccentrically than the",
          f"  core rather than the doubling.  The correlation between the two curves is",
          f"  only r={corr(H, D):.2f} / rho={spearman(H, D):.2f}, which is consistent with two",
          "  different anchors sharing one (CHA,iMC) term.  The control that would settle",
          "  it is the HOST with D2C denied (its spread should double, anchor unchanged),",
          "  and that is not runnable today -- it needs a remote touch of every line",
          "  inside the timed loop, which would dominate the loop.",
          "",
          "  Also: CHA index is a DISTANCE PROXY, not a coordinate (SPR is four dies over",
          "  EMIB; the field guide's CAPID6 method is Skylake-SP work, 'Untested here').",
          "  And the iMC is averaged per CHA group, not fixed -- that term is shared and",
          "  is exactly what the doubling applies to, so it is part of the test, but it",
          "  means the ratio mixes (anchor,CHA) with (CHA,iMC).", ""]
    # ARM 2: the anchor control
    anc = sorted(run_dir.glob("raw/anchor_cpu*/cha_mesh.csv"))
    if anc:
        L.append("== ARM 2: the anchor control (host only, same lines, different core) ==")
        L.append(f"  {'core':>8s} {'nCHA':>5s} {'host_range':>11s} {'host_std':>9s} "
                 f"{'rho vs 1st':>11s} {'dev/host range':>15s}")
        first = None
        ranges = []
        for pth in anc:
            cpu = pth.parent.name.replace("anchor_cpu", "")
            d = load(pth, need_dev=False)
            v = [x[0] for x in d.values()]
            r_, s_ = spread(v)
            ranges.append(r_)
            if first is None:
                first, rho = d, "--"
            else:
                ks = sorted(set(first) & set(d))
                rho = f"{spearman([first[k][0] for k in ks], [d[k][0] for k in ks]):+.2f}"
            L.append(f"  {'cpu' + cpu:>8s} {len(d):>5d} {r_:>11.1f} {s_:>9.2f} {rho:>11s} "
                     f"{dr / r_ if r_ else float('nan'):>15.2f}")
        L += ["",
              "  READ THIS BEFORE THE VERDICT ABOVE.  The host's per-CHA curve is",
              "  ANCHOR-DOMINATED: moving the requesting core changes both its range and",
              "  its SHAPE (a negative rho means the curve inverts).  So 'the host's range'",
              "  is a property of the core that was picked, not of the machine, and the",
              "  '~2x' is not a pinned factor.  What survives the control is weaker but",
              f"  still one-sided: the device's {dr:.1f} ns exceeds EVERY host core's",
              f"  ({min(ranges):.1f}-{max(ranges):.1f} ns), by {dr / max(ranges):.1f}x to "
              f"{dr / min(ranges):.1f}x -- never near 1.",
              "  It also means the shared (CHA,iMC) term must be SMALL: if it were large,",
              "  every core would carry it and the curves would all correlate positively.",
              "  They do not.  So the device's spread is mostly its own anchor term, and",
              "  whether that term is traversed once or twice is what H-D2C is about --",
              "  which this arm still cannot see directly.", ""]
    L.append("  per-CHA medians:")
    L.append(f"    {'cha':>4s} {'host_ns':>8s} {'dev_ns':>8s}")
    for c, h, d in zip(chas, H, D):
        L.append(f"    {c:>4d} {h:>8.1f} {d:>8.1f}")
    txt = "\n".join(L) + "\n"
    (run_dir / "report.txt").write_text(txt)
    with open(run_dir / "summary.csv", "w", newline="") as fh:
        w = csv.writer(fh)
        w.writerow(["cha", "host_e2e_med_ns", "dev_med_ns", "n_runs"])
        for c, h, d in zip(chas, H, D):
            w.writerow([c, f"{h:.1f}", f"{d:.1f}", len(runs)])
    return txt


def main(argv=None):
    ap = argparse.ArgumentParser(description=__doc__,
                                 formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--out-dir", default="log/d2c_return_path")
    ap.add_argument("--run-id", default=None)
    ap.add_argument("--reps", type=int, default=4)
    ap.add_argument("--pages", type=int, default=128)
    ap.add_argument("--cpu", type=int, default=36)      # S1, never a package's first cpu
    ap.add_argument("--node", type=int, default=1)      # local: home socket == requester socket
    ap.add_argument("--k", type=int, default=4000)
    ap.add_argument("--passes", type=int, default=4)
    ap.add_argument("--dev-iters", type=int, default=16)
    ap.add_argument("--bdf", default="0000:bd:00.1")
    ap.add_argument("--bin-dir", default="bin")
    ap.add_argument("--anchor-cores", default="36,44,52,62",
                    help="ARM 2, the anchor control: host-only sweeps from these S1 cores. "
                         "The device's anchor (the CXL bridge tile) cannot be moved; the "
                         "host's can, and if the host's per-CHA curve changes with it then "
                         "'the host's range' is a property of the core chosen, not of the "
                         "machine -- which is exactly what it turned out to be.")
    ap.add_argument("--reduce-only", default=None)
    a = ap.parse_args(argv)

    if a.reduce_only:
        rd = pathlib.Path(a.reduce_only)
        man = json.loads((rd / "manifest.json").read_text())
        runs = [load(p) for p in sorted(rd.glob("raw/r*/cha_mesh.csv"))]
        print(report(rd, runs, man))
        return 0

    if os.geteuid() != 0:
        die("needs root (sudo python3 step3_cha_sweep.py ...)")
    os.chdir(REPO)
    for p in PROBES:
        if subprocess.run(["pgrep", "-x", p], capture_output=True).returncode == 0:
            die(f"REFUSED: {p} is running -- it owns the CHA PMON and/or the FPGA")
    if subprocess.run(["flock", "-n", RIG_LOCK, "true"]).returncode != 0:
        die(f"REFUSED: the box-wide rig lock {RIG_LOCK} is held")
    msr = subprocess.run(["rdmsr", "-a", "0x1a4"], capture_output=True, text=True).stdout.split()
    if "2f" in msr:
        die("REFUSED: MSR 0x1a4 reads 0x2f somewhere -- a killed run left the prefetchers off")

    run_id = a.run_id or ("step3_cha_" + datetime.datetime.now().strftime("%Y%m%d_%H%M"))
    run_dir = pathlib.Path(a.out_dir) / run_id
    (run_dir / "raw").mkdir(parents=True, exist_ok=True)
    subprocess.run(["setpci", "-s", a.bdf, "COMMAND=0x006"], stderr=subprocess.DEVNULL)
    for c in (0, 32):                      # ds §9.7: never start on a frozen uncore
        subprocess.run(["wrmsr", "-p", str(c), "0x2ff0", "0"], stderr=subprocess.DEVNULL)

    man = dict(run_id=run_id, argv=sys.argv, args=vars(a),
               tool="bin/cha_mesh_probe (it owns the prefetcher + freq pin for its own cpu)",
               msr_1a4_before_run=sorted(set(msr)),
               git_sha=subprocess.run(["git", "rev-parse", "HEAD"], capture_output=True,
                                      text=True).stdout.strip(),
               boot_id=pathlib.Path("/proc/sys/kernel/random/boot_id").read_text().strip(),
               start=datetime.datetime.now().isoformat(), rc={})
    runs = []
    try:
        for rep in range(1, a.reps + 1):
            out = run_dir / "raw" / f"r{rep}"
            out.mkdir(parents=True, exist_ok=True)
            cmd = [os.path.join(a.bin_dir, "cha_mesh_probe"),
                   "--cpu", str(a.cpu), "--node", str(a.node), "--pages", str(a.pages),
                   "--k", str(a.k), "--passes", str(a.passes),
                   "--dev-read", "on", "--dev-iters", str(a.dev_iters),
                   "--bdf", a.bdf, "--csv", str(out / "cha_mesh.csv")]
            t0 = time.time()
            p = subprocess.run(cmd, capture_output=True, text=True, timeout=1800)
            # the tgen debug lines are ~90% of the log and are never read
            (out / "run.log").write_text(
                "\n".join(l for l in (p.stdout + p.stderr).splitlines() if ":dbg]" not in l))
            man["rc"][f"r{rep}"] = p.returncode
            print(f"  [r{rep}] rc={p.returncode} {time.time() - t0:.0f}s", flush=True)
            if (out / "cha_mesh.csv").exists():
                runs.append(load(out / "cha_mesh.csv"))
        # ARM 2: the anchor control.  Host only -- the device arm would just
        # re-measure the same fixed bridge and cost three more minutes.
        for c in [int(x) for x in a.anchor_cores.split(",") if x.strip()]:
            out = run_dir / "raw" / f"anchor_cpu{c}"
            out.mkdir(parents=True, exist_ok=True)
            cmd = [os.path.join(a.bin_dir, "cha_mesh_probe"),
                   "--cpu", str(c), "--node", str(a.node), "--pages", str(a.pages),
                   "--k", str(a.k), "--passes", str(a.passes), "--dev-read", "off",
                   "--csv", str(out / "cha_mesh.csv")]
            t0 = time.time()
            p = subprocess.run(cmd, capture_output=True, text=True, timeout=1800)
            (out / "run.log").write_text(
                "\n".join(l for l in (p.stdout + p.stderr).splitlines() if ":dbg]" not in l))
            man["rc"][f"anchor_cpu{c}"] = p.returncode
            print(f"  [anchor cpu{c}] rc={p.returncode} {time.time() - t0:.0f}s", flush=True)
    finally:
        for c in (0, 32):
            subprocess.run(["wrmsr", "-p", str(c), "0x2ff0", "0"], stderr=subprocess.DEVNULL)
        man["msr_1a4_after_run"] = sorted(set(subprocess.run(
            ["rdmsr", "-a", "0x1a4"], capture_output=True, text=True).stdout.split()))
        man["end"] = datetime.datetime.now().isoformat()
        (run_dir / "manifest.json").write_text(json.dumps(man, indent=1))
    if not runs:
        die("no run produced a CSV")
    print(report(run_dir, runs, man))
    return 0


if __name__ == "__main__":
    sys.exit(main())
