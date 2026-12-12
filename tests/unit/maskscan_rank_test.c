/**
 * File: tests/unit/maskscan_rank_test.c
 * Author: Peichen Guo (harness scaffolded with Claude)
 * Description:
 *   The pure half of the HitMe flip-mask scan
 *   (doc/specs/done/2026-08-22-hitme-class-maskscan-ds.zh.md section 8): mask-list
 *   parsing, the GF(2) span / rank / apparent-class arithmetic, the XOR
 *   closure check, and the per-mask verdict rule table.
 *
 *   WHY THESE GET A UNIT TEST AND THE REST OF THE PROBE DOES NOT. Everything
 *   here runs on a laptop, and everything here carries the run's CONCLUSION:
 *   the probe reports `rank` and `2^rank` apparent conflict classes, and a
 *   sign error in the elimination would produce a wrong but perfectly
 *   plausible class count that no hardware gate could catch. The measurement
 *   half (PMON windows, the two-core build, the eviction oracle) needs the
 *   rig and lives in the probe.
 *
 *   No root, no FPGA, no MSR.
 */

#include <stdio.h>
#include <string.h>

#include "../../src/experiments/host_directory/hitme_maskscan_gf2.h"

static int fails;
#define CHECK(cond, ...) do {                                             \
        if (!(cond)) { fails++;                                           \
            printf("  FAIL %s:%d: ", __func__, __LINE__);                 \
            printf(__VA_ARGS__); printf("\n"); }                          \
    } while (0)

/* ---- the verdict rule table (spec section 4) --------------------------- */
static void t_verdict(void)
{
    /* kernel needs no self arm: an eviction proves the group both allocated
     * and conflicted. This asymmetry is the spec's, and it is deliberate. */
    CHECK(msgf_mask_verdict(100.0, 0, 0.0) == MSGF_V_KERNEL, "100%% flat?");
    CHECK(msgf_mask_verdict(50.0, 0, 0.0) == MSGF_V_KERNEL, "50%% is kernel");
    CHECK(msgf_mask_verdict(49.9, 0, 0.0) == MSGF_V_AMBIGUOUS, "49.9%%");

    /* nonkernel needs the self arm to prove the bucket can build and kill */
    CHECK(msgf_mask_verdict(0.0, 1, 100.0) == MSGF_V_NONKERNEL, "0/100");
    CHECK(msgf_mask_verdict(10.0, 1, 80.0) == MSGF_V_NONKERNEL, "cuts inclusive");
    CHECK(msgf_mask_verdict(0.0, 1, 79.9) == MSGF_V_BUILD_BROKEN, "weak self");
    CHECK(msgf_mask_verdict(0.0, 0, 100.0) == MSGF_V_BUILD_BROKEN, "no self arm");
    CHECK(msgf_mask_verdict(10.1, 1, 100.0) == MSGF_V_AMBIGUOUS, "10.1%%");
    CHECK(msgf_mask_verdict(30.0, 1, 100.0) == MSGF_V_AMBIGUOUS, "middle band");

    CHECK(!strcmp(msgf_verdict_name(MSGF_V_KERNEL), "mask_kernel"), "name k");
    CHECK(!strcmp(msgf_verdict_name(MSGF_V_NONKERNEL), "mask_nonkernel"), "name n");
    CHECK(!strcmp(msgf_verdict_name(MSGF_V_BUILD_BROKEN), "flip_build_broken"),
          "name b");
    CHECK(!strcmp(msgf_verdict_name(MSGF_V_THIN_BUCKET), "thin_bucket"), "name t");
    for (int v = 0; v < MSGF_V_N; v++)
        CHECK(msgf_verdict_name((msgf_verdict_t)v) != NULL, "name %d", v);
}

/* ---- mask list parsing -------------------------------------------------- */
static void t_parse(void)
{
    uint32_t m[8];
    int n = msgf_parse_masks("0x400,1,0x155", m, 8, 11, "--mask-list");
    CHECK(n == 3, "n=%d", n);
    CHECK(n == 3 && m[0] == 0x400 && m[1] == 1 && m[2] == 0x155,
          "parsed %x %x %x", m[0], m[1], m[2]);

    n = msgf_parse_masks(" 0x1 , 0x2 ", m, 8, 11, "--mask-list");
    CHECK(n == 2 && m[0] == 1 && m[1] == 2, "spaces: n=%d", n);

    printf("  (five parse errors below are EXPECTED)\n");
    CHECK(msgf_parse_masks("0x800", m, 8, 11, "x") < 0, "0x800 exceeds 11 bits");
    CHECK(msgf_parse_masks("0", m, 8, 11, "x") < 0, "0 is the anchor, not a flip");
    CHECK(msgf_parse_masks("zzz", m, 8, 11, "x") < 0, "not a number");
    CHECK(msgf_parse_masks("1,2,4", m, 2, 11, "x") < 0, "over max");
    CHECK(msgf_parse_masks("", m, 8, 11, "x") < 0, "empty");
}

/* ---- the span, the rank, and the class count ---------------------------- */
static void t_span(void)
{
    msgf_basis_t B;
    msgf_basis_init(&B);
    CHECK(msgf_dim(&B) == 0, "empty dim");
    CHECK(msgf_in_span(&B, 0), "0 is always spanned");
    CHECK(!msgf_in_span(&B, 1), "1 is not spanned by nothing");

    /* the H-B shape: no kernel mask at all -> rank 11, 2048 classes, i.e. the
     * partition is at least as fine as PA[16:6] itself */
    CHECK(msgf_rank(&B, 11) == 11, "rank");
    CHECK(msgf_classes(msgf_rank(&B, 11)) == 2048, "classes");

    CHECK(msgf_basis_add(&B, 0x400) == 1, "first add raises the dimension");
    CHECK(msgf_basis_add(&B, 0x400) == 0, "re-adding does not");
    CHECK(msgf_basis_add(&B, 0) == 0, "0 never raises the dimension");
    CHECK(msgf_in_span(&B, 0x400), "0x400 spanned");
    CHECK(!msgf_in_span(&B, 0x401), "0x401 not spanned");
    CHECK(msgf_rank(&B, 11) == 10 && msgf_classes(10) == 1024, "one mask");

    /* a fold: b_i ^ b_j in the kernel while neither b_i nor b_j is */
    msgf_basis_init(&B);
    msgf_basis_add(&B, 0x003);            /* PA[7] ^ PA[6] share an index line */
    CHECK(!msgf_in_span(&B, 0x001) && !msgf_in_span(&B, 0x002), "singletons out");
    CHECK(msgf_in_span(&B, 0x003), "the pair is in");

    /* composition: the span of two masks must hold their XOR */
    msgf_basis_init(&B);
    msgf_basis_add(&B, 0x003);
    msgf_basis_add(&B, 0x005);
    CHECK(msgf_dim(&B) == 2, "dim %d", msgf_dim(&B));
    CHECK(msgf_in_span(&B, 0x006), "0x003 ^ 0x005");
    CHECK(!msgf_in_span(&B, 0x007), "0x007 is outside");
    CHECK(msgf_rank(&B, 11) == 9 && msgf_classes(9) == 512, "two dims");

    /* linear dependence never inflates the dimension */
    CHECK(msgf_basis_add(&B, 0x006) == 0, "dependent add");
    CHECK(msgf_dim(&B) == 2, "still 2");

    /* order independence: the same set inserted backwards gives the same span */
    msgf_basis_t C;
    msgf_basis_init(&C);
    msgf_basis_add(&C, 0x006);
    msgf_basis_add(&C, 0x005);
    msgf_basis_add(&C, 0x003);
    CHECK(msgf_dim(&C) == 2, "order-independent dim");
    for (uint32_t v = 0; v < 2048; v++)
        CHECK(msgf_in_span(&B, v) == msgf_in_span(&C, v),
              "order-independent span at 0x%x", v);

    /* the full domain: every mask kernel -> rank 0 -> one class */
    msgf_basis_init(&B);
    for (int j = 0; j < 11; j++) msgf_basis_add(&B, 1u << j);
    CHECK(msgf_dim(&B) == 11 && msgf_rank(&B, 11) == 0, "full kernel");
    CHECK(msgf_classes(0) == 1, "one class");

    /* the span really is a subspace: closed under XOR, size 2^dim */
    msgf_basis_init(&B);
    msgf_basis_add(&B, 0x003);
    msgf_basis_add(&B, 0x014);
    int in = 0;
    for (uint32_t v = 0; v < 2048; v++) in += msgf_in_span(&B, v);
    CHECK(in == 4, "span size %d", in);
    for (uint32_t a = 0; a < 2048; a++)
        for (uint32_t b = 0; b < 2048; b++)
            if (msgf_in_span(&B, a) && msgf_in_span(&B, b))
                CHECK(msgf_in_span(&B, a ^ b), "closed at %x %x", a, b);
}

/* ---- pair generation (spec Phase 2) ------------------------------------- */
static void t_pairs(void)
{
    const uint32_t v[4] = { 1, 2, 4, 8 };
    uint32_t out[8];
    int n = msgf_pairs(v, 4, out, 8);
    CHECK(n == 6, "C(4,2) = %d", n);
    CHECK(n == 6 && out[0] == 3 && out[1] == 5 && out[2] == 9
          && out[3] == 6 && out[4] == 10 && out[5] == 12, "pair values");
    CHECK(msgf_pairs(v, 4, out, 5) == -1, "overflow is an error, not a truncation");
    CHECK(msgf_pairs(v, 1, out, 8) == 0, "one mask has no pairs");
}

/* ---- closure_gate ------------------------------------------------------- */
static void t_closure(void)
{
    msgf_basis_t K;
    uint32_t mask[4];
    msgf_verdict_t ver[4];
    int bad = 0;

    /* consistent: 0x003 kernel, its two singletons nonkernel */
    msgf_basis_init(&K);
    msgf_basis_add(&K, 0x003);
    mask[0] = 0x003; ver[0] = MSGF_V_KERNEL;
    mask[1] = 0x001; ver[1] = MSGF_V_NONKERNEL;
    mask[2] = 0x002; ver[2] = MSGF_V_NONKERNEL;
    CHECK(msgf_closure_ok(&K, mask, ver, 3, &bad), "consistent set");
    CHECK(bad == -1, "no bad index");

    /* NOT closed: 0x001 and 0x002 kernel but their XOR measured nonkernel */
    msgf_basis_init(&K);
    msgf_basis_add(&K, 0x001);
    msgf_basis_add(&K, 0x002);
    mask[0] = 0x001; ver[0] = MSGF_V_KERNEL;
    mask[1] = 0x002; ver[1] = MSGF_V_KERNEL;
    mask[2] = 0x003; ver[2] = MSGF_V_NONKERNEL;   /* must be kernel if linear */
    CHECK(!msgf_closure_ok(&K, mask, ver, 3, &bad), "XOR closure violated");
    CHECK(bad == 2, "first bad = %d", bad);

    /* a random mask disagreeing with the span prediction also fails */
    msgf_basis_init(&K);
    msgf_basis_add(&K, 0x400);
    mask[0] = 0x400; ver[0] = MSGF_V_KERNEL;
    mask[1] = 0x155; ver[1] = MSGF_V_KERNEL;      /* not in span(0x400) */
    CHECK(!msgf_closure_ok(&K, mask, ver, 2, &bad), "span prediction violated");

    /* indefinite verdicts do not bind: they are not evidence either way */
    mask[1] = 0x155; ver[1] = MSGF_V_AMBIGUOUS;
    CHECK(msgf_closure_ok(&K, mask, ver, 2, &bad), "ambiguous does not bind");
    ver[1] = MSGF_V_BUILD_BROKEN;
    CHECK(msgf_closure_ok(&K, mask, ver, 2, &bad), "build_broken does not bind");
    ver[1] = MSGF_V_THIN_BUCKET;
    CHECK(msgf_closure_ok(&K, mask, ver, 2, &bad), "thin_bucket does not bind");

    /* the H-B shape: empty kernel, every mask nonkernel -> closed */
    msgf_basis_init(&K);
    for (int i = 0; i < 4; i++) { mask[i] = 1u << i; ver[i] = MSGF_V_NONKERNEL; }
    CHECK(msgf_closure_ok(&K, mask, ver, 4, &bad), "empty kernel is closed");
}

int main(void)
{
    printf("== maskscan GF(2) / verdict-rule unit test ==\n");
    t_verdict();
    t_parse();
    t_span();
    t_pairs();
    t_closure();
    printf("%s\n", fails ? "FAILED" : "PASS");
    return fails ? 1 : 0;
}
