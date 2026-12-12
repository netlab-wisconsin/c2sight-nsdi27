/**
 * File: tests/unit/host_leaves_test.c
 * Author: Peichen Guo
 * Description:
 *   Smoke test for the host_timer / host_ops / host_perf leaf modules.
 *   Exercises each primitive once on a single cache line and prints the
 *   resulting latency + PMU counts. Should run as a normal user; PMU
 *   open may require /proc/sys/kernel/perf_event_paranoid <= 1 (or root).
 *
 *   Usage: ./bin/host_leaves_test
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sched.h>
#include <pthread.h>
#include <sys/mman.h>

#include "platform/plat_timer.h"
#include "platform/plat_ops.h"
#include "platform/plat_perf.h"

static void pin_cpu(int cpu)
{
    cpu_set_t s;
    CPU_ZERO(&s);
    CPU_SET(cpu, &s);
    if (sched_setaffinity(0, sizeof(s), &s) != 0)
        perror("sched_setaffinity");
}

static void exercise(const char *label, host_perf_t *pf,
                     void (*op_load)(volatile uint64_t *, host_op_result_t *),
                     void (*op_store)(volatile uint64_t *, uint64_t, host_op_result_t *),
                     volatile uint64_t *line, uint64_t v)
{
    host_op_result_t opr = {0};
    host_perf_result_t pr = {0};

    if (pf) { host_perf_reset(pf); host_perf_enable(pf); }
    if (op_store) op_store(line, v, &opr);
    else          op_load (line,    &opr);
    if (pf) { host_perf_disable(pf); host_perf_read(pf, &pr); }

    printf("  %-22s latency=%7lu ns  (ticks=%lu)\n",
           label, host_tsc_to_ns(opr.latency_ticks), opr.latency_ticks);
    if (op_load) printf("    value_observed = 0x%016lx\n", opr.value_observed);
    printf("    L1d  rd  acc=%lu miss=%lu   wr acc=%lu miss=%lu\n",
           pr.l1d_rd_acc, pr.l1d_rd_miss, pr.l1d_wr_acc, pr.l1d_wr_miss);
    printf("    LL   rd  acc=%lu miss=%lu   wr acc=%lu miss=%lu\n",
           pr.ll_rd_acc,  pr.ll_rd_miss,  pr.ll_wr_acc,  pr.ll_wr_miss);
    printf("    NODE rd  acc=%lu miss=%lu\n",
           pr.node_rd_acc, pr.node_rd_miss);
}

int main(void)
{
    pin_cpu(1);
    host_timer_calibrate();
    printf("[calibrate] TSC ticks/ns = %.4f\n", host_timer_tsc_per_ns());

    /* One 4 KiB page aligned, mlocked. */
    size_t page = 4096;
    uint64_t *buf = aligned_alloc(page, page);
    if (!buf) { perror("aligned_alloc"); return 1; }
    memset(buf, 0, page);
    if (mlock(buf, page) != 0) perror("mlock (continuing)");

    host_perf_t *pf = NULL;
    if (host_perf_open(&pf) != 0) {
        fprintf(stderr, "[host_perf] open failed — continuing without PMU "
                "(zero counts expected). Try:  echo 1 | sudo tee "
                "/proc/sys/kernel/perf_event_paranoid\n");
        pf = NULL;
    }

    printf("\n[host_ops] one shot per primitive:\n");
    exercise("store_cacheable",  pf, NULL, host_store_cacheable, &buf[0], 0xAAAAAAAAAAAAAAAAull);
    exercise("load_cacheable",   pf, host_load_cacheable, NULL, &buf[0], 0);
    exercise("store_nc (MOVNTI)",pf, NULL, host_store_nc,         &buf[1], 0xBBBBBBBBBBBBBBBBull);
    exercise("load_nc (clflush)",pf, host_load_nc,        NULL, &buf[1], 0);

    if (pf) host_perf_close(pf);
    munlock(buf, page);
    free(buf);
    return 0;
}
