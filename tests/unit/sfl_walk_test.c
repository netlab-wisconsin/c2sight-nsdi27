/* tests/unit/sfl_walk_test.c — the pressure-mode names and the blocked-walk
 * arithmetic behind --pressure-mode / --pressure-block.
 *
 * No root, no FPGA, no threads: everything under test is pure integer
 * arithmetic on (W, block) pairs plus a name table. The walk loops themselves
 * live in the probe's worker and are not testable here — they spin on a
 * control block another thread writes.
 */
#include <assert.h>
#include <stdio.h>
#include <string.h>
#include <stdint.h>
#include "../../src/experiments/sf_cliff_two_sided/sfl_walk.h"

int main(void)
{
    /* ---- names round-trip, and an unknown string REFUSES ---------------- */
    for (int m = 0; m < SFL_WALK_NMODES; m++) {
        const char *n = sfl_walk_mode_name(m);
        assert(n && *n && strcmp(n, "?") != 0);
        assert(sfl_walk_mode_parse(n) == m);
    }
    assert(sfl_walk_mode_parse("read") == SFL_WALK_READ);
    assert(sfl_walk_mode_parse("demote") == SFL_WALK_DEMOTE);
    assert(sfl_walk_mode_parse("block_cycle") == SFL_WALK_BLOCK_CYCLE);
    assert(sfl_walk_mode_parse("nta") == SFL_WALK_NTA);
    /* A typo must not fall back to the legacy stream: that would report a
     * number for an experiment nobody ran. */
    assert(sfl_walk_mode_parse("demoted") == -1);
    assert(sfl_walk_mode_parse("") == -1);
    assert(sfl_walk_mode_parse(NULL) == -1);
    assert(strcmp(sfl_walk_mode_name(-1), "?") == 0);
    assert(strcmp(sfl_walk_mode_name(SFL_WALK_NMODES), "?") == 0);

    /* Only the two blocked walks consume --pressure-block. */
    assert(sfl_walk_mode_is_blocked(SFL_WALK_DEMOTE) == 1);
    assert(sfl_walk_mode_is_blocked(SFL_WALK_BLOCK_CYCLE) == 1);
    assert(sfl_walk_mode_is_blocked(SFL_WALK_READ) == 0);
    assert(sfl_walk_mode_is_blocked(SFL_WALK_NTA) == 0);
    assert(sfl_walk_mode_is_blocked(-1) == 0);

    /* ---- block count: exact division and the ragged tail ---------------- */
    assert(sfl_walk_nblocks(4u << 20, 1u << 20) == 4);       /* 4 MiB / 1 MiB */
    assert(sfl_walk_nblocks(3u << 20, 1u << 20) == 3);
    assert(sfl_walk_nblocks((3u << 20) + 64, 1u << 20) == 4); /* ragged tail  */
    /* W under one block is still ONE (short) block — otherwise every rung
     * below --pressure-block would walk nothing and read as zero pressure. */
    assert(sfl_walk_nblocks(64, 1u << 20) == 1);
    assert(sfl_walk_nblocks(1u << 20, 1u << 20) == 1);
    /* Degenerate inputs return 0 rather than dividing by zero. */
    assert(sfl_walk_nblocks(4u << 20, 0) == 0);
    assert(sfl_walk_nblocks(0, 1u << 20) == 0);
    assert(sfl_walk_nblocks(0, 0) == 0);

    /* ---- block ranges tile W exactly, last one truncated ---------------- */
    uint64_t off = 0xdead, len = 0xbeef;
    assert(sfl_walk_block_range(4u << 20, 1u << 20, 0, &off, &len) == 0);
    assert(off == 0 && len == (1u << 20));
    assert(sfl_walk_block_range(4u << 20, 1u << 20, 3, &off, &len) == 0);
    assert(off == 3u * (1u << 20) && len == (1u << 20));
    /* one block past the end refuses */
    assert(sfl_walk_block_range(4u << 20, 1u << 20, 4, &off, &len) == -1);
    /* ragged tail: last block carries only the remainder */
    assert(sfl_walk_block_range((3u << 20) + 64, 1u << 20, 3, &off, &len) == 0);
    assert(off == 3u * (1u << 20) && len == 64);
    /* W below one block degenerates to one short block */
    assert(sfl_walk_block_range(64, 1u << 20, 0, &off, &len) == 0);
    assert(off == 0 && len == 64);
    /* block_bytes == 0 refuses instead of dividing */
    assert(sfl_walk_block_range(4u << 20, 0, 0, &off, &len) == -1);
    /* W == 0 has no blocks at all */
    assert(sfl_walk_block_range(0, 1u << 20, 0, &off, &len) == -1);
    /* NULL out-params are a caller error, not a crash */
    assert(sfl_walk_block_range(4u << 20, 1u << 20, 0, NULL, &len) == -1);
    assert(sfl_walk_block_range(4u << 20, 1u << 20, 0, &off, NULL) == -1);

    /* The ranges must TILE W with no gap and no overlap — a gap would leave
     * part of the working set untouched and silently shrink the pressure
     * footprint the x axis claims. */
    for (uint64_t w = 64; w <= (5u << 20); w += 64 * 1021) {
        const uint64_t blk = 1u << 20;
        uint64_t nb = sfl_walk_nblocks(w, blk), cursor = 0;
        assert(nb > 0);
        for (uint64_t b = 0; b < nb; b++) {
            assert(sfl_walk_block_range(w, blk, b, &off, &len) == 0);
            assert(off == cursor);
            assert(len > 0 && off + len <= w);
            cursor = off + len;
        }
        assert(cursor == w);
        assert(sfl_walk_block_range(w, blk, nb, &off, &len) == -1);
    }

    printf("sfl_walk_test: ALL PASS\n");
    return 0;
}
