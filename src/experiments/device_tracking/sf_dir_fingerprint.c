/**
 * File: src/experiments/device_tracking/sf_dir_fingerprint.c
 * Author: Peichen Guo (harness scaffolded with Claude)
 * Email: pguo36@wisc.edu
 * Description:
 *   T4 of doc/opened_issues/s_r_insights.md — the iMC write fingerprint
 *   that separates "device tracked by in-memory directory" from "device
 *   tracked by an on-die snoop filter (SF)".
 *
 *   Principle: SPR's in-memory directory stores its tracking bits in DRAM
 *   ECC, so a tracking *update* on a clean read becomes a DRAM **write**
 *   (visible as iMC CAS_COUNT.WR with no data being written). An on-die SF
 *   updates nothing in DRAM. So a read-only stream that forces per-line
 *   tracking updates fingerprints the structure:
 *
 *       WR ~= RD  on the stream  -> in-memory directory updated per line
 *       WR ~= 0   on the stream  -> tracking is on-die only (SF)
 *
 *   This binary only generates the traffic windows; the perf bracketing is
 *   done by the wrapper (python/sf_dir_fingerprint.py) around the FIRE
 *   phase, using a stdin-gated protocol:
 *
 *       setup (alloc + clflush, noisy)        <- not measured
 *       print "READY ..."; wait for stdin     <- wrapper starts perf
 *       FIRE phase (the measured window)
 *       print "FIRED ..."; wait for stdin     <- wrapper stops perf
 *       exit
 *
 *   Modes (--mode):
 *     idle      FIRE = sleep --idle-sec. Noise floor.
 *     hostread  FIRE = this process (pinned to an S1 core) loads every line
 *               of the S0-homed buffer once. Remote-socket reads are known
 *               to update the in-memory directory -> positive control that
 *               the WR fingerprint methodology works.
 *     devread   FIRE = traffic generator reads every line, one tgen command
 *               per 4 KiB page (times=64, stride=64), --hint selects:
 *                 curr    RdCurr, non-allocating -> no tracking bit should
 *                         be set -> negative control.
 *                 shared  RdShared, fills DCOH in S -> sets the device
 *                         tracking bit -> THE TEST.
 *                 own     RdOwn -> E/M variant, for follow-ups.
 *                 m       WR_OWNED (is_write) -> device dirty-M holder.
 *
 *   The buffer is numa-bound to --node (default 0 = the home socket under
 *   test) and clflushed so every FIRE-phase access starts clean in DRAM.
 *   The process pins itself to --pin-cpu (default 40, an S1 core) so its
 *   own incidental traffic lands on S1's iMCs, not the measured S0 ones.
 *
 *   Usage:
 *     sudo ./bin/sf_dir_fingerprint [BDF] --mode devread --hint shared \
 *          [--pages N] [--node 0] [--pin-cpu 40] [--idle-sec 3]
 *     (--hint m = device WRITE seed -> dirty-M holder; seedread/devread only)
 */

#include <errno.h>
#include <immintrin.h>
#include <numa.h>
#include <sched.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>

#include "platform/plat_cli.h"
#include "platform/plat_cpu.h"
#include "platform/plat_mem.h"
#include "platform/plat_timer.h"
#include "device/traffic_generator.h"
#include "util.h"

#define PAGE_SIZE      4096u
#define LINE_SIZE      64u
#define LINES_PER_PAGE (PAGE_SIZE / LINE_SIZE)   /* 64 */

/* CLOCK_MONOTONIC milliseconds. Kept local: the FIRE window's elapsed_ms is
 * wall-clock bookkeeping for the wrapper, not a measurement, and there is no
 * L0 equivalent of the old sr_now_ms(). */
static double now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec * 1e3 + (double)ts.tv_nsec / 1e6;
}

int main(int argc, char *argv[])
{
    const char *bdf   = "0000:bd:00.1";
    const char *mode  = "devread";
    const char *hint  = "shared";
    unsigned    pages = 2048;          /* 8 MiB, 131072 lines */
    int         node  = 0;
    int         cpu   = 40;            /* socket-1 core: keep our noise off S0 */
    int         idle_sec = 3;

    for (int i = 1; i < argc; i++) {
        if      (argv[i][0] != '-' && i == 1)            bdf   = argv[i];
        else if (!strcmp(argv[i], "--mode")     && i+1 < argc) mode = argv[++i];
        else if (!strcmp(argv[i], "--hint")     && i+1 < argc) hint = argv[++i];
        else if (!strcmp(argv[i], "--pages")    && i+1 < argc) pages = (unsigned)atoi(argv[++i]);
        else if (!strcmp(argv[i], "--node")     && i+1 < argc) node = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--pin-cpu")  && i+1 < argc) cpu  = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--idle-sec") && i+1 < argc) idle_sec = atoi(argv[++i]);
        else { fprintf(stderr, "unknown arg: %s\n", argv[i]); return 1; }
    }

    int is_dev  = !strcmp(mode, "devread");
    int is_host = !strcmp(mode, "hostread");
    int is_idle = !strcmp(mode, "idle");
    int is_seedread = !strcmp(mode, "seedread");
    if (!is_dev && !is_host && !is_idle && !is_seedread) {
        fprintf(stderr, "--mode must be devread|hostread|idle|seedread\n");
        return 1;
    }
    int need_tgen = is_dev || is_seedread;

    uint8_t tgen_hint = TGEN_HINT_RD_SHARED;
    int     seed_is_write = 0;   /* --hint m: device WRITE seed -> dirty-M holder */
    if (need_tgen) {
        if      (!strcmp(hint, "curr"))   tgen_hint = TGEN_HINT_RD_NC;
        else if (!strcmp(hint, "shared")) tgen_hint = TGEN_HINT_RD_SHARED;
        else if (!strcmp(hint, "own"))    tgen_hint = TGEN_HINT_RD_OWNED;
        else if (!strcmp(hint, "m"))    { tgen_hint = TGEN_HINT_WR_OWNED; seed_is_write = 1; }
        else { fprintf(stderr, "--hint must be curr|shared|own|m\n"); return 1; }
    }

    /* The FIRE window's host loads (hostread / seedread) ARE the measurement,
     * and its elapsed_ms sizes the wrapper's perf window, so this core is a
     * measuring core: pin AND ramp. Both happen before the READY handshake,
     * so the ramp's load spin never lands inside the counted window.
     * host_timer_calibrate() first, because plat_cpu_ramp needs a calibrated
     * TSC to recognise that it has reached the top P-state. */
    host_timer_calibrate();
    uint64_t floor_ticks = plat_cpu_pin_and_ramp(cpu);
    if (floor_ticks == 0)
        fprintf(stderr, "[warn] sched_setaffinity(%d) failed: %s\n",
                cpu, strerror(errno));
    else if (host_tsc_to_ns(floor_ticks) > PLAT_CPU_TURBO_FLOOR_NS)
        fprintf(stderr, "[warn] cpu %d bracket floor %lu ns > %llu ns — core "
                "downclocked; the FIRE window will be longer than it should "
                "be and ambient CAS noise scales with it\n",
                cpu, (unsigned long)host_tsc_to_ns(floor_ticks),
                (unsigned long long)PLAT_CPU_TURBO_FLOOR_NS);

    /* ---- setup: S0-homed buffer, every line clean in DRAM -------------
     * 4 KiB pages, stated explicitly rather than implied by MADV_NOHUGEPAGE:
     * page size decides the physical layout of the working set, and
     * plat_buf_alloc refuses to silently fall back to a different one. It
     * also verifies every page landed on @node, which numa_alloc_onnode did
     * not. */
    size_t bytes = (size_t)pages * PAGE_SIZE;
    plat_buf_t tbuf;
    if (plat_buf_alloc(&tbuf, bytes, node, PLAT_PAGE_4K) != 0) {
        fprintf(stderr, "plat_buf_alloc failed\n"); return 1;
    }
    char *buf = (char *)tbuf.base;

    uint64_t *pa = malloc(pages * sizeof(uint64_t));
    if (!pa) { perror("malloc"); return 1; }
    unsigned resolved = 0;
    for (unsigned p = 0; p < pages; p++) {
        pa[p] = plat_virt_to_phys(buf + (size_t)p * PAGE_SIZE);
        if (pa[p] == 0) {
            fprintf(stderr, "virt_to_phys failed at page %u (root?)\n", p);
            return 1;
        }
        resolved++;
    }
    for (size_t off = 0; off < bytes; off += LINE_SIZE)
        _mm_clflush(buf + off);
    _mm_mfence();

    tgen_handle_t h;
    if (need_tgen) {
        if (check_pcie_command(bdf) != 0) return 1;
        if (tgen_open(&h, bdf) != 0) {
            fprintf(stderr, "tgen_open failed\n");
            return 1;
        }
    }

    printf("READY mode=%s hint=%s pages=%u lines=%u node=%d pin_cpu=%d phys_first=0x%lx\n",
           mode, need_tgen ? hint : "-", resolved, resolved * LINES_PER_PAGE,
           node, cpu, pa[0]);
    fflush(stdout);
    plat_cli_wait_stdin();

    /* ---- FIRE (the perf-bracketed window) ------------------------------ */
    double t0 = now_ms();
    unsigned ok = 0, fail = 0;
    uint64_t checksum = 0;

    if (is_idle) {
        sleep((unsigned)idle_sec);
    } else if (is_host) {
        for (unsigned p = 0; p < pages; p++)
            for (unsigned l = 0; l < LINES_PER_PAGE; l++)
                checksum += *(volatile uint64_t *)
                    (buf + (size_t)p * PAGE_SIZE + (size_t)l * LINE_SIZE);
        ok = pages;
    } else if (is_seedread) {
        /* Per page: device RdShared the page (device -> S: builds the
         * CXL_S corner state), then THIS host core (pinned to --pin-cpu)
         * reads its 64 lines once. Each host load misses -> the buffer's
         * DRAM-owning socket reads dir+data and snoops the device. Done
         * page-at-a-time so the device only ever holds 64 lines (4 KiB),
         * well under its host-mem cache capacity, so every read really is
         * of a device-S-resident line. The seed's own iMC traffic cancels
         * when differencing pin_cpu=S0 vs pin_cpu=S1 (identical seeding);
         * the residual is the remote-vs-local host-read DRAM accesses.
         * With --hint m the seed is a device WRITE (WR_OWNED) leaving lines
         * dirty-M instead of clean-S. */
        for (unsigned p = 0; p < pages; p++) {
            tgen_config_t cfg = {
                .address       = pa[p],
                .pattern       = 0,
                .pattern_delta = 0,
                .times         = LINES_PER_PAGE,
                .stride        = LINE_SIZE,
                .cache_hint    = tgen_hint,
                .is_write      = seed_is_write,
                .target_hdm    = 0,
            };
            tgen_status_t st = TGEN_STATUS_INVALID;
            uint32_t cycles = 0;
            int rc = tgen_run_timed(&h, &cfg, &st, &cycles);
            if (rc != 0 || st != TGEN_STATUS_SUCCESS) {
                fail++;
                fprintf(stderr, "[seedread] page %u seed FAILED (rc=%d st=%s) — aborting\n",
                        p, rc, tgen_status_str(st));
                break;
            }
            for (unsigned l = 0; l < LINES_PER_PAGE; l++)
                checksum += *(volatile uint64_t *)
                    (buf + (size_t)p * PAGE_SIZE + (size_t)l * LINE_SIZE);
            ok++;
        }
    } else { /* devread */
        for (unsigned p = 0; p < pages; p++) {
            tgen_config_t cfg = {
                .address       = pa[p],
                .pattern       = 0,
                .pattern_delta = 0,
                .times         = LINES_PER_PAGE,
                .stride        = LINE_SIZE,
                .cache_hint    = tgen_hint,
                .is_write      = seed_is_write,
                .target_hdm    = 0,        /* host DRAM PA: hdm bit MUST be 0 */
            };
            tgen_status_t st = TGEN_STATUS_INVALID;
            uint32_t cycles = 0;
            int rc = tgen_run_timed(&h, &cfg, &st, &cycles);
            if (rc == 0 && st == TGEN_STATUS_SUCCESS) ok++;
            else {
                fail++;
                fprintf(stderr, "[devread] page %u FAILED (rc=%d st=%s) — aborting fire loop\n",
                        p, rc, tgen_status_str(st));
                break;
            }
        }
    }

    double t1 = now_ms();
    printf("FIRED ok=%u fail=%u lines=%u elapsed_ms=%.1f checksum=0x%lx\n",
           ok, fail, ok * LINES_PER_PAGE, t1 - t0, checksum);
    fflush(stdout);
    plat_cli_wait_stdin();

    if (need_tgen) tgen_close(&h);
    plat_buf_free(&tbuf);
    free(pa);
    return fail ? 2 : 0;
}
