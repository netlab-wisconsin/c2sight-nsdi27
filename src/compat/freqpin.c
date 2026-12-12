/**
 * File: src/compat/freqpin.c
 * Author: Peichen Guo
 * Description: Implementation of freqpin.h — cpufreq core-clock pin + ramp,
 *   lifted out of cacheline_state_latency.c so latency_refs (and any other
 *   host-timed tool) shares one implementation instead of diverging copies.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <unistd.h>
#include <fcntl.h>
#include "freqpin.h"
#include "platform/plat_ops.h"
#include "platform/plat_timer.h"

#define FREQPIN_MAX            2     /* op cpu + seed cpu is the most any tool pins */
#define FREQPIN_TURBO_FLOOR_NS 26ull /* ~89-cycle bracket at >=3.4 GHz             */

typedef struct { int fd_min, fd_max; int cpu; int active; int ok;
                 char min0[24], max0[24], pin[24]; } freqpin_ctl_t;
static freqpin_ctl_t g_fq[FREQPIN_MAX];
static int           g_fq_n = 0;

void freqpin_restore_all(void){
    for (int i = 0; i < g_fq_n; i++){
        freqpin_ctl_t *f = &g_fq[i];
        if (f->active){
            /* min first (saved min <= saved max); direct pwrite: signal-safe */
            ssize_t _r;
            if (f->fd_min >= 0) _r = pwrite(f->fd_min, f->min0, strlen(f->min0), 0);
            if (f->fd_max >= 0) _r = pwrite(f->fd_max, f->max0, strlen(f->max0), 0);
            (void)_r;
        }
        f->active = 0;
    }
}

static int sysfs_read_trim(const char *path, char *buf, size_t n){
    int fd = open(path, O_RDONLY); if (fd < 0) return -1;
    ssize_t r = read(fd, buf, n - 1); close(fd);
    if (r <= 0) return -1;
    while (r > 0 && (buf[r-1] == '\n' || buf[r-1] == ' ')) r--;
    buf[r] = 0;
    return 0;
}

void freqpin_cpu(int cpu){
    for (int i = 0; i < g_fq_n; i++) if (g_fq[i].cpu == cpu) return;  /* already done */
    if (g_fq_n >= FREQPIN_MAX) return;
    char p[160];
    freqpin_ctl_t *f = &g_fq[g_fq_n];
    memset(f, 0, sizeof(*f)); f->cpu = cpu; f->fd_min = f->fd_max = -1;
    snprintf(p, sizeof(p), "/sys/devices/system/cpu/cpu%d/cpufreq/cpuinfo_max_freq", cpu);
    if (sysfs_read_trim(p, f->pin, sizeof(f->pin)) != 0) goto fail;
    snprintf(p, sizeof(p), "/sys/devices/system/cpu/cpu%d/cpufreq/scaling_min_freq", cpu);
    f->fd_min = open(p, O_RDWR);
    snprintf(p, sizeof(p), "/sys/devices/system/cpu/cpu%d/cpufreq/scaling_max_freq", cpu);
    f->fd_max = open(p, O_RDWR);
    if (f->fd_min < 0 || f->fd_max < 0) goto fail;
    if (pread(f->fd_min, f->min0, sizeof(f->min0) - 1, 0) <= 0) goto fail;
    if (pread(f->fd_max, f->max0, sizeof(f->max0) - 1, 0) <= 0) goto fail;
    f->active = 1; g_fq_n++;          /* from here on, exit paths restore */
    /* max first: scaling_min_freq may never exceed scaling_max_freq */
    if (pwrite(f->fd_max, f->pin, strlen(f->pin), 0) < 0) goto fail_pinned;
    if (pwrite(f->fd_min, f->pin, strlen(f->pin), 0) < 0) goto fail_pinned;
    f->ok = 1;
    return;
fail:
    if (f->fd_min >= 0) close(f->fd_min);
    if (f->fd_max >= 0) close(f->fd_max);
    f->fd_min = f->fd_max = -1;
fail_pinned:
    fprintf(stderr, "WARN --freq-pin on: cannot pin cpu%d via cpufreq sysfs "
            "(need root); core clock left dynamic\n", cpu);
}

uint64_t freqpin_ramp_op_cpu(void){
    static volatile uint64_t scratch[8] __attribute__((aligned(64)));
    host_op_result_t r; uint64_t best = UINT64_MAX;
    uint64_t t0 = host_tsc_begin();
    do {
        uint64_t fl = UINT64_MAX;
        for (int i = 0; i < 256; i++){
            host_load_cacheable((volatile uint64_t *)scratch, &r);
            if (r.latency_ticks < fl) fl = r.latency_ticks;
        }
        if (fl < best) best = fl;
        if (host_tsc_to_ns(best) <= FREQPIN_TURBO_FLOOR_NS) break;
    } while (host_tsc_to_ns(host_tsc_end(t0)) < 6000000000ull);
    return best;
}

int         freqpin_count(void)       { return g_fq_n; }
int         freqpin_ok(int idx)       { return (idx >= 0 && idx < g_fq_n) ? g_fq[idx].ok  : 0; }
int         freqpin_cpu_at(int idx)   { return (idx >= 0 && idx < g_fq_n) ? g_fq[idx].cpu : -1; }
const char *freqpin_khz(int idx)      { return (idx >= 0 && idx < g_fq_n) ? g_fq[idx].pin : ""; }
