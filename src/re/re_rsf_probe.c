/**
 * File: src/re/re_rsf_probe.c
 * Author: Peichen Guo (harness scaffolded with Claude)
 * Email: pguo36@wisc.edu
 * Description:
 *   The Remote-Snoop-Filter probe, MIGRATED from
 *   src/experiments/remote_sf/dcoh_dir_probe.c for the paper re-tests
 *   (doc/writing/appendix/bg_spr_coherence/re_tests/PLAN.md, section 7). The core
 *   experimental behaviour is preserved verbatim — the migration adds the
 *   exp_init/exp_finish wrapper (--out-dir / --dry-run), the explicit
 *   --capacity mode flag, and per-mode CSV output. Old result dirs are
 *   indexed in doc/writing/appendix/bg_spr_coherence/re_tests/results_index.md.
 *
 *   Four modes:
 *     --capacity  (default) the victim/fill latency sweep that brackets the
 *                 remote-HDM residency cap; --bi-pmon counts the
 *                 back-invalidations directly (TOR_INSERTS.IPQ received on
 *                 the caching socket, SNOOPS_SENT.ALL on the home) over the
 *                 FILL ONLY.
 *     --step0     entry-lifecycle gate: does a Remote-SF entry survive a
 *                 silent evict / CLFLUSH of the S0 copy? (Model S vs U)
 *     --optime    op-A / op-B SF-delay campaign: event 30 first-touch insert
 *                 premium (op-A uT-sT) and event 29 stale-entry snoop
 *                 (op-B sT-uT).
 *     --snoop-cha which CHA(s) EMIT the stale-entry snoop = which hold the
 *                 Remote-SF entries; distributed vs a single structure.
 *     --ways-reset-gate  the Stage-B reset gate (spec
 *                 2026-08-16-rsf-apparent-ways-ds.zh.md §4): empty /
 *                 aggregate / ABA cases with a per-rep saturated reset.
 *                 Requires --rsf-reset saturate.
 *
 *   RSF apparent-way campaign (the stride + reset-gate additions): the
 *   capacity sweep accepts --fill-stride-lines S so fill_line(k) lands at
 *   base + k*S*64B — changing the observed PA bucket coverage — and
 *   --max-footprint-lines for the allocation (must cover max-lines * S).
 *   --rsf-reset saturate drives rsf_saturate_reset() before each measure:
 *   the fill core touches reset-lines HDM lines and CLFLUSHes them, which
 *   fills the Remote SF with STALE entries (the --step0 cL finding) and so
 *   starts every measure from a reproducible saturated background.
 *
 *   HOST-ONLY. Host writes/reads HDM (or host-DRAM) VAs over CXL.mem — no
 *   traffic generator, no MMIO, no target_hdm. Signal = victim re-read
 *   LATENCY (host-cache HIT ~50 ns vs dropped -> home fetch: HDM device
 *   ~600 ns / host DRAM ~150-210 ns).
 *
 *   Capacity verdict discipline (the plan's §7.1): the sweep reports a
 *   THRESHOLD-CROSSING bracket, never an entry count, unless a future
 *   single-CHA/IDLE counter fit reaches R2 >= 0.8. That fit is the
 *   analyzer's job (python/re/analyze_rsf.py).
 *
 *   Usage:
 *     sudo bin/re_rsf_probe --capacity --victim-node 2 --fill-node 2 \
 *          --victim-cpu 4 --fill-cpu 5 --victims 64 --reps 6 --page 2M \
 *          --bi-pmon [--out-dir DIR]
 *     sudo bin/re_rsf_probe --step0     --victim-cpu 4 --probe-cpu 32 \
 *          --victims 64 --reps 6
 *     sudo bin/re_rsf_probe --snoop-cha --victim-cpu 4 --probe-cpu 32 \
 *          --victims 64 --reps 6
 *     sudo bin/re_rsf_probe --ways-reset-gate --rsf-reset saturate \
 *          --victim-node 2 --fill-node 2 --victim-cpu 4 --fill-cpu 5 \
 *          --victims 64 --reps 7 --page 2M --bi-pmon
 *     sudo bin/re_rsf_probe --optime    --victim-cpu 4 --probe-cpu 32 \
 *          --victims 64 --reps 6 [--memtype dram]
 */
#include <errno.h>
#include <immintrin.h>
#include <math.h>
#include <numa.h>
#include <signal.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include "exp.h"
#include "platform/plat_cpu.h"
#include "platform/plat_mem.h"
#include "platform/plat_ops.h"
#include "platform/plat_pmon_cha.h"
#include "platform/plat_report.h"
#include "platform/plat_stats.h"
#include "platform/plat_timer.h"
#include "device/hdm_discover.h"
#include "platform/plat_msr.h"
#include "platform/plat_addr_map.h"
#include "coherence/congruent_pool.h"

#define LINE 64u
#define PAGE 4096u

static volatile uint64_t g_sink = 0;

/* ---- RSF apparent-way campaign (spec 2026-08-16-rsf-apparent-ways-ds.zh.md) ---- */
static long long   g_fill_stride   = 1;         /* fill_line(k) = base + k*S*64B   */
static long long   g_max_footprint = 0;         /* fill allocation in lines; 0 = max-lines * stride */
static const char *g_rsf_reset_s   = "none";    /* none | saturate                */
static int         g_rsf_reset     = 0;         /* parsed from g_rsf_reset_s       */
static long long   g_reset_lines   = 1572864;   /* reset pool: 96 MiB of lines     */
static const char *g_reset_page_s  = "2M";
static int         g_reset_clflush = 1;         /* leave stale entries, drop copies */
static int         g_reset_gate    = 0;         /* --ways-reset-gate               */
static int         g_victim_scan   = 0;         /* --ways-victim-scan              */
static long long   g_vic_candidates = 1024;     /* victim address candidates        */
static int         g_scan_reps     = 63;        /* reset-reps per victim            */
static int         g_confirm_reps  = 127;       /* extra reps for the stable ones   */
static long long   g_victim_seed   = 0x243F6A8885A308D3LL; /* random-offset PRNG seed */

/* ---- reporting glue (the migration's addition) ---- */
static plat_report_t *G_REP = NULL;
static FILE          *G_LOG = NULL;   /* raw/run.log tee */
static char           G_CSV_DIR[1024]; /* the out-dir root for csv_open */

static void say(const char *fmt, ...)
{
    va_list ap;
    char buf[4096];
    va_start(ap, fmt);
    vsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);
    plat_report_say(G_REP, "%s", buf);
    if (G_LOG) fputs(buf, G_LOG);
}

static void pt(const char *fmt, ...)
{
    va_list ap;
    char buf[2048];
    va_start(ap, fmt);
    vsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);
    say("PT %s\n", buf);
}

static FILE *csv_open(const char *name)
{
    char dir[1088], path[1248];
    snprintf(dir, sizeof dir, "%s/csv", G_CSV_DIR);
    mkdir(dir, 0777);
    snprintf(path, sizeof path, "%s/%s", dir, name);
    FILE *f = fopen(path, "w");
    if (!f) fprintf(stderr, "[re_rsf] csv open failed: %s\n", path);
    return f;
}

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
 * total; routing it through plat_cha_delta() is what applies the 48-bit mask. */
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

    say("STEP0 entry-lifecycle gate  s0_cpu=%d(node%d)  s1_cpu=%d  hdm_node=%d  V=%d reps=%d lines=%ld\n",
        s0_cpu,s0_node,s1_cpu,hdm_node,V,reps,P);
    say("  ctr0=TOR_INSERTS.IPQ(snoops recv @S0)  ctr1=SNOOPS_SENT.ALL(sent @S1)  ctr2=CLOCKTICKS\n");
    say("  %-4s  %-34s  %12s  %12s  %10s\n","cls","construction","s0_ipq/read","s1_snp/read","s1_read_ns");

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
        say("  %-4s  %-34s  %12.3f  %12.3f  %10lu\n",CLS_NAME[c],CLS_DESC[c],
            res[c].s0_ipq,res[c].s1_snp,(unsigned long)res[c].med_ns);
        pt("step0 cls=%s s0_ipq=%.4f s1_snp=%.4f s1_read_ns=%lu clk_s0=%lu\n",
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
    say("\nVERDICT: hT(rail-hi)=%.3f  uT(rail-lo)=%.3f  sT=%.3f  (sT is %.0f%% of the way uT->hT)\n",
        hi,lo,st,100.0*frac);
    say("  aside: cL(CLFLUSH)=%.3f — if ~uT the flush cleared the entry; if ~hT it did not.\n",cl);
    say("  latency: uT=%lu hT=%lu sT=%lu cL=%lu ns  (hT fast=S0 forwards; sT~uT => snoop returns no data)\n",
        (unsigned long)res[CLS_UT].med_ns,(unsigned long)res[CLS_HT].med_ns,
        (unsigned long)res[CLS_ST].med_ns,(unsigned long)res[CLS_CL].med_ns);

    /* The plan's CSV: entry_present from the snoop rail, copy_present from the
     * latency rail, both per class, relative to the uT/hT anchors. */
    FILE *cf = csv_open("rsf_lazy.csv");
    if(cf) fprintf(cf,"class,snoop_per_probe,lat_med_ns,entry_present,copy_present\n");
    double lat_hi=res[CLS_HT].med_ns, lat_lo=res[CLS_UT].med_ns;
    for(int c=0;c<NCLS;c++){
        int ent = (hi>lo+1e-9 && res[c].s0_ipq >= lo + 0.5*(hi-lo)) ? 1 : 0;
        int cpy = (lat_lo>lat_hi && (double)res[c].med_ns <= lat_hi + 0.5*(lat_lo-lat_hi)) ? 1 : 0;
        if(cf) fprintf(cf,"%s,%.4f,%lu,%d,%d\n",CLS_NAME[c],res[c].s0_ipq,
                       (unsigned long)res[c].med_ns,ent,cpy);
    }
    if(cf) fclose(cf);

    if(hi < lo+0.5){
        say("  INCONCLUSIVE: positive control hT (%.3f) is not clearly above uT (%.3f).\n",hi,lo);
        say("  => an S1 probe read may not snoop S0 for HDM lines (known s1-vs-s0 HDM asymmetry),\n");
        say("     or the IPQ signal is noise-dominated. Investigate before trusting Arm (i).\n");
    } else if(frac >= 0.5){
        say("  => MODEL S: a silent evict leaves a STALE Remote-SF entry (sT tracks hT).\n");
        say("  => Arm (i) uT/sT pairs are VALID; proceed with events 29/30 by subtraction.\n");
    } else {
        say("  => MODEL U: the entry dies with the copy (sT tracks uT).\n");
        say("  => Arm (i) has no stale class; events 29/30 fall back to bounds.\n");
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

    say("OPTIME  s0_cpu=%d(node%d)  s1_cpu=%d  pool_node=%d(%s)  V=%d reps=%d lines=%ld\n",
        s0_cpu,s0_node,s1_cpu,node,is_hdm?"HDM":"host-DRAM",V,reps,P);
    say("  op-A = S0 re-reads (event 30 insert: uT-sT) ; op-B = S1 reads (event 29 snoop: sT-uT)\n");
    say("  %-4s %-11s %8s %8s %8s %12s %12s\n","cls","op","p25_ns","med_ns","p75_ns","s0_ipq/rd","s1_snp/rd");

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
    FILE *cf = csv? fopen(csv,"w") : csv_open("rsf_optime.csv");
    if(cf) fprintf(cf,"op,cls,idx,ns\n");
    for(int c=0;c<NCLS;c++) for(int o=0;o<NOP;o++){
        uint64_t p25,p50,p75; pct3(acc[c][o].lat, acc[c][o].nl, &p25,&p50,&p75); med[c][o]=p50;
        say("  %-4s %-11s %8lu %8lu %8lu %12.3f %12.3f\n",CLS_NAME[c],op_name[o],
            (unsigned long)p25,(unsigned long)p50,(unsigned long)p75,
            (double)acc[c][o].ipq/reads,(double)acc[c][o].snp/reads);
        pt("optime cls=%s op=%s p25=%lu med=%lu p75=%lu s0_ipq=%.4f s1_snp=%.4f\n",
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
    say("\n  event 29 (Remote-SF spurious snoop, op-B sT-uT) = %ld ns  (expect ~0, latency-neutral)\n",e29);
    say("  event 30 (Remote-SF insert, op-A uT-sT)         = %ld ns  (compare local T_dir=40)\n",e30);
    say("  fetch anchors: op-B uT med=%lu (S1 fetch) ; op-A uT med=%lu (S0 fetch)\n",
        (unsigned long)med[CLS_UT][OP_B],(unsigned long)med[CLS_UT][OP_A]);
    if(!is_hdm)
        say("  NOTE: host-DRAM twin (no Remote SF) — both deltas are the fetch noise floor; expect ~0.\n");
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
    say("SNOOP-CHA  s0_cpu=%d s1_cpu=%d node=%d(%s) V=%d reps=%d\n",
        s0_cpu,s1_cpu,node,is_hdm?"HDM":"DRAM",V,reps);
    say("  which CHA(s) SEND the stale-entry snoop = which hold the Remote-SF entry\n");
    int64_t tot[2]={0,0}, mx[2]={0,0}; int mxcha[2]={-1,-1}, nsig[2]={0,0};
    for(int s=0;s<2;s++) for(int i=0;i<PLAT_CHA_MAX;i++){
        int64_t d=snoop[C_CL][s][i]-snoop[C_UT][s][i];
        if(d>0) tot[s]+=d;
        if(d>mx[s]){ mx[s]=d; mxcha[s]=i; }
    }
    FILE *cf = csv_open("rsf_location.csv");
    if(cf) fprintf(cf,"socket,cha,delta_snoop,total_frac\n");
    for(int s=0;s<2;s++){
        say("  socket %d: total sT-uT snoops=%ld  hottest CHA=%d (%ld, %.0f%% of total)\n",
            s,(long)tot[s],mxcha[s],(long)mx[s], tot[s]? 100.0*(double)mx[s]/(double)tot[s]:0.0);
        say("    per-CHA sT-uT (socket %d, CHAs with >=2%% of total):\n    ",s);
        for(int i=0;i<PLAT_CHA_MAX;i++){ int64_t d=snoop[C_CL][s][i]-snoop[C_UT][s][i];
            if(tot[s] && d*50 >= tot[s]){ say("cha%d=%ld ",i,(long)d); nsig[s]++; } }
        say("\n");
        pt("snoopcha socket=%d total=%ld hot_cha=%d hot_frac=%.3f n_sig_cha=%d\n",
           s,(long)tot[s],mxcha[s], tot[s]?(double)mx[s]/(double)tot[s]:0.0, nsig[s]);
        if(cf) for(int i=0;i<PLAT_CHA_MAX;i++){
            int64_t d=snoop[C_CL][s][i]-snoop[C_UT][s][i];
            if(d!=0) fprintf(cf,"%d,%d,%ld,%.4f\n",s,i,(long)d,
                             tot[s]?(double)d/(double)tot[s]:0.0);
        }
    }
    if(cf) fclose(cf);
    int s_home = tot[1]>tot[0]?1:0;   /* the socket that actually sends the snoops */
    say("\n  VERDICT (socket %d holds the snoops): ",s_home);
    if(nsig[s_home] >= 6) say("SPREAD over %d CHAs => Remote SF is DISTRIBUTED (per-CHA).\n",nsig[s_home]);
    else if(nsig[s_home] >= 1 && mx[s_home]*100 >= tot[s_home]*40)
        say("CONCENTRATED on ~%d CHA(s) (hottest %.0f%%) => SINGLE / few-fixed structure.\n",
            nsig[s_home],100.0*(double)mx[s_home]/(double)(tot[s_home]?tot[s_home]:1));
    else say("ambiguous (%d significant CHAs) — inspect the per-CHA list.\n",nsig[s_home]);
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
    long stride;                    /* fill_line(k) = base + k*stride*64B */
} region_t;

static volatile uint64_t *vic_line (region_t *R, int i){  return (volatile uint64_t*)((char*)R->vic.base +(size_t)i*PAGE); }
static volatile uint64_t *fill_line(region_t *R, long k){ return (volatile uint64_t*)((char*)R->fill.base+(size_t)k*(size_t)R->stride*LINE); }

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
    /* The stride walk needs maxN*stride lines of SPAN; an explicit
     * --max-footprint-lines must cover it or the walk runs off the buffer.
     * The spec's contract: allocation_bytes >= max_lines * stride * 64. */
    long long span_lines = (long long)R->maxN * (long long)R->stride;
    long long fp_lines   = g_max_footprint ? g_max_footprint : span_lines;
    if(fp_lines < span_lines){
        fprintf(stderr,"[%s] max-footprint-lines %lld < span %lld (= max-lines %ld x stride %ld)\n",
                R->label,fp_lines,span_lines,R->maxN,R->stride); return -1; }
    if(plat_buf_alloc(&R->vic,  (size_t)R->V*PAGE,    R->vic_node,  R->page)!=0){
        fprintf(stderr,"[%s] victim alloc failed (%d x 4KiB on node %d, %s pages)\n",
                R->label,R->V,R->vic_node,plat_page_name(R->page)); return -1; }
    if(plat_buf_alloc(&R->fill, (size_t)fp_lines*LINE, R->fill_node, R->page)!=0){
        fprintf(stderr,"[%s] fill alloc failed (%lld footprint lines = %.0f MiB on node %d, %s pages)\n",
                R->label,fp_lines,(double)fp_lines*LINE/1048576.0,R->fill_node,
                plat_page_name(R->page));
        plat_buf_free(&R->vic); return -1; }

    /* Report the PA layout the tracker actually sees. nchunks is the number of
     * physically-contiguous runs: 1 means the whole fill is one PA range. The
     * uniform-coverage argument needs each chunk to be at least as long as the
     * set count, not for the chunks to be adjacent to each other. */
    size_t big=0; for(size_t i=0;i<R->fill.nchunks;i++) if(R->fill.chunks[i].bytes>big) big=R->fill.chunks[i].bytes;
    say("  layout: page=%s  fill=%.1f MiB (%ld-line span at stride %ld) in %zu PA chunk(s),"
        " largest %.1f MiB (%zu lines)  victim=%zu chunk(s)\n",
        plat_page_name(R->page), (double)R->fill.bytes/1048576.0, span_lines, R->stride,
        R->fill.nchunks, (double)big/1048576.0, big/LINE, R->vic.nchunks);
    return 0;
}

/* ---- the Stage-B saturated reset (spec §4.2) --------------------------------
 * The Remote SF is lazy-maintained, so "clear it" is not an operation we have.
 * What we CAN do is drive it to a REPRODUCIBLE full-of-stale background: the
 * fill core touches reset-lines HDM lines (inserting entries) and CLFLUSHes
 * each one (dropping the live copy but KEEPING the stale entry — the --step0
 * cL finding). Every group test then starts from the same background. */
static plat_buf_t g_reset_buf;   /* zeroed; the reset pool (node = fill node) */

static int reset_pool_alloc(region_t *R, long long lines){
    if(lines<=0) return 0;
    plat_page_t rp;
    if      (!strcmp(g_reset_page_s,"4K")||!strcmp(g_reset_page_s,"4k")) rp=PLAT_PAGE_4K;
    else if (!strcmp(g_reset_page_s,"2M")||!strcmp(g_reset_page_s,"2m")) rp=PLAT_PAGE_2M;
    else if (!strcmp(g_reset_page_s,"1G")||!strcmp(g_reset_page_s,"1g")) rp=PLAT_PAGE_1G;
    else { fprintf(stderr,"bad --reset-page %s (want 4K|2M|1G)\n",g_reset_page_s); return -1; }
    if(plat_buf_alloc(&g_reset_buf,(size_t)lines*LINE,R->fill_node,rp)!=0){
        fprintf(stderr,"[%s] reset pool alloc failed (%lld lines on node %d, %s pages)\n",
                R->label,lines,R->fill_node,plat_page_name(rp)); return -1; }
    say("  reset: %lld lines = %.0f MiB on node %d (%s pages), clflush=%d\n",
        lines,(double)lines*LINE/1048576.0,R->fill_node,plat_page_name(rp),g_reset_clflush);
    return 0;
}

static void rsf_saturate_reset(region_t *R){
    /* Load + CLFLUSH, not store: a store would leave 96 MiB of dirty data to
     * write back to HDM on every reset; load+clflush leaves the same stale
     * entry class (step0 cL) with nothing to write back.
     *
     * PLAIN volatile loads, not host_load_cacheable: the op's timing frame
     * (rdtscp + mfence per load) serializes the walk to one HDM round trip
     * per line (~1 s per reset). The reset is not a measured phase — it runs
     * frozen — so it only needs the touches to happen. Volatile keeps the
     * loads real; the sink chain links once per page so the walk pipelines. */
    plat_cpu_pin(R->fill_cpu);
    for(long long k=0;k<g_reset_lines;k++){
        volatile uint64_t *p=(volatile uint64_t*)((char*)g_reset_buf.base+(size_t)k*LINE);
        uint64_t v = *p;
        if((k & 63)==0) g_sink += v;
        if(g_reset_clflush) _mm_clflush((const void*)p);
    }
    _mm_mfence();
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

/* write victims on vic_cpu -> fill N on fill_cpu -> re-read victims on vic_cpu.
 * reset_once runs the saturated reset before the rep loop (--rsf-reset saturate
 * in the capacity sweep: every ladder point starts from the same background);
 * reset_each runs it before EVERY rep (the reset-gate mode). Both run frozen
 * when --bi-pmon is on, so the reset stream never leaks into the fill window. */
static void measure_N_inner(region_t *R, long N, int reps, uint64_t thresh_ns,
                            int reset_once, int reset_each,
                            uint64_t *mean_out, uint64_t *med_out, uint64_t *p90_out, double *slow_out){
    host_op_result_t r; int V=R->V; long cap=(long)V*reps;
    uint64_t *t=malloc((size_t)cap*8); long n=0, slow=0;
    if(g_bipmon) memset(g_bi,0,sizeof g_bi);
    if(reset_once) rsf_saturate_reset(R);
    for(int rep=0;rep<reps;rep++){
        if(reset_each) rsf_saturate_reset(R);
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

static void measure_N(region_t *R, long N, int reps, uint64_t thresh_ns,
                      uint64_t *mean_out, uint64_t *med_out, uint64_t *p90_out, double *slow_out){
    measure_N_inner(R,N,reps,thresh_ns,g_rsf_reset,0,mean_out,med_out,p90_out,slow_out);
}

/* ---- Stage B reset gate (--ways-reset-gate, spec §4.3) ----------------------
 * WHY THE GATE EXISTS (spec §4.1): the Remote SF is lazy-maintained, so any
 * candidate a previous step touched leaves a stale entry behind. The local-SF
 * in-place shrink is therefore not a valid RSF experiment; every group test
 * must start from the same reproducible background. rsf_saturate_reset() fills
 * the RSF with stale entries, and the gate proves the result is repeatable
 * BEFORE any conflict search may shrink on top of it.
 *
 * Cases (one memory home per invocation; the runner drives the DRAM twin as a
 * second invocation on host DRAM):
 *   empty      reset -> seed victims -> reread                (slow_pct <= 5)
 *   aggregate  reset -> seed victims -> fill maxN -> reread   (slow_pct >= 80)
 *   ABA        empty/aggregate/empty/aggregate; same-class drift <= 15 pp. */
static int run_reset_gate(region_t *R, int reps, uint64_t thresh_ns){
    long Nagg=R->maxN;
    say("RESET GATE  label=%s  victim(cpu=%d,node=%d)  fill(cpu=%d,node=%d)  V=%d reps=%d"
        "  aggregate=%ld lines (%.0f MiB)  reset=%lld lines  clflush=%d  slow-thresh=%lu ns\n",
        R->label,R->vic_cpu,R->vic_node,R->fill_cpu,R->fill_node,R->V,reps,
        Nagg,(double)Nagg*LINE/1048576.0,g_reset_lines,g_reset_clflush,(unsigned long)thresh_ns);
    say("  sequence per rep: rsf_saturate_reset() -> seed victims -> [fill N] -> re-read victims\n");
    say("   %-10s %5s %9s %9s %9s %9s %9s %10s %10s %9s\n","case","seq","reps","mean_ns","med_ns",
        "p90_ns","%slow","snpRcv/fil","snpSnt/fil","sfEv/fil");

    FILE *gf = csv_open("rsf_reset_gate.csv");
    if(gf) fprintf(gf,"case,seq,reps,slow_pct,mean_ns,med_ns,p90_ns,snp_rcv_s0,snp_snt_s1,sf_ev_s1\n");

    enum { ABA_N=4 };
    static const char *NAME[ABA_N]={"empty","aggregate","empty","aggregate"};
    uint64_t mean[ABA_N],med[ABA_N],p90[ABA_N]; double slow[ABA_N];
    for(int c=0;c<ABA_N;c++){
        long N = (c==1||c==3)?Nagg:0;
        measure_N_inner(R,N,reps,thresh_ns,0,1,&mean[c],&med[c],&p90[c],&slow[c]);
        double fills=(double)N*(double)reps;
        double rcv=fills?(double)g_bi[0][BI_IPQ]/fills:0.0;
        double snt=fills?(double)g_bi[1][BI_SNP]/fills:0.0;
        double sfe=fills?(double)g_bi[1][BI_SFEV]/fills:0.0;
        say("   %-10s %5d %9d %9lu %9lu %9lu %8.1f%% %10.3f %10.3f %9.3f%s\n",
            NAME[c],c+1,reps,(unsigned long)mean[c],(unsigned long)med[c],(unsigned long)p90[c],
            slow[c],rcv,snt,sfe,(slow[c]>=50.0?"  <- knee":""));
        pt("rsf_reset_gate case=%s seq=%d reps=%d slow=%.1f mean=%lu med=%lu p90=%lu "
           "snp_rcv_s0=%.4f snp_snt_s1=%.4f sf_ev_s1=%.4f",
           NAME[c],c+1,reps,slow[c],(unsigned long)mean[c],(unsigned long)med[c],
           (unsigned long)p90[c],rcv,snt,sfe);
        if(gf) fprintf(gf,"%s,%d,%d,%.1f,%lu,%lu,%lu,%.4f,%.4f,%.4f\n",
                       NAME[c],c+1,reps,slow[c],(unsigned long)mean[c],(unsigned long)med[c],
                       (unsigned long)p90[c],rcv,snt,sfe);
    }
    if(gf) fclose(gf);

    /* per-home checks; the analyzer merges this home with its DRAM twin. */
    int ok_empty = slow[0]<=5.0 && slow[2]<=5.0;
    int ok_agg   = slow[1]>=80.0 && slow[3]>=80.0;
    double drift_e=slow[2]-slow[0], drift_a=slow[3]-slow[1];
    if(drift_e<0) drift_e=-drift_e;
    if(drift_a<0) drift_a=-drift_a;
    int ok_aba = drift_e<=15.0 && drift_a<=15.0;
    say("\nVERDICT (this home): empty=%.1f/%.1f%% (<=5)  aggregate=%.1f/%.1f%% (>=80)  "
        "ABA drift=%.1f/%.1f pp (<=15)\n",slow[0],slow[2],slow[1],slow[3],drift_e,drift_a);
    say("  => %s\n",(ok_empty&&ok_agg&&ok_aba)?"GATE PASSED on this home":"GATE FAILED on this home");
    pt("rsf_reset_gate home_verdict=%s empty1=%.1f empty2=%.1f agg1=%.1f agg2=%.1f"
       " drift_empty=%.1f drift_agg=%.1f",
       (ok_empty&&ok_agg&&ok_aba)?"passed":"failed",
       slow[0],slow[2],slow[1],slow[3],drift_e,drift_a);
    return 0;
}

/* ---- Stage B single-victim reset stability scan (--ways-victim-scan, spec §4.4)
 * WHY: the batch reset gate failed (empty 13-19% slow over 64 victims) — but a
 * batch mixes 64 victims; some may be perfectly stable while others are
 * chronically slow. The scan measures ONE victim at a time: reset -> seed ONLY
 * T -> no candidates -> reread T, per rep. Only victims with empty_slow_pct
 * <= 5% (strong-stable: <= 1%) may enter the attack/shrink stages.
 *
 * Victim pool: candidates x 4 KiB pages on the victim node (2 MiB pages; one
 * line used per page). Offsets vary: the first half uses (i & 63) * 64 — the
 * L1/L2 set-spread fix — the second half seeded-random offsets; both are
 * recorded per row. The stable cut is the fixed slow threshold (--slow-ns,
 * default 400 ns), the same scale the batch gate used. */
static uint64_t g_scan_rng;
static uint64_t scan_rand64(void){
    uint64_t z = (g_scan_rng += 0x9E3779B97F4A7C15ULL);
    z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ULL;
    z = (z ^ (z >> 27)) * 0x94D049BB133111EBULL;
    return z ^ (z >> 31);
}

static int run_victim_scan(region_t *R, int reps_scan, int reps_confirm, uint64_t thresh_ns){
    long long n = g_vic_candidates;
    plat_buf_t pool;
    if(plat_buf_alloc(&pool, (size_t)n*PAGE, R->vic_node, PLAT_PAGE_2M)!=0){
        fprintf(stderr,"victim-scan: victim pool alloc failed (%lld x 4KiB on node %d, 2M pages)\n",
                n,R->vic_node);
        return 1;
    }
    say("VICTIM SCAN  victims=%lld  scan_reps=%d confirm_reps=%d  slow-thresh=%lu ns  seed=0x%llx\n",
        n,reps_scan,reps_confirm,(unsigned long)thresh_ns,(unsigned long long)g_victim_seed);
    say("   %6s %5s %13s %7s %8s %9s %9s %9s %s\n","victim","off","pa","hot_ns","rep_cnt","%slow","med_ns","p90_ns","verdict");

    FILE *cf = csv_open("rsf_victim_scan.csv");
    if(cf) fprintf(cf,"victim_id,victim_va,victim_pa,page_offset,rep_count,empty_slow_pct,"
                     "hot_med_ns,empty_med_ns,empty_p90_ns,slow_thresh_ns,stable\n");
    g_scan_rng = (uint64_t)g_victim_seed;
    int n_stable=0, n_strong=0;
    host_op_result_t r;
    for(long long i=0;i<n;i++){
        long off = (i < n/2) ? (i & 63) : (long)(scan_rand64() & 63);
        volatile uint64_t *T = (volatile uint64_t*)((char*)pool.base + (size_t)i*PAGE + (size_t)off*LINE);
        uint64_t pa = plat_virt_to_phys((const void*)T);
        /* warm reference (no reset): the plain hit floor of THIS victim. */
        uint64_t hot_t[8]; long nh=0;
        plat_cpu_pin(R->vic_cpu);
        host_store_cacheable(T,0xABCDu,&r); g_sink+=r.value_observed;
        _mm_mfence();
        for(int k=0;k<8;k++){ host_load_cacheable(T,&r); hot_t[nh++]=r.latency_ticks; g_sink+=r.value_observed; }
        uint64_t hot_med = med_ns(hot_t,nh);
        /* the scan: per rep, full saturation reset, seed only T, reread T. */
        long slow=0, total=reps_scan;
        uint64_t *lats=malloc((size_t)(reps_scan+reps_confirm)*8); long nl=0;
        if(!lats){ fprintf(stderr,"victim-scan: malloc failed\n"); plat_buf_free(&pool); return 1; }
        for(int rep=0; rep<reps_scan; rep++){
            rsf_saturate_reset(R);
            host_store_cacheable(T,0xABCDu,&r); g_sink+=r.value_observed;
            _mm_mfence();
            host_load_cacheable(T,&r); g_sink+=r.value_observed;
            lats[nl++]=r.latency_ticks;
            if(host_tsc_to_ns(r.latency_ticks)>thresh_ns) slow++;
        }
        double pct=100.0*(double)slow/(double)reps_scan;
        int stable=0;
        if(pct<=5.0){                                 /* looks stable -> confirm */
            for(int rep=0; rep<reps_confirm; rep++){
                rsf_saturate_reset(R);
                host_store_cacheable(T,0xABCDu,&r); g_sink+=r.value_observed;
                _mm_mfence();
                host_load_cacheable(T,&r); g_sink+=r.value_observed;
                lats[nl++]=r.latency_ticks;
                if(host_tsc_to_ns(r.latency_ticks)>thresh_ns) slow++;
            }
            total+=reps_confirm;
            pct=100.0*(double)slow/(double)total;
            stable = (pct<=5.0)?1:0;
            if(stable && pct<=1.0) stable=2;         /* strong-stable */
        }
        uint64_t mean,med,p90; summarize_ns(lats,nl,&mean,&med,&p90);
        if(stable>=1) n_stable++;
        if(stable==2) n_strong++;
        say("   %6lld %5ld %13llx %7lu %8ld %8.1f%% %9lu %9lu %s\n",
            i,off,(unsigned long long)pa,(unsigned long)hot_med,total,pct,
            (unsigned long)med,(unsigned long)p90,
            stable==2?"strong-stable":stable==1?"stable":"unstable");
        pt("victim_scan id=%lld off=%ld pa=0x%llx reps=%ld slow=%.1f hot=%lu med=%lu p90=%lu stable=%d",
           i,off,(unsigned long long)pa,total,pct,(unsigned long)hot_med,
           (unsigned long)med,(unsigned long)p90,stable);
        if(cf) fprintf(cf,"%lld,0x%llx,0x%llx,%ld,%ld,%.1f,%lu,%lu,%lu,%lu,%d\n",
                       i,(unsigned long long)(uintptr_t)T,(unsigned long long)pa,off,total,pct,
                       (unsigned long)hot_med,(unsigned long)med,(unsigned long)p90,
                       (unsigned long)thresh_ns,stable);
        fflush(stdout);
        free(lats);
    }
    if(cf) fclose(cf);
    int verdict = (n_stable>=16 && n_strong>=8) ? 0 : (n_stable>=4 ? 1 : 2);
    say("\nVICTIM SCAN VERDICT: %d stable (<=5%%) of %lld scanned; %d strong-stable (<=1%%)\n",
        n_stable,n,n_strong);
    if(n_stable>=16 && n_strong<8)
        say("  note: >=16 stable but only %d strong — the strong cut may be unattainable on this machine\n",n_strong);
    say("  => %s\n",verdict==0?"single_victim_gate_pass":
        verdict==1?"single_victim_gate_weak":"single_victim_gate_failed");
    pt("victim_scan verdict=%s stable=%d strong=%d scanned=%lld",
       verdict==0?"single_victim_gate_pass":
       verdict==1?"single_victim_gate_weak":"single_victim_gate_failed",
       n_stable,n_strong,n);
    plat_buf_free(&pool);
    return 0;
}

/* ---- Stage B fixed attack oracle (--ways-attack, spec §4.5) -----------------
 * One invocation attacks ONE stable victim (--attack-victim <id> — the same
 * deterministic victim pool the scan used) with FIXED attack sets, no shrink:
 * per rep: saturation reset -> seed only T -> touch the set -> reread T.
 * The gate proof needs: empty <= 5 %, some set >= 80 %, attack - empty >=
 * 60 pp; the DRAM twin (same invocation on host DRAM) must stay <= 5 %.
 *
 * Sets (--attack-sets, comma list; default = the gate sets):
 *   empty           0 candidates (the per-invocation ABA/empty anchor)
 *   aggregate_20m/32m/48m   first 20/32/48 MiB of the pool, stride 1
 *   stride_2/4/8    786432 touched lines at that stride (span N*S*64)
 *   same_2m_offset  pool lines with (PA mod 2M) == victim's (512 on a 1G page)
 *   same_1g_offset  same offset in OTHER 1 GiB pages (needs a 2-page pool)
 *   random_pa       seeded permutation of the first 20 MiB of the pool
 * The candidate walk uses host_store_cacheable — the same store+frame
 * structure as the settled capacity sweep's fill, so the attack's aggregate
 * sets are comparable with the sweep's 48 MiB rung. */
static int         g_ways_attack   = 0;
static long long   g_attack_victim = -1;     /* victim id in the deterministic pool */
static int         g_attack_reps   = 63;
static const char *g_attack_sets_s = NULL;   /* comma list; NULL = gate sets */
static const char *g_attack_pool_page_s = "1G";
static long long   g_attack_lines  = 786432; /* touched lines for aggregate/stride sets */
static long long   g_attack_seed   = 0x13198A2E03707344LL;

enum { ATK_EMPTY, ATK_AGG, ATK_STRIDE, ATK_S2M, ATK_S1G, ATK_RAND };
typedef struct { const char *name; int kind; long long arg; } attack_set_t;

static int parse_attack_sets(attack_set_t *out, int max){
    const char *s = g_attack_sets_s ? g_attack_sets_s
                                    : "empty,aggregate_20m,aggregate_32m,aggregate_48m";
    int n=0;
    char buf[256];
    while(s && *s && n<max){
        const char *comma=strchr(s,',');
        size_t len = comma ? (size_t)(comma-s) : strlen(s);
        if(len>=sizeof buf) len=sizeof buf-1;
        memcpy(buf,s,len); buf[len]=0;
        if(!strcmp(buf,"empty")){ out[n].name=strdup("empty"); out[n].kind=ATK_EMPTY; out[n].arg=0; n++; }
        else if(sscanf(buf,"aggregate_%lldm",&out[n].arg)==1){
            out[n].name=strdup(buf); out[n].kind=ATK_AGG;
            out[n].arg = out[n].arg*1048576/64; n++; }      /* MiB -> lines */
        else if(sscanf(buf,"stride_%lld",&out[n].arg)==1){
            out[n].name=strdup(buf); out[n].kind=ATK_STRIDE; n++; }
        else if(!strcmp(buf,"same_2m_offset")){ out[n].name=strdup(buf); out[n].kind=ATK_S2M; out[n].arg=0; n++; }
        else if(!strcmp(buf,"same_1g_offset")){ out[n].name=strdup(buf); out[n].kind=ATK_S1G; out[n].arg=0; n++; }
        else if(!strcmp(buf,"random_pa")){ out[n].name=strdup(buf); out[n].kind=ATK_RAND; out[n].arg=0; n++; }
        else fprintf(stderr,"attack: unknown set '%s' (ignored)\n",buf);
        s = comma ? comma+1 : NULL;
    }
    return n;
}

static int run_ways_attack(region_t *R, int reps, uint64_t thresh_ns){
    long long vid = g_attack_victim;
    long long n = g_vic_candidates;                 /* same pool rule as the scan */
    plat_buf_t vpool, apool;
    if(vid<0 || vid>=n){ fprintf(stderr,"attack: --attack-victim %lld out of [0,%lld)\n",vid,n); return 1; }
    if(plat_buf_alloc(&vpool,(size_t)n*PAGE,R->vic_node,PLAT_PAGE_2M)!=0) return 1;
    g_scan_rng = (uint64_t)g_victim_seed;           /* reproduce the scan's offsets */
    long off = -1;
    for(long long i=0;i<=vid;i++)                    /* walk the same PRNG trail */
        off = (i < n/2) ? (i & 63) : (long)(scan_rand64() & 63);
    volatile uint64_t *T = (volatile uint64_t*)((char*)vpool.base + (size_t)vid*PAGE + (size_t)off*LINE);
    uint64_t tpa = plat_virt_to_phys((const void*)T);

    attack_set_t sets[16];
    int nsets = parse_attack_sets(sets,16);
    if(nsets<=0){ fprintf(stderr,"attack: no valid sets\n"); plat_buf_free(&vpool); return 1; }

    /* pool sizing: the max span the requested sets need */
    long long span=0;
    for(int i=0;i<nsets;i++){
        long long need=0;
        switch(sets[i].kind){
        case ATK_AGG:   need=sets[i].arg; break;
        case ATK_STRIDE:need=g_attack_lines*sets[i].arg; break;
        case ATK_RAND:  need=327680; break;
        case ATK_S2M:   need=16777216; break;         /* one 1G page = 512 same-offset lines */
        case ATK_S1G:   need=33554432; break;         /* two 1G pages */
        default: break;
        }
        if(need>span) span=need;
    }
    plat_page_t ap;
    if      (!strcmp(g_attack_pool_page_s,"1G")||!strcmp(g_attack_pool_page_s,"1g")) ap=PLAT_PAGE_1G;
    else if (!strcmp(g_attack_pool_page_s,"2M")||!strcmp(g_attack_pool_page_s,"2m")) ap=PLAT_PAGE_2M;
    else { fprintf(stderr,"attack: bad --attack-pool-page %s (want 1G|2M)\n",g_attack_pool_page_s); plat_buf_free(&vpool); return 1; }
    if(plat_buf_alloc(&apool,(size_t)span*LINE,R->fill_node,ap)!=0){
        fprintf(stderr,"attack: pool alloc failed (%lld lines, %s pages, node %d) — "
                "1G failure is NOT silently downgraded; pass --attack-pool-page 2M explicitly\n",
                span,plat_page_name(ap),R->fill_node);
        plat_buf_free(&vpool); return 1;
    }

    say("ATTACK  label=%s  victim id=%lld va=0x%llx pa=0x%llx off=%ld  reps=%d  "
        "pool=%lld lines (%.0f MiB, %s)  slow-thresh=%lu ns  seed=0x%llx\n",
        R->label,vid,(unsigned long long)(uintptr_t)T,(unsigned long long)tpa,off,reps,
        span,(double)span*LINE/1048576.0,plat_page_name(ap),(unsigned long)thresh_ns,
        (unsigned long long)g_attack_seed);
    say("   %-14s %10s %6s %8s %9s %9s %9s %9s\n","set","cands","reps","%slow","med_ns","p90_ns","empty%","delta_pp");

    FILE *cf = csv_open("rsf_attack.csv");
    if(cf) fprintf(cf,"victim_id,victim_va,victim_pa,set,candidates,reps,slow_pct,"
                     "mean_ns,med_ns,p90_ns,empty_slow_pct,delta_pp,label\n");

    double empty_pct = 0.0;
    int have_empty = 0;
    int any_attack = 0;                              /* empty<=5 && >=80 && delta>=60 */
    double best_delta = 0.0;
    host_op_result_t r;

    for(int si=0;si<nsets;si++){
        attack_set_t *S=&sets[si];
        /* build the candidate id list (indices into the pool, in touch order) */
        long long cands=0;
        long long *ids=malloc((size_t)(span>0?span:1)*sizeof(long long));
        if(!ids){ fprintf(stderr,"attack: malloc failed\n"); break; }
        switch(S->kind){
        case ATK_EMPTY: break;
        case ATK_AGG:
            cands = S->arg < span ? S->arg : span;
            for(long long k=0;k<cands;k++) ids[k]=k;
            break;
        case ATK_STRIDE:
            cands = g_attack_lines;
            if(cands*S->arg>span) cands = span/S->arg;
            for(long long k=0;k<cands;k++) ids[k]=k*S->arg;
            break;
        case ATK_S2M: {
            long long m = (long long)(tpa & 0x1FFFFF);      /* victim PA mod 2M */
            for(size_t c=0;c<apool.nchunks;c++){
                long long p0=(long long)apool.chunks[c].phys;
                long long b =(long long)apool.chunks[c].bytes;
                long long d = ((m - p0) & 0x1FFFFF);        /* first line at offset m */
                for(; d < b && cands<span; d+=0x200000)
                    ids[cands++]=(long long)((uintptr_t)apool.chunks[c].virt-(uintptr_t)apool.base)/LINE + d/LINE;
            }
            break; }
        case ATK_S1G: {
            long long m = (long long)(tpa & 0x3FFFFFFF);    /* victim PA mod 1G */
            for(size_t c=0;c<apool.nchunks;c++){
                long long p0=(long long)apool.chunks[c].phys;
                long long b =(long long)apool.chunks[c].bytes;
                long long d = ((m - p0) & 0x3FFFFFFF);
                for(; d < b && cands<span; d+=0x40000000)
                    ids[cands++]=(long long)((uintptr_t)apool.chunks[c].virt-(uintptr_t)apool.base)/LINE + d/LINE;
            }
            break; }
        case ATK_RAND: {
            long long pooln = span;
            cands = 327680 < pooln ? 327680 : pooln;
            for(long long k=0;k<cands;k++) ids[k]=k;
            uint64_t st=(uint64_t)g_attack_seed ^ (uint64_t)(vid*2654435761ULL);
            for(long long k=cands-1;k>0;k--){              /* Fisher-Yates, seeded */
                uint64_t z=(st+=0x9E3779B97F4A7C15ULL);
                z=(z^(z>>30))*0xBF58476D1CE4E5B9ULL; z=(z^(z>>27))*0x94D049BB133111EBULL;
                long long j=(long long)((z^(z>>31))%(uint64_t)(k+1));
                long long t=ids[k]; ids[k]=ids[j]; ids[j]=t;
            }
            break; }
        default: break;
        }

        uint64_t *lats=malloc((size_t)reps*8);
        if(!lats){ fprintf(stderr,"attack: malloc failed\n"); free(ids); break; }
        long nsl=0, nl=0;
        for(int rep=0; rep<reps; rep++){
            rsf_saturate_reset(R);
            plat_cpu_pin(R->vic_cpu);
            host_store_cacheable(T,0xABCDu,&r); g_sink+=r.value_observed;
            _mm_mfence();
            plat_cpu_pin(R->fill_cpu);
            /* PLAIN volatile stores, not host_store_cacheable: the per-store
             * timing frame would serialize the walk to ~6 us/line (~8 h per
             * 16-victim campaign). The attack's measured signal is the VICTIM
             * re-read; the candidate walk only needs the stores (and their
             * RSF inserts) to happen. */
            for(long long k=0;k<cands;k++){
                volatile uint64_t *p=(volatile uint64_t*)((char*)apool.base+(size_t)ids[k]*LINE);
                *p = 0x1234u;
                if((k & 63)==0) g_sink += *p;
            }
            _mm_mfence();
            plat_cpu_pin(R->vic_cpu);
            host_load_cacheable(T,&r); g_sink+=r.value_observed;
            lats[nl++]=r.latency_ticks;
            if(host_tsc_to_ns(r.latency_ticks)>thresh_ns) nsl++;
        }
        uint64_t mean,med,p90; summarize_ns(lats,nl,&mean,&med,&p90);
        double slow = 100.0*(double)nsl/(double)nl;
        double delta = slow - empty_pct;
        say("   %-14s %10lld %6d %8.1f%% %9lu %9lu %8.1f%% %9.1f%s\n",
            S->name,cands,reps,slow,(unsigned long)med,(unsigned long)p90,
            have_empty?empty_pct:0.0,have_empty?delta:0.0,
            (!have_empty&&S->kind==ATK_EMPTY)?"  <- anchor":"");
        pt("attack victim=%lld set=%s cands=%lld reps=%d slow=%.1f med=%lu p90=%lu empty=%.1f delta=%.1f",
           vid,S->name,cands,reps,slow,(unsigned long)med,(unsigned long)p90,
           have_empty?empty_pct:0.0,have_empty?delta:0.0);
        if(cf) fprintf(cf,"%lld,0x%llx,0x%llx,%s,%lld,%d,%.1f,%lu,%lu,%lu,%.1f,%.1f,%s\n",
                       vid,(unsigned long long)(uintptr_t)T,(unsigned long long)tpa,S->name,
                       cands,reps,slow,(unsigned long)mean,(unsigned long)med,(unsigned long)p90,
                       have_empty?empty_pct:0.0,have_empty?delta:0.0,R->label);
        if(S->kind==ATK_EMPTY){ empty_pct=slow; have_empty=1; }
        else if(have_empty){
            if(delta>best_delta) best_delta=delta;
            if(slow>=80.0 && delta>=60.0) any_attack=1;
        }
        free(lats); free(ids);
    }
    say("\nATTACK VERDICT (victim %lld): %s (empty=%.1f%%, best delta=%.1f pp)\n",
        vid, any_attack?"attack_gate_passed":"attack_gate_failed",
        have_empty?empty_pct:-1.0, best_delta);
    pt("attack verdict=%s victim=%lld empty=%.1f best_delta=%.1f",
       any_attack?"attack_gate_passed":"attack_gate_failed",vid,
       have_empty?empty_pct:-1.0,best_delta);
    if(cf) fclose(cf);
    plat_buf_free(&vpool); plat_buf_free(&apool);
    return 0;
}

/* ---- Stage B conflict-group search + shrink (--ways-conflict, spec §4.6-4.8)
 * ONE process per invocation, on purpose: the victim's stability certificate
 * is per-PA (a new process may map a different PA -> a different RSF bucket;
 * the attack run saw a scan-stable victim come up 15.9 % empty for exactly
 * this reason). So this mode re-scans victims IN-PROCESS, then attacks and
 * shrinks the SAME victim lines it certified.
 *
 * Per target:
 *   empty gate (conflict_reps) -> ladder search over the candidate orders
 *   (K = 1024..16384, the spec's §4.7 orders) -> if no ladder hit, the
 *   in-process attack sets (aggregate_32m/48m, stride_8) supply the initial
 *   group -> shrink: the (a+1)-partition reduction (see conflict_shuffle's
 *   header for why random removal cannot work) -> single-remove passes to
 *   1-minimal -> final check (G >= 90, every G-{c} <= 50, empty <= 5).
 * Target verdicts: ok (apparent_ways = |G|) | aggregate_capacity (stuck
 * above 4096 lines / 1 MiB) | shrink_unstable | empty_noisy |
 * attack_gate_failed | candidate_construction_failed.
 *
 * The candidate pool is 1 GiB on --conflict-pool-page 1G (same_2m_offset
 * density: 512 same-offset lines); explicit 2M is the weaker fallback and is
 * NEVER silently downgraded to. */
static int         g_ways_conflict = 0;
static int         g_conflict_targets = 4;
static int         g_conflict_reps   = 10;       /* group-test reps: 10 gives a 9/10 gate,
                                                  * 9 gives 9/9 at the same cost           */
static int         g_conflict_scan_reps = 63;    /* in-process victim scan reps  */
static long long   g_conflict_initial_max = 16384;
static const char *g_conflict_pool_page_s = "1G";
static long long   g_conflict_seed  = 0xA4093822299F31D0LL;
static int         g_conflict_assoc     = 4;    /* (a+1)-partition reduction: starting a */
static int         g_conflict_assoc_max = 128;  /* escalation cap for a                  */
static int         g_conflict_resplit   = 2;    /* extra reshuffles before escalating a  */
static long long   g_conflict_max_tests = 3000; /* per-target group-test budget          */

#define CORDER_MAX 262144    /* id-space cap for the sort/perm orders */
#define CLAD_N 5

enum { CO_S2M, CO_LINEAR, CO_STRIDE, CO_PA_SORT, CO_HIGHBIT, CO_RAND };
typedef struct { const char *name; int kind; long long arg; uint32_t *ids; long long n; } corder_t;

static uint64_t g_crng;
static uint64_t crand64(void){
    uint64_t z=(g_crng+=0x9E3779B97F4A7C15ULL);
    z=(z^(z>>30))*0xBF58476D1CE4E5B9ULL; z=(z^(z>>27))*0x94D049BB133111EBULL;
    return z^(z>>31);
}

static int conflict_cmp_key_global; /* qsort key indirection: 1 = pa, 2 = highbits */
static uint64_t *conflict_pa;

static int cmp_u32_by_key(const void *a, const void *b){
    uint32_t ia=*(const uint32_t*)a, ib=*(const uint32_t*)b;
    uint64_t ka = conflict_cmp_key_global==2 ? ((conflict_pa[ia]>>21)&0xFF) : conflict_pa[ia];
    uint64_t kb = conflict_cmp_key_global==2 ? ((conflict_pa[ib]>>21)&0xFF) : conflict_pa[ib];
    if(ka!=kb) return ka<kb?-1:1;
    return ia<ib?-1:(ia>ib?1:0);
}

static void conflict_build_orders(corder_t *o, int *no, long long pooln,
                                  uint64_t victim_pa){
    int n=0;
    /* same_2m_offset: pool lines at (PA mod 2M) == victim's */
    o[n].name="same_2m_offset"; o[n].kind=CO_S2M; o[n].ids=malloc(CORDER_MAX*4); o[n].n=0;
    {
        long long m=(long long)(victim_pa & 0x1FFFFF);
        for(long long k=0;k<pooln && o[n].n<CORDER_MAX;k++){
            long long pa=(long long)(conflict_pa[k]);
            if((pa & 0x1FFFFF)==m) o[n].ids[o[n].n++]=(uint32_t)k;
        }
    }
    n++;
    /* linear: first CORDER_MAX ids */
    o[n].name="linear"; o[n].kind=CO_LINEAR; o[n].ids=malloc(CORDER_MAX*4);
    o[n].n = pooln<CORDER_MAX?pooln:CORDER_MAX;
    for(long long k=0;k<o[n].n;k++) o[n].ids[k]=(uint32_t)k;
    n++;
    /* strides */
    { static const int SS[]={1,2,3,4,8,17};
      for(size_t si=0;si<sizeof SS/sizeof SS[0];si++){
        long long s=SS[si];
        o[n].name = si==0?"stride_1":si==1?"stride_2":si==2?"stride_3":
                    si==3?"stride_4":si==4?"stride_8":"stride_17";
        o[n].kind=CO_STRIDE; o[n].arg=s; o[n].ids=malloc(CORDER_MAX*4);
        long long maxfit = (pooln-1)/s+1;
        o[n].n = maxfit<CORDER_MAX?maxfit:CORDER_MAX;
        for(long long k=0;k<o[n].n;k++) o[n].ids[k]=(uint32_t)(k*s);
        n++;
      } }
    /* pa_sorted over the first CORDER_MAX lines */
    o[n].name="pa_sorted"; o[n].kind=CO_PA_SORT; o[n].ids=malloc(CORDER_MAX*4);
    o[n].n = pooln<CORDER_MAX?pooln:CORDER_MAX;
    for(long long k=0;k<o[n].n;k++) o[n].ids[k]=(uint32_t)k;
    conflict_cmp_key_global=1;
    qsort(o[n].ids,(size_t)o[n].n,4,cmp_u32_by_key);
    n++;
    /* pa_highbit_bucketed: by PA bits [28:21] */
    o[n].name="pa_highbit_bucketed"; o[n].kind=CO_HIGHBIT; o[n].ids=malloc(CORDER_MAX*4);
    o[n].n = pooln<CORDER_MAX?pooln:CORDER_MAX;
    for(long long k=0;k<o[n].n;k++) o[n].ids[k]=(uint32_t)k;
    conflict_cmp_key_global=2;
    qsort(o[n].ids,(size_t)o[n].n,4,cmp_u32_by_key);
    n++;
    /* random_perm (seeded) over the first CORDER_MAX lines */
    o[n].name="random_perm"; o[n].kind=CO_RAND; o[n].ids=malloc(CORDER_MAX*4);
    o[n].n = pooln<CORDER_MAX?pooln:CORDER_MAX;
    for(long long k=0;k<o[n].n;k++) o[n].ids[k]=(uint32_t)k;
    g_crng=g_conflict_seed;
    for(long long k=o[n].n-1;k>0;k--){
        uint64_t z=crand64();
        long long j=(long long)(z%(uint64_t)(k+1));
        uint32_t t=o[n].ids[k]; o[n].ids[k]=o[n].ids[j]; o[n].ids[j]=t;
    }
    n++;
    *no=n;
}

/* one group test: reset -> seed T -> touch the K ids -> reread T, per rep. */
static double conflict_test(region_t *R, volatile uint64_t *T, const uint32_t *ids,
                            long long K, int reps, uint64_t thresh_ns,
                            char *poolbase){
    host_op_result_t r; long slow=0;
    for(int rep=0;rep<reps;rep++){
        rsf_saturate_reset(R);
        plat_cpu_pin(R->vic_cpu);
        host_store_cacheable(T,0xABCDu,&r); g_sink+=r.value_observed;
        _mm_mfence();
        plat_cpu_pin(R->fill_cpu);
        for(long long k=0;k<K;k++){
            volatile uint64_t *p=(volatile uint64_t*)(poolbase+(size_t)ids[k]*LINE);
            *p=0x1234u;
            if((k&63)==0) g_sink+=*p;
        }
        _mm_mfence();
        plat_cpu_pin(R->vic_cpu);
        host_load_cacheable(T,&r); g_sink+=r.value_observed;
        if(host_tsc_to_ns(r.latency_ticks)>thresh_ns) slow++;
    }
    return 100.0*(double)slow/(double)reps;
}

/* ---- the (a+1)-partition reduction's two primitives -------------------------
 * WHY THIS REPLACED THE RANDOM-REMOVAL SHRINK (2026-08-16). Uniformly random
 * removal cannot converge on an associativity. Let G hold c lines that map to
 * the victim's bucket out of |G| total, and let w be the ways. Dropping a
 * uniformly random 1/d of G drops ~c/d of the CONFLICTING lines too, so the
 * remainder still evicts while c*(d-1)/d >= w and stops evicting just below
 * it. The shrink therefore floors at |G| ~ w * (bucket count) — the whole
 * structure's capacity, not w. That is exactly where the runs stopped:
 * 139968-229376 lines = 9-14 MiB against the ~18 MiB remote-SF cap.
 *
 * The fix is the group-testing reduction of Vila et al., "Theory and Practice
 * of Finding Eviction Sets" (IEEE S&P 2019): split G into a+1 parts and test
 * the removal of EVERY part. By the pigeonhole principle, if a >= w then w
 * conflicting lines cannot cover a+1 parts, so at least one part holds none of
 * them and dropping it keeps the eviction. Scanning all the parts is what makes
 * the search preferentially delete NON-conflicting lines — the property random
 * removal lacks — so |G| converges to w, and no PA-to-bucket hash is needed. */
static void conflict_shuffle(uint32_t *ids, long long K){
    for(long long k=K-1;k>0;k--){
        long long j=(long long)(crand64()%(uint64_t)(k+1));
        uint32_t t=ids[k]; ids[k]=ids[j]; ids[j]=t;
    }
}

/* G minus the contiguous slice [lo,hi). The parts are slices of a freshly
 * shuffled array, so a contiguous slice IS a random part and a reshuffle gives
 * a genuinely different split. */
static uint32_t *conflict_drop_slice(const uint32_t *ids, long long K,
                                     long long lo, long long hi, long long *outK){
    long long keep=K-(hi-lo);
    if(hi<=lo || keep<=0) return NULL;
    uint32_t *sub=malloc((size_t)keep*sizeof(*sub));
    if(!sub) return NULL;
    memcpy(sub,    ids,    (size_t)lo*sizeof(*sub));
    memcpy(sub+lo, ids+hi, (size_t)(K-hi)*sizeof(*sub));
    *outK=keep;
    return sub;
}

static int run_ways_conflict(region_t *R, uint64_t thresh_ns){
    long long n=g_vic_candidates;
    plat_buf_t vpool, cpool;
    if(plat_buf_alloc(&vpool,(size_t)n*PAGE,R->vic_node,PLAT_PAGE_2M)!=0) return 1;
    plat_page_t cp;
    if      (!strcmp(g_conflict_pool_page_s,"1G")||!strcmp(g_conflict_pool_page_s,"1g")) cp=PLAT_PAGE_1G;
    else if (!strcmp(g_conflict_pool_page_s,"2M")||!strcmp(g_conflict_pool_page_s,"2m")) cp=PLAT_PAGE_2M;
    else { fprintf(stderr,"conflict: bad --conflict-pool-page %s\n",g_conflict_pool_page_s);
           plat_buf_free(&vpool); return 1; }
    /* 2M pool: 384 MiB (6291456 lines) so the stride_8 attack set keeps its
     * full 786432-touched-line span — the old 48 MiB pool made ids[k]=k*8 run
     * past the buffer end. */
    long long pooln = (cp==PLAT_PAGE_1G) ? 16777216 : 6291456;
    if(plat_buf_alloc(&cpool,(size_t)pooln*LINE,R->fill_node,cp)!=0){
        fprintf(stderr,"conflict: candidate pool alloc failed (%lld lines, %s, node %d) — "
                "no silent downgrade; pass --conflict-pool-page 2M explicitly\n",
                pooln,plat_page_name(cp),R->fill_node);
        plat_buf_free(&vpool); return 1; }
    conflict_pa = malloc((size_t)pooln*8);
    if(!conflict_pa){ fprintf(stderr,"conflict: pa malloc failed\n"); plat_buf_free(&vpool); plat_buf_free(&cpool); return 1; }
    /* PA per pool line, from the chunk table (no per-line pagemap reads). */
    for(size_t c=0;c<cpool.nchunks;c++){
        long long base=(long long)((uintptr_t)cpool.chunks[c].virt-(uintptr_t)cpool.base)/LINE;
        for(size_t k=0;k<cpool.chunks[c].bytes/LINE && base+(long long)k<pooln;k++)
            conflict_pa[base+k]=cpool.chunks[c].phys+(uint64_t)k*LINE;
    }

    say("CONFLICT  targets=%d  reps=%d  scan_reps=%d  ladder_max=%lld  pool=%lld lines (%.0f MiB, %s)  "
        "slow-thresh=%lu ns\n",
        g_conflict_targets,g_conflict_reps,g_conflict_scan_reps,g_conflict_initial_max,
        pooln,(double)pooln*LINE/1048576.0,plat_page_name(cp),(unsigned long)thresh_ns);
    say("  shrink = (a+1)-partition reduction: a=%d..%d, %d reshuffle(s) per stalled round, "
        "<=%lld group tests per target\n",
        g_conflict_assoc,g_conflict_assoc_max,g_conflict_resplit,g_conflict_max_tests);
    /* The reduction's cost and accuracy hinge on how often a GOOD subset is
     * rejected, and that is set by where 90 % lands on the rep count, not by
     * the rep count itself: 9 reps means 9/9 (one unlucky rep rejects it),
     * while 10 reps means 9/10 and costs the same. */
    {
        int need=0;
        while(100.0*(double)need/(double)g_conflict_reps < 90.0) need++;
        say("  group-test gate: >=90%% of %d reps = %d/%d, slack %d rep(s)%s\n",
            g_conflict_reps,need,g_conflict_reps,g_conflict_reps-need,
            (g_conflict_reps-need)==0 ? "   <- ZERO slack" : "");
    }

    FILE *tf=csv_open("rsf_conflict_targets.csv");
    if(tf) fprintf(tf,"target_id,victim_va,victim_pa,empty_pct,init_kind,init_K,init_evict_pct,"
                     "min_group,min_evict_pct,verdict\n");
    FILE *af=csv_open("rsf_conflict_attempts.csv");
    if(af) fprintf(af,"target_id,phase,kind,K,evict_pct,kept\n");
    FILE *pf=csv_open("rsf_conflict_pas.csv");
    if(pf) fprintf(pf,"target_id,role,va,pa,page_mode,node,cpu\n");

    g_scan_rng=(uint64_t)g_victim_seed;
    host_op_result_t r;
    int done_targets=0, tgt=0;   /* tgt = stable-candidate row id; done_targets = shrunk targets */
    for(long long i=0; i<n && done_targets<g_conflict_targets; i++){
        long off = (i < n/2) ? (i & 63) : (long)(scan_rand64() & 63);
        volatile uint64_t *T=(volatile uint64_t*)((char*)vpool.base+(size_t)i*PAGE+(size_t)off*LINE);
        /* in-process stability scan: 63 reps of reset -> seed T -> reread T */
        long slow=0;
        for(int rep=0; rep<g_conflict_scan_reps; rep++){
            rsf_saturate_reset(R);
            plat_cpu_pin(R->vic_cpu);
            host_store_cacheable(T,0xABCDu,&r); g_sink+=r.value_observed;
            _mm_mfence();
            host_load_cacheable(T,&r); g_sink+=r.value_observed;
            if(host_tsc_to_ns(r.latency_ticks)>thresh_ns) slow++;
        }
        double empty=100.0*(double)slow/(double)g_conflict_scan_reps;
        if(empty>5.0) continue;                       /* not a stable victim */
        tgt++;
        uint64_t tpa=plat_virt_to_phys((const void*)T);
        say("\n== conflict target %d: victim %lld va=0x%llx pa=0x%llx off=%ld  scan_empty=%.1f%%\n",
            tgt-1,i,(unsigned long long)(uintptr_t)T,(unsigned long long)tpa,off,empty);

        /* empty gate at conflict_reps (spec §4.6: re-check per target) */
        double e0=conflict_test(R,T,NULL,0,g_conflict_reps,thresh_ns,(char*)cpool.base);
        say("   empty gate (reps %d): %.1f%% slow%s\n",g_conflict_reps,e0,
            e0<=5.0?"":"  -> empty_noisy");
        if(e0>5.0){
            say("   TARGET VERDICT: empty_noisy\n");
            pt("conflict target=%d victim=%lld empty=%.1f verdict=empty_noisy",
               tgt-1,i,e0);
            if(tf) fprintf(tf,"%d,0x%llx,0x%llx,%.1f,,,,,,empty_noisy\n",
                           tgt-1,(unsigned long long)(uintptr_t)T,(unsigned long long)tpa,e0);
            continue;
        }

        /* the attack gate FIRST (spec §4.5): some fixed set must evict T
         * before any ladder/shrink runs. A non-attackable victim does NOT
         * consume a target slot — keep scanning (attackability is per-PA;
         * the separate-process attack stage saw exactly this variation). */
        const char *initkind="?"; long long K=0; double ip=0;
        {
            static const struct{const char*name;long long K;} AS[3]={
                {"aggregate_48m",786432},{"aggregate_32m",524288},{"stride_8",786432}};
            int got=-1; double gp=0; long long gotK=0;
            for(int a=0;a<3 && got<0;a++){
                long long K2 = AS[a].K;
                if(a==2 && K2 > pooln/8) K2 = pooln/8;     /* stride span cap */
                if(K2>pooln || K2<=0) continue;
                uint32_t *ids=malloc((size_t)K2*4);
                if(!ids){ fprintf(stderr,"conflict: malloc failed\n"); break; }
                for(long long k=0;k<K2;k++) ids[k]=(uint32_t)(a==2 ? k*8 : k);
                double p=conflict_test(R,T,ids,K2,g_conflict_reps,thresh_ns,(char*)cpool.base);
                free(ids);
                say("   attack  %-14s K=%6lld evict=%5.1f%%\n",AS[a].name,K2,p);
                if(af) fprintf(af,"%d,attack,%s,%lld,%.1f,0\n",tgt-1,AS[a].name,K2,p);
                if(p>=90.0){ got=a; gp=p; gotK=K2; }
            }
            if(got<0){
                say("   TARGET VERDICT: attack_gate_failed (no fixed set evicts)\n");
                pt("conflict target=%d victim=%lld verdict=attack_gate_failed",tgt-1,i);
                if(tf) fprintf(tf,"%d,0x%llx,0x%llx,%.1f,,,,,,attack_gate_failed\n",
                               tgt-1,(unsigned long long)(uintptr_t)T,(unsigned long long)tpa,e0);
                continue;                              /* keep scanning for attackable victims */
            }
            initkind=AS[got].name; K=gotK; ip=gp;
        }

        /* the ladder search (spec §4.6): a small same-bucket hit, if any,
         * becomes the shrink's initial group instead of the attack set. */
        corder_t orders[11]; int nord=0;
        conflict_build_orders(orders,&nord,pooln,tpa);
        static const long long LADDER[CLAD_N]={1024,2048,4096,8192,16384};
        int hit=-1; long long hitK=0; double hitP=0;
        for(int oi=0; oi<nord && hit<0; oi++){
            for(int li=0; li<CLAD_N; li++){
                long long K2=LADDER[li];
                if(K2>g_conflict_initial_max || K2>orders[oi].n) break;
                double p=conflict_test(R,T,orders[oi].ids,K2,g_conflict_reps,thresh_ns,(char*)cpool.base);
                say("   ladder %-20s K=%5lld evict=%5.1f%%%s\n",orders[oi].name,K2,p,p>=90.0?"  <- HIT":"");
                pt("conflict_attempt target=%d order=%s K=%lld evict=%.1f",
                   tgt-1,orders[oi].name,K2,p);
                if(af) fprintf(af,"%d,ladder,%s,%lld,%.1f,0\n",tgt-1,orders[oi].name,K2,p);
                if(p>=90.0){ hit=oi; hitK=K2; hitP=p; initkind=orders[oi].name; break; }
            }
        }
        for(int oi=0;oi<nord;oi++) free(orders[oi].ids);
        if(hit>=0){ K=hitK; ip=hitP; }
        long long initK = K;   /* saved before the shrink mutates it */

        /* build the initial group's id list */
        uint32_t *ids=malloc((size_t)(K?K:1)*4);
        if(!ids){ fprintf(stderr,"conflict: ids malloc failed\n"); break; }
        if(hit>=0){
            /* re-build the hit order prefix */
            corder_t o2[11]; int n2=0;
            conflict_build_orders(o2,&n2,pooln,tpa);
            memcpy(ids,o2[hit].ids,(size_t)K*4);
            for(int oi=0;oi<n2;oi++) free(o2[oi].ids);
        } else if(!strcmp(initkind,"stride_8")){
            for(long long k=0;k<K;k++) ids[k]=(uint32_t)(k*8);
        } else {
            for(long long k=0;k<K;k++) ids[k]=(uint32_t)k;
        }

        /* ---- shrink: the (a+1)-partition reduction ----
         * A round splits G into P = min(a+1, K) parts and tests the removal of
         * each, taking the first that keeps the eviction: 1 test per round in
         * the easy regime (c >> w, most parts droppable), at most P in the hard
         * one. P == K means every part is ONE line, so that pass IS the
         * 1-minimal check — when nothing is removable there, G is the minimal
         * group and the single-remove segment below re-certifies it. */
        const char *verdict="ok";
        const char *stop_reason="converged";
        int stuck=0, single_mode=0;
        int assoc=g_conflict_assoc, slow_rounds=0;
        long long ntest=0, marginal_rounds=0;
        double final_p=ip;
        uint32_t *prev=NULL; long long prevK=0;   /* one-shot rollback snapshot */
        g_crng=g_conflict_seed ^ (uint64_t)((uint64_t)i*2654435761ULL);

        while(!stuck && !single_mode){
            /* A single line cannot be split into a droppable part and a
             * remainder, so K == 1 (a direct-mapped structure) is already
             * converged -- without this the P == K == 1 split would ask to drop
             * the whole group and be misreported as an allocation failure. */
            if(K<=1){ single_mode=1; stop_reason="converged"; break; }
            long long K0=K;
            int P = (assoc+1 < K0) ? assoc+1 : (int)K0;
            int removed=0; long long used=0;
            for(int split=0; split<=g_conflict_resplit && !removed && !stuck; split++){
                conflict_shuffle(ids,K);
                for(int pi=0; pi<P && !removed; pi++){
                    long long lo=(long long)pi*K/P, hi=(long long)(pi+1)*K/P, nq=0;
                    uint32_t *sub=conflict_drop_slice(ids,K,lo,hi,&nq);
                    if(!sub){ stuck=1; stop_reason="alloc"; break; }
                    if(ntest>=g_conflict_max_tests){
                        free(sub); stuck=1; stop_reason="test_budget"; break; }
                    ntest++; used++;
                    double p=conflict_test(R,T,sub,nq,g_conflict_reps,thresh_ns,(char*)cpool.base);
                    say("   vila a=%d P=%d part=%d K=%lld drop=%lld -> %lld evict=%.1f%%%s\n",
                        assoc,P,pi,K,hi-lo,nq,p,p>=90.0?"  <- kept":"");
                    if(af) fprintf(af,"%d,vila_a%d,part%d/%d,%lld,%.1f,%d\n",
                                   tgt-1,assoc,pi,P,nq,p,p>=90.0);
                    if(p>=90.0){
                        free(prev); prev=ids; prevK=K;   /* keep one undo level */
                        ids=sub; K=nq; final_p=p; removed=1;
                    } else free(sub);
                }
                if(!removed && P>=K0) break;   /* single-line parts: a reshuffle changes nothing */
            }
            if(stuck) break;
            if(removed){
                pt("conflict_attempt target=%d phase=vila a=%d P=%d K=%lld tests=%lld evict=%.1f",
                   tgt-1,assoc,P,K,used,final_p);
                /* WHY A SLOW ROUND IS NOT ENOUGH TO ESCALATE (2026-08-16 run).
                 * A round that needs more than half the parts has two possible
                 * causes, and they want opposite responses:
                 *   a too small   the pigeonhole leaves only ~(a+1-w) droppable
                 *                 parts, so most tries genuinely fail -> raising
                 *                 a is the fix;
                 *   soft oracle   the victim's eviction is probabilistic at this
                 *                 K, so good parts get REJECTED by luck ->
                 *                 raising a only shrinks the per-round progress
                 *                 to 1/(a+1) and burns the test budget.
                 * The discriminator is the drop we DID accept: a real
                 * conflict-free part evicts comfortably (100 %), while a round
                 * limited by the oracle accepts a drop sitting exactly ON the
                 * gate. The first run escalated 4 -> 128 for the second reason
                 * and then spent its whole 3000-test budget moving 0.78 % per
                 * round; hence the final_p margin below. */
                if(P<K0 && used*2>(long long)P){
                    if(final_p>=95.0){
                        if(++slow_rounds>=2 && assoc*2<=g_conflict_assoc_max){
                            assoc*=2; slow_rounds=0;
                            say("   vila: two slow rounds with a clean drop -> assoc %d\n",assoc);
                        }
                    } else {
                        marginal_rounds++;   /* at the oracle's resolution limit */
                        slow_rounds=0;
                    }
                } else slow_rounds=0;
                continue;
            }
            if(P>=K0){ single_mode=1; stop_reason="converged"; break; }

            /* Nothing droppable at this a. Before blaming the pigeonhole, check
             * that G itself still evicts: one false-positive accept earlier
             * would have broken the group, and every later round would then
             * fail for the wrong reason. */
            if(ntest>=g_conflict_max_tests){ stuck=1; stop_reason="test_budget"; break; }
            ntest++;
            double gp=conflict_test(R,T,ids,K,g_conflict_reps,thresh_ns,(char*)cpool.base);
            say("   vila stall a=%d K=%lld: G re-test=%.1f%%\n",assoc,K,gp);
            if(af) fprintf(af,"%d,vila_a%d,recheck,%lld,%.1f,%d\n",tgt-1,assoc,K,gp,gp>=90.0);
            if(gp<90.0){
                if(!prev){ stuck=1; stop_reason="group_lost"; break; }
                free(ids); ids=prev; K=prevK; prev=NULL;
                say("   vila: last drop was a false accept -> rolled back to K=%lld\n",K);
                continue;                                /* retry at the same a */
            }
            if(assoc*2>g_conflict_assoc_max){ stuck=1; stop_reason="assoc_max"; break; }
            assoc*=2; slow_rounds=0;
            say("   vila: no droppable part at a=%d -> assoc %d\n",assoc/2,assoc);
        }
        free(prev);
        /* marginal_rounds is the headline diagnostic when the shrink does not
         * converge: rounds whose accepted drop sat ON the gate rather than
         * above it. Many of them means the victim's eviction is probabilistic
         * at this K, so NO search can certify a 1-minimal group -- the limit is
         * the oracle's resolution, not the algorithm. */
        say("   shrink done: K=%lld after %lld group tests (a=%d, stop=%s, "
            "%lld resolution-limited round(s))\n",
            K,ntest,assoc,stop_reason,marginal_rounds);
        pt("conflict_shrink target=%d K=%lld tests=%lld assoc=%d stop=%s marginal_rounds=%lld",
           tgt-1,K,ntest,assoc,stop_reason,marginal_rounds);

        if(stuck && K>4096){
            verdict="aggregate_capacity";
        } else if(stuck){
            verdict="shrink_unstable";
            say("   note: shrink stopped (%s) at K=%lld — not 1-minimal certified\n",stop_reason,K);
        } else {
            /* Single-remove passes to 1-minimal. The LAST full pass also serves
             * as the 1-minimal check: every G-{c} was tested once with nothing
             * removable, so worst = max of that pass. The reduction hands over
             * at K <= assoc+1, so a pass is ~K tests; the budget still applies
             * because noise can make this loop remove-and-rescan repeatedly. */
            int removed=1; double worst=0;
            while(removed){
                removed=0; worst=0;
                for(long long c=0;c<K;c++){
                    uint32_t *sub=malloc((size_t)((K-1)?(K-1):1)*sizeof(*sub));
                    if(!sub){ stuck=1; break; }
                    if(ntest>=g_conflict_max_tests){
                        free(sub); stuck=1; stop_reason="test_budget"; break; }
                    ntest++;
                    long long nq=0;
                    for(long long k=0;k<K;k++) if(k!=c) sub[nq++]=ids[k];
                    double p=conflict_test(R,T,sub,nq,g_conflict_reps,thresh_ns,(char*)cpool.base);
                    if(p>worst) worst=p;
                    if(af) fprintf(af,"%d,single,single,%lld,%.1f,%d\n",tgt-1,nq,p,p>=90.0);
                    if(p>=90.0){
                        for(long long k=c;k<K-1;k++) ids[k]=ids[k+1];
                        K--; final_p=p; removed=1; free(sub); break;
                    }
                    free(sub);
                }
            }
            if(stuck){
                verdict="shrink_unstable";
            } else {
                double gp=conflict_test(R,T,ids,K,g_conflict_reps,thresh_ns,(char*)cpool.base);
                final_p=gp;
                say("   1-minimal check: |G|=%lld G evict=%.1f%%  worst G-{c}=%.1f%%\n",K,gp,worst);
                if(worst>50.0) verdict="shrink_unstable";
                else verdict="ok";
            }
        }

        say("   TARGET VERDICT: %s  (init %s K=%lld evict=%.1f%%, final K=%lld evict=%.1f%%)\n",
            verdict,initkind,initK,ip,K,final_p);
        pt("conflict target=%d victim=%lld verdict=%s init=%s init_K=%lld init_evict=%.1f"
           " min_group=%lld empty=%.1f",
           tgt-1,i,verdict,initkind,initK,ip,K,e0);
        if(tf) fprintf(tf,"%d,0x%llx,0x%llx,%.1f,%s,%lld,%.1f,%lld,%.1f,%s\n",
                       tgt-1,(unsigned long long)(uintptr_t)T,(unsigned long long)tpa,e0,
                       initkind,initK,ip,K,final_p,verdict);
        if(pf){
            fprintf(pf,"%d,victim,0x%llx,0x%llx,%s,%d,%d\n",
                    tgt-1,(unsigned long long)(uintptr_t)T,(unsigned long long)tpa,
                    plat_page_name(PLAT_PAGE_2M),R->vic_node,R->vic_cpu);
            for(long long k=0;k<K && k<65536;k++){
                volatile uint64_t *p=(volatile uint64_t*)((char*)cpool.base+(size_t)ids[k]*LINE);
                fprintf(pf,"%d,candidate,0x%llx,0x%llx,%s,%d,%d\n",
                        tgt-1,(unsigned long long)(uintptr_t)p,
                        (unsigned long long)conflict_pa[ids[k]],
                        plat_page_name(cp),R->fill_node,R->fill_cpu);
            }
        }
        free(ids);
        done_targets++;
    }
    if(tf) fclose(tf);
    if(af) fclose(af);
    if(pf) fclose(pf);
    if(tgt==0)
        say("CONFLICT: no stable victims found in-process — single_victim_gate_failed\n");
    say("CONFLICT done: %d targets attempted\n",tgt);
    free((void*)conflict_pa);
    plat_buf_free(&vpool); plat_buf_free(&cpool);
    return 0;
}

/* ---- Stage B oracle-stability probe (--ways-stability) ----------------------
 * WHY IT EXISTS. The 2026-08-16 conflict run could not certify a 1-minimal
 * group because the SAME group, re-tested minutes later, read 90 % and then
 * 30 %. Two mechanisms produce that, and they need OPPOSITE fixes:
 *
 *   random replacement    each candidate insert has a ~1/w chance of picking
 *                         the victim, so P(evict) = 1-(1-1/w)^c is a SMOOTH
 *                         curve with no threshold anywhere. Per-rep outcomes
 *                         are then statistically INDEPENDENT.
 *   irreproducible reset  the saturating reset does not land the Remote SF in
 *                         the same state every rep, so the victim's fate
 *                         DRIFTS. Per-rep outcomes are then CLUSTERED in time.
 *
 * Note the reset cannot be made to "clear" the RSF -- lazy maintenance means a
 * CLFLUSH leaves the entry behind (the --step0 cL finding), so the reset FILLS
 * the structure with stale entries rather than emptying it (spec 4.2). That is
 * why "just flush it harder" is not an available answer, and why the two
 * mechanisms have to be told apart by measurement.
 *
 * This mode holds the victim AND the candidate group FIXED and records the
 * per-rep outcome IN ORDER. A Wald-Wolfowitz runs test then separates them:
 * far fewer runs than chance (Z << 0) means clustering -> the reset is the
 * problem; runs near chance (|Z| < 2) means independence -> the replacement
 * policy is. Sweeping K in the same pass also gives the P(evict) vs K curve,
 * which answers the other half: a KNEE means a real associativity to find, a
 * smooth ramp means there is none to find and no search can ever converge. */
static int         g_ways_stability = 0;
static long long   g_stab_victim    = -1;    /* -1 = scan in-process for one   */
static int         g_stab_reps      = 200;
static const char *g_stab_ks        = NULL;  /* comma list; NULL = the default  */

/* Wald-Wolfowitz runs test on a binary sequence. R = number of maximal blocks
 * of identical outcomes. Under independence with n1 ones and n0 zeros,
 * mu = 2*n1*n0/n + 1 and var = 2*n1*n0*(2*n1*n0-n) / (n^2*(n-1)). */
static double runs_test_z(const unsigned char *seq, long n, long *R_out,
                          double *mu_out)
{
    long n1=0, R=0;
    for(long i=0;i<n;i++){
        if(seq[i]) n1++;
        if(i==0 || seq[i]!=seq[i-1]) R++;
    }
    long n0=n-n1;
    *R_out=R;
    if(n1==0 || n0==0){ *mu_out=1.0; return 0.0; }   /* degenerate: all same */
    double dn=(double)n, d1=(double)n1, d0=(double)n0;
    double mu  = 2.0*d1*d0/dn + 1.0;
    double var = 2.0*d1*d0*(2.0*d1*d0-dn) / (dn*dn*(dn-1.0));
    *mu_out=mu;
    if(var<=0.0) return 0.0;
    return ((double)R-mu)/sqrt(var);
}

static int run_ways_stability(region_t *R, uint64_t thresh_ns)
{
    long long n=g_vic_candidates;
    plat_buf_t vpool, cpool;
    if(plat_buf_alloc(&vpool,(size_t)n*PAGE,R->vic_node,PLAT_PAGE_2M)!=0) return 1;
    plat_page_t cp;
    if      (!strcmp(g_conflict_pool_page_s,"1G")||!strcmp(g_conflict_pool_page_s,"1g")) cp=PLAT_PAGE_1G;
    else if (!strcmp(g_conflict_pool_page_s,"2M")||!strcmp(g_conflict_pool_page_s,"2m")) cp=PLAT_PAGE_2M;
    else { fprintf(stderr,"stability: bad --conflict-pool-page %s\n",g_conflict_pool_page_s);
           plat_buf_free(&vpool); return 1; }
    long long pooln = (cp==PLAT_PAGE_1G) ? 16777216 : 6291456;
    if(plat_buf_alloc(&cpool,(size_t)pooln*LINE,R->fill_node,cp)!=0){
        fprintf(stderr,"stability: candidate pool alloc failed (%lld lines, %s, node %d)\n",
                pooln,plat_page_name(cp),R->fill_node);
        plat_buf_free(&vpool); return 1; }

    /* the K ladder: spans the regimes the conflict run walked through --
     * 0 (empty control), the two final group sizes it reached, and up to the
     * full 48 MiB attack set. */
    long long ks[64]; int nk=0;
    {
        const char *s = g_stab_ks ? g_stab_ks
                      : "0,1024,5419,16384,28725,65536,131072,262144,524288,786432";
        while(s && *s && nk<64){
            char *end=NULL;
            long long v=strtoll(s,&end,0);
            if(end==s) break;
            if(v>=0 && v<=pooln) ks[nk++]=v;
            s = (*end==',') ? end+1 : NULL;
        }
    }
    if(nk<=0){ fprintf(stderr,"stability: no valid K values\n");
               plat_buf_free(&vpool); plat_buf_free(&cpool); return 1; }

    host_op_result_t r;
    /* pick the victim: an explicit id, else the first in-process stable one. */
    long long vid=g_stab_victim; long off=0;
    g_scan_rng=(uint64_t)g_victim_seed;
    if(vid>=0){
        for(long long i=0;i<=vid;i++) off = (i<n/2) ? (i&63) : (long)(scan_rand64()&63);
    } else {
        for(long long i=0;i<n;i++){
            off = (i<n/2) ? (i&63) : (long)(scan_rand64()&63);
            volatile uint64_t *T=(volatile uint64_t*)((char*)vpool.base+(size_t)i*PAGE+(size_t)off*LINE);
            long slow=0;
            for(int rep=0;rep<g_conflict_scan_reps;rep++){
                rsf_saturate_reset(R);
                plat_cpu_pin(R->vic_cpu);
                host_store_cacheable(T,0xABCDu,&r); g_sink+=r.value_observed;
                _mm_mfence();
                host_load_cacheable(T,&r); g_sink+=r.value_observed;
                if(host_tsc_to_ns(r.latency_ticks)>thresh_ns) slow++;
            }
            double e=100.0*(double)slow/(double)g_conflict_scan_reps;
            say("   victim %lld off=%ld scan_empty=%.1f%%%s\n",i,off,e,e<=5.0?"  <- taken":"");
            if(e<=5.0){ vid=i; break; }
        }
        if(vid<0){ fprintf(stderr,"stability: no stable victim found\n");
                   plat_buf_free(&vpool); plat_buf_free(&cpool); return 1; }
    }
    volatile uint64_t *T=(volatile uint64_t*)((char*)vpool.base+(size_t)vid*PAGE+(size_t)off*LINE);
    uint64_t tpa=plat_virt_to_phys((const void*)T);

    say("STABILITY  victim id=%lld va=0x%llx pa=0x%llx off=%ld  reps=%d  pool=%lld lines (%s)  "
        "slow-thresh=%lu ns\n",
        vid,(unsigned long long)(uintptr_t)T,(unsigned long long)tpa,off,g_stab_reps,
        pooln,plat_page_name(cp),(unsigned long)thresh_ns);
    say("  fixed victim + fixed group, per-rep outcome recorded IN ORDER.\n");
    say("  runs-test Z << -2 => CLUSTERED (the reset is not reproducible);"
        "  |Z| < 2 => INDEPENDENT (probabilistic replacement).\n");
    say("   %10s %8s %9s %7s %8s %8s %9s %10s\n",
        "K","touchMiB","evict%","runs","exp_runs","Z","med_ns","verdict");

    FILE *cf=csv_open("rsf_stability.csv");
    if(cf) fprintf(cf,"victim_id,victim_pa,K,rep,ns,slow\n");
    FILE *sf=csv_open("rsf_stability_summary.csv");
    if(sf) fprintf(sf,"victim_id,victim_pa,K,touched_MiB,reps,evict_pct,runs,exp_runs,z,"
                     "med_ns,p25_ns,p75_ns,verdict\n");

    unsigned char *seq=malloc((size_t)g_stab_reps);
    uint64_t *lat=malloc((size_t)g_stab_reps*sizeof(uint64_t));
    if(!seq||!lat){ fprintf(stderr,"stability: malloc failed\n");
                    free(seq); free(lat); plat_buf_free(&vpool); plat_buf_free(&cpool); return 1; }

    for(int ki=0; ki<nk; ki++){
        long long K=ks[ki];
        long slow=0;
        for(int rep=0; rep<g_stab_reps; rep++){
            rsf_saturate_reset(R);
            plat_cpu_pin(R->vic_cpu);
            host_store_cacheable(T,0xABCDu,&r); g_sink+=r.value_observed;
            _mm_mfence();
            plat_cpu_pin(R->fill_cpu);
            for(long long k=0;k<K;k++){
                volatile uint64_t *p=(volatile uint64_t*)((char*)cpool.base+(size_t)k*LINE);
                *p=0x1234u;
                if((k&63)==0) g_sink+=*p;
            }
            _mm_mfence();
            plat_cpu_pin(R->vic_cpu);
            host_load_cacheable(T,&r); g_sink+=r.value_observed;
            lat[rep]=r.latency_ticks;
            seq[rep]=(host_tsc_to_ns(r.latency_ticks)>thresh_ns)?1:0;
            if(seq[rep]) slow++;
            if(cf) fprintf(cf,"%lld,0x%llx,%lld,%d,%lu,%d\n",vid,(unsigned long long)tpa,K,rep,
                           (unsigned long)host_tsc_to_ns(r.latency_ticks),(int)seq[rep]);
        }
        long runs=0; double mu=0;
        double z=runs_test_z(seq,g_stab_reps,&runs,&mu);
        double pct=100.0*(double)slow/(double)g_stab_reps;
        uint64_t p25,p50,p75; pct3(lat,g_stab_reps,&p25,&p50,&p75);
        const char *v = (slow==0||slow==g_stab_reps) ? "saturated"
                      : (z<=-2.0) ? "CLUSTERED" : (z>=2.0) ? "anti-clustered" : "independent";
        say("   %10lld %8.1f %8.1f%% %7ld %8.1f %8.2f %9lu %10s\n",
            K,(double)K*LINE/1048576.0,pct,runs,mu,z,(unsigned long)p50,v);
        pt("stability victim=%lld K=%lld reps=%d evict=%.1f runs=%ld exp_runs=%.1f z=%.2f "
           "med=%lu verdict=%s",
           vid,K,g_stab_reps,pct,runs,mu,z,(unsigned long)p50,v);
        if(sf) fprintf(sf,"%lld,0x%llx,%lld,%.3f,%d,%.1f,%ld,%.2f,%.3f,%lu,%lu,%lu,%s\n",
                       vid,(unsigned long long)tpa,K,(double)K*LINE/1048576.0,g_stab_reps,
                       pct,runs,mu,z,(unsigned long)p50,(unsigned long)p25,(unsigned long)p75,v);
        if(cf) fflush(cf);
        if(sf) fflush(sf);
    }
    if(cf) fclose(cf);
    if(sf) fclose(sf);
    free(seq); free(lat);
    say("\n  READ IT LIKE THIS:\n");
    say("   * any K with a CLUSTERED verdict  -> the saturating reset is not reproducible;\n"
        "     fix the reset before trusting any shrink.\n");
    say("   * all mid-range K independent      -> the replacement policy is probabilistic;\n"
        "     no reset can fix it, and a 1-minimal group does not exist to be found.\n");
    say("   * evict%% vs K with a sharp KNEE   -> a real associativity is there to measure;\n"
        "     a smooth ramp over decades means there is not one.\n");
    plat_buf_free(&vpool); plat_buf_free(&cpool);
    return 0;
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

/* ------------------------------------------------------------ options ----- */

static int         g_vic_node   = -1;    /* -1 -> HDM auto                   */
static int         g_fill_node  = -2;    /* -2 -> default to the victim node  */
static int         g_vic_cpu    = 0;
static int         g_fill_cpu   = -1;    /* -1 -> same socket as the victim   */
static int         g_victims    = 8;
static int         g_reps       = 6;
static long long   g_max_lines  = 786432;
static long long   g_slow_ns    = 0;
static int         g_capacity   = 0;     /* explicit --capacity flag          */
static int         g_step0      = 0;
static int         g_optime     = 0;
static int         g_snoopcha   = 0;
static int         g_probe_cpu  = 32;
static int         g_dram_node  = -1;
static const char *g_memtype    = "hdm";
static const char *g_perop_csv  = NULL;
static const char *g_page_s     = "4K";  /* the old tool's explicit default    */
static const char *g_sweep_s    = NULL;
static const char *g_label      = "run";

/* ---- --ways-geometry: the RSF congruent-geometry scan --------------------
 * Design spec: doc/specs/done/2026-08-22-rsf-congruent-geometry-ds.zh.md
 *
 * WHAT THIS ANSWERS. The previous campaign proved the Remote SF's replacement
 * is probabilistic: `p = 1 - e^(-K/N)`, so a K-line fill evicts the victim
 * with a probability that depends only on the PRODUCT sets x ways. No shrink
 * can split that product. This mode splits it a different way -- by changing
 * WHICH lines the K are. If the RSF is sliced per CHA and indexed by set, then
 * feeding it K lines that are all congruent with the victim (same slice, same
 * set) collapses the effective capacity from N ~ 2e5 to the per-set ways w,
 * three to four orders of magnitude. That is far too big a gap to need a
 * cliff: the smooth ramp random replacement produces IS the readout.
 *
 * The classes (spec section 2), all relative to the victim's (CHA, set):
 *   U     any line                 the positive control -- must reproduce the
 *                                  previous campaign's ramp, or the run is void
 *   nC    different CHA            flat => the RSF is sliced per CHA
 *   C     same CHA, any set        N/32 => sliced
 *   S     same set, any CHA        32*w => set-indexed on PA[16:6]
 *   CS    same CHA AND same set    w    => the per-set associativity itself
 *   nC_S  different CHA, same set  flat => the slice comes first
 *   CS_flip<b>  same CHA, set index differing in exactly bit b (stage 2)
 *
 * THE ONE CONFOUND THAT MATTERS (spec section 1.3b). The victim is held by a
 * socket-0 core, so socket 0's LOCAL SF also tracks it in set
 * (cha(pa), PA[16:6]) -- the same set the CS class hammers. The local SF has
 * ~25 ways per set and its entries survive a silent L2 eviction, so above
 * K ~ 25 the CS victim dies of LOCAL SF pressure and the RSF never gets a
 * word in. That is why the CS ladder stops at 24, why SF_EVICTION on socket 0
 * is a GATE here rather than a decoration, and why the dram_remote twin (same
 * sequence, same class, host DRAM instead of HDM -- no RSF in the path) has to
 * run: the K at which the twin's CS class dies is the top of the readable
 * window, and it is reported with every w. */
static int         g_ways_geom      = 0;
static const char *g_geom_map       = NULL;
static const char *g_geom_classes   = "U,nC,C,S,CS,nC_S";
static const char *g_geom_ks_u      = "0,16384,65536,131072,262144,524288";
static const char *g_geom_ks_nc     = "0,4096,65536,262144,524288";
static const char *g_geom_ks_c      = "0,512,1024,2048,4096,8192,16384,32768";
static const char *g_geom_ks_s      = "0,8,16,32,64,128,256,512";
static const char *g_geom_ks_cs     = "0,1,2,3,4,6,8,12,16,20,24";
static const char *g_geom_ks_ncs    = "0,64,256,1024,4096,65536";
static const char *g_geom_ks_flip   = NULL;      /* NULL = the CS ladder      */
static const char *g_geom_flip_bits = NULL;      /* NULL = no stage 2         */
static int         g_geom_victims   = 1;
static int         g_geom_cs_reps   = 200;
static int         g_geom_cs_passes = 2;         /* the A/B/A repeat of CS    */
static int         g_geom_shuffle_per_rep = 0;
static int         g_geom_pool_check = 1;
static int         g_geom_scan_reps  = 31;
static long long   g_geom_fill_gib   = 2;
static long long   g_geom_pool_seed  = 0x2545F4914F6CDD1DLL;
static long long   g_geom_pool_dump  = 4096;
static int         g_geom_check_cpu  = 45;       /* socket-1 core, hammer     */
static int         g_geom_check_k    = 1500;
static double      g_geom_posctl_lo  = 1.0e5;    /* 2x below 2.0e5            */
static double      g_geom_posctl_hi  = 5.2e5;    /* 2x above 2.6e5            */
static const char *g_arm             = "hdm_remote";

/* gate bits (spec section 5.4); 1 = PASSED. The probe fills 0,1,2,3,4,6,7;
 * bit 5 (pool check) and bit 8 (the DRAM twin) are cross-run facts the
 * analyzer decides, and are written as 1 here. */
enum { GG_EMPTY=1u, GG_RAIL=2u, GG_FREQ=4u, GG_RUNS=8u, GG_WITNESS=16u,
       GG_POOL=32u, GG_LSF=64u, GG_POSCTL=128u, GG_TWIN=256u };
#define GG_ALL (GG_EMPTY|GG_RAIL|GG_FREQ|GG_RUNS|GG_WITNESS|GG_POOL|GG_LSF| \
                GG_POSCTL|GG_TWIN)

typedef struct {
    cp_class_t cls; int flip; int pass;
    long long  K;   int reps;
    long       slow; long runs; double exp_runs, z;
    uint64_t   med, p25, p75;
    double     snp_rcv_s0, snp_snt_s1, sf_ev_s0;
    long       pool_avail;
    double     reset_ms;
    unsigned   gate;
} geom_row_t;

/* Parse an ascending comma list of line counts. Returns the count, or -1. */
static int geom_parse_ks(const char *s, long long *out, int max)
{
    int n = 0;
    while (s && *s && n < max) {
        char *end = NULL;
        long long v = strtoll(s, &end, 0);
        if (end == s) return -1;
        if (v < 0) return -1;
        if (n && v <= out[n-1]) return -1;
        out[n++] = v;
        s = (*end == ',') ? end + 1 : NULL;
    }
    return n ? n : -1;
}

static const char *geom_ks_for(cp_class_t c)
{
    switch (c) {
    case CP_U:      return g_geom_ks_u;
    case CP_NC:     return g_geom_ks_nc;
    case CP_C:      return g_geom_ks_c;
    case CP_S:      return g_geom_ks_s;
    case CP_CS:     return g_geom_ks_cs;
    case CP_NC_S:   return g_geom_ks_ncs;
    case CP_CS_FLIP:return g_geom_ks_flip ? g_geom_ks_flip : g_geom_ks_cs;
    default:        return g_geom_ks_u;
    }
}

/* ---- the one-parameter fit (spec section 6.2) -----------------------------
 * MLE of N in p(K) = 1 - exp(-K/N) over binomial points, on a log grid, with
 * a profile-likelihood interval at dlogL = 1.92 (the 95 % one-parameter cut).
 * K = 0 points are the g_empty control and carry no information about N (p is
 * identically 0 there), so they are excluded rather than clamped -- including
 * them would let a single unstable victim drag N by an order of magnitude. */
static double geom_loglik(double N, const long long *K, const long *slow,
                          const long *reps, int np)
{
    double ll = 0.0;
    for (int i = 0; i < np; i++) {
        if (K[i] <= 0) continue;
        double p = 1.0 - exp(-(double)K[i] / N);
        if (p < 1e-12) p = 1e-12;
        if (p > 1.0 - 1e-12) p = 1.0 - 1e-12;
        double s = (double)slow[i], f = (double)(reps[i] - slow[i]);
        ll += s * log(p) + f * log(1.0 - p);
    }
    return ll;
}

static double geom_fit_neff(const long long *K, const long *slow,
                            const long *reps, int np, double *lo, double *hi)
{
    int usable = 0;
    for (int i = 0; i < np; i++) if (K[i] > 0) usable++;
    if (usable == 0) { if (lo) *lo = -1; if (hi) *hi = -1; return -1.0; }

    const int    NG   = 6000;
    const double LG0  = log(1.0), LG1 = log(1e10);
    double best = -1e300, bestN = -1.0;
    for (int g = 0; g < NG; g++) {
        double N = exp(LG0 + (LG1 - LG0) * (double)g / (double)(NG - 1));
        double ll = geom_loglik(N, K, slow, reps, np);
        if (ll > best) { best = ll; bestN = N; }
    }
    if (lo || hi) {
        double l = bestN, h = bestN;
        for (int g = 0; g < NG; g++) {
            double N = exp(LG0 + (LG1 - LG0) * (double)g / (double)(NG - 1));
            if (geom_loglik(N, K, slow, reps, np) >= best - 1.92) {
                if (N < l) l = N;
                if (N > h) h = N;
            }
        }
        if (lo) *lo = l;
        if (hi) *hi = h;
    }
    return bestN;
}

/* Wall clock in ms, for reset_ms. CLOCK_MONOTONIC, not the TSC: the reset is
 * not a measured phase and the number only has to be honest to the second. */
static double geom_now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec * 1000.0 + (double)ts.tv_nsec / 1e6;
}

/* 64 store+load pairs on the victim line: the hot rail. Used as the g_rail
 * numerator and, before and after every class, as the g_freq check that caught
 * a downclocked victim faking 15 extra ways on mnode3.
 *
 * THE RAMP IN FRONT IS NOT DECORATION, AND NEITHER IS ITS ABSENCE FROM THE
 * MEASUREMENT. Every measured rep spends ~90 ms inside rsf_saturate_reset()
 * on the FILL core, so the victim core has been idle for 90 ms when its
 * re-read is timed and sits in whatever P-state the governor left it in. Two
 * back-to-back hot rails taken WITHOUT a ramp read 114 ns and 23 ns on this
 * rig -- that is core warmth, and g_freq fired on it in the first smoke. So
 * the rails ramp and the measurement does not: the rails then report the
 * FREQUENCY (which is what g_freq is for), while the reps keep the previous
 * campaign's protocol verbatim. The classification survives the difference by
 * a wide margin -- a survivor reads 27-174 ns and an evicted victim 955 ns and
 * up, so any threshold in between separates them. */
#define GEOM_RAIL_ROUNDS 4
static uint64_t geom_hot_rail(region_t *R, volatile uint64_t *T, int ramp)
{
    host_op_result_t r; uint64_t t[GEOM_RAIL_ROUNDS * 64]; long n = 0;
    int rounds = ramp ? 1 : GEOM_RAIL_ROUNDS;
    for (int q = 0; q < rounds; q++) {
        if (ramp) plat_cpu_pin_and_ramp(R->vic_cpu);
        else { rsf_saturate_reset(R); plat_cpu_pin(R->vic_cpu); }
        host_store_cacheable(T, 0xABCDu, &r); g_sink += r.value_observed;
        _mm_mfence();
        for (int i = 0; i < 64; i++) {
            host_load_cacheable(T, &r); t[n++] = r.latency_ticks;
            g_sink += r.value_observed;
        }
    }
    return med_ns(t, n);
}

static uint64_t geom_slow_rail(region_t *R, volatile uint64_t *T, int ramp)
{
    host_op_result_t r; uint64_t t[GEOM_RAIL_ROUNDS * 64]; long n = 0;
    int rounds = ramp ? 1 : GEOM_RAIL_ROUNDS;
    for (int q = 0; q < rounds; q++) {
        if (ramp) plat_cpu_pin_and_ramp(R->vic_cpu);
        else { rsf_saturate_reset(R); plat_cpu_pin(R->vic_cpu); }
        for (int i = 0; i < 64; i++) {
            host_store_cacheable(T, 0xABCDu, &r); g_sink += r.value_observed;
            _mm_mfence();
            _mm_clflush((const void *)T); _mm_mfence();
            host_load_cacheable(T, &r); t[n++] = r.latency_ticks;
            g_sink += r.value_observed;
        }
    }
    return med_ns(t, n);
}

/* The CHA hammer used by the pool check (spec section 5.3). It runs AFTER all
 * measurement because a hammer leaves a stale RSF entry on every line it
 * touches -- run it first and the K = 0 control fails for no visible reason. */
static int geom_hammer_cha(int sock, volatile uint64_t *va, int reps, int k)
{
    int vote[PLAT_CHA_MAX]; memset(vote, 0, sizeof vote);
    int any = 0;
    for (int i = 0; i < reps; i++) {
        int64_t h = 0, s = 0;
        int c = plat_addr_cha_probe(g_cha, sock, 0, va, k, &h, &s);
        if (c >= 0 && c < PLAT_CHA_MAX) { vote[c]++; any = 1; }
    }
    if (!any) return -1;
    int best = -1, bv = 0, tie = 0;
    for (int i = 0; i < PLAT_CHA_MAX; i++) {
        if (vote[i] > bv) { bv = vote[i]; best = i; tie = 0; }
        else if (vote[i] == bv && bv) tie = 1;
    }
    if (tie || bv * 2 <= reps) return -1;
    return best;
}

static int run_ways_geometry(region_t *R, uint64_t thresh_arg)
{
    plat_addr_map_t map;
    plat_addr_map_init(&map);
    if (!g_geom_map) {
        fprintf(stderr, "--ways-geometry needs --geom-map <addr_map.txt> "
                        "(the HDM-extended table; see doc/closed_issues/cha_hash_hi.md)\n");
        return 1;
    }
    if (plat_addr_map_load(&map, g_geom_map) != 0) {
        fprintf(stderr, "--geom-map: cannot load %s\n", g_geom_map);
        return 1;
    }
    if (map.c0 < 0) {
        fprintf(stderr, "--geom-map %s has NO high table (c0 = -1): it cannot answer "
                        "for HDM addresses. Use the table from Step 0.\n", g_geom_map);
        return 1;
    }
    if (map.set_lo <= 0 || map.set_hi < map.set_lo) {
        fprintf(stderr, "--geom-map %s has no VERIFIED set range (set_lo %d set_hi %d)\n",
                g_geom_map, map.set_lo, map.set_hi);
        return 1;
    }
    say("GEOMETRY  arm=%s  map=%s  (set PA[%d:%d], %u sets, hi_delta[38]=%d, "
        "hi_windows=%d residual=%d)\n",
        g_arm, g_geom_map, map.set_hi, map.set_lo, plat_addr_nsets(&map),
        map.hi_delta[38], map.hi_windows, map.hi_residual);

    /* ---- the class list, in the spec's order (section 4.2) --------------- */
    cp_class_t cls[32]; int flip[32]; int ncls = 0;
    {
        const char *s = g_geom_classes;
        char buf[32];
        while (s && *s && ncls < 30) {
            const char *comma = strchr(s, ',');
            size_t len = comma ? (size_t)(comma - s) : strlen(s);
            if (len >= sizeof buf) len = sizeof buf - 1;
            memcpy(buf, s, len); buf[len] = 0;
            if (cp_class_parse(buf, &cls[ncls], &flip[ncls]) != 0) {
                fprintf(stderr, "--geom-classes: unknown class '%s'\n", buf);
                return 1;
            }
            ncls++;
            s = comma ? comma + 1 : NULL;
        }
    }
    if (g_geom_flip_bits) {
        const char *s = g_geom_flip_bits;
        while (s && *s && ncls < 30) {
            char *end = NULL;
            long b = strtol(s, &end, 0);
            if (end == s) break;
            if (b >= map.set_lo && b < 64) { cls[ncls] = CP_CS_FLIP; flip[ncls] = (int)b; ncls++; }
            else fprintf(stderr, "--geom-flip-bits: bit %ld below set_lo %d, ignored\n",
                         b, map.set_lo);
            s = (*end == ',') ? end + 1 : NULL;
        }
    }

    /* ---- pools ----------------------------------------------------------- */
    plat_buf_t fill;
    size_t fill_bytes = (size_t)g_geom_fill_gib << 30;
    if (plat_buf_alloc(&fill, fill_bytes, R->fill_node, PLAT_PAGE_1G) != 0) {
        fprintf(stderr, "geometry: fill pool alloc failed (%lld GiB of 1 GiB pages on node %d).\n"
                        "  The spec forbids falling back to 2 MiB: a 2 MiB pool does not hold\n"
                        "  enough CS-class lines for the ladder. Reserve the pages and retry:\n"
                        "    echo N | sudo tee /sys/devices/system/node/node%d/hugepages/"
                        "hugepages-1048576kB/nr_hugepages\n",
                g_geom_fill_gib, R->fill_node, R->fill_node);
        return 1;
    }
    long long nlines = (long long)(fill.bytes / LINE);
    say("  fill pool: %.0f GiB = %lld lines on node %d, %zu PA chunk(s)\n",
        (double)fill.bytes / 1073741824.0, nlines, R->fill_node, fill.nchunks);
    {
        FILE *cf = csv_open("../raw/fill_chunks.csv");
        if (cf) {
            fprintf(cf, "chunk,phys,bytes,lines\n");
            for (size_t i = 0; i < fill.nchunks; i++)
                fprintf(cf, "%zu,0x%llx,%zu,%zu\n", i,
                        (unsigned long long)fill.chunks[i].phys,
                        fill.chunks[i].bytes, fill.chunks[i].bytes / LINE);
            fclose(cf);
        }
    }

    uint32_t *ids = malloc((size_t)nlines * sizeof(uint32_t));
    if (!ids) { fprintf(stderr, "geometry: index array alloc failed (%lld lines)\n", nlines);
                plat_buf_free(&fill); return 1; }

    /* ---- CSVs ------------------------------------------------------------ */
    FILE *rf = csv_open("rsf_geom.csv");
    if (rf) fprintf(rf, "label,arm,class,flip_bit,pass,victim_id,victim_pa,victim_cha,"
                        "victim_set,K,rep,ns,slow\n");
    FILE *sf = csv_open("rsf_geom_summary.csv");
    if (sf) fprintf(sf, "label,arm,class,flip_bit,pass,victim_id,victim_pa,victim_cha,"
                        "victim_set,K,reps,evict_pct,runs,exp_runs,z,med_ns,p25_ns,p75_ns,"
                        "snp_rcv_s0,snp_snt_s1,sf_ev_s0,pool_avail,reset_ms,gate\n");

    long long ks[64];
    unsigned char *seq = NULL; uint64_t *lat = NULL;
    int    maxreps = g_stab_reps > g_geom_cs_reps ? g_stab_reps : g_geom_cs_reps;
    seq = malloc((size_t)maxreps);
    lat = malloc((size_t)maxreps * sizeof(uint64_t));
    geom_row_t *rows = malloc(sizeof(geom_row_t) * 64);
    if (!seq || !lat || !rows) { fprintf(stderr, "geometry: malloc failed\n");
        free(ids); plat_buf_free(&fill); return 1; }

    host_op_result_t r;
    int rc = 0, run_void = 0;
    unsigned run_gate = GG_ALL;
    double u_neff = -1, u_lo = -1, u_hi = -1;
    double reset_ms_first10 = 0; int reset_n10 = 0;

    /* Victims already taken: a later victim must differ in BOTH cha and set,
     * so the two are not each other's C / S class by accident. */
    int taken_cha[8], taken_set[8], ntaken = 0;

    for (int vslot = 0; vslot < g_geom_victims && !run_void; vslot++) {
        /* One victim alive at a time (spec section 9.10): the pool is freed
         * before the next victim's is allocated, so victim 1's M-state line
         * cannot act as victim 2's interferer. */
        plat_buf_t vpool;
        if (plat_buf_alloc(&vpool, (size_t)g_vic_candidates * PAGE, R->vic_node,
                           PLAT_PAGE_2M) != 0) {
            fprintf(stderr, "geometry: victim pool alloc failed\n"); rc = 1; break; }

        long long vid = -1; long voff = 0; volatile uint64_t *T = NULL;
        uint64_t vpa = 0; int vcha = -1; uint32_t vset = 0xFFFFFFFFu;
        double v_empty_pct = 100.0;
        g_scan_rng = (uint64_t)g_victim_seed;
        for (long long i = 0; i < g_vic_candidates; i++) {
            long off = (i < g_vic_candidates / 2) ? (long)(i & 63)
                                                  : (long)(scan_rand64() & 63);
            volatile uint64_t *C =
                (volatile uint64_t *)((char *)vpool.base + (size_t)i * PAGE + (size_t)off * LINE);
            uint64_t pa = plat_virt_to_phys((const void *)C);
            int c = plat_addr_cha_of(&map, pa);
            uint32_t st = plat_addr_set_of(&map, pa);
            if (c < 0 || st == 0xFFFFFFFFu) continue;      /* map refuses it   */
            int clash = 0;
            for (int t = 0; t < ntaken; t++)
                if (taken_cha[t] == c || taken_set[t] == (int)st) clash = 1;
            if (clash) continue;
            long slow = 0;
            for (int rep = 0; rep < g_geom_scan_reps; rep++) {
                rsf_saturate_reset(R);
                plat_cpu_pin(R->vic_cpu);
                host_store_cacheable(C, 0xABCDu, &r); g_sink += r.value_observed;
                _mm_mfence();
                host_load_cacheable(C, &r); g_sink += r.value_observed;
                if (host_tsc_to_ns(r.latency_ticks) > thresh_arg) slow++;
            }
            double e = 100.0 * (double)slow / (double)g_geom_scan_reps;
            say("   cand %lld off=%ld pa=0x%llx cha=%d set=%u empty=%.1f%%%s\n",
                i, off, (unsigned long long)pa, c, st, e, e <= 5.0 ? "  <- taken" : "");
            if (e <= 5.0) { vid = i; voff = off; T = C; vpa = pa; vcha = c; vset = st;
                            v_empty_pct = e; break; }
        }
        if (vid < 0) {
            fprintf(stderr, "geometry: no stable victim with a mappable PA in %lld candidates\n",
                    g_vic_candidates);
            plat_buf_free(&vpool); rc = 1; break;
        }
        taken_cha[ntaken] = vcha; taken_set[ntaken] = (int)vset;
        if (ntaken < 7) ntaken++;

        /* TWO PAIRS OF RAILS, FOR TWO DIFFERENT JOBS.
         * The REP rails run the rep's own protocol (one reset, then the victim
         * store and the timed loads) on an unramped core, because that is the
         * state every measured re-read is taken in -- they are what the slow
         * threshold must sit between. The RAMPED rails pin the frequency, so
         * g_freq compares a like-for-like number before and after each class
         * instead of the governor's mood (23 ns and 114 ns back to back on
         * this rig, which fired the gate on the first smoke). */
        uint64_t hot0  = geom_hot_rail (R, T, 0);
        uint64_t cold0 = geom_slow_rail(R, T, 0);
        uint64_t hotr0 = geom_hot_rail (R, T, 1);
        uint64_t coldr = geom_slow_rail(R, T, 1);
        uint64_t thresh = g_slow_ns ? (uint64_t)g_slow_ns
                                    : hot0 + (uint64_t)(0.6 * (double)(cold0 > hot0 ? cold0 - hot0 : 1));
        unsigned vgate = GG_ALL;
        if (!(coldr > 3 * hotr0)) vgate &= ~GG_RAIL;
        if (v_empty_pct > 5.0)    vgate &= ~GG_EMPTY;

        say("\nVICTIM %d  id=%lld off=%ld pa=0x%llx cha=%d set=%u\n"
            "  rep rails    hot=%lu ns  slow=%lu ns  -> thresh=%lu ns\n"
            "  ramped rails hot=%lu ns  slow=%lu ns  (g_rail / g_freq)\n"
            "  reps=%d (CS %d)\n",
            vslot + 1, vid, voff, (unsigned long long)vpa, vcha, vset,
            (unsigned long)hot0, (unsigned long)cold0, (unsigned long)thresh,
            (unsigned long)hotr0, (unsigned long)coldr,
            g_stab_reps, g_geom_cs_reps);
        plat_report_kv_int(G_REP, "victim_pa", (long long)vpa);
        plat_report_kv_int(G_REP, "victim_cha", vcha);
        plat_report_kv_int(G_REP, "victim_set", (long long)vset);
        plat_report_kv_int(G_REP, "slow_thresh_ns", (long long)thresh);
        plat_report_kv_int(G_REP, "hot_med_ns_before", (long long)hotr0);
        plat_report_kv_int(G_REP, "hot_rep_rail_ns", (long long)hot0);
        plat_report_kv_int(G_REP, "slow_rep_rail_ns", (long long)cold0);
        plat_report_kv_int(G_REP, "slow_ramped_rail_ns", (long long)coldr);
        if (!(vgate & GG_RAIL))
            say("  !! g_rail FAILED: slow rail %lu is not > 3x hot rail %lu -- "
                "this arm cannot tell a survivor from a refetch\n",
                (unsigned long)coldr, (unsigned long)hotr0);

        say("   %-9s %4s %10s %9s %9s %7s %8s %8s %9s %9s %6s\n",
            "class", "pass", "K", "avail", "evict%", "runs", "Z", "sfEv/rep",
            "med_ns", "reset_ms", "gate");

        /* ---- the classes, in order; CS repeats as pass 2 at the end ------ */
        int total_stages = ncls + (g_geom_cs_passes > 1 ? 1 : 0);
        for (int stage = 0; stage < total_stages && !run_void; stage++) {
            int is_repeat = (stage >= ncls);
            cp_class_t c = is_repeat ? CP_CS : cls[stage];
            int fb        = is_repeat ? -1    : flip[stage];
            int pass      = is_repeat ? 2 : 1;
            if (is_repeat) {
                /* only repeat CS if it was actually in the class list */
                int had = 0;
                for (int i = 0; i < ncls; i++) if (cls[i] == CP_CS) had = 1;
                if (!had) continue;
            }
            char cname[16]; cp_class_name(c, fb, cname, sizeof cname);

            long skipped = 0;
            long avail = congruent_pool_enum(&map, &fill, vpa, c, fb, ids,
                                             (long)nlines, &skipped);
            if (avail < 0) {
                fprintf(stderr, "geometry: class %s: the map refuses this victim\n", cname);
                rc = 1; break;
            }
            if (c == CP_U || c == CP_NC)
                congruent_pool_shuffle(ids, avail, (uint64_t)g_geom_pool_seed ^ (uint64_t)vid);

            int nk = geom_parse_ks(geom_ks_for(c), ks, 64);
            if (nk < 0) { fprintf(stderr, "geometry: bad ladder for %s\n", cname); rc = 1; break; }

            /* the pool dump: the prefix the ladder actually touches, capped */
            {
                /* Per VICTIM: the pools differ between victims (different
                 * (cha, set)), and one filename per class silently kept only
                 * the last victim's. */
                char nm[96];
                snprintf(nm, sizeof nm, "../raw/pool_v%lld_%s.csv", vid, cname);
                FILE *pf = csv_open(nm);
                if (pf) {
                    fprintf(pf, "idx,line_idx,pa,cha_pred,set_pred\n");
                    long dump = ks[nk-1];
                    if (dump > avail) dump = avail;
                    if (dump > g_geom_pool_dump) dump = (long)g_geom_pool_dump;
                    for (long i = 0; i < dump; i++) {
                        uint64_t pa = cp_line_pa(&fill, ids[i]);
                        fprintf(pf, "%ld,%u,0x%llx,%d,%u\n", i, ids[i],
                                (unsigned long long)pa,
                                plat_addr_cha_of(&map, pa), plat_addr_set_of(&map, pa));
                    }
                    fclose(pf);
                }
            }

            int reps = (c == CP_CS) ? g_geom_cs_reps : g_stab_reps;
            if (reps > maxreps) reps = maxreps;
            int nrows = 0, lsf_broken = 0;
            uint64_t hotA = geom_hot_rail(R, T, 1);

            for (int ki = 0; ki < nk; ki++) {
                long long K = ks[ki];
                if (K > avail) {
                    say("   %-9s %4d %10lld %9ld  SKIPPED: pool has only %ld lines\n",
                        cname, pass, K, avail, avail);
                    pt("geom_skip arm=%s class=%s pass=%d K=%lld pool_avail=%ld "
                       "reason=pool_too_small", g_arm, cname, pass, K, avail);
                    continue;
                }
                long slow = 0, witness_ok = 1;
                double rms = 0;
                if (g_bipmon) memset(g_bi, 0, sizeof g_bi);
                for (int rep = 0; rep < reps; rep++) {
                    double t0 = geom_now_ms();
                    rsf_saturate_reset(R);
                    double dt = geom_now_ms() - t0;
                    rms += dt;
                    if (reset_n10 < 10) { reset_ms_first10 += dt; reset_n10++; }
                    if (g_geom_shuffle_per_rep && (c == CP_U || c == CP_NC))
                        congruent_pool_shuffle(ids, avail,
                            (uint64_t)g_geom_pool_seed ^ (uint64_t)(vid * 1000 + rep));

                    plat_cpu_pin(R->vic_cpu);
                    host_store_cacheable(T, 0xABCDu, &r); g_sink += r.value_observed;
                    _mm_mfence();

                    plat_cpu_pin(R->fill_cpu);
                    uint64_t pa_[2*BI_NSLOT], pb_[2*BI_NSLOT];
                    if (g_bipmon) { pm_freeze(1); pm_sum_n(pa_, BI_NSLOT); pm_freeze(0); }
                    long stores = 0, sampled = 0, readback = 0;
                    for (long long k = 0; k < K; k++) {
                        volatile uint64_t *p =
                            (volatile uint64_t *)((char *)fill.base + (size_t)ids[k] * LINE);
                        *p = 0x1234u; stores++;
                        if ((k & 63) == 0) { uint64_t v = *p; g_sink += v;
                                             sampled++; if (v == 0x1234u) readback++; }
                    }
                    _mm_mfence();
                    if (g_bipmon) { pm_freeze(1); pm_sum_n(pb_, BI_NSLOT);
                        for (int s = 0; s < 2; s++) for (int e = 0; e < BI_NSLOT; e++)
                            g_bi[s][e] += pb_[s*BI_NSLOT+e] - pa_[s*BI_NSLOT+e]; }
                    /* The self-witness: gcc -O2 has deleted a volatile-looking
                     * publish in this repo before, and a fill that never
                     * happened looks exactly like a flat, believable curve. */
                    if (stores != K || readback != sampled) witness_ok = 0;

                    plat_cpu_pin(R->vic_cpu);
                    host_load_cacheable(T, &r); g_sink += r.value_observed;
                    lat[rep] = r.latency_ticks;
                    seq[rep] = (host_tsc_to_ns(r.latency_ticks) > thresh) ? 1 : 0;
                    if (seq[rep]) slow++;
                    if (rf) fprintf(rf, "%s,%s,%s,%d,%d,%lld,0x%llx,%d,%u,%lld,%d,%lu,%d\n",
                                    g_label, g_arm, cname, fb, pass, vid,
                                    (unsigned long long)vpa, vcha, vset, K, rep,
                                    (unsigned long)host_tsc_to_ns(r.latency_ticks),
                                    (int)seq[rep]);
                }
                long runs = 0; double mu = 0;
                double z = runs_test_z(seq, reps, &runs, &mu);
                double pct = 100.0 * (double)slow / (double)reps;
                uint64_t p25, p50, p75; pct3(lat, reps, &p25, &p50, &p75);
                double fills = (double)K * (double)reps;
                double rcv = fills ? (double)g_bi[0][BI_IPQ]  / (double)reps : 0.0;
                double snt = fills ? (double)g_bi[1][BI_SNP]  / (double)reps : 0.0;
                double sfe = fills ? (double)g_bi[0][BI_SFEV] / (double)reps : 0.0;

                unsigned g = vgate;
                if (pct > 10.0 && pct < 90.0 && (z <= -2.0 || z >= 2.0)) g &= ~GG_RUNS;
                if (!witness_ok) g &= ~GG_WITNESS;
                /* g_lsf is scoped to the CS family (spec 5.2), and once it
                 * fires it stays clear for every LARGER K of that class.
                 * Outside CS it would be meaningless: a 512 Ki-line U or nC
                 * fill evicts local-SF entries by sheer volume with no bearing
                 * on the victim's own set, and gating on it would throw away
                 * the positive control. sf_ev_s0 is in the CSV for every
                 * class regardless, so nothing is hidden. */
                if (g_bipmon && (c == CP_CS || c == CP_CS_FLIP)) {
                    if (sfe >= 0.5) lsf_broken = 1;
                    if (lsf_broken) g &= ~GG_LSF;
                }
                if (K == 0 && pct > 5.0)     g &= ~GG_EMPTY;

                geom_row_t *row = &rows[nrows < 64 ? nrows : 63];
                row->cls = c; row->flip = fb; row->pass = pass; row->K = K;
                row->reps = reps; row->slow = slow; row->runs = runs;
                row->exp_runs = mu; row->z = z; row->med = p50; row->p25 = p25;
                row->p75 = p75; row->snp_rcv_s0 = rcv; row->snp_snt_s1 = snt;
                row->sf_ev_s0 = sfe; row->pool_avail = avail;
                row->reset_ms = reps ? rms / (double)reps : 0.0; row->gate = g;
                if (nrows < 64) nrows++;

                say("   %-9s %4d %10lld %9ld %8.1f%% %7ld %8.2f %8.3f %9lu %9.1f %6u\n",
                    cname, pass, K, avail, pct, runs, z, sfe,
                    (unsigned long)p50, row->reset_ms, g);
                pt("geom arm=%s class=%s flip=%d pass=%d victim=%lld K=%lld reps=%d "
                   "evict=%.1f runs=%ld exp_runs=%.1f z=%.2f med=%lu sf_ev_s0=%.4f "
                   "snp_rcv_s0=%.4f snp_snt_s1=%.4f pool_avail=%ld gate=%u",
                   g_arm, cname, fb, pass, vid, K, reps, pct, runs, mu, z,
                   (unsigned long)p50, sfe, rcv, snt, avail, g);
                if (rf) fflush(rf);
                fflush(stdout);              /* a 40-minute run must be watchable */
                if (G_LOG) fflush(G_LOG);
            }

            uint64_t hotB = geom_hot_rail(R, T, 1);
            unsigned cgate = GG_ALL;
            {
                double d = (double)hotB - (double)hotA;
                if (d < 0) d = -d;
                if (hotA == 0 || d > 0.30 * (double)hotA) {
                    cgate &= ~GG_FREQ;
                    say("   !! g_freq FAILED on class %s: hot rail %lu -> %lu ns "
                        "(> 30 %%). Suspect frequency before geometry.\n",
                        cname, (unsigned long)hotA, (unsigned long)hotB);
                }
            }

            /* U is the positive control: fit it now and stop the run if it
             * does not reproduce the previous campaign's N (spec 4.3 Step 2). */
            if (c == CP_U) {
                long long kk[64]; long ss[64], nn[64]; int np = 0;
                for (int i = 0; i < nrows; i++) {
                    kk[np] = rows[i].K; ss[np] = rows[i].slow; nn[np] = rows[i].reps; np++;
                }
                u_neff = geom_fit_neff(kk, ss, nn, np, &u_lo, &u_hi);
                say("   U positive control: N_eff = %.3g  [%.3g, %.3g]  "
                    "(accept %.3g .. %.3g)\n", u_neff, u_lo, u_hi,
                    g_geom_posctl_lo, g_geom_posctl_hi);
                pt("geom_posctl arm=%s victim=%lld n_eff=%.6g n_eff_lo=%.6g n_eff_hi=%.6g "
                   "lo=%.6g hi=%.6g", g_arm, vid, u_neff, u_lo, u_hi,
                   g_geom_posctl_lo, g_geom_posctl_hi);
                plat_report_kv_dbl(G_REP, "u_n_eff", u_neff);
                if (!(u_neff >= g_geom_posctl_lo && u_neff <= g_geom_posctl_hi)) {
                    run_gate &= ~GG_POSCTL;
                    if (!strncmp(g_arm, "hdm_remote", 10)) {
                        say("   !! g_posctl FAILED: the U ladder does not reproduce the "
                            "recorded RSF capacity. The whole run is void (spec 5.4 bit 7).\n");
                        run_void = 1;
                    } else {
                        say("   (g_posctl is not applied on arm %s -- only the hdm_remote "
                            "arm has an RSF in the path)\n", g_arm);
                        run_gate |= GG_POSCTL;
                    }
                }
            }

            for (int i = 0; i < nrows; i++) {
                unsigned g = rows[i].gate & cgate & run_gate;
                if (sf) fprintf(sf,
                    "%s,%s,%s,%d,%d,%lld,0x%llx,%d,%u,%lld,%d,%.2f,%ld,%.2f,%.3f,"
                    "%lu,%lu,%lu,%.4f,%.4f,%.4f,%ld,%.1f,%u\n",
                    g_label, g_arm, cname, rows[i].flip, rows[i].pass, vid,
                    (unsigned long long)vpa, vcha, vset, rows[i].K, rows[i].reps,
                    100.0 * (double)rows[i].slow / (double)rows[i].reps,
                    rows[i].runs, rows[i].exp_runs, rows[i].z,
                    (unsigned long)rows[i].med, (unsigned long)rows[i].p25,
                    (unsigned long)rows[i].p75, rows[i].snp_rcv_s0,
                    rows[i].snp_snt_s1, rows[i].sf_ev_s0, rows[i].pool_avail,
                    rows[i].reset_ms, g);
            }
            if (sf) fflush(sf);
        }

        uint64_t hot1 = geom_hot_rail(R, T, 1);
        plat_report_kv_int(G_REP, "hot_med_ns_after", (long long)hot1);
        say("  victim %lld ramped hot rail: %lu ns before -> %lu ns after\n",
            vid, (unsigned long)hotr0, (unsigned long)hot1);

        /* ---- the pool check, LAST (spec 5.3) ----------------------------- */
        if (g_geom_pool_check && !run_void) {
            FILE *pf = csv_open("rsf_geom_pool_check.csv");
            if (pf) fprintf(pf, "class,flip_bit,line_idx,pa,cha_pred,set_pred,cha_meas,"
                                "margin_win,margin_runner,localized,match\n");
            plat_cha_t *saved = g_cha;
            if (!g_cha) g_cha = plat_cha_open(2);
            if (g_cha) {
                static const plat_cha_evt_t HAM[PLAT_CHA_SLOTS] = {
                    { "REQ_RD", CHA_EV_REQUESTS, REQUESTS_PMON_UMASK_READS, 0 },
                    { "REQ_RD", CHA_EV_REQUESTS, REQUESTS_PMON_UMASK_READS, 0 },
                    { "REQ_RD", CHA_EV_REQUESTS, REQUESTS_PMON_UMASK_READS, 0 },
                    { "REQ_RD", CHA_EV_REQUESTS, REQUESTS_PMON_UMASK_READS, 0 },
                };
                plat_cha_program(g_cha, HAM, 1);
                /* Hammer from the HOME socket's own core: a hammer inserts a
                 * tracking entry, and one issued from socket 0 would leave a
                 * fresh stale RSF entry on every line it touched. */
                long long hpf = plat_cpu_prefetch_disable(g_geom_check_cpu);
                plat_cpu_pin_and_ramp(g_geom_check_cpu);
                int hsock = numa_node_of_cpu(g_geom_check_cpu) == 0 ? 0 : 1;
                uint64_t rng = (uint64_t)g_geom_pool_seed;
                for (int stage = 0; stage < ncls; stage++) {
                    cp_class_t c = cls[stage]; int fb = flip[stage];
                    char cname[16]; cp_class_name(c, fb, cname, sizeof cname);
                    long avail = congruent_pool_enum(&map, &fill, vpa, c, fb, ids,
                                                     (long)nlines, NULL);
                    if (avail <= 0) continue;
                    if (c == CP_U || c == CP_NC)
                        congruent_pool_shuffle(ids, avail,
                            (uint64_t)g_geom_pool_seed ^ (uint64_t)vid);
                    int nhit = 0, nloc = 0;
                    for (int s = 0; s < 64; s++) {
                        long i;
                        if (s < 32) i = s;
                        else {
                            rng = rng * 6364136223846793005ULL + 1442695040888963407ULL;
                            i = (long)((rng >> 17) % (uint64_t)avail);
                        }
                        if (i >= avail) continue;
                        uint64_t pa = cp_line_pa(&fill, ids[i]);
                        volatile uint64_t *va =
                            (volatile uint64_t *)((char *)fill.base + (size_t)ids[i] * LINE);
                        int pred = plat_addr_cha_of(&map, pa);
                        int64_t hit = 0, run = 0;
                        int meas = plat_addr_cha_probe(g_cha, hsock, 0, va,
                                                       g_geom_check_k, &hit, &run);
                        if (meas < 0) meas = geom_hammer_cha(hsock, va, 3, g_geom_check_k);
                        int localized = meas >= 0;
                        int match = localized && meas == pred;
                        if (localized) nloc++;
                        if (match) nhit++;
                        if (pf) fprintf(pf, "%s,%d,%u,0x%llx,%d,%u,%d,%lld,%lld,%d,%d\n",
                                        cname, fb, ids[i], (unsigned long long)pa, pred,
                                        plat_addr_set_of(&map, pa), meas,
                                        (long long)hit, (long long)run, localized, match);
                    }
                    double pctm = nloc ? 100.0 * (double)nhit / (double)nloc : 0.0;
                    say("   pool check %-9s localized %2d/64  cha match %2d (%.0f %%)%s\n",
                        cname, nloc, nhit, pctm, pctm >= 95.0 ? "" : "   <- g_pool FAILED");
                    pt("geom_pool_check arm=%s class=%s localized=%d match=%d pct=%.1f",
                       g_arm, cname, nloc, nhit, pctm);
                }
                /* and the victim itself */
                {
                    int64_t hit = 0, run = 0;
                    int meas = plat_addr_cha_probe(g_cha, hsock, 0, T, g_geom_check_k, &hit, &run);
                    if (meas < 0) meas = geom_hammer_cha(hsock, T, 3, g_geom_check_k);
                    say("   pool check victim  pa=0x%llx cha_pred=%d cha_meas=%d%s\n",
                        (unsigned long long)vpa, vcha, meas,
                        meas == vcha ? "" : "   <- MISMATCH");
                    pt("geom_pool_check_victim arm=%s pa=0x%llx cha_pred=%d cha_meas=%d",
                       g_arm, (unsigned long long)vpa, vcha, meas);
                    if (pf) fprintf(pf, "victim,-1,0,0x%llx,%d,%u,%d,%lld,%lld,%d,%d\n",
                                    (unsigned long long)vpa, vcha, vset, meas,
                                    (long long)hit, (long long)run,
                                    meas >= 0, meas == vcha);
                }
                plat_cpu_prefetch_restore(g_geom_check_cpu, hpf);
                if (!saved) { plat_cha_close(g_cha); g_cha = NULL; }
                else plat_cha_program(g_cha, BI_SLOT, BI_NSLOT);
            } else {
                say("   pool check SKIPPED: plat_cha_open failed (root? modprobe msr?)\n");
            }
            if (pf) fclose(pf);
        }

        _mm_clflush((const void *)T); _mm_mfence();
        plat_buf_free(&vpool);
    }

    if (reset_n10)
        plat_report_kv_dbl(G_REP, "reset_ms_first10", reset_ms_first10 / (double)reset_n10);
    plat_report_kv(G_REP, "arm", "%s", g_arm);
    plat_report_kv(G_REP, "map_path", "%s", g_geom_map);
    plat_report_kv_int(G_REP, "hi_delta_38", map.hi_delta[38]);
    plat_report_kv_int(G_REP, "set_lo", map.set_lo);
    plat_report_kv_int(G_REP, "set_hi", map.set_hi);
    plat_report_kv_int(G_REP, "pool_seed", g_geom_pool_seed);
    plat_report_kv_int(G_REP, "geom_fill_gib", g_geom_fill_gib);

    if (rf) fclose(rf);
    if (sf) fclose(sf);
    free(seq); free(lat); free(rows); free(ids);
    plat_buf_free(&fill);

    say("\n  READ IT LIKE THIS (spec section 6.3):\n");
    say("   * nC flat and C ~ U/32          -> the RSF is SLICED per CHA.\n");
    say("   * S << U and CS rising by K<=24 -> it is also SET-INDEXED on PA[16:6];\n"
        "     CS's N_eff is the per-set ways w -- but only if the dram_remote twin's\n"
        "     CS class is still flat at the same K. If both die together, the local\n"
        "     SF killed the victim and w is NOT measured (verdict masked_by_local_sf).\n");
    say("   * S ~ U and CS ~ C              -> sliced but NOT indexed on these bits.\n");
    say("   * nC ~ U                        -> not sliced at all; then S tells G0 from G4.\n");
    say("   * The analyzer does this arithmetic with CIs:\n"
        "     python3 python/experiments/rsf_congruent_geometry/analyze_rsf_geom.py\n");
    return rc;
}


static const plat_opt_t OPTS[] = {
    { "victim-node", PLAT_OPT_INT, &g_vic_node,  "NUMA node of the victim lines (-1 = HDM auto)" },
    { "fill-node",   PLAT_OPT_INT, &g_fill_node, "NUMA node of the fill walk (-2 = victim node)" },
    { "victim-cpu",  PLAT_OPT_INT, &g_vic_cpu,   "cpu whose socket caches the victims" },
    { "fill-cpu",    PLAT_OPT_INT, &g_fill_cpu,  "cpu that writes the fill (-1 = victim cpu)" },
    { "victims",     PLAT_OPT_INT, &g_victims,   "victim lines (<= 64)" },
    { "max-lines",   PLAT_OPT_U64, &g_max_lines, "largest fill N" },
    { "reps",        PLAT_OPT_INT, &g_reps,      "seed+measure repetitions per ladder point" },
    { "slow-ns",     PLAT_OPT_U64, &g_slow_ns,   "fixed slow threshold, ns (0 = per-run refs)" },
    { "bi-pmon",     PLAT_OPT_FLAG,&g_bipmon,    "count back-invalidations over the fill (TOR_INSERTS.IPQ / SNOOPS_SENT.ALL)" },
    { "page",        PLAT_OPT_STR, &g_page_s,    "4K | 2M | 1G (the fill's physical layout)" },
    { "capacity",    PLAT_OPT_FLAG,&g_capacity,  "run the victim/fill capacity sweep (the default when no mode flag is given)" },
    { "step0",       PLAT_OPT_FLAG,&g_step0,     "entry-lifecycle gate: does the Remote-SF entry survive a silent evict / CLFLUSH?" },
    { "optime",      PLAT_OPT_FLAG,&g_optime,    "op-A/op-B SF-delay campaign: events 29 (snoop) + 30 (insert)" },
    { "snoop-cha",   PLAT_OPT_FLAG,&g_snoopcha,  "which CHA emits the stale-entry snoop = where the Remote SF lives" },
    { "memtype",     PLAT_OPT_STR, &g_memtype,   "hdm | dram (the optime/snoopcha pool home)" },
    { "dram-node",   PLAT_OPT_INT, &g_dram_node, "explicit node for --memtype dram" },
    { "perop-csv",   PLAT_OPT_STR, &g_perop_csv, "optime per-op CSV path (default: <out-dir>/csv/rsf_optime.csv)" },
    { "probe-cpu",   PLAT_OPT_INT, &g_probe_cpu, "the S1 probe cpu for step0/optime/snoop-cha" },
    { "label",       PLAT_OPT_STR, &g_label,     "free-form tag copied into every CSV row" },
    { "sweep",       PLAT_OPT_STR, &g_sweep_s,   "fill-N ladder, ascending comma list" },
    { "fill-stride-lines", PLAT_OPT_U64, &g_fill_stride, "fill_line(k) = base + k*S*64B; changes observed PA bucket coverage" },
    { "max-footprint-lines", PLAT_OPT_U64, &g_max_footprint, "fill allocation in lines (0 = max-lines * stride; must cover the span)" },
    { "rsf-reset",   PLAT_OPT_STR, &g_rsf_reset_s, "none | saturate (Stage A: none; Stage B must be saturate)" },
    { "reset-lines", PLAT_OPT_U64, &g_reset_lines, "reset pool line count (default 1572864 = 96 MiB)" },
    { "reset-page",  PLAT_OPT_STR, &g_reset_page_s, "4K | 2M | 1G for the reset pool" },
    { "reset-clflush", PLAT_OPT_INT, &g_reset_clflush, "CLFLUSH each reset line after touch (1 = stale entries, no live copies)" },
    { "ways-reset-gate", PLAT_OPT_FLAG, &g_reset_gate, "Stage B batch reset gate: empty/aggregate/ABA cases (requires --rsf-reset saturate)" },
    { "ways-victim-scan", PLAT_OPT_FLAG, &g_victim_scan, "Stage B single-victim reset stability scan (requires --rsf-reset saturate)" },
    { "victim-candidates", PLAT_OPT_U64, &g_vic_candidates, "victim address candidates to scan (default 1024)" },
    { "scan-reps",    PLAT_OPT_INT, &g_scan_reps,    "reset-reps per victim (default 63)" },
    { "confirm-reps", PLAT_OPT_INT, &g_confirm_reps, "extra reset-reps for victims that look stable (default 127)" },
    { "victim-seed",  PLAT_OPT_U64, &g_victim_seed,  "PRNG seed for the random-offset victims (recorded in the manifest)" },
    { "ways-attack",  PLAT_OPT_FLAG, &g_ways_attack, "Stage B fixed attack oracle on one stable victim (requires --rsf-reset saturate)" },
    { "attack-victim", PLAT_OPT_U64, &g_attack_victim, "victim id to attack (the deterministic pool index)" },
    { "attack-reps",  PLAT_OPT_INT, &g_attack_reps, "reset-reps per attack set (default 63)" },
    { "attack-sets",  PLAT_OPT_STR, &g_attack_sets_s, "comma list: empty,aggregate_20m/32m/48m,stride_2/4/8,same_2m_offset,same_1g_offset,random_pa" },
    { "attack-pool-page", PLAT_OPT_STR, &g_attack_pool_page_s, "1G | 2M for the candidate pool (no silent downgrade)" },
    { "attack-lines", PLAT_OPT_U64, &g_attack_lines, "touched lines for the aggregate/stride sets (default 786432)" },
    { "attack-seed",  PLAT_OPT_U64, &g_attack_seed,  "random_pa permutation seed (recorded in the manifest)" },
    { "ways-conflict", PLAT_OPT_FLAG, &g_ways_conflict, "Stage B conflict search + shrink on stable victims (requires --rsf-reset saturate)" },
    { "conflict-targets", PLAT_OPT_INT, &g_conflict_targets, "stable targets to search (default 4)" },
    { "conflict-reps", PLAT_OPT_INT, &g_conflict_reps, "group-test reps (final_reps, default 9)" },
    { "conflict-scan-reps", PLAT_OPT_INT, &g_conflict_scan_reps, "in-process victim scan reps (default 63)" },
    { "conflict-initial-max", PLAT_OPT_U64, &g_conflict_initial_max, "ladder K cap (default 16384)" },
    { "conflict-pool-page", PLAT_OPT_STR, &g_conflict_pool_page_s, "1G | 2M candidate pool (no silent downgrade)" },
    { "conflict-seed", PLAT_OPT_U64, &g_conflict_seed, "shrink PRNG seed (recorded in the manifest)" },
    { "conflict-assoc", PLAT_OPT_INT, &g_conflict_assoc, "(a+1)-partition reduction: starting a, a guess at the ways (default 4, escalated on a stall)" },
    { "conflict-assoc-max", PLAT_OPT_INT, &g_conflict_assoc_max, "escalation cap for a (default 128)" },
    { "conflict-resplit", PLAT_OPT_INT, &g_conflict_resplit, "extra reshuffles of a stalled round before escalating a (default 2)" },
    { "conflict-max-tests", PLAT_OPT_U64, &g_conflict_max_tests, "per-target group-test budget (default 3000)" },
    { "ways-stability", PLAT_OPT_FLAG, &g_ways_stability, "oracle-stability probe: fixed victim + fixed group, per-rep outcome in order (runs test) + the P(evict) vs K curve" },
    { "stability-victim", PLAT_OPT_U64, &g_stab_victim, "victim id for --ways-stability (-1 = scan in-process)" },
    { "stability-reps", PLAT_OPT_INT, &g_stab_reps, "reps per K for --ways-stability (default 200)" },
    { "stability-ks", PLAT_OPT_STR, &g_stab_ks, "comma list of group sizes K to sweep (default spans empty..48 MiB)" },
    { "ways-geometry", PLAT_OPT_FLAG, &g_ways_geom, "RSF congruent-geometry scan: p(evict) vs K, one curve per (CHA, set) congruence class (requires --rsf-reset saturate and --geom-map)" },
    { "geom-map",     PLAT_OPT_STR, &g_geom_map,     "addr_map.txt WITH a high table (the HDM-extended fit); refuses a map that cannot answer for HDM PAs" },
    { "geom-classes", PLAT_OPT_STR, &g_geom_classes, "comma list in RUN ORDER: U,nC,C,S,CS,nC_S" },
    { "geom-ks-U",    PLAT_OPT_STR, &g_geom_ks_u,    "K ladder for class U (the positive control)" },
    { "geom-ks-nC",   PLAT_OPT_STR, &g_geom_ks_nc,   "K ladder for class nC" },
    { "geom-ks-C",    PLAT_OPT_STR, &g_geom_ks_c,    "K ladder for class C" },
    { "geom-ks-S",    PLAT_OPT_STR, &g_geom_ks_s,    "K ladder for class S" },
    { "geom-ks-CS",   PLAT_OPT_STR, &g_geom_ks_cs,   "K ladder for class CS (capped below the local SF's ~25 ways)" },
    { "geom-ks-nC_S", PLAT_OPT_STR, &g_geom_ks_ncs,  "K ladder for class nC_S" },
    { "geom-ks-flip", PLAT_OPT_STR, &g_geom_ks_flip, "K ladder for the CS_flip<b> classes (default: the CS ladder)" },
    { "geom-flip-bits", PLAT_OPT_STR, &g_geom_flip_bits, "stage 2: comma list of PA bits b to run as CS_flip<b>" },
    { "geom-victims", PLAT_OPT_INT, &g_geom_victims, "victims to run in sequence; a later one must differ in BOTH cha and set" },
    { "geom-cs-reps", PLAT_OPT_INT, &g_geom_cs_reps, "reps per K for the CS class (the Q2/Q3 readout; default 200)" },
    { "geom-cs-passes", PLAT_OPT_INT, &g_geom_cs_passes, "1 = run CS once; 2 = repeat it as pass 2 after every other class (the A/B/A)" },
    { "geom-scan-reps", PLAT_OPT_INT, &g_geom_scan_reps, "reset-reps per victim candidate in the in-process scan (default 31)" },
    { "geom-shuffle-per-rep", PLAT_OPT_INT, &g_geom_shuffle_per_rep, "reshuffle the U/nC pool every rep (default 0 -- a fixed prefix is what makes the runs test mean anything)" },
    { "geom-pool-check", PLAT_OPT_INT, &g_geom_pool_check, "hammer a sample of each pool back to a CHA AFTER the measurement (default 1)" },
    { "geom-pool-dump", PLAT_OPT_U64, &g_geom_pool_dump, "rows per raw/pool_<class>.csv (default 4096; the chunk table + seed reconstruct the rest)" },
    { "geom-check-cpu", PLAT_OPT_INT, &g_geom_check_cpu, "core that runs the pool-check hammer -- must be on the HOME socket (default 45)" },
    { "geom-check-k",  PLAT_OPT_INT, &g_geom_check_k,  "load+CLFLUSH iterations per pool-check hammer (default 1500)" },
    { "geom-fill-gib", PLAT_OPT_U64, &g_geom_fill_gib, "fill candidate buffer, GiB of 1 GiB pages (default 2; no 2 MiB fallback)" },
    { "geom-pool-seed", PLAT_OPT_U64, &g_geom_pool_seed, "shuffle seed for the U/nC pools (recorded in the manifest)" },
    { "geom-posctl-lo", PLAT_OPT_DBL, &g_geom_posctl_lo, "g_posctl: lowest acceptable N_eff for class U" },
    { "geom-posctl-hi", PLAT_OPT_DBL, &g_geom_posctl_hi, "g_posctl: highest acceptable N_eff for class U" },
    { "arm",          PLAT_OPT_STR, &g_arm,           "topology arm name copied into every CSV row: hdm_remote | dram_remote | hdm_local" },
    { 0 }
};

/* Root for mlock and /proc/self/pagemap; the MSR fd is opened lazily per mode
 * so a plain --capacity run still works when the msr module is not loaded. */
static const plat_pre_cfg_t PRE = { .need_root = 1, .need_msr = 0, .unfreeze_pmon = 1 };

int main(int argc,char**argv){
    exp_ctx_t *ctx = exp_init(argc, argv, "re_rsf_probe",
                              "host Remote Snoop Filter: capacity sweep, "
                              "entry-lifecycle gate, SF-delay campaign, CHA scan "
                              "(migrated dcoh_dir_probe)",
                              OPTS, &PRE);
    if(!ctx) return 1;
    G_REP = ctx->rep;
    G_LOG = plat_report_raw(ctx->rep, "run.log");
    if (ctx->out_dir) snprintf(G_CSV_DIR, sizeof G_CSV_DIR, "%s", ctx->out_dir);

    int V=g_victims, reps=g_reps;
    long maxN=(long)g_max_lines;
    if(V>64) V=64;
    if(g_fill_cpu<0) g_fill_cpu=g_vic_cpu;           /* default: same socket */

    if(!strcmp(g_rsf_reset_s,"saturate")) g_rsf_reset=1;
    else if(strcmp(g_rsf_reset_s,"none")){
        fprintf(stderr,"bad --rsf-reset %s (want none|saturate)\n",g_rsf_reset_s);
        return exp_finish(ctx)||1; }
    if(g_fill_stride<1){
        fprintf(stderr,"--fill-stride-lines must be >= 1\n"); return exp_finish(ctx)||1; }
    if(g_reset_gate || g_victim_scan || g_ways_attack || g_ways_conflict || g_ways_stability
       || g_ways_geom){
        if(!g_rsf_reset){
            fprintf(stderr,"--ways-reset-gate/--ways-victim-scan/--ways-attack/--ways-conflict/"
                           "--ways-stability/--ways-geometry require --rsf-reset saturate\n");
            return exp_finish(ctx)||1; }
        g_capacity=1;                                /* Stage B runs in the capacity path */
    }
    /* Checked HERE, not inside the mode, so a typo in the runner's dry-run
     * step fails before the rig is touched. */
    if(g_ways_geom && !g_geom_map){
        fprintf(stderr,"--ways-geometry requires --geom-map <addr_map.txt> with a fitted "
                       "high table (see doc/closed_issues/cha_hash_hi.md)\n");
        return exp_finish(ctx)||1; }
    if(g_ways_geom && g_geom_victims > 8){
        fprintf(stderr,"--geom-victims must be <= 8\n"); return exp_finish(ctx)||1; }

    plat_report_kv(ctx->rep, "label", "%s", g_label);
    plat_report_kv_int(ctx->rep, "victim_cpu", g_vic_cpu);
    plat_report_kv_int(ctx->rep, "fill_cpu", g_fill_cpu);
    plat_report_kv_int(ctx->rep, "victims", V);
    plat_report_kv_int(ctx->rep, "reps", reps);
    plat_report_kv_int(ctx->rep, "fill_stride_lines", (int)g_fill_stride);
    plat_report_kv_int(ctx->rep, "rsf_reset", g_rsf_reset);
    plat_report_kv_int(ctx->rep, "reset_lines", (int)g_reset_lines);
    plat_report_kv_int(ctx->rep, "reset_clflush", g_reset_clflush);

    int nmode = g_capacity + g_step0 + g_optime + g_snoopcha;
    if (nmode == 0) g_capacity = 1;                  /* the old default sweep */

    if (ctx->dry_run) {
        if (g_step0)
            say("[dry-run] re_rsf_probe --step0 s0_cpu=%d probe_cpu=%d V=%d reps=%d "
                "(would run the uT/cL/hT/sT entry-lifecycle gate on the HDM node)\n",
                g_vic_cpu, g_probe_cpu, V, reps);
        else if (g_optime)
            say("[dry-run] re_rsf_probe --optime s0_cpu=%d probe_cpu=%d memtype=%s "
                "V=%d reps=%d (would run the op-A/op-B SF-delay campaign)\n",
                g_vic_cpu, g_probe_cpu, g_memtype, V, reps);
        else if (g_snoopcha)
            say("[dry-run] re_rsf_probe --snoop-cha s0_cpu=%d probe_cpu=%d memtype=%s "
                "V=%d reps=%d (would per-CHA scan the stale-entry snoops)\n",
                g_vic_cpu, g_probe_cpu, g_memtype, V, reps);
        else if (g_ways_conflict)
            say("[dry-run] re_rsf_probe --ways-conflict victim(cpu=%d,node=%s) fill(cpu=%d,node=%s) "
                "targets=%d reps=%d scan_reps=%d ladder_max=%lld pool-page=%s reset=%lld lines "
                "assoc=%d..%d resplit=%d max-tests=%lld "
                "(would run the conflict search + (a+1)-partition shrink)\n",
                g_vic_cpu, g_vic_node<0?"HDM-auto":"given", g_fill_cpu,
                g_fill_node==-2?"victim-node":(g_fill_node<0?"HDM-auto":"given"),
                g_conflict_targets, g_conflict_reps, g_conflict_scan_reps,
                g_conflict_initial_max, g_conflict_pool_page_s, g_reset_lines,
                g_conflict_assoc, g_conflict_assoc_max, g_conflict_resplit,
                g_conflict_max_tests);
        else if (g_ways_geom)
            say("[dry-run] re_rsf_probe --ways-geometry arm=%s map=%s classes=%s "
                "victims=%d reps=%d cs_reps=%d cs_passes=%d fill=%lld GiB victim(cpu=%d,node=%s) "
                "fill(cpu=%d,node=%s) reset=%lld lines flip_bits=%s pool_check=%d "
                "(would run one p(evict)-vs-K curve per congruence class)\n",
                g_arm, g_geom_map?g_geom_map:"(none)", g_geom_classes, g_geom_victims,
                g_stab_reps, g_geom_cs_reps, g_geom_cs_passes, g_geom_fill_gib,
                g_vic_cpu, g_vic_node<0?"HDM-auto":"given", g_fill_cpu,
                g_fill_node==-2?"victim-node":(g_fill_node<0?"HDM-auto":"given"),
                g_reset_lines, g_geom_flip_bits?g_geom_flip_bits:"(none)",
                g_geom_pool_check);
        else if (g_ways_stability)
            say("[dry-run] re_rsf_probe --ways-stability victim=%lld reps=%d ks=%s "
                "victim(cpu=%d) fill(cpu=%d) pool-page=%s reset=%lld lines "
                "(would hold victim+group fixed and run the runs test / P(evict) vs K sweep)\n",
                g_stab_victim, g_stab_reps,
                g_stab_ks?g_stab_ks:"0,1024,5419,16384,28725,65536,131072,262144,524288,786432",
                g_vic_cpu, g_fill_cpu, g_conflict_pool_page_s, g_reset_lines);
        else if (g_ways_attack)
            say("[dry-run] re_rsf_probe --ways-attack victim-id=%lld victim(cpu=%d,node=%s) fill(cpu=%d,node=%s) "
                "reps=%d sets=%s pool-page=%s reset=%lld lines "
                "(would attack one stable victim with the fixed sets)\n",
                g_attack_victim, g_vic_cpu, g_vic_node<0?"HDM-auto":"given", g_fill_cpu,
                g_fill_node==-2?"victim-node":(g_fill_node<0?"HDM-auto":"given"),
                g_attack_reps, g_attack_sets_s?g_attack_sets_s:"empty,aggregate_20m/32m/48m",
                g_attack_pool_page_s, g_reset_lines);
        else if (g_victim_scan)
            say("[dry-run] re_rsf_probe --ways-victim-scan victim(cpu=%d,node=%s) fill(cpu=%d,node=%s) "
                "candidates=%lld scan_reps=%d confirm_reps=%d reset=%lld lines seed=0x%llx "
                "(would run the single-victim reset stability scan)\n",
                g_vic_cpu, g_vic_node<0?"HDM-auto":"given", g_fill_cpu,
                g_fill_node==-2?"victim-node":(g_fill_node<0?"HDM-auto":"given"),
                g_vic_candidates, g_scan_reps, g_confirm_reps, g_reset_lines,
                (unsigned long long)g_victim_seed);
        else if (g_reset_gate)
            say("[dry-run] re_rsf_probe --ways-reset-gate victim(cpu=%d,node=%s) fill(cpu=%d,node=%s) "
                "V=%d max_lines=%ld reps=%d page=%s reset=%lld lines clflush=%d "
                "(would run the empty/aggregate/ABA reset gate)\n",
                g_vic_cpu, g_vic_node<0?"HDM-auto":"given", g_fill_cpu,
                g_fill_node==-2?"victim-node":(g_fill_node<0?"HDM-auto":"given"),
                V, maxN, reps, g_page_s, g_reset_lines, g_reset_clflush);
        else
            say("[dry-run] re_rsf_probe --capacity victim(cpu=%d,node=%s) fill(cpu=%d,node=%s) "
                "V=%d max_lines=%ld stride=%lld reps=%d page=%s bi-pmon=%d (would run the victim/fill sweep)\n",
                g_vic_cpu, g_vic_node<0?"HDM-auto":"given", g_fill_cpu,
                g_fill_node==-2?"victim-node":(g_fill_node<0?"HDM-auto":"given"),
                V, maxN, g_fill_stride, reps, g_page_s, g_bipmon);
        return exp_finish(ctx) || 0;
    }

    if(numa_available()<0){ fprintf(stderr,"libnuma unavailable\n"); return exp_finish(ctx)||1; }
    if(g_vic_node<0){ if(hdm_discover(&g_vic_node)!=0){ fprintf(stderr,"HDM node not found; pass --victim-node\n"); return exp_finish(ctx)||1; } }
    if(g_fill_node==-2) g_fill_node=g_vic_node;      /* default: same node as victim */
    if(g_sweep_s && parse_sweep(g_sweep_s)) {
        fprintf(stderr,"bad --sweep (want ascending comma list)\n");
        return exp_finish(ctx)||1;
    }
    plat_page_t page;
    if      (!strcmp(g_page_s,"4K")||!strcmp(g_page_s,"4k")) page=PLAT_PAGE_4K;
    else if (!strcmp(g_page_s,"2M")||!strcmp(g_page_s,"2m")) page=PLAT_PAGE_2M;
    else if (!strcmp(g_page_s,"1G")||!strcmp(g_page_s,"1g")) page=PLAT_PAGE_1G;
    else { fprintf(stderr,"bad --page %s (want 4K|2M|1G)\n",g_page_s); return exp_finish(ctx)||1; }

    /* Step 0 (--step0): entry-lifecycle gate. Opens both sockets' MSRs, runs the
     * four line classes, decides Model S vs U. Independent of the capacity sweep. */
    if(g_step0){
        g_cha=plat_cha_open(2);
        if(!g_cha){ fprintf(stderr,"[step0] open /dev/cpu/N/msr failed (root? modprobe msr?)\n"); return exp_finish(ctx)||1; }
        s0_program(); pm_freeze(1);
        int rc=run_step0(g_vic_cpu, g_probe_cpu, g_vic_node, V, reps);
        plat_cha_close(g_cha); g_cha=NULL;   /* also REOPENS the freeze shutter */
        say("(sink=%lu)\n",(unsigned long)g_sink);
        return exp_finish(ctx)||rc;
    }

    /* Arm (i) (--optime): op-A/op-B SF-delay campaign for events 29 (snoop) + 30 (insert).
     * --memtype {hdm,dram}: HDM pool (Remote SF) or a host-DRAM noise-floor twin. */
    if(g_optime){
        int is_hdm = strcmp(g_memtype,"dram")!=0;
        int node   = is_hdm ? g_vic_node : (g_dram_node>=0?g_dram_node:numa_node_of_cpu(g_vic_cpu));
        g_cha=plat_cha_open(2);
        if(!g_cha){ fprintf(stderr,"[optime] open /dev/cpu/N/msr failed (root? modprobe msr?)\n"); return exp_finish(ctx)||1; }
        s0_program(); pm_freeze(1);
        int rc=run_optime(g_vic_cpu, g_probe_cpu, node, is_hdm, V, reps, g_perop_csv);
        plat_cha_close(g_cha); g_cha=NULL;   /* also REOPENS the freeze shutter */
        say("(sink=%lu)\n",(unsigned long)g_sink);
        return exp_finish(ctx)||rc;
    }

    /* CHA scan (--snoop-cha): locate the Remote SF (distributed vs single) by which
     * CHA emits the stale-entry snoop. */
    if(g_snoopcha){
        int is_hdm = strcmp(g_memtype,"dram")!=0;
        int node   = is_hdm ? g_vic_node : (g_dram_node>=0?g_dram_node:numa_node_of_cpu(g_vic_cpu));
        g_cha=plat_cha_open(2);
        if(!g_cha){ fprintf(stderr,"[snoop-cha] open /dev/cpu/N/msr failed (root?)\n"); return exp_finish(ctx)||1; }
        s0_program(); pm_freeze(1);
        int rc=run_snoopcha(g_vic_cpu, g_probe_cpu, node, is_hdm, V, reps);
        plat_cha_close(g_cha); g_cha=NULL;   /* also REOPENS the freeze shutter */
        say("(sink=%lu)\n",(unsigned long)g_sink);
        return exp_finish(ctx)||rc;
    }

    /* ---- --capacity: the victim/fill latency sweep ---- */
    long long pf0=plat_cpu_prefetch_disable(g_vic_cpu);
    long long pf1=(g_fill_cpu!=g_vic_cpu)?plat_cpu_prefetch_disable(g_fill_cpu):-1;
    /* Ramp BOTH cores once, here. The victim core is the timed one; the fill
     * core holds the lines that evict the victim's copies and answers the
     * victim's re-read snoops, so an 800 MHz fill core would show up as victim
     * latency. The old code ran a 1 ms sr_warmup on the victim only. */
    ramp_report("victim", g_vic_cpu);
    if(g_fill_cpu!=g_vic_cpu) ramp_report("fill", g_fill_cpu);
    plat_cpu_pin(g_vic_cpu);
    if(g_bipmon){
        g_cha=plat_cha_open(2);
        if(!g_cha) fprintf(stderr,"[bi-pmon] open /dev/cpu/N/msr failed (root? modprobe msr?)\n");
        /* The ladder is long and every point is compared against every other,
         * so uncore DVFS drifting between the first point and the last would
         * show up as a trend in both the latencies and the CLOCKTICKS
         * validator. plat_cha_close() restores the saved ratio. */
        plat_cha_uncore_pin(g_cha, 0x17);   /* 2.3 GHz */
        plat_cha_program(g_cha, BI_SLOT, BI_NSLOT); pm_freeze(1);
        say("  bi-pmon ON: ctr0=TOR_INSERTS.IPQ(snoops RECV) ctr1=SNOOPS_SENT.ALL(snoops SENT)"
            " ctr2=SF_EVICTION(local-SF control) ctr3=CLOCKTICKS; shutter open over the FILL ONLY\n");
    }

    say("re_rsf_probe label=%s  victim(cpu=%d,node=%d)  fill(cpu=%d,node=%d)  V=%d max_lines=%ld (%.0f MiB touched) "
        "stride=%lld (%.0f MiB span) reps=%d page=%s rsf-reset=%s\n",
        g_label,g_vic_cpu,g_vic_node,g_fill_cpu,g_fill_node,V,maxN,(double)maxN*LINE/1048576.0,
        g_fill_stride,(double)maxN*(double)g_fill_stride*LINE/1048576.0,reps,
        plat_page_name(page),g_rsf_reset?"saturate":"none");

    region_t R={ .V=V,.maxN=maxN,.vic_node=g_vic_node,.fill_node=g_fill_node,
                 .vic_cpu=g_vic_cpu,.fill_cpu=g_fill_cpu,.label=g_label,.page=page,
                 .stride=(long)g_fill_stride };

    /* The single-victim scan and the fixed attack need the reset pool and the
     * region's cpus/nodes only — no fill, no refs anchors; the threshold is
     * fixed (default 400 ns, the same scale the batch gate used). */
    if(g_victim_scan || g_ways_attack || g_ways_conflict || g_ways_stability || g_ways_geom){
        if(reset_pool_alloc(&R,g_reset_lines)!=0) return exp_finish(ctx)||1;
        uint64_t thresh = g_slow_ns ? (uint64_t)g_slow_ns : 400ull;
        int rc = g_victim_scan    ? run_victim_scan(&R,g_scan_reps,g_confirm_reps,thresh)
               : g_ways_attack    ? run_ways_attack(&R,g_attack_reps,thresh)
               : g_ways_stability ? run_ways_stability(&R,thresh)
               : g_ways_geom      ? run_ways_geometry(&R,thresh)
               :                    run_ways_conflict(&R,thresh);
        plat_cpu_prefetch_restore(g_vic_cpu,pf0);
        if(g_fill_cpu!=g_vic_cpu) plat_cpu_prefetch_restore(g_fill_cpu,pf1);
        if(g_bipmon){ plat_cha_close(g_cha); g_cha=NULL; }   /* also REOPENS the shutter */
        plat_buf_free(&g_reset_buf);
        say("(sink=%lu)\n",(unsigned long)g_sink);
        return exp_finish(ctx)||rc;
    }

    if(alloc_region(&R)!=0) return exp_finish(ctx)||1;
    if((g_rsf_reset||g_reset_gate) && reset_pool_alloc(&R,g_reset_lines)!=0){
        plat_buf_free(&R.vic); plat_buf_free(&R.fill); return exp_finish(ctx)||1; }

    uint64_t hot,cold; refs(&R,&hot,&cold);
    /* The gate mode uses a FIXED threshold (default 400 ns) so the HDM arm and
     * the DRAM twin are on one scale; 400 sits between the ~184 ns survivor and
     * the ~1000 ns CXL.mem refetch. The sweep keeps the per-run auto-threshold
     * unless --slow-ns pins one. */
    uint64_t auto_thresh = hot+(uint64_t)(0.6*(double)((cold>hot?cold-hot:1)));
    uint64_t thresh = g_slow_ns ? (uint64_t)g_slow_ns : (g_reset_gate ? 400ull : auto_thresh);
    say("  hot(hit)=%lu ns  cold(clflush+read)=%lu ns  slow-thresh=%lu ns%s\n",
        (unsigned long)hot,(unsigned long)cold,(unsigned long)thresh,
        g_reset_gate?" (fixed for cross-home comparability)":"");
    if(g_bipmon)
        say("   %10s %11s %11s %11s %9s %10s %10s %9s\n","fill_N","vic_mean_ns","vic_med_ns",
            "vic_p90_ns","%slow","snpRcv/fil","snpSnt/fil","sfEv/fil");
    else
        say("   %10s %11s %11s %11s %9s\n","fill_N","vic_mean_ns","vic_med_ns","vic_p90_ns","%slow");

    if(g_reset_gate){
        int rc=run_reset_gate(&R,reps,thresh);
        plat_cpu_prefetch_restore(g_vic_cpu,pf0);
        if(g_fill_cpu!=g_vic_cpu) plat_cpu_prefetch_restore(g_fill_cpu,pf1);
        if(g_bipmon){ plat_cha_close(g_cha); g_cha=NULL; }   /* also REOPENS the shutter */
        plat_buf_free(&g_reset_buf); plat_buf_free(&R.vic); plat_buf_free(&R.fill);
        say("(sink=%lu)\n",(unsigned long)g_sink);
        return exp_finish(ctx)||rc;
    }

    FILE *cf = csv_open("rsf_capacity.csv");
    if(cf) fprintf(cf,"label,N,touched_MiB,span_MiB,fill_stride_lines,page,mean_ns,med_ns,p90_ns,slow_pct,"
                     "snp_rcv_s0,snp_snt_s1,sf_ev_s1,reps\n");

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
            say("   %10ld %11lu %11lu %11lu %8.0f%% %10.3f %10.3f %9.3f%s\n",sweep[s],
                (unsigned long)mean,(unsigned long)med,(unsigned long)p90,slow,rcv,snt,sfe,
                (slow>=50.0?"  <- knee":""));
        else
            say("   %10ld %11lu %11lu %11lu %8.0f%%%s\n",sweep[s],(unsigned long)mean,
                (unsigned long)med,(unsigned long)p90,slow,(slow>=50.0?"  <- knee":""));
        /* machine-readable (for the plotter) */
        if(g_bipmon)
            pt("label=%s N=%ld touched_MiB=%.1f span_MiB=%.1f stride=%lld mean=%lu med=%lu p90=%lu slow=%.1f reps=%d "
               "snp_rcv_s0=%lu snp_rcv_s1=%lu snp_snt_s0=%lu snp_snt_s1=%lu"
               " sf_ev_s0=%lu sf_ev_s1=%lu clk_s0=%lu clk_s1=%lu",
               g_label,sweep[s],(double)sweep[s]*LINE/1048576.0,
               (double)sweep[s]*(double)g_fill_stride*LINE/1048576.0,g_fill_stride,
               (unsigned long)mean,(unsigned long)med,(unsigned long)p90,slow,reps,
               (unsigned long)g_bi[0][BI_IPQ], (unsigned long)g_bi[1][BI_IPQ],
               (unsigned long)g_bi[0][BI_SNP], (unsigned long)g_bi[1][BI_SNP],
               (unsigned long)g_bi[0][BI_SFEV],(unsigned long)g_bi[1][BI_SFEV],
               (unsigned long)g_bi[0][BI_CLK], (unsigned long)g_bi[1][BI_CLK]);
        else
            pt("label=%s N=%ld touched_MiB=%.1f span_MiB=%.1f stride=%lld mean=%lu med=%lu p90=%lu slow=%.1f",
               g_label,sweep[s],(double)sweep[s]*LINE/1048576.0,
               (double)sweep[s]*(double)g_fill_stride*LINE/1048576.0,g_fill_stride,
               (unsigned long)mean,(unsigned long)med,(unsigned long)p90,slow);
        if(cf) fprintf(cf,"%s,%ld,%.1f,%.1f,%lld,%s,%lu,%lu,%lu,%.1f,%.4f,%.4f,%.4f,%d\n",
                       g_label,sweep[s],(double)sweep[s]*LINE/1048576.0,
                       (double)sweep[s]*(double)g_fill_stride*LINE/1048576.0,g_fill_stride,
                       plat_page_name(page),
                       (unsigned long)mean,(unsigned long)med,(unsigned long)p90,
                       slow,rcv,snt,sfe,reps);
        fflush(stdout);
    }
    if(cf) fclose(cf);
    plat_cpu_prefetch_restore(g_vic_cpu,pf0);
    if(g_fill_cpu!=g_vic_cpu) plat_cpu_prefetch_restore(g_fill_cpu,pf1);
    if(g_bipmon){ plat_cha_close(g_cha); g_cha=NULL; }   /* also REOPENS the shutter */
    plat_buf_free(&g_reset_buf); plat_buf_free(&R.vic); plat_buf_free(&R.fill);
    say("(sink=%lu)\n",(unsigned long)g_sink);
    return exp_finish(ctx)||0;
}
