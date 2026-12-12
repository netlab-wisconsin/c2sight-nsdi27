/**
 * File: tests/unit/line_state_plan_test.c
 * Author: Peichen Guo (harness scaffolded with Claude)
 * Description:
 *   The PURE half of L2's batch construction API (ds
 *   2026-08-28-osb-upi-bwlat Task 2): the op sequence each build drives.
 *
 *   WHY A SEQUENCE IS WORTH A TEST. Every one of these constructions fails
 *   SILENTLY when a step goes missing or moves:
 *
 *     - drop the HOME_STORE from `fwd` and the remote RFO is served from
 *       memory instead of a forward, so no HitMe entry is allocated. The
 *       probe still runs, still returns a latency, and the "HitMe control"
 *       is quietly a second copy of the GDir arm.
 *     - move the FLUSH to the END and it deallocates the directory/HitMe
 *       state the build just made -- the opposite of preparing a line.
 *     - let `clean_e` end on a STORE instead of a LOAD and the pressure
 *       holder is M, not E, so the cache-to-cache forward can drag a
 *       writeback and the memory controller is back in a path the experiment
 *       exists to keep it out of.
 *
 *   None of those produce an obviously bad number on the rig, which is why
 *   the order is pinned here. The hardware half -- does the sequence actually
 *   leave E, and does `fwd` actually allocate an entry -- is
 *   tests/smoke/line_state_test.c.
 *
 *   No root, no FPGA, no page touched: only ls_plan_* and ls_op_name are
 *   called, plus the argument refusals of the executors.
 */
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "coherence/line_state.h"

static int fails;

#define CHECK(cond, ...) do {                                              \
    if (!(cond)) { fails++; printf("FAIL %s:%d ", __FILE__, __LINE__);     \
                   printf(__VA_ARGS__); printf("\n"); }                    \
} while (0)

static void show(const char *tag, const ls_op_t *p, int n)
{
    printf("  %-14s", tag);
    for (int i = 0; i < n; i++) printf(" %s", ls_op_name(p[i]));
    printf("\n");
}

int main(void)
{
    ls_op_t p[8];
    int n;

    /* ---- remote_m dram = FLUSH -> REMOTE_STORE ------------------------ */
    n = ls_plan_remote_m(LS_M_DRAM, p, 8);
    CHECK(n == 2, "dram plan length %d", n);
    if (n == 2) {
        show("remote_m dram", p, n);
        CHECK(p[0] == LS_OP_FLUSH,        "dram step 0 is not FLUSH");
        CHECK(p[1] == LS_OP_REMOTE_STORE, "dram step 1 is not REMOTE_STORE");
    }

    /* ---- remote_m fwd = FLUSH -> HOME_STORE -> REMOTE_STORE ----------- */
    n = ls_plan_remote_m(LS_M_FWD, p, 8);
    CHECK(n == 3, "fwd plan length %d", n);
    if (n == 3) {
        show("remote_m fwd", p, n);
        CHECK(p[0] == LS_OP_FLUSH,        "fwd step 0 is not FLUSH");
        CHECK(p[1] == LS_OP_HOME_STORE,   "fwd step 1 is not HOME_STORE");
        CHECK(p[2] == LS_OP_REMOTE_STORE, "fwd step 2 is not REMOTE_STORE");
    }

    /* The two builds must DIFFER by exactly the home store. If they became
     * the same sequence the HitMe control would silently be a duplicate of
     * the GDir arm, and `exposed_gdir_ns` would be a difference of one thing
     * with itself -- i.e. structurally zero. */
    ls_op_t d[8], f[8];
    int nd = ls_plan_remote_m(LS_M_DRAM, d, 8);
    int nf = ls_plan_remote_m(LS_M_FWD, f, 8);
    CHECK(nf == nd + 1, "fwd must be exactly one step longer than dram");
    CHECK(!(nd == nf && memcmp(d, f, sizeof(ls_op_t) * (size_t)nd) == 0),
          "dram and fwd produced the SAME sequence");

    /* ---- clean_e = FLUSH -> SOURCE_LOAD ------------------------------- */
    n = ls_plan_clean_e(p, 8);
    CHECK(n == 2, "clean_e plan length %d", n);
    if (n == 2) {
        show("clean_e", p, n);
        CHECK(p[0] == LS_OP_FLUSH,       "clean_e step 0 is not FLUSH");
        CHECK(p[1] == LS_OP_SOURCE_LOAD, "clean_e must END ON A LOAD (E, not M)");
    }
    /* A store anywhere in the clean-E plan is the failure this test exists
     * for: it would leave the holder dirty. */
    for (int i = 0; i < n; i++)
        CHECK(p[i] != LS_OP_HOME_STORE && p[i] != LS_OP_REMOTE_STORE,
              "clean_e step %d is a STORE", i);

    /* ---- the FLUSH is always first, never last ------------------------ */
    ls_plan_remote_m(LS_M_FWD, p, 8);
    CHECK(p[2] != LS_OP_FLUSH, "a trailing FLUSH would undo the construction");

    /* ---- refusals: short buffer, NULL --------------------------------- */
    CHECK(ls_plan_remote_m(LS_M_FWD, p, 2) == -1,
          "a 3-step plan must REFUSE a 2-slot buffer, not truncate");
    CHECK(ls_plan_remote_m(LS_M_DRAM, p, 1) == -1, "dram refuses 1 slot");
    CHECK(ls_plan_remote_m(LS_M_DRAM, NULL, 8) == -1, "NULL out refused");
    CHECK(ls_plan_clean_e(p, 1) == -1, "clean_e refuses 1 slot");
    CHECK(ls_plan_clean_e(NULL, 8) == -1, "NULL out refused");

    /* ---- executor argument refusals (no hardware touched) ------------- */
    uint64_t pat[1] = { 0 };
    CHECK(ls_remote_m_batch(LS_M_FWD, 0, 1, 1, NULL, pat, pat, 1) == -1,
          "NULL line list refused");
    CHECK(ls_remote_m_batch(LS_M_DRAM, 0, 1, 1, (volatile uint64_t *const *)pat,
                            pat, NULL, 1) == -1, "NULL m[] refused");
    /* fwd WITHOUT the pre-store patterns is the exact silent-drop this API
     * must not allow. */
    CHECK(ls_remote_m_batch(LS_M_FWD, 0, 1, 1, (volatile uint64_t *const *)pat,
                            NULL, pat, 1) == -1, "fwd without pre[] refused");
    CHECK(ls_clean_e_batch(0, 1, NULL, 1) == -1, "NULL line list refused");

    /* ---- names round-trip for the manifest ---------------------------- */
    CHECK(strcmp(ls_op_name(LS_OP_FLUSH), "FLUSH") == 0, "FLUSH name");
    CHECK(strcmp(ls_op_name(LS_OP_HOME_STORE), "HOME_STORE") == 0, "name");
    CHECK(strcmp(ls_op_name(LS_OP_REMOTE_STORE), "REMOTE_STORE") == 0, "name");
    CHECK(strcmp(ls_op_name(LS_OP_SOURCE_LOAD), "SOURCE_LOAD") == 0, "name");

    if (fails) { printf("line_state_plan_test: %d FAILED\n", fails); return 1; }
    printf("line_state_plan_test: ok\n");
    return 0;
}
