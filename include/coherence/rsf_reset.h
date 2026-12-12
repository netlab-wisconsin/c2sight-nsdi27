/**
 * File: include/coherence/rsf_reset.h
 * Author: Peichen Guo (harness scaffolded with Claude)
 * Email: pguo36@wisc.edu
 * Description:
 *   L2 start-state construction: drive the host's Remote Snoop Filter to a
 *   REPRODUCIBLE full-of-stale background before a measurement.
 *
 *   WHY "RESET" IS IN QUOTES. The RSF is LAZY-MAINTAINED: there is no clear
 *   operation, and CLFLUSH is not one -- src/re/re_rsf_probe.c's --step0
 *   measured that a cleared line (`cL`: S0 reads it, then CLFLUSHes it)
 *   leaves the home's tracking entry BEHIND. What can be done is to drive the
 *   structure to the same saturated background every time: a fill core on the
 *   CACHING socket touches N HDM lines -- installing an entry each -- and
 *   CLFLUSHes each one, dropping the live copy but keeping the stale entry.
 *   Every measurement then starts from one background instead of from
 *   whatever the previous cell happened to leave.
 *
 *   THE PROTOCOL IS re_rsf_probe.c::rsf_saturate_reset(), EXTRACTED VERBATIM.
 *   Two of its choices are load-bearing and neither is obvious:
 *
 *     LOAD + CLFLUSH, NOT STORE. A store would leave the whole reset pool
 *     dirty and write it back to HDM on every single reset. A load leaves the
 *     same stale-entry class with nothing to write back.
 *
 *     A PLAIN volatile LOAD, NOT host_load_cacheable(). That primitive's
 *     timing frame (rdtscp + mfence per access) serialises the walk into one
 *     HDM round trip per line, turning a ~1 s reset into tens of seconds. The
 *     reset is never a measured phase -- it runs outside every window -- so
 *     it only needs the touches to happen, and the sink chain is folded once
 *     per 64 lines so the walk still pipelines.
 *
 *   IT MUST RUN OUTSIDE EVERY TIMING AND PMON WINDOW. The reset stream is
 *   tens of millions of uncore events; letting it into a counter window would
 *   swamp the signal it is supposed to make reproducible. The caller owns
 *   that ordering -- this module does not touch the shutter.
 *
 *   src/re/re_rsf_probe.c still carries its own static copy and is
 *   deliberately left byte-identical for now; migrating it onto this module
 *   is a separate change, so that the validated probe and the extraction do
 *   not move in the same commit.
 */

#ifndef __RSF_RESET_H__
#define __RSF_RESET_H__

#include <stddef.h>
#include <stdint.h>

#include "platform/plat_mem.h"

typedef struct {
    plat_buf_t buf;       /* the reset pool; zeroed when unallocated        */
    long long  lines;     /* lines actually walked per rsf_reset_run()      */
    int        cpu;       /* the fill core -- must be on the CACHING socket */
    int        clflush;   /* 1 = drop the copy, keep the entry (the default)*/
    uint64_t   runs;      /* how many times run() has been called           */
} rsf_reset_t;

/**
 * rsf_reset_alloc - allocate the reset pool.
 *
 * @lines: how many 64 B lines the pool holds. It must exceed the tracking
 *         structure's capacity or the background is not saturated; the
 *         predecessor used 1572864 (96 MiB).
 * @node:  the NUMA node the pool lives on -- the HDM node, because it is HDM
 *         lines the RSF tracks.
 * @page:  page size. NEVER falls back (see plat_mem.h): a 4 KiB scatter would
 *         change which sets the walk lands in.
 * @fill_cpu: the core that walks it, on the socket whose copies are tracked.
 * @clflush:  1 to CLFLUSH each line after touching it.
 *
 * Returns 0, or -1 with a diagnostic on stderr. @r is zeroed first, so it is
 * safe to pass to rsf_reset_free() whether this succeeded or not.
 */
int  rsf_reset_alloc(rsf_reset_t *r, long long lines, int node,
                     plat_page_t page, int fill_cpu, int clflush);

/* Walk the pool once. Pins the calling thread to @r->cpu. A no-op on an
 * unallocated pool, so a caller with the reset disabled needs no guard. */
void rsf_reset_run(rsf_reset_t *r);

/* Release the pool and re-zero @r. NULL-safe, idempotent. */
void rsf_reset_free(rsf_reset_t *r);

/**
 * rsf_reset_pa_span - the pool's physical [lo, hi) chunks, for G_DISJOINT.
 *
 * A measurement whose buffer overlapped the reset pool would be reset by its
 * own construction, so the overlap check is not optional. Writes at most
 * @max pairs and returns the number of chunks the pool actually has -- a
 * return greater than @max means the answer was truncated and the caller must
 * treat the disjointness proof as INCOMPLETE rather than passed.
 */
size_t rsf_reset_pa_span(const rsf_reset_t *r, uint64_t *lo, uint64_t *hi,
                         size_t max);

#endif /* __RSF_RESET_H__ */
