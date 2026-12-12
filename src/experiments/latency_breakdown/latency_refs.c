/*
 * latency_refs.c — measure the platform reference latencies that anchor the
 * cacheline_state_latency bar charts (doc/opened_issues/cxl_cache_protocol_latency.md §6).
 *
 * Every reference is measured with the SAME timed bracket as the host corners
 * (host_load_cacheable / host_store_cacheable: lfence;rdtscp;lfence … op;
 * mfence … rdtscp;lfence), prefetchers off, on a pinned CPU, with the same
 * hot re-measure giving the in-situ bracket floor. References are therefore
 * directly comparable to the corner bars — including the floor they share.
 *
 * Reads:   r_l1          load-seeded line, measured load (L1 hit ≈ floor)
 *          r_l2          load-seeded + L1 set-conflict eviction → measured
 *                        load (L2 hit; splits T_req into core vs CHA legs,
 *                        doc/opened_issues/latency_breakdown.md §2)
 *          r_llc         load-seeded + CLDEMOTE → measured load (LLC hit)
 *          r_dram_local  clflushed line on the local node (DRAM read)
 *          r_dram_remote clflushed line on the remote node
 *          r_hdm         clflushed line on the HDM NUMA node (CXL.mem read)
 * Writes:  w_hit         store-seeded (M) line, measured store (L1 hit)
 *          w_llc         store-seeded + CLDEMOTE → measured store
 *          w_dram_local  clflushed local line, measured store (local RFO)
 *          w_dram_remote clflushed remote line (remote RFO)
 *          w_hdm         clflushed HDM line (CXL.mem store)
 * Event 1 (L1 hit) frame split (latency_breakdown event 1 / `T_floor`):
 *          r_nop          empty bracket — pure frame overhead, no memory op
 *          r_l1_chase256  256-hop dependent L1 pointer-chase (raw bracket ns)
 *          r_l1_chase1024 1024-hop dependent L1 pointer-chase (raw bracket ns)
 *          r_l1_dep       DERIVED per-hop pure L1 (sub-ns; see run_event1) —
 *                         the frame cancels in (chase1024−chase256)/768
 *
 * The core clock is pinned (cpufreq min=max) + turbo-ramped so the rdtscp
 * bracket (a fixed ~89 CORE cycles) is not inflated by a downclocked core.
 *
 * CLDEMOTE occupies a hint encoding (NOP on parts without the feature), so
 * the r_llc/w_llc rows are only meaningful when median ≫ floor — the CSV
 * carries the floor so consumers can check.
 *
 * Seed validation: MEM_LOAD_RETIRED.{L1_HIT,L2_HIT,L3_HIT,L3_MISS} are
 * counted (perf_event_open, this thread only) around the timed loop and
 * printed to stderr per ref — each seed has a crisp expected signature
 * (r_l2: L2_HIT ≈ half the timed loads, the hot re-measure is L1_HIT).
 * The CSV format is unchanged.
 *
 * Output: CSV (default stdout, --out FILE):
 *   ref,op,cpu,node,samples,median_ns,p25_ns,p75_ns,floor_ns
 */
#ifndef _GNU_SOURCE          /* the build already passes -D_GNU_SOURCE */
#define _GNU_SOURCE
#endif
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <unistd.h>
#include <numa.h>
#include <sys/mman.h>
#include <sys/ioctl.h>
#include <sys/syscall.h>
#include <linux/perf_event.h>
#include <errno.h>
#include <signal.h>
#include <immintrin.h>
#include "platform/plat_ops.h"
#include "platform/plat_timer.h"
#include "platform/plat_cpu.h"
#include "platform/plat_stats.h"
#include "device/hdm_discover.h"

#define LINE  64u
#define PAGE  4096u
#define GRP   16          /* lines per rep (one quarter page; no reuse)     */
#define REPS  16          /* reps per reference → 256 samples               */
#define NS    (GRP*REPS)
/* event 1 (L1 hit): dependent pointer-chase ring + no-load frame. One 4 KB
 * page = 64 lines, one line per L1 set (set index = PA[11:6]); a coprime
 * stride links them into a single non-sequential cycle so nothing runs ahead
 * of the dependency chain. Two hop counts let the frame cancel in the
 * difference. */
#define CHASE_LINES  64u
#define CHASE_STRIDE 23u          /* coprime to 64 → single cycle, non-adjacent */
#define CHASE_K1     256u
#define CHASE_K2     1024u
#define E1_REPS      256          /* samples for the frame/chase arrays         */
/* L1d (SPR Golden Cove): 48 KB, 12-way, 64 sets — set index = PA[11:6], a
 * page-offset field, so any 16 distinct 4 KB pages give 16 conflict lines
 * per set (≥ 12 ways evicts the target from L1; their L2 sets differ via
 * PA[16:12], so the target's L2 copy survives). */
#define EV_PAGES 16

/* Prefetcher control. The local copy this replaced wrote MSR 0x1a4 |= 0xF and
 * so left BIT 5 (the SPR L2 AMP prefetcher) running; plat_cpu writes 0x2f.
 * See plat_cpu.h trap (b) — with AMP alive, a walk of 16 lines inside one 4 KB
 * page is partly prefetched, which is exactly the shape run_ref() uses. */
static int       g_pf_cpu  = -1;
static long long g_pf_orig = -1;
static void prefetch_restore(void){
    if (g_pf_cpu >= 0) { plat_cpu_prefetch_restore(g_pf_cpu, g_pf_orig);
                         g_pf_cpu = -1; g_pf_orig = -1; }
}
/* Restore prefetcher MSR + cpufreq pin on every exit (atexit + SIGINT/SIGTERM)
 * so the machine is never left downclock-pinned or with prefetch off. */
static void refs_restore(void){ prefetch_restore(); plat_cpu_freq_restore_all(); }
static void refs_restore_sig(int sig){ refs_restore(); _exit(128+sig); }

static volatile uint64_t *lw(void*b,unsigned l){ return (volatile uint64_t*)((char*)b+l*LINE); }

/* Sustained measured loads on a scratch line — ramps the core to its real
 * operating clock (a plain rdtscp spin does not; see issue doc §10). The
 * sweep's corners measure right after ms-long busy constructions, so the
 * references warm the same way to land on the same floor. */
static void warm(uint64_t ns){
    static volatile uint64_t scratch[8] __attribute__((aligned(64)));
    host_op_result_t r; uint64_t t0=host_tsc_begin();
    do { for (int i=0;i<64;i++) host_load_cacheable(scratch,&r); }
    while (host_tsc_to_ns(host_tsc_end(t0)) < ns);
}

/* ---- seed validation: MEM_LOAD_RETIRED.* around the timed loop only ----
 * Raw core events (event 0xD1), this-thread, user-only. Group of 4; if any
 * open fails (perms / counter pressure) validation is skipped with a WARN
 * and the refs run unchanged. */
#define NPMU 4
static const struct { const char*name; uint64_t cfg; } PMU_EV[NPMU] = {
    { "l1_hit",  0x01D1 },   /* MEM_LOAD_RETIRED.L1_HIT  */
    { "l2_hit",  0x02D1 },   /* MEM_LOAD_RETIRED.L2_HIT  */
    { "l3_hit",  0x04D1 },   /* MEM_LOAD_RETIRED.L3_HIT  */
    { "l3_miss", 0x20D1 },   /* MEM_LOAD_RETIRED.L3_MISS */
};
static int pmu_fd[NPMU] = { -1, -1, -1, -1 };

static void pmu_open(void){
    for (int i=0;i<NPMU;i++){
        struct perf_event_attr a; memset(&a,0,sizeof a);
        a.size = sizeof a; a.type = PERF_TYPE_RAW; a.config = PMU_EV[i].cfg;
        a.disabled = 1; a.exclude_kernel = 1; a.exclude_hv = 1;
        pmu_fd[i] = (int)syscall(SYS_perf_event_open, &a, 0, -1,
                                 i ? pmu_fd[0] : -1, 0);
        if (pmu_fd[i] < 0){
            fprintf(stderr,"WARN: perf_event_open %s failed (%s); "
                    "seed validation off\n", PMU_EV[i].name, strerror(errno));
            for (int j=0;j<i;j++){ close(pmu_fd[j]); pmu_fd[j] = -1; }
            pmu_fd[0] = -1;
            return;
        }
    }
}
static void pmu_window(int on){
    if (pmu_fd[0] < 0) return;
    ioctl(pmu_fd[0], on ? PERF_EVENT_IOC_ENABLE : PERF_EVENT_IOC_DISABLE,
          PERF_IOC_FLAG_GROUP);
}
static void pmu_report(const char*ref, int timed_loads){
    if (pmu_fd[0] < 0) return;
    uint64_t v[NPMU] = {0};
    fprintf(stderr,"# pmu %-13s", ref);
    for (int i=0;i<NPMU;i++){
        if (read(pmu_fd[i], &v[i], sizeof v[i]) != sizeof v[i]) v[i] = 0;
        fprintf(stderr," %s=%lu", PMU_EV[i].name, (unsigned long)v[i]);
    }
    fprintf(stderr," (timed_loads=%d)\n", timed_loads);
    ioctl(pmu_fd[0], PERF_EVENT_IOC_RESET, PERF_IOC_FLAG_GROUP);
}

typedef enum { SEED_LOAD, SEED_LOAD_L1EVICT, SEED_LOAD_DEMOTE,
               SEED_STORE, SEED_STORE_DEMOTE, SEED_FLUSH } seed_e;

static char *g_evict;     /* EV_PAGES separate 4 KB pages, local node */

static void run_ref(FILE*out, const char*name, char op, int cpu, void*page, int node, seed_e seed){
    static uint64_t v1[NS], v2[NS];
    int n=0; host_op_result_t r;
    for (int rep=0; rep<REPS; rep++){
        warm(2000000ull);                          /* 2 ms per rep */
        /* init: deterministic value, line out of all caches */
        for (unsigned l=0;l<GRP;l++){ *lw(page,l)=0xA5A50000ull|l; _mm_clflush((const void*)lw(page,l)); }
        _mm_mfence();
        switch (seed){
        case SEED_LOAD:
        case SEED_LOAD_L1EVICT:
        case SEED_LOAD_DEMOTE:
            for (unsigned l=0;l<GRP;l++) host_load_cacheable(lw(page,l),&r);
            break;
        case SEED_STORE:
        case SEED_STORE_DEMOTE:
            for (unsigned l=0;l<GRP;l++) host_store_cacheable(lw(page,l),0x5A5A0000ull|l,&r);
            break;
        case SEED_FLUSH: break;                    /* init already flushed   */
        }
        _mm_mfence();
        if (seed==SEED_LOAD_DEMOTE || seed==SEED_STORE_DEMOTE){
            for (unsigned l=0;l<GRP;l++)
                __asm__ __volatile__("cldemote (%0)" :: "r"(lw(page,l)) : "memory");
            _mm_mfence();
        }
        if (seed==SEED_LOAD_L1EVICT && g_evict){
            /* ≥12 same-L1-set loads per target line drop the targets to L2 */
            for (unsigned p=0;p<EV_PAGES;p++)
                for (unsigned l=0;l<GRP;l++)
                    host_load_cacheable((volatile uint64_t*)
                        (g_evict + (size_t)p*PAGE + (size_t)l*LINE), &r);
            _mm_mfence();
        }
        pmu_window(1);
        for (unsigned l=0;l<GRP;l++){
            if (op=='R'){ host_load_cacheable (lw(page,l),&r); v1[n]=r.latency_ticks;
                          host_load_cacheable (lw(page,l),&r); v2[n++]=r.latency_ticks; }
            else        { host_store_cacheable(lw(page,l),0xCCCC0000ull|l,&r); v1[n]=r.latency_ticks;
                          host_store_cacheable(lw(page,l),0xCCCC0000ull|l,&r); v2[n++]=r.latency_ticks; }
        }
        pmu_window(0);
    }
    pmu_report(name, 2*n);
    /* v1 = the cold (seeded-state) measure, v2 = the hot re-measure whose p50
     * is the in-situ bracket floor. plat_dist_u64 sorts a COPY, so v1/v2 stay
     * in sample order — nothing here needs them sorted, and the next rep
     * overwrites them anyway. */
    plat_dist_t d1, d2;
    plat_dist_u64(v1, (size_t)n, &d1);
    plat_dist_u64(v2, (size_t)n, &d2);
    fprintf(out,"%s,%c,%d,%d,%d,%lu,%lu,%lu,%lu\n", name, op, cpu, node, n,
            (unsigned long)host_tsc_to_ns((uint64_t)d1.p50),
            (unsigned long)host_tsc_to_ns((uint64_t)d1.p25),
            (unsigned long)host_tsc_to_ns((uint64_t)d1.p75),
            (unsigned long)host_tsc_to_ns((uint64_t)d2.p50));
    fflush(out);
}

/* event 1 (L1 hit): isolate the pure L1-hit time from the measurement frame.
 *   r_nop          — the bracket with NO memory op (pure frame overhead)
 *   r_l1_chase256  — raw 256-hop dependent-chase bracket (ns)
 *   r_l1_chase1024 — raw 1024-hop dependent-chase bracket (ns)
 *   r_l1_dep       — DERIVED per-hop pure L1 (sub-ns). median_ns = two-K
 *                    estimate (T_K2−T_K1)/(K2−K1), where the frame cancels;
 *                    p25/p75_ns = per-hop band from the K2 distribution;
 *                    floor_ns = single-K1 cross-check (T_K1−r_nop)/K1.
 * A lone independent load hides behind the fence/rdtscp overhead, so the
 * chase (each load's address depends on the last) is what puts the L1 access
 * on the critical path. MEM_LOAD_RETIRED.L1_HIT ≈ hops confirms the path. */
static void run_event1(FILE*out, int cpu, int node){
    void*page = numa_alloc_onnode(PAGE,node);
    if (!page){ fprintf(stderr,"WARN: event1 ring alloc failed; skipping r_nop/r_l1_dep\n"); return; }
    madvise(page,PAGE,MADV_NOHUGEPAGE); mlock(page,PAGE);
    char*base=(char*)page;
    unsigned order[CHASE_LINES];
    for (unsigned j=0;j<CHASE_LINES;j++) order[j]=(j*CHASE_STRIDE)%CHASE_LINES;
    for (unsigned j=0;j<CHASE_LINES;j++){
        void*cur =base+(size_t)order[j]*LINE;
        void*next=base+(size_t)order[(j+1)%CHASE_LINES]*LINE;
        *(void**)cur=next;                              /* 8-byte next-ptr per line */
    }
    void*const*head=(void*const*)(base+(size_t)order[0]*LINE);

    static uint64_t Tn[E1_REPS], T1[E1_REPS], T2[E1_REPS];
    host_op_result_t r;
    for (int rep=0;rep<E1_REPS;rep++){
        warm(2000000ull);                               /* 2 ms: hold turbo */
        host_load_chase(head,CHASE_LINES*4,&r);         /* prime ring into L1 (untimed) */
        pmu_window(1);
        host_nop_bracket(&r);            Tn[rep]=r.latency_ticks;
        host_load_chase(head,CHASE_K1,&r); T1[rep]=r.latency_ticks;
        host_load_chase(head,CHASE_K2,&r); T2[rep]=r.latency_ticks;
        pmu_window(0);
    }
    pmu_report("r_l1_dep",(int)(E1_REPS*(CHASE_K1+CHASE_K2)));
    plat_dist_t dn, d1, d2;
    plat_dist_u64(Tn,E1_REPS,&dn);
    plat_dist_u64(T1,E1_REPS,&d1);
    plat_dist_u64(T2,E1_REPS,&d2);
    fprintf(out,"r_nop,R,%d,%d,%d,%lu,%lu,%lu,%lu\n", cpu,node,E1_REPS,
        (unsigned long)host_tsc_to_ns((uint64_t)dn.p50),(unsigned long)host_tsc_to_ns((uint64_t)dn.p25),
        (unsigned long)host_tsc_to_ns((uint64_t)dn.p75),(unsigned long)host_tsc_to_ns((uint64_t)dn.p50));
    fprintf(out,"r_l1_chase256,R,%d,%d,%d,%lu,%lu,%lu,%lu\n", cpu,node,E1_REPS,
        (unsigned long)host_tsc_to_ns((uint64_t)d1.p50),(unsigned long)host_tsc_to_ns((uint64_t)d1.p25),
        (unsigned long)host_tsc_to_ns((uint64_t)d1.p75),(unsigned long)host_tsc_to_ns((uint64_t)d1.p50));
    fprintf(out,"r_l1_chase1024,R,%d,%d,%d,%lu,%lu,%lu,%lu\n", cpu,node,E1_REPS,
        (unsigned long)host_tsc_to_ns((uint64_t)d2.p50),(unsigned long)host_tsc_to_ns((uint64_t)d2.p25),
        (unsigned long)host_tsc_to_ns((uint64_t)d2.p75),(unsigned long)host_tsc_to_ns((uint64_t)d2.p50));
    /* derived per-hop (sub-ns) — compute from raw ticks to avoid integer-ns
     * rounding; tpns = ticks/ns (~2.4 on SPR). */
    double tpns=host_timer_tsc_per_ns(); if (tpns<=0) tpns=1;
    double ph_2k =(d2.p50-d1.p50)/tpns/(double)(CHASE_K2-CHASE_K1);
    double ph_k1 =(d1.p50-dn.p50)/tpns/(double)CHASE_K1;
    double ph_p25=(d2.p25-dn.p50)/tpns/(double)CHASE_K2;
    double ph_p75=(d2.p75-dn.p50)/tpns/(double)CHASE_K2;
    fprintf(out,"r_l1_dep,R,%d,%d,%d,%.4f,%.4f,%.4f,%.4f\n", cpu,node,E1_REPS,
        ph_2k,ph_p25,ph_p75,ph_k1);
    fflush(out);
    munlock(page,PAGE); numa_free(page,PAGE);
}

static void usage(const char*a0){
    fprintf(stderr,"Usage: sudo %s [--cpu N] [--node-local N] [--node-remote N]\n"
                   "            [--hdm-node N | --no-hdm] [--out FILE]\n"
                   "  defaults: cpu=0, node-local=node(cpu), node-remote=other, hdm auto-discover\n",a0);
}

int main(int argc,char**argv){
    int cpu=0, node_local=-1, node_remote=-1, hdm_node=-1, no_hdm=0;
    const char*out_path=NULL;
    for (int i=1;i<argc;i++){
        #define NEXT() (i+1<argc?argv[++i]:NULL)
        if      (!strcmp(argv[i],"--cpu"))        { const char*v=NEXT(); if(!v){usage(argv[0]);return 2;} cpu=atoi(v); }
        else if (!strcmp(argv[i],"--node-local")) { const char*v=NEXT(); if(!v){usage(argv[0]);return 2;} node_local=atoi(v); }
        else if (!strcmp(argv[i],"--node-remote")){ const char*v=NEXT(); if(!v){usage(argv[0]);return 2;} node_remote=atoi(v); }
        else if (!strcmp(argv[i],"--hdm-node"))   { const char*v=NEXT(); if(!v){usage(argv[0]);return 2;} hdm_node=atoi(v); }
        else if (!strcmp(argv[i],"--no-hdm"))     { no_hdm=1; }
        else if (!strcmp(argv[i],"--out"))        { out_path=NEXT(); if(!out_path){usage(argv[0]);return 2;} }
        else { usage(argv[0]); return 2; }
        #undef NEXT
    }
    if (plat_cpu_pin(cpu)!=0){ perror("plat_cpu_pin"); return 1; }
    if (node_local<0)  node_local = numa_node_of_cpu(cpu);
    if (node_local<0)  node_local = 0;
    if (node_remote<0) node_remote = (node_local==0)?1:0;
    host_timer_calibrate();
    /* Pin the core clock (cpufreq min=max) so the rdtscp bracket — a fixed
     * ~89 CORE cycles — is not inflated by a downclocked core (44 ns @2 GHz vs
     * 22 ns @4 GHz). Best-effort; warns if not root. Restored on every exit. */
    plat_cpu_freq_pin(cpu);
    atexit(refs_restore);
    signal(SIGINT, refs_restore_sig); signal(SIGTERM, refs_restore_sig);

    void*p_local  = numa_alloc_onnode(PAGE,node_local);
    void*p_remote = numa_alloc_onnode(PAGE,node_remote);
    if (!p_local || !p_remote){ fprintf(stderr,"page alloc failed\n"); return 1; }
    madvise(p_local ,PAGE,MADV_NOHUGEPAGE); mlock(p_local ,PAGE);
    madvise(p_remote,PAGE,MADV_NOHUGEPAGE); mlock(p_remote,PAGE);
    g_evict = numa_alloc_onnode((size_t)EV_PAGES*PAGE,node_local);
    if (g_evict){
        madvise(g_evict,(size_t)EV_PAGES*PAGE,MADV_NOHUGEPAGE);
        mlock(g_evict,(size_t)EV_PAGES*PAGE);
        memset(g_evict,0x5A,(size_t)EV_PAGES*PAGE);   /* fault pages in */
    } else fprintf(stderr,"WARN: evict-buffer alloc failed; r_l2 will read as r_l1\n");
    pmu_open();
    void*p_hdm=NULL;
    if (!no_hdm){
        if (hdm_node<0 && hdm_discover(&hdm_node)!=0) hdm_node=-1;
        if (hdm_node>=0){
            p_hdm = hdm_alloc(PAGE,hdm_node);
            if (p_hdm && hdm_verify_page(p_hdm,hdm_node)!=0){
                fprintf(stderr,"WARN: HDM page landed off node %d; skipping HDM refs\n",hdm_node);
                hdm_free(p_hdm,PAGE); p_hdm=NULL;
            }
            if (p_hdm) mlock(p_hdm,PAGE);
        }
    }

    FILE*out = out_path ? fopen(out_path,"w") : stdout;
    if (!out){ perror("fopen --out"); return 1; }
    g_pf_cpu = cpu;
    g_pf_orig = plat_cpu_prefetch_disable(cpu);
    if (g_pf_orig < 0) fprintf(stderr,"WARN: cannot disable prefetchers on cpu%d (refs may be optimistic)\n",cpu);

    fprintf(out,"ref,op,cpu,node,samples,median_ns,p25_ns,p75_ns,floor_ns\n");
    /* Ramp the (pinned) core to turbo and report the achieved bracket floor —
     * the validity reference for the references' floor_ns. */
    { uint64_t fl=plat_cpu_pin_and_ramp(cpu);
      if (fl==0) { fprintf(stderr,"pin cpu %d failed\n",cpu); return 1; }
      fprintf(stderr,"# freq: op cpu%d ramped; bracket floor=%lu ns (turbo ~22, base ~44)\n",
              cpu,(unsigned long)host_tsc_to_ns(fl)); }
    run_event1(out,cpu,node_local);               /* r_nop / r_l1_chase{256,1024} / r_l1_dep */
    run_ref(out,"r_l1"         ,'R',cpu,p_local ,node_local ,SEED_LOAD);
    if (g_evict)
        run_ref(out,"r_l2"     ,'R',cpu,p_local ,node_local ,SEED_LOAD_L1EVICT);
    run_ref(out,"r_llc"        ,'R',cpu,p_local ,node_local ,SEED_LOAD_DEMOTE);
    run_ref(out,"r_dram_local" ,'R',cpu,p_local ,node_local ,SEED_FLUSH);
    run_ref(out,"r_dram_remote",'R',cpu,p_remote,node_remote,SEED_FLUSH);
    if (p_hdm) run_ref(out,"r_hdm",'R',cpu,p_hdm,hdm_node,SEED_FLUSH);
    run_ref(out,"w_hit"        ,'W',cpu,p_local ,node_local ,SEED_STORE);
    run_ref(out,"w_llc"        ,'W',cpu,p_local ,node_local ,SEED_STORE_DEMOTE);
    run_ref(out,"w_dram_local" ,'W',cpu,p_local ,node_local ,SEED_FLUSH);
    run_ref(out,"w_dram_remote",'W',cpu,p_remote,node_remote,SEED_FLUSH);
    if (p_hdm) run_ref(out,"w_hdm",'W',cpu,p_hdm,hdm_node,SEED_FLUSH);

    prefetch_restore();
    if (out!=stdout) fclose(out);
    munlock(p_local,PAGE);  numa_free(p_local,PAGE);
    munlock(p_remote,PAGE); numa_free(p_remote,PAGE);
    if (g_evict){ munlock(g_evict,(size_t)EV_PAGES*PAGE);
                  numa_free(g_evict,(size_t)EV_PAGES*PAGE); }
    if (p_hdm){ munlock(p_hdm,PAGE); hdm_free(p_hdm,PAGE); }
    return 0;
}
