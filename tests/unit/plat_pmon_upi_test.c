/**
 * File: tests/unit/plat_pmon_upi_test.c
 * Author: Peichen Guo (harness scaffolded with Claude)
 * Description:
 *   The pure half of the UPI link-layer PMON entry (plat_upi_open), added for
 *   doc/specs/2026-08-28-osb-upi-bwlat-ds.zh.md Task 1.
 *
 *   WHAT IS ACTUALLY AT RISK HERE, and why it is a unit test rather than a
 *   hardware gate:
 *
 *     1. THE COMBINED-UMASK SPLIT. The PMU's `umask` format field is
 *        "config:8-15,32-55": the low byte lands at config[15:8] and anything
 *        above it at config[55:32]. TxL_FLITS.NON_DATA is 0x97 -- a value with
 *        bit 7 set -- so an implementation that sign-extended, shifted by the
 *        wrong amount, or packed the whole umask into one field would program
 *        a DIFFERENT event and still return a plausible number. There is no
 *        hardware check that can see that; the counter just counts something
 *        else.
 *     2. THE ENCODINGS THEMSELVES, pinned against the values read out of
 *        doc/manuals/uncore_performance_monitor_guide.pdf pp.194-208 on
 *        2026-08-28 (Table 2-215 event codes, Tables 2-224/2-230 flit unit
 *        masks). A typo here is invisible on the rig for the same reason.
 *     3. box count != socket. PLAT_UPI_BOXES is 3 LINKS per package, and the
 *        gate a caller writes ("all three boxes opened on both sockets")
 *        needs that number to mean links, not sockets.
 *
 *   No root, no perf_event_open, no counter: plat_upi_open() is never called.
 */
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "platform/plat_pmon_imc.h"

static int fails;

#define CHECK(cond, ...) do {                                              \
    if (!(cond)) { fails++; printf("FAIL %s:%d ", __FILE__, __LINE__);     \
                   printf(__VA_ARGS__); printf("\n"); }                    \
} while (0)

static uint64_t cfg(uint8_t ev, uint32_t um)
{
    plat_imc_evt_t e = { "t", ev, um };
    return plat_imc_pack_config(&e);
}

int main(void)
{
    /* ---- 1. the umask split ------------------------------------------- */
    CHECK(cfg(PLAT_UPI_EV_TXL_FLITS, PLAT_UPI_UM_FLITS_ALL_DATA) == 0x0f02ull,
          "TxL_FLITS.ALL_DATA config = 0x%llx",
          (unsigned long long)cfg(PLAT_UPI_EV_TXL_FLITS,
                                  PLAT_UPI_UM_FLITS_ALL_DATA));

    /* 0x97 has bit 7 set. It must land WHOLE in config[15:8] -- nothing may
     * spill into config[55:32] and nothing may be lost. */
    uint64_t nd = cfg(PLAT_UPI_EV_TXL_FLITS, PLAT_UPI_UM_FLITS_NON_DATA);
    CHECK(nd == 0x9702ull, "TxL_FLITS.NON_DATA config = 0x%llx",
          (unsigned long long)nd);
    CHECK(((nd >> 8) & 0xffull) == 0x97ull, "NON_DATA not in config[15:8]");
    CHECK((nd >> 32) == 0ull, "NON_DATA spilled into the ext umask field");

    /* An extended umask (>0xff) goes to config[55:32]; the iMC M2M pair is
     * the in-tree witness that the same packer serves both. */
    uint64_t ext = cfg(PLAT_M2M_EV_IMC_WRITES, PLAT_M2M_UM_IMC_WRITES_ALL);
    CHECK(((ext >> 8) & 0xffull) == 0x10ull, "M2M write low umask");
    CHECK(((ext >> 32) & 0xffffffull) == 0x18ull, "M2M write ext umask");
    CHECK((ext & 0xffull) == PLAT_M2M_EV_IMC_WRITES, "M2M write event code");

    CHECK(plat_imc_pack_config(NULL) == 0, "NULL event must pack to 0");

    /* ---- 2. the encodings, against the manual ------------------------- */
    CHECK(PLAT_UPI_EV_CLOCKTICKS      == 0x01, "CLOCKTICKS");
    CHECK(PLAT_UPI_EV_TXL_FLITS       == 0x02, "TxL_FLITS");
    CHECK(PLAT_UPI_EV_RXL_FLITS       == 0x03, "RxL_FLITS");
    CHECK(PLAT_UPI_UM_FLITS_ALL_DATA  == 0x0f, "ALL_DATA b00001111");
    CHECK(PLAT_UPI_UM_FLITS_NON_DATA  == 0x97, "NON_DATA b10010111");
    CHECK(PLAT_UPI_UM_FLITS_ALL_NULL  == 0x27, "ALL_NULL b00100111");
    CHECK(PLAT_UPI_UM_SLOTS           == 0x07, "SLOT0|SLOT1|SLOT2");
    CHECK(PLAT_UPI_EV_RXL_BUF_INSERTS == 0x30, "RxL_INSERTS");
    CHECK(PLAT_UPI_EV_RXL_BUF_OCC     == 0x32, "RxL_OCCUPANCY");
    CHECK(PLAT_UPI_EV_TXL_BUF_INSERTS == 0x40, "TxL_INSERTS");
    CHECK(PLAT_UPI_EV_TXL_BUF_OCC     == 0x42, "TxL_OCCUPANCY");
    CHECK(PLAT_UPI_EV_RXL0P_CYCLES    == 0x25, "RxL0P_POWER_CYCLES");
    CHECK(PLAT_UPI_EV_TXL0P_CYCLES    == 0x27, "TxL0P_POWER_CYCLES");

    /* The three flit views must be distinct programs, or a "direction" column
     * and a "non-data" column would be the same counter twice. */
    CHECK(cfg(PLAT_UPI_EV_TXL_FLITS, PLAT_UPI_UM_FLITS_ALL_DATA) !=
          cfg(PLAT_UPI_EV_TXL_FLITS, PLAT_UPI_UM_FLITS_NON_DATA), "data==nondata");
    CHECK(cfg(PLAT_UPI_EV_TXL_FLITS, PLAT_UPI_UM_FLITS_ALL_DATA) !=
          cfg(PLAT_UPI_EV_RXL_FLITS, PLAT_UPI_UM_FLITS_ALL_DATA), "Tx==Rx");

    /* ---- 3. shape ----------------------------------------------------- */
    CHECK(PLAT_UPI_BOXES == 3, "three UPI links per package");
    CHECK(PLAT_UPI_BOXES <= PLAT_IMC_MAX_BOX, "UPI boxes must fit the snapshot");
    CHECK(PLAT_IMC_SLOTS == 4, "four general counters per UPI box");

    /* ---- 4. NULL-safety of the getters a gate reads ------------------- */
    CHECK(plat_imc_nbox(NULL) == 0, "nbox(NULL)");
    CHECK(plat_imc_nevt(NULL) == 0, "nevt(NULL)");
    CHECK(plat_imc_socket(NULL) == -1, "socket(NULL)");
    CHECK(plat_imc_unavailable(NULL) == 0, "unavailable(NULL)");
    CHECK(plat_imc_ok(NULL, 0, 0) == 0, "ok(NULL) must be 'not available'");
    CHECK(plat_imc_box_id(NULL, 0) == -1, "box_id(NULL)");
    CHECK(plat_imc_enable(NULL, 1) == -1, "enable(NULL) must refuse");

    /* ---- 5. the pure delta/sum arithmetic a window uses --------------- */
    plat_imc_snap_t a, b;
    memset(&a, 0, sizeof a);
    memset(&b, 0, sizeof b);
    a.nbox = b.nbox = PLAT_UPI_BOXES;
    for (int x = 0; x < PLAT_UPI_BOXES; x++) {
        a.c[x][1] = 1000ull * (uint64_t)(x + 1);
        b.c[x][1] = a.c[x][1] + 7ull * (uint64_t)(x + 1);
    }
    plat_imc_delta_t d;
    plat_imc_delta(&a, &b, &d);
    CHECK(d.nbox == PLAT_UPI_BOXES, "delta keeps the box count");
    CHECK(plat_imc_sum(&d, 1) == 7 + 14 + 21, "sum over three links = %lld",
          (long long)plat_imc_sum(&d, 1));
    int64_t val = 0, runner = 0;
    CHECK(plat_imc_dominant(&d, 1, &val, &runner) == 2, "busiest link");
    CHECK(val == 21 && runner == 14, "link share val=%lld runner=%lld",
          (long long)val, (long long)runner);
    /* A per-link share is the gate that catches one link carrying everything
     * while the aggregate looks like uniform pressure. */
    double share = (double)val / (double)plat_imc_sum(&d, 1);
    CHECK(share > 0.49 && share < 0.51, "max link share %.3f", share);

    /* Swapped snapshots must clamp, not wrap: a negative "rate" would sail
     * through every tolerance as a very small number. */
    plat_imc_delta(&b, &a, &d);
    CHECK(plat_imc_sum(&d, 1) == 0, "swapped snapshots clamp to 0");

    if (fails) { printf("plat_pmon_upi_test: %d FAILED\n", fails); return 1; }
    printf("plat_pmon_upi_test: ok\n");
    return 0;
}
