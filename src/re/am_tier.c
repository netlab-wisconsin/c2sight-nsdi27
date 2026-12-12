/* src/re/am_tier.c — see am_tier.h. Pure integer arithmetic, no I/O. */
#include "am_tier.h"

static const char *NAMES[TIER_N] = { "priv", "llc", "dram" };

const char *am_tier_name(int tier)
{
    return (tier >= 0 && tier < TIER_N) ? NAMES[tier] : "?";
}

void am_tier_cuts(uint64_t hot, uint64_t llc, uint64_t cold,
                  uint64_t *cut_lo, uint64_t *cut_hi)
{
    if (cut_lo) *cut_lo = (hot + llc)  / 2;
    if (cut_hi) *cut_hi = (llc + cold) / 2;
}

/* The +10 / -20 ns margins are the ones set-nail's ruler_measure() has used
 * since 2026-08-21; they are kept identical so the two modes accept and
 * reject exactly the same victims. */
int am_ruler_ok(uint64_t hot, uint64_t llc, uint64_t cold)
{
    return llc > hot + 10 && cold > 20 && llc < cold - 20;
}

int am_tier_of(uint64_t lat_ns, uint64_t cut_lo, uint64_t cut_hi)
{
    if (lat_ns < cut_lo) return TIER_PRIV;
    if (lat_ns < cut_hi) return TIER_LLC;
    return TIER_DRAM;
}
