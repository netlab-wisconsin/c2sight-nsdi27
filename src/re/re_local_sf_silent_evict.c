/**
 * File: src/re/re_local_sf_silent_evict.c
 * Author: Peichen Guo (harness scaffolded with Claude)
 * Email: pguo36@wisc.edu
 * Description:
 *   LOCAL-SF clean silent-eviction readout
 *   (doc/writing/appendix/bg_spr_coherence/re_tests/specs/local_sf_silent_evict_readout.md).
 *
 *   The question: one core once held a host-DRAM line clean-E; a later large
 *   same-core working set silently evicted that line from the core's private
 *   caches. When ANOTHER core then reads the line, does the LOCAL snoop filter
 *   still believe the first core may hold it? This is the local-SF analogue of
 *   re_rsf_probe --step0 (the Remote-SF uT/cL/hT/sT gate) — an entry-LIFECYCLE
 *   readout, explicitly NOT a capacity sweep.
 *
 *   The instrument: an owner core and a probe core pinned to ONE socket/SNC
 *   cluster (default: socket 1 / node 2, cpus 45/46). Per (rep, class) the
 *   owner constructs a line state on a FRESH victim batch (one victim per 4 KiB
 *   page, line (i & 63) of page i — the re_local_sf_capacity victim set-spread,
 *   so the victims cannot self-conflict in the owner's L1/L2), then the probe
 *   core reads the batch while a CHA-PMON window brackets the PROBE READS ONLY
 *   (freeze shutter; all construction runs frozen):
 *
 *     uT  untracked  owner never touches       -> no SF entry, memory rail
 *     hT  held       owner read + C0 busy-wait -> entry + data copy (rail HI)
 *     sT  stale      owner read + thrash walk  -> clean silent eviction (?)
 *     cL  cleared    owner read + CLFLUSH      -> explicit-removal control
 *
 *   The primary witness is LLC_LOOKUP.SF_E per probe line: the local SF's
 *   E-state hit means the CHA still tracks a private owner and will snoop it.
 *   If the sT entry is stale, the snoop returns no data and the probe read's
 *   LATENCY should fall back to the uT memory rail — SF_E like hT, latency
 *   like uT => a clean silent eviction left a stale local-SF entry.
 *
 *   CALIBRATION GATE (--mode calibration, spec section 5): the readout is only
 *   interpretable when the thrash walk PROVABLY drops the victims from the
 *   owner's private caches. The owner rereads its victims after a bare seed
 *   (hT arm, must stay on the private-hit rail) and after seed+thrash (sT
 *   arms, one per thrash size, must leave it). The analyzer refuses every
 *   readout verdict until this passes.
 *
 *   PMON slots: LLC_LOOKUP.SF_E (the spec's primary), SNOOPS_SENT.ALL
 *   (the clean discriminator — the snoop the CHA actually fires), SF_EVICTION,
 *   LLC_VICTIMS (spec section 6), socket-local sums plus per-CHA deltas of the
 *   probe socket (which CHAs home the victims). SF_EVICTION guards the one
 *   capacity confound this probe has: the sT thrash (8-32 MiB) installs its
 *   own SF entries, and near the ~44 MiB cluster capacity they could evict the
 *   victims' entries and fake an eager-cleanup signal.
 *
 *   BLIND SPOTS, stated up front:
 *     - SF_E counts the E-state LOOKUP, not the snoop itself; the "stale
 *       entry" claim rests on the SF_E-vs-latency contrast (spec section 7),
 *       which is why the calibration gate is a hard requirement.
 *     - The probe fills allocate in the LLC, so a thrash size that leaves the
 *       victims' LLC copies alive (8/16 MiB on a ~30 MiB cluster LLC) can pull
 *       the sT latency onto the LLC rail — the analyzer compares the rails per
 *       thrash size, not across them.
 *     - SNC scope: everything lives on one NUMA node, so "the local SF" means
 *       that node's 16-CHA cluster, not the whole socket.
 *     - cL is only a valid explicit-removal control if CLFLUSH actually clears
 *       the SF entry on this die; if cL reads like sT the analyzer says so
 *       instead of drawing the lifecycle conclusion.
 *     - The owner's private caches are the victim-count ceiling on this die,
 *       not a detail (MEASURED 2026-08-15, the first calibration run): at
 *       --victims 4096 the seed stream self-evicts (hT reread = cold 110 ns,
 *       99.9 % drop) — the L1/L2 index hashes higher PA bits, so the victims
 *       cluster in a few sets; at 1024 the reread drops to the LLC rail
 *       (98 % drop); at 256/512 the seed holds 100 % in L1 (22 ns, 0 % drop).
 *       The default is therefore 512; a bigger --victims must first PASS the
 *       calibration gate at that size, which is exactly what the gate is for.
 *
 *   Usage:
 *     sudo bin/re_local_sf_silent_evict --mode calibration \
 *          --owner-cpu 45 --probe-cpu 46 --victims 512 --reps 5 \
 *          --thrash-sizes 8,16,32 --out-dir RUN/calibration
 *     sudo bin/re_local_sf_silent_evict --mode readout \
 *          --owner-cpu 45 --probe-cpu 46 --victims 512 --reps 5 \
 *          --thrash-sizes 8,16,32 --out-dir RUN/readout
 *     python3 python/re/analyze_local_sf_silent_evict.py RUN
 */
#include <errno.h>
#include <immintrin.h>
#include <numa.h>
#include <pthread.h>
#include <signal.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>

#include "exp.h"
#include "platform/plat_cpu.h"
#include "platform/plat_mem.h"
#include "platform/plat_msr.h"
#include "platform/plat_ops.h"
#include "platform/plat_pmon_cha.h"
#include "platform/plat_report.h"
#include "platform/plat_stats.h"
#include "platform/plat_timer.h"

#define SEV_LINE        64u
#define SEV_STRIDE      4096u
#define SEV_NCLS        4
#define SEV_MAX_THRASH  16
#define SEV_MAX_VICTIMS 8192
#define SEV_REF_LINES   64u
#define SEV_REF_STRIDE  4096u

/* ---- CHA events (authoritative encodings: as measured, same as
 * re_local_sf_capacity) ------------------------------------------------ */
/* LLC_LOOKUP 0x34 state bits (low->high order): SF_S 0x02, SF_E 0x04. The
 * ext request filter is MANDATORY (the event reads 0 without it). */
#define SEV_UM_SF_S           0x02
#define SEV_UM_SF_E           0x04
#define SEV_LOOKUP_EXT        (0x1FE0ULL << 32)  /* any request, all sources */
/* SF_EVICTION 0x3D: M|E|S capacity evictions of the LOCAL per-CHA SF. */
#define SEV_UM_SF_EVICTION    0x07
/* LLC_VICTIMS 0x37: all states (E|M|S|F bits 0-3). */
#define SEV_UM_LLC_VICTIMS    0x0F

/* Slot order is fixed; the analyzer reads the slot names from the CSV.
 * Slot 1 is SNOOPS_SENT.ALL, not a second lookup state: the 2026-08-15
 * readout showed LLC_LOOKUP.SF_E carries an intrinsic ~1/line baseline on
 * the memory-fill path of this die (a fresh uT line reads ~0.9 SF_E/line),
 * which entangles the entry-lifecycle signal. SNOOPS_SENT counts the
 * snoop the CHA actually fires — uT/cL read ~1.0/line (a snoop is part of
 * the miss-fill path on this die), hT reads ~0.01 (the held-E forward
 * path fires none) — so the snoop rail separates fill-path from held-E
 * traffic, which is still a lifecycle readout of its own. SF_E stays in
 * slot 0 as the spec's primary, reported side by side.
 *
 * --pmon-set snoop-decomp is the diagnostic decomposition of slot 1:
 * SNOOPS_SENT.LOCAL / BCST_LOCAL / DIRECT_LOCAL / REMOTE. */
static const plat_cha_evt_t EV_SILENT[4] = {
    { "LLC_LOOKUP.SF_E", CHA_EV_LLC_LOOKUP,  SEV_UM_SF_E,       SEV_LOOKUP_EXT },
    { "SNOOPS_SENT.ALL", CHA_EV_SNOOPS_SENT, SNOOPS_SENT_PMON_UMASK_ALL_MASK, 0 },
    { "SF_EVICTION",     CHA_EV_SF_EVICTION, SEV_UM_SF_EVICTION, 0 },
    { "LLC_VICTIMS",     CHA_EV_LLC_VICTIMS, SEV_UM_LLC_VICTIMS, 0 },
};
static const plat_cha_evt_t EV_SNOOP_DECOMP[4] = {
    { "SNOOPS_SENT.LOCAL",       CHA_EV_SNOOPS_SENT, SNOOPS_SENT_PMON_UMASK_LOCAL_MASK,        0 },
    { "SNOOPS_SENT.BCST_LOCAL",  CHA_EV_SNOOPS_SENT, SNOOPS_SENT_PMON_UMASK_BCST_LOCAL_MASK,   0 },
    { "SNOOPS_SENT.DIRECT_LOCAL",CHA_EV_SNOOPS_SENT, SNOOPS_SENT_PMON_UMASK_DIRECT_LOCAL_MASK, 0 },
    { "SNOOPS_SENT.REMOTE",      CHA_EV_SNOOPS_SENT, SNOOPS_SENT_PMON_UMASK_REMOTE_MASK,       0 },
};

/* ------------------------------------------------------------- options --- */

static const char *g_mode_s        = "readout";
static int         g_owner_cpu     = 45;
static int         g_probe_cpu     = 46;
static int         g_conductor_cpu = -1;   /* -1 -> first cpu of the other pkg */
static int         g_node          = -1;   /* -1 -> the owner cpu's node */
static int         g_victims       = 512;    /* 4096+ self-evicts on this die */
static int         g_reps          = 5;
static const char *g_thrash_sizes  = "8,16,32";   /* MiB, ascending */
static const char *g_page          = "2M";
static int         g_keep_pf       = 0;
static long long   g_settle_us     = 2000;
static const char *g_pmon_set      = "standard";  /* standard | snoop-decomp */
static const char *g_label         = "run";

static const plat_opt_t OPTS[] = {
    { "mode",           PLAT_OPT_STR, &g_mode_s,        "readout | calibration (default readout)" },
    { "owner-cpu",      PLAT_OPT_INT, &g_owner_cpu,     "cpu that constructs the line state (seeds / thrashes / flushes)" },
    { "probe-cpu",      PLAT_OPT_INT, &g_probe_cpu,     "cpu that reads the victims under the PMON window" },
    { "conductor-cpu",  PLAT_OPT_INT, &g_conductor_cpu, "conductor cpu (-1 = first cpu of the other package)" },
    { "node",           PLAT_OPT_INT, &g_node,          "NUMA node for ALL buffers (default: the owner cpu's node)" },
    { "victims",        PLAT_OPT_INT, &g_victims,       "victim lines per batch, one per 4 KiB page (default 512: the owner's L1 hold limit on this die; larger counts must pass the calibration gate)" },
    { "reps",           PLAT_OPT_INT, &g_reps,          "flush+construct+probe repetitions per class" },
    { "thrash-sizes",   PLAT_OPT_STR, &g_thrash_sizes,  "sT thrash working-set sizes, MiB, ascending comma list" },
    { "page",           PLAT_OPT_STR, &g_page,          "4K or 2M (default 2M)" },
    { "keep-prefetch",  PLAT_OPT_FLAG,&g_keep_pf,       "do NOT disable the HW prefetchers (control arm only)" },
    { "settle-us",      PLAT_OPT_U64, &g_settle_us,     "busy-wait drain between construction and the PMON window, us (default 2000)" },
    { "pmon-set",       PLAT_OPT_STR, &g_pmon_set,      "standard | snoop-decomp (the SNOOPS_SENT umask decomposition, diagnostic)" },
    { "label",          PLAT_OPT_STR, &g_label,         "free-form tag copied into every CSV row" },
    { 0 }
};

/* Host-only by construction: no BAR, no FPGA. root is for MSRs, pagemap,
 * mlock and the PMON; the msr module must be loaded. */
static const plat_pre_cfg_t PRE = { .need_root = 1, .need_msr = 1 };

/* ---------------------------------------------------------------- classes --- */

enum { SEV_CLS_UT = 0, SEV_CLS_HT = 1, SEV_CLS_ST = 2, SEV_CLS_CL = 3 };
static const char *SEV_CLS_NAME[SEV_NCLS] = { "uT", "hT", "sT", "cL" };
static const char *SEV_CLS_DESC[SEV_NCLS] = {
    "untracked (owner never touches)",
    "held      (owner read + busy-wait)",
    "stale     (owner read + silent evict)",
    "cleared   (owner read + CLFLUSH)",
};

/* Victim address: line (i & 63) of page i — the re_local_sf_capacity set-spread
 * (spec section 2). A FIXED offset puts every victim in one L1/L2 set pattern;
 * on this SKU the L1/L2 index hashes higher PA bits, so the seed/probe stream
 * would self-evict depending on the physical-page lottery (measured
 * 2026-08-14). The spread keeps 64 distinct set patterns per batch. */
static inline uint8_t *sev_victim_addr(uint8_t *batch, size_t i)
{
    return batch + i * SEV_STRIDE + (i & 63) * SEV_LINE;
}

/* Load-8-unrolled walk: the walk rate becomes a property of the cache that
 * served it instead of the issue rate (same argument as sf_cliff). */
static inline uint64_t sev_load_walk(const uint8_t *base, size_t bytes)
{
    uint64_t a0=0,a1=0,a2=0,a3=0,a4=0,a5=0,a6=0,a7=0;
    size_t o = 0;
    for (; o + 8 * SEV_LINE <= bytes; o += 8 * SEV_LINE) {
        a0 += *(const volatile uint64_t *)(base + o + 0 * SEV_LINE);
        a1 += *(const volatile uint64_t *)(base + o + 1 * SEV_LINE);
        a2 += *(const volatile uint64_t *)(base + o + 2 * SEV_LINE);
        a3 += *(const volatile uint64_t *)(base + o + 3 * SEV_LINE);
        a4 += *(const volatile uint64_t *)(base + o + 4 * SEV_LINE);
        a5 += *(const volatile uint64_t *)(base + o + 5 * SEV_LINE);
        a6 += *(const volatile uint64_t *)(base + o + 6 * SEV_LINE);
        a7 += *(const volatile uint64_t *)(base + o + 7 * SEV_LINE);
    }
    for (; o < bytes; o += SEV_LINE)
        a0 += *(const volatile uint64_t *)(base + o);
    return a0+a1+a2+a3+a4+a5+a6+a7;
}

static inline void sev_clflush_range(const uint8_t *base, size_t bytes)
{
    for (size_t o = 0; o < bytes; o += SEV_LINE)
        _mm_clflush((const void *)(base + o));
    _mm_mfence();
}

/* Non-temporal fault-in: one MOVNTI per 4 KiB page. Establishes residency
 * WITHOUT creating M copies or SF entries in the conductor's private caches
 * — a regular memset leaves the buffer's tail M in the conductor's L2, and
 * if those entries survive the writeback the FLUSH cannot scrub them either,
 * which fakes an SF_E baseline for the uT class (the very signal this probe
 * reads). MOVNTI bypasses the cache hierarchy entirely. */
static void sev_nt_touch(void *base, size_t bytes)
{
    for (size_t o = 0; o < bytes; o += 4096)
        _mm_stream_si64((long long *)((uint8_t *)base + o), 0x3333LL);
    _mm_sfence();
}

/* C0-keeping busy wait for the command spins. NOT _mm_pause: pause-spins are
 * C-state-friendly, and a core demoted into C1E/C6 SHEDS its clean victim
 * lines mid-window — which is the whole difference
 * between the hT rail and the sT rail this probe measures. A dependent ALU
 * chain keeps the core genuinely busy (C0) while throttling the seq poll to
 * ~1 per ~3 k cycles, so two workers do not turn the shared seq line into a
 * request storm. */
static inline void sev_busy_wait(void)
{
    uint64_t x = UINT64_C(0x9e3779b97f4a7c15);
    for (int i = 0; i < 1024; i++)
        x = x * UINT64_C(6364136223846793005) + 1;
    __asm__ __volatile__("" : "+r"(x) : : "memory");
}

/* ---------------------------------------------------------------- workers --- */

typedef enum { SEV_ROLE_OWNER = 0, SEV_ROLE_PROBE = 1 } sev_role_t;

typedef enum {
    SEV_CMD_FLUSH = 1,     /* owner: clflush this window's batch (+ thrash if set) */
    SEV_CMD_SEED,          /* owner: plain-load the batch (clean E, fresh SF entry each) */
    SEV_CMD_THRASH,        /* owner: load-walk thrash[0..thrash_bytes) */
    SEV_CMD_CLFLUSH_VIC,   /* owner: clflush the batch (the cL class) */
    SEV_CMD_PROBE,         /* probe: timed per-victim loads, ticks staged */
    SEV_CMD_REREAD,        /* owner: timed per-victim rereads (calibration) */
    SEV_CMD_REF,           /* worker: hot/llc/cold refs, then fold the staged ticks */
    SEV_CMD_STOP,
} sev_cmd_t;

/* Command operands, set by the conductor BEFORE the seq bump. Workers snapshot
 * them into their own memory before acting (the struct lives on the other
 * socket; a rewrite mid-loop would be a cross-socket miss inside a
 * measurement). */
typedef struct {
    uint8_t *batch;        /* this window's victim batch base */
    size_t   nvic;         /* victim count in the batch */
    uint8_t *thrash;       /* thrash buffer base (FLUSH/THRASH) */
    size_t   thrash_bytes; /* thrash range this window (0 = none) */
} sev_operands_t;

static volatile int g_cmd;
static volatile int g_seq_owner;
static volatile int g_seq_probe;
static sev_operands_t g_operands;

typedef struct {
    /* ---- set by the conductor before the thread starts ------------------ */
    int          cpu;
    sev_role_t   role;
    volatile int *seq;        /* this worker's seq word */
    uint8_t     *refbase;     /* SEV_REF_LINES x 4 KiB reference lines */
    uint64_t    *ticks;       /* staged timed-loop ticks, worker's OWN node */

    /* ---- written by the worker, read only after its ack ------------------ */
    volatile int ack;
    int          pin_ok;
    uint64_t     floor_ticks;
    /* per-rep summary, folded by REF from the staged ticks (one 64 B line:
     * the conductor's read-back leaves an S copy here, so a fold write is one
     * cross-socket RFO per rep, never a per-sample storm). */
    uint64_t sum_p50_ticks;
    uint64_t sum_p90_ticks;
    double   sum_drop_pct;
    uint64_t sum_hot_ticks;
    uint64_t sum_llc_ticks;
    uint64_t sum_cold_ticks;
    uint64_t sink;
    char     pad[64];
} sev_worker_t;

static void *sev_worker_main(void *arg)
{
    sev_worker_t *W = (sev_worker_t *)arg;
    host_op_result_t r;
    uint64_t sink = 0;
    int last = 0;
    volatile int *seq = W->seq;
    size_t pending_n = 0;   /* staged ticks awaiting the next REF fold */

    /* pin_and_ramp, not pin: this core is TIMED (probe reads / owner rereads)
     * and it answers snoops. The P-state belongs to the CORE, so ramp once
     * here and keep the core busy-waiting C0 between commands. */
    W->floor_ticks = plat_cpu_pin_and_ramp(W->cpu);
    W->pin_ok = W->floor_ticks != 0;
    memset(W->ticks, 0, (size_t)SEV_MAX_VICTIMS * sizeof(uint64_t));

    for (;;) {
        while (*seq == last)
            sev_busy_wait();
        last = *seq;
        __sync_synchronize();

        /* Snapshot the operands into local memory before any timed loop. */
        sev_operands_t op = g_operands;
        uint8_t *batch = op.batch;
        size_t nvic = op.nvic;
        uint8_t *rf = W->refbase;

        switch ((sev_cmd_t)g_cmd) {
        case SEV_CMD_FLUSH:
            if (W->role == SEV_ROLE_OWNER) {
                /* Spec step 0: pre-clean this rep's victims (kills the
                 * conductor's memset copies and any residue) plus the thrash
                 * range the rep will use. OUTSIDE every PMON window. */
                for (size_t i = 0; i < nvic; i++)
                    _mm_clflush((const void *)sev_victim_addr(batch, i));
                if (op.thrash_bytes)
                    sev_clflush_range(op.thrash, op.thrash_bytes);
            }
            break;
        case SEV_CMD_SEED:
            if (W->role == SEV_ROLE_OWNER)
                for (size_t i = 0; i < nvic; i++)
                    sink += *(volatile uint64_t *)sev_victim_addr(batch, i);
            _mm_mfence();
            break;
        case SEV_CMD_THRASH:
            if (W->role == SEV_ROLE_OWNER)
                sink += sev_load_walk(op.thrash, op.thrash_bytes);
            _mm_mfence();
            break;
        case SEV_CMD_CLFLUSH_VIC:
            if (W->role == SEV_ROLE_OWNER)
                for (size_t i = 0; i < nvic; i++)
                    _mm_clflush((const void *)sev_victim_addr(batch, i));
            _mm_mfence();
            break;
        case SEV_CMD_PROBE:
            if (W->role == SEV_ROLE_PROBE) {
                for (size_t i = 0; i < nvic; i++) {
                    host_load_cacheable((volatile uint64_t *)sev_victim_addr(batch, i), &r);
                    W->ticks[i] = r.latency_ticks;
                    sink += r.value_observed;
                }
                pending_n = nvic;
            }
            break;
        case SEV_CMD_REREAD:
            if (W->role == SEV_ROLE_OWNER) {
                for (size_t i = 0; i < nvic; i++) {
                    host_load_cacheable((volatile uint64_t *)sev_victim_addr(batch, i), &r);
                    W->ticks[i] = r.latency_ticks;
                    sink += r.value_observed;
                }
                pending_n = nvic;
            }
            break;
        case SEV_CMD_REF: {
            /* Per-rep hot/llc/cold references on THIS core, then fold the
             * staged ticks with the per-rep threshold (midpoint hot/llc).
             * One reference set per rep classifies under the same clock
             * conditions as the timed loop. */
            uint64_t tmp[SEV_REF_LINES];
            plat_dist_t d;
            uint64_t hot, llc, cold;
            for (unsigned i = 0; i < SEV_REF_LINES; i++) {   /* hot: L1 hit */
                volatile uint64_t *v = (volatile uint64_t *)(rf + i * SEV_REF_STRIDE);
                host_load_cacheable(v, &r);
                host_load_cacheable(v, &r);
                tmp[i] = r.latency_ticks;
                sink += r.value_observed;
            }
            plat_dist_u64(tmp, SEV_REF_LINES, &d);
            hot = (uint64_t)d.p50;
            for (unsigned i = 0; i < SEV_REF_LINES; i++) {   /* llc: in L3 */
                volatile uint64_t *v = (volatile uint64_t *)(rf + i * SEV_REF_STRIDE);
                host_load_cacheable(v, &r);
                __asm__ __volatile__("cldemote (%0)" :: "r"(v) : "memory");
                _mm_mfence();
                host_load_cacheable(v, &r);
                tmp[i] = r.latency_ticks;
                sink += r.value_observed;
            }
            plat_dist_u64(tmp, SEV_REF_LINES, &d);
            llc = (uint64_t)d.p50;
            for (unsigned i = 0; i < SEV_REF_LINES; i++) {   /* cold: not here */
                volatile uint64_t *v = (volatile uint64_t *)(rf + i * SEV_REF_STRIDE);
                _mm_clflush((const void *)v);
                _mm_mfence();
                host_load_cacheable(v, &r);
                tmp[i] = r.latency_ticks;
                sink += r.value_observed;
            }
            plat_dist_u64(tmp, SEV_REF_LINES, &d);
            cold = (uint64_t)d.p50;
            if (pending_n) {
                uint64_t thr = (hot + llc) / 2;
                size_t dropped = 0;
                for (size_t i = 0; i < pending_n; i++)
                    if (W->ticks[i] > thr)
                        dropped++;
                double QQ[2] = { 0.50, 0.90 }, q[2];
                plat_dist_q_u64(W->ticks, pending_n, QQ, q, 2);
                W->sum_p50_ticks = (uint64_t)q[0];
                W->sum_p90_ticks = (uint64_t)q[1];
                W->sum_drop_pct = 100.0 * (double)dropped / (double)pending_n;
                pending_n = 0;
            }
            W->sum_hot_ticks  = hot;
            W->sum_llc_ticks  = llc;
            W->sum_cold_ticks = cold;
            break;
        }
        case SEV_CMD_STOP:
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

/* Publish one command to one worker and block until it acked. Back off
 * between polls with sev_busy_wait: a tight remote read of the ack line is
 * ~10 M cross-socket requests/s aimed at the very CHAs this probe measures. */
static void sev_broadcast(sev_worker_t *W, volatile int *seq, sev_cmd_t c,
                          const sev_operands_t *op)
{
    g_operands = *op;
    g_cmd = (int)c;
    __sync_synchronize();
    (*seq)++;
    while (W->ack != *seq)
        sev_busy_wait();
    __sync_synchronize();
}

/* ------------------------------------------------------------ reporting --- */

static plat_report_t *G_REP = NULL;
static FILE          *G_LOG = NULL;    /* raw/run.log tee */
static char           G_CSV_DIR[1024];
static FILE          *G_PROBE_CSV = NULL;   /* csv/probe.csv (readout) */
static FILE          *G_CHA_CSV   = NULL;   /* csv/silent_evict_cha.csv */
static FILE          *G_CAL_CSV   = NULL;   /* csv/calibration.csv */
static int            G_CHA_LIST[PLAT_CHA_MAX];
static int            G_CHA_NACT = 0;

static void sev_say(const char *fmt, ...)
{
    va_list ap;
    char buf[4096];
    va_start(ap, fmt);
    vsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);
    plat_report_say(G_REP, "%s", buf);
    if (G_LOG) fputs(buf, G_LOG);
}

static void sev_pt(const char *fmt, ...)
{
    va_list ap;
    char buf[2048];
    va_start(ap, fmt);
    vsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);
    sev_say("PT %s\n", buf);
}

static FILE *sev_csv_open(const char *name)
{
    char dir[1088], path[1248];
    snprintf(dir, sizeof dir, "%s/csv", G_CSV_DIR);
    mkdir(dir, 0777);
    snprintf(path, sizeof path, "%s/%s", dir, name);
    FILE *f = fopen(path, "w");
    if (!f) fprintf(stderr, "[re_local_sf_silent_evict] csv open failed: %s\n", path);
    return f;
}

/* ------------------------------------------------------------ arg parsing --- */

/* One thrash size: a bare number is MiB (the spec's thrash_mib), with an
 * optional K/M/G suffix to scale that MiB value. Returns -1 on a malformed
 * token. */
static long long sev_parse_thrash(const char *p, char **end)
{
    char *e = NULL;
    long long v = strtoll(p, &e, 10);
    if (e == p || v < 0) return -1;
    if      (*e == 'K' || *e == 'k') { v *= 1024LL;               e++; }
    else if (*e == 'M' || *e == 'm') { v *= 1024LL * 1024;        e++; }
    else if (*e == 'G' || *e == 'g') { v *= 1024LL * 1024 * 1024; e++; }
    else                             { v *= 1024LL * 1024;              }
    *end = e;
    return v;
}

static int sev_parse_thrash_list(const char *s, size_t *out, int max)
{
    int n = 0;
    const char *p = s;

    while (*p) {
        char *e = NULL;
        long long v = sev_parse_thrash(p, &e);
        if (v < 0 || n >= max) return -1;
        if (v % SEV_LINE) return -1;              /* whole cache lines only */
        out[n++] = (size_t)v;
        if (*e == ',')       p = e + 1;
        else if (*e == '\0') break;
        else                 return -1;
    }
    return n ? n : -1;
}

/* The NUMA node a cpu is on, from the sysfs symlink. -1 on failure. */
static int sev_cpu_to_node(int cpu)
{
    char base[128];
    snprintf(base, sizeof base, "/sys/bus/cpu/devices/cpu%d", cpu);
    struct stat st;
    for (int n = 0; n < 8; n++) {
        char p[160];
        snprintf(p, sizeof p, "%s/node%d", base, n);
        if (stat(p, &st) == 0) return n;
    }
    return -1;
}

/* ------------------------------------------------------------ restore ----- */

/* On SIGINT/SIGTERM reopen the PMON freeze shutter (the global bit survives
 * process exit and zeros every later tool's counters) and
 * hand the cpufreq governors back. _exit, not exit: no atexit re-entrancy
 * from a signal context. The prefetch MSRs are left as-is, same as every
 * other re_* probe. */
static plat_cha_t *g_cha_sig = NULL;
static void sev_sig(int sig)
{
    plat_cha_shutter(g_cha_sig, 0);
    plat_cpu_freq_restore_all();
    _exit(128 + sig);
}

/* Prefetch save/restore on the normal exit path (globals: the disable runs
 * in main, the restore in the shared cleanup). */
static long long g_pf_owner = -1;
static long long g_pf_probe = -1;

/* ---------------------------------------------------------- calibration --- */

/* --mode calibration (spec section 5): the owner-reread gate. Arms: hT
 * (bare seed, thrash 0) then one sT arm per thrash size. The owner rereads
 * its own victims after construction; hT must stay on the private-hit rail,
 * every sT arm must leave it. No PMON — this is a latency-only gate, and the
 * readout never interprets a thrash size this mode did not clear. */
static int run_calibration(sev_worker_t *Wown, uint8_t *pool, size_t batch_b,
                           uint8_t *thrash, int V, int reps,
                           const size_t *thrash_sizes, int nthrash)
{
    int narm = 1 + nthrash;

    sev_say("CALIBRATION (owner-reread gate)  owner_cpu=%d  V=%d reps=%d "
            "arms=%d (hT + %d sT)\n",
            Wown->cpu, V, reps, narm, nthrash);
    sev_say("  %-4s  %-10s  %12s  %12s  %10s  %10s\n", "cls", "thrash",
            "reread_p50", "reread_p90", "off_priv%", "hot/llc/cold");

    for (int a = 0; a < narm; a++) {
        const char *cls = (a == 0) ? "hT" : "sT";
        size_t tb = (a == 0) ? 0 : thrash_sizes[a - 1];
        char tlabel[32];
        snprintf(tlabel, sizeof tlabel, "%s",
                 a == 0 ? "none" : (tb % (1u << 20) ? "?" : "?"));
        {
            /* whole-MiB thrash sizes only for the label; the CSV carries the
             * exact value as thrash_mib */
            long long mib = (long long)tb >> 20;
            if (a != 0) snprintf(tlabel, sizeof tlabel, "%lldM", mib);
        }

        for (int rep = 0; rep < reps; rep++) {
            uint8_t *batch = pool + ((size_t)a * reps + (size_t)rep) * batch_b;
            sev_operands_t op = { batch, (size_t)V, thrash, tb };

            sev_broadcast(Wown, &g_seq_owner, SEV_CMD_FLUSH, &op);
            sev_broadcast(Wown, &g_seq_owner, SEV_CMD_SEED, &op);
            if (tb)
                sev_broadcast(Wown, &g_seq_owner, SEV_CMD_THRASH, &op);
            sev_broadcast(Wown, &g_seq_owner, SEV_CMD_REREAD, &op);
            sev_broadcast(Wown, &g_seq_owner, SEV_CMD_REF, &op);

            uint64_t p50 = host_tsc_to_ns(Wown->sum_p50_ticks);
            uint64_t p90 = host_tsc_to_ns(Wown->sum_p90_ticks);
            uint64_t hot = host_tsc_to_ns(Wown->sum_hot_ticks);
            uint64_t llc = host_tsc_to_ns(Wown->sum_llc_ticks);
            uint64_t cold = host_tsc_to_ns(Wown->sum_cold_ticks);
            double drop = Wown->sum_drop_pct;

            sev_say("  %-4s  %-10s  %12lu  %12lu  %9.1f%%  %10lu/%lu/%lu\n",
                    cls, tlabel,
                    (unsigned long)p50, (unsigned long)p90, drop,
                    (unsigned long)hot, (unsigned long)llc, (unsigned long)cold);
            if (G_CAL_CSV)
                fprintf(G_CAL_CSV,
                        "%s,%d,%d,%d,%lu,%lu,%.2f,%lu,%lu,%lu\n",
                        cls, (int)(tb >> 20), rep, V,
                        (unsigned long)p50, (unsigned long)p90, drop,
                        (unsigned long)hot, (unsigned long)llc,
                        (unsigned long)cold);
            sev_pt("calib cls=%s thrash_mib=%d rep=%d p50=%lu p90=%lu "
                   "drop=%.2f hot=%lu llc=%lu cold=%lu",
                   cls, (int)(tb >> 20), rep, (unsigned long)p50,
                   (unsigned long)p90, drop, (unsigned long)hot,
                   (unsigned long)llc, (unsigned long)cold);
            fflush(stdout);
        }
    }
    return 0;
}

/* --------------------------------------------------------------- readout --- */

/* --mode readout: the uT/hT/sT/cL entry-lifecycle gate. Per (rep, class) a
 * fresh batch, construction outside the shutter, and a PMON window over the
 * probe reads ONLY. sT runs once per thrash size; the uT/hT/cL controls are
 * re-run per thrash size so every sT cell has same-time controls. */
static int run_readout(sev_worker_t *Wown, sev_worker_t *Wprobe,
                       uint8_t *pool, size_t batch_b, uint8_t *thrash,
                       int V, int reps, const size_t *thrash_sizes,
                       int nthrash, plat_cha_t *cha, int socket)
{
    sev_say("READOUT  owner_cpu=%d probe_cpu=%d socket=%d  V=%d reps=%d "
            "thrash_sizes=%d\n",
            Wown->cpu, Wprobe->cpu, socket, V, reps, nthrash);
    sev_say("  PMON window: probe reads only. "
            "slots: LLC_LOOKUP.SF_E, SNOOPS_SENT.ALL, SF_EVICTION, LLC_VICTIMS\n");
    sev_say("  %-4s  %-34s  %6s  %8s  %8s  %8s  %8s\n",
            "cls", "construction", "thrash", "sf_e/rd", "snoop/rd",
            "p50_ns", "drop%");

    plat_cha_snap_t sa, sb;
    plat_cha_delta_t d;

    for (int t = 0; t < nthrash; t++) {
        int thrash_mib = (int)(thrash_sizes[t] >> 20);
        for (int rep = 0; rep < reps; rep++) {
            for (int c = 0; c < SEV_NCLS; c++) {
                /* FRESH batch per (thrash, rep, class): the thrash loop is
                 * the outer axis, so without the thrash dimension every
                 * (rep, class) slot would be re-probed once per thrash size
                 * and the earlier windows' SF entries would leak in. */
                uint8_t *batch = pool + (((size_t)t * reps + (size_t)rep) *
                                         SEV_NCLS + (size_t)c) * batch_b;
                size_t tb = (c == SEV_CLS_ST) ? thrash_sizes[t] : 0;
                sev_operands_t op = { batch, (size_t)V, thrash, tb };

                /* ---- construction, shutter CLOSED ------------------------ */
                sev_broadcast(Wown, &g_seq_owner, SEV_CMD_FLUSH, &op);
                if (c != SEV_CLS_UT)
                    sev_broadcast(Wown, &g_seq_owner, SEV_CMD_SEED, &op);
                if (c == SEV_CLS_ST)
                    sev_broadcast(Wown, &g_seq_owner, SEV_CMD_THRASH, &op);
                if (c == SEV_CLS_CL)
                    sev_broadcast(Wown, &g_seq_owner, SEV_CMD_CLFLUSH_VIC, &op);
                /* The owner now HOLDs its state: idle C0 busy-wait, no memory
                 * traffic, so hT victims stay private and sT victims stay
                 * evicted until the probe finishes. */

                /* ---- settle: drain in-flight construction traffic --------- */
                /* Seed fills and thrash-walk eviction traffic are still
                 * landing when the construction broadcast returns; without a
                 * drain they would be counted in the probe window. The owner
                 * keeps busy-waiting (C0) through the settle, so hT victims
                 * stay held. */
                if (g_settle_us > 0) {
                    uint64_t t0 = host_tsc_begin();
                    while (host_tsc_to_ns(host_tsc_begin() - t0) <
                           (uint64_t)g_settle_us * 1000)
                        sev_busy_wait();
                }

                /* ---- PMON window: the probe reads ONLY -------------------- */
                plat_cha_snap(cha, &sa);
                plat_cha_shutter(cha, 0);
                sev_broadcast(Wprobe, &g_seq_probe, SEV_CMD_PROBE, &op);
                plat_cha_shutter(cha, 1);
                plat_cha_snap(cha, &sb);
                plat_cha_delta(&sa, &sb, &d);

                /* ---- per-rep refs (probe core, same clock conditions) ----- */
                sev_broadcast(Wprobe, &g_seq_probe, SEV_CMD_REF, &op);

                uint64_t p50 = host_tsc_to_ns(Wprobe->sum_p50_ticks);
                uint64_t p90 = host_tsc_to_ns(Wprobe->sum_p90_ticks);
                uint64_t hot = host_tsc_to_ns(Wprobe->sum_hot_ticks);
                uint64_t llc = host_tsc_to_ns(Wprobe->sum_llc_ticks);
                uint64_t cold = host_tsc_to_ns(Wprobe->sum_cold_ticks);
                double drop = Wprobe->sum_drop_pct;
                double inv = 1.0 / (double)V;
                double sf_e  = (double)plat_cha_sum(&d, socket, 0) * inv;
                double snp   = (double)plat_cha_sum(&d, socket, 1) * inv;
                double sf_ev = (double)plat_cha_sum(&d, socket, 2) * inv;
                double llc_v = (double)plat_cha_sum(&d, socket, 3) * inv;

                sev_say("  %-4s  %-34s  %6d  %8.3f  %8.3f  %8lu  %7.1f%%\n",
                        SEV_CLS_NAME[c], SEV_CLS_DESC[c], thrash_mib,
                        sf_e, snp, (unsigned long)p50, drop);
                if (G_PROBE_CSV)
                    fprintf(G_PROBE_CSV,
                            "%s,%d,%d,%d,%lu,%lu,%.2f,%.4f,%.4f,%.4f,%.4f,"
                            "%lu,%lu,%lu\n",
                            SEV_CLS_NAME[c], thrash_mib, rep, V,
                            (unsigned long)p50, (unsigned long)p90, drop,
                            sf_e, snp, sf_ev, llc_v,
                            (unsigned long)hot, (unsigned long)llc,
                            (unsigned long)cold);
                sev_pt("readout cls=%s thrash_mib=%d rep=%d p50=%lu p90=%lu "
                       "drop=%.2f sf_e=%.4f snoop_snt=%.4f sf_ev=%.4f "
                       "llc_vic=%.4f hot=%lu llc=%lu cold=%lu",
                       SEV_CLS_NAME[c], thrash_mib, rep,
                       (unsigned long)p50, (unsigned long)p90, drop,
                       sf_e, snp, sf_ev, llc_v,
                       (unsigned long)hot, (unsigned long)llc,
                       (unsigned long)cold);
                if (G_CHA_CSV)
                    for (int ci = 0; ci < G_CHA_NACT; ci++)
                        for (int s = 0; s < 4; s++)
                            fprintf(G_CHA_CSV, "%s,%d,%d,%d,%s,%lld\n",
                                    SEV_CLS_NAME[c], thrash_mib, rep,
                                    G_CHA_LIST[ci], EV_SILENT[s].name,
                                    (long long)plat_cha_at(&d, socket,
                                                           G_CHA_LIST[ci], s));
                fflush(stdout);
            }
        }
    }
    return 0;
}

/* ---------------------------------------------------------------- main --- */

int main(int argc, char **argv)
{
    exp_ctx_t *ctx = exp_init(argc, argv, "re_local_sf_silent_evict",
                              "local-SF clean silent-eviction readout "
                              "(uT/hT/sT/cL entry-lifecycle gate + owner-"
                              "reread calibration)",
                              OPTS, &PRE);
    if (!ctx) return 1;

    int rc = 1;
    plat_cha_t *cha = NULL;   /* set below; the goto paths need it in scope */
    G_REP = ctx->rep;
    G_LOG = plat_report_raw(ctx->rep, "run.log");
    if (ctx->out_dir) snprintf(G_CSV_DIR, sizeof G_CSV_DIR, "%s", ctx->out_dir);

    int is_cal = strcmp(g_mode_s, "calibration") == 0;
    if (!is_cal && strcmp(g_mode_s, "readout") != 0) {
        fprintf(stderr, "--mode %s is not implemented (readout | calibration)\n",
                g_mode_s);
        goto out_ctx;
    }

    /* ---- cpus + node ----------------------------------------------------- */
    int owner_node = sev_cpu_to_node(g_owner_cpu);
    int probe_node = sev_cpu_to_node(g_probe_cpu);
    int owner_pkg  = plat_cpu_pkg(g_owner_cpu);
    int probe_pkg  = plat_cpu_pkg(g_probe_cpu);
    if (owner_node < 0 || probe_node < 0) {
        fprintf(stderr, "cannot resolve the owner/probe cpu's node\n");
        goto out_ctx;
    }
    if (owner_pkg < 0 || owner_pkg != probe_pkg) {
        fprintf(stderr, "owner cpu %d and probe cpu %d are not on the same "
                        "package — the local SF readout needs one socket\n",
                g_owner_cpu, g_probe_cpu);
        goto out_ctx;
    }
    if (owner_node != probe_node) {
        fprintf(stderr, "[warn] owner cpu %d (node %d) and probe cpu %d "
                        "(node %d) span two SNC clusters — the victims home "
                        "on one cluster only\n",
                g_owner_cpu, owner_node, g_probe_cpu, probe_node);
    }
    if (g_node < 0) g_node = owner_node;
    if (g_node != owner_node) {
        fprintf(stderr, "[warn] buffers on node %d but the owner runs on "
                        "node %d — the seed/thrash streams will cross "
                        "clusters\n", g_node, owner_node);
    }
    if (g_conductor_cpu < 0) g_conductor_cpu = plat_cpu_first_of_pkg(1 - owner_pkg);
    int socket = owner_pkg;

    /* ---- sizes ----------------------------------------------------------- */
    size_t thrash_sizes[SEV_MAX_THRASH];
    int nthrash = sev_parse_thrash_list(g_thrash_sizes, thrash_sizes, SEV_MAX_THRASH);
    if (nthrash < 0) {
        fprintf(stderr, "bad --thrash-sizes %s (want an ascending comma list "
                        "with K/M/G suffixes)\n", g_thrash_sizes);
        goto out_ctx;
    }
    for (int i = 0; i < nthrash; i++)
        if (thrash_sizes[i] < 2u * 1024 * 1024) {
            fprintf(stderr, "--thrash-sizes entry %zu B is below the 2 MiB "
                            "owner L2 — it can never evict the victims "
                            "(spec section 5 suggests 8/16/32 MiB)\n",
                    thrash_sizes[i]);
            goto out_ctx;
        }
    if (g_victims < 1 || g_victims > SEV_MAX_VICTIMS || g_reps < 1) {
        fprintf(stderr, "--victims must be 1..%d and --reps >= 1\n",
                SEV_MAX_VICTIMS);
        goto out_ctx;
    }
    plat_page_t page;
    if (!strcmp(g_page, "2M") || !strcmp(g_page, "2m"))      page = PLAT_PAGE_2M;
    else if (!strcmp(g_page, "4K") || !strcmp(g_page, "4k")) page = PLAT_PAGE_4K;
    else { fprintf(stderr, "bad --page %s (4K or 2M)\n", g_page); goto out_ctx; }

    size_t batch_b = (size_t)g_victims * SEV_STRIDE;
    size_t max_thrash = 0;
    for (int i = 0; i < nthrash; i++)
        if (thrash_sizes[i] > max_thrash) max_thrash = thrash_sizes[i];
    size_t pool_b = batch_b * SEV_NCLS * (size_t)g_reps;              /* readout */
    if (is_cal) pool_b = batch_b * (size_t)(1 + nthrash) * (size_t)g_reps;
    else        pool_b = pool_b * (size_t)nthrash;    /* one batch per thrash */

    plat_report_kv(ctx->rep, "mode_str", "%s", g_mode_s);
    plat_report_kv(ctx->rep, "label", "%s", g_label);
    plat_report_kv_int(ctx->rep, "owner_cpu", g_owner_cpu);
    plat_report_kv_int(ctx->rep, "probe_cpu", g_probe_cpu);
    plat_report_kv_int(ctx->rep, "conductor_cpu", g_conductor_cpu);
    plat_report_kv_int(ctx->rep, "socket", socket);
    plat_report_kv_int(ctx->rep, "node", g_node);
    plat_report_kv_int(ctx->rep, "victims", g_victims);
    plat_report_kv_int(ctx->rep, "reps", g_reps);
    plat_report_kv(ctx->rep, "thrash_sizes", "%s", g_thrash_sizes);
    plat_report_kv(ctx->rep, "page", "%s", plat_page_name(page));
    plat_report_kv_bool(ctx->rep, "prefetch_disabled", !g_keep_pf);
    plat_report_kv(ctx->rep, "topology",
                   "SNC (4 nodes: 0/1 pkg0, 2/3 pkg1; SMT off)");

    if (ctx->dry_run) {
        plat_report_say(ctx->rep,
            "[dry-run] re_local_sf_silent_evict mode=%s owner=cpu%d(node%d) "
            "probe=cpu%d(node%d) conductor=cpu%d socket=%d node=%d page=%s\n"
            "[dry-run] victims=%d (one per 4 KiB, line (i&63) of page i) "
            "reps=%d thrash_sizes=%s\n"
            "[dry-run] victim pool %.0f MiB (%s batches) + thrash %.0f MiB "
            "on node %d\n"
            "[dry-run] %s: %s\n",
            g_mode_s, g_owner_cpu, owner_node, g_probe_cpu, probe_node,
            g_conductor_cpu, socket, g_node, plat_page_name(page),
            g_victims, g_reps, g_thrash_sizes,
            (double)pool_b / 1048576.0, is_cal ? "hT + sT-arm" : "uT/hT/sT/cL",
            (double)max_thrash / 1048576.0, g_node, g_mode_s,
            is_cal ? "owner rereads its victims after seed(+thrash); no PMON"
                   : "PMON window over the probe reads only: "
                     "LLC_LOOKUP.SF_E, LLC_LOOKUP.SF_S, SF_EVICTION, "
                     "LLC_VICTIMS");
        return exp_finish(ctx);
    }

    if (numa_available() < 0) { fprintf(stderr, "libnuma unavailable\n"); goto out_ctx; }

    /* ---- conductor + workers ---------------------------------------------- */
    plat_cpu_freq_pin(g_conductor_cpu);
    plat_cpu_freq_pin(g_owner_cpu);
    if (!is_cal) plat_cpu_freq_pin(g_probe_cpu);
    if (plat_cpu_pin(g_conductor_cpu) != 0)
        fprintf(stderr, "[warn] could not pin the conductor to cpu %d\n",
                g_conductor_cpu);
    if (!g_keep_pf) {
        g_pf_owner = plat_cpu_prefetch_disable(g_owner_cpu);
        if (!is_cal) g_pf_probe = plat_cpu_prefetch_disable(g_probe_cpu);
    }
    signal(SIGINT, sev_sig);
    signal(SIGTERM, sev_sig);

    sev_worker_t *Wown   = aligned_alloc(64, sizeof *Wown);
    sev_worker_t *Wprobe = aligned_alloc(64, sizeof *Wprobe);
    if (!Wown || !Wprobe) { fprintf(stderr, "worker alloc failed\n"); goto out_free; }
    memset(Wown, 0, sizeof *Wown);
    memset(Wprobe, 0, sizeof *Wprobe);
    Wown->cpu   = g_owner_cpu;
    Wown->role  = SEV_ROLE_OWNER;
    Wown->seq   = &g_seq_owner;
    Wprobe->cpu = g_probe_cpu;
    Wprobe->role = SEV_ROLE_PROBE;
    Wprobe->seq  = &g_seq_probe;

    plat_buf_t pool = {0}, thrash = {0}, refs_own = {0}, refs_prb = {0};
    plat_buf_t ticks_own = {0}, ticks_prb = {0};
    if (plat_buf_alloc(&pool, pool_b, g_node, page) != 0) {
        fprintf(stderr, "victim pool alloc failed (%.0f MiB on node %d) — "
                        "reserve 2 MiB hugepages first\n",
                (double)pool_b / 1048576.0, g_node);
        goto out_free;
    }
    if (plat_buf_alloc(&thrash, max_thrash, g_node, page) != 0) {
        fprintf(stderr, "thrash alloc failed\n");
        goto out_free;
    }
    if (plat_buf_alloc(&refs_own, SEV_REF_LINES * SEV_REF_STRIDE, g_node, page) != 0) goto out_free;
    if (!is_cal && plat_buf_alloc(&refs_prb, SEV_REF_LINES * SEV_REF_STRIDE, g_node, page) != 0) goto out_free;
    /* The ticks arrays live on the WORKER's node: the timed loop writes
     * straight into them, so no per-sample cross-socket traffic (the
     * re_local_sf_capacity staged-memory finding). The conductor only ever
     * reads the folded one-line summary. */
    if (plat_buf_alloc(&ticks_own, SEV_MAX_VICTIMS * sizeof(uint64_t), g_node, PLAT_PAGE_4K) != 0) goto out_free;
    if (!is_cal && plat_buf_alloc(&ticks_prb, SEV_MAX_VICTIMS * sizeof(uint64_t), g_node, PLAT_PAGE_4K) != 0) goto out_free;
    Wown->refbase   = (uint8_t *)refs_own.base;
    Wown->ticks     = (uint64_t *)ticks_own.base;
    Wprobe->refbase = (uint8_t *)refs_prb.base;
    Wprobe->ticks   = (uint64_t *)ticks_prb.base;

    /* Non-temporal fault-in only (see sev_nt_touch): the buffers must never
     * hold M copies in the conductor's private caches, or the uT baseline
     * reads a stale-entry signal instead of a clean SF miss. */
    sev_nt_touch(pool.base, pool_b);
    sev_nt_touch(thrash.base, max_thrash);

    /* ---- PMON (readout only) ---------------------------------------------- */
    if (!is_cal) {
        cha = plat_cha_open(2);
        if (!cha) {
            fprintf(stderr, "plat_cha_open failed (root? msr module? "
                            "sudo modprobe msr)\n");
            goto out_free;
        }
        g_cha_sig = cha;
        const plat_cha_evt_t *evts = EV_SILENT;
        if (!strcmp(g_pmon_set, "snoop-decomp")) evts = EV_SNOOP_DECOMP;
        else if (strcmp(g_pmon_set, "standard") != 0) {
            fprintf(stderr, "--pmon-set %s is not implemented "
                            "(standard | snoop-decomp)\n", g_pmon_set);
            goto out_free;
        }
        int nactive = plat_cha_program(cha, evts, 4);
        plat_report_kv_int(ctx->rep, "n_active_cha_total", nactive);
        plat_report_kv_int(ctx->rep, "n_active_cha_s0", plat_cha_nactive(cha, 0));
        plat_report_kv_int(ctx->rep, "n_active_cha_s1", plat_cha_nactive(cha, 1));
        G_CHA_NACT = plat_cha_active_list(cha, socket, G_CHA_LIST, PLAT_CHA_MAX);
        if (G_CHA_NACT < 1) {
            fprintf(stderr, "no active CHAs on socket %d\n", socket);
            goto out_free;
        }
    }

    /* ---- CSV ---------------------------------------------------------------- */
    if (is_cal) {
        G_CAL_CSV = sev_csv_open("calibration.csv");
        if (G_CAL_CSV)
            fprintf(G_CAL_CSV,
                    "class,thrash_mib,rep,n_lines,owner_reread_p50_ns,"
                    "owner_reread_p90_ns,owner_drop_pct,hot_ns,llc_ns,cold_ns\n");
    } else {
        G_PROBE_CSV = sev_csv_open("probe.csv");
        if (G_PROBE_CSV)
            fprintf(G_PROBE_CSV,
                    "class,thrash_mib,rep,n_lines,lat_p50_ns,lat_p90_ns,"
                    "drop_pct,sf_e,snoop_sent,sf_eviction,llc_victims,"
                    "hot_ns,llc_ns,cold_ns\n");
        G_CHA_CSV = sev_csv_open("silent_evict_cha.csv");
        if (G_CHA_CSV)
            fprintf(G_CHA_CSV, "class,thrash_mib,rep,cha,event,delta\n");
    }

    sev_say("re_local_sf_silent_evict mode=%s label=%s\n"
            "  owner=cpu%d(node%d) probe=cpu%d(node%d) conductor=cpu%d "
            "socket=%d node=%d page=%s\n"
            "  victims=%d reps=%d thrash_sizes=%s pool=%.0f MiB\n",
            g_mode_s, g_label,
            g_owner_cpu, owner_node, g_probe_cpu, probe_node, g_conductor_cpu,
            socket, g_node, plat_page_name(page),
            g_victims, g_reps, g_thrash_sizes, (double)pool_b / 1048576.0);
    if (!g_keep_pf)
        sev_say("  prefetch MSRs: owner=%lld probe=%lld (-1 = disable FAILED, "
                "prefetchers may fake SF_E hits)\n",
                g_pf_owner, g_pf_probe);
    if (is_cal)
        sev_pt("info mode=calibration node=%d owner_cpu=%d probe_cpu=%d "
               "victims=%d reps=%d thrash_sizes=%s",
               g_node, g_owner_cpu, g_probe_cpu, g_victims, g_reps,
               g_thrash_sizes);
    else
        sev_pt("info mode=readout node=%d owner_cpu=%d probe_cpu=%d "
               "socket=%d victims=%d reps=%d thrash_sizes=%s "
               "n_active_cha=%d",
               g_node, g_owner_cpu, g_probe_cpu, socket, g_victims, g_reps,
               g_thrash_sizes, G_CHA_NACT);

    /* ---- threads ------------------------------------------------------------ */
    pthread_t th_own, th_prb;
    if (pthread_create(&th_own, NULL, sev_worker_main, Wown) != 0) {
        fprintf(stderr, "owner thread create failed\n");
        goto out_join;
    }
    if (!is_cal && pthread_create(&th_prb, NULL, sev_worker_main, Wprobe) != 0) {
        fprintf(stderr, "probe thread create failed\n");
        pthread_join(th_own, NULL);
        goto out_free;
    }

    if (is_cal)
        rc = run_calibration(Wown, (uint8_t *)pool.base, batch_b,
                             (uint8_t *)thrash.base, g_victims, g_reps,
                             thrash_sizes, nthrash);
    else
        rc = run_readout(Wown, Wprobe, (uint8_t *)pool.base, batch_b,
                         (uint8_t *)thrash.base, g_victims, g_reps,
                         thrash_sizes, nthrash, cha, socket);

out_join:
    if (Wown && Wown->seq) {
        g_cmd = (int)SEV_CMD_STOP;
        __sync_synchronize();
        g_seq_owner++;
        pthread_join(th_own, NULL);
    }
    if (!is_cal && Wprobe && Wprobe->seq) {
        g_cmd = (int)SEV_CMD_STOP;
        __sync_synchronize();
        g_seq_probe++;
        pthread_join(th_prb, NULL);
    }
    {
        int down = 0;
        sev_say("  bracket floors: owner %.0f ns probe %.0f ns",
                (double)host_tsc_to_ns(Wown->floor_ticks),
                is_cal ? 0.0 : (double)host_tsc_to_ns(Wprobe->floor_ticks));
        if (host_tsc_to_ns(Wown->floor_ticks) > 44) down++;
        if (!is_cal && host_tsc_to_ns(Wprobe->floor_ticks) > 44) down++;
        sev_say("; %d worker(s) above the 44 ns downclock line\n", down);
        if (is_cal)
            sev_say("  verdict: run `--mode readout`, then "
                    "python3 python/re/analyze_local_sf_silent_evict.py "
                    "<RUN> — the analyzer owns the calibration gate.\n");
    }

out_free:
    if (cha) plat_cha_close(cha);   /* restores the uncore AND unfreezes PMON */
    if (!g_keep_pf) {
        if (g_pf_owner >= 0) plat_cpu_prefetch_restore(g_owner_cpu, g_pf_owner);
        if (g_pf_probe >= 0) plat_cpu_prefetch_restore(g_probe_cpu, g_pf_probe);
    }
    free(Wown);
    free(Wprobe);
    plat_buf_free(&pool);
    plat_buf_free(&thrash);
    plat_buf_free(&refs_own);
    plat_buf_free(&refs_prb);
    plat_buf_free(&ticks_own);
    plat_buf_free(&ticks_prb);
out_ctx:
    return exp_finish(ctx) || rc;
}
