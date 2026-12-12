/**
 * File: src/experiments/ws_hierarchy/ws_lat_probe.c
 * Author: Peichen Guo
 * Description:
 *   Design spec: doc/specs/2026-09-03-ws-hierarchy-ds.zh.md §3.1, §5, §7.
 *
 *   THE HOST LATENCY LADDER: one pinned core, a single-cycle random pointer
 *   ring over a working set of exactly ws bytes, and the per-hop latency of
 *   a dependent chase around it -- repeated for every rung of the ladder and
 *   both DRAM targets. This is the left panel of the paper's hierarchy
 *   figure; the bandwidth panel is bw_run's job (ds §3.3).
 *
 *   Per rung: allocate (2 MiB hugetlb on the target node), build the ring,
 *   walk it once untimed (the fill), then time --chunks x --hops-per-chunk
 *   hops in --chunks separate brackets so the rung carries a distribution
 *   rather than one mean. The bracket's fixed overhead is amortised over
 *   1M hops per chunk and not subtracted. The target socket's iMC read CAS
 *   count is snapped around each rep, so every rep says how many of its hops
 *   reached memory (the level witness, ds §2).
 *
 *   Layers: L0 only (plat_*, exp). The ring builder is this directory's
 *   wsh_ring (pure, unit-tested).
 */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <errno.h>
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "exp.h"
#include "platform/plat_cpu.h"
#include "platform/plat_mem.h"
#include "platform/plat_ops.h"
#include "platform/plat_pmon_imc.h"
#include "platform/plat_timer.h"
#include "wsh_ring.h"

#define MAX_RUNGS 64

static const char *DEFAULT_WS_LIST =
    "4K,8K,16K,32K,48K,64K,128K,192K,256K,384K,512K,1M,2M,3M,4M,8M,16M,32M,"
    "48M,64M,96M,128M,256M,512M";

/* Turbo floor above which a rep is flagged: the ramp's bracket floor is
 * ~22-26 ns on this part at its top P-state (plat_cpu.h (a)). */
#define RAMP_FLOOR_GATE_NS 30.0

typedef struct {
    int         cpu;
    const char *target;      /* dram_s0 | dram_s1 */
    const char *ws_list;
    int         reps;
    int         chunks;
    long long   hops_per_chunk;
    long long   seed;
    int         imc;
    const char *page;        /* 2M | 1G | 4K */
} cfg_t;

static int parse_size(const char *s, uint64_t *out)
{
    char *end = NULL;
    errno = 0;
    unsigned long long v = strtoull(s, &end, 10);
    if (errno || end == s) return -1;
    uint64_t mult = 1;
    if (*end == 'K' || *end == 'k') { mult = 1ull << 10; end++; }
    else if (*end == 'M' || *end == 'm') { mult = 1ull << 20; end++; }
    else if (*end == 'G' || *end == 'g') { mult = 1ull << 30; end++; }
    if (*end) return -1;
    *out = (uint64_t)v * mult;
    return 0;
}

static int parse_ws_list(const char *s, uint64_t *out, int max)
{
    char buf[1024];
    snprintf(buf, sizeof buf, "%s", s);
    int n = 0;
    for (char *t = strtok(buf, ","); t; t = strtok(NULL, ",")) {
        if (n >= max) return -1;
        if (parse_size(t, &out[n]) || out[n] < 2 * WSH_LINE) return -1;
        n++;
    }
    return n;
}

int main(int argc, char **argv)
{
    cfg_t cfg = {
        .cpu = 4, .target = "dram_s0", .ws_list = DEFAULT_WS_LIST,
        .reps = 3, .chunks = 16, .hops_per_chunk = 1 << 20, .seed = 1,
        .imc = 1, .page = "2M",
    };
    const plat_opt_t opts[] = {
        { "cpu",            PLAT_OPT_INT, &cfg.cpu,            "the chasing core (S0 physical core; default 4)" },
        { "target",         PLAT_OPT_STR, &cfg.target,         "dram_s0 (IntraC) | dram_s1 (InterC): NUMA node the ring lives on" },
        { "ws-list",        PLAT_OPT_STR, &cfg.ws_list,        "comma list of working sets, K/M/G suffixes (default: the 24-rung ladder)" },
        { "reps",           PLAT_OPT_INT, &cfg.reps,           "reps per rung; each starts one reps-th further around the ring" },
        { "chunks",         PLAT_OPT_INT, &cfg.chunks,         "timed brackets per rep" },
        { "hops-per-chunk", PLAT_OPT_U64, &cfg.hops_per_chunk, "dependent loads per bracket" },
        { "seed",           PLAT_OPT_U64, &cfg.seed,           "ring permutation seed (same seed -> same ring)" },
        { "imc",            PLAT_OPT_INT, &cfg.imc,            "1 = snap the target socket's iMC read CAS around each rep (the level witness)" },
        { "page",           PLAT_OPT_STR, &cfg.page,           "hugetlb page size for the ring: 2M | 1G | 4K" },
        { NULL, 0, NULL, NULL }
    };
    const plat_pre_cfg_t PRE = { .need_root = 1, .need_msr = 1, .need_bar = 0,
                                 .bdf = NULL, .unfreeze_pmon = 1 };
    exp_ctx_t *ctx = exp_init(argc, argv, "ws_lat_probe",
                              "host latency ladder: one core's random pointer "
                              "chase against working-set size (ws_hierarchy)",
                              opts, &PRE);
    if (!ctx) return 1;
    plat_report_t *rep = ctx->rep;

    /* ---- validate ------------------------------------------------------ */
    int node;
    const char *label;
    if (!strcmp(cfg.target, "dram_s0"))      { node = 0; label = "IntraC"; }
    else if (!strcmp(cfg.target, "dram_s1")) { node = 1; label = "InterC"; }
    else {
        fprintf(stderr, "REFUSED: --target %s (dram_s0|dram_s1). This probe never "
                "touches HDM: no target_hdm, no BAR.\n", cfg.target);
        exp_finish(ctx); return 2;
    }
    plat_page_t page;
    if (!strcmp(cfg.page, "2M")) page = PLAT_PAGE_2M;
    else if (!strcmp(cfg.page, "1G")) page = PLAT_PAGE_1G;
    else if (!strcmp(cfg.page, "4K")) page = PLAT_PAGE_4K;
    else { fprintf(stderr, "bad --page %s (2M|1G|4K)\n", cfg.page); exp_finish(ctx); return 2; }
    uint64_t ws[MAX_RUNGS];
    int nws = parse_ws_list(cfg.ws_list, ws, MAX_RUNGS);
    if (nws <= 0) { fprintf(stderr, "bad --ws-list (need >= 128 B per rung)\n"); exp_finish(ctx); return 2; }
    if (cfg.reps < 1 || cfg.chunks < 1 || cfg.hops_per_chunk < 1 ||
        cfg.hops_per_chunk > 0x7fffffffLL) {
        fprintf(stderr, "bad --reps/--chunks/--hops-per-chunk\n"); exp_finish(ctx); return 2;
    }
    if (plat_cpu_pkg(cfg.cpu) != 0)
        fprintf(stderr, "[warn] --cpu %d is on package %d; the ladder's labels "
                "assume an S0 requester (IntraC = S0 -> node 0)\n",
                cfg.cpu, plat_cpu_pkg(cfg.cpu));

    plat_report_kv(rep, "label", "%s", label);
    plat_report_kv_int(rep, "node", node);
    plat_report_kv_int(rep, "nws", nws);
    plat_report_csv_header(rep,
        "arm,label,requester,target,cpu,ws_bytes,lines,rep,chunk,hops,ticks,"
        "ns_per_hop,cas_rd_per_hop,floor_ns,page,gate");

    if (ctx->dry_run) {
        plat_report_say(rep, "[dry-run] %s cpu=%d node=%d rungs=%d reps=%d chunks=%d "
                        "hops/chunk=%lld page=%s imc=%d\n", label, cfg.cpu, node, nws,
                        cfg.reps, cfg.chunks, cfg.hops_per_chunk, cfg.page, cfg.imc);
        for (int i = 0; i < nws; i++)
            plat_report_say(rep, "[dry-run]   rung %2d: %" PRIu64 " B (%" PRIu64 " lines)\n",
                            i, ws[i], ws[i] / WSH_LINE);
        return exp_finish(ctx) ? 1 : 0;
    }

    /* ---- the core --------------------------------------------------------
     * Pin + ramp FIRST (the PCU grants the top P-state only under load), then
     * the prefetchers off. The ramp floor is the run's turbo certificate. */
    uint64_t floor_ticks = plat_cpu_pin_and_ramp(cfg.cpu);
    if (floor_ticks == 0) { fprintf(stderr, "pin to cpu %d failed\n", cfg.cpu); exp_finish(ctx); return 1; }
    const double tsc_per_ns = host_timer_tsc_per_ns();
    const double floor_ns = (double)floor_ticks / tsc_per_ns;
    long long msr_before = plat_cpu_prefetch_read(cfg.cpu);
    long long pf_prior = plat_cpu_prefetch_off(cfg.cpu);
    plat_report_kv(rep, "msr_1a4_before_run", "0x%llx", msr_before);
    plat_report_kv_bool(rep, "prefetch_off_ok", pf_prior >= 0);
    plat_report_kv_dbl(rep, "ramp_floor_ns", floor_ns);
    const char *gate = floor_ns <= RAMP_FLOOR_GATE_NS ? "ok" : "downclocked";
    plat_report_say(rep, "[core] cpu=%d ramp floor %.1f ns (%s), 0x1a4 was 0x%llx\n",
                    cfg.cpu, floor_ns, gate, msr_before);

    /* ---- the witness ------------------------------------------------------
     * Package == node for the two DRAM nodes on this box (ds §3.1). */
    plat_imc_t *imc = NULL;
    if (cfg.imc) {
        const plat_imc_evt_t ev = { "cas_rd", PLAT_IMC_EV_CAS, PLAT_IMC_UM_CAS_RD };
        imc = plat_imc_open(node, &ev, 1);
        if (!imc) fprintf(stderr, "[warn] iMC counters unavailable on socket %d; "
                          "cas_rd_per_hop will read -1\n", node);
        else if (plat_imc_unavailable(imc))
            fprintf(stderr, "[warn] %d iMC (box,event) pairs failed to open\n",
                    plat_imc_unavailable(imc));
        plat_report_kv_int(rep, "imc_boxes", imc ? plat_imc_nbox(imc) : 0);
    }

    int rc_exit = 0;
    for (int i = 0; i < nws; i++) {
        plat_buf_t buf;
        if (plat_buf_alloc(&buf, (size_t)ws[i], node, page) != 0) {
            fprintf(stderr, "[rung %d] alloc %" PRIu64 " B on node %d failed; skipping\n",
                    i, ws[i], node);
            rc_exit = 1;
            continue;
        }
        /* The ring covers exactly ws bytes: the allocation is rounded up to
         * the page size, so clamp the chunk view to the requested bytes. */
        plat_buf_t view = buf;
        plat_chunk_t *vch = calloc(buf.nchunks, sizeof(*vch));
        if (!vch) { plat_buf_free(&buf); fprintf(stderr, "out of memory\n"); rc_exit = 1; continue; }
        {
            uint64_t left = ws[i];
            size_t nc = 0;
            for (size_t c = 0; c < buf.nchunks && left > 0; c++) {
                vch[nc] = buf.chunks[c];
                if (vch[nc].bytes > left) vch[nc].bytes = (size_t)left;
                left -= vch[nc].bytes;
                nc++;
            }
            view.chunks = vch; view.nchunks = nc; view.bytes = (size_t)(ws[i] - left);
        }
        uint64_t lines = wsh_ring_build(&view, (uint64_t)cfg.seed);
        if (lines != ws[i] / WSH_LINE) {
            fprintf(stderr, "[rung %d] ring build: %" PRIu64 " lines, expected %" PRIu64
                    " (%zu chunks)\n", i, lines, ws[i] / WSH_LINE, buf.nchunks);
            free(vch);
            plat_buf_free(&buf);
            rc_exit = 1;
            continue;
        }

        host_op_result_t r;
        /* fill: one full cycle, untimed, so the timed hops start with the
         * working set already at the level its size implies */
        host_load_chase((void *const *)wsh_ring_line_va(&view, 0), (unsigned)lines, &r);

        for (int k = 0; k < cfg.reps; k++) {
            void *const *cur = (void *const *)
                wsh_ring_line_va(&view, lines * (uint64_t)k / (uint64_t)cfg.reps);
            plat_imc_snap_t s0, s1;
            if (imc) plat_imc_snap(imc, &s0);
            uint64_t ticks[256];
            int nchunk = cfg.chunks < 256 ? cfg.chunks : 256;
            for (int c = 0; c < nchunk; c++) {
                host_load_chase(cur, (unsigned)cfg.hops_per_chunk, &r);
                ticks[c] = r.latency_ticks;
                cur = (void *const *)r.value_observed;   /* continue around the ring */
            }
            double cas_per_hop = -1.0;
            if (imc) {
                plat_imc_snap(imc, &s1);
                plat_imc_delta_t d;
                plat_imc_delta(&s0, &s1, &d);
                cas_per_hop = (double)plat_imc_sum(&d, 0)
                            / ((double)nchunk * (double)cfg.hops_per_chunk);
            }
            double sum_ns = 0.0;
            for (int c = 0; c < nchunk; c++) {
                double ns_hop = (double)ticks[c] / (tsc_per_ns * (double)cfg.hops_per_chunk);
                sum_ns += ns_hop;
                plat_report_csv_row(rep,
                    "host_lat,%s,host,%s,%d,%" PRIu64 ",%" PRIu64 ",%d,%d,%lld,%" PRIu64
                    ",%.4f,%.4f,%.2f,%s,%s",
                    label, cfg.target, cfg.cpu, ws[i], lines, k + 1, c + 1,
                    cfg.hops_per_chunk, ticks[c], ns_hop, cas_per_hop, floor_ns,
                    cfg.page, gate);
            }
            plat_report_say(rep, "[%s] ws=%-10" PRIu64 " rep %d  %8.2f ns/hop  cas_rd/hop %.3f\n",
                            label, ws[i], k + 1, sum_ns / nchunk, cas_per_hop);
        }
        free(vch);
        plat_buf_free(&buf);
    }

    if (imc) plat_imc_close(imc);
    return exp_finish(ctx) ? 1 : rc_exit;
}
