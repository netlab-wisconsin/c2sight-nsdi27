/* tests/unit/am_tier_test.c — the evict-dest three-way latency tier.
 *
 * No root, no FPGA: everything under test is integer arithmetic on a victim's
 * own hot/llc/cold ruler. What it pins is where each cut falls and that a
 * disordered ruler is REFUSED, because a tier read off a collapsed ruler is
 * the failure mode that would silently turn "the line went to DRAM" into
 * "the line went to the LLC".
 * Design spec: doc/specs/2026-08-23-sf-evict-destination-ds.zh.md Section 2/5.
 */
#include <assert.h>
#include <stdio.h>
#include <string.h>
#include <stdint.h>
#include "../../src/re/am_tier.h"

int main(void)
{
    /* ---- names are the CSV vocabulary; out of range must not fabricate --- */
    assert(strcmp(am_tier_name(TIER_PRIV), "priv") == 0);
    assert(strcmp(am_tier_name(TIER_LLC),  "llc")  == 0);
    assert(strcmp(am_tier_name(TIER_DRAM), "dram") == 0);
    assert(strcmp(am_tier_name(-1), "?") == 0);
    assert(strcmp(am_tier_name(TIER_N), "?") == 0);

    /* ---- the cuts are midpoints of the MEASURED bands ------------------- */
    uint64_t lo = 0, hi = 0;
    am_tier_cuts(32, 57, 123, &lo, &hi);
    assert(lo == 44);            /* (32+57)/2 */
    assert(hi == 90);            /* (57+123)/2 */
    /* Either output may be dropped. */
    am_tier_cuts(32, 57, 123, NULL, &hi); assert(hi == 90);
    am_tier_cuts(32, 57, 123, &lo, NULL); assert(lo == 44);

    /* ---- classification, including both boundaries ---------------------- */
    assert(am_tier_of(31,  lo, hi) == TIER_PRIV);
    assert(am_tier_of(43,  lo, hi) == TIER_PRIV);
    assert(am_tier_of(44,  lo, hi) == TIER_LLC);   /* cut_lo belongs to llc  */
    assert(am_tier_of(57,  lo, hi) == TIER_LLC);
    assert(am_tier_of(89,  lo, hi) == TIER_LLC);
    assert(am_tier_of(90,  lo, hi) == TIER_DRAM);  /* cut_hi belongs to dram */
    assert(am_tier_of(123, lo, hi) == TIER_DRAM);
    /* A cross-core forward (~100 ns on this die) reads as dram under these
     * cuts. That is a known blind spot, not a bug -- pinned here so a future
     * edit that "fixes" it has to come back and read the spec's Section 10. */
    assert(am_tier_of(100, lo, hi) == TIER_DRAM);

    /* ---- the ruler gate -------------------------------------------------- */
    assert(am_ruler_ok(32, 57, 123));            /* a real measured ruler     */
    /* Prefetchers left ON: the CLFLUSHed cold band collapses to ~36 ns and
     * the three bands stop being separable. This is gate G1. */
    assert(!am_ruler_ok(32, 34, 36));
    assert(!am_ruler_ok(32, 42, 123));           /* llc too close to hot      */
    assert(!am_ruler_ok(32, 57,  70));           /* cold too close to llc     */
    assert(!am_ruler_ok(0, 0, 0));               /* nothing measured          */
    /* Exactly on each margin: llc must be STRICTLY more than hot+10 and
     * STRICTLY less than cold-20. */
    assert(!am_ruler_ok(32, 42, 123) && am_ruler_ok(32, 43, 123));
    assert(!am_ruler_ok(32, 57,  77) && am_ruler_ok(32, 57,  78));

    printf("am_tier_test: OK\n");
    return 0;
}
