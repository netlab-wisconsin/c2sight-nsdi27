#!/usr/bin/env python3
"""run_cold_read_window.py -- the campaign driver for
doc/specs/2026-09-11-cold-read-window-ds.zh.md.

    sudo -n python3 python/experiments/cold_read_window/run_cold_read_window.py \
        --stage smoke|A|B|C|legacy [--run-dir log/cold_read_window/<stamp>] \
        [--wait] [--build] [--dry-run]

One invocation runs ONE stage and appends to one run directory. The ds §4
order -- A, then B, then C only when B's G5 says the boundary is stable -- is
therefore a sequence of invocations with a gate between them: stage C refuses
to start unless <run>/gates.json carries B_boundary_stable = true (--force-c
overrides, and says so in the manifest). --dry-run prints the plan and
touches nothing.

ONE REPLAY is one bin/bw_run process: 512 MiB of 2 MiB hugetlb pages on the
home node, socket-1 workers pinned and ramped, >= 3 s of discarded rounds,
then (flush, settle, read, drain) rounds for a 3 s wall budget with the home
iMC + M2M counters enabled in ONE phase of EVERY round, then as many IDLE
rounds through the same boundaries. Its --cold-out directory (summary.json,
rounds.csv, snaps.csv) plus stdout.log is the raw record, under
raw/<stage>/<cell>/rep<r>/<phase>.a<attempt>/. raw/replays.jsonl indexes them.

THE RIG (ds §9). The driver refuses rather than shares:
  * the box-wide flock log/gdir_bw_lat/.rig.lock, taken before anything else
    and held for the whole stage (--wait blocks on it instead of refusing);
  * no other repo binary, perf or pcm process -- checked before the stage
    (30 s quiet) and again before every replay;
  * MSR 0x1a4: read on every cpu, a leaked 0x2f is refused, |= 0x2f for the
    stage, the AS-FOUND value written back (python/lib/prefetch_msr.py);
  * MSR 0x620: read per package, 0x1717 for the stage (the uncore pin the old
    HDM.coldsat control ran under), the as-found value written back;
  * 2 MiB hugepages on nodes 0 and 1: raised only if short, lowered back only
    if nobody changed them meanwhile;
  * cpufreq governor / min / max of every participating cpu: recorded, and
    written back if a killed bw_run left its pin behind.
"""

import argparse
import datetime
import fcntl
import hashlib
import json
import os
import pathlib
import random
import re
import signal
import subprocess
import sys
import time

HERE = pathlib.Path(__file__).resolve().parent
REPO = HERE.parents[2]
sys.path.insert(0, str(REPO / "python" / "lib"))
sys.path.insert(0, str(HERE))
from prefetch_msr import PrefetchBracket, online_cpus   # noqa: E402
import reduce_cold_read_window as red                    # noqa: E402

DS = "doc/specs/2026-09-11-cold-read-window-ds.zh.md"
RIG_LOCK = REPO / "log" / "gdir_bw_lat" / ".rig.lock"
BW_RUN = REPO / "bin" / "bw_run"
WS_BYTES = 512 << 20
REQ_SOCKET = 1
HOMES = (0, 1)
PHASES = ("flush", "flush_tail", "read", "read_tail", "cycle")
MSR_PREFETCH = 0x1A4
MSR_UNCORE = 0x620
UNCORE_PIN = 0x1717
HP_NEED = WS_BYTES // (2 << 20) + 16      # 256 pages + slack, per node
REPLAY_TIMEOUT_S = 300
G3_RETRIES = 2
QUIET_S = 30
# The counter gate (bw_coldwin.h): the MSR 0x2ff0 package freeze. The per-fd
# ioctl switch opens the boxes one at a time over milliseconds -- the first
# smoke (log/cold_read_window/20260911_0722) is its record.
COUNTER_SWITCH = "freeze"

# ds §4. settle/drain in us; `configs` are (flush_settle_us, read_drain_us).
STAGES = {
    # Not in the ds matrix: a one-minute look that the counters open, gate
    # and reduce on this box before A spends a quarter of an hour.
    "smoke": dict(idx=0, threads=(16,), configs=[(200, 200)], reps=1,
                  phases=("read", "flush_tail", "cycle"), timing=True,
                  duration_ms=1000, warmup_ms=1000),
    "A": dict(idx=1, threads=(1, 16), configs=[(200, 200)], reps=3,
              phases=PHASES, timing=True),
    "B": dict(idx=2, threads=(16,),
              configs=[(0, 200), (200, 200), (2000, 200), (200, 0), (200, 2000)],
              reps=3, phases=PHASES, timing=True),
    "C": dict(idx=3, threads=(1, 2, 4, 8, 12, 16, 24, 32), configs=[(200, 200)],
              reps=3, phases=("read", "flush", "cycle"), timing=True),
    # ds §4: the old --cold-pass at 16 threads, zero settle, no drain, the
    # wall bracket -- a reproduction of the old construction, never used for
    # phase attribution.
    "legacy": dict(idx=4, threads=(16,), configs=[(0, 0)], reps=3,
                   phases=("cycle",), timing=False),
    # ds §4 revision B2 (2026-09-11): B's cross-process G5 failed on a
    # directory-write fraction fixed per PROCESS. B2 alternates the boundary
    # value round by round inside ONE process -- even rounds 200 us, odd
    # rounds the alternative -- so that fraction cancels in the difference.
    # Configs are (settle, drain, alternated axis, alternative value). Read
    # window only (G5's quantity), plus the paired no-PMON construction for
    # each arm's bandwidth. B already measured the tails.
    "B2": dict(idx=5, threads=(16,),
               configs=[(200, 200, "settle", 2000), (200, 200, "drain", 2000),
                        (200, 200, "settle", 0), (200, 200, "drain", 0)],
               reps=3, phases=("read",), timing=True),
}


def utcnow():
    return datetime.datetime.now(datetime.timezone.utc).isoformat()


def die(msg):
    print(msg, file=sys.stderr, flush=True)
    raise SystemExit(1)


# ------------------------------------------------------------- placement ----

def parse_cpulist(s):
    out = []
    for part in s.strip().split(","):
        if not part:
            continue
        if "-" in part:
            a, b = part.split("-")
            out.extend(range(int(a), int(b) + 1))
        else:
            out.append(int(part))
    return out


def cpu_topo(cpu):
    base = "/sys/devices/system/cpu/cpu%d/topology/" % cpu
    with open(base + "physical_package_id") as f:
        pkg = int(f.read())
    with open(base + "core_id") as f:
        core = int(f.read())
    with open(base + "thread_siblings_list") as f:
        sib = f.read().strip()
    return pkg, core, sib


def physical_cpus(node):
    """The cpus of @node that head their own SMT sibling list: one per core."""
    with open("/sys/devices/system/node/node%d/cpulist" % node) as f:
        cpus = parse_cpulist(f.read())
    out = []
    for c in cpus:
        _, _, sib = cpu_topo(c)
        if parse_cpulist(sib)[0] == c:
            out.append(c)
    return out


def placement(threads):
    """ds §3: the first @threads physical cores of socket 1; the conductor on
    the next free physical core of socket 1, or -- when the workers fill the
    socket -- on the LAST physical core of socket 0 (never cpu 0: the boot
    cpu, and the uncore cpumask cpu every socket-0 perf ioctl lands on)."""
    s1 = physical_cpus(REQ_SOCKET)
    if threads > len(s1):
        die("REFUSED: %d threads but socket %d has %d physical cores" %
            (threads, REQ_SOCKET, len(s1)))
    workers = s1[:threads]
    rest = s1[threads:]
    if rest:
        return workers, rest[0], "requester socket"
    s0 = physical_cpus(1 - REQ_SOCKET)
    return workers, s0[-1], ("other socket: the workers fill socket %d (ds §3 "
                             "placement difference)" % REQ_SOCKET)


# ------------------------------------------------------------------- MSRs ---

def msr_read(cpu, reg):
    fd = os.open("/dev/cpu/%d/msr" % cpu, os.O_RDONLY)
    try:
        return int.from_bytes(os.pread(fd, 8, reg), "little")
    finally:
        os.close(fd)


def msr_write(cpu, reg, val):
    fd = os.open("/dev/cpu/%d/msr" % cpu, os.O_WRONLY)
    try:
        os.pwrite(fd, int(val).to_bytes(8, "little"), reg)
    finally:
        os.close(fd)


def package_cpus():
    """One online cpu per package: the lowest-numbered."""
    out = {}
    for c in online_cpus():
        pkg = cpu_topo(c)[0]
        out.setdefault(pkg, c)
    return out


class UncoreBracket:
    """MSR 0x620 is package-scoped: read on one cpu per package, pin, and
    write the AS-FOUND value back (ds §9: never a hard-coded restore)."""

    def __init__(self):
        self.cpus = package_cpus()
        self.as_found = {}
        self.armed = False

    def read_all(self):
        self.as_found = {p: msr_read(c, MSR_UNCORE) for p, c in self.cpus.items()}
        return dict(self.as_found)

    def arm(self):
        self.armed = True
        for c in self.cpus.values():
            msr_write(c, MSR_UNCORE, UNCORE_PIN)

    def ok(self):
        return all(msr_read(c, MSR_UNCORE) == UNCORE_PIN for c in self.cpus.values())

    def restore(self):
        if not self.armed:
            return
        for p, c in self.cpus.items():
            try:
                msr_write(c, MSR_UNCORE, self.as_found[p])
            except OSError:
                pass
        self.armed = False

    def verify(self):
        return {p: {"now": msr_read(c, MSR_UNCORE), "expected": self.as_found[p]}
                for p, c in self.cpus.items()
                if msr_read(c, MSR_UNCORE) != self.as_found[p]}


# -------------------------------------------------------------- hugepages ---

HP_PATH = "/sys/devices/system/node/node%d/hugepages/hugepages-2048kB/%s"


def hp_read(node):
    with open(HP_PATH % (node, "nr_hugepages")) as f:
        nr = int(f.read())
    with open(HP_PATH % (node, "free_hugepages")) as f:
        free = int(f.read())
    return nr, free


def hp_write(node, nr):
    with open(HP_PATH % (node, "nr_hugepages"), "w") as f:
        f.write(str(nr))


class HugepageBracket:
    def __init__(self, nodes, need):
        self.nodes, self.need = nodes, need
        self.as_found, self.set_to, self.restored = {}, {}, {}

    def ensure(self):
        for n in self.nodes:
            nr, free = hp_read(n)
            self.as_found[n] = {"nr": nr, "free": free}
            if free >= self.need:
                continue
            hp_write(n, nr + (self.need - free))
            nr2, free2 = hp_read(n)
            self.set_to[n] = nr2
            print("[hugepages] node %d: nr %d -> %d (free %d -> %d)" %
                  (n, nr, nr2, free, free2), flush=True)
            if free2 < self.need:
                die("REFUSED: node %d has only %d free 2 MiB pages after raising "
                    "nr_hugepages to %d; need %d (ds §3: never a 4 KiB fallback)"
                    % (n, free2, nr2, self.need))

    def restore(self):
        for n, tgt in list(self.set_to.items()):
            nr, free = hp_read(n)
            if nr != tgt:
                self.restored[n] = "skipped: nr is %d, not the %d we set" % (nr, tgt)
                continue
            try:
                hp_write(n, self.as_found[n]["nr"])
            except OSError as e:
                self.restored[n] = "failed: %s" % e
                continue
            self.restored[n] = "nr %d -> %d (now %s)" % (tgt, self.as_found[n]["nr"],
                                                          hp_read(n))
            del self.set_to[n]


# ---------------------------------------------------------------- cpufreq ---

FREQ = "/sys/devices/system/cpu/cpu%d/cpufreq/%s"


def freq_state(cpus):
    out = {}
    for c in sorted(set(cpus)):
        try:
            out[c] = {k: open(FREQ % (c, k)).read().strip()
                      for k in ("scaling_governor", "scaling_min_freq",
                                "scaling_max_freq", "cpuinfo_max_freq")}
        except OSError as e:
            out[c] = {"error": str(e)}
    return out


def freq_restore(saved):
    """Write back min / max where a killed bw_run left its pin (its own
    restore is an atexit hook, which a kill skips)."""
    fixed = []
    for c, st in saved.items():
        if "error" in st:
            continue
        try:
            cur_min = open(FREQ % (c, "scaling_min_freq")).read().strip()
            cur_max = open(FREQ % (c, "scaling_max_freq")).read().strip()
            if cur_min != st["scaling_min_freq"]:
                open(FREQ % (c, "scaling_min_freq"), "w").write(st["scaling_min_freq"])
                fixed.append(c)
            if cur_max != st["scaling_max_freq"]:
                open(FREQ % (c, "scaling_max_freq"), "w").write(st["scaling_max_freq"])
                fixed.append(c)
        except OSError:
            pass
    return sorted(set(fixed))


# -------------------------------------------------------------- the rig -----

def take_rig_lock(wait, note):
    RIG_LOCK.parent.mkdir(parents=True, exist_ok=True)
    # O_APPEND: the file is a shared, append-only log other sessions write to.
    fd = os.open(RIG_LOCK, os.O_RDWR | os.O_CREAT | os.O_APPEND, 0o644)
    t0 = time.time()
    try:
        fcntl.flock(fd, fcntl.LOCK_EX | fcntl.LOCK_NB)
    except OSError:
        if not wait:
            os.close(fd)
            die("REFUSED: another campaign holds the box-wide rig lock %s "
                "(use --wait to queue):\n  %s" %
                (RIG_LOCK, open(RIG_LOCK).read().strip().splitlines()[-1:]))
        print("[rig] %s is held; waiting (flock)..." % RIG_LOCK, flush=True)
        fcntl.flock(fd, fcntl.LOCK_EX)
    waited = time.time() - t0
    os.write(fd, ("%s cold_read_window %s pid=%d\n" % (utcnow(), note, os.getpid())).encode())
    print("[rig] lock taken after %.0f s" % waited, flush=True)
    return fd, waited


def foreign_users():
    """Other processes that would share the uncore PMU or the memory system:
    any repo binary, perf or pcm. Matched on argv[0]'s basename against bin/,
    which is immune to the 15-char comm truncation and to ps clipping."""
    names = set(os.listdir(REPO / "bin")) if (REPO / "bin").exists() else set()
    names |= {"perf", "pcm", "pcm-memory", "pcm-pcie", "pcm-numa"}
    me = os.getpid()
    out = []
    for d in os.listdir("/proc"):
        if not d.isdigit() or int(d) == me:
            continue
        try:
            with open("/proc/%s/cmdline" % d, "rb") as f:
                argv = f.read().split(b"\0")
        except OSError:
            continue
        if not argv or not argv[0]:
            continue
        a0 = os.path.basename(argv[0].decode("utf-8", "replace"))
        if a0 in names:
            out.append((int(d), b" ".join(argv).decode("utf-8", "replace")[:200]))
    return out


def wait_quiet(max_wait_s):
    """QUIET_S seconds with no foreign user, sampled every 5 s."""
    t0 = time.time()
    clean_since = None
    while True:
        f = foreign_users()
        now = time.time()
        if f:
            clean_since = None
            if now - t0 > max_wait_s:
                die("REFUSED: the rig is not quiet after %.0f s: %s" % (now - t0, f[:3]))
            print("[rig] waiting on %d foreign process(es): %s" % (len(f), f[0][1][:100]),
                  flush=True)
        else:
            clean_since = clean_since or now
            if now - clean_since >= QUIET_S:
                return now - t0
        time.sleep(5)


# ---------------------------------------------------------------- git etc ---

def sh(cmd, **kw):
    return subprocess.run(cmd, capture_output=True, text=True, cwd=REPO, **kw)


def sha256(path):
    h = hashlib.sha256()
    with open(path, "rb") as f:
        for chunk in iter(lambda: f.read(1 << 20), b""):
            h.update(chunk)
    return h.hexdigest()


def archive_git(run_dir, stage):
    sha = sh(["git", "rev-parse", "HEAD"]).stdout.strip()
    status = sh(["git", "status", "--porcelain"]).stdout.splitlines()
    patch = run_dir / "raw" / ("git_dirty_code_%s.patch" % stage)
    diff = sh(["git", "diff", "HEAD", "--", "src", "include", "python", "tests",
               "Makefile", "build.mk"]).stdout
    untracked = sh(["git", "ls-files", "--others", "--exclude-standard", "--",
                    "src", "include", "python/experiments/cold_read_window",
                    "tests/unit"]).stdout.split()
    with open(patch, "w") as f:
        f.write(diff)
        for u in untracked:
            p = REPO / u
            if p.is_file() and p.stat().st_size < (1 << 20):
                f.write("\n# ---- untracked: %s\n" % u)
                f.write(p.read_text(errors="replace"))
    return {"git_sha": sha, "git_dirty_code_patch": str(patch.relative_to(run_dir)),
            "git_status_porcelain_lines": len(status),
            "git_status_code": [l for l in status if re.search(
                r" (src|include|python|tests)/", l)]}


# ------------------------------------------------------------------- plan ---

def stage_plan(stage, reps, seed, c_tails):
    S = STAGES[stage]
    phases = list(PHASES if (stage == "C" and c_tails) else S["phases"])
    if S["timing"]:
        phases.append("none")
    # Every config is (home, threads, settle, drain, axis, alt): axis/alt name
    # the alternated boundary of a paired (B2) config and are None otherwise.
    configs = [(h, t, c[0], c[1], c[2] if len(c) > 2 else None,
                c[3] if len(c) > 2 else None)
               for h in HOMES for t in S["threads"] for c in S["configs"]]
    items = []
    for rep in range(1, reps + 1):
        rng = random.Random(seed * 1000 + S["idx"] * 100 + rep)
        order = list(configs)
        rng.shuffle(order)                       # ds §4: home/threads order random
        k = (rep - 1) % len(phases)
        rot = phases[k:] + phases[:k]            # ds §4: phase order rotates
        for cfg in order:
            for ph in rot:
                items.append((cfg, rep, ph))
    return items, phases


def replay_cmd(stage, cfg, phase, out_dir, duration_ms, warmup_ms):
    """bw_run argv for one replay of @cfg = (home, threads, settle, drain,
    axis, alt). A paired (B2) config adds the alternated boundary: even rounds
    use settle/drain, odd rounds replace @axis with @alt."""
    cmd, workers, cond = _replay_cmd_base(stage, cfg[:4], phase, out_dir,
                                          duration_ms, warmup_ms,
                                          red.cell_id(stage, *cfg))
    axis, alt = cfg[4], cfg[5]
    if axis == "settle":
        cmd += ["--cold-alt-settle-us", str(alt)]
    elif axis == "drain":
        cmd += ["--cold-alt-drain-us", str(alt)]
    return cmd, workers, cond


def _replay_cmd_base(stage, cfg, phase, out_dir, duration_ms, warmup_ms, cell):
    home, thr, settle, drain = cfg
    workers, cond, _ = placement(thr)
    cmd = [str(BW_RUN), "--actor", "host", "--dir", "rd", "--target",
           "dram:%d" % home, "--op-socket", str(REQ_SOCKET), "--cold-pass",
           "--setup", "none", "--ws-bytes", str(WS_BYTES), "--hp", "2M",
           "--cpus", ",".join(map(str, workers)), "--conductor-cpu", str(cond),
           "--duration-ms", str(duration_ms), "--case", "CRW.%s.%s" % (cell, phase)]
    if stage == "legacy":
        cmd += ["--imc"]                         # the old wall bracket, verbatim
    else:
        cmd += ["--cold-settle-us", str(settle), "--cold-read-drain-us", str(drain),
                "--cold-warmup-ms", str(warmup_ms), "--cold-counter-phase", phase,
                "--cold-out", str(out_dir)]
        if phase != "none":
            # Named in every argv even though it is bw_run's default: the ds §8
            # record says why the freeze replaced the ioctl switch, and a
            # replay's own command line should say which one it ran.
            cmd += ["--cold-counter-switch", COUNTER_SWITCH]
    return cmd, workers, cond


def parse_legacy(text):
    """The fields of the old row that the reducer needs, from bw_run stdout."""
    out = {}
    m = re.search(r"ops\s+:\s+completed=(\d+) over ([0-9.]+) s", text)
    if m:
        out["completed_ops"] = int(m.group(1))
    m = re.search(r"^\s*notes\s+:\s+(.*)$", text, re.M)
    if m:
        for kv in m.group(1).split(";"):
            if "=" not in kv:
                continue
            k, v = kv.split("=", 1)
            try:
                out[k] = int(v)
            except ValueError:
                try:
                    out[k] = float(v)
                except ValueError:
                    out[k] = v
    return out


# ------------------------------------------------------------------- main ---

class Abort(Exception):
    pass


def on_signal(signum, _frame):
    raise Abort("signal %d" % signum)


def main(argv=None):
    ap = argparse.ArgumentParser(description=__doc__,
                                 formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--stage", required=True, choices=sorted(STAGES))
    ap.add_argument("--run-dir", default=None,
                    help="log/cold_read_window/<stamp>; created if absent, appended if present")
    ap.add_argument("--reps", type=int, default=None, help="override the ds repeat count")
    ap.add_argument("--seed", type=int, default=20260911)
    ap.add_argument("--duration-ms", type=int, default=None, help="default: the ds 3000")
    ap.add_argument("--warmup-ms", type=int, default=None, help="default: the ds 3000")
    ap.add_argument("--c-tails", action="store_true",
                    help="stage C also samples flush_tail / read_tail (ds §4: required "
                         "when B shows the tails are not negligible)")
    ap.add_argument("--force-c", action="store_true",
                    help="start C without a stable B verdict (recorded in the manifest)")
    ap.add_argument("--wait", action="store_true", help="queue on the rig flock")
    ap.add_argument("--quiet-timeout", type=int, default=1800)
    ap.add_argument("--build", action="store_true",
                    help="under the lock: make bin/bw_run bin/bw_coldwin_test, run the "
                         "unit test, then `make check`, before the first replay")
    ap.add_argument("--allow-check-fail", action="store_true")
    ap.add_argument("--accept-leaked-0x1a4", action="store_true")
    ap.add_argument("--dry-run", action="store_true")
    a = ap.parse_args(argv)

    S = STAGES[a.stage]
    reps = a.reps or S["reps"]
    dur = a.duration_ms or S.get("duration_ms", 3000)
    warm = a.warmup_ms if a.warmup_ms is not None else S.get("warmup_ms", 3000)
    if a.stage not in ("smoke", "legacy") and warm < 3000:
        die("REFUSED: ds §3 needs >= 3 s of discarded rounds (got --warmup-ms %d)" % warm)
    run_dir = pathlib.Path(a.run_dir) if a.run_dir else \
        REPO / "log" / "cold_read_window" / datetime.datetime.now().strftime("%Y%m%d_%H%M%S")
    items, phases = stage_plan(a.stage, reps, a.seed, a.c_tails)

    if a.dry_run:
        print("run_dir %s  stage %s  reps %d  phases %s  %d replays" %
              (run_dir, a.stage, reps, phases, len(items)))
        for cfg, rep, ph in items:
            home, thr, se, dr = cfg[:4]
            if ph in ("flush_tail", "read_tail") and \
                    (se if ph == "flush_tail" else dr) == 0:
                print("  rep%d %s %s: not_sampled" % (rep, red.cell_id(a.stage, *cfg), ph))
                continue
            cmd, _, _ = replay_cmd(a.stage, cfg, ph, run_dir / "raw" / "...", dur, warm)
            print("  rep%d %-22s %-10s %s" % (rep, red.cell_id(a.stage, *cfg), ph,
                                               " ".join(cmd[1:])))
        return 0

    if os.geteuid() != 0:
        die("REFUSED: needs root (sudo -n python3 %s ...)" % sys.argv[0])
    os.chdir(REPO)
    if a.stage == "C" and not a.force_c:
        g = run_dir / "gates.json"
        stable = json.load(open(g)).get("B_boundary_stable") if g.exists() else None
        if stable is not True:
            die("REFUSED: stage C needs stage B's G5 verdict B_boundary_stable = true in "
                "%s (found %s). ds §4: if B is not stable, record it and revise the "
                "plan; never pick the parameters that minimise the writes." % (g, stable))
    (run_dir / "raw").mkdir(parents=True, exist_ok=True)
    man_path = run_dir / "manifest.json"
    manifest = json.load(open(man_path)) if man_path.exists() else {
        "schema": 1, "run_id": run_dir.name, "ds": DS, "stages": {}}
    if manifest["stages"].get(a.stage, {}).get("completed"):
        die("REFUSED: stage %s already completed in %s; use a new --run-dir" % (a.stage, run_dir))
    # A stage that was refused or aborted may be run again; its record is
    # kept, not overwritten, under previous_attempts.
    prev = manifest["stages"].pop(a.stage, None)
    st = manifest["stages"].setdefault(a.stage, {})
    if prev:
        hist = prev.pop("previous_attempts", [])
        st["previous_attempts"] = hist + [prev]
    st.update({"argv": sys.argv, "resolved": {**vars(a), "reps": reps, "duration_ms": dur,
                                              "warmup_ms": warm, "run_dir": str(run_dir)},
               "phases": phases, "seed": a.seed, "started": utcnow(),
               "order": ["rep%d %s %s" % (rep, red.cell_id(a.stage, *cfg), ph)
                         for cfg, rep, ph in items]})

    def save():
        tmp = man_path.with_suffix(".tmp")
        with open(tmp, "w") as f:
            json.dump(manifest, f, indent=1, default=str)
        os.replace(tmp, man_path)

    lock_fd, waited = take_rig_lock(a.wait, "stage=%s run=%s" % (a.stage, run_dir.name))
    st["rig_lock"] = {"path": str(RIG_LOCK), "waited_s": round(waited, 1)}
    signal.signal(signal.SIGINT, on_signal)
    signal.signal(signal.SIGTERM, on_signal)
    signal.signal(signal.SIGHUP, on_signal)

    pf = PrefetchBracket()
    unc = UncoreBracket()
    hp = HugepageBracket(HOMES, HP_NEED)
    thr_all = sorted(set(cfg[1] for cfg, _, _ in items))
    place = {}
    for t in thr_all:
        w, c, note = placement(t)
        place[t] = {"workers": w, "conductor": c, "note": note,
                    "topology": {str(x): cpu_topo(x) for x in w + [c]}}
    part_cpus = sorted(set(x for p in place.values() for x in p["workers"] + [p["conductor"]]))
    freq_before = freq_state(part_cpus)
    st["placement"] = {str(t): v for t, v in place.items()}
    st["cpufreq_before"] = freq_before
    rc_stage = 0
    t_stage = time.time()
    try:
        st["quiet_wait_s"] = round(wait_quiet(a.quiet_timeout), 1)
        st.update(archive_git(run_dir, a.stage))
        found = pf.read_all()
        st["msr_1a4_before_run"] = pf.summary()
        st["msr_1a4_as_found"] = {str(k): hex(v) for k, v in found.items()}
        if any(v == 0x2F for v in found.values()) and not a.accept_leaked_0x1a4:
            die("REFUSED: MSR 0x1a4 reads 0x2f on some cpu -- a killed run left the "
                "prefetchers off, and 0x2f would then be recorded and restored as the "
                "machine's value. Restore it by hand (this host: 0x20).")
        st["msr_0x620_as_found"] = {str(k): hex(v) for k, v in unc.read_all().items()}
        hp.ensure()
        st["hugepages_as_found"] = hp.as_found
        st["hugepages_set_to"] = dict(hp.set_to)
        save()

        if a.build:
            blog = run_dir / "raw" / ("build_%s.log" % a.stage)
            # Build as the user who ran sudo, never as root: a root make leaves
            # root-owned objects in build/ and bin/, and every later non-root
            # build in every session then fails on them.
            asuser = ["sudo", "-u", os.environ["SUDO_USER"]] \
                if os.environ.get("SUDO_USER") else []
            with open(blog, "w") as bl:
                for cmd in (asuser + ["make", "-j16", "bin/bw_run", "bin/bw_coldwin_test"],
                            ["bin/bw_coldwin_test"], asuser + ["make", "-j16", "check"]):
                    print("[build] %s" % " ".join(cmd), flush=True)
                    bl.write("$ %s\n" % " ".join(cmd)); bl.flush()
                    r = subprocess.run(cmd, cwd=REPO, stdout=bl, stderr=subprocess.STDOUT)
                    bl.write("[rc=%d]\n" % r.returncode); bl.flush()
                    st.setdefault("build", []).append({"cmd": cmd, "rc": r.returncode})
                    if r.returncode != 0:
                        tail = open(blog).read().splitlines()[-25:]
                        print("\n".join(tail))
                        if cmd[-1] != "check" or not a.allow_check_fail:
                            die("REFUSED: %s failed (rc=%d); see %s" %
                                (" ".join(cmd), r.returncode, blog))
            save()
        if not BW_RUN.exists():
            die("REFUSED: %s is not built" % BW_RUN)
        st["bw_run_sha256"] = sha256(BW_RUN)
        st["bw_run_mtime"] = datetime.datetime.fromtimestamp(
            BW_RUN.stat().st_mtime, datetime.timezone.utc).isoformat()

        pf.arm()
        unc.arm()
        st["msr_1a4_armed"] = "0x2f OR-ed into every cpu"
        st["msr_0x620_armed"] = hex(UNCORE_PIN)
        save()

        index = run_dir / "raw" / "replays.jsonl"
        walls = []
        for n_item, (cfg, rep, ph) in enumerate(items, 1):
            home, thr, se, dr, axis, alt = cfg
            cell = red.cell_id(a.stage, *cfg)
            base = {"stage": a.stage, "cell_id": cell, "home": home, "threads": thr,
                    "settle": se, "drain": dr, "axis": axis, "alt": alt,
                    "rep": rep, "phase": ph, "ws_bytes": WS_BYTES}
            if ph in ("flush_tail", "read_tail") and (se if ph == "flush_tail" else dr) == 0:
                with open(index, "a") as f:
                    f.write(json.dumps({**base, "mode": "not_sampled", "attempt": 0,
                                        "dir": None, "rc": None}) + "\n")
                continue
            mode = "legacy" if a.stage == "legacy" else \
                ("timing_only" if ph == "none" else "pmon")
            for attempt in range(G3_RETRIES + 1):
                rel = pathlib.Path("raw") / a.stage / cell / ("rep%d" % rep) / \
                    ("%s.a%d" % (ph, attempt))
                d = run_dir / rel
                d.mkdir(parents=True, exist_ok=True)
                cmd, workers, cond = replay_cmd(a.stage, cfg, ph, d, dur, warm)
                f = foreign_users()
                if f:
                    wait_quiet(a.quiet_timeout)
                cpus_chk = workers + [cond]
                pf_pre = all((msr_read(c, MSR_PREFETCH) & 0x2F) == 0x2F for c in cpus_chk)
                un_pre = unc.ok()
                t0 = time.time()
                with open(d / "stdout.log", "w") as out:
                    out.write("$ %s\n" % " ".join(cmd)); out.flush()
                    try:
                        r = subprocess.run(cmd, cwd=REPO, stdout=out,
                                           stderr=subprocess.STDOUT,
                                           timeout=REPLAY_TIMEOUT_S)
                        rc = r.returncode
                    except subprocess.TimeoutExpired:
                        rc = -9
                wall = time.time() - t0
                pf_post = all((msr_read(c, MSR_PREFETCH) & 0x2F) == 0x2F for c in cpus_chk)
                un_post = unc.ok()
                rec = {**base, "mode": mode, "attempt": attempt, "dir": str(rel),
                       "rc": rc, "cmd": cmd, "t_start": t0, "wall_s": round(wall, 3),
                       "prefetch_ok": pf_pre and pf_post, "uncore_ok": un_pre and un_post,
                       "workers": workers, "conductor": cond}
                if mode == "legacy":
                    rec["legacy"] = parse_legacy(open(d / "stdout.log").read())
                bg = None
                if mode == "pmon" and rc == 0 and (d / "summary.json").exists():
                    bg = red.background(json.load(open(d / "summary.json")))
                rec["bg"] = bg
                with open(index, "a") as fx:
                    fx.write(json.dumps(rec) + "\n")
                walls.append(wall)
                print("[%s %d/%d] %s rep%d %-10s a%d rc=%d %.1fs%s" %
                      (a.stage, n_item, len(items), cell, rep, ph, attempt, rc, wall,
                       "" if bg is None else " bg=%.2f%%" % (100 * bg)), flush=True)
                if rc != 0:
                    rc_stage = rc_stage or 2
                    print("  stdout tail:\n    " + "\n    ".join(
                        open(d / "stdout.log").read().splitlines()[-8:]), flush=True)
                    break
                if mode == "pmon" and ph in red.G3_PHASES and (bg is None or bg > red.G3_MAX_BG):
                    print("  G3: read-event background %s > %.0f%% -- rerun (ds §5.3)" %
                          (bg, 100 * red.G3_MAX_BG), flush=True)
                    continue
                break
        if walls:
            med = sorted(walls)[len(walls) // 2]
            est = {}
            for s2 in ("B", "C"):
                n2 = len(stage_plan(s2, STAGES[s2]["reps"], a.seed, False)[0])
                est[s2] = {"replays": n2, "median_replay_s": round(med, 1),
                           "estimate_min": round(n2 * med / 60.0, 1)}
            st["budget_estimate"] = est
            if a.stage == "A":
                print("[budget] median replay %.1f s -> B ~%.0f min, C ~%.0f min" %
                      (med, est["B"]["estimate_min"], est["C"]["estimate_min"]), flush=True)
        st["completed"] = True
    except Abort as e:
        print("[abort] %s -- restoring the machine" % e, flush=True)
        st["aborted"] = str(e)
        rc_stage = 130
    except SystemExit as e:
        # die() has printed why. Record the refusal, restore below, and leave
        # the stage re-runnable: it is not `completed`.
        st["refused"] = True
        rc_stage = e.code if isinstance(e.code, int) and e.code else 1
    finally:
        # bw_run's freeze switch holds MSR 0x2ff0 on the home package between
        # windows and reopens it on a clean exit; a replay killed on timeout
        # cannot. Clear it on both packages, always (ds §9).
        unfrozen = {}
        for pkg, cpu in package_cpus().items():
            try:
                msr_write(cpu, 0x2FF0, 0)
                unfrozen[str(pkg)] = "cleared on cpu %d" % cpu
            except OSError as e:
                unfrozen[str(pkg)] = "FAILED on cpu %d: %s" % (cpu, e)
        st["msr_0x2ff0_cleared"] = unfrozen
        pf.restore()
        unc.restore()
        hp.restore()
        fixed = freq_restore(freq_before)
        st["msr_1a4_restore_mismatch"] = {str(k): v for k, v in pf.verify().items()}
        st["msr_0x620_restore_mismatch"] = unc.verify() if unc.as_found else {}
        st["hugepages_restore"] = hp.restored
        st["cpufreq_after"] = freq_state(part_cpus)
        st["cpufreq_rewritten"] = fixed
        st["finished"] = utcnow()
        st["wall_s"] = round(time.time() - t_stage, 1)
        st["rc"] = rc_stage
        save()
        os.close(lock_fd)
        print("[restore] 0x1a4 mismatches %s; 0x620 mismatches %s; hugepages %s; "
              "cpufreq rewritten on %s" % (st["msr_1a4_restore_mismatch"] or "none",
                                           st["msr_0x620_restore_mismatch"] or "none",
                                           hp.restored or "unchanged", fixed or "none"),
              flush=True)

    if st.get("refused"):
        print("[refused] stage %s did not run; the machine is restored and the "
              "stage can be run again in %s" % (a.stage, run_dir), flush=True)
        return rc_stage
    gates, report = red.reduce_run(run_dir)
    # An excerpt only; end it on a line boundary so the [done] line below is
    # a line of its own (log watchers match it at the start of a line).
    sys.stdout.write(report[:6000].rstrip("\n") + "\n")
    print("[done] stage %s rc=%d -> %s" % (a.stage, rc_stage, run_dir), flush=True)
    return rc_stage


if __name__ == "__main__":
    sys.exit(main())
