/**
 * File: tests/unit/congruent_pool_test.c
 * Author: Peichen Guo (harness scaffolded with Claude)
 * Email: pguo36@wisc.edu
 * Description:
 *   The congruent-pool enumerator (src/coherence/congruent_pool.c), pinned
 *   against a SYNTHETIC address map and a SYNTHETIC chunk list.
 *   Design spec: doc/specs/done/2026-08-22-rsf-congruent-geometry-ds.zh.md section 8.
 *
 *   WHY A SYNTHETIC MAP IS THE RIGHT GATE. On the rig the enumerator's output
 *   is checked by hammering a sample of its pool back to a CHA -- but that
 *   check only says "these lines are where the table says", not "the predicate
 *   selected the right relation". A pool built with `!=` where `==` was meant
 *   still passes a hammer check line by line and produces a perfectly smooth,
 *   perfectly wrong curve. Here the map is chosen so every class has an EXACT
 *   expected count, so an inverted or off-by-one predicate cannot survive.
 *
 *   THE MAP. delta[17..21] = {1,2,4,8,16} makes the slice function's
 *   dependence on PA[21:17] a basis of GF(2)^5, and set = PA[16:6] is the
 *   identity on eleven more bits. The joint map from PA[27:6] (22 bits) onto
 *   (cha, set) (5 + 11 = 16 bits) therefore has full rank 16, so over a
 *   contiguous 2^22-line chunk every (cha, set) pair holds EXACTLY 2^6 = 64
 *   lines. Every count below is that arithmetic, not a tolerance.
 *
 *   No root, no FPGA, no hardware: the buffer's `base` is NULL and never
 *   dereferenced, which is the property that makes congruent_pool_enum pure.
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "coherence/congruent_pool.h"

static int g_fail = 0;

#define CHECK(cond, ...) do {                                       \
    if (!(cond)) { g_fail++;                                        \
        printf("  FAIL %s:%d ", __FILE__, __LINE__);                \
        printf(__VA_ARGS__); printf("\n"); }                        \
} while (0)

/* ---- the synthetic world -------------------------------------------------- */

#define CHUNK_LINES  (1u << 22)          /* 4194304 lines = 256 MiB           */
#define CHUNK_BYTES  ((size_t)CHUNK_LINES * 64)
#define CHUNK_PHYS   0x4080000000ULL     /* PA[38] = 1: needs the high table  */

#define N_U     ((long)CHUNK_LINES)
#define N_C     (N_U / 32)               /* 131072                            */
#define N_S     (N_U / 2048)             /* 2048                              */
#define N_CS    (N_U / (32 * 2048))      /* 64                                */
#define N_NC    (N_U - N_C)
#define N_NC_S  (N_S - N_CS)

static void build_map(plat_addr_map_t *m, int with_high)
{
    plat_addr_map_init(m);
    m->base_pa  = CHUNK_PHYS;
    m->base_cha = 0;
    m->sock     = 1;
    m->node     = 2;
    m->nslice   = 32;
    m->linear   = 1;
    m->set_lo   = 6;
    m->set_hi   = 16;
    /* Arbitrary below 17; a GF(2)^5 basis on PA[21:17]; arbitrary above. */
    static const int LOW[11]  = { 1, 2, 20, 8, 1, 18, 13, 6, 1, 27, 3 };   /* b = 6..16  */
    static const int HIGH[8]  = { 21, 7, 30, 11, 25, 4, 17, 9 };           /* b = 22..29 */
    for (int b = 6; b <= 16; b++) m->delta[b] = LOW[b - 6];
    m->delta[17] = 1; m->delta[18] = 2; m->delta[19] = 4;
    m->delta[20] = 8; m->delta[21] = 16;
    for (int b = 22; b <= 29; b++) m->delta[b] = HIGH[b - 22];
    if (with_high) {
        m->c0 = 0;
        for (int b = 30; b <= 38; b++) m->hi_delta[b] = (b * 7 + 3) & 31;
        m->hi_windows = 16;
        /* base_cha must AGREE with the high table, or plat_addr_cha_of's two
         * paths would disagree the moment a caller compared them. */
        m->base_cha = plat_addr_base_cha_of(m, CHUNK_PHYS);
    }
}

static void build_buf(plat_buf_t *b, plat_chunk_t *ch)
{
    memset(b, 0, sizeof *b);
    ch[0].virt  = NULL;
    ch[0].phys  = CHUNK_PHYS;
    ch[0].bytes = CHUNK_BYTES;
    b->base     = NULL;
    b->bytes    = CHUNK_BYTES;
    b->node     = 2;
    b->page     = PLAT_PAGE_1G;
    b->chunks   = ch;
    b->nchunks  = 1;
}

/* ---- helpers -------------------------------------------------------------- */

static long enum_class(const plat_addr_map_t *m, const plat_buf_t *b,
                       uint64_t vpa, cp_class_t cls, int flip,
                       uint32_t *out, long max, long *skipped)
{
    return congruent_pool_enum(m, b, vpa, cls, flip, out, max, skipped);
}

static int in_list(const uint32_t *a, long n, uint32_t v)
{
    for (long i = 0; i < n; i++) if (a[i] == v) return 1;
    return 0;
}

int main(void)
{
    plat_addr_map_t m;
    plat_chunk_t    ch[1];
    plat_buf_t      buf;
    build_map(&m, 1);
    build_buf(&buf, ch);

    /* The victim sits OUTSIDE the pool (on the rig it is in its own buffer),
     * one 1 GiB window below, so no self-exclusion masks a count. */
    const uint64_t VPA = CHUNK_PHYS - (1ULL << 30) + 0x12340;
    int      vcha = plat_addr_cha_of(&m, VPA);
    uint32_t vset = plat_addr_set_of(&m, VPA);
    printf("congruent_pool_test: victim pa=0x%llx cha=%d set=%u\n",
           (unsigned long long)VPA, vcha, vset);
    CHECK(vcha >= 0 && vcha < 32, "victim cha %d out of range", vcha);
    CHECK(vset == ((VPA >> 6) & 0x7FF), "victim set %u != PA[16:6]", vset);

    uint32_t *out = malloc((size_t)CHUNK_LINES * sizeof(uint32_t));
    uint32_t *cs  = malloc((size_t)N_CS * 4 * sizeof(uint32_t));
    if (!out || !cs) { printf("malloc failed\n"); return 1; }

    /* ---- 1. the six main classes have EXACT counts ------------------------ */
    struct { const char *nm; cp_class_t cls; long want; } T[] = {
        { "U",    CP_U,    N_U    },
        { "C",    CP_C,    N_C    },
        { "S",    CP_S,    N_S    },
        { "CS",   CP_CS,   N_CS   },
        { "nC",   CP_NC,   N_NC   },
        { "nC_S", CP_NC_S, N_NC_S },
    };
    for (size_t i = 0; i < sizeof T / sizeof T[0]; i++) {
        long skipped = -1;
        long n = enum_class(&m, &buf, VPA, T[i].cls, -1, out,
                            (long)CHUNK_LINES, &skipped);
        printf("  %-5s -> %8ld (want %8ld)  skipped_unmapped=%ld\n",
               T[i].nm, n, T[i].want, skipped);
        CHECK(n == T[i].want, "%s: got %ld want %ld", T[i].nm, n, T[i].want);
        CHECK(skipped == 0, "%s: %ld lines the map refused", T[i].nm, skipped);
    }

    /* ---- 2. the classes partition the buffer the way the names say -------- */
    {
        long nc = enum_class(&m, &buf, VPA, CP_C,  -1, out, (long)CHUNK_LINES, NULL);
        long nn = enum_class(&m, &buf, VPA, CP_NC, -1, cs,  (long)N_CS * 4,     NULL);
        (void)nn;
        CHECK(nc + N_NC == N_U, "C + nC != U (%ld + %ld != %ld)", nc, N_NC, N_U);
    }

    /* ---- 3. every selected line really satisfies the relation ------------- */
    {
        long n = enum_class(&m, &buf, VPA, CP_CS, -1, cs, (long)N_CS * 4, NULL);
        CHECK(n == N_CS, "CS recount %ld", n);
        int all_ok = 1;
        for (long i = 0; i < n; i++) {
            uint64_t pa = cp_line_pa(&buf, cs[i]);
            if (plat_addr_cha_of(&m, pa) != vcha) all_ok = 0;
            if (plat_addr_set_of(&m, pa) != vset) all_ok = 0;
        }
        CHECK(all_ok, "a CS line is not congruent with the victim");
        /* ascending, no duplicates */
        int asc = 1;
        for (long i = 1; i < n; i++) if (cs[i] <= cs[i-1]) asc = 0;
        CHECK(asc, "CS pool is not strictly ascending in line index");
    }

    /* ---- 4. CS_flip: disjoint below set_hi, subset above ------------------ */
    {
        long ncs = enum_class(&m, &buf, VPA, CP_CS, -1, cs, (long)N_CS * 4, NULL);
        for (int b = 6; b <= 16; b++) {
            long n = enum_class(&m, &buf, VPA, CP_CS_FLIP, b, out,
                                (long)CHUNK_LINES, NULL);
            CHECK(n == N_CS, "CS_flip%d count %ld want %ld", b, n, N_CS);
            int disjoint = 1;
            for (long i = 0; i < n && disjoint; i++)
                if (in_list(cs, ncs, out[i])) disjoint = 0;
            CHECK(disjoint, "CS_flip%d overlaps CS", b);
            /* and the set index differs in exactly bit b */
            int exact = 1;
            for (long i = 0; i < n && exact; i++) {
                uint64_t pa = cp_line_pa(&buf, out[i]);
                if (plat_addr_cha_of(&m, pa) != vcha) exact = 0;
                if ((plat_addr_set_of(&m, pa) ^ vset) != (1u << (b - 6))) exact = 0;
            }
            CHECK(exact, "CS_flip%d selected a line differing in another bit", b);
        }
        /* Above set_hi the class is CS restricted to the lines whose PA bit b
         * is opposite the victim's, so the expected count is countable from
         * the CS pool itself. Only bits that actually VARY inside the chunk
         * can split it -- bit 28 and up are pinned by the chunk base, and a
         * count of 0 there is correct, not a bug. */
        int split_seen = 0;
        for (int b = 17; b <= 29; b++) {
            long want = 0;
            for (long i = 0; i < ncs; i++) {
                uint64_t pa = cp_line_pa(&buf, cs[i]);
                if (((pa ^ VPA) >> b) & 1ULL) want++;
            }
            long n = enum_class(&m, &buf, VPA, CP_CS_FLIP, b, out,
                                (long)CHUNK_LINES, NULL);
            CHECK(n == want, "CS_flip%d count %ld want %ld", b, n, want);
            int subset = 1;
            for (long i = 0; i < n && subset; i++)
                if (!in_list(cs, ncs, out[i])) subset = 0;
            CHECK(subset, "CS_flip%d (b > set_hi) is not a subset of CS", b);
            if (n > 0 && n < ncs) split_seen = 1;
        }
        CHECK(split_seen, "no bit above set_hi split the CS pool -- the "
              "synthetic chunk is too small to exercise the b > set_hi half");
    }

    /* ---- 5. the refusals -------------------------------------------------- */
    {
        plat_addr_map_t nohigh; build_map(&nohigh, 0);
        long n = enum_class(&nohigh, &buf, VPA, CP_U, -1, out, 16, NULL);
        CHECK(n == -1, "no high table must refuse, got %ld", n);

        plat_addr_map_t noset; build_map(&noset, 1);
        noset.set_lo = 0; noset.set_hi = 0;
        n = enum_class(&noset, &buf, VPA, CP_S, -1, out, 16, NULL);
        CHECK(n == -1, "unverified set range must refuse, got %ld", n);

        /* A victim PA with an unidentified high bit: the map has no hi_delta
         * for bit 40, so cha_of() refuses and so must the enumerator. */
        n = enum_class(&m, &buf, VPA | (1ULL << 40), CP_CS, -1, out, 16, NULL);
        CHECK(n == -1, "unmappable victim must refuse, got %ld", n);

        n = enum_class(&m, &buf, VPA, CP_U, -1, out, 0, NULL);
        CHECK(n == -1, "max <= 0 must refuse, got %ld", n);
    }

    /* ---- 6. lines the map refuses are SKIPPED and COUNTED, never guessed -- */
    {
        plat_chunk_t bad[2]; plat_buf_t bb;
        build_buf(&bb, bad);
        bad[1].virt  = NULL;
        bad[1].phys  = 1ULL << 45;                 /* no hi_delta[45] fitted   */
        bad[1].bytes = 4096;
        bb.nchunks = 2;
        bb.bytes  += 4096;
        long skipped = -1;
        long n = enum_class(&m, &bb, VPA, CP_U, -1, out, (long)CHUNK_LINES + 64,
                            &skipped);
        CHECK(n == N_U, "unmapped chunk must not be selected (got %ld)", n);
        CHECK(skipped == 64, "unmapped lines skipped %ld want 64", skipped);
    }

    /* ---- 7. the cap is honoured ------------------------------------------- */
    {
        long n = enum_class(&m, &buf, VPA, CP_U, -1, out, 1000, NULL);
        CHECK(n == 1000, "cap: got %ld want 1000", n);
    }

    /* ---- 8. cp_line_pa round-trips, and past the end gives 0 -------------- */
    {
        CHECK(cp_line_pa(&buf, 0) == CHUNK_PHYS, "line 0 pa wrong");
        CHECK(cp_line_pa(&buf, 1) == CHUNK_PHYS + 64, "line 1 pa wrong");
        CHECK(cp_line_pa(&buf, CHUNK_LINES - 1) == CHUNK_PHYS + (uint64_t)(CHUNK_LINES-1)*64,
              "last line pa wrong");
        CHECK(cp_line_pa(&buf, CHUNK_LINES) == 0, "past-the-end must be 0");
    }

    /* ---- 9. the shuffle is a permutation, seeded, and actually moves ------ */
    {
        enum { NS = 4096 };
        uint32_t a[NS], b[NS];
        for (int i = 0; i < NS; i++) a[i] = b[i] = (uint32_t)i;
        congruent_pool_shuffle(a, NS, 0xC0FFEEULL);
        congruent_pool_shuffle(b, NS, 0xC0FFEEULL);
        CHECK(!memcmp(a, b, sizeof a), "shuffle is not deterministic for a seed");
        int moved = 0; for (int i = 0; i < NS; i++) if (a[i] != (uint32_t)i) moved++;
        CHECK(moved > NS / 2, "shuffle barely moved anything (%d of %d)", moved, NS);
        char *seen = calloc(NS, 1);
        for (int i = 0; i < NS; i++) { CHECK(a[i] < NS, "shuffle out of range"); seen[a[i]] = 1; }
        int all = 1; for (int i = 0; i < NS; i++) if (!seen[i]) all = 0;
        CHECK(all, "shuffle is not a permutation");
        free(seen);
        congruent_pool_shuffle(b, NS, 0xC0FFEFULL);
        CHECK(memcmp(a, b, sizeof a), "two different seeds gave the same order");
    }

    /* ---- 10. the class-name round trip ----------------------------------- */
    {
        const char *NM[] = { "U", "C", "S", "CS", "nC", "nC_S", "CS_flip12" };
        for (size_t i = 0; i < sizeof NM / sizeof NM[0]; i++) {
            cp_class_t c; int fb = -2; char nb[16];
            CHECK(cp_class_parse(NM[i], &c, &fb) == 0, "parse %s failed", NM[i]);
            CHECK(!strcmp(cp_class_name(c, fb, nb, sizeof nb), NM[i]),
                  "round trip %s -> %s", NM[i], nb);
        }
        cp_class_t c; int fb;
        CHECK(cp_class_parse("nope", &c, &fb) == -1, "unknown class accepted");
        CHECK(cp_class_parse("CS_flip", &c, &fb) == -1, "bare CS_flip accepted");
    }

    free(out); free(cs);
    printf("congruent_pool_test: %s (%d failure%s)\n",
           g_fail ? "FAIL" : "PASS", g_fail, g_fail == 1 ? "" : "s");
    return g_fail ? 1 : 0;
}
