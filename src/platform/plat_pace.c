/**
 * File: src/platform/plat_pace.c
 * Author: Peichen Guo (harness scaffolded with Claude)
 * Email: pguo36@wisc.edu
 * Description:
 *   The one rounding step of the L0 issue pacer. See include/platform/plat_pace.h
 *   for why it lives here and why gd_press.c still carries its own copy.
 *
 *   PURE. The hot path (plat_pace_init / plat_pace_wait) is inline in the
 *   header; only this conversion needs floating point, and it runs once per
 *   window rather than once per token.
 */

#include "platform/plat_pace.h"

#include <math.h>

uint64_t plat_pace_token_q16(double target_bps, int nworker,
                             long bytes_per_op, long ops_per_token,
                             double tsc_per_ns)
{
    /* Unpaced, refused, or nonsense: 0 reads as "no deadline" in
     * plat_pace_wait(), which is exactly right for the unpaced case and is
     * what the caller must have already refused for the zero case. */
    if (!(target_bps > 0.0) || !isfinite(target_bps)) return 0;
    if (nworker <= 0 || bytes_per_op <= 0 || ops_per_token <= 0) return 0;
    if (!(tsc_per_ns > 0.0) || !isfinite(tsc_per_ns)) return 0;

    double per_worker_bps = target_bps / (double)nworker;
    if (!(per_worker_bps > 0.0)) return 0;

    /* TSC ticks one op should occupy on one worker. */
    double ticks_per_op = tsc_per_ns * 1e9 * (double)bytes_per_op / per_worker_bps;
    if (!isfinite(ticks_per_op)) return PLAT_PACE_TOK_Q_MAX;

    double q = ticks_per_op * (double)ops_per_token * (double)(1u << PLAT_PACE_QBITS);
    if (!isfinite(q)) return PLAT_PACE_TOK_Q_MAX;

    /* A token of zero ticks would read as UNPACED in plat_pace_wait(), which
     * turns the fastest requested rung into no rung at all. Clamp up. */
    if (q < 1.0) q = 1.0;
    if (q > (double)PLAT_PACE_TOK_Q_MAX) q = (double)PLAT_PACE_TOK_Q_MAX;
    return (uint64_t)q;
}
