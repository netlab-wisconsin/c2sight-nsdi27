/**
 * File: src/platform/plat_mem.c
 * Author: Peichen Guo
 * Email: pguo36@wisc.edu
 * Description:
 *   Implementation of platform/plat_mem.h — the one test-buffer allocator.
 *
 *   The rationale for the interface (why @page is mandatory and why a failed
 *   hugepage request is fatal instead of a fallback) lives in the header. What
 *   follows are the reasons for the ORDER of operations here, each of which was
 *   paid for at least once:
 *
 *     mmap -> mbind -> write-touch -> mlock -> verify node -> read PA -> merge
 *
 *   - mbind() must precede the first touch. The NUMA policy is consulted at
 *     FAULT time, not at mmap time, so binding after the first write leaves the
 *     pages wherever the touching core happened to run.
 *   - The touch must be a WRITE. A read fault on a private anonymous mapping
 *     maps the shared zero page copy-on-write, and every page of the buffer
 *     would then report the SAME physical address — a PA list that looks
 *     plausible and is entirely fiction.
 *   - mlock() before the PA is read. The recorded PA is handed to the FPGA,
 *     which streams it for the rest of the run; a page that is later migrated
 *     (compaction, NUMA balancing) or reclaimed would point the device at
 *     unrelated physical memory with no error anywhere.
 *   - The PA is read only after fault-in: an unfaulted page has no PFN.
 *   - The 4 KiB path also takes MADV_NOHUGEPAGE. khugepaged can collapse an
 *     anonymous range into a transparent hugepage AFTER we record the PFNs,
 *     which both invalidates them and silently converts a "4 KiB pages"
 *     experiment into a "2 MiB page" experiment — the exact confusion this
 *     module exists to prevent.
 *   - Placement is verified per page and a mismatch is fatal, because a buffer
 *     that quietly landed on the wrong socket is a different experiment
 *     (UPI-crossing rather than local) that no downstream check can detect.
 *
 *   hugetlb pools are checked through sysfs BEFORE mmap. MAP_HUGETLB reserves
 *   from the global pool while MPOL_BIND restricts the fault to one node, so a
 *   successful mmap against an empty per-node pool SIGBUSes at fault time. The
 *   pre-check turns that crash into a readable error naming the sysfs knob. It
 *   is best-effort: another process can drain the pool in between.
 *
 *   Needs root (/proc/self/pagemap) and libnuma (-lnuma).
 */

#ifndef _GNU_SOURCE
#define _GNU_SOURCE   /* the Makefile already passes -D_GNU_SOURCE */
#endif

#include <errno.h>
#include <fcntl.h>
#include <numaif.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

#include "platform/plat_mem.h"

#ifndef MAP_HUGETLB
#define MAP_HUGETLB 0x40000
#endif
#ifndef MAP_HUGE_SHIFT
#define MAP_HUGE_SHIFT 26
#endif

#define TAG "plat_mem"

/* 1024 nodes' worth of mask. Overkill for a 3-node box, but mbind()'s @maxnode
 * argument is counted in BITS, and a short mask paired with a large maxnode
 * makes the kernel read past the object. */
#define NODEMASK_LONGS 16
#define NODEMASK_BITS  (NODEMASK_LONGS * sizeof(unsigned long) * 8)

/* Indexed by plat_page_t. @shift is log2(bytes), which is what MAP_HUGE_SHIFT
 * wants encoded into the mmap flags. */
static const struct {
    size_t      bytes;
    const char *name;
    unsigned    shift;
} g_pg[] = {
    [PLAT_PAGE_4K] = { 4096ULL,       "4K", 12 },
    [PLAT_PAGE_2M] = { 2ULL << 20,    "2M", 21 },
    [PLAT_PAGE_1G] = { 1ULL << 30,    "1G", 30 },
};
#define PG_N ((size_t)(sizeof(g_pg) / sizeof(g_pg[0])))

static int page_valid(plat_page_t p)
{
    return (int)p >= 0 && (size_t)p < PG_N;
}

const char *plat_page_name(plat_page_t p)
{
    return page_valid(p) ? g_pg[p].name : "?";
}

static size_t round_up(size_t v, size_t align)
{
    return (v + align - 1) / align * align;
}

/* ------------------------------------------------------------------------- */
/* pagemap                                                                     */
/* ------------------------------------------------------------------------- */

/* One fd for a whole allocation: a 1 GiB buffer of 4 KiB pages is 262144
 * lookups, and open/close per page dominates the allocation time. */
static uint64_t pagemap_pa(int fd, const void *v)
{
    if (fd < 0)
        return 0;

    size_t    ps = (size_t)sysconf(_SC_PAGESIZE);
    uintptr_t va = (uintptr_t)v;
    off_t     off = (off_t)((va / ps) * sizeof(uint64_t));

    uint64_t e = 0;
    if (pread(fd, &e, sizeof(e), off) != (ssize_t)sizeof(e))
        return 0;

    /* Bit 63 = present. An unfaulted or swapped page has no usable PFN. */
    if (!(e & (1ULL << 63)))
        return 0;

    uint64_t pfn = e & ((1ULL << 55) - 1);

    /* Since Linux 4.2 an unprivileged reader gets the flag bits but a ZEROED
     * PFN field — the read succeeds and the "address" is 0. Treat that like any
     * other failure so callers cannot mistake it for physical page 0. */
    if (pfn == 0)
        return 0;

    return pfn * (uint64_t)ps + (uint64_t)(va % ps);
}

uint64_t plat_virt_to_phys(const void *v)
{
    int fd = open("/proc/self/pagemap", O_RDONLY);
    if (fd < 0)
        return 0;
    uint64_t pa = pagemap_pa(fd, v);
    close(fd);
    return pa;
}

/* ------------------------------------------------------------------------- */
/* hugetlb pool inspection                                                     */
/* ------------------------------------------------------------------------- */

/**
 * hp_pool_free - free hugepages of size @pgsz on NUMA @node.
 *
 * Returns 0 and fills @out on success, -1 if the node does not expose that page
 * size at all (which is itself a reason the request cannot be satisfied).
 */
static int hp_pool_free(int node, size_t pgsz, unsigned long *out)
{
    char path[256];
    snprintf(path, sizeof(path),
             "/sys/devices/system/node/node%d/hugepages/hugepages-%zukB/"
             "free_hugepages", node, pgsz / 1024);

    FILE *f = fopen(path, "r");
    if (!f)
        return -1;

    unsigned long v = 0;
    int ok = (fscanf(f, "%lu", &v) == 1);
    fclose(f);
    if (!ok)
        return -1;

    *out = v;
    return 0;
}

/* The hugepage request failed. Say why, and print the exact command that would
 * have satisfied it. Deliberately NOT followed by a fallback: see the header. */
static void report_hp_failure(int node, plat_page_t page, size_t npages,
                              const char *why)
{
    size_t pgsz = g_pg[page].bytes;

    fprintf(stderr,
            "[" TAG "] %s hugepages on node %d unavailable (%s) — NOT falling "
            "back to 4K.\n"
            "           The page size is part of the experiment: a 4K-paged "
            "working set conflict-misses in the physically-indexed device "
            "cache long before it fills, which is how the DCOH capacity was "
            "once mis-measured as 128 KiB instead of 256 KiB.\n"
            "           Reserve %zu page(s) first:  echo %zu | sudo tee "
            "/sys/devices/system/node/node%d/hugepages/hugepages-%zukB/"
            "nr_hugepages\n",
            g_pg[page].name, node, why, npages, npages, node, pgsz / 1024);
}

/* ------------------------------------------------------------------------- */
/* allocation                                                                  */
/* ------------------------------------------------------------------------- */

int plat_buf_alloc(plat_buf_t *b, size_t bytes, int node, plat_page_t page)
{
    if (!b) {
        fprintf(stderr, "[" TAG "] plat_buf_alloc(NULL)\n");
        return -1;
    }
    /* Zero first: a failed call must still leave a descriptor that
     * plat_buf_free() can be handed. */
    memset(b, 0, sizeof(*b));

    if (bytes == 0) {
        fprintf(stderr, "[" TAG "] refusing a zero-byte allocation\n");
        return -1;
    }
    if (!page_valid(page)) {
        fprintf(stderr,
                "[" TAG "] invalid page class %d (want PLAT_PAGE_4K / _2M / "
                "_1G — there is no default)\n", (int)page);
        return -1;
    }
    if (node < 0 || (size_t)node >= NODEMASK_BITS) {
        fprintf(stderr, "[" TAG "] node %d out of range\n", node);
        return -1;
    }
    /* Catch a bad node here rather than as a confusing hugetlb message later: a
     * nonexistent node makes every pool look "missing" and only fails for real
     * at mbind(), which reports a bare EINVAL. */
    {
        char npath[128];
        snprintf(npath, sizeof(npath), "/sys/devices/system/node/node%d", node);
        if (access(npath, F_OK) != 0) {
            fprintf(stderr, "[" TAG "] NUMA node %d does not exist\n", node);
            return -1;
        }
    }

    const size_t pgsz   = g_pg[page].bytes;
    const size_t want   = round_up(bytes, pgsz);
    const size_t npages = want / pgsz;

    /* ---- 1. map, with NO fallback ladder -------------------------------- */
    int flags = MAP_PRIVATE | MAP_ANONYMOUS;

    if (page != PLAT_PAGE_4K) {
        unsigned long freep = 0;
        if (hp_pool_free(node, pgsz, &freep) != 0) {
            report_hp_failure(node, page, npages, "no such pool");
            return -1;
        }
        if (freep < npages) {
            char why[64];
            snprintf(why, sizeof(why), "pool has %lu free, need %zu",
                     freep, npages);
            report_hp_failure(node, page, npages, why);
            return -1;
        }
        flags |= MAP_HUGETLB | ((int)g_pg[page].shift << MAP_HUGE_SHIFT);
    }

    void *base = mmap(NULL, want, PROT_READ | PROT_WRITE, flags, -1, 0);
    if (base == MAP_FAILED) {
        if (page != PLAT_PAGE_4K)
            report_hp_failure(node, page, npages, strerror(errno));
        else
            fprintf(stderr, "[" TAG "] mmap(%zu bytes, 4K) failed: %s\n",
                    want, strerror(errno));
        return -1;
    }

    b->base    = base;
    b->bytes   = want;
    b->node    = node;
    b->page    = page;

    /* A THP collapse would both reassign the PFNs recorded below and change the
     * page size of the experiment. Not fatal: on a kernel built without THP the
     * madvise fails with EINVAL and there is nothing to collapse anyway. */
    if (page == PLAT_PAGE_4K && madvise(base, want, MADV_NOHUGEPAGE) != 0) {
        fprintf(stderr,
                "[" TAG "] madvise(MADV_NOHUGEPAGE) failed: %s — a later THP "
                "collapse could invalidate the recorded PAs and silently turn "
                "this into a 2M-paged buffer\n", strerror(errno));
    }

    /* ---- 2. bind before the first touch --------------------------------- */
    unsigned long nodemask[NODEMASK_LONGS];
    memset(nodemask, 0, sizeof(nodemask));
    nodemask[(size_t)node / (sizeof(unsigned long) * 8)] |=
        1UL << ((size_t)node % (sizeof(unsigned long) * 8));

    if (mbind(base, want, MPOL_BIND, nodemask, NODEMASK_BITS, 0) != 0) {
        fprintf(stderr, "[" TAG "] mbind(node=%d) failed: %s\n",
                node, strerror(errno));
        goto fail;
    }

    /* ---- 3. write-touch every page, then lock --------------------------- */
    for (size_t i = 0; i < npages; i++)
        ((volatile unsigned char *)base)[i * pgsz] = 0;

    /* Fatal, unlike the touch loop's best-effort cousins elsewhere in the repo:
     * this module promises that .phys stays valid for the life of the buffer,
     * and without the lock a migration would break that promise silently. */
    if (mlock(base, want) != 0) {
        fprintf(stderr,
                "[" TAG "] mlock(%zu bytes) failed: %s — refusing to hand out "
                "physical addresses that the kernel may move (raise "
                "RLIMIT_MEMLOCK: ulimit -l unlimited, or run as root)\n",
                want, strerror(errno));
        goto fail;
    }

    /* ---- 4. verify placement, resolve PAs, merge adjacent pages --------- */
    int pmfd = open("/proc/self/pagemap", O_RDONLY);
    if (pmfd < 0) {
        fprintf(stderr, "[" TAG "] open(/proc/self/pagemap) failed: %s\n",
                strerror(errno));
        goto fail;
    }

    b->chunks = calloc(npages, sizeof(*b->chunks));
    if (!b->chunks) {
        fprintf(stderr, "[" TAG "] out of memory for %zu chunk slots\n",
                npages);
        close(pmfd);
        goto fail;
    }

    size_t         nchunks   = 0;
    unsigned char *prev_virt = NULL;
    uint64_t       prev_phys = 0;
    int            bad       = 0;

    for (size_t i = 0; i < npages; i++) {
        unsigned char *va = (unsigned char *)base + i * pgsz;

        int got = -1;
        if (get_mempolicy(&got, NULL, 0, va, MPOL_F_NODE | MPOL_F_ADDR) != 0) {
            fprintf(stderr, "[" TAG "] get_mempolicy(%p) failed: %s\n",
                    (void *)va, strerror(errno));
            bad = 1;
            break;
        }
        if (got != node) {
            fprintf(stderr,
                    "[" TAG "] page %zu (%p) landed on node %d, wanted %d — "
                    "node %d is out of %s pages or the policy was ignored\n",
                    i, (void *)va, got, node, node, g_pg[page].name);
            bad = 1;
            break;
        }

        uint64_t pa = pagemap_pa(pmfd, va);
        if (pa == 0) {
            fprintf(stderr,
                    "[" TAG "] no physical address for %p — running as root? "
                    "/proc/self/pagemap zeroes the PFN for unprivileged "
                    "readers\n", (void *)va);
            bad = 1;
            break;
        }

        /* Merge only when BOTH address spaces continue. Virtual contiguity is
         * guaranteed inside one mapping, but checking it keeps the documented
         * invariant that virt and phys are each linear over [0, bytes). */
        if (nchunks > 0 && va == prev_virt + pgsz && pa == prev_phys + pgsz) {
            b->chunks[nchunks - 1].bytes += pgsz;
        } else {
            b->chunks[nchunks].virt  = va;
            b->chunks[nchunks].phys  = pa;
            b->chunks[nchunks].bytes = pgsz;
            nchunks++;
        }
        prev_virt = va;
        prev_phys = pa;
    }

    close(pmfd);

    if (bad || nchunks == 0)
        goto fail;

    /* Shrink the worst-case array to what we used. A failed realloc is harmless
     * here — keep the oversized block. */
    plat_chunk_t *shrunk = realloc(b->chunks, nchunks * sizeof(*shrunk));
    if (shrunk)
        b->chunks = shrunk;
    b->nchunks = nchunks;

    /* The tiling invariant callers rely on. Cheap to check, and a violation
     * would mean the device streams memory this buffer does not own. */
    size_t sum = 0;
    for (size_t i = 0; i < nchunks; i++)
        sum += b->chunks[i].bytes;
    if (sum != b->bytes) {
        fprintf(stderr,
                "[" TAG "] internal error: chunks cover %zu of %zu bytes\n",
                sum, b->bytes);
        goto fail;
    }

    return 0;

fail:
    if (b->base && b->bytes) {
        munlock(b->base, b->bytes);
        munmap(b->base, b->bytes);
    }
    free(b->chunks);
    memset(b, 0, sizeof(*b));
    return -1;
}

void plat_buf_free(plat_buf_t *b)
{
    if (!b)
        return;

    if (b->base && b->bytes) {
        munlock(b->base, b->bytes);
        munmap(b->base, b->bytes);
    }
    free(b->chunks);

    /* Re-zero so a second free is a no-op rather than a double munmap. */
    memset(b, 0, sizeof(*b));
}
