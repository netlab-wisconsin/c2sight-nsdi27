/**
 * File: tests/unit/hi_chain_list_test.c
 * Author: Peichen Guo
 * Description:
 *   hi_chain_build_list(): the ldir_sf_busy probe's WRAPPING chase ring over
 *   a scattered address list.
 *   Spec: doc/specs/2026-08-21-ldir-sf-busy-ds.zh.md §3.2.
 *
 *   THE ONE PROPERTY EVERYTHING ELSE RESTS ON.  The probe does not read its
 *   block index out of memory -- it counts hops and divides
 *   (`block = (consumed / ring_block) % nblocks`), because an extra load in
 *   the timed loop would be part of the number being measured.  That division
 *   is correct only while the chain visits EVERY entry of block b before ANY
 *   entry of block b+1.  A permutation that leaked across a block boundary
 *   would put the probe in one block while its published cursor said another,
 *   which desynchronises the holder pool's lead window: the holder would be
 *   re-writing lines the probe has already passed, the probe would be reading
 *   lines nobody holds, and the run would report a clean forward-free curve
 *   with every gate green.  So: per-block permutation, in block order, is
 *   assertion 1.
 *
 *   Assertion 2 is the WRAP -- the ring must have no end, or the probe runs
 *   out of chain mid-window and the cell reports an exhausted extent.
 *   Assertion 3 is that offset 0 is the ONLY byte written, because
 *   +HI_STORE_OFF is where the pressure's RFOs land and a builder that
 *   cleared the whole line would erase them (and, on a real run, would put
 *   every line of the ring in the builder's OWN cache in M state).
 *
 *   No root, no FPGA, no threads: the "lines" are malloc'd.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../../src/experiments/home_interference/hi_chain.h"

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

#define N      4096u
#define BLOCK   256u
#define NBLOCK (N / BLOCK)

/* A scattered list: the lines are NOT in address order, so a builder that
 * quietly sorted them or walked memory instead of the list would fail the
 * block-containment test below. */
static void build_list(char *arena, volatile uint64_t **lines, unsigned n)
{
    unsigned *ord = malloc(n * sizeof *ord);
    uint64_t  s   = 0xC0FFEEu;
    for (unsigned i = 0; i < n; i++) ord[i] = i;
    for (unsigned i = n - 1; i > 0; i--) {
        unsigned j = (unsigned)(hi_mix64(&s) % (i + 1));
        unsigned t = ord[i]; ord[i] = ord[j]; ord[j] = t;
    }
    for (unsigned i = 0; i < n; i++)
        lines[i] = (volatile uint64_t *)(arena + (size_t)ord[i] * HI_LINE);
    free(ord);
}

/* Index of @va in the list, or -1. */
static long idx_of(volatile uint64_t *const *lines, unsigned n, uint64_t va)
{
    for (unsigned i = 0; i < n; i++)
        if ((uint64_t)(uintptr_t)lines[i] == va) return (long)i;
    return -1;
}

int main(void)
{
    char *arena = aligned_alloc(HI_LINE, (size_t)N * HI_LINE);
    volatile uint64_t **lines = malloc(N * sizeof *lines);
    if (!arena || !lines) { fprintf(stderr, "OOM\n"); return 1; }
    memset(arena, 0xAB, (size_t)N * HI_LINE);      /* poison every byte */
    build_list(arena, lines, N);

    uint64_t *head = hi_chain_build_list(lines, N, BLOCK, 12345);
    CHECK(head != NULL, "build returned NULL");
    if (!head) return 1;

    /* 1. ONE LAP VISITS EVERY ENTRY EXACTLY ONCE, IN BLOCK ORDER. */
    char *seen = calloc(N, 1);
    uint64_t p = (uint64_t)(uintptr_t)head;
    for (unsigned step = 0; step < N; step++) {
        long i = idx_of(lines, N, p);
        CHECK(i >= 0, "step %u left the list", step);
        if (i < 0) break;
        CHECK(!seen[i], "step %u revisits entry %ld inside one lap", step, i);
        seen[i] = 1;
        /* THE BLOCK CONTAINMENT ASSERTION: after `step` hops the walker must
         * be inside block step / BLOCK, which is exactly what the probe
         * computes without loading anything. */
        CHECK((unsigned)i / BLOCK == step / BLOCK,
              "step %u is in block %lu, but the probe would compute %u",
              step, (unsigned long)((unsigned)i / BLOCK), step / BLOCK);
        p = *(uint64_t *)(uintptr_t)p;
    }
    unsigned nseen = 0;
    for (unsigned i = 0; i < N; i++) nseen += (unsigned)seen[i];
    CHECK(nseen == N, "one lap covered %u of %u entries", nseen, N);

    /* 2. IT WRAPS: after N hops the walker is back at the head, and it keeps
     * going -- the probe's window ends on a clock, not on a terminator. */
    CHECK(p == (uint64_t)(uintptr_t)head, "the ring does not wrap to the head");
    for (unsigned step = 0; step < N + 7; step++) {
        CHECK(p != 0, "the ring terminated at step %u of lap 2", step);
        if (!p) break;
        p = *(uint64_t *)(uintptr_t)p;
    }

    /* 3. LAP 2 REPEATS LAP 1's ORDER.  The holder writes a line once per lap
     * and the probe's cursor is (consumed / block) % nblocks, so a ring whose
     * order changed between laps would break the lead-window arithmetic on
     * every lap but the first. */
    p = (uint64_t)(uintptr_t)head;
    uint64_t *lap1 = malloc((size_t)N * sizeof *lap1);
    for (unsigned i = 0; i < N; i++) { lap1[i] = p; p = *(uint64_t *)(uintptr_t)p; }
    for (unsigned i = 0; i < N; i++) {
        CHECK(p == lap1[i], "lap 2 diverges at step %u", i);
        if (p != lap1[i]) break;
        p = *(uint64_t *)(uintptr_t)p;
    }

    /* 4. ONLY OFFSET 0 IS WRITTEN.  Everything from byte 8 to the end of each
     * line must still be the poison -- +HI_STORE_OFF in particular, which is
     * where the pressure's RFOs land. */
    unsigned dirty = 0;
    for (unsigned i = 0; i < N; i++) {
        const unsigned char *l = (const unsigned char *)lines[i];
        for (unsigned b = 8; b < HI_LINE; b++) if (l[b] != 0xAB) { dirty++; break; }
    }
    CHECK(dirty == 0, "%u lines had bytes past offset 0 written", dirty);
    CHECK(*((const unsigned char *)lines[0] + HI_STORE_OFF) == 0xAB,
          "+HI_STORE_OFF was overwritten");

    /* 5. DETERMINISM AND SEED SENSITIVITY: a run has to be reproducible from
     * its manifest's seed, and two seeds must not give the same ring. */
    uint64_t *h2 = hi_chain_build_list(lines, N, BLOCK, 12345);
    CHECK(h2 == head, "same seed, different head");
    uint64_t *h3 = hi_chain_build_list(lines, N, BLOCK, 999);
    (void)h3;
    p = (uint64_t)(uintptr_t)h3;
    int same = 1;
    for (unsigned i = 0; i < N && same; i++) {
        if (p != lap1[i]) same = 0;
        p = *(uint64_t *)(uintptr_t)p;
    }
    CHECK(!same, "the seed is ignored");

    /* 6. REFUSALS.  n == 0 must not return a chain that terminates: the
     * probe's walk loop has no end test for a wrapping ring, so a terminator
     * is a null dereference in the timed loop. */
    CHECK(hi_chain_build_list(NULL, N, BLOCK, 1) == NULL, "null list refused");
    CHECK(hi_chain_build_list(lines, 0, BLOCK, 1) == NULL, "n = 0 refused");
    CHECK(hi_chain_build_list(lines, N, 0, 1) == NULL, "block = 0 refused");
    CHECK(hi_chain_build_list(lines, N, 300, 1) == NULL,
          "a block that does not divide n is refused");

    /* 7. block == n is one big permutation, and block == 1 is the list in
     * order -- both legal, and the two ends of the ring_block knob. */
    CHECK(hi_chain_build_list(lines, N, N, 7) != NULL, "block == n");
    uint64_t *h1 = hi_chain_build_list(lines, N, 1, 7);
    CHECK(h1 == (uint64_t *)(uintptr_t)lines[0], "block == 1 starts at entry 0");
    p = (uint64_t)(uintptr_t)h1;
    for (unsigned i = 0; i < N; i++) {
        CHECK(p == (uint64_t)(uintptr_t)lines[i], "block == 1 diverges at %u", i);
        if (p != (uint64_t)(uintptr_t)lines[i]) break;
        p = *(uint64_t *)(uintptr_t)p;
    }

    free(lap1); free(seen); free(lines); free(arena);
    printf("hi_chain_list_test: %s (%d failures)\n", fails ? "FAIL" : "PASS",
           fails);
    return fails ? 1 : 0;
}
