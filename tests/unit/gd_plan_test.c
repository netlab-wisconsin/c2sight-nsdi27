/**
 * File: tests/unit/gd_plan_test.c
 * Author: Peichen Guo (harness scaffolded with Claude)
 * Description:
 *   The DECISION half of cha_imc_bottleneck's legacy InterC implementation
 *   (gd_plan.c): the placement vocabulary, the rung ladder, the companion-CHA
 *   selector, the gate judge, the frozen result.csv schema and the cell order.
 *   Spec: doc/specs/2026-08-28-cha-imc-bottleneck-ds.zh.md;
 *   execution plan §8, §9. No root, no PMU, no FPGA, no thread.
 *
 *   WHY THESE ARE THE CHECKS THAT MATTER. On the rig every one of these
 *   functions is only ever exercised through cells that PASS: a gate that
 *   never fires, a companion set that is never wrong, a schema nobody counts.
 *   The failure paths decide whether a bad cell reaches result.csv wearing
 *   gate_flags = 0, and there is no hardware check for any of them.
 *
 *   What is pinned:
 *     1. GD_CSV_HEADER still has GD_CSV_NCOL columns, and a FORMATTED row has
 *        the same count -- a silent widening on one side is how two readers of
 *        one CSV drift apart.
 *     2. A NaN double leaves the row as the EMPTY field, never as 0. A reader
 *        that sees 0.0 cannot tell "measured zero" from "never opened".
 *     3. loc_rel round-trips, and cha_same / imc_same / cha_mode are right for
 *        all four placements -- cha_mode is a FUNCTION of the placement and
 *        nothing may set it per cell.
 *     4. The rung ladder round-trips, sentinels included, and a bad token is a
 *        refusal rather than a 0.0 fraction the pacer would read as ballast.
 *     5. gd_pick_alt_box / gd_pick_companions on a SYNTHETIC table that
 *        reproduces this machine (CHA 0-15 -> boxes {0,2}, CHA 16-31 -> {4,6}):
 *        an out-of-Y --pool-cha-y is REFUSED, because an unreachable companion
 *        generates no traffic and traffic that was never generated has no
 *        share to fail a placement gate with. DS and DD share one weight_id.
 *     6. gd_gates: a clean cell is 0; each gate fires on exactly its own input
 *        and on nothing else; the parked rung skips the six gates that have no
 *        pressure to judge; and a MISSING witness SETS its gate rather than
 *        passing by NaN comparison.
 *     7. gd_order_shuffle is a permutation, is reproducible from (seed, rep),
 *        and gives each rep its own order.
 */
#include <math.h>
#include <stdio.h>
#include <string.h>

#include "../../src/experiments/cha_imc_bottleneck/gd_plan.h"

static int fails;
#define CHECK(c, ...)                                                   \
    do {                                                                \
        if (!(c)) {                                                     \
            fails++;                                                    \
            fprintf(stderr, "FAIL %s:%d: ", __FILE__, __LINE__);        \
            fprintf(stderr, __VA_ARGS__);                               \
            fputc('\n', stderr);                                        \
        }                                                               \
    } while (0)

/* ---------------------------------------------------------- vocabulary -- */

static void test_loc(void)
{
    static const struct {
        gd_loc_t    l;
        const char *name;
        int         cha_same, imc_same;
        const char *mode;
    } T[] = {
        { GD_SS, "SS", 1, 1, "single" },
        { GD_SD, "SD", 1, 0, "single" },
        { GD_DS, "DS", 0, 1, "spread" },
        { GD_DD, "DD", 0, 0, "spread" },
    };

    for (int i = 0; i < GD_LOC_N; i++) {
        gd_loc_t back;
        CHECK(strcmp(gd_loc_name(T[i].l), T[i].name) == 0,
              "loc %d names '%s', want '%s'", i, gd_loc_name(T[i].l), T[i].name);
        CHECK(gd_loc_parse(T[i].name, &back) == 0 && back == T[i].l,
              "'%s' must parse back to itself", T[i].name);
        CHECK(gd_loc_cha_same(T[i].l) == T[i].cha_same,
              "%s cha_same = %d", T[i].name, gd_loc_cha_same(T[i].l));
        CHECK(gd_loc_imc_same(T[i].l) == T[i].imc_same,
              "%s imc_same = %d", T[i].name, gd_loc_imc_same(T[i].l));
        CHECK(strcmp(gd_cha_mode_name(T[i].l), T[i].mode) == 0,
              "%s cha_mode = '%s', want '%s'", T[i].name,
              gd_cha_mode_name(T[i].l), T[i].mode);
    }

    /* Case-insensitive in, canonical out: the CSV vocabulary stays
     * single-valued whatever the campaign runner passed through. */
    gd_loc_t l;
    CHECK(gd_loc_parse("ds", &l) == 0 && l == GD_DS, "lower case must parse");
    CHECK(gd_loc_parse("Dd", &l) == 0 && l == GD_DD, "mixed case must parse");
    CHECK(gd_loc_parse("SX", &l) == -1, "an unknown placement is refused");
    CHECK(gd_loc_parse("", &l) == -1,   "the empty string is refused");
    CHECK(gd_loc_parse(NULL, &l) == -1, "NULL is refused");
    CHECK(strcmp(gd_loc_name((gd_loc_t)GD_LOC_N), "?") == 0, "out of range names '?'");
    CHECK(strcmp(gd_cha_mode_name((gd_loc_t)GD_LOC_N), "?") == 0, "...and modes '?'");
}

static void test_rungs(void)
{
    char buf[32];

    /* Every rung the ladder actually has must survive name -> parse -> name. */
    for (int i = 0; i < GD_NRUNG; i++) {
        double frac = GD_RUNGS[i], back = 0.0;
        gd_rung_name(frac, buf, sizeof buf);
        CHECK(gd_rung_parse(buf, &back) == 0, "rung '%s' must parse", buf);
        CHECK(back == frac, "rung '%s' round trip: %g != %g", buf, back, frac);
    }

    /* The two sentinels are reachable by NAME only. */
    gd_rung_name(GD_RUNG_PARKED, buf, sizeof buf);
    CHECK(strcmp(buf, "parked") == 0, "parked names '%s'", buf);
    gd_rung_name(GD_RUNG_UNPACED, buf, sizeof buf);
    CHECK(strcmp(buf, "unpaced") == 0, "unpaced names '%s'", buf);

    double v = 0.0;
    CHECK(gd_rung_parse("PARKED", &v) == 0 && v == GD_RUNG_PARKED, "case-insensitive");
    CHECK(gd_rung_parse("Unpaced", &v) == 0 && v == GD_RUNG_UNPACED, "case-insensitive");
    CHECK(gd_rung_parse("0.125", &v) == 0 && v == 0.125, "0.125 must parse exactly");
    gd_rung_name(1.00, buf, sizeof buf);
    CHECK(strcmp(buf, "1") == 0, "1.00 spells '%s'", buf);

    /* A bad token must be a REFUSAL. atoi would map "abc" to 0.0, a fraction
     * the ladder does not have and the pacer would read as ballast. And the
     * sentinels may not be spelled numerically: a typo would otherwise become
     * a legitimate-looking unpaced cell nobody could reconstruct. */
    CHECK(gd_rung_parse("abc", &v) == -1,  "'abc' is not a rung");
    CHECK(gd_rung_parse("0.5x", &v) == -1, "trailing garbage is refused");
    CHECK(gd_rung_parse("", &v) == -1,     "the empty token is refused");
    CHECK(gd_rung_parse("0", &v) == -1,    "a zero fraction is not a rung");
    CHECK(gd_rung_parse("-1", &v) == -1,   "the sentinel may not be spelled as a number");
    CHECK(gd_rung_parse("-2", &v) == -1,   "...nor the other one");
    CHECK(gd_rung_parse("nan", &v) == -1,  "NaN is refused");
    CHECK(gd_rung_parse("inf", &v) == -1,  "inf is refused");
    CHECK(gd_rung_parse(NULL, &v) == -1,   "NULL is refused");
}

/* ------------------------------------------------- companion selection -- */

/* This machine: a CHA reaches only HALF the controllers -- CHA 0..15 reach
 * boxes {0, 2} and CHA 16..31 reach {4, 6}. The odd boxes are the unpopulated
 * second channel of each controller. (memory: PA->IMC map + CHA-bit-4
 * identity; doc/opened_issues/imc_pa_mapping/README.md.) */
#define GDT_NCHA 32
#define GDT_NBOX 8

static void mkreach(uint8_t *r)
{
    memset(r, 0, (size_t)GDT_NCHA * GDT_NBOX);
    for (int c = 0; c < GDT_NCHA; c++) {
        int lo = (c < 16) ? 0 : 4;
        r[(size_t)c * GDT_NBOX + lo]     = 1;
        r[(size_t)c * GDT_NBOX + lo + 2] = 1;
    }
}

static void test_companions(void)
{
    uint8_t reach[GDT_NCHA * GDT_NBOX];
    mkreach(reach);

    /* --- the alternate controller D ---------------------------------- */
    CHECK(gd_pick_alt_box(reach, GDT_NCHA, GDT_NBOX, 15, 2) == 0,
          "X=15 M=2 -> D=0, got %d", gd_pick_alt_box(reach, GDT_NCHA, GDT_NBOX, 15, 2));
    CHECK(gd_pick_alt_box(reach, GDT_NCHA, GDT_NBOX, 15, 0) == 2, "X=15 M=0 -> D=2");
    CHECK(gd_pick_alt_box(reach, GDT_NCHA, GDT_NBOX, 20, 4) == 6, "X=20 M=4 -> D=6");
    CHECK(gd_pick_alt_box(reach, GDT_NCHA, GDT_NBOX, -1, 2) == -1, "a bad CHA is refused");
    CHECK(gd_pick_alt_box(reach, GDT_NCHA, GDT_NBOX, 15, 9) == -1, "a bad box is refused");
    CHECK(gd_pick_alt_box(NULL, GDT_NCHA, GDT_NBOX, 15, 2) == -1, "NULL table is refused");

    /* A CHA that reaches only M leaves SD and DD unbuildable IN PRINCIPLE --
     * the figure stays BLANK, it never becomes a zero. */
    uint8_t one[GDT_NCHA * GDT_NBOX];
    mkreach(one);
    one[(size_t)15 * GDT_NBOX + 0] = 0;
    CHECK(gd_pick_alt_box(one, GDT_NCHA, GDT_NBOX, 15, 2) == -1,
          "a CHA that reaches only M has no alternate controller");

    /* --- the companion set Y ----------------------------------------- */
    gd_cha_set_t y;
    int n = gd_pick_companions(reach, GDT_NCHA, GDT_NBOX, 15, 2, 0, NULL, 0, 0, &y);
    CHECK(n == 15, "Y for X=15, M=2, D=0 must be {0..14}, got n = %d", n);
    CHECK(y.n == n, "the set carries its own count");
    for (int i = 0; i < n; i++)
        CHECK(y.cha[i] == i, "Y[%d] = %d, want %d (ascending, X excluded)", i, y.cha[i], i);

    /* Y is a function of (X, M, D) and the membership test is symmetric in the
     * two boxes -- which is exactly why the DS arm and the DD arm spread over
     * ONE companion set and carry ONE weight_id. */
    gd_cha_set_t ds, dd;
    CHECK(gd_pick_companions(reach, GDT_NCHA, GDT_NBOX, 15, 2, 0, NULL, 0, 0, &ds) == 15,
          "DS arm builds Y");
    CHECK(gd_pick_companions(reach, GDT_NCHA, GDT_NBOX, 15, 0, 2, NULL, 0, 0, &dd) == 15,
          "DD arm builds Y");
    CHECK(memcmp(ds.cha, dd.cha, (size_t)ds.n * sizeof ds.cha[0]) == 0,
          "DS and DD must share the companion members");
    CHECK(ds.weight_id == dd.weight_id,
          "DS and DD must share weight_id (0x%016llx vs 0x%016llx)",
          (unsigned long long)ds.weight_id, (unsigned long long)dd.weight_id);
    CHECK(ds.weight_id != 0, "weight_id is never the degenerate 0");

    /* --pool-cha-y may only NARROW Y. CHA 20 is in the other half of the CHA
     * space: it cannot reach box 2 or box 0 at all, so its DS and DD pools
     * would be empty-but-plausible and EVERY placement gate would still pass.
     * That is a REFUSAL, not a silent drop. */
    const int bad_pick[2] = { 0, 20 };
    CHECK(gd_pick_companions(reach, GDT_NCHA, GDT_NBOX, 15, 2, 0,
                             bad_pick, 2, 0, &y) == -1,
          "a --pool-cha-y containing CHA 20 must be refused");

    /* X itself is not in Y, and a repeat would be double-counted by the pool
     * splitter. */
    const int self_pick[1] = { 15 };
    CHECK(gd_pick_companions(reach, GDT_NCHA, GDT_NBOX, 15, 2, 0,
                             self_pick, 1, 0, &y) == -1, "X may not be its own companion");
    const int dup_pick[2] = { 3, 3 };
    CHECK(gd_pick_companions(reach, GDT_NCHA, GDT_NBOX, 15, 2, 0,
                             dup_pick, 2, 0, &y) == -1, "a repeated companion is refused");

    /* A legal narrowing sorts, so weight_id is a property of the SET and not
     * of the order the operator typed. */
    const int p1[3] = { 5, 2, 9 };
    const int p2[3] = { 9, 5, 2 };
    gd_cha_set_t a, b;
    CHECK(gd_pick_companions(reach, GDT_NCHA, GDT_NBOX, 15, 2, 0, p1, 3, 0, &a) == 3,
          "a legal narrowing is accepted");
    CHECK(a.cha[0] == 2 && a.cha[1] == 5 && a.cha[2] == 9, "the members are sorted");
    CHECK(gd_pick_companions(reach, GDT_NCHA, GDT_NBOX, 15, 2, 0, p2, 3, 0, &b) == 3,
          "...in either typing order");
    CHECK(a.weight_id == b.weight_id, "weight_id ignores the typing order");
    CHECK(a.weight_id != ds.weight_id, "a narrower set gets a different weight_id");

    /* The cap keeps the LOWEST ids, so a capped run is a visible prefix of the
     * uncapped one. */
    gd_cha_set_t cap;
    CHECK(gd_pick_companions(reach, GDT_NCHA, GDT_NBOX, 15, 2, 0, NULL, 0, 4, &cap) == 4,
          "max_n caps the set");
    CHECK(cap.cha[0] == 0 && cap.cha[3] == 3, "the cap keeps the lowest ids");
    CHECK(cap.weight_id != ds.weight_id, "a capped set is a different set");

    /* Bad arguments. */
    CHECK(gd_pick_companions(reach, GDT_NCHA, GDT_NBOX, 15, 2, 2, NULL, 0, 0, &y) == -1,
          "M == D is refused");
    CHECK(gd_pick_companions(reach, GDT_NCHA, GDT_NBOX, 99, 2, 0, NULL, 0, 0, &y) == -1,
          "a bad CHA is refused");
    CHECK(gd_pick_companions(reach, GDT_NCHA, GDT_NBOX, 15, 2, 0, NULL, 3, 0, &y) == -1,
          "nrestrict without a list is refused");
    CHECK(gd_pick_companions(reach, GDT_NCHA, GDT_NBOX, 15, 2, 0, NULL, 0, 0, NULL) == -1,
          "NULL out is refused");

    /* n == 0 is not an error, it is "these four cells are not comparable" and
     * the caller performs the matrix deletion. */
    uint8_t lonely[GDT_NCHA * GDT_NBOX];
    memset(lonely, 0, sizeof lonely);
    lonely[(size_t)15 * GDT_NBOX + 0] = 1;
    lonely[(size_t)15 * GDT_NBOX + 2] = 1;
    CHECK(gd_pick_companions(lonely, GDT_NCHA, GDT_NBOX, 15, 2, 0, NULL, 0, 0, &y) == 0,
          "no companion is an empty set, not an error");
}

/* ---------------------------------------------------------- gate names -- */

static void test_gate_names(void)
{
    for (unsigned b = 1; b; b <<= 1) {
        const char *nm = gd_gate_name(b);
        if (b & GD_G_ALL) CHECK(strcmp(nm, "?") != 0, "bit 0x%x must have a name", b);
        else              CHECK(strcmp(nm, "?") == 0, "bit 0x%x must not have one", b);
    }
    /* A MASK has no single name; answering with the lowest member would let
     * report.txt print a half-truth. */
    CHECK(strcmp(gd_gate_name(GD_G_RATE | GD_G_FREQ), "?") == 0, "a mask has no name");
    CHECK(strcmp(gd_gate_name(0), "?") == 0, "0 has no name");
}

/* ---------------------------------------------------------- the gates -- */

/* A cell that passes everything, on a real (paced) rung of a `single` arm. */
static void clean(gd_metrics_t *m)
{
    memset(m, 0, sizeof(*m));
    m->loc               = GD_SS;
    m->target_frac       = 0.50;
    m->probe_hit_per_op  = 0.01;
    m->probe_dir_per_op  = 1.00;
    m->press_hit_per_op  = 0.02;
    m->press_dir_per_op  = 0.99;
    m->cha_share         = 0.99;
    m->cha_l1            = 0.05;
    m->imc_share         = 0.97;
    m->imc_other         = 0.03;
    m->cas_per_op        = 1.02;
    m->m2m_per_op        = 1.01;
    m->achieved_bps      = 1.00e9;
    m->target_bps        = 1.00e9;
    m->press_starved     = 0;
    m->probe_starved     = 0;
    m->disjoint_ok       = 1;
    m->solo_before_p50   = 100.0;
    m->solo_after_p50    = 100.5;
    m->ramp_floor_ns     = 24.0;
    m->solo_cas_rd       = 1.0e6;
    m->loaded_cas_rd     = 1.0e8;
    /* A `base`-pass cell. The `queue` pass programs TOR/RxC and RPQ/WPQ
     * instead, so it carries none of the path-identity or memory-side
     * witnesses, and the five gates that need them must NOT be judged there --
     * see the witness_pass block at the end of test_gates(). */
    m->witness_pass      = 1;
    m->inherited         = 0;
}

/* Run the judge and demand EXACTLY @want -- "fires on its own input and on
 * nothing else" is the half that a hand-read of the source keeps getting
 * wrong. */
static void expect(const char *what, const gd_metrics_t *m, unsigned want)
{
    gd_thresh_t t;
    gd_thresh_default(&t);
    unsigned g = gd_gates(m, &t);
    CHECK(g == want, "%s: gates = 0x%04x, want 0x%04x", what, g, want);
}

static void test_gates(void)
{
    gd_thresh_t t;
    gd_metrics_t m;
    gd_thresh_default(&t);

    /* Nothing judged is not an empty verdict, it is a total one. */
    CHECK(gd_gates(NULL, &t) == GD_G_ALL, "NULL metrics -> every gate fails");
    clean(&m);
    CHECK(gd_gates(&m, NULL) == GD_G_ALL, "NULL thresholds -> every gate fails");

    expect("a clean cell", &m, 0);

    /* Run-level bits pass through UNCHANGED and are never cleared. */
    clean(&m); m.inherited = GD_G_MAP_EPOCH;  expect("inherited map epoch", &m, GD_G_MAP_EPOCH);
    clean(&m); m.inherited = GD_G_IMC_MODEL;  expect("inherited imc model", &m, GD_G_IMC_MODEL);
    /* G_PASS_MATCH belongs to the reducer: gd_gates never raises it itself. */
    clean(&m); m.inherited = GD_G_PASS_MATCH; expect("inherited pass match", &m, GD_G_PASS_MATCH);

    /* --- one gate at a time ------------------------------------------- */
    clean(&m); m.probe_hit_per_op = 0.50;  expect("hot probe", &m, GD_G_COLD_PROBE);
    clean(&m); m.probe_dir_per_op = 0.10;  expect("probe missed the directory", &m, GD_G_COLD_PROBE);
    clean(&m); m.press_hit_per_op = 0.50;  expect("hot pressure", &m, GD_G_COLD_PRESS);
    clean(&m); m.press_dir_per_op = 0.10;  expect("pressure missed the directory", &m, GD_G_COLD_PRESS);
    clean(&m); m.cas_per_op = 0.10;        expect("too little CAS", &m, GD_G_MEMORY);
    clean(&m); m.cas_per_op = 3.00;        expect("too much CAS", &m, GD_G_MEMORY);
    clean(&m); m.m2m_per_op = 3.00;        expect("M2M out of band", &m, GD_G_MEMORY);
    clean(&m); m.cha_share  = 0.50;        expect("single arm missed CHA X", &m, GD_G_LOC_CHA);
    clean(&m); m.imc_share  = 0.50;        expect("target box under-served", &m, GD_G_LOC_IMC);
    clean(&m); m.imc_other  = 0.50;        expect("a heavy tail on other boxes", &m, GD_G_LOC_IMC);
    clean(&m); m.disjoint_ok = 0;          expect("probe/pressure shared a line", &m, GD_G_DISJOINT);
    clean(&m); m.press_starved = 1;        expect("pressure wrapped", &m, GD_G_NO_REUSE);
    clean(&m); m.probe_starved = 1;        expect("probe wrapped", &m, GD_G_NO_REUSE);
    clean(&m); m.achieved_bps = 0.50e9;    expect("under the rung", &m, GD_G_RATE);
    clean(&m); m.achieved_bps = 2.00e9;    expect("over the rung", &m, GD_G_RATE);
    clean(&m); m.target_bps = 0.0;         expect("no ceiling for this placement", &m, GD_G_RATE);
    clean(&m); m.solo_after_p50 = 140.0;   expect("the solo brackets disagree", &m, GD_G_SOLO_DRIFT);
    clean(&m); m.ramp_floor_ns = 40.0;     expect("the probe core was slow", &m, GD_G_FREQ);
    clean(&m); m.solo_cas_rd = 5.0e7;      expect("foreign traffic moved", &m, GD_G_IDLE);

    /* The drift allowance is max(3 ns, 3 %), so 2 ns on a 100 ns solo passes
     * and 4 ns on a 100 ns solo does not; at 1000 ns the relative half rules. */
    clean(&m); m.solo_after_p50 = 102.0;  expect("2 ns of drift", &m, 0);
    clean(&m); m.solo_after_p50 = 105.0;  expect("5 ns of drift", &m, GD_G_SOLO_DRIFT);
    clean(&m); m.solo_before_p50 = 1000.0; m.solo_after_p50 = 1020.0;
    expect("20 ns of drift on a 1 us solo", &m, 0);

    /* The `spread` arms are judged on the L1 distance, not on the share. */
    clean(&m); m.loc = GD_DS; m.cha_share = 0.0;
    expect("a spread arm ignores cha_share", &m, 0);
    clean(&m); m.loc = GD_DD; m.cha_l1 = 0.50;
    expect("a spread arm off its planned weights", &m, GD_G_LOC_CHA);

    /* --- a MISSING witness SETS its gate ------------------------------
     * Every IEEE comparison against NaN is false, so a plain `>` test would
     * report "the counter never opened" as a pass. */
    clean(&m); m.probe_hit_per_op = NAN;  expect("NaN probe hit", &m, GD_G_COLD_PROBE);
    clean(&m); m.probe_dir_per_op = NAN;  expect("NaN probe dir", &m, GD_G_COLD_PROBE);
    clean(&m); m.press_dir_per_op = NAN;  expect("NaN pressure dir", &m, GD_G_COLD_PRESS);
    clean(&m); m.cas_per_op = NAN;        expect("NaN CAS", &m, GD_G_MEMORY);
    clean(&m); m.cha_share = NAN;         expect("NaN CHA share", &m, GD_G_LOC_CHA);
    clean(&m); m.loc = GD_DS; m.cha_l1 = NAN;
    expect("NaN spread L1", &m, GD_G_LOC_CHA);
    clean(&m); m.imc_share = NAN;         expect("NaN IMC share", &m, GD_G_LOC_IMC);
    clean(&m); m.imc_other = NAN;         expect("NaN IMC tail", &m, GD_G_LOC_IMC);
    clean(&m); m.achieved_bps = NAN;      expect("NaN achieved rate", &m, GD_G_RATE);
    clean(&m); m.target_bps = NAN;        expect("NaN target rate", &m, GD_G_RATE);
    clean(&m); m.solo_before_p50 = NAN;   expect("NaN solo bracket", &m, GD_G_SOLO_DRIFT);
    clean(&m); m.ramp_floor_ns = NAN;     expect("NaN ramp floor", &m, GD_G_FREQ);
    clean(&m); m.solo_cas_rd = NAN;       expect("NaN ambient CAS", &m, GD_G_IDLE);
    clean(&m); m.loaded_cas_rd = NAN;     expect("NaN loaded CAS", &m, GD_G_IDLE);

    /* The ONE documented exception: the M2M boxes are corroboration, not the
     * iMC CAS witness's replacement, so a NaN there is UNMEASURED. */
    clean(&m); m.m2m_per_op = NAN;        expect("NaN M2M is not a failure", &m, 0);

    /* --- the parked rung ----------------------------------------------
     * The workers run BALLAST: no line is touched, no op completes, no rate is
     * asked for. The six gates that need pressure are skipped, and the five
     * that do not still apply. */
    clean(&m);
    m.target_frac    = GD_RUNG_PARKED;
    m.press_hit_per_op = NAN; m.press_dir_per_op = NAN;
    m.cas_per_op = NAN;       m.m2m_per_op = NAN;
    m.cha_share = NAN;        m.cha_l1 = NAN;
    m.imc_share = NAN;        m.imc_other = NAN;
    m.achieved_bps = NAN;     m.target_bps = NAN;
    m.solo_cas_rd = NAN;      m.loaded_cas_rd = NAN;
    expect("a parked cell with no pressure witness at all", &m, 0);

    /* ...and the parked rung does NOT excuse the five that survive it. */
    clean(&m); m.target_frac = GD_RUNG_PARKED; m.probe_hit_per_op = 0.50;
    expect("a hot probe on the parked rung", &m, GD_G_COLD_PROBE);
    clean(&m); m.target_frac = GD_RUNG_PARKED; m.disjoint_ok = 0;
    expect("a shared line on the parked rung", &m, GD_G_DISJOINT);
    clean(&m); m.target_frac = GD_RUNG_PARKED; m.probe_starved = 1;
    expect("a wrap on the parked rung", &m, GD_G_NO_REUSE);
    clean(&m); m.target_frac = GD_RUNG_PARKED; m.solo_after_p50 = 140.0;
    expect("solo drift on the parked rung", &m, GD_G_SOLO_DRIFT);
    clean(&m); m.target_frac = GD_RUNG_PARKED; m.ramp_floor_ns = 40.0;
    expect("a slow core on the parked rung", &m, GD_G_FREQ);

    /* The unpaced rung asks for no target, so only G_RATE is skipped. */
    clean(&m); m.target_frac = GD_RUNG_UNPACED; m.achieved_bps = NAN; m.target_bps = NAN;
    expect("an unpaced cell has no rate to miss", &m, 0);
    clean(&m); m.target_frac = GD_RUNG_UNPACED; m.cas_per_op = NAN;
    expect("...but it still has to reach memory", &m, GD_G_MEMORY);
    /* ---- witness_pass: the `queue` pass judges only what it measured ----
     * Reading a `queue` window through the `base` slot enums does not fail, it
     * returns a different physical quantity (an RPQ occupancy in uncore cycles
     * read as a CAS count came out as 130 GB/s once). So the five witness
     * gates are not judged with witness_pass == 0 -- and the pass-independent
     * ones still are, which is the half that keeps this from being a hole. */
    clean(&m);
    m.witness_pass = 0;
    m.probe_hit_per_op = NAN;
    m.probe_dir_per_op = NAN;
    m.press_hit_per_op = NAN;
    m.press_dir_per_op = NAN;
    m.cas_per_op       = NAN;
    m.m2m_per_op       = NAN;
    m.imc_share        = NAN;
    m.imc_other        = NAN;
    m.solo_cas_rd      = NAN;
    m.loaded_cas_rd    = NAN;
    expect("a queue-pass cell with every witness absent", &m, 0);

    /* ...and the CHA placement witness DOES survive the pass (TOR_INSERTS.RRQ
     * stands in for DIR_LOOKUP), so G_LOC_CHA is still judged there. */
    m.cha_share = 0.50;
    expect("a queue-pass cell whose pressure missed CHA X", &m, GD_G_LOC_CHA);

    clean(&m);
    m.witness_pass = 0;
    m.solo_before_p50 = 100.0;
    m.solo_after_p50  = 130.0;
    expect("a queue-pass cell still owes the solo bracket", &m, GD_G_SOLO_DRIFT);

    clean(&m);
    m.witness_pass = 0;
    m.press_starved = 1;
    expect("a queue-pass cell still owes the no-reuse gate", &m, GD_G_NO_REUSE);

}

/* --------------------------------------------------------- the schema -- */

static int count_empty(const char *line)
{
    int n = 0;
    for (const char *p = line;;) {
        const char *q = strchr(p, ',');
        size_t len = q ? (size_t)(q - p) : strlen(p);
        if (len == 0) n++;
        if (!q) break;
        p = q + 1;
    }
    return n;
}

/* Every column of gd_row_t that gd_row_fmt writes with gd_add_d(), i.e. every
 * column a NaN may empty. Counted by hand off ds §7.1 so the test and the
 * writer cannot drift together. */
#define GD_NDOUBLE_COL 29

static void test_schema(void)
{
    /* The header keeps its frozen width. */
    CHECK(gd_csv_count_fields(GD_CSV_HEADER) == GD_CSV_NCOL,
          "GD_CSV_HEADER has %d columns, GD_CSV_NCOL says %d",
          gd_csv_count_fields(GD_CSV_HEADER), GD_CSV_NCOL);

    char buf[2048];
    gd_row_t r;

    /* A fully populated row: same width as the header. */
    memset(&r, 0, sizeof r);
    r.run_id = "r"; r.git_sha = "abc1234"; r.host_id = "h"; r.boot_id = "b";
    r.logical_cell_id = "SS.0.5"; r.pass_id = "p1";
    r.mapping_epoch = "e"; r.map_sha = "deadbeef";
    r.loc = GD_SS; r.pressure_cha_id = -1; r.pf_0x1a4 = 0x2f;
    r.imc_model_id = 0x0123456789abcdefull;
    r.gate_flags = GD_G_RATE;
    int c = gd_row_fmt(&r, buf, sizeof buf);
    CHECK(c > 0 && (size_t)c < sizeof buf, "the row must fit, len = %d", c);
    CHECK(gd_csv_count_fields(buf) == GD_CSV_NCOL,
          "a formatted row has %d columns, want %d", gd_csv_count_fields(buf), GD_CSV_NCOL);
    CHECK((int)strlen(buf) == c, "gd_row_fmt returns the snprintf length");
    CHECK(strstr(buf, ",SS,single,") != NULL, "loc and cha_mode are spelled, not numbered");
    CHECK(strstr(buf, ",0x0123456789abcdef,") != NULL, "the ids are fixed-width hex");
    CHECK(strstr(buf, ",0x0200") != NULL, "gate_flags is four hex digits");
    CHECK(count_empty(buf) == 0, "a fully populated row has no empty field");

    /* A NaN double must leave the row as the EMPTY field, never as 0 -- a
     * reader that sees 0.0 cannot tell "measured zero" from "never opened". */
    r.pressure_target_frac = r.pressure_target_gbps = r.pressure_target_mops = NAN;
    r.pressure_achieved_mops = r.pressure_lookup_per_op = NAN;
    r.pressure_hit_per_op = r.pressure_dir_per_op = NAN;
    r.pressure_gdir_mops = r.pressure_dram_gbps = NAN;
    r.solo_before_p50_ns = r.solo_after_p50_ns = r.matched_solo_p50_ns = NAN;
    r.loaded_p25_ns = r.loaded_p50_ns = r.loaded_p75_ns = NAN;
    r.loaded_p95_ns = r.loaded_p99_ns = r.delta_p50_ns = NAN;
    r.cha_tor_inserts = r.cha_tor_occupancy = NAN;
    r.cha_ingress_inserts = r.cha_ingress_rejects = NAN;
    r.m2m_dir_lookup = r.m2m_imc_reads = NAN;
    r.imc_cas_rd = r.imc_cas_wr = r.imc_rpq_inserts = r.imc_rpq_occupancy = NAN;
    r.probe_core_khz = NAN;
    c = gd_row_fmt(&r, buf, sizeof buf);
    CHECK(gd_csv_count_fields(buf) == GD_CSV_NCOL,
          "an all-NaN row keeps its width, got %d", gd_csv_count_fields(buf));
    CHECK(count_empty(buf) == GD_NDOUBLE_COL,
          "an all-NaN row must have %d EMPTY fields, found %d",
          GD_NDOUBLE_COL, count_empty(buf));
    CHECK(strstr(buf, "nan") == NULL && strstr(buf, "NaN") == NULL,
          "a NaN column is empty, not the string 'nan'");
    CHECK(strstr(buf, ",,") != NULL, "adjacent NaN columns collapse to ',,'");

    /* A NULL string is EMPTY too: glibc's "(null)" would parse as data. */
    memset(&r, 0, sizeof r);
    r.loc = GD_SS;
    c = gd_row_fmt(&r, buf, sizeof buf);
    CHECK(c > 0, "an all-default row is still a row, len = %d", c);
    CHECK(gd_csv_count_fields(buf) == GD_CSV_NCOL, "an all-default row keeps its width");
    CHECK(strstr(buf, "(null)") == NULL, "a NULL string column is empty");

    /* Truncation is snprintf's contract, not a silent short row. */
    char tiny[16];
    int full = gd_row_fmt(&r, buf, sizeof buf);
    CHECK(gd_row_fmt(&r, tiny, sizeof tiny) == full,
          "a short buffer still returns the full length");
    CHECK(strlen(tiny) < sizeof tiny, "...and never overruns");
    CHECK(gd_row_fmt(NULL, buf, sizeof buf) == 0 && buf[0] == '\0',
          "a NULL row writes nothing");

    /* gd_csv_count_fields itself. */
    CHECK(gd_csv_count_fields("a") == 1, "one field");
    CHECK(gd_csv_count_fields("a,b,") == 3, "a trailing comma is a third field");
    CHECK(gd_csv_count_fields("") == 0, "the empty line has no fields");
    CHECK(gd_csv_count_fields(NULL) == 0, "NULL has no fields");
}

/* ---------------------------------------------------------- cell order -- */

static void test_order(void)
{
    const int nloc = GD_LOC_N, nrung = GD_NRUNG, total = nloc * nrung;
    int a[GD_LOC_N * GD_NRUNG], b[GD_LOC_N * GD_NRUNG], c[GD_LOC_N * GD_NRUNG];
    char seen[GD_LOC_N * GD_NRUNG];

    CHECK(gd_order_shuffle(nloc, nrung, 0, 0xF00Dull, a, total) == total,
          "the order covers the whole product");

    /* A PERMUTATION: every (loc, rung) pair exactly once. A shuffle that drops
     * a cell would silently shrink the matrix. */
    memset(seen, 0, sizeof seen);
    for (int i = 0; i < total; i++) {
        CHECK(a[i] >= 0 && a[i] < total, "entry %d = %d is out of range", i, a[i]);
        if (a[i] >= 0 && a[i] < total) {
            CHECK(!seen[a[i]], "entry %d repeats", a[i]);
            seen[a[i]] = 1;
        }
    }
    for (int i = 0; i < total; i++) CHECK(seen[i], "cell %d never appears", i);

    /* Deterministic in (seed, rep) -- the manifest freezes nothing else. */
    CHECK(gd_order_shuffle(nloc, nrung, 0, 0xF00Dull, b, total) == total, "replay");
    CHECK(memcmp(a, b, sizeof a) == 0, "same (seed, rep) -> same order");

    /* Each rep is its own ordering of the same product, not a rotation. */
    CHECK(gd_order_shuffle(nloc, nrung, 1, 0xF00Dull, c, total) == total, "rep 1");
    CHECK(memcmp(a, c, sizeof a) != 0, "rep 1 must differ from rep 0");
    CHECK(gd_order_shuffle(nloc, nrung, 0, 0xBEEFull, c, total) == total, "another seed");
    CHECK(memcmp(a, c, sizeof a) != 0, "another seed must differ");

    /* Refusals. */
    CHECK(gd_order_shuffle(nloc, nrung, 0, 1, a, total - 1) == -1, "a short buffer is refused");
    CHECK(gd_order_shuffle(0, nrung, 0, 1, a, total) == -1, "an empty axis is refused");
    CHECK(gd_order_shuffle(nloc, 0, 0, 1, a, total) == -1, "...either one");
    CHECK(gd_order_shuffle(nloc, nrung, 0, 1, NULL, total) == -1, "NULL out is refused");
}

int main(void)
{
    test_loc();
    test_rungs();
    test_companions();
    test_gate_names();
    test_gates();
    test_schema();
    test_order();
    if (fails) { fprintf(stderr, "gd_plan_test: %d FAILURES\n", fails); return 1; }
    printf("gd_plan_test: all checks passed\n");
    return 0;
}
