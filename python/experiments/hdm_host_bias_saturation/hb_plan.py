#!/usr/bin/env python3
"""hb_plan.py — the HDM host-bias saturation matrix, as PURE data and arithmetic.

Design spec: doc/specs/2026-09-08-hdm-host-bias-saturation-ds.zh.md (the
authority; when this file and the spec disagree, the spec wins).
Results owner: doc/opened_issues/hdm_host_bias_saturation/.

Split out from the runner so the matrix, the command lines and the gate
arithmetic are testable with no root, no FPGA and no rig: `make check` runs
tests/unit/test_hb_saturation.py against exactly the functions the campaign
calls.

THE QUESTION (ds §1). One host core set holds HDM lines dirty. How much
throughput does a host reader get out of them, and how much does the CXL
device get out of the SAME lines through the host-bias path? The device's
dirty read is known to put a media WRITE in front of its media READ; what is
not known is whether that dependency limits THROUGHPUT once many lines are in
flight, or whether it is only a per-line latency cost that pipelining hides.

WHAT A CELL IS. One `bin/bw_run --repeat-with-setup R` invocation:
R x (rebuild the holder state, consume it EXACTLY once). One pass per round is
the whole point -- a cross-agent read of an M line leaves it S or I, so a
second pass would measure an ordinary shared read under the M corner's name.

THE THREE FRAMES a row carries, none of which may be confused with another:
  active   the actor's own busy time. Device: the FPGA's 400 MHz cycle
           counter. Host: the timed passes, barrier to barrier.
  wall     the measured rounds END TO END, holder rebuild included, discard
           warm-up excluded. This is what `bw_run` gained on 2026-09-08 --
           before that the device's wall was the SUM of the per-pass stream
           walls and excluded every rebuild.
  duty     active / wall. A corner whose holder costs more to rebuild than the
           reader costs to read has a low duty, and its plateau is a service
           rate rather than a delivered one.
"""

# ---- the frozen construction (ds §3) --------------------------------------
WINDOW_BYTES = 8 << 20      # 8 MiB: 8 holders x 1 MiB, each under the 2 MiB L2
WS_BYTES = "8M"
HP = "2M"
ROUNDS = 50                 # measured (rebuild, one pass) rounds per cell
WARMUP_MS = 3000            # discarded rounds, so the package is at its
                            # converged core/uncore clocks before round 0
REPS = 3                    # ds G_REPEAT: >= 3 valid reps, report median + range
COLD_MS = 800               # the cold-pass control's wall budget. Paced by a
                            # duration and not by rounds, because nothing here
                            # is consumed: a flushed line is flushed again.

# The core map, recorded here because the campaign and its checks must not
# drift. This box: socket 0 = RS = cpus 0-31, socket 1 = LS = cpus 32-63,
# SMT siblings 64-95 / 96-127, HDM on NUMA node 2 behind the socket-1 CXL link.
HOLDERS = {
    "RS": [0, 1, 2, 3, 4, 5, 6, 7],        # ds §3 main comparison
    "LS": [32, 33, 34, 35, 36, 37, 38, 39],  # ds §3 holder-socket control
}
READERS = list(range(48, 64))              # LS host readers, 16 physical cores
CONDUCTOR = 31                             # off both sets: not a holder, not a
                                           # reader, and not an SMT sibling of
                                           # either (31's sibling is 95)
# EVERY reader count from 1 to 16, not the six-point 1/2/4/8/12/16 the ds
# opened with. Measured 2026-09-08 and now ds rev 2's own rule: on an HDM home
# the rate COLLAPSES to about half at 4, 8 and 16 readers and sits on a smooth
# envelope everywhere else (9.9 / 8.7 / 7.9 GB/s against 15.6-17.8 at 3, 5, 6,
# 7, 10, 12, 14), reproducibly -- three reps spread 0.2-0.5 %. The LS DRAM twin
# has no such shape at those counts, and the notch SURVIVES removing the holder
# entirely (a cold-pass read reads 14.4 / 13.2 / 11.2 against 17.3-17.7), so it
# is the host->HDM address mapping and not the coherence handoff.
#
# bw_run's host workers split the window into equal contiguous slices and march
# from one barrier, so the address distance between readers is
# window / threads -- a power of two exactly when the reader count is. A ladder
# of powers of two would therefore have sampled the pathological alignment at
# every point above 2 and reported it as the curve.
THREAD_LADDER = tuple(range(1, 17))

# Holder state -> the bw_run setup that establishes it.
#   M  host_dirty_split   k cores, contiguous slices, each dirty in its own L2
#   E  host_clean_split   the same split held CLEAN and SOLE
#   I  cold / cold_hdm    no host holder at all
SETUP_OF = {"M": "host_dirty_split", "E": "host_clean_split"}
# The SHARD placement of the same Modified state: k cores own DISJOINT 1 KiB
# blocks round robin instead of one contiguous slice each. Same window, same
# state, same holders -- only which core answers each snoop changes.
#
# It exists as a control for ONE trap, established in path1's c2c work: under a
# contiguous split the device's linear walk keeps ~83 KiB in flight, so at any
# instant ONE holder core answers every snoop and the device rate is that one
# core's supply rate, not the path's. Under the shard the same walk hits all k
# holders at once. A device rule measured on the split alone therefore cannot
# tell "the path is slow" from "one core is slow".
SHARD_SETUP = "host_dirty_shard"

# home -> (bw_run --target, the extra flags a device actor needs)
HOMES = {
    "HDM":  ("hdm",    ["--allow-device-hdm"]),
    "DRAM": ("dram:1", []),                 # the LS DRAM twin of the same line
}
# @extra is the DEVICE-side gate only: --allow-device-hdm enables the PA proof
# that derives target_hdm. It never supplies the bit, and a host actor reaching
# the same lines does not go near it.

HINTS = {"nc": "RdCurr", "shared": "RdShared", "owned": "RdOwn"}

# ds §4 step 4. Aggregate offered load across BOTH ports, in Mops/s.
# 0 is UNPACED, not a zero-rate rung: it must never be plotted as an x = 0
# point on a ladder.
RATE_LADDER = (10, 25, 50, 100, 150, 200, 250, 300, 400, 600, 796, 0)

SCHEMA_VERSION = 1

# The frozen summary schema (ds §7). Order is part of the contract.
SUMMARY_COLUMNS = (
    "schema_version,case_id,rep,actor,home,bias,holder_socket,holder_state,"
    "hint,reader_cpus,holder_cpus,threads,ports,window_bytes,stripe_bytes,"
    "rounds,offered_mops,unpaced,issued_ops,completed_ops,active_seconds,"
    "wall_seconds,active_bw_gb_s,wall_bw_gb_s,duty,placed_bytes,"
    "port0_ar_stall,port1_ar_stall,rc,mismatches,gate_mask,valid,"
    "source_csv,source_log"
).split(",")


def case_id(cell):
    """The cell's name, and also its raw-log basename. One vocabulary for the
    CSV, the log file and the figure, so a number can always be traced back."""
    home, state = cell["home"], cell["holder_state"]
    src = f"{cell['holder_socket']}_{state}" if state != "I" else "I"
    if cell["actor"] == "host":
        kind = "COLD" if cell.get("cold") else "HOST"
        return f"HB.{home}.{src}.{kind}.t{cell['threads']}{_var_tag(cell)}"
    tail = f"p{cell['ports']}"
    if cell["offered_mops"]:
        tail += f".r{cell['offered_mops']}"
    return f"HB.{home}.{src}.DEV.{HINTS[cell['hint']]}.{tail}{_var_tag(cell)}"


def _var_tag(cell):
    """The robustness suffix. Empty for every headline cell, so those names are
    unchanged and a CSV holding both kinds sorts them apart by name alone."""
    bits = []
    if cell.get("shard"):
        bits.append("shard")
    if cell.get("nholders"):
        bits.append("h%d" % cell["nholders"])
    if cell.get("window"):
        bits.append("w%dK" % (cell["window"] >> 10))
    if cell.get("rounds"):
        bits.append("R%d" % cell["rounds"])
    return ("." + "-".join(bits)) if bits else ""


def stripe_bytes(cell, window=None):
    """Bytes of the window one holder core owns. 0 with no holder.

    Contiguous slices, so this is also the per-core L2 footprint the corner
    claims -- 1 MiB at the frozen 8 MiB / 8 cores, half of one 2 MiB L2."""
    if cell["holder_state"] == "I":
        return 0
    return (window or window_of(cell)) // len(holders_of(cell))


def setup_string(cell):
    """The --setup argument that establishes this cell's start state."""
    if cell["holder_state"] == "I":
        # cold_hdm also purges the DEVICE's HDM cache, which cold does not.
        # Without it an allocating hint would be served from the previous
        # round's device copy and the I corner would silently be a DCOH-hit
        # corner instead.
        return "cold_hdm" if cell["home"] == "HDM" else "cold"
    cpus = holders_of(cell)
    base = SHARD_SETUP if cell.get("shard") else SETUP_OF[cell["holder_state"]]
    return "%s:%d:%s" % (base, len(cpus), ",".join(str(c) for c in cpus))


def build_cmd(cell, csv_path, bdf, binary="bin/bw_run", rounds=ROUNDS,
              warmup_ms=WARMUP_MS, ws=None, window=None):
    """The exact bw_run command line for one cell.

    --imc rides along on every cell: it is the only witness this campaign can
    read that says whether the traffic reached the socket's DRAM. On a DRAM
    home ~1.0 CAS per op means the holder did not hold and the row is not the
    corner it claims. On an HDM home it must read ~0 -- HDM traffic leaves over
    CXL.mem and never touches these controllers -- so a nonzero reading there
    is a bug in the placement, not a measurement of the media. The HDM media's
    own AR/AW counters are NOT reachable from this binary; the ds says to write
    those columns NA rather than to infer them, and the reducer does.
    """
    window = window or window_of(cell)
    rounds = rounds_of(cell, rounds)
    # The ALLOCATION is always 8 MiB even when the walked window is smaller: a
    # sub-MiB hugetlb request falls back to 4 KiB pages and the PA scatters,
    # which the device's linear walk cannot use. --window-bytes is what shrinks.
    ws = ws or ("%dM" % max(window >> 20, 8))
    target, extra = HOMES[cell["home"]]
    cmd = [binary, "--actor", cell["actor"], "--dir", "rd",
           "--target", target, "--bdf", bdf]
    if cell["actor"] == "device":
        # The HDM gate is a DEVICE gate. A host actor reaching HDM does so with
        # ordinary loads and needs no flag; passing it there would only teach
        # the next reader that the two paths share a safety property.
        cmd += extra
        cmd += ["--hint", cell["hint"], "--ports", str(cell["ports"])]
        if cell["offered_mops"]:
            cmd += ["--rate-mops", str(cell["offered_mops"])]
    else:
        cpus = READERS[:cell["threads"]]
        cmd += ["--op-socket", "1",
                "--cpus", ",".join(str(c) for c in cpus),
                "--threads", str(cell["threads"]),
                "--conductor-cpu", str(CONDUCTOR)]
    cmd += ["--hp", HP, "--ws-bytes", ws, "--window-bytes", str(window)]
    if cell.get("cold"):
        # The memory baseline, and the alignment notch's discriminator. Rounds
        # of (flush the slice, barrier, walk it once), timing only the walk --
        # so there is no holder and no coherence handoff, and a notch that
        # survives here cannot be about forwarding. --cold-pass and
        # --repeat-with-setup are the two halves of the same idea from opposite
        # sides and bw_run refuses them together, so these are their own cells
        # with their own gates.
        cmd += ["--setup", "cold", "--cold-pass",
                "--duration-ms", str(COLD_MS), "--imc"]
    else:
        cmd += ["--setup", setup_string(cell),
                "--repeat-with-setup", str(rounds),
                "--repeat-warmup-ms", str(warmup_ms), "--imc"]
    cmd += ["--case", case_id(cell), "--csv", csv_path]
    return cmd


def cell(actor, home, holder_socket, holder_state, hint="nc", threads=0,
         ports=2, offered_mops=0, nholders=0, window=0, rounds=0, cold=0,
         shard=0):
    """One matrix cell. Every field the case name and the command need.

    @nholders / @window / @rounds are 0 = "the frozen construction", and are
    non-zero ONLY in the robustness phase. They are part of the case name when
    set, so a robustness row can never be mistaken for a headline row in a CSV
    that holds both -- which is the mistake the ds forbids when it says the
    headline configuration must not be picked as the best of these.
    """
    return {"actor": actor, "home": home, "holder_socket": holder_socket,
            "holder_state": holder_state, "hint": hint, "threads": threads,
            "ports": ports, "offered_mops": offered_mops,
            "nholders": nholders, "window": window, "rounds": rounds,
            "cold": cold, "shard": shard}


def holders_of(c):
    """The holder cpu list this cell uses -- the first @nholders of the set."""
    cpus = HOLDERS[c["holder_socket"]]
    n = c.get("nholders") or len(cpus)
    return cpus[:n]


def window_of(c):
    return c.get("window") or WINDOW_BYTES


def rounds_of(c, default=ROUNDS):
    return c.get("rounds") or default


# ------------------------------------------------------------------ #
# the phases (ds §4 run order)                                        #
# ------------------------------------------------------------------ #

def phase_smoke():
    """ds §4.1. The three shapes, cheapest first, so a wedge happens at three
    rounds rather than at fifty: device with no holder, device against a dirty
    holder, host against the same holder."""
    return [
        cell("device", "HDM", "RS", "I"),
        cell("device", "HDM", "RS", "M"),
        cell("host",   "HDM", "RS", "M", threads=8),
    ]


def phase_main():
    """ds §4.3, the NC main matrix -- everything the headline figure draws.

    HOST: two homes x six reader-core counts. The curve.
    DEVICE: the three horizontal rules, each at both port counts. Two ports
    because one saturates a 1-request-per-PLD-cycle AXI interface at
    ~398 Mops/s and would publish the GENERATOR's ceiling; one port because
    the 1-vs-2 ratio is the only thing that says whether the ports were the
    limit at all.
    """
    out = []
    for home in ("HDM", "DRAM"):
        for t in THREAD_LADDER:
            out.append(cell("host", home, "RS", "M", threads=t))
    for home in ("HDM", "DRAM"):
        for ports in (2, 1):
            out.append(cell("device", home, "RS", "M", ports=ports))
    for ports in (2, 1):
        out.append(cell("device", "HDM", "RS", "I", ports=ports))
        out.append(cell("device", "DRAM", "RS", "I", ports=ports))
    return out


def phase_holder_socket():
    """ds §3 / §4.3, the LS-holder control: same readers, same window, only the
    socket the dirty copy lives on changes."""
    out = []
    for home in ("HDM", "DRAM"):
        for t in THREAD_LADDER:
            out.append(cell("host", home, "LS", "M", threads=t))
        out.append(cell("device", home, "LS", "M", ports=2))
    return out


def phase_ladder():
    """ds §4.4. The offered-load ladder on the device cells the figure's
    horizontal rules come from. A rule may only be called a CEILING if two
    high rungs agree to within 5 %; otherwise it is an achieved maximum and
    the reducer says so."""
    out = []
    for home in ("HDM", "DRAM"):
        for r in RATE_LADDER:
            out.append(cell("device", home, "RS", "M", ports=2, offered_mops=r))
    for r in RATE_LADDER:
        out.append(cell("device", "HDM", "RS", "I", ports=2, offered_mops=r))
    return out


def phase_hints():
    """ds §4.5. CS/CO against the same three sources. An allocating hint puts
    a copy in the DCOH, so the difference from NC is a device-cache question,
    not a media one -- and the host-memory HMC's capacity and fill constants
    may NOT be carried over to the HDM side (ds §10)."""
    out = []
    for hint in ("shared", "owned"):
        for state, sock in (("I", "RS"), ("M", "LS"), ("M", "RS")):
            for ports in (2, 1):
                out.append(cell("device", "HDM", sock, state,
                                hint=hint, ports=ports))
    return out


def phase_etwin():
    """ds §4.6. The E twins, which exist only now that host_clean_split does:
    a multi-holder CLEAN-and-SOLE split. host_llc_split (shared L3, no core
    copy) and host_shared_multi (k sharers per line) are different states and
    are not substitutes for it."""
    out = []
    for home in ("HDM", "DRAM"):
        for sock in ("RS", "LS"):
            out.append(cell("device", home, sock, "E", ports=2))
            for t in (1, 8, 16):
                out.append(cell("host", home, sock, "E", threads=t))
    return out


def phase_robust():
    """ds §4.7. Does the headline number move when the construction moves?

    Three knobs, one at a time off the frozen point (8 holders x 1 MiB, 50
    rounds): half the per-holder bytes, half the holders, twice the rounds.
    The rule the ds states and this phase exists to serve: the headline
    configuration is FIXED IN ADVANCE and is not chosen as the best of these.
    A number that moves with rounds is a start-up or drain artefact; a number
    that moves with the window is a residency one; either has to be understood
    before the plateau means anything.

    The larger-window device control is here too (ds §3): a 32 MiB streaming
    window with no holder, which is four times the frozen pass and says how
    much of the short pass's rate is its own start-up and drain.
    """
    out = []
    for home in ("HDM", "DRAM"):
        out.append(cell("device", home, "RS", "M", ports=2, window=4 << 20))
        out.append(cell("device", home, "RS", "M", ports=2, nholders=4,
                        window=4 << 20))
        out.append(cell("device", home, "RS", "M", ports=2, rounds=100))
        out.append(cell("host", home, "RS", "M", threads=8, window=4 << 20))
        out.append(cell("host", home, "RS", "M", threads=8, rounds=100))
    # The long streaming pass, no holder. ws must grow with the window.
    out.append(cell("device", "HDM", "RS", "I", ports=2, window=32 << 20))
    out.append(cell("device", "DRAM", "RS", "I", ports=2, window=32 << 20))
    return out


def phase_shard():
    """The SHARD placement control (ds rev 3). Same Modified state, same eight
    RS holders, same window -- the lines are INTERLEAVED over the holders in
    1 KiB blocks instead of one contiguous 1 MiB slice each.

    It answers the one question a device rule taken on the split alone cannot:
    is the rate the PATH's, or is it one holder core's snoop-supply rate? Under
    the split the device's linear walk keeps ~83 KiB in flight, so one core
    answers every snoop; under the shard all eight do. The DRAM twin is the
    calibration -- path1's c2c work measured exactly this gap on host DRAM --
    and the HDM row is what the figure needs, because a slow HDM rule means
    nothing until the holder is ruled out.
    """
    out = []
    for home in ("HDM", "DRAM"):
        for ports in (2, 1):
            # BOTH at a 2 MiB window, and that is not a detail. Round-robin
            # sharding buys ZERO aggregate residency -- core i touches only
            # 2048/k of the L2's sets -- so its capacity cap is ONE L2, 2 MiB,
            # whatever k is. At the headline 8 MiB window the shard cell would
            # place a quarter of it and CLFLUSH the rest, and the comparison
            # would be "8 holders on 2 MiB + 6 MiB of cold memory" against
            # "8 holders on 8 MiB" -- two working sets, not two placements.
            # At 2 MiB both place the WHOLE window: 8 x 256 KiB contiguous
            # against 1 KiB round robin, same bytes, same state, same holders.
            out.append(cell("device", home, "RS", "M", ports=ports, shard=1,
                            window=2 << 20))
            out.append(cell("device", home, "RS", "M", ports=ports,
                            window=2 << 20))
    return out


def phase_cold():
    """ds §4.8 (rev 2). The same reader ladder with NO holder: rounds of
    (flush, barrier, walk once). Two things at once --

      * the memory baseline each host curve needs, at every reader count, and
      * the alignment notch's discriminator. The notch is 4 / 8 / 16 readers on
        an HDM home. If it is still here with no holder and no coherence
        handoff, it is the host->HDM address mapping; if it vanished, it would
        have been about forwarding. Measured 2026-09-08: it is still here.
    """
    return [cell("host", home, "RS", "I", threads=t, cold=1)
            for home in ("HDM", "DRAM") for t in THREAD_LADDER]


PHASES = {
    "smoke": phase_smoke,
    "main": phase_main,
    "holder_socket": phase_holder_socket,
    "ladder": phase_ladder,
    "hints": phase_hints,
    "etwin": phase_etwin,
    "robust": phase_robust,
    "cold": phase_cold,
    "shard": phase_shard,
}


def twin_key(c):
    """Everything about a cell EXCEPT which home it targets. Two cells with the
    same key are an HDM/DRAM twin pair."""
    return (c["actor"], c["holder_socket"], c["holder_state"], c["hint"],
            c["threads"], c["ports"], c["offered_mops"])


def order_cells(cells, rep, seed=20260908):
    """ds §4: shuffle the cells inside a rep with a FIXED seed, keep each
    HDM/DRAM twin pair ADJACENT, and swap which of the pair runs first on
    alternate reps.

    Adjacent so that whatever drifts over an hour -- ambient LLC pressure,
    another tenant, the room -- drifts across both members of a comparison
    equally. Swapped so that the FIRST-of-pair advantage (a warmer page cache,
    a fresher allocation) does not always land on the same home. Fixed seed so
    the order is a recorded fact rather than a coincidence.
    """
    import random
    groups = {}
    for c in cells:
        groups.setdefault(twin_key(c), []).append(c)
    keys = sorted(groups, key=lambda k: tuple(str(x) for x in k))
    rng = random.Random(seed)
    rng.shuffle(keys)
    out = []
    for k in keys:
        pair = sorted(groups[k], key=lambda c: c["home"])
        if rep % 2 == 1:
            pair = list(reversed(pair))
        out.extend(pair)
    return out
