/**
 * File: tests/unit/tgen_abi_test.c
 * Author: Peichen Guo
 * Email: pguo36@wisc.edu
 * Date: 2026-08-13
 * Description:
 *   Pure unit test (NO root, NO FPGA, no PCI device opened) for everything the
 *   traffic-generator driver can answer without hardware: the cache-hint
 *   packer, the pressure launch guard, the BSTAT identity checker and the
 *   BSTAT index map. Each of those is a host-side MIRROR of something the RTL
 *   decides, and a mirror that drifts does not fail — it lies.
 *
 *   THIS TEST EXISTS BECAUSE OF THE BUG THAT LOST BIT 7. When the RTL grew
 *   d2h_bypass on TGEN_CACHE_HINT[7], the host had two copies of the packing
 *   expression and both masked the caller's hint with 0xF. There was no
 *   compile error, no runtime error, and no wrong number: a "device bias" run
 *   would simply have executed in host bias, and every latency it produced
 *   would have been real, reproducible, and about the wrong thing. The packing
 *   is now one pure function, and this file pins it field by field.
 *
 *   Companion: tests/unit/trace_decode_test.c pins the READ-back direction
 *   (the trace beat, where d2h_bypass is V[60]). This pins the WRITE direction.
 *   Both are hand-synced against the RTL package, so keep them adjacent in
 *   review: doc/fpga_spec.md §4.5 / §4.10 / §4.12 and
 *   fpga/.../traffic_monitor/traffic_generator_pkg.sv.
 *
 *   Build/run: make tgen_abi_test && ./bin/tgen_abi_test  -> ALL PASS
 */
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "device/traffic_generator.h"
#include "platform/plat_walk.h"

static int fails  = 0;
static int checks = 0;

#define CHECK(c)                                                        \
    do {                                                                \
        checks++;                                                       \
        if (!(c)) { printf("FAIL: %s\n", #c); fails++; }                \
    } while (0)

/* Same, but prints the offending value — the hint/index checks are the ones
 * where "which bit moved" is the whole diagnosis. */
#define CHECK_HEX(got, want)                                            \
    do {                                                                \
        checks++;                                                       \
        if ((uint64_t)(got) != (uint64_t)(want)) {                      \
            printf("FAIL: %s: got 0x%llx, want 0x%llx\n", #got,         \
                   (unsigned long long)(got), (unsigned long long)(want)); \
            fails++;                                                    \
        }                                                               \
    } while (0)

/* ====================================================================== *
 *  1. Register-map and constant pins                                      *
 *                                                                        *
 *  Cheap, and they are the anchors every other case is written against:  *
 *  if an offset or a bit position moves, the failure should say so here  *
 *  rather than as a mysterious packing mismatch below.                   *
 * ====================================================================== */

static void case_constants(void)
{
    /* Absolute BAR2 offsets. The arbiter passes the address through unmodified
     * and the CSR decodes these literals, so TGEN_BASE + x IS the BAR offset. */
    CHECK_HEX(TGEN_MODE_REG,          0x218u);
    CHECK_HEX(TGEN_TIMES_REG,         0x220u);
    CHECK_HEX(TGEN_CACHE_HINT_REG,    0x230u);
    CHECK_HEX(TGEN_RATE_REG,          0x238u);
    CHECK_HEX(TGEN_PRESSURE_OPS_REG,  0x260u);   /* new in the 2026-08-13 bitstream */
    CHECK_HEX(TGEN_BSTAT_CTRL_REG,    0x2E8u);
    CHECK_HEX(TGEN_BSTAT_SEL_REG,     0x2F0u);
    CHECK_HEX(TGEN_BSTAT_VAL_REG,     0x2F8u);

    /* Cache-hint bit positions (aruser/awuser wiring, fpga_spec §4.5). */
    CHECK_HEX(TGEN_HINT_WRITE_BIT,       1u << 4);
    CHECK_HEX(TGEN_HINT_FOLLOWUP_RD_BIT, 1u << 5);
    CHECK_HEX(TGEN_HINT_TARGET_HDM_BIT,  1u << 6);  /* -> a{r,w}user[5] */
    CHECK_HEX(TGEN_HINT_D2H_BYPASS_BIT,  1u << 7);  /* -> a{r,w}user[4] */
    CHECK_HEX(TGEN_HINT_RD_HINT_SHIFT,   8u);
    CHECK_HEX(TGEN_HINT_RD_HINT_MASK,    0xFu);

    /* Mode bits. Bit 2 is retired and must keep its name so the pressure
     * mirror can refuse it BY NAME rather than by ignoring it. */
    CHECK_HEX(TGEN_MODE_SERIALIZE,    1u << 0);
    CHECK_HEX(TGEN_MODE_FENCE_WRITES, 1u << 1);
    CHECK_HEX(TGEN_MODE_RETIRED,      1u << 2);
    CHECK_HEX(TGEN_MODE_PRESSURE,     1u << 3);
    CHECK_HEX(TGEN_MODE_ALL,          0xFu);   /* the CSR stores 4 bits, no more */

    /* BSTAT control-register bit positions: two different registers at one
     * address, write-side strobes vs read-side status. */
    CHECK_HEX(TGEN_BSTAT_CTRL_CLEAR_ARM, 1u << 0);
    CHECK_HEX(TGEN_BSTAT_CTRL_SHUTTER,   1u << 1);
    CHECK_HEX(TGEN_BSTAT_CTRL_SEQ_MASK,  0xFFu);
    CHECK_HEX(TGEN_BSTAT_CTRL_PENDING,   1u << 8);

    /* THE PRESSURE BUDGET CONSTANTS MUST BE SELF-CONSISTENT.
     *
     * TGEN_PRESSURE_MAX_OPS claims to be the most ops that could finish inside
     * TGEN_PRESSURE_MAX_MS on the fastest hint. It is only true if it equals
     * MAX_MS x the nc rate — and it was NOT true before: the old value was
     * derived from the engine's 400 Mops/s structural ceiling, so the
     * documented maximum needed 5.03 s at the ~398 Mops/s the hardware
     * actually delivers and could never be waited out. Pin the arithmetic so
     * the three constants cannot drift apart again. */
    CHECK(TGEN_PRESSURE_MAX_MS == 5000u);
    CHECK(TGEN_PRESSURE_RATE_NC_MOPS    == 398.0);
    CHECK(TGEN_PRESSURE_RATE_ALLOC_MOPS == 126.0);
    CHECK(TGEN_PRESSURE_RATE_NC_MOPS <= TGEN_RATE_MAX_MOPS);
    CHECK((double)TGEN_PRESSURE_MAX_OPS
          == TGEN_PRESSURE_RATE_NC_MOPS * 1000.0 * (double)TGEN_PRESSURE_MAX_MS);

    /* The completion wait's own default, in ms — the deadline a task that was
     * never budgeted inherits. A budgeted run must not use it. */
    CHECK(TGEN_BATCH_WAIT_MS   == 5000u);
    CHECK(TGEN_PRESSURE_DRAIN_MS == 500u);
}

/* ====================================================================== *
 *  2. tgen_pack_hint_reg() — the 12-bit TGEN_CACHE_HINT word              *
 * ====================================================================== */

static void case_pack_hint(void)
{
    tgen_config_t cfg;

    /* --- empty config packs to 0. Every wrapper in the header zero-fills, so
     * this is the value the un-set fields must contribute. */
    memset(&cfg, 0, sizeof cfg);
    CHECK_HEX(tgen_pack_hint_reg(&cfg), 0x000u);

    /* --- one field at a time, each landing exactly where the RTL decodes it.
     * Written as separate cases rather than one composite so a single moved
     * field names itself instead of showing up as a wrong total. */
    memset(&cfg, 0, sizeof cfg);
    cfg.cache_hint = TGEN_HINT_RD_OWNED;                  /* [3:0]  */
    CHECK_HEX(tgen_pack_hint_reg(&cfg), 0x002u);

    memset(&cfg, 0, sizeof cfg);
    cfg.is_write = 1;                                     /* [4]    */
    CHECK_HEX(tgen_pack_hint_reg(&cfg), 0x010u);

    memset(&cfg, 0, sizeof cfg);
    cfg.do_followup_rd = 1;                               /* [5]    */
    CHECK_HEX(tgen_pack_hint_reg(&cfg), 0x020u);

    memset(&cfg, 0, sizeof cfg);
    cfg.target_hdm = 1;                                   /* [6]    */
    CHECK_HEX(tgen_pack_hint_reg(&cfg), 0x040u);

    memset(&cfg, 0, sizeof cfg);
    cfg.d2h_bypass = 1;                                   /* [7]    */
    CHECK_HEX(tgen_pack_hint_reg(&cfg), 0x080u);

    memset(&cfg, 0, sizeof cfg);
    cfg.read_hint = TGEN_HINT_RD_OWNED;                   /* [11:8] */
    CHECK_HEX(tgen_pack_hint_reg(&cfg), 0x200u);

    /* --- THE REGRESSION. d2h_bypass must set bit 7 and change NOTHING else,
     * in both directions, on a config where every other field is already
     * loaded. Toggling it is exactly an XOR of bit 7 — if the packer ever
     * grows a term that couples the bit to something else, this is what
     * catches it. */
    memset(&cfg, 0, sizeof cfg);
    cfg.cache_hint = TGEN_HINT_RD_SHARED;
    cfg.target_hdm = 1;                    /* device bias is HDM-only, so the
                                            * realistic pairing is both bits  */
    cfg.d2h_bypass = 0;
    {
        uint64_t host_bias = tgen_pack_hint_reg(&cfg);
        uint64_t dev_bias;
        cfg.d2h_bypass = 1;
        dev_bias = tgen_pack_hint_reg(&cfg);

        CHECK_HEX(host_bias,             0x041u);
        CHECK_HEX(dev_bias,              0x0C1u);
        CHECK_HEX(host_bias ^ dev_bias,  TGEN_HINT_D2H_BYPASS_BIT);
        CHECK((host_bias & TGEN_HINT_D2H_BYPASS_BIT) == 0);
        CHECK((dev_bias  & TGEN_HINT_D2H_BYPASS_BIT) != 0);
    }

    /* d2h_bypass is an int tested for truth, not copied — any nonzero value
     * must normalise to the one bit and never bleed into bit 8. */
    memset(&cfg, 0, sizeof cfg);
    cfg.d2h_bypass = 42;
    CHECK_HEX(tgen_pack_hint_reg(&cfg), 0x080u);
    memset(&cfg, 0, sizeof cfg);
    cfg.target_hdm = 42;
    CHECK_HEX(tgen_pack_hint_reg(&cfg), 0x040u);

    /* --- a hint value cannot smuggle a mode bit. cache_hint is masked to
     * [3:0] on purpose: every bit above it belongs to a NAMED struct member,
     * so the TGEN_HINT_RD_* / _WR_* / _EXT_* tables stay 4-bit forever. A
     * caller passing 0x80 in cache_hint must NOT get device bias. */
    memset(&cfg, 0, sizeof cfg);
    cfg.cache_hint = 0x80u;
    CHECK_HEX(tgen_pack_hint_reg(&cfg), 0x000u);
    memset(&cfg, 0, sizeof cfg);
    cfg.cache_hint = 0xFFu;
    CHECK_HEX(tgen_pack_hint_reg(&cfg), 0x00Fu);
    memset(&cfg, 0, sizeof cfg);
    cfg.read_hint = 0xFFu;                 /* same mask on the follow-up hint */
    CHECK_HEX(tgen_pack_hint_reg(&cfg), 0xF00u);

    /* --- the full cross-check: every field set at once, expected value
     * composed by hand from the ABI table rather than from the code. */
    memset(&cfg, 0, sizeof cfg);
    cfg.cache_hint     = TGEN_HINT_EXT_FLUSH_DEV;   /* 0x6 -> [3:0]  */
    cfg.is_write       = 1;                         /*     -> [4]    */
    cfg.do_followup_rd = 1;                         /*     -> [5]    */
    cfg.target_hdm     = 1;                         /*     -> [6]    */
    cfg.d2h_bypass     = 1;                         /*     -> [7]    */
    cfg.read_hint      = TGEN_HINT_RD_OWNED;        /* 0x2 -> [11:8] */
    CHECK_HEX(tgen_pack_hint_reg(&cfg), 0x2F6u);

    /* --- nothing above bit 11, EVER. The CSR masks the write to [11:0], so a
     * stray high bit would be dropped silently rather than rejected: the host
     * is the only place it can be caught. Saturate every field and demand
     * exactly 0xFFF. */
    memset(&cfg, 0, sizeof cfg);
    cfg.cache_hint     = 0xFFu;
    cfg.read_hint      = 0xFFu;
    cfg.is_write       = 0x7FFFFFFF;
    cfg.do_followup_rd = 0x7FFFFFFF;
    cfg.target_hdm     = 0x7FFFFFFF;
    cfg.d2h_bypass     = 0x7FFFFFFF;
    CHECK_HEX(tgen_pack_hint_reg(&cfg), 0xFFFu);

    /* The fields the packer must ignore entirely — address/pattern/times/
     * stride/pressure_ops live in their own registers. */
    cfg.address       = ~0ull;
    cfg.pattern       = ~0ull;
    cfg.pattern_delta = ~0ull;
    cfg.times         = 0xFFFFFFFFu;
    cfg.stride        = 0xFFFFFFFFu;
    cfg.skip_reset    = 1;
    cfg.pressure_ops  = 0xFFFFFFFFu;
    CHECK_HEX(tgen_pack_hint_reg(&cfg), 0xFFFu);
}

/* ====================================================================== *
 *  3. The issue-rate conversion                                          *
 *                                                                        *
 *  These call tgen_rate_inc_from_mops() — THE DRIVER'S OWN FUNCTION, not *
 *  a re-typed copy of the formula. That distinction is the whole value   *
 *  of the case: the arithmetic used to live inline inside               *
 *  tgen_set_rate_mops(), which ends in a register write, so the only way *
 *  to reach it from a no-hardware test was to write it out a second time *
 *  here — and a second copy with no compile error on divergence is       *
 *  exactly the shape of the bug that lost hint bit 7. Changing the       *
 *  driver's `(uint64_t)(v + 0.5)` to a truncation, or deleting its       *
 *  `if (v < 1.0) v = 1.0` clamp, now turns this case red.                *
 * ====================================================================== */

static void case_rate(void)
{
    /* The constants the conversion rests on. */
    CHECK(TGEN_RATE_FRAC_BITS == 24);
    CHECK(TGEN_PLD_CLK_HZ     == 400000000.0);
    CHECK(TGEN_RATE_MAX_MOPS  == 400.0);        /* one token/cycle, PER ENGINE */

    /* Anchors. 400 Mops/s is exactly one token per cycle = 2^24, which is what
     * makes the whole encoding readable: inc/2^24 is the fraction of the PLD
     * clock the engine may issue on. */
    CHECK_HEX(tgen_rate_inc_from_mops(400.0), 16777216u);     /* 2^24        */
    CHECK_HEX(tgen_rate_inc_from_mops(300.0), 12582912u);     /* 0.75 * 2^24 */
    CHECK_HEX(tgen_rate_inc_from_mops(200.0),  8388608u);     /* 0.50 * 2^24 */
    CHECK_HEX(tgen_rate_inc_from_mops(0.0),          0u);     /* unpaced     */

    /* A negative or NaN cap must also mean unpaced rather than a huge one —
     * the driver's guard is !(mops > 0.0), which both fail. */
    CHECK_HEX(tgen_rate_inc_from_mops(-1.0), 0u);
    CHECK_HEX(tgen_rate_inc_from_mops(NAN),  0u);

    /* A nonzero cap must never round DOWN to "unpaced": 1e-6 Mops/s is far
     * below one LSB, and 0 would silently mean full rate — the opposite of
     * what was asked for. */
    CHECK_HEX(tgen_rate_inc_from_mops(1e-6), 1u);

    /* Rounded, not truncated. 0.001 Mops/s = 41.94304 LSBs; truncation would
     * give 41 and bias every programmed cap low. */
    CHECK_HEX(tgen_rate_inc_from_mops(0.001), 42u);

    /* Above the per-engine ceiling the RTL clamps to one token per cycle, so
     * the host is free to program a larger number — it just must not overflow
     * the 32-bit register. */
    CHECK(tgen_rate_inc_from_mops(1e9) <= (uint64_t)UINT32_MAX);

    /* The cap now rides tgen_config_t, so an ORDINARY task explicitly programs
     * "unpaced" rather than inheriting whatever a paced pressure run left in
     * the sticky TGEN_RATE. A zero-filled config must therefore convert to 0.
     * This is the pure half of the leak fix; the register write itself needs a
     * BAR and lives in tests/smoke/tgen_pressure_smoke. */
    {
        tgen_config_t cfg;
        memset(&cfg, 0, sizeof cfg);
        CHECK_HEX(tgen_rate_inc_from_mops(cfg.mops), 0u);
        cfg.mops = 100.0;
        CHECK_HEX(tgen_rate_inc_from_mops(cfg.mops), 4194304u);  /* 0.25*2^24 */
    }
}

/* ====================================================================== *
 *  4. tgen_pressure_validate() — one case per row of the RTL guard table *
 * ====================================================================== */

/* A launch the guard must accept: 1024 lines, 64-byte stride, RdShared,
 * declaring a 100 ms window. max_ms is REQUIRED — a zero-filled config is
 * refused — so it is part of "good" rather than something a case adds. */
static tgen_pressure_cfg_t good_press(void)
{
    tgen_pressure_cfg_t c;
    memset(&c, 0, sizeof c);
    c.base    = 0x1000ull;
    c.n_addrs = 1024;
    c.stride  = 64;
    c.hint4   = TGEN_HINT_RD_SHARED;
    c.mops    = 100.0;
    c.max_ms  = 100;
    return c;
}

static void press_ok(const char *label, const tgen_pressure_cfg_t *c,
                     uint32_t mode)
{
    char why[256];
    int rc;

    checks++;
    memset(why, 'x', sizeof why);           /* poisoned: the function must
                                             * clear it on acceptance         */
    rc = tgen_pressure_validate(c, mode, why, sizeof why);
    if (rc != 0) {
        printf("FAIL: %s: expected accept, refused with: %.*s\n",
               label, (int)sizeof why - 1, why);
        fails++;
        return;
    }
    if (why[0] != '\0') {
        printf("FAIL: %s: accepted but left a stale reason in @why\n", label);
        fails++;
    }
}

/* @want: a substring the refusal message must contain, so the test proves the
 * message NAMES the offending field. TGEN_STATUS_REFUSED is a single 3-bit
 * code with no field saying which term fired — the message is the entire
 * value this function adds, and a check that only looked at the return code
 * would pass while the message said the wrong thing. */
static void press_bad(const char *label, const tgen_pressure_cfg_t *c,
                      uint32_t mode, const char *want)
{
    char why[256];
    int rc;

    checks++;
    memset(why, 'x', sizeof why);
    rc = tgen_pressure_validate(c, mode, why, sizeof why);
    if (rc == 0) {
        printf("FAIL: %s: expected refusal, got accept\n", label);
        fails++;
        return;
    }
    if (why[0] == '\0') {
        printf("FAIL: %s: refused with an empty reason\n", label);
        fails++;
        return;
    }
    if (!strstr(why, want)) {
        printf("FAIL: %s: reason does not name \"%s\": %s\n", label, want, why);
        fails++;
    }
}

static void case_pressure_validate(void)
{
    const uint32_t M = TGEN_MODE_PRESSURE;   /* the only legal mode word */
    tgen_pressure_cfg_t c;

    /* --- the known-good launch, and the three read hints it may carry. */
    c = good_press();
    press_ok("good/rd_shared", &c, M);
    c.hint4 = TGEN_HINT_RD_NC;    press_ok("good/rd_nc",    &c, M);
    c.hint4 = TGEN_HINT_RD_OWNED; press_ok("good/rd_owned", &c, M);

    /* Unpaced is legal (0 = no cap), and so is a single-line active set. */
    c = good_press(); c.mops = 0.0;    press_ok("good/unpaced",  &c, M);
    c = good_press(); c.n_addrs = 1;   press_ok("good/one line", &c, M);

    /* --- rows mirrored from traffic_generator_pkg.sv:
     *     tgen_pressure_launch_bad(), in the RTL's own order. */
    c = good_press(); c.n_addrs = 0;
    press_bad("n_addrs==0", &c, M, "n_addrs");

    c = good_press(); c.stride = 0;
    press_bad("stride==0", &c, M, "stride is 0");

    c = good_press(); c.stride = 96;         /* nonzero but stride[5:0] != 0 */
    press_bad("stride misaligned", &c, M, "64-byte aligned");

    c = good_press(); c.hint4 |= TGEN_HINT_WRITE_BIT;
    press_bad("hint bit 4 (write)", &c, M, "write bit");

    c = good_press(); c.hint4 |= TGEN_HINT_FOLLOWUP_RD_BIT;
    press_bad("hint bit 5 (follow-up read)", &c, M, "follow-up-read");

    c = good_press(); c.hint4 |= TGEN_HINT_TARGET_HDM_BIT;
    press_bad("hint bit 6 (target_hdm)", &c, M, "target_hdm");

    c = good_press(); c.hint4 |= TGEN_HINT_D2H_BYPASS_BIT;
    press_bad("hint bit 7 (d2h_bypass)", &c, M, "d2h_bypass");

    c = good_press(); c.hint4 = TGEN_HINT_RD_OWNED + 1;   /* 0x3 = a write hint */
    press_bad("hint4 > RD_OWNED", &c, M, "read hint");

    c = good_press();
    press_bad("MODE[0] SERIALIZE",    &c, M | TGEN_MODE_SERIALIZE,
              "TGEN_MODE_SERIALIZE");
    press_bad("MODE[1] FENCE_WRITES", &c, M | TGEN_MODE_FENCE_WRITES,
              "TGEN_MODE_FENCE_WRITES");
    press_bad("MODE[2] retired",      &c, M | TGEN_MODE_RETIRED,
              "RETIRED bit 2");

    /* --- rows the host adds, which the RTL cannot or does not check.
     *
     * MODE[3] clear is the sharpest of them: the RTL returns "good" and then
     * reinterprets TGEN_TIMES as an OP COUNT, so a caller who thought it was
     * describing an active set gets n_addrs reads and a clean SUCCESS. That
     * looks like a working experiment and is not one. */
    c = good_press();
    press_bad("MODE[3] not set", &c, 0u, "TGEN_MODE_PRESSURE");
    press_bad("mode above [3:0]", &c, M | (1u << 4), "bits above");

    c = good_press(); c.base = 0x1008ull;    /* 8-byte, not 64-byte, aligned */
    press_bad("base misaligned", &c, M, "HOST-ONLY");

    /* base + (n_addrs-1)*stride must not wrap the address space. The last
     * legal base for a 2-line set is UINT64_MAX-64; one line further wraps. */
    c = good_press(); c.n_addrs = 1; c.stride = 64;
    c.base = UINT64_MAX - 63ull;                       /* 64-byte aligned */
    press_ok("span boundary (no wrap)", &c, M);
    c.n_addrs = 2;
    press_bad("base+span wraps", &c, M, "wraps");

    c = good_press(); c.mops = -1.0;
    press_bad("negative mops", &c, M, "HOST-ONLY");
    c.mops = NAN;                /* written as !(mops >= 0.0) in the driver so
                                  * NaN fails; a plain (< 0.0) would let it by */
    press_bad("NaN mops", &c, M, "HOST-ONLY");

    /* THE DURATION CEILING. It is an argument, not a constant, and 0 is
     * refused rather than defaulted — a caller who never thought about the
     * duration must find out here, before the device is opened, and not after
     * spending the device time. The boundary is inclusive at
     * TGEN_PRESSURE_MAX_MS. */
    c = good_press(); c.max_ms = 0;
    press_bad("max_ms==0", &c, M, "max_ms is 0");
    c.max_ms = TGEN_PRESSURE_MAX_MS;
    press_ok("max_ms at the ceiling", &c, M);
    c.max_ms = TGEN_PRESSURE_MAX_MS + 1u;
    press_bad("max_ms above the ceiling", &c, M, "above the");
    c.max_ms = 1;
    press_ok("max_ms==1", &c, M);

    /* --- argument hygiene: a NULL config is a refusal, not a crash, and a
     * NULL @why must not change the verdict either way. */
    press_bad("NULL cfg", NULL, M, "no pressure config");
    c = good_press();
    CHECK(tgen_pressure_validate(&c,   M, NULL, 0) == 0);
    CHECK(tgen_pressure_validate(NULL, M, NULL, 0) != 0);
    c.stride = 0;
    CHECK(tgen_pressure_validate(&c,   M, NULL, 0) != 0);
}

/* ====================================================================== *
 *  5. tgen_bstat_check_identities() — prove every branch can fire        *
 *                                                                        *
 *  An identity checker that never fires is worse than none: it puts a    *
 *  "verified" stamp on rows nobody verified. So each mutation below      *
 *  breaks exactly one relation and demands the message name it.          *
 * ====================================================================== */

static void bstat_set(tgen_bstat_t *b, int port, tgen_bstat_ch_t ch,
                      uint64_t stall, uint64_t fire)
{
    b->c[tgen_bstat_idx(port, ch, TGEN_BSTAT_STALL)] = stall;
    b->c[tgen_bstat_idx(port, ch, TGEN_BSTAT_FIRE)]  = fire;
    b->c[tgen_bstat_idx(port, ch, TGEN_BSTAT_VALID)] = stall + fire;
}

/* A self-consistent read-only batch on port 1: 1000 armed cycles, 500 ops.
 * Port 0 stays idle, which is what a legacy single-port launch looks like. */
static tgen_bstat_t good_bstat(void)
{
    tgen_bstat_t b;
    memset(&b, 0, sizeof b);

    b.c[TGEN_BSTAT_BAT_CYCLES]      = 1000;
    b.c[TGEN_BSTAT_ST_IDLE_CYCLES]  =  100;
    b.c[TGEN_BSTAT_ST_EXEC_CYCLES]  =  400;
    b.c[TGEN_BSTAT_ST_WAIT_CYCLES]  =  450;
    b.c[TGEN_BSTAT_ST_PUSH_CYCLES]  =   50;   /* the four tile BAT_CYCLES     */
    b.c[TGEN_BSTAT_BAT_BUSY_CYCLES] =  900;   /* == exec + wait + push        */
    b.c[TGEN_BSTAT_IDLE_CMD_EMPTY]  =   80;   /* unconstrained, <= idle       */
    b.c[TGEN_BSTAT_BAT_TASKS_DONE]  =    1;

    bstat_set(&b, 1, TGEN_BSTAT_CH_AR, /*stall=*/20, /*fire=*/500);
    bstat_set(&b, 1, TGEN_BSTAT_CH_R,  /*stall=*/ 5, /*fire=*/500);

    b.c[TGEN_BSTAT_BAT_OPS_ISSUED]  = 500;    /* == AR fires, no writes       */
    b.c[TGEN_BSTAT_BAT_OPS_DONE]    = 500;    /* == R-last fires              */

    b.c[TGEN_BSTAT_RD_INFLIGHT_ACC] = 24000;  /* 48 cycles mean occupancy     */
    b.c[TGEN_BSTAT_RD_INFLIGHT_MAX] = 64;
    return b;
}

static void bstat_ok(const char *label, const tgen_bstat_t *b)
{
    char why[256];

    checks++;
    memset(why, 'x', sizeof why);
    if (tgen_bstat_check_identities(b, why, sizeof why) != 0) {
        printf("FAIL: %s: expected consistent, rejected with: %.*s\n",
               label, (int)sizeof why - 1, why);
        fails++;
        return;
    }
    if (why[0] != '\0') {
        printf("FAIL: %s: passed but left a stale reason in @why\n", label);
        fails++;
    }
}

static void bstat_bad(const char *label, const tgen_bstat_t *b,
                      const char *want)
{
    char why[256];

    checks++;
    memset(why, 'x', sizeof why);
    if (tgen_bstat_check_identities(b, why, sizeof why) == 0) {
        printf("FAIL: %s: expected inconsistent, got a pass\n", label);
        fails++;
        return;
    }
    if (!strstr(why, want)) {
        printf("FAIL: %s: reason does not name \"%s\": %s\n", label, want, why);
        fails++;
    }
}

static void case_bstat_identities(void)
{
    tgen_bstat_t b;

    /* --- the consistent snapshot passes, and its headline rate is the one the
     * documented formula gives: 500 ops / (1000 cycles / 400 MHz) = 200 Mops/s. */
    b = good_bstat();
    bstat_ok("clean read batch", &b);
    CHECK(tgen_bstat_mops(&b) == 200.0);

    /* --- a FENCED WRITE batch: the row that would fail an equality-based
     * checker and must not fail this one. BAT_OPS_ISSUED excludes the injected
     * barrier AWs while the channel bank counts them, so 50 user writes plus
     * 50 barriers give aw_fire=100 against ops_issued=50. Same for the B side.
     * This is the whole reason two of the checks are bounds. */
    memset(&b, 0, sizeof b);
    b.c[TGEN_BSTAT_BAT_CYCLES]      = 2000;
    b.c[TGEN_BSTAT_ST_IDLE_CYCLES]  =  200;
    b.c[TGEN_BSTAT_ST_EXEC_CYCLES]  =  800;
    b.c[TGEN_BSTAT_ST_WAIT_CYCLES]  =  900;
    b.c[TGEN_BSTAT_ST_PUSH_CYCLES]  =  100;
    b.c[TGEN_BSTAT_BAT_BUSY_CYCLES] = 1800;
    bstat_set(&b, 1, TGEN_BSTAT_CH_AW, /*stall=*/10, /*fire=*/100);
    bstat_set(&b, 1, TGEN_BSTAT_CH_W,  /*stall=*/ 0, /*fire=*/ 50);
    bstat_set(&b, 1, TGEN_BSTAT_CH_B,  /*stall=*/ 0, /*fire=*/100);
    b.c[TGEN_BSTAT_BAT_OPS_ISSUED]  = 50;    /* barrier AWs excluded */
    b.c[TGEN_BSTAT_BAT_OPS_DONE]    = 50;    /* barrier Bs excluded  */
    bstat_ok("fenced write batch (bounds, not equalities)", &b);

    /* --- a two-port batch, so the port-0 bank is exercised on the pass side
     * too and not only through a mutation. */
    b = good_bstat();
    bstat_set(&b, 0, TGEN_BSTAT_CH_AR, /*stall=*/30, /*fire=*/400);
    bstat_set(&b, 0, TGEN_BSTAT_CH_R,  /*stall=*/ 2, /*fire=*/400);
    b.c[TGEN_BSTAT_BAT_OPS_ISSUED] = 900;    /* 500 + 400, both ports */
    b.c[TGEN_BSTAT_BAT_OPS_DONE]   = 900;
    bstat_ok("two-port batch", &b);

    /* --- identity 1, per channel per port. Ten relations; break one on each
     * port and on a channel from each end of the bank, which is also what
     * catches an off-by-one in the index arithmetic (an off-by-one there does
     * not fail, it reads a real counter of a different channel). */
    b = good_bstat();
    b.c[tgen_bstat_idx(1, TGEN_BSTAT_CH_AR, TGEN_BSTAT_FIRE)] += 1;
    bstat_bad("P1 AR valid != stall+fire", &b, "P1 AR");

    b = good_bstat();
    b.c[tgen_bstat_idx(1, TGEN_BSTAT_CH_R, TGEN_BSTAT_STALL)] += 7;
    bstat_bad("P1 R valid != stall+fire", &b, "P1 R");

    b = good_bstat();
    b.c[tgen_bstat_idx(0, TGEN_BSTAT_CH_B, TGEN_BSTAT_VALID)] = 1;
    bstat_bad("P0 B valid != stall+fire", &b, "P0 B");

    b = good_bstat();
    b.c[tgen_bstat_idx(0, TGEN_BSTAT_CH_AW, TGEN_BSTAT_VALID)] = 3;
    bstat_bad("P0 AW valid != stall+fire", &b, "P0 AW");

    /* --- identity 2: the four residency buckets tile BAT_CYCLES. */
    b = good_bstat();
    b.c[TGEN_BSTAT_ST_IDLE_CYCLES] += 1;
    bstat_bad("residency sum != bat_cycles", &b, "residency");

    /* --- identity 3: busy is exactly !idle. Perturb BUSY alone, so the
     * residency sum above still holds and this branch is what fires. */
    b = good_bstat();
    b.c[TGEN_BSTAT_BAT_BUSY_CYCLES] += 1;
    bstat_bad("busy != exec+wait+push", &b, "busy");

    /* --- identity 4: ops_issued bounds, both sides. The lower bound is the
     * tight one (AR fires are never excluded), the upper allows the barrier
     * gap. */
    b = good_bstat();
    b.c[TGEN_BSTAT_BAT_OPS_ISSUED] -= 1;      /* below Sum AR_FIRE */
    bstat_bad("ops_issued below ar_fire", &b, "ops_issued");

    b = good_bstat();
    b.c[TGEN_BSTAT_BAT_OPS_ISSUED] += 1;      /* above Sum AR_FIRE + AW_FIRE */
    bstat_bad("ops_issued above ar+aw fire", &b, "ops_issued");

    /* --- identity 5: ops_done upper bound. */
    b = good_bstat();
    b.c[TGEN_BSTAT_BAT_OPS_DONE] += 1;
    bstat_bad("ops_done above r+b fire", &b, "ops_done");

    /* --- identity 6: the sticky underflow flag voids the whole row. */
    b = good_bstat();
    b.c[TGEN_BSTAT_INFLIGHT_UNDERFLOW] = 1;
    bstat_bad("inflight underflow set", &b, "inflight_underflow");

    /* --- the empty-batch guard. An all-zero snapshot satisfies every relation
     * above vacuously; without this it would publish as "all identities pass,
     * 0.0 Mops/s", which is exactly what a batch wiped by a CLST global START
     * looks like. */
    memset(&b, 0, sizeof b);
    bstat_bad("all-zero snapshot", &b, "bat_cycles=0");
    CHECK(tgen_bstat_mops(&b) == 0.0);     /* and no divide by zero */

    /* ...and it must go LAST, so a genuinely torn readout is reported as a
     * torn readout rather than as an empty batch. Zero cycles AND a broken
     * channel identity must name the channel. */
    memset(&b, 0, sizeof b);
    b.c[tgen_bstat_idx(1, TGEN_BSTAT_CH_AR, TGEN_BSTAT_VALID)] = 1;
    bstat_bad("empty-guard fires last", &b, "P1 AR");

    /* --- argument hygiene. */
    bstat_bad("NULL snapshot", NULL, "no snapshot");
    b = good_bstat();
    CHECK(tgen_bstat_check_identities(&b, NULL, 0) == 0);
    b.c[TGEN_BSTAT_INFLIGHT_UNDERFLOW] = 1;
    CHECK(tgen_bstat_check_identities(&b, NULL, 0) != 0);
    CHECK(tgen_bstat_check_identities(NULL, NULL, 0) != 0);
}

/* ====================================================================== *
 *  5b. tgen_bstat_p0_engaged() — the dual-port reading                    *
 *                                                                        *
 *  The two worthless-P0 snapshots are indistinguishable to every other   *
 *  check in the header: both satisfy VALID == STALL + FIRE, both pass    *
 *  tgen_bstat_check_identities(), and both give a plausible rate from    *
 *  port 1 alone. Published side by side, a launch-sequence bug reads as  *
 *  a hardware finding. So each verdict gets a case, and each case        *
 *  demands the message SAY which of the two it is.                       *
 * ====================================================================== */

static void p0_case(const char *label, uint64_t valid, uint64_t fire,
                    tgen_p0_verdict_t want, const char *want_sub)
{
    tgen_bstat_t      b;
    char              why[256];
    tgen_p0_verdict_t got;

    memset(&b, 0, sizeof b);
    b.c[tgen_bstat_idx(0, TGEN_BSTAT_CH_AR, TGEN_BSTAT_VALID)] = valid;
    b.c[tgen_bstat_idx(0, TGEN_BSTAT_CH_AR, TGEN_BSTAT_STALL)] = valid - fire;
    b.c[tgen_bstat_idx(0, TGEN_BSTAT_CH_AR, TGEN_BSTAT_FIRE)]  = fire;

    memset(why, 'x', sizeof why);
    got = tgen_bstat_p0_engaged(&b, why, sizeof why);

    checks++;
    if (got != want) {
        printf("FAIL: %s: verdict %d, want %d (%s)\n", label, (int)got,
               (int)want, why);
        fails++;
        return;
    }
    checks++;
    if (!strstr(why, want_sub)) {
        printf("FAIL: %s: reason does not say \"%s\": %s\n", label, want_sub,
               why);
        fails++;
    }
}

static void case_bstat_p0_engaged(void)
{
    /* Offered and accepted: the only reading under which a dual-port row is a
     * dual-port row. */
    p0_case("engaged", 50000, 50000, TGEN_P0_ENGAGED, "accepted");
    p0_case("engaged/heavy stall", 50000, 10000, TGEN_P0_ENGAGED, "accepted");

    /* Offered, refused downstream. A FINDING about the CXL IP / DCOH — the
     * message must not let a reader mistake it for the configuration bug. */
    p0_case("refused downstream", 50000, 0, TGEN_P0_REFUSED_DOWNSTREAM,
            "FINDING");
    /* Just under the 1/1000 floor is still a refusal; just over it is not.
     * 50000/1000 = 50, so 49 fires is refused and 50 is engaged. */
    p0_case("refused at the floor", 50000, 49, TGEN_P0_REFUSED_DOWNSTREAM,
            "refused downstream");
    p0_case("engaged at the floor", 50000, 50, TGEN_P0_ENGAGED, "accepted");

    /* Never offered: a host/RTL configuration bug, and the message has to say
     * that in those words, because the whole failure this function exists to
     * prevent is publishing this row as the one above. */
    p0_case("never offered", 0, 0, TGEN_P0_NEVER_OFFERED, "CONFIGURATION BUG");

    /* An all-zero snapshot is the never-offered case, and the single-port
     * batch that tgen_bstat_smoke runs produces exactly it — so the verdict a
     * single-port row gets must be the discard-worthy one, not "the IP refused
     * port 0". */
    {
        tgen_bstat_t b;
        memset(&b, 0, sizeof b);
        CHECK(tgen_bstat_p0_engaged(&b, NULL, 0) == TGEN_P0_NEVER_OFFERED);
    }

    /* THE MIXED-DIRECTION ROW. bw_dev_cfg_t.p0_own_dir lets port 1 read while
     * port 0 writes, so port 0's idle AR bank reads 0 on a row where port 0
     * fired every request it offered. Inferring the channel from PORT 1 (which
     * is what this function used to do) returns NEVER_OFFERED there — "discard
     * the row" for a perfectly good measurement. */
    {
        tgen_bstat_t b;
        char why[256];

        memset(&b, 0, sizeof b);
        /* port 1 reads: AR busy, AW silent. */
        b.c[tgen_bstat_idx(1, TGEN_BSTAT_CH_AR, TGEN_BSTAT_VALID)] = 40000;
        b.c[tgen_bstat_idx(1, TGEN_BSTAT_CH_AR, TGEN_BSTAT_FIRE)]  = 40000;
        /* port 0 writes: AW busy, AR silent. */
        b.c[tgen_bstat_idx(0, TGEN_BSTAT_CH_AW, TGEN_BSTAT_VALID)] = 40000;
        b.c[tgen_bstat_idx(0, TGEN_BSTAT_CH_AW, TGEN_BSTAT_FIRE)]  = 40000;

        why[0] = '\0';
        CHECK(tgen_bstat_p0_engaged(&b, why, sizeof why) == TGEN_P0_ENGAGED);
        CHECK(strstr(why, "AW") != NULL);

        /* And the mirror: port 1 writes, port 0 reads. */
        memset(&b, 0, sizeof b);
        b.c[tgen_bstat_idx(1, TGEN_BSTAT_CH_AW, TGEN_BSTAT_VALID)] = 40000;
        b.c[tgen_bstat_idx(1, TGEN_BSTAT_CH_AW, TGEN_BSTAT_FIRE)]  = 40000;
        b.c[tgen_bstat_idx(0, TGEN_BSTAT_CH_AR, TGEN_BSTAT_VALID)] = 40000;
        b.c[tgen_bstat_idx(0, TGEN_BSTAT_CH_AR, TGEN_BSTAT_FIRE)]  = 40000;
        why[0] = '\0';
        CHECK(tgen_bstat_p0_engaged(&b, why, sizeof why) == TGEN_P0_ENGAGED);
        CHECK(strstr(why, "AR") != NULL);

        /* The guarantee that must NOT move: port 0 silent on BOTH channels is
         * still the configuration bug, whatever port 1 was doing. */
        memset(&b, 0, sizeof b);
        b.c[tgen_bstat_idx(1, TGEN_BSTAT_CH_AW, TGEN_BSTAT_VALID)] = 40000;
        b.c[tgen_bstat_idx(1, TGEN_BSTAT_CH_AW, TGEN_BSTAT_FIRE)]  = 40000;
        why[0] = '\0';
        CHECK(tgen_bstat_p0_engaged(&b, why, sizeof why)
              == TGEN_P0_NEVER_OFFERED);
        CHECK(strstr(why, "CONFIGURATION BUG") != NULL);
        CHECK(strstr(why, "AW") != NULL);

        /* A port-0 write that is REFUSED downstream must still read as the
         * finding, not as the configuration bug. */
        memset(&b, 0, sizeof b);
        b.c[tgen_bstat_idx(1, TGEN_BSTAT_CH_AR, TGEN_BSTAT_VALID)] = 40000;
        b.c[tgen_bstat_idx(1, TGEN_BSTAT_CH_AR, TGEN_BSTAT_FIRE)]  = 40000;
        b.c[tgen_bstat_idx(0, TGEN_BSTAT_CH_AW, TGEN_BSTAT_VALID)] = 40000;
        b.c[tgen_bstat_idx(0, TGEN_BSTAT_CH_AW, TGEN_BSTAT_STALL)] = 40000;
        why[0] = '\0';
        CHECK(tgen_bstat_p0_engaged(&b, why, sizeof why)
              == TGEN_P0_REFUSED_DOWNSTREAM);
        CHECK(strstr(why, "FINDING") != NULL);
    }

    /* Argument hygiene: NULL is a verdict, not a crash, and a NULL @why must
     * not change it. */
    CHECK(tgen_bstat_p0_engaged(NULL, NULL, 0) == TGEN_P0_NEVER_OFFERED);
    {
        char why[64];
        CHECK(tgen_bstat_p0_engaged(NULL, why, sizeof why)
              == TGEN_P0_NEVER_OFFERED);
        CHECK(strstr(why, "no snapshot") != NULL);
    }
}

/* ====================================================================== *
 *  6. tgen_bstat_idx() — the counter index map                            *
 *                                                                        *
 *  Every index is checked against the literal from the RTL package, not  *
 *  recomputed from the same arithmetic the function uses. An off-by-one  *
 *  here reads a real counter of a different channel: it never fails, it  *
 *  reports the wrong number.                                             *
 * ====================================================================== */

static void case_bstat_index(void)
{
    /* The named, non-channel indices. */
    CHECK(TGEN_BSTAT_BAT_CYCLES         ==  0);
    CHECK(TGEN_BSTAT_BAT_BUSY_CYCLES    ==  1);
    CHECK(TGEN_BSTAT_BAT_TASKS_DONE     ==  2);
    CHECK(TGEN_BSTAT_BAT_OPS_ISSUED     ==  3);
    CHECK(TGEN_BSTAT_BAT_OPS_DONE       ==  4);
    CHECK(TGEN_BSTAT_P1_CH_BASE         ==  5);
    CHECK(TGEN_BSTAT_RD_INFLIGHT_ACC    == 20);
    CHECK(TGEN_BSTAT_WR_INFLIGHT_ACC    == 21);
    CHECK(TGEN_BSTAT_RD_INFLIGHT_MAX    == 22);
    CHECK(TGEN_BSTAT_WR_INFLIGHT_MAX    == 23);
    CHECK(TGEN_BSTAT_ST_IDLE_CYCLES     == 24);
    CHECK(TGEN_BSTAT_ST_EXEC_CYCLES     == 25);
    CHECK(TGEN_BSTAT_ST_WAIT_CYCLES     == 26);
    CHECK(TGEN_BSTAT_ST_PUSH_CYCLES     == 27);
    CHECK(TGEN_BSTAT_IDLE_CMD_EMPTY     == 28);
    CHECK(TGEN_BSTAT_P0_CH_BASE         == 29);
    CHECK(TGEN_BSTAT_INFLIGHT_UNDERFLOW == 44);
    CHECK(TGEN_BSTAT_N                  == 45);

    /* Port 1's bank, 5..19, channel-major then valid/stall/fire. */
    CHECK(tgen_bstat_idx(1, TGEN_BSTAT_CH_AR, TGEN_BSTAT_VALID) ==  5);
    CHECK(tgen_bstat_idx(1, TGEN_BSTAT_CH_AR, TGEN_BSTAT_STALL) ==  6);
    CHECK(tgen_bstat_idx(1, TGEN_BSTAT_CH_AR, TGEN_BSTAT_FIRE)  ==  7);
    CHECK(tgen_bstat_idx(1, TGEN_BSTAT_CH_AW, TGEN_BSTAT_VALID) ==  8);
    CHECK(tgen_bstat_idx(1, TGEN_BSTAT_CH_AW, TGEN_BSTAT_STALL) ==  9);
    CHECK(tgen_bstat_idx(1, TGEN_BSTAT_CH_AW, TGEN_BSTAT_FIRE)  == 10);
    CHECK(tgen_bstat_idx(1, TGEN_BSTAT_CH_W,  TGEN_BSTAT_VALID) == 11);
    CHECK(tgen_bstat_idx(1, TGEN_BSTAT_CH_W,  TGEN_BSTAT_STALL) == 12);
    CHECK(tgen_bstat_idx(1, TGEN_BSTAT_CH_W,  TGEN_BSTAT_FIRE)  == 13);
    CHECK(tgen_bstat_idx(1, TGEN_BSTAT_CH_R,  TGEN_BSTAT_VALID) == 14);
    CHECK(tgen_bstat_idx(1, TGEN_BSTAT_CH_R,  TGEN_BSTAT_STALL) == 15);
    CHECK(tgen_bstat_idx(1, TGEN_BSTAT_CH_R,  TGEN_BSTAT_FIRE)  == 16);
    CHECK(tgen_bstat_idx(1, TGEN_BSTAT_CH_B,  TGEN_BSTAT_VALID) == 17);
    CHECK(tgen_bstat_idx(1, TGEN_BSTAT_CH_B,  TGEN_BSTAT_STALL) == 18);
    CHECK(tgen_bstat_idx(1, TGEN_BSTAT_CH_B,  TGEN_BSTAT_FIRE)  == 19);

    /* Port 0's bank, 29..43. */
    CHECK(tgen_bstat_idx(0, TGEN_BSTAT_CH_AR, TGEN_BSTAT_VALID) == 29);
    CHECK(tgen_bstat_idx(0, TGEN_BSTAT_CH_AR, TGEN_BSTAT_STALL) == 30);
    CHECK(tgen_bstat_idx(0, TGEN_BSTAT_CH_AR, TGEN_BSTAT_FIRE)  == 31);
    CHECK(tgen_bstat_idx(0, TGEN_BSTAT_CH_AW, TGEN_BSTAT_VALID) == 32);
    CHECK(tgen_bstat_idx(0, TGEN_BSTAT_CH_AW, TGEN_BSTAT_STALL) == 33);
    CHECK(tgen_bstat_idx(0, TGEN_BSTAT_CH_AW, TGEN_BSTAT_FIRE)  == 34);
    CHECK(tgen_bstat_idx(0, TGEN_BSTAT_CH_W,  TGEN_BSTAT_VALID) == 35);
    CHECK(tgen_bstat_idx(0, TGEN_BSTAT_CH_W,  TGEN_BSTAT_STALL) == 36);
    CHECK(tgen_bstat_idx(0, TGEN_BSTAT_CH_W,  TGEN_BSTAT_FIRE)  == 37);
    CHECK(tgen_bstat_idx(0, TGEN_BSTAT_CH_R,  TGEN_BSTAT_VALID) == 38);
    CHECK(tgen_bstat_idx(0, TGEN_BSTAT_CH_R,  TGEN_BSTAT_STALL) == 39);
    CHECK(tgen_bstat_idx(0, TGEN_BSTAT_CH_R,  TGEN_BSTAT_FIRE)  == 40);
    CHECK(tgen_bstat_idx(0, TGEN_BSTAT_CH_B,  TGEN_BSTAT_VALID) == 41);
    CHECK(tgen_bstat_idx(0, TGEN_BSTAT_CH_B,  TGEN_BSTAT_STALL) == 42);
    CHECK(tgen_bstat_idx(0, TGEN_BSTAT_CH_B,  TGEN_BSTAT_FIRE)  == 43);

    /* The two boundary cases stated explicitly, because they are the ones a
     * bank-base change would move first. */
    CHECK(tgen_bstat_idx(1, TGEN_BSTAT_CH_AR, TGEN_BSTAT_VALID)
          == TGEN_BSTAT_P1_CH_BASE);
    CHECK(tgen_bstat_idx(0, TGEN_BSTAT_CH_B, TGEN_BSTAT_FIRE)
          == TGEN_BSTAT_P0_CH_BASE + 14);

    /* The 45 indices are a PARTITION of [0, 45): 5 batch counters + 30 channel
     * counters + 4 in-flight + 5 state + 1 underflow, no gaps and no aliases.
     * A gap would mean a counter nothing can name; an alias would mean two
     * names silently reading one counter. */
    {
        int seen[TGEN_BSTAT_N];
        int named[] = {
            TGEN_BSTAT_BAT_CYCLES, TGEN_BSTAT_BAT_BUSY_CYCLES,
            TGEN_BSTAT_BAT_TASKS_DONE, TGEN_BSTAT_BAT_OPS_ISSUED,
            TGEN_BSTAT_BAT_OPS_DONE,
            TGEN_BSTAT_RD_INFLIGHT_ACC, TGEN_BSTAT_WR_INFLIGHT_ACC,
            TGEN_BSTAT_RD_INFLIGHT_MAX, TGEN_BSTAT_WR_INFLIGHT_MAX,
            TGEN_BSTAT_ST_IDLE_CYCLES, TGEN_BSTAT_ST_EXEC_CYCLES,
            TGEN_BSTAT_ST_WAIT_CYCLES, TGEN_BSTAT_ST_PUSH_CYCLES,
            TGEN_BSTAT_IDLE_CMD_EMPTY, TGEN_BSTAT_INFLIGHT_UNDERFLOW,
        };
        int p, c, k, i, total = 0;

        memset(seen, 0, sizeof seen);
        for (i = 0; i < (int)(sizeof named / sizeof named[0]); i++)
            seen[named[i]]++;
        for (p = 0; p <= 1; p++)
            for (c = 0; c < TGEN_BSTAT_CH_N; c++)
                for (k = 0; k < TGEN_BSTAT_KIND_N; k++) {
                    int idx = tgen_bstat_idx(p, (tgen_bstat_ch_t)c,
                                             (tgen_bstat_kind_t)k);
                    CHECK(idx >= 0 && idx < TGEN_BSTAT_N);
                    if (idx >= 0 && idx < TGEN_BSTAT_N) seen[idx]++;
                }
        for (i = 0; i < TGEN_BSTAT_N; i++) {
            checks++;
            if (seen[i] != 1) {
                printf("FAIL: BSTAT index %d is named %d times (want exactly 1)\n",
                       i, seen[i]);
                fails++;
            }
            total += seen[i];
        }
        CHECK(total == TGEN_BSTAT_N);
    }

    /* tgen_bstat_ch() is sugar over the same index — prove they agree rather
     * than trusting that they must. */
    {
        tgen_bstat_t b;
        memset(&b, 0, sizeof b);
        b.c[tgen_bstat_idx(0, TGEN_BSTAT_CH_W, TGEN_BSTAT_STALL)] = 0xDEADBEEFull;
        CHECK(tgen_bstat_ch(&b, 0, TGEN_BSTAT_CH_W, TGEN_BSTAT_STALL)
              == 0xDEADBEEFull);
        CHECK(tgen_bstat_ch(&b, 1, TGEN_BSTAT_CH_W, TGEN_BSTAT_STALL) == 0);
    }
}

/* tgen_bstat_sample()'s argument guard. Everything else about that call needs
 * a device, but the index check runs BEFORE any MMIO, and it is the check that
 * matters: SEL >= TGEN_BSTAT_N reads back a silent 0 in the RTL, so an
 * out-of-range index would not fail — it would publish zeros as a measurement.
 * The handle is never dereferenced on these paths, which is why a dummy
 * non-NULL pointer is enough and no fake device is needed. */
static void case_bstat_sample_guard(void)
{
    tgen_handle_t *dummy = (tgen_handle_t *)(void *)&fails;
    uint64_t out[2] = { 0, 0 };
    int idx_bad_hi[1]  = { TGEN_BSTAT_N };
    int idx_bad_neg[1] = { -1 };
    int idx_ok[2]      = { TGEN_BSTAT_BAT_CYCLES, TGEN_BSTAT_N - 1 };

    CHECK(tgen_bstat_sample(dummy, idx_bad_hi,  1, out, 10u) == -1);
    CHECK(tgen_bstat_sample(dummy, idx_bad_neg, 1, out, 10u) == -1);
    CHECK(tgen_bstat_sample(dummy, idx_ok,      0, out, 10u) == -1);
    CHECK(tgen_bstat_sample(NULL,  idx_ok,      2, out, 10u) == -1);
    CHECK(tgen_bstat_sample(dummy, NULL,        2, out, 10u) == -1);
    CHECK(tgen_bstat_sample(dummy, idx_ok,      2, NULL, 10u) == -1);

    /* TGEN_MODE_INHERIT must stay a value no legal TGEN_MODE word can take,
     * or "leave the sticky register alone" would collide with a real mode. */
    CHECK(TGEN_MODE_INHERIT < 0);
}


/* ====================================================================== *
 *  9. The walker's ABI mirror (fpga_spec §4.13)                           *
 *                                                                        *
 *  Same argument as the cache-hint packer above, one layer worse. The     *
 *  walker's failure mode is not a wrong latency, it is a run whose every  *
 *  address landed in a bucket nobody asked for -- with a SUCCESS status,  *
 *  the right op count and a plausible number. These pins are hand-synced  *
 *  against traffic_generator_pkg.sv `TGEN_WALK_*`.                        *
 * ====================================================================== */

static void case_walk_constants(void)
{
    /* Bank layout. The CSR decodes bank = address[8], offset = address[7:0],
     * and p is the CONFIG_Pp port index: 1 is aximm1/legacy, 0 is aximm0. */
    CHECK_HEX(TGEN_WALK_BANK(0),          0x400u);
    CHECK_HEX(TGEN_WALK_BANK(1),          0x500u);
    CHECK_HEX(TGEN_WALK_BASE_REG(1),      0x500u);
    CHECK_HEX(TGEN_WALK_BASIS_REG(1, 0),  0x508u);
    CHECK_HEX(TGEN_WALK_BASIS_REG(1, 8),  0x548u);
    CHECK_HEX(TGEN_WALK_BASIS_REG(1, 15), 0x580u);
    CHECK_HEX(TGEN_WALK_CTRL_REG(1),      0x588u);
    CHECK_HEX(TGEN_WALK_STEP_REG(1),      0x590u);
    CHECK_HEX(TGEN_WALK_STATUS_REG(1),    0x598u);
    CHECK_HEX(TGEN_WALK_ADDR_RB_REG(1),   0x5A0u);
    CHECK_HEX(TGEN_WALK_ACC_REG(1),       0x5A8u);
    CHECK_HEX(TGEN_WALK_ID_REG(1),        0x5B0u);
    /* Bank 0 is the same map, one 0x100 lower. */
    CHECK_HEX(TGEN_WALK_CTRL_REG(0),      0x488u);
    CHECK_HEX(TGEN_WALK_ID_REG(0),        0x4B0u);
    /* The 16 basis registers must not run into CTRL at +0x88. */
    CHECK(TGEN_WALK_BASIS_REG(1, TGEN_WALK_NBASIS - 1) < TGEN_WALK_CTRL_REG(1));

    CHECK(TGEN_WALK_NBASIS == 16);
    CHECK(TGEN_WALK_NPORT  == 2);
    CHECK(TGEN_WALK_CNT_W  == 24);
    CHECK_HEX(TGEN_WALK_CTRL_EN_BIT,     1u << 0);
    CHECK_HEX(TGEN_WALK_CTRL_GRAY_BIT,   1u << 1);
    CHECK_HEX(TGEN_WALK_CTRL_MODE_SHIFT, 2u);
    CHECK_HEX(TGEN_WALK_CTRL_M_SHIFT,    4u);
    CHECK_HEX(TGEN_WALK_STATUS_CNT_MASK, (1u << TGEN_WALK_CNT_W) - 1u);
    /* PA[51:6]: what TGEN_WALK_BASIS actually stores. */
    CHECK_HEX(TGEN_WALK_BASIS_MASK,      0x000FFFFFFFFFFFC0ULL);

    CHECK(TGEN_WALK_ISSUE == 0 && TGEN_WALK_SHADOW_STEP == 1 &&
          TGEN_WALK_SHADOW_FREE == 2 && TGEN_WALK_MODE_RSVD == 3);

    /* The walker's basis count and the solver's must be the same number, or
     * a solved family silently loses its top masks on the way to the bank. */
    CHECK(TGEN_WALK_NBASIS == PLAT_WALK_MAX_M);
}

static void case_walk_pack_ctrl(void)
{
    tgen_walk_cfg_t w;

    /* en == 0 disarms, whatever else the struct holds. That is what makes a
     * zero-initialised tgen_config_t safe for every pre-walker caller. */
    memset(&w, 0, sizeof w);
    w.gray = 1; w.mode = TGEN_WALK_SHADOW_FREE; w.m = 9;
    CHECK_HEX(tgen_walk_pack_ctrl(&w), 0x000u);
    CHECK_HEX(tgen_walk_pack_ctrl(NULL), 0x000u);

    /* The guide's worked value: {en=1, gray=1, mode=2, m=9} -> 0x09B. */
    w.en = 1;
    CHECK_HEX(tgen_walk_pack_ctrl(&w), 0x09Bu);

    /* One field at a time, so a shifted field says which one moved. */
    memset(&w, 0, sizeof w); w.en = 1;
    CHECK_HEX(tgen_walk_pack_ctrl(&w), 0x001u);
    w.gray = 1;
    CHECK_HEX(tgen_walk_pack_ctrl(&w), 0x003u);
    w.gray = 0; w.mode = TGEN_WALK_SHADOW_STEP;
    CHECK_HEX(tgen_walk_pack_ctrl(&w), 0x005u);
    w.mode = TGEN_WALK_SHADOW_FREE;
    CHECK_HEX(tgen_walk_pack_ctrl(&w), 0x009u);
    w.mode = TGEN_WALK_ISSUE; w.m = 16;
    CHECK_HEX(tgen_walk_pack_ctrl(&w), 0x101u);
    w.m = 0;
    CHECK_HEX(tgen_walk_pack_ctrl(&w), 0x001u);   /* m = 0 is legal */
    /* Nothing above bit 8 is ever set: [63:9] is RAZ/WI in the RTL. */
    memset(&w, 0, sizeof w);
    w.en = 1; w.gray = 1; w.mode = TGEN_WALK_MODE_RSVD; w.m = 31;
    CHECK_HEX(tgen_walk_pack_ctrl(&w) & ~0x1FFull, 0ull);
}

static void case_walk_unpack_id(void)
{
    int version = -1, nbasis = -1, klo = -1, khi = -1;

    CHECK_HEX(TGEN_WALK_ID_EXPECT, 0x001833061001574BULL);
    CHECK(tgen_walk_unpack_id(TGEN_WALK_ID_EXPECT,
                              &version, &nbasis, &klo, &khi) == 0);
    CHECK(version == 1);
    CHECK(nbasis  == TGEN_WALK_NBASIS);
    CHECK(klo     == 6);      /* the 64 B line offset is not walkable */
    CHECK(khi     == 51);     /* matches tgen_evt_t.addr[51:6]        */
    /* CNT_W is in [55:48] and is not an out param; check it in place. */
    CHECK_HEX((TGEN_WALK_ID_EXPECT >> 48) & 0xFFu, TGEN_WALK_CNT_W);

    /* THE GATE THAT MATTERS: a bitstream without the walker reads 0, because
     * 0x0400 decodes to SLAVE_NONE. That must be a refusal, not a version 0. */
    CHECK(tgen_walk_unpack_id(0ull, NULL, NULL, NULL, NULL) == -1);
    CHECK(tgen_walk_unpack_id(~0ull, NULL, NULL, NULL, NULL) == -1);
    CHECK(tgen_walk_unpack_id(0x574Bull, NULL, NULL, NULL, NULL) == 0);
    /* NULL out params are allowed; magic still decides. */
    CHECK(tgen_walk_unpack_id(TGEN_WALK_ID_EXPECT,
                              NULL, NULL, NULL, NULL) == 0);
}

static void case_walk_unpack_status(void)
{
    tgen_walk_rb_t rb;

    /* status_pack in the RTL is {31'h0, m, run_mode, gray, en, cnt}. */
    memset(&rb, 0xAA, sizeof rb);
    tgen_walk_unpack_status(0ull, &rb);
    CHECK(rb.cnt == 0 && !rb.en && !rb.gray && rb.mode == 0 && rb.m == 0);

    /* cnt = 0x123456, en = 1, gray = 1, mode = 2, m = 9. */
    uint64_t st = 0x123456ull
                | (1ull << 24) | (1ull << 25) | (2ull << 26) | (9ull << 28);
    tgen_walk_unpack_status(st, &rb);
    CHECK_HEX(rb.cnt, 0x123456u);
    CHECK(rb.en == 1 && rb.gray == 1);
    CHECK(rb.mode == TGEN_WALK_SHADOW_FREE);
    CHECK(rb.m == 9);

    /* cnt is 24 bits: bit 24 is `en`, not the top of the counter. A driver
     * that masked with 0x1FFFFFF would read en into cnt and never notice. */
    tgen_walk_unpack_status(0xFFFFFFull, &rb);
    CHECK_HEX(rb.cnt, 0xFFFFFFu);
    CHECK(rb.en == 0);
    tgen_walk_unpack_status(0x1000000ull, &rb);
    CHECK_HEX(rb.cnt, 0u);
    CHECK(rb.en == 1);

    /* m is 5 bits, so an out-of-range m the RTL refused still reads back. */
    tgen_walk_unpack_status(31ull << 28, &rb);
    CHECK(rb.m == 31);

    /* Round trip: pack_ctrl's fields land where unpack_status finds them. */
    for (int m = 0; m <= 16; m++)
        for (int mode = 0; mode < 4; mode++)
            for (int gray = 0; gray < 2; gray++) {
                tgen_walk_cfg_t w;
                memset(&w, 0, sizeof w);
                w.en = 1; w.gray = gray; w.mode = (tgen_walk_mode_t)mode;
                w.m = m;
                uint64_t ctrl = tgen_walk_pack_ctrl(&w);
                /* CTRL[8:0] sits at STATUS[32:24]: same field order, shifted. */
                tgen_walk_unpack_status(ctrl << 24, &rb);
                CHECK(rb.en == 1 && rb.gray == gray && rb.mode == mode &&
                      rb.m == m);
            }
}

/* Every row of fpga_spec §4.13.7 plus the two bank-shape rules, and the
 * legacy escape hatch. A divergence here shows up on hardware as a
 * TGEN_STATUS_REFUSED that the host said was fine. */
static void case_walk_validate(void)
{
    tgen_config_t cfg;
    char why[224];

    /* A legal walking task: 9 masks, Gray, ISSUE, aligned base. */
#define WALK_OK_CFG()                                                    \
    do {                                                                 \
        memset(&cfg, 0, sizeof cfg);                                     \
        cfg.times = 512u; cfg.stride = 64u;                              \
        cfg.walk.en = 1; cfg.walk.gray = 1;                              \
        cfg.walk.mode = TGEN_WALK_ISSUE; cfg.walk.m = 9;                 \
        cfg.walk.base = 0x1800C00C0ull;                                  \
        for (int j = 0; j < 9; j++)                                      \
            cfg.walk.basis[j] = 0x00260000ull << j;                      \
    } while (0)

    WALK_OK_CFG();
    why[0] = '\0';
    CHECK(tgen_walk_validate(&cfg, 0u, why, sizeof why) == 0);
    CHECK(tgen_walk_validate(&cfg, 0u, NULL, 0) == 0);

    /* THE LEGACY ESCAPE HATCH: with walk.en == 0 the guard returns 0 for
     * anything, exactly like the RTL's `if (!walk.en) return 1'b0`. Otherwise
     * every existing caller would start getting refused. */
    memset(&cfg, 0, sizeof cfg);
    cfg.do_followup_rd = 1; cfg.walk.m = 99;
    cfg.walk.mode = TGEN_WALK_MODE_RSVD; cfg.walk.base = 0x3F;
    CHECK(tgen_walk_validate(&cfg, TGEN_MODE_PRESSURE | TGEN_MODE_FENCE_WRITES,
                             why, sizeof why) == 0);

    CHECK(tgen_walk_validate(NULL, 0u, why, sizeof why) != 0);

    /* Row 1: only 16 basis registers exist. m == 16 is the last legal one. */
    WALK_OK_CFG(); cfg.walk.m = 16;
    CHECK(tgen_walk_validate(&cfg, 0u, why, sizeof why) == 0);
    cfg.walk.m = 17;
    CHECK(tgen_walk_validate(&cfg, 0u, why, sizeof why) != 0);
    cfg.walk.m = -1;
    CHECK(tgen_walk_validate(&cfg, 0u, why, sizeof why) != 0);

    /* Row 2: run_mode 3 is reserved. */
    WALK_OK_CFG(); cfg.walk.mode = TGEN_WALK_MODE_RSVD;
    CHECK(tgen_walk_validate(&cfg, 0u, why, sizeof why) != 0);

    /* Row 3: the follow-up read re-reads cfg_address, not a family member. */
    WALK_OK_CFG(); cfg.do_followup_rd = 1;
    CHECK(tgen_walk_validate(&cfg, 0u, why, sizeof why) != 0);

    /* Row 4: a shadow run issues nothing, so manual pressure never ends.
     * Legal the moment a budget exists, and legal for ISSUE either way. */
    WALK_OK_CFG(); cfg.walk.mode = TGEN_WALK_SHADOW_FREE;
    CHECK(tgen_walk_validate(&cfg, TGEN_MODE_PRESSURE, why, sizeof why) != 0);
    cfg.pressure_ops = 1000u;
    CHECK(tgen_walk_validate(&cfg, TGEN_MODE_PRESSURE, why, sizeof why) == 0);
    WALK_OK_CFG();      /* ISSUE + manual pressure is the ordinary antagonist */
    CHECK(tgen_walk_validate(&cfg, TGEN_MODE_PRESSURE, why, sizeof why) == 0);

    /* Row 5: a fenced shadow waits for a B response it can never get. */
    WALK_OK_CFG(); cfg.walk.mode = TGEN_WALK_SHADOW_STEP;
    CHECK(tgen_walk_validate(&cfg, TGEN_MODE_FENCE_WRITES,
                             why, sizeof why) != 0);
    WALK_OK_CFG();
    CHECK(tgen_walk_validate(&cfg, TGEN_MODE_FENCE_WRITES,
                             why, sizeof why) == 0);

    /* Row 6: the tree rewrites PA[51:6] and passes [5:0] through, so an
     * unaligned base silently shifts every address in the family. */
    WALK_OK_CFG(); cfg.walk.base |= 0x8ull;
    CHECK(tgen_walk_validate(&cfg, 0u, why, sizeof why) != 0);

    /* Row 7: TGEN_WALK_BASIS is RAZ/WI outside PA[51:6]. A mask with bits
     * there reads back different -- catch it before the EIO. */
    WALK_OK_CFG(); cfg.walk.basis[3] |= 1ull << 5;
    CHECK(tgen_walk_validate(&cfg, 0u, why, sizeof why) != 0);
    WALK_OK_CFG(); cfg.walk.basis[3] |= 1ull << 52;
    CHECK(tgen_walk_validate(&cfg, 0u, why, sizeof why) != 0);
    /* ...but only for masks the task actually uses. */
    WALK_OK_CFG(); cfg.walk.basis[15] = ~0ull;
    CHECK(tgen_walk_validate(&cfg, 0u, why, sizeof why) == 0);

    /* Every refusal produces a sentence, not an empty string. */
    WALK_OK_CFG(); cfg.walk.m = 17; why[0] = '\0';
    CHECK(tgen_walk_validate(&cfg, 0u, why, sizeof why) != 0);
    CHECK(why[0] != '\0');
#undef WALK_OK_CFG
}

/* ---- partial write: the byte strobe (ds 2026-09-10 §3.1) -----------------
 *
 * Four things this can pin without hardware, and every one of them is a place
 * where a silent wrong answer is possible:
 *   1. the register offsets and the capability word, against the RTL package;
 *   2. the POLARITY — 0 means full line, which is what keeps every caller
 *      written before partial writes existed byte-for-byte unchanged;
 *   3. write_bytes == popcount, which is the divisor between "bytes this
 *      write updated" and "the 64 B a line-equivalent figure charges";
 *   4. the mask_id <-> strobe round trip, because mask_id is a frozen CSV
 *      column and a name that does not round-trip files a row under the
 *      wrong mask. */
static void case_pw_constants(void)
{
    /* Bank layout, hand-synced with traffic_generator_pkg.sv. Both banks, so a
     * stride typo cannot hide behind port 1. */
    CHECK_HEX(TGEN_PW_WSTRB_REG(1),   0x05B8u);
    CHECK_HEX(TGEN_PW_WITNESS_REG(1), 0x05C0u);
    CHECK_HEX(TGEN_PW_ID_REG(1),      0x05C8u);
    CHECK_HEX(TGEN_PW_PBEATS_REG(1),  0x05D0u);
    CHECK_HEX(TGEN_PW_WSTRB_REG(0),   0x04B8u);
    CHECK_HEX(TGEN_PW_ID_REG(0),      0x04C8u);
    /* Port 1 is the LEGACY port and lives in the HIGH bank: TGEN_WALK_BANK(p)
     * is 0x400 + 0x100*p, so p == 1 is 0x500. Getting this backwards is a real
     * hazard — both banks decode, both read back, and a mask written to the
     * wrong one produces a full-line run with a clean SUCCESS. */
    CHECK_HEX(TGEN_PW_WSTRB_REG(1) - TGEN_PW_WSTRB_REG(0), 0x100u);

    /* The capability word: [15:0] "PW", [23:16] version 1, [31:24] witness. */
    CHECK_HEX(TGEN_PW_ID_EXPECT & 0xFFFFu, TGEN_PW_ID_MAGIC);
    CHECK_HEX((TGEN_PW_ID_EXPECT >> 16) & 0xFFu, 1u);
    CHECK_HEX((TGEN_PW_ID_EXPECT >> 24) & 0xFFu, 1u);
    CHECK_HEX(TGEN_PW_ID_MAGIC, 0x5057u);           /* 'P','W' */

    /* An image WITHOUT the bank answers 0 — that zero is the whole probe, so
     * pin that 0 is not accidentally a valid capability word. */
    CHECK(TGEN_PW_ID_EXPECT != 0);

    CHECK_HEX(TGEN_PW_PBEATS_MASK, 0x0000FFFFFFFFFFFFULL);   /* 48 bits */
}

static void case_pw_resolve(void)
{
    /* THE POLARITY. A zero-initialised tgen_config_t must mean FULL LINE, or
     * every caller written before this silently starts issuing WOWrInv where
     * its row says WOWrInvF. */
    CHECK_HEX(tgen_wstrb_resolve(0), TGEN_WSTRB_FULL);
    CHECK_HEX(tgen_wstrb_resolve(TGEN_WSTRB_FULL), TGEN_WSTRB_FULL);
    CHECK_HEX(tgen_wstrb_resolve(TGEN_WSTRB_LO8), TGEN_WSTRB_LO8);

    /* write_bytes is popcount, and 0 resolves to 64 for the same reason. */
    CHECK(tgen_wstrb_bytes(0)                 == 64);
    CHECK(tgen_wstrb_bytes(TGEN_WSTRB_FULL)   == 64);
    CHECK(tgen_wstrb_bytes(TGEN_WSTRB_LO8)    == 8);
    CHECK(tgen_wstrb_bytes(TGEN_WSTRB_LO32)   == 32);
    CHECK(tgen_wstrb_bytes(TGEN_WSTRB_LO63)   == 63);
    CHECK(tgen_wstrb_bytes(TGEN_WSTRB_HI8)    == 8);
    CHECK(tgen_wstrb_bytes(TGEN_WSTRB_ALT32)  == 32);

    /* lo63 and full64 differ in exactly one byte and are DIFFERENT OPCODES.
     * The ds calls this the boundary case; pin that the two constants are not
     * accidentally equal. */
    CHECK(TGEN_WSTRB_LO63 != TGEN_WSTRB_FULL);
    CHECK((TGEN_WSTRB_LO63 ^ TGEN_WSTRB_FULL) == (1ULL << 63));

    /* hi8 is the upper half of the line, not a prefix — the mask that catches
     * a "keep the low N bytes" implementation. */
    CHECK((TGEN_WSTRB_HI8 & 0xFFULL) == 0);
}

static void case_pw_names(void)
{
    static const char *names[] = { "full64", "lo8", "lo32", "lo63", "hi8",
                                   "alternating32" };
    size_t i;

    for (i = 0; i < sizeof names / sizeof names[0]; i++) {
        uint64_t w = tgen_wstrb_from_name(names[i]);
        const char *back = tgen_wstrb_name(w);
        CHECK(w != 0);
        CHECK(back != NULL && !strcmp(back, names[i]));
    }
    /* An unknown name is 0, which the CLIs turn into a refusal rather than
     * into a silent full-line run. */
    CHECK(tgen_wstrb_from_name("lo16")  == 0);
    CHECK(tgen_wstrb_from_name("")      == 0);
    CHECK(tgen_wstrb_from_name(NULL)    == 0);

    /* 0 resolves to full line, so it NAMES full64 — the CSV column for a
     * default config must not be blank. */
    CHECK(tgen_wstrb_name(0) != NULL && !strcmp(tgen_wstrb_name(0), "full64"));
    /* A strobe outside the six has no name; the CLIs print it as hex. */
    CHECK(tgen_wstrb_name(0x00000000000000F0ULL) == NULL);
}

int main(void)
{
    case_constants();
    case_pack_hint();
    case_rate();
    case_pressure_validate();
    case_bstat_identities();
    case_bstat_p0_engaged();
    case_bstat_index();
    case_bstat_sample_guard();
    case_walk_constants();
    case_walk_pack_ctrl();
    case_walk_unpack_id();
    case_walk_unpack_status();
    case_walk_validate();
    case_pw_constants();
    case_pw_resolve();
    case_pw_names();

    if (fails) {
        printf("tgen_abi_test: %d FAIL of %d checks\n", fails, checks);
        return 1;
    }
    printf("tgen_abi_test: ALL PASS (%d checks)\n", checks);
    return 0;
}
