/**
 * File: src/experiments/latency_breakdown/tor_residency_probe.c
 * Author: Peichen Guo (harness scaffolded with Claude)
 * Email: pguo36@wisc.edu
 * Description:
 *   Hardware cut at the CHA boundary for the latency-component breakdown
 *   (doc/opened_issues/latency_breakdown.md §5 P3).
 *
 *   A demand read occupies the home/requester CHA's TOR (Table of
 *   Requests) from arrival until completion. Mean TOR residency via
 *   Little's law — TOR_OCCUPANCY ÷ TOR_INSERTS × uncore period — is
 *   Intel's own AVG_DEMAND_RD_MISS_*_LATENCY metric (uncore guide Table
 *   2-77, ref #639667). Pairing it with the same TSC bracket the latency
 *   sweep uses gives two equations per corner instead of one:
 *
 *     end_to_end − R_req  =  T_floor + core L1/L2 miss + mesh transit
 *     R_req − R_home      ≈  requester-CHA pipeline + UPI round trip
 *
 *   Cases:
 *     local  — line on the pinned CPU's socket. Requester CHA == home
 *              CHA; filter IA_MISS_DRD_LOCAL. Residency ≈ T_home +
 *              T_mem(local). Validates the encoding against the known
 *              r_dram_local anchor (≈115 ns e2e, ≈60–70 ns residency).
 *     remote — line on the other socket. Requester socket counts
 *              IA_MISS_DRD_REMOTE (IRQ entry: full wait incl. UPI+home);
 *              home socket counts RRQ entries (requests arriving over
 *              UPI), opcode-matched to RdData (--home-filter).
 *
 *   Method (oq3 conventions): per-CHA PMON readout on both sockets, the
 *   global-freeze shutter open only around the WORK / IDLE windows,
 *   4-pass WORK−IDLE, mean[min,max]. The hot CHA (the PA's owner) is
 *   found per socket by the filtered-inserts delta. CLOCKTICKS in the
 *   same window self-calibrates the uncore period. A flush-only control
 *   window (CLFlush is IDI 0x118, not DRd 0x102) proves the opcode
 *   filter excludes the cleanup op: filtered inserts ≈ 0.
 *
 *   TOR_OCCUPANCY is counter-0-only (Table 2-76) — slot order matters.
 *   No FPGA needed. Needs root (the per-cpu msr device). Unfreezes PMON
 *   on exit (the MSR 0x2ff0 gotcha).
 *
 *   Usage:
 *     sudo bin/tor_residency_probe [--case local|remote|all] [--cpu N]
 *          [--node-local N] [--node-remote N] [--k 20000] [--passes 4]
 *          [--home-filter rddata|rddatamig|all] [--csv P]
 */

#include <errno.h>
#include <immintrin.h>
#include <numa.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

#include "platform/plat_ops.h"
#include "platform/plat_timer.h"
#include "platform/plat_msr.h"
#include "platform/plat_cpu.h"
#include "platform/plat_stats.h"

#define LINE_SIZE   64u
#define PAGE_SIZE   4096u
#define MAX_SOCKETS 2
#define NUM_SLOTS   4
#define MAX_PASSES  16

/* slots: occupancy MUST be ctr0 */
enum { SLOT_OCC = 0, SLOT_INS, SLOT_CLK, SLOT_IA_ALL };

typedef struct { uint64_t c[MAX_SOCKETS][NUM_CHA][NUM_SLOTS]; } snap_t;
typedef int64_t deltas_t[MAX_SOCKETS][NUM_CHA][NUM_SLOTS];

static int g_fd[MAX_SOCKETS] = { -1, -1 };
static int g_nsock = 0;
static int g_cha_active[MAX_SOCKETS][NUM_CHA];

/* Topology comes from plat_cpu (plat_cpu_pkg / plat_cpu_first_of_pkg).
 *
 * WHY THE CHA PMON BLOCK BELOW IS STILL LOCAL. Everything else in this file
 * moved to L0, but plat_pmon_cha programs ONE event set across ALL open
 * sockets, and the `remote` case needs two DIFFERENT event sets counting in
 * the SAME window: the requester socket on TOR_INSERTS/OCCUPANCY with
 * IA_MISS_DRD_REMOTE (IRQ entries), the home socket on the RRQ filter
 * (requests arriving over UPI). A CHA box has only 4 counters and this probe
 * already uses all 4, so the two filters cannot be merged into one program.
 * Forcing plat_cha_program here would silently reprogram the home socket with
 * the requester's filter and turn R_home into a number that means nothing —
 * so the copy stays until L0 grows a per-socket program call.
 * NOTE the consequence: plat_cha_delta()'s 48-bit mask + negative clamp is NOT
 * applied here: delta_set() below carries a hand-written copy of the 48-bit
 * mask and the negative clamp, so a glitched read-back cannot poison a pass.
 * That duplication is deliberate and is the price of the constraint above. */

/* ------ freeze shutter --------------------------------------------- */

static void shutter_open(void)
{
    for (int s = 0; s < g_nsock; s++)
        write_msr(g_fd[s], PMON_GBL_CTL_FRZ_ALL_ADDR, 0);
}

static void shutter_close(void)
{
    for (int s = 0; s < g_nsock; s++)
        write_msr(g_fd[s], PMON_GBL_CTL_FRZ_ALL_ADDR,
                  PMON_GBL_CTL_FRZ_ALL_MASK);
}

/* ------ per-CHA PMON ------------------------------------------------ */

/* Program every CHA of one socket: ctr0/ctr1 = TOR_OCCUPANCY/TOR_INSERTS
 * with the given (um, xtra) filter, ctr2 = CLOCKTICKS, ctr3 =
 * TOR_INSERTS.IA (unfiltered sanity). Leaves the socket FROZEN. */
static int program_socket(int fd, int sock, uint8_t um, uint64_t xtra)
{
    int active = 0;
    pmon_freeze_all(fd, 1);
    for (int i = 0; i < NUM_CHA; i++) {
        uint32_t base = CHA_PMON_MSR_ADDR_BASE + (uint32_t)i * CHA_PMON_MSR_STRIDE;
        pmon_reset_controls(fd, base + CHA_UNIT_CTRL_OFFSET);
        pmon_reset_counters(fd, base + CHA_UNIT_CTRL_OFFSET);
        struct { uint8_t ev, um; uint64_t xtra; } slot[NUM_SLOTS] = {
            [SLOT_OCC]    = { CHA_EV_TOR_OCCUPANCY, um, xtra },
            [SLOT_INS]    = { CHA_EV_TOR_INSERTS,   um, xtra },
            [SLOT_CLK]    = { CHA_EV_CLOCKTICKS,    0,  0    },
            [SLOT_IA_ALL] = { CHA_EV_TOR_INSERTS, TOR_UMASK_IA, TOR_XTRA_IA },
        };
        for (int e = 0; e < NUM_SLOTS; e++) {
            uint64_t ctl = 0;
            ctl |= ((uint64_t)slot[e].ev << PMON_CTL_EV_SEL_SHIFT)
                   & PMON_CTL_EV_SEL_MASK;
            ctl |= ((uint64_t)slot[e].um << PMON_CTL_UMASK_SHIFT)
                   & PMON_CTL_UMASK_MASK;
            ctl |= slot[e].xtra << TOR_XTRA_SHIFT;
            ctl |= PMON_CTL_RST_MASK;
            write_msr(fd, base + CHA_CTRL_OFFSET + (uint32_t)e, ctl);
        }
        g_cha_active[sock][i] = (read_msr(fd, base + CHA_CTRL_OFFSET) != 0);
        if (g_cha_active[sock][i]) active++;
    }
    return active;
}

static void snap(snap_t *s)
{
    for (int k = 0; k < g_nsock; k++)
        for (int i = 0; i < NUM_CHA; i++) {
            if (!g_cha_active[k][i]) continue;
            uint32_t base = CHA_PMON_MSR_ADDR_BASE
                          + (uint32_t)i * CHA_PMON_MSR_STRIDE;
            for (int e = 0; e < NUM_SLOTS; e++)
                s->c[k][i][e] = read_msr(g_fd[k],
                                         base + CHA_CTR_OFFSET + (uint32_t)e);
        }
}

/* The same masking rule plat_cha_delta() applies, done by hand here because
 * this probe cannot use plat_pmon_cha (see the note at the top of the file).
 * CHA counter read-backs glitch with bit-55 garbage on this part, so mask to
 * 48 bits; a still-negative difference is a wrapped or glitched read rather
 * than negative work, so clamp to 0 instead of letting one astronomical value
 * poison the whole pass. */
#define CHA_CTR_MASK_48 0x0000FFFFFFFFFFFFULL

static void delta_set(deltas_t d, const snap_t *a, const snap_t *b)
{
    for (int k = 0; k < g_nsock; k++)
        for (int i = 0; i < NUM_CHA; i++)
            for (int e = 0; e < NUM_SLOTS; e++) {
                uint64_t va = a->c[k][i][e] & CHA_CTR_MASK_48;
                uint64_t vb = b->c[k][i][e] & CHA_CTR_MASK_48;
                d[k][i][e] = (vb >= va) ? (int64_t)(vb - va) : 0;
            }
}

/* hottest CHA on @sock by filtered inserts */
static int hot_cha(const deltas_t d, int sock)
{
    int best = -1; int64_t bv = 0;
    for (int i = 0; i < NUM_CHA; i++) {
        if (!g_cha_active[sock][i]) continue;
        if (best < 0 || d[sock][i][SLOT_INS] > bv) {
            best = i; bv = d[sock][i][SLOT_INS];
        }
    }
    return best;
}

/* ------ workload windows -------------------------------------------- */

/* p25/p50/p75 come from plat_stats (the repo's ONE nearest-rank definition).
 * This comparator survives for a single figure plat_stats cannot express: the
 * p99 tail, for which there is no arbitrary-quantile entry point taking
 * uint64_t samples. Do not grow it back into a private statistics kit. */
static int cmp_u64(const void *a, const void *b)
{
    uint64_t x = *(const uint64_t *)a, y = *(const uint64_t *)b;
    return (x > y) - (x < y);
}

/* K × (timed load; CLFLUSH; MFENCE) on one line — the same bracket the
 * latency sweep / latency_refs use, so e2e is directly comparable.
 * Returns wall ns; per-load ticks land in @lat (caller sorts later,
 * outside the shutter window). */
static double work_window(volatile uint64_t *va, int k, uint64_t *lat)
{
    host_op_result_t r;
    uint64_t t0 = host_tsc_begin();
    for (int i = 0; i < k; i++) {
        host_load_cacheable(va, &r);
        lat[i] = r.latency_ticks;
        _mm_clflush((void *)va);
        _mm_mfence();
    }
    return (double)host_tsc_to_ns(host_tsc_end(t0));
}

/* K × (full-line non-temporal store burst; SFENCE) — the write twin of
 * work_window. Each full 64 B NT-store burst is a WCiLF (streaming store,
 * full) the CHA drives to memory as a NonSnpWr. Cycling DISTINCT lines
 * (@base is a whole page) avoids same-address write-after-write recovery
 * (tWR) serialization that inflates a single-line loop. @sync: SFENCE per
 * store (one outstanding at a time, comparable to the read) vs SFENCE once
 * at the end (posted / pipelined). lat[i] = core-visible store latency;
 * the CHA residency is the occ/ins number, not this. */
static double work_window_write(volatile uint64_t *base, int k, uint64_t *lat, int sync)
{
    const int NL = PAGE_SIZE / LINE_SIZE;   /* 64 distinct lines in the page */
    uint64_t t0 = host_tsc_begin();
    for (int i = 0; i < k; i++) {
        long long *p = (long long *)((char *)base + (size_t)(i % NL) * LINE_SIZE);
        uint64_t s0 = host_tsc_begin();
        for (int j = 0; j < 8; j++)
            _mm_stream_si64(p + j, (long long)(0xD00D0000ull + (unsigned)i));
        if (sync) _mm_sfence();
        lat[i] = host_tsc_end(s0);
    }
    if (!sync) _mm_sfence();
    return (double)host_tsc_to_ns(host_tsc_end(t0));
}

/* K × (re-load the line [+store if @dirty]; timed CLFLUSH; MFENCE).
 * The E-vs-M differential the write question needs: a CLFLUSH of a clean
 * E line = snoop-inv only (no memory write); of a dirty M line = snoop +
 * data pull + MEMORY WRITE + ack. MFENCE architecturally waits for the
 * CLFLUSH to complete, so the timed section is the one place a CORE
 * synchronously waits for a DRAM write. lat[i] = clflush+mfence only;
 * the reload (and store) sit outside the timed bracket. */
static double work_window_clflush(volatile uint64_t *va, int k, uint64_t *lat,
                                  int dirty)
{
    host_op_result_t r;
    uint64_t t0 = host_tsc_begin();
    for (int i = 0; i < k; i++) {
        host_load_cacheable(va, &r);              /* line -> E (read-alloc) */
        if (dirty) *va = 0xBEEF0000ull + (unsigned)i;   /* E -> M */
        _mm_mfence();
        uint64_t s0 = host_tsc_begin();
        _mm_clflush((void *)va);
        _mm_mfence();
        lat[i] = host_tsc_end(s0);
    }
    return (double)host_tsc_to_ns(host_tsc_end(t0));
}

/* Sweep-read a buffer sized between L2 and LLC: after warm-up every read
 * misses L1/L2 but HITS the LLC, so it reaches the home CHA yet takes no
 * DRAM access. Filter IA_HIT_DRD (0xC817FD) -> the pure lookup/forward
 * residency (home overhead without memory). lat zeroed (e2e N/A). */
static double work_window_llchit(volatile char *buf, size_t nl, int sweeps,
                                 int k, uint64_t *lat)
{
    for (int i = 0; i < k; i++) lat[i] = 0;
    host_op_result_t r;
    uint64_t t0 = host_tsc_begin();
    for (int s = 0; s < sweeps; s++)
        for (size_t l = 0; l < nl; l++)
            host_load_cacheable((volatile uint64_t *)(buf + l * LINE_SIZE), &r);
    return (double)host_tsc_to_ns(host_tsc_end(t0));
}

/* Sweep regular stores over a >>LLC buffer: fresh stores RFO+dirty each
 * line, and older dirty lines evict as WbMtoI writebacks to memory —
 * POSTED (the core never waits for them). Filter WbMtoI (IDI 0x184) to
 * catch the writeback's CHA TOR entry. @nl lines swept @sweeps times.
 * lat is zeroed (per-op e2e is N/A for a sweep). */
static double work_window_evict(volatile char *buf, size_t nl, int sweeps,
                                int k, uint64_t *lat)
{
    for (int i = 0; i < k; i++) lat[i] = 0;
    uint64_t t0 = host_tsc_begin();
    for (int s = 0; s < sweeps; s++)
        for (size_t l = 0; l < nl; l++)
            *(volatile uint64_t *)(buf + l * LINE_SIZE) = 0xD117D00Dull + l + (unsigned)s;
    _mm_mfence();
    return (double)host_tsc_to_ns(host_tsc_end(t0));
}

/* Busy-idle for ~@ns on a private scratch line: keeps the core at the
 * same P-state but generates zero LLC-missing reads — the WORK−IDLE
 * subtraction removes ambient traffic hitting the same CHA. */
static double idle_window(double ns)
{
    static volatile uint64_t scratch[8] __attribute__((aligned(64)));
    host_op_result_t r;
    uint64_t t0 = host_tsc_begin();
    double el;
    do {
        for (int i = 0; i < 64; i++) host_load_cacheable(scratch, &r);
        el = (double)host_tsc_to_ns(host_tsc_end(t0));
    } while (el < ns);
    return el;
}

/* K × (CLFLUSH; MFENCE), no load: the DRd-filtered slots must stay ~0. */
static void flush_window(volatile uint64_t *va, int k)
{
    for (int i = 0; i < k; i++) {
        _mm_clflush((void *)va);
        _mm_mfence();
    }
}

/* ------ stats -------------------------------------------------------- */

typedef struct { double sum, min, max; int n; } stat_t;
static void stat_add(stat_t *s, double v)
{
    if (!s->n || v < s->min) s->min = v;
    if (!s->n || v > s->max) s->max = v;
    s->sum += v; s->n++;
}
static void stat_print(const char *name, const stat_t *s)
{
    if (!s->n) return;
    printf("  %-14s mean %8.1f ns  [%.1f, %.1f]  (%d passes)\n",
           name, s->sum / s->n, s->min, s->max, s->n);
}

/* ------ one case ------------------------------------------------------ */

typedef struct {
    const char *name;
    int   req_sock, home_sock;        /* home_sock == req_sock for local */
    uint8_t  req_um;   uint64_t req_xtra;
    uint8_t  home_um;  uint64_t home_xtra;   /* ignored when local */
    const char *req_fname, *home_fname;
    int is_write;      /* drive NT stores instead of loads (CHA write residency) */
    int write_sync;    /* SFENCE per store (1) vs once at end / posted (0) */
    int is_evict;      /* sweep-store a >>LLC buffer -> posted WbMtoI writebacks */
    int is_llchit;     /* sweep-read an L2<buf<LLC buffer -> LLC-hit lookup only */
    int is_clf;        /* timed CLFLUSH loop (E-vs-M memory-write differential) */
    int clf_dirty;     /* 0 = clean E line (no mem write), 1 = dirty M line */
    volatile char *evict_buf; size_t evict_nl; int evict_sweeps;
} case_cfg_t;

static int run_case(const case_cfg_t *c, volatile uint64_t *va, int cpu,
                    int k, int passes, FILE *csv)
{
    printf("\n[case %s] req=S%d filter=%s", c->name, c->req_sock, c->req_fname);
    if (c->home_sock != c->req_sock)
        printf("  home=S%d filter=%s", c->home_sock, c->home_fname);
    printf("\n");

    for (int s = 0; s < g_nsock; s++) {
        uint8_t  um   = (s == c->home_sock && c->home_sock != c->req_sock)
                        ? c->home_um : c->req_um;
        uint64_t xtra = (s == c->home_sock && c->home_sock != c->req_sock)
                        ? c->home_xtra : c->req_xtra;
        program_socket(g_fd[s], s, um, xtra);
    }

    uint64_t *lat = malloc((size_t)k * sizeof *lat);
    if (!lat) { fprintf(stderr, "lat alloc failed\n"); return -1; }

    /* Pin only here; the P-state ramp is per-pass below, immediately before
     * each WORK/IDLE window, which is where it has to be fresh. */
    if (plat_cpu_pin(cpu) != 0)
        fprintf(stderr, "[warn] pin cpu %d failed\n", cpu);

    /* prime: fault the line, leave it flushed */
    *va = 0xA5A5A5A5ull;
    _mm_clflush((void *)va); _mm_mfence();

    stat_t st_e2e = {0}, st_rreq = {0}, st_rhome = {0},
           st_front = {0}, st_gap = {0};
    int hot_req = -1, hot_home = -1;

    for (int p = 0; p < passes; p++) {
        snap_t a, b;
        deltas_t dw, di;

        (void)plat_cpu_ramp();
        snap(&a);
        shutter_open();
        double wall_w =
            c->is_clf    ? work_window_clflush(va, k, lat, c->clf_dirty)
          : c->is_llchit ? work_window_llchit(c->evict_buf, c->evict_nl,
                                              c->evict_sweeps, k, lat)
          : c->is_evict ? work_window_evict(c->evict_buf, c->evict_nl,
                                            c->evict_sweeps, k, lat)
          : c->is_write ? work_window_write(va, k, lat, c->write_sync)
          :               work_window(va, k, lat);
        shutter_close();
        snap(&b);
        delta_set(dw, &a, &b);

        (void)plat_cpu_ramp();
        snap(&a);
        shutter_open();
        double wall_i = idle_window(wall_w);
        shutter_close();
        snap(&b);
        delta_set(di, &a, &b);
        (void)wall_i;

        plat_dist_t d;
        plat_dist_u64(lat, (size_t)k, &d);
        double e2e = (double)host_tsc_to_ns((uint64_t)d.p50);
        /* R from Little's law is a MEAN — difference it against the e2e
         * mean, not the median (breakdown doc §4.3). p99 shows the tail. */
        uint64_t sum = 0;
        for (int i = 0; i < k; i++) sum += lat[i];
        double e2e_mean = (double)host_tsc_to_ns(sum) / k;
        /* p99 only: see cmp_u64's comment. lat is dead after this pass, so
         * sorting it in place is safe. */
        qsort(lat, (size_t)k, sizeof *lat, cmp_u64);
        double e2e_p99  = (double)host_tsc_to_ns(lat[(int)((int64_t)k*99/100)]);

        hot_req = hot_cha(dw, c->req_sock);
        double r_req = -1, r_home = -1;
        printf("[pass %d] work=%.2f ms  e2e median=%.1f mean=%.1f p99=%.1f ns\n",
               p + 1, wall_w / 1e6, e2e, e2e_mean, e2e_p99);

        struct { int sock, cha; const char *role; double *out; } side[2] = {
            { c->req_sock, hot_req, "req", &r_req },
            { c->home_sock, -1, "home", &r_home },
        };
        int nside = (c->home_sock != c->req_sock) ? 2 : 1;
        if (nside == 2) side[1].cha = hot_home = hot_cha(dw, c->home_sock);

        for (int j = 0; j < nside; j++) {
            int sk = side[j].sock, ch = side[j].cha;
            if (ch < 0) continue;
            int64_t ins = dw[sk][ch][SLOT_INS] - di[sk][ch][SLOT_INS];
            int64_t occ = dw[sk][ch][SLOT_OCC] - di[sk][ch][SLOT_OCC];
            int64_t clk = dw[sk][ch][SLOT_CLK];
            double period = clk > 0 ? wall_w / (double)clk : 0;
            double res = (ins > 0 && period > 0)
                         ? (double)occ / (double)ins * period : -1;
            *side[j].out = res;
            printf("  %-4s S%d cha%02d: ins=%ld (idle %ld, ia_all %ld) "
                   "occ=%ld uncore_clk=%.0f MHz -> R=%.1f ns%s\n",
                   side[j].role, sk, ch, (long)ins,
                   (long)di[sk][ch][SLOT_INS], (long)dw[sk][ch][SLOT_IA_ALL],
                   (long)occ, period > 0 ? 1e3 / period : 0, res,
                   (ins < k / 2 || ins > 2 * k)
                       ? "  [WARN ins != K: filter/encoding suspect]" : "");
            if (csv)
                fprintf(csv, "%s,%d,%s,%d,%d,%ld,%ld,%ld,%ld,%.0f,%.1f,%.1f,%.1f\n",
                        c->name, p + 1, side[j].role, sk, ch, (long)ins,
                        (long)di[sk][ch][SLOT_INS], (long)occ, (long)clk,
                        wall_w, res, e2e, e2e_mean);
        }

        /* socket-wide aggregate (Σ over active CHAs, WORK−IDLE): the robust
         * estimator when the workload spreads over many home CHAs (llchit /
         * wbevict sweeps) — per-CHA counts there are small and ambient-
         * sensitive. Little's law holds per CHA, so it holds on the sum. */
        {
            int64_t ains = 0, aocc = 0, aclk = 0; int ncha = 0;
            for (int i = 0; i < NUM_CHA; i++) {
                if (!g_cha_active[c->req_sock][i]) continue;
                ains += dw[c->req_sock][i][SLOT_INS] - di[c->req_sock][i][SLOT_INS];
                aocc += dw[c->req_sock][i][SLOT_OCC] - di[c->req_sock][i][SLOT_OCC];
                aclk += dw[c->req_sock][i][SLOT_CLK]; ncha++;
            }
            double aperiod = (ncha && aclk > 0) ? wall_w / ((double)aclk / ncha) : 0;
            double r_agg = (ains > 0 && aperiod > 0)
                           ? (double)aocc / (double)ains * aperiod : -1;
            printf("  agg  S%d %2dchas: ins=%ld occ=%ld -> R=%.1f ns\n",
                   c->req_sock, ncha, (long)ains, (long)aocc, r_agg);
        }

        stat_add(&st_e2e, e2e);
        if (r_req >= 0) { stat_add(&st_rreq, r_req);
                          stat_add(&st_front, e2e_mean - r_req); }
        if (nside == 2 && r_home >= 0) {
            stat_add(&st_rhome, r_home);
            if (r_req >= 0) stat_add(&st_gap, r_req - r_home);
        }
    }

    printf("[case %s summary]\n", c->name);
    stat_print("e2e_median", &st_e2e);
    stat_print("R_req", &st_rreq);
    stat_print("e2e_mean-R_req", &st_front);
    if (c->home_sock != c->req_sock) {
        stat_print("R_home", &st_rhome);
        stat_print("R_req-R_home", &st_gap);
    }

    /* flush-only control at the hot CHA: DRd filter must not see CLFlush
     * (meaningless when the case's own filter IS CLFlush — skip). */
    if (hot_req >= 0 && !c->is_clf) {
        snap_t a, b; deltas_t d;
        int kf = k / 10 > 0 ? k / 10 : 1;
        snap(&a);
        shutter_open();
        flush_window(va, kf);
        shutter_close();
        snap(&b);
        delta_set(d, &a, &b);
        int64_t ins = d[c->req_sock][hot_req][SLOT_INS];
        printf("[flush control] %d flushes -> filtered ins=%ld at S%d cha%02d "
               "(expect ~0) %s\n", kf, (long)ins, c->req_sock, hot_req,
               ins < kf / 10 ? "PASS" : "FAIL: filter leaks non-DRd opcodes");
        if (c->home_sock != c->req_sock && hot_home >= 0) {
            int64_t insh = d[c->home_sock][hot_home][SLOT_INS];
            printf("[flush control] home-side filtered ins=%ld at S%d cha%02d "
                   "(expect ~0) %s\n", (long)insh, c->home_sock, hot_home,
                   insh < kf / 10 ? "PASS" : "FAIL");
        }
    }

    free(lat);
    return 0;
}

/* ------ main ----------------------------------------------------------- */

static void usage(const char *a0)
{
    fprintf(stderr,
        "Usage: sudo %s [--case local|remote|write|wbevict|llchit|clflush|all] [--cpu N]\n"
        "            [--node-local N] [--node-remote N] [--k N] [--passes N]\n"
        "            [--home-filter rddata|rddatamig|all]\n"
        "            [--write-op wcilf|itom|wbmtoi|nonsnpwr|wbmtoi_wbq|allia] [--csv PATH]\n"
        "  defaults: case=all cpu=1 k=20000 passes=4 home-filter=rddata write-op=wcilf\n"
        "  write case = CHA->memory write residency (NT-store workload, IA WCiLF filter);\n"
        "  if write ins != K, retry --write-op itom, then allia (sanity), then nonsnpwr (WBQ)\n",
        a0);
}

int main(int argc, char **argv)
{
    const char *mode = "all", *csv_path = NULL, *home_filter = "rddata";
    const char *write_op = "wcilf";
    int cpu = 1, node_local = -1, node_remote = -1, k = 20000, passes = 4;
    int write_sync = 0;   /* posted (SFENCE at end) by default */

    for (int i = 1; i < argc; i++) {
        if      (!strcmp(argv[i], "--case")        && i+1 < argc) mode = argv[++i];
        else if (!strcmp(argv[i], "--cpu")         && i+1 < argc) cpu = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--node-local")  && i+1 < argc) node_local = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--node-remote") && i+1 < argc) node_remote = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--k")           && i+1 < argc) k = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--passes")      && i+1 < argc) passes = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--home-filter") && i+1 < argc) home_filter = argv[++i];
        else if (!strcmp(argv[i], "--write-op")    && i+1 < argc) write_op = argv[++i];
        else if (!strcmp(argv[i], "--write-sync"))                write_sync = 1;
        else if (!strcmp(argv[i], "--csv")         && i+1 < argc) csv_path = argv[++i];
        else { usage(argv[0]); return 2; }
    }
    int do_local  = !strcmp(mode, "all") || !strcmp(mode, "local");
    int do_remote = !strcmp(mode, "all") || !strcmp(mode, "remote");
    int do_write  = !strcmp(mode, "all") || !strcmp(mode, "write");
    int do_wbevict = !strcmp(mode, "wbevict");   /* heavy: explicit only */
    int do_llchit  = !strcmp(mode, "llchit");    /* lookup-only baseline */
    int do_clf     = !strcmp(mode, "clflush");   /* E-vs-M write differential */
    if (!do_local && !do_remote && !do_write && !do_wbevict && !do_llchit
        && !do_clf) {
        usage(argv[0]); return 2;
    }

    /* write-side filter select: which write opcode carries the memory write */
    uint8_t  wr_um = TOR_UMASK_IA; uint64_t wr_xtra = TOR_XTRA_IA_WCILF;
    const char *wr_fname = "IA_WCILF_0x10C";
    if      (!strcmp(write_op, "wcilf"))    { wr_xtra = TOR_XTRA_IA_WCILF;  wr_fname = "IA_WCILF_0x10C"; }
    else if (!strcmp(write_op, "itom"))     { wr_xtra = TOR_XTRA_IA_ITOM;   wr_fname = "IA_ITOM_0x188"; }
    else if (!strcmp(write_op, "wbmtoi"))   { wr_xtra = TOR_XTRA_IA_WBMTOI; wr_fname = "IA_WBMTOI_0x184"; }
    else if (!strcmp(write_op, "allia"))    { wr_xtra = TOR_XTRA_IA;        wr_fname = "IA_ALL"; }
    else if (!strcmp(write_op, "nonsnpwr")) { wr_um = TOR_UMASK_WBQ; wr_xtra = TOR_XTRA_WBQ_NONSNPWR; wr_fname = "WBQ_NONSNPWR_0x403"; }
    else if (!strcmp(write_op, "wbmtoi_wbq")){ wr_um = TOR_UMASK_WBQ; wr_xtra = TOR_XTRA_WBQ_WBMTOI;  wr_fname = "WBQ_WBMTOI_0x400"; }
    else if (do_write) { fprintf(stderr, "bad --write-op %s\n", write_op); return 2; }
    if (passes < 1 || passes > MAX_PASSES) {
        fprintf(stderr, "--passes 1..%d\n", MAX_PASSES); return 2;
    }

    uint64_t home_xtra;
    if      (!strcmp(home_filter, "rddata"))    home_xtra = TOR_XTRA_RRQ_RDDATA;
    else if (!strcmp(home_filter, "rddatamig")) home_xtra = TOR_XTRA_RRQ_RDDATAMIG;
    else if (!strcmp(home_filter, "all"))       home_xtra = TOR_XTRA_NOFILT;
    else { usage(argv[0]); return 2; }

    if (plat_cpu_pin(cpu) != 0) { perror("pin"); return 1; }
    host_timer_calibrate();
    if (node_local < 0)  node_local = numa_node_of_cpu(cpu);
    if (node_local < 0)  node_local = 0;
    if (node_remote < 0) node_remote = (node_local == 0) ? 1 : 0;
    if (plat_cpu_pkg(cpu) != node_local)
        fprintf(stderr, "[warn] cpu%d is on pkg %d, not node-local %d — "
                "role labels will be wrong\n", cpu, plat_cpu_pkg(cpu), node_local);

    /* one MSR fd per package */
    for (int pkg = 0; pkg < MAX_SOCKETS; pkg++) {
        int c0 = (pkg == plat_cpu_pkg(cpu)) ? cpu : plat_cpu_first_of_pkg(pkg);
        if (c0 < 0) break;
        if (open_msr_fd(&g_fd[pkg], (uint32_t)c0) != 0) {
            fprintf(stderr, "open msr cpu%d failed (sudo? modprobe msr?)\n", c0);
            return 1;
        }
        g_nsock = pkg + 1;
    }
    if (g_nsock == 0) { fprintf(stderr, "no sockets found\n"); return 1; }
    if (do_remote && g_nsock < 2) {
        fprintf(stderr, "remote case needs 2 sockets; have %d\n", g_nsock);
        do_remote = 0;
    }

    void *p_local  = numa_alloc_onnode(PAGE_SIZE, node_local);
    void *p_remote = numa_alloc_onnode(PAGE_SIZE, node_remote);
    if (!p_local || (do_remote && !p_remote)) {
        fprintf(stderr, "page alloc failed\n"); return 1;
    }
    madvise(p_local, PAGE_SIZE, MADV_NOHUGEPAGE);  mlock(p_local, PAGE_SIZE);
    if (p_remote) { madvise(p_remote, PAGE_SIZE, MADV_NOHUGEPAGE);
                    mlock(p_remote, PAGE_SIZE); }

    long long pf = plat_cpu_prefetch_disable(cpu);

    FILE *csv = NULL;
    if (csv_path) {
        csv = fopen(csv_path, "w");
        if (csv) fprintf(csv, "case,pass,role,socket,cha,ins,ins_idle,occ,"
                              "clk,wall_ns,residency_ns,e2e_med_ns,e2e_mean_ns\n");
        else fprintf(stderr, "[warn] cannot open --csv %s\n", csv_path);
    }

    printf("[tor_residency] cpu=%d node_local=%d node_remote=%d k=%d "
           "passes=%d sockets=%d home_filter=%s\n",
           cpu, node_local, node_remote, k, passes, g_nsock, home_filter);

    if (do_local) {
        case_cfg_t c = {
            .name = "local",
            .req_sock = node_local, .home_sock = node_local,
            .req_um = TOR_UMASK_IA, .req_xtra = TOR_XTRA_IA_MISS_DRD_LOCAL,
            .req_fname = "IA_MISS_DRD_LOCAL",
        };
        run_case(&c, (volatile uint64_t *)p_local, cpu, k, passes, csv);
    }
    if (do_remote) {
        case_cfg_t c = {
            .name = "remote",
            .req_sock = node_local, .home_sock = node_remote,
            .req_um = TOR_UMASK_IA,  .req_xtra = TOR_XTRA_IA_MISS_DRD_REMOTE,
            .home_um = TOR_UMASK_RRQ, .home_xtra = home_xtra,
            .req_fname = "IA_MISS_DRD_REMOTE",
            .home_fname = home_filter,
        };
        run_case(&c, (volatile uint64_t *)p_remote, cpu, k, passes, csv);
    }
    if (do_write) {
        case_cfg_t c = {
            .name = "write",
            .req_sock = node_local, .home_sock = node_local,
            .req_um = wr_um, .req_xtra = wr_xtra,
            .req_fname = wr_fname,
            .is_write = 1, .write_sync = write_sync,
        };
        run_case(&c, (volatile uint64_t *)p_local, cpu, k, passes, csv);
    }
    if (do_wbevict) {
        /* posted dirty-writeback: sweep a >>LLC buffer so evicted M lines
         * write back as WbMtoI. 512 MB >> SPR LLC; pre-fault then sweep 2x. */
        size_t evict_bytes = (size_t)512 << 20;
        size_t nl = evict_bytes / LINE_SIZE;
        void *big = numa_alloc_onnode(evict_bytes, node_local);
        if (!big) { fprintf(stderr, "wbevict: 512MB alloc failed\n"); }
        else {
            madvise(big, evict_bytes, MADV_NOHUGEPAGE);
            memset(big, 0, evict_bytes);          /* pre-fault all pages */
            case_cfg_t c = {
                .name = "wbevict",
                .req_sock = node_local, .home_sock = node_local,
                .req_um = TOR_UMASK_IA, .req_xtra = TOR_XTRA_IA_WBMTOI,
                .req_fname = "IA_WBMTOI_0x184",
                .is_evict = 1, .evict_buf = big, .evict_nl = nl, .evict_sweeps = 2,
            };
            run_case(&c, (volatile uint64_t *)big, cpu, k, passes, csv);
            numa_free(big, evict_bytes);
        }
    }
    if (do_llchit) {
        /* lookup-only baseline: 8MB (> L2 2MB, < LLC) sweep-read, all LLC
         * hits after warm-up. IA_HIT_DRD residency = home overhead, no DRAM. */
        size_t hit_bytes = (size_t)8 << 20;
        size_t nl = hit_bytes / LINE_SIZE;
        void *big = numa_alloc_onnode(hit_bytes, node_local);
        if (!big) { fprintf(stderr, "llchit: 8MB alloc failed\n"); }
        else {
            madvise(big, hit_bytes, MADV_NOHUGEPAGE);
            memset(big, 0, hit_bytes);
            host_op_result_t wr;                         /* warm into LLC */
            for (int w = 0; w < 3; w++)
                for (size_t l = 0; l < nl; l++)
                    host_load_cacheable((volatile uint64_t *)((char *)big + l*LINE_SIZE), &wr);
            case_cfg_t c = {
                .name = "llchit",
                .req_sock = node_local, .home_sock = node_local,
                .req_um = TOR_UMASK_IA, .req_xtra = TOR_XTRA_IA_HIT_DRD,
                .req_fname = "IA_HIT_DRD_0x102",
                .is_llchit = 1, .evict_buf = big, .evict_nl = nl, .evict_sweeps = 2,
            };
            run_case(&c, (volatile uint64_t *)big, cpu, k, passes, csv);
            numa_free(big, hit_bytes);
        }
    }
    if (do_clf) {
        /* E-vs-M CLFLUSH differential on ONE local line: same snoop-inv on
         * both arms; the M arm adds exactly one memory write + ack. e2e is
         * the CORE-side wait (mfence waits for clflush completion); R is
         * the CHA-side CLFlush TOR residency. delta(M−E) = the write. */
        case_cfg_t ce = {
            .name = "clf_E",
            .req_sock = node_local, .home_sock = node_local,
            .req_um = TOR_UMASK_IA, .req_xtra = TOR_XTRA_IA_CLFLUSH,
            .req_fname = "IA_CLFLUSH_cleanE",
            .is_clf = 1, .clf_dirty = 0,
        };
        run_case(&ce, (volatile uint64_t *)p_local, cpu, k, passes, csv);
        case_cfg_t cm = {
            .name = "clf_M",
            .req_sock = node_local, .home_sock = node_local,
            .req_um = TOR_UMASK_IA, .req_xtra = TOR_XTRA_IA_CLFLUSH,
            .req_fname = "IA_CLFLUSH_dirtyM",
            .is_clf = 1, .clf_dirty = 1,
        };
        run_case(&cm, (volatile uint64_t *)p_local, cpu, k, passes, csv);
    }

    if (csv) fclose(csv);
    plat_cpu_prefetch_restore(cpu, pf);
    munlock(p_local, PAGE_SIZE);  numa_free(p_local, PAGE_SIZE);
    if (p_remote) { munlock(p_remote, PAGE_SIZE);
                    numa_free(p_remote, PAGE_SIZE); }

    /* leave PMON unfrozen — do not recreate the cha_mon freeze gotcha */
    for (int s = 0; s < g_nsock; s++) {
        if (g_fd[s] >= 0) {
            write_msr(g_fd[s], PMON_GBL_CTL_FRZ_ALL_ADDR, 0);
            close(g_fd[s]);
        }
    }
    return 0;
}
