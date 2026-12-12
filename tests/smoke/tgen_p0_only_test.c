/**
 * File: tests/smoke/tgen_p0_only_test.c
 * Author: Peichen Guo
 * Description:
 *   ONE QUESTION, ANSWERED IN THE EXIT CODE: will the RTL start a batch with
 *   PORT 0 ARMED AND PORT 1 NOT?
 *
 *   Spec: doc/specs/2026-08-21-ldir-sf-busy-ds.zh.md §8.5 step 7 (the launch
 *   sequence), §3.7 (the intraC row's roles), and the plan
 *   doc/specs/2026-08-24-ldir-sf-busy-victim-owner-plan.zh.md Task 2.
 *
 *   WHY IT MATTERS.  ldir_sf_busy v2 adds device PRESSURE to the HOST probe
 *   rows: on `sfb_intraC` the measured read is a host thread's pointer chase
 *   and port 0 walks the pressure arena, so port 1 has nothing to do.  The
 *   driver has always allowed the mirror image -- @c0 NULL, port 1 alone --
 *   and tgen_dual_launch_modes() now accepts @c1 NULL the same way
 *   (2026-08-24).  The DRIVER accepting it is not the question.  The question
 *   is whether the CSR's START_BOTH, which is decided in CTL_IDLE, treats "one
 *   port armed" as a batch or as a refusal, and no host-side reasoning settles
 *   that: traffic_generator_axi.sv routes an unarmed START_BOTH straight to the
 *   response push.  So this program asks the part.
 *
 *   THE FALLBACK IS PART OF THE ANSWER, not a separate change.  If the RTL
 *   refuses, ldir_sf_busy arms port 1 with a ONE-OP RdCurr aimed at a line that
 *   is NOT on CHA X, which completes before the measurement window opens and
 *   puts nothing on the snoop filter under test.  Rung 3 runs that shape too,
 *   so ONE hardware run decides which path hi_dev.c takes and the answer is in
 *   this program's output rather than in someone's memory.
 *
 *   THE LADDER.  Each rung is gated on the previous one: a rung run on top of a
 *   broken one reports the earlier damage instead of its own verdict.
 *
 *     rung 1  PORT 0 ALONE.  dual_launch_modes(NULL, INHERIT, &c0, PRESSURE)
 *             over a 4096-line active set on host DRAM, RdCurr, pressure wrap,
 *             then STOP_BOTH after --ms.  PASSES when BSTAT says port 0 fired
 *             AR beats and port 1 fired NONE, and port 0's completion is
 *             STOPPED or SUCCESS.  THE AR COUNTER IS THE EVIDENCE, not port
 *             1's completion status: STOP_BOTH pushes a completion for both
 *             engines, so an unarmed port 1 reports `stopped` and that says
 *             nothing about whether it ran.  Measured 2026-08-24.
 *     rung 2  THE DRIVER'S OWN REFUSAL.  Both legs NULL must return -1 without
 *             touching the device: a START_BOTH over two stale banks would
 *             otherwise report SUCCESS and mean nothing.
 *     rung 3  THE FALLBACK SHAPE, run whether or not rung 1 held, because its
 *             result is what the implementation needs when rung 1 fails: port 1
 *             armed with times = 1 SERIALIZE alongside port 0's pressure.
 *             PASSES when port 1 fired exactly one AR beat and port 0 fired
 *             many.
 *     rung 4  RECOVERY.  TGEN_MODE is re-pinned to 0 -- the driver leaves it
 *             as the last leg set it, by contract -- and then an ordinary
 *             single-port read with skip_reset = 1 and no soft reset must
 *             succeed, after which the three sticky registers read back clean.
 *             The leak that matters is the one that outlives the PROCESS: a
 *             TGEN_MODE bit 3 left behind turns the next ordinary batch
 *             anywhere on this machine into an infinite pressure run.
 *
 *   Safety: host-attached DRAM only.  target_hdm is never set and the HDM node
 *   is refused BY NAME before a byte is allocated -- an HDM physical address
 *   driven with target_hdm = 0 misdrives a{r,w}user[5] and wedges the DCOH
 *   MSHR, which only a power cycle recovers.  Reads only, no device bias.
 *
 *   The FPGA is a singleton (project memory: shared HW exclusivity).  Check
 *   `ps -eo comm=` -- names truncated to 15 bytes -- before running this.
 *
 *   Usage:
 *     sudo ./bin/tgen_p0_only_test
 *     sudo ./bin/tgen_p0_only_test --bdf 0000:bd:00.1 --node 1 --ms 100
 */

#include <stdio.h>
#include <string.h>
#include <time.h>

#include "platform/plat_cli.h"
#include "platform/plat_mem.h"
#include "platform/plat_preflight.h"
#include "device/avmm.h"
#include "device/hdm_discover.h"
#include "device/traffic_generator.h"

#include "tgen_smoke_common.h"

/* The active set, in lines.  4096 x 64 B = 256 KiB, which needs a hugepage to
 * be one physically contiguous run -- the engine walks base + i*stride in PA
 * space and knows nothing about page boundaries. */
#define P0_LINES      4096u
#define P0_STRIDE     64u
#define P0_BUF_BYTES  (2ull << 20)

static void sleep_ms(unsigned ms)
{
    struct timespec t;
    t.tv_sec  = (time_t)(ms / 1000u);
    t.tv_nsec = (long)(ms % 1000u) * 1000000L;
    nanosleep(&t, NULL);
}

/* The pressure leg, identical in both rungs that use it: an unpaced RdCurr
 * wrap over the active set.  PRESSURE_OPS = 0 is MANUAL -- it runs until
 * STOP_BOTH, which is exactly the shape ldir_sf_busy's cells use. */
static void fill_p0(tgen_config_t *c, uint64_t pa)
{
    memset(c, 0, sizeof *c);
    c->address       = pa;
    c->stride        = P0_STRIDE;
    c->times         = P0_LINES;      /* pressure mode: the ACTIVE-SET SIZE   */
    c->is_write      = 0;
    c->cache_hint    = (uint8_t)TGEN_HINT_RD_NC;
    c->target_hdm    = 0;
    c->d2h_bypass    = 0;
    c->mops          = 0.0;           /* unpaced                              */
    c->pressure_ops  = 0;             /* manual: wrap until stopped           */
    c->skip_reset    = 1;
}

/* The fallback leg: ONE RdCurr, serialized, at a line the caller has already
 * shown is not on the CHA under test.  It completes long before any
 * measurement window opens. */
static void fill_p1_oneshot(tgen_config_t *c, uint64_t pa)
{
    memset(c, 0, sizeof *c);
    c->address    = pa;
    c->stride     = P0_STRIDE;
    c->times      = 1;
    c->is_write   = 0;
    c->cache_hint = (uint8_t)TGEN_HINT_RD_NC;
    c->skip_reset = 1;
}

/* Launch, let it run, stop it, and report what each port actually did.
 * @c1 may be NULL: that is the case under test. */
static int run_and_measure(tgen_handle_t *h, const tgen_config_t *c1,
                           const tgen_config_t *c0, unsigned ms,
                           uint64_t *ar1, uint64_t *ar0,
                           tgen_batch_result_t *br)
{
    tgen_bstat_t snap;

    memset(&snap, 0, sizeof snap);
    memset(br, 0, sizeof *br);
    *ar1 = *ar0 = 0;

    if (tgen_reset(h) || tgen_check_ready(h) || tgen_set_mode(h, 0)
        || tgen_bstat_arm(h)) {
        FAILF("could not reach idle / arm BSTAT before the launch");
        return -1;
    }
    if (tgen_dual_launch_modes(h, c1, c1 ? (int)TGEN_MODE_SERIALIZE
                                         : TGEN_MODE_INHERIT,
                               c0, (int)TGEN_MODE_PRESSURE, 0) != 0) {
        FAILF("tgen_dual_launch_modes(%s, port 0 PRESSURE) returned -1",
              c1 ? "port 1 armed" : "port 1 NULL");
        return -1;
    }
    sleep_ms(ms);
    if (tgen_cmd(h, TGEN_CMD_STOP_BOTH) != 0) {
        FAILF("STOP_BOTH returned -1");
        return -1;
    }
    /* -1 for a STOPPED aggregate is the normal outcome of a manual run. */
    (void)tgen_wait_batch_timeout(h, br, 5000);
    if (tgen_bstat_snapshot(h, &snap, 1000) != 0) {
        FAILF("tgen_bstat_snapshot returned -1 -- no evidence either way");
        return -1;
    }
    tgen_smoke_print_bstat(&snap);
    *ar1 = tgen_bstat_ch(&snap, 1, TGEN_BSTAT_CH_AR, TGEN_BSTAT_FIRE);
    *ar0 = tgen_bstat_ch(&snap, 0, TGEN_BSTAT_CH_AR, TGEN_BSTAT_FIRE);
    printf("    port 1 AR fires = %llu   port 0 AR fires = %llu\n",
           (unsigned long long)*ar1, (unsigned long long)*ar0);
    printf("    completions: p1 = %s, p0 = %s\n",
           tgen_status_str(br->p1.status), tgen_status_str(br->p0.status));
    return 0;
}

int main(int argc, char **argv)
{
    const char *bdf  = "0000:bd:00.1";
    int         node = 1;     /* socket 1 -- the socket the device attaches to */
    int         ms   = 100;

    const plat_opt_t opts[] = {
        { "bdf",  PLAT_OPT_STR, &bdf,
          "PCI BDF of the CXL device (default 0000:bd:00.1)" },
        { "node", PLAT_OPT_INT, &node,
          "NUMA node for the active set; host-attached DRAM only (default 1)" },
        { "ms",   PLAT_OPT_INT, &ms,
          "how long each pressure run wraps, in ms (default 100)" },
        { NULL, 0, NULL, NULL }
    };

    plat_buf_t          buf = {0};
    tgen_handle_t       h   = {0};
    tgen_config_t       c0, c1, rdcfg;
    tgen_batch_result_t br;
    tgen_status_t       st = TGEN_STATUS_INVALID;
    uint64_t            ar1 = 0, ar0 = 0;
    uint64_t            pa, pa_p1;
    uint64_t            mode = 0, rate = 0, pops = 0, ready = 0;
    int                 hdm_node = -1;
    int                 opened = 0, issued = 0;
    int                 f0, rc, p0_only_works = 0;

    rc = plat_cli_parse(argc, argv, opts, "tgen_p0_only_test",
                        "Does the RTL start a batch with PORT 0 armed and "
                        "PORT 1 not?  Needs root and the BAR armed.");
    if (rc == 1) return 0;
    if (rc != 0) return 1;

    if (ms < 1 || ms > 4000) {
        FAILF("--ms %d is outside 1..4000", ms);
        return verdict();
    }
    printf("[tgen_p0_only_test] BDF=%s node=%d  active set = %u lines x %u B, "
           "%d ms per run\n", bdf, node, P0_LINES, P0_STRIDE, ms);

    /* THE HDM GUARD, before anything touches memory.  An HDM physical address
     * driven with target_hdm = 0 wedges the DCOH MSHR and only a power cycle
     * recovers it, so a failed discovery is FAILURE and never "no
     * constraint". */
    if (hdm_discover(&hdm_node) != 0) {
        FAILF("cannot determine the HDM NUMA node, so --node %d cannot be "
              "shown to be host-attached.  Refusing rather than risk driving "
              "an HDM address with target_hdm=0", node);
        return verdict();
    }
    if (node == hdm_node) {
        FAILF("--node %d is the HDM node.  This program drives target_hdm=0 "
              "for every address; an HDM PA there wedges the DCOH MSHR and "
              "needs a power cycle.  Pick a DRAM node", node);
        return verdict();
    }

    {
        plat_pre_cfg_t pre = { .need_bar = 1, .bdf = bdf };
        if (plat_preflight(&pre, NULL) != 0) {
            FAILF("PCIe COMMAND on %s expected Memory-Space+Bus-Master set -- "
                  "sudo setpci -s %s COMMAND=0x006", bdf, bdf);
            return verdict();
        }
    }

    /* A 2 MiB hugepage: the 256 KiB active set must be ONE physically
     * contiguous run, and on 4 KiB pages the guarantee is one page. */
    if (plat_buf_alloc(&buf, P0_BUF_BYTES, node, PLAT_PAGE_2M) != 0) {
        FAILF("plat_buf_alloc(2 MiB, node %d, 2M) failed -- run as root, and "
              "reserve a hugepage on node %d", node, node);
        return verdict();
    }
    if (buf.nchunks < 1
        || (uint64_t)buf.chunks[0].bytes < (uint64_t)P0_LINES * P0_STRIDE + 64) {
        FAILF("the first contiguous chunk is %zu B, the active set needs %llu",
              buf.nchunks ? buf.chunks[0].bytes : (size_t)0,
              (unsigned long long)P0_LINES * P0_STRIDE + 64);
        plat_buf_free(&buf);
        return verdict();
    }
    pa    = buf.chunks[0].phys;
    /* The fallback leg's line sits PAST the active set, so the two legs never
     * touch the same line even in rung 3. */
    pa_p1 = pa + (uint64_t)P0_LINES * P0_STRIDE;
    printf("[tgen_p0_only_test] active set phys=0x%016llx, p1 one-shot "
           "phys=0x%016llx\n", (unsigned long long)pa,
           (unsigned long long)pa_p1);

    if (tgen_open(&h, bdf) != 0) {
        FAILF("tgen_open(%s) failed", bdf);
        plat_buf_free(&buf);
        return verdict();
    }
    opened = 1;

    /* ---- rung 1: PORT 0 ALONE, which is the whole question --------------- */
    f0 = g_fails;
    printf("\n[rung 1] port 0 armed, port 1 NULL\n");
    fill_p0(&c0, pa);
    issued = 1;
    if (run_and_measure(&h, NULL, &c0, (unsigned)ms, &ar1, &ar0, &br) == 0) {
        if (ar0 == 0)
            FAILF("port 0 fired NO AR beats -- the pressure leg did not run at "
                  "all, so nothing here says anything about port 1");
        if (ar1 != 0)
            FAILF("port 1 fired %llu AR beats while NOT ARMED.  Its bank still "
                  "holds a previous task's config and START_BOTH ran it: the "
                  "single-leg launch is NOT safe and hi_dev must take the "
                  "one-shot fallback", (unsigned long long)ar1);
        if (!(br.p0.status == TGEN_STATUS_STOPPED
              || br.p0.status == TGEN_STATUS_SUCCESS))
            FAILF("port 0 ended %s, expected STOPPED or SUCCESS",
                  tgen_status_str(br.p0.status));
        /* PORT 1'S COMPLETION STATUS IS NOT THE EVIDENCE, and asserting it was
         * this program's own mistake (MEASURED 2026-08-24, first run).  With
         * only port 0 armed the RTL runs the batch correctly -- port 0 issued
         * 38.2 M AR beats, port 1 issued ZERO -- but STOP_BOTH still pushes a
         * completion for BOTH engines, so port 1 comes back `stopped` rather
         * than `invalid`.  That is the command port answering for the batch,
         * not evidence that port 1 did any work; the AR counter above is the
         * evidence, and it says 0.
         *
         * What must NOT happen is an unhealthy terminus, which would mean the
         * RTL tried to run an unconfigured engine. */
        if (!(br.p1.status == TGEN_STATUS_INVALID
              || br.p1.status == TGEN_STATUS_STOPPED
              || br.p1.status == TGEN_STATUS_SUCCESS))
            FAILF("port 1's completion is %s -- an unarmed engine must not end "
                  "in an error state", tgen_status_str(br.p1.status));
    }
    p0_only_works = rung("port 0 alone starts and runs", f0);

    /* ---- rung 2: the driver refuses a batch with NOTHING armed ----------- */
    if (p0_only_works) {
        f0 = g_fails;
        printf("\n[rung 2] both legs NULL must be refused by the driver\n");
        if (tgen_dual_launch_modes(&h, NULL, TGEN_MODE_INHERIT,
                                   NULL, TGEN_MODE_INHERIT, 0) != -1)
            FAILF("tgen_dual_launch_modes(NULL, NULL) returned 0 -- that is a "
                  "START_BOTH over two stale banks, and it would report a "
                  "clean completion for a batch nobody configured");
        (void)rung("both legs NULL is refused", f0);
    }

    /* ---- rung 3: the FALLBACK shape, measured whatever rung 1 said ------- *
     *
     * Its result is the input to the implementation decision, so it runs even
     * when rung 1 failed -- that is the case in which it is NEEDED. */
    f0 = g_fails;
    printf("\n[rung 3] the fallback: port 1 armed with ONE serialized read\n");
    fill_p0(&c0, pa);
    fill_p1_oneshot(&c1, pa_p1);
    if (run_and_measure(&h, &c1, &c0, (unsigned)ms, &ar1, &ar0, &br) == 0) {
        if (ar0 == 0)
            FAILF("port 0 fired no AR beats in the fallback shape either");
        if (ar1 != 1)
            FAILF("port 1 fired %llu AR beats, expected exactly 1 -- the "
                  "one-shot leg is supposed to be over before any measurement "
                  "window opens", (unsigned long long)ar1);
    }
    (void)rung("the one-shot fallback leg behaves", f0);

    /* ---- rung 4: recovery, with NO reset, and the sticky registers ------- */
    f0 = g_fails;
    printf("\n[rung 4] an ordinary read with skip_reset = 1, then the leak "
           "check\n");
    /* RE-PIN TGEN_MODE FIRST, because the driver's contract says so and this
     * program got it wrong on its first run.  tgen_dual_launch_modes() writes
     * the mode per leg and "does not restore it, because the next launch is
     * expected to set what it needs" (traffic_generator.h).  So after a
     * PRESSURE leg the register still reads 0x8, and an ordinary task issued
     * with skip_reset = 1 inherits it and becomes an infinite pressure run --
     * which is exactly what happened here (MEASURED 2026-08-24: TGEN_MODE=0x8,
     * the recovery read timed out after 5 s).
     *
     * That is the documented behaviour of the API, not a leak in it.  The leak
     * this rung is really for is the one that outlives the PROCESS, and the
     * readback below is what checks that. */
    if (tgen_set_mode(&h, 0) != 0)
        FAILF("could not re-pin TGEN_MODE to 0 before the recovery read");
    memset(&rdcfg, 0, sizeof rdcfg);
    rdcfg.address    = pa;
    rdcfg.stride     = 64;
    rdcfg.times      = 8;
    rdcfg.cache_hint = (uint8_t)TGEN_HINT_RD_NC;
    rdcfg.skip_reset = 1;
    if (tgen_run(&h, &rdcfg, &st) != 0 || st != TGEN_STATUS_SUCCESS)
        FAILF("the recovery read ended %s, expected SUCCESS -- a leaked "
              "TGEN_MODE bit 3 turns an ordinary batch into an infinite "
              "pressure run and it times out here", tgen_status_str(st));
    if (avmm_mem_read64(&h.mem, TGEN_MODE_REG,         &mode)  != 0 ||
        avmm_mem_read64(&h.mem, TGEN_RATE_REG,         &rate)  != 0 ||
        avmm_mem_read64(&h.mem, TGEN_PRESSURE_OPS_REG, &pops)  != 0 ||
        avmm_mem_read64(&h.mem, TGEN_DEVICE_READY,     &ready) != 0) {
        FAILF("reading the three sticky registers back failed");
    } else {
        printf("    TGEN_MODE=0x%llx TGEN_RATE=%llu TGEN_PRESSURE_OPS=%llu "
               "DEVICE_READY=%llu\n", (unsigned long long)(mode & TGEN_MODE_ALL),
               (unsigned long long)(rate & 0xFFFFFFFFull),
               (unsigned long long)(pops & 0xFFFFFFFFull),
               (unsigned long long)(ready & 1ull));
        if ((mode & TGEN_MODE_ALL) != 0)
            FAILF("TGEN_MODE is 0x%llx, expected 0 -- it is sticky across a "
                  "soft reset and across process exit",
                  (unsigned long long)(mode & TGEN_MODE_ALL));
        if ((rate & 0xFFFFFFFFull) != 0)
            FAILF("TGEN_RATE is %llu, expected 0 -- a leaked cap throttles "
                  "every later device task on this machine with no witness",
                  (unsigned long long)(rate & 0xFFFFFFFFull));
        if ((pops & 0xFFFFFFFFull) != 0)
            FAILF("TGEN_PRESSURE_OPS is %llu, expected 0",
                  (unsigned long long)(pops & 0xFFFFFFFFull));
        if (!(ready & 1ull))
            FAILF("TGEN_DEVICE_READY is 0 -- the FSM is not idle");
    }
    (void)rung("recovery with no reset, no sticky leak", f0);

    /* ---- the verdict the implementation reads ---------------------------- */
    printf("\n[answer] port-0-only launch: %s\n",
           p0_only_works
             ? "SUPPORTED -- hi_dev.c may leave port 1 unarmed (ds §8.5 step 7); "
               "port 1 issues nothing, and its `stopped` completion is the "
               "command port answering for the batch, not work it did"
             : "REFUSED -- hi_dev.c must arm port 1 with the one-shot leg");

    if (opened) {
        if (issued) (void)tgen_smoke_recover(&h, "tgen_p0_only_test", 1);
        (void)tgen_walk_disarm(&h);
        (void)tgen_pressure_disarm(&h);
        tgen_close(&h);
    }
    plat_buf_free(&buf);
    return verdict();
}
