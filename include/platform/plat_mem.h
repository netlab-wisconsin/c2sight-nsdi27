/**
 * File: include/platform/plat_mem.h
 * Author: Peichen Guo
 * Description:
 *   The one test-buffer allocator for the whole stack: NUMA-bound,
 *   page-size-EXPLICIT, prefaulted, mlock'd, and physical-address resolved.
 *
 *   WHY THIS MODULE EXISTS
 *   ----------------------
 *   28 files in this repo each open-code the same four steps —
 *   numa_alloc_onnode() + madvise() + memset() + mlock() — and each one picked
 *   a slightly different page policy. That divergence is not cosmetic. Both
 *   the device cache (DCOH) and the host snoop filter are PHYSICALLY indexed,
 *   so the page size of a working set decides which sets a walk lands in. Page
 *   size is therefore a first-class experiment VARIABLE, not an allocation
 *   detail, and it must be visible in the call that creates the buffer.
 *
 *   The cost of getting this wrong is on record. The DCOH host-memory cache
 *   was reported as ~128 KiB for weeks. The working sets behind that number
 *   were sized by SHRINKING THE ALLOCATION, and any allocation below 2 MiB
 *   forces 4 KiB pages; a 4 KiB-paged set is scattered across physical memory,
 *   so it starts conflict-missing long before it fills the cache. The same
 *   working set laid out on one 2 MiB hugepage measures 256 KiB — the real
 *   capacity (4096 lines, 4-way, 1024 sets; IP User Guide p14, two slices).
 *   The first number was a CONFLICT knee, not a capacity knee.
 *
 *   Two rules fall out of that story, and they are the whole point of this
 *   interface:
 *
 *     1. @page has NO DEFAULT. Every caller states the page size it is
 *        experimenting with, so the page size appears in the source next to
 *        the working-set size instead of being implied by it.
 *     2. A hugepage request that cannot be satisfied is an ERROR. This
 *        allocator NEVER falls back to 4 KiB. A silent fallback is exactly the
 *        mechanism that produced the wrong capacity number: the run still
 *        completes, the CSV still has numbers, and nothing anywhere says the
 *        layout changed underneath the measurement.
 *
 *   To vary a working set without varying the page layout, keep the ALLOCATION
 *   large (>= 2 MiB, one hugepage) and walk only a prefix of it — that is what
 *   the bandwidth harness' --window-bytes does.
 *
 *   WHAT YOU GET BACK
 *   -----------------
 *   A buffer is described by a LIST of physically-contiguous chunks, because
 *   only hugetlb pages are contiguous by construction. Callers that hand
 *   physical addresses to the FPGA (the traffic generator walks base + i*stride
 *   in PA space) must iterate chunks[] and issue one task per chunk. Never
 *   assume nchunks == 1, not even for 2 MiB pages: two huge pages are not
 *   guaranteed to be physically adjacent.
 *
 *   Every page is written (prefaulted), mlock'd, and verified to be on @node
 *   before its PA is read, so .phys is valid for every chunk and stays valid.
 *
 *   Requires root: /proc/self/pagemap reports PFNs only to a privileged
 *   reader. Links against libnuma (-lnuma) for mbind()/get_mempolicy().
 */

#ifndef __PLAT_MEM_H__
#define __PLAT_MEM_H__

#include <stddef.h>
#include <stdint.h>

/* Page size of the mapping. There is deliberately no "default" or "auto"
 * member: see the header comment. Values are also array indices in
 * plat_mem.c — keep them dense and ordered smallest-first. */
typedef enum {
    PLAT_PAGE_4K = 0,   /* ordinary anonymous pages, THP explicitly disabled */
    PLAT_PAGE_2M = 1,   /* hugetlb, physically contiguous by construction    */
    PLAT_PAGE_1G = 2    /* hugetlb                                           */
} plat_page_t;

/* One physically-contiguous run. Both virt and phys are linear over
 * [0, bytes). Always at least 64 B (one cache line) aligned; a hugetlb chunk
 * is aligned to its huge page size. */
typedef struct {
    void    *virt;
    uint64_t phys;
    size_t   bytes;
} plat_chunk_t;

typedef struct {
    void         *base;     /* mapping base; freed by plat_buf_free only     */
    size_t        bytes;    /* mapped AND usable size: the requested size
                             * rounded UP to the page size in use. Callers
                             * should use this, not their own request.       */
    int           node;     /* NUMA node every page was verified to be on    */
    plat_page_t   page;     /* page size actually used == the one requested  */
    plat_chunk_t *chunks;   /* ascending by virt, physically merged          */
    size_t        nchunks;  /* may be > 1 — always iterate                   */
} plat_buf_t;

/**
 * plat_buf_alloc - allocate @bytes on NUMA @node using @page-sized pages.
 *
 * @b:     output descriptor; zeroed first, so it is safe to pass to
 *         plat_buf_free() whether this call succeeds or fails.
 * @bytes: requested size, rounded UP to the page size; must be > 0.
 * @node:  NUMA node, bound with MPOL_BIND before the first touch and then
 *         verified per page. A page landing elsewhere is a hard error: a
 *         buffer that silently moved to the other socket turns a local
 *         measurement into a UPI-crossing one, and nothing downstream can
 *         tell.
 * @page:  the page size to use. Mandatory. If hugetlb pages of that size are
 *         not available on @node the call FAILS — it does not downgrade.
 *
 * Order of operations (each step depends on the previous one):
 *   mmap -> mbind -> write-touch every page -> mlock -> verify node ->
 *   read PA -> merge physically adjacent pages into chunks.
 *
 * Post-conditions on success:
 *   - sum(chunks[i].bytes) == b->bytes, exactly;
 *   - every chunks[i].phys is nonzero and 64 B aligned;
 *   - b->page == @page and b->node == @node.
 *
 * Returns 0 on success, -1 on failure (diagnostic on stderr, including the
 * sysfs command that would reserve the missing hugepages).
 */
int plat_buf_alloc(plat_buf_t *b, size_t bytes, int node, plat_page_t page);

/* Release everything and re-zero @b. Safe on NULL, on a zeroed struct, and on
 * an already-freed buffer (freeing twice is a no-op, not a double munmap). */
void plat_buf_free(plat_buf_t *b);

/* Physical address of @v via /proc/self/pagemap, or 0 if the page is not
 * present (or the caller is not root — the kernel zeroes the PFN field for
 * unprivileged readers rather than failing the read). Needs the page to be
 * faulted in already. Inside a plat_buf_t use chunks[].phys instead; this is
 * for one-off lookups of memory this module did not allocate. */
uint64_t plat_virt_to_phys(const void *v);

/* "4K" / "2M" / "1G" — for log lines and CSV columns. A page size belongs in
 * every result file for the reason in the header comment. */
const char *plat_page_name(plat_page_t p);

#endif /* __PLAT_MEM_H__ */
