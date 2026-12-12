/* imc_cas_workload — a minimal, perf-countable workload that isolates iMC DRAM
 * accesses per operation type, so `perf stat -e uncore_imc/cas_count_read/` can
 * price the memory-pipeline read that the CHA->iMC proxy (event 0x59) cannot see
 * on this SPR (events_verify bucket 2, event 7/9 count gate).
 *
 * Modes:
 *   dram   : clflush+read each line (every read is a guaranteed DRAM miss read)
 *   hot    : read one resident line (L1 hit; no DRAM) -> the WORK-IDLE baseline
 *   remote : like dram but the buffer is on the remote NUMA node
 *
 * Usage: imc_cas_workload <dram|hot|remote> <iters_millions> [cpu] [node]
 * The caller wraps this in `perf stat -a` and subtracts the hot-mode ambient rate.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <numa.h>
#include <immintrin.h>

#include "platform/plat_cpu.h"

#define BUF_BYTES (64UL * 1024 * 1024)   /* 64 MB > LLC, so the dram walk truly misses */

int main(int argc, char **argv)
{
    if (argc < 3) {
        fprintf(stderr, "usage: %s <dram|hot|remote> <iters_millions> [cpu] [node]\n", argv[0]);
        return 2;
    }
    const char *mode = argv[1];
    long iters = atol(argv[2]) * 1000000L;
    int cpu  = (argc > 3) ? atoi(argv[3]) : 0;
    int node = (argc > 4) ? atoi(argv[4]) : 0;
    int is_remote = !strcmp(mode, "remote");
    int buf_node = is_remote ? (node ^ 1) : node;   /* remote: opposite node */

    /* plat_cpu_pin(), NOT plat_cpu_pin_and_ramp(): this tool's figure is an
     * uncore COUNTER RATIO (iMC CAS per op), read by a `perf stat -a` wrapper
     * around the whole process, not a TSC latency. The ramp would add up to 6 s
     * of extra wall time INSIDE that counted window, and every ambient CAS in
     * those seconds lands in the numerator while contributing no ops to the
     * denominator. No thread here holds a line either, so the snoop-response
     * half of the downclock trap does not apply. */
    if (plat_cpu_pin(cpu) != 0) perror("plat_cpu_pin");

    if (numa_available() < 0) { fprintf(stderr, "libnuma unavailable\n"); return 1; }
    char *buf = (char *)numa_alloc_onnode(BUF_BYTES, buf_node);
    if (!buf) { perror("numa_alloc_onnode"); return 1; }
    memset(buf, 1, BUF_BYTES);                 /* fault the pages in on buf_node */

    volatile uint64_t sink = 0;
    if (!strcmp(mode, "hot")) {
        volatile uint64_t *p = (volatile uint64_t *)buf;   /* one line, stays L1-resident */
        for (long i = 0; i < iters; i++) sink += *p;
    } else {                                                /* dram / remote: force a miss each read */
        for (long i = 0; i < iters; i++) {
            char *line = buf + (size_t)((i * 64L) % (long)BUF_BYTES);
            _mm_clflush(line);
            _mm_mfence();
            sink += *(volatile uint64_t *)line;             /* demand miss -> DRAM CAS read */
        }
    }
    numa_free(buf, BUF_BYTES);
    return (int)(sink & 1);
}
