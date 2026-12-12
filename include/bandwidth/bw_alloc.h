/**
 * File: include/bandwidth/bw_alloc.h
 * Author: Peichen Guo
 * Description:
 *   Physically-contiguous, NUMA-bound test buffers for the CXL.cache
 *   bandwidth harness (doc/bandwidth_test_plan.md).
 *
 *   The traffic generator walks a LINEAR physical address range
 *   (base + i*stride); the existing probes only ever used a single 4 KiB
 *   page, which caps a device stream at 64 lines. Bandwidth work needs
 *   MiB-scale PA-contiguous ranges, so this allocator prefers hugetlb
 *   pages (2 MiB / 1 GiB), which are physically contiguous by construction.
 *
 *   Fallback: if hugetlb is unavailable for a node (common for the CPU-less
 *   HDM node), we fall back to ordinary NUMA 4 KiB pages and merge whatever
 *   physically-adjacent runs the kernel happened to give us. The buffer is
 *   then described by a chunk LIST rather than one range, and the caller
 *   issues one device task per chunk. Callers must therefore always iterate
 *   chunks[] — never assume nchunks == 1.
 */
#ifndef __BW_ALLOC_H__
#define __BW_ALLOC_H__

#include <stddef.h>
#include <stdint.h>

#define BW_HP_4K (4096ULL)
#define BW_HP_2M (2ULL << 20)
#define BW_HP_1G (1ULL << 30)

/* One physically-contiguous run. virt and phys are both contiguous over
 * [0, bytes). Always 64 B aligned; hugetlb chunks are hp_bytes aligned. */
typedef struct {
    void    *virt;
    uint64_t phys;
    size_t   bytes;
} bw_chunk_t;

typedef struct {
    void       *base;      /* mapping base (do not free directly)         */
    size_t      bytes;     /* total usable bytes across all chunks        */
    size_t      map_bytes; /* bytes actually mapped (>= bytes)            */
    size_t      hp_bytes;  /* page size actually used: 4K / 2M / 1G       */
    int         node;      /* NUMA node every page was verified on        */
    int         used_hugetlb;
    int         nchunks;
    bw_chunk_t *chunks;    /* ascending virt, physically merged           */
    size_t      max_chunk_bytes;  /* largest single contiguous run        */
} bw_buf_t;

/**
 * bw_alloc - allocate @bytes bound to NUMA @node, PA-resolved.
 *
 * @bytes:    requested size; rounded up to the page size actually used.
 * @node:     NUMA node to bind to (MPOL_BIND applied before fault-in).
 * @hp_bytes: BW_HP_1G / BW_HP_2M to request hugetlb, or BW_HP_4K to skip
 *            hugetlb entirely. On hugetlb failure the allocator falls back
 *            (1G -> 2M -> 4K) and records the result in used_hugetlb /
 *            hp_bytes, printing one diagnostic line to stderr.
 *
 * Pages are faulted in, mlock'd, verified per page to be on @node, and their
 * PAs read from /proc/self/pagemap (requires root). Physically adjacent pages
 * are merged into single chunks.
 *
 * Returns NULL on failure (diagnostic on stderr, including the sysfs command
 * needed to reserve hugepages).
 */
bw_buf_t *bw_alloc(size_t bytes, int node, size_t hp_bytes);

/**
 * bw_alloc_scatter4k - bw_alloc(@bytes, @node, BW_HP_4K), but the 4 KiB pages
 * are faulted in a seeded random ORDER.
 *
 * A sequential first touch hands the kernel's free pages to the virtual range
 * in whatever order its free lists hold them, which is often long ascending
 * or descending runs. Faulting in a random order puts the same set of
 * physical pages on the virtual range as a permutation, so neighbouring
 * virtual pages sit in unrelated physical places. Use it when a measurement
 * must NOT depend on how the pool happened to be laid out (host_ws_knee: the
 * measured CHA hash sends one SF set of one 2 MiB region to only 16 of the 32
 * slices). Never for a device stream, which needs PA-contiguous runs.
 * Same seed, same order; the physical pages themselves still differ per run.
 */
bw_buf_t *bw_alloc_scatter4k(size_t bytes, int node, uint64_t seed);

/* Release everything (munlock + unmap/free + chunk list). NULL-safe. */
void bw_free(bw_buf_t *b);

/* Total 64 B lines described by the buffer. */
static inline uint64_t bw_lines(const bw_buf_t *b) { return b->bytes / 64u; }

/* Print a one-line summary (node, size, page size, chunk count, max run). */
void bw_buf_describe(const bw_buf_t *b, const char *tag);

/* ---- Physical-address window of a NUMA node ------------------------------ *
 *
 * THIS EXISTS FOR ONE REASON: the traffic generator's target_hdm bit
 * (a{r,w}user[5]) must be 1 for a PA inside the device's HDM range and 0
 * outside it, and getting it wrong wedges the DCOH MSHR badly enough to need a
 * power cycle — not even a CXL reset recovers. The bit is
 * therefore never taken from a CLI flag; it is derived from where the buffer
 * demonstrably IS.
 *
 * Source of truth: the kernel's own memory-block map,
 *   /sys/devices/system/node/node<N>/memory<M>
 *   /sys/devices/system/memory/block_size_bytes
 * so block M covers physical [M*bs, (M+1)*bs). This is authoritative and needs
 * no CXL driver; /proc/iomem on this box reports one undivided "System RAM"
 * span across DRAM and HDM alike, so it cannot separate them.
 *
 * Ranges come back merged and ascending. Returns the count written, or -1 if
 * the node's block map could not be read at all (which callers must treat as
 * "cannot prove containment" — i.e. refuse — never as "no constraint").
 */
#define BW_PA_MAX_RANGES 64
int bw_node_pa_ranges(int node, uint64_t *lo, uint64_t *hi, int max);

/* 1 if every chunk of @b lies wholly inside @node's physical window, 0 if any
 * chunk is partly or wholly outside, -1 if the window could not be read.
 * A mixed buffer returns 0: one hint bit is programmed for the whole stream,
 * so a buffer that straddles the boundary has no correct setting. */
int bw_buf_pa_within_node(const bw_buf_t *b, int node);

/* 1 if NO chunk of @b overlaps @node's physical window (the negative control:
 * a host-DRAM device stream must not touch HDM), 0 if any overlaps, -1 if the
 * window could not be read. */
int bw_buf_pa_outside_node(const bw_buf_t *b, int node);

#endif /* __BW_ALLOC_H__ */
