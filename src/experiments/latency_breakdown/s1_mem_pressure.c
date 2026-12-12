/**
 * File: src/experiments/latency_breakdown/s1_mem_pressure.c
 * Author: Peichen Guo (harness scaffolded with Claude)
 * Email: pguo36@wisc.edu
 * Description:
 *   Recipe C of doc/opened_issues/t_devx_remote_read_penalty.md (§6.3 / §6.6).
 *   Sustained NUMA-local DRAM bandwidth load. N worker threads, each pinned to
 *   a core on --cpu-base.. and streaming non-temporal stores + loads over its
 *   own numa_alloc_onnode(--node) buffer, to pressure that socket's iMC/M2M
 *   while cacheline_state_latency measures the t_devX corners. Stays on DRAM
 *   (node --node); never touches the CXL link.
 *
 *   Intensity by thread count (--level idle|light|medium|heavy, or --threads).
 *   Runs until SIGTERM/SIGINT, or for --sec seconds. SSE2 only (baseline
 *   x86-64): _mm_stream_si128, so no -mavx needed.
 *
 *   Usage:
 *     sudo ./bin/s1_mem_pressure [--node 1] [--level medium | --threads N]
 *          [--cpu-base 32] [--mb 256] [--sec 0]
 */
#include <emmintrin.h>   /* SSE2: _mm_stream_si128 */
#include <numa.h>
#include <pthread.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "platform/plat_cpu.h"

static volatile sig_atomic_t g_stop = 0;
static void on_sig(int s) { (void)s; g_stop = 1; }

struct worker {
    pthread_t th;
    int       cpu;
    int       node;
    size_t    bytes;
    uint64_t  loops;
};

static void *worker_fn(void *arg)
{
    struct worker *w = arg;
    /* A pressure thread is never timed and never snooped by the measurement,
     * so it wants plat_cpu_pin() and NOT the P-state ramp: it only has to keep
     * the iMC busy, and a 6 s ramp per thread would delay the load the sweep
     * is waiting for. A failed pin is only reported, not fatal — the thread
     * then floats and may leave the socket, which breaks NUMA-locality but not
     * the run; the operator controls --cpu-base. */
    if (plat_cpu_pin(w->cpu) != 0)
        fprintf(stderr, "[pressure] pin cpu%d failed; thread left unpinned "
                "(NUMA locality not guaranteed)\n", w->cpu);

    char *buf = numa_alloc_onnode(w->bytes, w->node);
    if (!buf) {
        fprintf(stderr, "[pressure] cpu%d numa_alloc %zu on node%d failed\n",
                w->cpu, w->bytes, w->node);
        return NULL;
    }
    memset(buf, 1, w->bytes);

    __m128i v = _mm_set1_epi32(0x5a5a5a5a);
    volatile uint64_t sink = 0;
    while (!g_stop) {
        /* non-temporal stores over the whole buffer: full-line WC flushes ->
         * maximal DRAM write traffic (bypass cache) */
        for (size_t off = 0; off + 16 <= w->bytes; off += 16)
            _mm_stream_si128((__m128i *)(buf + off), v);
        _mm_sfence();
        /* loads: DRAM read traffic */
        for (size_t off = 0; off + 8 <= w->bytes; off += 64)
            sink += *(volatile uint64_t *)(buf + off);
        w->loops++;
    }
    (void)sink;
    numa_free(buf, w->bytes);
    return NULL;
}

static int level_threads(const char *lvl)
{
    if (!strcmp(lvl, "idle"))   return 0;
    if (!strcmp(lvl, "light"))  return 2;
    if (!strcmp(lvl, "medium")) return 8;
    if (!strcmp(lvl, "heavy"))  return 16;
    return -1;
}

int main(int argc, char **argv)
{
    int node = 1, threads = -1, cpu_base = 32, sec = 0;
    size_t mb = 256;
    const char *level = "medium";

    for (int i = 1; i < argc; i++) {
        if      (!strcmp(argv[i], "--node")     && i+1 < argc) node     = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--threads")  && i+1 < argc) threads  = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--cpu-base") && i+1 < argc) cpu_base = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--mb")       && i+1 < argc) mb       = (size_t)atoll(argv[++i]);
        else if (!strcmp(argv[i], "--sec")      && i+1 < argc) sec      = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--level")    && i+1 < argc) level    = argv[++i];
        else { fprintf(stderr, "unknown arg: %s\n", argv[i]); return 1; }
    }
    if (threads < 0) {
        threads = level_threads(level);
        if (threads < 0) {
            fprintf(stderr, "bad --level %s (idle|light|medium|heavy)\n", level);
            return 1;
        }
    }
    signal(SIGINT, on_sig);
    signal(SIGTERM, on_sig);
    if (numa_available() < 0) { fprintf(stderr, "libnuma unavailable\n"); return 1; }

    printf("PRESSURE node=%d threads=%d cpu_base=%d mb=%zu sec=%d level=%s\n",
           node, threads, cpu_base, mb, sec, level);
    fflush(stdout);

    if (threads == 0) {   /* idle: just wait, so the orchestrator treats it uniformly */
        if (sec > 0) { for (int i = 0; i < sec && !g_stop; i++) sleep(1); }
        else         { while (!g_stop) pause(); }
        printf("PRESSURE done (idle)\n");
        return 0;
    }

    struct worker *ws = calloc((size_t)threads, sizeof(*ws));
    if (!ws) { perror("calloc"); return 1; }
    for (int t = 0; t < threads; t++) {
        ws[t].cpu = cpu_base + t;
        ws[t].node = node;
        ws[t].bytes = mb * 1024 * 1024;
        ws[t].loops = 0;
        if (pthread_create(&ws[t].th, NULL, worker_fn, &ws[t]) != 0) {
            perror("pthread_create");
            g_stop = 1;                                  /* stop any started workers */
            for (int j = 0; j < t; j++) pthread_join(ws[j].th, NULL);
            free(ws);
            return 1;
        }
    }
    if (sec > 0) { for (int i = 0; i < sec && !g_stop; i++) sleep(1); g_stop = 1; }
    else         { while (!g_stop) pause(); }

    for (int t = 0; t < threads; t++) pthread_join(ws[t].th, NULL);
    uint64_t tot = 0;
    for (int t = 0; t < threads; t++) tot += ws[t].loops;
    printf("PRESSURE done threads=%d total_loops=%lu\n", threads, (unsigned long)tot);
    free(ws);
    return 0;
}
