/*
 * csl_internal.h — shared internals of the cacheline_state_latency experiment.
 * Author: Peichen Guo <pguo36@wisc.edu>
 *
 * OWNS: the types, constants and cross-file declarations that the five
 * translation units of src/experiments/cacheline_latency/ share --
 * main.c, host_arm.c, device_arm.c, pmon_figs.c, report.c.
 *
 * Every type and constant below was moved here verbatim from the single-file
 * cacheline_state_latency.c; the experiment semantics are unchanged.
 *
 * DOES NOT OWN: anything outside this directory. Nothing else includes this
 * header, and nothing here is part of a public interface. A symbol belongs
 * here only because two files in this directory reference it -- everything
 * private to one file stays `static` in that file.
 */
#ifndef CSL_INTERNAL_H
#define CSL_INTERNAL_H

#include <stddef.h>
#include <stdint.h>
#include <stdio.h>

#include "coherence/corner.h"                  /* loc_e/state_e/op_e + naming  */
#include "device/traffic_generator.h"          /* tgen_handle_t (dev_ctx_t)    */
#include "experiments/coh_matrix/coh_cell.h"   /* coh_buf_t     (page_t)       */
#include "platform/plat_msr.h"                 /* NUM_CHA       (g_cha dims)   */
#include "coherence/line_state.h"              /* LS_I_* (cfg_t.i_construct)   */

/* ── sizes and caps ──────────────────────────────────────────────────────── */
#define LINE_SIZE      64u
#define PAGE_SIZE      4096u
#define LINES_PER_PAGE 64u
#define MAX_EVENTS     4          /* CHA general counters per box */
#define NSOCK          2
#define MAX_REPS       512        /* cap for per-rep calib storage (trimmed stats) */
#define TRIM_PCT       10         /* default: drop top/bottom 10% of reps for calib stats */

/* ── the corner axes ─────────────────────────────────────────────────────── */
/* loc_e / state_e / op_e and the whole naming layer (state_str, case_name,
 * parse_*) moved to L2: include/coherence/corner.h. */

/* ── run configuration ───────────────────────────────────────────────────── */
typedef struct { uint64_t s; } rng_t;

/* --dev-start-hint: which device op builds a device start state. AUTO keeps the
 * historical state-driven mapping byte for byte, so no recorded corner moves. */
enum { DSH_AUTO = -1, DSH_NC = 0, DSH_SHARED = 1, DSH_OWNED = 2,
       DSH_WR_NC = 3, DSH_WR_OWNED = 4, DSH_WR_NC_PUSH = 5 };
const char *dev_start_hint_str(int h);
/* The start_state the hint is allowed to claim, so a corner name cannot lie. */
state_e dev_start_hint_state(int h);

typedef struct {
    loc_e   home, start_node, op_node;
    state_e start_state;
    op_e    op;
    int     tests, iters;
    uint64_t seed;
    int     cpu_s0, cpu_s1, node_s0, node_s1;
    int     pmon_reps, pmon_raw;
    int     cha_pin;            /* >=0: measure THIS CHA index instead of the one
                                 * the PA-hash hammer happens to land on. Every
                                 * corner in a sweep then shares one slice, which
                                 * is what makes corner-vs-corner differencing
                                 * ambient-matched. Needs --pmon-cha-calib, and is
                                 * only load-bearing with --cha-bucket (that is
                                 * what moves the MEASURED lines onto the slice). */
    int     pmon_idle_matched;  /* IDLE arm spins for the WORK window's MEASURED
                                 * duration instead of a fixed 200 ns/op budget.
                                 * OFF by default: it redefines the WORK-IDLE
                                 * baseline, so runs with and without it are not
                                 * comparable (same trap as the 2026-06-15
                                 * redefinition). */
    int     pmon_trim;       /* calib stats: drop top/bottom this %% of reps (default 10) */
    int     cha_bucket;      /* >0: measure N lines all on the home CHA per window (single-CHA
                              * SNR boost; net ~= N*per-op). 0 = off (single line). */
    int     pmon_cha_calib;  /* 1=also report a CALIBRATED fixed home CHA (argmax
                              * mean-net CHA, read fixed every rep) next to the
                              * per-rep-argmax top1 -> removes max-of-noise bias */
    int     multi_page, full, dry_run;
    int     sweep_mode;   /* 0=random (Fisher-Yates), 1=scan (sequential) */
    int     dev_batch;    /* 1=batch device ops per page (serialized); 0=per-op */
    int     no_prefetch;
    int     freq_pin;     /* 1=pin seed/op core clocks to cpuinfo_max during the run */
    int     s_construct;  /* host-S build: 0=device (RdShared+CleanEvict), 1=evict (device-free
                           * cross-socket drop), 2=two_core (device-free same-socket, DEFAULT),
                           * 3=mature (evict + HitMe kill: settled dir=S, no dir-cache entry) */
    int     cosh_s0, cosh_s1; /* two_core build: 2nd core on each socket = the co-sharer (-1=auto cpu+2) */
    int     op_cpu;       /* override the host op core (-1 = node_cpu(op_node)); lets op run on a
                           * different same-socket core than the construction keeper */
    int     thrash_mb;    /* evict construction: per-socket LLC thrash size to drop the co-sharer */
    int     m_construct;  /* host-M build: 0=dram (start-node store only; its RFO is served
                           * from memory -> no HitMe entry, DEFAULT), 1=fwd (a HOME-socket
                           * store first, so the start-node RFO is served by a cache-to-cache
                           * forward -> HitMe entry; hitme_remote_m_oracle README §3/§3b) */
    int     i_construct;  /* host-I build, LS_I_* (line_state.h): 0=plain (CLFLUSH only,
                           * DEFAULT and what every corner before 2026-09-04 used),
                           * 1=read (start-node LOAD then flush), 2=write (start-node
                           * STORE then flush). Only plain leaves the home's in-memory
                           * directory alone; the other two make the START NODE'S SOCKET
                           * the directory lever (d2c_return_path ds §12.1). */
    char    out_dir[1024];
    const char *bdf;
    int     hdm_node;
    uint8_t dev_rd_hint, dev_wr_hint;
    int     dev_start_hint;  /* DSH_* below. -1 (AUTO, DEFAULT) = the historical
                              * state-driven device seed: I=flush, S=RdShared,
                              * E=RdOwn, M=WOWrOwned. Anything else names the
                              * device op that BUILDS the start state, which is
                              * the only way to distinguish the three ways a
                              * device can leave a line Invalid (RdCurr,
                              * WOWrInvF, ItoMWr) -- they are one corner string
                              * and three different things at the home.
                              * doc/specs/2026-09-08-tl-smoke-ds.zh.md block C. */
    uint64_t wstrb;       /* --wstrb: AXI byte strobe for the TIMED DEVICE WRITE
                           * and nothing else. 0 (the default) = full line, i.e.
                           * every corner recorded before 2026-09-10. A partial
                           * strobe changes the OPCODE, not the payload size:
                           * `nc` becomes WOWrInv instead of WOWrInvF and
                           * `nc_push` becomes WrInv instead of ItoMWr, and WrInv
                           * has no host-cache push semantics at all. The seed,
                           * the state construction, the flush and the barrier
                           * all keep their own full-line configs -- if any of
                           * them inherited this the unselected bytes would hold
                           * something nobody intended and the readback check
                           * would be checking the wrong line.
                           * ds 2026-09-10 §3.1/§3.2. */
    int     timing_plain; /* --timing-mode: 0 = fenced (DEFAULT, and what every
                           * device-write corner before this used: a Write
                           * Barrier after each write, so the number carries the
                           * barrier's own AW->B, ~30 ns on the full-line host
                           * paths). 1 = plain, no barrier. Two separate
                           * measurements; do not subtract a full-line barrier
                           * constant from a partial-write fenced number. */
    int     trace;        /* 1=also capture the HDM+TGEN unified event trace in
                           * clst_phase and dump <out_dir>/trace_<corner>.csv.
                           * Off = byte-for-byte unchanged. */
    int     pmon_dump;    /* --pmon-dump: also write <out_dir>/raw_pmon.csv, one
                           * row per PMON WORK/IDLE pair, figure and socket at
                           * the pinned CHA, plus the socket-summed M2M/iMC
                           * figures: WORK, IDLE and the SIGNED difference,
                           * never clipped. Also prints the measured-write count
                           * line in result.rpt. The clipped figures in the rpt
                           * do not change. llc_breakdown_counters ds 2026-09-11
                           * §12.3. Off = byte-for-byte unchanged. */
} cfg_t;

/* ── the device context ──────────────────────────────────────────────────── */
#define DEV_SEED_PAT 0xBBBBBBBBBBBBBBBBULL
typedef struct {
    tgen_handle_t h;
    int     opened;      /* 1 once tgen_open + check_ready succeeded */
    int     hdm_node;    /* discovered HDM numa node, -1 if none     */
    uint8_t rd_hint;     /* device measured-R hint (default RD_SHARED) */
    uint8_t wr_hint;     /* device measured-W hint (default WR_OWNED)  */
} dev_ctx_t;

/* ── the test page ───────────────────────────────────────────────────────── */
typedef struct { void *base; uintptr_t phys; int node; coh_buf_t *cbuf; } page_t;  /* cbuf!=NULL => HDM */

/* ── the CHA PMON pass table (defined in pmon_figs.c, read by report.c) ──── */
typedef struct { const char *name; uint8_t event; uint8_t umask; uint64_t ext; } ev_t;
typedef struct { const char *name; ev_t ev[MAX_EVENTS]; int n; } pass_t;
enum { PASS_A, PASS_B, PASS_C, PASS_D, PASS_E, PASS_F, PASS_G, PASS_H, PASS_I, PASS_J, PASS_K, PASS_L, PASS_M, PASS_N, PASS_O,
       PASS_P, PASS_Q, PASS_R,
       PASS_S,          /* llc_breakdown_counters ds 2026-09-11 s6.1: llc_req */
       PASS_T,          /* write-class LLC_LOOKUP split by resident state     */
       PASS_U,          /* remaining LLC request/source classes               */
       PASS_V,          /* local snoop-filter capacity evictions              */
       PASS_W,          /* LLC victims split by resident state                */
       PASS_X,          /* WbPushMtoI destination and TOR witnesses           */
       NPASS };

typedef struct { int n; double sum, sumsq; uint64_t mn,mx; } stat_t;

#define NXTRA 5
extern const char *XTRA_NAME[NXTRA];   /* report.c: the M2M + iMC socket figure names */

/* ── main.c: the cfg_t accessors (naming itself is coherence/corner.h) ───── */
int  node_numa(const cfg_t*c,loc_e n);
int  node_cpu (const cfg_t*c,loc_e n);
int  op_cpu_of(const cfg_t*c);
int  node_cosharer(const cfg_t*c,loc_e n);
int  pages_needed(const cfg_t*c);

/* ── host_arm.c: pages, the timed host op; construction adapters over
 *    coherence/line_state (the sink is ls_evict_sink there) ──────────────── */
uint64_t init_pat(int t,int l);
uint64_t m_pat   (int t,int l);
int   page_alloc2(page_t*pg, const cfg_t*c, dev_ctx_t*dev, int test_idx);
void  page_free2(page_t*pg);
volatile uint64_t *line_word0(const page_t*pg,int line);
void  fill_order(int *perm, int n, rng_t *rng, int sweep_mode);
int   pin_cpu(int cpu);
void  seed_line(const page_t*pg,int line,int test_idx,state_e st);
void  seed_line_i(const page_t*pg,int line,int test_idx,state_e st,int i_mode);
uint64_t pre_pat(int t,int l);
int   pre_store_active(const cfg_t*c);
int   pre_store_cpu(const cfg_t*c);
void  pre_store_line(const page_t*pg,int line,int t);
/* The `fwd` pre-store leg, gathered into the L2 batch entry
 * (coherence/line_state.h::ls_m_pre_store_batch). Both pin @home_cpu, store
 * every line's pre_pat and MFENCE, exactly as the open-coded loop did. Return
 * 0, or -1 on a bad length or a failed pin -- the build is then INCOMPLETE
 * and must not be measured. */
int   pre_store_batch(const page_t *const *pgs, const int *lines,
                      const int *ts, int n, int home_cpu);
int   pre_store_page(const page_t*pg,const int*lines,int n,int t,int home_cpu);
void  host_share_with_dev(dev_ctx_t*d,const cfg_t*c,const page_t*pg,int n);
void  build_host_shared(dev_ctx_t*d,const cfg_t*c,const page_t*pg,int n);
uint64_t measure_line(const page_t*pg,int line,int t,op_e op,uint64_t*val_out);
int   cmp_u64(const void*a,const void*b);
int   timed_phase(const cfg_t*c,dev_ctx_t*dev,const char*nm,FILE*csv,FILE*rpt,double*med_out,long*nsamp_out);

/* ── device_arm.c: the traffic generator and the CLST capture ────────────── */
int  target_hdm_for(const cfg_t*c);
int  cell_uses_device(const cfg_t*c);
void dev_seed_line(dev_ctx_t*d,const cfg_t*c,uint64_t pa);
/* Health of every hint-driven seed op since the process started: how many ran,
 * their mean FPGA-timed latency, and how many returned an error. This is ds
 * G10 -- "the device really did that op" -- and it is why the seed is timed at
 * all. Untouched (n=0) when --dev-start-hint is AUTO. */
void dev_seed_stats(uint32_t *n, double *mean_ns, int *n_err);
uint64_t dev_measure_line(dev_ctx_t*d,const cfg_t*c,uint64_t pa,int t,int line,uint64_t*ns_out);
void dev_seed_page(dev_ctx_t*d,const cfg_t*c,uint64_t pa0,uint32_t n);
uint64_t dev_measure_page(dev_ctx_t*d,const cfg_t*c,uint64_t pa0,uint32_t n,uint64_t*ns_out);
int  dev_batched(const cfg_t*c);
int  dev_open(dev_ctx_t*d, const cfg_t*c, FILE*rpt);
void dev_close(dev_ctx_t*d);
void clst_phase(const cfg_t*c,dev_ctx_t*dev,const char*nm,FILE*rpt);
/* Measured device writes issued so far (the writes that carry --wstrb). */
uint64_t dev_measured_writes(void);

/* ── pmon_figs.c: the counter machinery and the figures it accumulates ───── */
extern const pass_t g_passes[NPASS];
extern stat_t   g_net[NPASS][MAX_EVENTS][3];         /* [0]=S0 [1]=S1 [2]=both  */
extern stat_t   g_xtra_net[NXTRA][3];                /* M2M + iMC socket figures */
extern stat_t   g_spike[NSOCK];                      /* home-CHA snoops spike    */
extern int      g_spike_cha[NSOCK];
extern stat_t   g_top[NPASS][MAX_EVENTS][NSOCK];     /* per-rep hottest CHA      */
extern int      g_top_cha[NPASS][MAX_EVENTS][NSOCK];
extern stat_t   g_cha[NPASS][MAX_EVENTS][NSOCK][NUM_CHA];
extern uint64_t g_home_net[NPASS][MAX_EVENTS][NSOCK][MAX_REPS];
extern int      g_home_sock, g_home_cha;             /* PA->CHA hammer result    */
extern int      g_bucket_n;                          /* --cha-bucket divisor     */
uint64_t bucket_pa_at(int i);                        /* i-th bucket line's PA    */

double stat_mean(const stat_t*s);
double stat_std(const stat_t*s);
char  *stat_fmt(const stat_t*s,char*b,size_t n);
void   trim_stats(const uint64_t*v,int n,int pct,double*tmean,double*plo,double*phi);
void   pmon_phase(const cfg_t*c,dev_ctx_t*dev,int fd[NSOCK],int reps,int raw);

/* ── report.c: the human report, the machine-readable stdout line ────────── */
int  mkdir_p(const char *path);
void pmon_report_rpt(const cfg_t*c,FILE*rpt,int raw,int reps,long samples);
void pmon_report_cha_noise(const cfg_t*c,FILE*rpt,int reps);
void pmon_emit_stdout(const cfg_t*c,const char*nm,int reps,long samples);

#endif /* CSL_INTERNAL_H */
