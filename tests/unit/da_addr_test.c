/**
 * File: tests/unit/da_addr_test.c
 * Pins da_addr (spec 2026-09-08-device-allocation-replacement-ds §3, §5 R_GEOM)
 * against the MEASURED DCOH geometry of
 * log/dcoh_geometry/geom_20260825_161026/geometry.json: bucket bits
 * {6,8..16}, tag bits {7,17..26}, W = 4, 4096 lines.
 *
 * The properties that matter, and each is a way the experiment silently dies:
 *   - T covers every bucket the same number of times   (an uneven T makes the
 *     "empty arm never replaces" claim false for some buckets and true for
 *     others, and nothing reports it);
 *   - T and P are disjoint                             (an overlap turns the
 *     prefilled arm's targets into HITS);
 *   - P fills every target bucket to exactly W         (a short prefill means
 *     part of the "replacement" arm does not replace);
 *   - the two ports never touch the same bucket        (or the per-bucket way
 *     budget is not a per-port property);
 *   - B > W * buckets, and B not a multiple of the bucket count, are REFUSED.
 * No hardware.
 */
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "experiments/device_admission/da_addr.h"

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

/* The measured artifact, verbatim. */
#define BUCKETS "6,8,9,10,11,12,13,14,15,16"
#define TAGS    "7,17,18,19,20,21,22,23,24,25,26"
#define WAYS    4
#define HMC     4096
#define WIN     0x21c0000000ull
#define GIB     (1ull << 30)

static int geom(da_geom_t *g)
{
    char why[192] = "";
    int rc = da_geom_init(g, BUCKETS, TAGS, WAYS, HMC, why, sizeof why);
    CHECK(rc == 0, "da_geom_init: %s", why);
    return rc;
}

static void t_geom(void)
{
    da_geom_t g; char why[192] = "";
    if (geom(&g) != 0) return;
    CHECK(g.nbucket_bits == 10, "nbucket_bits %d", g.nbucket_bits);
    CHECK(g.ntag_bits == 11, "ntag_bits %d", g.ntag_bits);
    CHECK(g.bucket_bits[0] == 6 && g.bucket_bits[9] == 16, "bucket bit order");
    CHECK(g.tag_bits[0] == 7 && g.tag_bits[1] == 17, "tag bit order");

    /* the consistency gate: W << nbucket_bits must be the capacity */
    CHECK(da_geom_init(&g, BUCKETS, TAGS, 8, HMC, why, sizeof why) != 0, "ways=8 must be refused");
    CHECK(strstr(why, "does not mesh") != NULL, "why: %s", why);
    /* a bit in both lists is a typo, not a geometry */
    CHECK(da_geom_init(&g, BUCKETS, "6,17", WAYS, HMC, why, sizeof why) != 0, "shared bit must be refused");
    /* a repeated bit inside one list */
    CHECK(da_bits_parse("6,6", (int[4]){0}, 4, 6, 29) == -1, "duplicate bit must be refused");
    CHECK(da_bits_parse("6,30", (int[4]){0}, 4, 6, 29) == -1, "out-of-range bit must be refused");
    CHECK(da_bits_parse("6,,8", (int[4]){0}, 4, 6, 29) == -1, "malformed list must be refused");
}

/* One full enumeration of a plan, checked against a bucket histogram built
 * here rather than by the code under test. */
static void t_plan(uint32_t B, int want_per_bucket)
{
    da_geom_t g; da_plan_t pl; da_geom_qc_t qc; char why[192] = "";
    uint16_t *ht, *hp;
    uint32_t nb;
    int port_of_bucket[1024];

    if (geom(&g) != 0) return;
    if (da_plan_build(&pl, &g, WIN, GIB, B, 0x5eedull, why, sizeof why) != 0) {
        CHECK(0, "B=%u build: %s", B, why); return;
    }
    CHECK(pl.per_bucket == want_per_bucket, "B=%u per_bucket %d want %d", B, pl.per_bucket, want_per_bucket);
    CHECK(pl.batch_lines == B, "B=%u batch_lines %u", B, pl.batch_lines);
    CHECK(pl.prefill_lines == (uint32_t)WAYS << 10, "B=%u prefill_lines %u", B, pl.prefill_lines);
    CHECK(pl.t[0].nlines + pl.t[1].nlines == B, "B=%u ports cover %u", B, pl.t[0].nlines + pl.t[1].nlines);
    CHECK(pl.t[0].nlines == pl.t[1].nlines, "B=%u ports unbalanced", B);

    if (da_plan_check(&pl, &g, WIN, GIB, &qc, why, sizeof why) != 0) {
        CHECK(0, "B=%u R_GEOM: %s", B, why); return;
    }
    CHECK(qc.disjoint && qc.p_fills && qc.t_dupes == 0, "B=%u qc flags", B);
    CHECK(qc.t_buckets_touched == 1024 && qc.p_buckets_touched == 1024,
          "B=%u buckets t=%u p=%u", B, qc.t_buckets_touched, qc.p_buckets_touched);
    CHECK(qc.t_max_per_bucket == want_per_bucket && qc.t_min_per_bucket == want_per_bucket,
          "B=%u t per bucket %d..%d", B, qc.t_min_per_bucket, qc.t_max_per_bucket);
    CHECK(qc.p_max_per_bucket == WAYS && qc.p_min_per_bucket == WAYS,
          "B=%u p per bucket %d..%d", B, qc.p_min_per_bucket, qc.p_max_per_bucket);

    /* independent histogram */
    nb = 1u << g.nbucket_bits;
    ht = calloc(nb, sizeof *ht); hp = calloc(nb, sizeof *hp);
    for (uint32_t b = 0; b < nb && b < 1024; b++) port_of_bucket[b] = -1;
    for (int p = 0; p < DA_NPORT; p++)
        for (uint32_t i = 0; i < pl.t[p].nlines; i++) {
            uint64_t a = da_fam_addr(&pl.t[p], i);
            uint32_t b = da_bucket_of(&g, a);
            CHECK((a & 63) == 0 && a >= WIN && a < WIN + GIB, "B=%u addr 0x%" PRIx64 " off-window", B, a);
            CHECK((a & (1ull << pl.sep_bit)) == 0, "B=%u a target carries the separator bit", B);
            ht[b]++;
            if (port_of_bucket[b] < 0) port_of_bucket[b] = p;
            CHECK(port_of_bucket[b] == p, "B=%u bucket %u touched by both ports", B, b);
        }
    for (int p = 0; p < DA_NPORT; p++)
        for (uint32_t i = 0; i < pl.p[p].nlines; i++) {
            uint64_t a = da_fam_addr(&pl.p[p], i);
            CHECK((a & (1ull << pl.sep_bit)) != 0, "B=%u a prefill line misses the separator bit", B);
            hp[da_bucket_of(&g, a)]++;
        }
    for (uint32_t b = 0; b < nb; b++) {
        CHECK(ht[b] == want_per_bucket, "B=%u bucket %u holds %u targets", B, b, ht[b]);
        CHECK(hp[b] == WAYS, "B=%u bucket %u holds %u prefill lines", B, b, hp[b]);
    }
    /* the walker digest the hardware is checked against is plat_walk's */
    for (int p = 0; p < DA_NPORT; p++)
        CHECK(da_fam_acc(&pl.t[p], pl.t[p].nlines) == plat_walk_acc(&pl.t[p].w, pl.t[p].nlines, 0),
              "B=%u acc golden", B);
    free(ht); free(hp);
}

/* One bucket must be far from itself inside a pass: the walker's counter puts
 * the bucket bits first, so a bucket does not come back until every other
 * bucket of that port has been visited. */
static void t_spacing(void)
{
    da_geom_t g; da_plan_t pl; char why[192] = "";
    if (geom(&g) != 0) return;
    if (da_plan_build(&pl, &g, WIN, GIB, 4096, 1, why, sizeof why) != 0) { CHECK(0, "%s", why); return; }
    for (uint32_t i = 0; i < 512; i++) {
        uint32_t a = da_bucket_of(&g, da_fam_addr(&pl.t[0], i));
        uint32_t b = da_bucket_of(&g, da_fam_addr(&pl.t[0], i + 512));
        CHECK(a == b, "the second visit to a bucket is not 512 ops later (i=%u)", i);
    }
    for (uint32_t i = 0; i < 512; i++)
        for (uint32_t j = i + 1; j < 512; j++)
            if (da_bucket_of(&g, da_fam_addr(&pl.t[0], i)) == da_bucket_of(&g, da_fam_addr(&pl.t[0], j))) {
                CHECK(0, "buckets repeat inside one sweep (%u,%u)", i, j);
                return;
            }
}

/* A different seed must move the LINES without moving the BUCKETS. */
static void t_seed(void)
{
    da_geom_t g; da_plan_t a, b; char why[192] = "";
    int moved = 0;
    if (geom(&g) != 0) return;
    if (da_plan_build(&a, &g, WIN, GIB, 2048, 1, why, sizeof why) != 0) { CHECK(0, "%s", why); return; }
    if (da_plan_build(&b, &g, WIN, GIB, 2048, 2, why, sizeof why) != 0) { CHECK(0, "%s", why); return; }
    for (uint32_t i = 0; i < a.t[0].nlines; i++) {
        uint64_t x = da_fam_addr(&a.t[0], i), y = da_fam_addr(&b.t[0], i);
        CHECK(da_bucket_of(&g, x) == da_bucket_of(&g, y), "seed changed bucket at %u", i);
        if (x != y) moved = 1;
    }
    CHECK(moved, "seed 1 and seed 2 produced identical lines");
}

static void t_refusals(void)
{
    da_geom_t g; da_plan_t pl; char why[192] = "";
    if (geom(&g) != 0) return;
    /* 8192 targets = 8 per bucket in a 4-way bucket: the empty arm would
     * replace, which destroys the whole comparison. Must be refused. */
    CHECK(da_plan_build(&pl, &g, WIN, GIB, 8192, 1, why, sizeof why) != 0, "B=8192 must be refused");
    CHECK(strstr(why, "would replace") != NULL, "why: %s", why);
    /* not a multiple of the bucket count */
    CHECK(da_plan_build(&pl, &g, WIN, GIB, 1000, 1, why, sizeof why) != 0, "B=1000 must be refused");
    /* a geometry with too few verified tag bits cannot separate T, P and seed */
    {
        da_geom_t small;
        if (da_geom_init(&small, BUCKETS, "7,17", WAYS, HMC, why, sizeof why) == 0)
            CHECK(da_plan_build(&pl, &small, WIN, GIB, 1024, 1, why, sizeof why) != 0,
                  "two tag bits must be refused for a 4-way prefill");
    }
}

int main(void)
{
    t_geom();
    t_plan(1024, 1);
    t_plan(2048, 2);
    t_plan(4096, 4);
    t_spacing();
    t_seed();
    t_refusals();
    if (fails) { fprintf(stderr, "da_addr_test: %d FAILURES\n", fails); return 1; }
    printf("da_addr_test: PASS\n");
    return 0;
}
