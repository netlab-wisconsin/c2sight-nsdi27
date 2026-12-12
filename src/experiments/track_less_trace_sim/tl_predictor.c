/* tl_predictor.c — the `hash_counter` admission predictor of ds
 * 2026-09-08-track-less-trace-sim s3.4.  A tagless, seeded hash table of
 * saturating counters: one bump per line_access, admit once the counter is
 * strictly above the promotion threshold.  The absence of tags means hash
 * collisions merge unrelated lines -- that is part of the algorithm, not a
 * bug, so nothing here tries to detect or repair one.
 *
 * Epoch reset (ds s3.4 "every predictor_epoch_cycles clear the counters") is
 * done on demand: each entry carries the epoch number it was last written in,
 * and an entry stamped with an older epoch reads as 0.  This is equivalent to
 * sweeping the table on every boundary, but generates no events while the
 * simulator is idle.  A touch that lands exactly on a boundary tick resets
 * first and is then counted in the new epoch.
 *
 * The splitmix64 below is bit-identical to `tl_splitmix64` in tl_addr.c; it is
 * duplicated as a static so this module links without tl_addr.c and its
 * platform dependencies (-lnuma, plat_pmon_cha).  Keep the two in step. */
#include <stdlib.h>
#include <string.h>
#include "tl_predictor.h"

static uint64_t splitmix64(uint64_t x)
{
    x += 0x9E3779B97F4A7C15ULL;
    x = (x ^ (x >> 30)) * 0xBF58476D1CE4E5B9ULL;
    x = (x ^ (x >> 27)) * 0x94D049BB133111EBULL;
    return x ^ (x >> 31);
}

int tl_predictor_init(tl_predictor_t *p, uint32_t entries, uint32_t threshold,
                      uint32_t counter_max, uint64_t seed, tl_tick_t epoch_ticks)
{
    if (!p) return -1;
    /* memset first, before any validation: the plan's callers hand init an
     * UNINITIALISED tl_predictor_t, so nothing here may read p's old contents.
     * The corollary is that re-initialising a live predictor leaks its two
     * tables -- call tl_predictor_free() first. */
    memset(p, 0, sizeof(*p));

    /* What is validated here is arithmetic, not policy.
     *  - entries must be a non-zero power of two, because ds s3.4 indexes with
     *    a mask (`& (entries - 1)`), not a modulo.
     *  - counter_max must fit the one-byte counter, or the saturating
     *    increment wraps: with counter_max = 300, `count < counter_max` is
     *    still true at 255 and the next bump rolls the counter to 0.
     * A degenerate but well-defined configuration is NOT rejected:
     * promotion_threshold >= counter_max simply means "this table never
     * admits", which is what ds s3.4's formula says and which is the natural
     * control arm of a --promotion-threshold sweep.  Both values reach the
     * manifest (plan Task 14), so a run that admitted nothing is visible
     * there; refusing it here would instead abort a legal sweep point. */
    if (entries == 0 || (entries & (entries - 1)) != 0) return -1;
    if (counter_max == 0 || counter_max > 255) return -1;

    p->count       = calloc(entries, sizeof(*p->count));
    p->epoch_stamp = calloc(entries, sizeof(*p->epoch_stamp));
    if (!p->count || !p->epoch_stamp) { tl_predictor_free(p); return -1; }

    p->entries             = entries;
    p->promotion_threshold = threshold;
    p->counter_max         = counter_max;
    p->seed                = seed;
    p->epoch_ticks         = epoch_ticks;
    return 0;
}

void tl_predictor_free(tl_predictor_t *p)
{
    if (!p) return;
    free(p->count);
    free(p->epoch_stamp);
    p->count = NULL;
    p->epoch_stamp = NULL;
    p->entries = 0;
}

int tl_predictor_touch(tl_predictor_t *p, uint64_t line_address, tl_tick_t now)
{
    if (!p || !p->count) return 0;

    uint32_t i = (uint32_t)(splitmix64((line_address >> 6) ^ p->seed) & (uint64_t)(p->entries - 1));
    uint64_t ep = p->epoch_ticks ? (uint64_t)(now / p->epoch_ticks) : 0;

    if (p->epoch_stamp[i] != ep) {
        /* Count a reset only when it actually discarded history; a first touch
         * in a late epoch is not evidence that an epoch cleared anything. */
        if (p->count[i] != 0) p->resets_observed++;
        p->count[i] = 0;
        p->epoch_stamp[i] = ep;
    }

    if (p->count[i] < p->counter_max) p->count[i]++;
    p->lookups++;

    int admit = (uint32_t)p->count[i] > p->promotion_threshold;
    if (admit) p->admits++;
    return admit;
}
