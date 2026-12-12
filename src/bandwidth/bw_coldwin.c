/**
 * File: src/bandwidth/bw_coldwin.c
 * Author: Peichen Guo
 * Description:
 *   Per-phase counter windows for bw_run --cold-pass. See
 *   include/bandwidth/bw_coldwin.h for the why; this file is the how.
 */
#include <errno.h>
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include "bandwidth/bw_coldwin.h"
#include "platform/plat_msr.h"

/* ---- phases and switches -------------------------------------------------- */

static const char *const CW_PHASE_NAMES[BW_CW_NPHASE] = {
    "flush", "flush_tail", "read", "read_tail", "cycle", "none",
};
static const char *const CW_SWITCH_NAMES[BW_CW_NSW] = { "freeze", "ioctl" };
static const char *const CW_KIND_KEYS[BW_CW_NKIND] = {
    "work", "idle", "work_alt", "idle_alt",
};

const char *bw_cw_phase_name(int phase)
{
    return (phase >= 0 && phase < BW_CW_NPHASE) ? CW_PHASE_NAMES[phase] : NULL;
}

int bw_cw_phase_parse(const char *s)
{
    if (!s) return -1;
    for (int p = 0; p < BW_CW_NPHASE; p++)
        if (!strcmp(s, CW_PHASE_NAMES[p])) return p;
    return -1;
}

const char *bw_cw_switch_name(int sw)
{
    return (sw >= 0 && sw < BW_CW_NSW) ? CW_SWITCH_NAMES[sw] : NULL;
}

int bw_cw_switch_parse(const char *s)
{
    if (!s) return -1;
    for (int k = 0; k < BW_CW_NSW; k++)
        if (!strcmp(s, CW_SWITCH_NAMES[k])) return k;
    return -1;
}

int bw_cw_edge_action(int phase, int k)
{
    if (k < 0 || k > 4) return 0;
    if (phase >= BW_CW_FLUSH && phase <= BW_CW_READ_TAIL) {
        /* Segment s is bracketed by boundary s (before it) and s+1 (after). */
        if (k == phase)     return +1;
        if (k == phase + 1) return -1;
        return 0;
    }
    if (phase == BW_CW_CYCLE) {
        if (k == 0) return +1;
        if (k == 4) return -1;
    }
    return 0;
}

int bw_cw_phase_empty(int phase, int settle_us, int drain_us)
{
    if (phase == BW_CW_FLUSH_TAIL) return settle_us <= 0;
    if (phase == BW_CW_READ_TAIL)  return drain_us <= 0;
    return 0;
}

int bw_cw_kind_of(int idle, uint64_t round, int paired)
{
    int k = idle ? BW_CW_KIND_IDLE : BW_CW_KIND_WORK;
    /* Odd rounds are the alternative arm (bw_host_cfg_t.cold_alt_on). */
    if (paired && (round & 1u)) k += 2;
    return k;
}

/* ---- the fold ------------------------------------------------------------- */

void bw_cw_acc_init(bw_cw_acc_t *acc)
{
    if (!acc) return;
    memset(acc, 0, sizeof(*acc));
    acc->min_frac = 1.0;
}

int bw_cw_acc_add(bw_cw_acc_t *acc, const plat_imc_status_t *a,
                  const plat_imc_status_t *b, int box, int evt,
                  uint64_t window_ns)
{
    if (!acc) return 0;
    if (!a || !b || box < 0 || box >= PLAT_IMC_MAX_BOX ||
        evt < 0 || evt >= PLAT_IMC_SLOTS) { acc->bad_windows++; return 0; }
    if (!a->read_ok[box][evt] || !b->read_ok[box][evt]) {
        acc->bad_windows++; return 0; }
    /* Free-running and monotonic: a backwards value is a swapped or corrupt
     * snapshot, not negative traffic. */
    if (b->raw[box][evt]        < a->raw[box][evt] ||
        b->enabled_ns[box][evt] < a->enabled_ns[box][evt] ||
        b->running_ns[box][evt] < a->running_ns[box][evt]) {
        acc->bad_windows++; return 0; }
    uint64_t den = b->enabled_ns[box][evt] - a->enabled_ns[box][evt];
    uint64_t drn = b->running_ns[box][evt] - a->running_ns[box][evt];
    /* Enabled for 0 ns means the counter was never live in this window, so
     * its delta of 0 is not a measurement (ds §5.3 G1). */
    if (den == 0) { acc->bad_windows++; return 0; }
    double frac = (double)drn / (double)den;
    if (frac < acc->min_frac) acc->min_frac = frac;
    acc->raw        += b->raw[box][evt] - a->raw[box][evt];
    acc->window_ns  += window_ns ? window_ns : den;
    acc->enabled_ns += den;
    acc->running_ns += drn;
    acc->windows++;
    return 1;
}

/* ---- events --------------------------------------------------------------- */

/* One CAS pair per iMC box and one four-event dir set per M2M box, and
 * nothing else on either PMU: two handles on the same boxes is how
 * host_bw_lat_probe once ran 6 events on 4 counters (ds §5.2). */
static const plat_imc_evt_t CW_IMC_EVTS[] = {
    { "CAS_COUNT.RD", PLAT_IMC_EV_CAS, PLAT_IMC_UM_CAS_RD },
    { "CAS_COUNT.WR", PLAT_IMC_EV_CAS, PLAT_IMC_UM_CAS_WR },
};
static const plat_imc_evt_t CW_M2M_EVTS[] = {
    { "DIRECTORY_LOOKUP.ANY", PLAT_M2M_EV_DIR_LOOKUP, PLAT_M2M_UM_DIR_LOOKUP_ANY },
    { "DIRECTORY_UPDATE.ANY", PLAT_M2M_EV_DIR_UPDATE, PLAT_M2M_UM_DIR_UPDATE_ANY },
    { "IMC_READS.ALL",        PLAT_M2M_EV_IMC_READS,  PLAT_M2M_UM_IMC_READS_ALL  },
    { "IMC_WRITES.ALL",       PLAT_M2M_EV_IMC_WRITES, PLAT_M2M_UM_IMC_WRITES_ALL },
};
#define CW_NIMC ((int)(sizeof CW_IMC_EVTS / sizeof CW_IMC_EVTS[0]))
#define CW_NM2M ((int)(sizeof CW_M2M_EVTS / sizeof CW_M2M_EVTS[0]))
/* The two ambient witnesses the gate check needs to see move when open. */
#define CW_EV_CAS_RD   0      /* in CW_IMC_EVTS */
#define CW_EV_M2M_RD   2      /* in CW_M2M_EVTS */
#define CW_CHECK_S     0.020

static const plat_imc_evt_t *cw_evts(int pmu)
{
    return pmu == BW_CW_PMU_IMC ? CW_IMC_EVTS
         : pmu == BW_CW_PMU_M2M ? CW_M2M_EVTS : NULL;
}

int bw_cw_nevt(int pmu)
{
    return pmu == BW_CW_PMU_IMC ? CW_NIMC : pmu == BW_CW_PMU_M2M ? CW_NM2M : 0;
}

const char *bw_cw_event_name(int pmu, int evt)
{
    const plat_imc_evt_t *t = cw_evts(pmu);
    return (t && evt >= 0 && evt < bw_cw_nevt(pmu)) ? t[evt].name : NULL;
}

static const char *cw_pmu_name(int pmu)
{
    return pmu == BW_CW_PMU_IMC ? "imc" : pmu == BW_CW_PMU_M2M ? "m2m" : "?";
}

/* ---- the handle ----------------------------------------------------------- */

typedef struct {
    int      kind;                     /* -1 = baseline, else BW_CW_KIND_*  */
    uint64_t window;
    uint64_t window_ns;                /* freeze: the conductor window; 0
                                        * under ioctl (see enabled_ns)       */
    plat_imc_status_t st[BW_CW_NPMU];
} cw_snap_t;

struct bw_coldwin {
    int         phase;
    int         home;
    int         sw;
    int         paired;
    plat_imc_t *h[BW_CW_NPMU];
    int         live[BW_CW_NPMU];      /* fds that opened, per PMU           */
    plat_imc_status_t last[BW_CW_NPMU];
    bw_cw_acc_t acc[BW_CW_NKIND][BW_CW_NPMU][PLAT_IMC_MAX_BOX][PLAT_IMC_SLOTS];
    uint64_t    nwin[BW_CW_NKIND];
    uint64_t    ioctl_short;
    uint64_t    snap_fail;
    /* freeze switch */
    int         msr_fd;
    int         msr_cpu;
    double      t_open;                /* midpoint of the last open write    */
    int         pend;                  /* a window closed, not snapshotted   */
    int         pend_kind;
    uint64_t    pend_ns;
    struct {
        double  frozen_s, open_s;
        int64_t frozen_max;            /* largest |delta| while frozen: 0   */
        int64_t open_cas_rd, open_m2m_rd; /* ambient while open: > 0        */
        int     ok;
    } chk;
    cw_snap_t  *log;                   /* the raw/ snapshot trail            */
    size_t      nlog, caplog;
    int         log_oom;
};

static double cw_now(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (double)t.tv_sec + (double)t.tv_nsec * 1e-9;
}

static void cw_spin(double s)
{
    const double end = cw_now() + s;
    while (cw_now() < end)
        ;
}

static int cw_live(const plat_imc_t *h)
{
    int n = 0;
    for (int b = 0; b < plat_imc_nbox(h); b++)
        for (int e = 0; e < plat_imc_nevt(h); e++)
            n += plat_imc_ok(h, b, e);
    return n;
}

/* Append one snapshot to the trail. Called outside every counted window, so
 * the occasional realloc (and the first touch of its pages) is never inside
 * one. A failed grow drops the TRAIL, never the accumulators. */
static void cw_log(bw_coldwin_t *w, int kind, uint64_t win, uint64_t win_ns,
                   const plat_imc_status_t *st)
{
    if (w->log_oom) return;
    if (w->nlog == w->caplog) {
        size_t nc = w->caplog ? 2 * w->caplog : 256;
        cw_snap_t *n = realloc(w->log, nc * sizeof(*n));
        if (!n) { w->log_oom = 1; return; }
        w->log = n; w->caplog = nc;
    }
    cw_snap_t *s = &w->log[w->nlog++];
    s->kind = kind;
    s->window = win;
    s->window_ns = win_ns;
    for (int p = 0; p < BW_CW_NPMU; p++) s->st[p] = st[p];
}

static void cw_snap_all(bw_coldwin_t *w, plat_imc_status_t *st)
{
    for (int p = 0; p < BW_CW_NPMU; p++)
        if (plat_imc_snap_status(w->h[p], NULL, &st[p]) != 0) w->snap_fail++;
}

/* One freeze-gate write; returns its midpoint on the conductor's clock. The
 * write lands on @msr_cpu of the home package through the msr driver, which
 * waits for it, so the gate is in its new state when this returns. */
static double cw_gate(bw_coldwin_t *w, int frozen)
{
    double a = cw_now();
    pmon_freeze_all(w->msr_fd, frozen);
    return 0.5 * (a + cw_now());
}

/* Fold the window that ends at snapshot @st into @kind, and log it. */
static void cw_close_window(bw_coldwin_t *w, int kind, uint64_t win_ns,
                            const plat_imc_status_t *st)
{
    for (int p = 0; p < BW_CW_NPMU; p++)
        for (int b = 0; b < plat_imc_nbox(w->h[p]); b++)
            for (int e = 0; e < plat_imc_nevt(w->h[p]); e++)
                (void)bw_cw_acc_add(&w->acc[kind][p][b][e], &w->last[p],
                                    &st[p], b, e, win_ns);
    for (int p = 0; p < BW_CW_NPMU; p++) w->last[p] = st[p];
    cw_log(w, kind, w->nwin[kind], win_ns, st);
    w->nwin[kind]++;
}

void bw_cw_close(bw_coldwin_t *w)
{
    if (!w) return;
    if (w->msr_fd >= 0) {
        /* The freeze is package state: never leave it behind (ds §9). */
        pmon_freeze_all(w->msr_fd, 0);
        close(w->msr_fd);
    }
    for (int p = 0; p < BW_CW_NPMU; p++)
        if (w->h[p]) plat_imc_close(w->h[p]);
    free(w->log);
    free(w);
}

/* The freeze gate, proven before it is trusted. Frozen, nothing may move;
 * open, the ambient CAS reads and M2M reads must. Leaves the gate CLOSED. */
static int cw_check_freeze(bw_coldwin_t *w)
{
    plat_imc_status_t a[BW_CW_NPMU], b[BW_CW_NPMU], c[BW_CW_NPMU];
    (void)cw_gate(w, 1);
    cw_snap_all(w, a);
    double t0 = cw_now();
    cw_spin(CW_CHECK_S);
    w->chk.frozen_s = cw_now() - t0;
    cw_snap_all(w, b);
    int64_t worst = 0;
    int wp = -1, wb = -1, we = -1;
    for (int p = 0; p < BW_CW_NPMU; p++)
        for (int bx = 0; bx < plat_imc_nbox(w->h[p]); bx++)
            for (int e = 0; e < plat_imc_nevt(w->h[p]); e++) {
                int64_t d = (int64_t)(b[p].raw[bx][e] - a[p].raw[bx][e]);
                if (d < 0) d = -d;
                if (d > worst) { worst = d; wp = p; wb = bx; we = e; }
            }
    w->chk.frozen_max = worst;

    double o0 = cw_gate(w, 0);
    cw_spin(CW_CHECK_S);
    double o1 = cw_gate(w, 1);
    w->chk.open_s = o1 - o0;
    cw_snap_all(w, c);
    int64_t cas = 0, m2m = 0;
    for (int bx = 0; bx < plat_imc_nbox(w->h[BW_CW_PMU_IMC]); bx++)
        cas += (int64_t)(c[BW_CW_PMU_IMC].raw[bx][CW_EV_CAS_RD] -
                         b[BW_CW_PMU_IMC].raw[bx][CW_EV_CAS_RD]);
    for (int bx = 0; bx < plat_imc_nbox(w->h[BW_CW_PMU_M2M]); bx++)
        m2m += (int64_t)(c[BW_CW_PMU_M2M].raw[bx][CW_EV_M2M_RD] -
                         b[BW_CW_PMU_M2M].raw[bx][CW_EV_M2M_RD]);
    w->chk.open_cas_rd = cas;
    w->chk.open_m2m_rd = m2m;
    w->chk.ok = (worst == 0 && cas > 0 && m2m > 0 && !w->snap_fail);
    if (worst != 0)
        fprintf(stderr, "bw_cw_open: MSR 0x2ff0 does not gate uncore_%s box %d "
                "%s: it moved %" PRId64 " while frozen -- refusing the freeze "
                "switch\n", cw_pmu_name(wp), plat_imc_box_id(w->h[wp], wb),
                bw_cw_event_name(wp, we), worst);
    else if (cas <= 0 || m2m <= 0)
        fprintf(stderr, "bw_cw_open: an open %.0f ms window counted CAS_COUNT.RD "
                "%" PRId64 " and IMC_READS.ALL %" PRId64 " -- the counters are not "
                "live, refusing\n", w->chk.open_s * 1e3, cas, m2m);
    for (int p = 0; p < BW_CW_NPMU; p++) w->last[p] = c[p];
    return w->chk.ok ? 0 : -1;
}

bw_coldwin_t *bw_cw_open(int home_socket, int phase, int sw)
{
    if (phase < BW_CW_FLUSH || phase > BW_CW_CYCLE) {
        fprintf(stderr, "bw_cw_open: phase %d is not a counted window\n", phase);
        errno = EINVAL;
        return NULL;
    }
    if (sw != BW_CW_SW_FREEZE && sw != BW_CW_SW_IOCTL) {
        fprintf(stderr, "bw_cw_open: unknown switch %d\n", sw);
        errno = EINVAL;
        return NULL;
    }
    bw_coldwin_t *w = calloc(1, sizeof(*w));
    if (!w) { errno = ENOMEM; return NULL; }
    w->phase  = phase;
    w->home   = home_socket;
    w->sw     = sw;
    w->msr_fd = -1;
    w->msr_cpu = -1;
    for (int k = 0; k < BW_CW_NKIND; k++)
        for (int p = 0; p < BW_CW_NPMU; p++)
            for (int b = 0; b < PLAT_IMC_MAX_BOX; b++)
                for (int e = 0; e < PLAT_IMC_SLOTS; e++)
                    bw_cw_acc_init(&w->acc[k][p][b][e]);

    w->h[BW_CW_PMU_IMC] = plat_imc_open(home_socket, CW_IMC_EVTS, CW_NIMC);
    w->h[BW_CW_PMU_M2M] = plat_m2m_open(home_socket, CW_M2M_EVTS, CW_NM2M);
    for (int p = 0; p < BW_CW_NPMU; p++) {
        if (!w->h[p]) {
            fprintf(stderr, "bw_cw_open: no uncore_%s box opened on socket %d "
                    "(%s) -- refusing, a missing counter is not a zero\n",
                    cw_pmu_name(p), home_socket, strerror(errno));
            bw_cw_close(w);
            return NULL;
        }
        if (plat_imc_unavailable(w->h[p]) != 0) {
            fprintf(stderr, "bw_cw_open: %d (box, event) pair(s) of uncore_%s "
                    "failed to open on socket %d -- refusing (ds G1)\n",
                    plat_imc_unavailable(w->h[p]), cw_pmu_name(p), home_socket);
            bw_cw_close(w);
            return NULL;
        }
        w->live[p] = cw_live(w->h[p]);
    }

    if (sw == BW_CW_SW_FREEZE) {
        /* The msr write goes to the cpu perf itself uses for this package's
         * uncore boxes -- the first of its cpumask. */
        w->msr_cpu = plat_imc_box_cpu(w->h[BW_CW_PMU_IMC], 0);
        if (w->msr_cpu < 0 || open_msr_fd(&w->msr_fd, (uint32_t)w->msr_cpu) != 0) {
            fprintf(stderr, "bw_cw_open: cannot open /dev/cpu/%d/msr for the "
                    "freeze switch -- refusing\n", w->msr_cpu);
            w->msr_fd = -1;
            bw_cw_close(w);
            return NULL;
        }
        if (cw_check_freeze(w) != 0) {
            bw_cw_close(w);
            return NULL;
        }
    } else {
        /* perf opens an event ENABLED. Stop everything; reading a disabled
         * event returns its saved count without an IPI. */
        for (int p = 0; p < BW_CW_NPMU; p++)
            if (plat_imc_enable(w->h[p], 0) != w->live[p]) {
                fprintf(stderr, "bw_cw_open: PERF_EVENT_IOC_DISABLE reached "
                        "fewer than all %d uncore_%s fds -- refusing\n",
                        w->live[p], cw_pmu_name(p));
                bw_cw_close(w);
                return NULL;
            }
        cw_snap_all(w, w->last);
    }
    for (int p = 0; p < BW_CW_NPMU; p++)
        for (int b = 0; b < plat_imc_nbox(w->h[p]); b++)
            for (int e = 0; e < plat_imc_nevt(w->h[p]); e++)
                if (!w->last[p].read_ok[b][e]) {
                    fprintf(stderr, "bw_cw_open: baseline read failed on "
                            "uncore_%s box slot %d event %d -- refusing\n",
                            cw_pmu_name(p), b, e);
                    bw_cw_close(w);
                    return NULL;
                }
    cw_log(w, -1, 0, 0, w->last);
    return w;
}

void bw_cw_set_paired(bw_coldwin_t *w, int on) { if (w) w->paired = on ? 1 : 0; }
int  bw_cw_paired(const bw_coldwin_t *w)       { return w ? w->paired : 0; }

void bw_cw_edge(bw_coldwin_t *w, int k, int idle, uint64_t round)
{
    if (!w) return;
    const int act  = bw_cw_edge_action(w->phase, k);
    const int kind = bw_cw_kind_of(idle, round, w->paired);

    if (w->sw == BW_CW_SW_FREEZE) {
        if (act > 0) {
            w->t_open = cw_gate(w, 0);
        } else if (act < 0) {
            double t_close = cw_gate(w, 1);
            double ns = (t_close - w->t_open) * 1e9;
            w->pend_ns = ns > 0.0 ? (uint64_t)(ns + 0.5) : 0;
            w->pend = 1;
            w->pend_kind = kind;
        }
        /* The counters stay frozen from the close to the next round's open,
         * so every phase takes its snapshot HERE, at the end of the round:
         * the same place in every replay, whatever the phase. */
        if (k == 4 && w->pend) {
            plat_imc_status_t st[BW_CW_NPMU];
            cw_snap_all(w, st);
            cw_close_window(w, w->pend_kind, w->pend_ns ? w->pend_ns : 1, st);
            w->pend = 0;
        }
        return;
    }

    if (act > 0) {
        for (int p = 0; p < BW_CW_NPMU; p++)
            if (plat_imc_enable(w->h[p], 1) != w->live[p]) w->ioctl_short++;
        return;
    }
    if (act < 0) {
        /* Stop FIRST, then read: the snapshot must describe the window that
         * just closed, and the workers are parked, so nothing is missed
         * between the two except transactions already in flight. */
        for (int p = 0; p < BW_CW_NPMU; p++)
            if (plat_imc_enable(w->h[p], 0) != w->live[p]) w->ioctl_short++;
        plat_imc_status_t st[BW_CW_NPMU];
        cw_snap_all(w, st);
        cw_close_window(w, kind, 0, st);
    }
}

int bw_cw_phase(const bw_coldwin_t *w)  { return w ? w->phase : -1; }
int bw_cw_home(const bw_coldwin_t *w)   { return w ? w->home : -1; }
int bw_cw_switch(const bw_coldwin_t *w) { return w ? w->sw : -1; }

uint64_t bw_cw_windows(const bw_coldwin_t *w, int kind)
{
    return (w && kind >= 0 && kind < BW_CW_NKIND) ? w->nwin[kind] : 0;
}

uint64_t bw_cw_ioctl_short(const bw_coldwin_t *w)
{
    return w ? w->ioctl_short + w->snap_fail : 0;
}

int bw_cw_g1_ok(const bw_coldwin_t *w, double min_frac)
{
    if (!w || w->ioctl_short || w->snap_fail) return 0;
    if (w->sw == BW_CW_SW_FREEZE && !w->chk.ok) return 0;
    for (int p = 0; p < BW_CW_NPMU; p++) {
        if (plat_imc_unavailable(w->h[p]) != 0) return 0;
        for (int k = 0; k < BW_CW_NKIND; k++)
            for (int b = 0; b < plat_imc_nbox(w->h[p]); b++)
                for (int e = 0; e < plat_imc_nevt(w->h[p]); e++) {
                    const bw_cw_acc_t *a = &w->acc[k][p][b][e];
                    if (a->bad_windows || a->windows != w->nwin[k]) return 0;
                    if (a->windows && a->min_frac < min_frac) return 0;
                }
    }
    return 1;
}

int64_t bw_cw_sum_raw(const bw_coldwin_t *w, int kind, int pmu, int evt)
{
    if (!w || kind < 0 || kind >= BW_CW_NKIND || pmu < 0 || pmu >= BW_CW_NPMU ||
        evt < 0 || evt >= bw_cw_nevt(pmu)) return -1;
    int64_t s = 0;
    for (int b = 0; b < plat_imc_nbox(w->h[pmu]); b++)
        s += (int64_t)w->acc[kind][pmu][b][evt].raw;
    return s;
}

double bw_cw_mean_window_s(const bw_coldwin_t *w, int kind, int pmu, int evt)
{
    if (!w || kind < 0 || kind >= BW_CW_NKIND || pmu < 0 || pmu >= BW_CW_NPMU ||
        evt < 0 || evt >= bw_cw_nevt(pmu)) return 0.0;
    int nb = plat_imc_nbox(w->h[pmu]);
    if (nb <= 0) return 0.0;
    double s = 0.0;
    for (int b = 0; b < nb; b++)
        s += (double)w->acc[kind][pmu][b][evt].window_ns;
    return s / (double)nb / 1e9;
}

/* ---- writers -------------------------------------------------------------- */

int bw_cw_write_snaps_csv(const bw_coldwin_t *w, const char *path)
{
    if (!w || !path) return -1;
    FILE *f = fopen(path, "w");
    if (!f) { fprintf(stderr, "bw_cw: cannot write %s: %s\n", path, strerror(errno)); return -1; }
    fprintf(f, "kind,window,window_ns,pmu,socket,box_slot,box_id,event,raw,"
               "enabled_ns,running_ns,read_ok\n");
    for (size_t i = 0; i < w->nlog; i++) {
        const cw_snap_t *s = &w->log[i];
        const char *kind = (s->kind >= 0 && s->kind < BW_CW_NKIND)
                         ? CW_KIND_KEYS[s->kind] : "base";
        for (int p = 0; p < BW_CW_NPMU; p++)
            for (int b = 0; b < plat_imc_nbox(w->h[p]); b++)
                for (int e = 0; e < plat_imc_nevt(w->h[p]); e++)
                    fprintf(f, "%s,%" PRIu64 ",%" PRIu64 ",%s,%d,%d,%d,%s,%"
                            PRIu64 ",%" PRIu64 ",%" PRIu64 ",%d\n",
                            kind, s->window, s->window_ns, cw_pmu_name(p),
                            w->home, b, plat_imc_box_id(w->h[p], b),
                            bw_cw_event_name(p, e), s->st[p].raw[b][e],
                            s->st[p].enabled_ns[b][e], s->st[p].running_ns[b][e],
                            s->st[p].read_ok[b][e]);
    }
    int rc = ferror(f) ? -1 : 0;
    if (fclose(f) != 0) rc = -1;
    if (w->log_oom) {
        fprintf(stderr, "bw_cw: the snapshot trail ran out of memory; %s is "
                "TRUNCATED (the accumulators are complete)\n", path);
        rc = -1;
    }
    return rc;
}

static void cw_json_acc(FILE *f, const char *key, const bw_cw_acc_t *a)
{
    fprintf(f, "\"%s\": {\"raw\": %" PRIu64 ", \"window_ns\": %" PRIu64
               ", \"enabled_ns\": %" PRIu64 ", \"running_ns\": %" PRIu64
               ", \"windows\": %" PRIu64 ", \"bad_windows\": %" PRIu64
               ", \"min_frac\": ",
            key, a->raw, a->window_ns, a->enabled_ns, a->running_ns,
            a->windows, a->bad_windows);
    if (a->windows) fprintf(f, "%.6f}", a->min_frac);
    else            fprintf(f, "null}");
}

int bw_cw_json_counters(const bw_coldwin_t *w, FILE *f)
{
    if (!w || !f) return -1;
    fprintf(f, "\"switch\": \"%s\", \"switch_cpu\": %d, \"paired\": %d,\n",
            bw_cw_switch_name(w->sw), w->msr_cpu, w->paired);
    if (w->sw == BW_CW_SW_FREEZE)
        fprintf(f, "\"switch_check\": {\"frozen_s\": %.6f, \"frozen_max_delta\": "
                   "%" PRId64 ", \"open_s\": %.6f, \"open_cas_rd\": %" PRId64
                   ", \"open_m2m_rd\": %" PRId64 ", \"ok\": %d},\n",
                w->chk.frozen_s, w->chk.frozen_max, w->chk.open_s,
                w->chk.open_cas_rd, w->chk.open_m2m_rd, w->chk.ok);
    else
        fprintf(f, "\"switch_check\": null,\n");
    fprintf(f, "\"counters\": [");
    const int nkind = w->paired ? BW_CW_NKIND : 2;
    int first = 1;
    for (int p = 0; p < BW_CW_NPMU; p++) {
        const plat_imc_evt_t *t = cw_evts(p);
        for (int b = 0; b < plat_imc_nbox(w->h[p]); b++)
            for (int e = 0; e < plat_imc_nevt(w->h[p]); e++) {
                fprintf(f, "%s\n  {\"pmu\": \"%s\", \"socket\": %d, "
                           "\"box_slot\": %d, \"box_id\": %d, \"box_cpu\": %d, "
                           "\"event\": \"%s\", \"code\": \"0x%02x\", "
                           "\"umask\": \"0x%04x\", \"config\": \"0x%016" PRIx64
                           "\", \"available\": %d",
                        first ? "" : ",", cw_pmu_name(p), w->home, b,
                        plat_imc_box_id(w->h[p], b), plat_imc_box_cpu(w->h[p], b),
                        t[e].name, t[e].event, t[e].umask,
                        plat_imc_pack_config(&t[e]), plat_imc_ok(w->h[p], b, e));
                for (int k = 0; k < nkind; k++) {
                    fprintf(f, ", ");
                    cw_json_acc(f, CW_KIND_KEYS[k], &w->acc[k][p][b][e]);
                }
                fprintf(f, "}");
                first = 0;
            }
    }
    fprintf(f, "\n]");
    return ferror(f) ? -1 : 0;
}

/* ---- placement ------------------------------------------------------------ */

static int cw_read_int(const char *path, int *out)
{
    FILE *f = fopen(path, "r");
    if (!f) return -1;
    int ok = (fscanf(f, "%d", out) == 1);
    fclose(f);
    return ok ? 0 : -1;
}

int bw_cw_cpu_topo(int cpu, int *pkg, int *core)
{
    char p[160];
    int a = -1, c = -1;
    snprintf(p, sizeof(p),
             "/sys/devices/system/cpu/cpu%d/topology/physical_package_id", cpu);
    if (cw_read_int(p, &a) != 0) return -1;
    snprintf(p, sizeof(p), "/sys/devices/system/cpu/cpu%d/topology/core_id", cpu);
    if (cw_read_int(p, &c) != 0) return -1;
    if (pkg)  *pkg = a;
    if (core) *core = c;
    return 0;
}

int bw_cw_check_placement(const int *cpus, int n, int socket, int cond,
                          int *cond_pkg, char *why, size_t cap)
{
    if (why && cap) why[0] = 0;
    if (cond_pkg) *cond_pkg = -1;
    if (!cpus || n <= 0) {
        if (why) snprintf(why, cap, "no worker cpus");
        return -1;
    }
    int pk[512], co[512];
    if (n > 512) { if (why) snprintf(why, cap, "too many cpus"); return -1; }
    for (int i = 0; i < n; i++) {
        if (bw_cw_cpu_topo(cpus[i], &pk[i], &co[i]) != 0) {
            if (why) snprintf(why, cap, "cpu %d: topology unreadable", cpus[i]);
            return -1;
        }
        if (pk[i] != socket) {
            if (why) snprintf(why, cap, "worker cpu %d is on package %d, not the "
                              "requester package %d", cpus[i], pk[i], socket);
            return -1;
        }
        for (int j = 0; j < i; j++)
            if (pk[j] == pk[i] && co[j] == co[i]) {
                if (why) snprintf(why, cap, "worker cpus %d and %d are SMT "
                                  "siblings of one physical core", cpus[j], cpus[i]);
                return -1;
            }
    }
    int cp = -1, cc = -1;
    if (bw_cw_cpu_topo(cond, &cp, &cc) != 0) {
        if (why) snprintf(why, cap, "conductor cpu %d: topology unreadable", cond);
        return -1;
    }
    if (cond_pkg) *cond_pkg = cp;
    for (int i = 0; i < n; i++)
        if (pk[i] == cp && co[i] == cc) {
            if (why) snprintf(why, cap, "conductor cpu %d shares a physical core "
                              "with worker cpu %d", cond, cpus[i]);
            return -1;
        }
    return 0;
}
