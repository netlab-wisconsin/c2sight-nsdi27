/**
 * File: src/experiments/latency_breakdown/imc_cas_corner.c
 * Author: Peichen Guo (harness scaffolded with Claude)
 * Email: pguo36@wisc.edu
 * Description:
 *   Part A of device_dram_residual_mesh_route.md — the iMC-CAS speculation /
 *   count test that event_07's gate skipped. Sustains a high-iteration loop of
 *   ONE corner so `perf stat -e uncore_imc/cas_count_read/` can price the DRAM
 *   reads per op. The key trick: a device RdCurr (TGEN_HINT_RD_NC) is
 *   *non-caching*, so repeated device reads of one line never hit a device cache
 *   and always reach the host home CHA — a naturally sustained stream of either
 *   SF-miss (no host holder, line flushed to I) or SF-hit (a host core holds the
 *   line in S/E and the device forwards) reads, with no eviction-set gymnastics.
 *
 *   Modes (host-DRAM lines on @node; target_hdm=0 unless [home]=HDM):
 *     dev_sfmiss  : flush all lines to I, then loop device RdCurr reads -> DRAM.
 *                   (corner b = S1.S1_I.CXL_R-nc)
 *     dev_sfhit   : a host core (@cpu) holds all lines in L2 (re-touched each
 *                   pass), then loop device RdCurr reads -> SF-hit forward.
 *                   (corner a = S1.S1_S.CXL_R-nc)
 *     host_sfmiss : host clflush+read loop -> demand DRAM (sanity vs imc_cas).
 *     idle        : L1-only spin (ambient-CAS baseline over a matched op count).
 *
 *   Bucket-6 DRAM-home CAS gate (events 11/22/27) — device-held line read by host:
 *     m_holder    : device installs every line MODIFIED via a write hint
 *                   (TGEN_HINT_WR_OWNED, RdOwnNoData/DCOH->M); then the host core
 *                   (@cpu) reads them -> dirty snoop-forward + writeback. Expect
 *                   cas_count_read/op DOWN, cas_count_write/op UP vs e_holder.
 *     e_holder    : device installs every line EXCLUSIVE via TGEN_HINT_RD_OWNED;
 *                   then the host core reads them (clean forward / DRAM).
 *
 *   Bucket-3 directory-write CAS gate (event 12) — cross-socket re-share:
 *     xsock_dir   : an S0 host core holds an S0-home line in S (two host sharers),
 *                   then the S1 device reads it RdShared each pass -> the line is
 *                   newly S0+S1 cross-socket shared -> the home commits the
 *                   in-memory directory back to DRAM (one CAS_COUNT.WR/op). Pass
 *                   <node>=0 and <cpu>= an S0 core.
 *     xsock_remote: control — every line is pre-shared S0+S1 once (warm-up), so the
 *                   measured device RdShared finds it ALREADY cross-socket shared
 *                   (no new transition). Subtract from xsock_dir for the
 *                   non-directory write floor.
 *
 *   Home-DRAM read-count gate (does the home re-read DRAM after the snoop
 *   response?) — four-arm differential, M2M IMC_READS (event 0x24) per op:
 *     dev_i_shared: no-holder RdShared twin (corner S1.CXL_R-shared) — flush all
 *                   lines to I once, then loop device RdShared. Baseline vs
 *                   xsock_dir (holder-shared, corner S1.S0_S.CXL_R-shared).
 *     xsock_nc    : background control — same S0-S holder pair + per-pass re-warm
 *                   as xsock_dir, but the device reads RdCurr (home never waits on
 *                   the snoop). Pairs with dev_sfmiss so the holder-side ambient
 *                   (re-warm refetches, co-sharer misses) differences away:
 *                   answer = (xsock_dir − dev_i_shared) − (xsock_nc − dev_sfmiss).
 *
 *   [home] = S1 (host DRAM on @node, target_hdm=0, default) | HDM (device HDM,
 *   target_hdm=1 — MANDATORY for HDM PAs or the DCOH MSHR wedges; the HDM node is
 *   auto-discovered via hdm_discover()). Covers the HDM.*_M.* corners.
 *   NOTE: uncore_imc CAS counts the HOST iMC only. For [home]=HDM the writeback
 *   crosses CXL.mem to device HDM (invisible to host iMC ~= ambient) — the real
 *   HDM-DRAM gate is the hdm_monitor AW-beat trace (bucket-6 main path / Gap D),
 *   not this perf instrument; [home]=HDM here is provided for completeness only.
 *
 *   Wrap in: sudo perf stat -a -x , -e uncore_imc/cas_count_read/ -- \
 *            sudo bin/imc_cas_corner <mode> <ops_millions> <cpu> <node> \
 *                                    [bdf] [nlines] [cosharer_cpu] [home]
 *   The tool also reports the FPGA-frame average device read ns per mode on
 *   stderr (a built-in corner-construction check: dev_sfhit should be ~100 ns
 *   FASTER than dev_sfmiss if the host hold really makes it an SF-hit forward).
 *
 *   Needs root (MMIO BAR2, mlock, /proc/self/pagemap). BAR must be armed
 *   (setpci COMMAND=0x006) before any device mode.
 */
#include <immintrin.h>
#include <numa.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

#include <pthread.h>

#include "platform/plat_cpu.h"
#include "platform/plat_timer.h"
#include "device/traffic_generator.h"
#include "device/hdm_discover.h"
#include "util.h"

#define LINE 64u
#define PAGE 4096u
#define LPP  (PAGE / LINE)        /* 64 lines per page */

static volatile uint64_t g_sink;
static volatile int      g_run;          /* co-sharer holder run flag */
static char             *g_buf;          /* shared buffer base for the holder */
static int               g_nlines;

/* Pin a core that HOLDS lines, and ramp it. Both threads in this tool hold:
 * the main core touches each page immediately before the device reads it, and
 * the co-sharer keeps every line resident. A holder left at 800 MHz answers
 * the device's snoop at DRAM class, which turns the "SF-hit forward" corner
 * back into a DRAM read — the exact corner this tool exists to price, and the
 * failure is silent (see plat_cpu.h trap (a)). Reports the achieved bracket
 * floor on stderr so the operator can see whether the ramp took. */
static void pin_hold(const char *who, int cpu)
{
    uint64_t fl = plat_cpu_pin_and_ramp(cpu);
    if (fl == 0) { fprintf(stderr, "[warn] pin %s cpu%d failed\n", who, cpu); return; }
    fprintf(stderr, "# freq: %s cpu%d ramped; bracket floor=%lu ns (turbo ~22)\n",
            who, cpu, (unsigned long)host_tsc_to_ns(fl));
}

/* Co-sharer: a SECOND host core that continuously reads every line, so together
 * with the main core's per-page touch the line is held in SHARED (S) by two host
 * agents -> a real SF-hit with an F forwarder (corner a). A single E holder does
 * NOT forward (the home sources clean-exclusive data from DRAM); two S sharers do. */
static void *cosharer(void *arg)
{
    int c = *(int *)arg; pin_hold("cosharer", c);
    uint64_t s = 0;
    while (g_run)
        for (int i = 0; i < g_nlines; i++)
            s += *(volatile uint64_t *)(g_buf + (size_t)i * LINE);
    g_sink += s;
    return NULL;
}

int main(int argc, char **argv)
{
    if (argc < 5) {
        fprintf(stderr, "usage: %s "
                "<dev_sfmiss|dev_sfhit|host_sfmiss|idle|m_holder|e_holder|"
                "xsock_dir|xsock_remote|xsock_nc|dev_i_shared> <ops_millions> <cpu> <node> "
                "[bdf] [nlines] [cosharer_cpu] [home: S1|HDM]\n", argv[0]);
        return 2;
    }
    const char *mode = argv[1];
    long ops  = (long)(atof(argv[2]) * 1e6);
    int  cpu  = atoi(argv[3]);
    int  node = atoi(argv[4]);
    const char *bdf = (argc > 5) ? argv[5] : "0000:bd:00.1";
    int  nlines = (argc > 6) ? atoi(argv[6]) : 8192;   /* 512 KB: fits the 2 MB L2 */
    int  cpu2 = (argc > 7) ? atoi(argv[7]) : cpu + 2;  /* co-sharer core (same socket) */
    const char *home = (argc > 8) ? argv[8] : "S1";    /* S1 = host DRAM, HDM = device */
    int  npages = (nlines + (int)LPP - 1) / (int)LPP;
    nlines = npages * (int)LPP;

    int is_dev    = !strncmp(mode, "dev", 3);
    int is_ishared= !strcmp(mode, "dev_i_shared");  /* no-holder RdShared twin */
    int is_sfmiss = !strcmp(mode, "dev_sfmiss") || !strcmp(mode, "host_sfmiss")
                    || is_ishared;
    int is_sfhit  = !strcmp(mode, "dev_sfhit");
    int is_hostm  = !strcmp(mode, "host_sfmiss");
    int is_idle   = !strcmp(mode, "idle");
    int is_mhold  = !strcmp(mode, "m_holder");
    int is_ehold  = !strcmp(mode, "e_holder");
    int is_holder = is_mhold || is_ehold;          /* device installs, host reads */
    int is_xdir   = !strcmp(mode, "xsock_dir");
    int is_xrem   = !strcmp(mode, "xsock_remote");
    int is_xnc    = !strcmp(mode, "xsock_nc");     /* holder pair, RdCurr control */
    int is_xsock  = is_xdir || is_xrem || is_xnc;  /* host holds S0-S, device reads */
    int need_tgen = is_dev || is_holder || is_xsock;
    if (!is_dev && !is_hostm && !is_idle && !is_holder && !is_xsock) {
        fprintf(stderr, "bad mode %s\n", mode); return 2;
    }

    /* HDM home: allocate from the device HDM node and drive target_hdm=1 on every
     * device op (mandatory for HDM PAs; misdriving wedges the DCOH MSHR). */
    int is_hdm = !strcmp(home, "HDM");
    int thdm   = is_hdm ? 1 : 0;
    if (strcmp(home, "S1") != 0 && !is_hdm) {
        fprintf(stderr, "bad home %s (expect S1 or HDM)\n", home); return 2;
    }

    host_timer_calibrate();   /* plat_cpu_ramp needs ticks->ns to read its floor */
    pin_hold("main", cpu);
    size_t bytes = (size_t)npages * PAGE;
    int hnode = node;
    char *buf;
    if (is_hdm) {
        if (hdm_discover(&hnode) != 0) {
            fprintf(stderr, "hdm_discover failed; falling back to node %d\n", node);
            hnode = node;
        }
        buf = hdm_alloc(bytes, hnode);
        if (!buf) { perror("hdm_alloc"); return 1; }
    } else {
        buf = numa_alloc_onnode(bytes, node);
        if (!buf) { perror("numa_alloc_onnode"); return 1; }
    }
    madvise(buf, bytes, MADV_NOHUGEPAGE); mlock(buf, bytes);
    memset(buf, 0xA5, bytes);                          /* fault in */
    if (is_hdm) {
        for (int p = 0; p < npages; p++)
            if (hdm_verify_page(buf + (size_t)p * PAGE, hnode) != 0) {
                fprintf(stderr, "HDM page %d not on node %d (spilled)\n", p, hnode);
                return 1;
            }
    }

    uint64_t *ppa = malloc((size_t)npages * sizeof *ppa);
    for (int p = 0; p < npages; p++) {
        uintptr_t pa = virt_to_phys(buf + (size_t)p * PAGE);
        if (!pa) { fprintf(stderr, "virt_to_phys page %d failed\n", p); return 1; }
        ppa[p] = (uint64_t)pa;
    }

    tgen_handle_t hg; int hgo = 0;
    if (need_tgen) {
        if (check_pcie_command(bdf) != 0) return 1;
        if (tgen_open(&hg, bdf) != 0) { perror("tgen_open"); return 1; }
        hgo = 1; tgen_reset(&hg);
    }

    long passes = ops / nlines; if (passes < 1) passes = 1;
    long done = 0, devreads = 0; int err = 0;
    unsigned long long devcyc = 0;

    /* SF-miss modes start from I-state (flush everyone). RdCurr is non-caching so
     * the device reads keep it I; the host_sfmiss loop re-flushes each line.
     * dev_i_shared caches in the device, but 8192 lines (512 KB) thrash the small
     * DCOH cache, so steady-state reads still reach the home (check dev_avg_ns
     * ~= the corner e2e, not D_int) — same dynamics as the xsock arms. */
    if (is_sfmiss) {
        for (int i = 0; i < nlines; i++) _mm_clflush(buf + (size_t)i * LINE);
        _mm_mfence();
    }

    /* SF-hit and xsock: launch the co-sharer so the lines are held in S by TWO
     * host cores (a single E holder does not forward / is not a true S sharer).
     * For xsock_* this keeps the S0-home line in S0-S while the S1 device reads. */
    pthread_t hth; int have_holder = 0;
    if (is_sfhit || is_xsock) {
        g_buf = buf; g_nlines = nlines; g_run = 1;
        if (pthread_create(&hth, NULL, cosharer, &cpu2) == 0) have_holder = 1;
        else fprintf(stderr, "[warn] cosharer thread failed; S-hold degrades to E-hold\n");
    }

    /* xsock_remote control: pre-share every line cross-socket ONCE (host touch +
     * device RdShared) so the measured loop reads lines that are ALREADY S0+S1
     * shared -> no new directory transition. xsock_dir skips this, so each measured
     * device read is the line's fresh cross-socket share. */
    if (is_xrem && hgo) {
        for (int p = 0; p < npages; p++) {
            uint64_t s = 0; char *pg = buf + (size_t)p * PAGE;
            for (int j = 0; j < (int)LPP; j++)
                s += *(volatile uint64_t *)(pg + (size_t)j * LINE);
            g_sink += s; _mm_mfence();
            tgen_status_t st = TGEN_STATUS_INVALID; uint32_t c = 0;
            int rc = tgen_run_read_batch_timed(&hg, ppa[p], LPP, LINE,
                                               TGEN_HINT_RD_SHARED, thdm, &st, &c);
            if (rc != 0 || st != TGEN_STATUS_SUCCESS) tgen_reset(&hg);
        }
    }

    for (long pass = 0; pass < passes; pass++) {
        if (is_idle) {
            uint64_t x = 0;
            for (int i = 0; i < nlines; i++) x += g_sink;   /* L1-only, no DRAM */
            g_sink += x; done += nlines; continue;
        }
        if (is_hostm) {
            uint64_t s = 0;
            for (int i = 0; i < nlines; i++) {
                char *L = buf + (size_t)i * LINE;
                _mm_clflush(L); _mm_mfence();
                s += *(volatile uint64_t *)L;               /* host demand DRAM */
            }
            g_sink += s; done += nlines; continue;
        }
        if (is_holder) {
            /* device installs the line M (write hint) or E (RdOwn), then the host
             * core reads it. The install invalidates the host's prior copy, so the
             * host read is a fresh miss that snoops the device: m_holder forwards
             * dirty data + writes it back (CAS_COUNT.WR up, CAS_COUNT.RD down);
             * e_holder forwards clean / sources from DRAM. */
            for (int p = 0; p < npages; p++) {
                tgen_status_t st = TGEN_STATUS_INVALID; uint32_t c = 0;
                int rc;
                if (is_mhold)
                    rc = tgen_run_write_fence_batch_timed(&hg, ppa[p], 0xD1DEADull,
                                                          0, LPP, LINE,
                                                          TGEN_HINT_WR_OWNED, thdm,
                                                          &st, &c);
                else /* e_holder */
                    rc = tgen_run_read_batch_timed(&hg, ppa[p], LPP, LINE,
                                                   TGEN_HINT_RD_OWNED, thdm, &st, &c);
                if (rc != 0 || st != TGEN_STATUS_SUCCESS) { err++; tgen_reset(&hg); continue; }
                devcyc += c; devreads += LPP;
                uint64_t s = 0; char *pg = buf + (size_t)p * PAGE;
                for (int j = 0; j < (int)LPP; j++)
                    s += *(volatile uint64_t *)(pg + (size_t)j * LINE);  /* host read */
                g_sink += s; _mm_mfence();
            }
            done += nlines; continue;
        }
        if (is_xsock) {
            /* host (@cpu + cosharer) holds the S0-home line in S; the S1 device
             * reads it RdShared -> newly S0+S1 cross-socket shared -> the home
             * commits the in-memory directory to DRAM (xsock_dir). For xsock_remote
             * the line was pre-shared above, so this is the no-transition floor. */
            for (int p = 0; p < npages; p++) {
                if (is_xdir || is_xnc) {                    /* re-warm host hold */
                    uint64_t s = 0; char *pg = buf + (size_t)p * PAGE;
                    for (int j = 0; j < (int)LPP; j++)
                        s += *(volatile uint64_t *)(pg + (size_t)j * LINE);
                    g_sink += s; _mm_mfence();
                }
                tgen_status_t st = TGEN_STATUS_INVALID; uint32_t c = 0;
                int rc = tgen_run_read_batch_timed(&hg, ppa[p], LPP, LINE,
                                                   is_xnc ? TGEN_HINT_RD_NC
                                                          : TGEN_HINT_RD_SHARED,
                                                   thdm, &st, &c);
                if (rc != 0 || st != TGEN_STATUS_SUCCESS) { err++; tgen_reset(&hg); continue; }
                devcyc += c; devreads += LPP;
            }
            done += nlines; continue;
        }
        /* device modes: one serialized RdCurr batch per 4 KB page (the 64 lines
         * of a page are physically contiguous, so addr+i*64 is valid). For SF-hit
         * the host core touches the page IMMEDIATELY before the device reads it, so
         * the line is guaranteed L2-resident -> the device read is a cache forward
         * (interleaving avoids the steady-state eviction that a touch-all-then-
         * read-all pass suffers). */
        for (int p = 0; p < npages; p++) {
            if (is_sfhit) {
                uint64_t s = 0; char *pg = buf + (size_t)p * PAGE;
                for (int j = 0; j < (int)LPP; j++)
                    s += *(volatile uint64_t *)(pg + (size_t)j * LINE);
                g_sink += s; _mm_mfence();
            }
            tgen_status_t st = TGEN_STATUS_INVALID; uint32_t c = 0;
            int rc = tgen_run_read_batch_timed(&hg, ppa[p], LPP, LINE,
                                               is_ishared ? TGEN_HINT_RD_SHARED
                                                          : TGEN_HINT_RD_NC,
                                               thdm, &st, &c);
            if (rc != 0 || st != TGEN_STATUS_SUCCESS) { err++; tgen_reset(&hg); continue; }
            devcyc += c; devreads += LPP;
        }
        done += nlines;
    }

    if (have_holder) { g_run = 0; pthread_join(hth, NULL); }
    if (hgo) tgen_close(&hg);
    double dev_avg_ns = devreads ? (double)devcyc * 2.5 / (double)devreads : -1;  /* 1 cyc = 2.5 ns @400MHz */
    fprintf(stderr, "# mode=%s home=%s ops=%ld passes=%ld nlines=%d cosharer_cpu=%d "
            "devops=%ld err=%d dev_avg_ns=%.1f\n", mode, home, done, passes, nlines,
            (is_sfhit || is_xsock) ? cpu2 : -1, devreads, err, dev_avg_ns);
    printf("%ld\n", done);   /* ops actually done, for the perf driver's CAS/op */

    munlock(buf, bytes);
    if (is_hdm) hdm_free(buf, bytes); else numa_free(buf, bytes);
    free(ppa);
    return 0;
}
