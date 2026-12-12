#!/usr/bin/env python3
"""hdm_pmon_lib — parse the csl `PMON case=` line and derive (home, holder).

PMON line (pmon_emit_stdout, cacheline_state_latency.c): space-separated tokens
`key=mean[min,max]`; the mean is the substring before '['. Socket splits are
`key_s0` / `key_s1`; `key` alone = both sockets.
"""
import glob, os


def parse_pmon(rundir):
    rl = os.path.join(rundir, "run.log")
    if not os.path.isfile(rl):
        return None
    line = next((ln.strip() for ln in open(rl, errors="replace")
                 if ln.startswith("PMON case=")), None)
    if not line:
        return None
    out = {}
    for tok in line.split():
        if "=" not in tok:
            continue
        k, v = tok.split("=", 1)
        v = v.split("[", 1)[0]              # mean[min,max] -> mean
        try:
            out[k] = float(v)
        except ValueError:
            out[k] = v                     # case=..., top_socket label, etc.
    return out or None


def corner_of(p):
    """(home, node, state) from the csl corner name '<home>.<node>_<state>.<op>...'.
    e.g. 'HDM.S0_S.CXL_R-nc'->('HDM','S0','S'); 'HDM.CXL_I.CXL_R'->('HDM','CXL','I').
    The holder NODE (S0/S1) must stay in the key: the device is on socket 1, so the
    S0-holder vs S1-holder corners are distinct signals and must NOT collapse to one
    key (else load_run silently overwrites half the HDM matrix)."""
    case = p.get("case", "")
    parts = case.split(".")
    if len(parts) < 2:
        return (case, "?", "?")
    home = parts[0]
    mid = parts[1]                          # 'S0_S', 'CXL_I', 'S1_M'
    node, state = mid.rsplit("_", 1) if "_" in mid else (mid, "?")
    return (home, node, state)


def hitrate(p):
    lk = p.get("hitme_lookup", 0.0)
    return 100.0 * p.get("hitme_hit", 0.0) / lk if lk else 0.0


def load_run(runbase):
    """{(home,holder): pmon-dict} for every corner subdir with a PMON line."""
    out = {}
    for d in sorted(glob.glob(os.path.join(runbase, "*"))):
        if not os.path.isdir(d):
            continue
        p = parse_pmon(d)
        if p:
            out[corner_of(p)] = p
    return out
