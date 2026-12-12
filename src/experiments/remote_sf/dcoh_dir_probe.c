/**
 * File: src/experiments/remote_sf/dcoh_dir_probe.c
 * Author: Peichen Guo (harness scaffolded with Claude)
 * Email: pguo36@wisc.edu
 * Description:
 *   T-L2 / T-L1 for doc/opened_issues/device_hdm_directory.md ("Where is the
 *   directory?"): a finite HDM-specific residency cap on host-held HDM copies, and
 *   — the dual-socket variant — whether the enforcing structure is GLOBAL (one
 *   device DCOH directory, shared across host sockets) or PER-SOCKET (each host
 *   socket's LLC / a host-side per-socket filter).
 *
 *   HOST-ONLY. Host writes/reads HDM (or host-DRAM) VAs over CXL.mem — no traffic
 *   generator, no MMIO, no target_hdm, no PMON. Signal = victim re-read LATENCY
 *   (host-cache HIT ~50 ns vs dropped -> home fetch: HDM device ~600 ns / host DRAM
 *   ~150-210 ns).
 *
 *   Method: hold V victim lines on VICTIM_CPU (its socket caches them), then write N
 *   distinct OTHER lines from FILL_CPU (its socket caches those), then re-read the
 *   victims on VICTIM_CPU.
 *     - fill_cpu == victim_cpu (same socket): reproduces the single-socket cap.
 *     - fill_cpu on the OTHER socket (cross-socket): does the far socket's fill evict
 *       the near socket's victim?
 *         evict  => the enforcing structure is SHARED across sockets  => DEVICE (global)
 *         survive=> it is PER-SOCKET (host LLC / per-socket host filter)
 *   The victim NODE and fill NODE are independent so host-DRAM controls can keep the
 *   two sockets' traffic in separate home agents (fill-node = socket-1-local).
 *
 *   Usage (capacity sweep — the original T-L2 mode):
 *     sudo bin/dcoh_dir_probe [--victim-node N|-1(=HDM auto)] [--victim-cpu C]
 *          [--fill-node N|-1(=victim-node)] [--fill-cpu C] [--victims V]
 *          [--max-lines N] [--reps R] [--slow-ns T] [--label STR]
 *          [--sweep a,b,c] [--page 4K|2M] [--bi-pmon]
 *
 *   Two options decide whether the sweep can report a capacity as ONE NUMBER
 *   rather than a threshold-crossing bracket:
 *     --page 2M   PA-contiguous fill => every set of a physically-indexed
 *                 tracker fills uniformly => the transition is one way wide.
 *                 On 4 KiB pages the sets fill binomially and the curve is a
 *                 ramp whose crossing point moves with the threshold you pick.
 *     --bi-pmon   count the back-invalidations directly (home SENDS a snoop,
 *                 the caching socket RECEIVES it) instead of inferring them
 *                 from 64 victims' latency. Predicts max(0, N-C) => the
 *                 x-intercept is the capacity.
 *
 *   Bucket-8 Remote-SF modes (doc/closed_issues/events_verify/event_29_30_31_remote_sf.md):
 *     --step0      entry-lifecycle gate: does a Remote-SF entry survive a silent
 *                  evict / CLFLUSH of the S0 copy? (Model S vs U) — RAN: Model S,
 *                  the Remote SF is LAZILY MAINTAINED.
 *     --optime     op-A (S0 re-read -> event 30 install premium 75 ns) + op-B
 *                  (S1 read -> event 29 spurious snoop 79 ns), interleaved,
 *                  freqpinned, robust p25/med/p75; --memtype {hdm,dram} noise twin,
 *                  --pctile, --perop-csv <path>.
 *     --snoop-cha  which CHA EMITS the stale-entry snoop = which holds the entry;
 *                  distributed vs single Remote SF. --victim-cpu (S0) --probe-cpu (S1).
 */
#include <errno.h>
#include <immintrin.h>
#include <numa.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

#include "platform/plat_cpu.h"
#include "platform/plat_mem.h"
#include "platform/plat_ops.h"
#include "platform/plat_pmon_cha.h"
#include "platform/plat_stats.h"
#include "platform/plat_timer.h"
#include "device/hdm_discover.h"
#include "platform/plat_msr.h"

#define LINE 64u
#define PAGE 4096u

static volatile uint64_t g_sink = 0;
static uint64_t g_slow_override = 0;

/* ---- CHA-PMON back-invalidation witness (--bi-pmon) ------------------------
 * Counts the back-invalidations DIRECTLY instead of inferring them from victim
 * latency. A Remote-SF capacity eviction is physically a snoop: the home (the
 * HDM's home agent, on socket 1) must invalidate the remote copy it is about to
 * stop tracking, so it SENDS a snoop that socket 0 RECEIVES.
 *
 *   ctr0 TOR_INSERTS.IPQ  read on socket 0 = snoops RECEIVED by the caching socket
 *   ctr1 SNOOPS_SENT.ALL  read on socket 1 = snoops SENT by the home
 *   ctr2 SF_EVICTION      the "is this really the LOCAL per-CHA SF?" control —
 *                         it should stay flat while ctr0/ctr1 climb
 *   ctr3 CLOCKTICKS       shutter validator (a zero here means the window never
 *                         opened, which a stale global freeze bit would otherwise hide)
 *
 * WHY THIS IS A BETTER CAPACITY INSTRUMENT THAN THE VICTIM VOTE. The victim vote
 * can only see the 64 victims, so it reports a FRACTION and needs a threshold.
 * The counter sees every back-invalidation the fill causes — including the fill
 * evicting its own earlier lines — so once N passes the capacity C the count
 * should grow as (N - C) and the x-intercept of that line IS C, as one number.
 *
 * THE SHUTTER IS OPEN OVER THE FILL ONLY. The victim store and the timed
 * victim re-read stay frozen: the re-read of an evicted victim fetches across
 * CXL.mem and would add its own uncore traffic to the window we are attributing
 * to capacity pressure. (The old --sf-pmon bracketed the whole rep and
 * programmed SF_EVICTION/LLC_VICTIMS, which are the LOCAL per-CHA SF and the
 * LLC — neither is the Remote SF in the HA, so it had no witness at all.) */
#define BI_NSLOT 4
enum { BI_IPQ=0, BI_SNP, BI_SFEV, BI_CLK };
static const plat_cha_evt_t BI_SLOT[BI_NSLOT] = {
    { "TOR_INSERTS.IPQ", CHA_EV_TOR_INSERTS, TOR_UMASK_IPQ,
      (uint64_t)TOR_XTRA_NOFILT << TOR_XTRA_SHIFT },        /* snoops received @S0 */
    { "SNOOPS_SENT.ALL", CHA_EV_SNOOPS_SENT,
      SNOOPS_SENT_PMON_UMASK_ALL_MASK, 0 },                 /* snoops sent     @S1 */
    { "SF_EVICTION",     CHA_EV_SF_EVICTION, 0x02, 0 },     /* local-SF control    */
    { "CLOCKTICKS",      CHA_EV_CLOCKTICKS,  0x00, 0 },     /* shutter validator   */
};
static int g_bipmon = 0;
static uint64_t g_bi[2][BI_NSLOT];        /* per-socket sums over a measure_N */

#define PM_NSLOT 3
/* One CHA-PMON handle for both sockets. plat_pmon_cha replaces the hand-rolled
 * g_msrfd[2] / pm_program / pm_sum block; the one behavioural difference is
 * that plat_cha_delta() masks each read-back to the architectural 48 bits
 * before subtracting, so a glitched read can no longer inject ~10^16 into a
 * per-socket sum. Every plat_cha_* call tolerates a NULL handle, so a failed
 * open degrades to zero counters exactly as the old fd<0 path did. */
static plat_cha_t *g_cha = NULL;
static void pm_freeze(int f){ plat_cha_shutter(g_cha, f); }

/* Per-socket sum of every CHA's counters, snapshot-to-delta against zero.
 * plat_cha_program() zeroes the counters, so a raw snapshot IS the running
 * total; routing it through plat_cha_delta() is what applies the 48-bit mask.
 * Callers still difference two of these (baseline / after) as before.
 * @nslot lets the 3-slot step0/optime programming and the 4-slot back-
 * invalidation witness share one reader. */
static void pm_sum_n(uint64_t *out, int nslot){
    plat_cha_snap_t zero, now; plat_cha_delta_t d;
    memset(&zero,0,sizeof zero);
    plat_cha_snap(g_cha,&now);
    plat_cha_delta(&zero,&now,&d);
    for(int s=0;s<2;s++) for(int e=0;e<nslot;e++)
        out[s*nslot+e]=(uint64_t)plat_cha_sum(&d,s,e);
}
static void pm_sum(uint64_t out[2][PM_NSLOT]){ pm_sum_n(&out[0][0], PM_NSLOT); }

static uint64_t med_ns(const uint64_t *t, long n);   /* fwd decl (defined below) */

/* Pin the calling thread to @cpu, ramp the CORE to its top P-state, and report
 * the achieved rdtscp bracket floor on stderr. THE entry point for a thread
 * that is timed, holds a line, or answers a snoop: <= PLAT_CPU_TURBO_FLOOR_NS
 * means the numbers from that core are trustworthy, 44+ ns means the core is
 * downclocked and the bar is partly clock, not protocol. */
static void ramp_report(const char *tag, int cpu){
    uint64_t fl = plat_cpu_pin_and_ramp(cpu);
    if(!fl){ fprintf(stderr,"# freq: %s cpu%d PIN FAILED\n",tag,cpu); return; }
    uint64_t ns = host_tsc_to_ns(fl);
    fprintf(stderr,"# freq: %s cpu%d ramped, bracket floor=%lu ns%s\n",
            tag,cpu,(unsigned long)ns,
            ns<=PLAT_CPU_TURBO_FLOOR_NS ? ""
              : "  WARNING: core downclocked, distrust these latencies");
}

/* ---- Step 0 (--step0): the entry-lifecycle gate for Bucket 8 ----------------
 * Does a Remote-SF entry (S1 HA, tracking an S0 copy of an HDM line) survive a
 * SILENT eviction of that S0 copy? Counted, not timed.
 *   ctr0 = TOR_INSERTS.IPQ  (remote-socket snoops RECEIVED) — read on S0
 *   ctr1 = SNOOPS_SENT.ALL  (snoops SENT by the home)       — read on S1
 *   ctr2 = CLOCKTICKS (validator)
 * Four line classes, fresh lines per rep so every probe read misses in S1 and
 * must consult the home: uT untracked / cL cleared(clflush) / hT held(rail hi) /
 * sT stale(silent-evict, the unknown). Per S1 probe-read of a tracked+stale
 * line, a stale entry makes the home snoop S0 -> +1 IPQ insert at S0.
 *   sT ~ hT  (>> uT/cL)  => stale entries persist  => Model S (Arm i valid)
 *   sT ~ uT/cL           => entry dies with the copy => Model U (fall back)   */
static const plat_cha_evt_t S0_SLOT[PM_NSLOT] = {
    { "TOR_INSERTS.IPQ", CHA_EV_TOR_INSERTS, TOR_UMASK_IPQ, (uint64_t)TOR_XTRA_NOFILT << TOR_XTRA_SHIFT }, /* snoops received */
    { "SNOOPS_SENT.ALL", CHA_EV_SNOOPS_SENT, SNOOPS_SENT_PMON_UMASK_ALL_MASK, 0 },       /* snoops sent     */
    { "CLOCKTICKS",      CHA_EV_CLOCKTICKS,  0x00, 0 },                                  /* validator       */
};
static void s0_program(void){ plat_cha_program(g_cha, S0_SLOT, PM_NSLOT); }

enum { CLS_UT=0, CLS_CL, CLS_HT, CLS_ST, NCLS };
static const char *CLS_NAME[NCLS] = { "uT", "cL", "hT", "sT" };
static const char *CLS_DESC[NCLS] = {
    "untracked (S0 never touches)",
    "cleared   (S0 read + CLFLUSH)",
    "held      (S0 read, keeps)   rail-HI",
    "stale     (S0 read + silent evict)  ?",
};

typedef struct { double s0_ipq, s1_snp; uint64_t clk_s0; uint64_t med_ns; } s0res_t;
typedef struct { uint64_t ipq, snp, clk; uint64_t *lat; long nl; } s0acc_t;

/* ONE window for ONE class, on a caller-supplied fresh batch. CRITICAL — the
 * PMON shutter brackets ONLY the S1 probe read. S0 construction (cache /
 * silent-evict / flush) runs while counters are FROZEN, so its own coherence
 * traffic (esp. the 96 MiB evict stream) does NOT leak into the window. What
 * counts is only the snoops S0 receives BECAUSE the S1 probe read forced a home
 * resolve, plus the probe read's own latency.
 * Classes are INTERLEAVED per rep by the caller (round-robin), so slow
 * frequency/contention drift over the run hits every class equally — the fix
 * for the sequential-measurement instability. */
static void step0_window(int cls, volatile uint64_t **batch, int V,
                         char *thrash, size_t tb, int s0_cpu, int probe_cpu, s0acc_t *a){
    host_op_result_t r;
    pm_freeze(1);                                             /* FROZEN for construction */
    if(cls!=CLS_UT){                                          /* S0 caches the batch (clean E/S) */
        /* plat_cpu_pin, not pin_and_ramp: both cores were ramped once by the
         * caller's setup and the P-state belongs to the CORE, not the thread,
         * so re-ramping on every window would only burn time. */
        plat_cpu_pin(s0_cpu);
        for(int i=0;i<V;i++){ host_load_cacheable(batch[i],&r); g_sink+=r.value_observed; }
        _mm_mfence();
        if(cls==CLS_ST){                                      /* silent drop: cache replacement */
            host_evict_self(thrash, tb, &r); g_sink+=r.value_observed;
        } else if(cls==CLS_CL){                               /* coherent drop: clflush broadcast */
            for(int i=0;i<V;i++) _mm_clflush((const void*)batch[i]);
            _mm_mfence();
        }                                                     /* CLS_HT: keep the copy */
    }
    _mm_mfence();
    plat_cpu_pin(probe_cpu); /* migrate to the timed reader: op-B=S1, op-A=S0 (constructor re-reads) */
    for(volatile long z=0; z<200000; z++) _mm_pause();        /* settle: drain construction async */
    uint64_t pa[2][PM_NSLOT], pb[2][PM_NSLOT];
    pm_sum(pa);                                               /* baseline (still frozen) */

    pm_freeze(0);                                             /* --- open shutter --- */
    for(int i=0;i<V;i++){ host_load_cacheable(batch[i],&r); g_sink+=r.value_observed;
                          a->lat[a->nl++]=r.latency_ticks; }
    _mm_mfence();
    pm_freeze(1);                                             /* --- close shutter --- */

    pm_sum(pb);
    a->ipq += pb[0][0]-pa[0][0];                              /* S0 snoops received */
    a->snp += pb[1][1]-pa[1][1];                              /* S1 snoops sent     */
    a->clk += pb[0][2]-pa[0][2];
}

static int run_step0(int s0_cpu, int s1_cpu, int hdm_node, int V, int reps){
    if(V>64) V=64;
    long P=(long)V*reps*NCLS;                                 /* fresh lines per (rep,class) */
    size_t pool_b=(size_t)P*PAGE, tb=96ul*1024*1024;         /* thrash > 60 MiB LLC */
    int s0_node=numa_node_of_cpu(s0_cpu);
    char *pool  =numa_alloc_onnode(pool_b, hdm_node);
    char *thrash=numa_alloc_onnode(tb,     s0_node<0?0:s0_node);
    if(!pool||!thrash){ fprintf(stderr,"step0: alloc failed (pool node %d, thrash node %d)\n",hdm_node,s0_node); return 1; }
    madvise(pool,pool_b,MADV_NOHUGEPAGE);
    memset(pool,0x33,pool_b); memset(thrash,0x44,tb);
    mlock(pool,pool_b);
    if(hdm_verify_page(pool,hdm_node)!=0)
        fprintf(stderr,"step0: note: pool not verified on HDM node %d\n",hdm_node);

    long long pf0=plat_cpu_prefetch_disable(s0_cpu), pf1=plat_cpu_prefetch_disable(s1_cpu);
    /* Real P-state ramp per core. The old sr_warmup_op_cpu() spun for ~1 ms,
     * ~2500x shorter than the sustained load the PCU wants before it grants the
     * top P-state, so both cores could sit at base clock for the whole run —
     * which inflates the rdtscp bracket AND slows S0's snoop responses, the
     * very signal this gate reads. */
    ramp_report("s0", s0_cpu);
    ramp_report("s1", s1_cpu);

    printf("STEP0 entry-lifecycle gate  s0_cpu=%d(node%d)  s1_cpu=%d  hdm_node=%d  V=%d reps=%d lines=%ld\n",
           s0_cpu,s0_node,s1_cpu,hdm_node,V,reps,P);
    printf("  ctr0=TOR_INSERTS.IPQ(snoops recv @S0)  ctr1=SNOOPS_SENT.ALL(sent @S1)  ctr2=CLOCKTICKS\n");
    printf("  %-4s  %-34s  %12s  %12s  %10s\n","cls","construction","s0_ipq/read","s1_snp/read","s1_read_ns");

    /* INTERLEAVED measurement: for each rep, run one window of every class in
     * round-robin. A fresh V-line batch per (rep,class) so every S1 probe read
     * misses in S1 and must consult the home. */
    s0acc_t acc[NCLS];
    for(int c=0;c<NCLS;c++){ acc[c].ipq=acc[c].snp=acc[c].clk=0; acc[c].nl=0;
                             acc[c].lat=malloc((size_t)reps*V*sizeof(uint64_t)); }
    for(int rep=0; rep<reps; rep++){
        for(int c=0;c<NCLS;c++){
            volatile uint64_t *batch[64];
            long base=((long)rep*NCLS + c)*V;
            for(int i=0;i<V;i++) batch[i]=(volatile uint64_t*)(pool+(size_t)(base+i)*PAGE);
            step0_window(c, batch, V, thrash, tb, s0_cpu, s1_cpu, &acc[c]);
        }
    }
    s0res_t res[NCLS];
    double reads=(double)reps*(double)V;
    for(int c=0;c<NCLS;c++){
        res[c].s0_ipq=(double)acc[c].ipq/reads; res[c].s1_snp=(double)acc[c].snp/reads;
        res[c].clk_s0=acc[c].clk; res[c].med_ns=med_ns(acc[c].lat, acc[c].nl); free(acc[c].lat);
        printf("  %-4s  %-34s  %12.3f  %12.3f  %10lu\n",CLS_NAME[c],CLS_DESC[c],
               res[c].s0_ipq,res[c].s1_snp,(unsigned long)res[c].med_ns);
        printf("PT step0 cls=%s s0_ipq=%.4f s1_snp=%.4f s1_read_ns=%lu clk_s0=%lu\n",
               CLS_NAME[c],res[c].s0_ipq,res[c].s1_snp,(unsigned long)res[c].med_ns,(unsigned long)res[c].clk_s0);
    }
    plat_cpu_prefetch_restore(s0_cpu,pf0); plat_cpu_prefetch_restore(s1_cpu,pf1);

    /* verdict. Low rail = uT ALONE (never-touched -> no entry -> no snoop). cL is
     * NOT a low rail: it is a separate test of whether a coherent CLFLUSH clears
     * the entry; report it, do not let it set the baseline. High rail = hT (S0
     * genuinely holds -> the home MUST snoop S0). */
    double hi=res[CLS_HT].s0_ipq, lo=res[CLS_UT].s0_ipq;
    double st=res[CLS_ST].s0_ipq, cl=res[CLS_CL].s0_ipq;
    double frac=(hi>lo+1e-9)?(st-lo)/(hi-lo):0.0;   /* 0 => tracks uT, 1 => tracks hT */
    printf("\nVERDICT: hT(rail-hi)=%.3f  uT(rail-lo)=%.3f  sT=%.3f  (sT is %.0f%% of the way uT->hT)\n",
           hi,lo,st,100.0*frac);
    printf("  aside: cL(CLFLUSH)=%.3f — if ~uT the flush cleared the entry; if ~hT it did not.\n",cl);
    /* latency corroboration: hT is FAST (S0 forwards data), uT is SLOW (device fetch).
     * sT ~ hT latency => data still with S0 (true stale hold). sT ~ uT latency =>
     * data re-fetched (a stale ENTRY that fires a snoop but returns no data). */
    printf("  latency: uT=%lu hT=%lu sT=%lu cL=%lu ns  (hT fast=S0 forwards; sT~uT => snoop returns no data)\n",
           (unsigned long)res[CLS_UT].med_ns,(unsigned long)res[CLS_HT].med_ns,
           (unsigned long)res[CLS_ST].med_ns,(unsigned long)res[CLS_CL].med_ns);
    if(hi < lo+0.5){
        printf("  INCONCLUSIVE: positive control hT (%.3f) is not clearly above uT (%.3f).\n",hi,lo);
        printf("  => an S1 probe read may not snoop S0 for HDM lines (known s1-vs-s0 HDM asymmetry),\n");
        printf("     or the IPQ signal is noise-dominated. Investigate before trusting Arm (i).\n");
    } else if(frac >= 0.5){
        printf("  => MODEL S: a silent evict leaves a STALE Remote-SF entry (sT tracks hT).\n");
        printf("  => Arm (i) uT/sT pairs are VALID; proceed with events 29/30 by subtraction.\n");
    } else {
        printf("  => MODEL U: the entry dies with the copy (sT tracks uT).\n");
        printf("  => Arm (i) has no stale class; events 29/30 fall back to bounds.\n");
    }
    return 0;
}

/* ---- Arm (i): the op-A / op-B SF-delay campaign (Bucket-8 events 29 + 30) ----
 * Same 4 interleaved classes as --step0, but TWO timed probe reads per (rep,class):
 *   op-A: the timed read is on S0 (the constructor re-reads)  -> prices the INSERT
 *         (event 30): op-A `uT - sT` = first-touch fetch+insert  minus  fetch-only.
 *   op-B: the timed read is on S1 (device-local)              -> prices the SNOOP
 *         (event 29): op-B `sT - uT` = fetch+stale-snoop  minus  fetch-only.
 * Both ops keep the device fetch on BOTH sides of the subtraction, so it cancels.
 * Robust stats: p25 / median / p75 per (class,op). `--memtype dram` builds the pool
 * on host DRAM (no Remote SF) as the fetch noise floor. */
/* p25 / median / p75 of a tick array, in ns. plat_stats copies before sorting,
 * so @t keeps its MEASUREMENT ORDER — the old pct3 sorted the caller's array in
 * place, which meant the --perop-csv dump written afterwards was sorted and its
 * `idx` column was meaningless. The median is bit-identical to the old
 * `t[n/2]`; p25/p75 are nearest rank now, which can pick the adjacent sample
 * when q*(n-1) lands on a .5 boundary (it does for p25 at the default
 * reps 6 x victims 8 = 48 samples). */
static void pct3(const uint64_t *t, long n, uint64_t *p25, uint64_t *p50, uint64_t *p75){
    plat_dist_t d;
    plat_dist_u64(t,(size_t)n,&d);
    *p25=host_tsc_to_ns((uint64_t)d.p25);
    *p50=host_tsc_to_ns((uint64_t)d.p50);
    *p75=host_tsc_to_ns((uint64_t)d.p75);
}

/* restore state on exit/signal: unpin cpufreq, clear the uncore freeze MSR (else it
 * zeros ALL uncore counters until cleared), and re-enable prefetchers. */
static int g_pin_cpu[2]={-1,-1}; static long long g_pf[2]={-1,-1};
static void optime_restore(void){
    plat_cpu_freq_restore_all();
    plat_cha_shutter(g_cha, 0);       /* reopen the global PMON freeze shutter */
    for(int i=0;i<2;i++) if(g_pin_cpu[i]>=0 && g_pf[i]>=0) plat_cpu_prefetch_restore(g_pin_cpu[i], g_pf[i]);
}
static void optime_restore_sig(int sig){ optime_restore(); _exit(128+sig); }

static int run_optime(int s0_cpu, int s1_cpu, int node, int is_hdm, int V, int reps,
                      const char *csv){
    if(V>64) V=64;
    enum { OP_A=0, OP_B, NOP };
    const int   probe_of[NOP] = { s0_cpu, s1_cpu };
    const char *op_name [NOP] = { "opA_S0read", "opB_S1read" };
    long P=(long)V*reps*NCLS*NOP;
    size_t pool_b=(size_t)P*PAGE, tb=192ul*1024*1024;   /* 3.2x LLC: op-A needs a COMPLETE S0 evict */
    int s0_node=numa_node_of_cpu(s0_cpu);
    char *pool  =numa_alloc_onnode(pool_b, node);
    char *thrash=numa_alloc_onnode(tb, s0_node<0?0:s0_node);
    if(!pool||!thrash){ fprintf(stderr,"optime: alloc failed (pool node %d)\n",node); return 1; }
    madvise(pool,pool_b,MADV_NOHUGEPAGE);
    memset(pool,0x33,pool_b); memset(thrash,0x44,tb);
    mlock(pool,pool_b);
    if(is_hdm && hdm_verify_page(pool,node)!=0)
        fprintf(stderr,"optime: note: pool not verified on HDM node %d\n",node);

    /* pin core clocks to max so the fixed rdtscp bracket (~89 core cycles) is not
     * inflated by downclock — the main source of the fetch-anchor drift. */
    plat_cpu_freq_pin(s0_cpu); plat_cpu_freq_pin(s1_cpu);
    g_pin_cpu[0]=s0_cpu; g_pin_cpu[1]=s1_cpu;
    atexit(optime_restore);
    signal(SIGINT, optime_restore_sig); signal(SIGTERM, optime_restore_sig);
    long long pf0=plat_cpu_prefetch_disable(s0_cpu), pf1=plat_cpu_prefetch_disable(s1_cpu);
    g_pf[0]=pf0; g_pf[1]=pf1;
    /* proper turbo ramp per cpu (the cpufreq pin above only lifts the governor
     * limits; the PCU still grants the top P-state only after sustained load). */
    ramp_report("s0", s0_cpu);
    ramp_report("s1", s1_cpu);

    printf("OPTIME  s0_cpu=%d(node%d)  s1_cpu=%d  pool_node=%d(%s)  V=%d reps=%d lines=%ld\n",
           s0_cpu,s0_node,s1_cpu,node,is_hdm?"HDM":"host-DRAM",V,reps,P);
    printf("  op-A = S0 re-reads (event 30 insert: uT-sT) ; op-B = S1 reads (event 29 snoop: sT-uT)\n");
    printf("  %-4s %-11s %8s %8s %8s %12s %12s\n","cls","op","p25_ns","med_ns","p75_ns","s0_ipq/rd","s1_snp/rd");

    s0acc_t acc[NCLS][NOP];
    for(int c=0;c<NCLS;c++) for(int o=0;o<NOP;o++){
        acc[c][o].ipq=acc[c][o].snp=acc[c][o].clk=0; acc[c][o].nl=0;
        acc[c][o].lat=malloc((size_t)reps*V*sizeof(uint64_t)); }

    for(int rep=0; rep<reps; rep++)
        for(int c=0;c<NCLS;c++)
            for(int o=0;o<NOP;o++){
                volatile uint64_t *batch[64];
                long base=(((long)rep*NCLS + c)*NOP + o)*V;
                for(int i=0;i<V;i++) batch[i]=(volatile uint64_t*)(pool+(size_t)(base+i)*PAGE);
                step0_window(c, batch, V, thrash, tb, s0_cpu, probe_of[o], &acc[c][o]);
            }
    plat_cpu_prefetch_restore(s0_cpu,pf0); plat_cpu_prefetch_restore(s1_cpu,pf1);

    double reads=(double)reps*(double)V;
    uint64_t med[NCLS][NOP];
    FILE *cf = csv? fopen(csv,"w") : NULL;
    if(cf) fprintf(cf,"op,cls,idx,ns\n");
    for(int c=0;c<NCLS;c++) for(int o=0;o<NOP;o++){
        uint64_t p25,p50,p75; pct3(acc[c][o].lat, acc[c][o].nl, &p25,&p50,&p75); med[c][o]=p50;
        printf("  %-4s %-11s %8lu %8lu %8lu %12.3f %12.3f\n",CLS_NAME[c],op_name[o],
               (unsigned long)p25,(unsigned long)p50,(unsigned long)p75,
               (double)acc[c][o].ipq/reads,(double)acc[c][o].snp/reads);
        printf("PT optime cls=%s op=%s p25=%lu med=%lu p75=%lu s0_ipq=%.4f s1_snp=%.4f\n",
               CLS_NAME[c],op_name[o],(unsigned long)p25,(unsigned long)p50,(unsigned long)p75,
               (double)acc[c][o].ipq/reads,(double)acc[c][o].snp/reads);
        if(cf) for(long i=0;i<acc[c][o].nl;i++)
            fprintf(cf,"%s,%s,%ld,%lu\n",op_name[o],CLS_NAME[c],i,(unsigned long)host_tsc_to_ns(acc[c][o].lat[i]));
        free(acc[c][o].lat);
    }
    if(cf) fclose(cf);

    /* the two SF-delay deltas (median-based; the fetch cancels on both sides) */
    long e29 = (long)med[CLS_ST][OP_B] - (long)med[CLS_UT][OP_B];   /* stale-snoop cost */
    long e30 = (long)med[CLS_UT][OP_A] - (long)med[CLS_ST][OP_A];   /* first-touch insert */
    printf("\n  event 29 (Remote-SF spurious snoop, op-B sT-uT) = %ld ns  (expect ~0, latency-neutral)\n",e29);
    printf("  event 30 (Remote-SF insert, op-A uT-sT)         = %ld ns  (compare local T_dir=40)\n",e30);
    printf("  fetch anchors: op-B uT med=%lu (S1 fetch) ; op-A uT med=%lu (S0 fetch)\n",
           (unsigned long)med[CLS_UT][OP_B],(unsigned long)med[CLS_UT][OP_A]);
    if(!is_hdm)
        printf("  NOTE: host-DRAM twin (no Remote SF) — both deltas are the fetch noise floor; expect ~0.\n");
    return 0;
}

/* ---- CHA-scan (--snoop-cha): is the Remote SF distributed or a single structure? ----
 * SNOOPS_SENT is a per-CHA event: the CHA that EMITS the stale-entry snoop is the one
 * HOLDING that line's Remote-SF entry. Read it PER-CHA (not summed) over op-B sT (S1
 * reads a batch of 64 stale HDM lines hashing everywhere) minus op-B uT (baseline):
 *   snoops SPREAD across ~all CHAs  -> DISTRIBUTED (each line's home CHA holds its entry)
 *   snoops on ONE CHA              -> SINGLE fixed structure
 * No untracked lines and no PA->CHA hammer needed (both would be contaminated by the
 * lazy-maintenance stale-entry effect), so this dodges the latency-scan blocker. */
static void pm_percha_slot(int slot, uint64_t out[2][PLAT_CHA_MAX]){
    plat_cha_snap_t zero, now; plat_cha_delta_t d;
    memset(&zero,0,sizeof zero);
    plat_cha_snap(g_cha,&now);
    plat_cha_delta(&zero,&now,&d);      /* the 48-bit mask lives here */
    for(int s=0;s<2;s++) for(int i=0;i<PLAT_CHA_MAX;i++)
        out[s][i]=(uint64_t)plat_cha_at(&d,s,i,slot);
}

static int run_snoopcha(int s0_cpu, int s1_cpu, int node, int is_hdm, int V, int reps){
    if(V>64) V=64;
    enum { C_UT=0, C_CL, NC };   /* untracked (baseline) + cleared (stale entry, fires the snoop) */
    /* Use CLFLUSH (not the 192 MiB silent-evict) to make the stale class: it still
     * leaves a stale entry (lazy-maintenance finding) but has a tiny footprint, so the
     * per-CHA snoop distribution reflects the stale-entry snoop, not the evict stream. */
    const int cls_of[NC] = { CLS_UT, CLS_CL };
    long P=(long)V*reps*NC;
    size_t pool_b=(size_t)P*PAGE, tb=192ul*1024*1024;
    int s0_node=numa_node_of_cpu(s0_cpu);
    char *pool  =numa_alloc_onnode(pool_b, node);
    char *thrash=numa_alloc_onnode(tb, s0_node<0?0:s0_node);
    if(!pool||!thrash){ fprintf(stderr,"snoopcha: alloc failed\n"); return 1; }
    madvise(pool,pool_b,MADV_NOHUGEPAGE); memset(pool,0x33,pool_b); memset(thrash,0x44,tb);
    mlock(pool,pool_b);
    if(is_hdm && hdm_verify_page(pool,node)!=0) fprintf(stderr,"snoopcha: pool not on HDM node %d\n",node);

    plat_cpu_freq_pin(s0_cpu); plat_cpu_freq_pin(s1_cpu);
    g_pin_cpu[0]=s0_cpu; g_pin_cpu[1]=s1_cpu;
    atexit(optime_restore); signal(SIGINT,optime_restore_sig); signal(SIGTERM,optime_restore_sig);
    long long pf0=plat_cpu_prefetch_disable(s0_cpu), pf1=plat_cpu_prefetch_disable(s1_cpu);
    g_pf[0]=pf0; g_pf[1]=pf1;
    ramp_report("s0", s0_cpu);
    ramp_report("s1", s1_cpu);

    int64_t snoop[NC][2][PLAT_CHA_MAX];
    for(int c=0;c<NC;c++) for(int s=0;s<2;s++) for(int i=0;i<PLAT_CHA_MAX;i++) snoop[c][s][i]=0;
    host_op_result_t r;
    for(int rep=0; rep<reps; rep++)
        for(int c=0;c<NC;c++){
            volatile uint64_t *batch[64];
            long base=((long)rep*NC + c)*V;
            for(int i=0;i<V;i++) batch[i]=(volatile uint64_t*)(pool+(size_t)(base+i)*PAGE);
            pm_freeze(1);
            if(cls_of[c]==CLS_CL){                            /* S0 caches, then CLFLUSH -> stale entry, tiny footprint */
                plat_cpu_pin(s0_cpu);
                for(int i=0;i<V;i++){ host_load_cacheable(batch[i],&r); g_sink+=r.value_observed; }
                _mm_mfence();
                for(int i=0;i<V;i++) _mm_clflush((const void*)batch[i]);
                _mm_mfence();
            }
            _mm_mfence(); plat_cpu_pin(s1_cpu);
            for(volatile long z=0; z<200000; z++) _mm_pause();
            static uint64_t a[2][PLAT_CHA_MAX], b[2][PLAT_CHA_MAX];
            pm_percha_slot(1,a);   /* SNOOPS_SENT per CHA */
            pm_freeze(0);
            for(int i=0;i<V;i++){ host_load_cacheable(batch[i],&r); g_sink+=r.value_observed; }
            _mm_mfence(); pm_freeze(1);
            pm_percha_slot(1,b);
            for(int s=0;s<2;s++) for(int i=0;i<PLAT_CHA_MAX;i++) snoop[c][s][i]+=(int64_t)(b[s][i]-a[s][i]);
        }
    plat_cpu_prefetch_restore(s0_cpu,pf0); plat_cpu_prefetch_restore(s1_cpu,pf1);

    /* per-CHA sT - uT snoop counts; report the distribution + a concentration metric */
    printf("SNOOP-CHA  s0_cpu=%d s1_cpu=%d node=%d(%s) V=%d reps=%d\n",
           s0_cpu,s1_cpu,node,is_hdm?"HDM":"DRAM",V,reps);
    printf("  which CHA(s) SEND the stale-entry snoop = which hold the Remote-SF entry\n");
    int64_t tot[2]={0,0}, mx[2]={0,0}; int mxcha[2]={-1,-1}, nsig[2]={0,0};
    for(int s=0;s<2;s++) for(int i=0;i<PLAT_CHA_MAX;i++){
        int64_t d=snoop[C_CL][s][i]-snoop[C_UT][s][i];
        if(d>0) tot[s]+=d;
        if(d>mx[s]){ mx[s]=d; mxcha[s]=i; }
    }
    for(int s=0;s<2;s++){
        printf("  socket %d: total sT-uT snoops=%ld  hottest CHA=%d (%ld, %.0f%% of total)\n",
               s,(long)tot[s],mxcha[s],(long)mx[s], tot[s]? 100.0*(double)mx[s]/(double)tot[s]:0.0);
        printf("    per-CHA sT-uT (socket %d, CHAs with >=2%% of total):\n    ",s);
        for(int i=0;i<PLAT_CHA_MAX;i++){ int64_t d=snoop[C_CL][s][i]-snoop[C_UT][s][i];
            if(tot[s] && d*50 >= tot[s]){ printf("cha%d=%ld ",i,(long)d); nsig[s]++; } }
        printf("\n");
        printf("PT snoopcha socket=%d total=%ld hot_cha=%d hot_frac=%.3f n_sig_cha=%d\n",
               s,(long)tot[s],mxcha[s], tot[s]?(double)mx[s]/(double)tot[s]:0.0, nsig[s]);
    }
    int s_home = tot[1]>tot[0]?1:0;   /* the socket that actually sends the snoops */
    printf("\n  VERDICT (socket %d holds the snoops): ",s_home);
    if(nsig[s_home] >= 6) printf("SPREAD over %d CHAs => Remote SF is DISTRIBUTED (per-CHA).\n",nsig[s_home]);
    else if(nsig[s_home] >= 1 && mx[s_home]*100 >= tot[s_home]*40)
        printf("CONCENTRATED on ~%d CHA(s) (hottest %.0f%%) => SINGLE / few-fixed structure.\n",
               nsig[s_home],100.0*(double)mx[s_home]/(double)(tot[s_home]?tot[s_home]:1));
    else printf("ambiguous (%d significant CHAs) — inspect the per-CHA list.\n",nsig[s_home]);
    return 0;
}

/* All three summaries below now go through plat_stats, so none of them sorts
 * the caller's array any more. That mattered: med_ns() used to sort in place
 * and pct_ns() silently depended on having been called after it. */
static uint64_t med_ns(const uint64_t *t, long n){
    plat_dist_t d; plat_dist_u64(t,(size_t)n,&d);
    return host_tsc_to_ns((uint64_t)d.p50);
}

/* mean / median / p90, all in ns, from ONE pass over the samples. The ns
 * conversion happens per sample BEFORE averaging, exactly as the old mean_ns
 * did, so the printed mean is unchanged. p90 is not part of plat_dist_t's fixed
 * tuple, so it comes from the sorted-array accessor — nearest rank now instead
 * of a truncated rank, which can pick the adjacent sample at some n (the two
 * agree at the default victims 8 x reps 6 = 48). */
static int cmp_dbl_asc(const void *a, const void *b){
    double x=*(const double*)a, y=*(const double*)b; return (x>y)-(x<y);
}
static void summarize_ns(const uint64_t *t, long n,
                         uint64_t *mean_out, uint64_t *med_out, uint64_t *p90_out){
    *mean_out=*med_out=*p90_out=0;
    if(n<=0) return;
    double *ns=malloc((size_t)n*sizeof(double));
    if(!ns) return;
    for(long i=0;i<n;i++) ns[i]=(double)host_tsc_to_ns(t[i]);
    plat_dist_t d; plat_dist_dbl(ns,(size_t)n,&d);
    *mean_out=(uint64_t)d.mean;
    *med_out =(uint64_t)d.p50;
    qsort(ns,(size_t)n,sizeof(double),cmp_dbl_asc);
    *p90_out =(uint64_t)plat_pctile_sorted_dbl(ns,(size_t)n,0.90);
    free(ns);
}

typedef struct {
    plat_buf_t vic, fill; int V; long maxN;
    int vic_node, fill_node, vic_cpu, fill_cpu; const char *label;
    plat_page_t page;
} region_t;

static volatile uint64_t *vic_line (region_t *R, int i){  return (volatile uint64_t*)((char*)R->vic.base +(size_t)i*PAGE); }
static volatile uint64_t *fill_line(region_t *R, long k){ return (volatile uint64_t*)((char*)R->fill.base+(size_t)k*LINE); }

/* PAGE SIZE IS THE EXPERIMENT VARIABLE HERE, NOT AN ALLOCATION DETAIL.
 *
 * The fill walks maxN lines at a 64 B stride, so its VIRTUAL layout is always
 * contiguous — but a set-associative, PHYSICALLY-indexed tracker only sees the
 * PA. On 4 KiB pages the walk is chopped into 64-line pieces scattered over
 * physical memory, so the sets fill BINOMIALLY: some overflow long before the
 * structure is full and others are still empty, which smears the capacity
 * transition into a ramp and makes the crossing point a function of the
 * threshold you pick. On 2 MiB pages each chunk is 32768 physically consecutive
 * lines, which covers every set of any tracker with <= 32768 sets exactly once
 * per chunk — a uniform walk, so every set reaches its way limit at the same N
 * and the transition is one way wide. That is the same mechanism that turned
 * the DCOH capacity from a fuzzy ~128 KiB into an exact 4096 lines (see also
 * the plat_mem.h header).
 *
 * plat_buf_alloc FAILS rather than downgrading to 4 KiB, which is the property
 * that matters: a silent fallback here would produce a smeared curve that looks
 * like a real measurement. */
static int alloc_region(region_t *R){
    if(plat_buf_alloc(&R->vic,  (size_t)R->V*PAGE,    R->vic_node,  R->page)!=0){
        fprintf(stderr,"[%s] victim alloc failed (%d x 4KiB on node %d, %s pages)\n",
                R->label,R->V,R->vic_node,plat_page_name(R->page)); return -1; }
    if(plat_buf_alloc(&R->fill, (size_t)R->maxN*LINE, R->fill_node, R->page)!=0){
        fprintf(stderr,"[%s] fill alloc failed (%ld lines = %.0f MiB on node %d, %s pages)\n",
                R->label,R->maxN,(double)R->maxN*LINE/1048576.0,R->fill_node,
                plat_page_name(R->page));
        plat_buf_free(&R->vic); return -1; }

    /* Report the PA layout the tracker actually sees. nchunks is the number of
     * physically-contiguous runs: 1 means the whole fill is one PA range. The
     * uniform-coverage argument needs each chunk to be at least as long as the
     * set count, not for the chunks to be adjacent to each other. */
    size_t big=0; for(size_t i=0;i<R->fill.nchunks;i++) if(R->fill.chunks[i].bytes>big) big=R->fill.chunks[i].bytes;
    printf("  layout: page=%s  fill=%.1f MiB in %zu PA chunk(s), largest %.1f MiB (%zu lines)"
           "  victim=%zu chunk(s)\n",
           plat_page_name(R->page), (double)R->fill.bytes/1048576.0, R->fill.nchunks,
           (double)big/1048576.0, big/LINE, R->vic.nchunks);
    return 0;
}

/* hot = write victim then read back (hit floor). cold = clflush + read (home fetch). */
static void refs(region_t *R, uint64_t *hot, uint64_t *cold){
    host_op_result_t r; int V=R->V; uint64_t *th=malloc((size_t)V*8),*tc=malloc((size_t)V*8);
    plat_cpu_pin(R->vic_cpu);
    for(int i=0;i<V;i++){ host_store_cacheable(vic_line(R,i),0xABCDu,&r);
        host_load_cacheable(vic_line(R,i),&r); th[i]=r.latency_ticks; g_sink+=r.value_observed; }
    for(int i=0;i<V;i++){ _mm_clflush((const void*)vic_line(R,i)); _mm_mfence();
        host_load_cacheable(vic_line(R,i),&r); tc[i]=r.latency_ticks; g_sink+=r.value_observed; }
    *hot=med_ns(th,V); *cold=med_ns(tc,V); free(th); free(tc);
}

/* write victims on vic_cpu -> fill N on fill_cpu -> re-read victims on vic_cpu. */
static void measure_N(region_t *R, long N, int reps, uint64_t thresh_ns,
                      uint64_t *mean_out, uint64_t *med_out, uint64_t *p90_out, double *slow_out){
    host_op_result_t r; int V=R->V; long cap=(long)V*reps;
    uint64_t *t=malloc((size_t)cap*8); long n=0, slow=0;
    if(g_bipmon) memset(g_bi,0,sizeof g_bi);
    for(int rep=0;rep<reps;rep++){
        uint64_t pa[2*BI_NSLOT], pb[2*BI_NSLOT];
        plat_cpu_pin(R->vic_cpu);
        for(int i=0;i<V;i++) host_store_cacheable(vic_line(R,i),0xABCDu,&r);
        _mm_mfence();
        plat_cpu_pin(R->fill_cpu);
        /* --- shutter OPEN over the fill only: see the BI_SLOT comment. The
         * victim store above and the timed re-read below both run frozen. --- */
        if(g_bipmon){ pm_freeze(1); pm_sum_n(pa,BI_NSLOT); pm_freeze(0); }
        for(long k=0;k<N;k++){ host_store_cacheable(fill_line(R,k),0x1234u,&r); g_sink+=r.value_observed; }
        _mm_mfence();
        if(g_bipmon){ pm_freeze(1); pm_sum_n(pb,BI_NSLOT);
            for(int s=0;s<2;s++) for(int e=0;e<BI_NSLOT;e++)
                g_bi[s][e] += pb[s*BI_NSLOT+e]-pa[s*BI_NSLOT+e]; }
        plat_cpu_pin(R->vic_cpu);
        for(int i=0;i<V;i++){
            host_load_cacheable(vic_line(R,i),&r);
            t[n]=r.latency_ticks; g_sink+=r.value_observed;
            if(host_tsc_to_ns(r.latency_ticks)>thresh_ns) slow++;
            n++;
        }
    }
    summarize_ns(t,n,mean_out,med_out,p90_out);
    *slow_out=100.0*(double)slow/(double)n; free(t);
}

static const long SWEEP_DEFAULT[]={0,1024,4096,16384,32768,65536,131072,196608,
                                   262144,393216,524288,655360,786432,917504,
                                   1048576};
#define NSWEEP_DEFAULT ((int)(sizeof(SWEEP_DEFAULT)/sizeof(SWEEP_DEFAULT[0])))

/* --sweep lets a caller replace the fill-N ladder. The default doubles, which
 * finds a knee but brackets it only to the nearest factor of ~1.5; resolving a
 * capacity to a line count needs uniform steps through the region the coarse
 * ladder already localized. */
#define SWEEP_MAX 128
static long  g_sweep[SWEEP_MAX];
static int   g_nsweep = 0;

/* Parse "a,b,c" into the fill-N ladder. Returns 0 on success. Values must be
 * ascending so the knee report reads in one direction. */
static int parse_sweep(const char *spec)
{
    g_nsweep = 0;
    for (const char *p = spec; *p; ) {
        char *end = NULL;
        long v = strtol(p, &end, 0);
        if (end == p || v < 0) return -1;
        if (g_nsweep && v <= g_sweep[g_nsweep - 1]) return -1;
        if (g_nsweep >= SWEEP_MAX) return -1;
        g_sweep[g_nsweep++] = v;
        p = (*end == ',') ? end + 1 : end;
    }
    return g_nsweep ? 0 : -1;
}

int main(int argc,char**argv){
    int vic_node=-1, fill_node=-2, vic_cpu=0, fill_cpu=-1, V=8, reps=6; long maxN=786432;
    int step0=0, optime=0, snoopcha=0, probe_cpu=32, dram_node=-1;
    const char *label="run", *memtype="hdm", *perop_csv=NULL;
    plat_page_t page=PLAT_PAGE_4K;   /* stated explicitly, never defaulted silently */
    for(int i=1;i<argc;i++){
        if      (!strcmp(argv[i],"--victim-node")&& i+1<argc) vic_node=atoi(argv[++i]);
        else if (!strcmp(argv[i],"--fill-node")  && i+1<argc) fill_node=atoi(argv[++i]);
        else if (!strcmp(argv[i],"--victim-cpu") && i+1<argc) vic_cpu=atoi(argv[++i]);
        else if (!strcmp(argv[i],"--fill-cpu")   && i+1<argc) fill_cpu=atoi(argv[++i]);
        else if (!strcmp(argv[i],"--victims")    && i+1<argc) V=atoi(argv[++i]);
        else if (!strcmp(argv[i],"--max-lines")  && i+1<argc) maxN=atol(argv[++i]);
        else if (!strcmp(argv[i],"--reps")       && i+1<argc) reps=atoi(argv[++i]);
        else if (!strcmp(argv[i],"--slow-ns")    && i+1<argc) g_slow_override=(uint64_t)atol(argv[++i]);
        else if (!strcmp(argv[i],"--bi-pmon"))                g_bipmon=1;
        else if (!strcmp(argv[i],"--page")       && i+1<argc) {
            const char *p=argv[++i];
            if      (!strcmp(p,"4K")||!strcmp(p,"4k")) page=PLAT_PAGE_4K;
            else if (!strcmp(p,"2M")||!strcmp(p,"2m")) page=PLAT_PAGE_2M;
            else if (!strcmp(p,"1G")||!strcmp(p,"1g")) page=PLAT_PAGE_1G;
            else { fprintf(stderr,"bad --page %s (want 4K|2M|1G)\n",p); return 2; }
        }
        else if (!strcmp(argv[i],"--step0"))                  step0=1;
        else if (!strcmp(argv[i],"--optime"))                 optime=1;
        else if (!strcmp(argv[i],"--snoop-cha"))              snoopcha=1;
        else if (!strcmp(argv[i],"--memtype")    && i+1<argc) memtype=argv[++i];
        else if (!strcmp(argv[i],"--dram-node")  && i+1<argc) dram_node=atoi(argv[++i]);
        else if (!strcmp(argv[i],"--perop-csv")  && i+1<argc) perop_csv=argv[++i];
        else if (!strcmp(argv[i],"--probe-cpu")  && i+1<argc) probe_cpu=atoi(argv[++i]);
        else if (!strcmp(argv[i],"--label")      && i+1<argc) label=argv[++i];
        else if (!strcmp(argv[i],"--sweep")      && i+1<argc) {
            if (parse_sweep(argv[++i])) {
                fprintf(stderr,"bad --sweep (want ascending comma list)\n");
                return 2;
            }
        }
        else { fprintf(stderr,"unknown arg %s\n",argv[i]); return 1; }
    }
    if(V>64) V=64;
    if(fill_cpu<0) fill_cpu=vic_cpu;                 /* default: same socket */
    if(numa_available()<0){ fprintf(stderr,"libnuma unavailable\n"); return 1; }
    if(vic_node<0){ if(hdm_discover(&vic_node)!=0){ fprintf(stderr,"HDM node not found; pass --victim-node\n"); return 1; } }
    if(fill_node==-2) fill_node=vic_node;            /* default: same node as victim */
    host_timer_calibrate();

    /* Step 0 (--step0): entry-lifecycle gate. Opens both sockets' MSRs, runs the
     * four line classes, decides Model S vs U. Independent of the capacity sweep. */
    if(step0){
        g_cha=plat_cha_open(2);
        if(!g_cha){ fprintf(stderr,"[step0] open /dev/cpu/N/msr failed (root? modprobe msr?)\n"); return 1; }
        s0_program(); pm_freeze(1);
        int rc=run_step0(vic_cpu, probe_cpu, vic_node, V, reps);
        plat_cha_close(g_cha); g_cha=NULL;   /* also REOPENS the freeze shutter */
        printf("(sink=%lu)\n",(unsigned long)g_sink);
        return rc;
    }

    /* Arm (i) (--optime): op-A/op-B SF-delay campaign for events 29 (snoop) + 30 (insert).
     * --memtype {hdm,dram}: HDM pool (Remote SF) or a host-DRAM noise-floor twin. */
    if(optime){
        int is_hdm = strcmp(memtype,"dram")!=0;
        int node   = is_hdm ? vic_node : (dram_node>=0?dram_node:numa_node_of_cpu(vic_cpu));
        g_cha=plat_cha_open(2);
        if(!g_cha){ fprintf(stderr,"[optime] open /dev/cpu/N/msr failed (root? modprobe msr?)\n"); return 1; }
        s0_program(); pm_freeze(1);
        int rc=run_optime(vic_cpu, probe_cpu, node, is_hdm, V, reps, perop_csv);
        plat_cha_close(g_cha); g_cha=NULL;   /* also REOPENS the freeze shutter */
        printf("(sink=%lu)\n",(unsigned long)g_sink);
        return rc;
    }

    /* CHA scan (--snoop-cha): locate the Remote SF (distributed vs single) by which
     * CHA emits the stale-entry snoop. */
    if(snoopcha){
        int is_hdm = strcmp(memtype,"dram")!=0;
        int node   = is_hdm ? vic_node : (dram_node>=0?dram_node:numa_node_of_cpu(vic_cpu));
        g_cha=plat_cha_open(2);
        if(!g_cha){ fprintf(stderr,"[snoop-cha] open /dev/cpu/N/msr failed (root?)\n"); return 1; }
        s0_program(); pm_freeze(1);
        int rc=run_snoopcha(vic_cpu, probe_cpu, node, is_hdm, V, reps);
        plat_cha_close(g_cha); g_cha=NULL;   /* also REOPENS the freeze shutter */
        printf("(sink=%lu)\n",(unsigned long)g_sink);
        return rc;
    }
    long long pf0=plat_cpu_prefetch_disable(vic_cpu);
    long long pf1=(fill_cpu!=vic_cpu)?plat_cpu_prefetch_disable(fill_cpu):-1;
    /* Ramp BOTH cores once, here. The victim core is the timed one; the fill
     * core holds the lines that evict the victim's copies and answers the
     * victim's re-read snoops, so an 800 MHz fill core would show up as victim
     * latency. The old code ran a 1 ms sr_warmup on the victim only. */
    ramp_report("victim", vic_cpu);
    if(fill_cpu!=vic_cpu) ramp_report("fill", fill_cpu);
    plat_cpu_pin(vic_cpu);
    if(g_bipmon){
        g_cha=plat_cha_open(2);
        if(!g_cha) fprintf(stderr,"[bi-pmon] open /dev/cpu/N/msr failed (root? modprobe msr?)\n");
        /* The ladder is long and every point is compared against every other,
         * so uncore DVFS drifting between the first point and the last would
         * show up as a trend in both the latencies and the CLOCKTICKS
         * validator. plat_cha_close() restores the saved ratio. */
        plat_cha_uncore_pin(g_cha, 0x17);   /* 2.3 GHz */
        plat_cha_program(g_cha, BI_SLOT, BI_NSLOT); pm_freeze(1);
        printf("  bi-pmon ON: ctr0=TOR_INSERTS.IPQ(snoops RECV) ctr1=SNOOPS_SENT.ALL(snoops SENT)"
               " ctr2=SF_EVICTION(local-SF control) ctr3=CLOCKTICKS; shutter open over the FILL ONLY\n");
    }

    printf("dcoh_dir_probe label=%s  victim(cpu=%d,node=%d)  fill(cpu=%d,node=%d)  V=%d max_lines=%ld (%.0f MiB) reps=%d\n",
           label,vic_cpu,vic_node,fill_cpu,fill_node,V,maxN,(double)maxN*LINE/1048576.0,reps);

    region_t R={ .V=V,.maxN=maxN,.vic_node=vic_node,.fill_node=fill_node,
                 .vic_cpu=vic_cpu,.fill_cpu=fill_cpu,.label=label,.page=page };
    if(alloc_region(&R)!=0) return 1;

    uint64_t hot,cold; refs(&R,&hot,&cold);
    uint64_t thresh=g_slow_override?g_slow_override:hot+(uint64_t)(0.6*(double)((cold>hot?cold-hot:1)));
    printf("  hot(hit)=%lu ns  cold(clflush+read)=%lu ns  slow-thresh=%lu ns\n",
           (unsigned long)hot,(unsigned long)cold,(unsigned long)thresh);
    if(g_bipmon)
        printf("   %10s %11s %11s %11s %9s %10s %10s %9s\n","fill_N","vic_mean_ns","vic_med_ns",
               "vic_p90_ns","%slow","snpRcv/fil","snpSnt/fil","sfEv/fil");
    else
        printf("   %10s %11s %11s %11s %9s\n","fill_N","vic_mean_ns","vic_med_ns","vic_p90_ns","%slow");
    const long *sweep = g_nsweep ? g_sweep : SWEEP_DEFAULT;
    const int   nsweep = g_nsweep ? g_nsweep : NSWEEP_DEFAULT;
    for(int s=0;s<nsweep;s++){
        if(sweep[s]>R.maxN) break;
        uint64_t mean,med,p90; double slow; measure_N(&R,sweep[s],reps,thresh,&mean,&med,&p90,&slow);
        /* Per FILL LINE, so the figure is comparable across the ladder. The
         * back-invalidation model predicts max(0, N-C)/N here, i.e. flat ~0 up
         * to the capacity and then rising — so the x-intercept of the RAW count
         * is the capacity as a single number, which the vote cannot give. */
        double fills = (double)sweep[s]*(double)reps;
        double rcv = fills? (double)g_bi[0][BI_IPQ] /fills : 0.0;   /* socket 0 receives */
        double snt = fills? (double)g_bi[1][BI_SNP] /fills : 0.0;   /* socket 1 (home) sends */
        double sfe = fills? (double)g_bi[1][BI_SFEV]/fills : 0.0;   /* local-SF control */
        if(g_bipmon)
            printf("   %10ld %11lu %11lu %11lu %8.0f%% %10.3f %10.3f %9.3f%s\n",sweep[s],
                   (unsigned long)mean,(unsigned long)med,(unsigned long)p90,slow,rcv,snt,sfe,
                   (slow>=50.0?"  <- knee":""));
        else
            printf("   %10ld %11lu %11lu %11lu %8.0f%%%s\n",sweep[s],(unsigned long)mean,
                   (unsigned long)med,(unsigned long)p90,slow,(slow>=50.0?"  <- knee":""));
        /* machine-readable (for the plotter) */
        printf("PT label=%s N=%ld mean=%lu med=%lu p90=%lu slow=%.1f",
               label,sweep[s],(unsigned long)mean,(unsigned long)med,(unsigned long)p90,slow);
        if(g_bipmon)
            printf(" reps=%d snp_rcv_s0=%lu snp_rcv_s1=%lu snp_snt_s0=%lu snp_snt_s1=%lu"
                   " sf_ev_s0=%lu sf_ev_s1=%lu clk_s0=%lu clk_s1=%lu",
                   reps,
                   (unsigned long)g_bi[0][BI_IPQ], (unsigned long)g_bi[1][BI_IPQ],
                   (unsigned long)g_bi[0][BI_SNP], (unsigned long)g_bi[1][BI_SNP],
                   (unsigned long)g_bi[0][BI_SFEV],(unsigned long)g_bi[1][BI_SFEV],
                   (unsigned long)g_bi[0][BI_CLK], (unsigned long)g_bi[1][BI_CLK]);
        printf("\n");
        fflush(stdout);
    }
    plat_cpu_prefetch_restore(vic_cpu,pf0);
    if(fill_cpu!=vic_cpu) plat_cpu_prefetch_restore(fill_cpu,pf1);
    if(g_bipmon){ plat_cha_close(g_cha); g_cha=NULL; }   /* also REOPENS the shutter */
    plat_buf_free(&R.vic); plat_buf_free(&R.fill);
    printf("(sink=%lu)\n",(unsigned long)g_sink);
    return 0;
}
