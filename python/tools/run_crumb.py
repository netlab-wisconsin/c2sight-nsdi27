#!/usr/bin/env python3
"""
run_crumb.py -- breadcrumb wrapper for runs that can hard-reset this host.

WHY THIS EXISTS. Five hard resets on 2026-08-17..19 left nothing behind. A
fatal machine check resets the CPU before the page cache reaches disk, so the
last 30-50 s of every log died with the machine; every post-mortem so far had
to be rebuilt from directory mtimes and journal sudo records
(doc/opened_issues/hdm_db_nc_host_reset.md, section 4). This wrapper makes the
next death cheap to read instead:

  * every child line is timestamped and fsync'd BEFORE the next one is read,
    so the crumb file survives a reset that eats everything else;
  * the machine state that matters is captured before and after the run;
  * --post-crash reads the leftovers after the reboot and answers the two
    questions the investigation needs: WHICH CELL died, and was the box
    grinding or frozen when it went (section 4.3, reading (a) vs (b)).

THE fsync IS THE WHOLE POINT. Plain `>> file` buffers in the page cache and
loses exactly the tail you need. A global sync(1) per line would also work but
syncs every filesystem; os.fsync() on the one fd is the targeted version and
costs ~0.1-1 ms a line, which a 6 s / ~600-line probe run can afford.

SAFETY GATES. These refuse rather than warn, because the cost of being wrong
is a reboot:

  * node-1 hugepages reserved. The 1 GiB hugetlb buffer at a boot-fixed PA is
    what first reached DIMMA1's bad location (section 4.7); with the node-1
    pool at 0 that path cannot be taken at all. Override with
    --allow-node1-hugepages.
  * another probe already running. The FPGA is a singleton -- the TGEN FSM,
    the CLST counters and the PMON programming are all static global state --
    and two drivers wedged it past software recovery on 2026-08-08.

The wrapped program keeps its own refusals (--allow-dimma1-risk,
--allow-hdm-db-nc-risk); this wrapper does not duplicate or override them.

USAGE
    sudo python3 python/tools/run_crumb.py [wrapper opts] -- <cmd> [args...]
    sudo python3 python/tools/run_crumb.py --post-crash      # after a reboot
    python3 python/tools/run_crumb.py --list                 # past crumb runs

EXAMPLE
    sudo python3 python/tools/run_crumb.py --note "hdm_db nc, hugepage arm" -- \\
        bin/device_bw_lat_probe --row d__hdm_db --hint nc --allow-hdm-db-nc-risk \\
        --rates off --reps 1 --out-dir log/device_bw_lat/crumbtest
"""

import argparse
import json
import os
import re
import shutil
import subprocess
import sys
import time

REPO = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
CRUMB_ROOT = os.path.join(REPO, "log", "crumbs")
DEFAULT_BDF = "0000:bd:00.1"
MSR_PREFETCH_CTL = 0x1A4

# Lines worth pulling back out of a crumb file during forensics. The buffer PA
# is the one that says WHICH physical memory the dead run was walking, which is
# the whole hugepage-vs-small-page question (section 4.7).
KEY_LINE_RE = re.compile(
    r"\[(buf|bw_alloc|calib|fatal|warn|interf|cha|hdm_discover)\]|REFUSED|INVALID"
)
CELL_LINE_RE = re.compile(r"\[(cell|trace)\s")


# --------------------------------------------------------------------------
# best-effort state capture. Nothing here may raise: a probe that cannot run
# because the wrapper tripped over ipmitool is strictly worse than no wrapper.
# --------------------------------------------------------------------------

def sh(cmd, timeout=20):
    """Run a command, return (rc, stdout+stderr). Never raises."""
    try:
        p = subprocess.run(cmd, shell=isinstance(cmd, str), capture_output=True,
                           text=True, timeout=timeout)
        return p.returncode, (p.stdout or "") + (p.stderr or "")
    except Exception as e:                                   # noqa: BLE001
        return -1, "run_crumb: %s: %s" % (cmd, e)


def read_text(path, limit=4096):
    try:
        with open(path, "r") as f:
            return f.read(limit).strip()
    except Exception:                                        # noqa: BLE001
        return None


def hugepage_state():
    """Per-node hugepage pools. The node-1 2 MiB pool is the gated one."""
    out = {}
    base = "/sys/devices/system/node"
    try:
        nodes = sorted(d for d in os.listdir(base) if d.startswith("node"))
    except Exception:                                        # noqa: BLE001
        return out
    for n in nodes:
        hp = os.path.join(base, n, "hugepages")
        if not os.path.isdir(hp):
            continue
        pools = {}
        for size in sorted(os.listdir(hp)):
            nr = read_text(os.path.join(hp, size, "nr_hugepages"))
            free = read_text(os.path.join(hp, size, "free_hugepages"))
            if nr is not None:
                pools[size] = {"nr": int(nr), "free": int(free or -1)}
        out[n] = pools
    return out


def node1_2m_reserved(hp):
    try:
        return hp.get("node1", {}).get("hugepages-2048kB", {}).get("nr", 0)
    except Exception:                                        # noqa: BLE001
        return 0


def msr_1a4(cpu=0):
    """Read MSR 0x1a4 without changing it (plat_cpu_prefetch_read's analogue).
    A raw pread, because a failed read and a genuine 0 must not look alike."""
    try:
        fd = os.open("/dev/cpu/%d/msr" % cpu, os.O_RDONLY)
    except Exception:                                        # noqa: BLE001
        return None
    try:
        b = os.pread(fd, 8, MSR_PREFETCH_CTL)
        return int.from_bytes(b, "little") if len(b) == 8 else None
    except Exception:                                        # noqa: BLE001
        return None
    finally:
        os.close(fd)


def pci_command(bdf):
    """PCIe COMMAND register. Memory-Space + Bus-Master must be set or every
    MMIO silently fails -- the BAR gotcha in CLAUDE.md."""
    try:
        with open("/sys/bus/pci/devices/%s/config" % bdf, "rb") as f:
            f.seek(4)
            return int.from_bytes(f.read(2), "little")
    except Exception:                                        # noqa: BLE001
        return None


def sel_state():
    """BMC SEL tail plus the BMC-vs-host clock offset.

    The offset matters: --post-crash compares a SEL timestamp against a crumb
    line's host timestamp to decide grinding-vs-frozen, and this box's BMC runs
    a couple of seconds off."""
    st = {"last_id": None, "tail": [], "bmc_time": None, "offset_s": None}
    if not shutil.which("ipmitool"):
        return st
    rc, out = sh(["ipmitool", "sel", "list"], timeout=30)
    if rc == 0:
        lines = [l for l in out.splitlines() if l.strip()]
        st["tail"] = lines[-6:]
        for l in reversed(lines):
            m = re.match(r"\s*([0-9a-fA-F]+)\s*\|", l)
            if m:
                st["last_id"] = int(m.group(1), 16)
                break
    host_before = time.time()
    rc, out = sh(["ipmitool", "sel", "time", "get"], timeout=15)
    if rc == 0 and out.strip():
        st["bmc_time"] = out.strip()
        # ipmitool prints a 12-hour clock on this BMC ("01:46:12 AM UTC"), but
        # not on every one -- try both rather than silently returning no offset.
        for fmt in ("%m/%d/%Y %I:%M:%S %p %Z", "%m/%d/%Y %H:%M:%S %Z",
                    "%m/%d/%Y %I:%M:%S %p", "%m/%d/%Y %H:%M:%S"):
            try:
                bmc = time.mktime(time.strptime(out.strip(), fmt))
            except ValueError:
                continue
            st["offset_s"] = round(bmc - host_before, 1)
            break
    return st


def running_probes():
    """Other processes executing a binary out of this repo's bin/. The FPGA is
    a singleton; a second driver is how it got wedged on 2026-08-08."""
    found = []
    binroot = os.path.join(REPO, "bin") + os.sep
    for pid in os.listdir("/proc"):
        if not pid.isdigit() or int(pid) == os.getpid():
            continue
        try:
            exe = os.readlink("/proc/%s/exe" % pid)
        except Exception:                                    # noqa: BLE001
            continue
        if exe.startswith(binroot):
            cmd = (read_text("/proc/%s/cmdline" % pid) or "").replace("\0", " ")
            found.append({"pid": int(pid), "exe": exe, "cmdline": cmd.strip()})
    return found


def capture(bdf):
    return {
        "wall": time.strftime("%Y-%m-%dT%H:%M:%S%z"),
        "monotonic": round(time.monotonic(), 3),
        "boot_id": read_text("/proc/sys/kernel/random/boot_id"),
        "uptime_s": float((read_text("/proc/uptime") or "0 0").split()[0]),
        "hugepages": hugepage_state(),
        "msr_1a4_cpu0": msr_1a4(0),
        "msr_1a4_cpu32": msr_1a4(32),
        "pci_command": pci_command(bdf),
        "sel": sel_state(),
    }


# --------------------------------------------------------------------------
# the run
# --------------------------------------------------------------------------

def durable_line(fh, text):
    """Write one line and make it survive a machine check. flush() alone only
    reaches the page cache, which is precisely what the reset eats."""
    fh.write(text + "\n")
    fh.flush()
    os.fsync(fh.fileno())


def chown_to_invoker(path):
    """Leave artifacts readable without sudo, even if the run never returns."""
    uid, gid = os.environ.get("SUDO_UID"), os.environ.get("SUDO_GID")
    if uid and gid:
        try:
            os.chown(path, int(uid), int(gid))
        except Exception:                                    # noqa: BLE001
            pass


def bdf_from_cmd(cmd):
    for i, a in enumerate(cmd):
        if a == "--bdf" and i + 1 < len(cmd):
            return cmd[i + 1]
    return DEFAULT_BDF


def do_run(args):
    cmd = args.cmd
    if not cmd:
        sys.exit("run_crumb: nothing to run -- put the command after `--`")
    bdf = bdf_from_cmd(cmd)

    # ---- gates, before anything is created ---------------------------
    hp = hugepage_state()
    n1 = node1_2m_reserved(hp)
    if n1 and not args.allow_node1_hugepages:
        sys.exit(
            "REFUSED: node 1 has %d x 2 MiB hugepages reserved.\n"
            "  A 1 GiB hugetlb buffer on node 1 sits at a boot-fixed physical\n"
            "  address and is what first reached DIMMA1's bad location -- see\n"
            "  doc/opened_issues/hdm_db_nc_host_reset.md section 4.7. Clear it\n"
            "  with:  echo 0 | sudo tee /sys/devices/system/node/node1/"
            "hugepages/hugepages-2048kB/nr_hugepages\n"
            "  or pass --allow-node1-hugepages if that is the arm under test."
            % n1)
    others = running_probes()
    if others and not args.allow_concurrent:
        lines = "\n".join("    pid %d  %s" % (o["pid"], o["cmdline"]) for o in others)
        sys.exit(
            "REFUSED: another repo binary is already running:\n%s\n"
            "  The FPGA is a singleton (TGEN FSM / CLST counters / PMON are\n"
            "  static globals); two drivers wedged it past software recovery on\n"
            "  2026-08-08. Pass --allow-concurrent only if you know it is inert."
            % lines)

    # ---- crumb directory ---------------------------------------------
    stamp = time.strftime("%Y%m%d_%H%M%S")
    prog = os.path.basename(cmd[0])
    d = os.path.join(CRUMB_ROOT, "%s_%s" % (stamp, prog))
    os.makedirs(d, exist_ok=True)
    chown_to_invoker(CRUMB_ROOT)
    chown_to_invoker(d)
    # fsync the DIRECTORY once, so the entry itself survives -- fsync on the
    # file below covers its data, not its creation.
    dfd = os.open(d, os.O_RDONLY)
    os.fsync(dfd)
    os.close(dfd)

    pre = capture(bdf)
    pre["cmd"] = cmd
    pre["note"] = args.note
    pre["cwd"] = os.getcwd()
    rc, sha = sh(["git", "-C", REPO, "rev-parse", "--short", "HEAD"])
    pre["git_sha"] = sha.strip() if rc == 0 else None
    rc, dirty = sh(["git", "-C", REPO, "status", "--porcelain"])
    pre["git_dirty_files"] = len(dirty.splitlines()) if rc == 0 else None
    with open(os.path.join(d, "pre.json"), "w") as f:
        json.dump(pre, f, indent=2)
        f.flush()
        os.fsync(f.fileno())
    chown_to_invoker(os.path.join(d, "pre.json"))

    crumb_path = os.path.join(d, "crumb.log")
    fh = open(crumb_path, "a")
    chown_to_invoker(crumb_path)

    t0 = time.time()
    durable_line(fh, "# run_crumb %s" % stamp)
    durable_line(fh, "# cmd: %s" % " ".join(cmd))
    durable_line(fh, "# git: %s (%s dirty files)"
                     % (pre["git_sha"], pre["git_dirty_files"]))
    durable_line(fh, "# node1 2M hugepages: %d   msr_1a4(cpu0): %s   "
                     "pci_command: %s"
                     % (n1, hex(pre["msr_1a4_cpu0"]) if pre["msr_1a4_cpu0"] is not None else "n/a",
                        hex(pre["pci_command"]) if pre["pci_command"] is not None else "n/a"))
    if args.note:
        durable_line(fh, "# note: %s" % args.note)

    # stdbuf keeps a child that block-buffers on a pipe from hiding its tail.
    # device_bw_lat_probe fflush()es every cell line itself, but the wrapper
    # must not depend on the wrapped program being careful.
    run_cmd = cmd
    if shutil.which("stdbuf"):
        run_cmd = ["stdbuf", "-oL", "-eL"] + cmd

    print("[crumb] -> %s" % crumb_path, flush=True)
    proc = subprocess.Popen(run_cmd, stdout=subprocess.PIPE,
                            stderr=subprocess.STDOUT, text=True, bufsize=1)
    try:
        for line in proc.stdout:
            line = line.rstrip("\n")
            durable_line(fh, "%s %8.3f | %s"
                             % (time.strftime("%H:%M:%S"), time.time() - t0, line))
            print(line, flush=True)
    except KeyboardInterrupt:
        durable_line(fh, "# interrupted by SIGINT")
        proc.terminate()
    rcode = proc.wait()
    elapsed = time.time() - t0

    durable_line(fh, "# exit rc=%d after %.1f s" % (rcode, elapsed))
    post = capture(bdf)
    post["rc"] = rcode
    post["elapsed_s"] = round(elapsed, 2)
    with open(os.path.join(d, "post.json"), "w") as f:
        json.dump(post, f, indent=2)
        f.flush()
        os.fsync(f.fileno())
    chown_to_invoker(os.path.join(d, "post.json"))
    fh.close()

    # A UE that did NOT reset the box still shows up here, and that is the
    # cheapest warning this rig can produce -- crash 1 had exactly that,
    # 44 s before it died.
    a, b = pre["sel"].get("last_id"), post["sel"].get("last_id")
    if a is not None and b is not None and b > a:
        print("\n[crumb] *** %d NEW BMC SEL RECORD(S) DURING THIS RUN -- the "
              "machine survived, but something was logged:" % (b - a), flush=True)
        for l in post["sel"]["tail"]:
            print("   " + l, flush=True)

    print("[crumb] rc=%d  %.1f s  artifacts: %s" % (rcode, elapsed, d), flush=True)
    return rcode


# --------------------------------------------------------------------------
# forensics
# --------------------------------------------------------------------------

def hhmmss(s):
    """'01:44:18' -> seconds since midnight. Crumb lines are always 24-hour."""
    h, m, sec = s.split(":")
    return int(h) * 3600 + int(m) * 60 + int(sec)


SEL_TIME_RE = re.compile(r"(\d{1,2}):(\d\d):(\d\d)\s*(AM|PM)?", re.I)


def sel_time_secs(line):
    """Seconds since midnight from a SEL line.

    ipmitool prints a 12-HOUR clock with AM/PM on this BMC ('10:53:45 PM'), so
    reading it as HH:MM:SS is wrong by 12 hours for half of every day -- which
    would silently flip the grinding-vs-frozen verdict instead of failing."""
    m = SEL_TIME_RE.search(line)
    if not m:
        return None
    h, mi, s = int(m.group(1)), int(m.group(2)), int(m.group(3))
    ap = (m.group(4) or "").upper()
    if ap == "PM" and h != 12:
        h += 12
    elif ap == "AM" and h == 12:
        h = 0
    return h * 3600 + mi * 60 + s


def classify_gap(gap_s):
    """Was the box grinding or frozen when it went? -> (key, explanation).

    Section 4.3: a run that dies mid-work stops producing output AT the fault,
    so the gap is ~0; a run that finishes and then hangs in SMM goes silent for
    ~13 s first. The thresholds leave a deliberate no-man's land instead of
    forcing a call out of one ambiguous episode.

    The sanity guard matters more than it looks: crumb lines carry only
    HH:MM:SS and SEL records carry only a wall time, so a run that crossed
    midnight -- or a stale SEL record from a previous episode -- produces a
    negative or enormous difference. Reporting that as a verdict would be
    worse than reporting nothing."""
    if gap_s is None:
        return ("unknown", "no comparable timestamps")
    if gap_s < -2 or gap_s > 3600:
        return ("unknown",
                "the first new SEL record and the last crumb line are %.0f s "
                "apart -- almost certainly not the same episode (a crossed "
                "midnight, or a stale record). Compare the dates by hand."
                % gap_s)
    if gap_s >= 5:
        return ("frozen",
                "FROZEN (section 4.3, reading (b)). Output stopped %.0f s "
                "before the fault was logged -- alive but silent, which is "
                "what an SMM stall looks like." % gap_s)
    if gap_s <= 2:
        return ("mid_work",
                "DIED MID-WORK (section 4.3, reading (a)). Output ran right up "
                "to the fault -- no silent interval.")
    return ("ambiguous",
            "ambiguous at a %.0f s gap. Needs another episode." % gap_s)


def crumb_dirs():
    if not os.path.isdir(CRUMB_ROOT):
        return []
    return sorted(os.path.join(CRUMB_ROOT, x) for x in os.listdir(CRUMB_ROOT)
                  if os.path.isdir(os.path.join(CRUMB_ROOT, x)))


def load_json(path):
    try:
        with open(path) as f:
            return json.load(f)
    except Exception:                                        # noqa: BLE001
        return None


def do_list(_args):
    dirs = crumb_dirs()
    if not dirs:
        print("no crumb runs under %s" % CRUMB_ROOT)
        return 0
    print("%-34s %-8s %s" % ("run", "outcome", "cmd"))
    for d in dirs:
        pre = load_json(os.path.join(d, "pre.json")) or {}
        post = load_json(os.path.join(d, "post.json"))
        outcome = ("rc=%d" % post["rc"]) if post else "DIED"
        cmd = " ".join((pre.get("cmd") or [])[:6])
        print("%-34s %-8s %s" % (os.path.basename(d), outcome, cmd))
    return 0


def do_post_crash(args):
    dirs = crumb_dirs()
    if not dirs:
        print("no crumb runs under %s -- nothing to analyse" % CRUMB_ROOT)
        return 1
    d = args.dir or dirs[-1]
    pre = load_json(os.path.join(d, "pre.json"))
    post = load_json(os.path.join(d, "post.json"))
    print("=== crumb run: %s" % os.path.basename(d))
    if not pre:
        print("no pre.json -- the wrapper itself died before the run started")
        return 1
    print("cmd     : %s" % " ".join(pre.get("cmd") or []))
    print("note    : %s" % (pre.get("note") or "-"))
    print("git     : %s (%s dirty files)"
          % (pre.get("git_sha"), pre.get("git_dirty_files")))
    print("node1 2M hugepages at start: %d" % node1_2m_reserved(pre.get("hugepages") or {}))

    if post:
        print("\nVERDICT: this run COMPLETED (rc=%d, %.1f s). Not a crash."
              % (post["rc"], post.get("elapsed_s", -1)))
        return 0

    # ---- it died -----------------------------------------------------
    lines = []
    try:
        with open(os.path.join(d, "crumb.log")) as f:
            lines = [l.rstrip("\n") for l in f]
    except Exception as e:                                   # noqa: BLE001
        print("cannot read crumb.log: %s" % e)
        return 1

    body = [l for l in lines if not l.startswith("#")]
    print("\ncrumb lines: %d (%d header)" % (len(body), len(lines) - len(body)))

    key = [l for l in body if KEY_LINE_RE.search(l)]
    if key:
        print("\n--- key lines (buffer PA, allocator, warnings) ---")
        for l in key[:25]:
            print("  " + l)

    cells = [l for l in body if CELL_LINE_RE.search(l)]
    print("\n--- last cells reached ---")
    for l in cells[-5:] or ["  (no cell line at all -- it died before cell 0)"]:
        print("  " + l)

    print("\n--- last 5 lines before the machine went ---")
    for l in body[-5:]:
        print("  " + l)

    # ---- grinding or frozen? -----------------------------------------
    last_ts = None
    m = re.match(r"(\d\d:\d\d:\d\d)\s+([\d.]+)\s+\|", body[-1]) if body else None
    if m:
        last_ts, last_off = m.group(1), float(m.group(2))
        print("\nlast output at %s (%.1f s into the run)" % (last_ts, last_off))

    # "could not read the SEL" and "the SEL has nothing new" are opposite
    # conclusions -- crash 5's whole significance is that it left NO record --
    # so they must never print the same sentence.
    sel_now = sel_state()
    pre_id = (pre.get("sel") or {}).get("last_id")
    now_id = sel_now.get("last_id")
    new = []
    if now_id is None:
        print("\ncould not read the BMC SEL: it needs root, and ipmitool must be\n"
              "  installed. RE-RUN THIS UNDER sudo -- the SEL diff is what dates\n"
              "  the fault, and without it there is no grinding-vs-frozen call.")
    elif pre_id is None:
        print("\npre.json carries no SEL baseline, so there is nothing to diff\n"
              "  against (the wrapper could not reach the BMC when it started).")
    elif now_id - pre_id <= 0:
        print("\nno new BMC SEL record since the run started, and the SEL WAS\n"
              "  readable -- so this is a real absence, not a missing tool.\n"
              "  Either the reset left no record (that happened once already,\n"
              "  crash 5), or this run was killed by something that is not a\n"
              "  machine check.")
    else:
        new = sel_now["tail"][-(now_id - pre_id):]
    if new:
        print("\n--- %d NEW BMC SEL record(s) since the run started ---" % len(new))
        for l in new:
            print("  " + l)
        sel_secs = sel_time_secs(new[0])
        if sel_secs is not None and last_ts:
            off = (pre.get("sel") or {}).get("offset_s") or 0.0
            gap = sel_secs - hhmmss(last_ts) - off
            print("\ngap from last output to the first new SEL record: %.0f s "
                  "(BMC clock offset %.1f s applied)" % (gap, off))
            _, why = classify_gap(gap)
            print("VERDICT: %s" % why)

    print("\nA reminder from section 4.3: a healthy full ladder is ~6 s. A crumb\n"
          "log that stops far past that was already in trouble when it died.")
    return 0


def main():
    ap = argparse.ArgumentParser(
        description="breadcrumb wrapper for runs that can hard-reset this host",
        formatter_class=argparse.RawDescriptionHelpFormatter,
        epilog="see doc/opened_issues/hdm_db_nc_host_reset.md section 5")
    ap.add_argument("--post-crash", action="store_true",
                    help="analyse the newest crumb run after a reboot")
    ap.add_argument("--list", action="store_true", help="list past crumb runs")
    ap.add_argument("--dir", help="operate on this crumb dir instead of the newest")
    ap.add_argument("--note", default="", help="free text recorded in pre.json")
    ap.add_argument("--allow-node1-hugepages", action="store_true",
                    help="run even with a node-1 hugepage pool reserved "
                         "(that is the arm that reached DIMMA1)")
    ap.add_argument("--allow-concurrent", action="store_true",
                    help="run even though another repo binary is live")
    ap.add_argument("cmd", nargs=argparse.REMAINDER,
                    help="-- followed by the command to wrap")
    args = ap.parse_args()
    if args.cmd and args.cmd[0] == "--":
        args.cmd = args.cmd[1:]

    if args.list:
        return do_list(args)
    if args.post_crash:
        return do_post_crash(args)
    return do_run(args)


if __name__ == "__main__":
    sys.exit(main())
