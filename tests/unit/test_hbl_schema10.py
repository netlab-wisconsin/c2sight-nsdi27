"""
File: tests/unit/test_hbl_schema10.py
Author: Peichen Guo
Description:
    host_bw_lat_probe's result.csv SCHEMA 10 -- the queue-chain census's
    appended columns (design spec doc/specs/2026-09-04-selfload-queue-chain
    -ds.zh.md section 7.2).

    TWO THINGS ARE PINNED HERE, and they fail in different ways.

    1. APPEND-ONLY.  Schema 9's columns must come back byte for byte, in the
       same order, with schema 10's block strictly after them.  A column
       INSERTED rather than appended does not break the build and does not
       break the probe's own width check -- every row still has the right
       number of fields.  It silently relabels every column after the
       insertion point in every CSV a schema-9 reducer opens.

    2. THE ROW IS AS WIDE AS THE HEADER.  The probe builds a row in three
       snprintf buffers and checks the joined width against the header ONCE
       per run, at run time, under root.  That check writes a warning and
       emits the malformed row anyway (it is not a refusal), so a mismatch
       reaches the CSV.  This test does the same count statically, from the
       source, so it fails on a laptop at commit time instead of on the rig
       after a 1.5-hour campaign.

    NO ROOT, NO FPGA, NO COUNTERS.  Everything here reads the C source.
"""
import os
import re

import pytest

REPO = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
PROBE_C = os.path.join(REPO, "src/experiments/host_bw_lat/host_bw_lat_probe.c")

# The schema-9 header, frozen 2026-09-03.  Written out rather than imported
# from test_selfload_ladder.py on purpose: that module reassembles the list
# from the SAME source file this test is checking, so importing it would let
# one edit move both sides together -- which is the one failure this test
# exists to catch.  (bw_pmon_group_test.c duplicates bw_pmon.c's umask shift
# for the same reason and says so.)
SCHEMA9_TAIL = [
    "ladder_mode", "press_threads_active", "press_cpus_active",
    "probe_op", "probe_fence", "probe_frame_ns", "probe_lines", "probe_gib_s",
    "achieved_total_gib_s", "lat_p25_ns", "lat_p75_ns", "hist_samples",
    "raw_decimate_k", "probe_cha", "probe_cha_home", "family_m",
    "family_lines", "po_press_lines",
    "x_s0_co", "x_s1_co", "x_s2_co", "x_s3_co",
    "x_s0_po", "x_s1_po", "x_s2_po", "x_s3_po",
    "ctl_mean_s0_co", "ctl_mean_s1_co", "ctl_mean_s2_co", "ctl_mean_s3_co",
    "ctl_sd_s0_co", "ctl_sd_s1_co", "ctl_sd_s2_co", "ctl_sd_s3_co",
    "ctl_mean_s0_po", "ctl_mean_s1_po", "ctl_mean_s2_po", "ctl_mean_s3_po",
    "xh_s0_co", "xh_s1_co", "xh_s2_co", "xh_s3_co",
    "xh_s0_po", "xh_s1_po", "xh_s2_po", "xh_s3_po",
    "ctlh_mean_s0_co", "ctlh_mean_s1_co", "ctlh_mean_s2_co", "ctlh_mean_s3_co",
    "own_s0", "own_s1", "own_s2", "own_s3",
]

# Schema 10's block, in the order ds section 7.2 gives it.  33 columns.
SCHEMA10 = [
    "m2m_set", "m2m_s0", "m2m_s1", "m2m_s2", "m2m_s3", "m2m_mux_frac",
    "upi_set", "upi_r0", "upi_r1", "upi_r2", "upi_r3",
    "upi_h0", "upi_h1", "upi_h2", "upi_h3", "upi_mux_frac",
    "vcore_set", "press_set", "press_ncpu",
    "press_c0", "press_c1", "press_c2", "press_c3",
    "press_po_c0", "press_po_c1", "press_po_c2", "press_po_c3",
    "cms_tile_x_s0", "cms_tile_x_s1", "cms_tile_x_s2", "cms_tile_x_s3",
    "burst_k", "burst_count",
]


def _strip_block_comments(src):
    return re.sub(r"/\*.*?\*/", " ", src, flags=re.S)


@pytest.fixture(scope="module")
def src():
    return open(PROBE_C).read()


@pytest.fixture(scope="module")
def header(src):
    """HBL_CSV_HEADER, reassembled from the source.

    Block comments are stripped FIRST: the macro carries several, they span
    lines without the backslash the splicer needs, and they quote phrases that
    would otherwise be read as column names."""
    lines = _strip_block_comments(src).splitlines()
    i = next(k for k, ln in enumerate(lines)
             if ln.startswith("#define HBL_CSV_HEADER"))
    body = []
    while i < len(lines):
        body.append(lines[i])
        if not lines[i].rstrip().endswith("\\"):
            break
        i += 1
    out = []
    for ln in body:
        out += re.findall(r'"([^"]*)"', ln)
    return "".join(out).split(",")


# ------------------------------------------------------------ append-only

def test_schema_nine_block_is_intact_and_contiguous(header):
    """Schema 9's 55 columns, in order, ending at own_s3."""
    i = header.index("ladder_mode")
    assert header[i:i + len(SCHEMA9_TAIL)] == SCHEMA9_TAIL
    assert header[i - 1] == "press_seed_lines"      # schema 8's last column


def test_schema_ten_appends_and_nothing_else(header):
    j = header.index("own_s3")
    assert header[j + 1:j + 1 + len(SCHEMA10)] == SCHEMA10, \
        "schema 10 must APPEND, not insert"
    # Schema 11 (rsf_bwlat, 2026-09-05) appends after burst_count; its block
    # is pinned by tests/unit/test_rsf_bwlat.py.  Here: it starts where 10 ends.
    assert header[j + 1 + len(SCHEMA10)] == "mem_kind"
    assert len(header) == len(set(header)), "a column name is repeated"


def test_the_version_number_moved_with_the_columns(src):
    # 10 -> 11 on 2026-09-05 (rsf_bwlat, append-only), 11 -> 12 the same day
    # (ntw_nail's peer columns, append-only; tests/unit/test_ntw_nail.py pins
    # that block).
    assert "12, e->run_id, rep," in src
    assert "11, e->run_id, rep," not in src
    assert "10, e->run_id, rep," not in src
    assert "9, e->run_id, rep," not in src


# ---------------------------------------------- the row is header-wide

# A run of adjacent string literals, with the inttypes.h PRI* macros that sit
# between them.  Those macros carry no comma, so they change no field count --
# but a regex that does not allow them stops at the first one and silently
# reads a truncated format string, which would make this test pass on a row
# that is too narrow.
_STRRUN = r'(?:\s*(?:"(?:[^"\\]|\\.)*"|PRI[a-zA-Z]+\d*)\s*)+'


def _fields_in_format(fmt):
    """How many CSV fields one snprintf format string contributes.

    A format is a run of literal commas and conversions.  Counting commas is
    enough EXCEPT for the %s conversions that splice in a pre-built block of
    several fields -- those are counted by the caller, which knows how many
    fields each block holds."""
    return fmt.count(",")


def test_every_spliced_block_has_the_same_width_on_both_branches(src):
    """The bug the width test above could not see, and did not.

    Each of row3's blocks is spliced in at a single %s, so the block's own
    commas ARE its field separators.  The populated branch builds "a,b,c,d,"
    and strips the trailing comma -> four fields; the EMPTY branch writes the
    commas by hand, and on the first live run all four wrote ",,,," -- five
    fields.  The row came out 164 fields against a 160-field header and every
    column from `vcore_set` on was shifted.

    test_row_width_equals_header_width cannot catch this: it counts the format
    string plus a FIXED width per splice, so it only ever describes the
    populated branch.  This one reads the empty branch's literal."""
    body = _strip_block_comments(src)
    # pcb / pcc keep the whole-block form: populated builds "a,b,c,d," and the
    # trailing comma is stripped, empty writes the three separators by hand.
    for name in ("pcb", "pcc"):
        m = re.search(r'else snprintf\(%s, sizeof\(%s\), "([,]*)"\);' % (name, name),
                      body)
        assert m, "the empty branch of %s moved" % name
        assert m.group(1) == ",,,", (
            "%s writes %d fields when empty, the populated branch writes 4"
            % (name, len(m.group(1)) + 1))
    # urb / uhb are PER SLOT, because a set that programs two events must
    # leave slots 2 and 3 empty rather than write the snapshot's zeros -- a
    # zero there reads as "this queue took no inserts", which is a finding ds
    # section 6 items 8 and 9 are looking for.  Each slot contributes exactly
    # one field either way.
    for name in ("urb", "uhb"):
        m = re.search(r'for \(int q = 0; q < 4; q\+\+\) \{\s*'
                      r'if \(q < n\w+ && w0\.\w+_ok && w1\.\w+_ok\)\s*'
                      r'o \+= \(size_t\)snprintf\(%s \+ o, sizeof\(%s\) - o, "%%llu,",'
                      % (name, name), body)
        assert m, "the per-slot form of %s moved" % name
        m2 = re.search(r'else o \+= \(size_t\)snprintf\(%s \+ o, sizeof\(%s\) - o, "([,]*)"\);'
                       % (name, name), body)
        assert m2 and m2.group(1) == ",", (
            "%s's empty slot must contribute exactly one field" % name)
    # m2mb is FIVE fields -- four slots plus the mux, which is appended AFTER
    # the block, so its empty literal is four commas and o must advance past
    # them or the mux would overwrite the first one.
    m = re.search(r'else o \+= \(size_t\)snprintf\(m2mb, sizeof\(m2mb\), "([,]*)"\);',
                  body)
    assert m and m.group(1) == ",,,,", "m2mb's empty branch is not four commas"
    # xtb is four fields and has always been three commas.
    m = re.search(r'else snprintf\(xtb, sizeof\(xtb\), "([,]*)"\);', body)
    assert m and m.group(1) == ",,,", "xtb's empty branch is not three commas"
    # And the populated branches all strip their trailing comma.
    for name in ("urb", "uhb", "pcb", "pcc", "xtb"):
        assert ("if (o && %s[o - 1] == ',') %s[o - 1] = '\\0';" % (name, name)) in body, name


def test_row_width_equals_header_width(header, src):
    """The three row buffers, added up, are exactly as wide as the header.

    The probe checks this at run time and only WARNS on a mismatch -- it
    writes the malformed row anyway (see the `csv_schema_mismatch` path), so
    the run produces a CSV whose columns are shifted from some point on.  That
    check also needs root and a rig.  This one needs neither.

    The count is built the way the row is: the literal commas of each format
    string, plus the fields each spliced sub-buffer contributes.  Those
    splices are listed explicitly rather than parsed, because their widths are
    part of the schema contract and a silent change to one is exactly the bug
    this test is for."""
    body = _strip_block_comments(src)

    # row -- schema 8, one format string ending at the press_seed_lines conv.
    m = re.search(r'char row\[8192\];\s*snprintf\(row, sizeof\(row\),\s*'
                  r'(' + _STRRUN + r'),', body)
    assert m, "the schema-8 row format string moved"
    row_fmt = "".join(re.findall(r'"((?:[^"\\]|\\.)*)"', m.group(1)))
    # The format has no leading comma (it opens the line), so its field count
    # is commas + 1.
    n_row = _fields_in_format(row_fmt) + 1

    # row2 -- schema 9.  Two %s splices: xb (32 fields) and ob (4).
    m = re.search(r'snprintf\(row2, sizeof\(row2\),\s*'
                  r'(' + _STRRUN + r'),', body)
    assert m, "the schema-9 row format string moved"
    row2_fmt = "".join(re.findall(r'"((?:[^"\\]|\\.)*)"', m.group(1)))
    # Every field is comma-PREFIXED here, so commas == fields, and the two
    # spliced blocks each add their own width minus the one %s already counted.
    n_row2 = _fields_in_format(row2_fmt) + (32 - 1) + (4 - 1)

    # row3 -- schema 10.  Splices: m2mb (5 fields: four slots + mux), urb (4),
    # uhb (4), pcc (4), pcb (4), xtb (4).
    m = re.search(r'snprintf\(row3, sizeof\(row3\),\s*'
                  r'(' + _STRRUN + r'),', body)
    assert m, "the schema-10 row format string moved"
    row3_fmt = "".join(re.findall(r'"((?:[^"\\]|\\.)*)"', m.group(1)))
    n_row3 = (_fields_in_format(row3_fmt)
              + (5 - 1) + (4 - 1) + (4 - 1) + (4 - 1) + (4 - 1) + (4 - 1))

    # row4 -- schema 11 (rsf_bwlat).  Splices: sk[0], sk[1] (4 fields each,
    # the two sockets' four slots).
    m = re.search(r'snprintf\(row4, sizeof row4,\s*'
                  r'(' + _STRRUN + r'),', body)
    assert m, "the schema-11 row format string moved"
    row4_fmt = "".join(re.findall(r'"((?:[^"\\]|\\.)*)"', m.group(1)))
    n_row4 = _fields_in_format(row4_fmt) + (4 - 1) + (4 - 1)

    assert n_row + n_row2 + n_row3 + n_row4 == len(header), (
        "row %d + row2 %d + row3 %d + row4 %d = %d fields, header %d"
        % (n_row, n_row2, n_row3, n_row4, n_row + n_row2 + n_row3 + n_row4,
           len(header)))


# ------------------------------------------------------- the new options

def test_new_options_are_appended_not_inserted(src):
    """HBL_OPTS[] is bound BY INDEX in main().

    An option added anywhere but the end silently rebinds every option after
    it -- the table's own comment says so -- and nothing in the build or the
    run catches it: --mem-node would write into --chunk-bytes."""
    body = _strip_block_comments(src)
    names = re.findall(r'\{\s*"([a-z0-9-]+)",\s*PLAT_OPT_', body)
    # The census's block must be intact and in order, and anything added
    # since (the thread ladder's rev-2 `stripe-split`, 2026-09-04) must sit
    # AFTER it -- appended, never inserted.
    census = ["map-in", "m2m-set", "upi-set", "vcore-set", "press-set",
              "point-names", "probe-op-burst", "burst-k"]
    i = names.index("map-in")
    assert names[i:i + len(census)] == census, names[i:i + len(census)]
    # stripe-split (2026-09-04), the rsf_bwlat seven (2026-09-05) and the
    # ntw_nail four (2026-09-05, later the same day), in order.
    assert names[i + len(census):] == [
        "stripe-split", "mem-kind", "bdf", "press-node", "probe-kind",
        "pool-cha", "diff-cha", "pool-windows",
        "peer-touch", "peer-mode", "peer-depth", "family-m"], names[i + len(census):]
    binds = dict((int(i), d) for i, d in
                 re.findall(r'opts\[(\d+)\]\.dst = &cfg\.(\w+);', body))
    assert binds[35] == "map_in", "the pre-census bindings moved"
    assert binds[36] == "m2m_set"
    assert binds[37] == "upi_set"
    assert binds[38] == "vcore_set"
    assert binds[39] == "press_set"
    assert binds[40] == "point_names"
    assert binds[41] == "probe_burst"
    assert binds[42] == "burst_k_s"
    assert binds[43] == "stripe_split"
    assert binds[44] == "mem_kind" and binds[45] == "bdf"
    assert binds[46] == "press_node" and binds[47] == "probe_kind_s"
    assert binds[48] == "pool_cha_s" and binds[49] == "diff_cha_s"
    assert binds[50] == "pool_windows"
    assert names[50] == "pool-windows"
    # The index of a bound option must equal its position in the table.
    assert names[36] == "m2m-set"
    assert names[42] == "burst-k"
    assert names[43] == "stripe-split"


def test_defaults_reproduce_schema_nine_behaviour(src):
    """An argv that names none of the new flags must select what it always did."""
    body = _strip_block_comments(src)
    for want in ['cfg.m2m_set        = "dir";',
                 'cfg.upi_set        = "none";',
                 'cfg.vcore_set      = "";',
                 'cfg.press_set      = "none";',
                 'cfg.probe_burst    = 0;']:
        assert want in body, want
    # `dir` must be HBL_M2M_SETS[0]: the resolution walks the table and the
    # default sid is 0, so a re-ordered table would silently change what every
    # existing argv programs.
    m = re.search(r'HBL_M2M_SETS\[\] = \{.*?\{\s*"(\w+)"', src, flags=re.S)
    assert m and m.group(1) == "dir"


# --------------------------------------------------- the refusals exist

@pytest.mark.parametrize("needle", [
    # --upi-set is P4 only: on a same-socket row nothing crosses the link.
    'REFUSED: --upi-set %s needs a cross-socket row',
    # --press-set names a set of released cores, which only threads mode has.
    'REFUSED: --press-set %s needs --threads',
    # The burst probe is the write-combining buffer probe.
    'REFUSED: --probe-op-burst is the write-combining ',
    'REFUSED: --burst-k without --probe-op-burst',
    # A CMS group is a mesh-stop census and needs a probe pinned on one CHA.
    'REFUSED: --cha-group %s is a CMS mesh-stop census ',
])
def test_refusal_is_present(src, needle):
    assert needle in src


def test_every_refusal_uses_goto_out(src):
    """A refusal that `return`s skips the handle cleanup and finished_utc.

    cfg, started_utc and finished_utc are declared at main()'s function scope
    for exactly this reason -- the source says so above them."""
    body = _strip_block_comments(src)
    for m in re.finditer(r'REFUSED: --(?:m2m-set|upi-set|vcore-set|press-set|'
                         r'probe-op-burst|burst-k)', body):
        tail = body[m.end():m.end() + 600]
        assert "goto out;" in tail, body[m.start():m.start() + 200]


# ------------------------------------------------- the census's encodings

def test_m2m_sets_are_five_and_four_events_each(src):
    """Four events per handle, never more.

    A fifth would be a second handle on one PMU, which is six events on four
    counters and the kernel then rotates -- the 2026-09-02 iMC bug."""
    m = re.search(r'HBL_M2M_SETS\[\] = \{(.*?)\n\};', src, flags=re.S)
    assert m
    block = _strip_block_comments(m.group(1))
    names = re.findall(r'\{\s*"(\w+)",\s*\{', block)
    assert names == ["dir", "tracker", "wr_posted", "wr_nonposted",
                     "rxc_wpqcrd"]
    for setm in re.finditer(r'\{\s*"\w+",\s*\{(.*?)\}\s*\}\s*,\s*(?=\{\s*"|\Z)',
                            block, flags=re.S):
        assert setm.group(1).count("{") == 4


def test_m2m_encodings_are_the_verified_ones(src):
    """Every value here was read out of `perf list --details` on this host.

    The uncore guide's M2M section carries none of the tracker, write-tracker
    or WPQ-credit events, so perf is the whole provenance and a typo here has
    nothing to fail against at run time except the identity gate."""
    body = _strip_block_comments(src)
    for want in [
            # uncore_m2m/event=0x33,umask=0x1/ and its ch1 twin
            '"TRACKER_OCCUPANCY.CH0", 0x33, 0x0001u',
            '"TRACKER_OCCUPANCY.CH1", 0x33, 0x0002u',
            '"TRACKER_INSERTS.CH0",   0x32, 0x0104u',
            '"TRACKER_INSERTS.CH1",   0x32, 0x0204u',
            '"WR_TRACKER_POSTED_OCCUPANCY.CH0", 0x47, 0x0001u',
            '"WR_TRACKER_POSTED_INSERTS.CH0",   0x48, 0x0001u',
            '"WR_TRACKER_NONPOSTED_OCCUPANCY.CH0", 0x4c, 0x0001u',
            '"WR_TRACKER_NONPOSTED_INSERTS.CH0",   0x4d, 0x0001u',
            '"RxC_AD_OCCUPANCY",    0x03, 0x0000u',
            '"RxC_AD_INSERTS",      0x02, 0x0001u',
            '"WPQ_NO_REG_CRD.CHN0", 0x37, 0x0001u',
            '"WPQ_NO_REG_CRD.CHN1", 0x37, 0x0002u']:
        assert want in body, want


def test_upi_sets_respect_the_counter_zero_restriction(src):
    """ONE flow-queue occupancy per handle (uncore guide Table 2-367 p293).

    TxC_AD_FLQ_OCCUPANCY / TxC_BL_FLQ_OCCUPANCY are counter-0 only.  Two in
    one handle means one of them lands on another counter, where it does not
    fail -- it reads a silent zero, which on a queue-depth accumulator is
    indistinguishable from "nothing was queued"."""
    m = re.search(r'HBL_UPI_SETS\[\] = \{(.*?)\n\};', src, flags=re.S)
    assert m
    block = _strip_block_comments(m.group(1))
    for setm in re.finditer(r'\{\s*"(\w+)",\s*"(\w+)",(.*?)\}\s*,\s*(?=\{\s*"|\Z)',
                            block, flags=re.S):
        name, body_ = setm.group(1), setm.group(3)
        for handle in re.findall(r'\{(.*?)\},\s*(\d+)', body_, flags=re.S):
            occ = (handle[0].count("FLQ_OCC")
                   + handle[0].count("PLAT_M3UPI_EV_TXC_AD_FLQ_OCC")
                   + handle[0].count("PLAT_M3UPI_EV_TXC_BL_FLQ_OCC"))
            assert occ <= 2, ("%s programs more than one flow-queue occupancy"
                              % name)


def test_the_bl_flow_queue_carries_three_inserts_candidates(src):
    """The deviation from ds section 5.1's table, and it must stay.

    The manual gives the same class name different bits in the inserts table
    (2-407) and the occupancy table (2-408), and perf transcribes 2-407
    verbatim.  One bit per set would divide one class by another and report it
    in nanoseconds, with no gate able to see it: the identity gate judges the
    inserts side only.  Three inserts bits beside one occupancy makes the
    pairing a measurement."""
    m = re.search(r'\{ "m3_flq_bl_wb", "uncore_m3upi",(.*?)\n    \{ "m3_flq_bl_ncb"',
                  src, flags=re.S)
    assert m, "the m3_flq_bl_wb set moved"
    block = m.group(1)
    assert block.count("TxC_BL_FLQ_INSERTS") == 3
    assert block.count("TxC_BL_FLQ_OCCUPANCY") == 1
    for b in ["PLAT_M3UPI_UM_BL_FLQ_VN0_B0", "PLAT_M3UPI_UM_BL_FLQ_VN0_B1",
              "PLAT_M3UPI_UM_BL_FLQ_VN0_B2"]:
        assert b in block, b


def test_m3_cms_home_programs_nothing_but_cms(src):
    """CMS and non-CMS events cannot share an M3UPI instance (guide p292)."""
    m = re.search(r'\{ "m3_cms_home", "uncore_m3upi",(.*?)\n\};',
                  src, flags=re.S)
    assert m, "the m3_cms_home set moved"
    block = _strip_block_comments(m.group(1))
    assert "RxC_" not in block and "FLQ" not in block
    # Count the quoted slot NAMES, not the token: CMS_EV_TxR_HORZ_OCCUPANCY
    # spells the same prefix and would double every hit.
    assert len(re.findall(r'"TxR_HORZ_\w+', block)) == 4


# ------------------------------------------- the NT burst probe (Task 4b)

def test_burst_is_a_flag_on_the_nt_kernel_not_a_sixth_vop(src):
    """cfg.vop's ORDER is load-bearing.

    `>= HBL_VOP_RD` is the only test that selects threads-mode probe
    behaviour, and the source says the three must stay the top three.  A sixth
    vop for the burst would also have to be added to every
    `cfg->vop == HBL_VOP_NT` test -- the own-class map, G-fence, the write CAS
    gate -- and each one it was missed in would silently reclassify the run.
    The burst IS the NT kernel, so it rides on a flag."""
    body = _strip_block_comments(src)
    assert "#define HBL_VOP_NT           3" in body
    assert "HBL_VOP_NT_BURST" not in body
    assert "v->vop == HBL_VOP_NT && v->burst_k > 0" in body


def test_burst_loop_has_no_fence_between_lines(src):
    """The whole mechanism: k lines allocate k write-combining buffers.

    A fence between lines drains each buffer before the next allocates, the
    burst holds one buffer at a time, and the curve has no knee -- it would
    just be k times the one-line probe, which is the null result the probe is
    supposed to be able to distinguish."""
    m = re.search(r'const int bk = v->burst_k;(.*?)v->bursts\+\+;', src,
                  flags=re.S)
    assert m, "the burst loop moved"
    inner = re.search(r'for \(int j = 0; j < bk; j\+\+\) \{(.*?)\n *\}',
                      m.group(1), flags=re.S)
    assert inner, "the inner k loop moved"
    assert inner.group(1).count("_mm256_stream_si256") == 2
    assert "_mm_mfence" not in inner.group(1), "a fence inside the burst"
    assert "_mm_sfence" not in inner.group(1)
    assert "_mm_lfence" not in inner.group(1)
    # ...and exactly one MFENCE after the k-th line, inside the bracket.
    after = m.group(1)[m.group(1).index("}", m.group(1).index("for (int j")):]
    assert after.count("_mm_mfence()") == 1


def test_one_burst_sample_counts_k_lines(src):
    """probe_lines and probe_gib_s are built from v->lines.

    hbl_sample() adds one line per SAMPLE, and one burst sample is k lines --
    so without the correction the burst run would report 1/k of the bandwidth
    it delivered and achieved_total would be wrong by the probe's whole
    share."""
    assert "v->lines += (uint64_t)(bk - 1);" in src


def test_the_family_budget_is_a_burst_cap_not_a_time_cap(src):
    """One --sample-window-s cannot be no-wrap for every k.

    The budget is family_lines / k bursts and the ds's k list spans 64x, so a
    time cap that is right at k=1 wraps 64 times at k=64.  The cap counts
    bursts, and it is armed for the CO-RUN window only: the solo passes need
    cfg.samples to complete and are the baseline, not the measurement."""
    body = _strip_block_comments(src)
    assert "uint64_t         burst_cap;" in body
    assert "if (v->burst_cap && v->bursts >= v->burst_cap)" in body
    # armed just before the co-run launch, disarmed right after it closes
    i = body.index("g_victim.burst_cap = (threads_mode && cfg->probe_burst")
    j = body.index("victim_launch(&g_victim, cfg->samples);", i)
    assert j - i < 400, "the cap is not armed immediately before the co-run"
    assert "g_victim.burst_cap = 0;" in body


def test_burst_plan_is_pure_and_bounds_the_family(src):
    """hbl_burst_plan is the one place the budget is computed."""
    assert "static uint64_t hbl_burst_plan(uint64_t family_lines, int k," in src
    # It is used for BOTH the per-cell cap and the manifest's per-k record,
    # so the two can never disagree.
    assert src.count("hbl_burst_plan(") >= 3


def test_burst_rows_and_histograms_carry_k(src):
    """One row and one histogram per k (ds section 7.1)."""
    body = _strip_block_comments(src)
    assert 'snprintf(rung_tag, sizeof(rung_tag), "n%d.k%d", e->rung, e->burst_k);' \
        in body
    assert '"nt_burst"' in body
    # The k axis is the innermost sweep loop, so a cell is one (rung, k, rep).
    assert "for (int ki = 0; ki < nk; ki++)" in body
    assert "env.burst_k = cfg.probe_burst ? cfg.burst_k[ki] : -1;" in body


def test_g_burst_first_condition_is_recorded_not_gated(src):
    """ALL_REQUESTS per burst is RECORDED, and the first live run is why.

    ds section 5.2 writes the condition as "k +/- 10 %, and a failing cell is
    void", assuming OFFCORE_REQUESTS.ALL_REQUESTS is a clean per-line count.
    Measured 2026-09-04 at N = 0 over seven k values it is 1.33 x k -- 1.332
    at k = 1, where one line is one 64 B write-combining eviction and the
    answer must be 1.0 by construction.  The witness counts the probe core's
    own histogram traffic too.  Voiding on it would have thrown away every
    burst cell of the campaign for a defect in the witness.

    The ratio still catches MERGING, but as a comparison across k -- which is
    the reducer's job, beside G-burst's monotonicity and knee halves."""
    body = _strip_block_comments(src)
    assert "g_burst_no_witness;" in body, "a run with no witness must say so"
    assert "g_burst_fail;" not in body, (
        "G-burst's first condition must not void a cell: the witness reads "
        "1.33 x k on this part")
    assert "per_line=%.3f" in body, "the per-line ratio must be recorded"
    assert "(recorded, NOT gated" in body


def test_a_wrap_is_a_burst_that_restarts_the_family(src):
    """Not merely a walk that reached the end.

    A repeat is a burst ISSUED into a family this pass has already consumed
    whole, counted in LINES.  The cursor is not reset between passes, so a
    pass need never pass through index 0 at all, and two simpler forms were
    both wrong on the first live smoke: "the cursor wrapped during the burst"
    counted the budget landing exactly (one wrap in every cell), and "the
    burst starts at index 0" missed every pass that started mid-family (zero
    wraps in six cells of seven, same run)."""
    body = _strip_block_comments(src)
    assert "(uint64_t)v->bursts * (uint64_t)bk" in body
    assert "v->fam_mask + 1" in body
    assert "if (v->fam_i <= i_before)" not in body
    assert "if (v->fam_i == 0 && v->bursts > 0)" not in body
    assert "burst_family_wraps=" in body
