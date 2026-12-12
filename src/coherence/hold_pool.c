/**
 * File: src/coherence/hold_pool.c
 * Author: Peichen Guo (harness scaffolded with Claude)
 * Description:
 *   Implementation of the helper-core hold pool. Contract, vocabulary and
 *   rationale are in include/coherence/hold_pool.h and in the design spec it
 *   names (doc/specs/done/2026-08-21-sf-evict-ack-ds.zh.md §3.1).
 */

#include "coherence/hold_pool.h"

#include <immintrin.h>
#include <pthread.h>
#include <stdio.h>
#include <string.h>

#include "platform/plat_cpu.h"
#include "platform/plat_ops.h"
#include "platform/plat_timer.h"

typedef enum { WCMD_HOLD = 1, WCMD_CHECK, WCMD_STOP } wcmd_t;

static volatile int g_cmd;
static volatile int g_seq;
static volatile int g_live;
static volatile uint64_t g_cut;

typedef struct {
    int                cpu;
    int                nown;
    uint32_t           own[HOLD_POOL_MAX_LINES];
    /* THE POINTER IS volatile, NOT ONLY THE POINTEE.
     *
     * This array is a mailbox: the conductor writes it, the helper threads
     * read it. Written as `volatile uint64_t *line[]` the POINTEE is volatile
     * and the SLOT is not, so gcc 13 -O2 inlines the publish, sees no read of
     * the slot it is obliged to honour before the next publish, and DELETES
     * THE STORES. Every helper then finds a NULL slot, skips every line, and
     * holds nothing -- while the ramp reads a flat 0 % and an LLC_LOOKUP
     * census reports every line as a miss. Both of those read as real machine
     * results ("the set is deeper than the group", "the group is scattered"),
     * which is why this cost `re_addr_map_probe` a retracted mnode3 run
     * (2026-08-22). Do not relax this qualifier. */
    volatile uint64_t *volatile line[HOLD_POOL_MAX_LINES];
    volatile uint64_t  rr[HOLD_POOL_MAX_LINES];  /* last check's re-read ns  */
    volatile uint64_t  nload;    /* SELF-WITNESS: loads this worker issued   */
    int                pin_ok;
    char               pad0[64];
    /* pad0/pad1 isolate the three fields the conductor and the worker BOTH
     * touch by a full cache line on each side, so no two workers' acks can
     * share a line however the array packs. */
    volatile int       ready;
    volatile int       ack;
    uint64_t           sink;
    char               pad1[64];
} worker_t;

static worker_t  g_W[HOLD_POOL_MAX_WORKERS];
static pthread_t g_TH[HOLD_POOL_MAX_WORKERS];
static int       g_nw;

static void *worker_main(void *arg)
{
    worker_t *W = (worker_t *)arg;
    host_op_result_t r;
    uint64_t sink = 0;
    int last = 0;

    /* Pin AND ramp. A helper left at 800 MHz answers snoops at DRAM class,
     * and an idle helper sheds its clean lines to a C6 flush within a few ms
     * -- so every holder here stays pinned, ramped and SPINNING. */
    W->pin_ok = plat_cpu_pin_and_ramp(W->cpu) != 0;
    __sync_synchronize();
    W->ready = 1;

    for (;;) {
        while (g_seq == last)
            for (int i = 0; i < 64; i++) _mm_pause();
        last = g_seq;
        __sync_synchronize();
        const int      live = g_live;
        const uint64_t cut  = g_cut;

        switch ((wcmd_t)g_cmd) {
        case WCMD_HOLD:
            W->nload = 0;
            for (int k = 0; k < W->nown; k++) {
                if ((int)W->own[k] >= live || !W->line[k]) continue;
                host_load_cacheable(W->line[k], &r);
                sink += r.value_observed;
                W->nload++;          /* what I ACTUALLY did, not what I was told */
            }
            _mm_mfence();
            break;

        case WCMD_CHECK:
            /* Re-read what I was told to hold, and time it. The conductor
             * turns these into "the fill was still resident" or not.
             *
             * WARM THE TIMING PATH FIRST. This thread has been sitting in a
             * PAUSE loop; its first timed load after waking carries the
             * pipeline restart, not the cache. Measured on this rig: without
             * these three loads roughly one line per helper -- ~1/3 of a
             * six-helper fill -- came back above an L1 cut while the ladder's
             * own step said the fill was intact, i.e. the check was reporting
             * its own wake-up cost as an eviction. W->sink is this worker's
             * own struct and is always hot, so the warm-up disturbs nothing
             * the conductor is measuring. */
            for (int i = 0; i < 3; i++) {
                host_load_cacheable(&W->sink, &r);
                sink += r.value_observed;
            }
            for (int k = 0; k < W->nown; k++) {
                W->rr[k] = 0;
                if ((int)W->own[k] >= live || !W->line[k]) continue;
                host_load_cacheable(W->line[k], &r);
                W->rr[k] = host_tsc_to_ns(r.latency_ticks);
                sink += r.value_observed;
            }
            (void)cut;
            break;

        case WCMD_STOP:
            W->sink = sink;
            __sync_synchronize();
            W->ack = last;
            return NULL;
        }
        W->sink = sink;
        __sync_synchronize();
        W->ack = last;
    }
}

static void broadcast(wcmd_t c, int live, uint64_t cut)
{
    g_cmd  = (int)c;
    g_live = live;
    g_cut  = cut;
    __sync_synchronize();
    g_seq++;
    for (int i = 0; i < g_nw; i++)
        while (g_W[i].ack != g_seq)
            for (int k = 0; k < 64; k++) _mm_pause();
    __sync_synchronize();
}

int hold_pool_phys_cores(int pkg, const int *exclude, int nexcl,
                         int *out, int max)
{
    int seen_core[4096];
    int n = 0;

    if (!out || max < 1) return -1;
    memset(seen_core, 0, sizeof seen_core);

    for (int cpu = 0; cpu < 4096 && n < max; cpu++) {
        if (plat_cpu_pkg(cpu) != pkg) continue;
        int core = plat_cpu_core_id(cpu);
        if (core < 0 || core >= 4096) continue;
        if (seen_core[core]) continue;          /* an SMT sibling; skip it   */
        seen_core[core] = 1;
        int skip = 0;
        for (int i = 0; i < nexcl; i++) if (exclude && exclude[i] == cpu) skip = 1;
        if (skip) continue;
        out[n++] = cpu;
    }
    return n;
}

int hold_pool_spawn(const int *cpus, int ncpu, int cap_lines, int prefetch_off)
{
    if (!cpus || ncpu < 1 || ncpu > HOLD_POOL_MAX_WORKERS ||
        cap_lines < 0 || cap_lines > HOLD_POOL_MAX_LINES) {
        fprintf(stderr, "hold_pool_spawn: bad argument\n");
        return -1;
    }
    if (g_nw) { fprintf(stderr, "hold_pool: already spawned\n"); return -1; }

    for (int i = 0; i < ncpu; i++)
        for (int j = i + 1; j < ncpu; j++)
            if (cpus[i] == cpus[j]) {
                fprintf(stderr, "hold_pool: cpu %d listed twice\n", cpus[i]);
                return -1;
            }

    const int per = (cap_lines + ncpu - 1) / ncpu;
    if (per > HOLD_POOL_L2_SET_CAP) {
        fprintf(stderr,
                "hold_pool: %d lines over %d helpers = %d lines of ONE L2 set "
                "each -- over the %d-line cap. Congruent lines all land in the "
                "same 16-way L2 set, so the helper would evict its own fill and "
                "the ladder would go flat for the wrong reason. Pass more "
                "helper cpus or shorten the ladder.\n",
                cap_lines, ncpu, per, HOLD_POOL_L2_SET_CAP);
        return -1;
    }

    memset(g_W, 0, sizeof g_W);
    for (int w = 0; w < ncpu; w++) {
        g_W[w].cpu  = cpus[w];
        g_W[w].nown = 0;
        for (int g = w; g < cap_lines; g += ncpu) {
            if (g_W[w].nown >= HOLD_POOL_MAX_LINES) break;
            g_W[w].own[g_W[w].nown++] = (uint32_t)g;
        }
        if (prefetch_off) plat_cpu_prefetch_off(cpus[w]);
        if (pthread_create(&g_TH[w], NULL, worker_main, &g_W[w]) != 0) {
            fprintf(stderr, "hold_pool: pthread_create failed for cpu %d\n", cpus[w]);
            return -1;
        }
        g_nw++;
    }
    for (int w = 0; w < g_nw; w++)
        while (!g_W[w].ready)
            for (int k = 0; k < 256; k++) _mm_pause();
    __sync_synchronize();
    return 0;
}

void hold_pool_publish(volatile uint64_t *const *lines, int n)
{
    for (int w = 0; w < g_nw; w++)
        for (int k = 0; k < g_W[w].nown; k++)
            g_W[w].line[k] = ((int)g_W[w].own[k] < n && lines)
                           ? lines[g_W[w].own[k]] : NULL;
    /* The barrier belongs HERE, so this function is correct on its own rather
     * than by grace of what the caller happens to do next. */
    __sync_synchronize();
}

int hold_pool_loads_issued(void)
{
    long long n = 0;
    for (int w = 0; w < g_nw; w++) n += (long long)g_W[w].nload;
    return (int)n;
}

void hold_pool_hold(int live)
{
    if (g_nw) broadcast(WCMD_HOLD, live, 0);
}

int hold_pool_check(int live, uint64_t cut_ns, uint64_t *worst_ns)
{
    int cold = 0;
    uint64_t worst = 0;

    if (worst_ns) *worst_ns = 0;
    if (!g_nw) return 0;
    broadcast(WCMD_CHECK, live, cut_ns);
    for (int w = 0; w < g_nw; w++)
        for (int k = 0; k < g_W[w].nown; k++) {
            if ((int)g_W[w].own[k] >= live || !g_W[w].line[k]) continue;
            uint64_t ns = g_W[w].rr[k];
            if (ns > worst) worst = ns;
            if (ns >= cut_ns) cold++;
        }
    if (worst_ns) *worst_ns = worst;
    return cold;
}

int  hold_pool_nworkers(void) { return g_nw; }
int  hold_pool_cpu_at(int w)  { return (w >= 0 && w < g_nw) ? g_W[w].cpu : -1; }
int  hold_pool_pin_ok(int w)  { return (w >= 0 && w < g_nw) ? g_W[w].pin_ok : 0; }

void hold_pool_stop(void)
{
    if (!g_nw) return;
    broadcast(WCMD_STOP, 0, 0);
    for (int w = 0; w < g_nw; w++) pthread_join(g_TH[w], NULL);
    g_nw = 0;
}
