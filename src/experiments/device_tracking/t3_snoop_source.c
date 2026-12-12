/**
 * File: src/experiments/device_tracking/t3_snoop_source.c
 * Author: Peichen Guo (harness scaffolded with Claude)
 * Email: pguo36@wisc.edu
 * Description:
 *   T3 of doc/opened_issues/s_r_insights.md — WHICH SOCKET issues the
 *   device snoop on the forced-snoop corners?
 *
 *   The two-structure model (§4.1) predicts: for `CXL_S.S1_R` (~454 ns) the
 *   snoop is issued by the DEVICE socket's (S1) uncore presence filter, not
 *   by the home (S0); and for `CXL_S.S0_R` (~117 ns) nobody snoops at all.
 *   A home-directory-driven model predicts the snoop comes from S0 in both.
 *
 *   The binary creates the corner and runs a measured read loop; the
 *   wrapper (python/t3_snoop_source.py) brackets the FIRE window with
 *   per-socket CHA PMON (unc_cha_snoops_sent.all etc.). Protocol is the
 *   stdin-gated one from sf_dir_fingerprint.
 *
 *   Corners (--corner):
 *     baseline  lines Invalid everywhere -> clean read reference
 *     cxl_s     device RdShared every line first (batch, times=64/page) ->
 *               device holds S. Capped at 16 pages = 1024 lines = 64 KiB so
 *               the whole working set stays resident in the device cache
 *               (T1: capacity eviction starts somewhere above 64 KiB).
 *   Reader: --read-cpu 40 (S1) or e.g. 2 (S0). Buffer homed on --node.
 *
 *   The read loop visits lines in an LCG permutation (defeats the streaming
 *   prefetcher so each line is a demand miss) and reports median/p25/p75 ns
 *   as a sanity check against the known corner levels (454 / 290 / 117).
 *
 *   Usage:
 *     sudo bin/t3_snoop_source [BDF] --corner cxl_s --read-cpu 40
 *          [--pages 16] [--node 0] [--ctl-cpu 1]
 */

#include <errno.h>
#include <fcntl.h>
#include <immintrin.h>
#include <numa.h>
#include <numaif.h>
#include <sched.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

#include "platform/plat_cli.h"
#include "platform/plat_cpu.h"
#include "platform/plat_mem.h"
#include "platform/plat_ops.h"
#include "platform/plat_stats.h"
#include "platform/plat_timer.h"
#include "device/traffic_generator.h"
#include "util.h"

#define PAGE_SIZE 4096u
#define LINE_SIZE 64u

int main(int argc, char *argv[])
{
    const char *bdf = "0000:bd:00.1";
    const char *corner = "cxl_s";
    unsigned pages = 16, rounds = 64;
    int node = 0, read_cpu = 40, ctl_cpu = 1;

    for (int i = 1; i < argc; i++) {
        if      (argv[i][0] != '-' && i == 1) bdf = argv[i];
        else if (!strcmp(argv[i], "--corner")   && i+1 < argc) corner = argv[++i];
        else if (!strcmp(argv[i], "--pages")    && i+1 < argc) pages = (unsigned)atoi(argv[++i]);
        else if (!strcmp(argv[i], "--rounds")   && i+1 < argc) rounds = (unsigned)atoi(argv[++i]);
        else if (!strcmp(argv[i], "--node")     && i+1 < argc) node = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--read-cpu") && i+1 < argc) read_cpu = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--ctl-cpu")  && i+1 < argc) ctl_cpu = atoi(argv[++i]);
        else { fprintf(stderr, "unknown arg: %s\n", argv[i]); return 1; }
    }
    int seed_dev = !strcmp(corner, "cxl_s");
    if (!seed_dev && strcmp(corner, "baseline")) {
        fprintf(stderr, "--corner must be baseline|cxl_s\n");
        return 1;
    }
    if (seed_dev && pages > 16) {
        /* per round; the round's working set must stay device-resident */
        fprintf(stderr, "[t3] cxl_s capped at 16 pages/round; clamping\n");
        pages = 16;
    }
    if (rounds < 1) rounds = 1;

    if (numa_available() < 0) { fprintf(stderr, "libnuma unavailable\n"); return 1; }
    /* Control thread: tgen MMIO and the wrapper handshake only. The timed
     * core is read_cpu, pinned AND ramped once per round below. */
    if (plat_cpu_pin(ctl_cpu) != 0)
        fprintf(stderr, "[warn] pin ctl cpu failed\n");
    host_timer_calibrate();

    /* One fresh region per round: fire-phase signal accumulates over
     * rounds x pages x 64 lines without ever re-reading a line.
     * 4 KiB pages, stated explicitly: both the DCOH and the host snoop
     * filter are physically indexed, so page size is an experiment variable.
     * plat_buf_alloc also VERIFIES the node per page and fails hard on a
     * mis-bind, which the old numa_alloc_onnode + unchecked mlock did not. */
    size_t bytes = (size_t)rounds * pages * PAGE_SIZE;
    unsigned nlines = pages * (PAGE_SIZE / LINE_SIZE);   /* per round */
    plat_buf_t tbuf;
    if (plat_buf_alloc(&tbuf, bytes, node, PLAT_PAGE_4K) != 0) {
        fprintf(stderr, "plat_buf_alloc failed\n"); return 1;
    }
    char *buf = (char *)tbuf.base;

    unsigned npages_total = rounds * pages;
    uint64_t *pa = malloc((size_t)npages_total * sizeof(uint64_t));
    for (unsigned p = 0; p < npages_total; p++) {
        pa[p] = plat_virt_to_phys(buf + (size_t)p * PAGE_SIZE);
        if (!pa[p]) { fprintf(stderr, "virt_to_phys failed\n"); return 1; }
    }
    for (size_t off = 0; off < bytes; off += LINE_SIZE)
        _mm_clflush(buf + off);
    _mm_mfence();

    tgen_handle_t h;
    int tgen_is_open = 0;
    if (seed_dev) {
        if (check_pcie_command(bdf) != 0) return 1;
        if (tgen_open(&h, bdf) != 0) { fprintf(stderr, "tgen_open failed\n"); return 1; }
        tgen_is_open = 1;
    }

    /* Verify the buffer really landed on the requested node — a silent
     * mis-bind flips home and invalidates every prediction. */
    int got_node = -1;
    if (get_mempolicy(&got_node, NULL, 0, buf, MPOL_F_NODE | MPOL_F_ADDR) != 0)
        got_node = -1;

    printf("READY corner=%s pages=%u rounds=%u lines_total=%u node=%d "
           "got_node=%d read_cpu=%d\n",
           corner, pages, rounds, nlines * rounds, node, got_node, read_cpu);
    fflush(stdout);
    plat_cli_wait_stdin();

    /* FIRE: per round, (a) seed this round's fresh pages device-S, with the
     * wrapper's perf counting DISABLED (control-fd), (b) handshake, then the
     * permuted single-load sweep with counting ENABLED. step odd -> coprime
     * with power-of-two nlines -> full coverage. Prefetchers off on the
     * read CPU so the latency sanity metric is honest. */
    long long pf_orig = plat_cpu_prefetch_disable(read_cpu);
    if (pf_orig < 0)
        fprintf(stderr, "[warn] could not disable prefetchers on cpu %d\n", read_cpu);
    uint64_t *ticks = malloc((size_t)nlines * rounds * sizeof(uint64_t));
    unsigned step = (nlines * 5) / 8 | 1;
    unsigned fired = 0;
    host_op_result_t r;
    for (unsigned rd = 0; rd < rounds; rd++) {
        char *rbuf = buf + (size_t)rd * pages * PAGE_SIZE;
        if (seed_dev) {
            int fail = 0;
            for (unsigned p = 0; p < pages; p++) {
                tgen_config_t cfg = {
                    .address = pa[rd * pages + p],
                    .times = PAGE_SIZE / LINE_SIZE, .stride = LINE_SIZE,
                    .cache_hint = TGEN_HINT_RD_SHARED,
                    .is_write = 0, .target_hdm = 0,
                };
                tgen_status_t st; uint32_t cyc;
                if (tgen_run_timed(&h, &cfg, &st, &cyc) != 0 ||
                    st != TGEN_STATUS_SUCCESS) {
                    fprintf(stderr, "seed r%u p%u failed (%s)\n",
                            rd, p, tgen_status_str(st));
                    fail = 1;
                    break;
                }
            }
            if (fail) break;
        }
        /* Pin AND ramp the reading core BEFORE the handshake — i.e. before the
         * wrapper enables perf. The ramp is a spin of real cacheable loads on
         * a private line, so it must not sit inside the counted window. Done
         * every round, not only round 0: the thread has just come back from
         * ctl_cpu and this core may have dropped a P-state. (The old
         * sr_warmup_op_cpu() spun 1 ms on round 0 only — the PCU wants ~2.5 s
         * of sustained load, so it never actually ramped anything.) */
        uint64_t floor_ticks = plat_cpu_pin_and_ramp(read_cpu);
        if (floor_ticks == 0)
            fprintf(stderr, "[warn] pin read cpu failed\n");
        else if (host_tsc_to_ns(floor_ticks) > PLAT_CPU_TURBO_FLOOR_NS)
            fprintf(stderr, "[warn] round %u: read cpu %d bracket floor %lu ns "
                    "> %llu ns — core downclocked, distrust median_ns\n",
                    rd, read_cpu, (unsigned long)host_tsc_to_ns(floor_ticks),
                    (unsigned long long)PLAT_CPU_TURBO_FLOOR_NS);

        printf("SEEDED %u\n", rd);     /* wrapper: perf enable, then poke */
        fflush(stdout);
        plat_cli_wait_stdin();

        for (unsigned i = 0; i < nlines; i++) {
            unsigned idx = (unsigned)(((uint64_t)i * step) % nlines);
            host_load_cacheable(
                (volatile uint64_t *)(rbuf + (size_t)idx * LINE_SIZE), &r);
            ticks[fired++] = r.latency_ticks;
        }
        plat_cpu_pin(ctl_cpu);
        printf("READROUND %u\n", rd);  /* wrapper: perf disable, then poke */
        fflush(stdout);
        plat_cli_wait_stdin();
    }
    plat_cpu_prefetch_restore(read_cpu, pf_orig);

    /* p50 is bit-identical to the old sorted[n/2]; p25/p75 can differ by one
     * RANK (nearest-rank vs the old n/4 and 3n/4) — see README, "Known blind
     * spots". plat_dist_u64 copies before sorting, so `ticks` is untouched. */
    plat_dist_t d;
    plat_dist_u64(ticks, (size_t)fired, &d);
    printf("FIRED lines=%u median_ns=%lu p25_ns=%lu p75_ns=%lu\n",
           fired,
           (unsigned long)host_tsc_to_ns((uint64_t)d.p50),
           (unsigned long)host_tsc_to_ns((uint64_t)d.p25),
           (unsigned long)host_tsc_to_ns((uint64_t)d.p75));
    fflush(stdout);
    plat_cli_wait_stdin();

    if (tgen_is_open) tgen_close(&h);
    plat_buf_free(&tbuf);
    free(pa);
    free(ticks);
    return 0;
}
