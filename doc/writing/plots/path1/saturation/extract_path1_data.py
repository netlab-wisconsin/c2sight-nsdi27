#!/usr/bin/env python3
"""extract_path1_data.py — freeze the cross-core bandwidth numbers into data/.

The reduction step, kept separate from the plot script so that redrawing the
figure can never quietly change a number (FIGURE_ANATOMY.md s2).

    <RUN>/host/p*/bw.csv       -> data/host_curves.csv     the two host curves
    <RUN>/dev/p*/bw.csv        -> data/device_marks.csv    the two device points
    <RUN>/{host_cold,dev_cold,host_pf_on}/p*/bw.csv
                               -> data/controls.csv        never drawn; cited
    all                        -> data/provenance.json

WHAT THIS FIGURE IS, SINCE 2026-08-20 (v4).  Every series is CROSS-AGENT: the
data starts in SOMEBODY ELSE'S cache.  The requester never moves -- both host
curves issue from the same 16 physical cores of socket 1, and the CXL device
has the one link, also on socket 1.  The only thing that changes is WHICH
SOCKET HOLDS THE COPY.

    IntraC   16 socket-1 issuers  <- 16 socket-1 holders   (home node 1)
    InterC   16 socket-1 issuers  <- 16 socket-0 holders   (home node 0)
    InterD   the CXL device       <- 16 socket-1 holders   (home node 1)
    InterC/D the CXL device       <- 16 socket-0 holders   (home node 0)

WHAT IT REPLACED.  v3 asked "how fast does each agent read its OWN cache"
(three host levels plus the device's DCOH host-memory cache).  That is a valid
measurement of a different question, and it moved whole to
doc/writing/plots/path1_own_cache/ rather than being deleted.

WHY EVERY CELL IS ONE PASS PER ROUND.  A cross-core read CONSUMES the state it
measures: an M line read by another core is left in S, so pass 2 is an ordinary
shared-line read reported under the M corner's name.  Both v2's InterC row and
the device 2x2 fell into exactly that, and their own witnesses said so (see
log.md sections 1 and 2).  So each cell is R x (rebuild the holder state, read
it exactly once), and each pass is bracketed on its own.

WHY THE HOST ROWS ARE CURVES AND THE DEVICE ROWS ARE POINTS.  The thread count
is the host's offered-load knob; this bitstream has no per-thread axis, so a
device path is one operating point.  It is drawn as a mark plus a rule across
the plot, the same device the path2 saturation figure uses.  The device DOES
have an offered-load ladder (--rate-mops), and the point is the top of it; the
ladder is what decides whether that point is a ceiling or a lower bound.

BOUND vs CEILING, and why a point is drawn hollow.  Two AXI request ports issue
at most one request per 400 MHz PLD cycle each, so 2 x 398 = 796 Mops/s is the
GENERATOR'S own cap, not the path's.  A point whose achieved rate is >= 95 % of
its offered-load cap has not found the path's limit -- it found ours.  It is
labelled `bound`, drawn hollow, and read as a LOWER bound.  Same for a duty
below 0.99: the engine idled between tasks, so the wall-clock rate understates
the hardware-frame one.

READ THE SHARE, NOT THE PER-OP FIGURE.  The host read kernel issues two 32 B
AVX2 loads per 64 B line.  The first misses and is classified by
MEM_LOAD_L3_HIT_RETIRED / MEM_LOAD_L3_MISS_RETIRED; the second hits L1 and is
not.  So a per-LINE event divided by lines has a ceiling near 0.81, and the
honest denominator is the loads that WERE classified.  fwd_share is that:
forwards over all identified sources.

Usage:  python3 extract_path1_data.py [RUN_DIR]
The run directory is PINNED below so provenance cannot drift as new run
directories appear; the argument exists for a re-extraction check, and it is
recorded in provenance.json when it differs from the pin.
"""

import csv
import glob
import json
import os
import statistics
import subprocess
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
REPO = os.path.abspath(os.path.join(HERE, "..", "..", "..", "..", ".."))
DATA = os.path.join(HERE, "data")

# PINNED.  Set once the campaign that owns this figure has passed check_c2c.py.
RUN = "log/path1_bw_lat/c2c_20260820_2220"
# THE DEVICE RULES COME FROM A LATER RUN (2026-09-01).  Same two device paths,
# same 16 holder cores, same M state, same nc hint -- but the holders are
# INTERLEAVED (host_dirty_shard: every 16th 1 KiB block to core i) instead of
# owning one CONTIGUOUS 1 MiB slice each.  Under contiguous slices the device's
# linear walk, with ~83 KiB in flight, snooped ONE holder core at a time, and
# the two rules (30.8 / 29.4 GB/s from RUN) were that one core's supply rate,
# not the device path's.  Interleaved, all 16 holders answer at once and the
# same stream reads at the generator's own ceiling.  Full account:
# doc/closed_issues/path1_bw_lat/c2c_bandwidth.md section 9.  The host curves
# and the controls still come from RUN; only the two device rows move.
DEV_RUN = "log/path1_bw_lat/c2c_shard_20260901_2054"
DEV_BATCH = "dev_shard"
DEV_TAG = "shard1M"    # 64 KiB per core, 8 of the L2's 16 ways per set.  shard2M
                       # (128 KiB, all 16 ways) reads 1 % higher but cannot tell
                       # an L2-resident line from one evicted to the LLC.

# THE ALLOCATING READ ROW (2026-09-06, user: "图里也要画出 rd_shared").  The
# same two device paths with the `shared` hint instead of `nc`: the device
# INSTALLS the line in its own 256 KiB host-memory cache instead of reading it
# once and dropping it.  Three things about this row are different from the
# `nc` one above and all three are recorded per row, not assumed:
#
#   * IT COMES FROM RUN, NOT FROM DEV_RUN.  The shard placement was never swept
#     with `shared`.  It does not need to be: the rate is the DCOH's own
#     install-and-replace clamp and it does not depend on where the line comes
#     from -- 127.2 / 127.3 / 127.3 Mops/s from DRAM, from a dirty host core and
#     from a clean host sharer (doc/opened_issues/rd_shared.md s4.3), and
#     127.8-128.7 across all four cells of BOTH placements
#     (c2c_bandwidth.md s7).  The contiguous-slice artefact that cost the `nc`
#     rows 40 % of their rate cannot bite here, because one holder core alone
#     supplies 482 Mops/s and this row asks for 128.
#   * IT IS A CEILING, NOT A BOUND.  128 Mops/s against a 796 Mops/s offered
#     cap is 16 %, so the generator is not the limit; both `nc` rows sit at
#     0.98 of that cap and are lower bounds.
#   * THE COLD-CAS GATE DOES NOT APPLY TO IT, and the reason is itself a
#     result.  The gate drops a rung whose iMC read count is indistinguishable
#     from its cold-DRAM twin, i.e. a rung that cannot be shown to be a cache
#     hit.  The NEAR shared cell passes it easily (cas_rd/op 0.008).  The FAR
#     one does NOT: it reads 1.00 read and 1.01 write CAS per op, because a
#     cross-socket ALLOCATING device read is served by memory, not by the far
#     holder (c2c_bandwidth.md s7, "the far socket is a different story").
#     Refusing there would delete a measured rule whose VALUE is right and
#     whose SOURCE is the finding.  So the gate is computed and recorded in the
#     `source` column instead of enforced, and the caption carries it.
DEV_SHARED_BATCH = "dev_shared"
DEV_SHARED_TAG = "shared"      # cases are P1C2C.dev_shared.<token>.shared.r<rung>

GIB_TO_GB = 1.073741824
MOPS_TO_GBS = 64.0 / 1000.0        # 64 B per op, Mops/s -> GB/s (decimal)

# One AXI request port issues at most one request per 400 MHz PLD cycle and
# measures ~398 Mops/s in practice, so this is the generator's own cap.
PORT_CAP_MOPS = 398.0
DEV_PORTS = 2
BOUND_FLOOR = 0.95   # achieved / offered-load cap >= this -> an engine BOUND
DUTY_FLOOR = 0.99    # below this the generator idled between tasks
DEV_COLD_CAS_RATIO_MAX = 0.90   # a device rung whose CAS/op is this close to
                                # its cold twin's is not distinguishable from
                                # reading memory, so it is not a cache hit

# The gates check_c2c.py enforces, restated here so the frozen CSV carries its
# own admission rule and a reader never has to go find the checker.
FWD_SHARE_MIN = 0.90
MEM_TERM_MAX = 0.05       # the per-core witness's own "this load reached
                          # memory / the L3" term, per op
SKEW_MIN = 0.80
# NOT a gate on a hot host cell.  The iMC cannot tell "the load came from DRAM"
# apart from "the home speculatively read DRAM while a cache forwarded the
# line", and on the cross-socket path the difference is enormous: measured
# 2026-08-20, rem_dram/op stays at 0.000-0.001 at every thread count while
# imc_cas_rd/op falls 0.950 -> 0.031 from 1 to 16 threads.  Those reads are
# speculation the forward beat.  Recorded per row, gated only on the device
# rows, which have no per-core witness to appeal to.
CAS_HOT_ADVISORY = 0.10

HOST_SERIES = ["IntraC", "InterC"]

# TWO VOCABULARIES, and they do not agree -- renamed 2026-08-27.
#
# The RUN's corner token is what log/ actually contains: the campaign named the
# device rows IntraD (socket-1 holder) and InterD (socket-0 holder), on the
# axis "which socket holds the line, relative to the requester".  Those strings
# are in the frozen bw.csv files and are NEVER rewritten -- rewriting them
# would break the match back to log/.
#
# The FIGURE's series name is the paper's shared four-name set, IntraC /
# InterC / InterD / InterC/D, which names a path by WHAT IT HAS TO CROSS.  A
# device request always crosses the CXL link, so the near device path is
# InterD and the far one, which crosses the socket link as well, is InterC/D.
# ../path1_latency_breakdown (panel a of this same figure) and ../ws_residency
# both already use that set.  Under the run's axis the near path came out as
# "IntraD" -- a name that exists in no other figure, and worse, it left the
# name "InterD" meaning the NEAR path in panel (a) and the FAR path here.
# That was a plain error, not a second convention.
DEV_RUN_TOKEN = ["IntraD", "InterD"]              # what log/ calls them
DEV_NAME = {"IntraD": "InterD", "InterD": "InterC/D"}   # what the paper calls them
DEV_SERIES = [DEV_NAME[t] for t in DEV_RUN_TOKEN]
HOLDER_SOCKET = {"IntraC": 1, "InterC": 0, "InterD": 1, "InterC/D": 0}
HOME_NODE = {"IntraC": 1, "InterC": 0, "InterD": 1, "InterC/D": 0}


def notes(s):
    out = {}
    for part in (s or "").split(";"):
        if "=" in part:
            k, v = part.split("=", 1)
            out[k.strip()] = v.strip()
    return out


def fnum(d, k, default=None):
    try:
        return float(d[k])
    except (KeyError, ValueError, TypeError):
        return default


def read_batch(run_dir, batch):
    """Every row of one batch, across passes, with its notes parsed."""
    rows = []
    pat = os.path.join(run_dir, batch, "p*", "bw.csv")
    for path in sorted(glob.glob(pat)):
        pas = os.path.basename(os.path.dirname(path))
        with open(path, newline="") as f:
            for r in csv.DictReader(f):
                r["_pass"] = pas
                r["_n"] = notes(r.get("notes", ""))
                rows.append(r)
    return rows


def group(rows, key):
    out = {}
    for r in rows:
        out.setdefault(key(r), []).append(r)
    return out


def fwd_share(n):
    """Of the loads whose data source WAS identified, how many came from a core.

    Two event sets, because 0xd2 counts only loads that stayed on package: an
    intra-socket forward lands in XSNP_FWD, a cross-socket one is an L3 MISS
    and lands in REMOTE_HITM / REMOTE_FWD instead.  Returns None when neither
    set ran, which the caller must treat as a missing witness, not as a zero.
    """
    if n.get("core_set") == "xsnp":
        fwd = fnum(n, "xsnp_fwd", 0.0)
        oth = (fnum(n, "xsnp_no_fwd", 0.0) + fnum(n, "xsnp_none", 0.0)
               + fnum(n, "l3_miss", 0.0))
    elif n.get("core_set") == "remote":
        fwd = fnum(n, "rem_hitm", 0.0) + fnum(n, "rem_fwd", 0.0)
        oth = max(fnum(n, "rem_dram", 0.0), fnum(n, "l3_miss", 0.0) - fwd)
    else:
        return None
    tot = fwd + oth
    return (fwd / tot) if tot > 0 else 0.0


def med(vals):
    return statistics.median(vals) if vals else 0.0


def host_curves(run_dir):
    """One row per (series, thread count): the median of the repeats, plus the
    witnesses that decide whether the row is admissible."""
    rows = read_batch(run_dir, "host")
    out = []
    for (series, threads), rs in sorted(
            group(rows, lambda r: (r["case"].split(".")[2],
                                   int(r["case"].split(".t")[1]))).items(),
            key=lambda kv: (HOST_SERIES.index(kv[0][0]) if kv[0][0] in HOST_SERIES
                            else 99, kv[0][1])):
        gbs = [fnum(r, "equiv_gibs", 0.0) * GIB_TO_GB for r in rs]
        shares = [s for s in (fwd_share(r["_n"]) for r in rs) if s is not None]
        cas = [fnum(r["_n"], "imc_cas_rd_per_op", 0.0) for r in rs]
        skew = [fnum(r["_n"], "skew", 0.0) for r in rs]
        pus = [fnum(r["_n"], "pass_us", 0.0) for r in rs]
        # The gate is the WORST repeat, not the median: one bad pass means the
        # row contains a cell that was measuring something else.
        # The per-core witness's own direct-memory term, per op: rem_dram for a
        # cross-socket row, xsnp_none (an L3 hit, i.e. NOT a core) for an
        # intra-socket one.  fwd_share is a ratio and can look healthy while a
        # real memory component hides in a large denominator, so this is gated
        # separately.
        direct = []
        for rr in rs:
            nn = rr["_n"]
            o = fnum(rr, "completed_ops", 0.0)
            if o <= 0 or nn.get("core_set") not in ("xsnp", "remote"):
                continue
            direct.append((fnum(nn, "rem_dram", 0.0)
                           if nn["core_set"] == "remote"
                           else fnum(nn, "xsnp_none", 0.0)) / o)
        gate = "PASS"
        if not shares:
            gate = "FAIL_NO_WITNESS"
        elif min(shares) < FWD_SHARE_MIN:
            gate = "FAIL_SOURCE"
        elif direct and max(direct) > MEM_TERM_MAX:
            gate = "FAIL_MEM_TERM"
        elif min(skew) < SKEW_MIN:
            gate = "FAIL_SKEW"
        out.append({
            "series": series,
            "threads": threads,
            "holder_socket": HOLDER_SOCKET[series],
            "home_node": HOME_NODE[series],
            # Bytes each HOLDER core owns.  The holder count is fixed at 16
            # (the socket's other half), so this is a constant of the design,
            # not a per-row quantity -- but it belongs beside the rate, because
            # it is what decides that the source is an L2 and not the LLC.
            "holder_stripe_bytes": int(rs[0]["working_set_bytes"]) // 16,
            "window_bytes": int(rs[0]["working_set_bytes"]),
            "gbs_median": round(med(gbs), 3),
            "gbs_min": round(min(gbs), 3),
            "gbs_max": round(max(gbs), 3),
            "reps": len(rs),
            "pass_us": round(med(pus), 1),
            "skew": round(min(skew), 4),
            "fwd_share": round(min(shares), 4) if shares else "",
            "mem_term_per_op": round(max(direct), 5) if direct else "",
            # Recorded, not gated -- see CAS_HOT_ADVISORY.  On the cross-socket
            # rows this is the home's speculative read, and it is a RESULT: it
            # falls away as the thread count rises.
            "cas_rd_per_op": round(max(cas), 5),
            "cas_wr_per_op": round(max(
                (fnum(rr["_n"], "imc_cas_wr", 0.0)
                 / max(fnum(rr, "completed_ops", 1.0), 1.0)) for rr in rs), 5),
            "gate": gate,
        })
    return out


def device_marks(run_dir, dev_run_dir=None, batch="dev", tag=None,
                 cold_gate=True):
    """One row per device series: the fastest ADMISSIBLE rung of its
    offered-load ladder, plus what the rest of the ladder says about whether
    that rate is the path's limit or ours.

    WHICH RUNGS ARE ADMISSIBLE, and why this is not bookkeeping.  A device
    requester has no per-core witness -- the core counters are per-cpu and the
    device is not a cpu -- and the CHA groups that could answer are refused
    under --repeat-with-setup, so the iMC is the only witness there is.  But
    the iMC cannot tell a load served by memory from the home's SPECULATIVE
    read alongside a snoop, and the speculation is strongest at LOW offered
    load.  Measured on InterC/D: imc_cas_rd/op reads 1.012 at 100 Mops/s,
    0.980 at 200, 0.708 at 400 and ~0.53 from 600 up, against a cold-DRAM
    control that reads ~1.02 at every rung.  The two lowest rungs are
    therefore INDISTINGUISHABLE from reading memory, and a rung that cannot be
    shown to be a cache hit does not get to be one.  They are dropped by name,
    not silently.
    """
    # The device rows may come from a different run than the host curves
    # (DEV_RUN); the cold twins that admit a rung always come from RUN's
    # dev_cold batch, which holds every rung the ladder uses.
    rows = read_batch(dev_run_dir or run_dir, batch)
    if tag is not None:
        # dev_shard cases are P1C2C.dev_shard.<token>.<tag>.r<rung>
        rows = [r for r in rows if r["case"].split(".")[3] == tag]
    cold = read_batch(run_dir, "dev_cold")
    cold_cas = {}
    for r in cold:
        k = (r["case"].split(".")[2], float(r["_n"].get("rate_cap_mops", 0.0)))
        cold_cas.setdefault(k, []).append(
            fnum(r["_n"], "imc_cas_rd_per_op", 1.0))

    out = []
    for token in DEV_RUN_TOKEN:
        # `token` matches log/, `series` is what the figure prints.  See the
        # DEV_NAME block above for why the two differ.
        series = DEV_NAME[token]
        rs = [r for r in rows if r["case"].split(".")[2] == token]
        if not rs:
            continue
        by_rung = group(rs, lambda r: float(r["_n"].get("rate_cap_mops", 0.0)))
        rungs = sorted(by_rung)

        ok_rungs, dropped, ratios = [], [], {}
        for k in rungs:
            hot = med([fnum(r["_n"], "imc_cas_rd_per_op", 1.0)
                       for r in by_rung[k]])
            twin = med(cold_cas.get((token, k), []))
            ratio = (hot / twin) if twin > 0 else 1.0
            ratios[k] = ratio
            if ratio >= DEV_COLD_CAS_RATIO_MAX:
                dropped.append("%g(%.2fx cold)" % (k, ratio))
            else:
                ok_rungs.append(k)
        if cold_gate:
            if not ok_rungs:
                raise SystemExit(
                    "REFUSED: every rung of %s is indistinguishable from its "
                    "cold-DRAM control (%s).  There is no cache-hit point to "
                    "draw." % (series, ", ".join(dropped)))
        else:
            # NOT a relaxation of the gate -- a different question.  This row's
            # value is a DEVICE rate (the DCOH allocation clamp), so a rung
            # served by memory still measures it; what the gate answers here is
            # WHERE the data came from, and that answer goes in `source`.
            ok_rungs, dropped = rungs, []

        # The FASTEST admissible rung, not simply the last one: the ladder is
        # an offered-load axis and the achieved rate can fall past the knee.
        best_rung = max(ok_rungs,
                        key=lambda k: med([fnum(r, "complete_mops", 0.0)
                                           for r in by_rung[k]]))
        top = by_rung[best_rung]
        duty = [fnum(r["_n"], "duty", 1.0) for r in top]
        cas = [fnum(r["_n"], "imc_cas_rd_per_op", 0.0) for r in top]
        wr = [fnum(r["_n"], "imc_cas_wr", 0.0)
              / max(fnum(r, "completed_ops", 1.0), 1.0) for r in top]
        m = med([fnum(r, "complete_mops", 0.0) for r in top])

        # ach_cap over the ADMISSIBLE ladder: the minimum decides.  A point
        # that tracks its offered-load cap at every rung never found the
        # path's limit -- it found ours.
        ach_cap = [med([fnum(r, "complete_mops", 0.0) for r in by_rung[k]]) / k
                   for k in ok_rungs if k > 0]
        ach_cap_min = min(ach_cap) if ach_cap else 0.0
        kind = "bound" if ach_cap_min >= BOUND_FLOOR else "ceiling"
        out.append({
            "series": series,
            "run_token": token,
            "holder_socket": HOLDER_SOCKET[series],
            "home_node": HOME_NODE[series],
            "hint": top[0]["hint"],
            "ports": DEV_PORTS,
            "rungs_mops": "+".join("%g" % k for k in ok_rungs),
            "rungs_dropped": "+".join(dropped) if dropped else "",
            "best_rung_mops": best_rung,
            "mops_best": round(m, 3),
            "gbs_best": round(m * MOPS_TO_GBS, 3),
            "cap_frac": round(m / (DEV_PORTS * PORT_CAP_MOPS), 4),
            "ach_cap_min": round(ach_cap_min, 4),
            "kind": kind,
            "duty_min": round(min(duty), 4),
            # Hollow when the plotted number understates the path, for EITHER
            # reason: the engine was the limit (kind == bound), or the
            # generator idled inside the pass (duty).  This figure set's rule,
            # kept even though duty here is 0.95 rather than the 0.19 that
            # motivated it -- the caption carries the actual duty so a reader
            # knows how much of a lower bound it is.
            "hollow": 1 if (kind == "bound" or min(duty) < DUTY_FLOOR) else 0,
            "placement": ("%s:%s" % (batch, tag)) if tag else batch,
            "run_dir": os.path.relpath(dev_run_dir or run_dir, REPO),
            "cas_rd_per_op_best": round(max(cas), 5),
            "cas_wr_per_op_best": round(max(wr), 5),
            # WHERE THE DATA CAME FROM, at the drawn rung, by the same
            # cold-DRAM comparison the gate uses: below the ratio the holder's
            # cache served it, at or above it memory did.  Enforced on the
            # non-allocating rows, recorded on the allocating one.
            "source": ("holder-cache"
                       if ratios.get(best_rung, 1.0) < DEV_COLD_CAS_RATIO_MAX
                       else "memory"),
            "cold_cas_ratio_best": round(ratios.get(best_rung, 1.0), 4),
            "reps": len(top),
        })
    return out


def controls(run_dir):
    """The rows that are never drawn: the cold negative controls and the
    prefetch-ON arm.  They belong in data/ because caption.md and writing.tex
    cite them, and a cited number that lives only in a log is a number nobody
    can check."""
    out = []
    for batch in ("host_cold", "dev_cold", "host_pf_on"):
        for r in read_batch(run_dir, batch):
            n = r["_n"]
            out.append({
                "batch": batch,
                "case": r["case"],
                "pass": r["_pass"],
                "gbs": round(fnum(r, "equiv_gibs", 0.0) * GIB_TO_GB, 3),
                "mops": round(fnum(r, "complete_mops", 0.0), 3),
                "cas_rd_per_op": n.get("imc_cas_rd_per_op", ""),
                "fwd_share": (round(fwd_share(n), 4)
                              if fwd_share(n) is not None else ""),
                "skew": n.get("skew", n.get("cold_skew", "")),
                "duty": n.get("duty", ""),
                "rate_cap_mops": n.get("rate_cap_mops", ""),
            })
    return out


def write_csv(path, rows, fields):
    with open(path, "w", newline="") as f:
        w = csv.DictWriter(f, fieldnames=fields)
        w.writeheader()
        for r in rows:
            w.writerow(r)
    print("wrote %s (%d rows)" % (os.path.relpath(path, HERE), len(rows)))


def main():
    run = sys.argv[1] if len(sys.argv) > 1 else RUN
    run_dir = run if os.path.isabs(run) else os.path.join(REPO, run)
    if not os.path.isdir(run_dir):
        raise SystemExit("no such run directory: %s\n"
                         "  Pin one in RUN, or pass it as an argument." % run_dir)
    os.makedirs(DATA, exist_ok=True)

    dev_run_dir = os.path.join(REPO, DEV_RUN)
    if not os.path.isdir(dev_run_dir):
        raise SystemExit("no such device run directory: %s (DEV_RUN)" % dev_run_dir)
    host = host_curves(run_dir)
    dev = device_marks(run_dir, dev_run_dir, DEV_BATCH, DEV_TAG)
    # The allocating twin, from RUN's own dev_shared batch.  See DEV_SHARED_*.
    dev += device_marks(run_dir, run_dir, DEV_SHARED_BATCH, DEV_SHARED_TAG,
                        cold_gate=False)
    ctl = controls(run_dir)

    if not host:
        raise SystemExit("REFUSED: no host rows under %s/host" % run_dir)
    for series in HOST_SERIES:
        got = [r for r in host if r["series"] == series]
        if not got:
            raise SystemExit("REFUSED: host curve %s is missing" % series)
    bad = [r for r in host if r["gate"] != "PASS"]
    if bad:
        raise SystemExit(
            "REFUSED: %d host row(s) did not pass their own gate:\n  %s\n"
            "  A failed gate means the row measured something other than what "
            "its name says; run check_c2c.py for the detail."
            % (len(bad), "\n  ".join("%s t%d %s" % (r["series"], r["threads"],
                                                    r["gate"]) for r in bad)))

    write_csv(os.path.join(DATA, "host_curves.csv"), host,
              ["series", "threads", "holder_socket", "home_node",
               "holder_stripe_bytes", "window_bytes",
               "gbs_median", "gbs_min", "gbs_max", "reps",
               "pass_us", "skew", "fwd_share", "mem_term_per_op",
               "cas_rd_per_op", "cas_wr_per_op", "gate"])
    write_csv(os.path.join(DATA, "device_marks.csv"), dev,
              ["series", "run_token", "holder_socket", "home_node", "hint",
               "ports", "rungs_mops", "rungs_dropped", "best_rung_mops", "mops_best",
               "gbs_best", "cap_frac", "ach_cap_min", "kind", "duty_min",
               "hollow", "cas_rd_per_op_best", "cas_wr_per_op_best", "source",
               "cold_cas_ratio_best", "reps", "placement", "run_dir"])
    write_csv(os.path.join(DATA, "controls.csv"), ctl,
              ["batch", "case", "pass", "gbs", "mops", "cas_rd_per_op",
               "fwd_share", "skew", "duty", "rate_cap_mops"])

    sha = subprocess.run(["git", "-C", REPO, "rev-parse", "HEAD"],
                         capture_output=True, text=True).stdout.strip()
    prov = {
        "generated_by": "doc/writing/plots/path1/saturation/"
                        "extract_path1_data.py",
        "git_sha": sha,
        "run_dir": os.path.relpath(run_dir, REPO),
        "run_pinned": RUN,
        "device_run_dir": os.path.relpath(dev_run_dir, REPO),
        "device_run_pinned": DEV_RUN,
        "device_batch": DEV_BATCH,
        "device_placement": DEV_TAG,
        "device_shared_batch": DEV_SHARED_BATCH,
        "device_shared_run": os.path.relpath(run_dir, REPO),
        "device_shared_note": "the `shared` (allocating) read rule, drawn "
            "since 2026-09-06.  It comes from RUN's dev_shared batch "
            "(host_dirty_split, contiguous 1 MiB per holder) because the shard "
            "placement was never swept with this hint, and it does not need to "
            "be: 127.8-128.7 Mops/s across all four cells of BOTH placements "
            "(c2c_bandwidth.md s7) and 127.2-127.3 from DRAM, a dirty core and "
            "a clean sharer alike (rd_shared.md s4.3).  The cold-CAS gate is "
            "RECORDED, not enforced, on these two rows: the near cell is a "
            "holder-cache hit (cas_rd/op 0.008) and the far one is served by "
            "memory (1.00 read + 1.01 write CAS per op), which is the finding "
            "of c2c_bandwidth.md s7 and not a bad cell.  See the `source` "
            "column.",
        "device_placement_note": "host_dirty_shard:16 -- the 16 holders own "
            "INTERLEAVED 1 KiB blocks, so the device's linear walk snoops all "
            "16 at once.  RUN's own device rows (host_dirty_split, contiguous "
            "1 MiB per core) read 30.8 / 29.4 GB/s = ONE holder core's supply "
            "rate; c2c_bandwidth.md section 9.",
        "design_doc": "doc/specs/done/2026-08-20-path1-c2c-l2-bandwidth-plan.zh.md",
        "question": "How fast can an agent read a cache line that lives in "
                    "ANOTHER core's L2, and does it matter which socket that "
                    "core is on?",
        "series": {
            s: {"requester": "16 socket-1 host cores" if s.endswith("C")
                             else "the CXL device (one link, socket 1)",
                "holder_socket": HOLDER_SOCKET[s],
                "home_node": HOME_NODE[s]}
            for s in HOST_SERIES + DEV_SERIES},
        "method": {
            "rounds": "R x (re-establish the holder state, read it EXACTLY "
                      "once).  One pass, because a cross-core read leaves an "
                      "M line in S and the next pass would measure that "
                      "instead.",
            "holder_state": "M (host_dirty_split): the only state that "
                            "guarantees a core-to-core forward.  A clean line "
                            "may be served by the LLC or the home.",
            "conductor_cpu": 31,
            "conductor_note": "off-package on purpose: 16 issuers plus 16 "
                              "holders fill socket 1, so the automatic pick "
                              "would put the hot polling loop on a holder.  "
                              "Costs one interconnect crossing per pass "
                              "boundary, ~0.1 % of a pass.",
            "prefetch": "MSR 0x1a4 = 0x2f (four classic + AMP) for every drawn "
                        "cell; restored to the as-found 0x20.  The witnesses "
                        "REQUIRE it: a prefetched line retires as an L1 hit "
                        "and is invisible to the data-source counters.",
            "units": "host GiB/s x %.9f -> decimal GB/s; device Mops/s x "
                     "%.3f -> decimal GB/s" % (GIB_TO_GB, MOPS_TO_GBS),
        },
        "witnesses": {
            "imc_cas_rd_per_op": "socket-wide DRAM reads per operation.  ON A "
                                 "HOT HOST ROW THIS IS NOT A GATE: it cannot "
                                 "tell a load served by memory from the home's "
                                 "SPECULATIVE read alongside a cache forward.  "
                                 "Measured on InterC, the same rows read "
                                 "rem_dram/op 0.000-0.001 at every thread count "
                                 "while imc_cas_rd/op fell 0.950 -> 0.031 from "
                                 "1 to 16 threads.  Gated only where there is "
                                 "no per-core witness.",
            "mem_term_per_op": "the per-core witness's OWN direct-memory term "
                               "per op -- rem_dram (cross-socket) or xsnp_none "
                               "(an L3 hit, i.e. not a core).  Gate <= %.2f.  "
                               "This is what fwd_share cannot say on its own."
                               % MEM_TERM_MAX,
            "imc_cas_wr_per_op": "DRAM writes per operation.  ~1.0 on the "
                                 "cross-socket rows and ~0.005 on the "
                                 "intra-socket ones: a far forward writes the "
                                 "dirty line back to its home as part of "
                                 "serving it, and a near one does not.",
            "fwd_share": "forwards / all IDENTIFIED sources, per cell.  NOT "
                         "per op: the kernel issues two 32 B loads per 64 B "
                         "line and only the first is classified, so the "
                         "per-op ceiling is ~0.81.  Gate >= %.2f."
                         % FWD_SHARE_MIN,
            "xsnp": "IntraC.  MEM_LOAD_L3_HIT_RETIRED XSNP_FWD/NO_FWD/NONE -- "
                    "another core forwarded it, or the L3 had it.",
            "remote": "InterC.  MEM_LOAD_L3_MISS_RETIRED "
                      "REMOTE_HITM/FWD/DRAM -- 0xd2 counts only on-package "
                      "loads, so a far-socket forward lands here instead.",
            "skew": "worker busy time / barrier-to-barrier span.  Below %.2f "
                    "the thread count, not the memory path, set the rate."
                    % SKEW_MIN,
        },
        "bound_vs_ceiling": {
            "port_cap_mops": PORT_CAP_MOPS,
            "ports": DEV_PORTS,
            "engine_cap_mops": PORT_CAP_MOPS * DEV_PORTS,
            "rule": "ach_cap_min = min over the offered-load ladder of "
                    "achieved / cap.  >= %.2f -> `bound`: the point sits on "
                    "OUR issue engine, so it is a LOWER bound on the path.  "
                    "Below -> `ceiling`: the path saturated." % BOUND_FLOOR,
            "duty_floor": DUTY_FLOOR,
            "hollow": "drawn hollow when kind == bound OR duty < %.2f -- "
                      "either way the number understates the path."
                      % DUTY_FLOOR,
        },
        "cannot_say": [
            "Nothing about which of home distance and snoop distance produces "
            "the IntraC -> InterC gap: the home follows the holder, so both "
            "change at once (plan D6).",
            "Nothing about the device's near/far difference from bandwidth "
            "alone if both points come back `bound` -- the engine cap hides "
            "it.  Latency is the axis that separates them, and that is "
            "path1_latency_breakdown's question.",
            "Nothing past 16 issuer threads: the other 16 cores of the socket "
            "are the holders.",
        ],
        "rows": {"host_curves": len(host), "device_marks": len(dev),
                 "controls": len(ctl)},
    }
    with open(os.path.join(DATA, "provenance.json"), "w") as f:
        json.dump(prov, f, indent=2)
    print("wrote data/provenance.json")

    for r in host:
        print("  %-7s t%-3d %9.2f GB/s  [%.2f, %.2f]  fwd_share %s  "
              "cas/op %.4f  skew %.3f  pass %.0f us  %s"
              % (r["series"], r["threads"], r["gbs_median"], r["gbs_min"],
                 r["gbs_max"], r["fwd_share"], r["cas_rd_per_op"], r["skew"],
                 r["pass_us"], r["gate"]))
    for r in dev:
        print("  %-7s %9.2f GB/s = %.1f Mops  %-8s ach/cap %.3f  duty %.3f%s"
              % (r["series"], r["gbs_best"], r["mops_best"], r["kind"],
                 r["ach_cap_min"], r["duty_min"],
                 "  (hollow)" if r["hollow"] else ""))
    return 0


if __name__ == "__main__":
    sys.exit(main())
