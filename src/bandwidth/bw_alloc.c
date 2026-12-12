/**
 * File: src/bandwidth/bw_alloc.c
 * Author: Peichen Guo
 * Email: pguo36@wisc.edu
 * Description:
 *   Hugepage / PA-contiguous buffer allocator for the CXL.cache bandwidth
 *   harness (doc/bandwidth_test_plan.md).
 *
 *   The traffic generator addresses memory by PHYSICAL address and walks a
 *   linear range (base + i*stride), so a device stream is bounded by the
 *   longest physically-contiguous run we can hand it. Ordinary 4 KiB anonymous
 *   pages cap that run at 64 lines, which is far too short to saturate
 *   anything. hugetlb pages (2 MiB / 1 GiB) are physically contiguous by
 *   construction, so they are the primary path; the 4 KiB path exists only as
 *   a fallback and is described by a chunk list instead of one range.
 *
 *   Ordering matters and is not arbitrary:
 *
 *     mmap -> mbind -> fault-in -> mlock -> verify node -> resolve PA -> merge
 *
 *   - mbind must precede fault-in because the NUMA policy is consulted at
 *     fault time, not at mmap time. Binding after the first touch would leave
 *     the pages wherever the first-touching core happened to be.
 *   - The PA is read only after fault-in (an unfaulted page has no PFN) and
 *     the pages are mlock'd first so the PA we record stays the PA the device
 *     streams. A migrated or swapped page would silently point the FPGA at
 *     unrelated physical memory.
 *   - The 4 KiB path also takes MADV_NOHUGEPAGE for the same reason:
 *     khugepaged can collapse an anonymous range into a THP *after* we have
 *     recorded the PFNs, which reassigns them. Contiguity is not worth a stale
 *     PA.
 *   - Placement is verified per page and a mismatch is fatal. A buffer that
 *     silently landed on the wrong socket turns a bandwidth number into a
 *     different experiment (UPI-crossing instead of local), and nothing
 *     downstream could detect it.
 *
 *   hugetlb pools are checked through sysfs before mmap. MAP_HUGETLB reserves
 *   from the global pool, but MPOL_BIND restricts the fault to one node, so a
 *   successful mmap on a node with an empty pool would SIGBUS at fault time.
 *   The pre-check turns that crash into a readable fallback message. It is
 *   still best-effort: another process can drain the pool in between.
 *
 *   Needs root — /proc/self/pagemap only reports PFNs to a privileged reader.
 *   Links against libnuma (-lnuma) for mbind() / get_mempolicy().
 */

#ifndef _GNU_SOURCE
#define _GNU_SOURCE   /* the Makefile already passes -D_GNU_SOURCE */
#endif

#include <dirent.h>
#include <errno.h>
#include <numaif.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

#include "bandwidth/bw_alloc.h"
#include "util.h"

#ifndef MAP_HUGETLB
#define MAP_HUGETLB 0x40000
#endif
#ifndef MAP_HUGE_SHIFT
#define MAP_HUGE_SHIFT 26
#endif

#define TAG "bw_alloc"

/* 1024 nodes' worth of mask. Overkill for a 3-node box, but mbind's @maxnode
 * is in bits and a short mask with a large maxnode reads past the object. */
#define NODEMASK_LONGS 16
#define NODEMASK_BITS  (NODEMASK_LONGS * sizeof(unsigned long) * 8)

/* Fallback ladder, largest first. @shift is log2(bytes), which is what
 * MAP_HUGE_SHIFT wants encoded in the mmap flags. */
static const struct {
    size_t      bytes;
    const char *name;
    unsigned    shift;
} g_hp_tab[] = {
    { BW_HP_1G, "1G", 30 },
    { BW_HP_2M, "2M", 21 },
    { BW_HP_4K, "4K", 12 },
};
#define HP_TAB_N ((int)(sizeof(g_hp_tab) / sizeof(g_hp_tab[0])))

static const char *hp_name(size_t hp_bytes)
{
    for (int i = 0; i < HP_TAB_N; i++)
        if (g_hp_tab[i].bytes == hp_bytes)
            return g_hp_tab[i].name;
    return "?";
}

static size_t round_up(size_t v, size_t align)
{
    return (v + align - 1) / align * align;
}

/**
 * hp_pool_free - free hugepages of size @hp_bytes on NUMA @node.
 *
 * Returns 0 and fills @out on success, -1 if the node does not expose that
 * page size at all (which is itself a reason to fall back).
 */
static int hp_pool_free(int node, size_t hp_bytes, unsigned long *out)
{
    char path[256];
    snprintf(path, sizeof(path),
             "/sys/devices/system/node/node%d/hugepages/hugepages-%zukB/"
             "free_hugepages", node, hp_bytes / 1024);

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

/* One stderr message per abandoned hugetlb candidate: why it failed, what we
 * fall back to, and the exact sysfs incantation that would have avoided it. */
static void report_fallback(int node, size_t hp_bytes, size_t npages,
                            const char *why, const char *next)
{
    fprintf(stderr,
            "[" TAG "] hugetlb %s on node %d unavailable (%s) — falling back "
            "to %s.\n"
            "           reserve at least %zu page(s) first:  echo %zu | sudo "
            "tee /sys/devices/system/node/node%d/hugepages/hugepages-%zukB/"
            "nr_hugepages\n",
            hp_name(hp_bytes), node, why, next,
            npages, npages, node, hp_bytes / 1024);
}

/* splitmix64: the fault-order shuffle of bw_alloc_scatter4k(). Not a
 * measurement RNG -- it only has to be seeded, fast and well mixed. */
static uint64_t splitmix64(uint64_t *s)
{
    uint64_t z = (*s += 0x9e3779b97f4a7c15ULL);
    z = (z ^ (z >> 30)) * 0xbf58476d1ce4e5b9ULL;
    z = (z ^ (z >> 27)) * 0x94d049bb133111ebULL;
    return z ^ (z >> 31);
}

/* bw_alloc() and bw_alloc_scatter4k() share everything but the fault order:
 * @scatter = 1 faults the pages in a @seed-shuffled order. */
static bw_buf_t *alloc_impl(size_t bytes, int node, size_t hp_bytes,
                            int scatter, uint64_t seed)
{
    if (bytes == 0) {
        fprintf(stderr, "[" TAG "] refusing a zero-byte allocation\n");
        return NULL;
    }
    if (node < 0 || (size_t)node >= NODEMASK_BITS) {
        fprintf(stderr, "[" TAG "] node %d out of range\n", node);
        return NULL;
    }
    /* Catch a bad node here rather than three fallback messages later: a
     * nonexistent node makes every hugetlb pool look "missing" and only fails
     * for real at mbind, which reports a bare EINVAL. */
    {
        char npath[128];
        snprintf(npath, sizeof(npath), "/sys/devices/system/node/node%d", node);
        if (access(npath, F_OK) != 0) {
            fprintf(stderr, "[" TAG "] NUMA node %d does not exist\n", node);
            return NULL;
        }
    }

    int start = -1;
    for (int i = 0; i < HP_TAB_N; i++)
        if (g_hp_tab[i].bytes == hp_bytes)
            start = i;
    if (start < 0) {
        fprintf(stderr,
                "[" TAG "] unsupported page size %zu (want BW_HP_4K / "
                "BW_HP_2M / BW_HP_1G)\n", hp_bytes);
        return NULL;
    }

    /* ---- 1. map, walking the 1G -> 2M -> 4K ladder ---------------------- */
    void  *base      = MAP_FAILED;
    size_t map_bytes = 0;
    size_t pgsz      = 0;

    for (int i = start; i < HP_TAB_N; i++) {
        size_t hp     = g_hp_tab[i].bytes;
        size_t want   = round_up(bytes, hp);
        size_t npages = want / hp;
        const char *next = (i + 1 < HP_TAB_N) ? g_hp_tab[i + 1].name : "nothing";

        int flags = MAP_PRIVATE | MAP_ANONYMOUS;
        if (hp > BW_HP_4K) {
            unsigned long freep = 0;
            if (hp_pool_free(node, hp, &freep) != 0) {
                report_fallback(node, hp, npages, "no such pool", next);
                continue;
            }
            if (freep < npages) {
                char why[64];
                snprintf(why, sizeof(why), "pool has %lu free, need %zu",
                         freep, npages);
                report_fallback(node, hp, npages, why, next);
                continue;
            }
            flags |= MAP_HUGETLB | ((int)g_hp_tab[i].shift << MAP_HUGE_SHIFT);
        }

        void *p = mmap(NULL, want, PROT_READ | PROT_WRITE, flags, -1, 0);
        if (p == MAP_FAILED) {
            if (hp > BW_HP_4K) {
                report_fallback(node, hp, npages, strerror(errno), next);
                continue;
            }
            fprintf(stderr, "[" TAG "] mmap(%zu bytes, 4K) failed: %s\n",
                    want, strerror(errno));
            return NULL;
        }

        base      = p;
        map_bytes = want;
        pgsz      = hp;
        break;
    }

    if (base == MAP_FAILED) {
        fprintf(stderr, "[" TAG "] every page size failed for %zu bytes on "
                        "node %d\n", bytes, node);
        return NULL;
    }

    bw_buf_t *b = calloc(1, sizeof(*b));
    if (!b) {
        fprintf(stderr, "[" TAG "] out of memory\n");
        munmap(base, map_bytes);
        return NULL;
    }
    b->base          = base;
    b->map_bytes     = map_bytes;
    b->hp_bytes      = pgsz;
    b->node          = node;
    b->used_hugetlb  = (pgsz > BW_HP_4K);

    /* THP collapse would reassign the PFNs we are about to record. */
    if (!b->used_hugetlb &&
        madvise(base, map_bytes, MADV_NOHUGEPAGE) != 0) {
        fprintf(stderr,
                "[" TAG "] madvise(MADV_NOHUGEPAGE) failed: %s — a later THP "
                "collapse could invalidate the recorded PAs\n",
                strerror(errno));
    }

    /* ---- 2. bind before the first touch --------------------------------- */
    unsigned long nodemask[NODEMASK_LONGS];
    memset(nodemask, 0, sizeof(nodemask));
    nodemask[(size_t)node / (sizeof(unsigned long) * 8)] |=
        1UL << ((size_t)node % (sizeof(unsigned long) * 8));

    if (mbind(base, map_bytes, MPOL_BIND, nodemask, NODEMASK_BITS, 0) != 0) {
        fprintf(stderr, "[" TAG "] mbind(node=%d) failed: %s\n",
                node, strerror(errno));
        goto fail;
    }

    /* ---- 3. fault in, then lock ----------------------------------------- */
    size_t npages = map_bytes / pgsz;
    if (npages > (size_t)INT32_MAX) {
        fprintf(stderr, "[" TAG "] %zu pages is too many to track\n", npages);
        goto fail;
    }
    if (scatter) {
        /* The kernel hands out the next free page at each fault, so a
         * shuffled fault order puts the same physical pages on the virtual
         * range as a permutation: no long runs, whatever the pool held. */
        size_t *order = malloc(npages * sizeof(*order));
        if (!order) {
            fprintf(stderr, "[" TAG "] out of memory for the fault order\n");
            goto fail;
        }
        for (size_t i = 0; i < npages; i++)
            order[i] = i;
        uint64_t st = seed;
        for (size_t i = npages; i > 1; i--) {
            size_t j = (size_t)(splitmix64(&st) % i);
            size_t t = order[i - 1];
            order[i - 1] = order[j];
            order[j] = t;
        }
        for (size_t i = 0; i < npages; i++)
            ((volatile unsigned char *)base)[order[i] * pgsz] = 0;
        free(order);
    } else {
        for (size_t i = 0; i < npages; i++)
            ((volatile unsigned char *)base)[i * pgsz] = 0;
    }

    /* Non-fatal: the pages are already resident because we just wrote them.
     * mlock only defends against later reclaim/migration. */
    if (mlock(base, map_bytes) != 0) {
        fprintf(stderr,
                "[" TAG "] mlock(%zu bytes) failed: %s — pages are resident "
                "but not pinned; PAs could drift under memory pressure\n",
                map_bytes, strerror(errno));
    }

    /* ---- 4. verify placement, resolve PAs, merge runs -------------------- */
    b->chunks = calloc(npages, sizeof(*b->chunks));
    if (!b->chunks) {
        fprintf(stderr, "[" TAG "] out of memory for %zu chunk slots\n",
                npages);
        goto fail;
    }

    int             nchunks   = 0;
    unsigned char  *prev_virt = NULL;
    uint64_t        prev_phys = 0;

    for (size_t i = 0; i < npages; i++) {
        unsigned char *va = (unsigned char *)base + i * pgsz;

        int got = -1;
        if (get_mempolicy(&got, NULL, 0, va, MPOL_F_NODE | MPOL_F_ADDR) != 0) {
            fprintf(stderr, "[" TAG "] get_mempolicy(%p) failed: %s\n",
                    (void *)va, strerror(errno));
            goto fail;
        }
        if (got != node) {
            fprintf(stderr,
                    "[" TAG "] page %zu (%p) landed on node %d, wanted %d — "
                    "the node is out of %s pages or the policy was ignored\n",
                    i, (void *)va, got, node, hp_name(pgsz));
            goto fail;
        }

        uint64_t pa = (uint64_t)virt_to_phys(va);
        if (pa == 0) {
            fprintf(stderr,
                    "[" TAG "] virt_to_phys(%p) returned 0 — running as "
                    "root? /proc/self/pagemap hides PFNs from unprivileged "
                    "readers\n", (void *)va);
            goto fail;
        }

        /* Merge only when BOTH address spaces continue: virtual contiguity is
         * guaranteed inside one mapping, but the check keeps the invariant
         * that chunks[].virt/.phys are both linear over [0, bytes). */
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

    if (nchunks <= 0) {
        fprintf(stderr, "[" TAG "] produced no chunks\n");
        goto fail;
    }

    /* Shrink the worst-case chunk array down to what we used. A failed
     * realloc is harmless here — keep the oversized block. */
    bw_chunk_t *shrunk = realloc(b->chunks, (size_t)nchunks * sizeof(*shrunk));
    if (shrunk)
        b->chunks = shrunk;

    b->nchunks         = nchunks;
    b->bytes           = 0;
    b->max_chunk_bytes = 0;
    for (int i = 0; i < nchunks; i++) {
        b->bytes += b->chunks[i].bytes;
        if (b->chunks[i].bytes > b->max_chunk_bytes)
            b->max_chunk_bytes = b->chunks[i].bytes;
    }

    return b;

fail:
    munlock(base, map_bytes);
    munmap(base, map_bytes);
    free(b->chunks);
    free(b);
    return NULL;
}

bw_buf_t *bw_alloc(size_t bytes, int node, size_t hp_bytes)
{
    return alloc_impl(bytes, node, hp_bytes, 0, 0);
}

bw_buf_t *bw_alloc_scatter4k(size_t bytes, int node, uint64_t seed)
{
    return alloc_impl(bytes, node, BW_HP_4K, 1, seed);
}

void bw_free(bw_buf_t *b)
{
    if (!b)
        return;
    if (b->base && b->map_bytes) {
        munlock(b->base, b->map_bytes);
        munmap(b->base, b->map_bytes);
    }
    free(b->chunks);
    free(b);
}

void bw_buf_describe(const bw_buf_t *b, const char *tag)
{
    if (!b) {
        printf("[" TAG "] %s: (null)\n", tag ? tag : "?");
        return;
    }
    printf("[" TAG "] %s: node=%d bytes=%zu page=%s chunks=%d max_run=%zu "
           "hugetlb=%d\n",
           tag ? tag : "?", b->node, b->bytes, hp_name(b->hp_bytes),
           b->nchunks, b->max_chunk_bytes, b->used_hugetlb);
}

/* ------------------------------------------------------------------------- *
 * Physical-address window of a NUMA node (see bw_alloc.h for WHY)
 * ------------------------------------------------------------------------- */

static int pa_read_u64(const char *path, uint64_t *out, int base)
{
    FILE *f = fopen(path, "r");
    if (!f) return -1;
    char line[64];
    int ok = (fgets(line, sizeof(line), f) != NULL);
    fclose(f);
    if (!ok) return -1;
    errno = 0;
    char *end = NULL;
    unsigned long long v = strtoull(line, &end, base);
    if (errno != 0 || end == line) return -1;
    *out = (uint64_t)v;
    return 0;
}

int bw_node_pa_ranges(int node, uint64_t *lo, uint64_t *hi, int max)
{
    if (node < 0 || !lo || !hi || max < 1) return -1;

    uint64_t bs = 0;
    if (pa_read_u64("/sys/devices/system/memory/block_size_bytes", &bs, 16) != 0
        || bs == 0) {
        fprintf(stderr, "[" TAG "] cannot read the memory block size; the PA "
                "window of node %d is unknown\n", node);
        return -1;
    }

    char dir[128];
    snprintf(dir, sizeof(dir), "/sys/devices/system/node/node%d", node);
    DIR *d = opendir(dir);
    if (!d) {
        fprintf(stderr, "[" TAG "] cannot open %s: %s\n", dir, strerror(errno));
        return -1;
    }

    /* Collect the block indices, then sort so adjacent blocks can be merged.
     * A node's blocks are contiguous in practice but nothing guarantees it,
     * and an unmerged out-of-order list would fail a containment test that
     * ought to pass. */
    static uint64_t blk[4096];
    int nblk = 0;
    struct dirent *e;
    while ((e = readdir(d)) != NULL) {
        if (strncmp(e->d_name, "memory", 6) != 0) continue;
        const char *p = e->d_name + 6;
        if (*p < '0' || *p > '9') continue;      /* skips "memory_failure" */
        char *end = NULL;
        unsigned long v = strtoul(p, &end, 10);
        if (end == p || *end != '\0') continue;
        if (nblk < (int)(sizeof(blk) / sizeof(blk[0]))) blk[nblk++] = (uint64_t)v;
    }
    closedir(d);
    if (nblk == 0) {
        fprintf(stderr, "[" TAG "] node %d exposes no memory blocks\n", node);
        return -1;
    }
    for (int i = 1; i < nblk; i++) {          /* insertion sort; nblk is small */
        uint64_t k = blk[i];
        int j = i - 1;
        while (j >= 0 && blk[j] > k) { blk[j + 1] = blk[j]; j--; }
        blk[j + 1] = k;
    }

    int n = 0;
    for (int i = 0; i < nblk; i++) {
        uint64_t a = blk[i] * bs, b = a + bs;
        if (n > 0 && hi[n - 1] == a) { hi[n - 1] = b; continue; }   /* merge */
        if (n >= max) {
            fprintf(stderr, "[" TAG "] node %d has more than %d PA ranges\n",
                    node, max);
            return -1;
        }
        lo[n] = a; hi[n] = b; n++;
    }
    return n;
}

/* @want_inside 1 = every chunk must be inside the window;
 *              0 = no chunk may overlap it. */
static int bw_buf_pa_check(const bw_buf_t *b, int node, int want_inside)
{
    if (!b || b->nchunks <= 0) return -1;
    uint64_t lo[BW_PA_MAX_RANGES], hi[BW_PA_MAX_RANGES];
    int n = bw_node_pa_ranges(node, lo, hi, BW_PA_MAX_RANGES);
    if (n < 0) return -1;

    for (int c = 0; c < b->nchunks; c++) {
        uint64_t a = b->chunks[c].phys;
        uint64_t z = a + (uint64_t)b->chunks[c].bytes;
        int inside = 0, overlaps = 0;
        for (int r = 0; r < n; r++) {
            if (a >= lo[r] && z <= hi[r]) inside = 1;
            if (a < hi[r] && z > lo[r])   overlaps = 1;
        }
        if (want_inside && !inside) {
            fprintf(stderr, "[" TAG "] chunk %d PA [0x%llx,0x%llx) is NOT wholly "
                    "inside node %d\n", c, (unsigned long long)a,
                    (unsigned long long)z, node);
            return 0;
        }
        if (!want_inside && overlaps) {
            fprintf(stderr, "[" TAG "] chunk %d PA [0x%llx,0x%llx) OVERLAPS "
                    "node %d\n", c, (unsigned long long)a,
                    (unsigned long long)z, node);
            return 0;
        }
    }
    return 1;
}

int bw_buf_pa_within_node(const bw_buf_t *b, int node)
{
    return bw_buf_pa_check(b, node, 1);
}

int bw_buf_pa_outside_node(const bw_buf_t *b, int node)
{
    return bw_buf_pa_check(b, node, 0);
}
