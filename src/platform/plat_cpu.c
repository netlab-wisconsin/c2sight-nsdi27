/**
 * File: src/platform/plat_cpu.c
 * Author: Peichen Guo
 * Description:
 *   Implementation of plat_cpu.h — affinity, socket topology, cpufreq pin +
 *   P-state ramp, and HW-prefetcher control.
 *
 *   Absorbed from (and superseding) src/freqpin.c and the pinning/prefetch
 *   half of src/sr_probe/sr_probe_common.c, plus the cpu_pkg/first_cpu_of_pkg
 *   pair that had been copy-pasted into ~10 probes under src/sr_probe/,
 *   src/lat_breakdown/ and src/hdm_probes/. One copy means one place to fix
 *   the traps described in the header, instead of ten places to forget them.
 */

#include <fcntl.h>
#include <pthread.h>
#include <sched.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

#include "platform/plat_cpu.h"
#include "platform/plat_msr.h"
#include "platform/plat_ops.h"
#include "platform/plat_timer.h"

/* ===================== affinity ========================================= */

int plat_cpu_pin(int cpu)
{
    /* CPU_SET() on a fixed-size cpu_set_t writes past the end of the object
     * for cpu >= CPU_SETSIZE (1024) — a stack smash, not an error return. The
     * caller cannot see that, so range-check here and fail cleanly instead. */
    if (cpu < 0 || cpu >= CPU_SETSIZE) return -1;

    cpu_set_t set;
    CPU_ZERO(&set);
    CPU_SET(cpu, &set);
    return sched_setaffinity(0, sizeof(set), &set);
}

/* ===================== topology ========================================= */

int plat_cpu_pkg(int cpu)
{
    if (cpu < 0) return -1;
    char path[160];
    snprintf(path, sizeof(path),
             "/sys/devices/system/cpu/cpu%d/topology/physical_package_id", cpu);
    FILE *fp = fopen(path, "r");
    if (!fp) return -1;
    int pkg = -1;
    if (fscanf(fp, "%d", &pkg) != 1) pkg = -1;
    fclose(fp);
    return pkg;
}

int plat_cpu_core_id(int cpu)
{
    if (cpu < 0) return -1;
    char path[160];
    snprintf(path, sizeof(path),
             "/sys/devices/system/cpu/cpu%d/topology/core_id", cpu);
    FILE *fp = fopen(path, "r");
    if (!fp) return -1;
    int core = -1;
    if (fscanf(fp, "%d", &core) != 1) core = -1;
    fclose(fp);
    return core;
}

int plat_cpu_first_of_pkg(int pkg)
{
    if (pkg < 0) return -1;
    /* Stop at the first missing topology file: that is past the last online
     * cpu, and scanning to a hard 4096 limit would otherwise cost 4096 failed
     * opens on every miss (e.g. the plat_cpu_first_of_pkg(999) case). */
    for (int cpu = 0; cpu < CPU_SETSIZE; cpu++) {
        int p = plat_cpu_pkg(cpu);
        if (p < 0)   return -1;
        if (p == pkg) return cpu;
    }
    return -1;
}

/* ===================== cpufreq pin ====================================== */

/* One entry per cpu we pinned. The two fds stay OPEN for the lifetime of the
 * process on purpose: plat_cpu_freq_restore_all() runs from a signal handler,
 * where re-deriving the path with snprintf() would not be async-signal-safe.
 * With the fds already open, restore is a bare pwrite(). */
typedef struct {
    int  fd_min, fd_max;
    int  cpu;
    int  active;          /* 1 = saved values not yet written back */
    int  ok;              /* 1 = the pin write itself succeeded    */
    char min0[24];        /* saved scaling_min_freq                */
    char max0[24];        /* saved scaling_max_freq                */
    char pin[24];         /* cpuinfo_max_freq, the value we pin to */
} plat_freq_ctl_t;

/* Was 2 in the old freqpin.c ("op cpu + seed cpu is the most any tool pins"),
 * which had silently stopped being true: dir_upgrade_probe pins 4 cpus,
 * holder_dist_probe pins one per holder core, and bw_host pins one per worker
 * thread (and then warns when freqpin_count() < nthreads). Everything past
 * the cap was dropped with NO diagnostic — an unpinned holder core is trap
 * (a) in the header. Size it to this host's logical-cpu count instead; the
 * cost is ~12 KiB of BSS and at most 2*PLAT_FREQ_MAX open fds. */
#define PLAT_FREQ_MAX 128

static plat_freq_ctl_t g_fq[PLAT_FREQ_MAX];
static int             g_fq_n = 0;   /* published with a release store; see below */

/* plat_cpu_freq_pin() mutates the table, and bw_host calls it from several
 * worker threads at once (it had to wrap the old API in its own mutex). The
 * lock lives here so no caller has to remember. NOTE: the restore path is
 * deliberately LOCK-FREE — it runs in a signal handler, and taking a lock a
 * pre-empted thread already holds would deadlock the exit path. */
static pthread_mutex_t g_fq_lock = PTHREAD_MUTEX_INITIALIZER;

void plat_cpu_freq_restore_all(void)
{
    /* Acquire pairs with the release store of g_fq_n in plat_cpu_freq_pin():
     * an entry is only visible here after its fds and saved strings are. */
    int n = __atomic_load_n(&g_fq_n, __ATOMIC_ACQUIRE);
    for (int i = 0; i < n; i++) {
        plat_freq_ctl_t *f = &g_fq[i];
        if (f->active) {
            /* min first — the kernel rejects scaling_min_freq > current max,
             * and the saved min is <= the saved max by construction. */
            ssize_t r = 0;
            if (f->fd_min >= 0) r = pwrite(f->fd_min, f->min0, strlen(f->min0), 0);
            if (f->fd_max >= 0) r = pwrite(f->fd_max, f->max0, strlen(f->max0), 0);
            (void)r;   /* best-effort: a signal handler has nowhere to report */
        }
        f->active = 0;   /* idempotent: atexit after the signal handler is a no-op */
    }
}

static int sysfs_read_trim(const char *path, char *buf, size_t n)
{
    int fd = open(path, O_RDONLY);
    if (fd < 0) return -1;
    ssize_t r = read(fd, buf, n - 1);
    close(fd);
    if (r <= 0) return -1;
    while (r > 0 && (buf[r - 1] == '\n' || buf[r - 1] == ' ')) r--;
    buf[r] = 0;
    return 0;
}

void plat_cpu_freq_pin(int cpu)
{
    char p[192];

    pthread_mutex_lock(&g_fq_lock);

    for (int i = 0; i < g_fq_n; i++)
        if (g_fq[i].cpu == cpu) { pthread_mutex_unlock(&g_fq_lock); return; }
    if (g_fq_n >= PLAT_FREQ_MAX) {
        pthread_mutex_unlock(&g_fq_lock);
        fprintf(stderr, "WARN plat_cpu_freq_pin: table full (%d cpus), cpu%d "
                "left dynamic\n", PLAT_FREQ_MAX, cpu);
        return;
    }

    plat_freq_ctl_t *f = &g_fq[g_fq_n];
    memset(f, 0, sizeof(*f));
    f->cpu = cpu;
    f->fd_min = f->fd_max = -1;

    snprintf(p, sizeof(p), "/sys/devices/system/cpu/cpu%d/cpufreq/cpuinfo_max_freq", cpu);
    if (sysfs_read_trim(p, f->pin, sizeof(f->pin)) != 0) goto fail;
    snprintf(p, sizeof(p), "/sys/devices/system/cpu/cpu%d/cpufreq/scaling_min_freq", cpu);
    f->fd_min = open(p, O_RDWR);
    snprintf(p, sizeof(p), "/sys/devices/system/cpu/cpu%d/cpufreq/scaling_max_freq", cpu);
    f->fd_max = open(p, O_RDWR);
    if (f->fd_min < 0 || f->fd_max < 0) goto fail;
    if (pread(f->fd_min, f->min0, sizeof(f->min0) - 1, 0) <= 0) goto fail;
    if (pread(f->fd_max, f->max0, sizeof(f->max0) - 1, 0) <= 0) goto fail;

    /* Publish the entry only now that it is fully built, with a release store:
     * from here on every exit path (atexit AND the signal handler) restores
     * it, and a handler that fires mid-build sees the OLD count and skips the
     * half-initialised entry. Order matters more than it looks. */
    f->active = 1;
    __atomic_store_n(&g_fq_n, g_fq_n + 1, __ATOMIC_RELEASE);

    /* max first: scaling_min_freq may never exceed scaling_max_freq. */
    if (pwrite(f->fd_max, f->pin, strlen(f->pin), 0) < 0) goto fail_pinned;
    if (pwrite(f->fd_min, f->pin, strlen(f->pin), 0) < 0) goto fail_pinned;
    f->ok = 1;
    pthread_mutex_unlock(&g_fq_lock);
    return;

fail:
    if (f->fd_min >= 0) close(f->fd_min);
    if (f->fd_max >= 0) close(f->fd_max);
    f->fd_min = f->fd_max = -1;
fail_pinned:
    pthread_mutex_unlock(&g_fq_lock);   /* unlock before the (slow) stderr write */
    fprintf(stderr, "WARN plat_cpu_freq_pin: cannot pin cpu%d via cpufreq "
            "sysfs (need root); core clock left dynamic\n", cpu);
}

/* ===================== P-state ramp ===================================== */

uint64_t plat_cpu_ramp(void)
{
    /* Thread-local, so two threads ramping at once each hammer their OWN line
     * instead of sharing one (a shared line would put both in S and make the
     * ramp measure a different cache state than the caller expects).
     * 64-byte aligned = exactly one cache line, no false sharing at all. */
    static __thread volatile uint64_t scratch[8] __attribute__((aligned(64)));

    /* host_tsc_to_ns() returns 0 while uncalibrated, which would make the
     * "floor <= 26 ns" exit condition true on the FIRST iteration — the ramp
     * would return instantly and every later sample would be a downclocked
     * lie. Calibrating here costs ~110 ms once and removes the whole failure
     * mode; the WARN keeps the missing call visible so it gets fixed. */
    if (host_timer_tsc_per_ns() <= 0.0) {
        fprintf(stderr, "WARN plat_cpu_ramp: TSC not calibrated; calling "
                        "host_timer_calibrate() now (call it from main)\n");
        host_timer_calibrate();
    }

    host_op_result_t r;
    uint64_t best = UINT64_MAX;
    uint64_t t0   = host_tsc_begin();
    do {
        uint64_t fl = UINT64_MAX;
        /* Real cacheable loads, not an rdtscp spin: the PCU only counts real
         * execution toward the ~2.5 s of sustained load it wants before it
         * grants the top P-state. 256 loads per check keeps the TSC-read
         * overhead of the exit test off the ramp's own duty cycle. */
        for (int i = 0; i < 256; i++) {
            host_load_cacheable((volatile uint64_t *)scratch, &r);
            if (r.latency_ticks < fl) fl = r.latency_ticks;
        }
        if (fl < best) best = fl;
        if (host_tsc_to_ns(best) <= PLAT_CPU_TURBO_FLOOR_NS) break;
    } while (host_tsc_to_ns(host_tsc_end(t0)) < 6000000000ull);  /* cap ~6 s */
    return best;
}

uint64_t plat_cpu_pin_and_ramp(int cpu)
{
    if (plat_cpu_pin(cpu) != 0) return 0;   /* 0 == "no trustworthy floor" */
    return plat_cpu_ramp();
}

/* ===================== HW prefetchers =================================== */

#define PLAT_MSR_PREFETCH_CTL 0x1a4

long long plat_cpu_prefetch_disable(int cpu)
{
    int fd = -1;
    if (open_msr_fd(&fd, (uint32_t)cpu) != 0) return -1;

    /* Read with a raw pread, NOT read_msr(): read_msr() returns 0 both for a
     * failed read and for a genuine 0 — and 0 is the DEFAULT value of 0x1a4
     * (all prefetchers enabled). Confusing those two would make the restore
     * write 0 and silently re-enable prefetching mid-campaign. */
    uint64_t v = 0;
    if (pread(fd, &v, sizeof(v), PLAT_MSR_PREFETCH_CTL) != (ssize_t)sizeof(v)) {
        close(fd);
        return -1;
    }

    /* bits 0-3 = the four classic prefetchers; BIT 5 = AMP (L2 Adaptive
     * Multi-Path, SPR and later). 0x2f, never 0xf: with 0xf the AMP kept
     * prefetching same-page lines, and hitme_warm_cold_probe's remote
     * first-touch reads measured 50 ns (2026-07-02) because AMP had already
     * pulled the whole page in. OR rather than assign, so bits we do not
     * understand keep whatever the platform set them to. */
    uint64_t nv = v | 0x2f;
    if (write_msr(fd, PLAT_MSR_PREFETCH_CTL, nv) != 0) { close(fd); return -1; }
    close(fd);
    return (long long)v;
}

void plat_cpu_prefetch_restore(int cpu, long long orig)
{
    if (orig < 0) return;   /* disable failed -> nothing to undo */
    int fd = -1;
    if (open_msr_fd(&fd, (uint32_t)cpu) != 0) return;
    (void)write_msr(fd, PLAT_MSR_PREFETCH_CTL, (uint64_t)orig);  /* best effort */
    close(fd);
}

long long plat_cpu_prefetch_read(int cpu)
{
    int fd = -1;
    if (open_msr_fd(&fd, (uint32_t)cpu) != 0) return -1;
    /* Raw pread, not read_msr(): read_msr() returns 0 both for a failed read
     * and for a genuine 0, and 0 is the DEFAULT of 0x1a4 (all prefetchers
     * on). A manifest that cannot tell "all on" from "could not read" is
     * worse than no manifest field at all. */
    uint64_t v = 0;
    ssize_t r = pread(fd, &v, sizeof(v), PLAT_MSR_PREFETCH_CTL);
    close(fd);
    return (r == (ssize_t)sizeof(v)) ? (long long)v : -1;
}

/* ---- prefetch off, with an automatic restore --------------------------- */

/* One entry per cpu we unprefetched. The msr fd stays OPEN for the lifetime
 * of the process, for the same reason the cpufreq fds do: the restore runs
 * from a signal handler, where re-deriving /dev/cpu/<n>/msr with snprintf()
 * would not be async-signal-safe. With the fd already open, restore is a
 * bare pwrite. */
typedef struct {
    int       fd;
    int       cpu;
    int       active;     /* 1 = saved value not yet written back */
    uint64_t  saved;      /* the pre-run MSR 0x1a4 value          */
} plat_pf_ctl_t;

/* Same sizing argument as PLAT_FREQ_MAX: one entry per logical cpu this host
 * can have. A bandwidth probe unprefetches one core per pressure worker, and
 * an entry dropped past a too-small cap would be a core left prefetched with
 * NO diagnostic -- the exact silent-wrong-measurement failure this module
 * exists to prevent. */
#define PLAT_PF_MAX 128

static plat_pf_ctl_t   g_pf[PLAT_PF_MAX];
static int             g_pf_n = 0;   /* published with a release store */
static pthread_mutex_t g_pf_lock = PTHREAD_MUTEX_INITIALIZER;

void plat_cpu_prefetch_restore_all(void)
{
    /* Acquire pairs with the release store in plat_cpu_prefetch_off(): an
     * entry is visible here only after its fd and saved value are. The path
     * is deliberately LOCK-FREE -- it runs in a signal handler, and taking a
     * lock a pre-empted thread already holds would deadlock the exit. */
    int n = __atomic_load_n(&g_pf_n, __ATOMIC_ACQUIRE);
    /* LAST IN, FIRST OUT.  MSR 0x1a4 is CORE-scoped, not thread-scoped:
     * measured 2026-09-11 on this SPR, writing 0x2f on cpu 94 changed cpu 30,
     * its SMT sibling.  So when both threads of one core register
     * (host_ws_knee_probe runs a worker on each), the SECOND registration
     * saves the 0x2f the first one has just written.  Restoring in
     * registration order let that sibling write last, and the core stayed
     * prefetch-OFF after a clean exit -- run 20260911_060418_paced carried
     * 0x2f into its prefetch-ON bridge ladder.  Undoing the saves in reverse
     * order writes the first, true as-found value last, whatever the scope. */
    for (int i = n - 1; i >= 0; i--) {
        plat_pf_ctl_t *f = &g_pf[i];
        if (f->active && f->fd >= 0) {
            ssize_t r = pwrite(f->fd, &f->saved, sizeof(f->saved),
                               PLAT_MSR_PREFETCH_CTL);
            (void)r;   /* best-effort: a signal handler has nowhere to report */
        }
        f->active = 0;   /* idempotent: atexit after the handler is a no-op */
    }
}

long long plat_cpu_prefetch_off(int cpu)
{
    pthread_mutex_lock(&g_pf_lock);

    for (int i = 0; i < g_pf_n; i++)
        if (g_pf[i].cpu == cpu) {
            long long saved = (long long)g_pf[i].saved;
            pthread_mutex_unlock(&g_pf_lock);
            return saved;                      /* idempotent per cpu */
        }
    if (g_pf_n >= PLAT_PF_MAX) {
        pthread_mutex_unlock(&g_pf_lock);
        fprintf(stderr, "WARN plat_cpu_prefetch_off: table full (%d cpus), "
                "cpu%d left PREFETCHED\n", PLAT_PF_MAX, cpu);
        return -1;
    }

    plat_pf_ctl_t *f = &g_pf[g_pf_n];
    memset(f, 0, sizeof(*f));
    f->cpu = cpu;
    f->fd  = -1;
    if (open_msr_fd(&f->fd, (uint32_t)cpu) != 0) goto fail;
    /* Raw pread, not read_msr() -- see plat_cpu_prefetch_read(). Saving a
     * failed read as 0 would make the restore write 0 and silently re-enable
     * prefetching on a core whose BIOS had it off. */
    if (pread(f->fd, &f->saved, sizeof(f->saved),
              PLAT_MSR_PREFETCH_CTL) != (ssize_t)sizeof(f->saved)) goto fail;

    /* Publish the fully-built entry with a release store BEFORE the write
     * that needs undoing: a handler firing between the two sees the entry and
     * restores a value that is already correct, while one firing earlier sees
     * the old count and skips a half-built entry. Order matters more than it
     * looks. */
    f->active = 1;
    __atomic_store_n(&g_pf_n, g_pf_n + 1, __ATOMIC_RELEASE);

    /* bits 0-3 = the four classic prefetchers, BIT 5 = AMP. 0x2f, never 0xf
     * -- see plat_cpu_prefetch_disable() for the measurement that proved it.
     * OR rather than assign, so bits we do not understand keep whatever the
     * platform set them to. */
    uint64_t nv = f->saved | 0x2f;
    if (write_msr(f->fd, PLAT_MSR_PREFETCH_CTL, nv) != 0) {
        pthread_mutex_unlock(&g_pf_lock);
        fprintf(stderr, "WARN plat_cpu_prefetch_off: MSR 0x1a4 write failed "
                "on cpu%d; core left PREFETCHED\n", cpu);
        return -1;
    }
    long long saved = (long long)f->saved;
    pthread_mutex_unlock(&g_pf_lock);
    return saved;

fail:
    if (f->fd >= 0) close(f->fd);
    f->fd = -1;
    pthread_mutex_unlock(&g_pf_lock);
    fprintf(stderr, "WARN plat_cpu_prefetch_off: cannot reach MSR 0x1a4 on "
            "cpu%d (need root + `modprobe msr`); core left PREFETCHED\n", cpu);
    return -1;
}

int plat_cpu_prefetch_count(void)
{ return __atomic_load_n(&g_pf_n, __ATOMIC_ACQUIRE); }

int plat_cpu_prefetch_cpu_at(int idx)
{ return (idx >= 0 && idx < plat_cpu_prefetch_count()) ? g_pf[idx].cpu : -1; }

long long plat_cpu_prefetch_saved_at(int idx)
{ return (idx >= 0 && idx < plat_cpu_prefetch_count())
         ? (long long)g_pf[idx].saved : -1; }

/* ===================== freq-pin report ================================== */

int plat_cpu_freq_count(void)
{ return __atomic_load_n(&g_fq_n, __ATOMIC_ACQUIRE); }

int plat_cpu_freq_ok(int idx)
{ return (idx >= 0 && idx < plat_cpu_freq_count()) ? g_fq[idx].ok : 0; }

int plat_cpu_freq_cpu_at(int idx)
{ return (idx >= 0 && idx < plat_cpu_freq_count()) ? g_fq[idx].cpu : -1; }

const char *plat_cpu_freq_khz(int idx)
{ return (idx >= 0 && idx < plat_cpu_freq_count()) ? g_fq[idx].pin : ""; }
