/**
 * File: include/coherence/hold_pool.h
 * Author: Peichen Guo (harness scaffolded with Claude)
 * Description:
 *   A pool of pinned helper cores that HOLD a group of cache lines resident
 *   in their private caches, so that a snoop-filter set can be filled to a
 *   chosen occupancy while exactly one other core does the timed work.
 *
 *   Design spec: doc/specs/done/2026-08-21-sf-evict-ack-ds.zh.md §2.2, §3.1, §9.
 *
 *   WHY A POOL AND NOT A WALK
 *   -------------------------
 *   An SF entry exists only while the line is LIVE in some core's private
 *   cache. Streaming millions of distinct lines past one core therefore
 *   applies almost no per-set pressure: the entry for a line that core has
 *   already dropped is not what fills the set. And one core cannot do it
 *   either -- congruent lines share ONE 16-way L2 set, so a single core can
 *   keep at most 16 of them live against ~25 SF ways. Filling one (CHA, set)
 *   needs SEVERAL cores, each holding a few lines, which is what this is.
 *
 *   THE L2 CAP IS THE WHOLE SAFETY PROPERTY
 *   ---------------------------------------
 *   Every line of one congruent group lands in the SAME L2 set of whichever
 *   core holds it. Give one helper more than HOLD_POOL_L2_SET_CAP of them and
 *   it evicts its own lines out of its 16-way L2, the SF entries vanish with
 *   them, and the fill silently stops growing -- a null result that looks
 *   exactly like "the structure is deeper than we thought". hold_pool_spawn()
 *   therefore refuses to start rather than let that happen, and
 *   hold_pool_check() re-reads the held lines afterwards so a run can PROVE
 *   the fill was resident instead of assuming it.
 *
 *   ONE POOL PER PROCESS. The worker state is a static global set, like the
 *   CLST monitor's counters; a second pool would fight the first over the
 *   same broadcast sequence number.
 */

#ifndef COHERENCE_HOLD_POOL_H
#define COHERENCE_HOLD_POOL_H

#include <stdint.h>

#define HOLD_POOL_MAX_WORKERS 64
#define HOLD_POOL_MAX_LINES   256

/* Lines of ONE L2 set a single helper may hold. The L2 is 16-way and the L2
 * set index is the same PA[16:6] the SF set index is, so 12 leaves four ways
 * of headroom for the helper's own stack and poll variables. */
#define HOLD_POOL_L2_SET_CAP  12

/**
 * hold_pool_spawn - one pinned, ramped, spinning thread per cpu in @cpus.
 *
 * @cpus/@ncpu: helper cpus. Must be distinct and none may be the timed core.
 * @cap_lines:  the LARGEST group this run will ever hold. The L2 cap is
 *              checked once, here, against ceil(@cap_lines / @ncpu), so a run
 *              that cannot honour it fails at start instead of producing a
 *              flat ladder.
 * @prefetch_off: nonzero -> disable each helper's HW prefetchers (the caller
 *              is responsible for the restore; plat_cpu_prefetch_off()
 *              registers it globally).
 *
 * Returns 0, or -1 with a message on stderr. Blocks until every helper has
 * finished its frequency ramp: a helper still at 800 MHz answers a snoop at
 * DRAM class and would poison the first trials.
 */
int hold_pool_spawn(const int *cpus, int ncpu, int cap_lines, int prefetch_off);

/**
 * hold_pool_publish - point the pool's group slots at @lines[0..n).
 *
 * Slot ownership is round-robin and FIXED at spawn time, so publishing a new
 * group is a pointer rewrite and never a re-spawn. Slots >= @n are cleared.
 */
void hold_pool_publish(volatile uint64_t *const *lines, int n);

/**
 * hold_pool_hold - every helper loads the published lines whose slot is
 * below @live, then MFENCEs. Returns after ALL helpers have acknowledged, so
 * the caller knows the fill is complete before it times anything.
 */
void hold_pool_hold(int live);

/**
 * hold_pool_check - each helper RE-READS the lines it holds and reports the
 * latency, so the caller can verify the fill was still resident.
 *
 * THIS REFRESHES THE HELD LINES. Call it only AFTER the measurement it is
 * checking, never between the fill and the timed insert.
 *
 * @cut_ns: a re-read at or above this is counted "cold" (the helper lost it).
 * @worst_ns: (may be NULL) receives the slowest re-read seen.
 * Returns the number of held lines that came back cold.
 */
int hold_pool_check(int live, uint64_t cut_ns, uint64_t *worst_ns);

/**
 * hold_pool_loads_issued - how many loads the helpers ACTUALLY issued during
 * the last hold_pool_hold().
 *
 * The self-witness. A pool that silently holds nothing produces a flat ladder
 * that reads exactly like a real negative result, so the caller must be able
 * to compare this against the fill it asked for and refuse rather than
 * publish. Costs nothing: each worker counts its own loads.
 */
int hold_pool_loads_issued(void);

/* Introspection for the manifest: how many helpers, on which cpus, and did
 * each one's pin+ramp actually take. */
int hold_pool_nworkers(void);
int hold_pool_cpu_at(int w);        /* -1 out of range */
int hold_pool_pin_ok(int w);        /* 0 = its pin or ramp failed */

/* Stop and join every helper. Idempotent. */
void hold_pool_stop(void);

/**
 * hold_pool_phys_cores - the first hardware thread of each physical core of
 * package @pkg, ascending, skipping every cpu in @exclude.
 *
 * SMT siblings are dropped: two threads of one core share an L2, so treating
 * them as two helpers would halve the group a "core" can hold without saying
 * so. Returns the count written to @out (<= @max), or -1 on a bad argument.
 */
int hold_pool_phys_cores(int pkg, const int *exclude, int nexcl,
                         int *out, int max);

#endif /* COHERENCE_HOLD_POOL_H */
