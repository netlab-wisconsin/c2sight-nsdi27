/**
 * File: tests/unit/trace_decode_test.c
 * Author: Peichen Guo
 * Email: pguo36@wisc.edu
 * Date: 2026-06-26
 * Description:
 *   Pure unit test (no hardware, no root) that pins the exact bit layout of
 *   the unified-trace HDM and TGEN decoders against the FPGA packed structs
 *   (hdm_monitor_pkg.sv / traffic_generator_pkg.sv). If the RTL packing and
 *   these host decoders ever drift, this test fails at build/CI time instead
 *   of silently misreading every beat on hardware.
 *
 *   Spec: doc/specs/done/2026-06-26-unified-event-trace-host.md
 *   Build/run: make trace_decode_test && ./bin/trace_decode_test  -> ALL PASS
 */
#include <stdio.h>
#include <stdint.h>
#include <stdlib.h>

#include "device/hdm_monitor.h"
#include "device/traffic_generator.h"
#include "device/clst_trace.h"

static int fails = 0;
#define CHECK(c) do { if (!(c)) { printf("FAIL: %s\n", #c); fails++; } } while (0)

int main(void)
{
    /* ---- HDM beat ----
     * DATA_LO = {wpartial[62], resp[61:60], id[59:48], addr[47:2], phase[1:0]}.
     * phase=AW(2), addr=0x48D001 (PA 0x1234_0040 >> 6), id=0x7, resp=0,
     * wpartial=1; DATA_HI = {ts[47:0], 16'h0}. */
    uint64_t h_lo = (uint64_t)HDM_PH_AW
                  | ((uint64_t)0x48D001ULL << 2)
                  | ((uint64_t)0x7ULL      << 48)
                  | ((uint64_t)0x0ULL      << 60)
                  | ((uint64_t)0x1ULL      << 62);
    /* ts value sets bit 47 so a too-narrow ts mask would fail this check. */
    uint64_t h_hi = ((uint64_t)0xABCDEF123456ULL << 16);
    hdm_evt_t h;
    hdm_decode(h_lo, h_hi, &h);
    CHECK(h.phase    == HDM_PH_AW);
    CHECK(h.addr     == 0x48D001ULL);
    CHECK(h.id       == 0x7);
    CHECK(h.resp     == 0);
    CHECK(h.wpartial == 1);
    CHECK(h.ts       == 0xABCDEF123456ULL);

    /* ---- TGEN trace beat ----
     * V[67:0] = {kind[67], dir[66], cache_hint[65:62], target_hdm[61],
     *            d2h_bypass[60], op_id[59:48], addr[47:2], resp[1:0]};
     * DATA_LO = V[63:0], DATA_HI = {ts[47:0], V[67:64]}.
     * kind=DONE(1), dir=read(0), hint=0x1, target=1, bypass=0, op_id=0x12,
     * addr=0x48D001, resp=0. */
    unsigned __int128 V = 0;
    V |= (unsigned __int128)0x0;                  /* resp[1:0]      */
    V |= (unsigned __int128)0x48D001ULL << 2;     /* addr[47:2]     */
    V |= (unsigned __int128)0x12ULL     << 48;    /* op_id[59:48]   */
    V |= (unsigned __int128)0           << 60;    /* d2h_bypass[60] */
    V |= (unsigned __int128)1           << 61;    /* target_hdm[61] */
    V |= (unsigned __int128)0x1ULL      << 62;    /* cache_hint[65:62] */
    V |= (unsigned __int128)0           << 66;    /* dir[66]        */
    V |= (unsigned __int128)1           << 67;    /* kind[67]=DONE  */
    uint64_t t_lo = (uint64_t)V;
    /* ts value sets bit 47 so a too-narrow ts mask would fail this check. */
    uint64_t t_hi = ((uint64_t)(V >> 64) & 0xFFFFu)
                  | ((uint64_t)0x9ABCDEF12345ULL << 16);
    tgen_evt_t t;
    tgen_trace_decode(t_lo, t_hi, &t);
    CHECK(t.kind       == 1);
    CHECK(t.dir        == 0);
    CHECK(t.cache_hint == 0x1);
    CHECK(t.target_hdm == 1);
    CHECK(t.d2h_bypass == 0);
    CHECK(t.op_id      == 0x12);
    CHECK(t.addr       == 0x48D001ULL);
    CHECK(t.resp       == 0);
    CHECK(t.ts         == 0x9ABCDEF12345ULL);

    /* ---- unified merge order: (ts, source, seq) ---- */
    trace_evt_t e[3] = {
        { .ts = 100, .source = TRC_HDM,  .seq = 0 },
        { .ts = 50,  .source = TRC_TGEN, .seq = 0 },
        { .ts = 100, .source = TRC_CLST, .seq = 0 },
    };
    qsort(e, 3, sizeof e[0], trace_evt_cmp);
    CHECK(e[0].ts == 50);                                /* earliest ts first        */
    CHECK(e[1].ts == 100 && e[1].source == TRC_CLST);    /* tie -> source order       */
    CHECK(e[2].source == TRC_HDM);

    /* seq breaks ties at equal (ts, source) */
    trace_evt_t s[2] = {
        { .ts = 200, .source = TRC_CLST, .seq = 5 },
        { .ts = 200, .source = TRC_CLST, .seq = 2 },
    };
    qsort(s, 2, sizeof s[0], trace_evt_cmp);
    CHECK(s[0].seq == 2 && s[1].seq == 5);

    if (fails) { printf("%d FAIL\n", fails); return 1; }
    printf("ALL PASS\n");
    return 0;
}
