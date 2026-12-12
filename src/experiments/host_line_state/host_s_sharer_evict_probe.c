/*
 * host_s_sharer_evict_probe.c — does dropping ONE sharer of an S line promote
 * the surviving sharer to E, and does that depend on same-socket vs cross-socket?
 * Author: Peichen Guo <pguo36@wisc.edu>  (harness scaffolded with Claude)
 *
 * Question
 * --------
 * The cacheline_state_lat sweep showed that a device-assisted host-S build
 * collapses to E when the keeper sits on socket 1 (the device's socket) but
 * stays S/F when the keeper is on socket 0. Hypothesis (H-user): the device is
 * a coherence node UNDER the same socket, so the socket's snoop filter (SF)
 * promotes the LAST remaining local sharer to E when the other sharer drops.
 * Competing hypothesis (H-alt): the promotion comes from the device's EXPLICIT
 * CleanEvictNoData notifying the home — nothing to do with same-socket. Exp2
 * (log/exp2/) already showed a *silent cross-socket* drop leaves the survivor in
 * S; this probe adds the *same-socket* case and an explicit-device-evict arm to
 * tell the two mechanisms apart.
 *
 * Method
 * ------
 * Build one cache line shared by two sharers, drop one copy, then classify what
 * the survivor became — purely host-side for the host2 build (no device, no
 * global clflush), via the device for the control arm.
 *
 *   --build host2 :  F-cpu loads first  -> sole owner E, becomes the forwarder F
 *                    S-cpu loads         -> both Shared (F-cpu=F, S-cpu=plain S)
 *                    evict ONE copy by a >LLC cache thrash on that core
 *                    (host_evict_self: a clean victim leaves silently; clflush
 *                    is GLOBAL and would drop both copies, so it cannot be used)
 *   --build device:  keeper loads -> E ; device RdShared -> keeper S / device S ;
 *                    device flushes (CleanEvictNoData) -> device drops, keeper
 *                    left behind.  (mirrors host_s_build_state_probe DEV_EVICT)
 *
 * The two host sharers' CPUs decide same-socket vs cross-socket:
 *   cross-socket : --f-cpu 0  --s-cpu 32      (S0 + S1)
 *   same-socket  : --f-cpu 32 --s-cpu 33      (both on S1, the device's socket)
 *
 * Survivor classification (two timing axes, the host_s_build_state_probe recipe):
 *   WRITE  survivor store : E->M is a silent local upgrade (FAST); S/F->M needs a
 *                           home ownership round-trip + co-sharer kill (SLOW).
 *                           -> separates E from {S,F}.
 *   READ   other-socket load : F forwards clean cache-to-cache (FAST); plain S
 *                           with no forwarder snoops the home (SLOW ~ E).
 *                           -> separates F from S.
 *   LOCAL  survivor load  : sanity gate — must be a fast hit, proving the thrash
 *                           dropped the OTHER copy and not the survivor's.
 * References on the same page bracket the verdict:
 *   E_REF  only the survivor loads            (sole owner = E)
 *   S_REF  both sharers load, NO evict         (live two-sharer S, F = first touch)
 *
 * The optional --gated mode brackets the cross-socket READ window with a
 * stdin handshake so python/sr_probe/sharer_evict_run.py can wrap it in per-
 * socket CHA PMON (sf_e/sf_s/llc_e/llc_s) — a direct resident-state read-out
 * that confirms the timing verdict. Without --gated the probe is a standalone
 * timing tool and prints the E/F/S verdict on its own.
 *
 * Needs root (pagemap + mlock + /dev/cpu/N/msr for prefetch). The device build
 * also needs the FPGA BAR armed (sudo setpci -s <bdf> COMMAND=0x006).
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <sched.h>
#include <unistd.h>
#include <immintrin.h>
#include <numa.h>
#include <sys/mman.h>

#include "platform/plat_cli.h"
#include "platform/plat_cpu.h"
#include "platform/plat_mem.h"
#include "platform/plat_ops.h"
#include "platform/plat_stats.h"
#include "platform/plat_timer.h"
#include "util.h"
#include "device/traffic_generator.h"

#define LINE_SIZE 64u
#define PAGE_SIZE 4096u
#define NLINES    64u            /* lines per page -> 64 independent samples / rebuild */

typedef enum { VAR_E_REF = 0, VAR_S_REF = 1, VAR_TEST = 2, NVAR = 3 } var_e;
static const char *var_name[NVAR] = { "E_REF", "S_REF", "TEST" };

typedef struct {
    const char *bdf;
    int build_device;   /* 0 = host2 (two host cores), 1 = device explicit-evict */
    int home_node;      /* NUMA node that homes the line (DRAM) */
    int f_cpu;          /* host2: forwarder = FIRST toucher */
    int s_cpu;          /* host2: second sharer = plain S */
    int keeper_cpu;     /* device build: the host keeper (= survivor) */
    int evict_f;        /* host2: 1 = drop the F copy (default), 0 = drop the S copy */
    int reader_cpu;     /* cross-socket reader for the F-vs-S read (auto if < 0) */
    int reps;           /* WRITE/LOCAL reps; samples = reps * NLINES */
    int rounds;         /* cross-READ rounds (more = more PMON signal under --gated) */
    int thrash_mb;      /* >LLC thrash size for the silent eviction */
    int gated;          /* 1 = emit stdin handshakes around the READ window */
} cfg_t;

/* node a logical CPU belongs to: node0 = 0-31,64-95 ; node1 = 32-63,96-127. */
static int node_of(int cpu){ return ((cpu & 63) < 32) ? 0 : 1; }

static volatile uint64_t g_sink = 0;
static volatile uint64_t *lw(void *base, unsigned line){
    return (volatile uint64_t *)((char *)base + (size_t)line * LINE_SIZE);
}

/* Global flush -> every line Invalid everywhere (clflush is a coherent broadcast,
 * so this also clears a prior round's reader copy). Start each build clean. */
static void reset_lines(void *base){
    for (unsigned l = 0; l < NLINES; l++){ *lw(base, l) = 0xA5A50000ULL | l; _mm_clflush((const void *)lw(base, l)); }
    _mm_mfence();
}

/* Build the requested variant; on return the SURVIVOR holds the line.
 *   survivor / second / evicted are CPU ids resolved by the caller.
 *   first_toucher is always the forwarder (host2 only). */
static void build_variant(var_e v, const cfg_t *c, tgen_handle_t *h, void *base, uint64_t phys,
                          char *thrash, size_t tbytes,
                          int survivor, int second, int evicted, int first_toucher){
    host_op_result_t r; tgen_status_t st;
    reset_lines(base);

    if (v == VAR_E_REF){                              /* sole owner -> E reference */
        plat_cpu_pin(survivor);
        for (unsigned l = 0; l < NLINES; l++){ host_load_cacheable(lw(base, l), &r); g_sink += r.value_observed; }
        _mm_mfence();
        return;
    }

    if (c->build_device){                             /* device-assisted build */
        plat_cpu_pin(survivor);                         /* keeper loads -> E (keeper = survivor) */
        for (unsigned l = 0; l < NLINES; l++){ host_load_cacheable(lw(base, l), &r); g_sink += r.value_observed; }
        _mm_mfence();
        tgen_run_read(h, phys, NLINES, LINE_SIZE, TGEN_HINT_RD_SHARED, 0, &st);   /* keeper E->S, device S */
        if (v == VAR_S_REF){ _mm_mfence(); return; }  /* live device co-sharer = S reference */
        for (unsigned l = 0; l < NLINES; l++)         /* device drops its S (explicit CleanEvict) */
            tgen_ext_flush_line(h, phys + (uint64_t)l * LINE_SIZE, 0, &st);
        _mm_mfence();
        return;
    }

    /* host2 build: first toucher (forwarder) then second sharer -> both S. */
    plat_cpu_pin(first_toucher);
    for (unsigned l = 0; l < NLINES; l++){ host_load_cacheable(lw(base, l), &r); g_sink += r.value_observed; }
    _mm_mfence();
    plat_cpu_pin(second);
    for (unsigned l = 0; l < NLINES; l++){ host_load_cacheable(lw(base, l), &r); g_sink += r.value_observed; }
    _mm_mfence();
    if (v == VAR_S_REF) return;                       /* both live -> S reference */

    plat_cpu_pin(evicted);                              /* drop ONE copy by silent >LLC eviction */
    host_evict_self(thrash, tbytes, &r);
    g_sink += r.value_observed;
    _mm_mfence();
}

/* WRITE axis: survivor store latency, median ns. E->M silent (fast) vs S/F->M
 * ownership round-trip (slow). */
static double measure_write(var_e v, const cfg_t *c, tgen_handle_t *h, void *base, uint64_t phys,
                            char *thrash, size_t tbytes,
                            int survivor, int second, int evicted, int first_toucher,
                            double *p25, double *p75){
    uint64_t *s = malloc(sizeof(uint64_t) * (size_t)c->reps * NLINES); int n = 0;
    for (int rep = 0; rep < c->reps; rep++){
        build_variant(v, c, h, base, phys, thrash, tbytes, survivor, second, evicted, first_toucher);
        plat_cpu_pin(survivor); (void)plat_cpu_ramp();
        host_op_result_t r;
        for (unsigned l = 0; l < NLINES; l++){
            host_store_cacheable(lw(base, l), 0x5A5A0000ULL | l, &r);
            s[n++] = host_tsc_to_ns(r.latency_ticks);
        }
    }
    plat_dist_t d; plat_dist_u64(s, (size_t)n, &d);
    double med = d.p50;
    if (p25) *p25 = d.p25;
    if (p75) *p75 = d.p75;
    free(s); return med;
}

/* Load latency on @read_cpu, median ns, after building the variant each rep.
 *   read_cpu = survivor : LOCAL sanity — a fast hit proves the survivor kept the
 *                         line (the thrash dropped the OTHER copy, not this one).
 *   read_cpu = evicted  : DROP check — a fast hit means the thrash did NOT drop
 *                         the copy (eviction failed); a DRAM-level miss confirms
 *                         the silent drop took. */
static double measure_read_cpu(var_e v, const cfg_t *c, tgen_handle_t *h, void *base, uint64_t phys,
                               char *thrash, size_t tbytes,
                               int survivor, int second, int evicted, int first_toucher, int read_cpu){
    uint64_t *s = malloc(sizeof(uint64_t) * (size_t)c->reps * NLINES); int n = 0;
    for (int rep = 0; rep < c->reps; rep++){
        build_variant(v, c, h, base, phys, thrash, tbytes, survivor, second, evicted, first_toucher);
        plat_cpu_pin(read_cpu); (void)plat_cpu_ramp();
        host_op_result_t r;
        for (unsigned l = 0; l < NLINES; l++){ host_load_cacheable(lw(base, l), &r); s[n++] = host_tsc_to_ns(r.latency_ticks); }
    }
    plat_dist_t d; plat_dist_u64(s, (size_t)n, &d);
    double med = d.p50;
    free(s); return med;
}

/* READ axis: other-socket reader load latency, median ns. F forwards clean
 * (fast); plain S snoops the home (slow ~ E). Under --gated, each round's read
 * sweep is bracketed by a stdin handshake so the python wrapper can count CHA
 * PMON (sf_e/sf_s/...) over exactly this window; the build runs OUTSIDE it
 * (PMON disabled), so the counts reflect only the read on the resident state. */
static double measure_cross_read(var_e v, const cfg_t *c, tgen_handle_t *h, void *base, uint64_t phys,
                                 char *thrash, size_t tbytes,
                                 int survivor, int second, int evicted, int first_toucher){
    int reader = c->reader_cpu;
    long long pf = plat_cpu_prefetch_disable(reader);
    uint64_t *s = malloc(sizeof(uint64_t) * (size_t)c->rounds * NLINES); int n = 0;
    unsigned step = ((NLINES * 5) / 8) | 1u;            /* coprime stride defeats the streamer */
    for (int rd = 0; rd < c->rounds; rd++){
        build_variant(v, c, h, base, phys, thrash, tbytes, survivor, second, evicted, first_toucher);
        if (c->gated){ printf("FIRE %s %d\n", var_name[v], rd); fflush(stdout); plat_cli_wait_stdin(); }
        plat_cpu_pin(reader); if (rd == 0) (void)plat_cpu_ramp();
        host_op_result_t r;
        for (unsigned i = 0; i < NLINES; i++){
            unsigned idx = (unsigned)(((uint64_t)i * step) % NLINES);
            host_load_cacheable(lw(base, idx), &r); s[n++] = host_tsc_to_ns(r.latency_ticks);
        }
        if (c->gated){ printf("FIRED %s %d\n", var_name[v], rd); fflush(stdout); plat_cli_wait_stdin(); }
    }
    plat_cpu_prefetch_restore(reader, pf);
    plat_dist_t d; plat_dist_u64(s, (size_t)n, &d);
    double med = d.p50;
    free(s); return med;
}

static void usage(const char *p){
    fprintf(stderr,
      "Usage: sudo %s [--build host2|device] [--home-node N]\n"
      "        [--f-cpu N] [--s-cpu N] [--keeper-cpu N] [--evict f|s]\n"
      "        [--reader-cpu N] [--reps N] [--rounds N] [--thrash-mb N]\n"
      "        [--bdf BDF] [--gated]\n"
      "  host2 cross-socket : --f-cpu 0  --s-cpu 32   (S0 + S1)\n"
      "  host2 same-socket  : --f-cpu 32 --s-cpu 33   (both S1, the device's socket)\n"
      "  device control     : --build device --keeper-cpu 32\n"
      "  --evict f (default): drop the forwarder; --evict s: drop the plain-S copy\n", p);
}

int main(int argc, char **argv){
    cfg_t c = { .bdf = "0000:bd:00.1", .build_device = 0, .home_node = 0,
                .f_cpu = 0, .s_cpu = 32, .keeper_cpu = 32, .evict_f = 1,
                .reader_cpu = -1, .reps = 12, .rounds = 16, .thrash_mb = 64, .gated = 0 };
    for (int i = 1; i < argc; i++){
        const char *k = argv[i];
        #define NEXT() (++i < argc ? argv[i] : NULL)
        if      (!strcmp(k, "--build"))      { const char *v = NEXT(); if (!v){ usage(argv[0]); return 2; }
                                               if (!strcmp(v, "host2")) c.build_device = 0;
                                               else if (!strcmp(v, "device")) c.build_device = 1;
                                               else { usage(argv[0]); return 2; } }
        else if (!strcmp(k, "--home-node"))  { const char *v = NEXT(); if (!v){ usage(argv[0]); return 2; } c.home_node = atoi(v); }
        else if (!strcmp(k, "--f-cpu"))      { const char *v = NEXT(); if (!v){ usage(argv[0]); return 2; } c.f_cpu = atoi(v); }
        else if (!strcmp(k, "--s-cpu"))      { const char *v = NEXT(); if (!v){ usage(argv[0]); return 2; } c.s_cpu = atoi(v); }
        else if (!strcmp(k, "--keeper-cpu")) { const char *v = NEXT(); if (!v){ usage(argv[0]); return 2; } c.keeper_cpu = atoi(v); }
        else if (!strcmp(k, "--evict"))      { const char *v = NEXT(); if (!v){ usage(argv[0]); return 2; }
                                               c.evict_f = strcmp(v, "s") ? 1 : 0; }
        else if (!strcmp(k, "--reader-cpu")) { const char *v = NEXT(); if (!v){ usage(argv[0]); return 2; } c.reader_cpu = atoi(v); }
        else if (!strcmp(k, "--reps"))       { const char *v = NEXT(); if (!v){ usage(argv[0]); return 2; } c.reps = atoi(v); }
        else if (!strcmp(k, "--rounds"))     { const char *v = NEXT(); if (!v){ usage(argv[0]); return 2; } c.rounds = atoi(v); }
        else if (!strcmp(k, "--thrash-mb"))  { const char *v = NEXT(); if (!v){ usage(argv[0]); return 2; } c.thrash_mb = atoi(v); }
        else if (!strcmp(k, "--bdf"))        { const char *v = NEXT(); if (!v){ usage(argv[0]); return 2; } c.bdf = v; }
        else if (!strcmp(k, "--gated"))      { c.gated = 1; }
        else { usage(argv[0]); return 2; }
        #undef NEXT
    }

    /* Resolve the three roles. host2: forwarder = first toucher = f_cpu. */
    int survivor, second, evicted, first_toucher;
    if (c.build_device){
        survivor = c.keeper_cpu; second = -1; evicted = -1; first_toucher = c.keeper_cpu;
    } else {
        first_toucher = c.f_cpu; second = c.s_cpu;
        evicted  = c.evict_f ? c.f_cpu : c.s_cpu;
        survivor = c.evict_f ? c.s_cpu : c.f_cpu;
    }
    if (c.reader_cpu < 0)                        /* default reader: other socket, distinct core */
        c.reader_cpu = (node_of(survivor) == 0) ? 33 : 1;

    host_timer_calibrate();
    if (numa_available() < 0){ fprintf(stderr, "libnuma unavailable\n"); return 1; }
    tgen_handle_t h; int tgen_open_ok = 0;
    if (c.build_device){
        if (check_pcie_command(c.bdf) != 0) return 1;
        if (tgen_open(&h, c.bdf) != 0){ fprintf(stderr, "tgen_open(%s) failed\n", c.bdf); return 1; }
        (void)tgen_check_ready(&h); tgen_open_ok = 1;
    }

    /* One 4 KiB page: NUMA-bound, prefaulted, mlock'd, PA-resolved. A 4 KiB
     * request is exactly one page, so chunks[0] is the whole buffer. */
    plat_buf_t pagebuf, thrbuf = { 0 };
    if (plat_buf_alloc(&pagebuf, PAGE_SIZE, c.home_node, PLAT_PAGE_4K) != 0){
        fprintf(stderr, "numa_alloc_onnode(node %d) failed\n", c.home_node); return 1; }
    void *base = pagebuf.base;
    reset_lines(base);
    uint64_t phys = pagebuf.chunks[0].phys;

    /* Thrash buffer on the EVICTED core's socket (overrun that socket's LLC). */
    size_t tbytes = (size_t)(c.thrash_mb > 0 ? c.thrash_mb : 64) * 1024 * 1024;
    char *thrash = NULL;
    if (!c.build_device){
        if (plat_buf_alloc(&thrbuf, tbytes, node_of(evicted), PLAT_PAGE_4K) != 0){
            fprintf(stderr, "thrash alloc (%zu MB) failed\n", tbytes >> 20); return 1; }
        thrash = (char *)thrbuf.base;
        tbytes = thrbuf.bytes;
    }

    /* Every core that holds a copy or answers a snoop gets ONE pin+ramp before
     * any measurement. An un-ramped holder answers a cross-core snoop at DRAM
     * class, and the result reads as a coherence finding (plat_cpu.h trap a).
     * measure_* re-ramps right before each timed sweep. */
    { int roles[4] = { survivor, second, evicted, c.reader_cpu };
      for (int i = 0; i < 4; i++){
          if (roles[i] < 0) continue;
          int dup = 0;
          for (int j = 0; j < i; j++) if (roles[j] == roles[i]) dup = 1;
          if (dup) continue;
          uint64_t f = plat_cpu_pin_and_ramp(roles[i]);
          fprintf(stderr, "[freq] cpu%d ramp floor = %lu ns%s\n", roles[i],
                  (unsigned long)host_tsc_to_ns(f),
                  f ? "" : "  (PIN FAILED)");
      } }

    printf("host_s_sharer_evict_probe: build=%s home-node=%d "
           "f-cpu=%d s-cpu=%d keeper=%d evict=%s survivor=%d reader=%d "
           "reps=%d rounds=%d thrash=%dMB gated=%d bdf=%s\n",
           c.build_device ? "device" : "host2", c.home_node,
           c.f_cpu, c.s_cpu, c.keeper_cpu, c.evict_f ? "F" : "S", survivor, c.reader_cpu,
           c.reps, c.rounds, c.thrash_mb, c.gated, c.bdf);
    printf("topology: survivor on S%d, reader on S%d, evicted=%d (S%d), first_toucher(F)=%d\n",
           node_of(survivor), node_of(c.reader_cpu), evicted, c.build_device ? -1 : node_of(evicted), first_toucher);
    printf("page phys=0x%llx\n", (unsigned long long)phys);
    if (c.gated){ printf("READY\n"); fflush(stdout); plat_cli_wait_stdin(); }

    /* Timing axes (no PMON window): WRITE (E vs shared), LOCAL (survivor still holds?). */
    double w[NVAR], wlo[NVAR], whi[NVAR], lr[NVAR];
    for (int v = 0; v < NVAR; v++)
        w[v]  = measure_write(v, &c, &h, base, phys, thrash, tbytes, survivor, second, evicted, first_toucher, &wlo[v], &whi[v]);
    for (int v = 0; v < NVAR; v++)
        lr[v] = measure_read_cpu(v, &c, &h, base, phys, thrash, tbytes, survivor, second, evicted, first_toucher, survivor);
    /* DROP check (host2 only): the evicted core must MISS after the thrash; a hit
     * means the silent eviction did not take and the verdict is unreliable. */
    double drop_chk = -1.0;
    if (!c.build_device)
        drop_chk = measure_read_cpu(VAR_TEST, &c, &h, base, phys, thrash, tbytes, survivor, second, evicted, first_toucher, evicted);
    /* READ axis (PMON-gated under --gated): F vs S, plus resident-state read-out. */
    double rd[NVAR];
    for (int v = 0; v < NVAR; v++)
        rd[v] = measure_cross_read(v, &c, &h, base, phys, thrash, tbytes, survivor, second, evicted, first_toucher);

    printf("\n(1) WRITE — survivor store latency, median [p25,p75] ns  [E->M silent vs S/F->M upgrade]\n");
    for (int v = 0; v < NVAR; v++) printf("    %-6s %6.0f [%4.0f,%4.0f]\n", var_name[v], w[v], wlo[v], whi[v]);
    printf("(2) LOCAL — survivor load latency, median ns  [hit => survivor kept the line]\n");
    for (int v = 0; v < NVAR; v++) printf("    %-6s %6.0f\n", var_name[v], lr[v]);
    printf("(3) READ  — reader-socket load latency, median ns  [F forwards clean; S/E snoop]\n");
    for (int v = 0; v < NVAR; v++) printf("    %-6s %6.0f\n", var_name[v], rd[v]);
    if (!c.build_device)
        printf("(4) DROP  — evicted-core (cpu%d) post-thrash read = %.0f ns  [>> hit => silent drop took]\n",
               evicted, drop_chk);

    /* Verdict (host_s_build_state_probe 2x2): WRITE separates E from shared;
     * within shared, READ separates F (clean forward) from S (home snoop). */
    double ew = w[VAR_E_REF], er = rd[VAR_E_REF], sw = w[VAR_S_REF];
    printf("\nVERDICT (refs: E write %.0f / read %.0f ; S write %.0f):\n", ew, er, sw);
    {
        double tw = w[VAR_TEST], tr = rd[VAR_TEST], tl = lr[VAR_TEST];
        const char *st;
        if      (tl > 0.5 * (er > 0 ? er : 200))  st = "INVALID (survivor lost the line — thrash dropped the wrong copy)";
        else if (tw < 2.0 * ew)                    st = "E  (exclusive: silent write) — SURVIVOR PROMOTED";
        else if (tr < 0.85 * er)                   st = "F  (forwarder: write upgrades, read served clean)";
        else                                       st = "S  (no forwarder: write upgrades, read snoops like E)";
        printf("    TEST   write %.0f / read %.0f / local %.0f  ->  %s\n", tw, tr, tl, st);
        if (!c.build_device && drop_chk >= 0 && drop_chk < 80.0)
            printf("    [WARN] evicted-core read %.0f ns looks like a HIT — silent drop may NOT have taken; "
                   "raise --thrash-mb and re-check before trusting the verdict.\n", drop_chk);
        printf("    (same-socket TEST=E while cross-socket TEST=S => H-user: same-socket SF promotes the last sharer;\n"
               "     same-socket TEST=S while device TEST=E       => H-alt: explicit CleanEvict notifies the home.)\n");
    }
    if (c.gated){ printf("DONE\n"); fflush(stdout); plat_cli_wait_stdin(); }

    plat_buf_free(&thrbuf);
    plat_buf_free(&pagebuf);
    if (tgen_open_ok) tgen_close(&h);
    return 0;
}
