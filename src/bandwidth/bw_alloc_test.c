/**
 * File: src/bandwidth/bw_alloc_test.c
 * Author: Peichen Guo
 * Email: pguo36@wisc.edu
 * Description:
 *   Root self-test for the bandwidth harness allocator (src/bandwidth/
 *   bw_alloc.c). Run it once per node/page-size combination before trusting
 *   any bandwidth number, because every downstream consumer feeds
 *   chunks[].phys straight to the traffic generator: a wrong PA does not fail
 *   loudly, it makes the FPGA stream against unrelated physical memory.
 *
 *   What it asserts:
 *     - nchunks > 0 and sum(chunks[].bytes) == buf->bytes. The chunk list is
 *       the only description callers get; if it does not add up, a caller
 *       walking chunks would under- or over-run the buffer.
 *     - every hugetlb chunk PA is hp_bytes aligned. A hugepage is physically
 *       contiguous by construction, so a misaligned PA means the pagemap read
 *       (or the hugetlb assumption) is wrong.
 *     - the first and last 8 bytes of every chunk round-trip a pattern, which
 *       catches a chunk whose length ran past the real mapping.
 *
 *   Usage:
 *     sudo bin/bw_alloc_test [--node N] [--bytes B] [--hp 4K|2M|1G]
 *       --node N    NUMA node to bind to (default 1 = LS, the CXL socket)
 *       --bytes B   size, plain integer or K/M/G suffix (default 8M)
 *       --hp SIZE   requested page size (default 2M); falls back automatically
 */

#ifndef _GNU_SOURCE
#define _GNU_SOURCE   /* the Makefile already passes -D_GNU_SOURCE */
#endif

#include <errno.h>
#include <inttypes.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <unistd.h>

#include "bandwidth/bw_alloc.h"

#define TEST_NAME       "bw_alloc_test"
#define DEFAULT_NODE    1
#define DEFAULT_BYTES   (8ULL << 20)
#define DEFAULT_HP      BW_HP_2M

/**
 * parse_size - "4096", "8M", "2MiB", "1G" -> bytes.
 *
 * Returns 0 on success, -1 on a malformed string or an overflowing value.
 */
static int parse_size(const char *s, size_t *out)
{
    if (!s || !*s)
        return -1;

    errno = 0;
    char *end = NULL;
    unsigned long long v = strtoull(s, &end, 0);
    if (end == s || errno != 0)
        return -1;

    unsigned long long mult = 1;
    switch (*end) {
    case 'k': case 'K': mult = 1ULL << 10; end++; break;
    case 'm': case 'M': mult = 1ULL << 20; end++; break;
    case 'g': case 'G': mult = 1ULL << 30; end++; break;
    case '\0':                                    break;
    default:  return -1;
    }
    /* Accept the "iB" / "B" tails people habitually type. */
    if (*end == 'i')
        end++;
    if (*end == 'B' || *end == 'b')
        end++;
    if (*end != '\0')
        return -1;

    if (v != 0 && mult > (unsigned long long)SIZE_MAX / v)
        return -1;

    *out = (size_t)(v * mult);
    return 0;
}

static int parse_hp(const char *s, size_t *out)
{
    if (!strcasecmp(s, "4K"))      { *out = BW_HP_4K; return 0; }
    if (!strcasecmp(s, "2M"))      { *out = BW_HP_2M; return 0; }
    if (!strcasecmp(s, "1G"))      { *out = BW_HP_1G; return 0; }
    return -1;
}

static void usage(void)
{
    printf("Usage: sudo bin/" TEST_NAME
           " [--node N] [--bytes B] [--hp 4K|2M|1G]\n"
           "  --node N    NUMA node (default %d)\n"
           "  --bytes B   size, K/M/G suffix accepted (default 8M)\n"
           "  --hp SIZE   requested page size (default 2M)\n",
           DEFAULT_NODE);
}

int main(int argc, char **argv)
{
    int    node     = DEFAULT_NODE;
    size_t bytes    = (size_t)DEFAULT_BYTES;
    size_t hp_bytes = DEFAULT_HP;

    /* The allocator's diagnostics go to stderr and the report to stdout;
     * line-buffering keeps them in causal order when the run is piped to a
     * log file. */
    setvbuf(stdout, NULL, _IOLBF, 0);

    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--node") && i + 1 < argc) {
            node = atoi(argv[++i]);
        } else if (!strcmp(argv[i], "--bytes") && i + 1 < argc) {
            if (parse_size(argv[++i], &bytes) != 0 || bytes == 0) {
                fprintf(stderr, "[%s] bad --bytes '%s'\n", TEST_NAME, argv[i]);
                return 1;
            }
        } else if (!strcmp(argv[i], "--hp") && i + 1 < argc) {
            if (parse_hp(argv[++i], &hp_bytes) != 0) {
                fprintf(stderr, "[%s] bad --hp '%s'\n", TEST_NAME, argv[i]);
                return 1;
            }
        } else if (!strcmp(argv[i], "--help") || !strcmp(argv[i], "-h")) {
            usage();
            return 0;
        } else {
            fprintf(stderr, "[%s] unknown argument '%s'\n", TEST_NAME, argv[i]);
            usage();
            return 1;
        }
    }

    if (geteuid() != 0)
        fprintf(stderr, "[%s] not running as root — /proc/self/pagemap will "
                        "hide the PFNs and the allocation will fail\n",
                TEST_NAME);

    printf("[%s] request: node=%d bytes=%zu hp=%zu\n",
           TEST_NAME, node, bytes, hp_bytes);

    bw_buf_t *b = bw_alloc(bytes, node, hp_bytes);
    if (!b) {
        fprintf(stderr, "[%s] FAIL: bw_alloc returned NULL\n", TEST_NAME);
        return 1;
    }

    bw_buf_describe(b, "selftest");

    int fail = 0;

    if (b->nchunks <= 0) {
        fprintf(stderr, "[%s] FAIL: nchunks=%d\n", TEST_NAME, b->nchunks);
        fail = 1;
    }

    /* Chunk table. Capped so a 4 KiB fallback of a large buffer does not
     * bury the verdict under thousands of lines. */
    const int print_cap = 64;
    printf("[%s] chunks (%d):\n", TEST_NAME, b->nchunks);
    for (int i = 0; i < b->nchunks; i++) {
        if (i == print_cap && b->nchunks > print_cap + 1) {
            printf("  ... %d more chunks elided ...\n",
                   b->nchunks - print_cap - 1);
        }
        if (i < print_cap || i == b->nchunks - 1) {
            printf("  [%5d] virt=%p phys=0x%012" PRIx64 " bytes=%zu\n",
                   i, b->chunks[i].virt, b->chunks[i].phys, b->chunks[i].bytes);
        }
    }

    size_t sum = 0;
    for (int i = 0; i < b->nchunks; i++)
        sum += b->chunks[i].bytes;
    if (sum != b->bytes) {
        fprintf(stderr, "[%s] FAIL: chunk sum %zu != bytes %zu\n",
                TEST_NAME, sum, b->bytes);
        fail = 1;
    }

    if (b->used_hugetlb) {
        for (int i = 0; i < b->nchunks; i++) {
            if (b->chunks[i].phys % b->hp_bytes != 0) {
                fprintf(stderr,
                        "[%s] FAIL: chunk %d phys 0x%" PRIx64 " is not %zu "
                        "aligned\n",
                        TEST_NAME, i, b->chunks[i].phys, b->hp_bytes);
                fail = 1;
            }
        }
    }

    /* Touch both ends of every chunk: proves the whole advertised length is
     * mapped, not just the head page we faulted during allocation. */
    for (int i = 0; i < b->nchunks; i++) {
        if (b->chunks[i].bytes < 16)
            continue;
        volatile uint64_t *head = (volatile uint64_t *)b->chunks[i].virt;
        volatile uint64_t *tail = (volatile uint64_t *)
            ((unsigned char *)b->chunks[i].virt + b->chunks[i].bytes - 8);

        uint64_t pat_h = 0xA5A5A5A500000000ULL | (uint64_t)i;
        uint64_t pat_t = 0x5A5A5A5A00000000ULL | (uint64_t)i;
        *head = pat_h;
        *tail = pat_t;
        if (*head != pat_h || *tail != pat_t) {
            fprintf(stderr,
                    "[%s] FAIL: chunk %d readback mismatch (head 0x%016"
                    PRIx64 " tail 0x%016" PRIx64 ")\n",
                    TEST_NAME, i, (uint64_t)*head, (uint64_t)*tail);
            fail = 1;
        }
    }

    printf("[%s] lines=%" PRIu64 " map_bytes=%zu usable=%zu\n",
           TEST_NAME, bw_lines(b), b->map_bytes, b->bytes);

    bw_free(b);

    if (fail) {
        printf("[%s] FAIL\n", TEST_NAME);
        return 1;
    }
    printf("[%s] PASS\n", TEST_NAME);
    return 0;
}
