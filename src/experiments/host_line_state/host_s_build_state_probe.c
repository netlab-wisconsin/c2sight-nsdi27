/*
 * host_s_build_state_probe.c — what cache state does the device-assisted host-S
 * construction REALLY leave on the keeper socket?
 * Author: Peichen Guo <pguo36@wisc.edu>
 *
 * Motivation
 * ----------
 * In cacheline_state_lat the cell  S0.S1_S.S0_R  is built by host_force_shared():
 *     1. keeper socket (S1) loads the line          -> sole cacher, E
 *     2. device RdShared over the line              -> keeper E->S, device S
 *     3. device flushes (CleanEvictNoData)          -> device drops its S copy
 * The intent is "line held by S1 alone, in S". But the chart's s1_pmon column
 * reads back llc_e, not llc_s. This probe answers, with a direct behavioural
 * test, whether after the transient device co-sharer self-evicts the keeper
 * line is Exclusive (E) or Shared (S).
 *
 * The test = the user's idea: "s1 writes, see if E or S".
 *   A store from the keeper behaves very differently by state:
 *     E -> M : silent local upgrade, no coherence traffic           -> FAST
 *     S -> M : must round-trip the home to take ownership AND snoop  -> SLOW
 *              -kill every co-sharer
 *   We time a keeper store under three builds on ONE physical page (home = host
 *   DRAM on the home socket):
 *     E_SOLO    keeper loads only.                       (E reference: sole owner)
 *     DEV_KEPT  keeper load + device RdShared, NO flush. (S reference: live device
 *                                                         co-sharer, i.e. "Sd")
 *     DEV_EVICT keeper load + device RdShared + flush.   (the S0.S1_S build)
 *   E_SOLO and DEV_KEPT bracket the fast/slow regimes; DEV_EVICT is classified
 *   against them.
 *
 * Why timing and not a CHA-PMON snoop counter: the device co-sharer lives on the
 * keeper's own socket and is killed via an H2D / CXL.cache snoop that
 * CHA_EV_SNOOPS_SENT does not observe (the known H2D blind spot), and a 60-CHA
 * LLC_LOOKUP sum over a wall-clock window is swamped by other-core background on
 * a busy socket. The store-completion latency captures the whole round-trip in
 * one clean, reproducible number. The chart's llc_e (measured by the full
 * cacheline_state_lat sweep harness) is the resident-state read-out; this probe
 * is the independent behavioural confirmation of what that E means.
 *
 * Needs root (pagemap + mlock) and the FPGA BAR armed
 * (sudo setpci -s <bdf> COMMAND=0x006). Home is host DRAM (target_hdm=0).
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

#include "platform/plat_cpu.h"
#include "platform/plat_mem.h"
#include "platform/plat_ops.h"
#include "platform/plat_stats.h"
#include "platform/plat_timer.h"
#include "util.h"
#include "device/traffic_generator.h"

#define LINE_SIZE 64u
#define PAGE_SIZE 4096u
#define NLINES    64u            /* lines per page -> 64 independent store samples / rep */

/* Variants 0..3 build host-S WITH the device (the legacy / reference builds).
 * Variants 4..6 are the new DEVICE-FREE construction (the two-core idea):
 *   H_2CORE  keeper loads (1st toucher), then a 2nd core on the SAME socket
 *            loads -> one copy F (the keeper, first toucher), one copy S.
 *            Both kept. This is the natural host-only Shared state.
 *   H_DROP_S host_evict_self drops the S copy (the 2nd toucher); keeper kept.
 *            Tests whether a lone surviving F is left, or silently promoted.
 *   H_DROP_F host_evict_self drops the F copy (the keeper / 1st toucher); the
 *            S copy survives. This answers BOTH user F-questions on the
 *            survivor: does the surviving S become a forwarder (F migrates)?
 *            does it upgrade to E? */
/* Variants 7..8 (group C, rd_curr_host_handling.md): build the device-free
 * two-core host-S, then let the DEVICE touch the line, and re-classify the host
 * copy. RDCURR (RdCurr) should leave host-S intact (read stays fast); RDOWN
 * (RdOwn) takes ownership and should invalidate the host copies (read goes slow). */
typedef enum { V_E_SOLO=0, V_DEV_KEPT=1, V_DEV_EVICT=2, V_DEV_FIRST=3,
               V_H_2CORE=4, V_H_DROP_S=5, V_H_DROP_F=6,
               V_H_2CORE_RDCURR=7, V_H_2CORE_RDOWN=8, NVAR=9 } var_e;
static const char *var_name[NVAR] = {
    "E_SOLO", "DEV_KEPT(Sd)", "DEV_EVICT(kR.dR.ev)", "DEV_FIRST(dR.kR.ev)",
    "H_2CORE(kR.cR)", "H_DROP_S(drop cosh)", "H_DROP_F(drop keeper)",
    "H_2CORE+RdCurr", "H_2CORE+RdOwn" };

typedef struct {
    const char *bdf;
    int home_node;               /* NUMA node that homes the line (DRAM)   */
    int keeper_cpu;              /* socket that builds, holds and stores the line */
    int cosharer_cpu;            /* 2nd core, SAME socket as keeper: device-free co-sharer */
    int reader_cpu;             /* the OTHER socket: reads the line for the op test */
    int reps;                    /* repetitions; samples = reps * NLINES   */
    void  *thrash;               /* >LLC buffer on the keeper socket, for host_evict_self */
    size_t thrash_bytes;
} cfg_t;

/* Role switches inside a build are plain pins: every participating core is
 * pin_and_ramp'd ONCE in main(), and the timed thread re-ramps right before it
 * measures. Ramping on every switch would cost seconds per line. */
static int pin_cpu(int cpu){
    if (plat_cpu_pin(cpu)!=0){ perror("sched_setaffinity"); return -1; }
    return 0;
}
static volatile uint64_t *lw(void *base,int line){ return (volatile uint64_t*)((char*)base+(size_t)line*LINE_SIZE); }

/* Global flush -> every line Invalid (start each build from a clean slate). */
static void reset_lines(void *base){
    for (unsigned l=0;l<NLINES;l++){ *lw(base,l)=0xA5A50000ULL|l; _mm_clflush((const void*)lw(base,l)); }
    _mm_mfence();
}
/* Construct the keeper-socket state. Mirrors host_force_shared() in
 * cacheline_state_latency.c: keeper load -> E; device RdShared -> keeper S /
 * device S; device flush -> device drops its S copy, keeper held alone. */
static void build_line(var_e v, const cfg_t*c, tgen_handle_t*h, void *base, uint64_t phys){
    host_op_result_t r; tgen_status_t st;
    if (v==V_H_2CORE || v==V_H_DROP_S || v==V_H_DROP_F
        || v==V_H_2CORE_RDCURR || v==V_H_2CORE_RDOWN){
        /* ── device-free host-only Shared (the two-core construction) ──────────
         * keeper (1st toucher) -> E, then a 2nd core on the SAME socket joins ->
         * keeper F / cosharer S. No CXL device, no UPI: both copies and the
         * forwarder live on one socket, so S0 and S1 builds are mirror-symmetric
         * (the device-free control for host_s_read_home_asymmetry.md). */
        pin_cpu(c->keeper_cpu);
        for (unsigned l=0;l<NLINES;l++) host_load_cacheable(lw(base,l),&r);   /* keeper -> E (1st = F) */
        _mm_mfence();
        pin_cpu(c->cosharer_cpu);
        for (unsigned l=0;l<NLINES;l++) host_load_cacheable(lw(base,l),&r);   /* cosharer joins -> keeper F / cosharer S */
        _mm_mfence();
        if (v==V_H_DROP_S){          /* drop the S copy (cosharer); keeper survives. Thrash on the cosharer core. */
            host_evict_self(c->thrash, c->thrash_bytes, &r);
            _mm_mfence();
        } else if (v==V_H_DROP_F){   /* drop the F copy (keeper); cosharer S survives. Thrash on the keeper core. */
            pin_cpu(c->keeper_cpu);
            host_evict_self(c->thrash, c->thrash_bytes, &r);
            _mm_mfence();
        } else if (v==V_H_2CORE_RDCURR){  /* device peeks (RdCurr): should NOT disturb host-S */
            tgen_run_read(h, phys, NLINES, LINE_SIZE, TGEN_HINT_RD_NC, 0, &st);
            _mm_mfence();
        } else if (v==V_H_2CORE_RDOWN){   /* device takes ownership (RdOwn): should invalidate host copies */
            tgen_run_read(h, phys, NLINES, LINE_SIZE, TGEN_HINT_RD_OWNED, 0, &st);
            _mm_mfence();
        }
        return;   /* measure_* repins to the writer/reader it needs */
    }
    if (v==V_DEV_FIRST){
        /* DEVICE reads the COLD line first (first/forward holder), THEN the keeper
         * reads (joins as co-sharer), THEN the device drops -> keeper left behind.
         * Tests whether construction order changes the leftover state (F vs E/S). */
        tgen_run_read(h, phys, NLINES, LINE_SIZE, TGEN_HINT_RD_SHARED, 0, &st);  /* device first holder */
        pin_cpu(c->keeper_cpu);
        for (unsigned l=0;l<NLINES;l++) host_load_cacheable(lw(base,l),&r);      /* keeper joins (shared) */
        _mm_mfence();
        for (unsigned l=0;l<NLINES;l++) tgen_ext_flush_line(h, phys+(uint64_t)l*LINE_SIZE, 0, &st);
        _mm_mfence();
        return;
    }
    pin_cpu(c->keeper_cpu);
    for (unsigned l=0;l<NLINES;l++) host_load_cacheable(lw(base,l),&r);     /* keeper -> E (keeper first) */
    _mm_mfence();
    if (v==V_E_SOLO) return;
    tgen_run_read(h, phys, NLINES, LINE_SIZE, TGEN_HINT_RD_SHARED, 0, &st);  /* keeper E->S, device S */
    if (v==V_DEV_KEPT) { _mm_mfence(); return; }                            /* live device co-sharer */
    for (unsigned l=0;l<NLINES;l++)                                          /* device drops its S    */
        tgen_ext_flush_line(h, phys + (uint64_t)l*LINE_SIZE, 0, &st);
    _mm_mfence();
}

/* The core that still HOLDS the line after the build, i.e. the one whose store
 * classifies the survivor's state. For H_DROP_F the keeper's F copy was evicted,
 * so the surviving holder is the cosharer; for every other build it is the
 * keeper. */
static int writer_cpu_for(var_e v, const cfg_t*c){
    return (v==V_H_DROP_F) ? c->cosharer_cpu : c->keeper_cpu;
}

/* Store latency from the surviving holder, median ns. E->M is a silent local
 * upgrade (fast); S->M / F->M eats a home round-trip + co-sharer snoop (slow). */
static double measure_store_ns(var_e v, const cfg_t*c, tgen_handle_t*h, void *base, uint64_t phys,
                              double*p25,double*p75){
    int wcpu = writer_cpu_for(v,c);
    uint64_t *s = malloc(sizeof(uint64_t)*(size_t)c->reps*NLINES); int n=0;
    for (int rep=0; rep<c->reps; rep++){
        pin_cpu(wcpu);
        reset_lines(base);
        build_line(v,c,h,base,phys);        /* pins internally; leaves on keeper/cosharer */
        pin_cpu(wcpu);                       /* repin to the surviving holder for the store */
        (void)plat_cpu_ramp();              /* ramp AFTER the build: a multi-ms host_evict_self
                                             * thrash on the OTHER core parks this one, inflating
                                             * the TSC bracket ~70 ns. Warm right before timing.
                                             * Scratch-line only -> does not disturb the test page. */
        host_op_result_t r;
        for (unsigned l=0;l<NLINES;l++){ host_store_cacheable(lw(base,l),0x5A5A0000ULL|l,&r);
                                         s[n++]=host_tsc_to_ns(r.latency_ticks); }
    }
    plat_dist_t d; plat_dist_u64(s,(size_t)n,&d);
    double med = d.p50;
    if (p25)*p25 = d.p25;
    if (p75)*p75 = d.p75;
    free(s); return med;
}

/* Op test: build the line on the keeper, then the OTHER socket READS it (the
 * chart's op). E/F both forward cache-to-cache; plain-S with no forwarder misses
 * to DRAM. Reproduces the chart's start_node->op_node read latency. Median ns. */
static double measure_read_ns(var_e v, const cfg_t*c, tgen_handle_t*h, void *base, uint64_t phys,
                             double*p25,double*p75){
    uint64_t *s = malloc(sizeof(uint64_t)*(size_t)c->reps*NLINES); int n=0;
    for (int rep=0; rep<c->reps; rep++){
        pin_cpu(c->reader_cpu);
        reset_lines(base);
        build_line(v,c,h,base,phys);                  /* build pins the keeper internally */
        pin_cpu(c->reader_cpu);
        (void)plat_cpu_ramp();                        /* ramp the READER AFTER the build: a
                                                       * host_evict_self thrash on another core
                                                       * parks the reader and inflates the TSC
                                                       * bracket ~70 ns. Scratch-line only. */
        host_op_result_t r;
        for (unsigned l=0;l<NLINES;l++){ host_load_cacheable(lw(base,l),&r);
                                         s[n++]=host_tsc_to_ns(r.latency_ticks); }
    }
    plat_dist_t d; plat_dist_u64(s,(size_t)n,&d);
    double med = d.p50;
    if (p25)*p25 = d.p25;
    if (p75)*p75 = d.p75;
    free(s); return med;
}

static void usage(const char*p){
    fprintf(stderr,
      "Usage: sudo %s [--bdf BDF] [--home-node N] [--keeper-cpu N] [--cosharer-cpu N]\n"
      "            [--reader-cpu N] [--thrash-mb N] [--reps N]\n"
      "  default: home-node=0 (S0 DRAM), keeper-cpu=32 (S1), cosharer = keeper+2 (same\n"
      "           socket), reader = the other socket, thrash-mb=96 (>60 MiB LLC), reps=12\n"
      "  keeper=cpu32 models S0.S1_S (keeper on remote socket).\n"
      "  keeper=cpu0  models S0.S0_S (keeper IS the home socket).\n"
      "  cosharer must be a DIFFERENT core on the SAME socket as keeper (device-free S).\n", p);
}

int main(int argc,char**argv){
    cfg_t c = { .bdf="0000:bd:00.1", .home_node=0, .keeper_cpu=32, .cosharer_cpu=-1,
                .reader_cpu=-1, .reps=12, .thrash=NULL, .thrash_bytes=0 };
    int thrash_mb = 96;          /* > 60 MiB per-socket LLC on this host */
    for (int i=1;i<argc;i++){
        const char*k=argv[i];
        #define NEXT() (++i<argc?argv[i]:NULL)
        if      (!strcmp(k,"--bdf"))         { const char*v=NEXT(); if(!v){usage(argv[0]);return 2;} c.bdf=v; }
        else if (!strcmp(k,"--home-node"))   { const char*v=NEXT(); if(!v){usage(argv[0]);return 2;} c.home_node=atoi(v); }
        else if (!strcmp(k,"--keeper-cpu"))  { const char*v=NEXT(); if(!v){usage(argv[0]);return 2;} c.keeper_cpu=atoi(v); }
        else if (!strcmp(k,"--cosharer-cpu")){ const char*v=NEXT(); if(!v){usage(argv[0]);return 2;} c.cosharer_cpu=atoi(v); }
        else if (!strcmp(k,"--reader-cpu"))  { const char*v=NEXT(); if(!v){usage(argv[0]);return 2;} c.reader_cpu=atoi(v); }
        else if (!strcmp(k,"--thrash-mb"))   { const char*v=NEXT(); if(!v){usage(argv[0]);return 2;} thrash_mb=atoi(v); }
        else if (!strcmp(k,"--reps"))        { const char*v=NEXT(); if(!v){usage(argv[0]);return 2;} c.reps=atoi(v); }
        else { usage(argv[0]); return 2; }
        #undef NEXT
    }
    if (c.reader_cpu<0) c.reader_cpu = (c.keeper_cpu==0) ? 32 : 0;   /* the other socket */

    host_timer_calibrate();
    if (numa_available()<0){ fprintf(stderr,"libnuma unavailable\n"); return 1; }
    if (check_pcie_command(c.bdf)!=0) return 1;   /* prints the setpci fix on failure */

    /* cosharer defaults to a second core on the keeper's socket. Must be a
     * DIFFERENT physical core on the SAME NUMA node, else the "two cores share"
     * build is not a same-socket Shared state. */
    int keeper_node = numa_node_of_cpu(c.keeper_cpu);
    if (c.cosharer_cpu<0) c.cosharer_cpu = c.keeper_cpu + 2;   /* +2 stays on-socket for 0/32 */
    if (c.cosharer_cpu==c.keeper_cpu || numa_node_of_cpu(c.cosharer_cpu)!=keeper_node){
        fprintf(stderr,"ERROR: cosharer cpu%d is not a distinct core on keeper's socket "
                "(node %d). Pass --cosharer-cpu.\n", c.cosharer_cpu, keeper_node);
        return 1;
    }

    tgen_handle_t h;
    if (tgen_open(&h,c.bdf)!=0){ fprintf(stderr,"tgen_open(%s) failed\n",c.bdf); return 1; }
    (void)tgen_check_ready(&h);

    /* One 4 KiB page, NUMA-bound + prefaulted + mlock'd + PA-resolved. 4 KiB is
     * exactly one page, so the chunk list is a single entry by construction. */
    plat_buf_t pagebuf, thrbuf;
    if (plat_buf_alloc(&pagebuf, PAGE_SIZE, c.home_node, PLAT_PAGE_4K) != 0){
        fprintf(stderr,"numa_alloc_onnode(node %d) failed\n",c.home_node); return 1; }
    void *base = pagebuf.base;
    reset_lines(base);
    uint64_t phys = pagebuf.chunks[0].phys;

    /* >LLC thrash buffer on the KEEPER socket, shared by host_evict_self for the
     * H_DROP_* builds (cosharer and keeper are on the same socket -> one buffer). */
    if (plat_buf_alloc(&thrbuf, (size_t)thrash_mb * 1024u * 1024u, keeper_node,
                       PLAT_PAGE_4K) != 0){
        fprintf(stderr,"numa_alloc_onnode(thrash, node %d, %d MiB) failed\n",keeper_node,thrash_mb); return 1; }
    c.thrash       = thrbuf.base;
    c.thrash_bytes = thrbuf.bytes;

    /* Every core that holds a copy or answers a snoop gets ONE pin+ramp here.
     * An un-ramped holder answers a snoop at DRAM class, which reads back as a
     * coherence result rather than as the downclock it is (plat_cpu.h trap a).
     * The per-measurement ramp inside measure_* handles re-parking after a
     * multi-ms thrash; this one covers the cold start. */
    { uint64_t fk = plat_cpu_pin_and_ramp(c.keeper_cpu);
      uint64_t fc = plat_cpu_pin_and_ramp(c.cosharer_cpu);
      uint64_t fr = plat_cpu_pin_and_ramp(c.reader_cpu);
      fprintf(stderr,"[freq] ramp floors ns: keeper=%lu cosharer=%lu reader=%lu "
              "(<=26 = turbo-class, 44+ = downclocked, distrust)\n",
              (unsigned long)host_tsc_to_ns(fk), (unsigned long)host_tsc_to_ns(fc),
              (unsigned long)host_tsc_to_ns(fr));
      if (!fk || !fc || !fr) fprintf(stderr,"[warn] a pin failed; see above\n"); }

    /* HW prefetchers OFF on every core that loads or stores a test line, for
     * the LIFETIME of the run. Added 2026-08-09, and it is a FIX, not a
     * hardening: the store discriminator this probe is built on is unreadable
     * without it. With the L2 stream prefetcher on, the sequential 64-line
     * store sweep lets the RFO prefetch run ahead of the stores — only the
     * first ~8 lines pay the true upgrade cost and the median collapses to
     * E-class. Measured that day, same build, same lines: median 23 ns with
     * prefetch on (verdict "E") vs 174 ns with it off (verdict "S"). Every
     * verdict this probe printed before this fix depended on whatever
     * prefetcher state the machine happened to be in. */
    long long pf_k = plat_cpu_prefetch_disable(c.keeper_cpu);
    long long pf_c = plat_cpu_prefetch_disable(c.cosharer_cpu);
    long long pf_r = plat_cpu_prefetch_disable(c.reader_cpu);
    if (pf_k < 0 || pf_c < 0 || pf_r < 0)
        fprintf(stderr,"[warn] prefetch disable failed on a core — store "
                "verdicts are then prefetcher-dependent and NOT trustworthy\n");

    printf("host_s_build_state_probe: home-node=%d  keeper=cpu%d  cosharer=cpu%d  reader=cpu%d\n"
           "  bdf=%s  reps=%d  samples/build=%d  thrash=%d MiB (node %d)\n",
           c.home_node,c.keeper_cpu,c.cosharer_cpu,c.reader_cpu,
           c.bdf,c.reps,c.reps*(int)NLINES,thrash_mb,keeper_node);
    printf("page phys=0x%llx\n\n",(unsigned long long)phys);

    double w[NVAR], wlo[NVAR], whi[NVAR], rd[NVAR], rlo[NVAR], rhi[NVAR];
    for (int v=0; v<NVAR; v++) w[v]  = measure_store_ns((var_e)v,&c,&h,base,phys,&wlo[v],&whi[v]);
    for (int v=0; v<NVAR; v++) rd[v] = measure_read_ns ((var_e)v,&c,&h,base,phys,&rlo[v],&rhi[v]);

    printf("(1) WRITE test — surviving-holder store latency (median [p25,p75] ns)  [E->M silent vs F/S->M upgrade]\n");
    for (int v=0; v<NVAR; v++)
        printf("    %-20s %6.0f [%4.0f,%4.0f] ns  (writer cpu%d)\n",
               var_name[v], w[v], wlo[v], whi[v], writer_cpu_for((var_e)v,&c));
    printf("\n(2) READ test — reader-socket load latency (median [p25,p75] ns)  [F forwards clean; E/S snoop]\n");
    for (int v=0; v<NVAR; v++)
        printf("    %-20s %6.0f [%4.0f,%4.0f] ns\n", var_name[v], rd[v], rlo[v], rhi[v]);

    /* Two axes pin the state. WRITE separates E (silent E->M) from shared-class
     * (must upgrade). Within shared-class, READ separates F (this cache is the
     * forwarder -> home serves clean -> fast read) from S (no forwarder -> home
     * snoops -> read ~ E). The forwarder is whoever touched the line FIRST. */
    double ew=w[V_E_SOLO], kw=w[V_DEV_KEPT], er=rd[V_E_SOLO];
    printf("\nVERDICT (keeper=cpu%d, %s; E ref: write %.0f ns / read %.0f ns):\n",
           c.keeper_cpu, c.keeper_cpu==0?"keeper IS the home socket":"keeper is the REMOTE socket", ew, er);
    for (int v=V_DEV_EVICT; v<NVAR; v++){
        const char *st;
        if      (w[v]  < 2.0*ew)  st = "E  (exclusive: silent write -> NOT Shared)";
        else if (w[v]  >= 0.7*kw) st = "S  (full slow upgrade: a live co-sharer is snooped)";
        else if (rd[v] < 0.85*er) st = "F  (shared-class; this cache forwards -> read served clean, fast)";
        else                      st = "S  (shared-class, no forwarder; read snoops like E)";
        printf("    %-20s write %.0f / read %.0f ns  ->  %s\n", var_name[v], w[v], rd[v], st);
    }
    printf("\n  device-free reading guide (the two-core construction):\n"
           "    H_2CORE  expect write SLOW + read FAST  => S held by the socket WITH an F forwarder (the target S).\n"
           "    H_DROP_S drop the S, keep keeper(F): read FAST & write not-silent => keeper still a working F, NOT promoted to E.\n"
           "    H_DROP_F drop the F, keep cosharer(S) [writer=cosharer]:\n"
           "             read FAST => F migrated to the survivor;  read SLOW => survivor is forwarder-less S.\n"
           "             write SILENT(<2x E) => survivor upgraded to E;  write SLOW => survivor stayed Shared.\n");

    /* Group C: does a device read disturb the host's S copy? Compare the host
     * READ latency of the plain two-core host-S against the same build after a
     * device RdCurr (should be untouched -> still fast) and after a device RdOwn
     * (device takes ownership -> host invalidated -> read goes slow). */
    double r2=rd[V_H_2CORE], rcur=rd[V_H_2CORE_RDCURR], rown=rd[V_H_2CORE_RDOWN];
    printf("\nGROUP C (rd_curr_host_handling.md) — does a device read disturb host-S?\n"
           "    H_2CORE         read %.0f ns   (host-S baseline, no device touch)\n"
           "    H_2CORE+RdCurr  read %.0f ns   -> %s\n"
           "    H_2CORE+RdOwn   read %.0f ns   -> %s\n",
           r2,
           rcur, (rcur < 1.5*r2) ? "host-S SURVIVED (read still fast: RdCurr left it alone)"
                                 : "host-S DISTURBED (read slowed)",
           rown, (rown > 2.0*r2) ? "host LOST the line (RdOwn took ownership: read slow)"
                                 : "host still holds it");

    if (pf_k >= 0) plat_cpu_prefetch_restore(c.keeper_cpu,   pf_k);
    if (pf_c >= 0) plat_cpu_prefetch_restore(c.cosharer_cpu, pf_c);
    if (pf_r >= 0) plat_cpu_prefetch_restore(c.reader_cpu,   pf_r);
    plat_buf_free(&thrbuf);
    plat_buf_free(&pagebuf);
    tgen_close(&h);
    return 0;
}
