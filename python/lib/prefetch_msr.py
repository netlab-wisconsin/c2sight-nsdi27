"""prefetch_msr.py — the global MSR 0x1a4 (hardware prefetcher) bracket.

Every sequential-access bandwidth measurement in this repo runs with the core
hardware prefetchers disabled, and restores the AS-FOUND value afterwards, not
a constant: this host reads back 0x20 (bit 5, the L2 AMP prefetcher, already
off; the four classic ones on), so writing 0x0 would ENABLE AMP and change the
machine.

Two ways to get that bracket:

  per core, in C   plat_cpu_prefetch_off() (include/platform/plat_cpu.h) --
                   what every `exp_*` binary gets for free through exp_init().
  globally, here   for a campaign that spawns MANY probe processes, where a
                   per-process bracket would make each probe read 0x2f as its
                   own as-found value and restore the wrong thing.

For a campaign example see experiments/path1_bw_lat/run_path1_saturation.py.
"""

import os

MSR_PREFETCH_CTL = 0x1A4
MSR_PREFETCH_OFF_BITS = 0x2F      # bits 0-3 classic + bit 5 AMP; 0xf is NOT
                                  # enough on SPR (AMP keeps prefetching)


def online_cpus():
    """The cpu numbers in /sys/devices/system/cpu/online ("0-63,128-191")."""
    with open("/sys/devices/system/cpu/online") as f:
        spec = f.read().strip()
    out = []
    for part in spec.split(","):
        if "-" in part:
            lo, hi = part.split("-")
            out.extend(range(int(lo), int(hi) + 1))
        elif part:
            out.append(int(part))
    return out


class PrefetchBracket:
    """Read-modify-write MSR 0x1a4 on every online cpu, restore on exit.

    Written with os.pread/os.pwrite on /dev/cpu/<n>/msr rather than by
    shelling out to rdmsr/wrmsr: msr-tools may not be installed, and a
    restore that depends on a subprocess is a restore that can fail in the
    one situation it exists for.  The fds are opened once and held, so
    restore() is a bare pwrite and is safe from a signal handler.
    """

    def __init__(self, arm_all=False):
        self.arm_all = arm_all
        self.fds = {}          # cpu -> fd
        self.saved = {}        # cpu -> as-found 0x1a4
        self.armed = False
        self.dirty = False     # a probe of ours may have written 0x1a4

    def read_all(self):
        """As-found 0x1a4 per cpu.  Opens the fds; writes nothing."""
        for cpu in online_cpus():
            path = "/dev/cpu/%d/msr" % cpu
            try:
                fd = os.open(path, os.O_RDWR)
            except OSError as e:
                raise SystemExit("REFUSED: cannot open %s (%s). "
                                 "Need root + `modprobe msr`." % (path, e))
            self.fds[cpu] = fd
            self.saved[cpu] = int.from_bytes(
                os.pread(fd, 8, MSR_PREFETCH_CTL), "little")
        return dict(self.saved)

    def arm(self):
        for cpu, fd in self.fds.items():
            v = self.saved[cpu] | MSR_PREFETCH_OFF_BITS
            os.pwrite(fd, v.to_bytes(8, "little"), MSR_PREFETCH_CTL)
        self.armed = True

    def restore(self):
        """Write the as-found value back to every cpu we are responsible for.

        Runs even when this script never armed, because the cpus it repairs
        are the ones a probe of ours disabled and then died before restoring
        -- exactly the case the per-core atexit hook cannot cover.  It is
        gated on having actually launched a probe: a dry run, or a campaign
        that refused at a gate, must not write 0x1a4 at all, or it would
        stamp our as-found value over a concurrent session's live cores.
        """
        if not (self.armed or self.dirty):
            return
        for cpu, fd in self.fds.items():
            try:
                os.pwrite(fd, self.saved[cpu].to_bytes(8, "little"),
                          MSR_PREFETCH_CTL)
            except OSError:
                pass                      # best effort; verify() reports it
        self.armed = False
        self.dirty = False

    def verify(self):
        """Re-read every cpu; return the cpus whose 0x1a4 != its saved value."""
        bad = {}
        for cpu, fd in self.fds.items():
            v = int.from_bytes(os.pread(fd, 8, MSR_PREFETCH_CTL), "little")
            if v != self.saved[cpu]:
                bad[cpu] = {"now": v, "expected": self.saved[cpu]}
        return bad

    def summary(self):
        """The one value a manifest records: the as-found 0x1a4, or the set of
        them if the cpus did not agree (which would itself be the finding)."""
        vals = sorted(set(self.saved.values()))
        if not vals:
            return None
        if len(vals) == 1:
            return "0x%x" % vals[0]
        return ",".join("0x%x" % v for v in vals)
