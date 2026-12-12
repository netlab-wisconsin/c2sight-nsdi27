/**
 * File: tests/unit/hdm_drain_test.c
 * Author: Peichen Guo
 * Description:
 *   Pure unit test (no hardware, no root) for the two decision functions in
 *   src/device/hdm_drain.c — the PA -> HDM device-offset solver and the
 *   AR/R pairing that produces the media service time.
 *
 *   WHY THESE TWO ARE WORTH PINNING. Both stand between a raw beat capture
 *   and a published latency segment, and both fail QUIETLY on hardware if
 *   they are wrong: a delta that is a few lines off still programs a filter
 *   that mostly works, and a pairing that mismatches ids still returns
 *   plausible microsecond numbers. The rings carry no drop counter, so there
 *   is no second instrument on the machine to catch either one. The exact-fit
 *   rule and the unmatched accounting are the whole defence, and this is
 *   where they get checked.
 *
 *   Build/run: make hdm_drain_test && ./bin/hdm_drain_test  -> ALL PASS
 */
#include <stdio.h>
#include <stdint.h>
#include <string.h>

#include "device/hdm_drain.h"
#include "device/hdm_monitor.h"

static int fails = 0;
#define CHECK(c) do { if (!(c)) { printf("FAIL %s:%d: %s\n", \
                                        __FILE__, __LINE__, #c); fails++; } } while (0)

static unsigned n_ev;
static trace_evt_t evs[512];

static void ev_reset(void) { n_ev = 0; memset(evs, 0, sizeof(evs)); }

static void ev_hdm(uint8_t phase, uint64_t addr, uint16_t id, uint64_t ts)
{
    trace_evt_t *e = &evs[n_ev++];
    e->source = TRC_HDM;
    e->sub    = phase;
    e->addr   = addr;
    e->op_id  = id;
    e->ts     = ts;
}

static void ev_tgen(uint8_t kind, uint16_t id, uint64_t ts)
{
    trace_evt_t *e = &evs[n_ev++];
    e->source = TRC_TGEN;
    e->sub    = kind;
    e->op_id  = id;
    e->ts     = ts;
}

int main(void)
{
    /* ---- hdm_offset_delta: the clean solve --------------------------- */
    {
        /* A 16-line walk from PA line 0x1000, landing at device-offset line
         * 0x40 — so the answer is delta = 0x40 - 0x1000. Interleaved R beats
         * and a TGEN beat ride along to prove the filter ignores them. */
        ev_reset();
        for (unsigned i = 0; i < 16; i++) {
            ev_tgen(0, (uint16_t)i, 100 * i);
            ev_hdm(HDM_PH_AR, 0x40 + i, (uint16_t)i, 100 * i + 10);
            ev_hdm(HDM_PH_R,  0,        (uint16_t)i, 100 * i + 40);
        }
        long long delta = 0;
        unsigned nar = 0, stride = 0;
        CHECK(hdm_offset_delta(evs, n_ev, 0x1000, 16, &delta, &nar, &stride) == 0);
        CHECK(delta == (long long)0x40 - (long long)0x1000);
        CHECK(nar == 16);
        CHECK(stride == 1);
    }

    /* ---- hdm_offset_delta: a NEGATIVE delta is legal ------------------ */
    {
        ev_reset();
        for (unsigned i = 0; i < 8; i++)
            ev_hdm(HDM_PH_AR, 0x2000 + i, (uint16_t)i, i);
        long long delta = 0;
        CHECK(hdm_offset_delta(evs, n_ev, 0x9000, 8, &delta, NULL, NULL) == 0);
        CHECK(delta == (long long)0x2000 - (long long)0x9000);
    }

    /* ---- hdm_offset_delta: one dropped beat must REFUSE --------------- */
    {
        /* 16 lines walked, 15 captured. The span is still 16 wide, so a
         * naive min-based solve would return a delta that looks right and
         * quietly mis-sizes every filter window for the rest of the run.
         * The count test is what stops it. */
        ev_reset();
        for (unsigned i = 0; i < 16; i++) {
            if (i == 7) continue;                    /* ring dropped this one */
            ev_hdm(HDM_PH_AR, 0x40 + i, (uint16_t)i, i);
        }
        long long delta = 0;
        unsigned nar = 0, stride = 0;
        CHECK(hdm_offset_delta(evs, n_ev, 0x1000, 16, &delta, &nar, &stride) == -1);
        CHECK(nar == 15);
    }

    /* ---- hdm_offset_delta: a stale beat from an earlier cell REFUSES -- */
    {
        /* The right count, but one address far outside the run: the span
         * test catches what the count test cannot. */
        ev_reset();
        for (unsigned i = 0; i < 15; i++)
            ev_hdm(HDM_PH_AR, 0x40 + i, (uint16_t)i, i);
        ev_hdm(HDM_PH_AR, 0x9999, 0, 99);
        long long delta = 0;
        CHECK(hdm_offset_delta(evs, n_ev, 0x1000, 16, &delta, NULL, NULL) == -1);
    }

    /* ---- hdm_offset_delta: nothing captured --------------------------- */
    {
        ev_reset();
        long long delta = 0;
        unsigned nar = 7;
        CHECK(hdm_offset_delta(evs, 0, 0x1000, 16, &delta, &nar, NULL) == -1);
        CHECK(nar == 0);
    }

    /* ---- hdm_pair_ar_r: the clean pairing ----------------------------- */
    {
        ev_reset();
        ev_hdm(HDM_PH_AR, 0, 3, 1000);
        ev_hdm(HDM_PH_R,  0, 3, 1040);
        ev_hdm(HDM_PH_AR, 1, 3, 2000);   /* id REUSED, which is normal AXI */
        ev_hdm(HDM_PH_R,  0, 3, 2075);
        uint64_t out[8];
        unsigned unmatched = 99;
        CHECK(hdm_pair_ar_r(evs, n_ev, out, 8, &unmatched) == 2);
        CHECK(out[0] == 40);
        CHECK(out[1] == 75);
        CHECK(unmatched == 0);
    }

    /* ---- hdm_pair_ar_r: interleaved ids ------------------------------- */
    {
        ev_reset();
        ev_hdm(HDM_PH_AR, 0, 1, 100);
        ev_hdm(HDM_PH_AR, 0, 2, 110);
        ev_hdm(HDM_PH_R,  0, 2, 160);    /* id 2 completes first */
        ev_hdm(HDM_PH_R,  0, 1, 200);
        uint64_t out[8];
        unsigned unmatched = 99;
        CHECK(hdm_pair_ar_r(evs, n_ev, out, 8, &unmatched) == 2);
        CHECK(out[0] == 50);             /* id 2: 160-110, emitted first */
        CHECK(out[1] == 100);            /* id 1: 200-100 */
        CHECK(unmatched == 0);
    }

    /* ---- hdm_pair_ar_r: an AR left open at the window edge ------------ */
    {
        ev_reset();
        ev_hdm(HDM_PH_AR, 0, 5, 10);
        ev_hdm(HDM_PH_R,  0, 5, 60);
        ev_hdm(HDM_PH_AR, 1, 5, 90);     /* window ended before its R */
        uint64_t out[8];
        unsigned unmatched = 0;
        CHECK(hdm_pair_ar_r(evs, n_ev, out, 8, &unmatched) == 1);
        CHECK(out[0] == 50);
        CHECK(unmatched == 1);
    }

    /* ---- hdm_pair_ar_r: a dropped R shows up as unmatched ------------- */
    {
        /* Same id issued twice with no R between: the first op's R never
         * arrived. That is the drop signal, and it must not be silently
         * absorbed by re-using the slot. */
        ev_reset();
        ev_hdm(HDM_PH_AR, 0, 4, 10);
        ev_hdm(HDM_PH_AR, 1, 4, 20);
        ev_hdm(HDM_PH_R,  0, 4, 70);
        uint64_t out[8];
        unsigned unmatched = 0;
        CHECK(hdm_pair_ar_r(evs, n_ev, out, 8, &unmatched) == 1);
        CHECK(out[0] == 50);             /* the SECOND AR paired: 70-20 */
        CHECK(unmatched == 1);
    }

    /* ---- hdm_pair_ar_r: an R with no AR in the window is ignored ------ */
    {
        /* The window opened mid-op. That R belongs to an AR nobody saw, and
         * counting it as unmatched would make every clean capture look like
         * it dropped one. */
        ev_reset();
        ev_hdm(HDM_PH_R,  0, 9, 10);
        ev_hdm(HDM_PH_AR, 0, 9, 20);
        ev_hdm(HDM_PH_R,  0, 9, 80);
        uint64_t out[8];
        unsigned unmatched = 99;
        CHECK(hdm_pair_ar_r(evs, n_ev, out, 8, &unmatched) == 1);
        CHECK(out[0] == 60);
        CHECK(unmatched == 0);
    }

    /* ---- hdm_pair_ar_r: truncation is NOT a drop ---------------------- */
    {
        /* Three real pairs into a two-slot buffer. The third pair happened;
         * it just was not stored. Reporting it as unmatched would read as a
         * dropping ring and invalidate a cell that was fine. */
        ev_reset();
        for (unsigned i = 0; i < 3; i++) {
            ev_hdm(HDM_PH_AR, i, (uint16_t)i, 100 * i);
            ev_hdm(HDM_PH_R,  0, (uint16_t)i, 100 * i + 30);
        }
        uint64_t out[2];
        unsigned unmatched = 99;
        CHECK(hdm_pair_ar_r(evs, n_ev, out, 2, &unmatched) == 2);
        CHECK(unmatched == 0);
    }

    /* ---- hdm_pair_ar_r: writes and TGEN beats are not media ----------- */
    {
        ev_reset();
        ev_tgen(0, 1, 5);
        ev_hdm(HDM_PH_AW, 0, 1, 10);
        ev_hdm(HDM_PH_B,  0, 1, 40);
        ev_tgen(1, 1, 50);
        uint64_t out[8];
        unsigned unmatched = 99;
        CHECK(hdm_pair_ar_r(evs, n_ev, out, 8, &unmatched) == 0);
        CHECK(unmatched == 0);
    }


    /* ---- hdm_offset_delta: a 128 B media granule (stride 2) --------- */
    {
        /* THE CASE THAT FAILED ON HARDWARE 2026-08-19. A 512-line walk
         * produced 256 ARs at stride 2 — one media access per 128 B — and the
         * old stride-1 rule called that a dropping ring. The stride must be
         * measured, and a uniform progression must pass. */
        ev_reset();
        for (unsigned i = 0; i < 8; i++)
            ev_hdm(HDM_PH_AR, 0x40 + 2 * i, (uint16_t)i, i);
        long long delta = 0;
        unsigned nar = 0, stride = 0;
        CHECK(hdm_offset_delta(evs, n_ev, 0x1000, 16, &delta, &nar, &stride) == 0);
        CHECK(delta == (long long)0x40 - (long long)0x1000);
        CHECK(nar == 8);
        CHECK(stride == 2);
    }

    /* ---- hdm_offset_delta: a NON-uniform progression must REFUSE ----- */
    {
        /* Stride 2 everywhere except one 4-line jump: that is a dropped beat
         * inside a granule walk, and it must not be read as a wider granule. */
        ev_reset();
        uint64_t a[8] = {0x40, 0x42, 0x44, 0x48, 0x4a, 0x4c, 0x4e, 0x50};
        for (unsigned i = 0; i < 8; i++) ev_hdm(HDM_PH_AR, a[i], (uint16_t)i, i);
        long long delta = 0;
        unsigned stride = 0;
        CHECK(hdm_offset_delta(evs, n_ev, 0x1000, 16, &delta, NULL, &stride) == -1);
    }

    /* ---- hdm_offset_delta: right stride, wrong COUNT must REFUSE ----- */
    {
        /* Uniform stride 2 but only 4 of the 8 granules in a 16-line walk:
         * the ring dropped the tail. Uniformity alone is not enough. */
        ev_reset();
        for (unsigned i = 0; i < 4; i++)
            ev_hdm(HDM_PH_AR, 0x40 + 2 * i, (uint16_t)i, i);
        long long delta = 0;
        CHECK(hdm_offset_delta(evs, n_ev, 0x1000, 16, &delta, NULL, NULL) == -1);
    }

    printf(fails ? "hdm_drain_test: %d FAILED\n" : "hdm_drain_test: ALL PASS\n",
           fails);
    return fails ? 1 : 0;
}
