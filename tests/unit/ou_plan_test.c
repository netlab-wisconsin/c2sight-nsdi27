/**
 * File: tests/unit/ou_plan_test.c
 * Author: Peichen Guo (harness scaffolded with Claude)
 * Description:
 *   The pure half of the UPI-pressure x OSB experiment (ds
 *   2026-08-28-osb-upi-bwlat sections 4, 5.2, 5.3, 7).
 *
 *   FIVE THINGS ARE PINNED HERE BECAUSE NO HARDWARE GATE CAN SEE THEM:
 *
 *     1. THE CELL ORDER. gdir and hitme must be ADJACENT and share
 *        (rep, dir, rate, pass) -- the headline number is their difference,
 *        so anything that drifts between them lands straight in it. `off`
 *        must run ONE rung: repeated once per rung it would enter every fit
 *        as N independent x points that are all the same measurement.
 *     2. THE SEEDED ORDER IS REPRODUCIBLE. A campaign whose order cannot be
 *        replayed cannot be resumed or re-audited.
 *     3. THE SIGNED SUBTRACTION. A net counter below the noise band is a
 *        REJECT, and the value is returned unchanged. Clamping it to zero
 *        rewrites "this subtraction is invalid" as "the effect is small".
 *     4. THE GATE REQUIREMENT TABLE. A gdir row must not be asked to hit a
 *        HitMe entry it deliberately did not build, and a PARKED row must not
 *        be asked to prove a pressure direction it does not drive -- either
 *        mistake rejects the baseline the deltas are measured against.
 *     5. THE FROZEN SCHEMA v2 (62 columns), held to its own header, with the
 *        NA-writes-EMPTY rule: "this pass did not carry that counter" and
 *        "the counter read zero" must not collapse into one token.
 *
 *   No root, no FPGA, no counter, no thread.
 */
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../../src/experiments/osb_upi_bwlat/ou_plan.h"

static int fails;

#define CHECK(cond, ...) do {                                              \
    if (!(cond)) { fails++; printf("FAIL %s:%d ", __FILE__, __LINE__);     \
                   printf(__VA_ARGS__); printf("\n"); }                    \
} while (0)

/* ---------------------------------------------------------------- names -- */
static void test_names(void)
{
    CHECK(ou_dir_of("fwd") == OU_DIR_FWD, "dir fwd");
    CHECK(ou_dir_of("rev") == OU_DIR_REV, "dir rev");
    CHECK(ou_dir_of("bidir") == OU_DIR_BIDIR, "dir bidir");
    CHECK(ou_dir_of("off") == OU_DIR_OFF, "dir off");
    CHECK(ou_dir_of("forward") == -1, "an unknown direction must be refused");
    CHECK(ou_regime_of("gdir") == OU_REG_GDIR, "regime gdir");
    CHECK(ou_regime_of("hitme") == OU_REG_HITME, "regime hitme");
    CHECK(ou_pass_of("O") == OU_PASS_O && ou_pass_of("Q") == OU_PASS_Q &&
          ou_pass_of("C") == OU_PASS_C, "pass names");
    for (int d = 0; d < OU_DIR_N; d++)
        CHECK(ou_dir_of(ou_dir_name((ou_dir_t)d)) == d, "dir round trip %d", d);
    for (int w = 0; w < OU_WIN_N; w++)
        CHECK(strcmp(ou_window_name((ou_window_t)w), "?") != 0, "window %d", w);

    /* bidir drives BOTH halves; off drives neither. */
    CHECK(ou_dir_has_fwd(OU_DIR_FWD) && !ou_dir_has_rev(OU_DIR_FWD), "fwd half");
    CHECK(!ou_dir_has_fwd(OU_DIR_REV) && ou_dir_has_rev(OU_DIR_REV), "rev half");
    CHECK(ou_dir_has_fwd(OU_DIR_BIDIR) && ou_dir_has_rev(OU_DIR_BIDIR), "bidir");
    CHECK(!ou_dir_has_fwd(OU_DIR_OFF) && !ou_dir_has_rev(OU_DIR_OFF), "off");
}

/* --------------------------------------------------------------- ladder -- */
static void test_ladder(void)
{
    ou_ladder_t L;
    char why[128];
    int n = ou_ladder_parse("parked,0.10,0.50,unpaced", &L, why, sizeof why);
    CHECK(n == 4, "ladder length %d (%s)", n, why);
    CHECK(L.r[0].parked && !L.r[0].unpaced, "rung 0 parked");
    CHECK(fabs(L.r[1].frac - 0.10) < 1e-12, "rung 1 frac");
    CHECK(strcmp(L.r[1].name, "0.100") == 0, "rung 1 name '%s'", L.r[1].name);
    CHECK(L.r[3].unpaced && !L.r[3].parked, "rung 3 unpaced");

    CHECK(ou_ladder_parse("parked,0.5,0.500", &L, why, sizeof why) == -1,
          "a repeated rung must be refused, not silently doubled");
    CHECK(ou_ladder_parse("parked,1.5", &L, why, sizeof why) == -1, ">1 refused");
    CHECK(ou_ladder_parse("parked,0", &L, why, sizeof why) == -1, "0 refused");
    CHECK(ou_ladder_parse("parked,abc", &L, why, sizeof why) == -1, "text refused");
    CHECK(ou_ladder_parse("", &L, why, sizeof why) == -1, "empty refused");
}

/* --------------------------------------------------------------- matrix -- */
static void fill(ou_plan_req_t *q, const ou_ladder_t *L, int reps)
{
    memset(q, 0, sizeof *q);
    q->dirs[0] = OU_DIR_OFF;  q->dirs[1] = OU_DIR_FWD;
    q->dirs[2] = OU_DIR_REV;  q->dirs[3] = OU_DIR_BIDIR; q->ndir = 4;
    q->regimes[0] = OU_REG_GDIR; q->regimes[1] = OU_REG_HITME; q->nreg = 2;
    q->passes[0] = OU_PASS_O; q->passes[1] = OU_PASS_Q; q->npass = 2;
    q->ladder = L;
    q->reps = reps;
    q->seed = 20260828;
}

static void test_matrix(void)
{
    ou_ladder_t L; char why[160];
    ou_ladder_parse("parked,0.250,0.500,unpaced", &L, why, sizeof why);

    ou_plan_req_t q; fill(&q, &L, 3);
    static ou_matrix_t m;
    int n = ou_plan_build(&q, &m, why, sizeof why);

    /* off = 1 rung; the other three directions = 4 rungs each.
     * (1 + 3*4) rungs x 2 passes x 2 regimes x 3 reps. */
    int want = (1 + 3 * 4) * 2 * 2 * 3;
    CHECK(n == want, "cell count %d, want %d (%s)", n, want, why);

    /* 1a. gdir/hitme ADJACENT and matched on everything else. */
    int pairs = 0;
    for (int i = 0; i + 1 < m.n; i += 2) {
        const ou_cell_t *a = &m.c[i], *b = &m.c[i + 1];
        CHECK(a->regime != b->regime, "cells %d,%d are the same regime", i, i+1);
        CHECK(a->rep == b->rep && a->dir == b->dir && a->rate == b->rate &&
              a->pass == b->pass, "adjacent pair %d differs on a shared axis", i);
        pairs++;
    }
    CHECK(pairs * 2 == m.n, "the matrix is not a whole number of pairs");

    /* 1b. ou_plan_pair_of agrees with adjacency. */
    for (int i = 0; i < m.n; i++) {
        int j = ou_plan_pair_of(&m, i);
        CHECK(j == (i ^ 1), "pair_of(%d) = %d, want %d", i, j, i ^ 1);
    }

    /* 1c. `off` runs EXACTLY ONE rung, and it is the parked one. */
    int off_rungs_seen[OU_MAX_RATES]; memset(off_rungs_seen, 0, sizeof off_rungs_seen);
    int off_cells = 0;
    for (int i = 0; i < m.n; i++)
        if (m.c[i].dir == OU_DIR_OFF) { off_rungs_seen[m.c[i].rate] = 1; off_cells++; }
    int distinct = 0;
    for (int i = 0; i < L.n; i++) distinct += off_rungs_seen[i];
    CHECK(distinct == 1, "`off` used %d distinct rungs, want 1", distinct);
    CHECK(off_rungs_seen[0] == 1, "`off` must use the PARKED rung");
    CHECK(off_cells == 1 * 2 * 2 * 3, "off cell count %d", off_cells);

    /* 1d. every (rep, dir, rate, pass, regime) appears exactly once. */
    for (int i = 0; i < m.n; i++)
        for (int j = i + 1; j < m.n; j++)
            CHECK(!(m.c[i].rep == m.c[j].rep && m.c[i].dir == m.c[j].dir &&
                    m.c[i].rate == m.c[j].rate && m.c[i].pass == m.c[j].pass &&
                    m.c[i].regime == m.c[j].regime),
                  "duplicate cell at %d and %d (%s)", i, j, m.c[i].cell_id);

    /* 1e. order_idx is dense and in order; cell_id is unique. */
    for (int i = 0; i < m.n; i++) CHECK(m.c[i].order_idx == i, "order_idx %d", i);
    for (int i = 0; i < m.n; i++)
        for (int j = i + 1; j < m.n; j++)
            CHECK(strcmp(m.c[i].cell_id, m.c[j].cell_id) != 0,
                  "duplicate cell_id %s", m.c[i].cell_id);

    /* 1f. rep is OUTERMOST -- every cell of rep k precedes every cell of
     * rep k+1, so a monotone drift is spread over directions, not stacked
     * onto one of them. */
    int last_rep = -1;
    for (int i = 0; i < m.n; i++) {
        CHECK(m.c[i].rep >= last_rep, "rep went backwards at %d", i);
        last_rep = m.c[i].rep;
    }

    /* 1g. DIRECTION ROTATES with rep (the balanced Latin order). */
    int first_dir[3] = { -1, -1, -1 };
    for (int i = 0; i < m.n; i++)
        if (first_dir[m.c[i].rep] < 0) first_dir[m.c[i].rep] = (int)m.c[i].dir;
    CHECK(first_dir[0] != first_dir[1] && first_dir[1] != first_dir[2],
          "the direction block order did not rotate: %d %d %d",
          first_dir[0], first_dir[1], first_dir[2]);

    /* 2. THE SAME SEED GIVES THE SAME ORDER; a different one does not. */
    static ou_matrix_t m2, m3;
    ou_plan_build(&q, &m2, why, sizeof why);
    CHECK(m2.n == m.n && memcmp(m2.c, m.c, sizeof(ou_cell_t) * (size_t)m.n) == 0,
          "the same seed produced a different order");
    q.seed = 999;
    ou_plan_build(&q, &m3, why, sizeof why);
    CHECK(memcmp(m3.c, m.c, sizeof(ou_cell_t) * (size_t)m.n) != 0,
          "a different seed produced the identical order");

    /* refusals */
    q.seed = 20260828;
    q.ndir = 0;  CHECK(ou_plan_build(&q, &m2, why, sizeof why) == -1, "ndir 0");
    q.ndir = 4;
    q.dirs[1] = OU_DIR_OFF;
    CHECK(ou_plan_build(&q, &m2, why, sizeof why) == -1, "duplicate direction");
    q.dirs[1] = OU_DIR_FWD;
    q.reps = 0;  CHECK(ou_plan_build(&q, &m2, why, sizeof why) == -1, "reps 0");
    q.reps = 1;
    ou_ladder_t L2; ou_ladder_parse("0.500,unpaced", &L2, why, sizeof why);
    q.ladder = &L2;
    CHECK(ou_plan_build(&q, &m2, why, sizeof why) == -1,
          "`off` without a parked rung must be refused");
}

/* ---------------------------------------------------------------- gates -- */
static void test_gates(void)
{
    for (int i = 0; i < OU_G_N; i++)
        CHECK(strcmp(ou_gate_name(i), "?") != 0, "gate %d has no name", i);
    CHECK(strcmp(ou_gate_name(OU_G_N), "?") == 0, "out of range gate name");

    /* No two gates share a name -- a mask column is unreadable otherwise. */
    for (int i = 0; i < OU_G_N; i++)
        for (int j = i + 1; j < OU_G_N; j++)
            CHECK(strcmp(ou_gate_name(i), ou_gate_name(j)) != 0,
                  "gates %d and %d share a name", i, j);

    uint32_t g = ou_required_gates(OU_REG_GDIR, OU_DIR_FWD, 0);
    CHECK(g & OU_G_GDIR,   "a gdir row must prove its GDir construction");
    CHECK(!(g & OU_G_HITME),"a gdir row must NOT be asked for a HitMe hit");
    CHECK(g & OU_G_PRESS_DIR && g & OU_G_PRESS_MEMORY && g & OU_G_RATE_MATCH,
          "a loaded row must prove its pressure");

    uint32_t h = ou_required_gates(OU_REG_HITME, OU_DIR_FWD, 0);
    CHECK(h & OU_G_HITME && !(h & OU_G_GDIR), "hitme row's own oracle");

    uint32_t o = ou_required_gates(OU_REG_GDIR, OU_DIR_OFF, 1);
    CHECK(!(o & OU_G_PRESS_DIR) && !(o & OU_G_PRESS_MEMORY) &&
          !(o & OU_G_RATE_MATCH) && !(o & OU_G_OSB_ISOLATION),
          "a parked/off row must not be asked to prove pressure it never drove");
    /* ...but the structural gates still apply to it, or the baseline every
     * delta is measured against would be unchecked. */
    CHECK(o & OU_G_TOPO && o & OU_G_SNOOP && o & OU_G_DATA && o & OU_G_FREQ &&
          o & OU_G_UPI_BOX && o & OU_G_PASS_MATCH, "structural gates on off");

    /* A parked RUNG of a named direction is treated like off: the pressure
     * is not running, so there is nothing to prove about it. */
    uint32_t p = ou_required_gates(OU_REG_GDIR, OU_DIR_FWD, 1);
    CHECK(!(p & OU_G_PRESS_DIR), "parked rung of fwd");

    char buf[256];
    CHECK(ou_admitted(g, g) == 1, "all required passed => admitted");
    CHECK(ou_admitted(g & ~OU_G_SNOOP, g) == 0, "a failed gate blocks admission");
    ou_gates_failed_str(g & ~(OU_G_SNOOP | OU_G_PRESS_MEMORY), g, buf, sizeof buf);
    CHECK(strstr(buf, "snoop") && strstr(buf, "press_memory"),
          "failed list '%s'", buf);
    /* The retired name must not survive anywhere in the gate vocabulary: a
     * reducer keyed on "press_cache" would silently stop matching bit 5. */
    CHECK(strstr(buf, "press_cache") == NULL,
          "the retired gate name is still emitted: '%s'", buf);
    CHECK(strcmp(ou_gate_name(5), "press_memory") == 0,
          "gate bit 5 is named '%s'", ou_gate_name(5));
    ou_gates_failed_str(g, g, buf, sizeof buf);
    CHECK(buf[0] == '\0', "nothing failed => empty list, got '%s'", buf);
    /* A gate that is NOT REQUIRED and did not pass is not a failure. */
    ou_gates_failed_str(0, 0, buf, sizeof buf);
    CHECK(buf[0] == '\0', "no requirements => no failures");

    char mask[OU_G_N + 1];
    ou_gate_mask_str(g & ~OU_G_SNOOP, g, mask, sizeof mask);
    CHECK((int)strlen(mask) == OU_G_N, "mask length %zu", strlen(mask));
    CHECK(mask[3] == '0', "the failed snoop gate must read 0, got '%c'", mask[3]);
    CHECK(mask[0] == '1', "topo passed");
    ou_gate_mask_str(o, o | OU_G_PRESS_DIR, mask, sizeof mask);
    /* required-but-failed is '0'; a gate that never applied is '-'. The
     * reducer must be able to tell them apart without re-deriving the table. */
    CHECK(mask[6] == '0', "required-and-failed must be 0");
    ou_gate_mask_str(o, o, mask, sizeof mask);
    CHECK(mask[6] == '-', "not-required must be '-', got '%c'", mask[6]);
}

/* ----------------------------------------------------------- arithmetic -- */
static void test_arithmetic(void)
{
    int ok = -1;
    /* the ordinary case */
    double net = ou_net_event(100.0, 40.0, 42.0, 5.0, &ok);
    CHECK(fabs(net - 59.0) < 1e-9 && ok == 1, "net %f ok %d", net, ok);

    /* A NET BELOW -noise IS A REJECT AND THE VALUE SURVIVES. */
    net = ou_net_event(30.0, 40.0, 42.0, 5.0, &ok);
    CHECK(ok == 0, "a net far below zero must set ok=0");
    CHECK(fabs(net - (-11.0)) < 1e-9,
          "the negative net must be RETURNED, not clamped: got %f", net);

    /* just inside the band: negative but admitted */
    net = ou_net_event(39.0, 40.0, 40.0, 5.0, &ok);
    CHECK(ok == 1 && net < 0.0, "inside the noise band, net=%f ok=%d", net, ok);

    /* one bracket missing -> the other one is the subtrahend */
    net = ou_net_event(100.0, OU_NA, 40.0, 5.0, &ok);
    CHECK(fabs(net - 60.0) < 1e-9, "one-sided subtraction %f", net);

    /* solo interpolation */
    CHECK(fabs(ou_solo_interp(200.0, 210.0) - 205.0) < 1e-9, "solo mean");
    CHECK(fabs(ou_solo_interp(200.0, -1.0) - 200.0) < 1e-9, "solo before only");
    CHECK(fabs(ou_solo_interp(-1.0, 210.0) - 210.0) < 1e-9, "solo after only");
    CHECK(ou_solo_interp(-1.0, -1.0) < 0.0, "neither solo -> -1");

    /* exposed_gdir: a MISSING arm is no number, not a small one. */
    double e = ou_exposed_gdir(50.0, 12.0, &ok);
    CHECK(fabs(e - 38.0) < 1e-9 && ok == 1, "exposed %f", e);
    ou_exposed_gdir(50.0, OU_NA, &ok);
    CHECK(ok == 0, "a missing hitme arm must NOT yield a number");
    ou_exposed_gdir(OU_NA, 12.0, &ok);
    CHECK(ok == 0, "a missing gdir arm must NOT yield a number");

    /* rate matching */
    CHECK(ou_rate_match(1000.0, 1050.0, 0.10) == 1, "5%% apart, 10%% tol");
    CHECK(ou_rate_match(1000.0, 1500.0, 0.10) == 0, "40%% apart, 10%% tol");
    CHECK(ou_rate_match(0.0, 0.0, 0.10) == 1, "two parked windows match");
    CHECK(ou_rate_match(0.0, 1000.0, 0.10) == 0,
          "a parked window does NOT match a loaded one");
}

/* ---------------------------------------------------------------- modes -- */
static int cmpd(const void *a, const void *b)
{ double x = *(const double *)a, y = *(const double *)b; return (x>y)-(x<y); }

static void test_modes(void)
{
    ou_modes_t md;
    double v[400];

    /* A UNIMODAL sample must NOT be called bimodal. An Otsu split ALWAYS
     * exists, and on a narrow population the separation score alone happily
     * exceeds 3 -- measured here before the empty-gap criterion was added.
     * The gap test is what refuses it: the two samples straddling the split
     * are ordinary neighbours, not a vacant band.
     *
     * The fixture is a triangular (sum-of-two-uniforms) spread, which is what
     * a single latency population looks like: dense in the middle, no hole. */
    unsigned rs = 12345u;
    for (int i = 0; i < 400; i++) {
        rs = rs * 1103515245u + 12345u; double a = (double)((rs >> 16) % 1000);
        rs = rs * 1103515245u + 12345u; double b = (double)((rs >> 16) % 1000);
        v[i] = 200.0 + (a + b) * 0.02;          /* ~200..240, single hump */
    }
    qsort(v, 400, sizeof v[0], cmpd);
    CHECK(ou_modes(v, 400, 3.0, 0.10, &md) == 0, "modes on unimodal");
    CHECK(md.bimodal == 0, "unimodal was called bimodal (sep %.2f gap %.3f)",
          md.separation, md.gap_frac);
    CHECK(md.gap_frac < OU_MODE_GAP_FRAC,
          "a unimodal sample must have no empty band (gap %.3f)", md.gap_frac);

    /* A clean two-population mixture, 30 % low. */
    for (int i = 0; i < 400; i++) v[i] = (i < 120) ? 200.0 + (i % 3)
                                                   : 600.0 + (i % 3);
    qsort(v, 400, sizeof v[0], cmpd);
    CHECK(ou_modes(v, 400, 3.0, 0.10, &md) == 0, "modes on mixture");
    CHECK(md.bimodal == 1, "mixture not detected (sep %.2f gap %.3f)",
          md.separation, md.gap_frac);
    CHECK(md.gap_frac > 0.9, "the mixture's empty band is %.3f", md.gap_frac);
    CHECK(fabs(md.mode_lo_ns - 201.0) < 2.0, "mode_lo %.1f", md.mode_lo_ns);
    CHECK(fabs(md.mode_hi_ns - 601.0) < 2.0, "mode_hi %.1f", md.mode_hi_ns);
    CHECK(fabs(md.mode_lo_frac - 0.30) < 0.01, "lo frac %.3f", md.mode_lo_frac);

    /* ONE far outlier must not manufacture a mode: the minority-share test
     * is the guard, and without it every heavy tail would read as bimodal. */
    for (int i = 0; i < 400; i++) v[i] = 200.0 + (double)(i % 5) * 0.25;
    v[399] = 90000.0;
    qsort(v, 400, sizeof v[0], cmpd);
    CHECK(ou_modes(v, 400, 3.0, 0.10, &md) == 0, "modes on outlier set");
    CHECK(md.bimodal == 0, "one outlier was promoted to a mode (frac %.4f)",
          md.mode_lo_frac);

    CHECK(ou_modes(v, 3, 3.0, 0.10, &md) == -1, "n<4 refused");
    CHECK(ou_modes(NULL, 400, 3.0, 0.10, &md) == -1, "NULL refused");
}

/* --------------------------------------------------------------- schema -- */
static void test_schema(void)
{
    CHECK(ou_csv_ncol(OU_CSV_HEADER) == OU_CSV_NCOL,
          "header has %d columns, OU_CSV_NCOL says %d",
          ou_csv_ncol(OU_CSV_HEADER), OU_CSV_NCOL);

    /* No duplicate column name: two columns with one name make every reducer
     * silently pick one of them. */
    char hdr[2048];
    snprintf(hdr, sizeof hdr, "%s", OU_CSV_HEADER);
    char *names[OU_CSV_NCOL]; int nn = 0;
    for (char *t = strtok(hdr, ","); t && nn < OU_CSV_NCOL; t = strtok(NULL, ","))
        names[nn++] = t;
    CHECK(nn == OU_CSV_NCOL, "tokenised %d names", nn);
    for (int i = 0; i < nn; i++)
        for (int j = i + 1; j < nn; j++)
            CHECK(strcmp(names[i], names[j]) != 0,
                  "duplicate column name '%s'", names[i]);

    /* A row must produce exactly as many fields as the header. */
    char path[] = "/tmp/ou_plan_test_XXXXXX";
    int fd = mkstemp(path);
    CHECK(fd >= 0, "mkstemp");
    if (fd < 0) return;
    FILE *f = fdopen(fd, "w+");

    ou_row_t r;
    ou_row_init(&r);
    r.run_id = "RUN"; r.logical_cell_id = "r00.fwd.0.500.O.gdir";
    r.rate_level = "0.500";
    /* TWO pool descriptions, judged on DIFFERENT SIDES: `rev` on the node-1
     * line's home CHA, `fwd` on the node-0 line's requester-side (S1) proxy
     * CHA. One shared field could only describe one of them. */
    r.fwd_home_chas = "s1req-not-15;not-31"; r.rev_home_chas = "s1-not-15;not-31";
    /* DELIBERATELY COMMA-SEPARATED: a cpu list is the obvious place a comma
     * sneaks into a CSV field, and the writer must convert it rather than
     * shift every later column by two. */
    r.probe_holder_cpus = "2,3"; r.fwd_reader_cpus = "40,41";
    r.rev_reader_cpus = "6,7";
    r.regime = OU_REG_GDIR; r.dir = OU_DIR_FWD; r.pass = OU_PASS_O;
    r.home_socket = 1; r.home_cha = 15; r.probe_cpu = 36;
    r.probe_ops = 1234; r.window_ns = 20000000ull;
    r.loaded_p50_ns = 321.5;
    r.osb_local_read_per_op = 1.0;
    r.gates_required = ou_required_gates(OU_REG_GDIR, OU_DIR_FWD, 0);
    r.gates_passed   = r.gates_required;
    ou_csv_row(f, &r);
    fflush(f);
    rewind(f);

    char line[4096];
    CHECK(fgets(line, sizeof line, f) != NULL, "row read back");
    CHECK(ou_csv_ncol(line) == OU_CSV_NCOL,
          "row has %d fields, want %d", ou_csv_ncol(line), OU_CSV_NCOL);

    /* NA writes EMPTY, not 0. solo_before_p50_ns was never set, so the field
     * between two commas must be empty -- ",," and not ",0,". */
    CHECK(strstr(line, ",0,0,0,0,0,0,0,") == NULL,
          "an untouched double was written as 0: %s", line);
    CHECK(strstr(line, ",,") != NULL, "no empty field found: %s", line);
    CHECK(strstr(line, "gdir,fwd,0.500,") != NULL, "axes: %s", line);
    CHECK(strstr(line, "2;3") && strstr(line, "40;41") && strstr(line, "6;7"),
          "a comma in a list field was not converted to ';': %s", line);
    CHECK(strstr(line, "2,3,") == NULL, "a raw comma survived in a list field");

    /* The gate mask is present, full width, and reads '-' where the gate does
     * not apply to a gdir row (bit 2 is `hitme`). */
    char want_mask[OU_G_N + 1];
    ou_gate_mask_str(r.gates_passed, r.gates_required, want_mask,
                     sizeof want_mask);
    CHECK((int)strlen(want_mask) == OU_G_N, "mask width");
    CHECK(want_mask[2] == '-', "gdir row must not require the hitme gate");
    CHECK(strstr(line, want_mask) != NULL, "gate mask '%s' not in: %s",
          want_mask, line);

    fclose(f);
    remove(path);

    /* the header writer agrees with the macro */
    fd = mkstemp(path);
    if (fd >= 0) {
        f = fdopen(fd, "w+");
        ou_csv_header(f); fflush(f); rewind(f);
        if (fgets(line, sizeof line, f)) {
            char *nl = strchr(line, '\n'); if (nl) *nl = '\0';
            CHECK(strcmp(line, OU_CSV_HEADER) == 0, "header writer mismatch");
        }
        fclose(f); remove(path);
    }
}

int main(void)
{
    test_names();
    test_ladder();
    test_matrix();
    test_gates();
    test_arithmetic();
    test_modes();
    test_schema();
    if (fails) { printf("ou_plan_test: %d FAILED\n", fails); return 1; }
    printf("ou_plan_test: ok (%d columns, %d gates)\n", OU_CSV_NCOL, OU_G_N);
    return 0;
}
