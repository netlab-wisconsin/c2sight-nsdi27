/**
 * File: include/platform/plat_ops.h
 * Author: Peichen Guo
 * Description:
 *   The four host-side cache-line primitives the coherence-test matrix
 *   needs:
 *
 *     - host_store_cacheable: regular store + mfence. Line ends in host LLC
 *       in M state.
 *     - host_store_nc       : MOVNTI (_mm_stream_si64) + sfence. Non-
 *       temporal write-combining store; does NOT allocate in L1/L2.
 *     - host_load_cacheable : regular load + mfence. Line ends in S/E.
 *     - host_load_nc        : regular load, then clflush + mfence. Load
 *       consults the directory like normal, but the line ends Invalid
 *       (clflush evicts it from the entire host coherence domain).
 *
 *   Each primitive brackets its body with host_tsc_begin/end and returns
 *   the elapsed TSC ticks in @result->latency_ticks. Callers convert to ns
 *   via host_tsc_to_ns() — separate step so the caller can also accumulate
 *   ticks across multiple ops before converting.
 *
 *   IMPORTANT: pin to a single CPU before calling these (sched_setaffinity).
 *   See host_timer.h.
 */

#ifndef __PLAT_OPS_H__
#define __PLAT_OPS_H__

#include <stdint.h>
#include <stddef.h>

typedef struct {
    uint64_t value_observed;   /* loads only; 0 on stores */
    uint64_t latency_ticks;    /* TSC ticks, raw — convert with host_tsc_to_ns */
} host_op_result_t;

void host_store_cacheable(volatile uint64_t *p, uint64_t v, host_op_result_t *r);
void host_store_nc       (volatile uint64_t *p, uint64_t v, host_op_result_t *r);
void host_load_cacheable (volatile uint64_t *p,             host_op_result_t *r);
void host_load_nc        (volatile uint64_t *p,             host_op_result_t *r);

/* host_nop_bracket: the timing bracket with NO memory op — lfence;rdtscp;lfence
 * … mfence … rdtscp;lfence, the same frame host_load_cacheable wraps minus the
 * load. Measures the pure measurement-frame overhead (two TSC reads + fences +
 * mfence). Subtract it from a load reference, in the same pinned run, to peel
 * the frame off the access latency (latency_breakdown event 1, `T_floor`). */
void host_nop_bracket(host_op_result_t *r);

/* host_load_chase: walk a pointer-chase ring of @hops dependent loads inside
 * ONE bracket. Each load reads the address of the next, so the loads cannot
 * overlap — the per-hop access latency lands on the critical path (a single
 * isolated load hides behind the fence/rdtscp overhead and does not). @start
 * points at the first ring slot; each 8-byte slot holds the address of the
 * next slot (a single cycle over the ring). Keep the ring L1-resident to time
 * an L1 hit. Per-hop latency = (latency_ticks − host_nop_bracket) / hops, or
 * (ticks(K2) − ticks(K1)) / (K2 − K1) across two hop counts (frame cancels).
 * @r->value_observed publishes the final pointer so the chain is not elided. */
void host_load_chase(void *const *start, unsigned hops, host_op_result_t *r);

/* host_prefetchw: PREFETCHW — acquire OWNERSHIP of the line without dirtying
 * it. Issues an RFO-class (RdInvOwn) request; the line lands in this core's
 * cache CLEAN-Exclusive. Two properties the HitMe probes need that no other
 * primitive has: (a) a remote RdInvOwn is the one request the SPR home is
 * documented to always install in the HitMe cache (HITME_UPDATE.RDINVOWN,
 * "even if not RspFwdI*"); (b) the resulting copy is CLEAN, so a later
 * host_evict_self drops it SILENTLY (an M copy would write back and touch
 * the home again). CAVEAT: PREFETCHW is a hint — it can be dropped, and NO
 * fence orders it, so the mfence in the bracket does NOT guarantee the
 * ownership transaction completed. Follow with a plain load (an L1 hit if
 * the prefetch landed) and gate with HITME_UPDATE.RDINVOWN/op ~ 1; a
 * dropped hint degrades that line to plain-load semantics. */
void host_prefetchw(volatile uint64_t *p, host_op_result_t *r);

/* host_evict_self: drop THIS cpu's cached lines by cache replacement, the
 * host-only alternative to a global clflush. Stream a buffer larger than this
 * socket's LLC so every set is overrun; the working set already in cache is
 * pushed out. A clean Shared/Exclusive victim leaves SILENTLY — the snoop
 * filter and in-memory directory are NOT notified — so copies held by OTHER
 * cores or sockets, and the home's view of the line, survive untouched. That
 * is the difference from clflush, which is a coherent broadcast that kills
 * every copy of the line in the whole domain. Use this to remove ONE cache's
 * clean copy while keeping a co-sharer.
 *
 * One call evicts the cache's whole contents, so call it ONCE after touching
 * the lines, not per line. Caller must be pinned to the CPU whose copy is
 * dropped; thrash_buf must live on that CPU's NUMA node and @bytes MUST exceed
 * the per-socket LLC (60 MiB on this host). The read latency is returned in
 * @r->latency_ticks (whole-stream, not per line); @r->value_observed holds the
 * accumulator that keeps the loads from being optimised away. */
void host_evict_self(void *thrash_buf, size_t bytes, host_op_result_t *r);

#endif /* __PLAT_OPS_H__ */
