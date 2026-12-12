/**
 * File: src/experiments/latency_breakdown/holder_dist_probe.c
 * Author: Peichen Guo (harness scaffolded with Claude)
 * Email: pguo36@wisc.edu
 * Description:
 *   Bucket 5 follow-up (events 20 snoop issue / 21 clean downgrade / 24
 *   invalidate): the E-holder downgrade read costs a ~36 ns bundle over a
 *   clean-S read (Bucket 5, 2026-07-02), and the bundle = snoop issue +
 *   mesh route to the holder + holder demote service + response return.
 *   None of those has a PMON latency counter; like event 6, the ROUTE part
 *   is *variation across positions*. This probe varies the one variable the
 *   methodology allows: WHICH core holds the E line, with the requester
 *   core, home CHA (PA-bucketed), socket, and data source held fixed.
 *
 *   Method:
 *     1. Allocate candidate lines on the home node. Hammer each (read+clflush,
 *        argmax TOR_INSERTS.IA — the verified PA->CHA readout used by
 *        cha_mesh_probe / --cha-bucket) to learn its home CHA; group by CHA;
 *        keep the top --arms CHAs (or an explicit --cha list).
 *     2. Per (home CHA, holder core h): a holder thread pinned to h rebuilds
 *        E on each line just before the requester's timed read:
 *          requester: CLFLUSH line; signal BUILD
 *          holder(h): load line (cold miss -> E on h); signal READY
 *          requester: timed load  -> SnpData to h, E->S/F downgrade (~82 ns)
 *        The flag line is quiet during the timed load (holder spins on its
 *        own S copy). k samples cycling the bucket's lines; median/p25/p75.
 *     3. Per arm, a holder-parked BASELINE (clflush + read = DRAM I-read
 *        ~114) sanity-checks the lines, and a gate flags each holder point:
 *        med in the snoop regime (55..105) = a real cross-core downgrade;
 *        ~22 = requester hit (BUG); ~114 = holder build failed (MISS).
 *     4. (Analysis, python) swing = max-min of medians across holders =
 *        the ROUTE share of the bundle (a bound: nearest holder != zero
 *        route). Orderings across two home-CHA arms and across a second
 *        requester (--req-cpu 28 invocation) separate CHA<->holder route
 *        from holder->requester data-return geometry, exactly like the
 *        bucket-1 cross-requester flip. NOT ns/hop (no coordinate map).
 *
 *   PMON is used ONLY for the hammer phase; the measurement is pure TSC.
 *   Core clocks pinned+ramped (freqpin) on the requester and every holder;
 *   uncore ratio pinned; prefetchers disabled on both sides of each arm.
 *   Unfreezes PMON on exit (the 0x2ff0 gotcha). Host-only, needs root.
 *
 *   Usage:
 *     sudo bin/holder_dist_probe [--req-cpu N] [--node N] [--pages N]
 *          [--min-lines N] [--max-lines N] [--k N] [--arms N] [--cha C0,C1]
 *          [--csv PATH]
 *     defaults: req-cpu=4 node=node(req-cpu) pages=16 min-lines=8
 *               max-lines=16 k=3000 arms=2
 */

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
#include "platform/plat_pmon_cha.h"
#include "platform/plat_stats.h"

#define LINE_SIZE   64u
#define PAGE_SIZE   4096u
#define LINES_PAGE  (PAGE_SIZE / LINE_SIZE)   /* 64 */
#define MAX_SOCKETS PLAT_CHA_SOCKETS
#define NUM_SLOTS   PLAT_CHA_SLOTS
#define HAMMER_K    64
#define MAX_ARMS    4
#define MAX_HOLDERS 64
#define WARMUP_K    256

enum { SLOT_OCC = 0, SLOT_INS, SLOT_CLK, SLOT_IA_ALL };

/* The one CHA PMON handle — fds, active map, freeze shutter, uncore-ratio pin
 * and the 48-bit mask on every counter difference all live in plat_pmon_cha.
 * PMON is used ONLY for the phase-1 PA->CHA hammer; the measurement is TSC. */
static plat_cha_t *g_cha;
static int         g_nsock;

/* ------ topology ---------------------------------------------------- */

/* Package id comes from plat_cpu. core_id does not: plat_cpu exposes package
 * topology only, and this probe needs the physical-core id to skip the
 * requester's HT sibling (a sibling shares L1/L2, so it answers with a HIT,
 * not a snoop). */
static int cpu_core_id(int cpu)
{
    char path[160];
    snprintf(path, sizeof(path), "/sys/devices/system/cpu/cpu%d/topology/core_id",
             cpu);
    FILE *fp = fopen(path, "r");
    if (!fp) return -1;
    int v = -1;
    if (fscanf(fp, "%d", &v) != 1) v = -1;
    fclose(fp);
    return v;
}

/* one primary (first-sibling) cpu per physical core of @pkg, excluding the
 * requester's core (its HT sibling shares L1/L2 -> a hit, not a snoop). */
static int holders_of_pkg(int pkg, int req_cpu, int *out, int cap)
{
    int seen_core[512]; memset(seen_core, 0, sizeof seen_core);
    int req_core = cpu_core_id(req_cpu);
    int n = 0;
    for (int cpu = 0; cpu < 4096 && n < cap; cpu++) {
        int p = plat_cpu_pkg(cpu);
        if (p < 0) break;
        if (p != pkg) continue;
        int c = cpu_core_id(cpu);
        if (c < 0 || c >= 512 || seen_core[c]) continue;
        seen_core[c] = 1;
        if (c == req_core) continue;
        out[n++] = cpu;
    }
    return n;
}

/* ------ per-CHA PMON (hammer phase only) ---------------------------- */

/* Encodings VERBATIM from plat_msr.h. TOR_XTRA_* are raw [57:32] fields, so
 * they must be shifted by TOR_XTRA_SHIFT before entering umask_ext, which
 * plat_cha_program ORs in unchanged. */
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

/* Home CHA of one line (verbatim cha_mesh_probe hammer). Inactive CHAs read
 * back 0, so scanning all PLAT_CHA_MAX slots gives the same argmax the old
 * active-CHA filter did. */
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

/* ------ holder thread protocol -------------------------------------- */

/* cmd: 0 idle, 1 build (load g_line -> E on holder), 2 ready, 3 exit.
 * g_line is published before the release store on g_cmd. During the timed
 * read the holder spins on its own S copy of the flag line -> mesh-quiet. */
static _Atomic int           g_cmd;
static volatile uint64_t    *g_line;
static _Atomic int           g_holder_up;
static uint64_t             *g_build_ticks;   /* holder-side build-load ticks */
static _Atomic int           g_build_n;

static void *holder_fn(void *arg)
{
    int cpu = (int)(intptr_t)arg;
    /* Pin AND RAMP before signalling ready: an un-ramped (800 MHz) holder both
     * inflates its own build bracket (~110 ns floor) and — the real hazard —
     * SLOWS ITS SNOOP RESPONSE, dragging the E-forward path up to DRAM-class
     * (the [[project_s_state_timing_artifacts]] downclock trap, holder-side).
     * plat_cpu_freq_pin(cpu) sysfs was set by main; this busy-ramp waits until
     * the bracket floor actually reaches the ramped value. */
    if (plat_cpu_pin_and_ramp(cpu) == 0)
        fprintf(stderr, "[warn] holder pin cpu%d failed\n", cpu);
    atomic_store_explicit(&g_holder_up, 1, memory_order_release);
    host_op_result_t r;
    for (;;) {
        int c = atomic_load_explicit(&g_cmd, memory_order_acquire);
        if (c == 1) {
            host_load_cacheable(g_line, &r);      /* cold miss -> E on this core */
            _mm_mfence();
            /* self-report the build: ~DRAM ticks = a real fresh E install;
             * ~L1 ticks = a stale copy survived (protocol bug tell) */
            int n = atomic_load_explicit(&g_build_n, memory_order_relaxed);
            g_build_ticks[n] = r.latency_ticks;
            atomic_store_explicit(&g_build_n, n + 1, memory_order_relaxed);
            atomic_store_explicit(&g_cmd, 2, memory_order_release);
        } else if (c == 3) {
            break;
        } else {
            _mm_pause();
        }
    }
    return NULL;
}

/* ------ one (home CHA, holder) point --------------------------------- */

typedef struct { double med, p25, p75, mn; } lat_stats_t;

/* plat_dist_u64 sorts a COPY, so @lat keeps sample order. Nothing here relies
 * on it being sorted afterwards: `lat` is fully overwritten by the next point,
 * and g_build_ticks is re-filled from index 0 on every run_holder_point(). */
static void lat_reduce(const uint64_t *lat, int k, lat_stats_t *o)
{
    plat_dist_t d;
    plat_dist_u64(lat, (size_t)k, &d);
    o->med = (double)host_tsc_to_ns((uint64_t)d.p50);
    o->p25 = (double)host_tsc_to_ns((uint64_t)d.p25);
    o->p75 = (double)host_tsc_to_ns((uint64_t)d.p75);
    o->mn  = (double)host_tsc_to_ns((uint64_t)d.min);
}

/* E-holder timed reads: k samples cycling @nv lines, holder rebuilds E per
 * sample. Requester must already be pinned. Returns 0, stats in @o (timed
 * read) and @ob (holder-side build load — the E-install proof). */
static int run_holder_point(volatile uint64_t **vas, int nv, int holder_cpu,
                            int k, uint64_t *lat, lat_stats_t *o, lat_stats_t *ob)
{
    atomic_store(&g_holder_up, 0);
    atomic_store(&g_cmd, 0);
    atomic_store(&g_build_n, 0);
    pthread_t th;
    if (pthread_create(&th, NULL, holder_fn, (void *)(intptr_t)holder_cpu) != 0)
        return -1;
    while (!atomic_load_explicit(&g_holder_up, memory_order_acquire)) _mm_pause();

    host_op_result_t r;
    for (int i = -WARMUP_K; i < k; i++) {
        volatile uint64_t *va = vas[(i < 0 ? -i : i) % nv];
        _mm_clflush((void *)va);
        _mm_mfence();
        g_line = va;
        atomic_store_explicit(&g_cmd, 1, memory_order_release);
        while (atomic_load_explicit(&g_cmd, memory_order_acquire) != 2) _mm_pause();
        atomic_store_explicit(&g_cmd, 0, memory_order_relaxed);
        host_load_cacheable(va, &r);              /* SnpData -> holder, E->S */
        if (i >= 0) lat[i] = r.latency_ticks;
    }
    atomic_store_explicit(&g_cmd, 3, memory_order_release);
    pthread_join(th, NULL);
    lat_reduce(lat, k, o);
    /* reduce the LAST k build samples (skip the warmup prefix) */
    int bn = atomic_load(&g_build_n);
    int off = bn > k ? bn - k : 0;
    lat_reduce(g_build_ticks + off, bn - off, ob);
    return 0;
}

/* Holder-parked baseline: clflush + timed read = local DRAM I-read (~114). */
static void run_baseline(volatile uint64_t **vas, int nv, int k, uint64_t *lat,
                         lat_stats_t *o)
{
    host_op_result_t r;
    for (int i = -WARMUP_K; i < k; i++) {
        volatile uint64_t *va = vas[(i < 0 ? -i : i) % nv];
        _mm_clflush((void *)va);
        _mm_mfence();
        host_load_cacheable(va, &r);
        if (i >= 0) lat[i] = r.latency_ticks;
    }
    lat_reduce(lat, k, o);
}

static const char *gate_of(double med)
{
    if (med < 40.0)  return "HIT?";    /* requester served itself — bug     */
    if (med > 105.0) return "MISS?";   /* holder build failed — DRAM read   */
    return "SNOOP";
}

/* ------ main ---------------------------------------------------------- */

static void usage(const char *a0)
{
    fprintf(stderr,
        "Usage: sudo %s [--req-cpu N] [--node N] [--pages N] [--min-lines N]\n"
        "            [--max-lines N] [--k N] [--arms N] [--cha C0,C1,..] [--csv PATH]\n"
        "  defaults: req-cpu=4 node=node(req-cpu) pages=16 min-lines=8\n"
        "            max-lines=16 k=3000 arms=2\n"
        "  --cha: force explicit home-CHA arm(s) (match a previous run's arms\n"
        "         when comparing requesters); default = top-N CHAs by line count\n",
        a0);
}

int main(int argc, char **argv)
{
    int req_cpu = 4, node = -1, pages = 16, min_lines = 8, max_lines = 16;
    int k = 3000, arms = 2, reverse = 0;
    int cha_forced[MAX_ARMS], n_forced = 0;
    int holders_forced[MAX_HOLDERS], nh_forced = 0;
    const char *csv_path = NULL;

    for (int i = 1; i < argc; i++) {
        if      (!strcmp(argv[i], "--req-cpu")   && i+1 < argc) req_cpu = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--node")      && i+1 < argc) node = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--pages")     && i+1 < argc) pages = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--min-lines") && i+1 < argc) min_lines = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--max-lines") && i+1 < argc) max_lines = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--k")         && i+1 < argc) k = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--arms")      && i+1 < argc) arms = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--reverse"))                 reverse = 1;
        else if (!strcmp(argv[i], "--cha")       && i+1 < argc) {
            char *tok = strtok(argv[++i], ",");
            while (tok && n_forced < MAX_ARMS) { cha_forced[n_forced++] = atoi(tok); tok = strtok(NULL, ","); }
        }
        else if (!strcmp(argv[i], "--holders")   && i+1 < argc) {
            char *tok = strtok(argv[++i], ",");
            while (tok && nh_forced < MAX_HOLDERS) { holders_forced[nh_forced++] = atoi(tok); tok = strtok(NULL, ","); }
        }
        else if (!strcmp(argv[i], "--csv")       && i+1 < argc) csv_path = argv[++i];
        else { usage(argv[0]); return 2; }
    }
    if (arms < 1 || arms > MAX_ARMS) { fprintf(stderr, "--arms 1..%d\n", MAX_ARMS); return 2; }
    if (n_forced) arms = n_forced;
    if (max_lines < min_lines) max_lines = min_lines;

    if (plat_cpu_pin(req_cpu) != 0) { perror("pin"); return 1; }
    host_timer_calibrate();
    if (node < 0) node = numa_node_of_cpu(req_cpu);
    if (node < 0) node = 0;
    int home_sock = plat_cpu_pkg(req_cpu);
    if (home_sock < 0) home_sock = 0;
    if (home_sock != node)
        fprintf(stderr, "[warn] req cpu%d on socket %d but node=%d — this probe "
                "wants the on-die shape (same-socket home)\n", req_cpu, home_sock, node);

    /* clock hygiene: requester pinned+ramped now; holders pinned per arm */
    plat_cpu_freq_pin(req_cpu);
    { uint64_t fl = plat_cpu_pin_and_ramp(req_cpu);
      if (fl == 0) { fprintf(stderr, "pin cpu %d failed\n", req_cpu); return 1; }
      fprintf(stderr, "# freq: req cpu%d ramped; bracket floor=%lu ns\n",
              req_cpu, (unsigned long)host_tsc_to_ns(fl)); }
    long long pf_req = plat_cpu_prefetch_disable(req_cpu);

    g_cha = plat_cha_open(MAX_SOCKETS);
    g_nsock = MAX_SOCKETS;
    if (!g_cha) { g_cha = plat_cha_open(1); g_nsock = 1; }
    if (!g_cha) {
        fprintf(stderr, "open msr failed (sudo? modprobe msr?)\n");
        plat_cpu_prefetch_restore(req_cpu, pf_req);
        plat_cpu_freq_restore_all();
        return 1;
    }
    if (home_sock >= g_nsock) home_sock = 0;
    plat_cha_uncore_pin(g_cha, 0);   /* 0 = this part's current max ratio */

    int holders[MAX_HOLDERS];
    int nh;
    if (nh_forced) {
        nh = nh_forced;
        memcpy(holders, holders_forced, (size_t)nh * sizeof holders[0]);
    } else {
        nh = holders_of_pkg(home_sock, req_cpu, holders, MAX_HOLDERS);
    }
    if (nh < 1) { fprintf(stderr, "only %d holder cores found\n", nh); return 1; }
    if (reverse)
        for (int i = 0; i < nh / 2; i++) {
            int t = holders[i]; holders[i] = holders[nh-1-i]; holders[nh-1-i] = t;
        }

    /* candidate lines on the home node */
    size_t bytes = (size_t)pages * PAGE_SIZE;
    char *buf = numa_alloc_onnode(bytes, node);
    if (!buf) { fprintf(stderr, "alloc %zu failed\n", bytes); return 1; }
    madvise(buf, bytes, MADV_NOHUGEPAGE); mlock(buf, bytes);
    memset(buf, 0xA5, bytes);
    int ncand = pages * (int)LINES_PAGE;
    volatile uint64_t **cand = malloc((size_t)ncand * sizeof *cand);
    int *cand_cha = malloc((size_t)ncand * sizeof *cand_cha);
    for (int i = 0; i < ncand; i++)
        cand[i] = (volatile uint64_t *)(buf + (size_t)i * LINE_SIZE);

    printf("[holder_dist] req_cpu=%d node=%d home_sock=%d holders=%d "
           "pages=%d candidates=%d k=%d arms=%d\n",
           req_cpu, node, home_sock, nh, pages, ncand, k, arms);

    /* phase 1: hammer to home CHA (PMON used only here) */
    cha_program(TOR_UMASK_IA, TOR_XTRA_IA);
    int per_cha[PLAT_CHA_MAX]; for (int i = 0; i < PLAT_CHA_MAX; i++) per_cha[i] = 0;
    int localized = 0;
    for (int i = 0; i < ncand; i++) {
        cand_cha[i] = line_home_cha(cand[i], home_sock, HAMMER_K);
        if (cand_cha[i] >= 0) { per_cha[cand_cha[i]]++; localized++; }
    }
    plat_cha_shutter(g_cha, 1);   /* measurement is pure TSC; unfreeze at exit */
    printf("[holder_dist] localized %d/%d lines\n", localized, ncand);

    /* pick arms: forced list, else top-N CHAs by line count */
    int arm_cha[MAX_ARMS];
    if (n_forced) {
        for (int a = 0; a < arms; a++) {
            arm_cha[a] = cha_forced[a];
            if (per_cha[cha_forced[a]] < min_lines) {
                fprintf(stderr, "forced cha%d has %d lines < %d — add --pages\n",
                        cha_forced[a], per_cha[cha_forced[a]], min_lines);
                return 1;
            }
        }
    } else {
        int used[PLAT_CHA_MAX]; memset(used, 0, sizeof used);
        for (int a = 0; a < arms; a++) {
            int best = -1, bv = -1;
            for (int c = 0; c < PLAT_CHA_MAX; c++)
                if (!used[c] && per_cha[c] > bv) { bv = per_cha[c]; best = c; }
            if (best < 0 || bv < min_lines) { arms = a; break; }
            used[best] = 1; arm_cha[a] = best;
        }
        if (arms == 0) { fprintf(stderr, "no CHA has >= %d lines\n", min_lines); return 1; }
    }

    FILE *csv = NULL;
    if (csv_path) {
        csv = fopen(csv_path, "w");
        if (csv) fprintf(csv, "req_cpu,home_cha,holder_cpu,n_lines,k,"
                              "med_ns,p25_ns,p75_ns,min_ns,build_med_ns,"
                              "base_i_med_ns,gate\n");
        else fprintf(stderr, "[warn] cannot open --csv %s\n", csv_path);
    }

    uint64_t *lat = malloc((size_t)k * sizeof *lat);
    g_build_ticks = malloc((size_t)(k + WARMUP_K + 8) * sizeof *g_build_ticks);
    volatile uint64_t **lines = malloc((size_t)max_lines * sizeof *lines);

    for (int a = 0; a < arms; a++) {
        int c = arm_cha[a], nv = 0;
        for (int i = 0; i < ncand && nv < max_lines; i++)
            if (cand_cha[i] == c) lines[nv++] = cand[i];

        lat_stats_t base;
        run_baseline(lines, nv, k, lat, &base);
        printf("\n[arm %d] home_cha=%d n_lines=%d  baseline I-read med=%.1f "
               "[%.1f,%.1f] min=%.1f\n", a, c, nv, base.med, base.p25, base.p75, base.mn);
        printf("  holder    med    p25    p75    min  build  gate\n");

        for (int h = 0; h < nh; h++) {
            int hc = holders[h];
            /* Every holder gets its own cpufreq pin. The old freqpin.c capped
             * the table at 2 cpus and silently dropped every pin past index 1,
             * so from the third holder on this loop measured a downclocked
             * snoop responder; plat_cpu sizes the table to the host. */
            plat_cpu_freq_pin(hc);
            long long pf_h = plat_cpu_prefetch_disable(hc);
            lat_stats_t st, bst;
            if (run_holder_point(lines, nv, hc, k, lat, &st, &bst) != 0) {
                fprintf(stderr, "holder cpu%d failed\n", hc);
                plat_cpu_prefetch_restore(hc, pf_h);
                continue;
            }
            plat_cpu_prefetch_restore(hc, pf_h);
            const char *g = gate_of(st.med);
            /* build gate: the holder's own load must be a fresh install
             * (DRAM-class), not a stale hit — else the E never existed */
            if (bst.med < 40.0) g = "STALE";
            printf("  cpu%-4d %6.1f %6.1f %6.1f %6.1f %6.1f  %s\n",
                   hc, st.med, st.p25, st.p75, st.mn, bst.med, g);
            fflush(stdout);
            if (csv)
                fprintf(csv, "%d,%d,%d,%d,%d,%.1f,%.1f,%.1f,%.1f,%.1f,%.1f,%s\n",
                        req_cpu, c, hc, nv, k, st.med, st.p25, st.p75, st.mn,
                        bst.med, base.med, g);
        }
        /* re-pin the requester after per-holder work (paranoia) */
        plat_cpu_pin(req_cpu);
    }

    if (csv) fclose(csv);
    free(lat); free(lines); free(cand); free(cand_cha);
    /* restores the uncore ratio, REOPENS the shutter (0x2ff0 gotcha), closes fds */
    plat_cha_close(g_cha);
    plat_cpu_prefetch_restore(req_cpu, pf_req);
    plat_cpu_freq_restore_all();
    return 0;
}
