/**
 * File: tests/unit/db_plan_test.c
 * Author: Peichen Guo (harness scaffolded with Claude)
 * Email: pguo36@wisc.edu
 * Description:
 *   The pure half of `dram_bwlat` (doc/specs/2026-08-28-dram-bwlat-ds.zh.md):
 *   the vocabulary, the common-CHA-set construction, the common ladder, the
 *   gate engine, the frozen CSV schema and the cell expansion order.
 *
 *   NO ROOT, NO MSR, NO PMU, NO FPGA. It links src/experiments/dram_bwlat/
 *   db_plan.c and nothing else, which is exactly why that file is separate
 *   from db_pool.c / db_dev.c.
 *
 *   WHAT EACH GROUP PINS, and why it is the check that matters:
 *
 *   t_vocab   `SS`/`SD`/`DS`/`DD` must NOT parse. They are the sibling
 *             experiment's placement vocabulary, and the two experiments write
 *             into two different result owners; a token that parses in both is
 *             how their CSVs would merge by accident.
 *   t_cset    On this rig CHA 0-15 reach imc boxes {0,2} and CHA 16-31 reach
 *             {4,6}, so a (M,D) pair from two different halves has an EMPTY
 *             common set. The test pins that this returns 0 -- the caller then
 *             hard-fails, because falling back to one CHA is the construction
 *             this experiment exists to forbid.
 *   t_ladder  Both arms must be sampled on ONE absolute x ladder derived from
 *             min(ceiling_M, ceiling_D). Binning each arm against its own
 *             ceiling is what made the predecessor's two curves incomparable.
 *   t_gates   A set bit means FAILED; a MISSING witness (NaN) must FAIL its
 *             gate rather than sail past every comparison; a `parked` rung
 *             must SKIP the pressure gates instead of failing them on a 0/0;
 *             and DB_G_CHA_MATCH must never be set here -- it compares two
 *             cells and belongs to the reducer.
 *   t_csv     The header's field count and a formatted row's field count must
 *             agree, and a NaN must serialise as the EMPTY field so a reader
 *             can tell "never opened" from "measured zero".
 *   t_order   The expansion order IS the CSV's meaning. path outermost, then
 *             imc_rel, then rate; the permutation is complete and reproducible
 *             from (seed, rep); and `max` is honoured on both sides (exactly
 *             sufficient returns the count, one short returns -1).
 */

#include <math.h>
#include <stdio.h>
#include <string.h>

#include "platform/plat_pmon_imc.h"

#include "../../src/experiments/dram_bwlat/db_plan.h"

static int fails;
#define CHECK(c, ...) do {                                                     \
        if (!(c)) { fails++; printf("  FAIL "); printf(__VA_ARGS__);            \
                    printf("  (%s:%d)\n", __FILE__, __LINE__); }               \
    } while (0)

/* This rig's reachability, as the imc_pa_mapping census measured it. */
static uint8_t REACH[PLAT_CHA_MAX * PLAT_IMC_MAX_BOX];

static void synth_reach(void)
{
    memset(REACH, 0, sizeof(REACH));
    for (int c = 0; c < 16; c++) {
        REACH[c * PLAT_IMC_MAX_BOX + 0] = 1;
        REACH[c * PLAT_IMC_MAX_BOX + 2] = 1;
    }
    for (int c = 16; c < 32; c++) {
        REACH[c * PLAT_IMC_MAX_BOX + 4] = 1;
        REACH[c * PLAT_IMC_MAX_BOX + 6] = 1;
    }
}

static void t_vocab(void)
{
    db_path_t p;
    CHECK(db_path_parse("IntraC", &p) == 0 && p == DB_PATH_INTRAC, "IntraC");
    CHECK(db_path_parse("interCD", &p) == 0 && p == DB_PATH_INTERCD, "case-insensitive");
    CHECK(db_path_parse("SS", &p) != 0, "SS is not a path");
    CHECK(db_path_parse("", &p) != 0, "the empty string is not a path");
    CHECK(db_path_parse(NULL, &p) != 0, "NULL is not a path");

    /* The ds §3.1 table, one property per column. */
    CHECK(db_path_home_socket(DB_PATH_INTRAC) == 1, "IntraC home S1");
    CHECK(db_path_home_socket(DB_PATH_INTERC) == 0, "InterC home S0");
    CHECK(db_path_home_socket(DB_PATH_INTERD) == 1, "InterD home S1");
    CHECK(db_path_home_socket(DB_PATH_INTERCD) == 0, "InterCD home S0");
    for (int i = 0; i < DB_PATH_N; i++)
        CHECK(db_path_requester_socket((db_path_t)i) == 1,
              "every path enters the fabric on S1 (path %d)", i);
    CHECK(!db_path_is_device(DB_PATH_INTRAC) && !db_path_is_device(DB_PATH_INTERC),
          "the host paths are not device paths");
    CHECK(db_path_is_device(DB_PATH_INTERD) && db_path_is_device(DB_PATH_INTERCD),
          "the device paths are device paths");
    CHECK(!strcmp(db_path_requester_kind(DB_PATH_INTERD), "cxl_device"), "kind");
    CHECK(!strcmp(db_path_probe_opcode(DB_PATH_INTERD), "RdCurr"), "opcode");
    CHECK(!strcmp(db_path_probe_opcode(DB_PATH_INTRAC), "load"), "opcode host");
    CHECK(!strcmp(db_path_name((db_path_t)99), "?"), "a bad enum names itself");

    db_imc_rel_t r;
    CHECK(db_imc_rel_parse("same", &r) == 0 && r == DB_IMC_SAME, "same");
    CHECK(db_imc_rel_parse("diff", &r) == 0 && r == DB_IMC_DIFF, "diff");
    CHECK(db_imc_rel_parse("different", &r) == 0 && r == DB_IMC_DIFF, "different");
    CHECK(db_imc_rel_parse("same IMC", &r) == 0 && r == DB_IMC_SAME, "legend spelling");
    CHECK(db_imc_rel_parse("different_imc", &r) == 0 && r == DB_IMC_DIFF, "csv spelling");
    CHECK(db_imc_rel_parse("SD", &r) != 0, "SD is not an imc_rel");
    CHECK(db_imc_rel_parse("DS", &r) != 0, "DS is not an imc_rel");
    CHECK(db_imc_rel_parse("DD", &r) != 0, "DD is not an imc_rel");
    /* The three spellings must stay distinct and stable -- prose, CSV and the
     * figure legend all read one of them. */
    CHECK(!strcmp(db_imc_rel_cli(DB_IMC_DIFF), "diff"), "cli spelling");
    CHECK(!strcmp(db_imc_rel_name(DB_IMC_DIFF), "different_imc"), "csv spelling");
    CHECK(!strcmp(db_imc_rel_label(DB_IMC_DIFF), "different IMC"), "legend spelling");
    CHECK(strchr(db_imc_rel_name(DB_IMC_DIFF), ' ') == NULL,
          "a CSV value must not contain a space");

    /* Rungs: the two sentinels are reachable by NAME only, so an atoi() of a
     * malformed token can never become "ballast". */
    double f;
    char buf[32];
    CHECK(db_rung_parse("parked", &f) == 0 && f == DB_RUNG_PARKED, "parked");
    CHECK(db_rung_parse("unpaced", &f) == 0 && f == DB_RUNG_UNPACED, "unpaced");
    CHECK(db_rung_parse("-2", &f) != 0, "-2 is not a rung");
    CHECK(db_rung_parse("-1", &f) != 0, "-1 is not a rung");
    CHECK(db_rung_parse("0", &f) != 0, "0 is not a rung (that is `parked`)");
    CHECK(db_rung_parse("1.5", &f) != 0, "a fraction above 1 is refused");
    CHECK(db_rung_parse("abc", &f) != 0, "a word is refused");
    CHECK(db_rung_parse("0.5x", &f) != 0, "a trailing character is refused");
    CHECK(db_rung_parse("1.0", &f) == 0 && f == 1.0, "1.0 is a legal rung");
    CHECK(!strcmp(db_rung_name(DB_RUNG_PARKED, buf, sizeof(buf)), "parked"), "name parked");
    CHECK(!strcmp(db_rung_name(0.50, buf, sizeof(buf)), "0.50"), "name 0.50");
    CHECK(DB_RUNGS[0] == DB_RUNG_PARKED, "rate level 0 is parked");
    CHECK(DB_NRUNG == 7, "the ds ladder has 7 rate levels");

    char id[128];
    db_cell_id(DB_PATH_INTERCD, DB_IMC_DIFF, "0.50", 2, id, sizeof(id));
    CHECK(!strcmp(id, "InterCD.diff.0.50.r2"), "cell id is \"%s\"", id);
}

static void t_cset(void)
{
    synth_reach();
    db_cha_set_t cs;

    CHECK(db_common_cha_set(REACH, 32, PLAT_IMC_MAX_BOX, 2, 0, NULL, 0, 0, &cs) == 16,
          "C(M=2,D=0) has 16 members");
    CHECK(cs.cha[0] == 0 && cs.cha[15] == 15, "and it is the low half, ascending");
    CHECK(cs.set_id != 0, "the set carries an id");
    uint64_t id_lo = cs.set_id;

    CHECK(db_common_cha_set(REACH, 32, PLAT_IMC_MAX_BOX, 6, 4, NULL, 0, 0, &cs) == 16,
          "C(M=6,D=4) has 16 members");
    CHECK(cs.cha[0] == 16 && cs.cha[15] == 31, "and it is the high half");
    CHECK(cs.set_id != id_lo, "the two halves have different set ids");

    /* THE REFUSAL THIS EXPERIMENT DEPENDS ON. The top CHA-hash bit and the
     * controller-pair selector are the same function of the address, so a
     * (M,D) pair from two different halves shares no home CHA at all. */
    CHECK(db_common_cha_set(REACH, 32, PLAT_IMC_MAX_BOX, 2, 4, NULL, 0, 0, &cs) == 0,
          "C(M=2,D=4) is EMPTY");
    CHECK(db_common_cha_set(REACH, 32, PLAT_IMC_MAX_BOX, 0, 6, NULL, 0, 0, &cs) == 0,
          "C(M=0,D=6) is EMPTY");

    CHECK(db_common_cha_set(REACH, 32, PLAT_IMC_MAX_BOX, 2, 2, NULL, 0, 0, &cs) < 0,
          "M == D is a bad argument, not an empty set");
    CHECK(db_common_cha_set(NULL, 32, PLAT_IMC_MAX_BOX, 2, 0, NULL, 0, 0, &cs) < 0,
          "a null table is refused");

    /* A restriction only NARROWS, and an out-of-C member is an ERROR. */
    {
        int keep[3] = { 4, 1, 9 };
        CHECK(db_common_cha_set(REACH, 32, PLAT_IMC_MAX_BOX, 2, 0, keep, 3, 0, &cs) == 3,
              "a subset narrows to 3");
        CHECK(cs.cha[0] == 1 && cs.cha[1] == 4 && cs.cha[2] == 9,
              "and comes back in C's ascending order, not the caller's");
        int bad[2] = { 4, 20 };
        CHECK(db_common_cha_set(REACH, 32, PLAT_IMC_MAX_BOX, 2, 0, bad, 2, 0, &cs) < 0,
              "a CHA from the other half is an ERROR, never a silent drop");
    }
    CHECK(db_common_cha_set(REACH, 32, PLAT_IMC_MAX_BOX, 2, 0, NULL, 0, 4, &cs) == 4,
          "max_n caps the set");

    CHECK(db_pick_alt_box(REACH, 32, PLAT_IMC_MAX_BOX, 2) == 0, "alt of 2 is 0");
    CHECK(db_pick_alt_box(REACH, 32, PLAT_IMC_MAX_BOX, 0) == 2, "alt of 0 is 2");
    CHECK(db_pick_alt_box(REACH, 32, PLAT_IMC_MAX_BOX, 4) == 6, "alt of 4 is 6");
    CHECK(db_pick_alt_box(REACH, 32, PLAT_IMC_MAX_BOX, 6) == 4, "alt of 6 is 4");
    {
        /* A box no CHA can reach beside another has no alternate at all: the
         * arm is unbuildable in principle and the panel stays BLANK. */
        static uint8_t lone[PLAT_CHA_MAX * PLAT_IMC_MAX_BOX];
        memset(lone, 0, sizeof(lone));
        for (int c = 0; c < 8; c++) lone[c * PLAT_IMC_MAX_BOX + 2] = 1;
        CHECK(db_pick_alt_box(lone, 32, PLAT_IMC_MAX_BOX, 2) < 0,
              "no alternate is -1, not box 0");
    }

    /* The uniform template, and the two distances the gates read. */
    db_common_cha_set(REACH, 32, PLAT_IMC_MAX_BOX, 2, 0, NULL, 0, 0, &cs);
    double w[PLAT_CHA_MAX], v[PLAT_CHA_MAX];
    CHECK(db_uniform_weights(&cs, w, PLAT_CHA_MAX) == 0, "weights build");
    CHECK(db_uniform_weights(&cs, w, 4) != 0, "a short buffer is refused");
    double sum = 0.0;
    for (int i = 0; i < cs.n; i++) sum += w[i];
    CHECK(fabs(sum - 1.0) < 1e-12, "the template sums to 1");
    memcpy(v, w, sizeof(double) * (size_t)cs.n);
    CHECK(db_cha_vector_l1(w, v, cs.n) == 0.0, "identical vectors: L1 0");
    v[0] += 0.01; v[1] -= 0.01;
    CHECK(fabs(db_cha_vector_l1(w, v, cs.n) - 0.02) < 1e-12, "L1 is the sum of |diff|");
    memcpy(v, w, sizeof(double) * (size_t)cs.n);
    v[7] = w[7] * 1.2;
    CHECK(fabs(db_cha_vector_maxdev(v, cs.n, 1.0 / 16.0) - 0.2) < 1e-9,
          "maxdev is the RELATIVE deviation from the template");
    CHECK(db_cha_vector_maxdev(NULL, 16, 1.0 / 16.0) == 0.0, "null vector is 0");
}

static void t_ladder(void)
{
    double t[DB_NRUNG];
    CHECK(db_ladder_targets(14.0e9, 10.0e9, t) == 0, "ladder builds");
    CHECK(t[0] == 0.0, "rate level 0 is 0 B/s");
    /* THE POINT: every fraction is a fraction of the SMALLER ceiling, so the
     * two arms are sampled at the same absolute x. */
    for (int i = 1; i < DB_NRUNG; i++)
        CHECK(fabs(t[i] - DB_RUNGS[i] * 10.0e9) < 1.0,
              "rung %d is %.3f x the SMALLER ceiling", i, DB_RUNGS[i]);
    double u[DB_NRUNG];
    CHECK(db_ladder_targets(10.0e9, 14.0e9, u) == 0, "and it is symmetric");
    for (int i = 0; i < DB_NRUNG; i++)
        CHECK(t[i] == u[i], "swapping M and D gives the same ladder (rung %d)", i);

    CHECK(db_ladder_targets(0.0, 10.0e9, t) != 0, "a zero ceiling is refused");
    CHECK(db_ladder_targets(-1.0, 10.0e9, t) != 0, "a negative ceiling is refused");
    CHECK(db_ladder_targets(1.0 / 0.0, 10.0e9, t) != 0, "an infinite ceiling is refused");
    CHECK(db_ladder_targets(10.0e9, 10.0e9, NULL) != 0, "a null out is refused");

    /* Both takes round DOWN: a slice one group too long is a ring wrap wearing
     * another name. */
    CHECK(db_round_down_mult(100, 16) == 96, "100 -> 96");
    CHECK(db_round_down_mult(96, 16) == 96, "an exact multiple is unchanged");
    CHECK(db_round_down_mult(8, 16) == 0, "below one group is 0, not 16");
    CHECK(db_round_down_mult(-4, 16) == 0, "negative is 0");
    CHECK(db_round_down_mult(100, 0) == 0, "a zero grain is 0, not a divide by zero");
}

/* A cell that passes everything, as the baseline every negative varies from. */
static void clean_metrics(db_metrics_t *m)
{
    memset(m, 0, sizeof(*m));
    m->path = DB_PATH_INTRAC;
    m->rel  = DB_IMC_SAME;
    m->target_frac = 0.50;
    m->witness_pass = 1;
    m->probe_dir_per_op = 1.00;
    m->probe_hit_per_op = 0.01;
    m->probe_cas_per_op = 1.00;
    m->imc_share = 0.97;
    m->imc_other = 0.03;
    m->cha_n = 16;
    m->cha_zero_members = 0;
    m->cha_leak = 0.01;
    m->cha_maxdev = 0.06;
    m->disjoint_ok = 1;
    m->achieved_bps = 5.0e9;
    m->target_bps   = 5.0e9;
    m->solo_before_ns = 102.0;
    m->solo_after_ns  = 103.0;
    m->probe_solo_p50_ns = 102.5;
    m->ambient_dir_rate = 1.0e5;
    m->ambient_cas_rate = 1.0e5;
    m->probe_rate       = 1.0e7;
    m->dev_cleanup_ok = 1;
    m->solo_cas_rd   = 1.0e4;
    m->loaded_cas_rd = 1.0e8;
}

static void t_gates(void)
{
    db_thresh_t th;
    db_thresh_default(&th);
    db_metrics_t m, b;

    clean_metrics(&m);
    CHECK(db_gates(&m, &th) == 0, "a clean host cell has gate_flags 0");
    CHECK(db_gates(NULL, &th) == DB_G_ALL, "null metrics fails everything");
    CHECK(db_gates(&m, NULL) == DB_G_ALL, "null thresholds fails everything");

    /* A MISSING witness must FAIL. Every ordinary comparison against NaN is
     * false, so `if (x > limit) fail;` on a NaN reads as a PASS. */
    const struct { const char *what; size_t off; unsigned bit; } NANS[] = {
        { "probe_dir_per_op", offsetof(db_metrics_t, probe_dir_per_op), DB_G_PATH },
        { "probe_hit_per_op", offsetof(db_metrics_t, probe_hit_per_op), DB_G_PATH },
        { "probe_cas_per_op", offsetof(db_metrics_t, probe_cas_per_op), DB_G_PATH },
        { "imc_share",        offsetof(db_metrics_t, imc_share),        DB_G_IMC_TARGET },
        { "imc_other",        offsetof(db_metrics_t, imc_other),        DB_G_IMC_TARGET },
        { "cha_leak",         offsetof(db_metrics_t, cha_leak),         DB_G_CHA_COVER },
        { "cha_maxdev",       offsetof(db_metrics_t, cha_maxdev),       DB_G_CHA_UNIFORM },
        { "achieved_bps",     offsetof(db_metrics_t, achieved_bps),     DB_G_RATE },
        { "solo_before_ns",   offsetof(db_metrics_t, solo_before_ns),   DB_G_SOLO_DRIFT },
        { "loaded_cas_rd",    offsetof(db_metrics_t, loaded_cas_rd),    DB_G_IDLE },
    };
    for (size_t i = 0; i < sizeof(NANS) / sizeof(NANS[0]); i++) {
        b = m;
        *(double *)((char *)&b + NANS[i].off) = NAN;
        CHECK(db_gates(&b, &th) & NANS[i].bit,
              "a NaN %s must FAIL its gate", NANS[i].what);
    }

    b = m; b.probe_dir_per_op = 0.1;
    CHECK(db_gates(&b, &th) & DB_G_PATH, "a grossly wrong dir/op fails G_PATH");
    /* THE AMBIENT-IMMUNE WITNESS. A probe answered by any cache comes back far
     * below a DRAM service, and no amount of foreign traffic can move that. */
    b = m; b.probe_solo_p50_ns = 35.0;
    CHECK(db_gates(&b, &th) & DB_G_PATH, "an LLC-answered host probe fails G_PATH");
    b = m; b.path = DB_PATH_INTERD; b.probe_solo_p50_ns = 120.0;
    b.dev_issued = 128; b.dev_resp = 128; b.dev_cleanup_ok = 1;
    CHECK(db_gates(&b, &th) & DB_G_PATH, "a DCOH-answered device probe fails G_PATH");
    b.probe_solo_p50_ns = 400.0;
    CHECK((db_gates(&b, &th) & DB_G_PATH) == 0, "a cold device probe passes");
    /* FOREIGN TRAFFIC IS G_IDLE'S, NOT G_PATH'S -- and it is scaled against
     * the LOAD, not against the probe's request rate. */
    b = m; b.ambient_cas_rate = 0.5 * m.loaded_cas_rd;
    CHECK(db_gates(&b, &th) & DB_G_IDLE, "ambient at half the load fails G_IDLE");
    CHECK((db_gates(&b, &th) & DB_G_PATH) == 0, "and it does NOT fail G_PATH");
    b = m; b.ambient_cas_rate = 0.01 * m.loaded_cas_rd;
    CHECK((db_gates(&b, &th) & DB_G_IDLE) == 0, "ambient at one percent of the load passes");
    /* An ambient that blinds the WITNESS is not a failure: the per-op ratios
     * are simply not judged, and the latency floor still proves the path. */
    b = m; b.ambient_dir_rate = 0.9 * m.probe_rate;
    b.probe_dir_per_op = -5.0; b.probe_cas_per_op = -2.0; b.probe_hit_per_op = 30.0;
    CHECK((db_gates(&b, &th) & DB_G_PATH) == 0,
          "a blinded witness is not judged -- the HitMe ratio included, which "
          "has the same denominator as the other two");
    b.probe_solo_p50_ns = 30.0;
    CHECK(db_gates(&b, &th) & DB_G_PATH,
          "but the latency floor is judged whether the witness is blind or not");
    b = m; b.probe_dir_per_op = -5.0;
    CHECK(db_gates(&b, &th) & DB_G_PATH,
          "with a measurable witness a wild dir/op DOES fail G_PATH");
    b = m; b.probe_hit_per_op = 0.9;
    CHECK(db_gates(&b, &th) & DB_G_PATH, "a HitMe-served probe fails G_PATH");
    b = m; b.imc_share = 0.5; b.imc_other = 0.5;
    CHECK(db_gates(&b, &th) & DB_G_IMC_TARGET, "half the CAS elsewhere fails placement");
    b = m; b.cha_zero_members = 1;
    CHECK(db_gates(&b, &th) & DB_G_CHA_COVER, "a CHA with no pressure fails cover");
    b = m; b.cha_leak = 0.4;
    CHECK(db_gates(&b, &th) & DB_G_CHA_COVER, "pressure outside C fails cover");
    b = m; b.cha_maxdev = 0.5;
    CHECK(db_gates(&b, &th) & DB_G_CHA_UNIFORM, "a skewed CHA vector fails uniform");
    b = m; b.cha_n = 0;
    CHECK(db_gates(&b, &th) & DB_G_CHA_UNIFORM, "an empty C fails uniform");
    b = m; b.disjoint_ok = 0;
    CHECK(db_gates(&b, &th) & DB_G_DISJOINT, "overlapping pools fail disjoint");
    b = m; b.achieved_bps = 0.5e9;
    CHECK(db_gates(&b, &th) & DB_G_RATE, "half the target fails G_RATE");
    b = m; b.achieved_bps = 9.0e9;
    CHECK(db_gates(&b, &th) & DB_G_RATE, "twice the target fails G_RATE too");
    b = m; b.target_bps = 0.0;
    CHECK(db_gates(&b, &th) & DB_G_RATE, "a fraction rung with no target fails");
    b = m; b.pass_ops_rel = 0.2;
    CHECK(db_gates(&b, &th) & DB_G_PASS_MATCH, "passes that disagree on ops");
    b = m; b.pass_freq_rel = 0.2;
    CHECK(db_gates(&b, &th) & DB_G_PASS_MATCH, "passes that disagree on frequency");
    b = m; b.solo_after_ns = 200.0;
    CHECK(db_gates(&b, &th) & DB_G_SOLO_DRIFT, "a 100 ns solo drift fails");
    b = m; b.solo_cas_rd = 1.0e8;
    CHECK(db_gates(&b, &th) & DB_G_IDLE, "the two solo windows disagreeing fails G_IDLE");

    /* The reducer's bit is never set here: it compares two different cells. */
    CHECK((db_gates(&m, &th) & DB_G_CHA_MATCH) == 0, "G_CHA_MATCH is not a cell gate");
    for (unsigned bit = 1; bit <= DB_G_IDLE; bit <<= 1)
        CHECK(strcmp(db_gate_name(bit), "?") != 0, "bit 0x%03x has a name", bit);
    CHECK(!strcmp(db_gate_name(DB_G_ALL), "?"), "a MASK has no single name");
    CHECK(!strcmp(db_reject_reason(0), ""), "a clean cell has no reason");
    CHECK(!strcmp(db_reject_reason(DB_G_RATE), "G_RATE"), "one bit names itself");
    CHECK(!strcmp(db_reject_reason(DB_G_PATH | DB_G_RATE), "G_PATH"),
          "a mask names its FIRST failing gate");

    /* A `parked` rung completes no pressure op, so every per-op ratio is 0/0.
     * Those gates are SKIPPED, not failed -- "never asked" is not "failed". */
    b = m;
    b.target_frac = DB_RUNG_PARKED;
    b.imc_share = 0.0; b.imc_other = 0.0;
    b.cha_zero_members = 16; b.cha_leak = 1.0; b.cha_maxdev = 1.0;
    b.achieved_bps = 0.0; b.target_bps = 0.0;
    b.loaded_cas_rd = 0.0; b.solo_cas_rd = 0.0;
    b.parked_net_bps = 0.0;
    CHECK(db_gates(&b, &th) == 0, "a parked cell skips the pressure gates");
    /* ...but a parked cell that MEASURED bandwidth measured somebody else's:
     * one such cell took its place on the curve at x = 3.2 GB/s. */
    b.parked_net_bps = 3.2e9;
    CHECK(db_gates(&b, &th) & DB_G_IDLE,
          "a parked cell with a real net bandwidth fails G_IDLE");
    /* ...but it still owes the probe's own identity and the pool's. */
    b.probe_dir_per_op = 0.1;
    CHECK(db_gates(&b, &th) & DB_G_PATH, "a parked cell still owes G_PATH");
    b = m; b.target_frac = DB_RUNG_PARKED; b.disjoint_ok = 0;
    CHECK(db_gates(&b, &th) & DB_G_DISJOINT, "a parked cell still owes G_DISJOINT");

    /* `unpaced` has no target to hit: it IS the ceiling measurement. */
    b = m;
    b.target_frac = DB_RUNG_UNPACED;
    b.target_bps = 0.0;
    b.achieved_bps = 13.9e9;
    CHECK((db_gates(&b, &th) & DB_G_RATE) == 0, "an unpaced cell skips G_RATE");

    /* The device arm. A host path must never trip G_DEVICE; a device path must
     * prove its command count, its BSTAT and its no-allocation oracle. */
    CHECK((db_gates(&m, &th) & DB_G_DEVICE) == 0, "a host cell skips G_DEVICE");
    b = m; b.path = DB_PATH_INTERD;
    CHECK(db_gates(&b, &th) & DB_G_DEVICE, "0 device ops fails G_DEVICE");
    b.dev_issued = 128; b.dev_resp = 128; b.dev_dcoh_frac = 0.0; b.dev_cleanup_ok = 1;
    CHECK((db_gates(&b, &th) & DB_G_DEVICE) == 0, "a complete device cell passes");
    b.dev_resp = 100;
    CHECK(db_gates(&b, &th) & DB_G_DEVICE, "a lost response fails G_DEVICE");
    b.dev_resp = 128; b.dev_dcoh_frac = 0.5;
    CHECK(db_gates(&b, &th) & DB_G_DEVICE, "a DCOH hit fails G_DEVICE");
    b.dev_dcoh_frac = 0.0; b.dev_cleanup_ok = 0;
    CHECK(db_gates(&b, &th) & DB_G_DEVICE, "a failed cleanup fails G_DEVICE");

    /* The device gets its own, wider solo-drift allowance: one sample is a
     * whole CXL round trip and its floor moves more than a core's. */
    /* The allowance is max(absolute, relative), so the baseline matters: at
     * 100 ns the 3 % term is 3 ns and the host's absolute 3 ns floor binds. */
    b = m; b.solo_before_ns = 100.0; b.solo_after_ns = 110.0;
    CHECK(db_gates(&b, &th) & DB_G_SOLO_DRIFT, "10 ns is too much for a host cell");
    b.path = DB_PATH_INTERD;
    b.dev_issued = 128; b.dev_resp = 128; b.dev_cleanup_ok = 1;
    CHECK((db_gates(&b, &th) & DB_G_SOLO_DRIFT) == 0, "but not for a device cell");

    /* The QUEUE pass programs different counters, so the five counter-fed
     * gates are not judged on it at all -- reading its slots through the base
     * enums returns a different physical quantity, not an error. */
    b = m;
    b.witness_pass = 0;
    b.probe_dir_per_op = 0.0; b.probe_hit_per_op = 99.0; b.probe_cas_per_op = 0.0;
    b.imc_share = 0.0; b.imc_other = 1.0;
    b.cha_zero_members = 16; b.cha_maxdev = 1.0; b.cha_leak = 1.0;
    b.loaded_cas_rd = 0.0; b.ambient_cas_rate = 9.9e9;
    CHECK(db_gates(&b, &th) == 0, "the queue pass does not judge the base witnesses");
    /* The latency floor is NOT a counter witness, so it is judged on every
     * pass -- it is the one path check a queue window can still make. */
    b.probe_solo_p50_ns = 20.0;
    CHECK(db_gates(&b, &th) & DB_G_PATH, "the latency floor holds on every pass");
}

static void t_csv(void)
{
    CHECK(db_csv_count_fields(DB_CSV_HEADER) == DB_CSV_NCOL,
          "the header has %d fields, DB_CSV_NCOL says %d",
          db_csv_count_fields(DB_CSV_HEADER), DB_CSV_NCOL);

    /* The header must not carry an empty or a duplicated column name -- both
     * shift a reader silently. */
    {
        char h[4096];
        snprintf(h, sizeof(h), "%s", DB_CSV_HEADER);
        char *names[DB_CSV_NCOL];
        int n = 0;
        char *save = NULL;
        for (char *t = strtok_r(h, ",", &save); t && n < DB_CSV_NCOL;
             t = strtok_r(NULL, ",", &save))
            names[n++] = t;
        CHECK(n == DB_CSV_NCOL, "tokenised %d names", n);
        for (int i = 0; i < n; i++) {
            CHECK(names[i][0] != 0, "column %d is empty", i);
            for (int j = i + 1; j < n; j++)
                CHECK(strcmp(names[i], names[j]) != 0,
                      "columns %d and %d are both \"%s\"", i, j, names[i]);
        }
        /* ds §7's own list must be the FIRST columns, in ds order, after the
         * leading schema_version. */
        CHECK(!strcmp(names[0], "schema_version"), "col 0");
        CHECK(!strcmp(names[1], "run_id"), "col 1");
        CHECK(!strcmp(names[2], "logical_cell_id"), "col 2");
        CHECK(!strcmp(names[8], "imc_rel"), "col 8 is imc_rel");
        CHECK(!strcmp(names[33], "reject_reason"),
              "ds 7's block ends at reject_reason, found \"%s\"", names[33]);
    }

    db_row_t r;
    char buf[8192];
    memset(&r, 0, sizeof(r));
    int need = db_row_fmt(&r, buf, sizeof(buf));
    CHECK(need > 0 && need < (int)sizeof(buf), "a zeroed row fits (%d bytes)", need);
    CHECK(db_csv_count_fields(buf) == DB_CSV_NCOL,
          "a zeroed row has %d fields", db_csv_count_fields(buf));

    /* A counter the run could not open must serialise as the EMPTY field. A
     * reader that sees 0.0 cannot tell "never opened" from "measured zero". */
    memset(&r, 0, sizeof(r));
    r.delta_latency_ns = NAN;
    r.net_m2m_reads = NAN;
    need = db_row_fmt(&r, buf, sizeof(buf));
    CHECK(db_csv_count_fields(buf) == DB_CSV_NCOL, "the NaN row keeps its width");
    CHECK(strstr(buf, ",,") != NULL, "a NaN is the EMPTY field");

    /* A full row, and the vocabulary it must carry verbatim. */
    memset(&r, 0, sizeof(r));
    r.run_id = "20260828_000000";
    r.logical_cell_id = "InterD.diff.0.50.r1";
    r.rep = 1;
    r.path = DB_PATH_INTERD;
    r.rel = DB_IMC_DIFF;
    r.rate_level = "0.50";
    r.common_cha_set = "0|1|2";
    r.reject_reason = "";
    r.gate_mask = DB_G_RATE;
    need = db_row_fmt(&r, buf, sizeof(buf));
    CHECK(db_csv_count_fields(buf) == DB_CSV_NCOL, "the full row keeps its width");
    CHECK(strstr(buf, "InterD") != NULL, "the path name is written out");
    CHECK(strstr(buf, "different_imc") != NULL, "the imc_rel CSV spelling");
    CHECK(strstr(buf, "cxl_device") != NULL, "requester_kind comes from the path");
    CHECK(strstr(buf, "RdCurr") != NULL, "probe_opcode comes from the path");
    CHECK(strstr(buf, "SS") == NULL && strstr(buf, ",DD,") == NULL,
          "no SS/SD/DS/DD token can reach a dram_bwlat row");

    /* A short buffer must report what it WOULD have needed, not truncate
     * silently -- the runner aborts the cell on that. */
    char tiny[16];
    CHECK(db_row_fmt(&r, tiny, sizeof(tiny)) > (int)sizeof(tiny),
          "a short buffer reports the needed length");
    CHECK(db_row_fmt(NULL, buf, sizeof(buf)) < 0, "a null row is refused");
}

static void t_order(void)
{
    enum { NP = 4, NR = 2, NT = 7, N = NP * NR * NT };
    int ord[N];

    CHECK(db_order_shuffle(NP, NR, NT, 0, 1, ord, N) == N, "the full product");
    CHECK(db_order_shuffle(NP, NR, NT, 0, 1, ord, N - 1) == -1,
          "one short is refused, never truncated");
    CHECK(db_order_shuffle(0, NR, NT, 0, 1, ord, N) == -1, "a zero axis is refused");
    CHECK(db_order_shuffle(NP, NR, NT, 0, 1, NULL, N) == -1, "a null out is refused");

    /* A permutation, every rep, and reproducible from (seed, rep) alone. */
    for (int rep = 0; rep < 3; rep++) {
        int seen[N];
        memset(seen, 0, sizeof(seen));
        CHECK(db_order_shuffle(NP, NR, NT, rep, 0x5eed2828, ord, N) == N, "rep %d", rep);
        for (int i = 0; i < N; i++) {
            CHECK(ord[i] >= 0 && ord[i] < N, "rep %d entry %d in range", rep, i);
            seen[ord[i]]++;
        }
        for (int i = 0; i < N; i++)
            CHECK(seen[i] == 1, "rep %d visits cell %d exactly once", rep, i);
    }
    {
        int a[N], b[N];
        db_order_shuffle(NP, NR, NT, 1, 0x5eed2828, a, N);
        db_order_shuffle(NP, NR, NT, 1, 0x5eed2828, b, N);
        CHECK(memcmp(a, b, sizeof(a)) == 0, "the same (seed, rep) gives the same order");
        db_order_shuffle(NP, NR, NT, 2, 0x5eed2828, b, N);
        CHECK(memcmp(a, b, sizeof(a)) != 0, "a different rep gives a different order");
        db_order_shuffle(NP, NR, NT, 1, 0x1234, b, N);
        CHECK(memcmp(a, b, sizeof(a)) != 0, "a different seed gives a different order");
    }

    /* THE ENCODING IS THE CSV'S MEANING: path outermost, then imc_rel, then
     * rate. A reordered expansion silently re-labels every row of an
     * already-collected CSV. */
    db_order_shuffle(NP, NR, NT, 0, 7, ord, N);
    int hit_p3_r1_t6 = 0;
    for (int i = 0; i < N; i++) {
        const int p = ord[i] / (NR * NT);
        const int r = (ord[i] / NT) % NR;
        const int t = ord[i] % NT;
        CHECK(p >= 0 && p < NP && r >= 0 && r < NR && t >= 0 && t < NT,
              "entry %d decodes inside the matrix", i);
        if (p == 3 && r == 1 && t == 6) hit_p3_r1_t6 = 1;
    }
    CHECK(hit_p3_r1_t6, "the last cell of the product is reachable");
    CHECK(((3 * NR + 1) * NT + 6) == N - 1,
          "the encoding puts (path 3, rel 1, rate 6) last");
}

int main(void)
{
    t_vocab();
    t_cset();
    t_ladder();
    t_gates();
    t_csv();
    t_order();
    printf(fails ? "db_plan_test: %d FAILURE(S)\n" : "db_plan_test: ok\n", fails);
    return fails ? 1 : 0;
}
