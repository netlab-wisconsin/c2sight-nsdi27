"""Pure matrix for the partial-write remeasurement (schema v2).

Methodology authority: doc/specs/2026-09-11-partial-write-remeasure-ds.zh.md.
The 09-10 ds (doc/specs/2026-09-10-partial-write-paths-lat-bw-ds.zh.md) still
explains the mask/actor contract (§3), the completion frames (§5) and the
expected shapes (§6); where the two disagree, the 09-11 ds wins.
Nothing here touches hardware or reads a result; it is the frozen plan, so a
dry run is a real check of every command line the campaign will issue.

THE ONE IDEA THIS FILE ENCODES. A partial write is not a smaller write. The
AXI byte strobe selects which D2H opcode the IP emits on host DRAM:

    hint      full64 strobe      partial strobe
    nc        WOWrInvF           WOWrInv
    nc_push   ItoMWr             WrInv

so `mask_id` is part of a cell's identity, not a payload parameter, and
`full64` rows are CONTROLS measured in the same campaign rather than a payload
ladder's endpoint. On HDM the row is named by the INTERFACE (hint + target +
mask): no host-memory opcode is claimed there (op_expected=NA,
opcode_evidence=interface_only).

TWO KEYS, NEVER ONE. `topology_id` (home / holder / state) is what a latency
cell is; `profile_id` is a topology PLUS the bandwidth actor's placement and
window. `p3_lat_control` and `hb_dram_m` share one latency topology (ls_rs_m)
and must not share a bandwidth number: 16 holders on a 2 MiB shard and 8
holders on an 8 MiB split are different measurements.
"""
import math
import random

# ---- topology (ds §2): what a LATENCY cell is ----------------------------
# home: LS = socket 1 DRAM, RS = socket 0 DRAM, HDM = the device memory (node
# discovered at run time, never typed). `lat_node` is the actor's --start-node:
# the holder's socket for an M start, and the socket that runs the I-state
# CLFLUSH otherwise. `lat_cpu` is the holder (M) or flushing (I) core.
TOPOLOGY = {
    "ls_ls_m":    dict(home="LS", holder="LS", state="M", lat_node="S1",
                       lat_path="P1"),
    "ls_none_i":  dict(home="LS", holder=None, state="I", lat_node="S1",
                       lat_path="P2"),
    "rs_rs_m":    dict(home="RS", holder="RS", state="M", lat_node="S0",
                       lat_path="NA"),
    "rs_none_i":  dict(home="RS", holder=None, state="I", lat_node="S0",
                       lat_path="P4"),
    "ls_rs_m":    dict(home="LS", holder="RS", state="M", lat_node="S0",
                       lat_path="P3"),
    "hdm_rs_m":   dict(home="HDM", holder="RS", state="M", lat_node="S0",
                       lat_path="NA"),
    "hdm_none_i": dict(home="HDM", holder=None, state="I", lat_node="S0",
                       lat_path="NA"),
    # 2026-09-13 write-corner S/E fill.  It is a separate phase so the
    # completed September 11 matrix remains immutable.  S means the existing
    # same-socket two-core construction (keeper plus co-sharer), not a sole
    # sharer or a settled directory state.
    "ls_ls_s":    dict(home="LS", holder="LS", state="S", lat_node="S1",
                       lat_path="P1"),
    "ls_ls_e":    dict(home="LS", holder="LS", state="E", lat_node="S1",
                       lat_path="P1"),
    "ls_rs_s":    dict(home="LS", holder="RS", state="S", lat_node="S0",
                       lat_path="P3"),
    "ls_rs_e":    dict(home="LS", holder="RS", state="E", lat_node="S0",
                       lat_path="P3"),
}
# The 09-11 campaign's topology set is frozen.  The S/E fill is intentionally
# named separately, so invoking an old phase cannot silently gain cells.
TOPOLOGIES = ("ls_ls_m", "ls_none_i", "rs_rs_m", "rs_none_i", "ls_rs_m",
              "hdm_rs_m", "hdm_none_i")
SE_TOPOLOGIES = ("ls_ls_s", "ls_ls_e", "ls_rs_s", "ls_rs_e")
HOME_NODE = {"LS": 1, "RS": 0}          # HDM: discovered, see resolve_home()
SOCKET_NODE = {"LS": 1, "RS": 0}
# The single holder / flushing core of a latency or byte-check cell (ds §3),
# and the device-op control core: a physical core on LS that is neither
# holder nor either holder's SMT sibling (siblings on this box are cpu+64).
LAT_CPU = {"LS": 36, "RS": 4}
CTRL_CPU = 48
# Explicit rather than relying on cacheline_state_latency's `cpu + 2`
# default: these identities are recorded in the S construction manifest.
SE_COSHARER = {"LS": 38, "RS": 6}

# ---- bandwidth profiles (ds §2 table) ------------------------------------
_LS16 = tuple(range(32, 48))
_RS16 = tuple(range(0, 16))
_RS8 = tuple(range(0, 8))
PROFILE = {
    "p1": dict(topology="ls_ls_m", target="dram:1", cpus=_LS16,
               placement="shard", window=2 << 20, alloc=8 << 20, figure="1"),
    "p2": dict(topology="ls_none_i", target="dram:1", cpus=(),
               placement="stream", window=1 << 30, alloc=1 << 30, figure="2"),
    "p3": dict(topology="rs_rs_m", target="dram:0", cpus=_RS16,
               placement="shard", window=2 << 20, alloc=8 << 20, figure="3"),
    "p4": dict(topology="rs_none_i", target="dram:0", cpus=(),
               placement="stream", window=1 << 30, alloc=1 << 30, figure="4"),
    "p3_lat_control": dict(topology="ls_rs_m", target="dram:1", cpus=_RS16,
                           placement="shard", window=2 << 20, alloc=8 << 20,
                           figure="NA"),
    "hb_hdm_m": dict(topology="hdm_rs_m", target="hdm", cpus=_RS8,
                     placement="split", window=8 << 20, alloc=8 << 20,
                     figure="hb"),
    "hb_hdm_i": dict(topology="hdm_none_i", target="hdm", cpus=(),
                     placement="cold_repeat", window=8 << 20, alloc=8 << 20,
                     figure="hb"),
    "hb_dram_m": dict(topology="ls_rs_m", target="dram:1", cpus=_RS8,
                      placement="split", window=8 << 20, alloc=8 << 20,
                      figure="hb"),
}
PROFILES = tuple(PROFILE)
# The holder-supply control (ds §4 `holder`): the three Path M topologies with
# 16 holders on a CONTIGUOUS 1 MiB slice each, 16 MiB in all.
HOLDER_PROFILES = ("p1", "p3", "p3_lat_control")
SPLIT16_WINDOW = 16 << 20
# HB I's window/supply control: one continuous cold stream, 128 MiB.
HB_STREAM_WINDOW = 128 << 20

# ---- ops and masks (09-10 ds §3.1) ---------------------------------------
HINTS = ("nc", "nc_push")
OPCODE = {("nc", 1): "WOWrInvF", ("nc", 0): "WOWrInv",
          ("nc_push", 1): "ItoMWr", ("nc_push", 0): "WrInv"}

MASKS = {                       # mask_id -> (wstrb, write_bytes)
    "lo8":           (0x00000000000000FF, 8),
    "lo32":          (0x00000000FFFFFFFF, 32),
    "lo63":          (0x7FFFFFFFFFFFFFFF, 63),
    "full64":        (0xFFFFFFFFFFFFFFFF, 64),
    "hi8":           (0xFF00000000000000, 8),
    "alternating32": (0x5555555555555555, 32),
}
MAIN_MASKS = ("lo8", "lo32", "lo63", "full64")
PARTIAL_MASKS = ("lo8", "lo32", "lo63")
SMOKE_ONLY = ("hi8", "alternating32")
# The two-port byte check with DIFFERENT masks per port (plan §3): a bank that
# was reused for both ports would put one port's strobe on the other's lines.
XMASK = ("lo8", "alternating32")        # (port 1, port 0)

RUNGS = (50, 100, 200, 400, 600, 796)   # aggregate offered Mops/s, 2 ports
TIMING_MODES = ("plain", "fenced")
SMOKE_PORTS = ("p1", "p0", "both")

# ---- frozen CSV schema (09-10 ds §7 + 09-11 ds §7) ------------------------
FIELDS_V1 = (
    "schema_version,case_id,phase,topology_id,legacy_lat_path,legacy_bw_path,"
    "home_node,holder_node,holder_state,holder_cpus,op_expected,"
    "opcode_evidence,hint,mask_id,wstrb_hex,write_bytes,ports,timing_mode,"
    "timer_frame,placement,window_bytes,stride_bytes,rounds,loops,rung_mops,"
    "rep,samples,issued_ops,completed_ops,barrier_ops,active_s,wall_s,drain_s,"
    "duty,fpga_hz,lat_p50_ns,lat_p95_ns,lat_p99_ns,achieved_mops,useful_GBps,"
    "line_equiv_GBps,wall_useful_GBps,p1_stall,p0_stall,link_util_tx,"
    "link_util_rx,imc_rd_per_op,imc_wr_per_op,bytes_checked,byte_mismatches,"
    "gate_mask,valid,rc,source_raw").split(",")
FIELDS_V2_ADD = (
    "profile_id,target_kind,bias_mode,port_mode,source_run,rtl_timestamp,"
    "pw_id_p1,pw_id_p0,pw_witness_p1,pw_witness_p0,pw_pbeats_p1,pw_pbeats_p0,"
    "completed_p1,completed_p0,actual_samples,correctness_run,"
    "saturation_status,operating_point").split(",")
FIELDS = FIELDS_V1 + FIELDS_V2_ADD
SCHEMA_VERSION = 2

# One cell's identity (ds §7). profile_id is in it: two profiles on one
# topology are two measurements.
KEY = ("phase,profile_id,topology_id,hint,mask_id,ports,port_mode,"
       "timing_mode,placement,rung_mops,window_bytes,rep").split(",")
GROUP = [k for k in KEY if k != "rep"]

FPGA_HZ = 400_000_000
BW_ROUNDS = 50
WARMUP_MS = 3000
LAT_TESTS, LAT_ITERS = 160, 64   # 10,240 samples/cell (ds §3)
LAT_SEED = 20260911
# The latency actor's CLST phase replays the measured op over one page after
# the timed phase, through the same dev_measure_line() and so with the same
# strobe. The port-1 PBEATS delta of a partial cell is therefore
# tests*iters + this, and 0 for full64.
LAT_CLST_REPLAY = 64
SMOKE_LINES = 8
ORDER_SEED = 20260911
STREAM_TARGET_S = 1.3            # sized active frame; G_SHORT needs >= 1 s
MAX_TIMES = 262144


def is_holder(topology_id):
    return TOPOLOGY[topology_id]["holder"] is not None


def is_hdm_topology(topology_id):
    return TOPOLOGY[topology_id]["home"] == "HDM"


def op_expected(hint, mask_id, hdm=False):
    if hdm:
        return "NA"
    return OPCODE[(hint, 1 if mask_id == "full64" else 0)]


def wstrb(mask_id):
    return MASKS[mask_id][0]


def write_bytes(mask_id):
    return MASKS[mask_id][1]


def holder_cpu(topology_id):
    h = TOPOLOGY[topology_id]["holder"]
    return LAT_CPU[h] if h else -1


# ---- the matrix ----------------------------------------------------------
def _cell(**kw):
    kw.setdefault("ports", 1)
    kw.setdefault("port_mode", "p1")
    kw.setdefault("timing_mode", "NA")
    kw.setdefault("rung_mops", 0)
    kw.setdefault("placement", "none")
    kw.setdefault("window_bytes", 0)
    kw.setdefault("profile_id", "NA")
    kw.setdefault("p0_mask_id", kw.get("mask_id"))
    return kw


def _bw(phase, profile, hint, mask, ports, rung=0, placement=None,
        window=None):
    p = PROFILE[profile]
    return _cell(phase=phase, kind="bw", profile_id=profile,
                 topology_id=p["topology"], hint=hint, mask_id=mask,
                 ports=ports, port_mode="%dp" % ports, rung_mops=rung,
                 placement=placement or p["placement"],
                 window_bytes=window or p["window"])


def _shuffled(blocks, phase, rep):
    rng = random.Random(ORDER_SEED + 1000 * rep + sum(map(ord, phase)))
    keys = sorted(blocks)
    rng.shuffle(keys)
    return keys


def phase_cells(phase, rep):
    """One rep of one phase, in RUN ORDER (ds §4): blocks shuffled with a fixed
    seed per rep, ladders ascending inside a block, lo8/full64 before the other
    masks in `bw`."""
    out = []
    if phase == "smoke":
        for t in TOPOLOGIES:
            for hint in HINTS:
                for mask in MAIN_MASKS + SMOKE_ONLY:
                    for pm in SMOKE_PORTS:
                        out.append(_cell(phase=phase, kind="smoke",
                                         topology_id=t, hint=hint,
                                         mask_id=mask, port_mode=pm,
                                         ports=2 if pm == "both" else 1))
                out.append(_cell(phase=phase, kind="smoke", topology_id=t,
                                 hint=hint, mask_id=XMASK[0],
                                 p0_mask_id=XMASK[1], port_mode="both_xmask",
                                 ports=2))
        # Host DRAM first: an HDM failure should not be the first thing that
        # happens on the rig this session (minimal exposure).
        out.sort(key=lambda c: is_hdm_topology(c["topology_id"]))
        return out
    if phase == "lat":
        blocks = {(t, h, m): [] for t in TOPOLOGIES for h in HINTS
                  for m in MAIN_MASKS}
        for (t, h, m) in blocks:
            modes = TIMING_MODES if rep % 2 else TIMING_MODES[::-1]
            blocks[(t, h, m)] = [_cell(phase=phase, kind="lat", topology_id=t,
                                       hint=h, mask_id=m, timing_mode=mode)
                                 for mode in modes]
        for k in _shuffled(blocks, phase, rep):
            out.extend(blocks[k])
        return out
    if phase == "lat_se":
        # 4 S/E corners x 2 hints x (lo63, full64) x 3 reps = 48 cells.
        # Full-line is a same-image control, never a historical substitution.
        masks = ("lo63", "full64")
        tops = SE_TOPOLOGIES
        blocks = {(t, h): [_cell(phase=phase, kind="lat", topology_id=t,
                                 hint=h, mask_id=m, timing_mode="plain")
                  for m in (masks if rep % 2 else masks[::-1])]
                  for t in tops for h in HINTS}
        for k in _shuffled(blocks, phase, rep):
            out.extend(blocks[k])
        return out
    if phase == "bw":
        # Pass A: the paired lo8/full64 anchors; pass B: the other masks.
        for pair in (("lo8", "full64"), ("lo32", "lo63")):
            blocks = {}
            for prof in PROFILES:
                for h in HINTS:
                    masks = pair if rep % 2 else pair[::-1]
                    blocks[(prof, h)] = [_bw(phase, prof, h, m, ports)
                                         for m in masks for ports in (2, 1)]
            for k in _shuffled(blocks, phase + pair[0], rep):
                out.extend(blocks[k])
        return out
    if phase == "ladder":
        blocks = {(prof, h, m): [_bw(phase, prof, h, m, 2, rung=r)
                                 for r in RUNGS]
                  for prof in PROFILES for h in HINTS for m in PARTIAL_MASKS}
        for k in _shuffled(blocks, phase, rep):
            out.extend(blocks[k])
        return out
    if phase == "holder":
        blocks = {(prof, h): [_bw(phase, prof, h, "lo8", 2, placement="split",
                                  window=SPLIT16_WINDOW)]
                  for prof in HOLDER_PROFILES for h in HINTS}
        for k in _shuffled(blocks, phase, rep):
            out.extend(blocks[k])
        return out
    if phase == "hb_stream":
        blocks = {(h, m): [_bw(phase, "hb_hdm_i", h, m, ports,
                               placement="stream", window=HB_STREAM_WINDOW)
                           for ports in (2, 1)]
                  for h in HINTS for m in MAIN_MASKS}
        for k in _shuffled(blocks, phase, rep):
            out.extend(blocks[k])
        return out
    raise ValueError(phase)


FORMAL_PHASES = ("lat", "bw", "ladder", "holder", "hb_stream")


def se_smoke_cells():
    """Small byte gate for the 09-13 S/E fill.

    One port checks the exact state/byte-preservation contract.  The completed
    September 11 smoke already established two-port bank isolation.
    """
    return [dict(_cell(phase="smoke_se", kind="smoke", topology_id=t,
                       hint=h, mask_id=m, port_mode="p1", ports=1), rep=1)
            for t in SE_TOPOLOGIES
            for h in HINTS for m in ("lo63", "full64")]


def cells(phase, reps=3):
    """The frozen cell list for one phase: rep-major, so a stopped run still
    holds whole reps rather than a biased prefix of one."""
    return [dict(c, rep=rep) for rep in range(1, reps + 1)
            for c in phase_cells(phase, rep)]


# ---- ladder_low: the knee below 50 (ds §4, §11.6) -------------------------
# ds §4: "若 partial knee 低于 50，加 10,25". Triggered by bw/: every HDM
# partial group completes 16.9-18.7 Mops/s unpaced, below the ladder's first
# rung of 50, so every rung the ladder has sits on the plateau.
LOW_RUNGS = (10, 25)
LOW_PROFILES = ("hb_hdm_m", "hb_hdm_i")


def ladder_low_cells(reps=3):
    out = []
    for rep in range(1, reps + 1):
        blocks = {(prof, h, m): [_bw("ladder_low", prof, h, m, 2, rung=r)
                                 for r in LOW_RUNGS]
                  for prof in LOW_PROFILES for h in HINTS
                  for m in PARTIAL_MASKS}
        for k in _shuffled(blocks, "ladder_low", rep):
            out.extend(dict(c, rep=rep) for c in blocks[k])
    return out


# ---- pmon: the matched PMON replay (ds §5 mechanism supplement, §11.4) ----
PMON_TESTS = 16                  # 1,024 replays per PMON window
PMON_REPS = 5
PMON_MASKS = ("lo8", "full64")


def pmon_cells():
    """The latency actor's CHA/iMC replay, WORK - IDLE against a matched
    idle, on the lo8 / full64 pair of every topology x hint, plain timing, one
    rep. Mechanism evidence only: never a latency or a table cell."""
    return [dict(_cell(phase="pmon", kind="lat", topology_id=t, hint=h,
                       mask_id=m, timing_mode="plain", pmon=1), rep=1)
            for t in TOPOLOGIES for h in HINTS for m in PMON_MASKS]


# ---- pilot: the per-class wall time and the stream rates (ds §4) ----------
def pilot_cells():
    """Small, 1 rep, never quoted. Two jobs: (a) one cell of every class so
    the manifest's estimated_wall_s is sum(count x measured wall), and (b) an
    unpaced rate for every STREAM group, so a stream's `loops` is frozen from
    what this image actually reaches instead of an upper bound."""
    out = []
    for mode in TIMING_MODES:
        out.append(_cell(phase="pilot", kind="lat", topology_id="ls_ls_m",
                         hint="nc", mask_id="lo8", timing_mode=mode))
    out.append(_cell(phase="pilot", kind="lat", topology_id="hdm_rs_m",
                     hint="nc_push", mask_id="lo8", timing_mode="plain"))
    for prof in ("p1", "hb_hdm_m", "hb_hdm_i"):
        out.append(_bw("pilot", prof, "nc", "lo8", 2))
    out.append(_bw("pilot", "p1", "nc", "lo8", 2, placement="split",
                   window=SPLIT16_WINDOW))
    for prof, placement, window in (("p2", None, None), ("p4", None, None),
                                    ("hb_hdm_i", "stream", HB_STREAM_WINDOW)):
        for h in HINTS:
            for m in MAIN_MASKS:
                for ports in (2, 1):
                    c = _bw("pilot", prof, h, m, ports, placement=placement,
                            window=window)
                    c["rate_probe"] = 1
                    out.append(c)
    return [dict(c, rep=1) for c in out]


# ---- timer calibration (ds §5 "trace 小批对齐 AW→B") ----------------------
TIMER_TOPOLOGIES = ("ls_none_i", "rs_none_i")
TIMER_WINDOW = 1 << 20          # 16,384 serialized writes per cell
TIMER_TRACE = 4096


def timer_cells():
    """Serialized one-port cold streams with the TGEN issue/complete trace on.

    The latency actor times each write as its own TASK; the trace times the
    same kind of write from AW issue to B. The difference between the two, on
    the same topology/hint/mask, is the task envelope. Until it is measured a
    latency row is named `task_cycles`, never `aw_to_b` (ds §5). The trace
    refuses two ports and repeat mode, so only the I-state DRAM topologies
    can be calibrated this way."""
    out = []
    for t in TIMER_TOPOLOGIES:
        for h in HINTS:
            for m in ("lo8", "full64"):
                out.append(_cell(phase="timer", kind="timer", topology_id=t,
                                 hint=h, mask_id=m, ports=1, port_mode="1p",
                                 timing_mode="serialized", placement="trace",
                                 window_bytes=TIMER_WINDOW, rep=1))
    return out


def timer_command(c, csv_path, bdf, repo=""):
    home = TOPOLOGY[c["topology_id"]]["home"]
    return [repo + "bin/bw_run", "--bdf", bdf, "--actor", "device",
            "--dir", "wr", "--hint", c["hint"],
            "--target", "dram:%d" % HOME_NODE[home], "--hp", "2M",
            "--ws-bytes", str(8 << 20), "--window-bytes", str(c["window_bytes"]),
            "--ports", "1", "--serialize", "--trace-window", str(TIMER_TRACE),
            "--loops", "1", "--max-times", str(MAX_TIMES),
            "--wstrb", c["mask_id"], "--setup", "cold",
            "--case", c["case_id"], "--csv", str(csv_path)]


def cell_class(c):
    """The wall-time class a cell is budgeted under."""
    if c["kind"] == "smoke":
        return "smoke"
    if c["kind"] == "timer":
        return "timer"
    if c["kind"] == "lat":
        return "lat_" + c["timing_mode"]
    if c["placement"] == "stream":
        return "bw_stream"
    return "bw_" + c["placement"] + ("_paced" if c["rung_mops"] else "")


# ---- completing a cell ----------------------------------------------------
def stream_rate_key(c):
    return "%s|%s|%s|%s|%d" % (c["profile_id"], c["placement"], c["hint"],
                               c["mask_id"], c["ports"])


def stream_loops(c, rates=None):
    """Passes over a stream window so the FPGA active frame is ~1.3 s at the
    rate this cell will actually reach (G_SHORT needs >= 1 s).

    Without a pilot rate the budget is the generator's upper bound -- one
    request per 400 MHz cycle per port -- which is safe (never short) but can
    run a slow partial row for many seconds. The pilot supplies the measured
    unpaced rate; a paced rung is capped by its own offered load."""
    lines = c["window_bytes"] // 64
    budget = 400.0 * c["ports"]
    if c["rung_mops"]:
        budget = min(budget, float(c["rung_mops"]))
    if rates:
        r = rates.get(stream_rate_key(dict(c, rung_mops=0, ports=c["ports"])))
        if r:
            budget = min(budget, 1.15 * float(r))
    if c.get("rate_probe"):
        return 1
    return max(1, math.ceil(STREAM_TARGET_S * budget * 1e6 / lines))


def resolve_home(topology_id, hdm_node):
    home = TOPOLOGY[topology_id]["home"]
    return hdm_node if home == "HDM" else HOME_NODE[home]


def complete_cell(c, hdm_node="NA", rates=None):
    """Resolve the budget and the identity. Pure: the same answer on any
    machine, which is what makes --dry-run a real check."""
    c = dict(c)
    t = TOPOLOGY[c["topology_id"]]
    hdm = t["home"] == "HDM"
    c["schema_version"] = SCHEMA_VERSION
    c["home_node"] = resolve_home(c["topology_id"], hdm_node)
    c["holder_node"] = SOCKET_NODE[t["holder"]] if t["holder"] else "NA"
    c["holder_state"] = t["state"]
    c["legacy_lat_path"] = t["lat_path"]
    prof = PROFILE.get(c["profile_id"])
    c["legacy_bw_path"] = ("P" + prof["figure"]
                           if prof and prof["figure"] in "1234" else
                           ("HB" if prof and prof["figure"] == "hb" else "NA"))
    c["op_expected"] = op_expected(c["hint"], c["mask_id"], hdm)
    # Nothing in this rig captures a D2H message off the wire. On host DRAM
    # the strobe is witnessed on the AXI W handshake and the opcode follows
    # from the IP's documented mapping; on HDM not even the mapping is claimed.
    c["opcode_evidence"] = "interface_only" if hdm else "ip_mapping"
    c["target_kind"] = "hdm" if hdm else "dram"
    c["bias_mode"] = "host_bias"
    c["wstrb_hex"] = "0x%016x" % wstrb(c["mask_id"])
    c["write_bytes"] = write_bytes(c["mask_id"])
    c["stride_bytes"] = 64
    c["fpga_hz"] = FPGA_HZ
    c["source_run"] = "NA"

    if c["kind"] == "smoke":
        c["samples"] = 0
        c["holder_cpus"] = str(holder_cpu(c["topology_id"]))
        c["timer_frame"] = "NA"
        c["rounds"] = c["loops"] = 0
        c["window_bytes"] = (2 * SMOKE_LINES + 2) * 64
    elif c["kind"] == "timer":
        c["samples"] = 0
        c["holder_cpus"] = "NA"
        c["timer_frame"] = "trace_aw_to_b"
        c["rounds"] = 0
        c["loops"] = 1
    elif c["kind"] == "lat":
        c["samples"] = (PMON_TESTS if c.get("pmon") else LAT_TESTS) * LAT_ITERS
        c["holder_cpus"] = str(holder_cpu(c["topology_id"]))
        c["window_bytes"] = 0
        c["rounds"] = c["loops"] = 0
        # NOT aw_to_b: the actor times each op as its own traffic-generator
        # task, and the task timer is an envelope around AW->B (ds §5). The
        # fenced frame is the write task plus the barrier task.
        c["timer_frame"] = ("task_cycles" if c["timing_mode"] == "plain"
                            else "task_cycles_write_plus_barrier")
    else:
        c["samples"] = 0
        c["timer_frame"] = "fpga_task_active"
        stream = c["placement"] == "stream"
        c["holder_cpus"] = (",".join(map(str, prof["cpus"]))
                            if prof["cpus"] and not stream
                            and c["placement"] != "cold_repeat" else "NA")
        if stream:
            c["rounds"] = 0
            c["loops"] = stream_loops(c, rates)
        else:
            c["rounds"] = BW_ROUNDS
            c["loops"] = 1        # one pass per rebuilt start state

    c["case_id"] = ".".join(str(x) for x in (
        "PW", c["phase"],
        c["profile_id"] if c["profile_id"] != "NA" else c["topology_id"],
        c["topology_id"], c["hint"],
        c["mask_id"] + ("" if c["p0_mask_id"] == c["mask_id"]
                        else "+p0_" + c["p0_mask_id"]),
        c["port_mode"], c["timing_mode"], "r%d" % c["rung_mops"],
        c["placement"], "w%d" % c["window_bytes"], "rep%d" % c["rep"]))
    return c


# ---- command lines -------------------------------------------------------
def smoke_command(c, bdf, repo=""):
    t = TOPOLOGY[c["topology_id"]]
    cmd = [repo + "bin/pw_bytes_test", "--bdf", bdf,
           "--target", "hdm" if t["home"] == "HDM" else "dram",
           "--hint", c["hint"], "--wstrb", c["mask_id"],
           "--p0-wstrb", c["p0_mask_id"],
           "--port", "both" if c["port_mode"].startswith("both")
           else c["port_mode"],
           "--lines", str(SMOKE_LINES)]
    if t["home"] != "HDM":
        cmd += ["--node", str(HOME_NODE[t["home"]])]
    if t["holder"]:
        cmd += ["--holder-cpu", str(LAT_CPU[t["holder"]])]
    if t["state"] in ("S", "E"):
        cmd += ["--start-state", t["state"]]
    if t["state"] == "S":
        cmd += ["--s-construct", "two_core", "--cosharer-cpu",
                str(SE_COSHARER[t["holder"]])]
    return cmd


def lat_command(c, out_dir, bdf, repo=""):
    """One latency corner, one op outstanding, each op its own task.

    --dev-batch off is the audit's fix (ds §5 "实际 samples"): the actor's
    default batches the 64 lines of a page into ONE serialized task and gives
    every line the page MEAN, so p95/p99 over latencies.csv would be
    percentiles of means. Per op, every sample is one write with its own
    rebuilt start state and its own cycles."""
    t = TOPOLOGY[c["topology_id"]]
    home = {"LS": "S1", "RS": "S0", "HDM": "HDM"}[t["home"]]
    tests = PMON_TESTS if c.get("pmon") else LAT_TESTS
    pmon = (["--pmon-reps", str(PMON_REPS), "--pmon-idle", "matched"]
            if c.get("pmon") else ["--pmon-reps", "0"])
    cmd = [repo + "bin/cacheline_state_latency", "--bdf", bdf,
            "--home", home, "--start-node", t["lat_node"],
            "--start-state", t["state"],
            "--op-node", "CXL", "--op", "W",
            "--dev-wr-hint", c["hint"], "--wstrb", c["mask_id"],
            "--timing-mode", c["timing_mode"],
            "--cpu-s0", str(LAT_CPU["RS"]), "--cpu-s1", str(LAT_CPU["LS"]),
            "--op-cpu", str(CTRL_CPU), "--dev-batch", "off",
            "--tests", str(tests), "--iters", str(LAT_ITERS),
            "--seed", str(LAT_SEED)] + pmon + [
            "--freq-pin", "on", "--prefetch", "off",
            "--out-dir", str(out_dir)]
    if t["state"] == "S":
        cmd += ["--s-construct", "two_core", "--cosharer-s0",
                str(SE_COSHARER["RS"]), "--cosharer-s1",
                str(SE_COSHARER["LS"])]
    return cmd


def setup_string(c):
    prof = PROFILE[c["profile_id"]]
    if c["placement"] == "stream":
        return "cold_hdm" if prof["target"] == "hdm" else "cold"
    if c["placement"] == "cold_repeat":
        return "cold_hdm"
    cpus = prof["cpus"]
    kind = {"shard": "host_dirty_shard", "split": "host_dirty_split"}[
        c["placement"]]
    return "%s:%d:%s" % (kind, len(cpus), ",".join(map(str, cpus)))


def bw_command(c, csv_path, bdf, repo=""):
    """One bandwidth cell. Shapes follow the device_op_saturation and HB ds so
    a partial row and its full-line control are the same measurement."""
    prof = PROFILE[c["profile_id"]]
    alloc = max(prof["alloc"], c["window_bytes"])
    cmd = [repo + "bin/bw_run", "--bdf", bdf, "--actor", "device",
           "--dir", "wr", "--hint", c["hint"], "--target", prof["target"]]
    if prof["target"] == "hdm":
        cmd += ["--allow-device-hdm"]
    cmd += ["--hp", "2M", "--ws-bytes", str(alloc),
            "--window-bytes", str(c["window_bytes"]),
            "--ports", str(c["ports"]),
            "--rate-mops", str(c["rung_mops"]),
            "--max-times", str(MAX_TIMES),
            "--loops", str(c["loops"]),
            "--wstrb", c["mask_id"],
            "--setup", setup_string(c)]
    if c["placement"] != "stream":
        cmd += ["--repeat-with-setup", str(c["rounds"]),
                "--repeat-warmup-ms", str(WARMUP_MS), "--imc"]
    cmd += ["--case", c["case_id"], "--csv", str(csv_path)]
    return cmd


def command(c, out_path, bdf="0000:bd:00.1", repo=""):
    prefix = (repo.rstrip("/") + "/") if repo else ""
    if c["kind"] == "smoke":
        return smoke_command(c, bdf, prefix)
    if c["kind"] == "lat":
        return lat_command(c, out_path, bdf, prefix)
    if c["kind"] == "timer":
        return timer_command(c, out_path, bdf, prefix)
    return bw_command(c, out_path, bdf, prefix)


def expected_ops(c):
    """Completed device writes a valid bandwidth cell must report."""
    if c["kind"] != "bw":
        return 0
    return c["window_bytes"] // 64 * c["loops"] * (c["rounds"] or 1)


def expected_lat_pbeats(c):
    """Port-1 partial W beats a latency cell must leave behind."""
    if c["mask_id"] == "full64":
        return 0
    return c["samples"] + LAT_CLST_REPLAY


# The latency topology each bandwidth profile's table row sits beside. Two
# profiles point at ls_rs_m: ONE latency source, recorded as a reuse in
# run_index.json, never copied into two rows.
LAT_SOURCE = {p: v["topology"] for p, v in PROFILE.items()}
