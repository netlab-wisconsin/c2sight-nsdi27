/**
 * File: tests/calibration/snoop_resp_bin_probe.c
 * Author: Peichen Guo (harness scaffolded with Claude)
 * Email: pguo36@wisc.edu
 * Description:
 *   Which SNOOP_RESP (CHA 0x5C) umask bin does a SnpData-hits-M response land
 *   in?  Follow-up to doc/opened_issues/device_read_remote_host_holder.md §5
 *   Q3: the sweep's snoop_resp_lnd (umask 0x1C = RspIFwd|RspSFwd|Rsp*WB)
 *   reads ~0 on every *.S0_M.*_R-shared / S1_R corner even though the manual
 *   says Rsp*WB (0x10) is "returned when a non-RFO request hits in M state",
 *   and the snoop + writeback demonstrably happen (snoops_sent_all ~1.2,
 *   imc_writes +1). Candidates: (a) SPR really returns Rsp*Fwd*WB (0x20,
 *   documented "4s only"); (b) the 0x10 bin is dead on SPR.
 *
 *   Method (mirrors dir_upgrade_probe): bucket of lines on ONE home CHA of
 *   node 1 (LS), found by the TOR_INSERTS.IA hash hammer. Two arms:
 *     E : [frozen] reader CLFLUSH + S0 holder LOAD  (E@S0, dir=A)
 *         [open]   S1 reader timed LOAD             -> expect RspSFwd (0x08)
 *     M : [frozen] reader CLFLUSH + S0 holder WRITE (M@S0, dir=A)
 *         [open]   S1 reader timed LOAD             -> the bin under test
 *   Three slot configs per arm cover all 8 SNOOP_RESP bins plus a
 *   SNOOP_RESP_LOCAL (0x5D) cross-check and a 0xFF total:
 *     A: rsp_i(0x01) rsp_s(0x02) rsp_wb(0x10) rsp_fwdwb(0x20)
 *     B: rsp_ifwd(0x04) rsp_sfwd(0x08) rsp_cnflct(0x40) rsp_fwd(0x80)
 *     C: total(0x5C/0xFF) loc_wb(0x5D/0x10) loc_fwdwb(0x5D/0x20) loc_total(0x5D/0xFF)
 *   WORK-IDLE per pass; both sockets' home-index CHA reported so the s0/s1
 *   rows show where the response lands (expect all at S1 = home).
 *
 *   Usage:
 *     sudo bin/snoop_resp_bin_probe [--node N] [--pages N] [--lines N]
 *          [--reps N] [--passes N] [--cpu-main N] [--cpu-s0 N] [--cpu-s1 N]
 *     defaults: node=1 pages=8 lines=8 reps=40 passes=4
 *               cpu-main=32 cpu-s0=4 cpu-s1=36
 */

#include <errno.h>
#include <fcntl.h>
#include <immintrin.h>
#include <numa.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

#include "platform/plat_ops.h"
#include "platform/plat_timer.h"
#include "platform/plat_cpu.h"
#include "platform/plat_msr.h"
#include "platform/plat_log.h"

#define LINE_SIZE   64u
#define PAGE_SIZE   4096u
#define LINES_PAGE  (PAGE_SIZE / LINE_SIZE)
#define MAX_SOCKETS 2
#define NUM_SLOTS   4
#define HAMMER_K    64
#define MAX_LINES   32
#define MAX_PASSES  8

typedef struct { uint64_t c[MAX_SOCKETS][NUM_CHA][NUM_SLOTS]; } snap_t;
typedef int64_t deltas_t[MAX_SOCKETS][NUM_CHA][NUM_SLOTS];

static int g_fd[MAX_SOCKETS] = { -1, -1 };
static int g_nsock = 0;
static int g_cha_active[MAX_SOCKETS][NUM_CHA];

/* ------ topology / msr helpers (as dir_upgrade_probe) ----------------- */

static int cpu_pkg(int cpu)
{
    char path[128];
    snprintf(path, sizeof(path),
             "/sys/devices/system/cpu/cpu%d/topology/physical_package_id", cpu);
    FILE *fp = fopen(path, "r");
    if (!fp) return -1;
    int s = -1;
    if (fscanf(fp, "%d", &s) != 1) s = -1;
    fclose(fp);
    return s;
}

static int first_cpu_of_pkg(int pkg)
{
    for (int cpu = 0; cpu < 4096; cpu++) {
        int p = cpu_pkg(cpu);
        if (p < 0) break;
        if (p == pkg) return cpu;
    }
    return -1;
}

static void shutter_open(void)
{
    for (int s = 0; s < g_nsock; s++)
        write_msr(g_fd[s], PMON_GBL_CTL_FRZ_ALL_ADDR, 0);
}
static void shutter_close(void)
{
    for (int s = 0; s < g_nsock; s++)
        write_msr(g_fd[s], PMON_GBL_CTL_FRZ_ALL_ADDR, PMON_GBL_CTL_FRZ_ALL_MASK);
}

static int program_socket_slots(int fd, int sock,
                                const uint8_t ev[NUM_SLOTS],
                                const uint8_t um[NUM_SLOTS])
{
    int active = 0;
    pmon_freeze_all(fd, 1);
    for (int i = 0; i < NUM_CHA; i++) {
        uint32_t base = CHA_PMON_MSR_ADDR_BASE + (uint32_t)i * CHA_PMON_MSR_STRIDE;
        pmon_reset_controls(fd, base + CHA_UNIT_CTRL_OFFSET);
        pmon_reset_counters(fd, base + CHA_UNIT_CTRL_OFFSET);
        for (int e = 0; e < NUM_SLOTS; e++) {
            uint64_t ctl = 0;
            ctl |= ((uint64_t)ev[e] << PMON_CTL_EV_SEL_SHIFT) & PMON_CTL_EV_SEL_MASK;
            ctl |= ((uint64_t)um[e] << PMON_CTL_UMASK_SHIFT)  & PMON_CTL_UMASK_MASK;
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
            uint32_t base = CHA_PMON_MSR_ADDR_BASE + (uint32_t)i * CHA_PMON_MSR_STRIDE;
            for (int e = 0; e < NUM_SLOTS; e++)
                s->c[k][i][e] = read_msr(g_fd[k], base + CHA_CTR_OFFSET + (uint32_t)e);
        }
}

static void delta_set(deltas_t d, const snap_t *a, const snap_t *b)
{
    for (int k = 0; k < g_nsock; k++)
        for (int i = 0; i < NUM_CHA; i++)
            for (int e = 0; e < NUM_SLOTS; e++)
                d[k][i][e] = (int64_t)(b->c[k][i][e] - a->c[k][i][e]);
}

static int cmp_u64(const void *a, const void *b)
{
    uint64_t x = *(const uint64_t *)a, y = *(const uint64_t *)b;
    return (x > y) - (x < y);
}

/* PA->CHA hammer (TOR_INSERTS.IA in slot 1, home socket only). */
static int line_home_cha_ins(volatile uint64_t *va, int sock, int K, int slot)
{
    snap_t a, b; deltas_t d;
    snap(&a);
    shutter_open();
    for (int i = 0; i < K; i++) { (void)*va; _mm_clflush((void *)va); _mm_mfence(); }
    shutter_close();
    snap(&b);
    delta_set(d, &a, &b);
    int best = -1; int64_t bv = 0, sv = 0;
    for (int i = 0; i < NUM_CHA; i++) {
        if (!g_cha_active[sock][i]) continue;
        int64_t v = d[sock][i][slot];
        if (v > bv) { sv = bv; bv = v; best = i; }
        else if (v > sv) { sv = v; }
    }
    if (best < 0 || bv < K / 4 || bv < 2 * sv) return -1;
    return best;
}

/* ------ worker mailbox (single-atomic op+who+ticket, as dir_upgrade) --- */

enum { W_HOLD = 0, W_READ, NWORK };
enum { OP_NONE = 0, OP_LOAD, OP_LOAD_TIMED, OP_WRITE, OP_CLFLUSH, OP_EXIT };

static _Atomic uint64_t   g_cmd;
static volatile uint64_t *g_line;
static _Atomic int        g_seq;
static _Atomic int        g_up[NWORK];

static uint64_t *g_rlat;                  /* reader timed-load ticks */
static _Atomic int g_rn;

typedef struct { int idx, cpu; } worker_arg_t;

static void *worker_fn(void *argp)
{
    worker_arg_t *a = argp;
    if (plat_cpu_pin(a->cpu) != 0)
        fprintf(stderr, "[warn] worker %d pin cpu%d failed\n", a->idx, a->cpu);
    (void)plat_cpu_ramp();          /* holder-downclock trap: MUST ramp */
    atomic_store_explicit(&g_up[a->idx], 1, memory_order_release);
    host_op_result_t r;
    uint64_t last_ticket = 0;
    for (;;) {
        uint64_t c = atomic_load_explicit(&g_cmd, memory_order_acquire);
        int op = (int)(c & 0xF), who = (int)((c >> 4) & 0xF);
        uint64_t ticket = c >> 8;
        if (op == OP_EXIT) break;
        if (ticket == last_ticket || who != a->idx) { _mm_pause(); continue; }
        switch (op) {
        case OP_LOAD:       host_load_cacheable(g_line, &r); break;
        case OP_LOAD_TIMED: host_load_cacheable(g_line, &r);
                            { int n = atomic_load_explicit(&g_rn, memory_order_relaxed);
                              g_rlat[n] = r.latency_ticks;
                              atomic_store_explicit(&g_rn, n + 1, memory_order_relaxed); }
                            break;
        case OP_WRITE:      host_store_cacheable(g_line, 0xD00DD00Dull, &r); break;
        case OP_CLFLUSH:    _mm_clflush((void *)g_line); _mm_mfence(); break;
        default: break;
        }
        _mm_mfence();
        last_ticket = ticket;
        atomic_fetch_add_explicit(&g_seq, 1, memory_order_release);
    }
    return NULL;
}

static void do_op(int who, int op, volatile uint64_t *line)
{
    static uint64_t ticket = 0;
    int s0 = atomic_load_explicit(&g_seq, memory_order_acquire);
    g_line = line;
    ticket++;
    atomic_store_explicit(&g_cmd, (ticket << 8) | ((uint64_t)who << 4) | (uint64_t)op,
                          memory_order_release);
    while (atomic_load_explicit(&g_seq, memory_order_acquire) == s0) _mm_pause();
}

/* ------ arm x config runner ------------------------------------------- */

typedef struct {
    double perop[MAX_SOCKETS][NUM_SLOTS];
    double pmin[MAX_SOCKETS][NUM_SLOTS], pmax[MAX_SOCKETS][NUM_SLOTS];
    double rmed, rp25, rp75;              /* reader load ns (TSC frame) */
    int    nops;
} arm_res_t;

static void run_arm(int hold_op, volatile uint64_t **lines, int nv,
                    int home_cha, int reps, int passes, arm_res_t *out)
{
    memset(out, 0, sizeof *out);
    for (int s = 0; s < MAX_SOCKETS; s++)
        for (int e = 0; e < NUM_SLOTS; e++)
            { out->pmin[s][e] = 1e18; out->pmax[s][e] = -1e18; }
    atomic_store(&g_rn, 0);

    for (int p = 0; p < passes; p++) {
        snap_t a, b, ia, ib; deltas_t dw, di;
        double open_wall = 0;

        snap(&a);
        for (int r = 0; r < reps; r++) {
            /* --- construction, counters FROZEN: reset then install ----- */
            for (int i = 0; i < nv; i++) do_op(W_READ, OP_CLFLUSH, lines[i]);
            for (int i = 0; i < nv; i++) do_op(W_HOLD, hold_op, lines[i]);
            /* --- probed op, counters OPEN: home-socket reader DRd ------ */
            uint64_t t0 = host_tsc_begin();
            shutter_open();
            for (int i = 0; i < nv; i++) do_op(W_READ, OP_LOAD_TIMED, lines[i]);
            shutter_close();
            open_wall += (double)host_tsc_to_ns(host_tsc_end(t0));
        }
        snap(&b);
        delta_set(dw, &a, &b);

        /* matched IDLE window: shutter open, everyone parked */
        snap(&ia);
        uint64_t t0 = host_tsc_begin();
        shutter_open();
        { static volatile uint64_t scratch[8] __attribute__((aligned(64)));
          host_op_result_t r;
          while ((double)host_tsc_to_ns(host_tsc_end(t0)) < open_wall)
              for (int i = 0; i < 64; i++) host_load_cacheable(scratch, &r); }
        shutter_close();
        snap(&ib);
        delta_set(di, &ia, &ib);

        int ops = reps * nv;
        for (int s = 0; s < g_nsock; s++)
            for (int e = 0; e < NUM_SLOTS; e++) {
                double v = (double)(dw[s][home_cha][e] - di[s][home_cha][e]) / ops;
                out->perop[s][e] += v / passes;
                if (v < out->pmin[s][e]) out->pmin[s][e] = v;
                if (v > out->pmax[s][e]) out->pmax[s][e] = v;
            }
        out->nops += ops;
    }

    int n = atomic_load(&g_rn);
    if (n > 0) {
        qsort(g_rlat, (size_t)n, sizeof *g_rlat, cmp_u64);
        out->rmed = (double)host_tsc_to_ns(g_rlat[n / 2]);
        out->rp25 = (double)host_tsc_to_ns(g_rlat[n / 4]);
        out->rp75 = (double)host_tsc_to_ns(g_rlat[(3 * n) / 4]);
    } else { out->rmed = out->rp25 = out->rp75 = -1; }
}

/* ------ main ----------------------------------------------------------- */

static void usage(const char *a0)
{
    fprintf(stderr,
        "Usage: sudo %s [--node N] [--pages N] [--lines N] [--reps N]\n"
        "            [--passes N] [--cpu-main N] [--cpu-s0 N] [--cpu-s1 N]\n"
        "  defaults: node=1 pages=8 lines=8 reps=40 passes=4\n"
        "            cpu-main=32 cpu-s0=4 cpu-s1=36\n", a0);
}

int main(int argc, char **argv)
{
    int node = 1, pages = 8, nlines = 8, reps = 40, passes = 4;
    int cpu_main = 32, cpu_s0 = 4, cpu_s1 = 36;

    for (int i = 1; i < argc; i++) {
        if      (!strcmp(argv[i], "--node")     && i+1 < argc) node = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--pages")    && i+1 < argc) pages = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--lines")    && i+1 < argc) nlines = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--reps")     && i+1 < argc) reps = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--passes")   && i+1 < argc) passes = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--cpu-main") && i+1 < argc) cpu_main = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--cpu-s0")   && i+1 < argc) cpu_s0 = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--cpu-s1")   && i+1 < argc) cpu_s1 = atoi(argv[++i]);
        else { usage(argv[0]); return 2; }
    }
    if (nlines > MAX_LINES) nlines = MAX_LINES;
    if (passes > MAX_PASSES) passes = MAX_PASSES;

    if (plat_cpu_pin(cpu_main) != 0) { perror("pin"); return 1; }
    host_timer_calibrate();
    plat_cpu_freq_pin(cpu_main); (void)plat_cpu_ramp();
    plat_cpu_freq_pin(cpu_s0); plat_cpu_freq_pin(cpu_s1);
    long long pf_main = plat_cpu_prefetch_disable(cpu_main);
    long long pf_s0   = plat_cpu_prefetch_disable(cpu_s0);
    long long pf_s1   = plat_cpu_prefetch_disable(cpu_s1);

    for (int pkg = 0; pkg < MAX_SOCKETS; pkg++) {
        int c0 = (pkg == cpu_pkg(cpu_main)) ? cpu_main : first_cpu_of_pkg(pkg);
        if (c0 < 0) break;
        if (open_msr_fd(&g_fd[pkg], (uint32_t)c0) != 0) {
            fprintf(stderr, "open msr cpu%d failed\n", c0); return 1;
        }
        g_nsock = pkg + 1;
    }
    if (g_nsock < 2) { fprintf(stderr, "need 2 sockets\n"); return 1; }

    size_t bytes = (size_t)pages * PAGE_SIZE;
    char *buf = numa_alloc_onnode(bytes, node);
    if (!buf) { fprintf(stderr, "alloc failed\n"); return 1; }
    madvise(buf, bytes, MADV_NOHUGEPAGE); mlock(buf, bytes);
    memset(buf, 0xA5, bytes);
    int ncand = pages * (int)LINES_PAGE;
    volatile uint64_t **cand = malloc((size_t)ncand * sizeof *cand);
    int *cand_cha = malloc((size_t)ncand * sizeof *cand_cha);
    for (int i = 0; i < ncand; i++)
        cand[i] = (volatile uint64_t *)(buf + (size_t)i * LINE_SIZE);
    g_rlat = malloc((size_t)reps * nlines * passes * sizeof *g_rlat + 64);

    printf("[snoop_resp_bin] node=%d main=cpu%d holder=cpu%d reader=cpu%d "
           "lines=%d reps=%d passes=%d\n",
           node, cpu_main, cpu_s0, cpu_s1, nlines, reps, passes);

    /* phase 1: hammer (slot 1 = TOR_INSERTS.IA on the home socket) */
    {
        int sock = node;
        pmon_freeze_all(g_fd[sock], 1);
        for (int i = 0; i < NUM_CHA; i++) {
            uint32_t base = CHA_PMON_MSR_ADDR_BASE + (uint32_t)i * CHA_PMON_MSR_STRIDE;
            pmon_reset_controls(g_fd[sock], base + CHA_UNIT_CTRL_OFFSET);
            pmon_reset_counters(g_fd[sock], base + CHA_UNIT_CTRL_OFFSET);
            uint64_t ctl = 0;
            ctl |= ((uint64_t)CHA_EV_TOR_INSERTS << PMON_CTL_EV_SEL_SHIFT) & PMON_CTL_EV_SEL_MASK;
            ctl |= ((uint64_t)TOR_UMASK_IA << PMON_CTL_UMASK_SHIFT) & PMON_CTL_UMASK_MASK;
            ctl |= TOR_XTRA_IA << TOR_XTRA_SHIFT;
            ctl |= PMON_CTL_RST_MASK;
            write_msr(g_fd[sock], base + CHA_CTRL_OFFSET + 1, ctl);  /* slot 1 */
            g_cha_active[sock][i] = (read_msr(g_fd[sock], base + CHA_CTRL_OFFSET + 1) != 0);
        }
        for (int i = 0; i < NUM_CHA; i++) g_cha_active[!sock][i] = 0;
    }
    int per_cha[NUM_CHA]; memset(per_cha, 0, sizeof per_cha);
    for (int i = 0; i < ncand; i++) {
        cand_cha[i] = line_home_cha_ins(cand[i], node, HAMMER_K, 1);
        if (cand_cha[i] >= 0) per_cha[cand_cha[i]]++;
    }
    int home_cha = -1, bv = -1;
    for (int c = 0; c < NUM_CHA; c++)
        if (per_cha[c] > bv) { bv = per_cha[c]; home_cha = c; }
    if (bv < nlines) { fprintf(stderr, "top CHA has %d < %d lines\n", bv, nlines); return 1; }
    volatile uint64_t *lines[MAX_LINES]; int nv = 0;
    for (int i = 0; i < ncand && nv < nlines; i++)
        if (cand_cha[i] == home_cha) lines[nv++] = cand[i];
    printf("[snoop_resp_bin] home_cha=%d (%d candidates)\n", home_cha, bv);

    /* workers */
    pthread_t th[NWORK];
    worker_arg_t wa[NWORK] = {
        [W_HOLD] = { W_HOLD, cpu_s0 },
        [W_READ] = { W_READ, cpu_s1 },
    };
    atomic_store(&g_cmd, 0); atomic_store(&g_seq, 0);
    for (int w = 0; w < NWORK; w++) {
        atomic_store(&g_up[w], 0);
        if (pthread_create(&th[w], NULL, worker_fn, &wa[w]) != 0) {
            fprintf(stderr, "pthread_create %d failed\n", w); return 1;
        }
    }
    for (int w = 0; w < NWORK; w++)
        while (!atomic_load_explicit(&g_up[w], memory_order_acquire)) _mm_pause();

    /* arm x config sweep: all 8 SNOOP_RESP bins + LOCAL cross-check */
    static const struct {
        const char *name;
        uint8_t ev[NUM_SLOTS], um[NUM_SLOTS];
        const char *slot[NUM_SLOTS];
    } cfgs[] = {
        { "A", { CHA_EV_SNOOP_RESP, CHA_EV_SNOOP_RESP, CHA_EV_SNOOP_RESP, CHA_EV_SNOOP_RESP },
               { 0x01, 0x02, 0x10, 0x20 },
               { "rsp_i", "rsp_s", "rsp_wb", "rsp_fwdwb" } },
        { "B", { CHA_EV_SNOOP_RESP, CHA_EV_SNOOP_RESP, CHA_EV_SNOOP_RESP, CHA_EV_SNOOP_RESP },
               { 0x04, 0x08, 0x40, 0x80 },
               { "rsp_ifwd", "rsp_sfwd", "rsp_cnflct", "rsp_fwd" } },
        { "C", { CHA_EV_SNOOP_RESP, CHA_EV_SNOOP_RESP_LOCAL, CHA_EV_SNOOP_RESP_LOCAL, CHA_EV_SNOOP_RESP_LOCAL },
               { 0xFF, 0x10, 0x20, 0xFF },
               { "rsp_total", "loc_wb", "loc_fwdwb", "loc_total" } },
    };
    static const struct { const char *name; int op; } arms[] = {
        { "E", OP_LOAD  },   /* control: expect rsp_sfwd ~1 */
        { "M", OP_WRITE },   /* under test */
    };

    for (unsigned c = 0; c < sizeof cfgs / sizeof cfgs[0]; c++) {
        for (int s = 0; s < g_nsock; s++)
            program_socket_slots(g_fd[s], s, cfgs[c].ev, cfgs[c].um);
        shutter_close();
        printf("\ncfg %s: %-10s %-10s %-10s %-10s\n", cfgs[c].name,
               cfgs[c].slot[0], cfgs[c].slot[1], cfgs[c].slot[2], cfgs[c].slot[3]);
        for (unsigned a = 0; a < sizeof arms / sizeof arms[0]; a++) {
            arm_res_t res;
            run_arm(arms[a].op, lines, nv, home_cha, reps, passes, &res);
            for (int s = 0; s < g_nsock; s++)
                printf("  arm %s S%d: %10.3f %10.3f %10.3f %10.3f   read %.1f ns [%.1f,%.1f]\n",
                       arms[a].name, s,
                       res.perop[s][0], res.perop[s][1],
                       res.perop[s][2], res.perop[s][3],
                       res.rmed, res.rp25, res.rp75);
            fflush(stdout);
        }
    }

    atomic_store_explicit(&g_cmd, (0xFFFFull << 8) | OP_EXIT, memory_order_release);
    for (int w = 0; w < NWORK; w++) pthread_join(th[w], NULL);
    shutter_open();                          /* leave PMON unfrozen */
    plat_cpu_prefetch_restore(cpu_main, pf_main);
    plat_cpu_prefetch_restore(cpu_s0, pf_s0);
    plat_cpu_prefetch_restore(cpu_s1, pf_s1);
    plat_cpu_freq_restore_all();
    for (int s = 0; s < g_nsock; s++) if (g_fd[s] >= 0) close(g_fd[s]);
    return 0;
}
