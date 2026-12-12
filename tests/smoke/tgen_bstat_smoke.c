/**
 * File: tests/smoke/tgen_bstat_smoke.c
 * Author: Peichen Guo
 * Description:
 *   Bring-up smoke test for the BSTAT (batch statistics) counter file — the
 *   45-counter snapshot frame at TGEN_BSTAT_CTRL/SEL/VAL (BAR2 0x2E8/F0/F8),
 *   new in bitstream TIMESTAMP 0x2026_0813_0359. Gate for §4.4 of
 *   doc/specs/2026-08-13-tgen-devbias-pressure-host-impl-plan.md.
 *
 *   It runs the smallest thing that can produce a known counter value: ONE
 *   single-port task of 64 RdCurr reads over 64 consecutive cache lines of
 *   host-attached DRAM, with the counters armed around it. Every op count in
 *   the snapshot is then a number this program chose, not a number it has to
 *   interpret.
 *
 *   PASS CRITERIA (exit code, not eyeball) — plan §4.4:
 *     1. the task itself reports TGEN_STATUS_SUCCESS;
 *     2. BAT_OPS_ISSUED == BAT_OPS_DONE == 64;
 *     3. every relation in tgen_bstat_check_identities() holds;
 *     4. port 0's AR_FIRE is 0 and port 1's is exactly 64 — only the port we
 *        launched ran. (The plan asks for the P0 half; the P1 half is what
 *        makes it a statement instead of half of one, and it is exact: a
 *        64-op read task issues 64 ARs and nothing else does.)
 *     5. BSTAT_INFLIGHT_UNDERFLOW == 0;
 *     6. TGEN_DEVICE_READY reads 1 at exit — the plan's gate is "the smoke
 *        test passes AND dev_ready.py still reports idle afterwards", so this
 *        program checks that itself rather than leaving it to a second tool.
 *
 *   All 45 counters are printed before the criteria are evaluated, so a
 *   failure is diagnosable from the log alone and nobody has to re-run the
 *   device to find out what it said.
 *
 *   THE ONE ORDERING TRAP, AND WHY THIS PROGRAM RESETS BY HAND.
 *
 *   A soft reset DISARMS BSTAT. traffic_generator_csr.sv pushes a
 *   TGEN_SOFT_RESET write into the command FIFO as TGEN_CMD_RESET_BOTH, and
 *   traffic_generator_axi.sv folds `ctl_state == CTL_IDLE && cmd_is_reset` into
 *   bstat_disarm_strobe — which zeroes the counters AND clears `armed`, so the
 *   window reads as an empty batch rather than a short one. tgen_run_timed()
 *   soft-resets in its step 0 by default, so the obvious sequence
 *   (arm, then tgen_run_timed) measures nothing at all and the only symptom is
 *   an all-zero snapshot. This program therefore does its own
 *   tgen_reset() + tgen_check_ready() FIRST, arms second, and launches with
 *   skip_reset=1. tgen_pressure_start() orders it the same way, for the same
 *   reason.
 *
 *   (The other two BSTAT traps do not apply here and are not exercised: a CLST
 *   global START also disarms, and CLEAR_ARM does not clear the shadow bank.
 *   This program starts no trace and reads VAL only through
 *   tgen_bstat_snapshot().)
 *
 *   Safety: host-attached DRAM only (target_hdm=0, so the wedge invariant of
 *   a{r,w}user[5] is never touched), reads only, and the non-allocating RD_NC
 *   hint. It never sets device bias and never enters pressure mode.
 *
 *   Usage:
 *     sudo ./bin/tgen_bstat_smoke
 *     sudo ./bin/tgen_bstat_smoke --bdf 0000:bd:00.1 --node 1
 */

#include <stdio.h>
#include <string.h>
#include <immintrin.h>

#include "platform/plat_cli.h"
#include "platform/plat_mem.h"
#include "platform/plat_preflight.h"
#include "device/avmm.h"
#include "device/hdm_discover.h"
#include "device/traffic_generator.h"

#include "tgen_smoke_common.h"

/* 64 lines x 64 B = one 4 KiB page. Both numbers are criteria, so they are
 * named once and used everywhere. */
#define BSTAT_LINES   64u
#define BSTAT_STRIDE  64u
#define BSTAT_SPAN    (BSTAT_LINES * BSTAT_STRIDE)

/* Enough that a diagnostic never has to be truncated to fit. */
#define WHY_LEN       256

/* ---- main ---------------------------------------------------------------- */

int main(int argc, char **argv)
{
    const char *bdf  = "0000:bd:00.1";
    int         node = 1;   /* socket 1: the socket the CXL device attaches to */

    const plat_opt_t opts[] = {
        { "bdf",  PLAT_OPT_STR, &bdf,
          "PCI BDF of the CXL device (default 0000:bd:00.1)" },
        { "node", PLAT_OPT_INT, &node,
          "NUMA node for the 4 KiB test page; host-attached DRAM only "
          "(default 1)" },
        { NULL, 0, NULL, NULL }
    };

    plat_buf_t          buf = {0};
    tgen_handle_t       h   = {0};
    tgen_bstat_t        b;
    tgen_config_t       cfg;
    tgen_status_t       st      = TGEN_STATUS_INVALID;
    uint32_t            cycles  = 0;
    uint64_t            phys    = 0, ready = 0, mode = 0;
    char                why[WHY_LEN];
    unsigned            i;
    int                 opened   = 0;
    int                 hdm_node = -1;
    int                 rc;

    rc = plat_cli_parse(argc, argv, opts, "tgen_bstat_smoke",
                        "BSTAT bring-up smoke: arm, run 64 single-port RdCurr "
                        "reads over host DRAM, shutter, check the counters. "
                        "Needs root and the BAR armed.");
    if (rc == 1) return 0;
    if (rc != 0) return 1;

    printf("[tgen_bstat_smoke] BDF=%s node=%d  %u reads, stride %u B\n",
           bdf, node, BSTAT_LINES, BSTAT_STRIDE);

    /* THE HDM GUARD, and it comes before anything else touches memory.
     *
     * --node puts this project's one confirmed power-cycle-only failure one
     * keystroke away: an HDM physical address driven with target_hdm=0
     * misdrives a{r,w}user[5] and wedges the DCOH MSHR, which NO reset
     * recovers — not soft reset, not CXL Reset, not PCIe reset.
     * This program is host-attached memory only and hard-wires
     * target_hdm=0, so the node it allocates from must not be the HDM node.
     * plat_buf_alloc() binds MPOL_BIND and then VERIFIES every page landed on
     * the node it asked for, so "not the HDM node" is a sound proof that no PA
     * used below is inside the HDM window.
     *
     * A failed discovery is treated as FAILURE, never as "no constraint" —
     * the same rule bw_run applies to its own PA-window proof. Nothing here is
     * worth a power cycle. */
    if (hdm_discover(&hdm_node) != 0) {
        FAILF("cannot determine the HDM NUMA node, so --node %d cannot be "
              "shown to be host-attached. Refusing rather than risk driving an "
              "HDM address with target_hdm=0, which wedges the DCOH MSHR and "
              "needs a power cycle. The discovery ladder starts at "
              "/sys/bus/cxl/devices/region*/target_node — load the CXL driver "
              "and re-run", node);
        return verdict();
    }
    if (node == hdm_node) {
        FAILF("--node %d is the HDM node. This test drives host-attached "
              "memory with target_hdm=0; on an HDM address that misdrives "
              "a{r,w}user[5] and wedges the DCOH MSHR, recoverable only by a "
              "power cycle. Pick a DRAM node (0 or 1 on this host)", node);
        return verdict();
    }

    /* Without Memory-Space + Bus-Master every MMIO read
     * returns all-ones and every write vanishes, with no error anywhere. A
     * PCIe reset clears COMMAND back to 0, so this is checked per run, not
     * per boot.
     *
     * Through the L0 preflight, not the deprecated include/util.h shim: the
     * shim printed its success line to STDOUT, which is the stream an
     * operator's wrapper script parses, and it could not record the COMMAND
     * value into a run manifest. .need_bar is the only check demanded here —
     * root is proved by plat_buf_alloc's pagemap read, and this program touches
     * no MSR. */
    {
        plat_pre_cfg_t pre = { .need_bar = 1, .bdf = bdf };
        if (plat_preflight(&pre, NULL) != 0) {
            FAILF("PCIe COMMAND on %s expected Memory-Space+Bus-Master set, got "
                  "them clear — sudo setpci -s %s COMMAND=0x006", bdf, bdf);
            return verdict();
        }
    }
    if (avmm_check_version(bdf) != 0) {
        FAILF("avmm_check_version(%s) expected to read the BAR2 TIMESTAMP "
              "register, got a read error", bdf);
        return verdict();
    }

    /* The L0 allocator, not a hand-rolled mmap: it binds to @node, prefaults,
     * mlocks, VERIFIES every page landed on the node it asked for, and resolves
     * the PA. 4 KiB pages are named explicitly (plat_mem has no default) —
     * that is fine here because the working set is exactly one page, so PA
     * fragmentation cannot reach it. */
    if (plat_buf_alloc(&buf, 64 * 1024, node, PLAT_PAGE_4K) != 0) {
        FAILF("plat_buf_alloc(64 KiB, node %d, 4K) expected 0, got failure — "
              "run as root (/proc/self/pagemap + mlock)", node);
        return verdict();
    }
    if (buf.nchunks < 1 || buf.chunks[0].bytes < BSTAT_SPAN) {
        FAILF("the first physically-contiguous chunk is %zu B, need %u B for "
              "%u lines at stride %u",
              buf.nchunks ? buf.chunks[0].bytes : (size_t)0,
              BSTAT_SPAN, BSTAT_LINES, BSTAT_STRIDE);
        plat_buf_free(&buf);
        return verdict();
    }
    phys = buf.chunks[0].phys;
    printf("[tgen_bstat_smoke] test page: virt=%p phys=0x%016llx (%zu B "
           "contiguous)\n", buf.chunks[0].virt, (unsigned long long)phys,
           buf.chunks[0].bytes);

    /* Drop the host's copies of the lines the allocator just wrote. Not a
     * criterion — RdCurr completes whether the line is in a host cache or in
     * DRAM — but it keeps the window free of a dirty-forward path nobody
     * asked for, and it costs one instruction per line. */
    for (i = 0; i < BSTAT_LINES; i++)
        _mm_clflush((char *)buf.chunks[0].virt + i * BSTAT_STRIDE);
    _mm_mfence();

    if (tgen_open(&h, bdf) != 0) {
        FAILF("tgen_open(%s) expected 0, got failure — BAR2 did not map", bdf);
        plat_buf_free(&buf);
        return verdict();
    }
    opened = 1;

    /* ---- reset FIRST, arm SECOND. See the header. ----------------------- */
    if (tgen_reset(&h) != 0 || tgen_check_ready(&h) != 0) {
        FAILF("tgen_reset + tgen_check_ready expected the FSM to come back "
              "idle before arming, got a failure");
        goto out;
    }

    /* TGEN_MODE and TGEN_RATE are sticky across tasks, across a soft reset and
     * across process exit, so a leftover from someone else's run is programmed
     * state this test would otherwise inherit. SERIALIZE in particular would
     * still produce 64 ops and pass every criterion here while measuring a
     * different engine. Pin both, and SAY what was found.
     *
     * The TGEN_RATE pin is now belt-and-braces — tgen_run_timed() writes the
     * register from tgen_config_t.mops on every task, so the zero-filled cfg
     * below already programs "unpaced". It stays because this pin also covers
     * the window between here and that write, and because a smoke test that
     * states its preconditions explicitly is the one that diagnoses itself. */
    if (avmm_mem_read64(&h.mem, TGEN_MODE_REG, &mode) != 0) {
        FAILF("avmm_mem_read64(TGEN_MODE_REG) expected 0, got a read error");
        goto out;
    }
    if ((mode & TGEN_MODE_ALL) != 0)
        fprintf(stderr, "[warn] TGEN_MODE was 0x%llx on entry (sticky, not set "
                "by this program) — pinning it to 0 for the window\n",
                (unsigned long long)(mode & TGEN_MODE_ALL));
    if (tgen_set_mode(&h, 0) != 0 || tgen_set_rate_mops(&h, 0.0) != 0) {
        FAILF("expected TGEN_MODE=0 and an unpaced TGEN_RATE to program, got a "
              "register write failure");
        goto out;
    }

    if (tgen_bstat_arm(&h) != 0) {
        FAILF("tgen_bstat_arm expected 0, got failure — the CLEAR_ARM strobe "
              "did not reach TGEN_BSTAT_CTRL");
        goto out;
    }

    /* skip_reset=1 is load-bearing, not an optimisation: step 0's soft reset
     * would disarm the counters we just armed. */
    memset(&cfg, 0, sizeof(cfg));
    cfg.address    = phys;
    cfg.times      = BSTAT_LINES;
    cfg.stride     = BSTAT_STRIDE;
    cfg.cache_hint = TGEN_HINT_RD_NC;
    cfg.is_write   = 0;
    cfg.skip_reset = 1;
    cfg.target_hdm = 0;    /* host-attached DRAM — never set this from a guess */
    cfg.d2h_bypass = 0;    /* host bias; device bias is HDM-only               */

    rc = tgen_run_timed(&h, &cfg, &st, &cycles);
    printf("[tgen_bstat_smoke] task: status=%s rc=%d cycles=%u (%llu ns)\n",
           tgen_status_str(st), rc, cycles,
           (unsigned long long)tgen_cycles_to_ns(cycles));

    /* Shutter regardless of how the task ended: a snapshot of a failed batch is
     * the most useful thing in the log when the task itself is the failure. */
    memset(&b, 0, sizeof(b));
    if (tgen_bstat_snapshot(&h, &b, /*timeout_ms=*/10u) != 0) {
        FAILF("tgen_bstat_snapshot expected 0, got failure — the shutter never "
              "landed, which means the AXI clock domain is not advancing "
              "(a wedge), not that the batch was slow");
        goto out;
    }
    tgen_smoke_print_bstat(&b);
    /* The rate above is INFORMATIONAL here and is not a criterion: a 64-op
     * burst is start-up transient from end to end, and the armed window also
     * carries the host's ACK before the shutter. Use bin/bw_run for a rate. */
    printf("[note] the Mops/s above is informational — a 64-op burst never "
           "reaches steady state\n");

    /* ---- the criteria --------------------------------------------------- */

    if (rc != 0 || st != TGEN_STATUS_SUCCESS)
        FAILF("the %u-read RD_NC task expected TGEN_STATUS_SUCCESS, got %s "
              "(rc=%d)", BSTAT_LINES, tgen_status_str(st), rc);

    why[0] = '\0';
    if (tgen_bstat_check_identities(&b, why, sizeof(why)) != 0)
        FAILF("tgen_bstat_check_identities expected every relation to hold, "
              "got: %s — this snapshot is not self-consistent, so no figure in "
              "it is a measurement", why);

    if (b.c[TGEN_BSTAT_BAT_OPS_ISSUED] != (uint64_t)BSTAT_LINES)
        FAILF("BAT_OPS_ISSUED expected %u, got %llu", BSTAT_LINES,
              (unsigned long long)b.c[TGEN_BSTAT_BAT_OPS_ISSUED]);

    if (b.c[TGEN_BSTAT_BAT_OPS_DONE] != (uint64_t)BSTAT_LINES)
        FAILF("BAT_OPS_DONE expected %u, got %llu", BSTAT_LINES,
              (unsigned long long)b.c[TGEN_BSTAT_BAT_OPS_DONE]);

    if (tgen_bstat_ch(&b, 0, TGEN_BSTAT_CH_AR, TGEN_BSTAT_FIRE) != 0)
        FAILF("P0 AR_FIRE expected 0 — only port 1 was launched — got %llu. "
              "Either port 0 is armed from a previous CONFIG_P0, or the two "
              "channel banks are swapped in the index map",
              (unsigned long long)tgen_bstat_ch(&b, 0, TGEN_BSTAT_CH_AR,
                                                TGEN_BSTAT_FIRE));

    if (tgen_bstat_ch(&b, 1, TGEN_BSTAT_CH_AR, TGEN_BSTAT_FIRE) !=
        (uint64_t)BSTAT_LINES)
        FAILF("P1 AR_FIRE expected %u (one AR per requested read), got %llu",
              BSTAT_LINES,
              (unsigned long long)tgen_bstat_ch(&b, 1, TGEN_BSTAT_CH_AR,
                                                TGEN_BSTAT_FIRE));

    /* The same fact read through the classifier a dual-port consumer will use.
     * "P0 AR_FIRE == 0" above is the raw counter; this is the VERDICT, and the
     * two are not the same statement — a port-0 row with valid=0 and one with
     * valid>0/fire=0 both have AR_FIRE == 0, and only one of them is a hardware
     * finding. A single-port batch must classify as NEVER_OFFERED. */
    why[0] = '\0';
    if (tgen_bstat_p0_engaged(&b, why, sizeof(why)) != TGEN_P0_NEVER_OFFERED)
        FAILF("tgen_bstat_p0_engaged on this single-port batch expected "
              "TGEN_P0_NEVER_OFFERED, got: %s", why);
    else
        printf("[p0] %s\n", why);

    /* Redundant with the identity check, and named separately on purpose: this
     * flag is the one that voids every occupancy and Little's-law figure, so a
     * log reader should see it asserted by name. */
    if (b.c[TGEN_BSTAT_INFLIGHT_UNDERFLOW] != 0)
        FAILF("INFLIGHT_UNDERFLOW expected 0, got %llu — a response arrived "
              "for a request the counters never saw issue",
              (unsigned long long)b.c[TGEN_BSTAT_INFLIGHT_UNDERFLOW]);

out:
    if (opened) {
        /* Plan §4.4's gate: the device must still be idle afterwards. Checked
         * here rather than left to a follow-up `scripts/dev_ready.py` run. */
        if (avmm_mem_read64(&h.mem, TGEN_DEVICE_READY, &ready) != 0)
            FAILF("avmm_mem_read64(TGEN_DEVICE_READY) at exit expected 0, got "
                  "a read error");
        else if (!(ready & 1ull))
            FAILF("TGEN_DEVICE_READY at exit expected 1, got 0 — the FSM is "
                  "not idle; scripts/dev_ready.py will report the same");

        /* Recovery LAST, so it is the final thing that touches the device and
         * cannot itself be masked by a later check. This program never enters
         * pressure mode, hence stop_pressure=0. */
        if (g_fails)
            (void)tgen_smoke_recover(&h, "tgen_bstat_smoke", /*stop_pressure=*/0);

        tgen_close(&h);
    }
    plat_buf_free(&buf);
    return verdict();
}
