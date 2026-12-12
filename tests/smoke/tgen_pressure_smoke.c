/**
 * File: tests/smoke/tgen_pressure_smoke.c
 * Author: Peichen Guo
 * Description:
 *   Bring-up smoke test for ACTIVE-SET PRESSURE — TGEN_MODE bit 3 plus
 *   TGEN_PRESSURE_OPS (BAR2 0x0260), new in bitstream TIMESTAMP
 *   0x2026_0813_0359. Gate for §6.3 of
 *   doc/specs/2026-08-13-tgen-devbias-pressure-host-impl-plan.md, and steps 5,
 *   6, 7 and 9 of that plan's §7 bring-up ladder.
 *
 *   In pressure mode TGEN_TIMES stops being an op count and becomes the
 *   ACTIVE-SET SIZE: the engine reads base + i*stride for i in [0, TIMES-1] and
 *   WRAPS instead of stopping. The op count moves to TGEN_PRESSURE_OPS —
 *   0 = manual (runs until stopped), >0 = finite.
 *
 *   A LADDER, NOT A TEST SUITE. Each rung is gated on the previous one, because
 *   rung N run on top of a broken rung N-1 reports the damage rather than its
 *   own verdict, and a bring-up log with five FAIL lines and one cause is worse
 *   than one FAIL line.
 *
 *     rung 1  MANUAL pressure. A @lines-line active set on host DRAM, RdCurr,
 *             ~@ms of wrapping, then a stop. Asserts the run started, that the
 *             stop was graceful and inside the driver's duration ceiling, that
 *             the BSTAT window has nonzero ops with every identity holding, and
 *             that TGEN_MODE bit 3 / TGEN_PRESSURE_OPS came back clean.
 *     rung 2  FINITE pressure. PRESSURE_OPS = @ops over the same active set.
 *             Asserts TGEN_STATUS_SUCCESS, req == resp == @ops, no cycle
 *             counter overflow, and — from the snapshot the driver now takes
 *             itself — BAT_OPS_ISSUED == BAT_OPS_DONE == @ops with every
 *             identity holding. An all-zero snapshot there is the signature of
 *             an arm that did not survive to the launch.
 *     rung 3  RECOVERY. An ordinary single-port read with skip_reset=1 — NO
 *             soft reset anywhere before it. This is the rung that actually
 *             proves the two helpers did not leak TGEN_MODE bit 3: a leaked
 *             bit 3 turns this ordinary task into an infinite pressure run and
 *             it times out.
 *     rung 4  REFUSALS, in two halves. (a) the host-side mirror rejects an
 *             unaligned stride and an out-of-contract duration ceiling, each
 *             with a named reason and without touching the device; (b) the RTL
 *             refuses a launch and the device stays immediately reusable with
 *             no reset.
 *
 *   THE LEAK CHECK COVERS THREE REGISTERS, NOT TWO. TGEN_MODE, TGEN_RATE and
 *   TGEN_PRESSURE_OPS are all sticky across a task, a soft reset and process
 *   exit, and both pressure launch paths program all three. TGEN_RATE is the
 *   one that hides: the engine paces on it with no mode qualifier, so a leaked
 *   cap throttles every later device task on this machine with a clean
 *   completion and a self-consistent BSTAT snapshot. check_clean() reads all
 *   three after every rung, and so does the exit readback.
 *
 *   WHY RUNG 4b IS A COMMAND REFUSAL AND NOT A PRESSURE-GUARD REFUSAL.
 *
 *   tgen_pressure_validate() mirrors the RTL's pressure guard term for term and
 *   is STRICTER on the hint bits, so there is exactly one pressure config the
 *   host passes and the hardware refuses: one issued while a unified trace is
 *   running (`global_running`). Reaching that needs the CLST monitor — a
 *   sibling L1 module — and a CLST global START, which itself disarms BSTAT.
 *   That is a different program. What rung 4b does instead is provoke the
 *   command port's own refusal (START_BOTH with no port armed, which the RTL
 *   decides in CTL_IDLE and routes straight to the response push, skipping
 *   CTL_START entirely) and then prove the property that matters for both
 *   kinds: A REFUSAL IS SAFE AND RETRYABLE — no AR was issued, nothing is in
 *   flight, and the next ordinary task runs with no reset and no drain.
 *
 *   KNOWN BLIND SPOT, recorded rather than papered over: the plan asks rung 1
 *   to assert the terminus is TGEN_STATUS_STOPPED specifically.
 *   tgen_pressure_stop() consumes and ACKs that completion and does not return
 *   the code, so from outside the driver the strongest available assertion is
 *   its return value, which is 0 iff the aggregate was STOPPED **or** SUCCESS
 *   and the run was inside TGEN_PRESSURE_MAX_MS. STOPPED and SUCCESS cannot be
 *   told apart here. Both are healthy for this shape; every unhealthy terminus
 *   (REFUSED, SLVERR, DECERR, INVALID/timeout) is caught.
 *
 *   Safety: host-attached DRAM only (target_hdm is refused by the pressure
 *   guard and is never set), reads only, and the run declares an explicit
 *   duration ceiling that the driver refuses up front if it is out of contract.
 *   It never sets device bias — bit 7 sits next to a{r,w}user[5], whose
 *   misdriving is this project's one confirmed power-cycle-only failure, and
 *   the pressure guard refuses it anyway.
 *
 *   A Ctrl-C during rung 1's sleep is SAFE: tgen_pressure_start() installs an
 *   atexit hook and fatal-signal handlers that clear the three sticky registers
 *   before the process dies. That guard is a property of the driver, not of
 *   this program, so it protects every caller of the API — but check
 *   `sudo python3 scripts/dev_ready.py` afterwards anyway: the guard clears the
 *   registers, it does not ACK a held completion.
 *
 *   Usage:
 *     sudo ./bin/tgen_pressure_smoke
 *     sudo ./bin/tgen_pressure_smoke --bdf 0000:bd:00.1 --node 1 --ms 100
 *     sudo ./bin/tgen_pressure_smoke --ms 1000        # ladder step 9, 1 s
 *     sudo ./bin/tgen_pressure_smoke --ms 4500        # ladder step 9, the max
 *     sudo ./bin/tgen_pressure_smoke --hint 1 --lines 64   # ladder step 8
 */

#include <stdio.h>
#include <string.h>
#include <time.h>
#include <immintrin.h>

#include "platform/plat_cli.h"
#include "platform/plat_mem.h"
#include "platform/plat_preflight.h"
#include "device/avmm.h"
#include "device/hdm_discover.h"
#include "device/traffic_generator.h"

#include "tgen_smoke_common.h"

/* The manual-run duration this program will accept.
 *
 * The driver refuses anything above TGEN_PRESSURE_MAX_MS (5000) at validate
 * time, and then judges the run against the ceiling THIS program declares in
 * tgen_pressure_cfg_t.max_ms — measured from the launch WRITE to the
 * tgen_pressure_stop() call, so it covers the surrounding MMIO as well as the
 * sleep. Declaring max_ms = the requested sleep would therefore fail by however
 * long that register traffic took, so the declared ceiling is the sleep plus
 * this slack, and --ms is capped so the sum stays inside the driver's maximum.
 * Both numbers are named rather than left for the operator to discover. */
#define PRESS_SMOKE_SLACK_MS 500u
#define PRESS_SMOKE_MAX_MS   (TGEN_PRESSURE_MAX_MS - PRESS_SMOKE_SLACK_MS)

/* Ordinary reads used by rungs 3 and 4b. Small on purpose: they are a liveness
 * check, not a measurement. */
#define RECOVERY_READS       8u

#define WHY_LEN              256

/* Read ALL THREE sticky config registers plus DEVICE_READY in one go. They are
 * always wanted together: the leak rule is about all three, and DEVICE_READY is
 * what says whether the answer is even meaningful.
 *
 * TGEN_RATE is in the list because it is the one a reader forgets. Both
 * pressure launch paths program it from tgen_pressure_cfg_t.mops, no reset
 * clears it, and the engine's `pace_off = (cfg_rate_inc == '0)` has no mode
 * qualifier — so a leaked cap throttles every later task on this machine with
 * no error, no warning, and a completely self-consistent BSTAT snapshot. A leak
 * check that read only MODE and PRESSURE_OPS passed while that was happening. */
static int read_state(tgen_handle_t *h, uint64_t *mode, uint64_t *rate,
                      uint64_t *pops, uint64_t *ready)
{
    uint64_t m = 0, t = 0, p = 0, r = 0;

    if (avmm_mem_read64(&h->mem, TGEN_MODE_REG,         &m) != 0 ||
        avmm_mem_read64(&h->mem, TGEN_RATE_REG,         &t) != 0 ||
        avmm_mem_read64(&h->mem, TGEN_PRESSURE_OPS_REG, &p) != 0 ||
        avmm_mem_read64(&h->mem, TGEN_DEVICE_READY,     &r) != 0)
        return -1;

    *mode  = m & TGEN_MODE_ALL;
    *rate  = t & 0xFFFFFFFFull;
    *pops  = p & 0xFFFFFFFFull;
    *ready = r & 1ull;
    return 0;
}

/* The leak check, in one place because rungs 1, 2 and 4a all need it and a
 * copy that forgot one of the three registers would pass while leaking. */
static void check_clean(tgen_handle_t *h, const char *after)
{
    uint64_t mode = 0, rate = 0, pops = 0, ready = 0;

    if (read_state(h, &mode, &rate, &pops, &ready) != 0) {
        FAILF("reading TGEN_MODE / TGEN_RATE / TGEN_PRESSURE_OPS / "
              "TGEN_DEVICE_READY after %s expected 0, got a read error", after);
        return;
    }
    printf("    state after %s: TGEN_MODE=0x%llx TGEN_RATE=%llu "
           "TGEN_PRESSURE_OPS=%llu DEVICE_READY=%llu\n", after,
           (unsigned long long)mode, (unsigned long long)rate,
           (unsigned long long)pops, (unsigned long long)ready);

    if (mode & TGEN_MODE_PRESSURE)
        FAILF("TGEN_MODE bit 3 (PRESSURE) is STILL SET after %s. It is sticky "
              "across a soft reset and across process exit, so it would turn "
              "the next ordinary batch anywhere on this machine into an "
              "infinite pressure run", after);
    else if (mode != 0)
        FAILF("TGEN_MODE expected 0 after %s, got 0x%llx", after,
              (unsigned long long)mode);
    if (rate != 0)
        FAILF("TGEN_RATE expected 0 (unpaced) after %s, got %llu. It is sticky "
              "across a soft reset and across process exit, and the engine "
              "paces on it with no mode qualifier — so this would silently cap "
              "the issue rate of every later device task on this machine, with "
              "no error and no witness", after, (unsigned long long)rate);
    if (pops != 0)
        FAILF("TGEN_PRESSURE_OPS expected 0 after %s, got %llu — a limit left "
              "behind leaks into whichever run next sets bit 3", after,
              (unsigned long long)pops);
    if (!ready)
        FAILF("TGEN_DEVICE_READY expected 1 after %s, got 0 — the FSM is not "
              "idle", after);
}

static void sleep_ms(unsigned ms)
{
    struct timespec t;
    t.tv_sec  = (time_t)(ms / 1000u);
    t.tv_nsec = (long)(ms % 1000u) * 1000000L;
    (void)nanosleep(&t, NULL);
}

int main(int argc, char **argv)
{
    const char *bdf    = "0000:bd:00.1";
    int         node   = 1;      /* socket 1 — the socket the device attaches to */
    int         ms     = 100;    /* plan §6.3: a 100 ms manual run              */
    int         ops    = 4096;   /* plan §6.3: PRESSURE_OPS = 4096              */
    int         lines  = 4;      /* plan §6.3: a 4-line active set              */
    int         stride = 64;
    int         hint   = (int)TGEN_HINT_RD_NC;

    const plat_opt_t opts[] = {
        { "bdf",    PLAT_OPT_STR, &bdf,
          "PCI BDF of the CXL device (default 0000:bd:00.1)" },
        { "node",   PLAT_OPT_INT, &node,
          "NUMA node for the active set; host-attached DRAM only (default 1)" },
        { "ms",     PLAT_OPT_INT, &ms,
          "manual-pressure duration in ms, 1..4500 (default 100)" },
        { "ops",    PLAT_OPT_INT, &ops,
          "finite-pressure op budget for TGEN_PRESSURE_OPS (default 4096)" },
        { "lines",  PLAT_OPT_INT, &lines,
          "active-set size in cache lines (default 4)" },
        { "stride", PLAT_OPT_INT, &stride,
          "byte stride, nonzero multiple of 64 (default 64)" },
        { "hint",   PLAT_OPT_INT, &hint,
          "read hint: 0=RD_NC/RdCurr 1=RD_SHARED 2=RD_OWNED (default 0)" },
        { NULL, 0, NULL, NULL }
    };

    plat_buf_t          buf  = {0};
    tgen_handle_t       h    = {0};
    tgen_pressure_cfg_t pcfg;
    tgen_pressure_cfg_t bad;
    tgen_bstat_t        snap;
    tgen_batch_result_t br;
    tgen_config_t       rdcfg;
    tgen_status_t       st = TGEN_STATUS_INVALID;
    uint64_t            need;
    uint64_t            mode0 = 0, rate0 = 0, pops0 = 0, ready0 = 0;
    uint64_t            mode1 = 0, rate1 = 0, pops1 = 0, ready1 = 0;
    char                why[WHY_LEN];
    unsigned            i;
    int                 opened = 0, touched_pressure = 0;
    int                 hdm_node = -1;
    int                 f0, rc;

    rc = plat_cli_parse(argc, argv, opts, "tgen_pressure_smoke",
                        "Active-set pressure bring-up ladder: manual run, "
                        "finite run, recovery without a reset, refusals. "
                        "Needs root and the BAR armed.");
    if (rc == 1) return 0;
    if (rc != 0) return 1;

    /* ---- host-side argument checks, before anything is opened ----------- */

    if (ms < 1 || ms > (int)PRESS_SMOKE_MAX_MS) {
        FAILF("--ms %d is outside 1..%u. This program declares a ceiling of "
              "--ms + %u ms of slack, and the driver refuses any ceiling above "
              "TGEN_PRESSURE_MAX_MS=%u — past which the engine's 32-bit op "
              "counters can have wrapped at ~10.7 s, and a wrapped counter "
              "reads exactly like a small one",
              ms, PRESS_SMOKE_MAX_MS, PRESS_SMOKE_SLACK_MS,
              TGEN_PRESSURE_MAX_MS);
        return verdict();
    }
    if (ops < 1 || (unsigned)ops > TGEN_PRESSURE_MAX_OPS) {
        FAILF("--ops %d is outside 1..%u. 0 would be MANUAL pressure, which "
              "never completes on its own and has its own entry point",
              ops, TGEN_PRESSURE_MAX_OPS);
        return verdict();
    }
    if (lines < 1 || stride < 1) {
        FAILF("--lines %d --stride %d: both must be >= 1", lines, stride);
        return verdict();
    }

    printf("[tgen_pressure_smoke] BDF=%s node=%d  active set = %d lines x %d B "
           "stride, hint=0x%x, manual %d ms, finite %d ops\n",
           bdf, node, lines, stride, (unsigned)hint, ms, ops);

    /* THE HDM GUARD, before anything else touches memory.
     *
     * The pressure guard in the RTL refuses target_hdm outright, so this
     * program never sets it — which is exactly what makes an HDM --node
     * dangerous rather than merely wrong: an HDM physical address driven with
     * target_hdm=0 misdrives a{r,w}user[5] and wedges the DCOH MSHR, which NO
     * reset recovers. plat_buf_alloc() binds MPOL_BIND
     * and VERIFIES every page landed on the requested node, so "not the HDM
     * node" is a sound proof that no PA below is inside the HDM window.
     *
     * A failed discovery is FAILURE, never "no constraint". Nothing this test
     * measures is worth a power cycle. */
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
        FAILF("--node %d is the HDM node. Pressure is host-attached memory "
              "only — the RTL refuses target_hdm in this mode — so an HDM "
              "address here would be driven with target_hdm=0, misdriving "
              "a{r,w}user[5] and wedging the DCOH MSHR. Only a power cycle "
              "recovers that. Pick a DRAM node (0 or 1 on this host)", node);
        return verdict();
    }

    /* Through the L0 preflight rather than the deprecated
     * include/util.h shim: plat_preflight() writes its diagnostics to STDERR
     * (the shim printed its success line to stdout, which is the stream an
     * operator's wrapper script parses) and can record the COMMAND value into a
     * run manifest. .need_bar is the only check demanded — root is proved by
     * plat_buf_alloc's pagemap read above, and this program touches no MSR. */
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

    /* The L0 allocator: NUMA-bound to @node, prefaulted, mlock'd, per-page
     * node-verified, PA resolved. 4 KiB pages are named explicitly (plat_mem
     * has no default). The whole active set must live inside ONE physically
     * contiguous chunk, because the engine walks base + i*stride in PA space
     * and knows nothing about page boundaries. */
    if (plat_buf_alloc(&buf, 64 * 1024, node, PLAT_PAGE_4K) != 0) {
        FAILF("plat_buf_alloc(64 KiB, node %d, 4K) expected 0, got failure — "
              "run as root (/proc/self/pagemap + mlock)", node);
        return verdict();
    }
    need = (uint64_t)lines * (uint64_t)stride;
    if (buf.nchunks < 1 || (uint64_t)buf.chunks[0].bytes < need) {
        FAILF("the active set spans %llu B but the first physically-contiguous "
              "chunk is only %zu B. On 4 KiB pages the guaranteed contiguous "
              "run is one page, so keep lines*stride <= 4096 here — a larger "
              "active set needs a hugepage-backed buffer and a different tool",
              (unsigned long long)need,
              buf.nchunks ? buf.chunks[0].bytes : (size_t)0);
        plat_buf_free(&buf);
        return verdict();
    }

    printf("[tgen_pressure_smoke] active set: virt=%p phys=0x%016llx "
           "(%zu B contiguous)\n", buf.chunks[0].virt,
           (unsigned long long)buf.chunks[0].phys, buf.chunks[0].bytes);

    /* Drop the host's copies of the lines the allocator just wrote, so the
     * stream is not served out of one core's L2 for its whole first lap.
     * Not a criterion — pressure completes either way. */
    for (i = 0; i < (unsigned)lines; i++)
        _mm_clflush((char *)buf.chunks[0].virt + (size_t)i * (size_t)stride);
    _mm_mfence();

    memset(&pcfg, 0, sizeof(pcfg));
    pcfg.base    = buf.chunks[0].phys;
    pcfg.n_addrs = (uint32_t)lines;
    pcfg.stride  = (uint32_t)stride;
    pcfg.hint4   = (uint8_t)hint;
    pcfg.mops    = 0.0;    /* unpaced: the cap is an upper bound, never a value */
    /* The declared duration ceiling. Required — a zero-filled config is refused
     * before the device is opened — and it covers the sleep PLUS the MMIO on
     * either side of it, hence the slack. */
    pcfg.max_ms  = (uint32_t)ms + PRESS_SMOKE_SLACK_MS;

    /* Pre-check with the pure mirror before opening the device, so a bad
     * --stride or --hint is a message here instead of a refusal later. */
    why[0] = '\0';
    if (tgen_pressure_validate(&pcfg, TGEN_MODE_PRESSURE, why, sizeof(why))
        != 0) {
        FAILF("the requested active set is not a legal pressure config: %s",
              why);
        plat_buf_free(&buf);
        return verdict();
    }

    if (tgen_open(&h, bdf) != 0) {
        FAILF("tgen_open(%s) expected 0, got failure — BAR2 did not map", bdf);
        plat_buf_free(&buf);
        return verdict();
    }
    opened = 1;

    /* ================= rung 1 — manual pressure ========================== */
    f0 = g_fails;
    printf("\n=== rung 1: manual pressure (%d lines, %d ms) ===\n", lines, ms);

    /* From here until the stop, the DEVICE KEEPS ISSUING between calls. */
    touched_pressure = 1;
    if (tgen_pressure_start(&h, &pcfg) != 0) {
        FAILF("tgen_pressure_start expected 0, got failure — see the driver's "
              "message above; a REFUSED launch is a config error and is "
              "retryable with no reset");
        goto out;
    }
    printf("    running — sleeping %d ms\n", ms);
    fflush(stdout);
    sleep_ms((unsigned)ms);

    memset(&snap, 0, sizeof(snap));
    if (tgen_pressure_stop(&h, &snap) != 0)
        FAILF("tgen_pressure_stop expected 0 (a graceful STOPPED/SUCCESS "
              "terminus inside the %u ms ceiling), got failure",
              TGEN_PRESSURE_MAX_MS);

    tgen_smoke_print_bstat(&snap);

    why[0] = '\0';
    if (tgen_bstat_check_identities(&snap, why, sizeof(why)) != 0)
        FAILF("tgen_bstat_check_identities on the manual-pressure window "
              "expected every relation to hold, got: %s", why);
    if (snap.c[TGEN_BSTAT_BAT_OPS_ISSUED] == 0)
        FAILF("BAT_OPS_ISSUED expected > 0 after %d ms of pressure, got 0 — "
              "the engine was armed but issued nothing", ms);
    if (snap.c[TGEN_BSTAT_BAT_OPS_DONE] == 0)
        FAILF("BAT_OPS_DONE expected > 0 after %d ms of pressure, got 0 — ops "
              "were issued but none completed", ms);

    check_clean(&h, "the manual stop");

    if (!rung("manual pressure", f0)) goto out;

    /* ================= rung 2 — finite pressure ========================== */
    f0 = g_fails;
    printf("\n=== rung 2: finite pressure (PRESSURE_OPS = %d) ===\n", ops);

    memset(&br, 0, sizeof(br));
    memset(&snap, 0, sizeof(snap));
    /* The snapshot is an OUT-PARAMETER, not something this test can arm around
     * the call: tgen_active_bw_run() soft-resets internally, and a soft reset
     * from CTL_IDLE disarms BSTAT. Arming here and shuttering after would
     * return 45 zeros and a diagnostic naming two causes that are not the real
     * one — which is exactly what the header used to prescribe. */
    rc = tgen_active_bw_run(&h, &pcfg, (uint32_t)ops, &br, &snap);
    printf("    agg=%s  p1: status=%s req=%u resp=%u cycles=%u ovfl=%d\n",
           tgen_status_str(br.agg), tgen_status_str(br.p1.status),
           br.p1.req_counter, br.p1.resp_counter, br.p1.cycles,
           br.p1.cycles_ovfl);
    /* Port 0 was never armed, so INVALID is the expected reading. Printed, not
     * asserted: it is a consequence of the launch path, not of pressure. */
    printf("    p0: status=%s req=%u resp=%u  (never armed — INVALID is "
           "correct)\n", tgen_status_str(br.p0.status),
           br.p0.req_counter, br.p0.resp_counter);

    if (rc != 0)
        FAILF("tgen_active_bw_run expected 0, got %d", rc);
    if (br.agg != TGEN_STATUS_SUCCESS)
        FAILF("finite pressure expected TGEN_STATUS_SUCCESS, got %s",
              tgen_status_str(br.agg));
    /* The budget is an ISSUE budget in the RTL (`remaining` decrements at the
     * request grant) and the engine then drains, so on a clean SUCCESS both
     * counters land on exactly the budget. Both are asserted: a gap between
     * them on a SUCCESS would mean responses were lost. */
    if (br.p1.req_counter != (uint32_t)ops)
        FAILF("req_counter expected %d, got %u", ops, br.p1.req_counter);
    if (br.p1.resp_counter != (uint32_t)ops)
        FAILF("resp_counter expected %d, got %u", ops, br.p1.resp_counter);
    if (br.p1.cycles_ovfl)
        FAILF("cycles_ovfl expected 0, got 1 — the 32-bit cycle counter "
              "saturated, so every rate from this row is wrong by an unknown "
              "factor");

    /* THE IN-FABRIC WITNESS, and it is a criterion. The whole reason the
     * snapshot moved inside the driver is that a caller could not obtain one:
     * an all-zero snapshot here means the arm did not survive to the launch. */
    tgen_smoke_print_bstat(&snap);
    why[0] = '\0';
    if (tgen_bstat_check_identities(&snap, why, sizeof(why)) != 0)
        FAILF("tgen_bstat_check_identities on the finite-pressure window "
              "expected every relation to hold, got: %s", why);
    if (snap.c[TGEN_BSTAT_BAT_OPS_ISSUED] != (uint64_t)ops)
        FAILF("BAT_OPS_ISSUED expected %d (the budget), got %llu — if this is "
              "0 the counters were disarmed between the arm and the launch, "
              "which is the trap tgen_active_bw_run() arms internally to avoid",
              ops, (unsigned long long)snap.c[TGEN_BSTAT_BAT_OPS_ISSUED]);
    if (snap.c[TGEN_BSTAT_BAT_OPS_DONE] != (uint64_t)ops)
        FAILF("BAT_OPS_DONE expected %d, got %llu", ops,
              (unsigned long long)snap.c[TGEN_BSTAT_BAT_OPS_DONE]);
    /* Port 0 was never armed, so the dual-port reading must be the
     * discard-worthy one, NOT "the IP refused port 0". */
    why[0] = '\0';
    if (tgen_bstat_p0_engaged(&snap, why, sizeof(why)) != TGEN_P0_NEVER_OFFERED)
        FAILF("tgen_bstat_p0_engaged on a single-port batch expected "
              "TGEN_P0_NEVER_OFFERED, got: %s", why);

    check_clean(&h, "the finite run");

    if (!rung("finite pressure", f0)) goto out;

    /* ================= rung 3 — recovery with NO reset =================== */
    f0 = g_fails;
    printf("\n=== rung 3: an ordinary read, with NO soft reset ===\n");

    /* skip_reset=1 IS THE TEST. With the default reset, tgen_run_timed() would
     * clear whatever state the helpers left and this rung would prove nothing.
     * Note also that step 2 writes TGEN_PRESSURE_OPS=0 on every task, so a
     * leaked limit would be scrubbed here — TGEN_MODE is the register this
     * rung actually catches, and a leaked bit 3 shows up as a 5 s timeout
     * (the "ordinary" task becomes an infinite pressure run). */
    memset(&rdcfg, 0, sizeof(rdcfg));
    rdcfg.address    = buf.chunks[0].phys;
    rdcfg.times      = RECOVERY_READS;
    rdcfg.stride     = 64;
    rdcfg.cache_hint = TGEN_HINT_RD_NC;
    rdcfg.skip_reset = 1;

    st = TGEN_STATUS_INVALID;
    rc = tgen_run_timed(&h, &rdcfg, &st, NULL);
    printf("    %u-read RD_NC task: status=%s rc=%d\n",
           RECOVERY_READS, tgen_status_str(st), rc);
    if (rc != 0 || st != TGEN_STATUS_SUCCESS)
        FAILF("an ordinary %u-read task after pressure expected "
              "TGEN_STATUS_SUCCESS with NO soft reset, got %s (rc=%d) — if "
              "this timed out, the pressure helpers leaked TGEN_MODE bit 3 and "
              "this task ran as infinite pressure",
              RECOVERY_READS, tgen_status_str(st), rc);

    if (!rung("recovery without a reset", f0)) goto out;

    /* ================= rung 4a — the host-side mirror refuses ============ */
    f0 = g_fails;
    printf("\n=== rung 4a: host-side refusal, before any MMIO ===\n");

    /* stride is a multiple of 64 by construction (rung 1 validated it), so
     * +32 is guaranteed misaligned. */
    bad = pcfg;
    bad.stride = pcfg.stride + 32u;

    why[0] = '\0';
    if (tgen_pressure_validate(&bad, TGEN_MODE_PRESSURE, why, sizeof(why))
        == 0)
        FAILF("tgen_pressure_validate expected to refuse stride %u (not 64-byte "
              "aligned), got acceptance", bad.stride);
    else if (why[0] == '\0')
        FAILF("tgen_pressure_validate refused stride %u but wrote no reason — "
              "the point of the mirror is the message: TGEN_STATUS_REFUSED is "
              "a single 3-bit code with no field saying which term fired",
              bad.stride);
    else
        printf("    validator said: %s\n", why);

    /* Now prove the refusal really is host-side. The device's own state is the
     * only evidence available from here: if the launch had reached the
     * hardware, TGEN_MODE / TGEN_PRESSURE_OPS would have been programmed and a
     * completion would be waiting. All three unchanged is the assertion. */
    if (read_state(&h, &mode0, &rate0, &pops0, &ready0) != 0) {
        FAILF("reading the device state before the refused start expected 0, "
              "got a read error");
    } else {
        if (tgen_pressure_start(&h, &bad) == 0)
            FAILF("tgen_pressure_start expected to refuse an unaligned stride, "
                  "got success — a pressure run is now in flight");
        if (read_state(&h, &mode1, &rate1, &pops1, &ready1) != 0)
            FAILF("reading the device state after the refused start expected "
                  "0, got a read error");
        else if (mode1 != mode0 || rate1 != rate0 || pops1 != pops0 ||
                 ready1 != ready0)
            FAILF("the refused start CHANGED the device: TGEN_MODE 0x%llx->"
                  "0x%llx, TGEN_RATE %llu->%llu, TGEN_PRESSURE_OPS %llu->%llu, "
                  "DEVICE_READY %llu->%llu. It must be refused before the first "
                  "register write",
                  (unsigned long long)mode0, (unsigned long long)mode1,
                  (unsigned long long)rate0, (unsigned long long)rate1,
                  (unsigned long long)pops0, (unsigned long long)pops1,
                  (unsigned long long)ready0, (unsigned long long)ready1);
    }
    check_clean(&h, "the refused start");

    /* The duration ceiling is an ARGUMENT with a pre-flight bound, not a
     * post-hoc report. Prove the refusal happens in the pure validator, so a
     * caller who asks for an out-of-contract window never spends the device
     * time. Two rows: 0 (never declared) and one past the driver's maximum. */
    bad = pcfg;
    bad.max_ms = 0;
    why[0] = '\0';
    if (tgen_pressure_validate(&bad, TGEN_MODE_PRESSURE, why, sizeof(why)) == 0)
        FAILF("tgen_pressure_validate expected to refuse max_ms=0, got "
              "acceptance — a run with no declared ceiling would only be "
              "judged after its device time was spent");
    else
        printf("    validator said: %s\n", why);

    bad.max_ms = TGEN_PRESSURE_MAX_MS + 1u;
    why[0] = '\0';
    if (tgen_pressure_validate(&bad, TGEN_MODE_PRESSURE, why, sizeof(why)) == 0)
        FAILF("tgen_pressure_validate expected to refuse max_ms=%u (above the "
              "%u ms wrap ceiling), got acceptance",
              bad.max_ms, TGEN_PRESSURE_MAX_MS);
    else
        printf("    validator said: %s\n", why);

    if (!rung("host-side refusal", f0)) goto out;

    /* ================= rung 4b — the RTL refuses, and it is safe ========= */
    f0 = g_fails;
    printf("\n=== rung 4b: an RTL refusal, then a read with no reset ===\n");

    /* The reset here is a PRECONDITION, not recovery: it clears the enable set
     * so the START_BOTH below provably has no port armed (`start_set == 2'b00`,
     * the command port's own refusal term). The "no reset needed" claim is
     * about what happens AFTER the refusal. */
    if (tgen_reset(&h) != 0 || tgen_check_ready(&h) != 0) {
        FAILF("tgen_reset + tgen_check_ready expected the FSM idle before the "
              "refusal probe, got a failure");
        goto out;
    }

    if (tgen_cmd(&h, TGEN_CMD_START_BOTH) != 0) {
        FAILF("tgen_cmd(TGEN_CMD_START_BOTH) expected 0, got a register write "
              "failure");
        goto out;
    }
    memset(&br, 0, sizeof(br));
    /* tgen_wait_batch returns -1 for anything that is not SUCCESS, which a
     * refusal is not — read the aggregate, not the return code. It ACKs
     * regardless, which is required: a refusal still pushes a completion and
     * DEVICE_READY stays 0 until it is acknowledged. */
    (void)tgen_wait_batch(&h, &br);
    printf("    START_BOTH with no port armed: agg=%s\n",
           tgen_status_str(br.agg));
    if (br.agg != TGEN_STATUS_REFUSED)
        FAILF("START_BOTH with no port armed expected TGEN_STATUS_REFUSED, got "
              "%s", tgen_status_str(br.agg));

    /* The property under test: a refusal issues no AR and leaves nothing in
     * flight, so the very next task runs with no reset and no drain. */
    memset(&rdcfg, 0, sizeof(rdcfg));
    rdcfg.address    = buf.chunks[0].phys;
    rdcfg.times      = RECOVERY_READS;
    rdcfg.stride     = 64;
    rdcfg.cache_hint = TGEN_HINT_RD_NC;
    rdcfg.skip_reset = 1;

    st = TGEN_STATUS_INVALID;
    rc = tgen_run_timed(&h, &rdcfg, &st, NULL);
    printf("    %u-read RD_NC task straight after the refusal: status=%s rc=%d\n",
           RECOVERY_READS, tgen_status_str(st), rc);
    if (rc != 0 || st != TGEN_STATUS_SUCCESS)
        FAILF("a plain read immediately after a refusal expected "
              "TGEN_STATUS_SUCCESS with NO reset, got %s (rc=%d) — a refusal "
              "is decided before CTL_START, so it must need no recovery",
              tgen_status_str(st), rc);

    (void)rung("RTL refusal is retryable", f0);

out:
    if (opened) {
        /* The device must be idle at exit — the plan's gate for every rung is
         * that scripts/dev_ready.py still reports idle afterwards. */
        if (read_state(&h, &mode1, &rate1, &pops1, &ready1) != 0)
            FAILF("the exit readback of TGEN_MODE / TGEN_RATE / "
                  "TGEN_PRESSURE_OPS / TGEN_DEVICE_READY expected 0, got a "
                  "read error");
        else {
            printf("\n[exit] TGEN_MODE=0x%llx TGEN_RATE=%llu "
                   "TGEN_PRESSURE_OPS=%llu DEVICE_READY=%llu\n",
                   (unsigned long long)mode1, (unsigned long long)rate1,
                   (unsigned long long)pops1, (unsigned long long)ready1);
            if (!ready1)
                FAILF("TGEN_DEVICE_READY at exit expected 1, got 0");
            if (mode1 & TGEN_MODE_PRESSURE)
                FAILF("TGEN_MODE bit 3 is still set at exit — sticky across "
                      "process exit, so this would break the NEXT run");
            if (rate1 != 0)
                FAILF("TGEN_RATE at exit expected 0 (unpaced), got %llu — "
                      "sticky across process exit, so the next device task "
                      "anywhere on this machine would be silently rate-capped",
                      (unsigned long long)rate1);
            if (pops1 != 0)
                FAILF("TGEN_PRESSURE_OPS at exit expected 0, got %llu",
                      (unsigned long long)pops1);
        }

        /* Recovery LAST, so nothing can mask it. stop_pressure is passed
         * whenever a run was ever started, including when the failure was the
         * stop itself — the stop is idempotent and is the documented lever for
         * a run whose owner died. */
        if (g_fails)
            (void)tgen_smoke_recover(&h, "tgen_pressure_smoke",
                                     touched_pressure);

        tgen_close(&h);
    }
    plat_buf_free(&buf);
    return verdict();
}
