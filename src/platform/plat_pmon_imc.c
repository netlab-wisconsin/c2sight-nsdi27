/**
 * File: src/platform/plat_pmon_imc.c
 * Author: Peichen Guo (harness scaffolded with Claude)
 * Email: pguo36@wisc.edu
 * Description:
 *   Per-box uncore memory-side counters -- see include/platform/plat_pmon_imc.h
 *   for the contract, the umask encoding and the three landmines (box index is
 *   not a controller id, a failed fd is not a zero, MSR 0x2ff0 gates all of
 *   this).
 *
 *   This is the ONLY perf_event_open box discovery in the tree. bw_imc_open()
 *   and bw_imc_queue_open() are wrappers that sum what this returns.
 */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include "platform/plat_pmon_imc.h"

#include <errno.h>
#include <linux/perf_event.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/syscall.h>
#include <unistd.h>

#define PMU_NAME_MAX 32

struct plat_imc {
    char pmu[PMU_NAME_MAX];
    int  socket;
    int  nbox;
    int  nevt;
    int  nunavail;
    int  box_id[PLAT_IMC_MAX_BOX];   /* the N of uncore_<pmu>_N            */
    int  box_cpu[PLAT_IMC_MAX_BOX];  /* cpumask CPU the box was opened on  */
    int  fd[PLAT_IMC_MAX_BOX][PLAT_IMC_SLOTS];
    double mux_frac;                 /* worst run/enabled seen by the last
                                      * plat_imc_snap(); 1.0 = no rotation  */
};

/* ------------------------------------------------------------------ sysfs -- */

static int read_int_file(const char *path, int *out)
{
    FILE *f = fopen(path, "r");
    if (!f) return -1;
    int v = 0;
    int ok = (fscanf(f, "%d", &v) == 1);
    fclose(f);
    if (!ok) return -1;
    *out = v;
    return 0;
}

static int cpu_pkg(int cpu)
{
    char path[160];
    snprintf(path, sizeof(path),
             "/sys/devices/system/cpu/cpu%d/topology/physical_package_id", cpu);
    int v = -1;
    if (read_int_file(path, &v) != 0) return -1;
    return v;
}

/* The cpumask of a package-shared uncore PMU lists one CPU per package; the
 * perf_event_open @cpu argument is what selects the package. Return the entry
 * that belongs to @socket, or -1 when this box has none. */
static int box_cpu_for_socket(const char *pmu, int box, int socket)
{
    char path[192];
    snprintf(path, sizeof(path),
             "/sys/bus/event_source/devices/%s_%d/cpumask", pmu, box);
    FILE *f = fopen(path, "r");
    if (!f) return -1;
    char line[256] = { 0 };
    char *got = fgets(line, sizeof(line), f);
    fclose(f);
    if (!got) return -1;

    for (char *tok = strtok(line, ", \t\n"); tok; tok = strtok(NULL, ", \t\n")) {
        int cpu = atoi(tok);
        if (cpu_pkg(cpu) == socket) return cpu;
    }
    return -1;
}

/* config = event | perf_umask[7:0] << 8 | perf_umask[31:8] << 32.
 * The split is the PMU's own `umask` format field, "config:8-15,32-55". */
uint64_t plat_imc_pack_config(const plat_imc_evt_t *e)
{
    if (!e) return 0;
    return (uint64_t)e->event
         | ((uint64_t)(e->umask & 0xffu) << 8)
         | ((uint64_t)(e->umask >> 8) << 32);
}
#define pack_config plat_imc_pack_config

/* ------------------------------------------------------------------- open -- */

plat_imc_t *plat_imc_open_pmu(const char *pmu, int socket,
                              const plat_imc_evt_t *evts, int nevts)
{
    if (!pmu || !evts || socket < 0 ||
        nevts < 1 || nevts > PLAT_IMC_SLOTS) { errno = EINVAL; return NULL; }
    if (strlen(pmu) >= PMU_NAME_MAX) { errno = ENAMETOOLONG; return NULL; }

    plat_imc_t *m = calloc(1, sizeof(*m));
    if (!m) { errno = ENOMEM; return NULL; }
    snprintf(m->pmu, sizeof(m->pmu), "%s", pmu);
    m->socket = socket;
    m->nevt   = nevts;
    m->mux_frac = 1.0;
    for (int b = 0; b < PLAT_IMC_MAX_BOX; b++) {
        m->box_id[b] = -1;
        m->box_cpu[b] = -1;
        for (int e = 0; e < PLAT_IMC_SLOTS; e++) m->fd[b][e] = -1;
    }

    for (int n = 0; n < PLAT_IMC_MAX_BOX && m->nbox < PLAT_IMC_MAX_BOX; n++) {
        char path[192];
        snprintf(path, sizeof(path),
                 "/sys/bus/event_source/devices/%s_%d/type", pmu, n);
        int type = 0;
        if (read_int_file(path, &type) != 0) break;  /* indices are contiguous */
        if (!type) continue;

        int cpu = box_cpu_for_socket(pmu, n, socket);
        if (cpu < 0) continue;                       /* not on this package   */

        int slot = m->nbox;
        m->box_id[slot]  = n;
        m->box_cpu[slot] = cpu;
        for (int e = 0; e < nevts; e++) {
            struct perf_event_attr at;
            memset(&at, 0, sizeof(at));
            at.type   = (uint32_t)type;
            at.size   = sizeof(at);
            at.config = pack_config(&evts[e]);
            /* MULTIPLEXING IS THE ONE FAILURE THIS MODULE CANNOT REFUSE.
             * plat_imc_open_pmu() caps ONE handle at PLAT_IMC_SLOTS events,
             * but two handles on the same boxes (a CAS pair and an RPQ quad,
             * say) put six events on four counters and the kernel then rotates
             * them.  A raw counter read is then scaled down by however long the
             * event actually ran -- silently, and by 2/3 in exactly that case.
             * Measured 2026-09-02 in host_bw_lat_probe: cas_rd/op read 0.665
             * where the same stream under bw_run read 1.007.  So ask for the
             * two time fields and scale in plat_imc_snap(). */
            at.read_format = PERF_FORMAT_TOTAL_TIME_ENABLED |
                             PERF_FORMAT_TOTAL_TIME_RUNNING;
            long fd = syscall(SYS_perf_event_open, &at, -1, cpu, -1, 0);
            if (fd >= 0) m->fd[slot][e] = (int)fd;
            else         m->nunavail++;
        }
        m->nbox++;
    }

    if (m->nbox == 0) { free(m); errno = ENODEV; return NULL; }
    return m;
}

plat_imc_t *plat_imc_open(int socket, const plat_imc_evt_t *evts, int nevts)
{
    return plat_imc_open_pmu("uncore_imc", socket, evts, nevts);
}

plat_imc_t *plat_m2m_open(int socket, const plat_imc_evt_t *evts, int nevts)
{
    return plat_imc_open_pmu("uncore_m2m", socket, evts, nevts);
}

/* The UPI link-layer boxes. See the header: N is the LINK, not the socket. */
plat_imc_t *plat_upi_open(int socket, const plat_imc_evt_t *evts, int nevts)
{
    return plat_imc_open_pmu("uncore_upi", socket, evts, nevts);
}

/* The M3UPI boxes -- the MESH side of the same stack, one box per link again.
 * The header carries the three programming restrictions; none of them can be
 * enforced here, because this module never inspects an event code. */
plat_imc_t *plat_m3upi_open(int socket, const plat_imc_evt_t *evts, int nevts)
{
    return plat_imc_open_pmu("uncore_m3upi", socket, evts, nevts);
}

/* ---------------------------------------------------------------- getters -- */

int plat_imc_nbox(const plat_imc_t *m)   { return m ? m->nbox : 0; }
int plat_imc_nevt(const plat_imc_t *m)   { return m ? m->nevt : 0; }
int plat_imc_socket(const plat_imc_t *m) { return m ? m->socket : -1; }
int plat_imc_unavailable(const plat_imc_t *m) { return m ? m->nunavail : 0; }
const char *plat_imc_pmu(const plat_imc_t *m) { return m ? m->pmu : ""; }

int plat_imc_box_id(const plat_imc_t *m, int b)
{
    if (!m || b < 0 || b >= m->nbox) return -1;
    return m->box_id[b];
}

int plat_imc_box_cpu(const plat_imc_t *m, int b)
{
    if (!m || b < 0 || b >= m->nbox) return -1;
    return m->box_cpu[b];
}

int plat_imc_ok(const plat_imc_t *m, int b, int e)
{
    if (!m || b < 0 || b >= m->nbox || e < 0 || e >= m->nevt) return 0;
    return m->fd[b][e] >= 0;
}

/* ------------------------------------------------------------------- read -- */

/* The perf-side window boundary. Both directions are best-effort per fd: a
 * counter whose fd never opened has nothing to disable, and one ioctl failing
 * must not stop the rest of the box from being bracketed. */
int plat_imc_enable(plat_imc_t *m, int on)
{
    if (!m) { errno = EINVAL; return -1; }
    unsigned long req = on ? PERF_EVENT_IOC_ENABLE : PERF_EVENT_IOC_DISABLE;
    int done = 0;
    for (int b = 0; b < m->nbox; b++)
        for (int e = 0; e < m->nevt; e++)
            if (m->fd[b][e] >= 0 && ioctl(m->fd[b][e], req, 0) == 0) done++;
    return done;
}

int plat_imc_snap(plat_imc_t *m, plat_imc_snap_t *out)
{
    if (!m || !out) { errno = EINVAL; return -1; }
    memset(out, 0, sizeof(*out));
    out->nbox = m->nbox;

    /* read_format = VALUE, TIME_ENABLED, TIME_RUNNING (see the open path).
     * running < enabled means the kernel rotated this event off the box for
     * part of the interval; the counted value then covers only `running` of
     * `enabled` nanoseconds and has to be scaled back up -- that is what perf
     * itself does and what makes a multiplexed read usable instead of wrong.
     * The worst ratio over the handle is remembered so a caller can publish
     * it: a scaled count is an ESTIMATE, and a run that quotes one has to say
     * so. */
    double worst = 1.0;
    for (int b = 0; b < m->nbox; b++)
        for (int e = 0; e < m->nevt; e++) {
            uint64_t rec[3] = { 0, 0, 0 };
            int fd = m->fd[b][e];
            if (fd < 0) continue;
            if (read(fd, rec, sizeof(rec)) != (ssize_t)sizeof(rec)) continue;
            uint64_t v = rec[0], en = rec[1], run = rec[2];
            if (run > 0 && en > run) {
                double frac = (double)run / (double)en;
                if (frac < worst) worst = frac;
                v = (uint64_t)((double)v * (double)en / (double)run + 0.5);
            }
            out->c[b][e] = v;
        }
    m->mux_frac = worst;
    return 0;
}

double plat_imc_mux_frac(const plat_imc_t *m)
{
    return m ? m->mux_frac : 1.0;
}

/* Same read walk as plat_imc_snap(), but it also hands back the three things
 * the scaled value throws away: the RAW count, the event's own enabled and
 * running nanoseconds, and whether the read happened at all. See the
 * per-event readback note in the header for why a handle-wide mux_frac is not
 * enough for a 50 us window. */
int plat_imc_snap_status(plat_imc_t *m, plat_imc_snap_t *out,
                         plat_imc_status_t *st)
{
    if (!m) { errno = EINVAL; return -1; }
    if (out) { memset(out, 0, sizeof(*out)); out->nbox = m->nbox; }
    if (st)  { memset(st,  0, sizeof(*st));  st->nbox  = m->nbox; }

    double worst = 1.0;
    for (int b = 0; b < m->nbox; b++)
        for (int e = 0; e < m->nevt; e++) {
            uint64_t rec[3] = { 0, 0, 0 };
            int fd = m->fd[b][e];
            if (fd < 0) continue;
            if (read(fd, rec, sizeof(rec)) != (ssize_t)sizeof(rec)) continue;
            uint64_t v = rec[0], en = rec[1], run = rec[2];
            if (st) {
                st->raw[b][e]        = v;
                st->enabled_ns[b][e] = en;
                st->running_ns[b][e] = run;
                st->read_ok[b][e]    = 1;
            }
            if (run > 0 && en > run) {
                double frac = (double)run / (double)en;
                if (frac < worst) worst = frac;
                v = (uint64_t)((double)v * (double)en / (double)run + 0.5);
            }
            if (out) out->c[b][e] = v;
        }
    m->mux_frac = worst;
    return 0;
}

int plat_imc_status_window(const plat_imc_status_t *a,
                           const plat_imc_status_t *b, int box, int evt,
                           int64_t *d_raw, uint64_t *d_enabled,
                           uint64_t *d_running)
{
    if (d_raw)     *d_raw = 0;
    if (d_enabled) *d_enabled = 0;
    if (d_running) *d_running = 0;
    if (!a || !b) return 0;
    if (box < 0 || box >= PLAT_IMC_MAX_BOX) return 0;
    if (evt < 0 || evt >= PLAT_IMC_SLOTS)   return 0;
    if (!a->read_ok[box][evt] || !b->read_ok[box][evt]) return 0;

    /* Counters are free-running and monotonic; a backwards difference means
     * the snapshots were passed in the wrong order, which is a caller bug and
     * not a measurement. Report it as unclean rather than as a negative rate. */
    if (b->raw[box][evt] < a->raw[box][evt]) return 0;
    if (b->enabled_ns[box][evt] < a->enabled_ns[box][evt]) return 0;
    if (b->running_ns[box][evt] < a->running_ns[box][evt]) return 0;

    uint64_t den = b->enabled_ns[box][evt] - a->enabled_ns[box][evt];
    uint64_t drn = b->running_ns[box][evt] - a->running_ns[box][evt];
    if (d_raw)     *d_raw     = (int64_t)(b->raw[box][evt] - a->raw[box][evt]);
    if (d_enabled) *d_enabled = den;
    if (d_running) *d_running = drn;

    /* Zero enabled time is "the counter was never live in this window", which
     * ds section 5.2 makes UNAVAILABLE, not 0. den != drn is multiplexing
     * inside the window; the main results refuse it rather than scale it. */
    if (den == 0 || drn == 0) return 0;
    return den == drn;
}

void plat_imc_delta(const plat_imc_snap_t *a, const plat_imc_snap_t *b,
                    plat_imc_delta_t *out)
{
    if (!out) return;
    memset(out, 0, sizeof(*out));
    if (!a || !b) return;
    out->nbox = a->nbox < b->nbox ? a->nbox : b->nbox;

    for (int i = 0; i < out->nbox; i++)
        for (int e = 0; e < PLAT_IMC_SLOTS; e++) {
            /* Free-running and monotonic: a negative difference means the
             * caller swapped the snapshots, not that traffic went backwards. */
            uint64_t x = a->c[i][e], y = b->c[i][e];
            out->d[i][e] = (y >= x) ? (int64_t)(y - x) : 0;
        }
}

int64_t plat_imc_sum(const plat_imc_delta_t *d, int e)
{
    if (!d || e < 0 || e >= PLAT_IMC_SLOTS) return 0;
    int64_t s = 0;
    for (int i = 0; i < d->nbox; i++) s += d->d[i][e];
    return s;
}

int plat_imc_dominant(const plat_imc_delta_t *d, int e,
                      int64_t *val, int64_t *runner)
{
    if (val)    *val = 0;
    if (runner) *runner = 0;
    if (!d || e < 0 || e >= PLAT_IMC_SLOTS) return -1;

    int best = -1;
    int64_t bv = 0, rv = 0;
    for (int i = 0; i < d->nbox; i++) {
        int64_t v = d->d[i][e];
        if (best < 0 || v > bv) { rv = bv; bv = v; best = i; }
        else if (v > rv)        { rv = v; }
    }
    if (best < 0 || bv <= 0) return -1;
    if (val)    *val = bv;
    if (runner) *runner = rv;
    return best;
}

void plat_imc_close(plat_imc_t *m)
{
    if (!m) return;
    for (int b = 0; b < PLAT_IMC_MAX_BOX; b++)
        for (int e = 0; e < PLAT_IMC_SLOTS; e++)
            if (m->fd[b][e] >= 0) close(m->fd[b][e]);
    free(m);
}
