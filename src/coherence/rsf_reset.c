/**
 * File: src/coherence/rsf_reset.c
 * Author: Peichen Guo (harness scaffolded with Claude)
 * Email: pguo36@wisc.edu
 * Description:
 *   The saturated-reset protocol. Contract and the two load-bearing choices
 *   in include/coherence/rsf_reset.h. Extracted verbatim from
 *   src/re/re_rsf_probe.c::rsf_saturate_reset(); design spec
 *   doc/specs/2026-08-28-rsf-ws-bwlat-ds.zh.md §3.6.
 */

#include <stdio.h>
#include <string.h>

#include <immintrin.h>

#include "coherence/rsf_reset.h"
#include "platform/plat_cpu.h"

#define RSF_RESET_LINE 64u

/* File-scope, volatile, and folded into only once per 64 lines: the walk must
 * not be optimised away, but the sink must not become a hot line of its own
 * either. (A per-op sink RMW on one shared line put 34 M inserts/s on an
 * innocent CHA in another experiment on this rig.) */
static volatile uint64_t g_rsf_reset_sink;

int rsf_reset_alloc(rsf_reset_t *r, long long lines, int node,
                    plat_page_t page, int fill_cpu, int clflush)
{
    if (!r) return -1;
    memset(r, 0, sizeof(*r));
    if (lines <= 0) return -1;

    if (plat_buf_alloc(&r->buf, (size_t)lines * RSF_RESET_LINE, node, page) != 0) {
        fprintf(stderr, "[rsf_reset] pool alloc failed (%lld lines = %.0f MiB "
                "on node %d, %s pages)\n", lines,
                (double)lines * RSF_RESET_LINE / 1048576.0, node,
                plat_page_name(page));
        return -1;
    }
    r->lines   = lines;
    r->cpu     = fill_cpu;
    r->clflush = clflush;
    return 0;
}

void rsf_reset_run(rsf_reset_t *r)
{
    if (!r || !r->buf.base || r->lines <= 0) return;

    plat_cpu_pin(r->cpu);
    for (long long k = 0; k < r->lines; k++) {
        volatile uint64_t *p = (volatile uint64_t *)
            ((char *)r->buf.base + (size_t)k * RSF_RESET_LINE);
        uint64_t v = *p;
        if ((k & 63) == 0) g_rsf_reset_sink += v;
        if (r->clflush) _mm_clflush((const void *)p);
    }
    _mm_mfence();
    r->runs++;
}

void rsf_reset_free(rsf_reset_t *r)
{
    if (!r) return;
    plat_buf_free(&r->buf);
    memset(r, 0, sizeof(*r));
}

size_t rsf_reset_pa_span(const rsf_reset_t *r, uint64_t *lo, uint64_t *hi,
                         size_t max)
{
    if (!r || !r->buf.base) return 0;
    const size_t n = r->buf.nchunks;
    for (size_t i = 0; i < n && i < max; i++) {
        if (lo) lo[i] = r->buf.chunks[i].phys;
        if (hi) hi[i] = r->buf.chunks[i].phys + r->buf.chunks[i].bytes;
    }
    return n;   /* > max means the caller's answer is TRUNCATED, not proved */
}
