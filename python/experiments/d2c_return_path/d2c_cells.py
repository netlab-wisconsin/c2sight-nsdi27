#!/usr/bin/env python3
"""d2c_cells.py -- the matrix of the d2c_return_path experiment, and nothing else.

Design: doc/specs/2026-09-04-d2c-return-path-ds.zh.md (§3 shapes, §4 matrix).
Results: doc/opened_issues/d2c_return_path/README.md.

The table lives in its own module so the driver (run_d2c_return_path.py), the
reducer (reduce_d2c.py) and the unit test (tests/unit/test_d2c_return_path.py)
all read ONE copy of it.  stdlib only, no side effects: importing this file
touches no hardware and needs no root.
"""

# ── ARM_B: the latency arm (ds §3.1) ────────────────────────────────────────
# One dict per `bin/cacheline_state_latency` cell.  Keys:
#   id, home, start_node, start_state, op_node, op, hint, probe, dir, role,
#   basefor, family, i_construct
#
# probe   -- ds §2: the timed requester.  "host" or "device", nothing else.
# dir     -- what the ds expects the home's in-memory directory to say.
#            "A" = a remote socket may hold it, "I" = nobody does, "" = a
#            forward baseline that never reaches the directory.
# role    -- "main" (a 2x2 quadrant) or "baseline" (a forward reference).
# basefor -- for a baseline, the probe whose exposure it subtracts from.
# family  -- which baseline family: "M" or "S" holder.  ds §12.3 runs BOTH so
#            §10.7's suspected `d = 25` L1 artifact is settled by this run
#            instead of inherited.
# i_construct -- how the I state is built (bin/cacheline_state_latency
#            --i-construct).  "plain" is CLFLUSH only, which is what every
#            corner in this repo used before 2026-09-04.  "read" adds a
#            start-node LOAD in front of the flush.  The `r` cells exist
#            because ds §12.1 leaves the "add a construction if G1 fails"
#            decision open, and G1 DID fail on the plain cells (measured
#            2026-09-04): both --start-node values read dir_lookup_snp ~0.85,
#            so --start-node is not the directory lever the ds assumed.  The
#            `r` arm is that decision, taken and measured rather than argued.
#
# ORDER IS THE RUN ORDER and is fixed, not randomised (ds §4): the dir=I build
# is sensitive to who touched the page before it, so every cell gets a fresh
# process and a fresh buffer, and the sequence never changes between reps.
def _b(cid, sn, ss, on, hint, probe, d, role, basefor="", family="", ic="plain"):
    return dict(id=cid, home="S1", start_node=sn, start_state=ss, op_node=on,
                op="R", hint=hint, probe=probe, dir=d, role=role,
                basefor=basefor, family=family, i_construct=ic)


CELLS_B = [
    # the ds's 2x2, built the way every corner in this repo has always built I
    _b("B1",  "S0", "I", "S1",  None,     "host",   "A", "main"),
    _b("B2",  "S1", "I", "S1",  None,     "host",   "I", "main"),
    _b("B3",  "S0", "I", "CXL", "shared", "device", "A", "main"),
    _b("B4",  "S1", "I", "CXL", "shared", "device", "I", "main"),
    # the same 2x2 with the added I construction (ds §12.1)
    _b("B1r", "S0", "I", "S1",  None,     "host",   "A", "main", ic="read"),
    _b("B2r", "S1", "I", "S1",  None,     "host",   "I", "main", ic="read"),
    _b("B3r", "S0", "I", "CXL", "shared", "device", "A", "main", ic="read"),
    _b("B4r", "S1", "I", "CXL", "shared", "device", "I", "main", ic="read"),
    # the forward baselines, both families
    _b("B5",  "S1", "M", "S1",  None,     "host",   "",  "baseline", "host",   "M"),
    _b("B6",  "S1", "M", "CXL", "shared", "device", "",  "baseline", "device", "M"),
    _b("B5s", "S1", "S", "S1",  None,     "host",   "",  "baseline", "host",   "S"),
    _b("B6s", "S1", "S", "CXL", "shared", "device", "",  "baseline", "device", "S"),
]

# (probe, dir, i_construct) -> cell id.  delta_a_minus_i is computed within one
# construction, never across two.
MAIN_2X2 = {("host", "A", "plain"): "B1", ("host", "I", "plain"): "B2",
            ("device", "A", "plain"): "B3", ("device", "I", "plain"): "B4",
            ("host", "A", "read"): "B1r", ("host", "I", "read"): "B2r",
            ("device", "A", "read"): "B3r", ("device", "I", "read"): "B4r"}

# ── ARM_A: the counting arm (ds §3.2) ───────────────────────────────────────
# One dict per `bin/imc_cas_corner` window.  A1..A4 are the ds's four modes.
# A5/A6 are added arms, both existing modes with different (cpu, node), because
# the ds's four cannot say what the counter means:
#   A5  the SAME local host DRAM read, but on the OTHER socket's home -- the
#       control that says whether a D2C refusal rate is a property of the
#       corner or of node-1 memory.
#   A6  a REMOTE host read of node-1 DRAM.  A remote requester is served by
#       Direct2UPI, not Direct2Core, so this is the arm where d2upi_nt_dir --
#       and only it -- can fire.  Without A6, a zero in d2c_nt_dir on the
#       device side is unreadable (ds §10.3): it cannot be told from "this
#       counter never fires on this machine".
CELLS_A = [
    dict(id="A1", mode="host_sfmiss", probe="host",   dir="I",  cpu="s1", node=1),
    dict(id="A2", mode="dev_sfmiss",  probe="device", dir="I",  cpu="s1", node=1),
    dict(id="A3", mode="dev_sfhit",   probe="device", dir="",   cpu="s1", node=1),
    dict(id="A4", mode="idle",        probe="none",   dir="",   cpu="s1", node=1),
    dict(id="A5", mode="host_sfmiss", probe="host",   dir="I",  cpu="s0", node=0),
    dict(id="A6", mode="host_sfmiss", probe="host",   dir="A",  cpu="s0", node=1),
]

# ── Phase 3: the seam (ds §3.2 last paragraph) ──────────────────────────────
# ARM_A has no dir=A mode and the ds refuses to add one, so B1/B2 are re-run
# with the M2M events bracketed OUTSIDE the process: the same pair of cells then
# carries both the directory state (ARM_B's CHA PMON, phase 1) and the D2C
# refusal count.  Without this join the attribution breaks (ds §10.2).
# B1/B2 are the ds's pair.  B1r/B2r are added because the plain pair turned out
# not to move the directory at all (measured 2026-09-04): only the `read`
# construction does, so only on B1r/B2r does this phase ask its question against
# a directory that actually differs between the two windows.
PHASE3_CELLS = ["B1", "B2", "B1r", "B2r"]

# ── the perf bracket ────────────────────────────────────────────────────────
# M2M, one entry per uncore_m2m_N box:
#   d2c_nt_dir   -- DIRECT2CORE_NOT_TAKEN_DIRSTATE, the ds's named event.
#   m2m_imc_rd   -- IMC_READS.ALL, the denominator.  perf umask 0x304 is
#                   umask 0x04 + xtra[33:32]=b11, the same encoding the C side
#                   uses (pmon_figs.c M2M_UM_IMC_RD_ALL / M2M_XTRA_IMC_RD).
#   d2upi_nt_dir -- DIRECT2UPI_NOT_TAKEN_DIRSTATE.  Beyond the ds's two-event
#                   list, and the reason is ds §10.3: a NOT_TAKEN counter
#                   cannot tell "asked and refused" from "never eligible", and
#                   a remote requester takes the UPI shortcut rather than the
#                   core one.  Without this column a zero in d2c_nt_dir says
#                   nothing.  3 events on a 4-counter box: no multiplexing.
#   d2c_taken    -- event 0x16.  ds §10.3 states SPR has no "D2C taken" event and
#                   builds its whole read of ARM_A on that.  It is wrong: 0x16
#                   umask 0x01 reads 0.995/op on a host DRAM read stream, 0.012
#                   on the device's, and 0.96 per DRAM read on the other socket's
#                   home (measured 2026-09-04).  That turns the counting arm from
#                   "can only kill" into a positive instrument, so it is carried
#                   on every window.  4 events on a 4-counter box: still no
#                   multiplexing, but this table is now FULL.
M2M_EVENTS = [
    ("d2c_taken",    "event=0x16,umask=0x01"),
    ("d2c_nt_dir",   "event=0x17,umask=0x01"),
    ("m2m_imc_rd",   "event=0x24,umask=0x304"),
    ("d2upi_nt_dir", "event=0x1a,umask=0x01"),
]
N_M2M_BOX = 4          # uncore_m2m_0..3

# CHA, one entry per uncore_cha_N box.  Also beyond the ds's list, and this is
# the important addition: it puts the DIRECTORY STATE and the D2C refusal count
# in ONE window, on one stream.  ds §3.2 has to join them across two phases
# ("the seam"), and ds §10.2 says the attribution breaks if that join is wrong.
# Measuring both together removes the join.
#   dir_snp / dir_nosnp -- DIR_LOOKUP (0x53) .SNP / .NO_SNP, per op the home's
#                   own answer to "does the OTHER socket have to be snooped".
#   osb            -- OSB (0x55) .BCST_ANY, the broadcast that actually carries
#                   that snoop.  It is here as the control on dir_snp: the two
#                   track each other, so a run where they diverge is an
#                   instrument problem, not a directory result.
CHA_EVENTS = [
    ("dir_snp",   "event=0x53,umask=0x01"),
    ("dir_nosnp", "event=0x53,umask=0x02"),
    ("osb",       "event=0x55,umask=0x1f"),
]
N_CHA_BOX = 32         # uncore_cha_0..31 as perf exposes them on this host

ALL_LABELS = [l for l, _ in M2M_EVENTS] + [l for l, _ in CHA_EVENTS]


def perf_events(with_cha=True):
    """The `perf stat -e` string.  Each box stays at <= 4 events, so nothing
    time-multiplexes -- a ~1-per-op signal cannot survive multiplexing."""
    ev = [f"uncore_m2m_{i}/{spec}/" for _, spec in M2M_EVENTS for i in range(N_M2M_BOX)]
    if with_cha:
        ev += [f"uncore_cha_{i}/{spec}/" for _, spec in CHA_EVENTS for i in range(N_CHA_BOX)]
    return ",".join(ev)


def corner_of(cell):
    """The five-axis corner name for an ARM_B cell.

    Same construction the breakdown_tor_residency driver uses: the binary's own
    `case:` line drops the device hint (`S1.S0_I.CXL_R`), which would collide
    RdShared with RdOwn, so the hint is appended here.  Two cells can share a
    corner name (the plain/read pair); the RUN KEY is the cell id, not this.
    """
    tail = f"{cell['op_node']}_{cell['op']}" + (f"-{cell['hint']}" if cell["hint"] else "")
    return f"{cell['home']}.{cell['start_node']}_{cell['start_state']}.{tail}"


def cell_b(cid):
    for c in CELLS_B:
        if c["id"] == cid:
            return c
    raise KeyError(cid)


def cell_a(cid):
    for c in CELLS_A:
        if c["id"] == cid:
            return c
    raise KeyError(cid)
