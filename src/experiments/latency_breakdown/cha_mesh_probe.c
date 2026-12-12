/**
 * File: src/experiments/latency_breakdown/cha_mesh_probe.c
 * Author: Peichen Guo (harness scaffolded with Claude)
 * Email: pguo36@wisc.edu
 * Description:
 *   Bucket 1 / events 2 (L1/L2 miss front end) and 6 (mesh route) of the
 *   events_verify campaign (doc/opened_issues/events_verify/00_verification_plan.md
 *   §3, event_06_mesh_route.md). The mesh route — the on-die hop from the
 *   requesting core to the line's home CHA and on to memory — has no PMON
 *   counter; it is *variation across CHAs*. This probe varies the single
 *   variable the methodology allows: WHICH CHA the line's PA hashes to, with
 *   the requester core, home socket, and data source held fixed.
 *
 *   Method:
 *     1. Allocate candidate lines on one home node. Hammer each (read+clflush,
 *        argmax TOR_INSERTS.IA per CHA — the verified PA->CHA hash readout used
 *        by cha_hash_probe / cacheline_state_latency --cha-bucket) to learn its
 *        home CHA, then GROUP lines by CHA.
 *     2. For every CHA with enough lines, run one local I-read WORK/IDLE pass
 *        (the same TSC bracket the latency sweep uses) and report, per CHA:
 *          e2e_med / e2e_mean  — host-TSC I-read latency
 *          R_req               — requester-CHA TOR residency (Little's law)
 *          front = e2e_mean - R_req  — T_floor + core miss + core->CHA hop
 *        The line's owning CHA is BOTH the requester and home CHA on a local
 *        read, so varying it moves the core->CHA hop AND the CHA->iMC hop.
 *     3. (Analysis, python/bridge_mesh-style) rank CHAs by e2e and regress:
 *        spread in `front` => the core->CHA mesh hop is exposed (event 6 named,
 *        as a near/far delta + per-rank slope — NOT ns/hop, no coordinate map);
 *        spread only in R_req => it is the CHA->memory side (H_dram, not T_req);
 *        spread <= jitter => mesh route negligible.
 *
 *   PMON conventions (oq3 / tor_residency_probe): per-CHA readout, the global
 *   freeze shutter open only around WORK/IDLE windows, WORK-IDLE, mean[min,max],
 *   self-calibrated uncore period via CLOCKTICKS. TOR_OCCUPANCY is counter-0
 *   only. No FPGA. Needs root. Unfreezes PMON on exit (the 0x2ff0 gotcha).
 *   Core clock pinned + ramped (freqpin) so the TSC bracket is not downclocked.
 *
 *   Usage:
 *     sudo bin/cha_mesh_probe [--cpu N] [--node N] [--pages N] [--min-lines N]
 *          [--max-lines N] [--k N] [--passes N] [--residency on|off] [--csv P]
 *     defaults: cpu=0 node=node(cpu) pages=16 min-lines=6 max-lines=16
 *               k=4000 passes=4 residency=on
 */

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
#include "platform/plat_cpu.h"
#include "platform/plat_msr.h"
#include "platform/plat_pmon_cha.h"
#include "platform/plat_stats.h"
#include "device/traffic_generator.h"
#include "util.h"

#define LINE_SIZE   64u
#define PAGE_SIZE   4096u
#define LINES_PAGE  (PAGE_SIZE / LINE_SIZE)   /* 64 */
#define MAX_SOCKETS PLAT_CHA_SOCKETS
#define NUM_SLOTS   PLAT_CHA_SLOTS
#define MAX_PASSES  16
#define HAMMER_K    64                        /* read+clflush iters per line   */

/* slots: occupancy MUST be ctr0 (Table 2-76) */
enum { SLOT_OCC = 0, SLOT_INS, SLOT_CLK, SLOT_IA_ALL };

/* The one CHA PMON handle. plat_pmon_cha owns the MSR fds, the active-CHA map,
 * the freeze shutter, the uncore-ratio pin and — new here — the 48-bit mask on
 * every counter difference (the local delta_set() this replaced subtracted raw
 * read-backs, so a garbage upper-16 read could produce a ~1e16 figure). */
static plat_cha_t *g_cha;
static int         g_nsock;

/* Topology now comes from plat_cpu (plat_cpu_pkg / plat_cpu_first_of_pkg);
 * plat_cha_open() uses the same helper to find each package's first CPU. */

/* ------ per-CHA PMON ------------------------------------------------ */

/* Program every CHA of every open socket: ctr0/1 = TOR_OCCUPANCY/INSERTS with
 * the (um,xtra) filter, ctr2 = CLOCKTICKS, ctr3 = TOR_INSERTS.IA sanity.
 * Returns with the shutter CLOSED and the counters at 0.
 *
 * Encodings are VERBATIM from plat_msr.h. TOR_XTRA_* are raw [57:32] fields,
 * so they must be shifted by TOR_XTRA_SHIFT before landing in umask_ext —
 * plat_cha_program ORs umask_ext in unchanged, on purpose (the ext field is a
 * patchwork whose loc/rem polarity is inverted between two manual tables). */
static int cha_program(uint8_t um, uint64_t xtra)
{
    plat_cha_evt_t ev[NUM_SLOTS] = {
        [SLOT_OCC]    = { "tor_occ", CHA_EV_TOR_OCCUPANCY, um, xtra << TOR_XTRA_SHIFT },
        [SLOT_INS]    = { "tor_ins", CHA_EV_TOR_INSERTS,   um, xtra << TOR_XTRA_SHIFT },
        [SLOT_CLK]    = { "clk",     CHA_EV_CLOCKTICKS,    0,  0 },
        [SLOT_IA_ALL] = { "ia_all",  CHA_EV_TOR_INSERTS,   TOR_UMASK_IA,
                          (uint64_t)TOR_XTRA_IA << TOR_XTRA_SHIFT },
    };
    return plat_cha_program(g_cha, ev, NUM_SLOTS);
}

/* ------ PA->CHA hammer -------------------------------------------- */

/* Home CHA of one line: K read+clflush, argmax TOR_INSERTS.IA on @sock.
 * Accept only a dominant winner (>= K/4 and >= 2x runner-up), else -1.
 * Requires the socket already programmed with the IA filter (SLOT_INS=IA).
 * Inactive CHAs read back 0, so scanning all PLAT_CHA_MAX slots is the same
 * argmax the old g_cha_active[] filter produced. */
static int line_home_cha(volatile uint64_t *va, int sock, int K)
{
    plat_cha_snap_t a, b; plat_cha_delta_t d;
    plat_cha_snap(g_cha, &a);
    plat_cha_shutter(g_cha, 0);
    for (int i = 0; i < K; i++) { (void)*va; _mm_clflush((void *)va); _mm_mfence(); }
    plat_cha_shutter(g_cha, 1);
    plat_cha_snap(g_cha, &b);
    plat_cha_delta(&a, &b, &d);
    int best = -1; int64_t bv = 0, sv = 0;
    for (int i = 0; i < PLAT_CHA_MAX; i++) {
        int64_t v = plat_cha_at(&d, sock, i, SLOT_INS);
        if (v > bv) { sv = bv; bv = v; best = i; }
        else if (v > sv) { sv = v; }
    }
    if (best < 0 || bv < K / 4 || bv < 2 * sv) return -1;
    return best;
}

/* ------ workload windows -------------------------------------------- */

/* k × (timed local I-read; CLFLUSH; MFENCE) cycling over @nv lines (all home
 * to the target CHA). Same bracket as latency_refs/the sweep. Returns wall ns;
 * per-load ticks land in @lat. */
static double work_window(volatile uint64_t **vas, int nv, int k, uint64_t *lat)
{
    host_op_result_t r;
    uint64_t t0 = host_tsc_begin();
    for (int i = 0; i < k; i++) {
        volatile uint64_t *va = vas[i % nv];
        host_load_cacheable(va, &r);
        lat[i] = r.latency_ticks;
        _mm_clflush((void *)va);
        _mm_mfence();
    }
    return (double)host_tsc_to_ns(host_tsc_end(t0));
}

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

/* ------ stats -------------------------------------------------------- */

typedef struct { double sum, min, max; int n; } stat_t;
static void stat_add(stat_t *s, double v)
{
    if (!s->n || v < s->min) s->min = v;
    if (!s->n || v > s->max) s->max = v;
    s->sum += v; s->n++;
}
static double stat_mean(const stat_t *s){ return s->n ? s->sum / s->n : -1; }

/* ------ one CHA: WORK/IDLE residency + e2e ------------------------- */

typedef struct {
    int    cha, n_lines;
    double e2e_med, e2e_mean, residency, front, uncore_mhz;
    long   ins;
    double dev_med_ns;        /* device RdCurr AR->R median (FPGA frame); -1 if off */
    int    dev_n, dev_err;    /* successful / failed device reads for this CHA      */
} cha_result_t;

/* Measure one target CHA. The home socket must already be programmed with the
 * IA_MISS_DRD_LOCAL filter. Returns 0 and fills @out, or -1. */
static int measure_cha(volatile uint64_t **vas, int nv, int target_cha,
                       int home_sock, int k, int passes, cha_result_t *out)
{
    uint64_t *lat = malloc((size_t)k * sizeof *lat);
    if (!lat) return -1;
    stat_t st_e2e = {0}, st_mean = {0}, st_res = {0}, st_front = {0},
           st_mhz = {0}, st_ins = {0};

    for (int p = 0; p < passes; p++) {
        plat_cha_snap_t a, b; plat_cha_delta_t dw, di;

        (void)plat_cpu_ramp();
        plat_cha_snap(g_cha, &a); plat_cha_shutter(g_cha, 0);
        double wall_w = work_window(vas, nv, k, lat);
        plat_cha_shutter(g_cha, 1); plat_cha_snap(g_cha, &b);
        plat_cha_delta(&a, &b, &dw);

        (void)plat_cpu_ramp();
        plat_cha_snap(g_cha, &a); plat_cha_shutter(g_cha, 0);
        (void)idle_window(wall_w);
        plat_cha_shutter(g_cha, 1); plat_cha_snap(g_cha, &b);
        plat_cha_delta(&a, &b, &di);

        plat_dist_t d;
        plat_dist_u64(lat, (size_t)k, &d);
        double e2e = (double)host_tsc_to_ns((uint64_t)d.p50);
        uint64_t sum = 0; for (int i = 0; i < k; i++) sum += lat[i];
        double e2e_mean = (double)host_tsc_to_ns(sum) / k;

        int64_t ins = plat_cha_at(&dw, home_sock, target_cha, SLOT_INS)
                    - plat_cha_at(&di, home_sock, target_cha, SLOT_INS);
        int64_t occ = plat_cha_at(&dw, home_sock, target_cha, SLOT_OCC)
                    - plat_cha_at(&di, home_sock, target_cha, SLOT_OCC);
        int64_t clk = plat_cha_at(&dw, home_sock, target_cha, SLOT_CLK);
        double period = clk > 0 ? wall_w / (double)clk : 0;     /* ns per uncore tick */
        double res = (ins > 0 && period > 0) ? (double)occ / (double)ins * period : -1;

        stat_add(&st_e2e, e2e);
        stat_add(&st_mean, e2e_mean);
        stat_add(&st_ins, (double)ins);
        if (res >= 0) {
            stat_add(&st_res, res);
            stat_add(&st_front, e2e_mean - res);
            if (period > 0) stat_add(&st_mhz, 1e3 / period);
        }
    }
    free(lat);
    out->cha = target_cha; out->n_lines = nv;
    out->e2e_med = stat_mean(&st_e2e); out->e2e_mean = stat_mean(&st_mean);
    out->residency = stat_mean(&st_res); out->front = stat_mean(&st_front);
    out->uncore_mhz = stat_mean(&st_mhz); out->ins = (long)stat_mean(&st_ins);
    return 0;
}

/* ------ device read per CHA (FPGA-frame AR->R, corner b = CXL_R-nc) ------ */

/* For each bucketed line: clflush to I (hold SF-miss), then issue `iters`
 * device RdCurr reads (TGEN_HINT_RD_NC, target_hdm=0 — these are host-DRAM
 * lines). All lines in the bucket hash to the SAME home CHA, so the
 * home-CHA -> CXL-bridge mesh route is constant; the only spread is DRAM
 * page/bank. Returns the median device AR->R in ns (FPGA frame, NO T_floor),
 * or -1 if no read succeeded. */
static double measure_cha_dev(tgen_handle_t *hg, volatile uint64_t **vas, int nv,
                              int iters, int *out_n, int *out_err)
{
    int cap = nv * iters; if (cap < 1) cap = 1;
    /* uint64_t (not the FPGA's native uint32_t) so the sample array feeds
     * plat_dist_u64 directly — one percentile definition, no local cmp_u32. */
    uint64_t *cyc = malloc((size_t)cap * sizeof *cyc);
    if (!cyc) { *out_n = 0; *out_err = nv; return -1; }
    int n = 0, err = 0;
    for (int i = 0; i < nv; i++) {
        uintptr_t pa = virt_to_phys((void *)vas[i]);
        if (!pa) { err++; continue; }
        _mm_clflush((void *)vas[i]); _mm_mfence();   /* hold SF-miss / I-state */
        for (int r = 0; r < iters; r++) {
            tgen_status_t st = TGEN_STATUS_INVALID; uint32_t c = 0;
            int rc = tgen_run_read_timed(hg, (uint64_t)pa, TGEN_HINT_RD_NC,
                                         /*target_hdm=*/0, &st, &c);
            if (rc != 0 || st != TGEN_STATUS_SUCCESS) { err++; tgen_reset(hg); continue; }
            cyc[n++] = c;
        }
    }
    double med = -1;
    if (n > 0) { plat_dist_t d; plat_dist_u64(cyc, (size_t)n, &d);
                 med = (double)tgen_cycles_to_ns((uint32_t)d.p50); }
    free(cyc);
    *out_n = n; *out_err = err;
    return med;
}

/* ------ main ----------------------------------------------------------- */

static void usage(const char *a0)
{
    fprintf(stderr,
        "Usage: sudo %s [--cpu N] [--node N] [--pages N] [--min-lines N]\n"
        "            [--max-lines N] [--k N] [--passes N] [--residency on|off]\n"
        "            [--dev-read on|off] [--dev-iters N] [--bdf BDF] [--csv PATH]\n"
        "  defaults: cpu=0 node=node(cpu) pages=16 min-lines=6 max-lines=16\n"
        "            k=4000 passes=4 residency=on dev-read=off dev-iters=8\n"
        "            bdf=0000:bd:00.1\n", a0);
}

int main(int argc, char **argv)
{
    int cpu = 0, node = -1, pages = 16, min_lines = 6, max_lines = 16;
    int k = 4000, passes = 4, residency = 1;
    int dev_read = 0, dev_iters = 8;
    const char *bdf = "0000:bd:00.1";
    const char *csv_path = NULL;

    for (int i = 1; i < argc; i++) {
        if      (!strcmp(argv[i], "--cpu")        && i+1 < argc) cpu = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--node")       && i+1 < argc) node = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--pages")      && i+1 < argc) pages = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--min-lines")  && i+1 < argc) min_lines = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--max-lines")  && i+1 < argc) max_lines = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--k")          && i+1 < argc) k = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--passes")     && i+1 < argc) passes = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--residency")  && i+1 < argc) residency = !strcmp(argv[++i], "on");
        else if (!strcmp(argv[i], "--dev-read")   && i+1 < argc) dev_read = !strcmp(argv[++i], "on");
        else if (!strcmp(argv[i], "--dev-iters")  && i+1 < argc) dev_iters = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--bdf")        && i+1 < argc) bdf = argv[++i];
        else if (!strcmp(argv[i], "--csv")        && i+1 < argc) csv_path = argv[++i];
        else { usage(argv[0]); return 2; }
    }
    if (passes < 1 || passes > MAX_PASSES) { fprintf(stderr,"--passes 1..%d\n",MAX_PASSES); return 2; }
    if (max_lines < min_lines) max_lines = min_lines;

    if (plat_cpu_pin(cpu) != 0) { perror("pin"); return 1; }
    host_timer_calibrate();
    if (node < 0) node = numa_node_of_cpu(cpu);
    if (node < 0) node = 0;
    int home_sock = plat_cpu_pkg(cpu);
    if (home_sock < 0) home_sock = 0;
    if (home_sock != node)
        fprintf(stderr, "[warn] cpu%d is on socket %d but home node=%d — for a "
                "clean local read keep --node on the requester's socket\n",
                cpu, home_sock, node);

    /* pin + ramp the core clock so the TSC bracket is not downclocked */
    plat_cpu_freq_pin(cpu);
    { uint64_t fl = plat_cpu_pin_and_ramp(cpu);
      if (fl == 0) { fprintf(stderr, "pin cpu %d failed\n", cpu); return 1; }
      fprintf(stderr, "# freq: cpu%d ramped; bracket floor=%lu ns\n",
              cpu, (unsigned long)host_tsc_to_ns(fl)); }
    long long pf = plat_cpu_prefetch_disable(cpu);

    /* one MSR fd per package, opened by plat_cha against that package's first
     * CPU. Fall back to one socket on a 1S box. */
    g_cha = plat_cha_open(MAX_SOCKETS);
    g_nsock = MAX_SOCKETS;
    if (!g_cha) { g_cha = plat_cha_open(1); g_nsock = 1; }
    if (!g_cha) {
        fprintf(stderr, "open msr failed (sudo? modprobe msr?)\n");
        plat_cpu_freq_restore_all();
        return 1;
    }
    if (home_sock >= g_nsock) home_sock = 0;
    /* Uncore ratio min=max so a mesh-hop latency is not modulated by uncore
     * DVFS — the residency/period would otherwise jitter. 0 = "this part's
     * current max ratio", which is what the local uncore_pin() used. */
    plat_cha_uncore_pin(g_cha, 0);

    /* optional device-read leg (corner b = S1.S1_I.CXL_R-nc): open the traffic
     * generator. BAR must be armed (setpci COMMAND=0x006) by the Python wrapper. */
    tgen_handle_t hg; int hg_open = 0;
    if (dev_read) {
        if (check_pcie_command(bdf) != 0) {
            fprintf(stderr, "[dev] BAR not armed — disabling --dev-read\n");
            dev_read = 0;
        } else if (tgen_open(&hg, bdf) != 0) {
            fprintf(stderr, "[dev] tgen_open(%s) failed — disabling --dev-read\n", bdf);
            dev_read = 0;
        } else {
            hg_open = 1; tgen_reset(&hg);
            fprintf(stderr, "# dev-read on: bdf=%s iters/line=%d hint=RdCurr(nc) "
                            "target_hdm=0 (FPGA frame, no T_floor)\n", bdf, dev_iters);
        }
    }

    /* candidate lines: contiguous pages on the home node */
    size_t bytes = (size_t)pages * PAGE_SIZE;
    char *buf = numa_alloc_onnode(bytes, node);
    if (!buf) { fprintf(stderr, "alloc %zu failed\n", bytes); return 1; }
    madvise(buf, bytes, MADV_NOHUGEPAGE); mlock(buf, bytes);
    memset(buf, 0xA5, bytes);                       /* fault in */
    int ncand = pages * (int)LINES_PAGE;
    volatile uint64_t **cand = malloc((size_t)ncand * sizeof *cand);
    int *cand_cha = malloc((size_t)ncand * sizeof *cand_cha);
    for (int i = 0; i < ncand; i++)
        cand[i] = (volatile uint64_t *)(buf + (size_t)i * LINE_SIZE);

    printf("[cha_mesh] cpu=%d node=%d home_sock=%d pages=%d candidates=%d "
           "k=%d passes=%d residency=%s\n", cpu, node, home_sock, pages, ncand,
           k, passes, residency ? "on" : "off");

    /* phase 1: hammer every candidate to its home CHA */
    cha_program(TOR_UMASK_IA, TOR_XTRA_IA);
    int per_cha[PLAT_CHA_MAX]; for (int i = 0; i < PLAT_CHA_MAX; i++) per_cha[i] = 0;
    int localized = 0;
    for (int i = 0; i < ncand; i++) {
        cand_cha[i] = line_home_cha(cand[i], home_sock, HAMMER_K);
        if (cand_cha[i] >= 0) { per_cha[cand_cha[i]]++; localized++; }
    }
    int ncha_ok = 0;
    for (int c = 0; c < PLAT_CHA_MAX; c++) if (per_cha[c] >= min_lines) ncha_ok++;
    printf("[cha_mesh] localized %d/%d lines; %d CHA(s) have >= %d lines\n",
           localized, ncand, ncha_ok, min_lines);

    FILE *csv = NULL;
    if (csv_path) {
        csv = fopen(csv_path, "w");
        if (csv) fprintf(csv, "cha,n_lines,e2e_med_ns,e2e_mean_ns,residency_ns,"
                              "front_ns,tor_ins,uncore_mhz,dev_med_ns,dev_n,dev_err\n");
        else fprintf(stderr, "[warn] cannot open --csv %s\n", csv_path);
    }

    /* phase 2: measure each populated CHA. The home socket is reprogrammed with
     * the demand-read filter for the residency cut. */
    if (residency)
        cha_program(TOR_UMASK_IA, TOR_XTRA_IA_MISS_DRD_LOCAL);

    printf("\n  cha  n   e2e_med  e2e_mean   R_req   front  uncore  tor_ins    dev_ns\n");
    volatile uint64_t **lines = malloc((size_t)max_lines * sizeof *lines);
    for (int c = 0; c < PLAT_CHA_MAX; c++) {
        if (per_cha[c] < min_lines) continue;
        int nv = 0;
        for (int i = 0; i < ncand && nv < max_lines; i++)
            if (cand_cha[i] == c) lines[nv++] = cand[i];

        cha_result_t res;
        if (residency) {
            if (measure_cha(lines, nv, c, home_sock, k, passes, &res) != 0) continue;
        } else {
            /* latency-only: a single WORK pass, no PMON residency */
            uint64_t *lat = malloc((size_t)k * sizeof *lat);
            (void)plat_cpu_ramp();
            double wall_w = work_window(lines, nv, k, lat); (void)wall_w;
            plat_dist_t d; plat_dist_u64(lat, (size_t)k, &d);
            uint64_t sum = 0; for (int i = 0; i < k; i++) sum += lat[i];
            res.cha = c; res.n_lines = nv;
            res.e2e_med = (double)host_tsc_to_ns((uint64_t)d.p50);
            res.e2e_mean = (double)host_tsc_to_ns(sum) / k;
            res.residency = -1; res.front = -1; res.uncore_mhz = -1; res.ins = 0;
            free(lat);
        }
        res.dev_med_ns = -1; res.dev_n = 0; res.dev_err = 0;
        if (dev_read)
            res.dev_med_ns = measure_cha_dev(&hg, lines, nv, dev_iters,
                                             &res.dev_n, &res.dev_err);

        printf("  %3d %3d  %7.1f  %8.1f  %6.1f  %6.1f  %6.0f  %7ld  %8.1f\n",
               res.cha, res.n_lines, res.e2e_med, res.e2e_mean,
               res.residency, res.front, res.uncore_mhz, res.ins, res.dev_med_ns);
        fflush(stdout);
        if (csv)
            fprintf(csv, "%d,%d,%.1f,%.1f,%.1f,%.1f,%ld,%.0f,%.1f,%d,%d\n",
                    res.cha, res.n_lines, res.e2e_med, res.e2e_mean,
                    res.residency, res.front, res.ins, res.uncore_mhz,
                    res.dev_med_ns, res.dev_n, res.dev_err);
    }

    if (csv) fclose(csv);
    free(lines); free(cand); free(cand_cha);
    munlock(buf, bytes); numa_free(buf, bytes);
    plat_cpu_prefetch_restore(cpu, pf);

    if (hg_open) tgen_close(&hg);
    /* plat_cha_close restores the uncore ratio, REOPENS the freeze shutter and
     * closes the fds — a tool that exits frozen zeroes every uncore counter on
     * the box for every later tool. */
    plat_cha_close(g_cha);
    /* The local version never undid its cpufreq pin, so a run left the machine
     * with scaling_min == scaling_max after exit. */
    plat_cpu_freq_restore_all();
    return 0;
}
