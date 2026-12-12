/**
 * File: src/experiments/osb_upi_bwlat/ou_press.h
 * Author: Peichen Guo (harness scaffolded with Claude)
 * Email: pguo36@wisc.edu
 * Description:
 *   THE UPI PRESSURE ACTOR: a PEER-MEMORY COLD READ, one shot per line, in a
 *   chosen REQUEST direction. ds 2026-08-28-osb-upi-bwlat-ds.zh.md section
 *   3.2 (rewritten 2026-08-29; the clean-E cache-to-cache forward this file
 *   used to implement is a retired traffic class).
 *
 *     fwd   S1 readers cold-load S0-homed memory.
 *           request/header S1 Tx -> S0 Rx; returned data S0 Tx -> S1 Rx.
 *     rev   S0 readers cold-load S1-homed memory.
 *           request/header S0 Tx -> S1 Rx; returned data S1 Tx -> S0 Rx.
 *
 *   `fwd`/`rev` NAME THE REQUEST DIRECTION, NOT THE PAYLOAD. The 64 B response
 *   travels the OTHER way, so the two have separate counter-socket mappings
 *   and ou_pmon.h keeps them in three helpers that cannot be confused.
 *
 *   WHY NOT THE CLEAN-E FORWARD THIS FILE USED TO DO. Its whole claim was
 *   "the pressure comes out of a cache, so it does not queue the memory
 *   controller the probe's directory lives behind". That claim is false: when
 *   a line becomes remotely held the home must UPDATE the in-memory
 *   directory, and a directory update is a read-modify-write, so every
 *   forward left read+write CAS on the home side's iMC anyway. With the one
 *   advantage gone, what remained was a traffic class far too slow to reach
 *   an interesting link load. The cold read reaches 87-92 GiB/s with 16
 *   readers where the forward reached about a tenth of that.
 *
 *   WHAT THE SWAP COSTS, WRITTEN DOWN RATHER THAN HIDDEN. A peer-memory read
 *   loads the TARGET socket's iMC by construction, and for `rev` that target
 *   is S1 -- the socket whose DRAM holds the probe's directory. So this actor
 *   CANNOT separate UPI queueing from memory-controller queueing, and the
 *   HitMe control does not rescue it either: the HitMe arm never reads the
 *   directory, so a busy S1 iMC makes the GDir arm pay and the HitMe arm not,
 *   which looks exactly like OSB backoff. `p_osb` is the only discriminator
 *   -- pure iMC queueing does not move an OSB counter. ds section 3.2 carries
 *   the two-row verdict table and section 6 carries H5'.
 *
 *   "COLD", PRECISELY. Per micro-window, with the counters FROZEN: CLFLUSH
 *   every armed pool line, MFENCE, reset every reader's cursor, then consume
 *   the warm-up prefix -- still frozen. The counted slice reads only the
 *   UNTOUCHED SUFFIX. A warm-up line re-read in the counted slice would be a
 *   local cache hit generating no link traffic at all, so the achieved rate
 *   would collapse mid-window while the actor still reported "running". A
 *   reader that reaches the end of its shard sets `exhausted` -- a G_DATA
 *   failure, not a silent taper.
 *
 *   NO HOLDER. This actor builds no cache state, so there is no holder role
 *   and no line_state call. Each reader owns a round-robin shard of the pool
 *   and uses the SAME shard and permutation in REARM and in COUNTED, which is
 *   what makes "flushed by me, then read once by me" true per core.
 *
 *   ONE SHUTTER FOR BOTH DIRECTIONS. bidir arms two groups but they share ONE
 *   phase word and one deadline, so both start and stop inside the same
 *   counted slice. Two independent barriers would let one direction run past
 *   the other and the "symmetric rung" would be nothing of the kind.
 *
 *   THE PURE HALF -- the FSM, the shard partition, the walk permutation and
 *   the pacing arithmetic -- is testable with no root, no NUMA node and no
 *   second socket, and tests/unit/ou_press_test.c drives all of it.
 */

#ifndef __OU_PRESS_H__
#define __OU_PRESS_H__

#include <stddef.h>
#include <stdint.h>

#include "ou_plan.h"

/* 32, not 16: the default is 16 readers per direction and ds section 4's
 * Phase 1 sweeps the reader count up to 24. A cap below the axis being swept
 * turns a calibration point into a parse error. */
#define OU_PRESS_MAX_CORES 32

/* Ops issued between two clock reads, in BOTH the paced and the unpaced
 * loops. See the note above reader_counted() in ou_press.c: a per-op
 * timestamp costs more than the op and clamped every fractional rung of the
 * 2026-08-28 campaign to one achieved rate. 16 drops that overhead by the
 * same factor while keeping the burst far shorter than one micro-window. */
#define OU_PRESS_BURST 16
/* OU_PG_FWD / OU_PG_REV / OU_PG_N are the shared group index, in ou_plan.h. */

/* ---- the state machine (ds section 3.4) --------------------------------- */
/*
 *   PARKED -> REARM -> READY -> WARMUP -> READY -> COUNTED -> DONE -> PARKED
 *
 * Every illegal transition is a hard fail, and the one that matters most is
 * COUNTED -> REARM: rearming inside a counted slice would re-flush the pool
 * WITH THE SHUTTER OPEN, so the window would contain a burst of CLFLUSH
 * traffic that the pressure-only bracket does not, and the subtraction would
 * be against a different machine.
 */
typedef enum { OU_PS_PARKED = 0, OU_PS_REARM, OU_PS_READY, OU_PS_WARMUP,
               OU_PS_COUNTED, OU_PS_DONE, OU_PS_N } ou_press_state_t;

const char *ou_press_state_name(ou_press_state_t s);

/* 1 iff @to may follow @from. PURE. */
int ou_press_fsm_ok(ou_press_state_t from, ou_press_state_t to);

/* ---- the pure placement / pacing arithmetic ---------------------------- */

/* Which reader slot owns pool line @k when there are @ncores of them.
 * ROUND ROBIN, not blocked: a blocked partition would put one contiguous
 * physical run on each core, and contiguous runs share DRAM pages and iMC
 * channel patterns. Returns -1 on a bad argument. */
int ou_press_shard_of(size_t k, int ncores);

/* A FULL-CYCLE permutation of [0, n): i -> (a*i + b) mod n with gcd(a, n) = 1,
 * @a and @b derived from @seed. `Full cycle' is the property that matters --
 * every line is visited EXACTLY ONCE, which is what makes "one shot" true --
 * and any prefix is scattered, which is what stops a hardware prefetcher (and
 * the DRAM row buffer) from turning a random walk into a sequential one.
 * Returns the index, or 0 when n == 0. PURE. */
size_t ou_press_perm_at(size_t i, size_t n, uint64_t seed);

/* The per-reader inter-op period, in TSC ticks, for rung @frac of a frozen
 * @ceiling_ops_s split over @nreader cores. Returns 0 for `unpaced` (the
 * reader loop then takes no delay branch at all) and for any argument that
 * cannot produce a rate. PURE. */
uint64_t ou_press_period_ticks(double frac, double ceiling_ops_s,
                               int nreader, double tsc_per_ns);

/* ---- the actor ---------------------------------------------------------- */

typedef struct {
    int       enabled;          /* 0 = this direction is not armed          */
    int       nreader;          /* cold-read cores; there is no holder role */
    int       reader_cpu[OU_PRESS_MAX_CORES];
    void    **lines;            /* the pool; CALLER-OWNED, must outlive us  */
    size_t    n;
} ou_press_grp_cfg_t;

typedef struct {
    ou_press_grp_cfg_t g[OU_PG_N];
    uint64_t  seed;
    int       pin_freq;         /* 1 = plat_cpu_pin_and_ramp each worker    */
} ou_press_cfg_t;

typedef struct ou_press ou_press_t;

ou_press_t *ou_press_open(const ou_press_cfg_t *cfg);
void        ou_press_close(ou_press_t *p);

/* PARKED -> REARM -> READY -> WARMUP -> READY.
 * CLFLUSHes every armed pool from the reader that owns each shard, MFENCEs,
 * and resets that reader's cursor to 0; then runs @warmup_ops per reader so
 * the counted slice does not start on a cold pipeline. BOTH run with the
 * shutter CLOSED -- that is the caller's responsibility and the reason rearm
 * is a separate call from start. The warm-up ADVANCES the cursor, so the
 * counted slice reads only lines no one has touched since the flush.
 * Returns 0, or -1. */
int ou_press_rearm(ou_press_t *p, uint64_t warmup_ops);

/* READY -> COUNTED. Releases the readers of every group @run selects, for
 * @dur_ns, and RETURNS IMMEDIATELY so the caller can drive its probe inside
 * the same window. All three arrays are indexed by OU_PG_*.
 *
 * @run IS SEPARATE FROM @frac, AND THAT SEPARATION IS LOAD-BEARING. `unpaced`
 * is spelled frac < 0 and means "no delay branch at all", so a pacing period
 * of ZERO already means flat out. If "this direction is parked" were also
 * spelled frac == 0 it would compute the same zero period and the parked
 * direction would run at FULL RATE -- which is exactly what happened on the
 * first hardware smoke (2026-08-28): a `fwd` cell drove `rev` just as hard,
 * and G_PRESS_DIR was the gate that caught it.
 *
 * Returns 0, or -1 on a bad state. */
int ou_press_start(ou_press_t *p, const int *run, const double *frac,
                   const double *ceiling_ops_s, uint64_t dur_ns);

typedef struct {
    uint64_t completed[OU_PG_N];      /* reader loads that retired          */
    uint64_t cursor_begin[OU_PG_N];   /* first slice index used             */
    uint64_t cursor_end[OU_PG_N];     /* one past the last                  */
    int      exhausted[OU_PG_N];      /* readers that ran out of lines      */
    uint64_t span_ns;                 /* first release -> last stop         */
    uint64_t barrier_wait_ns;         /* worst worker's wait to be released */
    uint64_t flushed_lines[OU_PG_N];  /* lines the rearm actually flushed   */
} ou_press_res_t;

/* Spin until every worker has acknowledged the current phase. Exported
 * because ou_press_wait() is not the only place a caller may need it. */
void ou_press_join(ou_press_t *p);

/* COUNTED -> DONE -> PARKED. Blocks until every reader has stopped.
 * Returns 0, or -1 on timeout (the workers are then left parked anyway). */
int ou_press_wait(ou_press_t *p, ou_press_res_t *out);

/* The current state, for the caller's own assertion and the manifest. */
ou_press_state_t ou_press_state(const ou_press_t *p);

/* 1 iff at least one direction is armed. A fully parked ou_press_t is legal
 * and does nothing -- that is what the `off` arm and the `parked` rung are. */
int ou_press_armed(const ou_press_t *p);

#endif /* __OU_PRESS_H__ */
