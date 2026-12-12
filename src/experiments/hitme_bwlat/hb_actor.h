/**
 * File: src/experiments/hitme_bwlat/hb_actor.h
 * Author: Peichen Guo (harness scaffolded with Claude)
 * Description:
 *   THE FAR-SOCKET ACTOR: one persistent thread pinned to the S1 requester
 *   core that does BOTH halves of this experiment's S1-side work -- its half
 *   of the probe-bank construction, and (for the InterC path) the timed probe
 *   itself. The main thread is the home-socket half.
 *
 *   ONE THREAD FOR BOTH JOBS, AND WHY.
 *   The bank build and the probe must run on the SAME core, and neither may
 *   be reached by migrating a thread there:
 *     - a builder that migrates between sockets every few lines sprays stray
 *       remote reads across the home package, and a remote read served
 *       WITHOUT a forward is exactly the flow that DEALLOCATES a HitMe entry.
 *       The build would quietly destroy the entries it had just made and the
 *       result would be a clean-looking flat negative;
 *     - a probe on a freshly migrated thread pays TLB and scheduler work
 *       inside its own timing bracket.
 *   So the thread is created once, pinned and ramped once, and handed jobs.
 *
 *   AND IT BLOCKS BETWEEN JOBS -- on a condition variable, never a spin.
 *   An idle spinner on the core the probe measures on turned a one-load
 *   window into 7-28 ambient lookups per op in an earlier campaign. Whichever
 *   side is not working is asleep; inside a job the working side spins on the
 *   ticket, which is free because the other side is then blocked.
 *
 *   THE CONSTRUCTION (ds section 3.1), per chunk, three ticket hand-offs:
 *     1  S0 store   the home socket takes the line M. Without it step 2 is
 *                   served from MEMORY, and a memory-served remote request
 *                   allocates NOTHING -- measured 0.0000 hit/op in two
 *                   independent campaigns. This is the allocation lever.
 *     2  S1 load    the home CHA snoops the S0 holder; the FORWARD that
 *                   serves the remote read is what leaves a HitMe entry.
 *     3  remove the last cached copy so the probe is not answered out of a
 *        private cache. Two variants, --construct:
 *          flush   S0 CLFLUSH, the ds's own wording. Its effect on the ENTRY
 *                  has never been measured: every earlier "kill" arm put a
 *                  home LOAD in front of the flush, and it is the home read
 *                  (a local request served by a forward) that is the
 *                  documented deallocator. Phase 0 decides this with
 *                  HITME_HIT / DIR_LOOKUP / RspI, not from MESI reasoning.
 *          evict   a silent capacity self-evict on S1. A CLEAN victim leaves
 *                  without telling the home anything, so the directory stays
 *                  stale BY CONSTRUCTION. This is the shape whose stale hit
 *                  is already measured, and it is the fallback if `flush`
 *                  turns out to deallocate.
 *
 *   ONE-SHOT. A HitMe hit DEALLOCATES the entry it hit, so a probe line is
 *   used exactly once and a bank is never rewound (ds section 3.1). The
 *   caller owns that discipline; this module builds and probes what it is
 *   handed.
 */

#ifndef __HB_ACTOR_H__
#define __HB_ACTOR_H__

#include <stddef.h>
#include <stdint.h>

#include "hb_plan.h"

typedef struct hb_actor hb_actor_t;

typedef struct {
    int       home_cpu;    /* S0: the store, and (flush variant) the CLFLUSH */
    int       req_cpu;     /* S1: the load that allocates, and the InterC probe */
    int       req_node;    /* NUMA node the evict buffer lives on            */
    int       chunk;       /* lines per ticket hand-off                      */
    int       evict_mb;    /* evict variant only; must exceed the LLC        */
    hb_cons_t cons;
} hb_actor_cfg_t;

/* Spawn the far-socket thread, pin+ramp both sides, and allocate the evict
 * buffer when the evict variant is selected. The CALLING thread becomes the
 * home side and is left pinned to @cfg->home_cpu. NULL on any failure. */
hb_actor_t *hb_actor_open(const hb_actor_cfg_t *cfg);
void        hb_actor_close(hb_actor_t *a);

/* Build @n one-shot lines into the stale-entry state. Returns 0, or -1 if the
 * far side did not retire the bank. */
int hb_actor_build(hb_actor_t *a, void **lines, size_t n);

/* One timed load per line, ON THE S1 CORE, with @gap_ns of local spin between
 * samples. @ticks[i] receives the raw TSC ticks of load i and @at_ns[i] the
 * CLOCK_MONOTONIC instant it was issued (so the caller can turn the bank's
 * build time into a per-sample entry age). The MAIN THREAD BLOCKS for the
 * duration -- it must not spin, for the reason in the file comment.
 * Returns 0, or -1 if the far side did not answer. */
int hb_actor_probe(hb_actor_t *a, void **lines, size_t n, uint64_t gap_ns,
                   uint64_t *ticks, uint64_t *at_ns);

/* The same probe, split so the caller can do its own work while the far side
 * runs -- the loaded window needs the controller free to sample the pressure
 * CHA on a short bin, and a controller that blocked for the whole burst could
 * not show the window was steady. _start() posts and returns; _wait() blocks
 * until the far side has retired the burst. */
int hb_actor_probe_start(hb_actor_t *a, void **lines, size_t n, uint64_t gap_ns,
                         uint64_t *ticks, uint64_t *at_ns);
int hb_actor_probe_wait(hb_actor_t *a);

/* 1 while a posted probe is still running. Lets the controller keep its
 * short-bin series going during the burst and still close the counter
 * bracket the instant the burst ends -- a bracket that ran to the end of the
 * window would divide a whole window of ambient by the burst's op count. */
int hb_actor_probe_busy(hb_actor_t *a);

/* CLOCK_MONOTONIC instant at which the last hb_actor_build() finished. */
uint64_t hb_actor_built_ns(const hb_actor_t *a);

hb_cons_t hb_actor_cons(const hb_actor_t *a);
size_t    hb_actor_evict_bytes(const hb_actor_t *a);

#endif /* __HB_ACTOR_H__ */
