/**
 * File: src/experiments/sf_cliff_two_sided/sfl_walk.c
 * Author: Peichen Guo
 * Description:
 *   The pure half of the pressure walk: mode names, and the block tiling the
 *   blocked modes step through. See sfl_walk.h for what each mode bets on.
 *
 *   Nothing here touches memory, threads or the device — that is the point.
 *   The tiling is the part with an off-by-one to get wrong (a dropped tail
 *   block silently shrinks the pressure footprint the MB/CHA axis claims),
 *   so it is separated out and pinned by tests/unit/sfl_walk_test.c.
 */
#include <string.h>

#include "sfl_walk.h"

/* Indexed by enum sfl_walk_mode. These strings are the CSV's pressure_mode
 * values and the --pressure-mode arguments; renaming one breaks every
 * already-collected run's analysis. */
static const char *const SFL_WALK_NAMES[] = {
    "read",         /* SFL_WALK_READ        */
    "demote",       /* SFL_WALK_DEMOTE      */
    "block_cycle",  /* SFL_WALK_BLOCK_CYCLE */
    "nta",          /* SFL_WALK_NTA         */
};

_Static_assert(sizeof(SFL_WALK_NAMES) / sizeof(SFL_WALK_NAMES[0])
                   == (size_t)SFL_WALK_NMODES,
               "sfl_walk mode added without a name");

int sfl_walk_mode_parse(const char *s)
{
    if (!s || !*s) return -1;
    for (int m = 0; m < SFL_WALK_NMODES; m++)
        if (strcmp(s, SFL_WALK_NAMES[m]) == 0) return m;
    return -1;
}

const char *sfl_walk_mode_name(int mode)
{
    if (mode < 0 || mode >= SFL_WALK_NMODES) return "?";
    return SFL_WALK_NAMES[mode];
}

int sfl_walk_mode_is_blocked(int mode)
{
    return mode == SFL_WALK_DEMOTE || mode == SFL_WALK_BLOCK_CYCLE;
}

uint64_t sfl_walk_nblocks(uint64_t w_bytes, uint64_t block_bytes)
{
    if (!w_bytes || !block_bytes) return 0;
    /* Round UP: a W that is not a whole number of blocks still has to walk
     * its tail, else the last (partial) block of every rung goes untouched. */
    return (w_bytes + block_bytes - 1) / block_bytes;
}

int sfl_walk_block_range(uint64_t w_bytes, uint64_t block_bytes,
                         uint64_t b, uint64_t *off, uint64_t *len)
{
    if (!off || !len) return -1;
    uint64_t nb = sfl_walk_nblocks(w_bytes, block_bytes);
    if (!nb || b >= nb) return -1;
    uint64_t o = b * block_bytes;
    uint64_t l = w_bytes - o;          /* o < w_bytes because b < nb */
    if (l > block_bytes) l = block_bytes;
    *off = o;
    *len = l;
    return 0;
}
