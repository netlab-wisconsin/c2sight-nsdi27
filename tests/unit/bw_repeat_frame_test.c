/**
 * File:   tests/unit/bw_repeat_frame_test.c
 * Author: Peichen Guo <pguo36@wisc.edu>
 *
 * The two things --repeat-with-setup gets wrong when nobody pins them, as pure
 * logic. No root, no FPGA, no BAR.
 *
 * 1. MERGING THE PER-PASS BSTAT WINDOWS. A repeat cell is R separate armed
 *    windows, one per rebuilt pass, and the row publishes their union. Three of
 *    the 45 counters do not sum: the two inflight WATERMARKS and the sticky
 *    UNDERFLOW flag. A watermark is the DEEPEST the queue ever got, and summing
 *    it hides the leak it is read for: a leaked TGEN_MODE[0] pins each engine
 *    to one outstanding request, whose tell is a watermark of a handful, and a
 *    handful summed over 50 rounds looks exactly like a healthy wide-open
 *    stream. The rest are free-running counts and must sum exactly, because
 *    every relation tgen_bstat_check_identities() tests is linear in them and
 *    has to survive the merge.
 *
 * 2. host_clean_split PARSES AND CAPS AS THE E TWIN OF host_dirty_split. Same
 *    k x L2 capacity (a clean private line occupies the same L2 a dirty one
 *    does), same contiguous split, and NOT the same thing as host_llc_split
 *    (shared L3, capped at the L3) or host_shared_multi (k sharers, capped at
 *    one L2 because every core holds every line).
 */
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "traffic_generator.h"
#include "bandwidth/bw_host.h"

static int fails;

#define CHECK(cond, ...)                                                      \
    do {                                                                      \
        if (!(cond)) {                                                        \
            fails++;                                                          \
            printf("  FAIL %s:%d: ", __func__, __LINE__);                     \
            printf(__VA_ARGS__);                                              \
            printf("\n");                                                     \
        }                                                                     \
    } while (0)

/* One pass's worth of a plausible read stream: @ops completed at one AR fire
 * each, @stall stalled AR cycles, and a read-occupancy watermark of @wm. */
static void pass_fill(tgen_bstat_t *b, uint64_t ops, uint64_t stall, uint64_t wm)
{
    memset(b, 0, sizeof(*b));
    b->c[TGEN_BSTAT_BAT_CYCLES]      = ops + stall;
    b->c[TGEN_BSTAT_BAT_BUSY_CYCLES] = ops + stall;
    b->c[TGEN_BSTAT_BAT_OPS_ISSUED]  = ops;
    b->c[TGEN_BSTAT_BAT_OPS_DONE]    = ops;
    b->c[TGEN_BSTAT_BAT_TASKS_DONE]  = 1;
    b->c[TGEN_BSTAT_ST_EXEC_CYCLES]  = ops + stall;
    for (int p = 0; p < 2; p++) {
        b->c[tgen_bstat_idx(p, TGEN_BSTAT_CH_AR, TGEN_BSTAT_FIRE)]  = ops / 2;
        b->c[tgen_bstat_idx(p, TGEN_BSTAT_CH_AR, TGEN_BSTAT_STALL)] = stall / 2;
        b->c[tgen_bstat_idx(p, TGEN_BSTAT_CH_AR, TGEN_BSTAT_VALID)] =
            ops / 2 + stall / 2;
        b->c[tgen_bstat_idx(p, TGEN_BSTAT_CH_R,  TGEN_BSTAT_FIRE)]  = ops / 2;
    }
    b->c[TGEN_BSTAT_RD_INFLIGHT_MAX] = wm;
}

static void case_counts_sum(void)
{
    tgen_bstat_t acc, p;
    memset(&acc, 0, sizeof(acc));

    for (int i = 0; i < 50; i++) {
        pass_fill(&p, 4000, 1000, 6);
        tgen_bstat_accum(&acc, &p);
    }
    CHECK(acc.c[TGEN_BSTAT_BAT_OPS_DONE] == 50ull * 4000,
          "ops_done %llu", (unsigned long long)acc.c[TGEN_BSTAT_BAT_OPS_DONE]);
    CHECK(acc.c[TGEN_BSTAT_BAT_CYCLES] == 50ull * 5000,
          "cycles %llu", (unsigned long long)acc.c[TGEN_BSTAT_BAT_CYCLES]);
    CHECK(acc.c[TGEN_BSTAT_BAT_TASKS_DONE] == 50,
          "tasks %llu", (unsigned long long)acc.c[TGEN_BSTAT_BAT_TASKS_DONE]);

    /* The rate is invariant under the merge: same ops per cycle, R times over.
     * This is the property that lets a repeat row publish one throughput. */
    pass_fill(&p, 4000, 1000, 6);
    CHECK(tgen_bstat_mops(&acc) > tgen_bstat_mops(&p) - 1e-9 &&
          tgen_bstat_mops(&acc) < tgen_bstat_mops(&p) + 1e-9,
          "merged mops %.6f vs one pass %.6f",
          tgen_bstat_mops(&acc), tgen_bstat_mops(&p));

    /* VALID == STALL + FIRE has to survive, on both ports: it is the first
     * thing tgen_bstat_check_identities() tests and a merge that broke it
     * would flag every repeat row as not-a-measurement. */
    for (int port = 0; port < 2; port++) {
        uint64_t v = tgen_bstat_ch(&acc, port, TGEN_BSTAT_CH_AR, TGEN_BSTAT_VALID);
        uint64_t s = tgen_bstat_ch(&acc, port, TGEN_BSTAT_CH_AR, TGEN_BSTAT_STALL);
        uint64_t f = tgen_bstat_ch(&acc, port, TGEN_BSTAT_CH_AR, TGEN_BSTAT_FIRE);
        CHECK(v == s + f, "port %d AR valid %llu != stall %llu + fire %llu",
              port, (unsigned long long)v, (unsigned long long)s,
              (unsigned long long)f);
    }
}

static void case_watermarks_do_not_sum(void)
{
    tgen_bstat_t acc, p;
    memset(&acc, 0, sizeof(acc));

    for (int i = 0; i < 50; i++) {
        pass_fill(&p, 4000, 1000, (i == 17) ? 7u : 6u);
        p.c[TGEN_BSTAT_WR_INFLIGHT_MAX] = (i == 3) ? 5u : 2u;
        tgen_bstat_accum(&acc, &p);
    }
    /* The watermark of the union is the largest single-pass watermark, NOT
     * 50 x 6 = 301. These per-pass values are the SERIALIZED shape -- a
     * handful of outstanding requests -- and the merged row has to keep
     * reading as that, so `rd_inflight_max <= 8` still catches the leak. */
    CHECK(acc.c[TGEN_BSTAT_RD_INFLIGHT_MAX] == 7,
          "rd watermark %llu (summed would be ~301)",
          (unsigned long long)acc.c[TGEN_BSTAT_RD_INFLIGHT_MAX]);
    CHECK(acc.c[TGEN_BSTAT_WR_INFLIGHT_MAX] == 5,
          "wr watermark %llu", (unsigned long long)acc.c[TGEN_BSTAT_WR_INFLIGHT_MAX]);
    CHECK(acc.c[TGEN_BSTAT_RD_INFLIGHT_MAX] <= 8,
          "a serialized 50-round row must STILL trip the <= 8 leak check "
          "after the merge; summed it would read ~301 and look healthy");
}

static void case_underflow_is_sticky(void)
{
    tgen_bstat_t acc, p;
    memset(&acc, 0, sizeof(acc));

    for (int i = 0; i < 4; i++) {
        pass_fill(&p, 4000, 1000, 6);
        p.c[TGEN_BSTAT_INFLIGHT_UNDERFLOW] = (i == 2) ? 1u : 0u;
        tgen_bstat_accum(&acc, &p);
    }
    /* A flag, so ORed: still exactly 1, which is what the identity check
     * compares against 0. Summed over more corrupt passes it would become a
     * count nobody reads as one. */
    CHECK(acc.c[TGEN_BSTAT_INFLIGHT_UNDERFLOW] == 1,
          "underflow %llu", (unsigned long long)acc.c[TGEN_BSTAT_INFLIGHT_UNDERFLOW]);

    memset(&acc, 0, sizeof(acc));
    for (int i = 0; i < 4; i++) {
        pass_fill(&p, 4000, 1000, 6);
        p.c[TGEN_BSTAT_INFLIGHT_UNDERFLOW] = 1u;
        tgen_bstat_accum(&acc, &p);
    }
    CHECK(acc.c[TGEN_BSTAT_INFLIGHT_UNDERFLOW] == 1,
          "four corrupt passes still read as the flag 1, not 4 (got %llu)",
          (unsigned long long)acc.c[TGEN_BSTAT_INFLIGHT_UNDERFLOW]);
}

static void case_clean_split_parses(void)
{
    uint64_t placed = 0;
    int      ncpus  = 0;

    CHECK(bw_setup_valid("host_clean_split:8:0,1,2,3,4,5,6,7") == 0,
          "host_clean_split must parse");
    /* k is the declared independent variable, so a list that does not match it
     * is a typo in the sweep and has to fail loudly. */
    CHECK(bw_setup_valid("host_clean_split:8:0,1,2,3") != 0,
          "k must match the cpu list length");
    CHECK(bw_setup_valid("host_clean_split:0:") != 0, "k = 0 is not a holder");

    /* 8 MiB over 8 cores, auto cap: the whole window fits in 8 x 2 MiB of
     * private L2, exactly as the dirty split does. */
    CHECK(bw_setup_placed_preview("host_clean_split:8:0,1,2,3,4,5,6,7",
                                  8ull << 20, 0, &placed, &ncpus) == 0,
          "preview must accept the clean split");
    CHECK(ncpus == 8, "ncpus %d", ncpus);
    CHECK(placed == (8ull << 20), "placed %llu of 8 MiB",
          (unsigned long long)placed);

    /* And the E twin caps like the M one, not like the L3 modes. */
    uint64_t dirty = 0, clean = 0;
    bw_setup_placed_preview("host_dirty_split:8:0,1,2,3,4,5,6,7",
                            64ull << 20, 0, &dirty, NULL);
    bw_setup_placed_preview("host_clean_split:8:0,1,2,3,4,5,6,7",
                            64ull << 20, 0, &clean, NULL);
    CHECK(clean == dirty, "clean cap %llu != dirty cap %llu",
          (unsigned long long)clean, (unsigned long long)dirty);
    CHECK(clean == 8ull * (2ull << 20), "8 x L2 = 16 MiB, got %llu",
          (unsigned long long)clean);

    /* The two modes it must NOT be confused with cap differently, which is the
     * cheap proof that host_clean_split is a third state and not an alias. */
    uint64_t llc = 0, multi = 0;
    bw_setup_placed_preview("host_llc_split:8:0,1,2,3,4,5,6,7",
                            64ull << 20, 0, &llc, NULL);
    bw_setup_placed_preview("host_shared_multi:0,1,2,3,4,5,6,7",
                            64ull << 20, 0, &multi, NULL);
    CHECK(llc != clean, "host_llc_split must not cap like host_clean_split");
    CHECK(multi == (2ull << 20),
          "host_shared_multi replicates, so it caps at ONE L2, got %llu",
          (unsigned long long)multi);
}

int main(void)
{
    printf("== bw_repeat_frame_test ==\n");
    case_counts_sum();
    case_watermarks_do_not_sum();
    case_underflow_is_sticky();
    case_clean_split_parses();

    if (fails) {
        printf("bw_repeat_frame_test: %d FAILURE(S)\n", fails);
        return 1;
    }
    printf("bw_repeat_frame_test: ok\n");
    return 0;
}
