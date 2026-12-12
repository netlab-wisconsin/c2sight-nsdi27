"""Pin `dram_rw_bwlat`'s frozen 107-column CSV schema, from the C source only.

This experiment is `dram_bwlat` PLUS ONE AXIS. Its header is therefore not one
literal: `RW_CSV_HEADER` (rw_plan.h) is a ten-column identity block, then
`DB_CSV_HEADER` (db_plan.h) EMBEDDED verbatim, then six added columns. The test
expands the macro the way the preprocessor would, so a column added on either
side of the seam is caught here instead of shifting every later field of a CSV
that still parses and still looks plausible.

Two version numbers live in one row and must never be read as one:
  `rw_schema_version` (RW_SCHEMA_VERSION, 4) -- THIS experiment's schema;
  `schema_version`    (db_plan's own block version) -- the embedded block's.

The 2026-08-31 withdrawn design (ds section 11) is refused on ABSENCE: its CSVs
carry neither `experiment` nor `rw_schema_version`. Its vocabulary must not
come back into the plan sources either, which is what the forbidden-token test
below is for.

pytest only. No numpy, no matplotlib, and no C is ever compiled or run --
tests/unit must pass on a laptop with a fresh clone (tests/unit/README.md).
"""

import pathlib
import re

import pytest

ROOT = pathlib.Path(__file__).resolve().parents[2]
RW_H = ROOT / "src/experiments/dram_rw_bwlat/rw_plan.h"
RW_C = ROOT / "src/experiments/dram_rw_bwlat/rw_plan.c"
RW_PROBE = ROOT / "src/experiments/dram_rw_bwlat/dram_rw_bwlat_probe.c"
DB_H = ROOT / "src/experiments/dram_bwlat/db_plan.h"
REDUCER = ROOT / "python/experiments/dram_rw_bwlat/reduce_dram_rw_bwlat.py"

# The frozen header, verbatim, in order. This literal IS the contract: the C
# writer, the reducer and every plot script read the same 131 names.
#
# rev 2 (2026-09-01) split the one ambiguous `traffic_dir` into `probe_dir` and
# `pressure_dir`, and added the probe-identity block, the probe-own-CAS
# correction terms, the write-probe evidence bits and the two admissions.
FROZEN = (
    "experiment,rw_schema_version,panel,figure,probe_dir,pressure_dir,line_id,"
    "probe_requester_kind,probe_requester_socket,"
    "probe_opcode_requested,probe_opcode_observed,probe_completion,"
    "probe_seed_state,"
    "pressure_requester_kind,pressure_requester_socket,pressure_opcode,"
    "schema_version,run_id,logical_cell_id,rep,probe_path,requester_kind,"
    "requester_socket,home_socket,imc_rel,imc_box_m,pressure_imc_box,"
    "common_cha_set,probe_cha_vector,pressure_cha_vector,rate_level,"
    "target_dram_gbps,pressure_dram_gbps,pressure_completed_ops,phase_time_ns,"
    "net_dir_lookup,net_hitme_hit,net_imc_cas_rd,net_m2m_reads,solo_before_ns,"
    "loaded_latency_ns,solo_after_ns,solo_interp_ns,delta_latency_ns,"
    "device_cmds,device_bstat,device_dcoh,gate_mask,admitted,reject_reason,"
    "git_sha,host_id,boot_id,mapping_epoch,map_sha,imc_model_id,pass_id,"
    "cell_seq,order_idx,probe_cpu,pressure_cpu_n,probe_opcode,imc_box_d,"
    "cha_set_id,cha_weight_id,probe_pool_id,pressure_pool_id,"
    "pool_window_set_id,rate_level_idx,pressure_target_frac,"
    "pressure_achieved_mops,pressure_cha_leak,pressure_cha_maxdev,"
    "pressure_cha_zero_members,imc_target_share,imc_other_share,probe_samples,"
    "probe_dir_per_op,probe_hit_per_op,probe_cas_per_op,ambient_ns,"
    "ambient_dir_per_s,ambient_hit_per_s,ambient_cas_per_s,witness_blind,"
    "parked_net_gbps,loaded_p25_ns,loaded_p50_ns,loaded_p75_ns,loaded_p95_ns,"
    "loaded_p99_ns,solo_before_p25_ns,solo_before_p75_ns,solo_after_p25_ns,"
    "solo_after_p75_ns,net_imc_cas_wr,net_imc_rpq_inserts,"
    "net_imc_rpq_occupancy,cha_tor_inserts,cha_tor_occupancy,device_resp,"
    "device_cleanup_ok,probe_core_khz,pf_0x1a4,witness_pass,"
    "x_witness,cha_witness,pressure_cha_planned,opposite_gbps,"
    "net_imc_cas_opp,press_group,press_starved,press_wraps,"
    "net_imc_cas_sel_raw,probe_own_cas_sel,probe_own_cas_opp,"
    "probe_state_ok,probe_data_ok,probe_complete_ok,"
    "dev_bstat_aw_fire,dev_bstat_w_fire,dev_bstat_b_fire,dev_barrier_bad,"
    "curve_admitted,pmon_admitted"
).split(",")

# The sixteen columns that identify the file. A reader switches on these before
# it reads anything else.
#
# `panel` is redundant with (figure, probe_dir, pressure_dir) ON PURPOSE: the
# extractor and the plot-time tests facet on ONE string rather than
# re-deriving the same name in eight places, which is how the two ends of a
# figure pipeline stop agreeing.
#
# `probe_opcode_observed` is EMPTY until a capture fills it. It is never
# defaulted to the requested value -- that would make G_PROBE_OPCODE compare a
# string with itself and pass unconditionally.
IDENTITY_HEAD = [
    "experiment", "rw_schema_version", "panel", "figure",
    "probe_dir", "pressure_dir", "line_id",
    "probe_requester_kind", "probe_requester_socket",
    "probe_opcode_requested", "probe_opcode_observed", "probe_completion",
    "probe_seed_state",
    "pressure_requester_kind", "pressure_requester_socket", "pressure_opcode",
]

# The eight columns this experiment appends after the embedded db_plan block.
# `cha_witness` and `pressure_cha_planned` arrived with schema 4, after the
# Phase-0 smoke measured that a full-line NT store owes ~0.001-0.066 in-memory
# directory lookups per op where a cold read owes ~1.00 -- so the write arm's
# per-CHA DIR_LOOKUP census is a census of the ambient, and the placement gates
# have to say which vector they judged.
# `net_imc_cas_sel_raw` / `probe_own_cas_sel` / `probe_own_cas_opp` arrived
# with schema 5: rev 2 can run the probe in the SAME direction as the pressure,
# and a write probe deposits a whole line per sample on the very counter that
# IS the x axis (ds section 5.5). The uncorrected numerator and the amount
# removed are both published so a reader can undo the correction rather than
# having to trust it.
#
# `curve_admitted` and `pmon_admitted` are TWO admissions, not one: a queue
# counter that never opened kills the queue attribution and not the latency
# point, and collapsing them would throw away a good point to save a dead
# counter.
ADDED_TAIL = [
    "x_witness", "cha_witness", "pressure_cha_planned", "opposite_gbps",
    "net_imc_cas_opp", "press_group", "press_starved", "press_wraps",
    "net_imc_cas_sel_raw", "probe_own_cas_sel", "probe_own_cas_opp",
    "probe_state_ok", "probe_data_ok", "probe_complete_ok",
    "dev_bstat_aw_fire", "dev_bstat_w_fire", "dev_bstat_b_fire",
    "dev_barrier_bad", "curve_admitted", "pmon_admitted",
]

# ds section 11: the withdrawn 2026-08-31 design's vocabulary. None of it may
# reach a string literal in the plan sources, because a literal is what would
# reach a CSV cell, a CLI token or a figure legend.
#
# `scatter` is NOT on this list and must not be added: "scatter_read" is this
# experiment's read pressure opcode. That is why the scan below matches WHOLE
# TOKENS -- a substring scan for a future entry could silently outlaw it.
# `WOWrInvF` has LEFT this list, and that is the 2026-09-01 opcode decision
# showing up here. The plan asked for the device write probe to use `WrCur`;
# `WrCur` is a CXL 3.0 opcode and this R-Tile IP is CXL 1.1/2.0, so it is not
# reachable through any hint (doc/fpga_spec.md section 4.7) and no capture can
# ever observe it. The experiment owner approved `WOWrInvF` -- the full-line
# non-allocating write this IP really emits -- as the named fallback, on the
# condition that every artifact says `WOWrInvF` and none says `WrCur`. So
# `WOWrInvF` is now a REQUIRED literal (see the test below) and `WrCur` stays
# forbidden.
#
# `traffic_dir` joins the list: rev 1 used that one name for both direction
# axes, and a row carrying it could be read as either.
FORBIDDEN = [
    "LH-HDM", "RH-HDM", "d_hdm_hb", "imc_placement", "soft_ops",
    "WrCur", "traffic_dir",
]


# ---------------------------------------------------------------- helpers ---

def macro_body(src, name):
    """The continuation-joined body of an object macro.

    Handles both shapes this tree uses: a body that begins on the line after
    the name (RW_CSV_HEADER) and one that begins on the SAME line and then
    continues (RW_G_ALL). An earlier version only matched the first, so a
    five-line RW_G_ALL read as "not found".
    """
    m = re.search(r"^#define\s+" + name + r"[ \t]*((?:[^\n]*\\\n)*[^\n]*)$",
                  src, re.M)
    assert m, f"#define {name} not found"
    return m.group(1)


def macro_int(src, name):
    m = re.search(r"^#define\s+" + name + r"\s+(\d+)\b", src, re.M)
    assert m, f"#define {name} <int> not found"
    return int(m.group(1))


def expand_header():
    """RW_CSV_HEADER as the preprocessor would produce it, split on commas.

    RW_CSV_HEADER embeds the DB_CSV_HEADER macro by name, so the substitution
    has to happen here too -- otherwise the test would pin ten columns and a
    macro name, which is exactly the seam that can drift.
    """
    body = macro_body(RW_H.read_text(), "RW_CSV_HEADER")
    assert "DB_CSV_HEADER" in body, (
        "RW_CSV_HEADER no longer embeds DB_CSV_HEADER; the middle block would "
        "then be a second copy that can drift from db_plan.h"
    )
    body = body.replace("DB_CSV_HEADER",
                        macro_body(DB_H.read_text(), "DB_CSV_HEADER"))
    parts = re.findall(r'"((?:[^"\\]|\\.)*)"', body)
    return "".join(parts).split(",")


def strip_comments(text):
    """Drop /* */ and // comments.

    Order matters: a naive literal scan over un-stripped source pairs the
    closing quote of one string with the opening quote of the next and captures
    the prose in between -- including comments that exist precisely to FORBID a
    word.
    """
    text = re.sub(r"/\*.*?\*/", " ", text, flags=re.S)
    return re.sub(r"//[^\n]*", " ", text)


def string_literals(path):
    return re.findall(r'"((?:[^"\\]|\\.)*)"', strip_comments(path.read_text()))


def has_token(text, token):
    """Whole-token match: `scatter` must not match inside `scatter_read`."""
    return re.search(r"(?<![A-Za-z0-9_])" + re.escape(token)
                     + r"(?![A-Za-z0-9_])", text) is not None


def gate_bits(path, prefix):
    """{name: value} for every #define <prefix>_<NAME> <hex literal>."""
    return {
        n: int(v.rstrip("uU"), 16)
        for n, v in re.findall(
            r"^#define\s+(" + prefix + r"_[A-Z_0-9]+)\s+(0x[0-9a-fA-F]+[uU]?)\b",
            path.read_text(), re.M)
    }


def eval_or_macro(path, name, symbols):
    """Value of a #define built from already-known symbols.

    Handles `|`, `&`, `~` and parentheses, and joins backslash continuations --
    RW_G_ALL spans five lines and RW_G_C_SIDE is a masked-off subset, so an
    OR-only single-line reader would silently return the first line's value.
    Getting that wrong reads as "the gate space shrank", which is exactly the
    drift this file exists to catch.

    Python's ints are arbitrary precision, so `~` yields a negative value --
    which is still correct for `X & ~Y` with X non-negative, the only shape
    these macros use.
    """
    body = macro_body(path.read_text(), name)
    expr = re.sub(r"/\*.*?\*/", " ", body, flags=re.S)

    for term in set(re.findall(r"[A-Za-z_][A-Za-z0-9_]*", expr)):
        assert term in symbols, f"{name} refers to unknown symbol {term}"

    def sub(m):
        return str(symbols[m.group(0)])

    expr = re.sub(r"[A-Za-z_][A-Za-z0-9_]*", sub, expr)
    expr = re.sub(r"(0x[0-9a-fA-F]+)[uU]", r"\1", expr)
    expr = expr.replace("\\", " ")   # line continuations
    assert re.fullmatch(r"[0-9a-fA-FxX|&~()\s]+", expr), (
        f"{name} uses an operator this evaluator does not know: {expr!r}"
    )
    return eval(expr)  # noqa: S307 -- the fullmatch above is the guard


# ------------------------------------------------------------------ tests ---

def test_header_width_matches_the_declared_column_count():
    """RW_CSV_NCOL is three constants added up; all four must agree."""
    rw = RW_H.read_text()
    nadd_head = macro_int(rw, "RW_CSV_NADD_HEAD")
    nadd_tail = macro_int(rw, "RW_CSV_NADD_TAIL")
    db_ncol = macro_int(DB_H.read_text(), "DB_CSV_NCOL")
    assert re.search(
        r"^#define\s+RW_CSV_NCOL\s+\(RW_CSV_NADD_HEAD\s*\+\s*DB_CSV_NCOL\s*\+"
        r"\s*RW_CSV_NADD_TAIL\)", rw, re.M), (
        "RW_CSV_NCOL must stay the SUM of the three parts; a hard-coded number "
        "stops tracking db_plan.h"
    )
    ncol = nadd_head + db_ncol + nadd_tail
    cols = expand_header()
    assert len(cols) == ncol, (
        f"RW_CSV_HEADER expands to {len(cols)} columns but RW_CSV_NCOL is "
        f"{ncol} ({nadd_head} + {db_ncol} + {nadd_tail})"
    )
    assert ncol == 125, f"the frozen schema is 125 columns wide, not {ncol}"


def test_header_is_the_frozen_125_columns_verbatim():
    cols = expand_header()
    assert cols == FROZEN, (
        "the expanded C header drifted from the frozen schema.\n"
        f"missing: {[c for c in FROZEN if c not in cols]}\n"
        f"extra:   {[c for c in cols if c not in FROZEN]}"
    )


def test_identity_block_opens_the_header_in_order():
    """A reader must be able to identify the file from its first ten columns."""
    cols = expand_header()
    assert cols[:len(IDENTITY_HEAD)] == IDENTITY_HEAD, (
        "the header must open with the identity block, in order.\n"
        f"got  {cols[:len(IDENTITY_HEAD)]}\nwant {IDENTITY_HEAD}"
    )


def test_added_columns_close_the_header_in_order():
    cols = expand_header()
    assert cols[-len(ADDED_TAIL):] == ADDED_TAIL, (
        "this experiment's six added columns must close the header, in order.\n"
        f"got  {cols[-len(ADDED_TAIL):]}\nwant {ADDED_TAIL}"
    )


def test_the_embedded_db_block_sits_between_them_verbatim():
    """The seam: db_plan's block sits whole between the two added blocks.

    This re-reads db_plan.h, so it does NOT pin db_plan's own content -- the
    frozen list above does that, and test_dram_bwlat_csv_schema.py owns the
    predecessor. What it catches is a column inserted into, or leaking out of,
    the identity block or the tail while the widths still add up.
    """
    cols = expand_header()
    db_cols = "".join(
        re.findall(r'"((?:[^"\\]|\\.)*)"',
                   macro_body(DB_H.read_text(), "DB_CSV_HEADER"))).split(",")
    middle = cols[len(IDENTITY_HEAD):len(cols) - len(ADDED_TAIL)]
    assert middle == db_cols, (
        "the embedded db_plan block is not verbatim; a column was added, "
        "dropped or reordered at the seam"
    )


def test_the_two_version_columns_are_distinct():
    """`rw_schema_version` and `schema_version` are different numbers."""
    cols = expand_header()
    assert "rw_schema_version" in cols, "this experiment's version column"
    assert "schema_version" in cols, "db_plan's embedded block version column"
    assert cols.index("rw_schema_version") < cols.index("schema_version"), (
        "the identity block's rw_schema_version must precede the embedded "
        "block's schema_version"
    )


def test_no_empty_or_duplicate_column_name():
    cols = expand_header()
    assert all(c for c in cols), "a column name is empty"
    dupes = sorted({c for c in cols if cols.count(c) > 1})
    assert not dupes, f"duplicated column names: {dupes}"


def test_schema_version_and_experiment_id_are_pinned():
    """Both are a deliberate bump, never an edit.

    `experiment` changes when the DESIGN changes; `rw_schema_version` changes
    when a column is added or moved. Changing either without updating this test
    is how a reducer silently accepts a file it should refuse.
    """
    src = RW_H.read_text()
    assert re.search(r"^#define\s+RW_SCHEMA_VERSION\s+5\b", src, re.M), (
        "RW_SCHEMA_VERSION is not 5 -- a bump needs this test updated "
        "deliberately, together with the reducer's accepted-version check"
    )
    # THE ID MOVED WITH THE DESIGN, v3 -> v4, and not only the schema number.
    # A schema bump alone would let a reducer accept a v3 row and invent
    # `probe_dir = read` for it -- true of the data, and wrong for the panel,
    # because rev 1 took its x with no probe-own-CAS correction (ds 5.5) and a
    # different pass set.
    assert re.search(
        r'^#define\s+RW_EXPERIMENT_ID\s+"dram_rw_bwlat\.p24\.v4"', src, re.M), (
        'RW_EXPERIMENT_ID is not "dram_rw_bwlat.p24.v4" -- a change here is a '
        "new design, and needs this test updated deliberately"
    )


def test_the_withdrawn_designs_vocabulary_is_gone():
    """ds section 11: none of it may reach a string literal in the plan.

    The NAMES may appear in comments -- several comments exist precisely to
    forbid them. What must never appear is a literal.
    """
    # A literal that IS the name, standing alone, is how a gate REFUSES it --
    # rw_extra_gates() greps the requested and observed opcodes for "WrCur"
    # precisely so a hand-written literal elsewhere cannot slip through. The
    # scan below therefore exempts a bare exact match and still catches the
    # thing it is for: a forbidden token used as a value, a column name or a
    # legend entry ("WrCur", say, inside "probe_opcode=WrCur").
    for path in (RW_H, RW_C):
        offenders = sorted({
            f"{tok} in {lit!r}"
            for lit in string_literals(path)
            for tok in FORBIDDEN
            if has_token(lit, tok) and lit != tok
        })
        assert offenders == [], (
            f"the withdrawn design's vocabulary reaches a literal in "
            f"{path.name}: {offenders}"
        )


def test_the_read_pressure_opcode_is_still_scatter_read():
    """The positive control for the whole-token scan above.

    "scatter_read" contains no forbidden token and must survive. If a future
    edit adds a bare "scatter" to FORBIDDEN, this test is what fails.
    """
    assert "scatter_read" in string_literals(RW_C), (
        "the read pressure opcode literal is missing from rw_plan.c"
    )
    assert "nt_store" in string_literals(RW_C), (
        "the write pressure opcode literal is missing from rw_plan.c"
    )


def test_the_device_write_opcode_is_wowrinvf_and_never_wrcur():
    """The 2026-09-01 opcode decision, asserted in both directions.

    The extension plan asked for `WrCur`. It is a CXL 3.0 D2H opcode and this
    R-Tile IP is CXL 1.1/2.0, so the DCOH cannot emit it through any hint
    (doc/fpga_spec.md section 4.7 lists it under "not reachable") and no
    capture can ever observe it. The experiment owner approved `WOWrInvF` --
    the full-line non-allocating write this IP really emits -- as the named
    fallback, on the condition that every artifact says so.

    So this asserts a POSITIVE and a NEGATIVE: the real opcode is present as a
    literal, and the unreachable one is absent from every plan source. The
    FORBIDDEN scan above covers the negative half for rw_plan.{h,c}; this adds
    the probe, where the CLI could otherwise introduce it.
    """
    assert "WOWrInvF" in string_literals(RW_C), (
        "the device write probe's opcode literal is missing from rw_plan.c"
    )
    for path in (RW_H, RW_C, RW_PROBE):
        # Two uses are legitimate and both REJECT the name rather than emit it:
        # the gate's belt-and-braces strstr() takes the bare literal, and the
        # probe's CLI refusal message explains why --opcode-observed
        # devwrite=WrCur is impossible on this IP. Anything else -- the name
        # embedded in a value, a column or a legend -- is what this catches.
        # WHAT THIS IS ACTUALLY FOR: a forbidden opcode reaching a CSV cell, a
        # CLI token or a figure legend. Those are single words. Prose -- a
        # refusal message, a test assertion, a comment turned into a string --
        # contains spaces and cannot be any of the three, so it is exempt. The
        # bare literal "WrCur" is exempt too: that is the gate's own strstr()
        # guard, which exists to REJECT the name.
        offenders = [
            lit for lit in string_literals(path)
            if "WrCur" in lit and lit != "WrCur" and " " not in lit
        ]
        assert offenders == [], (
            f"{path.name} carries a WrCur literal that could reach a value, a "
            f"column or a legend: {offenders}"
        )


# The eleven bits rev 2 adds on top of db_plan's eleven. Two came with rev 1;
# the seven probe gates and G_PMON_AVAIL came with rev 2 -- rev 2 is the first
# version whose probe can be a WRITE, and therefore the first in which "did the
# operation I claim to have timed actually happen?" has a non-trivial answer.
# The last two are the reducer's.
RW_GATES = [
    "RW_G_TOPOLOGY", "RW_G_MEDIA_DIR",
    "RW_G_PROBE_DIR", "RW_G_PROBE_OPCODE", "RW_G_PROBE_MEDIA",
    "RW_G_PROBE_STATE", "RW_G_PROBE_DATA", "RW_G_PROBE_COMPLETE",
    "RW_G_PMON_AVAIL",
    "RW_G_QUEUE_CLASS", "RW_G_PMON_PASS_MATCH",
]

# Judged by the reducer, never by one binary run: each compares a cell against
# OTHER cells (the two arms of a pair, or the passes of one logical cell).
RW_REDUCER_ONLY = ["RW_G_QUEUE_CLASS", "RW_G_PMON_PASS_MATCH"]


def test_the_added_gate_bits_do_not_collide_with_db_plans_eleven():
    db = gate_bits(DB_H, "DB_G")
    rw = gate_bits(RW_H, "RW_G")
    db_all = db.pop("DB_G_ALL", None)
    assert db_all is not None, "DB_G_ALL not found in db_plan.h"
    assert len(db) == 11, f"db_plan.h no longer has eleven gate bits: {sorted(db)}"

    seen = 0
    for name in RW_GATES:
        assert name in rw, f"{name} not found in rw_plan.h"
        bit = rw[name]
        assert bit & db_all == 0, (
            f"{name} = {hex(bit)} collides with DB_G_ALL = {hex(db_all)}; the "
            "two gate spaces share one gate_mask column"
        )
        assert bit not in db.values(), f"{name} reuses a db_plan bit value"
        assert bit & (bit - 1) == 0, f"{name} = {hex(bit)} is not a single bit"
        assert bit & seen == 0, f"{name} = {hex(bit)} duplicates an earlier bit"
        seen |= bit

    symbols = dict(db, DB_G_ALL=db_all, **rw)
    rw_all = eval_or_macro(RW_H, "RW_G_ALL", symbols)
    want = db_all | seen
    assert rw_all == want, (
        f"RW_G_ALL is {hex(rw_all)}, expected DB_G_ALL | (the eleven added "
        f"bits) = {hex(want)}"
    )
    assert want == 0x3FFFFF, f"G_ALL is {hex(want)}, the ds says 0x3fffff"

    # RW_G_C_SIDE is RW_G_ALL minus every gate that compares two cells.
    c_side = eval_or_macro(RW_H, "RW_G_C_SIDE", dict(symbols, RW_G_ALL=rw_all))
    for name in RW_REDUCER_ONLY + ["DB_G_CHA_MATCH", "DB_G_PASS_MATCH"]:
        bit = symbols[name]
        assert c_side & bit == 0, (
            f"{name} is inside RW_G_C_SIDE; a single binary run cannot judge a "
            "comparison against other cells"
        )

    # A DEAD QUEUE COUNTER MUST NOT KILL THE LATENCY POINT. RW_G_CURVE is the
    # subset that decides whether a point may be drawn, and G_PMON_AVAIL is
    # deliberately outside it: an unavailable counter costs the queue
    # attribution, never the curve (ds section 8).
    curve = eval_or_macro(RW_H, "RW_G_CURVE",
                          dict(symbols, RW_G_ALL=rw_all, RW_G_C_SIDE=c_side))
    assert curve & rw["RW_G_PMON_AVAIL"] == 0, (
        "RW_G_CURVE includes G_PMON_AVAIL; a queue counter that never opened "
        "would then reject a perfectly good latency point"
    )
    assert curve & rw["RW_G_PROBE_OPCODE"] != 0, (
        "RW_G_CURVE must still include G_PROBE_OPCODE -- a point whose opcode "
        "was never confirmed may not be drawn"
    )


def test_the_c_side_never_sets_the_two_reducer_only_gates():
    """G_CHA_MATCH and G_PASS_MATCH compare two DIFFERENT cells.

    One binary run sees one cell, so it cannot judge either. If the C side ever
    sets one, a cell would be rejected for a comparison that was never made --
    and the reducer's own verdict would be overwritten.
    """
    for path in (RW_C, RW_PROBE):
        code = strip_comments(path.read_text())
        for gate in ("DB_G_CHA_MATCH", "DB_G_PASS_MATCH"):
            assert not has_token(code, gate), (
                f"{path.name} references {gate} outside a comment; it is the "
                "reducer's gate, never the C side's"
            )


@pytest.mark.skipif(not REDUCER.exists(), reason="reducer not written yet")
def test_reducer_identity_matches_the_c_constants():
    """The reducer refuses a foreign file on these two constants.

    If either drifts from the C side, the reducer either refuses every file
    this binary writes, or accepts the withdrawn design's.
    """
    src = REDUCER.read_text()
    rw = RW_H.read_text()
    m = re.search(r'^EXPERIMENT_ID\s*=\s*"([^"]+)"', src, re.M)
    assert m, "reduce_dram_rw_bwlat.py must name the experiment it accepts"
    c_id = re.search(r'^#define\s+RW_EXPERIMENT_ID\s+"([^"]+)"', rw, re.M).group(1)
    assert m.group(1) == c_id, (
        f"the reducer accepts {m.group(1)!r} but the C side writes {c_id!r}"
    )
    m = re.search(r"^RW_SCHEMA_MIN\s*=\s*(\d+)", src, re.M)
    assert m, "reduce_dram_rw_bwlat.py must name the minimum schema it accepts"
    c_ver = macro_int(rw, "RW_SCHEMA_VERSION")
    assert int(m.group(1)) == c_ver, (
        f"the reducer's RW_SCHEMA_MIN is {m.group(1)} but the C side writes "
        f"rw_schema_version {c_ver}"
    )


@pytest.mark.skipif(not REDUCER.exists(), reason="reducer not written yet")
def test_reducer_gate_table_mirrors_the_c_bits():
    """One gate_mask column, two headers that define its bits.

    The reducer prints a bit's NAME in reject_reason, so a table that is one
    bit off renames every rejection after it.
    """
    c_bits = {}
    for path, prefix in ((DB_H, "DB_G"), (RW_H, "RW_G")):
        for name, value in gate_bits(path, prefix).items():
            if name.endswith("_ALL"):
                continue
            c_bits[value] = name.split("_", 1)[1]      # DB_G_PATH -> G_PATH
    py_bits = {
        int(v, 16): n
        for v, n in re.findall(r'\((0x[0-9a-fA-F]+),\s*"(G_[A-Z_]+)"\)',
                               REDUCER.read_text())
    }
    assert py_bits, "reduce_dram_rw_bwlat.py must expose a GATES table"
    assert set(c_bits) == set(py_bits), (
        f"gate bit values differ: C has {sorted(map(hex, c_bits))}, "
        f"the reducer has {sorted(map(hex, py_bits))}"
    )
    for bit, cname in c_bits.items():
        assert py_bits[bit] == cname, (
            f"bit {hex(bit)} is {cname} in C and {py_bits[bit]} in the reducer"
        )


@pytest.mark.skipif(not REDUCER.exists(), reason="reducer not written yet")
def test_reducer_mirrors_the_c_header_exactly():
    """When the reducer names the frozen header, it must name the same one.

    A column the C side writes and the reducer reads one position over is the
    same silent shift, one file further downstream. The reducer may instead
    read by column NAME (csv.DictReader), in which case there is no list to
    compare and this test steps aside -- the identity and gate tests above are
    what pin it then.
    """
    src = REDUCER.read_text()
    m = re.search(r"^(?:COLUMNS|CSV_COLUMNS|HEADER|CSV_HEADER)\s*=\s*"
                  r"[\[(](.*?)[\])]", src, re.S | re.M)
    if m is None:
        pytest.skip("the reducer reads by column name and freezes no header list")
    lits = [a or b for a, b in
            re.findall(r'"([^"]*)"|\'([^\']*)\'', m.group(1))]
    # Two shapes are both fine: one literal per column name, or one comma-
    # joined literal (possibly wrapped across lines) that the reducer split()s.
    py_cols = ("".join(lits).split(",") if any("," in s for s in lits)
               else lits)
    cols = expand_header()
    assert py_cols == cols, (
        "the Python reducer's frozen header drifted from the C header.\n"
        f"C has {len(cols)} columns, py has {len(py_cols)}\n"
        f"missing in py: {[c for c in cols if c not in py_cols]}\n"
        f"extra in py:   {[c for c in py_cols if c not in cols]}"
    )
