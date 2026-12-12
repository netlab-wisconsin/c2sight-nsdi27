/* tl_tick.c — the tick arithmetic, plus the one definition of every name
 * table declared in tl_types.h. */
#include <math.h>
#include "tl_tick.h"

const char *const tl_opcode_name[TL_OPC_N] = {
    "RdCurr", "RdShared", "RdOwn", "RdOwnNoData", "WOWrInv", "WOWrInvF", "ItoMWr",
    "CleanEvict", "CleanEvictNoData", "DirtyEvict", "SfRecall", "LlcWb" };
const char *const tl_policy_name[3] = { "nc", "c", "mix" };
const char *const tl_sock_name[TL_SOCK_N] = { "LS", "RS" };
const char *const tl_round_name[3] = { "nearest", "up", "down" };

static tl_tick_t round_ticks(double t, tl_round_t how)
{
    if (t <= 0.0) return 0;
    switch (how) {
    case TL_ROUND_UP:   return (tl_tick_t)ceil(t);
    case TL_ROUND_DOWN: return (tl_tick_t)floor(t);
    default:            return (tl_tick_t)floor(t + 0.5);
    }
}

tl_tick_t tl_ns_to_ticks(double ns, tl_round_t how)
{
    /* ns * 2.4e9 * 1024 / 1e9 = ns * 2457.6 ; exact in double for our range */
    return round_ticks(ns * ((double)TL_UNCORE_HZ * (double)TL_TICKS_PER_CYCLE / 1e9), how);
}

double tl_ticks_to_ns(tl_tick_t t)
{
    return (double)t * 1e9 / ((double)TL_UNCORE_HZ * (double)TL_TICKS_PER_CYCLE);
}

tl_tick_t tl_cycles_to_ticks(double cycles, uint64_t src_hz, tl_round_t how)
{
    if (src_hz == 0) return 0;
    return tl_ns_to_ticks(cycles * 1e9 / (double)src_hz, how);
}

tl_tick_t tl_ceil_to_cycle(tl_tick_t t)
{
    return (t + TL_TICKS_PER_CYCLE - 1) / TL_TICKS_PER_CYCLE * TL_TICKS_PER_CYCLE;
}

tl_tick_t tl_issue_tick(tl_tick_t t0, uint64_t idx, uint64_t rate_num, uint64_t rate_den)
{
    unsigned __int128 n = (unsigned __int128)idx * TL_UNCORE_HZ;
    n *= TL_TICKS_PER_CYCLE;
    n *= rate_den;
    return t0 + (tl_tick_t)(n / rate_num);
}
