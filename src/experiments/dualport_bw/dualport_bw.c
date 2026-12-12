/**
 * File: src/experiments/dualport_bw/dualport_bw.c
 * Author: Peichen Guo
 * Email: pguo36@wisc.edu
 * Date: 2026-08-13
 * Description:
 *   Is the TGEN's second AXI-MM port a REAL second request port, or is it
 *   nominally dual and actually capped at one request per PLD cycle in total?
 *
 *   This is not a bandwidth number in search of a headline. The single-port
 *   `nc` plateau this project already measured (~398 Mops/s, 1.0008 PLD cycles
 *   per op) is the GENERATOR'S OWN handshake ceiling, not the device's: one
 *   port alone already saturates a 1-request-per-cycle interface, so no
 *   single-port measurement can see past it. Starting a second engine is the
 *   first opportunity this platform has ever had to ask what is behind it.
 *
 *   THE RATE ALONE CANNOT ANSWER THE QUESTION. A dual-port aggregate that
 *   lands at ~400 Mops/s is consistent with at least three different
 *   mechanisms, and they have different consequences for a Type-2 design:
 *
 *     (a) the two ports share one issue slot        -> nominal dual port
 *     (b) both ports issue, the fabric drains one   -> downstream limit
 *     (c) port 0 was never configured at all        -> a host bug, not a result
 *
 *   BSTAT separates them, and nothing else can. TGEN_DBG_AXI_CHAN is a live
 *   PORT-1 host-poll snapshot whose bits are independently 2FF-synced, so it
 *   cannot answer a port-0 question even in principle (fpga_spec §4.8). The
 *   per-port ar_valid / ar_stall / ar_fire counters give the verdict directly:
 *
 *     REAL      sum(ar_fire)/cycle ~ 2, both ports' stall fraction low
 *     NOMINAL   sum(ar_fire)/cycle ~ 1, BOTH ports stall heavily — each
 *               offers every cycle and only one wins
 *     DRAIN     sum(ar_fire)/cycle ~ 2 but BAT_OPS_DONE lags the issue rate
 *     BUG       p0 ar_valid ~ 0 — port 0 never even offered
 *
 *   So the program prints the counters that decide it, and states which cell
 *   of that table the run landed in. The GB/s is a by-product.
 *
 * Blind spots are in this directory's README.md §4. The two that matter most:
 * the hint choice is load-bearing (an allocating hint hides the port question
 * behind the DCOH's 127 Mops/s allocation clamp), and BAT_CYCLES runs on past
 * the batch until the shutter, so a short span reads LOW.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <immintrin.h>

#include "platform/plat_cli.h"
#include "platform/plat_mem.h"
#include "platform/plat_preflight.h"
#include "device/avmm.h"
#include "device/hdm_discover.h"
#include "device/traffic_generator.h"

#define WHY_LEN 256

/* One measured arm. */
typedef struct {
    const char *name;
    int         ports;      /* 1 = port 1 alone (LAUNCH_LEGACY), 2 = both   */
    double      mops_p1;    /* per-engine offered-load cap, 0 = unpaced     */
    double      mops_p0;
} arm_t;

/* What the counters said, reduced to the figures the verdict is read from. */
typedef struct {
    int      ok;
    uint64_t ops_done, ops_issued, bat_cycles;
    uint32_t task_cycles;          /* exact batch span, both ports' max     */
    double   mops_bstat;           /* BAT_OPS_DONE / BAT_CYCLES  (low bound)*/
    double   mops_task;            /* ops / max(task cycles)   (exact span) */
    double   opc;                  /* ops per PLD cycle, task frame         */
    double   fire_pc[2];           /* ar_fire per cycle, index = port       */
    double   stall_frac[2];        /* ar_stall / ar_valid, index = port     */
    uint64_t ar_valid[2], ar_stall[2], ar_fire[2];
    uint64_t inflight_max;         /* RD_INFLIGHT_MAX: serialization witness */
    char     why[WHY_LEN];         /* identity failure, empty when clean    */
    char     p0_why[WHY_LEN];      /* the three port-0 counters, as read    */
    tgen_p0_verdict_t p0;
} res_t;

static void reduce(const tgen_bstat_t *b, const tgen_batch_result_t *br,
                   res_t *r)
{
    int p;

    r->ops_done   = b->c[TGEN_BSTAT_BAT_OPS_DONE];
    r->ops_issued = b->c[TGEN_BSTAT_BAT_OPS_ISSUED];
    r->bat_cycles = b->c[TGEN_BSTAT_BAT_CYCLES];

    /* The exact batch span is the SLOWER port's task cycle count, not the sum:
     * the two engines run concurrently, so adding them would double-count wall
     * time and halve the reported rate. fpga_spec §4.11 — the RTL does not
     * rebalance, so the slower leg defines when the batch ended. */
    r->task_cycles = br->p1.cycles > br->p0.cycles ? br->p1.cycles
                                                   : br->p0.cycles;

    r->mops_bstat = tgen_bstat_mops(b);
    r->mops_task  = r->task_cycles
                  ? (double)r->ops_done * (TGEN_PLD_CLK_HZ / 1e6)
                    / (double)r->task_cycles
                  : 0.0;
    r->opc = r->task_cycles ? (double)r->ops_done / (double)r->task_cycles
                            : 0.0;

    for (p = 0; p < 2; p++) {
        r->ar_valid[p] = tgen_bstat_ch(b, p, TGEN_BSTAT_CH_AR, TGEN_BSTAT_VALID);
        r->ar_stall[p] = tgen_bstat_ch(b, p, TGEN_BSTAT_CH_AR, TGEN_BSTAT_STALL);
        r->ar_fire[p]  = tgen_bstat_ch(b, p, TGEN_BSTAT_CH_AR, TGEN_BSTAT_FIRE);
        r->fire_pc[p]  = r->task_cycles
                       ? (double)r->ar_fire[p] / (double)r->task_cycles : 0.0;
        r->stall_frac[p] = r->ar_valid[p]
                         ? (double)r->ar_stall[p] / (double)r->ar_valid[p] : 0.0;
    }

    /* The free serialization witness. A leftover TGEN_MODE[0] gates every port
     * to ONE outstanding request, which collapses the rate to ~2/latency while
     * the batch still reports SUCCESS and every identity still holds — there is
     * no other tell. Deep occupancy proves the ports were pipelined. */
    r->inflight_max = b->c[TGEN_BSTAT_RD_INFLIGHT_MAX];

    r->why[0] = '\0';
    (void)tgen_bstat_check_identities(b, r->why, sizeof(r->why));
    r->p0 = tgen_bstat_p0_engaged(b, r->p0_why, sizeof(r->p0_why));
}

static void print_res(const arm_t *a, const res_t *r, uint32_t times)
{
    printf("  %-22s ops %8llu/%-8llu  span %8u cyc   "
           "%7.1f Mops/s (%6.2f GB/s)  %5.3f ops/cyc\n",
           a->name,
           (unsigned long long)r->ops_done, (unsigned long long)times,
           r->task_cycles, r->mops_task, r->mops_task * 64.0 / 1000.0, r->opc);
    printf("      port1  ar valid %8llu  stall %8llu (%4.1f%%)  fire %8llu  "
           "%5.3f fire/cyc\n",
           (unsigned long long)r->ar_valid[1], (unsigned long long)r->ar_stall[1],
           r->stall_frac[1] * 100.0, (unsigned long long)r->ar_fire[1],
           r->fire_pc[1]);
    printf("      port0  ar valid %8llu  stall %8llu (%4.1f%%)  fire %8llu  "
           "%5.3f fire/cyc   [%s]\n",
           (unsigned long long)r->ar_valid[0], (unsigned long long)r->ar_stall[0],
           r->stall_frac[0] * 100.0, (unsigned long long)r->ar_fire[0],
           r->fire_pc[0],
           r->p0 == TGEN_P0_ENGAGED            ? "engaged"
         : r->p0 == TGEN_P0_REFUSED_DOWNSTREAM ? "offered, fabric refused"
                                               : "never offered");
    if (r->why[0])
        printf("      !! identities FAILED: %s  — this row is not a "
               "measurement\n", r->why);
    /* Occupancy is JOINT over both ports, so the bar is the same either way. A
     * leftover TGEN_MODE[0] pins it at 1 per port and nothing else shows it. */
    if (r->inflight_max <= 8)
        printf("      !! RD_INFLIGHT_MAX=%llu — the ports were NOT pipelined. "
               "Suspect a sticky TGEN_MODE[0] (SERIALIZE); this rate is not the "
               "corner it claims to be\n", (unsigned long long)r->inflight_max);
    else
        printf("      rd_inflight_max %llu (pipelined)\n",
               (unsigned long long)r->inflight_max);
    /* mops_bstat is printed only when it disagrees, because when it agrees it
     * is one more number to read for no information. It runs LOW by
     * construction: BSTAT's `counting` clears only on arm/disarm, so BAT_CYCLES
     * keeps advancing from the batch's end until the shutter lands one MMIO
     * round trip later. On a short span that tail is the whole disagreement. */
    if (r->mops_task > 0.0 &&
        (r->mops_bstat < r->mops_task * 0.95 ||
         r->mops_bstat > r->mops_task * 1.05))
        printf("      (bstat-frame rate %.1f Mops/s over %llu armed cycles — "
               "the shutter tail, expected on a short span)\n",
               r->mops_bstat, (unsigned long long)r->bat_cycles);
}

int main(int argc, char **argv)
{
    const char *bdf      = "0000:bd:00.1";
    const char *hint_s   = "nc";
    int         node     = 1;    /* socket 1 — the socket the device is on   */
    long long   ws_bytes = 2 << 20;
    int         reps     = 3;

    const plat_opt_t opts[] = {
        { "bdf",      PLAT_OPT_STR, &bdf,
          "PCI BDF of the CXL device (default 0000:bd:00.1)" },
        { "node",     PLAT_OPT_INT, &node,
          "NUMA node for the test buffer; host-attached DRAM only (default 1)" },
        { "ws-bytes", PLAT_OPT_U64, &ws_bytes,
          "requested working set; the run uses the first physically-contiguous "
          "chunk, which may be smaller (default 2 MiB)" },
        { "hint",     PLAT_OPT_STR, &hint_s,
          "nc | shared | owned. nc (RdCurr) is the DISCRIMINATING ruler: it "
          "never allocates, so it is not hidden behind the DCOH's ~127 Mops/s "
          "allocation clamp (default nc)" },
        { "reps",     PLAT_OPT_INT, &reps,
          "repeats per arm, interleaved (default 3)" },
        { NULL, 0, NULL, NULL }
    };

    /* Arms, in the order they run. They are INTERLEAVED across reps rather than
     * run as A-then-B blocks: a non-interleaved order lets slow drift — host
     * frequency, ambient uncore traffic — land entirely on one arm and flip the
     * verdict. Matched interleaving is the working pattern in this repo. */
    const arm_t arms[] = {
        { "1 port  unpaced",     1,   0.0,   0.0 },
        { "2 ports unpaced",     2,   0.0,   0.0 },
        { "1 port  cap 400",     1, 400.0,   0.0 },
        { "2 ports cap 400+400", 2, 400.0, 400.0 },
        /* THE DECIDING CONTROL. The four arms above cannot separate "port 0
         * contributes nothing" from "port 0 is real but a SHARED ceiling above
         * it is already saturated" — at full tilt both look identical. Capping
         * each engine well below that ceiling asks the two apart directly:
         *
         *   1 port cap 100   -> ~100 Mops/s   (the cap itself works)
         *   2 ports cap 100  -> ~200 Mops/s   => the ports SUM; port 0 is real
         *   2 ports cap 100  -> ~100 Mops/s   => one shared issue slot, and the
         *                                        second port is decorative
         *
         * Without this pair, a flat dual-port result is unattributable. */
        { "1 port  cap 100",     1, 100.0,   0.0 },
        { "2 ports cap 100+100", 2, 100.0, 100.0 },
        { "2 ports cap 150+150", 2, 150.0, 150.0 },
    };
    const int narms = (int)(sizeof(arms) / sizeof(arms[0]));

    plat_buf_t    buf = {0};
    tgen_handle_t h   = {0};
    uint8_t       hint4;
    uint64_t      phys = 0, mode = 0;
    size_t        span;
    uint32_t      times;
    int           hdm_node = -1, opened = 0, rc, a, rep, fails = 0;
    res_t        *best;

    rc = plat_cli_parse(argc, argv, opts, "dualport_bw",
                        "Is the TGEN's second AXI port a real second request "
                        "port, or nominally dual? Runs single- vs dual-port "
                        "device reads and reads the verdict off the per-port "
                        "BSTAT ar_valid/ar_stall/ar_fire counters. Needs root "
                        "and the BAR armed.");
    if (rc == 1) return 0;
    if (rc != 0) return 1;

    if      (!strcmp(hint_s, "nc"))     hint4 = TGEN_HINT_RD_NC;
    else if (!strcmp(hint_s, "shared")) hint4 = TGEN_HINT_RD_SHARED;
    else if (!strcmp(hint_s, "owned"))  hint4 = TGEN_HINT_RD_OWNED;
    else {
        fprintf(stderr, "dualport_bw: --hint must be nc, shared or owned "
                        "(got '%s')\n", hint_s);
        return 1;
    }

    /* THE HDM GUARD, before anything touches memory. --node puts this project's
     * one confirmed power-cycle-only failure one keystroke away: an HDM PA
     * driven with target_hdm=0 misdrives a{r,w}user[5] and wedges the DCOH
     * MSHR, which no reset recovers. This program is
     * host-attached only and hard-wires target_hdm=0, so the node must be
     * proved not to be the HDM node. A FAILED discovery is a failure, never
     * "no constraint" — nothing measured here is worth a power cycle. */
    if (hdm_discover(&hdm_node) != 0) {
        fprintf(stderr, "dualport_bw: cannot determine the HDM NUMA node, so "
                        "--node %d cannot be shown to be host-attached. "
                        "Refusing.\n", node);
        return 1;
    }
    if (node == hdm_node) {
        fprintf(stderr, "dualport_bw: --node %d IS the HDM node. This program "
                        "drives target_hdm=0 and would wedge the DCOH MSHR.\n",
                        node);
        return 1;
    }

    {
        plat_pre_cfg_t pre = { .need_bar = 1, .bdf = bdf };
        if (plat_preflight(&pre, NULL) != 0) {
            fprintf(stderr, "dualport_bw: PCIe COMMAND on %s has Memory-Space/"
                    "Bus-Master clear — sudo setpci -s %s COMMAND=0x006\n",
                    bdf, bdf);
            return 1;
        }
    }

    /* 2 MiB pages: the generator walks base + i*stride in PA space, so the
     * walk must stay inside ONE physically-contiguous chunk. plat_mem's own
     * warning applies — two huge pages are not guaranteed to be adjacent, so
     * chunks[0] may be smaller than asked. Use what is actually contiguous and
     * SAY so, rather than walking off the end of a chunk into someone else's
     * physical memory. */
    if (plat_buf_alloc(&buf, (size_t)ws_bytes, node, PLAT_PAGE_2M) != 0) {
        fprintf(stderr, "dualport_bw: plat_buf_alloc(%lld B, node %d, 2M) "
                "failed — run as root, and check nr_hugepages on node %d\n",
                ws_bytes, node, node);
        return 1;
    }
    span  = buf.chunks[0].bytes;
    if (span > (size_t)ws_bytes) span = (size_t)ws_bytes;
    phys  = buf.chunks[0].phys;
    times = (uint32_t)(span / 64u);

    if (times < 2u) {
        fprintf(stderr, "dualport_bw: contiguous span %zu B gives %u ops; the "
                "even/odd split needs at least 2\n", span, times);
        plat_buf_free(&buf);
        return 1;
    }

    printf("[dualport_bw] BDF=%s node=%d hint=%s reps=%d\n",
           bdf, node, hint_s, reps);
    printf("[dualport_bw] buffer: virt=%p phys=0x%016llx  contiguous %zu B of "
           "%zu requested (%zu chunks)\n",
           buf.chunks[0].virt, (unsigned long long)phys, buf.chunks[0].bytes,
           (size_t)ws_bytes, buf.nchunks);
    printf("[dualport_bw] walk: %u ops x 64 B = %zu B, stride 64\n",
           times, span);
    /* The span decides whether the numbers mean anything. At the 400 Mops/s
     * single-port ceiling, N ops take N*2.5 ns; the shutter tail that inflates
     * BAT_CYCLES is one MMIO round trip, order 1 us. Below ~40 k ops that tail
     * is >5 % of the window. */
    if (times < 40000u)
        printf("[warn] only %u ops (~%.0f us at the single-port ceiling). The "
               "task-frame rate is still exact, but the bstat-frame one reads "
               "low. Give --ws-bytes more, or reserve 2 MiB hugepages so "
               "chunks[0] is larger.\n",
               times, (double)times * 2.5e-3);

    /* Drop host copies. Not a criterion — RdCurr completes from a host cache or
     * from DRAM either way — but it keeps a dirty-forward path nobody asked for
     * out of the window, for one instruction per line. */
    {
        size_t i;
        for (i = 0; i < span; i += 64)
            _mm_clflush((char *)buf.chunks[0].virt + i);
        _mm_mfence();
    }

    if (tgen_open(&h, bdf) != 0) {
        fprintf(stderr, "dualport_bw: tgen_open(%s) failed — BAR2 did not "
                "map\n", bdf);
        plat_buf_free(&buf);
        return 1;
    }
    opened = 1;

    /* TGEN_MODE, TGEN_RATE and TGEN_PRESSURE_OPS are sticky across tasks, soft
     * resets and process exit. A leftover SERIALIZE would produce every op this
     * program asks for and pass every check while measuring a different engine;
     * a leftover rate cap would silently become this run's answer. Pin them,
     * and say what was found. */
    if (avmm_mem_read64(&h.mem, TGEN_MODE_REG, &mode) == 0 &&
        (mode & 0xFull) != 0)
        fprintf(stderr, "[warn] TGEN_MODE was 0x%llx on entry (sticky, not set "
                "by this program) — pinning to 0\n",
                (unsigned long long)(mode & 0xFull));
    if (tgen_reset(&h) != 0 || tgen_check_ready(&h) != 0 ||
        tgen_set_mode(&h, 0) != 0) {
        fprintf(stderr, "dualport_bw: could not bring the FSM to a known idle "
                        "state\n");
        goto out;
    }

    best = calloc((size_t)narms, sizeof(*best));
    if (!best) { fprintf(stderr, "dualport_bw: out of memory\n"); goto out; }

    for (rep = 0; rep < reps; rep++) {
        printf("\n[rep %d/%d]\n", rep + 1, reps);
        for (a = 0; a < narms; a++) {
            tgen_batch_result_t br = {0};
            tgen_bstat_t        b;
            res_t               r  = {0};

            memset(&b, 0, sizeof(b));

            if (arms[a].ports == 1) {
                /* Port 1 alone. skip_reset=1 is load-bearing, not an
                 * optimisation: tgen_run_timed()'s step-0 soft reset would
                 * disarm the counters armed just above it. Same trap
                 * tgen_run_dual_split() now handles internally. */
                tgen_config_t cfg;
                tgen_status_t st     = TGEN_STATUS_INVALID;
                uint32_t      cycles = 0;

                if (tgen_reset(&h) || tgen_check_ready(&h) ||
                    tgen_bstat_arm(&h)) {
                    fprintf(stderr, "dualport_bw: arm failed on %s\n",
                            arms[a].name);
                    fails++;
                    continue;
                }
                memset(&cfg, 0, sizeof(cfg));
                cfg.address    = phys;
                cfg.times      = times;
                cfg.stride     = 64;
                cfg.cache_hint = hint4;
                cfg.is_write   = 0;
                cfg.skip_reset = 1;
                cfg.target_hdm = 0;   /* proved host-attached above */
                cfg.d2h_bypass = 0;   /* host bias; device bias is HDM-only */
                cfg.mops       = arms[a].mops_p1;

                rc = tgen_run_timed(&h, &cfg, &st, &cycles);
                if (tgen_bstat_snapshot(&h, &b, /*timeout_ms=*/10u) != 0) {
                    fprintf(stderr, "dualport_bw: shutter failed on %s — the "
                            "AXI clock domain is not advancing (a wedge)\n",
                            arms[a].name);
                    fails++;
                    continue;
                }
                br.agg       = st;
                br.p1.status = st;
                br.p1.cycles = cycles;
                br.p0.status = TGEN_STATUS_INVALID;
            } else {
                rc = tgen_run_dual_split(&h, phys, times, 64, hint4,
                                         /*is_write=*/0, /*target_hdm=*/0,
                                         arms[a].mops_p1, arms[a].mops_p0,
                                         &br, &b, /*timeout_ms=*/0);
            }

            if (rc != 0 || br.agg != TGEN_STATUS_SUCCESS) {
                fprintf(stderr, "  %-22s FAILED: agg=%s p1=%s p0=%s\n",
                        arms[a].name, tgen_status_str(br.agg),
                        tgen_status_str(br.p1.status),
                        tgen_status_str(br.p0.status));
                fails++;
                continue;
            }

            reduce(&b, &br, &r);
            r.ok = 1;
            print_res(&arms[a], &r, times);

            /* Keep the FASTEST rep per arm. Interference is one-sided here —
             * ambient traffic and host frequency drift can only slow a run
             * down, never speed it up — so the max is the least-contaminated
             * observation, not cherry-picking. The per-rep lines above are
             * printed in full so the spread is visible either way. */
            if (!best[a].ok || r.mops_task > best[a].mops_task)
                best[a] = r;
        }
    }

    /* ---- the verdict ---------------------------------------------------- */

    printf("\n================ verdict ================\n");
    if (!best[0].ok || !best[1].ok) {
        printf("INCONCLUSIVE — an arm never produced a clean row.\n");
        fails++;
        goto done;
    }

    printf("single port : %7.1f Mops/s  %6.2f GB/s  %5.3f ops/cyc\n",
           best[0].mops_task, best[0].mops_task * 64.0 / 1000.0, best[0].opc);
    printf("dual port   : %7.1f Mops/s  %6.2f GB/s  %5.3f ops/cyc   "
           "(x%.2f)\n",
           best[1].mops_task, best[1].mops_task * 64.0 / 1000.0, best[1].opc,
           best[0].mops_task > 0.0 ? best[1].mops_task / best[0].mops_task
                                   : 0.0);
    printf("dual ar_fire/cyc: port1 %5.3f + port0 %5.3f = %5.3f\n",
           best[1].fire_pc[1], best[1].fire_pc[0],
           best[1].fire_pc[1] + best[1].fire_pc[0]);

    {
        double sum_fire = best[1].fire_pc[1] + best[1].fire_pc[0];
        double ratio    = best[0].mops_task > 0.0
                        ? best[1].mops_task / best[0].mops_task : 0.0;

        if (best[1].p0 == TGEN_P0_NEVER_OFFERED)
            printf("\n=> HOST/RTL CONFIGURATION BUG, NOT A HARDWARE RESULT.\n"
                   "   Port 0 never raised ar_valid, so it was never armed. "
                   "Fix that before reading anything else here.\n");
        else if (best[1].p0 == TGEN_P0_REFUSED_DOWNSTREAM)
            printf("\n=> PORT 0 OFFERED AND THE FABRIC REFUSED IT.\n"
                   "   ar_valid > 0 with ar_fire at the floor is a CXL IP / "
                   "DCOH refusal, which is a finding about the IP.\n");
        else if (sum_fire > 1.5 && ratio > 1.5)
            printf("\n=> THE SECOND PORT IS REAL.\n"
                   "   Both engines fire concurrently and the aggregate scales "
                   "with them.\n");
        else if (sum_fire > 1.5 && ratio < 1.2)
            printf("\n=> ISSUE IS DUAL, DRAIN IS NOT.\n"
                   "   Both ports fire ~%.2f req/cycle between them, but the "
                   "completed rate does not scale — the limit is downstream of "
                   "the AXI ports (link or DCOH), not the port count.\n",
                   sum_fire);
        else if (sum_fire < 1.2 &&
                 best[1].stall_frac[0] > 0.3 && best[1].stall_frac[1] > 0.3)
            printf("\n=> NOMINALLY DUAL: ONE REQUEST PER CYCLE, SHARED.\n"
                   "   Both ports offer (%.0f%% / %.0f%% of their ar_valid "
                   "cycles stall) and only ~%.2f fires per cycle in total. The "
                   "two AXI ports are multiplexed onto one issue slot.\n",
                   best[1].stall_frac[1] * 100.0,
                   best[1].stall_frac[0] * 100.0, sum_fire);
        else
            printf("\n=> AMBIGUOUS: fire/cyc %.2f, scaling x%.2f, stalls "
                   "%.0f%%/%.0f%%. Does not match a clean signature — widen "
                   "--ws-bytes and re-run before interpreting.\n",
                   sum_fire, ratio, best[1].stall_frac[1] * 100.0,
                   best[1].stall_frac[0] * 100.0);
    }

    printf("\nCAVEAT: %s. A device bandwidth number is under-determined "
           "without a miss witness; this program does not "
           "run one.\n",
           hint4 == TGEN_HINT_RD_NC
             ? "RdCurr never allocates, so no DCOH hit regime exists to leave "
               "and the ratio above is not a cache artifact"
             : "an ALLOCATING hint was used — this rate may be the DCOH's "
               "~127 Mops/s allocation clamp rather than anything about the "
               "ports");

done:
    free(best);
out:
    if (opened) {
        /* Hand the device back clean whatever happened. All three of these are
         * sticky past process exit, and the damage lands on the NEXT run. */
        (void)tgen_set_mode(&h, 0);
        (void)tgen_set_rate_mops(&h, 0.0);
        (void)tgen_reset(&h);
        (void)tgen_check_ready(&h);
        tgen_close(&h);
    }
    plat_buf_free(&buf);
    return fails ? 1 : 0;
}
