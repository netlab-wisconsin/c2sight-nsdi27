/* tlt_synth.c -- hand-computable workloads for the trace chain.
 * Execution sheet: doc/specs/2026-09-08-track-less-trace-plan.zh.md Task 5,
 * expectations frozen in section 0.9 (rows synth_scan2_1k, synth_hotcold_4k).
 *
 *   scan2  : read every line of an N-line buffer once, twice; one marker pair
 *            per pass.  ROI = both passes (roi_skip=0, roi_count=2).
 *   hotcold: N times { 8 B read of one hot line; 1 B store at offset 7 of cold
 *            line i }.  One marker pair (roi_skip=0, roi_count=1).
 *
 * The expected record counts are in tests/unit/test_tlt_e2e.py.  Two rules keep
 * them exact:
 *
 *   1. Every access inside a marker pair is `volatile`, so -O2 can neither
 *      hoist it out of the loop nor fold two of them into one wider access.
 *      The `sink` defeats dead-store elimination on the reads.
 *   2. The loop bound and the buffer base are COPIED INTO LOCALS before the
 *      first marker.  `&g_lines` is handed to the plat_cli option table, so
 *      g_lines is an addressable object: read directly inside the loop, the
 *      compiler is entitled to re-load it from memory on every iteration
 *      (the volatile accesses and the markers' "memory" clobber are exactly
 *      the barriers that would force such a re-load), and each re-load would
 *      be one EXTRA 8-byte record.  The locals `n` and `b` have no address
 *      taken, so they stay in registers across both barriers.
 *
 * Nothing between TLT_ROI_BEGIN() and TLT_ROI_END() calls printf, malloc, or
 * any syscall: the ROI must contain only the loop's own loads and stores. */
#include <inttypes.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "tlt_marker.h"
#include "platform/plat_cli.h"

static long long g_lines = 1024;
static const char *g_pattern = "scan2";

int main(int argc, char **argv)
{
    const plat_opt_t opts[] = {
        { "lines",   PLAT_OPT_U64, &g_lines,   "lines of 64 B in the buffer (default 1024)" },
        { "pattern", PLAT_OPT_STR, &g_pattern, "scan2 | hotcold" },
        { NULL, 0, NULL, NULL },
    };
    int prc = plat_cli_parse(argc, argv, opts, "tlt_synth",
                             "hand-computable workloads for the trace chain");
    if (prc) return prc > 0 ? 0 : 1;
    if (g_lines < 1 || g_lines > (1LL << 30)) { fprintf(stderr, "--lines out of range\n"); return 1; }

    size_t bytes = (size_t)(g_lines + 1) * 64;
    uint8_t *buf = aligned_alloc(4096, (bytes + 4095) & ~(size_t)4095);
    if (!buf) { fprintf(stderr, "aligned_alloc failed\n"); return 1; }
    memset(buf, 1, bytes);

    /* See rule 2 in the file comment: never read g_lines or buf inside a ROI. */
    const long long n = g_lines;
    uint8_t *const b = buf;
    uint64_t sink = 0;

    if (!strcmp(g_pattern, "scan2")) {
        for (int pass = 0; pass < 2; pass++) {
            TLT_ROI_BEGIN();
            for (long long i = 0; i < n; i++)
                sink += *(volatile uint64_t *)(b + (size_t)i * 64);
            TLT_ROI_END();
        }
    } else if (!strcmp(g_pattern, "hotcold")) {
        uint8_t *const hot = b;
        uint8_t *const cold = b + 64;
        TLT_ROI_BEGIN();
        for (long long i = 0; i < n; i++) {
            sink += *(volatile uint64_t *)hot;
            *(volatile uint8_t *)(cold + (size_t)i * 64 + 7) = (uint8_t)i;
        }
        TLT_ROI_END();
    } else {
        fprintf(stderr, "unknown --pattern %s\n", g_pattern);
        free(buf);
        return 2;
    }

    __asm__ __volatile__("" :: "r"(sink));
    printf("tlt_synth: %s lines=%lld sink=%" PRIu64 "\n", g_pattern, g_lines, sink);
    free(buf);
    return 0;
}
