"""
test_check_sfb -- pin ds §5.3's G2 policy, the one gate whose RESPONSE is not
"stop the run".

WHY THIS FILE EXISTS.  G2 asks `holder_late_blocks == 0`, and that criterion is
not in question here: a cell that trips it did not measure a forward for some
of its reads.  What is in question is what the CAMPAIGN does about it, and the
answer is counter-intuitive enough that somebody will "fix" it back:

  * G2 is tested at EVERY ring-block boundary.  The probe crosses ~43000 of
    them per cell and ~6 million per line, so demanding an absolute zero over a
    campaign is a claim about ~50 million independent events.
  * the two measured populations are four and a half orders apart -- a healthy
    cell reads 0 or 1 late block in 43262 (2.3e-5) and is otherwise identical,
    column by column, to its clean neighbour at the same rung; a cell whose
    holder was genuinely starved reads ~13000 in ~12900 (9.6e-1) and drags G1
    down with it (fwd/hop 0.94 against 1.008).
  * `extract_sfb.py` has listed 0x400 in GATE_REFUSE since 2026-08-22, so the
    cell never reaches a figure either way.

So: void the cell, keep going, and be fatal on the RATE.  These tests hold the
two ends of that rule and the boundary between them.

SINCE v2 THE SAME RULE CARRIES A SECOND GATE.  ds §5.3 G15 asks the same
question of the SECOND holder pool -- the one that writes the `fwd.dev` arena
ahead of the device's port-0 cursor -- and gets the same answer, so
HI_SFB_GATE_CELL_VOID holds both bits and so does VOID_BY_RATE here.  The other
v2 change these tests pin is that a run may now be schema 4 OR schema 5, whose
axis column is `victim_owner` rather than `press_owner` (ds §7).
"""

import csv
import importlib.util
import json
import os

_HERE = os.path.dirname(os.path.abspath(__file__))
_spec = importlib.util.spec_from_file_location(
    "check_sfb", os.path.join(_HERE, "check_sfb.py"))
check_sfb = importlib.util.module_from_spec(_spec)
_spec.loader.exec_module(check_sfb)

# The columns check_one() actually reads.  A real row has ~97 (schema 4) or 103
# (schema 5); every other one is read through fnum() and tolerates an empty
# string, so a fixture that carried all of them would only be harder to read.
COLS = ["schema_version", "row", "press_sf", "press_owner", "cha_x", "cha_y",
        "rep", "cell_seq", "cha_rel", "pmon_pass", "gate_flags",
        "press_target_gib_s", "press_achieved_gib_s", "co_p50_ns",
        "solo_p50_ns", "delta_p50_ns", "fwd_per_hop", "holder_late_blocks",
        "chaX_ins_per_s", "chaX_rej_per_ins", "chaX_occ_per_ins",
        "chaY_ins_per_s", "rej_sf_victim_per_ins", "rej_way_per_ins",
        "rej_any0_per_ins", "sf_evict_per_s", "sf_hit_per_ins"]
# ds §7: schema 5 renames the axis column and appends six.  Only the ones
# check_one() reads are here.
COLS5 = [c for c in COLS if c != "press_owner"] + [
    "victim_owner", "press_site", "press_hint", "arena_lines", "arena_band_k",
    "press_holder_late_blocks", "dev_ops_per_s"]
# mixture-line ds §7: schema 8 appends the two commanded rates, r, and the two
# ACHIEVED byte rates.  Only the ones check_one() reads are here.
COLS8 = COLS5 + ["mix_ratio", "mix_host_gib_s", "mix_dev_mops",
                 "press_bytes_per_s_host", "press_bytes_per_s_dev"]


def _cols(schema):
    return COLS if schema == "4" else (COLS8 if schema == "8" else COLS5)


def _row(seq, gate=0, rel="diff", late=0, schema="4"):
    cols = _cols(schema)
    r = {c: "" for c in cols}
    r.update(schema_version=schema, row="sfb_intraC", press_sf="fwd",
             cha_x="0", cha_y="1", rep="0",
             cell_seq=str(seq), cha_rel=rel, pmon_pass="1",
             gate_flags=str(gate), press_target_gib_s="0.000",
             press_achieved_gib_s="0.0000", co_p50_ns="66.8",
             solo_p50_ns="89.5", delta_p50_ns="-22.7", fwd_per_hop="1.0088",
             holder_late_blocks=str(late), chaX_ins_per_s="29933959",
             chaX_rej_per_ins="0.00228", chaX_occ_per_ins="145.8",
             chaY_ins_per_s="0", sf_hit_per_ins="0.500")
    if schema == "8":
        # the mixture line: both generators, half the bytes each
        r.update(victim_owner="mix", press_site="home", press_hint="RdShared",
                 arena_lines="8192", arena_band_k="0",
                 press_holder_late_blocks="0", dev_ops_per_s="16777662.6",
                 mix_ratio="0.5000", mix_host_gib_s="1.0000",
                 mix_dev_mops="16.7772",
                 press_bytes_per_s_host="1073799280",
                 press_bytes_per_s_dev="1073770405")
        return r
    if schema == "4":
        r["press_owner"] = "home"
    else:
        # the v2 line this fixture stands for: `fwd.dev` on the intraC row
        r.update(victim_owner="dev", press_site="home", press_hint="RdShared",
                 arena_lines="8192", arena_band_k="0",
                 press_holder_late_blocks=str(late), dev_ops_per_s="0")
    return r


def _run_dir(tmp_path, ncells, n_g2, schema="4", bit=None):
    """A synthetic run: `n_g2` of `ncells` carry a cell-void bit (G2 by
    default, or G15 when `bit` names it)."""
    bit = check_sfb.CELL_VOID if bit is None else bit
    d = tmp_path / "sfb_intraC__fwd_home"
    d.mkdir(parents=True)
    rows = [_row(i, gate=(bit if i < n_g2 else 0),
                 late=(1 if i < n_g2 else 0), schema=schema)
            for i in range(ncells)]
    with open(d / "result.csv", "w", newline="") as f:
        w = csv.DictWriter(f, fieldnames=_cols(schema))
        w.writeheader()
        w.writerows(rows)
    with open(d / "manifest.json", "w") as f:
        json.dump({"sample_capture": "on", "samples_dropped": 0,
                   "uncore_pinned": True, "list_purity_min": 1.0,
                   "walk_map": "x", "hammer_cpu": 60, "ring_lines": 8192,
                   "ring_block": 1024, "list_calib_s": 2.2}, f)
    return str(d)


def test_a_transient_g2_does_not_fail_the_run(tmp_path):
    """1 cell of 144 -- the 2026-08-23 `fwd.home` line.  It must pass."""
    assert check_sfb.check_one(_run_dir(tmp_path, 144, 1)) == 0


def test_starvation_still_fails_the_run(tmp_path):
    """48 of 144 -- the 2026-08-22 `alloc.home` line.  It must fail."""
    assert check_sfb.check_one(_run_dir(tmp_path, 144, 48)) == 1


def test_the_cap_is_a_rate_not_a_count(tmp_path):
    """Exactly at the cap passes; one cell past it fails.

    Same fraction, different run sizes: a rule written as "N cells" would
    disagree with itself between a 144-cell line and a 40-cell one.
    """
    cap = int(check_sfb.G2_MAX_FRAC * 144)          # 7
    assert check_sfb.check_one(_run_dir(tmp_path / "a", 144, cap)) == 0
    assert check_sfb.check_one(_run_dir(tmp_path / "b", 144, cap + 1)) == 1
    small = int(check_sfb.G2_MAX_FRAC * 40)         # 2
    assert check_sfb.check_one(_run_dir(tmp_path / "c", 40, small)) == 0
    assert check_sfb.check_one(_run_dir(tmp_path / "d", 40, small + 1)) == 1


def test_g2_is_the_only_bit_that_is_forgiven_by_rate(tmp_path):
    """G8 and G10 also drop a cell in extract_sfb.py, and they must NOT get
    this treatment: a control that moved or a pressure that did not
    concentrate is systematic -- one such cell means the rung is void."""
    for bit in (0x080000, 0x200000, 0x000200, 0x000008):
        d = tmp_path / ("b%x" % bit)
        d.mkdir()
        rows = [_row(i, gate=(bit if i == 0 else 0)) for i in range(144)]
        with open(d / "result.csv", "w", newline="") as f:
            w = csv.DictWriter(f, fieldnames=COLS)
            w.writeheader()
            w.writerows(rows)
        assert check_sfb.check_one(str(d)) == 1, "0x%x must stay fatal" % bit


def test_the_python_and_c_constants_agree():
    """check_sfb.py and the probe must use the same bit and the same cap; a
    campaign that stopped where the checker passed (or the reverse) would be
    read as a machine problem for hours."""
    hdr = os.path.join(_HERE, "..", "..", "..", "src", "experiments",
                       "home_interference", "hi_sfb.h")
    text = open(hdr).read()
    # The void set is one #define holding BOTH holder-late gates (ds §5.3 G2
    # and G15).  Match on its members rather than on the whole line: the file
    # may wrap it, and the claim being pinned is which bits are in it.
    void = [l for l in text.splitlines()
            if l.startswith("#define HI_SFB_GATE_CELL_VOID")]
    assert len(void) == 1
    assert "HI_GATE_HOLDER_LATE" in void[0]
    assert "HI_SFB_GATE_PRESS_HOLDER" in void[0]
    frac = [l for l in text.splitlines() if "HI_SFB_G2_MAX_FRAC" in l
            and l.startswith("#define")]
    assert len(frac) == 1
    assert float(frac[0].split()[-1]) == check_sfb.G2_MAX_FRAC
    ph = [l for l in text.splitlines()
          if l.startswith("#define HI_SFB_GATE_PRESS_HOLDER")]
    assert len(ph) == 1
    assert int(ph[0].split()[2], 16) == check_sfb.CELL_VOID_PRESS_HOLDER
    # 0x400 is HI_GATE_HOLDER_LATE in hi_plan.h; check_sfb spells it out.
    plan = open(os.path.join(os.path.dirname(hdr), "hi_plan.h")).read()
    assert "#define HI_GATE_HOLDER_LATE    0x400" in plan
    assert check_sfb.CELL_VOID == 0x400
    assert check_sfb.CELL_VOID_PRESS_HOLDER == 0x1000000
    assert check_sfb.VOID_BY_RATE == 0x400 | 0x1000000


def test_a_schema_5_run_is_read(tmp_path):
    """ds §7: v2 runs are schema 5 and their axis column is `victim_owner`.
    A tool that only knew schema 4 would KeyError on the first v2 run of the
    campaign, after the run had already been paid for."""
    assert check_sfb.check_one(_run_dir(tmp_path, 144, 1, schema="5")) == 0


def test_schema_3_is_still_refused(tmp_path):
    """Widening to 4-or-5 must not widen to anything: a schema-3 ldir run has
    different columns and different gates, and reading it here would print a
    gate table about the wrong experiment."""
    d = tmp_path / "old"
    d.mkdir()
    rows = [_row(0)]
    rows[0]["schema_version"] = "3"
    with open(d / "result.csv", "w", newline="") as f:
        w = csv.DictWriter(f, fieldnames=COLS)
        w.writeheader()
        w.writerows(rows)
    assert check_sfb.check_one(str(d)) == 1


def test_g15_is_forgiven_by_rate_exactly_like_g2(tmp_path):
    """ds §5.3 G15 is G2's rule on the `fwd.dev` pressure holder, so it gets
    G2's response and the SAME cap -- not a stricter one because the pool is
    newer, and not a laxer one because the device is harder to feed."""
    bit = check_sfb.CELL_VOID_PRESS_HOLDER
    cap = int(check_sfb.G2_MAX_FRAC * 144)          # 7
    assert check_sfb.check_one(
        _run_dir(tmp_path / "a", 144, cap, schema="5", bit=bit)) == 0
    assert check_sfb.check_one(
        _run_dir(tmp_path / "b", 144, cap + 1, schema="5", bit=bit)) == 1


# ---- the MIXTURE line (mixture-line ds §5.2, §7) --------------------------
def test_a_schema_8_mixture_run_is_read(tmp_path):
    """A mixture run is schema 8.  A checker that only knew 4-7 would refuse
    the whole campaign AFTER it had been paid for, which is the same failure
    the schema-5 test above exists for."""
    assert check_sfb.check_one(_run_dir(tmp_path, 144, 1, schema="8")) == 0


def test_the_mixture_gate_bit_matches_the_probe():
    """G-M1/G-M2 share one bit and the two sides must spell it the same way:
    a campaign that stopped where the checker passed reads as a machine
    problem for hours."""
    hdr = os.path.join(_HERE, "..", "..", "..", "src", "experiments",
                       "home_interference", "hi_sfb.h")
    text = open(hdr).read()
    line = [l for l in text.splitlines()
            if l.startswith("#define HI_SFB_GATE_MIX_RATE")]
    assert len(line) == 1
    bit = int(line[0].split()[2], 16)
    named = [b for b, _, _ in check_sfb.GATES if b == bit]
    assert named, "hi_sfb.h has a gate bit check_sfb.py would print as raw hex"
    # ...and it is NOT forgiven and NOT voided by rate: a cell whose x is not
    # the x it claims is systematic, so it stops the run.
    assert not (bit & check_sfb.FORGIVEN)
    assert not (bit & check_sfb.VOID_BY_RATE)


def test_the_mixture_delivery_table_survives_a_missing_device_half(tmp_path):
    """The parked rung leaves press_bytes_per_s_dev EMPTY on purpose (the
    device was never armed, which is a different claim from "it ran and
    delivered nothing").  The table must print a dash there rather than
    dividing by it."""
    d = tmp_path / "sfb_intraC__alloc_mix"
    d.mkdir(parents=True)
    r = _row(0, schema="8")
    r.update(mix_host_gib_s="0.0000", mix_dev_mops="0.0000",
             press_bytes_per_s_host="0", press_bytes_per_s_dev="",
             dev_ops_per_s="")
    with open(d / "result.csv", "w", newline="") as f:
        w = csv.DictWriter(f, fieldnames=COLS8)
        w.writeheader()
        w.writerows([r])
    with open(d / "manifest.json", "w") as f:
        json.dump({"sample_capture": "on", "samples_dropped": 0,
                   "uncore_pinned": True, "list_purity_min": 1.0,
                   "walk_map": "x", "hammer_cpu": 60, "ring_lines": 8192,
                   "ring_block": 1024, "list_calib_s": 2.2}, f)
    assert check_sfb.check_one(str(d)) == 0
