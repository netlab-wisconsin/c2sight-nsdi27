/**
 * File: tests/unit/plat_cpu_test.c
 * Author: Peichen Guo
 * Description:
 *   Unit test for platform/plat_cpu. It exists to keep the two cheap halves of
 *   the module honest WITHOUT hardware and WITHOUT root, because those are the
 *   halves that silently return a wrong answer instead of failing loudly:
 *
 *     - topology (plat_cpu_pkg / plat_cpu_first_of_pkg): every probe picks its
 *       "remote socket" cpu through these. A -1 leaking through as a cpu index
 *       would pin the wrong socket and quietly invert a cross-socket result.
 *     - affinity (plat_cpu_pin): an out-of-range cpu MUST fail cleanly. Before
 *       the range check, CPU_SET() on such an index wrote past the end of the
 *       cpu_set_t instead of returning an error.
 *
 *   The core-clock and prefetcher halves need root (cpufreq sysfs, /dev/cpu/N/msr)
 *   and mutate system-wide state, so they are SKIPPED here and reported as
 *   skipped rather than silently dropped. They are exercised on hardware by the
 *   probes themselves, which print their achieved bracket floor.
 *
 *   Link set (for whoever wires the build): this file + src/platform/plat_cpu.c
 *   + src/platform/plat_ops.c + src/platform/plat_timer.c + src/platform/plat_msr.c.
 *   Run: ./bin/plat_cpu_test  ->  "ALL PASS" and exit 0.
 */

#include <sched.h>
#include <stdio.h>

#include "platform/plat_cpu.h"

static int fails = 0;
static int checks = 0;

#define CHECK(c)                                                    \
    do {                                                            \
        checks++;                                                   \
        if (!(c)) { printf("FAIL: %s\n", #c); fails++; }             \
    } while (0)

int main(void)
{
    /* ---- topology: cpu -> package ------------------------------------- */

    /* cpu0 always exists on a running system, so a negative here means the
     * sysfs path or the parse is broken, not that the machine is unusual. */
    int pkg0 = plat_cpu_pkg(0);
    printf("plat_cpu_pkg(0)          = %d\n", pkg0);
    CHECK(pkg0 >= 0);

    /* An index far past any real cpu has no topology file -> -1, never a
     * garbage package id. CPU_SETSIZE is 1024, so 999999 is also past the
     * affinity range checked below. */
    CHECK(plat_cpu_pkg(999999) == -1);
    CHECK(plat_cpu_pkg(-1)     == -1);

    /* ---- topology: package -> first cpu, and the round trip ------------ */

    int npkg = 0;
    for (int p = 0; p < 8; p++) {
        int c = plat_cpu_first_of_pkg(p);
        if (c < 0) break;                 /* no such package -> done */
        npkg++;
        printf("plat_cpu_first_of_pkg(%d) = cpu%-4d (pkg %d)\n", p, c, plat_cpu_pkg(c));
        /* The round trip is the real invariant: whatever cpu we hand back for
         * a package must actually belong to that package. */
        CHECK(plat_cpu_pkg(c) == p);
    }
    printf("packages found           = %d\n", npkg);
    CHECK(npkg >= 1);

    /* Package 0 must exist, and its first cpu must be the lowest-numbered cpu
     * of that package (the scan starts at 0 and returns the first match). */
    CHECK(plat_cpu_first_of_pkg(0) >= 0);

    /* A package that cannot exist -> -1, not the first cpu of some other one. */
    CHECK(plat_cpu_first_of_pkg(999) == -1);
    CHECK(plat_cpu_first_of_pkg(-1)  == -1);

    /* ---- affinity ------------------------------------------------------ */

    /* Save the inherited mask so the test does not leave itself pinned for
     * whatever runs after it in the same shell pipeline. */
    cpu_set_t saved;
    int have_saved = (sched_getaffinity(0, sizeof(saved), &saved) == 0);

    CHECK(plat_cpu_pin(0) == 0);

    /* 1<<20 is far outside CPU_SETSIZE. This must return -1; the pre-check in
     * plat_cpu_pin is what stops CPU_SET from smashing the stack instead. */
    CHECK(plat_cpu_pin(1 << 20) == -1);
    CHECK(plat_cpu_pin(-1)      == -1);

    if (have_saved) sched_setaffinity(0, sizeof(saved), &saved);

    /* ---- skipped (need root / mutate system state) --------------------- */

    printf("SKIP: plat_cpu_freq_pin / plat_cpu_freq_restore_all"
           " (cpufreq sysfs write, needs root)\n");
    printf("SKIP: plat_cpu_ramp / plat_cpu_pin_and_ramp"
           " (~6 s of load, and the floor is only meaningful freq-pinned)\n");
    printf("SKIP: plat_cpu_prefetch_disable / _restore"
           " (MSR 0x1a4 via /dev/cpu/N/msr, needs root)\n");

    /* The freq-pin report accessors are safe to call with nothing pinned, and
     * must not read past the empty table. */
    CHECK(plat_cpu_freq_count()   == 0);
    CHECK(plat_cpu_freq_ok(0)     == 0);
    CHECK(plat_cpu_freq_cpu_at(0) == -1);
    CHECK(plat_cpu_freq_khz(0)[0] == '\0');

    /* Restore with an empty table must be a harmless no-op — it is wired into
     * atexit() and the signal handler, so it can run before any pin happened. */
    plat_cpu_freq_restore_all();

    printf("%s (%d checks, %d failed)\n", fails ? "SOME FAILED" : "ALL PASS",
           checks, fails);
    return fails ? 1 : 0;
}
