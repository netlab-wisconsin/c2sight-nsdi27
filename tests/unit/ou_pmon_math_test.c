/**
 * File: tests/unit/ou_pmon_math_test.c
 * Author: Peichen Guo (harness scaffolded with Claude)
 * Description:
 *   The pure half of the three-domain window instrument (ds
 *   2026-08-28-osb-upi-bwlat §5.1/§5.2, plan Task 5).
 *
 *   WHAT IS AT RISK, AND WHY NONE OF IT SHOWS UP AS A CRASH:
 *
 *     THE DIRECTION MAPPING. `fwd` means the payload goes S1 -> S0, so the
 *     column must read S1's TxL_FLITS.ALL_DATA. Read S0's instead and nothing
 *     fails -- both links carry traffic both ways -- the `rev` column simply
 *     gets the `fwd` number and the experiment's direction conclusion
 *     inverts.
 *
 *     THE SLOT MEANINGS. Slot 1 is SNOOPS_SENT.LOCAL in pass O and
 *     OSB.OFF_PWRHEURISTIC in pass Q. A cross-pass comparison that indexes by
 *     number rather than by name compares two different events and gets a
 *     number for it.
 *
 *     THE DURATION NORMALISATION. The loaded window and its pressure-only
 *     brackets are separate accumulations of separate slice counts. Raw
 *     subtraction of two different durations is meaningless, so every window
 *     is turned into a RATE first -- and a net below the noise band stays
 *     NEGATIVE so the row can carry the fact that its subtraction was
 *     invalid.
 *
 *     THE LINK-SHARE DENOMINATOR. One saturated link inside a healthy-looking
 *     aggregate is a different machine from three evenly loaded ones, and a
 *     vector with a dead fd in it must return "unknown", not a share computed
 *     out of the surviving boxes.
 *
 *   No root, no perf fd, no MSR: ou_pmon_open() is never called.
 */
#include <math.h>
#include <stdio.h>
#include <string.h>

#include "../../src/experiments/osb_upi_bwlat/ou_pmon.h"

static int fails;

#define CHECK(cond, ...) do {                                              \
    if (!(cond)) { fails++; printf("FAIL %s:%d ", __FILE__, __LINE__);     \
                   printf(__VA_ARGS__); printf("\n"); }                    \
} while (0)

/* ---------------------------------------------------------- direction --- */
static void test_direction(void)
{
    /* THE WHOLE TABLE OF ds section 5.1, one CHECK per cell. `fwd` = S1
     * readers cold-loading S0 memory; `rev` = S0 readers cold-loading S1
     * memory. Request and returned data travel OPPOSITE ways, which is why
     * there are three helpers and not one. */
    CHECK(ou_dir_request_tx_sock(OU_PG_FWD) == 1,
          "fwd readers are on S1, so the request/header leaves S1");
    CHECK(ou_dir_data_tx_sock(OU_PG_FWD) == 0,
          "fwd reads S0 memory, so the 64 B response leaves S0 -- NOT S1. "
          "Reading S1's Tx here is the bug that inverts the direction result");
    CHECK(ou_dir_data_rx_sock(OU_PG_FWD) == 1,
          "fwd's returned data lands on S1, where the readers are");

    CHECK(ou_dir_request_tx_sock(OU_PG_REV) == 0,
          "rev readers are on S0, so the request/header leaves S0");
    CHECK(ou_dir_data_tx_sock(OU_PG_REV) == 1,
          "rev reads S1 memory, so the 64 B response leaves S1");
    CHECK(ou_dir_data_rx_sock(OU_PG_REV) == 0,
          "rev's returned data lands on S0");

    /* REQUEST AND DATA ARE OPPOSITE, in both directions. A helper that
     * returned the same socket for both would make the x axis the request
     * witness and nothing would fail. */
    for (int g = 0; g < OU_PG_N; g++) {
        CHECK(ou_dir_request_tx_sock(g) != ou_dir_data_tx_sock(g),
              "grp %d: request Tx and data Tx must be opposite sockets", g);
        CHECK(ou_dir_data_rx_sock(g) == ou_dir_request_tx_sock(g),
              "grp %d: the reader's socket both sends the request and "
              "receives the data", g);
    }
    CHECK(ou_dir_data_tx_sock(OU_PG_FWD) != ou_dir_data_tx_sock(OU_PG_REV),
          "the two directions must not read the same data-Tx socket");
    CHECK(ou_dir_request_tx_sock(OU_PG_FWD) != ou_dir_request_tx_sock(OU_PG_REV),
          "the two directions must not read the same request-Tx socket");

    CHECK(ou_dir_request_tx_sock(7) == -1 && ou_dir_request_tx_sock(-1) == -1,
          "request_tx range");
    CHECK(ou_dir_data_tx_sock(7) == -1 && ou_dir_data_tx_sock(-1) == -1,
          "data_tx range");
    CHECK(ou_dir_data_rx_sock(7) == -1 && ou_dir_data_rx_sock(-1) == -1,
          "data_rx range");
}

/* --------------------------------------------------------------- slots --- */
static void test_slots(void)
{
    /* pass O: the primary four */
    CHECK(ou_cha_slot(OU_PASS_O, OU_EV_OSB_LOCAL_READ) == 0, "O osb");
    CHECK(ou_cha_slot(OU_PASS_O, OU_EV_SNOOPS_LOCAL) == 1, "O snoops");
    CHECK(ou_cha_slot(OU_PASS_O, OU_EV_DIR_LOOKUP_SNP) == 2, "O dir");
    CHECK(ou_cha_slot(OU_PASS_O, OU_EV_HITME_HIT) == 3, "O hitme");
    /* pass Q does NOT carry them, and asking must return -1, not 0. */
    CHECK(ou_cha_slot(OU_PASS_Q, OU_EV_DIR_LOOKUP_SNP) == -1,
          "pass Q has no directory counter; asking must refuse, not give 0");
    CHECK(ou_cha_slot(OU_PASS_Q, OU_EV_HITME_HIT) == -1, "Q hitme absent");
    CHECK(ou_cha_slot(OU_PASS_Q, OU_EV_OSB_OFF_PWR) == 1, "Q off_pwr");

    /* PASS C CARRIES CHA X's INGRESS, and it is the ONLY pass that does.
     * ds section 4 Phase 0 item 3 requires the pressure-only window to leave
     * CHA X's TOR alone, and says in as many words that OSB.LOCAL_READ may
     * not stand in for it: in the `fwd` shape the pool is homed on S0, so the
     * OSB qualifier at X is quiet whether or not the pool was sieved. Without
     * this slot the oracle is simply uncheckable. */
    CHECK(ou_cha_slot(OU_PASS_C, OU_EV_TOR_IA) >= 0,
          "pass C must carry TOR_INSERTS.IA -- it is the only witness that "
          "the requester-side sieve worked");
    CHECK(ou_cha_slot(OU_PASS_O, OU_EV_TOR_IA) == -1 &&
          ou_cha_slot(OU_PASS_Q, OU_EV_TOR_IA) == -1,
          "only pass C spends a slot on the ingress witness");
    /* It cost pass C its SNOOPS_SENT.LOCAL slot -- pass O still has it -- so
     * pass C must NOT be asked for G_SNOOP. ou_pass_gates() has to derive
     * that from the slot table, not from a hand-maintained list. */
    CHECK(ou_cha_slot(OU_PASS_C, OU_EV_SNOOPS_LOCAL) == -1,
          "pass C traded SNOOPS_SENT.LOCAL for the ingress witness");
    CHECK(!(ou_pass_gates(OU_PASS_C) & OU_G_SNOOP),
          "pass C has no snoop counter, so G_SNOOP must not be required of it");
    CHECK(ou_pass_gates(OU_PASS_O) & OU_G_SNOOP, "pass O still judges G_SNOOP");
    /* C still re-checks the construction, which is its stated job. */
    CHECK(ou_cha_slot(OU_PASS_C, OU_EV_DIR_LOOKUP_SNP) >= 0 &&
          ou_cha_slot(OU_PASS_C, OU_EV_HITME_HIT) >= 0,
          "pass C must still re-measure the construction");

    /* THE CROSS-PASS ANCHOR: OSB.LOCAL_READ must be in BOTH O and Q, or
     * G_PASS_MATCH has nothing to compare. */
    CHECK(ou_cha_slot(OU_PASS_O, OU_EV_OSB_LOCAL_READ) >= 0 &&
          ou_cha_slot(OU_PASS_Q, OU_EV_OSB_LOCAL_READ) >= 0,
          "the cross-pass anchor is missing from a pass");

    /* Slot 1 means two different things in O and Q -- which is the whole
     * reason lookup is by NAME. */
    int no = 0, nq = 0;
    const plat_cha_evt_t *o = ou_cha_table(OU_PASS_O, &no);
    const plat_cha_evt_t *q = ou_cha_table(OU_PASS_Q, &nq);
    CHECK(no == OU_SLOTS && nq == OU_SLOTS, "four slots per pass");
    CHECK(strcmp(o[1].name, q[1].name) != 0,
          "slot 1 happens to agree; the by-name rule still stands");

    /* UPI slots */
    CHECK(ou_upi_slot(OU_PASS_O, OU_EV_TXL_ALL_DATA) == 1, "O txl data");
    CHECK(ou_upi_slot(OU_PASS_O, OU_EV_TXL_NON_DATA) == 2, "O txl nondata");
    CHECK(ou_upi_slot(OU_PASS_O, OU_EV_RXL_ALL_DATA) == -1,
          "pass O has no Rx view; that is what pass C is for");
    CHECK(ou_upi_slot(OU_PASS_C, OU_EV_RXL_ALL_DATA) == 1, "C rxl data");
    CHECK(ou_upi_slot(OU_PASS_Q, OU_EV_TXQ_OCC) == 1, "Q txq occ");
    CHECK(ou_upi_slot(OU_PASS_Q, OU_EV_TXL0P) == 2, "Q txl0p");
    /* CLOCKTICKS in every pass: every rate needs its own denominator. */
    for (int p = 0; p < OU_PASS_N; p++)
        CHECK(ou_upi_slot((ou_pass_t)p, OU_EV_UPI_CLOCKTICKS) == 0,
              "pass %d has no UPI clockticks", p);

    /* the encodings actually programmed */
    int n = 0;
    const plat_imc_evt_t *u = ou_upi_table(OU_PASS_O, &n);
    CHECK(u[1].event == PLAT_UPI_EV_TXL_FLITS &&
          u[1].umask == PLAT_UPI_UM_FLITS_ALL_DATA, "O slot 1 encoding");
    CHECK(u[2].umask == PLAT_UPI_UM_FLITS_NON_DATA, "O slot 2 encoding");
    u = ou_upi_table(OU_PASS_C, &n);
    /* RxL_INSERTS is PER SLOT (Table 2-225) where its Tx twin is not: with
     * umask 0 it counts nothing at all. */
    CHECK(u[3].event == PLAT_UPI_EV_RXL_BUF_INSERTS &&
          u[3].umask == PLAT_UPI_UM_SLOTS,
          "RxL_INSERTS must open all three slot bits");

    const plat_imc_evt_t *m = ou_imc_table(&n);
    CHECK(n == 2 && m[0].umask == PLAT_IMC_UM_CAS_RD &&
          m[1].umask == PLAT_IMC_UM_CAS_WR, "iMC CAS pair");

    CHECK(ou_cha_table(OU_PASS_N, &n) == NULL && n == 0, "bad pass -> NULL");
    CHECK(ou_cha_slot(OU_PASS_O, "no_such_event") == -1, "unknown name");
    CHECK(ou_cha_slot(OU_PASS_O, NULL) == -1, "NULL name");
}

/* ---------------------------------------------------------- link share --- */
static void test_link_share(void)
{
    ou_win_t w;
    memset(&w, 0, sizeof w);
    w.counted_ns = 1000000000ull;          /* 1 s */
    w.upi_nbox[1] = 3;
    w.upi_box[1][0][1] = 100.0;
    w.upi_box[1][1][1] = 100.0;
    w.upi_box[1][2][1] = 100.0;
    w.upi[1][1] = 300.0;
    CHECK(fabs(ou_upi_max_link_share(&w, 1, 1) - 1.0 / 3.0) < 1e-9,
          "even split share %.4f", ou_upi_max_link_share(&w, 1, 1));

    /* One saturated link. This is the shape the ds refuses to plot as an
     * aggregate. */
    w.upi_box[1][0][1] = 280.0;
    w.upi_box[1][1][1] = 10.0;
    w.upi_box[1][2][1] = 10.0;
    CHECK(fabs(ou_upi_max_link_share(&w, 1, 1) - 0.9333) < 1e-3,
          "saturated share %.4f", ou_upi_max_link_share(&w, 1, 1));

    /* No box, no traffic, out of range -> "unknown", never a number. */
    CHECK(ou_upi_max_link_share(&w, 0, 1) < 0.0, "socket with no boxes");
    memset(w.upi_box[1], 0, sizeof w.upi_box[1]);
    CHECK(ou_upi_max_link_share(&w, 1, 1) < 0.0, "zero traffic -> unknown");
    CHECK(ou_upi_max_link_share(&w, 5, 1) < 0.0, "bad socket");
    CHECK(ou_upi_max_link_share(NULL, 1, 1) < 0.0, "NULL");
}

/* ---------------------------------------------------------------- rates -- */
static void test_rates(void)
{
    ou_win_t w;
    memset(&w, 0, sizeof w);
    w.counted_ns = 2000000ull;             /* 2 ms */
    w.cha_all[0] = 4000.0;
    w.cha_x[0]   = 1000.0;
    w.upi[1][1]  = 8000.0;
    CHECK(fabs(ou_win_cha_rate(&w, 0, 0) - 2.0e6) < 1.0, "all-CHA rate %.1f",
          ou_win_cha_rate(&w, 0, 0));
    CHECK(fabs(ou_win_cha_rate(&w, 0, 1) - 0.5e6) < 1.0, "CHA X rate");
    CHECK(fabs(ou_win_upi_rate(&w, 1, 1) - 4.0e6) < 1.0, "UPI rate");

    /* A window that counted nothing has no rate. Returning 0 would read as
     * "the counter was quiet". */
    w.counted_ns = 0;
    CHECK(ou_win_cha_rate(&w, 0, 0) < 0.0, "no counted time -> unknown");
    CHECK(ou_win_upi_rate(&w, 1, 1) < 0.0, "no counted time -> unknown");
    CHECK(ou_win_cha_rate(NULL, 0, 0) < 0.0, "NULL");
    CHECK(ou_win_cha_rate(&w, 99, 0) < 0.0, "bad slot");
}

/* --------------------------------------------------- the net subtraction -- */
static void test_net(void)
{
    ou_win_t L, A, B;
    memset(&L, 0, sizeof L); memset(&A, 0, sizeof A); memset(&B, 0, sizeof B);

    /* DELIBERATELY DIFFERENT DURATIONS. The brackets accumulate their own
     * slice counts, so a raw subtraction would be meaningless; the rate
     * normalisation is what makes them comparable. */
    L.counted_ns = 20000000ull;   /* 20 ms */
    A.counted_ns = 10000000ull;   /* 10 ms */
    B.counted_ns = 30000000ull;   /* 30 ms */

    /* pressure ambient 1000/ms; probe adds 500/ms on top of it. */
    L.cha_all[0] = 1500.0 * 20; A.cha_all[0] = 1000.0 * 10; B.cha_all[0] = 1000.0 * 30;
    L.cha_x[0]   = 1200.0 * 20; A.cha_x[0]   =  200.0 * 10; B.cha_x[0]   =  200.0 * 30;

    double na[OU_SLOTS], nx[OU_SLOTS];
    int ok = 0;
    ou_win_net_probe(&L, &A, &B, 0.25, na, nx, &ok);
    CHECK(ok == 1, "a valid subtraction must be ok");
    CHECK(fabs(na[0] - 500.0 * 20) < 1.0,
          "net all = %.1f, want 10000 (500/ms over 20 ms)", na[0]);
    CHECK(fabs(nx[0] - 1000.0 * 20) < 1.0, "net x = %.1f, want 20000", nx[0]);

    /* THE PRESSURE-ONLY BRACKET LARGER THAN THE LOADED WINDOW: an invalid
     * subtraction. It must be REPORTED, and the negative value must survive
     * so the row can carry the evidence. */
    A.cha_all[0] = 4000.0 * 10; B.cha_all[0] = 4000.0 * 30;
    ou_win_net_probe(&L, &A, &B, 0.05, na, nx, &ok);
    CHECK(ok == 0, "a deeply negative net must set ok=0");
    CHECK(na[0] < 0.0, "the negative net was clamped away: %.1f", na[0]);

    /* No bracket at all: the loaded window stands alone -- which is exactly
     * an `off` cell, where there is no pressure to subtract. */
    memset(&L, 0, sizeof L);
    L.counted_ns = 20000000ull; L.cha_all[0] = 2000.0;
    ou_win_net_probe(&L, NULL, NULL, 0.25, na, nx, &ok);
    CHECK(ok == 1 && fabs(na[0] - 2000.0) < 1.0,
          "no bracket -> nothing subtracted, got %.1f", na[0]);

    ou_win_net_probe(NULL, &A, &B, 0.25, na, nx, &ok);
    CHECK(ok == 0, "NULL loaded window");
}

/* ------------------------------------------------------- pass coverage --- */
static void test_pass_gates(void)
{
    uint32_t o = ou_pass_gates(OU_PASS_O);
    uint32_t q = ou_pass_gates(OU_PASS_Q);
    uint32_t c = ou_pass_gates(OU_PASS_C);

    /* Pass O carries everything, so it judges everything. */
    CHECK(o == OU_G_ALL_MASK, "pass O should judge every gate (0x%x)", o);

    /* Pass Q has no DIR_LOOKUP, no HITME_HIT and no SNOOPS_SENT.LOCAL, so it
     * cannot judge the construction oracles -- and MUST NOT be asked to. A
     * rejection for a counter that was never programmed is noise in the one
     * column an operator reads to decide whether to keep running. */
    CHECK(!(q & OU_G_GDIR) && !(q & OU_G_HITME) && !(q & OU_G_SNOOP),
          "pass Q must not be asked for the construction oracles (0x%x)", q);
    /* Neither Q nor C carries TxL_FLITS.ALL_DATA -- Q spends its UPI slots on
     * the queue and power view, C on the Rx side -- so neither can say which
     * way the payload went. */
    CHECK(!(q & OU_G_PRESS_DIR), "pass Q has no direction counter (0x%x)", q);
    CHECK(!(c & OU_G_PRESS_DIR), "pass C has no direction counter (0x%x)", c);

    /* BUT G_RATE_MATCH SURVIVES EVERYWHERE. It falls back to the pressure
     * actor's completed ops, and a bracket that ran at a different rate from
     * its own loaded window invalidates the subtraction in every pass, not
     * only in the one that happens to carry a link counter. */
    CHECK(o & OU_G_RATE_MATCH && q & OU_G_RATE_MATCH && c & OU_G_RATE_MATCH,
          "the rate match must be judged in every pass");

    /* Pass C re-measures the CONSTRUCTION -- that is what lets its Tx/Rx
     * cross-check rest on the same probe behaviour -- but since 2026-08-29 it
     * spends its fourth CHA slot on TOR_INSERTS.IA, CHA X's ingress, rather
     * than on a second copy of SNOOPS_SENT.LOCAL that pass O already carries.
     *
     * So pass C keeps G_GDIR and G_HITME and LOSES G_SNOOP, and losing it is
     * the point: a gate a pass cannot measure must not be required of it. The
     * trade bought the only witness in this experiment that the
     * requester-side pool sieve worked -- OSB.LOCAL_READ cannot show it,
     * because the `fwd` pool is homed on S0 and never lands on an S1 CHA as
     * home (ds section 4 Phase 0 item 3). */
    CHECK(c & OU_G_GDIR && c & OU_G_HITME,
          "pass C re-measures the construction (0x%x)", c);
    CHECK(!(c & OU_G_SNOOP),
          "pass C traded its snoop counter for the ingress witness, so it "
          "must NOT be asked for G_SNOOP (0x%x)", c);

    /* THE STRUCTURAL GATES SURVIVE EVERY PASS. They do not depend on which
     * four events are loaded, so a pass that dropped them would be
     * unaudited. */
    uint32_t structural = OU_G_TOPO | OU_G_UPI_BOX | OU_G_DATA | OU_G_FREQ;
    CHECK((o & structural) == structural, "pass O structural");
    CHECK((q & structural) == structural, "pass Q structural");
    CHECK((c & structural) == structural, "pass C structural");

    /* OSB.LOCAL_READ is in every pass, so the isolation gate and the
     * cross-pass anchor survive everywhere -- that is what makes them the
     * anchor at all. */
    CHECK((o & q & c) & OU_G_PASS_MATCH, "the cross-pass anchor must survive");
    CHECK((o & q & c) & OU_G_OSB_ISOLATION, "osb isolation must survive");
}

int main(void)
{
    test_direction();
    test_pass_gates();
    test_slots();
    test_link_share();
    test_rates();
    test_net();
    if (fails) { printf("ou_pmon_math_test: %d FAILED\n", fails); return 1; }
    printf("ou_pmon_math_test: ok\n");
    ou_pmon_dump_tables(stdout, OU_PASS_O);
    return 0;
}
