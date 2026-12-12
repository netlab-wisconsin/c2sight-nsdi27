#!/usr/bin/env python3
"""
read_interc_l2_2x2 -- read the {victim socket} x {memory node} control.

THE QUANTITY IS EACH ARM'S OWN post/pre RATIO, not its latency. A socket-0
victim and a socket-1 victim do not have the same absolute latency and are not
supposed to; what is being compared is how much each one LOSES when the probe
starts sleeping 20 ms between bursts. See log.md section 9.9.

  remote arms ~3.6x and local arms ~1.05x -> the variable is REMOTE HOME
  both socket-0 arms alike                -> the variable is NODE 0's MEMORY
  anything else                           -> neither; the finding stays open

Usage: python3 python/experiments/path1_bw_lat/read_interc_l2_2x2.py [run_dir]
"""
import csv
import glob
import os
import sys

import numpy as np

sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)),
                                "..", "..", "..", "python"))
from lib.run_samples import Run                                # noqa: E402

ARMS = [("s1_local",  "S1 core", "node 1", "local"),
        ("s1_remote", "S1 core", "node 0", "REMOTE"),
        ("s0_local",  "S0 core", "node 0", "local"),
        ("s0_remote", "S0 core", "node 1", "REMOTE")]


def main():
    run = sys.argv[1] if len(sys.argv) > 1 else sorted(
        glob.glob("log/path1_bw_lat/interc_l2_home_2x2_*"))[-1]
    print("run: %s\n" % run)
    print("%-11s %-8s %-7s %-7s %8s %8s %7s %9s"
          % ("arm", "victim", "memory", "home", "pre", "post", "ratio", "L3_HIT"))
    got = {}
    for name, vic, mem, home in ARMS:
        d = os.path.join(run, name)
        if not os.path.isfile(os.path.join(d, "result.csv")):
            print("%-11s %-8s %-7s %-7s   (not run yet)" % (name, vic, mem, home))
            continue
        r = Run(d)
        ms = int(r.manifest["victim_min_samples"])
        pre, post = [], []
        for rep in (1, 2, 3):
            try:
                v = r.ns_per_hop(r.hbl_pass(rep, "0.000"))
            except KeyError:
                continue
            pre.append(np.mean(v[:ms]))
            if len(v) > ms:
                post.append(np.mean(v[ms:]))
        if not pre or not post:
            print("%-11s  (no samples)" % name)
            continue
        a, b = float(np.mean(pre)), float(np.mean(post))
        row = [x for x in csv.DictReader(open(os.path.join(d, "result.csv")))
               if x["target_bw_gib_s"] == "0.000" and x["valid"] == "1"]
        l3 = row[0]["co_l3_per_hop"] if row else "?"
        # COUNTER COHERENCE GATE. One dependent load per hop means l2+l3 must
        # land near 1. When it does not, that arm's counters are describing
        # something other than the chase and must not be compared against the
        # others -- only its latency is usable. Measured 2026-08-20: the
        # socket-0 remote arm read l2+l3 = 1.44 while the other three read
        # 0.96-1.05, which is why the L3_HIT column below cannot carry the
        # verdict on its own.
        l2 = float(row[0]["co_l2_per_hop"]) if row else 0.0
        sum23 = l2 + (float(l3) if l3 != "?" else 0.0)
        bad = "" if 0.85 <= sum23 <= 1.15 else "  COUNTERS SUSPECT (l2+l3=%.2f)" % sum23
        got[name] = b / a
        print("%-11s %-8s %-7s %-7s %8.2f %8.2f %6.2fx %9s%s"
              % (name, vic, mem, home, a, b, b / a, l3, bad))

    if len(got) == 4:
        print()
        rem = [got["s1_remote"], got["s0_remote"]]
        loc = [got["s1_local"], got["s0_local"]]
        print("remote arms: %.2fx %.2fx    local arms: %.2fx %.2fx"
              % (rem[0], rem[1], loc[0], loc[1]))
        # A verdict, stated so it can be wrong rather than hedged. The
        # third branch is not a cop-out: with one cell of four affected there
        # is no main effect to name, and saying so is the result.
        hot = [k for k, v in got.items() if v > 2.0]
        if sorted(hot) == ["s0_remote", "s1_remote"]:
            print("VERDICT: the variable is REMOTE HOME -- both remote arms lose "
                  "the ring over a 20 ms idle and both local arms keep it, "
                  "whichever socket the victim sits on.")
        elif sorted(hot) == ["s0_local", "s1_remote"]:
            print("VERDICT: the variable is NODE 0's MEMORY -- both arms reading "
                  "node 0 lose it and both reading node 1 keep it, whichever "
                  "socket the victim sits on. Distance is irrelevant.")
        elif len(hot) == 1:
            print("VERDICT: NEITHER main effect. Only %s is affected, so this is "
                  "an INTERACTION of victim socket and memory node, not a "
                  "property of either. Report the four ratios; do not name a "
                  "cause, and do not restate it as a remote-home effect -- the "
                  "mirror arm is clean." % hot[0])
        elif not hot:
            print("VERDICT: no arm reproduces the effect. Whatever produced it "
                  "in the original campaign is not captured by this 2x2.")
        else:
            print("VERDICT: unexpected pattern (%s hot). The finding stays open; "
                  "report the four ratios and do not name a cause."
                  % ", ".join(sorted(hot)))
    return 0


if __name__ == "__main__":
    sys.exit(main())
