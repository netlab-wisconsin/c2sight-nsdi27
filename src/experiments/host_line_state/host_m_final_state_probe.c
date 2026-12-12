/*
 * host_m_final_state_probe.c — what state is a host M holder left in after a
 * device read (RdCurr / RdShared / RdOwn) of a host-DRAM-homed line?
 * Author: Peichen Guo <pguo36@wisc.edu>
 *
 * Question (device_read_remote_host_holder.md follow-up)
 * ------------------------------------------------------
 * The M-read sweep (latency_breakdown.md §12.4) shows every DRAM-home
 * `*.S?_M.CXL_R-nc` corner fits the E-twin formula incl. T_edwn — the M holder
 * is snooped for its dirty data on both sockets. What it does NOT tell us is
 * the holder's FINAL state: does it keep M (dirty snapshot forwarded, no
 * writeback — legal for RdCurr), get demoted to a clean state (writeback
 * happened: E if exclusivity kept, S if not), or lose the line?
 *
 * Two behavioural discriminators, both timed from the holder core:
 *   STORE test   re-store the line after the device op.
 *                  M/E kept -> silent local upgrade         (~22-26 ns)
 *                  demoted S -> ownership upgrade round trip (~70-150 ns)
 *                  lost      -> reclaim from device/DRAM     (>=300 ns)
 *   CLFLUSH test flush the line after the device op (fresh build, no re-store).
 *                Event 11 (event_11_dram_write_nailed): flushing a DIRTY line
 *                exposes the DRAM write req->ack (+~50 ns local) over a CLEAN
 *                flush. So flush ~= M_SOLO ref -> line still dirty (M kept);
 *                flush ~= E_SOLO ref -> the dirty data was already written
 *                back by the device op (holder demoted to a clean state).
 *
 * Arms: E_SOLO / M_SOLO are the clean/dirty references; M+RdCurr is the
 * question; M+RdShared (holder expected -> S, Rsp*Fwd*WB writeback) and
 * M+RdOwn (holder expected -> I) self-calibrate the demoted/lost signatures.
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
#include "platform/plat_ops.h"
#include "platform/plat_stats.h"
#include "platform/plat_timer.h"
#include "util.h"
#include "device/traffic_generator.h"
#include "device/hdm_discover.h"

#define LINE_SIZE 64u
#define PAGE_SIZE 4096u
#define NLINES    64u            /* lines per page -> 64 samples per rep */

typedef enum { V_E_SOLO=0, V_M_SOLO=1, V_M_RDCURR=2, V_M_RDSHARED=3,
               V_M_RDOWN=4, NVAR=5 } var_e;
static const char *var_name[NVAR] = {
    "E_SOLO", "M_SOLO", "M+RdCurr", "M+RdShared", "M+RdOwn" };

typedef struct {
    const char *bdf;
    int home_node;               /* NUMA node that homes the line          */
    int holder_cpu;              /* core that builds M and is re-timed     */
    int reps;                    /* repetitions; samples = reps * NLINES   */
    int hdm;                     /* 1 = line homed in device HDM           */
    int th;                      /* target_hdm for every tgen op (wedge!)  */
} cfg_t;

/* Plain pin: the holder is pin_and_ramp'd once in main() and re-ramped by
 * measure_* right before every timed sweep, so the per-build pin is cheap. */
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

/* Build the holder state, then apply the device op (host-DRAM PA, target_hdm=0). */
static void build_line(var_e v, const cfg_t*c, tgen_handle_t*h, void *base, uint64_t phys){
    host_op_result_t r; tgen_status_t st;
    pin_cpu(c->holder_cpu);
    if (v==V_E_SOLO){
        for (unsigned l=0;l<NLINES;l++) host_load_cacheable(lw(base,l),&r);   /* I->E, clean */
        _mm_mfence();
        return;
    }
    for (unsigned l=0;l<NLINES;l++) host_store_cacheable(lw(base,l),0xD1D70000ULL|l,&r); /* I->M, dirty */
    _mm_mfence();
    if      (v==V_M_RDCURR)   tgen_run_read(h, phys, NLINES, LINE_SIZE, TGEN_HINT_RD_NC,     c->th, &st);
    else if (v==V_M_RDSHARED) tgen_run_read(h, phys, NLINES, LINE_SIZE, TGEN_HINT_RD_SHARED, c->th, &st);
    else if (v==V_M_RDOWN)    tgen_run_read(h, phys, NLINES, LINE_SIZE, TGEN_HINT_RD_OWNED,  c->th, &st);
    _mm_mfence();
}

/* Samples are already in ns (host_tsc_to_ns applied per op), so the p50/p25/p75
 * come straight out of the distribution summary. */
static double med_of(uint64_t*s,int n,double*p25,double*p75){
    plat_dist_t d; plat_dist_u64(s,(size_t)n,&d);
    if (p25)*p25 = d.p25;
    if (p75)*p75 = d.p75;
    return d.p50;
}

/* STORE test: holder re-store latency. M/E->M silent; S->M upgrade; I->M reclaim. */
static double measure_store_ns(var_e v, const cfg_t*c, tgen_handle_t*h, void *base, uint64_t phys,
                               double*p25,double*p75){
    uint64_t *s = malloc(sizeof(uint64_t)*(size_t)c->reps*NLINES); int n=0;
    for (int rep=0; rep<c->reps; rep++){
        reset_lines(base);
        build_line(v,c,h,base,phys);          /* pins the holder internally */
        (void)plat_cpu_ramp();                   /* ramp right before timing */
        host_op_result_t r;
        for (unsigned l=0;l<NLINES;l++){ host_store_cacheable(lw(base,l),0x5A5A0000ULL|l,&r);
                                         s[n++]=host_tsc_to_ns(r.latency_ticks); }
    }
    double med = med_of(s,n,p25,p75); free(s); return med;
}

/* READ test: holder re-load latency on a fresh build. Any retained copy
 * (M/E/S) is a local hit (~22 ns); a lost line misses to home (DRAM/HDM
 * class). The held-vs-lost discriminator — store/flush cannot separate
 * S-clean from I on an HDM home (both are home-round-trip class). */
static double measure_read_ns(var_e v, const cfg_t*c, tgen_handle_t*h, void *base, uint64_t phys,
                              double*p25,double*p75){
    uint64_t *s = malloc(sizeof(uint64_t)*(size_t)c->reps*NLINES); int n=0;
    for (int rep=0; rep<c->reps; rep++){
        reset_lines(base);
        build_line(v,c,h,base,phys);
        (void)plat_cpu_ramp();
        host_op_result_t r;
        for (unsigned l=0;l<NLINES;l++){ host_load_cacheable(lw(base,l),&r);
                                         s[n++]=host_tsc_to_ns(r.latency_ticks); }
    }
    double med = med_of(s,n,p25,p75); free(s); return med;
}

/* CLFLUSH test: flush latency from the holder on a FRESH build (no re-store).
 * Dirty flush exposes the DRAM write (+~50 ns local, event 11); clean flush
 * does not. Distinguishes "M kept" from "writeback already done". */
static double measure_flush_ns(var_e v, const cfg_t*c, tgen_handle_t*h, void *base, uint64_t phys,
                               double*p25,double*p75){
    uint64_t *s = malloc(sizeof(uint64_t)*(size_t)c->reps*NLINES); int n=0;
    for (int rep=0; rep<c->reps; rep++){
        reset_lines(base);
        build_line(v,c,h,base,phys);
        (void)plat_cpu_ramp();
        for (unsigned l=0;l<NLINES;l++){
            _mm_mfence();
            uint64_t t0 = host_tsc_begin();
            _mm_clflush((const void*)lw(base,l));
            _mm_mfence();
            s[n++] = host_tsc_to_ns(host_tsc_end(t0));
        }
    }
    double med = med_of(s,n,p25,p75); free(s); return med;
}

static void usage(const char*p){
    fprintf(stderr,
      "Usage: sudo %s [--bdf BDF] [--home-node N | --hdm] [--holder-cpu N] [--reps N]\n"
      "  default: home-node=0 (S0 DRAM), holder-cpu=4 (S0), reps=12\n"
      "  home-node 0 + holder 4  = S0.S0_M.CXL_R-*    home-node 0 + holder 36 = S0.S1_M.CXL_R-*\n"
      "  home-node 1 + holder 4  = S1.S0_M.CXL_R-*    home-node 1 + holder 36 = S1.S1_M.CXL_R-*\n"
      "  --hdm      + holder 4  = HDM.S0_M.CXL_R-*   --hdm      + holder 36 = HDM.S1_M.CXL_R-*\n"
      "  --hdm discovers the CPU-less HDM node and sets target_hdm=1 on every device op.\n", p);
}

int main(int argc,char**argv){
    cfg_t c = { .bdf="0000:bd:00.1", .home_node=0, .holder_cpu=4, .reps=12, .hdm=0, .th=0 };
    for (int i=1;i<argc;i++){
        const char*k=argv[i];
        #define NEXT() (++i<argc?argv[i]:NULL)
        if      (!strcmp(k,"--bdf"))        { const char*v=NEXT(); if(!v){usage(argv[0]);return 2;} c.bdf=v; }
        else if (!strcmp(k,"--home-node"))  { const char*v=NEXT(); if(!v){usage(argv[0]);return 2;} c.home_node=atoi(v); }
        else if (!strcmp(k,"--hdm"))        { c.hdm=1; }
        else if (!strcmp(k,"--holder-cpu")) { const char*v=NEXT(); if(!v){usage(argv[0]);return 2;} c.holder_cpu=atoi(v); }
        else if (!strcmp(k,"--reps"))       { const char*v=NEXT(); if(!v){usage(argv[0]);return 2;} c.reps=atoi(v); }
        else { usage(argv[0]); return 2; }
        #undef NEXT
    }

    host_timer_calibrate();
    if (numa_available()<0){ fprintf(stderr,"libnuma unavailable\n"); return 1; }
    if (check_pcie_command(c.bdf)!=0) return 1;   /* prints the setpci fix on failure */

    if (c.hdm){
        if (hdm_discover(&c.home_node)!=0){ fprintf(stderr,"hdm_discover failed — no HDM node\n"); return 1; }
        c.th = 1;    /* THE wedge-avoidance invariant: HDM PA -> target_hdm=1, always */
    }

    tgen_handle_t h;
    if (tgen_open(&h,c.bdf)!=0){ fprintf(stderr,"tgen_open(%s) failed\n",c.bdf); return 1; }
    (void)tgen_check_ready(&h);

    void *base = c.hdm ? hdm_alloc(PAGE_SIZE, c.home_node)
                       : numa_alloc_onnode(PAGE_SIZE, c.home_node);
    if (!base){ fprintf(stderr,"alloc(node %d) failed\n",c.home_node); return 1; }
    madvise(base,PAGE_SIZE,MADV_NOHUGEPAGE); mlock(base,PAGE_SIZE);
    if (c.hdm && hdm_verify_page(base,c.home_node)!=0){
        fprintf(stderr,"page not on HDM node %d — refusing (target_hdm mismatch wedges the DCOH)\n",c.home_node);
        return 1;
    }
    reset_lines(base);
    uint64_t phys = (uint64_t)virt_to_phys(base);

    /* The holder is BOTH the timed thread and the snoop responder, so it must
     * be ramped before anything is measured; measure_* re-ramps per sweep. */
    { uint64_t f = plat_cpu_pin_and_ramp(c.holder_cpu);
      if (!f) { fprintf(stderr,"pin cpu %d failed\n", c.holder_cpu); return 1; }
      fprintf(stderr,"[freq] holder cpu%d ramp floor = %lu ns "
              "(<=26 = turbo-class; 44+ = downclocked, distrust the numbers)\n",
              c.holder_cpu, (unsigned long)host_tsc_to_ns(f)); }

    printf("host_m_final_state_probe: home-node=%d%s  holder=cpu%d (node %d)  bdf=%s\n"
           "  reps=%d  samples/arm=%d   page phys=0x%llx  target_hdm=%d\n\n",
           c.home_node, c.hdm?" (HDM)":"", c.holder_cpu, numa_node_of_cpu(c.holder_cpu), c.bdf,
           c.reps, c.reps*(int)NLINES, (unsigned long long)phys, c.th);

    double w[NVAR], wlo[NVAR], whi[NVAR], f[NVAR], flo[NVAR], fhi[NVAR];
    double rd[NVAR], rlo[NVAR], rhi[NVAR];
    for (int v=0; v<NVAR; v++) w[v]  = measure_store_ns((var_e)v,&c,&h,base,phys,&wlo[v],&whi[v]);
    for (int v=0; v<NVAR; v++) rd[v] = measure_read_ns ((var_e)v,&c,&h,base,phys,&rlo[v],&rhi[v]);
    for (int v=0; v<NVAR; v++) f[v]  = measure_flush_ns((var_e)v,&c,&h,base,phys,&flo[v],&fhi[v]);

    printf("(1) STORE test — holder re-store latency (median [p25,p75] ns)  [M/E silent | S upgrade | I reclaim]\n");
    for (int v=0; v<NVAR; v++)
        printf("    %-12s %6.0f [%4.0f,%4.0f] ns\n", var_name[v], w[v], wlo[v], whi[v]);
    printf("\n(2) READ test — holder re-load latency, fresh build (median [p25,p75] ns)  [hit = copy retained | miss = lost]\n");
    for (int v=0; v<NVAR; v++)
        printf("    %-12s %6.0f [%4.0f,%4.0f] ns\n", var_name[v], rd[v], rlo[v], rhi[v]);
    printf("\n(3) CLFLUSH test — holder flush latency, fresh build (median [p25,p75] ns)  [dirty writeback vs clean]\n");
    for (int v=0; v<NVAR; v++)
        printf("    %-12s %6.0f [%4.0f,%4.0f] ns\n", var_name[v], f[v], flo[v], fhi[v]);

    /* Classify the three device-op arms against the in-run references. */
    printf("\nVERDICT (home-node %d, holder cpu%d; refs: E store %.0f/read %.0f/flush %.0f, M store %.0f/read %.0f/flush %.0f):\n",
           c.home_node, c.holder_cpu, w[V_E_SOLO], rd[V_E_SOLO], f[V_E_SOLO],
           w[V_M_SOLO], rd[V_M_SOLO], f[V_M_SOLO]);
    for (int v=V_M_RDCURR; v<NVAR; v++){
        /* held = re-load is hit-class. Threshold self-calibrates against the
         * RdOwn arm (a known-invalidated line, the in-run miss reference):
         * a snoop may push the retained copy L1->L2 (+~25 ns), which is still
         * far below any miss. */
        int held   = rd[v] < 0.5*rd[V_M_RDOWN];
        int silent = w[v]  < 2.0*w[V_M_SOLO];
        int dirty  = (f[v]-f[V_E_SOLO]) > 0.5*(f[V_M_SOLO]-f[V_E_SOLO]);  /* closer to the M ref */
        const char *st;
        if      (!held)            st = "line LOST (re-load misses: holder invalidated)";
        else if (silent &&  dirty) st = "M KEPT (copy held, silent store, still dirty: no writeback)";
        else if (silent && !dirty) st = "demoted to E-clean (copy held, silent store, writeback done)";
        else                       st = "demoted to S-clean (copy held, store must upgrade, writeback done)";
        printf("    %-12s store %.0f / read %.0f / flush %.0f ns  ->  %s\n",
               var_name[v], w[v], rd[v], f[v], st);
    }

    munlock(base,PAGE_SIZE); numa_free(base,PAGE_SIZE);
    tgen_close(&h);
    return 0;
}
