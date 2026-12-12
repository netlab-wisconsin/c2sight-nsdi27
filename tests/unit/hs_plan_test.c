/**
 * File: tests/unit/hs_plan_test.c
 * Author: Peichen Guo (harness scaffolded with Claude)
 * Description:
 *   The pure half of the S1-home HitMe A-entry batch experiment, held to
 *   account on a laptop: the FROZEN result.csv schema (a header and a row
 *   writer that drift are how a reducer reads the wrong column and every
 *   number after it is off by one field with no diagnostic), the batch FSM's
 *   legal and ILLEGAL transitions, the gate encoding, the placement
 *   arithmetic over a synthetic address map, and the sharding cap.
 *
 *   No root, no FPGA, no MSR. Part of `make check`.
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../../src/experiments/hitme_s1_batch/hs_plan.h"
#include "../../src/experiments/hitme_s1_batch/hs_pool.h"

static int fails;
#define CHECK(c, ...) do { if (!(c)) { \
    printf("FAIL %s:%d: ", __FILE__, __LINE__); printf(__VA_ARGS__); \
    printf("\n"); fails++; } } while (0)

/* ---- 1. the frozen schema ----------------------------------------------- */
static void t_schema(void)
{
    CHECK(hs_csv_ncol(HS_CSV_HEADER) == HS_CSV_NCOL,
          "header has %d columns, HS_CSV_NCOL says %d",
          hs_csv_ncol(HS_CSV_HEADER), HS_CSV_NCOL);

    hs_cell_t c;
    memset(&c, 0, sizeof c);
    c.run_id = "R"; c.git_sha = "G"; c.host_id = "H"; c.boot_id = "B";
    c.mapping_epoch = "M"; c.logical_cell = "L"; c.cell_id = "C";
    c.timestamp_utc = "T"; c.rate_level = "parked";
    c.pressure_chas = "15"; c.imc_mix_id = "0:8;2:8";
    c.s1_builder_cpus = "37,38"; c.s0_holder_cpus = "0,1";
    c.probe_opcode = "s1_store"; c.device_dcoh = "-"; c.reject_reason = "";
    c.action = HS_ACT_LOOKUP; c.path = HS_PATH_INTRAC; c.rel = HS_REL_SAME;
    c.win = HS_WIN_LOADED;

    char *buf = NULL;
    size_t n = 0;
    FILE *f = open_memstream(&buf, &n);
    CHECK(f != NULL, "open_memstream failed");
    if (!f) return;
    hs_sample_t s = { .sample_id = 3, .loaded_latency_ns = 123.5,
                      .delta_latency_ns = 4.25 };
    hs_csv_row(f, &c, &s);
    hs_csv_row(f, &c, NULL);          /* the cell-level (drain) shape        */
    fclose(f);

    char *nl = strchr(buf, '\n');
    CHECK(nl != NULL, "row writer emitted no newline");
    if (nl) {
        *nl = '\0';
        CHECK(hs_csv_ncol(buf) == HS_CSV_NCOL,
              "row has %d columns, header has %d", hs_csv_ncol(buf),
              HS_CSV_NCOL);
        char *row2 = nl + 1;
        char *nl2 = strchr(row2, '\n');
        if (nl2) *nl2 = '\0';
        CHECK(hs_csv_ncol(row2) == HS_CSV_NCOL,
              "the NULL-sample row has %d columns, header has %d",
              hs_csv_ncol(row2), HS_CSV_NCOL);
        /* a cell-level row must carry sample_id = -1, not 0: 0 is a real
         * sample index and a reducer that could not tell them apart would
         * average a drain row into the latency distribution */
        CHECK(strstr(row2, ",-1,") != NULL,
              "cell-level row does not carry sample_id -1: %s", row2);
    }
    free(buf);
}

/* ---- 2. admitted is computed, never passed in --------------------------- */
static void t_gates(void)
{
    uint32_t req_c = hs_required_gates(HS_PATH_INTRAC, HS_ACT_LOOKUP);
    uint32_t req_d = hs_required_gates(HS_PATH_INTRACD, HS_ACT_LOOKUP);

    CHECK(!(req_c & HS_G_A_PROBE_INTRACD),
          "an IntraC row must not require the device probe oracle");
    CHECK(!(req_c & HS_G_DEVICE_CACHE),
          "an IntraC row must not require the DCOH-state gate");
    CHECK(req_c & HS_G_A_PROBE_INTRAC, "an IntraC row must require its oracle");
    CHECK(!(req_d & HS_G_A_PROBE_INTRAC),
          "an IntraCD row must not require the core probe oracle");
    CHECK(req_d & HS_G_DEVICE_CACHE, "an IntraCD row must require G_DEVICE_CACHE");

    /* the allocation survival gate decides whether an ALLOC row HAS an x
     * axis, so it is required there and nowhere else */
    CHECK(hs_required_gates(HS_PATH_INTRAC, HS_ACT_ALLOC) & HS_G_ALLOC_SURVIVAL,
          "an alloc row must require G_ALLOC_SURVIVAL");
    CHECK(!(req_c & HS_G_ALLOC_SURVIVAL),
          "a lookup row must not require G_ALLOC_SURVIVAL");
    CHECK(req_c & HS_G_LOOKUP_HIT, "a lookup row must require G_LOOKUP_HIT");
    CHECK(!(hs_required_gates(HS_PATH_INTRAC, HS_ACT_ALLOC) & HS_G_LOOKUP_HIT),
          "an alloc row must not require G_LOOKUP_HIT");

    char fb[256];
    hs_gates_failed_str(req_c & ~(uint32_t)HS_G_LOOKUP_HIT, req_c, fb, sizeof fb);
    CHECK(strcmp(fb, "lookup_hit") == 0, "failed-gate string is '%s'", fb);
    hs_gates_failed_str(req_c, req_c, fb, sizeof fb);
    CHECK(fb[0] == '\0', "all-pass must give an empty failed-gate string, got '%s'",
          fb);

    char mask[64];
    hs_gate_mask_str(req_c & ~(uint32_t)HS_G_LOOKUP_HIT, req_c, mask, sizeof mask);
    CHECK((int)strlen(mask) == HS_G_N, "mask is %d chars, want %d",
          (int)strlen(mask), HS_G_N);
    CHECK(mask[6] == '0', "the lookup_hit slot should read 0, mask=%s", mask);
    /* a gate that does not apply reads '-', never '0': "failed" and "never
     * asked" are different facts and the reducer must be able to tell */
    CHECK(mask[2] == '-', "an unrequired gate should read '-', mask=%s", mask);
}

/* ---- 3. the batch FSM --------------------------------------------------- */
static void t_fsm(void)
{
    hs_state_t next;

    /* a reset is legal from anywhere -- it is how a batch is created */
    for (int s = 0; s < HS_ST_N; s++) {
        CHECK(hs_fsm_ok((hs_state_t)s, HS_PH_RESET_S1, &next),
              "RESET_S1 refused from %s", hs_state_name((hs_state_t)s));
        CHECK(next == HS_ST_M_S1, "RESET_S1 should end at m_s1");
    }

    CHECK(hs_fsm_ok(HS_ST_M_S1, HS_PH_ALLOC_S0, &next) && next == HS_ST_M_S0,
          "ALLOC_S0 from m_s1 must be legal and end at m_s0");
    CHECK(hs_fsm_ok(HS_ST_M_S0, HS_PH_LOOKUP_S1, &next) && next == HS_ST_M_S1,
          "LOOKUP_S1 from m_s0 must be legal and end at m_s1");

    /* THE TWO THAT MUST BE REFUSED. An ALLOC over a batch already at M@S0 is
     * an S0 core rewriting its own M line: no home request, no forward, no
     * entry -- and the row would still say `alloc`. */
    CHECK(!hs_fsm_ok(HS_ST_M_S0, HS_PH_ALLOC_S0, &next),
          "ALLOC_S0 from m_s0 must be refused");
    CHECK(!hs_fsm_ok(HS_ST_M_S1, HS_PH_LOOKUP_S1, &next),
          "LOOKUP_S1 from m_s1 must be refused");
    CHECK(!hs_fsm_ok(HS_ST_UNBUILT, HS_PH_ALLOC_S0, &next),
          "ALLOC_S0 from unbuilt must be refused");
    CHECK(!hs_fsm_ok(HS_ST_UNBUILT, HS_PH_LOOKUP_S1, &next),
          "LOOKUP_S1 from unbuilt must be refused");

    CHECK(hs_act_phase(HS_ACT_ALLOC) == HS_PH_ALLOC_S0, "alloc drives ALLOC_S0");
    CHECK(hs_act_phase(HS_ACT_LOOKUP) == HS_PH_LOOKUP_S1, "lookup drives LOOKUP_S1");
    CHECK(hs_act_complement(HS_ACT_ALLOC) == HS_PH_LOOKUP_S1,
          "alloc's complement is the S1 lookup");
    CHECK(hs_act_complement(HS_ACT_LOOKUP) == HS_PH_ALLOC_S0,
          "lookup's complement is the S0 allocation prebuild");
}

/* ---- 4. the derived quantities ------------------------------------------ */
static void t_derived(void)
{
    int ok = 0;
    CHECK(hs_net_event(100.0, 10.0, 10.0, 1.0, &ok) == 90.0, "net subtraction");
    CHECK(ok, "a positive net must be accepted");

    /* A subtraction below the frozen noise floor is a REJECT, not a clamp:
     * a clamped negative is an invented number that reads as a small positive
     * signal. */
    double v = hs_net_event(1.0, 10.0, 10.0, 1.0, &ok);
    CHECK(!ok, "a net of %.1f below the noise floor must be rejected", v);
    CHECK(v < 0, "the rejected value must be reported as it was, not clamped");

    CHECK(hs_solo_interp(10.0, 20.0) == 15.0, "solo interpolation");
    CHECK(hs_solo_interp(10.0, -1.0) == 10.0, "one-sided interpolation");
    CHECK(hs_solo_interp(-1.0, -1.0) < 0, "no solo -> -1");
}

/* ---- 5. placement over a synthetic map ---------------------------------- */

/* A map whose slice function is PA[10:6] (32 slices, linear over the low
 * bits) and whose set index is the verified PA[16:6]. It is synthetic on
 * purpose: the point is the ENUMERATOR, not the machine's hash. */
static void synth_map(plat_addr_map_t *m)
{
    plat_addr_map_init(m);
    m->base_pa  = 0;
    m->base_cha = 0;
    m->nslice   = 32;
    m->set_lo   = 6;
    m->set_hi   = 16;
    for (int b = 0; b < 64; b++) m->delta[b] = -1;
    for (int b = 6; b <= 10; b++) m->delta[b] = 1 << (b - 6);
    for (int b = 11; b < 40; b++) m->delta[b] = 0;
}

static void t_pool(void)
{
    plat_addr_map_t m;
    synth_map(&m);

    hs_pool_t p;
    CHECK(hs_pool_init(&p, 4096) == 0, "pool init");
    /* 1027 and not 1024: in THIS synthetic map the slice is PA[10:6], which
     * is also the low five bits of the set index, so only sets whose low five
     * bits are 3 exist on CHA 3. The real machine's slice hash spans PA[38:6]
     * and has no such coupling -- this is an artifact of the stand-in. */
    hs_pool_req_t r = { .cha = 3, .depth = 8, .only_set = -1,
                        .exclude_set = 1027, .step = 64 };
    size_t got = hs_pool_fill(&p, &m, (void *)0x100000, 0, 32ULL << 20, &r,
                              NULL, 0);
    CHECK(got > 0, "the enumerator selected nothing");

    for (size_t i = 0; i < p.n; i++) {
        CHECK(plat_addr_cha_of(&m, p.phys[i]) == 3, "line %zu is off CHA", i);
        CHECK(plat_addr_set_of(&m, p.phys[i]) != 1027,
              "the reserved victim set leaked into the pressure pool");
    }

    hs_pool_audit_t a;
    hs_pool_audit(&p, &m, &a);
    CHECK(a.n_cha_ok == p.n, "audit: %zu of %zu lines on CHA", a.n_cha_ok, p.n);
    CHECK(a.depth_max <= 8, "a visible set holds %d lines, depth is 8",
          a.depth_max);

    /* the sharding cap: a set's d lines must spread over the cores, so no
     * (core, set) pair holds more than ceil(d / ncores) */
    int worst = hs_pool_shard(&p, 8);
    CHECK(worst >= 1 && worst <= 1, "8 lines over 8 cores should be 1 per "
          "(core,set), got %d", worst);
    hs_pool_audit(&p, &m, &a);
    CHECK(a.max_per_core_set == worst, "audit disagrees with shard(): %d vs %d",
          a.max_per_core_set, worst);

    int worst3 = hs_pool_shard(&p, 3);
    CHECK(worst3 == 3, "8 lines over 3 cores should be 3 per (core,set), got %d",
          worst3);

    /* d < ncores must still give EVERY core lines. Without the per-set
     * rotation, a depth-4 pool sharded over 8 cores leaves slots 4..7 empty
     * and the batch refuses to start -- the first hardware run of 2026-08-28
     * died exactly there. */
    hs_pool_t q;
    CHECK(hs_pool_init(&q, 4096) == 0, "shallow pool init");
    hs_pool_req_t qr = { .cha = 3, .depth = 4, .only_set = -1,
                         .exclude_set = 1027, .step = 64 };
    hs_pool_fill(&q, &m, (void *)0x100000, 0, 32ULL << 20, &qr, NULL, 0);
    CHECK(q.n > 0, "shallow pool came out empty");
    int wq = hs_pool_shard(&q, 8);
    CHECK(wq == 1, "4 lines over 8 cores should be 1 per (core,set), got %d", wq);
    uint32_t idx[4096];
    for (int slot = 0; slot < 8; slot++)
        CHECK(hs_pool_core_lines(&q, slot, idx, 4096) > 0,
              "core slot %d got no lines from a depth-4 pool over 8 cores",
              slot);
    hs_pool_free(&q);

    /* the victim pool: ONE visible set, and disjoint from the pressure pool */
    hs_pool_t v;
    CHECK(hs_pool_init(&v, 1024) == 0, "victim pool init");
    hs_pool_req_t vr = { .cha = 3, .depth = HS_MAX_DEPTH, .only_set = 1027,
                         .exclude_set = -1, .step = 64 };
    hs_pool_fill(&v, &m, (void *)0x100000, 0, 32ULL << 20, &vr, NULL, 0);
    CHECK(v.n > 0, "the victim pool came out empty");
    for (size_t i = 0; i < v.n; i++)
        CHECK(plat_addr_set_of(&m, v.phys[i]) == 1027,
              "a victim line is outside the reserved set");

    uint64_t *scr = malloc((p.n + v.n) * sizeof *scr);
    CHECK(scr && hs_pool_disjoint(&p, &v, scr),
          "the victim and pressure pools share lines");
    free(scr);

    /* only_set and exclude_set together is a caller bug, not a preference */
    hs_pool_t bad;
    hs_pool_init(&bad, 16);
    hs_pool_req_t br = { .cha = 3, .depth = 4, .only_set = 5,
                         .exclude_set = 6, .step = 64 };
    CHECK(hs_pool_fill(&bad, &m, (void *)0x100000, 0, 1 << 20, &br, NULL, 0) == 0,
          "only_set together with exclude_set must be refused");
    hs_pool_free(&bad);

    hs_pool_free(&v);
    hs_pool_free(&p);
}

/* ---- 6. the iMC balance gate is symmetric and tolerant of nothing else --- */
static void t_imc(void)
{
    hs_pool_audit_t a, b;
    memset(&a, 0, sizeof a);
    memset(&b, 0, sizeof b);
    a.n = 100; a.box_count[0] = 50; a.box_count[2] = 50;
    b.n = 100; b.box_count[0] = 50; b.box_count[2] = 50;
    CHECK(hs_pool_imc_match(&a, &b, 0.01), "identical mixtures must match");
    b.box_count[0] = 70; b.box_count[2] = 30;
    CHECK(!hs_pool_imc_match(&a, &b, 0.10),
          "a 20-point share difference must not pass a 10-point tolerance");
    CHECK(hs_pool_imc_match(&a, &b, 0.25), "and must pass a 25-point one");
    memset(&b, 0, sizeof b);
    CHECK(!hs_pool_imc_match(&a, &b, 1.0), "an empty pool never matches");
}

int main(void)
{
    t_schema();
    t_gates();
    t_fsm();
    t_derived();
    t_pool();
    t_imc();
    printf("hs_plan_test: %s (%d failures)\n", fails ? "FAIL" : "PASS", fails);
    return fails ? 1 : 0;
}
