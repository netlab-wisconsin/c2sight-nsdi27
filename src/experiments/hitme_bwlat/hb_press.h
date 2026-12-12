/**
 * File: src/experiments/hitme_bwlat/hb_press.h
 * Author: Peichen Guo (harness scaffolded with Claude)
 * Description:
 *   TURNOVER PRESSURE: pinned S0/S1 writer pairs that contend for ownership
 *   of a shared PA shard with NO explicit software synchronisation, so that
 *   real HitMe hits happen at the home CHA at a rate the PMON can count.
 *   ds section 3.4.
 *
 *   WHY A TURNOVER PAIR MAKES A HitMe HIT. The allocation rule on this part is
 *   MEASURED and narrow: a HitMe entry is left iff a remote request was
 *   answered by a DATA FORWARD out of a home-socket cache. So the pair is
 *     S1 store   -> the home CHA snoops the S0 holder, gets RspIFwd,
 *                   allocates/updates the entry, S1 ends in M;
 *     S0 store   -> a request at the home CHA against a line the directory
 *                   says a remote socket owns -> HITME_LOOKUP + HITME_HIT.
 *   Neither half can be run alone: a remote request served from MEMORY looks
 *   the cache up and allocates NOTHING (measured 0.0000/op, two campaigns).
 *   That is also why allocation and consumption cannot be varied
 *   independently here, and why the honest name is `turnover pressure`
 *   rather than "allocation pressure" or "lookup pressure" (ds section 3.4).
 *
 *   THE NO-SYNC CONTRACT (gate G_NO_SYNC, ds section 5.3). Inside its
 *   measurement window a worker touches EXACTLY two things: its own shard and
 *   its own 64 B-aligned control struct. It reads no cross-socket token, no
 *   barrier, no futex and no control line -- not even the pool's `go` flag,
 *   which it copies into locals at wake and never re-reads. Stopping is a
 *   LOCAL TSC deadline, also copied at wake. The park spin outside the window
 *   is the one place a shared line is read, and it is outside the window by
 *   construction. A cross-socket token in the hot loop would make the two
 *   sides ping-pong a control line as well as the data, and the x axis would
 *   count that instead of the turnover.
 *
 *   Stores are lock-free `_Atomic uint64_t` RELAXED stores. Not a plain
 *   shared store (a C data race is UB and the compiler may hoist it out of
 *   the loop), and not a locked RMW (it changes the opcode and the
 *   serialisation, which is the thing under measurement) -- ds section 9.
 *
 *   x IS NEVER THE ATTEMPT RATE. An attempted write that happens to hit the
 *   worker's own M copy is a generator inefficiency, not a turnover. Only the
 *   home CHA's net HITME_HIT is the x axis; the attempt rate is a diagnostic.
 */

#ifndef __HB_PRESS_H__
#define __HB_PRESS_H__

#include <pthread.h>
#include <stddef.h>
#include <stdint.h>

/* Bump on ANY change to the hot loop, the accounting, or the permutation:
 * the manifest records it and a run is comparable only within one value. */
#define HB_PRESS_GEN_VERSION "hb_press/1"

/* The chunk is the accounting AND fencing granularity: one local mfence per
 * chunk, one deadline check per chunk, one publish per chunk. It is a
 * CONSTANT, not an option -- two runs at different chunk sizes are two
 * different burst shapes at the same nominal rate (the lesson the
 * home_interference wave-granularity trap left). Frozen after Phase 1 and
 * written to the manifest. */
#define HB_PRESS_CHUNK 64u

#define HB_PRESS_MAX_PAIRS 32

typedef struct hb_press hb_press_t;

typedef struct {
    int       npairs;
    int       cpu_s0[HB_PRESS_MAX_PAIRS];   /* home-socket writer of pair i  */
    int       cpu_s1[HB_PRESS_MAX_PAIRS];   /* far-socket writer of pair i   */
    void    **shard_virt;                   /* npairs * shard_lines entries  */
    uint64_t *shard_phys;
    size_t    shard_lines;                  /* lines per PAIR                */
    uint64_t  seed;                         /* run seed; per-worker streams
                                             * are derived from it           */
    const char *topology_id;                /* frozen name for the manifest  */
} hb_press_cfg_t;

/* Per-window results, summed at park time. */
typedef struct {
    uint64_t s0_completed_writes;
    uint64_t s1_completed_writes;
    uint64_t elapsed_ns;
    int      alive_workers;      /* published progress in this window        */
    int      nworkers;
    double   attempt_mops;
    double   pace_err;           /* |achieved - target| / target, or 0       */
} hb_press_counts_t;

/* Spawn 2*npairs workers, pin+ramp each, and leave them PARKED. Returns NULL
 * on a bad config, a pin failure, or a platform whose 64-bit atomics are not
 * lock free (that is a hard refusal: a locked fallback would change the
 * opcode the experiment is about). */
hb_press_t *hb_press_start(const hb_press_cfg_t *cfg);

/* Open the shutter on a window of @ms milliseconds at @target_attempt_mops
 * (0 = parked, so the workers stay asleep and the window is a matched solo;
 * < 0 = unpaced) and RETURN IMMEDIATELY. The caller runs its probe inside the
 * window and then calls hb_press_join().
 *
 * Release/join are separate for one reason: the probe has to be sampled WHILE
 * the pressure runs, and a blocking window would force the probe onto another
 * thread, which would then be a second uncontrolled actor in the cell.
 * Returns 0, or -1 on a bad argument. */
int hb_press_release(hb_press_t *p, double ms, double target_attempt_mops);

/* Wait out the window opened by hb_press_release() and collect its
 * accounting. Returns 0, or -1 if a worker failed to park -- the run must
 * then be abandoned, because a leaked writer poisons every later window. */
int hb_press_join(hb_press_t *p, hb_press_counts_t *out);

/* release + join, for callers with nothing to do inside the window
 * (Phase 1's pressure-only calibration). */
int hb_press_window(hb_press_t *p, double ms, double target_attempt_mops,
                    hb_press_counts_t *out);

/* Point the pool at a DIFFERENT shard array, without tearing the workers
 * down. Only legal between windows, when every worker is parked -- a worker
 * copies its shard pointer at wake and never re-reads it, so a rebind while
 * one is running would be a data race on the thing being measured.
 *
 * It exists because the same/diff arms differ ONLY in which CHA the pressure
 * lines home to, and re-spawning the pool per arm would either double the
 * threads pinned to each pressure core (the parked half spinning on the
 * generation counter and stealing half the cycles) or re-ramp every core in
 * the middle of a matched pair. Returns 0, or -1 if a worker is not parked.
 */
int hb_press_rebind(hb_press_t *p, void **shard_virt, uint64_t *shard_phys,
                    size_t shard_lines);

/* Park and join everything. NULL-safe. */
void hb_press_stop(hb_press_t *p);

/* ---- the G_NO_SYNC / G_ATTEMPT evidence --------------------------------- */

/* 1 iff every structural precondition of the no-sync contract holds for the
 * live pool: pairwise-disjoint shards, S0 and S1 of a pair on DIFFERENT
 * packages, distinct permutation streams per worker, and lock-free atomics.
 * @why (may be NULL) receives the first violation. Evaluated once at start
 * and again at stop, because a caller that reshuffles pools between cells
 * could break it halfway. */
int hb_press_contract_ok(const hb_press_t *p, char *why, size_t n);

/* The permutation a worker walks, exposed so tests/unit can prove it is a
 * FULL CYCLE over [0, n) -- a permutation that revisits a subset would make
 * a shard smaller than it is recorded to be, and the turnover rate would be
 * attributed to the wrong footprint. Returns the k-th index of the stream. */
size_t hb_press_perm_at(uint64_t stream_seed, size_t n, size_t k);

#endif /* __HB_PRESS_H__ */
