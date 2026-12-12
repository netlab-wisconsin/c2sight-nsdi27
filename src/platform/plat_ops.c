/**
 * File: src/platform/plat_ops.c
 * Author: Peichen Guo
 * Description: Implementation of host_ops.h.
 */

#include <immintrin.h>
#include <stdlib.h>
#include <unistd.h>
#include "platform/plat_ops.h"
#include "platform/plat_timer.h"

void host_store_cacheable(volatile uint64_t *p, uint64_t v, host_op_result_t *r)
{
    uint64_t t0 = host_tsc_begin();
    *p = v;
    _mm_mfence();
    r->latency_ticks  = host_tsc_end(t0);
    r->value_observed = 0;
}

void host_store_nc(volatile uint64_t *p, uint64_t v, host_op_result_t *r)
{
    /* MOVNTI is the cleanest "host non-cacheable write" available on x86:
     * the store goes through write-combining buffers, not L1/L2/L3. sfence
     * is REQUIRED — MOVNTI is weakly ordered and the store isn't globally
     * visible until the WC buffer drains. */
    uint64_t t0 = host_tsc_begin();
    _mm_stream_si64((long long *)p, (long long)v);
    _mm_sfence();
    r->latency_ticks  = host_tsc_end(t0);
    r->value_observed = 0;
}

void host_load_cacheable(volatile uint64_t *p, host_op_result_t *r)
{
    uint64_t t0 = host_tsc_begin();
    uint64_t v = *p;
    _mm_mfence();
    r->latency_ticks  = host_tsc_end(t0);
    r->value_observed = v;
}

void host_nop_bracket(host_op_result_t *r)
{
    /* Same frame as host_load_cacheable, minus the load: lfence;rdtscp;lfence
     * … mfence … rdtscp;lfence. Pure measurement-frame overhead. The mfence is
     * kept so the frame matches the real ops exactly (their mfence drains the
     * op before the closing timestamp); a load reference minus this isolates
     * the access cost from the frame. */
    uint64_t t0 = host_tsc_begin();
    _mm_mfence();
    r->latency_ticks  = host_tsc_end(t0);
    r->value_observed = 0;
}

void host_load_chase(void *const *start, unsigned hops, host_op_result_t *r)
{
    /* Dependent pointer chase: p = *p, repeated. Each load's address is the
     * previous load's result, so the loads strictly serialize and the per-hop
     * access latency is exposed (unlike a lone independent load, which the OoO
     * core retires behind the fence). The load is volatile-qualified so the
     * compiler issues a real load every hop and cannot fold the chain. */
    void *p = (void *)start;
    uint64_t t0 = host_tsc_begin();
    for (unsigned i = 0; i < hops; i++)
        p = *(void * volatile *)p;
    _mm_mfence();
    r->latency_ticks  = host_tsc_end(t0);
    r->value_observed = (uint64_t)(uintptr_t)p;
}

void host_prefetchw(volatile uint64_t *p, host_op_result_t *r)
{
    /* Inline asm rather than _m_prefetchw so the build does not depend on
     * -mprfchw; the opcode (0F 0D /1) executes on any SPR core. The mfence
     * keeps the bracket shape identical to the other primitives but does NOT
     * order the prefetch (see host_ops.h caveat) — the returned latency is
     * the issue cost, not the ownership round-trip. */
    uint64_t t0 = host_tsc_begin();
    __asm__ volatile("prefetchw (%0)" : : "r"(p) : "memory");
    _mm_mfence();
    r->latency_ticks  = host_tsc_end(t0);
    r->value_observed = 0;
}

void host_evict_self(void *thrash_buf, size_t bytes, host_op_result_t *r)
{
    /* Drop THIS cpu's cached lines by cache replacement, NOT a global clflush.
     * clflush is a coherent broadcast — it would invalidate the line from every
     * socket and core, including a co-sharer we want to keep. The only host-only
     * way to drop just this cache's clean copy is to evict it: stream a buffer
     * larger than this socket's LLC (60 MiB here) so every set is overrun and
     * the prior contents — including the target line — are pushed out. A clean
     * victim leaves silently (the snoop filter / in-memory directory are not
     * notified), so other caches' copies and the home's view are untouched.
     *
     * One read per 64-byte line over a >LLC buffer brings ~1M distinct lines
     * through the cache; consecutive lines spread across all LLC slices, so
     * every (slice,set) is overrun. The accumulator is published through
     * @r->value_observed so the compiler cannot elide the loads. */
    uint64_t t0 = host_tsc_begin();
    uint64_t sink = 0;
    const volatile uint8_t *b = (const volatile uint8_t *)thrash_buf;
    for (size_t o = 0; o < bytes; o += 64)
        sink += *(const volatile uint64_t *)(b + o);
    _mm_mfence();
    r->latency_ticks  = host_tsc_end(t0);
    r->value_observed = sink;
}

void host_load_nc(volatile uint64_t *p, host_op_result_t *r)
{
    /* "Non-cacheable read" semantics: the load itself consults the
     * directory / snoop filter exactly like a cacheable load (you can't
     * read DRAM without a coherence transaction on cacheable memory), but
     * the line is dropped from the host's caches immediately afterward
     * via clflush. So after this primitive returns: the host has observed
     * the value, but holds no copy. */
    /* Diagnostic knob: COH_LOAD_FLUSH_GAP_US (microseconds) inserts a delay
     * between the load and the clflush. The mfence already forces
     * load -> flush ordering; a nonzero gap additionally lets the load's
     * coherence transaction fully drain before the flush issues, so we can
     * test whether the IP merges the two back-to-back ops into one combined
     * transaction (the M->I / S->I HDM beat pair). 0 (default) keeps the
     * original tight sequence. Read once, cached. */
    static long gap_us = -1;
    if (gap_us < 0) {
        const char *e = getenv("COH_LOAD_FLUSH_GAP_US");
        gap_us = (e && *e) ? strtol(e, NULL, 10) : 0;
        if (gap_us < 0) gap_us = 0;
    }

    uint64_t t0 = host_tsc_begin();
    uint64_t v = *p;
    /* Order the load BEFORE the flush. CLFLUSH is architecturally ordered
     * only w.r.t. stores, locked RMWs, and fences — NOT w.r.t. older loads,
     * even to the same line. Without this fence the clflush's invalidation
     * can be performed before the load's coherence transaction completes; on
     * HDM that surfaces as a flush-then-load beat pair (M->I then S->I,
     * host->E) and leaves the line cached after this "non-cacheable read"
     * returns — the opposite of the intended postcondition. The mfence forces
     * load -> flush so the line is actually dropped. */
    _mm_mfence();
    if (gap_us > 0)
        usleep((useconds_t)gap_us);
    _mm_clflush((const void *)p);
    _mm_mfence();
    r->latency_ticks  = host_tsc_end(t0);
    r->value_observed = v;
}
