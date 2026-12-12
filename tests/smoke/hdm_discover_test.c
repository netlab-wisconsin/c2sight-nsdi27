/**
 * File: tests/smoke/hdm_discover_test.c
 * Author: Peichen Guo
 * Description:
 *   Smoke test for hdm_discover. Walks the discovery ladder, prints the
 *   resulting node, allocates a 4 KiB page on it, and verifies placement.
 *
 *   PASS CRITERION (exit code, not eyeball) — the node the test ends up
 *   using must look like this rig's HDM node:
 *
 *     1. it exists (0 <= node <= numa_max_node());
 *     2. it has NO CPUs. That is the defining property of an HDM node and
 *        it is step 2 of hdm_discover's own ladder;
 *     3. its total size is 8..24 GiB. The HDM on this host is ~16 GB
 *        (sysfs reports 16508392 kB = 15.74 GiB). The band is
 *        deliberately wide: its only job is to separate the HDM node from
 *        the two DRAM nodes, which are ~126 GiB each. It is NOT a claim
 *        that the HDM size is known to within a GiB;
 *     4. hdm_alloc + hdm_verify_page succeed, i.e. the page really landed
 *        on that node instead of silently spilling to a fallback node;
 *     5. with no --hdm-node override, the DISCOVERED node id must be 2.
 *        That is a fact about this host, not about the code, so it is
 *        skipped when the caller forces a node.
 *
 *   Needs no root and does not touch the FPGA: everything here is libnuma
 *   plus /sys/devices/system/node.
 *
 *   Usage: ./bin/hdm_discover_test [--hdm-node N]
 */

#include <numa.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "device/hdm_discover.h"

/* The HDM node on this host. Only checked when the node was
 * discovered rather than forced. */
#define EXPECTED_HDM_NODE   2

/* Wide band around the ~16 GB HDM. Only has to exclude the ~126 GiB DRAM
 * nodes; it is not a precision claim. */
#define HDM_MIN_BYTES  (8ULL  << 30)
#define HDM_MAX_BYTES  (24ULL << 30)

/* One-line failure note on stderr, naming expected vs seen. */
static int g_fails = 0;
#define FAILF(...)                                   \
    do {                                             \
        fprintf(stderr, "FAIL: " __VA_ARGS__);       \
        fputc('\n', stderr);                         \
        g_fails++;                                   \
    } while (0)

static int verdict(void)
{
    printf("%s\n", g_fails ? "FAIL" : "PASS");
    return g_fails ? 1 : 0;
}

/* Number of CPUs libnuma reports on @node, or -1 if it cannot be asked. */
static int node_ncpus(int node)
{
    struct bitmask *bm = numa_allocate_cpumask();
    int n;

    if (!bm)
        return -1;
    if (numa_node_to_cpus(node, bm) != 0) {
        numa_free_cpumask(bm);
        return -1;
    }
    n = (int)numa_bitmask_weight(bm);
    numa_free_cpumask(bm);
    return n;
}

int main(int argc, char **argv)
{
    int forced = -1;
    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--hdm-node") == 0 && i + 1 < argc) {
            forced = atoi(argv[++i]);
        }
    }

    int node = -1;
    if (forced >= 0) {
        node = forced;
        printf("[hdm_discover_test] using forced --hdm-node %d\n", node);
    } else {
        if (hdm_discover(&node) != 0) {
            FAILF("hdm_discover() expected to find a CPU-less HDM node, got "
                  "no candidate — is the CXL driver loaded and the device "
                  "enumerated?");
            return verdict();
        }
        printf("[hdm_discover_test] discovered HDM node = %d\n", node);

        if (node != EXPECTED_HDM_NODE)
            FAILF("discovered HDM node expected %d on this host, got %d",
                  EXPECTED_HDM_NODE, node);
    }

    /* --- the node must actually look like an HDM node ------------------- */
    if (numa_available() < 0) {
        FAILF("numa_available() expected >= 0, got a NUMA-less kernel");
        return verdict();
    }
    if (node < 0 || node > numa_max_node()) {
        FAILF("node %d expected in range 0..%d, got out of range",
              node, numa_max_node());
        return verdict();
    }

    int ncpus = node_ncpus(node);
    if (ncpus < 0)
        FAILF("numa_node_to_cpus(%d) expected a cpu mask, got an error", node);
    else if (ncpus != 0)
        FAILF("node %d expected 0 CPUs (an HDM node is CPU-less), got %d",
              node, ncpus);

    long long free_bytes = 0;
    long long size_bytes = numa_node_size64(node, &free_bytes);
    if (size_bytes <= 0) {
        FAILF("numa_node_size64(%d) expected a populated node, got %lld bytes",
              node, size_bytes);
    } else if ((unsigned long long)size_bytes < HDM_MIN_BYTES ||
               (unsigned long long)size_bytes > HDM_MAX_BYTES) {
        FAILF("node %d expected ~16 GB of HDM (band %llu..%llu MiB), got "
              "%lld MiB — the ladder probably picked a DRAM node",
              node, (unsigned long long)(HDM_MIN_BYTES >> 20),
              (unsigned long long)(HDM_MAX_BYTES >> 20), size_bytes >> 20);
    }

    void *p = hdm_alloc(4096, node);
    if (!p) {
        fprintf(stderr, "hdm_alloc failed\n");
        FAILF("hdm_alloc(4096, node %d) expected a buffer, got NULL", node);
        return verdict();
    }

    if (hdm_verify_page(p, node) != 0) {
        FAILF("hdm_verify_page expected the page to be resident on node %d, "
              "got a different node — the kernel spilled the allocation", node);
        hdm_free(p, 4096);
        return verdict();
    }
    printf("[hdm_discover_test] allocated 4 KiB at %p on node %d — verified\n",
           p, node);

    hdm_free(p, 4096);
    return verdict();
}
