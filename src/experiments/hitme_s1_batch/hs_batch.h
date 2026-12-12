/**
 * File: src/experiments/hitme_s1_batch/hs_batch.h
 * Author: Peichen Guo (harness scaffolded with Claude)
 * Description:
 *   THE BATCH STATE MACHINE (ds section 3.2): two pinned worker pools -- one
 *   on socket 1, one on socket 0 -- that take a batch of lines strictly
 *   through
 *
 *       RESET_S1  ->  ALLOC_S0  ->  LOOKUP_S1  ->  ALLOC_S0  ->  ...
 *
 *   with a hard barrier between every phase. Exactly ONE side writes at a
 *   time. That is the whole difference from v1's generator, and it is the
 *   reason this experiment can say `alloc` and `lookup` at all: v1's two
 *   sides raced on one shard with no synchronisation, so allocation and
 *   consumption could not be separated and the honest name for its x axis was
 *   `turnover`.
 *
 *   WHY A PHASE MUST NOT START FROM THE WRONG STATE. An ALLOC_S0 pass over a
 *   batch that is already M@S0 is an S0 core rewriting its own M line: no
 *   request reaches the home, no forward happens, no entry is allocated -- and
 *   the row would still be labelled `alloc`. hs_fsm_ok() (hs_plan.h) is
 *   checked before every phase and a violation is a hard error, not a warning.
 *
 *   THE TIMING BARRIER IS TWO-STAGE, and that is what makes the phase time
 *   honest. Workers sleep on a condition variable between phases (an idle
 *   spinner on a measured socket lands ambient traffic on the very CHAs being
 *   read). Waking them costs microseconds, so the controller
 *     1. posts the phase and waits for every target-side worker to publish
 *        READY -- awake, pinned, spinning on one local flag;
 *     2. opens the PMON shutter and starts the clock;
 *     3. releases the flag.
 *   The wake cost therefore lands OUTSIDE the counted window instead of
 *   inflating the phase time and deflating the rate.
 *
 *   THE STORE IS A RELAXED ATOMIC, NOT A PLAIN STORE. A plain store to a line
 *   another thread also writes is a C data race, which is undefined behaviour
 *   the compiler may hoist out of the loop; a locked RMW would change the
 *   opcode and the serialisation, which is the thing under measurement
 *   (ds section 9).
 */

#ifndef __HS_BATCH_H__
#define __HS_BATCH_H__

#include <stddef.h>
#include <stdint.h>

#include "hs_plan.h"
#include "hs_pool.h"

/* Bump on ANY change to the hot loop, the accounting or the sharding: the
 * manifest records it and two runs are comparable only within one value. */
#define HS_BATCH_GEN_VERSION "hs_batch/1"

/* The pacing AND fencing granularity: one mfence, one deadline check and one
 * progress publish per chunk. A CONSTANT, not an option -- two runs at
 * different chunk sizes are two different burst shapes at the same nominal
 * rate, which is the lesson the home_interference wave-granularity trap left
 * behind. Frozen here and written to the manifest. */
#define HS_BATCH_CHUNK 32u

#define HS_BATCH_MAX_WORKERS 32

typedef struct hs_batch hs_batch_t;

typedef struct {
    int   ncore_s1;
    int   cpu_s1[HS_BATCH_MAX_WORKERS];
    int   ncore_s0;
    int   cpu_s0[HS_BATCH_MAX_WORKERS];
    const hs_pool_t *pool;     /* sharded: pool->core[] must be assigned     */
    /* THE CONTROL ARENA. The controller polls every worker's published
     * progress across the socket boundary every few microseconds for the
     * whole of a counted window. Those polls are remote requests, and if a
     * worker's control line homes to the CHA being measured they land on the
     * pressure counter itself. The caller supplies
     * HS_BATCH_CTL_LINES cache lines whose home CHA it has checked is not the
     * measured one; NULL falls back to an internal allocation. It is an ARRAY
     * of line pointers and not a base pointer because consecutive lines have
     * different home CHAs. */
    void *const *ctl_lines;
} hs_batch_cfg_t;

/* Cache lines hs_batch_start() wants in cfg->ctl: one per worker plus one for
 * the release flag. */
#define HS_BATCH_CTL_LINES (2 * HS_BATCH_MAX_WORKERS + 1)

/* Spawn ncore_s1 + ncore_s0 workers, pin and frequency-ramp each, hand each
 * its shard, and leave them PARKED. NULL on a bad config, a pin failure, a
 * shard that is empty for some worker, or a platform whose 64-bit atomics are
 * not lock free (a hard refusal: a locked fallback would change the opcode
 * the experiment is about). */
hs_batch_t *hs_batch_start(const hs_batch_cfg_t *cfg);
void        hs_batch_stop(hs_batch_t *b);

/* The batch's current FSM state, and a manual override for the caller that
 * has just rebuilt a pool from scratch. */
hs_state_t hs_batch_state(const hs_batch_t *b);
void       hs_batch_set_state(hs_batch_t *b, hs_state_t st);

/* ---- one phase, in three steps ------------------------------------------
 * The split exists so the caller can put the PMON shutter and the clock
 * BETWEEN arm() and go(): everything before go() is wake-up cost and
 * everything after done() is teardown, so neither lands in the counted
 * window.
 *
 *   arm()   check the FSM, post @ph, block until every target-side worker is
 *           awake and spinning. Returns 0, or -1 on an illegal transition
 *           (with the reason in @why) or a worker that never woke.
 *   go()    release the workers. @pace_ns_per_chunk = 0 is unpaced; otherwise
 *           each worker holds itself to one chunk per that many nanoseconds.
 *           @deadline_ns (0 = none) makes a worker stop early, mid-pass --
 *           only legal for a window the caller is going to discard, because a
 *           partial pass leaves the batch in a MIXED state.
 *   done()  block until every target-side worker has finished its pass, then
 *           advance the FSM. Fills @out.
 */
typedef struct {
    uint64_t completed_writes;      /* summed over the target side           */
    uint64_t elapsed_ns;            /* go() -> last worker done              */
    int      nworkers;
    int      nfinished;             /* workers that completed a FULL pass    */
    uint64_t lines_planned;         /* the batch size this phase should cover*/
    double   pace_err;              /* |achieved - target| / target, or 0    */
} hs_batch_counts_t;

int hs_batch_arm(hs_batch_t *b, hs_phase_t ph, char *why, size_t nwhy);
int hs_batch_go(hs_batch_t *b, uint64_t pace_ns_per_chunk, uint64_t deadline_ns);
int hs_batch_done(hs_batch_t *b, hs_batch_counts_t *out);

/* arm + go + done for a caller with nothing to do inside the phase (the
 * frozen complementary phases and the prebuilds). */
int hs_batch_run(hs_batch_t *b, hs_phase_t ph, uint64_t pace_ns_per_chunk,
                 hs_batch_counts_t *out, char *why, size_t nwhy);

/* 1 while the last go() is still running -- lets the controller keep its
 * short-bin counter series going during the phase. */
int hs_batch_busy(const hs_batch_t *b);

/* How far through its pass the RUNNING phase is, in [0, 1]. This is the
 * `batch progress` the probe insertion point is defined against (ds section
 * 3.5): "about 50% of the batch" is a position in the BATCH, not in the
 * window, and the two are not the same thing once a window holds many rounds.
 * Reads the workers' published per-chunk counters, so it costs one load per
 * worker and never disturbs them. Returns 0 when no phase is running. */
double hs_batch_progress(const hs_batch_t *b);

/* ---- structural evidence, for the manifest and the gates ---------------- */

/* 1 iff every structural precondition holds: each worker has a non-empty
 * shard, no line is claimed by two slots, S1 workers are all on one package
 * and S0 workers on the other, and no cpu is used twice. @why (may be NULL)
 * receives the first violation. Evaluated at start and again at stop. */
int hs_batch_contract_ok(const hs_batch_t *b, char *why, size_t n);

/* Bytes of batch a single worker slot holds -- the number G_HOLDER_RESIDENCY
 * compares against the private-cache budget. */
size_t hs_batch_worker_bytes(const hs_batch_t *b, int slot);

#endif /* __HS_BATCH_H__ */
