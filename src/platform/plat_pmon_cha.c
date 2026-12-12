/**
 * File: src/platform/plat_pmon_cha.c
 * Author: Peichen Guo
 * Description:
 *   Implementation of the one CHA uncore-PMON path (see
 *   include/platform/plat_pmon_cha.h for WHY this module exists and for the
 *   48-bit read-back bug it fixes).
 *
 *   The logic here is lifted from the nine hand-copied blocks it replaces —
 *   src/lat_breakdown/cha_mesh_probe.c and src/lat_breakdown/tor_residency_probe.c
 *   are the clearest originals, src/sr_probe/hitme_warm_cold_probe.c is the one
 *   that already had the d48() mask. Nothing about the register programming
 *   changed; what changed is that the mask now applies to every caller.
 *
 *   Register layout (plat_msr.h): each CHA box is a 16-MSR window at
 *   CHA_PMON_MSR_ADDR_BASE + i*CHA_PMON_MSR_STRIDE, holding the unit control
 *   at +CHA_UNIT_CTRL_OFFSET, four counter controls at +CHA_CTRL_OFFSET, and
 *   four counters at +CHA_CTR_OFFSET.
 */

#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <time.h>
#include <errno.h>

#include "platform/plat_cpu.h"   /* int plat_cpu_first_of_pkg(int pkg); -1 if none */
#include "platform/plat_msr.h"
#include "platform/plat_pmon_cha.h"

/* UNCORE_RATIO_LIMIT. [6:0] = max ratio, [14:8] = min ratio, both in units of
 * 100 MHz. Not in plat_msr.h because it is a power-control MSR, not a PMON one;
 * it lives here because pinning it is part of taking a trustworthy CHA figure. */
#define UNCORE_RATIO_MSR   0x620u
#define UNCORE_RATIO_FIELD 0x7full

/* CHA counters are 48-bit; reads carry garbage above bit 47. */
#define CHA_CTR_MASK       ((1ULL << 48) - 1)

struct plat_cha {
    int      fd[PLAT_CHA_SOCKETS];
    int      nsock;                              /* sockets actually opened   */
    int      nevts;                              /* slots programmed, 0 = none */
    int      active[PLAT_CHA_SOCKETS][PLAT_CHA_MAX];
    int      nactive[PLAT_CHA_SOCKETS];
    uint64_t uncore_saved[PLAT_CHA_SOCKETS];
    int      uncore_pinned[PLAT_CHA_SOCKETS];
    int      tid;                                /* last FILTER0 tid, or -1  */
};

/* MSR window base of CHA @i. */
static inline uint32_t cha_base(int i)
{
    return CHA_PMON_MSR_ADDR_BASE + (uint32_t)i * CHA_PMON_MSR_STRIDE;
}

/* Defined with the programming code below; declared here because close() has
 * to clear the filter too. */
static void cha_write_filter0(int fd, int tid);

/* ------------------------------------------------------------------ open/close */

plat_cha_t *plat_cha_open(int nsock)
{
    if (nsock < 1) nsock = 1;
    if (nsock > PLAT_CHA_SOCKETS) nsock = PLAT_CHA_SOCKETS;

    plat_cha_t *h = calloc(1, sizeof(*h));
    if (!h) return NULL;
    for (int s = 0; s < PLAT_CHA_SOCKETS; s++) h->fd[s] = -1;
    /* calloc would leave this 0, and tid 0 is core 0 -- not "no filter". */
    h->tid = PLAT_CHA_TID_OFF;

    for (int s = 0; s < nsock; s++) {
        /* The CHA MSR space is package-scoped: any CPU of the package reaches
         * the same boxes, but a CPU of the WRONG package reaches that other
         * package's boxes and silently mislabels every figure. */
        int cpu = plat_cpu_first_of_pkg(s);
        if (cpu < 0) goto fail;
        if (open_msr_fd(&h->fd[s], (uint32_t)cpu) < 0) goto fail;
        h->nsock = s + 1;
    }
    return h;

fail:
    for (int s = 0; s < PLAT_CHA_SOCKETS; s++)
        if (h->fd[s] >= 0) close(h->fd[s]);
    free(h);
    return NULL;
}

void plat_cha_close(plat_cha_t *h)
{
    if (!h) return;
    plat_cha_uncore_restore(h);
    /* Clear the thread/core-ID filter. Leaving a tid behind is the FILTER0
     * twin of leaving the freeze bit set: every later reader of these boxes,
     * including `perf`, silently gets ONE core's counts. */
    for (int s = 0; s < h->nsock; s++)
        if (h->fd[s] >= 0) cha_write_filter0(h->fd[s], PLAT_CHA_TID_OFF);
    /* Leave the shutter OPEN. A frozen global PMON bit outlives this process
     * and zeroes every uncore counter the machine has until someone clears it
     * by hand — see the header comment. */
    plat_cha_shutter(h, 0);
    for (int s = 0; s < PLAT_CHA_SOCKETS; s++)
        if (h->fd[s] >= 0) close(h->fd[s]);
    free(h);
}

/* ------------------------------------------------------------------ programming */

int plat_cha_program(plat_cha_t *h, const plat_cha_evt_t *evts, int nevts)
{
    return plat_cha_program_tid(h, evts, nevts, PLAT_CHA_TID_OFF);
}

int plat_cha_tid_written(const plat_cha_t *h)
{
    return h ? h->tid : PLAT_CHA_TID_OFF;
}

/* Write FILTER0 on every CHA of @sock -- the tid when one was asked for, ZERO
 * when not.
 *
 * THE UNCONDITIONAL ZERO IS THE POINT.  FILTER0 is sticky package state that
 * counter programming does not touch, so a tid left behind by an earlier run
 * makes the NEXT tool -- ours or `perf` -- report one core's counts with no
 * error anywhere (plat_msr.h, ds §9 rule 1).  Writing it every time turns the
 * register from "whatever the last owner left" into a known value.
 *
 * Absent CHAs return EIO on the write, exactly as their counter registers do;
 * that is the same known noise PLAT_CHA_MAX = 64 already produces on a 32-box
 * socket, and it is not an error to report. */
static void cha_write_filter0(int fd, int tid)
{
    uint64_t v = tid < 0 ? 0ULL : ((uint64_t)tid & CHA_FILTER0_TID_MASK);
    for (int i = 0; i < PLAT_CHA_MAX; i++)
        write_msr(fd, cha_base(i) + CHA_FILTER0_OFFSET, v);
}

int plat_cha_program_tid(plat_cha_t *h, const plat_cha_evt_t *evts, int nevts,
                         int tid)
{
    if (!h || !evts) return -1;
    if (nevts < 1 || nevts > PLAT_CHA_SLOTS) return -1;
    if (tid > (int)CHA_FILTER0_TID_MASK) return -1;
    if (tid < 0) tid = PLAT_CHA_TID_OFF;

    int total = 0;
    for (int s = 0; s < h->nsock; s++) {
        int fd = h->fd[s];

        /* Freeze BEFORE touching any control. Writing a control register while
         * the box counts leaves it half-programmed for however long the write
         * loop takes (60 CHAs x 4 preads is milliseconds). */
        pmon_freeze_all(fd, 1);

        /* BEFORE the controls: with tid_en about to be set, a control write
         * that lands while FILTER0 still holds the previous owner's value
         * would count the wrong core for the width of this loop. */
        cha_write_filter0(fd, tid);

        h->nactive[s] = 0;
        for (int i = 0; i < PLAT_CHA_MAX; i++) {
            uint32_t base = cha_base(i);
            pmon_reset_controls(fd, base + CHA_UNIT_CTRL_OFFSET);
            pmon_reset_counters(fd, base + CHA_UNIT_CTRL_OFFSET);

            for (int e = 0; e < PLAT_CHA_SLOTS; e++) {
                uint64_t ctl = 0;
                if (e < nevts) {
                    ctl |= ((uint64_t)evts[e].event << PMON_CTL_EV_SEL_SHIFT)
                           & PMON_CTL_EV_SEL_MASK;
                    ctl |= ((uint64_t)evts[e].umask << PMON_CTL_UMASK_SHIFT)
                           & PMON_CTL_UMASK_MASK;
                    /* Verbatim: the caller pre-shifted it (TOR_XTRA_* are raw
                     * [57:32] values shifted by TOR_XTRA_SHIFT). */
                    ctl |= evts[e].umask_ext;
                    /* One tid for the whole group, or none -- the ds's rule
                     * (§5: "a pass is either all-tid or no-tid, one value"),
                     * enforced here rather than trusted to four slots. */
                    if (tid >= 0) ctl |= CHA_PMON_CTL_TID_EN_MASK;
                    ctl |= PMON_CTL_RST_MASK;    /* start this counter at 0 */
                }
                /* Unused slots are written 0 so a later snapshot cannot pick up
                 * whatever the previous owner of this box had programmed. */
                write_msr(fd, base + CHA_CTRL_OFFSET + (uint32_t)e, ctl);
            }

            /* Existence test: a disabled or absent slice reads its control
             * back as 0 even though the write was accepted. Slot 0 is always
             * programmed nonzero above (event 0 with umask 0 would be the one
             * exception, and no real event is 0/0). */
            h->active[s][i] = (read_msr(fd, base + CHA_CTRL_OFFSET) != 0);
            if (h->active[s][i]) h->nactive[s]++;
        }
        total += h->nactive[s];
    }
    h->nevts = nevts;
    h->tid   = tid;
    return total;
}

void plat_cha_shutter(plat_cha_t *h, int closed)
{
    if (!h) return;
    for (int s = 0; s < h->nsock; s++)
        plat_cha_shutter_socket(h, s, closed, NULL);
}

int plat_cha_set_access_cpu(plat_cha_t *h, int sock, int cpu)
{
    if (!h || sock < 0 || sock >= h->nsock || plat_cpu_pkg(cpu) != sock) {
        errno = EINVAL;
        return -1;
    }
    int fd;
    if (open_msr_fd(&fd, (uint32_t)cpu) < 0) return -1;
    close(h->fd[sock]);
    h->fd[sock] = fd;
    return 0;
}

int plat_cha_shutter_socket(plat_cha_t *h, int sock, int closed,
                            plat_cha_boundary_t *boundary)
{
    if (boundary) memset(boundary, 0, sizeof(*boundary));
    if (!h || sock < 0 || sock >= h->nsock) { errno = EINVAL; return -1; }
    struct timespec a, b;
    if (boundary) clock_gettime(CLOCK_MONOTONIC, &a);
    int rc = write_msr(h->fd[sock], PMON_GBL_CTL_FRZ_ALL_ADDR,
                       closed ? PMON_GBL_CTL_FRZ_ALL_MASK : 0);
    if (boundary) {
        clock_gettime(CLOCK_MONOTONIC, &b);
        uint64_t start = (uint64_t)a.tv_sec * 1000000000ull + a.tv_nsec;
        uint64_t end = (uint64_t)b.tv_sec * 1000000000ull + b.tv_nsec;
        boundary->span_ns = end - start;
        boundary->midpoint_ns = start + (end - start) / 2;
    }
    return rc;
}

/* ------------------------------------------------------------------ snapshot */

void plat_cha_snap(plat_cha_t *h, plat_cha_snap_t *out)
{
    if (!out) return;
    memset(out, 0, sizeof(*out));
    if (!h) return;

    for (int s = 0; s < h->nsock; s++)
        for (int i = 0; i < PLAT_CHA_MAX; i++) {
            if (!h->active[s][i]) continue;
            uint32_t base = cha_base(i);
            /* Only the programmed slots: each read is a ~1 us pread, and an
             * unprogrammed counter carries no information anyway. */
            for (int e = 0; e < h->nevts; e++)
                out->c[s][i][e] = read_msr(h->fd[s],
                                           base + CHA_CTR_OFFSET + (uint32_t)e);
        }
}

void plat_cha_snap_slot(plat_cha_t *h, int sock, int slot, uint64_t *out)
{
    if (!out) return;
    for (int i = 0; i < PLAT_CHA_MAX; i++) out[i] = 0;
    if (!h || sock < 0 || sock >= h->nsock || slot < 0 || slot >= h->nevts)
        return;
    for (int i = 0; i < PLAT_CHA_MAX; i++) {
        if (!h->active[sock][i]) continue;
        out[i] = read_msr(h->fd[sock],
                          cha_base(i) + CHA_CTR_OFFSET + (uint32_t)slot);
    }
}

/* ------------------------------------------------------------------ pure math */

uint64_t plat_cha_read_one(plat_cha_t *h, int sock, int cha, int slot)
{
    if (!h || sock < 0 || sock >= h->nsock || cha < 0 || cha >= PLAT_CHA_MAX ||
        slot < 0 || slot >= h->nevts || !h->active[sock][cha])
        return 0;
    return read_msr(h->fd[sock], cha_base(cha) + CHA_CTR_OFFSET + (uint32_t)slot);
}

void plat_cha_delta(const plat_cha_snap_t *a, const plat_cha_snap_t *b,
                    plat_cha_delta_t *out)
{
    if (!out) return;
    memset(out, 0, sizeof(*out));
    if (!a || !b) return;

    for (int s = 0; s < PLAT_CHA_SOCKETS; s++)
        for (int i = 0; i < PLAT_CHA_MAX; i++)
            for (int e = 0; e < PLAT_CHA_SLOTS; e++) {
                /* Mask BOTH sides to the architectural 48 bits first: the
                 * upper 16 bits of a CHA read-back are garbage, and
                 * subtracting them raw is the bug this module exists to kill. */
                uint64_t va = a->c[s][i][e] & CHA_CTR_MASK;
                uint64_t vb = b->c[s][i][e] & CHA_CTR_MASK;
                /* Clamp: a counter never does negative work. Backwards means a
                 * glitch, a reset, or another programmer — never a datum. */
                out->d[s][i][e] = (vb >= va) ? (int64_t)(vb - va) : 0;
            }
}

int64_t plat_cha_sum(const plat_cha_delta_t *d, int sock, int slot)
{
    if (!d) return 0;
    if (sock < 0 || sock >= PLAT_CHA_SOCKETS) return 0;
    if (slot < 0 || slot >= PLAT_CHA_SLOTS)   return 0;

    int64_t t = 0;
    for (int i = 0; i < PLAT_CHA_MAX; i++)
        t += d->d[sock][i][slot];
    return t;
}

int64_t plat_cha_at(const plat_cha_delta_t *d, int sock, int cha, int slot)
{
    if (!d) return 0;
    if (sock < 0 || sock >= PLAT_CHA_SOCKETS) return 0;
    if (cha  < 0 || cha  >= PLAT_CHA_MAX)     return 0;
    if (slot < 0 || slot >= PLAT_CHA_SLOTS)   return 0;
    return d->d[sock][cha][slot];
}

int plat_cha_nactive(const plat_cha_t *h, int sock)
{
    if (!h) return 0;
    if (sock < 0 || sock >= PLAT_CHA_SOCKETS) return 0;
    if (sock >= h->nsock) return 0;
    return h->nactive[sock];
}

int plat_cha_active_list(const plat_cha_t *h, int sock, int *out, int max)
{
    int n = 0;
    if (!h || !out || max <= 0) return 0;
    if (sock < 0 || sock >= PLAT_CHA_SOCKETS) return 0;
    if (sock >= h->nsock) return 0;
    for (int i = 0; i < PLAT_CHA_MAX && n < max; i++)
        if (h->active[sock][i]) out[n++] = i;
    return n;
}

/* ------------------------------------------------------------------ uncore DVFS */

void plat_cha_uncore_pin(plat_cha_t *h, uint64_t ratio)
{
    if (!h) return;
    for (int s = 0; s < h->nsock; s++) {
        uint64_t v = read_msr(h->fd[s], UNCORE_RATIO_MSR);
        if (!h->uncore_pinned[s]) {
            /* Save only the FIRST time: a second pin must not record the
             * already-pinned value as the thing to restore. */
            h->uncore_saved[s]  = v;
            h->uncore_pinned[s] = 1;
        }
        uint64_t r = ratio ? (ratio & UNCORE_RATIO_FIELD) : (v & UNCORE_RATIO_FIELD);
        uint64_t nv = (v & ~(UNCORE_RATIO_FIELD | (UNCORE_RATIO_FIELD << 8)))
                      | r | (r << 8);            /* min = max = r */
        write_msr(h->fd[s], UNCORE_RATIO_MSR, nv);
    }
}

void plat_cha_uncore_restore(plat_cha_t *h)
{
    if (!h) return;
    for (int s = 0; s < h->nsock; s++) {
        if (!h->uncore_pinned[s]) continue;
        write_msr(h->fd[s], UNCORE_RATIO_MSR, h->uncore_saved[s]);
        h->uncore_pinned[s] = 0;
    }
}

/* ---------------------------------------------- handle-free uncore pin ---- */
/* Process-global state for plat_uncore_pin_all(). One fd + saved ratio per
 * package. Deliberately static: the pin is machine state, not per-object
 * state, so two handles in one process pinning "independently" would be a lie
 * either way -- better one owner that pairs correctly. */
static int      g_unc_fd[PLAT_CHA_SOCKETS]    = { -1, -1 };
static uint64_t g_unc_saved[PLAT_CHA_SOCKETS];
static int      g_unc_pinned[PLAT_CHA_SOCKETS];

int plat_uncore_pin_all(uint64_t ratio)
{
    int rc = 0;
    for (int s = 0; s < PLAT_CHA_SOCKETS; s++) {
        if (g_unc_fd[s] < 0) {
            int cpu = plat_cpu_first_of_pkg(s);
            if (cpu < 0) continue;                 /* package absent: not an error */
            if (open_msr_fd(&g_unc_fd[s], (uint32_t)cpu) != 0) { rc = -1; continue; }
        }
        uint64_t v = read_msr(g_unc_fd[s], UNCORE_RATIO_MSR);
        if (!g_unc_pinned[s]) {
            g_unc_saved[s]  = v;
            g_unc_pinned[s] = 1;
        }
        uint64_t r  = ratio ? (ratio & UNCORE_RATIO_FIELD) : (v & UNCORE_RATIO_FIELD);
        uint64_t nv = (v & ~(UNCORE_RATIO_FIELD | (UNCORE_RATIO_FIELD << 8)))
                      | r | (r << 8);              /* min = max = r */
        if (write_msr(g_unc_fd[s], UNCORE_RATIO_MSR, nv) != 0) rc = -1;
    }
    return rc;
}

void plat_uncore_restore_all(void)
{
    for (int s = 0; s < PLAT_CHA_SOCKETS; s++) {
        if (!g_unc_pinned[s] || g_unc_fd[s] < 0) continue;
        write_msr(g_unc_fd[s], UNCORE_RATIO_MSR, g_unc_saved[s]);
        g_unc_pinned[s] = 0;
    }
}
