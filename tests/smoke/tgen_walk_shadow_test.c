/**
 * File: tests/smoke/tgen_walk_shadow_test.c
 * Description:
 *   M2 of the TGEN walker: the eight-rung shadow ladder of
 *   doc/specs/2026-08-22-device-cha-set-walker-test-ds.zh.md §4.3.  Rungs 0-5
 *   and 7 issue NO AXI request (the walker's shadow modes clamp every valid to
 *   0); only rung 6 reads 64 lines of one host page.  Needs no address map:
 *   the vectors are the two demonstration families of test-ds §2, and a
 *   shadow run never puts an address on the wire.
 *
 *   Run:  sudo bin/tgen_walk_shadow_test [--bdf B] [--node N] | tee log/smoke/tgen_walk_shadow_$(date +%Y%m%d_%H%M%S).txt
 */
#include <errno.h>
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "bandwidth/bw_alloc.h"
#include "device/avmm.h"
#include "device/hdm_discover.h"
#include "device/traffic_generator.h"
#include "platform/plat_cli.h"
#include "platform/plat_walk.h"
#include "tgen_smoke_common.h"

/* ---- the two demonstration families (test-ds §2) ---------------------- */
static void fam_a(plat_walk_t *w, int m)
{
    memset(w, 0, sizeof *w);
    w->base = 0x180000000ULL; w->m = w->m_full = m;
    for (int j = 0; j < m; j++) w->basis[j] = 1ULL << (17 + j);
}
static void fam_b(plat_walk_t *w)
{
    static const uint64_t K[9] = {0x00260000,0x004A0000,0x00800000,0x01120000,
                                  0x020C0000,0x041E0000,0x08140000,0x10180000,
                                  0x20020000};
    memset(w, 0, sizeof *w);
    w->base = 0x1800C00C0ULL; w->m = w->m_full = 9;
    memcpy(w->basis, K, sizeof K);
}
static void cfg_of(tgen_config_t *c, const plat_walk_t *w, tgen_walk_mode_t mode,
                   int gray, uint32_t times)
{
    memset(c, 0, sizeof *c);
    c->address = w->base; c->stride = 64; c->times = times;
    c->cache_hint = TGEN_HINT_RD_NC; c->is_write = 0;
    c->walk.en = 1; c->walk.gray = gray; c->walk.mode = mode; c->walk.m = w->m;
    c->walk.base = w->base;
    memcpy(c->walk.basis, w->basis, sizeof c->walk.basis);
}
static int rd(tgen_handle_t *h, uint32_t off, uint64_t *v)
{ return avmm_mem_read64(&h->mem, off, v); }
static int wr(tgen_handle_t *h, uint32_t off, uint64_t v)
{ return avmm_mem_write64(&h->mem, off, v); }

/* Snapshot the 18 registers of bank @p so a refused launch can be shown to
 * have left the device untouched. */
static void bank_snap(tgen_handle_t *h, int p, uint64_t out[18])
{
    rd(h, TGEN_WALK_BASE_REG(p), &out[0]);
    for (int j = 0; j < 16; j++) rd(h, TGEN_WALK_BASIS_REG(p, j), &out[1 + j]);
    rd(h, TGEN_WALK_CTRL_REG(p), &out[17]);
}

/* rung 5b: bypass the driver and launch through the raw registers, so the
 * RTL's own guard is the thing being tested (the host guard would refuse
 * first, test-ds §4.6).  Returns the completion status, or -1 on I/O error. */
static int raw_launch(tgen_handle_t *h, uint64_t ctrl, uint64_t hint,
                      uint64_t mode, uint64_t pops, const plat_walk_t *w)
{
    uint64_t done = 0, ready = 0;
    if (wr(h, TGEN_ADDRESS_REG, w->base) || wr(h, TGEN_TIMES_REG, 8) ||
        wr(h, TGEN_STRIDE_REG, 64) || wr(h, TGEN_CACHE_HINT_REG, hint) ||
        wr(h, TGEN_MODE_REG, mode) || wr(h, TGEN_PRESSURE_OPS_REG, pops) ||
        wr(h, TGEN_WALK_BASE_REG(1), w->base))
        return -1;
    for (int j = 0; j < 16; j++)
        if (wr(h, TGEN_WALK_BASIS_REG(1, j), j < w->m ? w->basis[j] : 0)) return -1;
    if (wr(h, TGEN_WALK_CTRL_REG(1), ctrl)) return -1;
    if (wr(h, TGEN_DATA_FRAME_VALID, 1)) return -1;
    for (int i = 0; i < 1000; i++) {               /* 100 ms */
        if (rd(h, TGEN_LAST_TASK_DONE, &done)) return -1;
        if (done & 0x7u) break;
        usleep(100);
    }
    tgen_batch_result_t res;
    (void)tgen_wait_batch(h, &res);                 /* ACK; -1 is expected for REFUSED */
    if (rd(h, TGEN_DEVICE_READY, &ready)) return -1;
    if (!(ready & 1ull)) FAILF("DEVICE_READY = 0 after a refused launch");
    return (int)res.p1.status;
}

int main(int argc, char **argv)
{
    const char *bdf = "0000:bd:00.1";
    int node = 1;
    const plat_opt_t opts[] = {
        { "bdf",  PLAT_OPT_STR, &bdf,  "PCI BDF of the CXL device (default 0000:bd:00.1)" },
        { "node", PLAT_OPT_INT, &node, "DRAM node for rung 6's one page (default 1)" },
        { NULL, 0, NULL, NULL }
    };
    if (plat_cli_parse(argc, argv, opts, "tgen_walk_shadow_test",
                       "M2: the walker's eight-rung shadow ladder") != 0) return 2;

    tgen_handle_t h; memset(&h, 0, sizeof h);
    if (tgen_open(&h, bdf) != 0) { FAILF("tgen_open(%s)", bdf); return verdict(); }
    (void)avmm_check_version(bdf);                  /* prints bitstream TIMESTAMP */
    uint64_t ts = 0; rd(&h, TIMESTAMP_OFFSET, &ts);

    /* ---- header (test-ds §7.2) ----------------------------------------- */
    printf("tgen_walk_shadow_test  M2\n");
    printf("bitstream TIMESTAMP : 0x%016" PRIx64 "\n", ts);
    printf("BDF                 : %s\n", bdf);
    { FILE *p = popen("git rev-parse --short HEAD 2>/dev/null", "r"); char s[64] = "?";
      if (p) { if (!fgets(s, sizeof s, p)) s[0] = '?'; pclose(p); } printf("git sha             : %s", s); if (!strchr(s, '\n')) printf("\n"); }
    printf("family A            : base 0x180000000, K_j = 1 << (17+j)\n");
    printf("family B            : base 0x1800C00C0, K = 00260000 004A0000 00800000 01120000 020C0000 041E0000 08140000 10180000 20020000\n");
    printf("blind spots (test-ds §10):\n"
           "  1. shadow proves the SEQUENCE, not the landing CHA/set (that is M3's witness, and it sees CHA only)\n"
           "  2. the solver is not exercised here (families are hand-filled constants)\n"
           "  3. ISSUE mode is not covered at all (rate, pacing, wrap, two-port coset)\n"
           "  4. ACC on a TIMES = 2^m cell with m >= 8 is identically 0: acc == 0 there is NOT a pass\n"
           "  5. write hints are untested\n"
           "  6. 'device and host hash to the same slice' is an assumption M3's G0 must cash\n");

    int fb; uint64_t v = 0;
    tgen_walk_disarm(&h); tgen_set_mode(&h, 0);

    /* ---- rung 0: identity ---------------------------------------------- */
    fb = g_fails;
    {
        uint64_t id0 = 0, id1 = 0; int ver = 0, nb = 0, klo = 0, khi = 0;
        if (tgen_walk_probe(&h, &id0) != 0)
            FAILF("TGEN_WALK_ID(0) = 0x%016" PRIx64 " -- no walker in this bitstream, OR the BAR is not enabled "
                  "(all-ones reads unpack as 'no magic'): check `setpci -s %s COMMAND`", id0, bdf);
        rd(&h, TGEN_WALK_ID_REG(1), &id1);
        if (id1 != id0) FAILF("bank 1 ID 0x%016" PRIx64 " != bank 0 ID 0x%016" PRIx64, id1, id0);
        if (tgen_walk_unpack_id(id0, &ver, &nb, &klo, &khi) == 0 &&
            !(ver == 1 && nb == 16 && klo == 6 && khi == 51 && ((id0 >> 48) & 0xFF) == 24))
            FAILF("ID unpacks to version %d nbasis %d klo %d khi %d cnt_w %d, expected 1/16/6/51/24",
                  ver, nb, klo, khi, (int)((id0 >> 48) & 0xFF));
        printf("TGEN_WALK_ID        : 0x%016" PRIx64 " (version %d nbasis %d klo %d khi %d)\n", id0, ver, nb, klo, khi);
    }
    if (!rung("0 identity", fb)) goto out;

    /* ---- rung 1: register shape (RAZ/WI), raw writes, bank 1 ----------- */
    fb = g_fails;
    {
        const uint32_t regs[2] = { TGEN_WALK_BASIS_REG(1, 0), TGEN_WALK_BASIS_REG(1, 15) };
        for (int i = 0; i < 2; i++) {
            wr(&h, regs[i], ~0ULL); rd(&h, regs[i], &v);
            if (v != TGEN_WALK_BASIS_MASK)
                FAILF("BASIS_%d <- ~0 reads 0x%016" PRIx64 ", expected 0x%016" PRIx64, i ? 15 : 0, v, (uint64_t)TGEN_WALK_BASIS_MASK);
            wr(&h, regs[i], 0);
        }
        wr(&h, TGEN_WALK_BASE_REG(1), ~0ULL); rd(&h, TGEN_WALK_BASE_REG(1), &v);
        if (v != ~0ULL) FAILF("BASE <- ~0 reads 0x%016" PRIx64 ", expected all ones (plain RW)", v);
        wr(&h, TGEN_WALK_BASE_REG(1), 0);
        wr(&h, TGEN_WALK_CTRL_REG(1), ~0ULL); rd(&h, TGEN_WALK_CTRL_REG(1), &v);
        if (v != 0x1FFULL) FAILF("CTRL <- ~0 reads 0x%" PRIx64 ", expected 0x1FF", v);
        wr(&h, TGEN_WALK_CTRL_REG(1), 0);
        wr(&h, TGEN_WALK_STEP_REG(1), 1); rd(&h, TGEN_WALK_STEP_REG(1), &v);
        if (v != 0) FAILF("STEP reads back 0x%" PRIx64 ", expected 0 (write-only pulse)", v);
    }
    if (!rung("1 register shape", fb)) goto out;

    /* ---- rung 2: bank write-back through the driver --------------------- */
    fb = g_fails;
    {
        plat_walk_t w; tgen_config_t c; tgen_status_t st;
        fam_a(&w, 9); cfg_of(&c, &w, TGEN_WALK_SHADOW_FREE, 0, 8);
        if (tgen_run(&h, &c, &st) != 0 || st != TGEN_STATUS_SUCCESS)
            FAILF("family A m=9 SHADOW_FREE x8: tgen_run rc/status %s", tgen_status_str(st));
        uint64_t b[18]; bank_snap(&h, 1, b);
        if (b[0] != w.base) FAILF("BASE reads 0x%" PRIx64 " != 0x%" PRIx64, b[0], w.base);
        for (int j = 0; j < 16; j++) {
            uint64_t want = j < 9 ? w.basis[j] : 0;
            if (b[1 + j] != want) FAILF("BASIS_%d reads 0x%" PRIx64 " != 0x%" PRIx64, j, b[1 + j], want);
        }
        if (b[17] != tgen_walk_pack_ctrl(&c.walk))
            FAILF("CTRL reads 0x%" PRIx64 " != packed 0x%" PRIx64, b[17], tgen_walk_pack_ctrl(&c.walk));
        /* reverse: a mask with a bit inside [5:0] is refused BEFORE any MMIO */
        tgen_config_t bad = c; bad.walk.basis[3] |= 1ULL << 5;
        uint64_t before[18], after[18]; bank_snap(&h, 1, before);
        errno = 0;
        if (tgen_run(&h, &bad, &st) != -1 || errno != EINVAL)
            FAILF("basis[3] with bit 5: expected -1/EINVAL, got rc != -1 or errno %d", errno);
        bank_snap(&h, 1, after);
        if (memcmp(before, after, sizeof before)) FAILF("a refused config changed the bank");
    }
    if (!rung("2 bank write-back", fb)) goto out;

    /* ---- rung 3: SHADOW_FREE matrix (test-ds §4.4) ---------------------- */
    fb = g_fails;
    {
        struct { int fam, m; } rows[] = { {0,0}, {0,1}, {0,9}, {0,16}, {1,9} };
        for (size_t r = 0; r < sizeof rows / sizeof rows[0]; r++)
        for (int gray = 0; gray <= 1; gray++)
        for (int minus = 0; minus <= 1; minus++) {
            plat_walk_t w; if (rows[r].fam) fam_b(&w); else fam_a(&w, rows[r].m);
            uint32_t full = 1u << w.m;
            uint32_t times = w.m == 0 ? 8u : (minus ? full - 1 : full);
            if (w.m == 0 && minus) continue;
            tgen_config_t c; tgen_status_t st; tgen_walk_rb_t rb;
            cfg_of(&c, &w, TGEN_WALK_SHADOW_FREE, gray, times);
            if (tgen_run(&h, &c, &st) != 0 || st != TGEN_STATUS_SUCCESS) {
                FAILF("fam %c m=%d gray=%d TIMES=%u: %s", rows[r].fam ? 'B' : 'A', w.m, gray, times, tgen_status_str(st));
                continue;
            }
            tgen_walk_readback(&h, 1, &rb);
            uint64_t gacc = plat_walk_acc(&w, times, gray);
            uint64_t gadr = plat_walk_addr(&w, times - 1, gray);
            if (rb.cnt != times) FAILF("fam %c m=%d gray=%d TIMES=%u: cnt %u", rows[r].fam ? 'B' : 'A', w.m, gray, times, rb.cnt);
            if (rb.acc != gacc)  FAILF("... acc 0x%016" PRIx64 " != golden 0x%016" PRIx64 " (xor 0x%016" PRIx64 ")", rb.acc, gacc, rb.acc ^ gacc);
            if (rb.addr_rb != gadr) FAILF("... addr_rb 0x%" PRIx64 " != golden 0x%" PRIx64 " (xor 0x%" PRIx64 ")", rb.addr_rb, gadr, rb.addr_rb ^ gadr);
            if (!(rb.en == 1 && rb.gray == gray && rb.m == w.m && rb.mode == TGEN_WALK_SHADOW_FREE))
                FAILF("... latched CTRL en=%d gray=%d m=%d mode=%d", rb.en, rb.gray, rb.m, rb.mode);
            printf("  fam %c m=%2d gray=%d TIMES=%6u cnt=%6u acc=%016" PRIx64 "%s\n",
                   rows[r].fam ? 'B' : 'A', w.m, gray, times, rb.cnt, rb.acc,
                   (times % 128 == 0 && w.m >= 8) ? "  [acc==0 is DEGENERATE here, not a pass: test-ds §5.3]" : "");
        }
    }
    if (!rung("3 SHADOW_FREE", fb)) goto out;

    /* ---- rung 4: SHADOW_STEP, 32 steps, then a pulse that must not move -- */
    fb = g_fails;
    for (int fam = 0; fam <= 1; fam++)
    for (int gray = 0; gray <= 1; gray++) {
        plat_walk_t w; if (fam) fam_b(&w); else fam_a(&w, 9);
        tgen_config_t c; tgen_batch_result_t res; tgen_walk_rb_t rb;
        cfg_of(&c, &w, TGEN_WALK_SHADOW_STEP, gray, 32);
        if (tgen_reset(&h) || tgen_check_ready(&h)) { FAILF("reset before STEP"); break; }
        if (tgen_dual_launch(&h, &c, NULL, 0) != 0) { FAILF("dual_launch"); break; }
        for (uint32_t k = 0; k < 32; k++) {
            uint64_t a = 0, g = plat_walk_addr(&w, k, gray);
            if (tgen_walk_step(&h, 1, k + 1, &a, 1000) != 0) { FAILF("fam %c gray=%d step %u timed out", fam ? 'B' : 'A', gray, k); break; }
            if (a != g) { FAILF("fam %c gray=%d step %u: 0x%" PRIx64 " != 0x%" PRIx64 " (xor 0x%" PRIx64 " names the wrong K_j)", fam ? 'B' : 'A', gray, k, a, g, a ^ g); break; }
        }
        (void)tgen_wait_batch(&h, &res);
        if (res.p1.status != TGEN_STATUS_SUCCESS || res.p1.req_counter != 32)
            FAILF("STEP task ended %s req_counter %u", tgen_status_str(res.p1.status), res.p1.req_counter);
        wr(&h, TGEN_WALK_STEP_REG(1), 1); usleep(1000);
        tgen_walk_readback(&h, 1, &rb);
        if (rb.cnt != 32) FAILF("a STEP after completion moved cnt to %u (STEP must be a pulse, not a queue)", rb.cnt);
    }
    if (!rung("4 SHADOW_STEP", fb)) goto out;

    /* ---- rung 5a: the host guard (no MMIO) ------------------------------ */
    fb = g_fails;
    {
        plat_walk_t w; fam_a(&w, 9);
        for (int row = 0; row < 5; row++) {
            tgen_config_t c; char why[160] = ""; tgen_status_t st; uint32_t mode = 0;
            cfg_of(&c, &w, TGEN_WALK_SHADOW_FREE, 0, 8);
            switch (row) {
            case 0: c.walk.m = 17; break;
            case 1: c.walk.mode = TGEN_WALK_MODE_RSVD; break;
            case 2: c.do_followup_rd = 1; c.is_write = 1; c.times = 1; break;
            case 3: mode = TGEN_MODE_PRESSURE; c.pressure_ops = 0; break;
            case 4: mode = TGEN_MODE_FENCE_WRITES; break;
            }
            if (tgen_walk_validate(&c, mode, why, sizeof why) == 0 || !why[0])
                FAILF("5a row %d: host guard accepted it (why='%s')", row, why);
            uint64_t before[18], after[18]; bank_snap(&h, 1, before);
            tgen_set_mode(&h, mode); errno = 0;
            if (tgen_run(&h, &c, &st) != -1 || errno != EINVAL)
                FAILF("5a row %d: tgen_run did not return -1/EINVAL (errno %d)", row, errno);
            bank_snap(&h, 1, after);
            if (memcmp(before, after, sizeof before)) FAILF("5a row %d: bank changed", row);
            tgen_set_mode(&h, 0);
            printf("  5a row %d refused by host: %s\n", row, why);
        }
    }
    if (!rung("5a host guard", fb)) goto out;

    /* ---- rung 5b: the RTL guard, driver bypassed ------------------------ */
    fb = g_fails;
    {
        plat_walk_t w; fam_a(&w, 9);
        const uint64_t en = TGEN_WALK_CTRL_EN_BIT, sh = (uint64_t)TGEN_WALK_SHADOW_FREE << TGEN_WALK_CTRL_MODE_SHIFT;
        struct { const char *name; uint64_t ctrl, hint, mode, pops; } rows[5] = {
            { "m = 17",                       en | (17ull << TGEN_WALK_CTRL_M_SHIFT), 0, 0, 0 },
            { "run_mode = 3",                 en | (3ull << TGEN_WALK_CTRL_MODE_SHIFT) | (9ull << TGEN_WALK_CTRL_M_SHIFT), 0, 0, 0 },
            { "cache_hint[5] follow-up",      en | (9ull << TGEN_WALK_CTRL_M_SHIFT), TGEN_HINT_WRITE_BIT | TGEN_HINT_FOLLOWUP_RD_BIT, 0, 0 },
            { "shadow + MODE[3] + OPS = 0",   en | sh | (9ull << TGEN_WALK_CTRL_M_SHIFT), 0, TGEN_MODE_PRESSURE, 0 },
            { "shadow + MODE[1] fence",       en | sh | (9ull << TGEN_WALK_CTRL_M_SHIFT), 0, TGEN_MODE_FENCE_WRITES, 0 },
        };
        for (int i = 0; i < 5; i++) {
            int st = raw_launch(&h, rows[i].ctrl, rows[i].hint, rows[i].mode, rows[i].pops, &w);
            printf("  5b %-28s -> %s\n", rows[i].name, st < 0 ? "I/O error" : tgen_status_str((tgen_status_t)st));
            if (st != (int)TGEN_STATUS_REFUSED) {
                FAILF("5b '%s': not REFUSED -- STOPPING THE LADDER (test-ds §9.5)", rows[i].name);
                tgen_cmd(&h, TGEN_CMD_STOP_BOTH); (void)tgen_wait_batch(&h, NULL);
                tgen_pressure_disarm(&h);
                break;
            }
        }
        wr(&h, TGEN_MODE_REG, 0); wr(&h, TGEN_PRESSURE_OPS_REG, 0); tgen_walk_disarm(&h);
    }
    if (!rung("5b RTL guard", fb)) goto out;

    /* ---- rung 6: legacy zero-regression (the ONLY rung that issues AXI) -- */
    fb = g_fails;
    {
        int hdm_node = -1;
        if (hdm_discover(&hdm_node) != 0) { FAILF("hdm_discover failed; cannot prove node %d is host-attached", node); goto r6_done; }
        if (node == hdm_node) { FAILF("--node %d IS the HDM node", node); goto r6_done; }
        bw_buf_t *b = bw_alloc(4096, node, BW_HP_4K);
        if (!b) { FAILF("bw_alloc(4 KiB, node %d)", node); goto r6_done; }
        if (bw_buf_pa_within_node(b, hdm_node) != 0) { FAILF("the page is inside (or cannot be proven outside) the HDM window"); bw_free(b); goto r6_done; }
        uint64_t pa = b->chunks[0].phys; tgen_status_t st; tgen_walk_rb_t rb; uint64_t c1 = 1, c0 = 1;
        if (tgen_run_read(&h, pa, 64, 64, TGEN_HINT_RD_NC, 0, &st) != 0 || st != TGEN_STATUS_SUCCESS)
            FAILF("legacy stride read x64: %s", tgen_status_str(st));
        rd(&h, TGEN_WALK_CTRL_REG(1), &c1); rd(&h, TGEN_WALK_CTRL_REG(0), &c0);
        if (c1 || c0) FAILF("after a walk.en = 0 task CTRL reads 0x%" PRIx64 "/0x%" PRIx64 ", expected 0/0", c1, c0);
        tgen_walk_readback(&h, 1, &rb);
        if (!(rb.en == 0 && rb.cnt == 64)) FAILF("STATUS en=%d cnt=%u, expected en=0 cnt=64 (the trio counts every consumed address)", rb.en, rb.cnt);
        bw_free(b);
    }
r6_done:
    if (!rung("6 legacy zero-regression", fb)) goto out;

    /* ---- rung 7: hand the device back ----------------------------------- */
    fb = g_fails;
    if (tgen_walk_disarm(&h) != 0) FAILF("tgen_walk_disarm");
    if (tgen_smoke_recover(&h, "rung7", 0) != 0) FAILF("tgen_smoke_recover");
    rung("7 handback", fb);
    printf("NEXT: run `sudo bin/tgen_test %s` by hand and confirm it passes on a clean generator.\n", bdf);

out:
    tgen_walk_disarm(&h);
    tgen_close(&h);
    return verdict();
}
