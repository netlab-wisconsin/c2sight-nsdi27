/**
 * File: src/experiments/hdm_coherence/hdm_xsocket_snoop.c
 * Author: Peichen Guo
 * Description:
 *   Multi-socket host coherence for HDM lines (see
 *   doc/opened_issues/multi_socket_hdm_coherence.md). When one CPU socket holds
 *   an HDM cacheline and another socket takes ownership, does the host resolve
 *   the cross-socket coherence with a DIRECTED snoop (evidence of a fine
 *   host-side directory for HDM) or a BROADCAST (evidence the CXL-visible
 *   Meta0-State is only a coarse "the host" peer)?
 *
 *   PMON cannot trace a single address, so this is an INDIRECT, amplified
 *   classification (uncore PMON ref #639667 §2.2: per-CHA aggregate counting,
 *   not per-address). This header summarizes; the companion doc has the full
 *   write-up, the conclusion, and the per-function walkthrough. Method:
 *
 *     - Two pthreads pinned to two cores FREE-RUN cacheable stores. WORK: both
 *       hammer the SAME line P, so it bounces between the sockets by RFO
 *       contention (NO shared handshake flag — a spin flag is itself hot
 *       cross-socket traffic that does not cancel and once dominated the counts;
 *       see the doc). IDLE: each hammers a private, socket-local line. The
 *       per-CHA WORK-IDLE delta isolates P's cross-socket coherence.
 *     - Four scenarios: HDM.xsock (the measurement); DRAM.s0home / DRAM.s1home
 *       (known-home controls, node 0->S0 / node 1->S1, that VALIDATE the
 *       per-socket attribution); HDM.samesock (cross-socket-zero floor).
 *     - Four 4-counter CHA PMON passes (programmed on BOTH sockets, every CHA):
 *         A snoops_sent  BCST_{LOCAL,REMOTE} / DIRECT_{LOCAL,REMOTE}
 *         B directory    DIR_LOOKUP.{SNP,NO_SNP} / OSB / SNOOPS_SENT.ALL
 *         C hitme_resp   HITME_LOOKUP / HITME_HIT / SNOOP_RESP(fwd+wb) / DIR_UPDATE
 *         D requests     REQUESTS.{READS,WRITES}_{LOCAL,REMOTE} (request-in side)
 *     - The whole set runs --reps times; every number is reported mean[min,max].
 *
 *   Verdict: compare HDM against the same-home DRAM control on directory
 *   MAINTENANCE (HITME_HIT + DIR_UPDATE — NOT lookups, which miss for HDM).
 *   Measured result is COARSE / DIRECTORY-MISS: the host snoops cross-socket for
 *   HDM but keeps no fine directory and broadcasts. (The directed/broadcast
 *   SNOOPS_SENT split is degenerate on a 2-socket part.)
 *
 *   Mostly host-side: HDM is accessed as ordinary NUMA memory; needs libnuma and
 *   /dev/cpu/N/msr (root, `sudo modprobe msr`). The device BAR is used only for
 *   the optional CLST device-visibility control (--no-clst skips it).
 *
 *   Usage: sudo bin/hdm_xsocket_snoop [--iters N] [--warmup N] [--reps N]
 *            [--cpu-a C] [--cpu-b C] [--bdf BDF] [--no-clst] [--log-dir DIR]
 *   Defaults: iters 200000, warmup 20000, reps 10, cpu-a 0, cpu-b 32.
 */

#include <errno.h>
#include <immintrin.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <time.h>
#include <unistd.h>

#include "device/avmm.h"
#include "device/clst_mon.h"
#include "experiments/coh_matrix/coh_cell.h"
#include "device/hdm_discover.h"
#include "platform/plat_cpu.h"
#include "platform/plat_ops.h"
#include "platform/plat_msr.h"
#include "platform/plat_pmon_cha.h"
#include "platform/plat_timer.h"
#include "device/traffic_generator.h"

#define DEFAULT_ITERS    200000
#define DEFAULT_WARMUP   20000
#define DEFAULT_REPS     10
#define DEFAULT_CPU_A    0          /* a socket-0 core */
#define DEFAULT_CPU_B    32         /* a socket-1 core (CXL device side)      */
#define DEFAULT_LOG_DIR  "log"
#define DEFAULT_BDF      "0000:bd:00.1"
#define BUF_SIZE         4096u      /* one page; we ping-pong line 0          */
#define CLST_TRIGGER_US  300000     /* let the CLST monitor go live first     */
#define CLST_SETTLE_US   200000     /* let in-flight CLST beats drain         */
#define CLST_INTER_OP_US 100000     /* between control ops                    */
#define CLST_CTRL_ITERS  4          /* positive-control device-seed repeats   */
#define DEV_PATTERN      0xBBBBBBBBBBBBBBBBULL

#define NSOCK    2
#define MAXSLOT  PLAT_CHA_SLOTS      /* 4 general counters per CHA box */

/* ------------------------------------------------------------------ */
/* CHA event passes. umask values are the OR of the documented subevent
 * bits (#639667; OR-ing subevent bits counts their union, per the
 * LLC_LOOKUP state-field note in §2.2.2.1).                            */
/*                                                                      */
/* The event table below is VERBATIM from before the plat_pmon_cha       */
/* migration — same events, same umasks, same slot order, same four      */
/* passes. Only the register plumbing underneath it changed. Slots are   */
/* plat_cha_evt_t now, whose fourth member (umask_ext) is 0 for every    */
/* event here; none of these needs an extended umask.                    */
/* ------------------------------------------------------------------ */

typedef struct { const char *name; plat_cha_evt_t ev[MAXSLOT]; int n; } pass_t;

/* OSB broadcast-relevant bits: LOCAL_INVITOE|LOCAL_READ|REMOTE_READ|
 * REMOTE_READINVITOE|RFO_HITS_SNP_BCAST (Table 2-93). */
#define OSB_BCST_UMASK   0x1F
/* HITME_HIT: EX_RDS|SHARED_NONOWNREQ|SHARED_OWNREQ|WBMTOE|WBMTOI_OR_S
 * (Table 2-83) -> any HitMe hit. */
#define HITME_HIT_ANY    0x1F
/* HITME_LOOKUP: READ|WRITE (Table 2-84) -> any HitMe access. */
#define HITME_LOOKUP_ANY 0x03
/* SNOOP_RESP: RSPIFWD|RSPSFWD|RSPWB|RSPFWDWB (Table 2-122) -> a snoop that hit
 * a remote owner (HitM/HitE forward or writeback). RSPFWDWB (0x20) added
 * 2026-07-24: SPR answers SnpData-hits-M with Rsp*Fwd*WB even on 2S (the
 * documented Rsp*WB path never fires) — see bin/snoop_resp_bin_probe. Runs
 * before this date undercounted M-holder responses. */
#define SNOOP_RESP_LAND  0x3C
/* DIR_UPDATE: HA|TOR (Table 2-82). */
#define DIR_UPDATE_ANY   0x03

enum { PASS_A, PASS_B, PASS_C, PASS_D, NPASS };

static const pass_t g_passes[NPASS] = {
    [PASS_A] = { "snoops_sent", {
        { "BCST_LOCAL",    CHA_EV_SNOOPS_SENT, SNOOPS_SENT_PMON_UMASK_BCST_LOCAL_MASK,   0 },
        { "BCST_REMOTE",   CHA_EV_SNOOPS_SENT, SNOOPS_SENT_PMON_UMASK_BCST_REMOTE_MASK,  0 },
        { "DIRECT_LOCAL",  CHA_EV_SNOOPS_SENT, SNOOPS_SENT_PMON_UMASK_DIRECT_LOCAL_MASK, 0 },
        { "DIRECT_REMOTE", CHA_EV_SNOOPS_SENT, SNOOPS_SENT_PMON_UMASK_DIRECT_REMOTE_MASK,0 },
    }, 4 },
    [PASS_B] = { "directory", {
        { "DIR_LOOKUP.SNP",    CHA_EV_DIR_LOOKUP,  0x01,           0 },
        { "DIR_LOOKUP.NO_SNP", CHA_EV_DIR_LOOKUP,  0x02,           0 },
        { "OSB.BCST",          CHA_EV_OSB,         OSB_BCST_UMASK, 0 },
        { "SNOOPS_SENT.ALL",   CHA_EV_SNOOPS_SENT, SNOOPS_SENT_PMON_UMASK_ALL_MASK, 0 },
    }, 4 },
    [PASS_C] = { "hitme_resp", {
        { "HITME_LOOKUP",   CHA_EV_HITME_LOOKUP, HITME_LOOKUP_ANY, 0 },
        { "HITME_HIT",      CHA_EV_HITME_HIT,    HITME_HIT_ANY,    0 },
        { "SNOOP_RESP.LND", CHA_EV_SNOOP_RESP,   SNOOP_RESP_LAND,  0 },
        { "DIR_UPDATE",     CHA_EV_DIR_UPDATE,   DIR_UPDATE_ANY,   0 },
    }, 4 },
    [PASS_D] = { "requests", {
        { "REQ.RD_LOCAL",  CHA_EV_REQUESTS, REQUESTS_PMON_UMASK_READS_LOCAL,   0 },
        { "REQ.RD_REMOTE", CHA_EV_REQUESTS, REQUESTS_PMON_UMASK_READS_REMOTE,  0 },
        { "REQ.WR_LOCAL",  CHA_EV_REQUESTS, REQUESTS_PMON_UMASK_WRITES_LOCAL,  0 },
        { "REQ.WR_REMOTE", CHA_EV_REQUESTS, REQUESTS_PMON_UMASK_WRITES_REMOTE, 0 },
    }, 4 },
};

/* Scenarios. DRAM is run twice — homed on S0 (node 0) and on S1 (node 1) — to
 * test whether the per-socket bias follows the home socket (and to validate the
 * method). S1 is the CXL-device socket. */
enum { SC_HDM_X, SC_DRAM0_X, SC_DRAM1_X, SC_HDM_SAME, NSCEN };
static const char *g_scen_name[NSCEN] = {
    "HDM.xsock", "DRAM.s0home", "DRAM.s1home", "HDM.samesock",
};

/* Per (scenario,pass,slot,socket) aggregate result. */
typedef struct {
    uint64_t net[NSOCK];     /* sum over CHAs of max(work-idle,0)            */
    uint64_t work[NSOCK];    /* raw work sum (diagnostic)                    */
    uint64_t idle[NSOCK];    /* raw idle sum (diagnostic)                    */
    int      topcha[NSOCK];  /* CHA index with the largest net delta         */
    uint64_t topnet[NSOCK];  /* that CHA's net delta                         */
} agg_t;

static agg_t g_R[NSCEN][NPASS][MAXSLOT];

/* Aggregation across --reps repeats of the whole scenario set: every reported
 * number becomes mean[min,max]. g_net_stat[..][0]=S0, [1]=S1, [2]=both. */
typedef struct { int n; double sum; uint64_t mn, mx; } stat_t;
static stat_t g_net_stat[NSCEN][NPASS][MAXSLOT][3];
static stat_t g_spike_stat[NSCEN][NSOCK];   /* per-rep home-CHA spike magnitude */
static int    g_spike_cha [NSCEN][NSOCK];   /* representative CHA index (last)   */

static void stat_add(stat_t *s, uint64_t v)
{
    if (!s->n) { s->mn = s->mx = v; }
    else { if (v < s->mn) s->mn = v; if (v > s->mx) s->mx = v; }
    s->sum += (double)v; s->n++;
}
static double stat_mean(const stat_t *s) { return s->n ? s->sum / s->n : 0.0; }
/* Render "mean[min,max]" e.g. 7.5[5,10]. */
static char *stat_fmt(const stat_t *s, char *buf, size_t n)
{
    snprintf(buf, n, "%.1f[%lu,%lu]", stat_mean(s),
             (unsigned long)s->mn, (unsigned long)s->mx);
    return buf;
}

/* Fold one rep's g_R into the cross-rep stats. */
static void accumulate_rep(void)
{
    for (int sc = 0; sc < NSCEN; sc++)
        for (int p = 0; p < NPASS; p++)
            for (int e = 0; e < g_passes[p].n; e++) {
                const agg_t *a = &g_R[sc][p][e];
                stat_add(&g_net_stat[sc][p][e][0], a->net[0]);
                stat_add(&g_net_stat[sc][p][e][1], a->net[1]);
                stat_add(&g_net_stat[sc][p][e][2], a->net[0] + a->net[1]);
            }
    for (int sc = 0; sc < NSCEN; sc++)
        for (int s = 0; s < NSOCK; s++) {
            stat_add(&g_spike_stat[sc][s], g_R[sc][PASS_B][3].topnet[s]);
            g_spike_cha[sc][s] = g_R[sc][PASS_B][3].topcha[s];
        }
}

/* After all reps: load the per-number MEANS back into g_R so the existing
 * verdict logic (scen_metrics / classify) runs on the averaged numbers. */
static void load_means_into_gR(void)
{
    for (int sc = 0; sc < NSCEN; sc++)
        for (int p = 0; p < NPASS; p++)
            for (int e = 0; e < g_passes[p].n; e++) {
                g_R[sc][p][e].net[0] = (uint64_t)stat_mean(&g_net_stat[sc][p][e][0]);
                g_R[sc][p][e].net[1] = (uint64_t)stat_mean(&g_net_stat[sc][p][e][1]);
            }
    for (int sc = 0; sc < NSCEN; sc++)
        for (int s = 0; s < NSOCK; s++) {
            g_R[sc][PASS_B][3].topnet[s] = (uint64_t)stat_mean(&g_spike_stat[sc][s]);
            g_R[sc][PASS_B][3].topcha[s] = g_spike_cha[sc][s];
        }
}

/* ------------------------------------------------------------------ */
/* Small helpers (mirrors of the other src/test/ tools).               */
/* ------------------------------------------------------------------ */

static void ensure_dir(const char *path)
{
    mkdir(path, 0755);                 /* ignore EEXIST / errors */
}

static void chown_to_sudo_user(const char *path)
{
    const char *u = getenv("SUDO_UID");
    const char *g = getenv("SUDO_GID");
    if (!u || !g) return;
    if (chown(path, (uid_t)strtoul(u, NULL, 10),
                    (gid_t)strtoul(g, NULL, 10)) != 0)
        fprintf(stderr, "[xsnoop] warn: chown(%s) failed: %s\n",
                path, strerror(errno));
}

/* ------------------------------------------------------------------ */
/* CHA PMON: plat_pmon_cha owns the register plumbing.                  */
/*                                                                      */
/* This used to be a ~90-line hand-rolled copy (g_fd / program_pass /    */
/* read_pass). The single behavioural difference is that plat_cha_delta  */
/* masks each read-back to the architectural 48 bits before subtracting; */
/* the old code subtracted raw values, so one glitched read (garbage     */
/* above bit 47) could inject ~10^16 into a per-CHA sum.                 */
/* ------------------------------------------------------------------ */

/* plat_cha_program() resets every counter to 0, so a post-window snapshot IS
 * the window's count. We still route it through plat_cha_delta() against a
 * zeroed snapshot, because that is where the 48-bit mask lives. */
static void snap_to_delta(plat_cha_t *h, plat_cha_delta_t *out)
{
    plat_cha_snap_t zero, now;
    memset(&zero, 0, sizeof(zero));
    plat_cha_snap(h, &now);
    plat_cha_delta(&zero, &now, out);
}

/* ------------------------------------------------------------------ */
/* Cross-socket ping-pong window.                                      */
/* ------------------------------------------------------------------ */

typedef struct {
    volatile uint64_t *line;     /* shared line P (WORK target)            */
    _Atomic int        start;    /* opened once both workers are parked     */
    _Atomic int        ready;    /* workers that finished pin + P-state ramp */
    int                iters;
    int                do_store; /* WORK=1 hammer shared P; IDLE=0 private   */
} pingpong_t;

typedef struct {
    pingpong_t *pp;
    int         cpu;
    uint64_t    seed;            /* distinct store stream per thread       */
} worker_arg_t;

/* Both workers free-run cacheable stores. WORK: both hammer the SAME line P,
 * so it bounces between the two sockets (each store is an RFO that steals
 * ownership from the peer) — the cross-socket coherence under test. IDLE: each
 * hammers its OWN private (thread-local, socket-local) line — same store count,
 * NO cross-socket traffic — so WORK-IDLE isolates P's cross-socket coherence.
 *
 * We deliberately do NOT use a shared turn/handshake flag. A spin-wait flag is
 * itself a hot cross-socket line whose snoop traffic differs between WORK and
 * IDLE (far more spinning while a slow WORK store is in flight) and does NOT
 * cancel — in an earlier design it dominated the counts and masqueraded as the
 * line's home CHA (all scenarios spiked on the flag's CHA, not the buffer's). */
static void *worker(void *arg)
{
    worker_arg_t *w  = (worker_arg_t *)arg;
    pingpong_t   *pp = w->pp;

    /* Pin AND ramp: this worker is a line HOLDER, so its own snoop-response
     * latency is part of the mechanism under test. A core left at 0.8 GHz
     * answers a cross-socket snoop at DRAM class. The ramp exits as soon as
     * the bracket floor is turbo-class, so on an already-hot core it costs
     * microseconds, not the 2.5 s the PCU needs from cold. */
    if (plat_cpu_pin_and_ramp(w->cpu) == 0)
        fprintf(stderr, "[xsnoop] warn: pin cpu%d failed\n", w->cpu);

    volatile uint64_t priv = 0;                              /* IDLE: private */
    volatile uint64_t *tgt = pp->do_store ? pp->line : &priv;

    /* Publish readiness BEFORE parking on the gate. run_pingpong waits for
     * this so the PMON shutter never opens while a worker is still ramping —
     * that would leave the counted window short one hammering socket and
     * change the WORK-IDLE window shape. */
    atomic_fetch_add_explicit(&pp->ready, 1, memory_order_release);

    while (!atomic_load_explicit(&pp->start, memory_order_acquire))
        _mm_pause();

    host_op_result_t r;
    for (int i = 0; i < pp->iters; i++)
        host_store_cacheable(tgt, w->seed + (uint64_t)i, &r);
    return NULL;
}

/* Optional hook run once both workers are pinned and parked on the start
 * gate, just before the gate opens — used to unfreeze PMON so only the
 * ping-pong is counted (thread-setup cost is excluded). */
typedef void (*armed_fn)(void *);

/* Spawn the two pinned workers, park them on the gate, call @on_armed, then
 * open the gate and join. */
static void run_pingpong(volatile uint64_t *line, int iters, int do_store,
                         int cpu_a, int cpu_b, armed_fn on_armed, void *ctx)
{
    pingpong_t pp = { .line = line, .iters = iters, .do_store = do_store };
    atomic_store(&pp.start, 0);
    atomic_store(&pp.ready, 0);

    worker_arg_t wa = { &pp, cpu_a, 0x1111111111111111ULL };
    worker_arg_t wb = { &pp, cpu_b, 0x2222222222222222ULL };

    pthread_t ta, tb;
    pthread_create(&ta, NULL, worker, &wa);
    pthread_create(&tb, NULL, worker, &wb);

    /* Wait for both workers to finish pinning + ramping. Bounded (~10 s) so a
     * thread that never arrives stalls one window instead of the whole run;
     * plat_cpu_ramp itself gives up after ~6 s. */
    for (int spin = 0; spin < 10000; spin++) {
        if (atomic_load_explicit(&pp.ready, memory_order_acquire) >= 2) break;
        usleep(1000);
    }
    usleep(2000);                       /* let both reach the gate */
    if (on_armed) on_armed(ctx);
    atomic_store_explicit(&pp.start, 1, memory_order_release);

    pthread_join(ta, NULL);
    pthread_join(tb, NULL);
}

/* on_armed payload: program PMON pass @p on both sockets and unfreeze. */
typedef struct { plat_cha_t *cha; const pass_t *p; } arm_ctx_t;
static void arm_program_pmon(void *v)
{
    arm_ctx_t *c = (arm_ctx_t *)v;
    plat_cha_program(c->cha, c->p->ev, c->p->n);   /* resets + leaves frozen */
    plat_cha_shutter(c->cha, 0);                   /* open: counters run     */
}

/* Run one ping-pong window with PMON pass @p programmed on both sockets;
 * fills @ctr with the window's per-(socket,CHA,slot) counts. The PMON
 * unfreeze..freeze brackets only the ping-pong. */
static void measure_window(plat_cha_t *cha, const pass_t *p,
                           volatile uint64_t *line, int iters, int do_store,
                           int cpu_a, int cpu_b, plat_cha_delta_t *ctr)
{
    arm_ctx_t c = { cha, p };
    run_pingpong(line, iters, do_store, cpu_a, cpu_b, arm_program_pmon, &c);
    plat_cha_shutter(cha, 1);                      /* closed: counters frozen */
    snap_to_delta(cha, ctr);
}

/* Device WR_OWNED (RdOwnNoData)+follow-up RdCurr, leaving the DCOH device-
 * cache Modified — same as dcoh_probe's seed op. */
static int dev_wr_owned(tgen_handle_t *h, uint64_t pa, tgen_status_t *st)
{
    tgen_config_t cfg = {
        .address = pa, .pattern = DEV_PATTERN, .pattern_delta = 0,
        .times = 1, .stride = 64,
        .cache_hint = TGEN_HINT_WR_OWNED, .read_hint = TGEN_HINT_RD_NC,
        .is_write = 1, .do_followup_rd = 1, .skip_reset = 0, .target_hdm = 1,
    };
    return tgen_run(h, &cfg, st);
}

/* Device-visibility capture for HDM.xsock. One CLST monitor session
 * (filtered to P's page) measures two things:
 *
 *   ctrl  — a POSITIVE CONTROL on an adjacent line: device WR_OWNED -> host
 *           load -> host CLFLUSH, repeated. This DOES cache the line in the
 *           device's DCOH, so the host accesses snoop a real device copy and
 *           MUST produce H2D beats. A nonzero ctrl proves the monitor + PA
 *           filter are live, so a zero xsock below is trustworthy.
 *   xsock — the measurement: the cross-socket ping-pong on P (host-only; the
 *           device never caches P). How many H2D beats does the device see?
 *
 * No PMON here (separate window) so BAR polling and CHA MSR programming don't
 * perturb each other. Returns 0 on success / -1 on monitor-start failure;
 * fills *out_ctrl, *out_xsock, and @perchan (cumulative). */
static int clst_capture_hdm(tgen_handle_t *h, const char *bdf,
                            uint64_t pa, uint64_t size, volatile uint64_t *line,
                            int iters, int cpu_a, int cpu_b, const char *clst_log,
                            uint64_t *out_ctrl, uint64_t *out_xsock,
                            uint64_t perchan[CLST_MON_NUM_CHANNELS])
{
    FILE *cfp = fopen(clst_log, "w");
    if (!cfp)
        fprintf(stderr, "[xsnoop] warn: cannot open clst log %s: %s\n",
                clst_log, strerror(errno));

    clst_mon_cfg_t mcfg = {
        .bdf = bdf, .filter_addr = pa, .filter_size = size,
        .filter_noise = 1, .beat_log = cfp,
    };
    clst_mon_t *mon = clst_mon_start(&mcfg);
    if (!mon) {
        fprintf(stderr, "[xsnoop] clst_mon_start failed (BAR enabled? root?)\n");
        if (cfp) fclose(cfp);
        return -1;
    }
    usleep(CLST_TRIGGER_US);

    /* --- Positive control on the adjacent line (P+64). --- */
    uint64_t before = clst_mon_snoops(mon);
    uint64_t pa_c = pa + COH_LINE_SIZE;
    volatile uint64_t *va_c = (volatile uint64_t *)((char *)line + COH_LINE_SIZE);
    tgen_status_t st;
    host_op_result_t r;
    for (int i = 0; i < CLST_CTRL_ITERS; i++) {
        dev_wr_owned(h, pa_c, &st);                 /* device caches it M     */
        usleep(CLST_INTER_OP_US);
        host_load_cacheable(va_c, &r);              /* host load -> M->I beat */
        usleep(CLST_INTER_OP_US);
        _mm_clflush((void *)va_c); _mm_mfence();    /* -> S->I beat           */
        usleep(CLST_INTER_OP_US);
    }
    usleep(CLST_SETTLE_US);
    *out_ctrl = clst_mon_snoops(mon) - before;

    /* --- Measurement: the cross-socket ping-pong on P (line 0). --- */
    uint64_t before_x = clst_mon_snoops(mon);
    run_pingpong(line, iters, 1, cpu_a, cpu_b, NULL, NULL);
    usleep(CLST_SETTLE_US);
    *out_xsock = clst_mon_snoops(mon) - before_x;

    if (perchan) clst_mon_snoops_per_channel(mon, perchan);
    clst_mon_stop(mon);
    if (cfp) { fclose(cfp); chown_to_sudo_user(clst_log); }
    return 0;
}

/* ------------------------------------------------------------------ */
/* Scenario runner: all passes, WORK-IDLE per pass, into g_R[scen].     */
/* ------------------------------------------------------------------ */

static void run_scenario(int scen, plat_cha_t *cha,
                         volatile uint64_t *line, int iters, int warmup,
                         int cpu_a, int cpu_b, FILE *rowfp, int rep)
{
    /* Warmup: fault the line into both sockets' caches, settle the mesh. */
    if (warmup > 0) {
        static plat_cha_delta_t junk;
        measure_window(cha, &g_passes[PASS_A], line, warmup, 1,
                       cpu_a, cpu_b, &junk);
    }

    for (int pass = 0; pass < NPASS; pass++) {
        const pass_t *p = &g_passes[pass];
        static plat_cha_delta_t cw;
        static plat_cha_delta_t ci;

        measure_window(cha, p, line, iters, 1, cpu_a, cpu_b, &cw); /* WORK */
        measure_window(cha, p, line, iters, 0, cpu_a, cpu_b, &ci); /* IDLE */

        for (int e = 0; e < p->n; e++) {
            agg_t *a = &g_R[scen][pass][e];
            memset(a, 0, sizeof(*a));
            for (int s = 0; s < NSOCK; s++) {
                a->topcha[s] = -1;
                for (int i = 0; i < PLAT_CHA_MAX; i++) {
                    int64_t w = plat_cha_at(&cw, s, i, e);
                    int64_t d = plat_cha_at(&ci, s, i, e);
                    uint64_t net = (w > d) ? (uint64_t)(w - d) : 0;
                    a->work[s] += (uint64_t)w;
                    a->idle[s] += (uint64_t)d;
                    a->net[s]  += net;
                    if (net > a->topnet[s]) { a->topnet[s] = net; a->topcha[s] = i; }
                }
                if (rowfp)
                    fprintf(rowfp,
                            "%3d %-13s %-12s %-15s S%d  work=%-12lu idle=%-12lu "
                            "net=%-12lu topCHA=%d(%lu)\n",
                            rep, g_scen_name[scen], p->name, p->ev[e].name, s,
                            (unsigned long)a->work[s], (unsigned long)a->idle[s],
                            (unsigned long)a->net[s], a->topcha[s],
                            (unsigned long)a->topnet[s]);
            }
        }
    }
    if (rowfp) fflush(rowfp);
}

/* ------------------------------------------------------------------ */
/* Derived metrics + verdict.                                          */
/* ------------------------------------------------------------------ */

/* Sum a (pass,slot) net across both sockets. */
static uint64_t both(int scen, int pass, int slot)
{
    return g_R[scen][pass][slot].net[0] + g_R[scen][pass][slot].net[1];
}

typedef struct {
    uint64_t directed, bcst, osb, snp_all;
    uint64_t dir_snp, dir_nosnp;
    uint64_t hitme_lookup, hitme_hit, snoop_land, dir_update;
    double   directed_frac;     /* directed / (directed+bcst+osb) */
} metrics_t;

static metrics_t scen_metrics(int scen)
{
    metrics_t m;
    memset(&m, 0, sizeof(m));
    m.directed = both(scen, PASS_A, 2) + both(scen, PASS_A, 3);  /* DIRECT_* */
    m.bcst     = both(scen, PASS_A, 0) + both(scen, PASS_A, 1);  /* BCST_*   */
    m.dir_snp     = both(scen, PASS_B, 0);
    m.dir_nosnp   = both(scen, PASS_B, 1);
    m.osb         = both(scen, PASS_B, 2);
    m.snp_all     = both(scen, PASS_B, 3);
    m.hitme_lookup = both(scen, PASS_C, 0);
    m.hitme_hit    = both(scen, PASS_C, 1);
    m.snoop_land   = both(scen, PASS_C, 2);
    m.dir_update   = both(scen, PASS_C, 3);

    uint64_t denom = m.directed + m.bcst + m.osb;
    m.directed_frac = denom ? (double)m.directed / (double)denom : 0.0;
    return m;
}

/* ------------------------------------------------------------------ */
/* Reporting.                                                          */
/* ------------------------------------------------------------------ */

static void print_scen_block(FILE *fp, int scen)
{
    /* Every counter, separated per socket: S0 | S1 | both. Each cell is
     * mean[min,max] of the WORK-minus-IDLE net across all reps. */
    char b0[40], b1[40], bb[40];
    fprintf(fp, "\n[%s]   (net = WORK-IDLE; cells = mean[min,max] over reps)\n",
            g_scen_name[scen]);
    fprintf(fp, "  %-18s %-24s %-24s %-24s\n", "counter", "S0", "S1", "both");
    fprintf(fp, "  %-18s %-24s %-24s %-24s\n", "-------", "--", "--", "----");
    for (int pass = 0; pass < NPASS; pass++) {
        for (int e = 0; e < g_passes[pass].n; e++) {
            const stat_t *st = g_net_stat[scen][pass][e];
            fprintf(fp, "  %-18s %-24s %-24s %-24s\n",
                    g_passes[pass].ev[e].name,
                    stat_fmt(&st[0], b0, sizeof(b0)),
                    stat_fmt(&st[1], b1, sizeof(b1)),
                    stat_fmt(&st[2], bb, sizeof(bb)));
        }
    }
    /* Home socket = the one whose mean SNOOPS_ALL spike is larger; validated by
     * the two DRAM controls (see method check). */
    int hs = (stat_mean(&g_spike_stat[scen][1]) > stat_mean(&g_spike_stat[scen][0])) ? 1 : 0;
    fprintf(fp, "  home CHA (SNOOPS_ALL spike): S%d CHA%d = %s\n",
            hs, g_spike_cha[scen][hs],
            stat_fmt(&g_spike_stat[scen][hs], b0, sizeof(b0)));
}

/* Directory MAINTENANCE signal: does the host keep host-side ownership state
 * for the line? HITME_HIT (a remote-ownership entry was found in the on-die
 * directory cache) + DIR_UPDATE (directory written back). NOTE: HITME_LOOKUP is
 * deliberately NOT used — the host looks the directory up for HDM too, but those
 * lookups MISS, so counting lookups overstates tracking (an earlier bug here). */
static uint64_t track_signal(const metrics_t *m)
{
    return m->hitme_hit + m->dir_update;
}

static const char *classify(FILE *fp)
{
    /* Home sockets, validated by the two DRAM controls (node-N DRAM homes on
     * socket N). Compare HDM against the DRAM control with the SAME home. */
    int home[NSCEN];
    for (int sc = 0; sc < NSCEN; sc++)
        home[sc] = (g_R[sc][PASS_B][3].topnet[1] > g_R[sc][PASS_B][3].topnet[0]) ? 1 : 0;
    int method_ok = (home[SC_DRAM0_X] == 0 && home[SC_DRAM1_X] == 1);
    int hh   = home[SC_HDM_X];
    int dref = (hh == 1) ? SC_DRAM1_X : SC_DRAM0_X;

    metrics_t hdm  = scen_metrics(SC_HDM_X);
    metrics_t dram = scen_metrics(dref);

    fprintf(fp, "home socket this run (SNOOPS_ALL spike):\n");
    for (int sc = 0; sc < NSCEN; sc++)
        fprintf(fp, "  %-13s -> S%d  (CHA%d spike=%lu / %lu both)\n",
                g_scen_name[sc], home[sc], g_R[sc][PASS_B][3].topcha[home[sc]],
                (unsigned long)g_R[sc][PASS_B][3].topnet[home[sc]],
                (unsigned long)(g_R[sc][PASS_B][3].net[0] + g_R[sc][PASS_B][3].net[1]));
    fprintf(fp,
        "  method check: DRAM.s0home->S%d, DRAM.s1home->S%d  [%s]\n"
        "  => HDM.xsock homes on S%d (S1 = CXL-device socket); compared below to %s.\n",
        home[SC_DRAM0_X], home[SC_DRAM1_X],
        method_ok ? "PASS: per-socket attribution tracks the home socket"
                  : "FAIL: home not tracked — results unreliable, raise --iters",
        hh, g_scen_name[dref]);

    /* directed/broadcast is degenerate on a 2-socket part (single peer reached by
     * OSB broadcast even with a directory) — kept for the record, not used. */
    fprintf(fp, "directed/broadcast split: HDM frac=%.2f, DRAM frac=%.2f  "
            "[degenerate on 2 sockets — not the discriminator]\n",
            hdm.directed_frac, dram.directed_frac);

    /* The real discriminator: directory MAINTENANCE vs the same-home DRAM line.
     * Both consult HitMe (HITME_LOOKUP); the question is whether it HITS and the
     * directory is updated. */
    double hdm_hr = hdm.hitme_lookup ? 100.0 * hdm.hitme_hit / hdm.hitme_lookup : 0;
    double dr_hr  = dram.hitme_lookup ? 100.0 * dram.hitme_hit / dram.hitme_lookup : 0;
    /* mean[min,max] over reps for the discriminating counters (both-socket). */
    char hL[40], dL[40], hH[40], dH[40], hU[40], dU[40];
    fprintf(fp,
        "directory maintenance (HDM vs same-home DRAM control %s; mean[min,max]):\n"
        "  HITME_LOOKUP   HDM=%-24s DRAM=%s\n"
        "  HITME_HIT      HDM=%-24s DRAM=%s   (mean hit-rate HDM=%.1f%%  DRAM=%.1f%%)\n"
        "  DIR_UPDATE     HDM=%-24s DRAM=%s\n",
        g_scen_name[dref],
        stat_fmt(&g_net_stat[SC_HDM_X][PASS_C][0][2], hL, sizeof(hL)),
        stat_fmt(&g_net_stat[dref    ][PASS_C][0][2], dL, sizeof(dL)),
        stat_fmt(&g_net_stat[SC_HDM_X][PASS_C][1][2], hH, sizeof(hH)),
        stat_fmt(&g_net_stat[dref    ][PASS_C][1][2], dH, sizeof(dH)), hdm_hr, dr_hr,
        stat_fmt(&g_net_stat[SC_HDM_X][PASS_C][3][2], hU, sizeof(hU)),
        stat_fmt(&g_net_stat[dref    ][PASS_C][3][2], dU, sizeof(dU)));

    uint64_t hdm_tr = track_signal(&hdm), dr_tr = track_signal(&dram);
    /* Is the host doing cross-socket snoop work for HDM at all? (vs the device
     * resolving it silently.) Compare HDM snoop volume to the same-home DRAM. */
    int hdm_active = (hdm.snp_all * 4 >= dram.snp_all);
    int hdm_silent = (dram.snp_all > 0 && hdm.snp_all * 10 < dram.snp_all);

    const char *verdict;
    if (!method_ok || dr_tr == 0) {
        verdict = "INCONCLUSIVE";
        fprintf(fp,
            "VERDICT: %s — %s. Raise --iters / re-run.\n", verdict,
            !method_ok ? "the DRAM home-socket check FAILed, so per-socket "
                         "attribution is unreliable this run"
                       : "the same-home DRAM control maintained no directory "
                         "(HITME_HIT+DIR_UPDATE=0), so there is nothing to calibrate against");
    } else if (hdm_tr * 3 >= dr_tr) {
        verdict = "FINE-TRACKING";
        fprintf(fp,
            "VERDICT: %s — HDM maintains host-side directory state (HITME_HIT + "
            "DIR_UPDATE\n  = %lu) comparable to the same-home DRAM line (%lu). The host "
            "keeps FINE\n  socket-ownership tracking for HDM lines too.\n",
            verdict, (unsigned long)hdm_tr, (unsigned long)dr_tr);
    } else if (hdm_silent) {
        verdict = "HOST-CHA-SILENT";
        fprintf(fp,
            "VERDICT: %s — HDM generates ~no host cross-socket snoops (SNOOPS_ALL "
            "HDM=%lu\n  vs same-home DRAM=%lu). Most consistent with the coherence "
            "being resolved\n  at the device DCOH / over CXL.mem, not by a host Home "
            "Agent.\n",
            verdict, (unsigned long)hdm.snp_all, (unsigned long)dram.snp_all);
    } else if (hdm_active && hdm_tr * 8 < dr_tr) {
        verdict = "COARSE / DIRECTORY-MISS";
        fprintf(fp,
            "VERDICT: %s — the host snoops cross-socket for the HDM line about as much\n"
            "  as for the same-home DRAM line (SNOOPS_ALL HDM=%lu vs DRAM=%lu) and\n"
            "  consults its directory cache (HITME_LOOKUP HDM=%lu vs DRAM=%lu) — but the\n"
            "  lookups almost never HIT (%.1f%% vs %.1f%%) and it barely updates the\n"
            "  directory (DIR_UPDATE HDM=%lu vs DRAM=%lu). So the host does NOT retain\n"
            "  fine host-side ownership state for the HDM line; cross-socket coherence\n"
            "  falls back to broadcast (OSB), consistent with the coarse Meta0-State for\n"
            "  HDM. (This CORRECTS an earlier read that counted HitMe lookups, not hits.)\n",
            verdict, (unsigned long)hdm.snp_all, (unsigned long)dram.snp_all,
            (unsigned long)hdm.hitme_lookup, (unsigned long)dram.hitme_lookup,
            hdm_hr, dr_hr, (unsigned long)hdm.dir_update, (unsigned long)dram.dir_update);
    } else {
        verdict = "INTERMEDIATE";
        fprintf(fp,
            "VERDICT: %s — HDM directory maintenance (%lu) sits between fine-tracking\n"
            "  and miss relative to the same-home DRAM control (%lu). Inspect the\n"
            "  per-socket tables; raise --iters.\n",
            verdict, (unsigned long)hdm_tr, (unsigned long)dr_tr);
    }
    return verdict;
}

/* ------------------------------------------------------------------ */

static void usage(const char *prog)
{
    fprintf(stderr,
        "Usage: sudo %s [--iters N] [--warmup N] [--reps N] [--cpu-a C] [--cpu-b C] "
        "[--bdf BDF] [--no-clst] [--log-dir D]\n"
        "  --iters N    ping-pong hand-offs per window  (default %d)\n"
        "  --warmup N   un-measured warmup hand-offs    (default %d)\n"
        "  --reps N     repeat the whole scenario set N times; every reported\n"
        "               number is shown as mean[min,max]    (default %d)\n"
        "  --cpu-a C    socket-0 worker / MSR core       (default %d)\n"
        "  --cpu-b C    socket-1 worker / MSR core       (default %d)\n"
        "  --bdf BDF    FPGA PF1 BDF for the CLST monitor (default %s)\n"
        "  --no-clst    skip the HDM.xsock device-visibility (CLST) capture\n"
        "  --log-dir D  base log dir                     (default %s)\n",
        prog, DEFAULT_ITERS, DEFAULT_WARMUP, DEFAULT_REPS, DEFAULT_CPU_A,
        DEFAULT_CPU_B, DEFAULT_BDF, DEFAULT_LOG_DIR);
}

int main(int argc, char **argv)
{
    int iters = DEFAULT_ITERS, warmup = DEFAULT_WARMUP, reps = DEFAULT_REPS;
    int cpu_a = DEFAULT_CPU_A, cpu_b = DEFAULT_CPU_B;
    const char *log_dir = DEFAULT_LOG_DIR;
    const char *bdf = DEFAULT_BDF;
    int do_clst = 1;

    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--iters") && i + 1 < argc)        iters = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--reps") && i + 1 < argc)    reps = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--warmup") && i + 1 < argc)  warmup = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--cpu-a") && i + 1 < argc)   cpu_a = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--cpu-b") && i + 1 < argc)   cpu_b = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--bdf") && i + 1 < argc)     bdf = argv[++i];
        else if (!strcmp(argv[i], "--no-clst"))                 do_clst = 0;
        else if (!strcmp(argv[i], "--log-dir") && i + 1 < argc) log_dir = argv[++i];
        else if (!strcmp(argv[i], "-h") || !strcmp(argv[i], "--help")) { usage(argv[0]); return 0; }
        else { fprintf(stderr, "[xsnoop] unknown arg: %s\n", argv[i]); usage(argv[0]); return 2; }
    }
    if (iters < 1000) { fprintf(stderr, "[xsnoop] --iters too small (>=1000)\n"); return 2; }
    if (reps < 1) { fprintf(stderr, "[xsnoop] --reps must be >=1\n"); return 2; }

    host_timer_calibrate();   /* plat_cpu_ramp()'s exit test needs it */

    int sock_a = plat_cpu_pkg(cpu_a), sock_b = plat_cpu_pkg(cpu_b);
    printf("[xsnoop] cpu-a=%d (socket %d), cpu-b=%d (socket %d)\n",
           cpu_a, sock_a, cpu_b, sock_b);
    if (sock_a == sock_b)
        fprintf(stderr, "[xsnoop] WARNING: cpu-a and cpu-b are on the same socket "
                "(%d); the cross-socket scenarios will not transfer across "
                "sockets. Pick cores on different packages.\n", sock_a);

    int hdm_node = -1;
    if (hdm_discover(&hdm_node) != 0) {
        fprintf(stderr, "[xsnoop] hdm_discover failed — no CXL HDM NUMA node found\n");
        return 1;
    }
    printf("[xsnoop] HDM NUMA node = %d ; DRAM reference node = 0\n", hdm_node);

    /* The HDM device-visibility (CLST) capture needs the FPGA BAR (for the
     * monitor) and P's physical address (for the CLST filter). When enabled,
     * allocate the HDM buffer via coh_alloc (exposes coh_buf_phys + flushes
     * stale DCOH state). If the device can't be opened, fall back to a
     * pure-host hdm_alloc and skip CLST. The DRAM reference never reaches the
     * device, so it always uses a plain hdm_alloc. */
    tgen_handle_t h;
    int tgen_ok = 0, clst_enabled = 0;
    coh_buf_t *hdm_cbuf = NULL;
    void *hdm_raw = NULL;
    uint64_t hdm_pa = 0;

    if (do_clst) {
        if (tgen_open(&h, bdf) == 0) {
            tgen_ok = 1;
            (void)tgen_check_ready(&h);
            hdm_cbuf = coh_alloc(COH_ORIGIN_HDM, hdm_node, BUF_SIZE, -1, &h);
            if (hdm_cbuf) {
                hdm_pa = (uint64_t)coh_buf_phys(hdm_cbuf);
                clst_enabled = 1;
            } else {
                fprintf(stderr, "[xsnoop] warn: coh_alloc(HDM) failed; CLST disabled\n");
                tgen_close(&h); tgen_ok = 0;
            }
        } else {
            fprintf(stderr, "[xsnoop] warn: tgen_open(%s) failed; CLST capture "
                    "disabled. Enable the BAR: setpci -s %s COMMAND=0x006\n",
                    bdf, bdf);
        }
    }

    void *hdm_buf;
    if (clst_enabled) {
        hdm_buf = coh_buf_virt(hdm_cbuf);
    } else {
        hdm_raw = hdm_alloc(BUF_SIZE, hdm_node);
        hdm_buf = hdm_raw;
    }
    /* DRAM references homed on each socket: node 0 = S0, node 1 = S1. */
    void *dram0_buf = hdm_alloc(BUF_SIZE, 0);
    void *dram1_buf = hdm_alloc(BUF_SIZE, 1);
    if (!hdm_buf || !dram0_buf || !dram1_buf) {
        fprintf(stderr, "[xsnoop] buffer alloc failed (hdm=%p dram0=%p dram1=%p)\n",
                hdm_buf, dram0_buf, dram1_buf);
        if (hdm_cbuf)   coh_free(hdm_cbuf);
        if (hdm_raw)    hdm_free(hdm_raw, BUF_SIZE);
        if (dram0_buf)  hdm_free(dram0_buf, BUF_SIZE);
        if (dram1_buf)  hdm_free(dram1_buf, BUF_SIZE);
        if (tgen_ok)    tgen_close(&h);
        return 1;
    }
    if (hdm_verify_page(hdm_buf, hdm_node) != 0)
        fprintf(stderr, "[xsnoop] WARNING: HDM buffer not placed on node %d "
                "(spilled?) — HDM results may be invalid\n", hdm_node);
    if (hdm_verify_page(dram0_buf, 0) != 0)
        fprintf(stderr, "[xsnoop] WARNING: DRAM.s0home buffer not placed on node 0\n");
    if (hdm_verify_page(dram1_buf, 1) != 0)
        fprintf(stderr, "[xsnoop] WARNING: DRAM.s1home buffer not placed on node 1\n");

    volatile uint64_t *hdm_P   = (volatile uint64_t *)hdm_buf;
    volatile uint64_t *dram0_P = (volatile uint64_t *)dram0_buf;
    volatile uint64_t *dram1_P = (volatile uint64_t *)dram1_buf;

    /* Open one MSR fd per socket (CHA PMON is per-socket uncore). plat_cha_open
     * binds each fd to the FIRST cpu of that package rather than to cpu-a /
     * cpu-b; the CHA MSR window is package-scoped, so for any cpu-a on package
     * 0 and cpu-b on package 1 this addresses exactly the same boxes. */
    plat_cha_t *cha = plat_cha_open(NSOCK);
    if (!cha) {
        fprintf(stderr, "[xsnoop] open_msr_fd failed (need root + `modprobe msr`)\n");
        if (hdm_cbuf) coh_free(hdm_cbuf);
        if (hdm_raw)  hdm_free(hdm_raw, BUF_SIZE);
        hdm_free(dram0_buf, BUF_SIZE);
        hdm_free(dram1_buf, BUF_SIZE);
        if (tgen_ok) tgen_close(&h);
        return 1;
    }
    (void)plat_cha_program(cha, g_passes[PASS_A].ev, g_passes[PASS_A].n);
    int active0 = plat_cha_nactive(cha, 0);
    int active1 = plat_cha_nactive(cha, 1);
    printf("[xsnoop] active CHAs: S0=%d S1=%d  iters=%d warmup=%d\n",
           active0, active1, iters, warmup);

    /* Log dir + row log. */
    char run_dir[512], rows_path[640], rpt_path[640];
    ensure_dir(log_dir);
    {
        time_t now = time(NULL);
        struct tm tmv;
        localtime_r(&now, &tmv);
        char stamp[32];
        strftime(stamp, sizeof(stamp), "%Y%m%d_%H%M%S", &tmv);
        snprintf(run_dir, sizeof(run_dir), "%s/hdm_xsocket_snoop_%s", log_dir, stamp);
    }
    ensure_dir(run_dir);
    snprintf(rows_path, sizeof(rows_path), "%s/hdm_xsocket_snoop.rows", run_dir);
    snprintf(rpt_path,  sizeof(rpt_path),  "%s/hdm_xsocket_snoop.rpt",  run_dir);
    FILE *rowfp = fopen(rows_path, "w");
    if (rowfp)
        fprintf(rowfp, "# rep scenario pass event socket  work idle net topCHA(net)\n");

    /* --- Run the whole scenario set @reps times; accumulate every number into
     *     mean[min,max] stats. Buffers are reused across reps (fixed PA → fixed
     *     home CHA), so the spread reflects measurement noise, not PA variance. */
    for (int rep = 0; rep < reps; rep++) {
        printf("[xsnoop] rep %d/%d ...\n", rep + 1, reps);
        run_scenario(SC_HDM_X,    cha, hdm_P,   iters, warmup, cpu_a, cpu_b, rowfp, rep);
        run_scenario(SC_DRAM0_X,  cha, dram0_P, iters, warmup, cpu_a, cpu_b, rowfp, rep);
        run_scenario(SC_DRAM1_X,  cha, dram1_P, iters, warmup, cpu_a, cpu_b, rowfp, rep);
        run_scenario(SC_HDM_SAME, cha, hdm_P,   iters, warmup, cpu_b, cpu_b + 1, rowfp, rep);
        accumulate_rep();
    }
    load_means_into_gR();   /* so the verdict logic runs on the averaged numbers */

    if (rowfp) { fclose(rowfp); chown_to_sudo_user(rows_path); }

    /* --- HDM.xsock device-visibility capture (separate window, no PMON, so
     *     CLST BAR polling and CHA MSR programming don't perturb each other). */
    uint64_t clst_ctrl = 0, clst_xsock = 0;
    int clst_ok = 0;
    uint64_t clst_perchan[CLST_MON_NUM_CHANNELS] = {0};
    char clst_path[640] = {0};
    if (clst_enabled) {
        snprintf(clst_path, sizeof(clst_path), "%s/hdm_xsocket_snoop.clst", run_dir);
        printf("[xsnoop] CLST capture: HDM.xsock device-visibility window ...\n");
        clst_ok = (clst_capture_hdm(&h, bdf, hdm_pa, BUF_SIZE, hdm_P, iters,
                                    cpu_a, cpu_b, clst_path,
                                    &clst_ctrl, &clst_xsock, clst_perchan) == 0);
    }

    /* --- Report. --- */
    FILE *rpt = fopen(rpt_path, "w");
    FILE *outs[2] = { stdout, rpt };
    for (int oi = 0; oi < 2; oi++) {
        FILE *fp = outs[oi];
        if (!fp) continue;
        fprintf(fp, "\n========== OQ3 cross-socket HDM coherence ==========\n");
        fprintf(fp, "iters=%d warmup=%d reps=%d  cpu-a=%d(S%d) cpu-b=%d(S%d)  hdm_node=%d\n",
                iters, warmup, reps, cpu_a, sock_a, cpu_b, sock_b, hdm_node);
        fprintf(fp, "Each scenario lists every counter per socket: S0 | S1 | both "
                "(S0 core=%d, S1 core=%d; S1 is the CXL-device socket).\n"
                "Every cell is mean[min,max] of the WORK-minus-IDLE net over %d reps.\n",
                cpu_a, cpu_b, reps);
        for (int sc = 0; sc < NSCEN; sc++) print_scen_block(fp, sc);

        /* Device-visibility (CLST) — what the FPGA's DCOH actually saw during
         * the HDM cross-socket ping-pong, filtered to P's PA. Channels are the
         * four CLST AXI-streams: td0/td1 (device-sourced), th0/th1
         * (host-sourced); clst_mon_snoops() is the host-sourced (H2D) total. */
        fprintf(fp, "\n[HDM.xsock device-visibility (CLST monitor)]\n");
        if (!clst_enabled) {
            fprintf(fp, "  (skipped — %s)\n",
                    do_clst ? "device/BAR unavailable" : "--no-clst");
        } else if (!clst_ok) {
            fprintf(fp, "  CLST monitor failed to start — no device-visibility data.\n");
        } else {
            uint64_t stores = 2ULL * (uint64_t)iters;
            const char *gate = (clst_ctrl > 0) ? "PASS" : "FAIL";
            fprintf(fp, "  positive control (device-seeded P+64, %d iters) = %lu beats "
                    "[instrument %s]\n",
                    CLST_CTRL_ITERS, (unsigned long)clst_ctrl, gate);
            fprintf(fp, "  MEASUREMENT: H2D beats the device saw from the cross-socket\n"
                    "    ping-pong on P (filter PA 0x%lx, %u B) = %lu  over %lu host stores\n",
                    (unsigned long)hdm_pa, BUF_SIZE,
                    (unsigned long)clst_xsock, (unsigned long)stores);
            fprintf(fp, "    per channel (cumulative): td0=%lu td1=%lu th0=%lu th1=%lu\n",
                    (unsigned long)clst_perchan[0], (unsigned long)clst_perchan[1],
                    (unsigned long)clst_perchan[2], (unsigned long)clst_perchan[3]);
            if (clst_ctrl > 0 && clst_xsock == 0)
                fprintf(fp, "  => Instrument verified (control>0), yet the cross-socket\n"
                        "     ping-pong produced ZERO device-visible beats.\n");
            else if (clst_ctrl == 0)
                fprintf(fp, "  => Control is zero: instrument NOT verified; the xsock\n"
                        "     count is inconclusive (check BDF / PA filter / BAR).\n");
            fprintf(fp, "  beat log: %s\n", clst_path);
        }
        fprintf(fp,
            "  Why: the host's inter-socket snoop broadcast is resolved host-internally\n"
            "  over UPI between sockets; the device is a CXL peer, not a host socket, so\n"
            "  those socket-to-socket snoops are not sent to the device. And the device\n"
            "  never caches P here, so there is no device copy for the host to snoop —\n"
            "  the host keeps the HDM line dirty in its own caches across the ping-pong\n"
            "  and need not touch the device until the line is flushed. So host\n"
            "  broadcasting does NOT make the device see CLST traffic; only the device\n"
            "  actually caching the line (the positive control) does.\n");

        fprintf(fp, "\n---------------------------------------------------\n");
        classify(fp);
        fprintf(fp,
            "\nNotes: PMON is per-CHA aggregate, not per-address (#639667 §2.2);\n"
            "  this is an INDIRECT classification (directed / broadcast / silent),\n"
            "  not the exact UPI/CHA algorithm. DRAM.s0home / DRAM.s1home are\n"
            "  known-home references (node 0->S0, node 1->S1) that validate the\n"
            "  per-socket attribution; HDM is compared to whichever shares its home\n"
            "  socket. The discriminator is directory MAINTENANCE (HITME_HIT +\n"
            "  DIR_UPDATE), not HitMe lookups (which miss for HDM).\n");
        fprintf(fp, "Row log: %s\n", rows_path);
    }
    if (rpt) { fclose(rpt); chown_to_sudo_user(rpt_path); chown_to_sudo_user(run_dir); }

    /* plat_cha_close REOPENS the freeze shutter before closing the fds. The
     * old code exited with the global PMON freeze bit (MSR 0x2ff0 bit 0) still
     * set, which leaves every programmable uncore counter on both sockets
     * reading 0 for every later tool until someone clears it by hand. */
    plat_cha_close(cha);
    if (hdm_cbuf) coh_free(hdm_cbuf);
    if (hdm_raw)  hdm_free(hdm_raw, BUF_SIZE);
    hdm_free(dram0_buf, BUF_SIZE);
    hdm_free(dram1_buf, BUF_SIZE);
    if (tgen_ok) tgen_close(&h);
    return 0;
}
