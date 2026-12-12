#!/usr/bin/env python3
"""dev_ready - is the traffic generator's FSM idle?  Read-only.

File:   scripts/dev_ready.py
Author: Peichen Guo <pguo36@wisc.edu>

Exits 0 when TGEN_DEVICE_READY[0] == 1 (FSM idle, safe to drive), 1 otherwise.

WHY NOT JUST RUN tgen_test:  tgen_test is a smoke test - it DRIVES the
generator.  Using it as a health check means the check itself launches a task,
which is the last thing you want either side of a wedge, and its output format
differs between the healthy and wedged paths so grepping it is unreliable in
exactly the case that matters.

This reads three registers over MMIO and writes nothing.  MMIO reads do not
change the FSM, so it is safe to run at any time - including while another
process owns the device, which is how the 2026-08-08 wedge was confirmed to be
real rather than a read race.

Needs root (sysfs resourceN).

Usage:
    sudo python3 scripts/dev_ready.py [BDF] [--quiet] [--watch N]
"""
import mmap
import os
import struct
import sys
import time

TGEN_BASE          = 0x0200
OFF_DEVICE_READY   = TGEN_BASE + 0x88
OFF_LAST_TASK_DONE = TGEN_BASE + 0x90
OFF_DBG_STATE      = TGEN_BASE + 0xA0

# TGEN_DBG_STATE[2:0].  Note 3 is DONE, not WAIT_RESP - misreading that cost
# real time during the 2026-08-08 diagnosis.
STATES = {0: "IDLE", 1: "EXEC_REQ", 2: "WAIT_RESP", 3: "DONE", 4: "ERROR"}


def read_state(bdf):
    path = "/sys/bus/pci/devices/%s/resource2" % bdf
    fd = os.open(path, os.O_RDONLY | os.O_SYNC)
    try:
        m = mmap.mmap(fd, 4096, mmap.MAP_SHARED, mmap.PROT_READ)
        try:
            def rd(off):
                return struct.unpack("<Q", m[off:off + 8])[0]
            return rd(OFF_DEVICE_READY), rd(OFF_DBG_STATE), rd(OFF_LAST_TASK_DONE)
        finally:
            m.close()
    finally:
        os.close(fd)


def main(argv):
    args = [a for a in argv[1:] if not a.startswith("--")]
    bdf = args[0] if args else "0000:bd:00.1"
    quiet = "--quiet" in argv
    watch = 0
    for a in argv[1:]:
        if a.startswith("--watch"):
            watch = int(a.split("=", 1)[1]) if "=" in a else 6

    try:
        ready, dbg, last = read_state(bdf)
    except OSError as exc:
        print("dev_ready: cannot read %s BAR2: %s "
              "(need root; is the BAR armed? setpci -s %s COMMAND=0x006)"
              % (bdf, exc, bdf))
        return 2

    if watch:
        # A frozen DBG_STATE across samples, while something is supposed to be
        # driving the device, is the wedge fingerprint.
        prev = None
        changed = False
        for _ in range(watch):
            r, d, l = read_state(bdf)
            if prev is not None and d != prev:
                changed = True
            prev = d
            if not quiet:
                print("  DEVICE_READY=0x%016x  DBG_STATE=0x%016x (%s id=%d)  "
                      "LAST_TASK_DONE=0x%016x"
                      % (r, d, STATES.get(d & 7, "?"), d >> 32, l))
            time.sleep(1.0)
        if not quiet:
            print("  DBG_STATE %s across %d samples"
                  % ("CHANGED" if changed else "FROZEN", watch))
        ready, dbg, last = read_state(bdf)

    ok = bool(ready & 1)
    if not quiet:
        print("%s  DEVICE_READY=0x%016x  DBG_STATE=0x%016x (state=%s id=%d)  "
              "LAST_TASK_DONE=0x%016x"
              % ("READY" if ok else "NOT-READY", ready, dbg,
                 STATES.get(dbg & 7, "?"), dbg >> 32, last))
        if not ok:
            print("  The FSM is not idle. Try: sudo bin/tgen_test %s --reset-only" % bdf)
            print("  If DEVICE_READY stays 0 through the whole ladder, the device")
            print("  needs a POWER CYCLE.")
    return 0 if ok else 1


if __name__ == "__main__":
    sys.exit(main(sys.argv))
