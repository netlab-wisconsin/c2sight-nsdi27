/**
 * File: src/platform/plat_perf.c
 * Author: Peichen Guo
 * Description: Implementation of host_perf.h.
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <unistd.h>
#include <sys/ioctl.h>
#include <sys/syscall.h>
#include <linux/perf_event.h>

#include "platform/plat_perf.h"

/* The 10 counters in this group, in fixed order. Mirrors the struct
 * member order in host_perf_result_t — both produced by host_perf_read()
 * and consumed by index in HW_CACHE_EVENTS[].  */
#define HP_NEVENTS 10

struct host_perf {
    int fds[HP_NEVENTS];   /* fds[0] is the group leader */
};

static const struct {
    uint32_t cache;
    uint32_t op;
    uint32_t result;
} HW_CACHE_EVENTS[HP_NEVENTS] = {
    { PERF_COUNT_HW_CACHE_L1D,  PERF_COUNT_HW_CACHE_OP_READ,  PERF_COUNT_HW_CACHE_RESULT_ACCESS },
    { PERF_COUNT_HW_CACHE_L1D,  PERF_COUNT_HW_CACHE_OP_READ,  PERF_COUNT_HW_CACHE_RESULT_MISS },
    { PERF_COUNT_HW_CACHE_L1D,  PERF_COUNT_HW_CACHE_OP_WRITE, PERF_COUNT_HW_CACHE_RESULT_ACCESS },
    { PERF_COUNT_HW_CACHE_L1D,  PERF_COUNT_HW_CACHE_OP_WRITE, PERF_COUNT_HW_CACHE_RESULT_MISS },
    { PERF_COUNT_HW_CACHE_LL,   PERF_COUNT_HW_CACHE_OP_READ,  PERF_COUNT_HW_CACHE_RESULT_ACCESS },
    { PERF_COUNT_HW_CACHE_LL,   PERF_COUNT_HW_CACHE_OP_READ,  PERF_COUNT_HW_CACHE_RESULT_MISS },
    { PERF_COUNT_HW_CACHE_LL,   PERF_COUNT_HW_CACHE_OP_WRITE, PERF_COUNT_HW_CACHE_RESULT_ACCESS },
    { PERF_COUNT_HW_CACHE_LL,   PERF_COUNT_HW_CACHE_OP_WRITE, PERF_COUNT_HW_CACHE_RESULT_MISS },
    { PERF_COUNT_HW_CACHE_NODE, PERF_COUNT_HW_CACHE_OP_READ,  PERF_COUNT_HW_CACHE_RESULT_ACCESS },
    { PERF_COUNT_HW_CACHE_NODE, PERF_COUNT_HW_CACHE_OP_READ,  PERF_COUNT_HW_CACHE_RESULT_MISS },
};

static long perf_event_open_syscall(struct perf_event_attr *attr, pid_t pid,
                                    int cpu, int group_fd, unsigned long flags)
{
    return syscall(__NR_perf_event_open, attr, pid, cpu, group_fd, flags);
}

int host_perf_open(host_perf_t **out)
{
    /* Each event is opened *independently* (group_fd = -1) instead of as
     * a single group. Why: some hardware-cache events aren't mapped on
     * every CPU — notably L1D OP_WRITE RESULT_MISS on Intel Sapphire
     * Rapids returns ENOENT. A group leader-fail would lose every event;
     * independent fds let us silently skip the unsupported ones and
     * report zero for those slots. We lose atomic group start/stop, but
     * the gap is a few ioctls' worth of cycles. */
    host_perf_t *p = calloc(1, sizeof(*p));
    if (!p) return -1;
    for (int i = 0; i < HP_NEVENTS; i++) p->fds[i] = -1;

    int opened = 0;
    for (int i = 0; i < HP_NEVENTS; i++) {
        struct perf_event_attr a;
        memset(&a, 0, sizeof(a));
        a.type   = PERF_TYPE_HW_CACHE;
        a.size   = sizeof(a);
        a.config = (uint64_t)HW_CACHE_EVENTS[i].cache
                 | ((uint64_t)HW_CACHE_EVENTS[i].op     <<  8)
                 | ((uint64_t)HW_CACHE_EVENTS[i].result << 16);
        a.disabled       = 1;
        /* User-mode only: ioctl(ENABLE) and subsequent ioctls run in
         * kernel and would otherwise pollute counts with hundreds of
         * loads each. Our host_ops primitives are pure user-mode (page
         * is pre-faulted + mlocked). */
        a.exclude_kernel = 1;
        a.exclude_hv     = 1;

        int fd = (int)perf_event_open_syscall(&a, /*pid=*/0, /*cpu=*/-1,
                                              /*group_fd=*/-1, 0);
        if (fd < 0) {
            fprintf(stderr, "[host_perf] idx=%d cache=%u op=%u res=%u not "
                    "supported on this CPU (%s) — counter will read 0\n",
                    i, HW_CACHE_EVENTS[i].cache, HW_CACHE_EVENTS[i].op,
                    HW_CACHE_EVENTS[i].result, strerror(errno));
            continue;
        }
        p->fds[i] = fd;
        opened++;
    }
    if (opened == 0) {
        fprintf(stderr, "[host_perf] no events opened — PMU disabled\n");
        host_perf_close(p);
        return -1;
    }
    *out = p;
    return 0;
}

void host_perf_close(host_perf_t *p)
{
    if (!p) return;
    for (int i = 0; i < HP_NEVENTS; i++) {
        if (p->fds[i] >= 0) close(p->fds[i]);
    }
    free(p);
}

void host_perf_reset(host_perf_t *p)
{
    if (!p) return;
    for (int i = 0; i < HP_NEVENTS; i++)
        if (p->fds[i] >= 0) ioctl(p->fds[i], PERF_EVENT_IOC_RESET, 0);
}

void host_perf_enable(host_perf_t *p)
{
    if (!p) return;
    for (int i = 0; i < HP_NEVENTS; i++)
        if (p->fds[i] >= 0) ioctl(p->fds[i], PERF_EVENT_IOC_ENABLE, 0);
}

void host_perf_disable(host_perf_t *p)
{
    if (!p) return;
    for (int i = 0; i < HP_NEVENTS; i++)
        if (p->fds[i] >= 0) ioctl(p->fds[i], PERF_EVENT_IOC_DISABLE, 0);
}

void host_perf_read(host_perf_t *p, host_perf_result_t *r)
{
    memset(r, 0, sizeof(*r));
    if (!p) return;

    uint64_t vals[HP_NEVENTS] = {0};
    for (int i = 0; i < HP_NEVENTS; i++) {
        if (p->fds[i] < 0) continue;
        uint64_t v = 0;
        if (read(p->fds[i], &v, sizeof(v)) == (ssize_t)sizeof(v))
            vals[i] = v;
    }
    r->l1d_rd_acc   = vals[0];
    r->l1d_rd_miss  = vals[1];
    r->l1d_wr_acc   = vals[2];
    r->l1d_wr_miss  = vals[3];
    r->ll_rd_acc    = vals[4];
    r->ll_rd_miss   = vals[5];
    r->ll_wr_acc    = vals[6];
    r->ll_wr_miss   = vals[7];
    r->node_rd_acc  = vals[8];
    r->node_rd_miss = vals[9];
}
