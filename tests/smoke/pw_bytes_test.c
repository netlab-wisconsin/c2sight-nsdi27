/**
 * File: tests/smoke/pw_bytes_test.c
 * Author: Peichen Guo
 * Email: pguo36@wisc.edu
 * Date: 2026-09-10 (ports, per-port witness and HDM: 2026-09-11)
 * Description:
 *   BYTE CORRECTNESS for a device PARTIAL WRITE (WOWrInv / WrInv), on either
 *   AXI port or on both, on host DRAM or on HDM (Host Bias).
 *   Design: doc/specs/2026-09-11-partial-write-remeasure-ds.zh.md §5 (the gate
 *   list) on top of doc/specs/2026-09-10-partial-write-paths-lat-bw-ds.zh.md
 *   §5.1 (hard gate G_MASK). Nothing else in this repo checks the 64 bytes:
 *   bw_run counts completions, the traffic generator reports cycles, and the
 *   TGEN trace records hint/PA/issue/done but NOT the strobe. A partial write
 *   that merged from stale memory instead of from the current holder would
 *   produce a clean SUCCESS, a right op count and a plausible latency.
 *
 *   THE THREE PATTERNS, AND WHY THERE ARE THREE. Every line is loaded with
 *   OLD, then (with --holder-cpu) overwritten in a host core's cache with
 *   HOLDER and left dirty, then partially written by the device. Afterwards:
 *
 *     selected bytes    must be the writing PORT's pattern
 *     unselected bytes  must be HOLDER   -- the merge used the CURRENT data
 *                       (OLD would mean it merged from stale memory, which is
 *                        exactly the bug three distinct patterns exist to see;
 *                        with no holder, HOLDER == OLD and this leg is weaker,
 *                        which is why --holder-cpu is the interesting arm)
 *
 *   THE LAYOUT, AND WHY EVERY LINE IS READ BACK. 2N + 2 lines: port 1 writes
 *   lines [0, N), port 0 writes [N, 2N), and the last two are SENTINELS no
 *   port is ever asked to touch. A port that is not selected leaves its region
 *   untouched too, so that region becomes more sentinel lines. A write that
 *   landed on the wrong line, or a port that ran when it should have been
 *   idle, therefore shows up as a sentinel mismatch instead of passing unseen.
 *
 *   PER PORT, NOT SUMMED. The ports carry their OWN masks (--p0-wstrb) and
 *   their OWN device patterns, so a byte from the wrong bank or the wrong port
 *   names which one. An active port must show AW = W = B = N in BSTAT, a
 *   PBEATS delta of N for a partial mask (0 for full64), a witness equal to
 *   its own mask and a SUCCESS completion with N responses. An idle port must
 *   show zero on every channel and a zero PBEATS delta. Comparing the two
 *   ports' SUM would pass a row where one port fell back to full line and the
 *   other carried both.
 *
 *   HDM. --target hdm allocates on the HDM node and derives target_hdm from
 *   the PA proof (hdm_pa_membership), never from the flag; --target dram
 *   proves the opposite. A buffer that is outside, mixed or unprovable is
 *   refused before any register is written: an a{r,w}user[5] that disagrees
 *   with the PA wedges the DCOH MSHR until a power cycle. Host Bias only --
 *   d2h_bypass is never set by this program.
 *
 *   VERDICT IS THE EXIT CODE. 0 = every checked byte matched AND every port
 *   gate held. Non-zero = something did not, or the run could not be made
 *   meaningful (no partial-write bitstream, no hugepage, no PA proof, device
 *   error). The sweeper parses the PWB_PORT / PWB_RESULT lines.
 *
 * Usage:
 *   sudo ./bin/pw_bytes_test [--bdf BDF] [--target dram|hdm] [--node N]
 *                            [--hint nc|nc_push] [--wstrb MASK]
 *                            [--p0-wstrb MASK] [--port p1|p0|both]
 *                            [--holder-cpu C] [--start-state M|S|E]
 *                            [--s-construct two_core] [--cosharer-cpu C]
 *                            [--lines N] [--verbose]
 *   MASK = lo8|lo32|lo63|full64|hi8|alternating32
 */
#include <errno.h>
#include <inttypes.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <immintrin.h>

#include "device/avmm.h"
#include "device/hdm_discover.h"
#include "device/traffic_generator.h"
#include "platform/plat_cli.h"
#include "platform/plat_cpu.h"
#include "platform/plat_mem.h"
#include "platform/plat_ops.h"
#include "coherence/line_state.h"

#define LINE   64u
#define NSENT  2u                 /* sentinel lines past both port regions */

/* Four byte patterns that share no byte value, so a mismatch names which
 * source the byte came from instead of only saying "wrong". One device
 * pattern PER PORT, so a byte written by the wrong port names that port. */
#define PAT_OLD    0x1111111111111111ULL
#define PAT_HOLDER 0x2222222222222222ULL
#define PAT_DEV_P1 0xA5A5A5A5A5A5A5A5ULL
#define PAT_DEV_P0 0x5C5C5C5C5C5C5C5CULL

static int verbose;

/* One port's plan, and what the hardware said that port did. */
typedef struct {
    int           active;
    uint64_t      mask;          /* resolved strobe of this port's writes   */
    uint64_t      pattern;       /* this port's device pattern               */
    uint32_t      first;         /* first line of its region                 */
    tgen_status_t status;
    uint32_t      resp;
    uint64_t      aw_fire, w_fire, b_fire;
    uint64_t      pbeats0, pbeats_delta, witness;
    int           ok;
} port_t;

static void fill_line(volatile uint8_t *p, uint64_t pat64)
{
    for (unsigned i = 0; i < LINE / 8; i++)
        ((volatile uint64_t *)p)[i] = pat64;
}

static void flush_line(volatile uint8_t *p)
{
    _mm_clflush((const void *)p);
    _mm_mfence();
}

static uint8_t pat_byte(uint64_t pat, unsigned b)
{
    return (uint8_t)(pat >> (8 * (b % 8)));
}

/* Which pattern a wrong byte matches, for the diagnostic. */
static const char *byte_source(uint8_t got, unsigned b)
{
    if (got == pat_byte(PAT_OLD, b))    return "OLD (stale memory)";
    if (got == pat_byte(PAT_HOLDER, b)) return "HOLDER";
    if (got == pat_byte(PAT_DEV_P1, b)) return "port-1 device data";
    if (got == pat_byte(PAT_DEV_P0, b)) return "port-0 device data";
    return "no known pattern";
}

static int parse_hint(const char *s, uint8_t *hint4)
{
    if (!strcmp(s, "nc"))      { *hint4 = TGEN_HINT_WR_NC;      return 0; }
    if (!strcmp(s, "nc_push")) { *hint4 = TGEN_HINT_WR_NC_PUSH; return 0; }
    return -1;
}

static int parse_start_state(const char *s, state_e *st)
{
    if (!strcmp(s, "M")) { *st = ST_M; return 0; }
    if (!strcmp(s, "S")) { *st = ST_S; return 0; }
    if (!strcmp(s, "E")) { *st = ST_E; return 0; }
    return -1;
}

/* Arm both engines from the active ports' configs, wait, ACK. @bar selects a
 * Write-Barrier ext-op per active port instead of the measured writes. */
static int launch(tgen_handle_t *h, port_t P[2], uint64_t phys, uint32_t n,
                  uint8_t hint4, int target_hdm, int bar,
                  tgen_batch_result_t *br)
{
    tgen_config_t c[2];

    for (int p = 0; p < 2; p++) {
        memset(&c[p], 0, sizeof(c[p]));
        c[p].address    = phys + (uint64_t)P[p].first * LINE;
        c[p].skip_reset = 1;
        c[p].is_write   = 1;
        c[p].target_hdm = target_hdm;
        if (bar) {
            /* Full-line by construction: a barrier is an extended op, not a
             * data write, and the RTL exempts it from the mask. */
            c[p].times      = 1;
            c[p].stride     = 0;
            c[p].cache_hint = TGEN_HINT_EXT_BARRIER;
        } else {
            c[p].times      = n;
            c[p].stride     = LINE;
            c[p].cache_hint = hint4;
            c[p].pattern    = P[p].pattern;
            c[p].wstrb      = P[p].mask;
        }
    }
    memset(br, 0, sizeof(*br));
    if (tgen_dual_launch(h, P[1].active ? &c[1] : NULL,
                         P[0].active ? &c[0] : NULL, 0) != 0)
        return -1;
    return tgen_wait_batch_timeout(h, br, 5000);
}

int main(int argc, char **argv)
{
    const char *bdf = "0000:bd:00.1", *target = "dram", *hint_name = "nc";
    const char *mask_name = "lo8", *p0_mask_name = NULL, *port_name = "p1";
    const char *start_state_name = "M", *s_construct = "two_core";
    int node = -1, holder_cpu = -1, cosharer_cpu = -1, lines = 8;
    state_e start_state = ST_M;
    const plat_opt_t opts[] = {
        { "bdf",        PLAT_OPT_STR,  &bdf,          "PCI BDF (default 0000:bd:00.1)" },
        { "target",     PLAT_OPT_STR,  &target,       "dram | hdm (default dram)" },
        { "node",       PLAT_OPT_INT,  &node,         "NUMA node; dram default 1, hdm default = discovered" },
        { "hint",       PLAT_OPT_STR,  &hint_name,    "nc | nc_push (default nc)" },
        { "wstrb",      PLAT_OPT_STR,  &mask_name,    "port-1 mask, and port-0's unless --p0-wstrb" },
        { "p0-wstrb",   PLAT_OPT_STR,  &p0_mask_name, "port-0 mask (default = --wstrb)" },
        { "port",       PLAT_OPT_STR,  &port_name,    "p1 | p0 | both (default p1)" },
        { "holder-cpu", PLAT_OPT_INT,  &holder_cpu,   "core that holds every line dirty (default none)" },
        { "start-state",PLAT_OPT_STR,  &start_state_name,
          "M | S | E start state when --holder-cpu is set (default M)" },
        { "s-construct",PLAT_OPT_STR,  &s_construct,
          "host-S construction: two_core (default and only supported)" },
        { "cosharer-cpu", PLAT_OPT_INT, &cosharer_cpu,
          "same-socket S co-sharer for --start-state S" },
        { "lines",      PLAT_OPT_INT,  &lines,        "lines written per active port (default 8)" },
        { "verbose",    PLAT_OPT_FLAG, &verbose,      "print every line" },
        { NULL, 0, NULL, NULL }
    };
    port_t P[2];
    uint8_t hint4 = 0;
    int is_hdm, hdm_node = -1, target_hdm = 0, rc = 0, prc;
    uint32_t n, total;
    plat_buf_t buf;
    tgen_handle_t h;
    tgen_batch_result_t br;
    tgen_bstat_t snap;
    unsigned long checked = 0, mism = 0, sent_lines = 0, sent_mism = 0;
    int port_gates = 1;

    prc = plat_cli_parse(argc, argv, opts, "pw_bytes_test",
                         "byte correctness of a device partial write");
    if (prc) return prc > 0 ? 0 : 2;

    memset(P, 0, sizeof(P));
    memset(&buf, 0, sizeof(buf));
    if (parse_hint(hint_name, &hint4)) {
        fprintf(stderr, "bad --hint %s (nc|nc_push)\n", hint_name);
        return 2;
    }
    if (parse_start_state(start_state_name, &start_state)) {
        fprintf(stderr, "bad --start-state %s (M|S|E)\n", start_state_name);
        return 2;
    }
    if (strcmp(s_construct, "two_core")) {
        fprintf(stderr, "bad --s-construct %s (two_core only)\n", s_construct);
        return 2;
    }
    if (start_state != ST_M && holder_cpu < 0) {
        fprintf(stderr, "--start-state %s needs --holder-cpu\n", start_state_name);
        return 2;
    }
    if (start_state == ST_S && (cosharer_cpu < 0 || cosharer_cpu == holder_cpu)) {
        fprintf(stderr, "--start-state S needs a distinct --cosharer-cpu\n");
        return 2;
    }
    P[1].mask = tgen_wstrb_from_name(mask_name);
    P[0].mask = p0_mask_name ? tgen_wstrb_from_name(p0_mask_name) : P[1].mask;
    if (!P[1].mask || !P[0].mask) {
        fprintf(stderr, "bad mask (lo8|lo32|lo63|full64|hi8|alternating32)\n");
        return 2;
    }
    if      (!strcmp(port_name, "p1"))   P[1].active = 1;
    else if (!strcmp(port_name, "p0"))  P[0].active = 1;
    else if (!strcmp(port_name, "both")) P[1].active = P[0].active = 1;
    else { fprintf(stderr, "bad --port %s (p1|p0|both)\n", port_name); return 2; }
    if (!strcmp(target, "hdm")) is_hdm = 1;
    else if (!strcmp(target, "dram")) is_hdm = 0;
    else { fprintf(stderr, "bad --target %s (dram|hdm)\n", target); return 2; }
    if (lines < 1 || lines > 2048) { fprintf(stderr, "bad --lines\n"); return 2; }
    n = (uint32_t)lines;
    total = 2 * n + NSENT;
    P[1].pattern = PAT_DEV_P1; P[1].first = 0;
    P[0].pattern = PAT_DEV_P0; P[0].first = n;

    /* The HDM node is needed on BOTH targets: an HDM run must be inside it,
     * a DRAM run must be provably outside it. */
    if (hdm_discover(&hdm_node) != 0) hdm_node = -1;
    if (is_hdm) {
        if (node < 0) node = hdm_node;
        if (node < 0 || node != hdm_node) {
            fprintf(stderr, "REFUSED: --target hdm needs the HDM node (found %d, "
                            "asked %d)\n", hdm_node, node);
            return 1;
        }
    } else if (node < 0) {
        node = 1;
    }

    if (avmm_check_version(bdf) != 0 || tgen_open(&h, bdf) != 0) {
        fprintf(stderr, "FPGA BAR unavailable for %s (enable PCI COMMAND "
                        "Memory/Bus Master first)\n", bdf);
        return 1;
    }
    /* A full64 run is a CONTROL and is legal on any image; a partial one is
     * not. Refuse rather than run: on an old image the strobe write vanishes
     * and every byte would match, so the test would PASS while proving the
     * opposite of what its name says. */
    for (int p = 0; p < 2; p++)
        if (P[p].active && P[p].mask != TGEN_WSTRB_FULL &&
            tgen_pw_probe(&h, NULL) != 0) {
            fprintf(stderr, "pw_bytes_test: no partial-write bitstream -- a "
                            "partial run here would pass by driving all-ones.\n");
            tgen_close(&h);
            return 1;
        }
    if (plat_buf_alloc(&buf, 2u << 20, node, PLAT_PAGE_2M) != 0) {
        tgen_close(&h);
        return 1;
    }
    if (buf.nchunks != 1) {
        fprintf(stderr, "buffer is fragmented (%zu chunks)\n", buf.nchunks);
        rc = 1; goto out;
    }

    /* ---- THE target_hdm PROOF: from the PA, never from the flag ------- */
    {
        uint64_t phys = buf.chunks[0].phys, bytes = (uint64_t)total * LINE;
        int m = hdm_node >= 0 ? hdm_pa_membership(phys, bytes, hdm_node)
                              : HDM_PA_OUTSIDE;
        if (is_hdm && m != HDM_PA_INSIDE) {
            fprintf(stderr, "REFUSED: cannot prove PA 0x%" PRIx64 "+%" PRIu64
                    " is inside HDM node %d (membership %d); target_hdm would "
                    "be a guess\n", phys, bytes, hdm_node, m);
            rc = 1; goto out;
        }
        if (!is_hdm && m != HDM_PA_OUTSIDE) {
            fprintf(stderr, "REFUSED: a host-DRAM buffer at PA 0x%" PRIx64
                    " overlaps HDM node %d (membership %d)\n",
                    phys, hdm_node, m);
            rc = 1; goto out;
        }
        target_hdm = is_hdm;
    }

    printf("pw_bytes_test: bdf=%s target=%s node=%d target_hdm=%d d2h_bypass=0 "
           "hint=%s port=%s p1_mask=%s(0x%016llx) p0_mask=%s(0x%016llx) "
           "holder_cpu=%d start_state=%s cosharer_cpu=%d lines_per_port=%u "
           "sentinels=%u pa=0x%" PRIx64 "\n",
           bdf, target, node, target_hdm, hint_name, port_name,
           tgen_wstrb_name(P[1].mask), (unsigned long long)P[1].mask,
           tgen_wstrb_name(P[0].mask), (unsigned long long)P[0].mask,
           holder_cpu, start_state_name, cosharer_cpu, n, NSENT,
           buf.chunks[0].phys);

    /* ---- 1. memory, 2. optionally build the requested host state ------- */
    for (uint32_t i = 0; i < total; i++) {
        volatile uint8_t *v = (volatile uint8_t *)buf.base + (size_t)i * LINE;
        /* Clean S/E must agree with memory. M keeps OLD in memory and puts
         * HOLDER only in the dirty private copy, which detects stale merges. */
        fill_line(v, (holder_cpu >= 0 && start_state != ST_M)
                     ? PAT_HOLDER : PAT_OLD);
        flush_line(v);
    }
    if (holder_cpu >= 0) {
        if (plat_cpu_pin(holder_cpu) != 0) {
            fprintf(stderr, "cannot pin to cpu %d\n", holder_cpu);
            rc = 1; goto out;
        }
        if (start_state == ST_M) {
            /* NOT flushed: memory still holds OLD, so a merge that reads
             * stale memory is distinguishable in the readback. */
            for (uint32_t i = 0; i < total; i++)
                fill_line((volatile uint8_t *)buf.base + (size_t)i * LINE,
                          PAT_HOLDER);
            _mm_mfence();
        } else {
            /* Reuse the latency experiment's clean-E and same-socket S
             * construction. Memory already holds HOLDER for clean states;
             * this gate verifies selected-byte replacement and retention. */
            for (uint32_t i = 0; i < total; i++)
                ls_seed_line((volatile uint64_t *)((uint8_t *)buf.base +
                             (size_t)i * LINE), ST_E, 0);
            _mm_mfence();
            if (start_state == ST_S) {
                ls_cfg_t cfg = {
                    .keeper_cpu = holder_cpu,
                    .cosharer_cpu = cosharer_cpu,
                    .disp_cpu = -1, .disp_node = -1, .thrash_mb = 0,
                    .tgen = NULL, .target_hdm = 0,
                };
                ls_build_shared(LS_S_TWO_CORE, &cfg, buf.base,
                                buf.chunks[0].phys, (int)total);
            }
        }
    }

    /* ---- 3. the device writes, one task, per-port config ------------- */
    if (tgen_reset(&h) || tgen_check_ready(&h) || tgen_set_mode(&h, 0) ||
        tgen_pw_disarm(&h) || tgen_bstat_arm(&h)) {
        fprintf(stderr, "could not reach idle / arm BSTAT before the launch\n");
        rc = 1; goto out;
    }
    for (int p = 0; p < 2; p++)
        (void)tgen_pw_readback(&h, p, NULL, &P[p].pbeats0);
    if (launch(&h, P, buf.chunks[0].phys, n, hint4, target_hdm, 0, &br) != 0) {
        fprintf(stderr, "device write batch did not complete: p1 %s p0 %s\n",
                tgen_status_str(br.p1.status), tgen_status_str(br.p0.status));
        rc = 1;
    }
    memset(&snap, 0, sizeof(snap));
    if (tgen_bstat_snapshot(&h, &snap, 1000) != 0) {
        fprintf(stderr, "tgen_bstat_snapshot failed -- no per-port evidence\n");
        rc = 1;
    }
    /* The witness pair is valid only while the port is quiescent: it is, one
     * ACK after the last completion, and BEFORE the barrier below. */
    for (int p = 0; p < 2; p++) {
        uint64_t pb = 0;
        if (tgen_pw_readback(&h, p, &P[p].witness, &pb) != 0) rc = 1;
        P[p].pbeats_delta = (pb - P[p].pbeats0) & TGEN_PW_PBEATS_MASK;
        P[p].aw_fire = tgen_bstat_ch(&snap, p, TGEN_BSTAT_CH_AW, TGEN_BSTAT_FIRE);
        P[p].w_fire  = tgen_bstat_ch(&snap, p, TGEN_BSTAT_CH_W,  TGEN_BSTAT_FIRE);
        P[p].b_fire  = tgen_bstat_ch(&snap, p, TGEN_BSTAT_CH_B,  TGEN_BSTAT_FIRE);
    }
    P[1].status = br.p1.status; P[1].resp = br.p1.resp_counter;
    P[0].status = br.p0.status; P[0].resp = br.p0.resp_counter;
    /* A barrier per active port, so the readback is ordered after every
     * write the port issued. It is full-line and moves neither the witness
     * (last NON-barrier beat) nor PBEATS. */
    if (rc == 0 &&
        launch(&h, P, buf.chunks[0].phys, n, hint4, target_hdm, 1, &br) != 0) {
        fprintf(stderr, "barrier batch did not complete\n");
        rc = 1;
    }
    (void)tgen_set_mode(&h, 0);

    for (int p = 1; p >= 0; p--) {
        port_t *q = &P[p];
        uint64_t want_pb = (q->active && q->mask != TGEN_WSTRB_FULL) ? n : 0;
        uint64_t want_ops = q->active ? n : 0;
        q->ok = q->aw_fire == want_ops && q->w_fire == want_ops &&
                q->b_fire == want_ops && q->pbeats_delta == want_pb;
        if (q->active)
            q->ok = q->ok && q->status == TGEN_STATUS_SUCCESS &&
                    q->resp == n && q->witness == q->mask;
        port_gates &= q->ok;
        printf("PWB_PORT port=%d active=%d mask=0x%016llx pattern=0x%016llx "
               "lines=%u status=%s resp=%u aw_fire=%llu w_fire=%llu b_fire=%llu "
               "pbeats_delta=%llu expect_pbeats=%llu witness=0x%016llx "
               "expect_witness=0x%016llx ok=%d\n",
               p, q->active, (unsigned long long)q->mask,
               (unsigned long long)q->pattern, q->active ? n : 0,
               tgen_status_str(q->status), q->resp,
               (unsigned long long)q->aw_fire, (unsigned long long)q->w_fire,
               (unsigned long long)q->b_fire,
               (unsigned long long)q->pbeats_delta, (unsigned long long)want_pb,
               (unsigned long long)q->witness,
               (unsigned long long)(q->active ? q->mask : 0), q->ok);
    }
    if (rc) goto out;

    /* ---- 4. read every line back from the coherent point -------------- */
    for (uint32_t i = 0; i < total; i++) {
        volatile uint8_t *v = (volatile uint8_t *)buf.base + (size_t)i * LINE;
        uint64_t base_pat = holder_cpu >= 0 ? PAT_HOLDER : PAT_OLD;
        const port_t *w = NULL;
        uint8_t got[LINE];
        unsigned bad = 0;

        if (P[1].active && i < n) w = &P[1];
        else if (P[0].active && i >= n && i < 2 * n) w = &P[0];
        /* The flush drops any host copy (a sentinel line is still dirty in
         * the holder), so the load is served by the merged line. */
        flush_line(v);
        memcpy(got, (const void *)v, LINE);
        for (unsigned b = 0; b < LINE; b++) {
            int sel = w && ((w->mask >> b) & 1);
            uint8_t want = pat_byte(sel ? w->pattern : base_pat, b);
            checked++;
            if (got[b] != want) {
                bad++;
                if (++mism <= 8)
                    fprintf(stderr, "line %u byte %2u: got 0x%02x (%s) want 0x%02x "
                            "(%s)\n", i, b, got[b], byte_source(got[b], b), want,
                            !w ? "sentinel: untouched" :
                            sel ? "selected" : "unselected");
            }
        }
        if (!w) { sent_lines++; if (bad) sent_mism++; }
        if (verbose)
            printf("  line %3u pa=0x%012" PRIx64 " %s mismatches=%u\n", i,
                   buf.chunks[0].phys + (uint64_t)i * LINE,
                   !w ? "sentinel" : (w == &P[1] ? "port1" : "port0"), bad);
    }

out:
    /* Leave both banks full-line whatever happened: the strobe is sticky past
     * process exit, and the next tool's full-line write must not inherit it. */
    (void)tgen_pw_disarm(&h);
    plat_buf_free(&buf);
    tgen_close(&h);

    printf("PWB_RESULT target=%s node=%d target_hdm=%d hint=%s port=%s "
           "holder_cpu=%d start_state=%s cosharer_cpu=%d bytes_checked=%lu "
           "mismatches=%lu sentinel_lines=%lu "
           "sentinel_mismatches=%lu port_gates=%s verdict=%s\n",
           target, node, target_hdm, hint_name, port_name, holder_cpu,
           start_state_name, cosharer_cpu, checked, mism, sent_lines, sent_mism,
           port_gates ? "PASS" : "FAIL",
           (rc == 0 && mism == 0 && port_gates && checked) ? "PASS" : "FAIL");
    printf("pw_bytes_test: %lu bytes checked, %lu mismatches -> %s\n", checked,
           mism, (rc == 0 && mism == 0 && port_gates && checked) ? "PASS" : "FAIL");
    return (rc == 0 && mism == 0 && port_gates && checked) ? 0 : 1;
}
