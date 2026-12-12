/**
 * File: src/platform/plat_pmon_sampler.c
 * Author: Peichen Guo
 * Description:
 *   Implementation of plat_pmon_sampler.h — the periodic CHA uncore sampler.
 *
 *   Programs the same CHA event set as the original cha_monitor binary
 *   (kept here so the two binaries stay in lock-step). Sampling runs in
 *   a pthread; the creator reads end-of-window totals via
 *   plat_cha_sampler_snapshot(). Per-interval rows are written to the optional
 *   row_log FILE* — matches the table format the standalone binary used
 *   to print to stdout.
 *
 *   The event table is per-monitor (plat_cha_sampler_start_ex) so a caller can
 *   swap in its own group of ≤4 events; plat_cha_sampler_start() keeps the
 *   historical four so existing callers see identical output. Only 4
 *   counters exist per CHA box, hence the PLAT_CHA_SAMPLER_MAX_EVENTS cap.
 */

#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include "platform/plat_pmon_sampler.h"
#include "platform/plat_msr.h"
#include "platform/plat_log.h"

#define CHA_NUM_COUNTER_SLOTS 4
#define CHA_CTL_SLOT(slot) ((uint32_t)(0x02 + (slot)))
#define CHA_CTR_SLOT(slot) ((uint32_t)(0x08 + (slot)))

/* Event encodings cross-checked against `perf stat -vv`. Must stay in
 * sync with the standalone cha_monitor's table (see git history). */
static const plat_cha_sampler_evt_t g_default_events[] = {
    { "SNOOPS_SENT.ALL",     CHA_EV_SNOOPS_SENT, 0x01, 0                       },
    { "DIR_LOOKUP.SNP",      CHA_EV_DIR_LOOKUP,  0x01, 0                       },
    { "TOR_INSERTS.IA",      CHA_EV_TOR_INSERTS, 0x01, 0x00c001ff00000000ULL   },
    { "TOR_INSERTS.IA_MISS", CHA_EV_TOR_INSERTS, 0x01, 0x00c001fe00000000ULL   },
};
#define CHA_MON_NUM_DEFAULT_EVENTS \
        ((int)(sizeof(g_default_events)/sizeof(g_default_events[0])))
_Static_assert(CHA_MON_NUM_DEFAULT_EVENTS <= PLAT_CHA_SAMPLER_MAX_EVENTS,
               "g_default_events overflows snapshot buffer");

/* 48-bit architectural width of a CHA PMON counter. */
/* The mask now lives in the header, because a caller that differences a
 * per-CHA read-out needs the same rule (plat_cha_sampler_read_now_percha). */
#define PLAT_CHA_CTR_MASK PLAT_CHA_SAMPLER_CTR_MASK

struct plat_cha_sampler {
    int        cores[PLAT_CHA_SAMPLER_MAX_SOCKETS];
    int        fds  [PLAT_CHA_SAMPLER_MAX_SOCKETS];
    int        num_sockets;
    int        interval_ms;
    FILE      *row_log;

    /* Caller-owned table; must outlive the monitor (see cha_mon.h). */
    const plat_cha_sampler_evt_t *evts;
    int                  nevts;

    pthread_t  thr;
    int        thr_started;
    _Atomic int stop;

    /* FILTER0 tid this monitor was programmed with, or
     * PLAT_CHA_SAMPLER_TID_OFF. Kept so the manifest can say whether a column
     * is a class average or one core's traffic. */
    int        tid;
    int        nactive[PLAT_CHA_SAMPLER_MAX_SOCKETS];
    /* WHICH boxes, not just how many.  An absent or disabled slice reads its
     * slot-0 control back as 0 and is skipped, and there is no guarantee the
     * survivors are 0..n-1 -- a caller that assumed so would fold a dead
     * box's zeros into a control mean and leave a live box out of it. */
    int        active_id[PLAT_CHA_SAMPLER_MAX_SOCKETS][PLAT_CHA_SAMPLER_MAX_CHA];

    /* Last-sample totals, protected by a mutex so the creator's
     * snapshot is consistent. */
    pthread_mutex_t totals_mu;
    uint64_t        totals[PLAT_CHA_SAMPLER_MAX_SOCKETS][PLAT_CHA_SAMPLER_MAX_EVENTS];
};

/* ------ MSR programming helpers (mirrors cha_monitor.c) ----------- */

static int check_msr_available(int cpu)
{
    char path[64];
    snprintf(path, sizeof(path), "/dev/cpu/%d/msr", cpu);
    struct stat st;
    if (stat(path, &st) != 0) {
        fprintf(stderr,
            "[cha_sampler] %s not found.\n"
            "  Run: sudo modprobe msr\n", path);
        return -1;
    }
    if (access(path, R_OK | W_OK) != 0) {
        fprintf(stderr,
            "[cha_sampler] %s exists but not RW-accessible; re-run with sudo.\n",
            path);
        return -1;
    }
    return 0;
}

static int cpu_to_socket(int cpu)
{
    char path[128];
    snprintf(path, sizeof(path),
             "/sys/devices/system/cpu/cpu%d/topology/physical_package_id", cpu);
    FILE *fp = fopen(path, "r");
    if (!fp) return -1;
    int s = -1;
    if (fscanf(fp, "%d", &s) != 1) s = -1;
    fclose(fp);
    return s;
}

static int program_socket(int fd, const plat_cha_sampler_evt_t *evts, int nevts,
                          int tid, int *ids)
{
    int active = 0;
    pmon_freeze_all(fd, 1);

    for (int i = 0; i < NUM_CHA; i++) {
        uint32_t base = CHA_PMON_MSR_ADDR_BASE + (uint32_t)i * CHA_PMON_MSR_STRIDE;

        pmon_reset_controls(fd, base + CHA_UNIT_CTRL_OFFSET);
        pmon_reset_counters(fd, base + CHA_UNIT_CTRL_OFFSET);

        /* FILTER0 BEFORE the controls. With tid_en about to be set, a control
         * write that lands while FILTER0 still holds the previous owner's
         * value counts the wrong core for the width of this loop -- the
         * "classic silent zero" plat_msr.h names: the enable bit and the tid
         * field must be consistent at every instant, not merely at the end.
         * tid < 0 writes ZERO, which is what an unfiltered box wants. */
        write_msr(fd, base + CHA_FILTER0_OFFSET,
                  tid < 0 ? 0ULL : ((uint64_t)tid & CHA_FILTER0_TID_MASK));

        for (int e = 0; e < nevts; e++) {
            uint64_t ctl = 0;
            ctl |= ((uint64_t)evts[e].event << PMON_CTL_EV_SEL_SHIFT)
                   & PMON_CTL_EV_SEL_MASK;
            ctl |= ((uint64_t)evts[e].umask << PMON_CTL_UMASK_SHIFT)
                   & PMON_CTL_UMASK_MASK;
            ctl |= evts[e].umask_ext;
            if (tid >= 0) ctl |= CHA_PMON_CTL_TID_EN_MASK;
            ctl |= PMON_CTL_RST_MASK;
            write_msr(fd, base + CHA_CTL_SLOT(e), ctl);
        }
        if (read_msr(fd, base + CHA_CTL_SLOT(0)) == 0) continue;
        if (ids && active < PLAT_CHA_SAMPLER_MAX_CHA) ids[active] = i;
        active++;
    }
    return active;
}

static uint64_t sum_event(int fd, int slot)
{
    uint64_t total = 0;
    for (int i = 0; i < NUM_CHA; i++) {
        uint32_t base = CHA_PMON_MSR_ADDR_BASE + (uint32_t)i * CHA_PMON_MSR_STRIDE;
        total += read_msr(fd, base + CHA_CTR_SLOT(slot));
    }
    return total;
}

/* ------ Sampling thread ------------------------------------------ */

static void *sampler_thread(void *arg)
{
    plat_cha_sampler_t *m = (plat_cha_sampler_t *)arg;

    uint64_t prev[PLAT_CHA_SAMPLER_MAX_SOCKETS][PLAT_CHA_SAMPLER_MAX_EVENTS] = {{0}};
    uint64_t curr[PLAT_CHA_SAMPLER_MAX_SOCKETS][PLAT_CHA_SAMPLER_MAX_EVENTS] = {{0}};

    struct timespec t0;
    clock_gettime(CLOCK_MONOTONIC, &t0);

    while (!atomic_load_explicit(&m->stop, memory_order_acquire)) {
        /* Sleep in slices rather than one long usleep. A caller that wants the
         * sampler effectively dormant (see cha_mon_read_now) sets an interval
         * longer than its whole measurement window; with a single usleep,
         * cha_mon_stop's join would then block for that entire interval. */
        int slept = 0;
        while (slept < m->interval_ms &&
               !atomic_load_explicit(&m->stop, memory_order_acquire)) {
            int slice = m->interval_ms - slept;
            if (slice > 10) slice = 10;
            usleep((useconds_t)slice * 1000);
            slept += slice;
        }
        if (atomic_load_explicit(&m->stop, memory_order_acquire)) break;

        struct timespec now;
        clock_gettime(CLOCK_MONOTONIC, &now);
        double t_total = (now.tv_sec - t0.tv_sec)
                       + (now.tv_nsec - t0.tv_nsec) / 1e9;

        for (int s = 0; s < m->num_sockets; s++)
            for (int e = 0; e < m->nevts; e++)
                curr[s][e] = sum_event(m->fds[s], e);

        if (m->row_log) {
            fprintf(m->row_log, "%6.2f |", t_total);
            for (int s = 0; s < m->num_sockets; s++) {
                for (int e = 0; e < m->nevts; e++) {
                    /* Mask to 48 bits before differencing: CHA counter
                     * read-backs on this part glitch with bit-55 garbage, and
                     * a single glitched sample would otherwise add an
                     * astronomical value to the running total for the rest of
                     * the capture. Same rule as plat_cha_delta(). */
                    uint64_t d = (curr[s][e] & PLAT_CHA_CTR_MASK)
                               - (prev[s][e] & PLAT_CHA_CTR_MASK);
                    d &= PLAT_CHA_CTR_MASK;   /* wrap stays a small positive */
                    fprintf(m->row_log, " %23lu ", (unsigned long)d);
                }
            }
            fprintf(m->row_log, "\n");
            fflush(m->row_log);
        }

        pthread_mutex_lock(&m->totals_mu);
        memcpy(m->totals, curr, sizeof(curr));
        pthread_mutex_unlock(&m->totals_mu);

        memcpy(prev, curr, sizeof(prev));
    }
    return NULL;
}

/* ------ Public API ------------------------------------------------ */

plat_cha_sampler_t *plat_cha_sampler_start(const plat_cha_sampler_cfg_t *cfg)
{
    return plat_cha_sampler_start_ex(cfg, g_default_events, CHA_MON_NUM_DEFAULT_EVENTS);
}

plat_cha_sampler_t *plat_cha_sampler_start_ex(const plat_cha_sampler_cfg_t *cfg,
                            const plat_cha_sampler_evt_t *evts, int nevts)
{
    /* ONE start path. The unfiltered case is the tid'd one with the filter
     * off, exactly as plat_cha_program() is plat_cha_program_tid(..., -1). */
    return plat_cha_sampler_start_tid(cfg, evts, nevts,
                                      PLAT_CHA_SAMPLER_TID_OFF);
}

plat_cha_sampler_t *plat_cha_sampler_start_tid(const plat_cha_sampler_cfg_t *cfg,
                            const plat_cha_sampler_evt_t *evts, int nevts,
                            int tid)
{
    if (!cfg || cfg->interval_ms < 10) { errno = EINVAL; return NULL; }
    if (tid > (int)CHA_FILTER0_TID_MASK) { errno = EINVAL; return NULL; }
    if (tid < 0) tid = PLAT_CHA_SAMPLER_TID_OFF;
    if (!evts || nevts < 1 || nevts > PLAT_CHA_SAMPLER_MAX_EVENTS) {
        errno = EINVAL; return NULL;
    }

    plat_cha_sampler_t *m = calloc(1, sizeof(*m));
    if (!m) { errno = ENOMEM; return NULL; }
    m->evts        = evts;
    m->nevts       = nevts;
    m->cores[0]    = cfg->core_s0;
    m->cores[1]    = cfg->core_s1;
    m->interval_ms = cfg->interval_ms;
    m->row_log     = cfg->row_log;
    m->tid         = tid;
    m->fds[0] = m->fds[1] = -1;
    atomic_store(&m->stop, 0);
    pthread_mutex_init(&m->totals_mu, NULL);

    /* Socket count: skip socket 1 if core_s1<0 or it's on the same
     * package as core_s0. */
    if (cfg->core_s1 < 0) {
        m->num_sockets = 1;
    } else {
        int s0 = cpu_to_socket(cfg->core_s0);
        int s1 = cpu_to_socket(cfg->core_s1);
        m->num_sockets = (s0 >= 0 && s0 == s1) ? 1 : 2;
    }

    for (int s = 0; s < m->num_sockets; s++) {
        if (check_msr_available(m->cores[s]) != 0) goto fail;
        if (open_msr_fd(&m->fds[s], m->cores[s]) != 0) {
            fprintf(stderr, "[cha_sampler] open_msr_fd(core=%d) failed\n",
                    m->cores[s]);
            goto fail;
        }
    }

    for (int s = 0; s < m->num_sockets; s++)
        m->nactive[s] = program_socket(m->fds[s], m->evts, m->nevts, m->tid,
                                       m->active_id[s]);

    /* Optional header into the row log. */
    if (m->row_log && cfg->row_log_header) {
        fprintf(m->row_log, "\n  t(s) |");
        for (int s = 0; s < m->num_sockets; s++)
            for (int e = 0; e < m->nevts; e++)
                fprintf(m->row_log, " %5sS%d.%-18s", "", s, m->evts[e].name);
        fprintf(m->row_log, "\n-------+");
        for (int s = 0; s < m->num_sockets; s++)
            for (int e = 0; e < m->nevts; e++)
                fprintf(m->row_log, "-------------------------");
        fprintf(m->row_log, "\n");
        fflush(m->row_log);
    }

    for (int s = 0; s < m->num_sockets; s++) pmon_freeze_all(m->fds[s], 0);

    if (pthread_create(&m->thr, NULL, sampler_thread, m) != 0) {
        for (int s = 0; s < m->num_sockets; s++) pmon_freeze_all(m->fds[s], 1);
        goto fail;
    }
    m->thr_started = 1;
    return m;

fail:
    for (int s = 0; s < PLAT_CHA_SAMPLER_MAX_SOCKETS; s++)
        if (m->fds[s] >= 0) close(m->fds[s]);
    pthread_mutex_destroy(&m->totals_mu);
    free(m);
    return NULL;
}

int plat_cha_sampler_stop(plat_cha_sampler_t *m)
{
    if (!m) return 0;
    /* CLEAR FILTER0 ON THE WAY OUT.  A tid left armed is the FILTER0 twin of
     * leaving the freeze bit set: every later reader of these boxes -- the
     * next experiment, or plain `perf` -- silently gets ONE core's counts,
     * with no diagnostic anywhere.  plat_cha_close() has done this since the
     * tid support was added; the sampler had the same obligation and not the
     * same code.  Unconditional, because a monitor that was never given a tid
     * still cannot know what the PREVIOUS owner of the boxes left there. */
    for (int s = 0; s < m->num_sockets; s++) {
        if (m->fds[s] < 0) continue;
        for (int i = 0; i < NUM_CHA; i++)
            write_msr(m->fds[s],
                      CHA_PMON_MSR_ADDR_BASE + (uint32_t)i * CHA_PMON_MSR_STRIDE
                      + CHA_FILTER0_OFFSET, 0ULL);
    }
    m->tid = PLAT_CHA_SAMPLER_TID_OFF;
    if (m->thr_started) {
        atomic_store_explicit(&m->stop, 1, memory_order_release);
        pthread_join(m->thr, NULL);
        m->thr_started = 0;
    }
    for (int s = 0; s < m->num_sockets; s++) {
        if (m->fds[s] >= 0) {
            pmon_freeze_all(m->fds[s], 1);
            /* Final sample so snapshot reflects end-of-window totals
             * even if the sampler thread didn't tick after the last
             * usleep. */
            uint64_t snap[PLAT_CHA_SAMPLER_MAX_SOCKETS][PLAT_CHA_SAMPLER_MAX_EVENTS] = {{0}};
            pthread_mutex_lock(&m->totals_mu);
            memcpy(snap, m->totals, sizeof(snap));
            pthread_mutex_unlock(&m->totals_mu);
            for (int e = 0; e < m->nevts; e++)
                snap[s][e] = sum_event(m->fds[s], e);
            pthread_mutex_lock(&m->totals_mu);
            memcpy(m->totals, snap, sizeof(snap));
            pthread_mutex_unlock(&m->totals_mu);
            close(m->fds[s]);
            m->fds[s] = -1;
        }
    }
    pthread_mutex_destroy(&m->totals_mu);
    free(m);
    return 0;
}

int  plat_cha_sampler_nsockets(const plat_cha_sampler_t *m) { return m ? m->num_sockets : 0; }

/* NULL @m falls back to the default table: src/tools/cha_monitor_main.c prints the
 * event names AFTER plat_cha_sampler_stop() has freed the monitor. */
int  plat_cha_sampler_nevents (const plat_cha_sampler_t *m)
{
    return m ? m->nevts : CHA_MON_NUM_DEFAULT_EVENTS;
}

const char *plat_cha_sampler_event_name(const plat_cha_sampler_t *m, int e)
{
    const plat_cha_sampler_evt_t *tab = m ? m->evts  : g_default_events;
    int                  n   = m ? m->nevts : CHA_MON_NUM_DEFAULT_EVENTS;
    if (e < 0 || e >= n) return "?";
    return tab[e].name;
}

void plat_cha_sampler_read_now(plat_cha_sampler_t *m,
                      uint64_t out[PLAT_CHA_SAMPLER_MAX_SOCKETS][PLAT_CHA_SAMPLER_MAX_EVENTS])
{
    if (!out) return;
    memset(out, 0, sizeof(uint64_t) * PLAT_CHA_SAMPLER_MAX_SOCKETS * PLAT_CHA_SAMPLER_MAX_EVENTS);
    if (!m) return;
    for (int s = 0; s < m->num_sockets; s++) {
        if (m->fds[s] < 0) continue;
        for (int e = 0; e < m->nevts; e++)
            out[s][e] = sum_event(m->fds[s], e);
    }
    pthread_mutex_lock(&m->totals_mu);
    memcpy(m->totals, out,
           sizeof(uint64_t) * PLAT_CHA_SAMPLER_MAX_SOCKETS * PLAT_CHA_SAMPLER_MAX_EVENTS);
    pthread_mutex_unlock(&m->totals_mu);
}

void plat_cha_sampler_read_now_percha(plat_cha_sampler_t *m,
        uint64_t out[PLAT_CHA_SAMPLER_MAX_SOCKETS][PLAT_CHA_SAMPLER_MAX_CHA]
                    [PLAT_CHA_SAMPLER_MAX_EVENTS])
{
    if (!out) return;
    memset(out, 0, sizeof(uint64_t) * PLAT_CHA_SAMPLER_MAX_SOCKETS
                   * PLAT_CHA_SAMPLER_MAX_CHA * PLAT_CHA_SAMPLER_MAX_EVENTS);
    if (!m) return;
    for (int s = 0; s < m->num_sockets; s++) {
        if (m->fds[s] < 0) continue;
        for (int i = 0; i < NUM_CHA && i < PLAT_CHA_SAMPLER_MAX_CHA; i++) {
            uint32_t base = CHA_PMON_MSR_ADDR_BASE
                          + (uint32_t)i * CHA_PMON_MSR_STRIDE;
            for (int e = 0; e < m->nevts; e++)
                out[s][i][e] = read_msr(m->fds[s], base + CHA_CTR_SLOT(e));
        }
    }
}

int plat_cha_sampler_nactive(const plat_cha_sampler_t *m, int sock)
{
    if (!m || sock < 0 || sock >= PLAT_CHA_SAMPLER_MAX_SOCKETS) return 0;
    return m->nactive[sock];
}

int plat_cha_sampler_active_list(const plat_cha_sampler_t *m, int sock,
                                 int *out, int max)
{
    if (!m || !out || max <= 0) return 0;
    if (sock < 0 || sock >= PLAT_CHA_SAMPLER_MAX_SOCKETS) return 0;
    int n = m->nactive[sock];
    if (n > max) n = max;
    for (int i = 0; i < n; i++) out[i] = m->active_id[sock][i];
    return n;
}

int plat_cha_sampler_tid_written(const plat_cha_sampler_t *m)
{
    return m ? m->tid : PLAT_CHA_SAMPLER_TID_OFF;
}

void plat_cha_sampler_snapshot(const plat_cha_sampler_t *m,
                      uint64_t out[PLAT_CHA_SAMPLER_MAX_SOCKETS][PLAT_CHA_SAMPLER_MAX_EVENTS])
{
    if (!out) return;
    if (!m) { memset(out, 0, sizeof(uint64_t) * PLAT_CHA_SAMPLER_MAX_SOCKETS * PLAT_CHA_SAMPLER_MAX_EVENTS); return; }
    pthread_mutex_lock((pthread_mutex_t *)&m->totals_mu);
    memcpy(out, m->totals, sizeof(uint64_t) * PLAT_CHA_SAMPLER_MAX_SOCKETS * PLAT_CHA_SAMPLER_MAX_EVENTS);
    pthread_mutex_unlock((pthread_mutex_t *)&m->totals_mu);
}
