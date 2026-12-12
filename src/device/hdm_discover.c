/**
 * File: src/device/hdm_discover.c
 * Author: Peichen Guo
 * Description: Implementation of hdm_discover.h.
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <dirent.h>
#include <unistd.h>
#include <sys/syscall.h>
#include <numa.h>
#include <numaif.h>

#include "device/hdm_discover.h"

static int read_int_file(const char *path, int *out)
{
    FILE *f = fopen(path, "r");
    if (!f) return -1;
    int rc = (fscanf(f, "%d", out) == 1) ? 0 : -1;
    fclose(f);
    return rc;
}

/* True iff @path exists and its first non-blank line is empty (cpulist
 * = "" means no CPUs). Returns 0 if file unreadable. */
static int file_is_empty_line(const char *path)
{
    FILE *f = fopen(path, "r");
    if (!f) return 0;
    char buf[256] = {0};
    if (!fgets(buf, sizeof(buf), f)) { fclose(f); return 1; /* empty file = empty cpulist */ }
    fclose(f);
    /* Strip trailing newline + whitespace */
    for (size_t i = 0; buf[i]; i++)
        if (buf[i] == '\n' || buf[i] == '\r') { buf[i] = 0; break; }
    return buf[0] == 0;
}

static long node_mem_total_kb(int node)
{
    char path[128];
    snprintf(path, sizeof(path),
             "/sys/devices/system/node/node%d/meminfo", node);
    FILE *f = fopen(path, "r");
    if (!f) return -1;
    char line[256];
    long kb = -1;
    while (fgets(line, sizeof(line), f)) {
        /* Format: "Node N MemTotal:    16505436 kB" */
        char *p = strstr(line, "MemTotal:");
        if (!p) continue;
        if (sscanf(p, "MemTotal: %ld kB", &kb) == 1) break;
    }
    fclose(f);
    return kb;
}

/* Step 1: /sys/bus/cxl/devices/region*\/target_node. */
static int try_cxl_sysfs(int *out_node)
{
    DIR *d = opendir("/sys/bus/cxl/devices");
    if (!d) return -1;

    struct dirent *e;
    int found = -1;
    while ((e = readdir(d)) != NULL) {
        if (strncmp(e->d_name, "region", 6) != 0) continue;
        char path[512];
        snprintf(path, sizeof(path),
                 "/sys/bus/cxl/devices/%s/target_node", e->d_name);
        int n = -1;
        if (read_int_file(path, &n) == 0 && n >= 0) {
            fprintf(stderr, "[hdm_discover] CXL sysfs: %s -> node %d\n",
                    e->d_name, n);
            found = n;
            break;
        }
    }
    closedir(d);
    if (found >= 0) { *out_node = found; return 0; }
    return -1;
}

/* Step 2: CPU-less NUMA node with non-zero MemTotal. If multiple match,
 * pick the one whose distance to node 0 is largest (typically a CXL node
 * is the furthest from any CPU). */
static int try_cpuless_numa(int *out_node)
{
    int best_node = -1;
    int best_dist = -1;

    int n_nodes = numa_num_configured_nodes();
    for (int i = 0; i < n_nodes; i++) {
        char p[128];
        snprintf(p, sizeof(p),
                 "/sys/devices/system/node/node%d/cpulist", i);
        if (!file_is_empty_line(p)) continue;
        long kb = node_mem_total_kb(i);
        if (kb <= 0) continue;

        int dist = numa_distance(0, i);
        fprintf(stderr,
                "[hdm_discover] cpuless candidate: node %d, %ld MB, dist0=%d\n",
                i, kb / 1024, dist);
        if (dist > best_dist) { best_dist = dist; best_node = i; }
    }
    if (best_node >= 0) { *out_node = best_node; return 0; }
    return -1;
}

int hdm_discover(int *out_node)
{
    if (numa_available() < 0) {
        fprintf(stderr, "[hdm_discover] libnuma reports no NUMA support\n");
        return -1;
    }
    if (try_cxl_sysfs(out_node) == 0) return 0;
    if (try_cpuless_numa(out_node) == 0) return 0;
    fprintf(stderr, "[hdm_discover] no HDM candidate found — pass --hdm-node\n");
    return -1;
}

void *hdm_alloc(size_t bytes, int node)
{
    if (numa_available() < 0) return NULL;
    void *p = numa_alloc_onnode(bytes, node);
    if (!p) return NULL;
    /* Fault every page so the kernel commits the placement now, not on
     * first access (which would be inside the timed region). */
    memset(p, 0, bytes);
    return p;
}

void hdm_free(void *p, size_t bytes) { if (p) numa_free(p, bytes); }

int hdm_verify_page(const void *p, int expected_node)
{
    int observed = -1;
    /* MPOL_F_NODE + MPOL_F_ADDR: return the node id of the page at @addr
     * in *policy. Works for any process-readable page; does not require
     * a binding policy on the VMA. */
    long rc = syscall(__NR_get_mempolicy, &observed,
                      /*nodemask=*/NULL, /*maxnode=*/0,
                      (void *)p, MPOL_F_NODE | MPOL_F_ADDR);
    if (rc < 0) {
        fprintf(stderr, "[hdm_discover] get_mempolicy(%p) failed: %s\n",
                p, strerror(errno));
        return -1;
    }
    if (observed != expected_node) {
        fprintf(stderr,
                "[hdm_discover] page %p placed on node %d, expected %d — "
                "HDM node likely exhausted or zone_reclaim disabled\n",
                p, observed, expected_node);
        return -1;
    }
    return 0;
}

int hdm_pa_membership(uint64_t pa, uint64_t bytes, int node)
{
    FILE *f = fopen("/sys/devices/system/memory/block_size_bytes", "r");
    unsigned long long bs = 0;
    int in = 0, out = 0;

    if (!f) {
        fprintf(stderr, "[hdm_discover] cannot read the memory block size: "
                "%s\n", strerror(errno));
        return -1;
    }
    if (fscanf(f, "%llx", &bs) != 1 || bs == 0) {
        fclose(f);
        fprintf(stderr, "[hdm_discover] unparsable memory block size\n");
        return -1;
    }
    fclose(f);
    if (node < 0 || bytes == 0) return -1;

    /* A block belongs to @node exactly when nodeN/memoryIDX exists. Every
     * block the range touches is checked, so a range that crosses a block
     * boundary cannot pass on its first block alone. */
    for (uint64_t b = pa / bs; b <= (pa + bytes - 1) / bs; b++) {
        char path[160];
        snprintf(path, sizeof(path),
                 "/sys/devices/system/node/node%d/memory%llu",
                 node, (unsigned long long)b);
        if (access(path, F_OK) == 0) in++; else out++;
    }
    return !out ? HDM_PA_INSIDE : !in ? HDM_PA_OUTSIDE : HDM_PA_MIXED;
}
