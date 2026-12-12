/**
 * File: include/platform/plat_pace.h
 * Author: Peichen Guo (harness scaffolded with Claude)
 * Email: pguo36@wisc.edu
 * Description:
 *   L0. THE ISSUE-PACED TOKEN BUCKET, and nothing else.
 *
 *   Lifted, unchanged in shape, from src/experiments/cha_imc_bottleneck/
 *   gd_press.c:262, :276-292 and :509-525, where it was the read pressure
 *   pool's private pacer. It moved down here when a SECOND pressure actor
 *   (src/experiments/dram_rw_bwlat/rw_pressure.c, the full-line NT-store
 *   pool) needed the identical arithmetic. A second hand-written copy of a
 *   fixed-point deadline bucket is how two experiments' x axes drift apart
 *   without either one reporting a fault.
 *
 *   ISSUE-PACED, NOT WAVE-PACED. The token is a few lines and the deadline is
 *   per worker, so the offered load is smooth at the microsecond scale. A
 *   wave pacer -- sleep, then burst chunk_bytes x nworkers -- invalidates a
 *   small victim ring whole and then leaves it alone, so the victim's p50
 *   never sees the conflict. That trap is on record on this rig.
 *
 *   DEBT IS REBASED, NOT BANKED. A bucket that banks debt answers a stall
 *   with a catch-up burst, which is the wave pacer it was built to avoid.
 *   Past exactly one token of lateness the epoch is moved forward and the
 *   missed bytes are simply lost -- the achieved rate then reads BELOW target
 *   and G_RATE says so, which is the honest outcome.
 *
 *   ROUNDING HAPPENS ONCE. plat_pace_token_q16() converts a bytes/s target
 *   into a q16 tick count exactly once; everything after that is integer
 *   accumulation, so a long window does not accumulate float drift.
 *
 *   THIS FILE IS ADDITIVE. gd_press.c and rswb_worker.c still carry their own
 *   copies on purpose: converting them is a separate change with its own
 *   verification, because they are compiled into the FROZEN dram_bwlat and
 *   rsf_ws_bwlat campaign binaries and their achieved GB/s IS a published x
 *   axis.
 */

#ifndef PLAT_PACE_H
#define PLAT_PACE_H

#include <stdint.h>
#include <immintrin.h>

/* Fixed-point fraction bits of the tick accumulator. */
#define PLAT_PACE_QBITS 16

/* Clamp for the q16 token, well clear of overflow when a long window
 * accumulates it. A rate slow enough to hit this is a config error, not a
 * measurement. */
#define PLAT_PACE_TOK_Q_MAX (UINT64_MAX >> 20)

/**
 * plat_pace_token_q16 - the q16 TSC ticks one token should occupy.
 *
 * @target_bps:     bytes/s for the WHOLE pool.
 *                    <  0  -> 0, meaning UNPACED
 *                    == 0  -> 0. The CALLER must refuse this by name in any
 *                             traffic mode: a silently-zero rate produces a
 *                             window with no traffic AND no busy core, which
 *                             is an idle-neighbour turbo artifact wearing a
 *                             measurement's clothes. "No traffic" is BALLAST.
 * @nworker:        workers sharing @target_bps. Each gets an equal share.
 * @bytes_per_op:   bytes one op moves (64 for a cache line).
 * @ops_per_token:  ops issued back to back per token.
 * @tsc_per_ns:     host_timer_tsc_per_ns(). <= 0 -> 0, because pacing against
 *                  an uncalibrated clock would scale every rung's x by an
 *                  unknown factor with nothing reporting it.
 *
 * Returns the q16 token, clamped to [1, PLAT_PACE_TOK_Q_MAX] when paced, or 0
 * for unpaced / refused input. PURE.
 */
uint64_t plat_pace_token_q16(double target_bps, int nworker,
                             long bytes_per_op, long ops_per_token,
                             double tsc_per_ns);

typedef struct {
    uint64_t base;    /* TSC epoch of this window                            */
    uint64_t off_q;   /* q16 ticks after @base that the next token is due    */
    uint64_t tok_q;   /* q16 ticks per token; 0 = unpaced                    */
    uint64_t lag;     /* debt allowance = exactly one token, in whole ticks  */
} plat_pace_t;

static inline void plat_pace_init(plat_pace_t *p, uint64_t tok_q16)
{
    p->tok_q = tok_q16;
    p->lag   = tok_q16 >> PLAT_PACE_QBITS;
    p->base  = __rdtsc();
    p->off_q = 0;
}

/**
 * plat_pace_wait - wait out one token.
 *
 * @go: the conductor's run flag. The spin leaves the instant it drops: this
 *      is the one place a worker can sit for a whole token period, and a pool
 *      teardown only waits a few seconds for the join.
 *
 * Returns 0 normally, 1 when @go dropped during the wait -- the caller must
 * then leave the window immediately.
 */
static inline int plat_pace_wait(plat_pace_t *p, const volatile uint64_t *go)
{
    if (!p->tok_q) return 0;

    p->off_q += p->tok_q;
    uint64_t due = p->base + (p->off_q >> PLAT_PACE_QBITS);
    uint64_t now = __rdtsc();

    /* More than one token late: rebase instead of banking the debt. */
    if (now > due + p->lag) {
        p->base = now - (p->off_q >> PLAT_PACE_QBITS);
        return 0;
    }
    while (now < due) {
        if (!*go) return 1;
        _mm_pause();
        now = __rdtsc();
    }
    return 0;
}

#endif /* PLAT_PACE_H */
