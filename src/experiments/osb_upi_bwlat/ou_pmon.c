/**
 * File: src/experiments/osb_upi_bwlat/ou_pmon.c
 * Author: Peichen Guo (harness scaffolded with Claude)
 * Description:
 *   Implementation of ou_pmon.h. See the header for the double window
 *   boundary, why a window accumulates many slices, and why both the all-CHA
 *   sum and CHA X are kept.
 */

#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include "ou_pmon.h"

#include <math.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "platform/plat_msr.h"

/* ---- the event tables (ds §5.1, verbatim) ------------------------------- */

/* CHA. OSB.LOCAL_READ is in BOTH O and Q: it is the cross-pass anchor
 * G_PASS_MATCH compares, so a pass whose pressure drifted is visible without
 * having to trust that pass's own new counters. */
static const plat_cha_evt_t CHA_O[OU_SLOTS] = {
    { OU_EV_OSB_LOCAL_READ, CHA_EV_OSB,         UM_OSB_LOCAL_READ,   0 },
    { OU_EV_SNOOPS_LOCAL,   CHA_EV_SNOOPS_SENT, UM_SNOOPS_SENT_LOCAL, 0 },
    { OU_EV_DIR_LOOKUP_SNP, CHA_EV_DIR_LOOKUP,  UM_DIR_LOOKUP_SNP,   0 },
    { OU_EV_HITME_HIT,      CHA_EV_HITME_HIT,   UM_HITME_HIT_ANY,    0 },
};
static const plat_cha_evt_t CHA_Q[OU_SLOTS] = {
    { OU_EV_OSB_LOCAL_READ,    CHA_EV_OSB,         UM_OSB_LOCAL_READ,      0 },
    { OU_EV_OSB_OFF_PWR,       CHA_EV_OSB,         UM_OSB_OFF_PWRHEURISTIC, 0 },
    { OU_EV_SNOOPS_BCST_LOCAL, CHA_EV_SNOOPS_SENT, UM_SNOOPS_SENT_BCST_LOCAL, 0 },
    { OU_EV_SNOOPS_DIRECT_LOC, CHA_EV_SNOOPS_SENT, UM_SNOOPS_SENT_DIRECT_LOCAL, 0 },
};
/* Pass C re-measures the CONSTRUCTION while the UPI side looks at Rx, so a
 * Tx/Rx cross-check cannot be confounded by a different probe behaviour -- and
 * it spends its fourth slot on CHA X's INGRESS rather than on a second copy of
 * SNOOPS_SENT.LOCAL, which pass O already carries.
 *
 * WHY THAT TRADE. The `fwd` pool is homed on S0, so no S1 CHA is its home and
 * OSB.LOCAL_READ at X stays quiet whether or not the pool was sieved. The
 * requests still arrive at X as the requester-side proxy for 1 line in 32.
 * TOR_INSERTS.IA is the only counter in this experiment that sees them, and
 * the Phase 0 oracle (ds section 4 item 3) requires it: the pressure-only
 * windows' cha_x[1] must fall back to what the solo windows read. Both are in
 * raw/windows.csv, one row per window, so the check is a subtraction an
 * operator can do by eye. */
static const plat_cha_evt_t CHA_C[OU_SLOTS] = {
    { OU_EV_OSB_LOCAL_READ, CHA_EV_OSB,         UM_OSB_LOCAL_READ,  0 },
    { OU_EV_TOR_IA,         CHA_EV_TOR_INSERTS, TOR_UMASK_IA,
      (uint64_t)TOR_XTRA_IA << TOR_XTRA_SHIFT },
    { OU_EV_DIR_LOOKUP_SNP, CHA_EV_DIR_LOOKUP,  UM_DIR_LOOKUP_SNP,  0 },
    { OU_EV_HITME_HIT,      CHA_EV_HITME_HIT,   UM_HITME_HIT_ANY,   0 },
};

/* UPI. TxL_FLITS.ALL_DATA opens all three slot bits at once, so one data flit
 * may add 0..3 -- the column is a RAW EVENT RATE and is never relabelled
 * flits/s or bytes/s (uncore guide Table 2-230). */
static const plat_imc_evt_t UPI_O[OU_SLOTS] = {
    { OU_EV_UPI_CLOCKTICKS, PLAT_UPI_EV_CLOCKTICKS,      0 },
    { OU_EV_TXL_ALL_DATA,   PLAT_UPI_EV_TXL_FLITS,       PLAT_UPI_UM_FLITS_ALL_DATA },
    { OU_EV_TXL_NON_DATA,   PLAT_UPI_EV_TXL_FLITS,       PLAT_UPI_UM_FLITS_NON_DATA },
    { OU_EV_TXQ_INSERTS,    PLAT_UPI_EV_TXL_BUF_INSERTS, 0 },
};
static const plat_imc_evt_t UPI_Q[OU_SLOTS] = {
    { OU_EV_UPI_CLOCKTICKS, PLAT_UPI_EV_CLOCKTICKS,  0 },
    { OU_EV_TXQ_OCC,        PLAT_UPI_EV_TXL_BUF_OCC, 0 },
    { OU_EV_TXL0P,          PLAT_UPI_EV_TXL0P_CYCLES, 0 },
    { OU_EV_RXL0P,          PLAT_UPI_EV_RXL0P_CYCLES, 0 },
};
static const plat_imc_evt_t UPI_C[OU_SLOTS] = {
    { OU_EV_UPI_CLOCKTICKS, PLAT_UPI_EV_CLOCKTICKS,      0 },
    { OU_EV_RXL_ALL_DATA,   PLAT_UPI_EV_RXL_FLITS,       PLAT_UPI_UM_FLITS_ALL_DATA },
    { OU_EV_RXL_NON_DATA,   PLAT_UPI_EV_RXL_FLITS,       PLAT_UPI_UM_FLITS_NON_DATA },
    /* RxL_INSERTS is per-slot (Table 2-225), unlike its Tx twin: all three
     * slot bits must be opened or it counts nothing. */
    { OU_EV_RXQ_INSERTS,    PLAT_UPI_EV_RXL_BUF_INSERTS, PLAT_UPI_UM_SLOTS },
};

static const plat_imc_evt_t IMC_TAB[2] = {
    { "cas_rd", PLAT_IMC_EV_CAS, PLAT_IMC_UM_CAS_RD },
    { "cas_wr", PLAT_IMC_EV_CAS, PLAT_IMC_UM_CAS_WR },
};

const plat_cha_evt_t *ou_cha_table(ou_pass_t p, int *n)
{
    if (n) *n = OU_SLOTS;
    switch (p) {
    case OU_PASS_O: return CHA_O;
    case OU_PASS_Q: return CHA_Q;
    case OU_PASS_C: return CHA_C;
    default:        if (n) *n = 0; return NULL;
    }
}

const plat_imc_evt_t *ou_upi_table(ou_pass_t p, int *n)
{
    if (n) *n = OU_SLOTS;
    switch (p) {
    case OU_PASS_O: return UPI_O;
    case OU_PASS_Q: return UPI_Q;
    case OU_PASS_C: return UPI_C;
    default:        if (n) *n = 0; return NULL;
    }
}

const plat_imc_evt_t *ou_imc_table(int *n)
{ if (n) *n = 2; return IMC_TAB; }

int ou_cha_slot(ou_pass_t p, const char *name)
{
    int n = 0;
    const plat_cha_evt_t *t = ou_cha_table(p, &n);
    if (!t || !name) return -1;
    for (int i = 0; i < n; i++) if (!strcmp(t[i].name, name)) return i;
    return -1;
}

int ou_upi_slot(ou_pass_t p, const char *name)
{
    int n = 0;
    const plat_imc_evt_t *t = ou_upi_table(p, &n);
    if (!t || !name) return -1;
    for (int i = 0; i < n; i++) if (!strcmp(t[i].name, name)) return i;
    return -1;
}

void ou_pmon_dump_tables(FILE *f, ou_pass_t p)
{
    if (!f) return;
    int n = 0;
    const plat_cha_evt_t *c = ou_cha_table(p, &n);
    for (int i = 0; i < n && c; i++)
        fprintf(f, "  pass %s cha slot %d: %-20s event 0x%02x umask 0x%02x "
                "ext 0x%llx\n", ou_pass_name(p), i, c[i].name, c[i].event,
                c[i].umask, (unsigned long long)c[i].umask_ext);
    const plat_imc_evt_t *u = ou_upi_table(p, &n);
    for (int i = 0; i < n && u; i++)
        fprintf(f, "  pass %s upi slot %d: %-20s event 0x%02x umask 0x%02x "
                "config 0x%llx\n", ou_pass_name(p), i, u[i].name, u[i].event,
                u[i].umask,
                (unsigned long long)plat_imc_pack_config(&u[i]));
    const plat_imc_evt_t *m = ou_imc_table(&n);
    for (int i = 0; i < n; i++)
        fprintf(f, "  imc slot %d: %-20s event 0x%02x umask 0x%02x\n",
                i, m[i].name, m[i].event, m[i].umask);
}

/* ---- the handle --------------------------------------------------------- */

struct ou_pmon {
    ou_pmon_cfg_t cfg;
    ou_pass_t     pass;

    plat_cha_t   *cha;
    plat_imc_t   *upi[OU_SOCKS];
    plat_imc_t   *imc[OU_SOCKS];

    int           open_now;
    plat_cha_snap_t  cs;
    plat_imc_snap_t  us[OU_SOCKS], is[OU_SOCKS];
    uint64_t         t_begin_ns, t_last_end_ns;

    ou_win_t      acc;      /* the counted accumulator */
    ou_win_t      frz;      /* what moved while frozen -- the 0x2ff0 witness */
};

static uint64_t now_ns(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

ou_pmon_t *ou_pmon_open(const ou_pmon_cfg_t *cfg)
{
    if (!cfg) return NULL;
    ou_pmon_t *p = calloc(1, sizeof *p);
    if (!p) return NULL;
    p->cfg = *cfg;
    p->pass = OU_PASS_N;

    p->cha = plat_cha_open(OU_SOCKS);
    if (!p->cha) { free(p); return NULL; }

    /* The perf handles are opened here and PROGRAMMED here: a perf event's
     * config is fixed at open, so "reprogram" means close and reopen. That
     * happens in ou_pmon_program(). */
    return p;
}

static void close_perf(ou_pmon_t *p)
{
    for (int s = 0; s < OU_SOCKS; s++) {
        if (p->upi[s]) { plat_imc_close(p->upi[s]); p->upi[s] = NULL; }
        if (p->imc[s]) { plat_imc_close(p->imc[s]); p->imc[s] = NULL; }
    }
}

void ou_pmon_close(ou_pmon_t *p)
{
    if (!p) return;
    close_perf(p);
    if (p->cha) { plat_cha_shutter(p->cha, 1); plat_cha_close(p->cha); }
    free(p);
}

int ou_pmon_program(ou_pmon_t *p, ou_pass_t pass)
{
    if (!p) return -1;
    int n = 0;
    const plat_cha_evt_t *ct = ou_cha_table(pass, &n);
    if (!ct) return -1;
    if (plat_cha_program(p->cha, ct, n) < 0) return -1;   /* leaves it frozen */

    close_perf(p);
    const plat_imc_evt_t *ut = ou_upi_table(pass, &n);
    for (int s = 0; s < OU_SOCKS; s++) {
        p->upi[s] = plat_upi_open(s, ut, n);
        if (p->upi[s]) plat_imc_enable(p->upi[s], 0);
    }
    if (p->cfg.want_imc) {
        int nm = 0;
        const plat_imc_evt_t *mt = ou_imc_table(&nm);
        for (int s = 0; s < OU_SOCKS; s++) {
            p->imc[s] = plat_imc_open(s, mt, nm);
            if (p->imc[s]) plat_imc_enable(p->imc[s], 0);
        }
    }
    p->pass = pass;
    p->open_now = 0;
    ou_pmon_window_reset(p);
    memset(&p->frz, 0, sizeof p->frz);
    p->t_last_end_ns = now_ns();
    return 0;
}

/* ---- snapshots ---------------------------------------------------------- */

static void snap_all(ou_pmon_t *p, plat_cha_snap_t *cs,
                     plat_imc_snap_t *us, plat_imc_snap_t *is)
{
    plat_cha_snap(p->cha, cs);
    for (int s = 0; s < OU_SOCKS; s++) {
        memset(&us[s], 0, sizeof us[s]);
        memset(&is[s], 0, sizeof is[s]);
        if (p->upi[s]) plat_imc_snap(p->upi[s], &us[s]);
        if (p->imc[s]) plat_imc_snap(p->imc[s], &is[s]);
    }
}

/* Accumulate (b - a) into @w. @dur_ns is added to counted_ns. */
static void accumulate(ou_pmon_t *p, ou_win_t *w,
                       const plat_cha_snap_t *ca, const plat_cha_snap_t *cb,
                       const plat_imc_snap_t *ua, const plat_imc_snap_t *ub,
                       const plat_imc_snap_t *ia, const plat_imc_snap_t *ib,
                       uint64_t dur_ns)
{
    plat_cha_delta_t cd;
    plat_cha_delta(ca, cb, &cd);
    int sock = p->cfg.home_sock;
    w->cha_nactive = plat_cha_nactive(p->cha, sock);
    for (int e = 0; e < OU_SLOTS; e++) {
        w->cha_all[e] += (double)plat_cha_sum(&cd, sock, e);
        w->cha_x[e]   += (double)plat_cha_at(&cd, sock, p->cfg.cha_x, e);
    }

    for (int s = 0; s < OU_SOCKS; s++) {
        if (p->upi[s]) {
            plat_imc_delta_t d;
            plat_imc_delta(&ua[s], &ub[s], &d);
            int nb = plat_imc_nbox(p->upi[s]);
            if (nb > OU_UPI_BOXES) nb = OU_UPI_BOXES;
            w->upi_nbox[s] = nb;
            for (int e = 0; e < OU_SLOTS; e++) {
                for (int b = 0; b < nb; b++) {
                    w->upi_box[s][b][e] += (double)d.d[b][e];
                    w->upi[s][e]        += (double)d.d[b][e];
                }
            }
        }
        if (p->imc[s]) {
            plat_imc_delta_t d;
            plat_imc_delta(&ia[s], &ib[s], &d);
            w->imc_rd[s] += (double)plat_imc_sum(&d, 0);
            w->imc_wr[s] += (double)plat_imc_sum(&d, 1);
        }
    }
    w->counted_ns += dur_ns;
    w->slices++;
}

static void note_unavail(ou_pmon_t *p, ou_win_t *w)
{
    w->upi_unavail = 0;
    w->imc_unavail = 0;
    for (int s = 0; s < OU_SOCKS; s++) {
        /* A socket whose UPI handle never opened at all counts as every one
         * of its (box, event) pairs missing -- otherwise "no handle" would
         * look cleaner than "one dead fd". */
        w->upi_unavail += p->upi[s] ? plat_imc_unavailable(p->upi[s])
                                    : OU_UPI_BOXES * OU_SLOTS;
        if (p->cfg.want_imc)
            w->imc_unavail += p->imc[s] ? plat_imc_unavailable(p->imc[s]) : 1;
    }
}

void ou_pmon_begin(ou_pmon_t *p)
{
    if (!p || p->open_now) return;

    plat_cha_snap_t cs;
    plat_imc_snap_t us[OU_SOCKS], is[OU_SOCKS];
    snap_all(p, &cs, us, is);

    /* THE FROZEN GAP: everything between the previous end() and this begin()
     * happened with the shutter closed and the perf counters disabled. If it
     * is not ~0, the boundary is not doing its job -- which is exactly the
     * MSR 0x2ff0 question the header raises. */
    uint64_t t = now_ns();
    if (p->t_last_end_ns)
        accumulate(p, &p->frz, &p->cs, &cs, p->us, us, p->is, is,
                   t - p->t_last_end_ns);

    p->cs = cs;
    memcpy(p->us, us, sizeof us);
    memcpy(p->is, is, sizeof is);

    for (int s = 0; s < OU_SOCKS; s++) {
        if (p->upi[s]) plat_imc_enable(p->upi[s], 1);
        if (p->imc[s]) plat_imc_enable(p->imc[s], 1);
    }
    plat_cha_shutter(p->cha, 0);
    p->t_begin_ns = now_ns();
    p->open_now = 1;
}

void ou_pmon_end(ou_pmon_t *p)
{
    if (!p || !p->open_now) return;
    /* THE SHUTTER CLOSES FIRST AND THE CLOCK STOPS WITH IT, BEFORE the perf
     * ioctls. MSR 0x2ff0 gates the perf uncore boxes on this part -- the
     * frozen-gap witness reads exactly 0 for both the CHA and the UPI half --
     * so the shutter alone already ends the counted region, and the ~60
     * PERF_EVENT_IOC_DISABLE calls are the second, redundant half of the
     * boundary. Timing them as if they were part of the window cost about
     * 200 us on a 300 us slice (measured 2026-08-28), and since counted_ns is
     * the denominator of every rate on the x axis, that dilution understated
     * the achieved load by nearly half. */
    plat_cha_shutter(p->cha, 1);
    uint64_t t = now_ns();
    for (int s = 0; s < OU_SOCKS; s++) {
        if (p->upi[s]) plat_imc_enable(p->upi[s], 0);
        if (p->imc[s]) plat_imc_enable(p->imc[s], 0);
    }

    plat_cha_snap_t cs;
    plat_imc_snap_t us[OU_SOCKS], is[OU_SOCKS];
    snap_all(p, &cs, us, is);

    accumulate(p, &p->acc, &p->cs, &cs, p->us, us, p->is, is,
               t - p->t_begin_ns);
    note_unavail(p, &p->acc);

    p->cs = cs;
    memcpy(p->us, us, sizeof us);
    memcpy(p->is, is, sizeof is);
    p->t_last_end_ns = now_ns();
    p->open_now = 0;
}

void ou_pmon_window_reset(ou_pmon_t *p)
{ if (p) memset(&p->acc, 0, sizeof p->acc); }

void ou_pmon_window_read(const ou_pmon_t *p, ou_win_t *out)
{ if (p && out) *out = p->acc; }

void ou_pmon_frozen_read(const ou_pmon_t *p, ou_win_t *out)
{ if (p && out) *out = p->frz; }

/* ---- derived ------------------------------------------------------------ */

uint32_t ou_pass_gates(ou_pass_t pass)
{
    uint32_t g = OU_G_ALL_MASK;
    if (ou_cha_slot(pass, OU_EV_DIR_LOOKUP_SNP) < 0 ||
        ou_cha_slot(pass, OU_EV_HITME_HIT) < 0)
        g &= ~(OU_G_GDIR | OU_G_HITME);
    if (ou_cha_slot(pass, OU_EV_SNOOPS_LOCAL) < 0)
        g &= ~OU_G_SNOOP;
    if (ou_cha_slot(pass, OU_EV_OSB_LOCAL_READ) < 0)
        g &= ~(OU_G_OSB_ISOLATION | OU_G_PASS_MATCH);
    /* G_PRESS_DIR needs a DIRECTION counter, and only the passes carrying
     * TxL_FLITS.ALL_DATA have one: pass Q spends its four UPI slots on the
     * queue and power view, pass C on the Rx side so one socket's Tx can be
     * cross-checked against its peer's Rx. Neither can say which way the
     * payload went.
     *
     * G_RATE_MATCH SURVIVES ANYWAY. It falls back to comparing the pressure
     * actor's own COMPLETED OPS between the loaded window and its brackets,
     * which is a weaker witness than the flit rate but is still the thing
     * that makes the subtraction legitimate -- and a window whose pressure
     * ran at a different rate than its own bracket must be caught in every
     * pass, not only in the one that happens to carry a link counter. */
    if (ou_upi_slot(pass, OU_EV_TXL_ALL_DATA) < 0)
        g &= ~OU_G_PRESS_DIR;
    return g;
}

/* fwd = payload S1 -> S0, so the transmitter is S1 and the receiver is S0.
 * rev is the mirror. See the header: an inverted mapping reads plausibly and
 * simply flips the experiment's direction conclusion. */
/* The three socket mappings of ou_pmon.h, spelled out one at a time. They are
 * deliberately NOT written as `1 - other`: the reader of a gate should be able
 * to check one line against the ds table without also holding the identity
 * "request and data are opposite" in their head. */
int ou_dir_request_tx_sock(int grp)
{
    /* the reader's own socket: fwd readers are on S1, rev readers on S0 */
    if (grp == OU_PG_FWD) return 1;
    if (grp == OU_PG_REV) return 0;
    return -1;
}

int ou_dir_data_tx_sock(int grp)
{
    /* the TARGET memory's socket, which is what sends the 64 B response */
    if (grp == OU_PG_FWD) return 0;
    if (grp == OU_PG_REV) return 1;
    return -1;
}

int ou_dir_data_rx_sock(int grp)
{
    /* the reader's socket again -- it is where the response lands */
    if (grp == OU_PG_FWD) return 1;
    if (grp == OU_PG_REV) return 0;
    return -1;
}

double ou_upi_max_link_share(const ou_win_t *w, int sock, int slot)
{
    if (!w || sock < 0 || sock >= OU_SOCKS || slot < 0 || slot >= OU_SLOTS)
        return -1.0;
    int nb = w->upi_nbox[sock];
    if (nb <= 0) return -1.0;
    double tot = 0.0, mx = 0.0;
    for (int b = 0; b < nb; b++) {
        double v = w->upi_box[sock][b][slot];
        tot += v;
        if (v > mx) mx = v;
    }
    if (tot <= 0.0) return -1.0;
    return mx / tot;
}

double ou_win_cha_rate(const ou_win_t *w, int slot, int at_x)
{
    if (!w || slot < 0 || slot >= OU_SLOTS || w->counted_ns == 0) return -1.0;
    double v = at_x ? w->cha_x[slot] : w->cha_all[slot];
    return v * 1e9 / (double)w->counted_ns;
}

double ou_win_upi_rate(const ou_win_t *w, int sock, int slot)
{
    if (!w || sock < 0 || sock >= OU_SOCKS || slot < 0 || slot >= OU_SLOTS ||
        w->counted_ns == 0) return -1.0;
    return w->upi[sock][slot] * 1e9 / (double)w->counted_ns;
}

void ou_win_net_probe(const ou_win_t *L, const ou_win_t *A, const ou_win_t *B,
                      double noise_frac, double *net_all, double *net_x,
                      int *ok)
{
    if (ok) *ok = 1;
    if (!L) { if (ok) *ok = 0; return; }

    for (int e = 0; e < OU_SLOTS; e++) {
        /* Every window is normalised to its OWN counted time first, then the
         * result is scaled back to the loaded window's duration. Two windows
         * that ran for different lengths cannot be subtracted raw, and the
         * duration match the ds demands is a GATE on top of this, not a
         * substitute for it. */
        double la = ou_win_cha_rate(L, e, 0), lx = ou_win_cha_rate(L, e, 1);
        double aa = A ? ou_win_cha_rate(A, e, 0) : OU_NA;
        double ax = A ? ou_win_cha_rate(A, e, 1) : OU_NA;
        double ba = B ? ou_win_cha_rate(B, e, 0) : OU_NA;
        double bx = B ? ou_win_cha_rate(B, e, 1) : OU_NA;
        if (aa < 0.0) aa = OU_NA;
        if (ax < 0.0) ax = OU_NA;
        if (ba < 0.0) ba = OU_NA;
        if (bx < 0.0) bx = OU_NA;

        int oka = 1, okx = 1;
        double sec = (double)L->counted_ns / 1e9;
        double ra = ou_net_event(la, aa, ba, noise_frac * fabs(la), &oka);
        double rx = ou_net_event(lx, ax, bx, noise_frac * fabs(lx), &okx);

        if (net_all) net_all[e] = ra * sec;   /* back to counts in the window */
        if (net_x)   net_x[e]   = rx * sec;
        if (ok && (!oka || !okx)) *ok = 0;
    }
}
