/* tests/unit/am_xstruct_test.c — the ED/TD floating-ways arithmetic.
 *
 * No root, no FPGA. What it pins is the chain that turns a measured drop
 * curve into the one number the experiment publishes:
 *
 *     drop curve --am_xs_cross--> N* --am_xs_wdir--> W_dir
 *
 * and W_dir = 39 versus W_dir = 37 IS the verdict (no floating ways versus
 * [Y19]'s two). Both steps are off-by-one hazards that no hardware gate
 * would ever catch.
 * Design spec: doc/specs/2026-08-23-ed-td-floating-ways-ds.zh.md Section 6/8.
 */
#include <assert.h>
#include <math.h>
#include <stdio.h>
#include "../../src/re/am_xstruct.h"

static int close_to(double a, double b) { return fabs(a - b) < 1e-9; }

int main(void)
{
    /* ---- pool sizing: the two halves are disjoint ------------------------ */
    assert(am_xs_pool_need(15, 43) == 58);
    assert(am_xs_pool_need(1, 0) == 1);
    /* Out of range must read as "refuse to start", not as "need nothing
     * extra" -- a 0 that meant "no pool needed" would let a run proceed with
     * victims and pressure lines aliased onto each other. */
    assert(am_xs_pool_need(0, 24) == 0);
    assert(am_xs_pool_need(15, -1) == 0);

    /* ---- probe rotation -------------------------------------------------- */
    assert(am_xs_probe_idx(0, 15) == 0);
    assert(am_xs_probe_idx(14, 15) == 14);
    assert(am_xs_probe_idx(15, 15) == 0);
    assert(am_xs_probe_idx(254, 15) == 254 % 15);
    assert(am_xs_probe_idx(7, 1) == 0);          /* m = 1: always the one     */
    assert(am_xs_probe_idx(0, 0) == -1);
    assert(am_xs_probe_idx(-1, 15) == -1);

    /* ---- the crossing ---------------------------------------------------- */
    /* The H-P prediction at m = 15: flat through 24, then the migration
     * cliff. Crossing lands between 24 and 25. */
    {
        const int    n[] = { 0, 12, 20, 24, 25, 26, 31 };
        const double d[] = { 0.0, 0.0, 0.0, 0.0, 100.0, 100.0, 100.0 };
        double ns = am_xs_cross(n, d, 7, 50.0);
        assert(close_to(ns, 24.5));
        assert(close_to(am_xs_wdir(ns, 15), 38.5));   /* ~39 -> no floating   */
    }
    /* The H-F, F = 2 prediction at m = 15: the same shape two rungs left. */
    {
        const int    n[] = { 20, 21, 22, 23, 24 };
        const double d[] = { 0.0, 0.0, 0.0, 100.0, 100.0 };
        double ns = am_xs_cross(n, d, 5, 50.0);
        assert(close_to(ns, 22.5));
        assert(close_to(am_xs_wdir(ns, 15), 36.5));   /* ~37 -> two floating  */
    }
    /* A gradual ramp interpolates inside the rung. */
    {
        const int    n[] = { 0, 10, 20 };
        const double d[] = { 0.0, 25.0, 75.0 };
        assert(close_to(am_xs_cross(n, d, 3, 50.0), 15.0));
    }
    /* Never crossing is NOT a crossing at zero: a flat row is the whole
     * H-P signature and must survive as -1 all the way to the report. */
    {
        const int    n[] = { 0, 12, 24 };
        const double d[] = { 0.0, 0.4, 1.1 };
        assert(am_xs_cross(n, d, 3, 50.0) < 0.0);
        assert(am_xs_wdir(am_xs_cross(n, d, 3, 50.0), 15) < 0.0);
    }
    /* Already above at the first rung: report the rung, do not extrapolate
     * below the ladder. */
    {
        const int    n[] = { 4, 8 };
        const double d[] = { 80.0, 90.0 };
        assert(close_to(am_xs_cross(n, d, 2, 50.0), 4.0));
    }
    /* Only the FIRST upward crossing counts; a curve that dips back below
     * and re-crosses must not report the later one. */
    {
        const int    n[] = { 0, 4, 8, 12 };
        const double d[] = { 0.0, 60.0, 10.0, 90.0 };
        assert(am_xs_cross(n, d, 4, 50.0) > 0.0);
        assert(am_xs_cross(n, d, 4, 50.0) < 4.0001);
    }
    /* Degenerate inputs never fabricate a number. */
    assert(am_xs_cross(NULL, NULL, 3, 50.0) < 0.0);
    {
        const int    n[] = { 0 };
        const double d[] = { 0.0 };
        assert(am_xs_cross(n, d, 0, 50.0) < 0.0);
    }
    /* A vertical step (zero-width rise) crosses at the upper rung, not at
     * infinity. */
    {
        const int    n[] = { 10, 11 };
        const double d[] = { 50.0 - 1e-12, 50.0 };
        assert(am_xs_cross(n, d, 2, 50.0) <= 11.0);
    }

    /* ---- W_dir --------------------------------------------------------- */
    /* The last SURVIVING rung is N* - 1, so an integer cliff at exactly
     * N* = 25 with m = 15 means 24 + 15 = 39 tags, not 40. */
    assert(close_to(am_xs_wdir(25.0, 15), 39.0));
    assert(close_to(am_xs_wdir(39.0, 1), 39.0));   /* same pool from m = 1    */
    assert(close_to(am_xs_wdir(30.0, 10), 39.0));  /* slope -1 across the m   */
    assert(am_xs_wdir(-1.0, 15) < 0.0);
    assert(am_xs_wdir(25.0, 0) < 0.0);

    printf("am_xstruct_test: OK\n");
    return 0;
}
