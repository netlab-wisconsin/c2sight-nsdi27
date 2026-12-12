/**
 * File: src/experiments/host_line_state/host_s_evict_probe.c
 * Author: Peichen Guo (harness scaffolded with Claude)
 * Email: pguo36@wisc.edu
 * Description:
 *   Pre-flight for Experiment 2 (doc/closed_issues/host_s_read_home_asymmetry.md):
 *   can we drop ONE host socket's clean shared/exclusive copy of a line by
 *   cache-replacement, without the CXL device and without clflush (which is a
 *   GLOBAL flush)? The whole device-free S construction hinges on one fact:
 *
 *     when a core evicts a CLEAN line from its 2 MB L2, does the line leave the
 *     socket (drop, SF entry cleared) or fall into the socket's 60 MB LLC?
 *
 *   If it DROPS, an L2-sized thrash (~4 MB << 60 MB LLC) on the disposable core
 *   is enough to make that socket stop sharing — a later read by that core
 *   misses and crosses to the home (the corner we want). If it STAYS in LLC, the
 *   read hits locally (~40 ns) and the corner degenerates; we'd need a full LLC
 *   eviction set instead.
 *
 *   Method (no FPGA): on the disposable core, per line, measure post-thrash read
 *   latency for E and S start states, against three references:
 *     ref_hot   = back-to-back read           (L1/L2 hit floor)
 *     ref_dram  = clflush + read               (local DRAM, line not in socket)
 *     post_E    = load, thrash L2 (~4 MB), read
 *     post_S    = load here + load on other socket (both S), thrash L2, read
 *   post ≈ ref_dram  -> line DROPPED from the socket  -> L2 thrash suffices.
 *   post << ref_dram -> line stayed in the socket LLC -> need LLC eviction.
 *
 *   THIS FILE IS THE REFERENCE IMPLEMENTATION OF THE NEW EXPERIMENT PREAMBLE.
 *   It is the simplest host-only probe in the tree, so it is where exp_init /
 *   exp_finish (include/exp.h) are shown in full: a declarative option table,
 *   the run-artifact contract (--out-dir), a --dry-run that touches no
 *   hardware, and the achieved ramp floor recorded into the manifest as
 *   `hot_floor_ns` — the key a later reader uses to tell a real measurement
 *   from a downclocked one. Copy this shape, not the older probes'.
 *
 *   Usage:
 *     sudo bin/host_s_evict_probe [--node 0] [--cpu 0] [--other-cpu 32]
 *          [--thrash-mb 4] [--lines 64] [--out-dir DIR] [--dry-run]
 */
#include <immintrin.h>
#include <numa.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>

#include "exp.h"
#include "platform/plat_cpu.h"
#include "platform/plat_mem.h"
#include "platform/plat_ops.h"
#include "platform/plat_report.h"
#include "platform/plat_stats.h"
#include "platform/plat_timer.h"

#define LINE_SIZE 64u
#define PAGE_SIZE 4096u

/* Defaults are the pre-refactor defaults, unchanged: every flag keeps its old
 * name and meaning, so an existing command line still means what it meant. */
static int g_node      = 0;
static int g_cpu       = 0;
static int g_other     = 32;
static int g_thrash_mb = 4;
static int g_lines     = 64;

static const plat_opt_t OPTS[] = {
    { "node",      PLAT_OPT_INT, &g_node,      "NUMA node homing the target and thrash buffers" },
    { "cpu",       PLAT_OPT_INT, &g_cpu,       "core that builds the state and is timed" },
    { "other-cpu", PLAT_OPT_INT, &g_other,     "second core (other socket) that joins the share" },
    { "thrash-mb", PLAT_OPT_INT, &g_thrash_mb, "L2-thrash buffer size, MiB" },
    { "lines",     PLAT_OPT_INT, &g_lines,     "number of target lines (one per 4 KiB page)" },
    { 0 }
};

/* Root for mlock + /proc/self/pagemap (plat_buf_alloc); MSR for the
 * HW-prefetcher disable on the timed core. No BAR: this probe is device-free. */
static const plat_pre_cfg_t PRE = { .need_root = 1, .need_msr = 1 };

int main(int argc, char **argv)
{
    exp_ctx_t *ctx = exp_init(argc, argv, "host_s_evict_probe",
                              "clean L2 victim: drop from socket or fall to LLC?",
                              OPTS, &PRE);
    if (!ctx) return 1;

    if (g_lines < 1 || g_thrash_mb < 1) {
        fprintf(stderr, "--lines and --thrash-mb must be >= 1\n");
        exp_finish(ctx);
        return 1;
    }

    /* target buffer: one page per line so each target sits in its own page
     * (keeps L2-set collisions between targets out of the picture). */
    size_t tbytes = (size_t)g_lines * PAGE_SIZE;
    size_t hbytes = (size_t)g_thrash_mb * 1024u * 1024u;

    if (ctx->dry_run) {
        plat_report_say(ctx->rep,
            "[dry-run] host_s_evict_probe node=%d cpu=%d other=%d thrash=%uMB lines=%d\n"
            "[dry-run] would allocate %zu B target + %zu B thrash on node %d as 4K pages,\n"
            "[dry-run] pin+ramp cpu%d and cpu%d, then time ref_hot / ref_dram / post_E / post_S.\n",
            g_node, g_cpu, g_other, (unsigned)g_thrash_mb, g_lines,
            tbytes, hbytes, g_node, g_other, g_cpu);
        return exp_finish(ctx);
    }

    if (numa_available() < 0) {
        fprintf(stderr, "libnuma unavailable\n");
        exp_finish(ctx);
        return 1;
    }

    /* Zeroed up front: `||` short-circuits, so on a first-allocation failure the
     * second descriptor is never touched by plat_buf_alloc and the shared
     * cleanup path below would otherwise free garbage. */
    plat_buf_t tbuf = { 0 }, hbuf = { 0 };
    if (plat_buf_alloc(&tbuf, tbytes, g_node, PLAT_PAGE_4K) != 0 ||
        plat_buf_alloc(&hbuf, hbytes, g_node, PLAT_PAGE_4K) != 0) {
        fprintf(stderr, "alloc failed\n");
        plat_buf_free(&hbuf); plat_buf_free(&tbuf);
        exp_finish(ctx);
        return 1;
    }
    char *tb = (char *)tbuf.base;
    char *hb = (char *)hbuf.base;

    /* Ramp the CO-SHARER first, then the timed core, so we end up pinned on the
     * timed core. Ramping `other` is not cosmetic: an un-ramped holder answers
     * a cross-socket snoop at DRAM class, which shows up as an inflated post_S
     * and reads like "the line left the socket" when it did not. */
    uint64_t other_ticks = plat_cpu_pin_and_ramp(g_other);
    if (!other_ticks)
        fprintf(stderr, "[warn] pin cpu %d failed\n", g_other);
    uint64_t floor_ticks = plat_cpu_pin_and_ramp(g_cpu);
    if (!floor_ticks) {
        fprintf(stderr, "pin cpu %d failed\n", g_cpu);
        plat_buf_free(&hbuf); plat_buf_free(&tbuf);
        exp_finish(ctx);
        return 1;
    }
    /* The validity key: <= 26 ns is turbo-class and the numbers below are
     * trustworthy; 44+ ns means the core was downclocked and they are not. */
    plat_report_kv_int(ctx->rep, "hot_floor_ns", (long long)host_tsc_to_ns(floor_ticks));
    plat_report_kv_int(ctx->rep, "other_floor_ns", (long long)host_tsc_to_ns(other_ticks));

    long long pf = plat_cpu_prefetch_disable(g_cpu);
    if (pf < 0) fprintf(stderr, "[warn] prefetch disable failed on cpu %d\n", g_cpu);

    volatile uint64_t sink = 0;
    host_op_result_t r;
    uint64_t *t_hot = malloc((size_t)g_lines * 8), *t_dram = malloc((size_t)g_lines * 8);
    uint64_t *t_pE  = malloc((size_t)g_lines * 8), *t_pS   = malloc((size_t)g_lines * 8);
    if (!t_hot || !t_dram || !t_pE || !t_pS) {
        fprintf(stderr, "alloc failed\n");
        free(t_hot); free(t_dram); free(t_pE); free(t_pS);
        plat_cpu_prefetch_restore(g_cpu, pf);
        plat_buf_free(&hbuf); plat_buf_free(&tbuf);
        exp_finish(ctx);
        return 1;
    }

    /* helper: thrash this core's L2 by streaming the thrash buffer once */
    #define THRASH() do{ for(size_t _o=0;_o<hbytes;_o+=LINE_SIZE){ \
        host_load_cacheable((volatile uint64_t*)(hb+_o),&r); sink+=r.value_observed; } }while(0)

    for (int i = 0; i < g_lines; i++) {
        volatile uint64_t *w = (volatile uint64_t *)(tb + (size_t)i * PAGE_SIZE);
        /* ref_hot: warm then time a hit */
        host_load_cacheable(w,&r); host_load_cacheable(w,&r); t_hot[i]=r.latency_ticks;
        /* ref_dram: flush then time a miss */
        _mm_clflush((const void*)w); _mm_mfence();
        host_load_cacheable(w,&r); t_dram[i]=r.latency_ticks;
        /* post_E: load (E, sole cacher on this socket), thrash L2, time read */
        _mm_clflush((const void*)w); _mm_mfence();
        host_load_cacheable(w,&r);            /* E here */
        THRASH();
        host_load_cacheable(w,&r); t_pE[i]=r.latency_ticks;
        /* post_S: load here, load on the OTHER socket (both S), thrash L2 here, read */
        _mm_clflush((const void*)w); _mm_mfence();
        host_load_cacheable(w,&r);            /* this socket: E */
        if (plat_cpu_pin(g_other)==0){ host_load_cacheable(w,&r); sink+=r.value_observed; } /* both S */
        plat_cpu_pin(g_cpu);
        THRASH();
        host_load_cacheable(w,&r); t_pS[i]=r.latency_ticks;
    }
    plat_cpu_prefetch_restore(g_cpu, pf);

    plat_dist_t d;
    plat_dist_u64(t_hot,  (size_t)g_lines, &d); uint64_t hot  = host_tsc_to_ns((uint64_t)d.p50);
    plat_dist_u64(t_dram, (size_t)g_lines, &d); uint64_t dram = host_tsc_to_ns((uint64_t)d.p50);
    plat_dist_u64(t_pE,   (size_t)g_lines, &d); uint64_t pE   = host_tsc_to_ns((uint64_t)d.p50);
    plat_dist_u64(t_pS,   (size_t)g_lines, &d); uint64_t pS   = host_tsc_to_ns((uint64_t)d.p50);

    plat_report_say(ctx->rep,
           "host_s_evict_probe node=%d cpu=%d other=%d thrash=%uMB lines=%d sink=%lu\n",
           g_node,g_cpu,g_other,(unsigned)g_thrash_mb,g_lines,(unsigned long)sink);
    plat_report_say(ctx->rep,"  ref_hot (L1/L2 hit)        = %3lu ns\n",(unsigned long)hot);
    plat_report_say(ctx->rep,"  ref_dram (clflush+read)    = %3lu ns   <- 'line not in socket' level\n",(unsigned long)dram);
    plat_report_say(ctx->rep,"  post_E  (E, thrash, read)  = %3lu ns\n",(unsigned long)pE);
    plat_report_say(ctx->rep,"  post_S  (S, thrash, read)  = %3lu ns\n",(unsigned long)pS);
    double fracE=(double)(pE-hot)/(double)(dram-hot+1);
    double fracS=(double)(pS-hot)/(double)(dram-hot+1);
    plat_report_say(ctx->rep,"  verdict: post_E %.0f%% / post_S %.0f%% of the way hot->dram\n",100*fracE,100*fracS);
    plat_report_say(ctx->rep,"  => %s (>~70%% of dram => clean L2 victim DROPS from socket: L2 thrash suffices;\n"
           "      <~40%% => stayed in LLC: need a full LLC eviction set)\n",
           (fracS>0.7?"DROPS — L2 thrash OK":(fracS<0.4?"STAYS IN LLC — need LLC evset":"AMBIGUOUS")));

    plat_report_csv_header(ctx->rep, "arm,lines,ns");
    plat_report_csv_row(ctx->rep, "%s,%d,%.1f", "ref_hot",  g_lines, (double)hot);
    plat_report_csv_row(ctx->rep, "%s,%d,%.1f", "ref_dram", g_lines, (double)dram);
    plat_report_csv_row(ctx->rep, "%s,%d,%.1f", "post_E",   g_lines, (double)pE);
    plat_report_csv_row(ctx->rep, "%s,%d,%.1f", "post_S",   g_lines, (double)pS);

    plat_buf_free(&hbuf); plat_buf_free(&tbuf);
    free(t_hot);free(t_dram);free(t_pE);free(t_pS);
    return exp_finish(ctx);
}
