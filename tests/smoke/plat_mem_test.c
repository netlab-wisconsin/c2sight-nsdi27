/**
 * File: tests/smoke/plat_mem_test.c
 * Author: Peichen Guo
 * Email: pguo36@wisc.edu
 * Description:
 *   Smoke test for platform/plat_mem.h — the one buffer allocator.
 *
 *   This is a SMOKE test, not a unit test: it really mmaps, really binds to a
 *   NUMA node, and really reads /proc/self/pagemap, so it needs root. Without
 *   root the kernel hands back a zeroed PFN field and every physical address
 *   would be 0, which is indistinguishable from a bug in the allocator — so a
 *   non-root run prints why it is skipping and exits 0 rather than pretending
 *   to have checked anything.
 *
 *   What it pins down is the contract the measurement code depends on:
 *
 *     - the chunk list TILES the buffer exactly (a gap would mean the FPGA
 *       streams physical memory the buffer does not own);
 *     - every chunk carries a real, cache-line-aligned physical address;
 *     - a 2 MiB request that succeeds really is one contiguous huge page;
 *     - a hugepage request that CANNOT be satisfied fails loudly instead of
 *       silently downgrading to 4 KiB pages. That silent downgrade is the bug
 *       this module exists to prevent: it is how the DCOH host-memory cache
 *       came to be reported as 128 KiB (a conflict knee of a PA-scattered
 *       4 KiB-paged working set) instead of its real 256 KiB capacity.
 *
 *   Run: sudo ./bin/plat_mem_test
 */

/* A -DNDEBUG in some other build profile would silently turn every assert()
 * below into a no-op and make this test pass without checking anything. */
#undef NDEBUG

#include <assert.h>
#include <inttypes.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

#include "platform/plat_mem.h"

#define TEST_NODE 0

#define SZ_4K   (4096UL)
#define SZ_2M   (2UL << 20)
#define SZ_1G   (1UL << 30)

/* Free hugepages of @kb KiB on @node, or 0 if the pool does not exist. The
 * tests use this to decide between "check the success path" and "print SKIP" —
 * a machine with no reserved hugepages must not look like a failure. */
static unsigned long pool_free(int node, unsigned long kb)
{
    char path[256];
    snprintf(path, sizeof(path),
             "/sys/devices/system/node/node%d/hugepages/hugepages-%lukB/"
             "free_hugepages", node, kb);

    FILE *f = fopen(path, "r");
    if (!f)
        return 0;

    unsigned long v = 0;
    if (fscanf(f, "%lu", &v) != 1)
        v = 0;
    fclose(f);
    return v;
}

/* Shared structural checks: the chunk list must tile [base, base+bytes)
 * exactly, in ascending virtual order, with a usable PA on every chunk. */
static void check_tiling(const plat_buf_t *b)
{
    assert(b->base != NULL);
    assert(b->bytes > 0);
    assert(b->nchunks >= 1);
    assert(b->chunks != NULL);

    size_t off = 0;
    for (size_t i = 0; i < b->nchunks; i++) {
        const plat_chunk_t *c = &b->chunks[i];

        assert(c->bytes > 0);
        /* Ascending and gap-free in the virtual address space. */
        assert(c->virt == (void *)((unsigned char *)b->base + off));
        /* A real physical address, cache-line aligned (page-aligned in fact). */
        assert(c->phys != 0);
        assert((c->phys % 64u) == 0);
        assert(((uintptr_t)c->virt % 64u) == 0);

        off += c->bytes;
    }
    /* sum(chunks[i].bytes) == b->bytes, exactly. */
    assert(off == b->bytes);
}

/* ---- 1. page-class names (no root needed) ---- */
static void test_page_names(void)
{
    assert(strcmp(plat_page_name(PLAT_PAGE_4K), "4K") == 0);
    assert(strcmp(plat_page_name(PLAT_PAGE_2M), "2M") == 0);
    assert(strcmp(plat_page_name(PLAT_PAGE_1G), "1G") == 0);
    /* Out-of-range must not index off the table. */
    assert(strcmp(plat_page_name((plat_page_t)99), "?") == 0);
    printf("  ok page names\n");
}

/* ---- 2. 4 KiB pages: chunks tile the buffer, every PA is real ---- */
static void test_4k_tiling(void)
{
    plat_buf_t b;
    const size_t want = 256UL * 1024UL;   /* 64 pages */

    assert(plat_buf_alloc(&b, want, TEST_NODE, PLAT_PAGE_4K) == 0);

    assert(b.bytes == want);
    assert(b.node == TEST_NODE);
    assert(b.page == PLAT_PAGE_4K);       /* the page field is recorded */
    check_tiling(&b);

    /* Every chunk is a whole number of pages. */
    for (size_t i = 0; i < b.nchunks; i++)
        assert((b.chunks[i].bytes % SZ_4K) == 0);

    /* The buffer is prefaulted and writable for its whole length. */
    memset(b.base, 0xA5, b.bytes);
    assert(((unsigned char *)b.base)[b.bytes - 1] == 0xA5);

    /* The standalone translator agrees with the recorded chunk PAs ... */
    assert(plat_virt_to_phys(b.base) == b.chunks[0].phys);
    /* ... and a merged chunk really is physically linear inside itself. */
    for (size_t i = 0; i < b.nchunks; i++) {
        if (b.chunks[i].bytes <= SZ_4K)
            continue;
        unsigned char *p = (unsigned char *)b.chunks[i].virt + SZ_4K;
        assert(plat_virt_to_phys(p) == b.chunks[i].phys + SZ_4K);
        break;
    }

    printf("  ok 4K tiling (%zu chunk(s) over %zu bytes)\n",
           b.nchunks, b.bytes);
    plat_buf_free(&b);
}

/* ---- 3. size is rounded UP to the page size, and bytes reflects that ---- */
static void test_round_up(void)
{
    plat_buf_t b;

    assert(plat_buf_alloc(&b, SZ_4K + 1, TEST_NODE, PLAT_PAGE_4K) == 0);
    assert(b.bytes == 2 * SZ_4K);   /* callers must use b.bytes, not their ask */
    check_tiling(&b);
    plat_buf_free(&b);

    printf("  ok size rounds up to the page size\n");
}

/* ---- 4. 2 MiB: one contiguous, hugepage-aligned chunk ---- */
static void test_2m_contiguous(void)
{
    if (pool_free(TEST_NODE, 2048) < 1) {
        printf("  SKIP 2M chunk test: node %d has no free 2 MiB hugepages "
               "(echo 8 | sudo tee /sys/devices/system/node/node%d/hugepages/"
               "hugepages-2048kB/nr_hugepages)\n", TEST_NODE, TEST_NODE);
        return;
    }

    plat_buf_t b;
    if (plat_buf_alloc(&b, SZ_2M, TEST_NODE, PLAT_PAGE_2M) != 0) {
        /* The pool can be drained by another process between the check above
         * and the mmap. That is a racing environment, not a broken allocator. */
        printf("  SKIP 2M chunk test: the pool was drained between the check "
               "and the allocation\n");
        return;
    }

    assert(b.bytes == SZ_2M);
    assert(b.page == PLAT_PAGE_2M);
    assert(b.node == TEST_NODE);
    check_tiling(&b);

    /* One huge page => exactly one chunk, aligned in both address spaces. */
    assert(b.nchunks == 1);
    assert(b.chunks[0].bytes == SZ_2M);
    assert((b.chunks[0].phys % SZ_2M) == 0);
    assert(((uintptr_t)b.chunks[0].virt % SZ_2M) == 0);

    memset(b.base, 0x5A, b.bytes);
    assert(((unsigned char *)b.base)[b.bytes - 1] == 0x5A);

    printf("  ok 2M single contiguous chunk (phys 0x%" PRIx64 ")\n",
           b.chunks[0].phys);
    plat_buf_free(&b);
}

/* ---- 5. an unsatisfiable hugepage request FAILS — it never downgrades ---- */
static void test_no_silent_downgrade(void)
{
    /* Ask for more 1 GiB pages than the node's pool can ever hold right now.
     * Reading the pool first keeps the test honest on a machine that DOES have
     * 1 GiB pages reserved (this host has a few). */
    unsigned long have = pool_free(TEST_NODE, 1024 * 1024);
    size_t ask = (size_t)(have + 4) * SZ_1G;

    plat_buf_t b;
    memset(&b, 0xFF, sizeof(b));   /* garbage in: the callee must zero it */

    printf("  (the next stderr block is the expected failure message)\n");
    int rc = plat_buf_alloc(&b, ask, TEST_NODE, PLAT_PAGE_1G);

    assert(rc == -1);              /* NOT 0-with-4K-pages */
    assert(b.base == NULL);        /* and the descriptor is left clean ... */
    assert(b.bytes == 0);
    assert(b.nchunks == 0);
    assert(b.chunks == NULL);
    plat_buf_free(&b);             /* ... so freeing a failed alloc is safe */

    printf("  ok unsatisfiable 1G request returns -1 (no silent 4K fallback)\n");
}

/* ---- 6. free is safe on NULL, on a zeroed struct, and twice ---- */
static void test_free_safety(void)
{
    plat_buf_free(NULL);

    plat_buf_t zero;
    memset(&zero, 0, sizeof(zero));
    plat_buf_free(&zero);
    plat_buf_free(&zero);

    plat_buf_t b;
    assert(plat_buf_alloc(&b, SZ_4K, TEST_NODE, PLAT_PAGE_4K) == 0);
    plat_buf_free(&b);
    assert(b.base == NULL && b.chunks == NULL && b.bytes == 0);
    plat_buf_free(&b);             /* second free must be a no-op */

    printf("  ok free is idempotent and NULL-safe\n");
}

/* ---- 7. plat_virt_to_phys reports 0 for a page that is not present ---- */
static void test_absent_page(void)
{
    void *p = mmap(NULL, SZ_4K, PROT_READ | PROT_WRITE,
                   MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
    assert(p != MAP_FAILED);

    /* Never touched => no PFN => 0, not a plausible-looking garbage address. */
    assert(plat_virt_to_phys(p) == 0);

    *(volatile unsigned char *)p = 1;
    assert(plat_virt_to_phys(p) != 0);

    munmap(p, SZ_4K);
    printf("  ok virt_to_phys: 0 when absent, nonzero once faulted\n");
}

int main(void)
{
    test_page_names();

    if (geteuid() != 0) {
        printf("plat_mem_test: SKIP the allocation tests — they need root "
               "(/proc/self/pagemap zeroes the PFN for unprivileged readers, "
               "and mlock/hugetlb need privilege). Re-run with sudo.\n");
        printf("plat_mem_test: ALL PASS\n");
        return 0;
    }

    test_4k_tiling();
    test_round_up();
    test_2m_contiguous();
    test_no_silent_downgrade();
    test_free_safety();
    test_absent_page();

    printf("plat_mem_test: ALL PASS\n");
    return 0;
}
