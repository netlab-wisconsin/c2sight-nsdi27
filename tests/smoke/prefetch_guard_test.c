/**
 * File: tests/smoke/prefetch_guard_test.c
 * Author: Peichen Guo
 * Description:
 *   Verdict test for plat_cpu_prefetch_off() / plat_cpu_prefetch_restore_all()
 *   — the guarded HW-prefetcher control the sequential-bandwidth probes use.
 *
 *   WHY THIS EXISTS.  The restore side of that pair is the only thing
 *   standing between a Ctrl-C'd bandwidth sweep and a SHARED machine left at
 *   MSR 0x1a4 = 0x2f, where every later measurement — including other
 *   people's — is silently unprefetched and nobody is told. That failure is
 *   invisible in the run's own output by construction, so it has to be tested
 *   here rather than noticed there.
 *
 *   WHAT IT CHECKS, on ONE cpu (default 0, --cpu to move it):
 *     1. read      — plat_cpu_prefetch_read() returns the MSR without change.
 *     2. disable   — after plat_cpu_prefetch_off(), bits 0x2f are all SET,
 *                    and every OTHER bit is untouched (the call ORs, it does
 *                    not assign).
 *     3. idempotent— a second plat_cpu_prefetch_off() on the same cpu returns
 *                    the ORIGINAL saved value, not the already-disabled one.
 *                    Getting this wrong is how a restore writes 0x2f back.
 *     4. restore   — plat_cpu_prefetch_restore_all() puts the exact original
 *                    value back.
 *     5. re-restore— calling it twice is a no-op, not a second write.
 *
 *   It writes MSR 0x1a4 on one cpu and puts it back. Nothing else on the
 *   machine is touched: no FPGA, no allocation, no DRAM traffic. If it fails
 *   mid-way it prints the value to write back by hand.
 *
 *   Needs root (+ `modprobe msr`). Verdict is the exit code: 0 pass, 1 fail.
 */

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "platform/plat_cpu.h"

#define PF_BITS 0x2fULL

static int g_fail, g_checks;

static void check(int ok, const char *what, const char *detail)
{
    g_checks++;
    printf("  [%s] %s%s%s\n", ok ? "PASS" : "FAIL", what,
           detail && *detail ? " — " : "", detail ? detail : "");
    if (!ok) g_fail++;
}

int main(int argc, char **argv)
{
    int cpu = 0;
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--cpu") && i + 1 < argc) cpu = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--help")) {
            printf("usage: prefetch_guard_test [--cpu N]\n"
                   "  verdict test for the guarded MSR 0x1a4 control; needs "
                   "root\n");
            return 0;
        } else {
            fprintf(stderr, "REFUSED: unknown argument '%s'\n", argv[i]);
            return 1;
        }
    }
    printf("prefetch_guard_test: cpu %d\n", cpu);

    /* 1. read, without changing anything */
    long long as_found = plat_cpu_prefetch_read(cpu);
    if (as_found < 0) {
        fprintf(stderr, "REFUSED: cannot read MSR 0x1a4 on cpu %d "
                "(need root + `modprobe msr`)\n", cpu);
        return 1;
    }
    printf("  MSR 0x1a4 as found = %#llx\n", as_found);
    check(plat_cpu_prefetch_read(cpu) == as_found,
          "read is side-effect free", NULL);

    /* 2. disable */
    long long saved = plat_cpu_prefetch_off(cpu);
    long long now = plat_cpu_prefetch_read(cpu);
    char d[128];
    snprintf(d, sizeof(d), "saved=%#llx now=%#llx", saved, now);
    check(saved == as_found, "off() returns the as-found value", d);
    check(now >= 0 && ((uint64_t)now & PF_BITS) == PF_BITS,
          "all of 0x2f is set (classic 0-3 AND the AMP bit 5)", d);
    check(now >= 0 &&
          ((uint64_t)now & ~PF_BITS) == ((uint64_t)as_found & ~PF_BITS),
          "every other bit is untouched (OR, not assign)", d);

    /* 3. idempotent per cpu: the second call must NOT re-save 0x2f */
    long long again = plat_cpu_prefetch_off(cpu);
    snprintf(d, sizeof(d), "second off() returned %#llx", again);
    check(again == as_found, "off() is idempotent and keeps the FIRST save",
          d);
    check(plat_cpu_prefetch_count() == 1, "one table entry, not two", NULL);
    check(plat_cpu_prefetch_cpu_at(0) == cpu, "table records the cpu", NULL);
    check(plat_cpu_prefetch_saved_at(0) == as_found,
          "table records the as-found value", NULL);

    /* 4. restore */
    plat_cpu_prefetch_restore_all();
    long long back = plat_cpu_prefetch_read(cpu);
    snprintf(d, sizeof(d), "back=%#llx want=%#llx", back, as_found);
    check(back == as_found, "restore_all() puts the exact value back", d);

    /* 5. a second restore is a no-op, not a second write */
    plat_cpu_prefetch_restore_all();
    check(plat_cpu_prefetch_read(cpu) == as_found,
          "restore_all() is idempotent", NULL);

    if (g_fail) {
        fprintf(stderr, "\nFAILED (%d check(s)). If MSR 0x1a4 on cpu %d is "
                "not %#llx now, put it back:\n  sudo wrmsr -p %d 0x1a4 "
                "%#llx\n", g_fail, cpu, as_found, cpu, as_found);
        return 1;
    }
    printf("PASS: %d checks, MSR 0x1a4 back at %#llx\n", g_checks, as_found);
    return 0;
}
