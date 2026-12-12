#!/usr/bin/env python3
"""llc_breakdown_counters -- the frozen tables: which LLC passes each block
adds, their encodings, and the gate constants.

Design (methodology authority):
    doc/specs/2026-09-11-llc-breakdown-counters-ds.zh.md  (s6 = these tables)
The slots MUST be `alive` in the llc_counter_smoke verdict (ds s5.2 G-L0);
validate() checks that against verdict.csv, name AND encoding, so a table
that drifted from the smoke cannot run.

The C side carries the same passes: host-DRAM in
src/experiments/cacheline_latency/pmon_figs.c (PASS_S...), HDM in
src/experiments/cxl_corner_pmon_refresh/ccr_pmon.c (CCR_PASS_LLC_*).
Slot names are the smoke's words (ds s2), one vocabulary for both documents.

Pure data.  No I/O, no root, no rig.
"""
# ---- the passes (ds s6.1 / s6.2) -------------------------------------------
# The four LLC_LOOKUP request classes the smoke judged `alive`
# (log/llc_counter_smoke/20260911_tier1/verdict.csv).  Same table on both
# sides, so an H bar and an HDM corner read the same counters.
LLC_REQ = (("llc_drd_any",         0x34, 0xFF, 0x1FC1),
           ("llc_rfo_any",         0x34, 0xFF, 0x1FC8),
           ("llc_wr_local",        0x34, 0xFF, 0x1842),
           ("llc_wr_manual_local", 0x34, 0xFF, 0x0842))
# (enum, pass name, ((slot, event, umask, xtra[57:32]), ...))  -- H, host DRAM
H_PASSES = (("PASS_S", "llc_req", LLC_REQ),)
# (pass name, ((slot, event, umask, xtra[57:32]), ...))        -- D, HDM
D_PASSES = (("llc_req", LLC_REQ),)

# ---- the canary (ds s5.2 G-L2, as amended before the run) ---------------------
OLD_RUN = "log/breakdown_tor_residency/v2_matched_20260903"
SMOKE_RUN = "log/llc_counter_smoke/20260911_tier1"
# PASS_E / PASS_F figures compared with the old run: figure -> (pass, slot,
# event, umask, xtra).  Encodings are pmon_figs.c's, unchanged since 09-03.
CANARY_ENC = {
    "llc_s": ("llc_state", 0, 0x34, 0x10, 0x1FE0),
    "llc_m": ("llc_state", 1, 0x34, 0x40, 0x1FE0),
    "llc_e": ("llc_state", 2, 0x34, 0x20, 0x1FE0),
    "sf_e":  ("sf_state",  1, 0x34, 0x04, 0x1FE0),
}
CANARY_TOL = 0.1
# The host corners: the only ones whose PASS_E/F witness the old run itself
# reproduces within 0.1/op rep to rep (worst 0.05); every device corner
# already spreads 0.1-38 per op there, so the ds's run-wide rule is scoped to
# these (amendment DA1).
HOST_CORNERS = ("S1.S1_M.S1_R", "S1.S1_M.S1_W", "S1.S0_M.S1_R", "S1.S0_M.S1_W",
                "S1.S0_I.S1_R", "S1.S0_I.S1_W", "S0.S0_I.S1_R", "S0.S0_I.S1_W")
# The corners where the line must sit in one core's private cache in M: the
# holder socket's sf_e reads exactly 1.00 in the old run.  This replaces the
# ds's "three S1llc_M corners, llc_m >= 0.9", which names no corner of the
# 31-cell matrix (amendment DA2).
SFE_HOLDER = {"S1.S1_M.S1_R": "s1", "S1.S1_M.S1_W": "s1",
              "S1.S0_M.S1_R": "s0", "S1.S0_M.S1_W": "s0"}
SFE_LO, SFE_HI = 0.9, 1.1

# ---- other gates ------------------------------------------------------------------
SUM_TOL = 0.05          # G-L1
NO_EVICT_MAX = 0.05     # G-L3
G1_SLOTS = ("llc_wr_any", "llc_wr_miss", "llc_wr_m", "llc_wr_es")


def h_slots():
    """figure -> (pass, slot index, event, umask, xtra) for H: passes + canary."""
    t = {}
    for _enum, pname, slots in H_PASSES:
        for i, (s, ev, um, x) in enumerate(slots):
            t[s] = (pname, i, ev, um, x)
    for f, enc in CANARY_ENC.items():
        t.setdefault(f, enc)
    return t


def d_slots():
    t = {}
    for pname, slots in D_PASSES:
        for i, (s, ev, um, x) in enumerate(slots):
            t[s] = (pname, i, ev, um, x)
    return t


def validate(verdict_rows):
    """G-L0: every H/D slot is `alive` in the smoke with the same encoding.
    @verdict_rows: csv.DictReader rows of the smoke's verdict.csv."""
    bad = []
    by = {}
    for r in verdict_rows:
        by.setdefault(r["slot"], []).append(r)
    seen = set()
    for side, passes in (("H", [(p, s) for _e, p, s in H_PASSES]),
                         ("D", list(D_PASSES))):
        for pname, slots in passes:
            if not 1 <= len(slots) <= 4:
                bad.append("%s pass %s has %d slots" % (side, pname, len(slots)))
            for i, (s, ev, um, x) in enumerate(slots):
                if ev == 0x36 and i != 0:
                    bad.append("%s %s.%s: occupancy off slot 0" % (side, pname, s))
                rows = by.get(s, [])
                ok = [r for r in rows if r["verdict"] == "alive"
                      and int(r["event"], 16) == ev and int(r["umask"], 16) == um
                      and int(r["xtra"], 16) == x]
                if not ok:
                    got = ",".join("%s(%s)" % (r["verdict"], r["group"])
                                   for r in rows) or "absent"
                    bad.append("%s %s.%s is not alive with this encoding in the "
                               "smoke: %s" % (side, pname, s, got))
                seen.add((side, s))
    names = [p for _e, p, _s in H_PASSES] + [p for p, _s in D_PASSES]
    for a in names:
        for b in names:
            if a != b and a in b:
                bad.append("pass name %s is a substring of %s (the HDM probe "
                           "selects passes by strstr)" % (a, b))
    # The HDM probe's pass_selected() is strstr(g_passes, name): a new name
    # that CONTAINS an existing one (or is contained in one) switches the
    # other pass on or off by accident.
    for p, _s in D_PASSES:
        for old in CCR_EXISTING:
            if old in p or p in old:
                bad.append("D pass name %s overlaps the existing HDM pass %s "
                           "(strstr selection)" % (p, old))
    return bad


# ccr_pmon.c's pass names before this experiment (CCR_PASS_MEM..PRQ_REJ).
CCR_EXISTING = ("mem", "dir", "sf", "tor_ins", "tor_prq", "tor_rrq", "hitme",
                "tor_ipq", "snoop_split", "snoop_resp", "prq_reject")
