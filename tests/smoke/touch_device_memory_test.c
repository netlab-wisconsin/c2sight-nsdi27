/**
 * File: tests/smoke/touch_device_memory_test.c
 * Author: Peichen Guo
 * Email: pguo36@wisc.edu
 * Date: 2026-05-21
 * Description:
 *   Deterministic CLST correlation test for CXL Type 2 HDM traffic.
 *
 *   Allocates a small buffer on a chosen NUMA node (default: node 2, the
 *   CPU-less node that the firmware/CFMWS maps onto this device's HDM),
 *   prints the physical address of every touched page, then hammers each
 *   cache line with clflush + reload so every access misses and forces a
 *   CXL.mem M2S MemRd over the link.
 *
 *   While this test runs, clst_monitor should observe CLST events on
 *   axistd0/axistd1 (device-address stream) whose byte addresses are
 *   exactly the page PA(s) printed below. That correlation proves the
 *   0x408xxxxxxx range in this build IS the HDM served by this device.
 *
 *   PASS CRITERION (exit code, not eyeball):
 *     the node is populated, every page is faulted with a real PFN, AND
 *     every touched page is CONFIRMED RESIDENT on the requested node via
 *     get_mempolicy(MPOL_F_NODE | MPOL_F_ADDR).
 *
 *     That last check is the load-bearing one. numa_alloc_onnode only
 *     REQUESTS placement; if the node is exhausted the kernel silently
 *     spills to a fallback node, and this program would then print host-DRAM
 *     PAs, hammer host DRAM, and the operator would conclude "no CLST beats,
 *     so this PA range is not the HDM" — the exact opposite of the truth.
 *     The check runs BEFORE the hammer, so a misplaced page aborts instead
 *     of wasting the monitor window.
 *
 *     NO CRITERION on the correlation itself. Whether the CLST sees beats at
 *     these PAs is decided in the OTHER terminal, by clst_monitor; this
 *     program is only the traffic source and cannot observe the answer.
 *
 *   Usage:
 *     # Terminal A (start the monitor first, filtered to our pages):
 *     sudo ./bin/clst_monitor -t 15 --filter-addr <PA> --filter-size <SIZE>
 *
 *     # Terminal B (sleep a beat so the monitor's RESET+START have settled):
 *     sudo ./bin/touch_device_memory_test [options]
 *
 *   Options:
 *     -n, --node <N>        NUMA node to allocate from (default 2)
 *     -p, --pages <N>       number of 4 KiB pages to touch (default 1)
 *     -r, --rounds <N>      clflush+reload rounds per page (default 1000)
 *     -i, --interval <us>   usleep between rounds (default 1000 µs)
 *     -d, --delay <s>       seconds to wait after printing PAs before the
 *                           hammer starts. Use this to copy the suggested
 *                           filter into a second terminal (default 3 s)
 *     -h, --help
 *
 *   Must be run as root for /proc/self/pagemap PFN access.
 */

#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <string.h>
#include <errno.h>
#include <unistd.h>
#include <fcntl.h>
#include <getopt.h>
#include <sys/mman.h>
#include <numa.h>
#include <numaif.h>     /* get_mempolicy — page-residency check */
#include <immintrin.h>  /* _mm_clflush, _mm_mfence */

#define PAGE_SIZE        4096UL
#define DEFAULT_NODE     2
#define DEFAULT_PAGES    1
#define DEFAULT_ROUNDS   1000
#define DEFAULT_INTERVAL 1000   /* µs */
#define DEFAULT_DELAY    3      /* s  */

static void usage(const char *prog)
{
    fprintf(stderr,
        "Usage: %s [options]\n"
        "  -n, --node <N>        NUMA node to allocate from (default %d)\n"
        "  -p, --pages <N>       number of 4 KiB pages to touch (default %d)\n"
        "  -r, --rounds <N>      clflush+reload rounds per page (default %d)\n"
        "  -i, --interval <us>   usleep between rounds (default %d µs)\n"
        "  -d, --delay <s>       wait this long after printing PAs before\n"
        "                        starting the hammer; gives you time to\n"
        "                        launch the monitor in another terminal\n"
        "                        (default %d s)\n"
        "  -h, --help            this message\n",
        prog, DEFAULT_NODE, DEFAULT_PAGES, DEFAULT_ROUNDS,
        DEFAULT_INTERVAL, DEFAULT_DELAY);
}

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

/* Which NUMA node the page containing @va is actually on, or -1 on error.
 * numa_alloc_onnode only *requests* a node; this reports where it landed. */
static int page_node(const void *va)
{
    int nid = -1;

    if (get_mempolicy(&nid, NULL, 0, (void *)va,
                      MPOL_F_NODE | MPOL_F_ADDR) != 0)
        return -1;
    return nid;
}

/* Translate a virtual address to its host-physical address via
 * /proc/self/pagemap. Returns 0 on failure. Requires root. */
static uintptr_t virt_to_phys(const void *va)
{
    int fd = open("/proc/self/pagemap", O_RDONLY);
    if (fd < 0) return 0;
    uint64_t entry = 0;
    off_t off = ((uintptr_t)va / PAGE_SIZE) * sizeof(entry);
    if (pread(fd, &entry, sizeof(entry), off) != (ssize_t)sizeof(entry)) {
        close(fd);
        return 0;
    }
    close(fd);
    if (!(entry & (1ULL << 63))) return 0;          /* page not present */
    uint64_t pfn = entry & ((1ULL << 55) - 1);
    return (uintptr_t)pfn * PAGE_SIZE
         + ((uintptr_t)va & (PAGE_SIZE - 1));
}

int main(int argc, char **argv)
{
    int      node     = DEFAULT_NODE;
    size_t   n_pages  = DEFAULT_PAGES;
    long     rounds   = DEFAULT_ROUNDS;
    long     interval = DEFAULT_INTERVAL;
    int      delay_s  = DEFAULT_DELAY;

    static struct option opts[] = {
        {"node",     required_argument, 0, 'n'},
        {"pages",    required_argument, 0, 'p'},
        {"rounds",   required_argument, 0, 'r'},
        {"interval", required_argument, 0, 'i'},
        {"delay",    required_argument, 0, 'd'},
        {"help",     no_argument,       0, 'h'},
        {0, 0, 0, 0}
    };

    int opt;
    while ((opt = getopt_long(argc, argv, "n:p:r:i:d:h", opts, NULL)) != -1) {
        switch (opt) {
            case 'n': node     = atoi(optarg); break;
            case 'p': n_pages  = (size_t)strtoul(optarg, NULL, 0); break;
            case 'r': rounds   = strtol(optarg, NULL, 0);  break;
            case 'i': interval = strtol(optarg, NULL, 0);  break;
            case 'd': delay_s  = atoi(optarg); break;
            case 'h': usage(argv[0]); return 0;
            default:  usage(argv[0]); return 1;
        }
    }
    if (n_pages == 0 || rounds <= 0) {
        fprintf(stderr, "pages and rounds must both be > 0\n");
        return 1;
    }

    /* ------------------------------------------------------------------ */
    /* 1. NUMA sanity                                                     */
    /* ------------------------------------------------------------------ */
    if (numa_available() < 0) {
        fprintf(stderr, "NUMA support is not available on this kernel\n");
        FAILF("numa_available() expected >= 0, got a NUMA-less kernel");
        return verdict();
    }
    if (node < 0 || node > numa_max_node()) {
        fprintf(stderr, "node %d out of range (max is %d)\n",
                node, numa_max_node());
        FAILF("--node expected 0..%d, got %d", numa_max_node(), node);
        return verdict();
    }
    long long free_b = 0;
    long long node_size = numa_node_size64(node, &free_b);
    if (node_size <= 0) {
        fprintf(stderr, "node %d has no usable memory\n", node);
        FAILF("node %d expected a populated node, got %lld bytes of memory",
              node, node_size);
        return verdict();
    }

    /* ------------------------------------------------------------------ */
    /* 2. Allocate the buffer ON that node and pin it                     */
    /* ------------------------------------------------------------------ */
    size_t buf_size = n_pages * PAGE_SIZE;
    void *buf = numa_alloc_onnode(buf_size, node);
    if (!buf) {
        perror("numa_alloc_onnode");
        fprintf(stderr,
                "(if this is EPERM/ENOMEM, are you root and is node %d "
                "actually populated?)\n", node);
        return 1;
    }
    if (mlock(buf, buf_size) != 0) {
        perror("mlock");
        numa_free(buf, buf_size);
        return 1;
    }

    /* Fault every page so each one has a PFN assigned. */
    volatile uint8_t *q = buf;
    for (size_t i = 0; i < buf_size; i += PAGE_SIZE)
        q[i] = (uint8_t)(i >> 12);

    /* ------------------------------------------------------------------ */
    /* 3. Resolve every page's phys address and print a clean summary     */
    /* ------------------------------------------------------------------ */
    uintptr_t *pa = calloc(n_pages, sizeof(*pa));
    if (!pa) {
        perror("calloc");
        munlock(buf, buf_size);
        numa_free(buf, buf_size);
        return 1;
    }
    for (size_t i = 0; i < n_pages; i++) {
        pa[i] = virt_to_phys((const void *)((uint8_t *)buf + i * PAGE_SIZE));
        if (pa[i] == 0) {
            fprintf(stderr,
                "virt_to_phys returned 0 for page %zu — are you running as root?\n",
                i);
            FAILF("virt_to_phys(page %zu) expected a PFN, got 0 — run as root",
                  i);
            free(pa);
            munlock(buf, buf_size);
            numa_free(buf, buf_size);
            return verdict();
        }
    }

    /* Every page must really be ON the requested node. numa_alloc_onnode only
     * asks; the kernel spills silently when the node is full, and a spilled
     * page turns this whole test into a host-DRAM hammer wearing HDM's name. */
    for (size_t i = 0; i < n_pages; i++) {
        const void *va = (const void *)((uint8_t *)buf + i * PAGE_SIZE);
        int got = page_node(va);

        if (got < 0)
            FAILF("get_mempolicy(page %zu) expected the resident node id, got "
                  "an error", i);
        else if (got != node)
            FAILF("page %zu (pa=0x%016lx) expected to be resident on node %d, "
                  "got node %d — numa_alloc_onnode spilled to a fallback node, "
                  "so these PAs are NOT device memory",
                  i, (unsigned long)pa[i], node, got);
    }
    if (g_fails) {
        free(pa);
        munlock(buf, buf_size);
        numa_free(buf, buf_size);
        return verdict();
    }

    printf("Configuration\n"
           "  NUMA node    : %d  (size %lld MB, free %lld MB)\n"
           "  pages        : %zu × 4 KiB  (total %zu B)\n"
           "  rounds       : %ld\n"
           "  interval     : %ld µs between rounds\n"
           "  startup wait : %d s\n\n",
           node, node_size >> 20, free_b >> 20,
           n_pages, buf_size, rounds, interval, delay_s);

    printf("Touched pages (virt → phys):\n");
    for (size_t i = 0; i < n_pages; i++) {
        printf("  page %2zu: va=%p  pa=0x%016lx\n",
               i, (void *)((uint8_t *)buf + i * PAGE_SIZE),
               (unsigned long)pa[i]);
    }

    /* Pretty filter range for the monitor: pa[0] .. pa[n-1]+PAGE_SIZE. */
    uintptr_t pa_lo = pa[0], pa_hi = pa[n_pages - 1] + PAGE_SIZE;
    for (size_t i = 1; i < n_pages; i++) {
        if (pa[i] < pa_lo) pa_lo = pa[i];
        if (pa[i] + PAGE_SIZE > pa_hi) pa_hi = pa[i] + PAGE_SIZE;
    }
    printf("\nMonitor incantation (run BEFORE the hammer starts):\n"
           "  sudo ./bin/clst_monitor -t %d \\\n"
           "       --filter-addr 0x%lx --filter-size 0x%lx\n\n",
           /* duration: a bit longer than the hammer phase */
           (int)((rounds * (interval + 100)) / 1000000 + delay_s + 5),
           (unsigned long)pa_lo,
           (unsigned long)(pa_hi - pa_lo));

    /* ------------------------------------------------------------------ */
    /* 4. Hold for `delay_s` so the operator can launch the monitor       */
    /* ------------------------------------------------------------------ */
    if (delay_s > 0) {
        printf("Waiting %d s for monitor to start ...\n", delay_s);
        fflush(stdout);
        sleep(delay_s);
    }

    /* ------------------------------------------------------------------ */
    /* 5. Hammer: clflush every cache line, then read it back. Each read  */
    /*    after a flush is a guaranteed miss → forces CXL.mem M2S MemRd.  */
    /*    A handful of rounds is enough to produce CLST events; we do     */
    /*    more so a few dropped events (errata 2.2.7.1) don't hide the    */
    /*    correlation.                                                     */
    /* ------------------------------------------------------------------ */
    printf("Hammering ...\n");
    fflush(stdout);

    uint64_t accum = 0;
    for (long r = 0; r < rounds; r++) {
        /* clflush every CL in the buffer */
        for (size_t off = 0; off < buf_size; off += 64)
            _mm_clflush((const void *)((uint8_t *)buf + off));
        _mm_mfence();

        /* read every CL — forces fresh fetch from the device */
        for (size_t off = 0; off < buf_size; off += 64) {
            accum += *(const volatile uint64_t *)((uint8_t *)buf + off);
        }

        if (interval > 0) usleep((useconds_t)interval);
    }

    printf("Done.  %ld rounds × %zu CLs = %ld reads issued\n",
           rounds, buf_size / 64, rounds * (long)(buf_size / 64));
    printf("(accum=0x%lx; printed to defeat dead-store elimination)\n",
           (unsigned long)accum);

    /* ------------------------------------------------------------------ */
    /* 6. Cleanup                                                         */
    /* ------------------------------------------------------------------ */
    free(pa);
    munlock(buf, buf_size);
    numa_free(buf, buf_size);
    return verdict();
}
