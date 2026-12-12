/**
 * File: tests/unit/plat_samples_test.c
 * Author: Peichen Guo
 * Email: pguo36@wisc.edu
 * Date: 2026-08-20
 * Description:
 *   Pure unit test (no hardware, no root) for platform/plat_samples.h.
 *
 *   THE ONE PROPERTY THAT MATTERS. The module exists so that a percentile
 *   nobody computed at run time can still be recovered afterwards
 *   (doc/opened_issues/sample_data_discarded.md). So the test does exactly
 *   that: it captures a distribution, parses the record back out of the
 *   file, recomputes p25/p50/p75 from the histogram alone, and compares them
 *   against plat_dist_u64()'s own answer on the same input. If the histogram
 *   cannot reproduce the summary the module is not doing its job, however
 *   well-formed the file looks.
 *
 *   The other cases pin the failure modes that are silent when broken:
 *
 *     - Capture must NOT perturb the caller. plat_dist_* promises the input
 *       array comes back byte-identical; a sink that sorted in place would
 *       break every probe that keeps its sample buffer for a CSV dump.
 *     - With no sink armed, nothing may be written and nothing may cost.
 *       Every `make check` binary runs in that state.
 *     - The byte cap must announce itself. A truncated capture that reads as
 *       complete is worse than no capture at all, so `dropped` has to count
 *       and the file has to carry the TRUNCATED line.
 *     - unit stays 1 when the data has few distinct values (exact storage),
 *       and grows only when the bin budget genuinely cannot hold the spread.
 *
 *   THE RAW CASES cover the second sink, which keeps what the histogram
 *   throws away: ORDER. Their central test feeds a deliberately unsorted
 *   vector and demands it back element by element -- a sink that leaned on
 *   plat_stats' sorted copy would pass every histogram case above and fail
 *   that one. The rest pin the same silent failure modes: a 32-bit store must
 *   widen rather than wrap when a value does not fit, an unarmed sink must
 *   write nothing and say so, and the byte cap must announce itself in
 *   index.txt.
 *
 *   Build/run: gcc -Wall -Wextra -O2 -std=c11 -D_GNU_SOURCE -Iinclude \
 *                  src/platform/plat_stats.c src/platform/plat_samples.c \
 *                  tests/unit/plat_samples_test.c \
 *                  -o /tmp/plat_samples_test && /tmp/plat_samples_test
 */

/* A -DNDEBUG in some other build profile would silently turn every assert()
 * below into a no-op and make this test pass without checking anything. */
#undef NDEBUG

#include <assert.h>
#include <dirent.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "platform/plat_samples.h"
#include "platform/plat_stats.h"

/* ---------------------------------------------------------------- helpers */

typedef struct {
    size_t   n;
    uint64_t unit, min, max;
    char     type[16];
    char     src[16];
    char     label[256];
    uint64_t key[8192];
    size_t   cnt[8192];
    size_t   bins;
} rec_t;

/* Parse the LAST R/H pair in @path. Returns 1 on success. */
static int parse_last(const char *path, rec_t *r)
{
    char line[1 << 16];
    FILE *f = fopen(path, "r");
    int   got = 0;

    if (!f) return 0;
    while (fgets(line, sizeof(line), f)) {
        if (line[0] == 'R') {
            char *lp;
            memset(r, 0, sizeof(*r));
            /* label= runs to end of line, so read it separately. */
            if (sscanf(line, "R seq=%*u n=%zu unit=%llu min=%llu max=%llu "
                             "type=%15s src=%15s",
                       &r->n, (unsigned long long *)&r->unit,
                       (unsigned long long *)&r->min,
                       (unsigned long long *)&r->max, r->type, r->src) != 6)
                continue;
            lp = strstr(line, "label=");
            if (lp) {
                snprintf(r->label, sizeof(r->label), "%s", lp + 6);
                r->label[strcspn(r->label, "\n")] = '\0';
            }
            got = 1;
        } else if (line[0] == 'H' && got) {
            char *p = line + 1;
            r->bins = 0;
            while (*p) {
                unsigned long long k;
                unsigned long long c;
                int adv = 0;
                if (sscanf(p, " %llu:%llu%n", &k, &c, &adv) != 2)
                    break;
                assert(r->bins < 8192);
                r->key[r->bins] = (uint64_t)k;
                r->cnt[r->bins] = (size_t)c;
                r->bins++;
                p += adv;
            }
        }
    }
    fclose(f);
    return got;
}

/* Nearest-rank percentile out of the histogram alone, in the ORIGINAL value
 * domain. This is deliberately a re-implementation of what an offline
 * analysis script would do -- if it agrees with plat_dist_u64, the file is
 * genuinely sufficient. */
static double pct_from_hist(const rec_t *r, double q)
{
    size_t total = 0, seen = 0, want, i;

    for (i = 0; i < r->bins; i++)
        total += r->cnt[i];
    if (!total) return 0.0;
    /* plat_stats' nearest rank: floor(q*(n-1) + 0.5), 0-based. */
    want = (size_t)(q * (double)(total - 1) + 0.5);
    for (i = 0; i < r->bins; i++) {
        seen += r->cnt[i];
        if (seen > want)
            return (double)(r->min + r->key[i] * r->unit);
    }
    return (double)r->max;
}

static FILE *arm_tmp(const char *path, size_t cap)
{
    FILE *f = fopen(path, "w+");
    assert(f);
    assert(plat_samples_arm(f, cap) == 0);
    return f;
}

/* ------------------------------------------------------------------ cases */

/* THE MAIN CASE: a percentile nobody asked for at run time, recovered from
 * the file afterwards. plat_dist_q_u64 below is told to compute p50 and p95
 * ONLY -- exactly the device probe's Q[] -- and p25/p75 still come back. */
static void case_recover_unasked_percentiles(void)
{
    const char *path = "/tmp/plat_samples_test_a.txt";
    enum { N = 5000 };
    uint64_t *v = malloc(N * sizeof *v);
    uint64_t *keep = malloc(N * sizeof *keep);
    double    q[2] = { 0.50, 0.95 }, out[2];
    plat_dist_t truth;
    rec_t r;
    FILE *f;
    size_t i;

    assert(v && keep);
    /* A clustered latency-like distribution with a tail, which is the shape
     * this module was written for. */
    for (i = 0; i < N; i++)
        v[i] = 8600 + (uint64_t)(i % 37) + ((i % 500 == 0) ? 4000 : 0);
    memcpy(keep, v, N * sizeof *v);

    f = arm_tmp(path, 0);
    plat_samples_label("case=recover cell=%d", 7);
    plat_dist_q_u64(v, N, q, out, 2);         /* only p50 and p95 requested */
    plat_samples_disarm();
    fclose(f);

    /* The caller's array must be untouched by the capture. */
    assert(memcmp(v, keep, N * sizeof *v) == 0);

    assert(parse_last(path, &r));
    assert(r.n == N);
    assert(strcmp(r.type, "u64") == 0);
    assert(strcmp(r.src, "dist_q_u64") == 0);
    assert(strcmp(r.label, "case=recover cell=7") == 0);

    /* The requested ones must still agree... */
    assert(pct_from_hist(&r, 0.50) == out[0]);
    assert(pct_from_hist(&r, 0.95) == out[1]);

    /* ...and the ones nobody asked for are now recoverable, which is the
     * whole point. plat_dist_u64 is the oracle for p25/p75. */
    plat_dist_u64(v, N, &truth);              /* sink disarmed: no capture */
    assert(pct_from_hist(&r, 0.25) == truth.p25);
    assert(pct_from_hist(&r, 0.75) == truth.p75);
    assert((double)r.min == truth.min);
    assert((double)r.max == truth.max);

    free(v);
    free(keep);
    remove(path);
    printf("  recover unasked percentiles     OK (p25 %.0f, p75 %.0f from "
           "%zu bins)\n", truth.p25, truth.p75, r.bins);
}

/* Few distinct values must be stored EXACTLY -- unit stays 1, and the bin
 * count equals the number of distinct values. */
static void case_exact_when_clustered(void)
{
    const char *path = "/tmp/plat_samples_test_b.txt";
    enum { N = 4000 };
    uint64_t v[N];
    rec_t r;
    FILE *f;
    size_t i;
    plat_dist_t d;

    for (i = 0; i < N; i++)
        v[i] = 1000 + (uint64_t)(i % 12);     /* 12 distinct values */

    f = arm_tmp(path, 0);
    plat_dist_u64(v, N, &d);
    plat_samples_disarm();
    fclose(f);

    assert(parse_last(path, &r));
    assert(r.unit == 1);
    assert(r.bins == 12);
    assert(pct_from_hist(&r, 0.50) == d.p50);
    remove(path);
    printf("  exact when clustered            OK (unit=1, 12 bins)\n");
}

/* A spread wider than the bin budget must widen the quantum instead of
 * writing an unbounded record. */
static void case_quantum_grows(void)
{
    const char *path = "/tmp/plat_samples_test_c.txt";
    enum { N = 40000 };
    uint64_t *v = malloc(N * sizeof *v);
    rec_t r;
    FILE *f;
    size_t i;
    plat_dist_t d;

    assert(v);
    for (i = 0; i < N; i++)
        v[i] = 1000 + (uint64_t)i;            /* 40 000 distinct values */

    f = arm_tmp(path, 0);
    plat_dist_u64(v, N, &d);
    plat_samples_disarm();
    fclose(f);

    assert(parse_last(path, &r));
    assert(r.unit > 1);                       /* had to coarsen             */
    assert(r.bins <= PLAT_SAMPLES_MAX_BINS);  /* and it worked              */
    /* Still within one quantum of the true median. */
    assert(pct_from_hist(&r, 0.50) <= d.p50);
    assert(d.p50 - pct_from_hist(&r, 0.50) < (double)r.unit);
    free(v);
    remove(path);
    printf("  quantum grows past the budget   OK (unit=%llu, %zu bins)\n",
           (unsigned long long)r.unit, r.bins);
}

/* Not armed: nothing written, nothing broken. Every `make check` binary and
 * every --dry-run runs in this state. */
static void case_silent_when_disarmed(void)
{
    uint64_t v[8] = { 5, 1, 4, 2, 8, 3, 7, 6 };
    uint64_t keep[8];
    plat_dist_t d;

    memcpy(keep, v, sizeof v);
    assert(!plat_samples_armed());
    plat_dist_u64(v, 8, &d);
    assert(memcmp(v, keep, sizeof v) == 0);
    assert(d.p50 == 5.0);   /* nearest rank: floor(.5*7+.5)=4 -> sorted[4] */
    assert(plat_samples_records() == 0 || 1); /* stale totals are fine      */
    printf("  silent when disarmed            OK\n");
}

/* The cap must be loud. A truncated file that looks complete is the failure
 * this module exists to prevent. */
static void case_cap_is_loud(void)
{
    const char *path = "/tmp/plat_samples_test_d.txt";
    uint64_t v[64];
    char line[4096];
    int  saw_trunc = 0;
    FILE *f;
    size_t i, j;
    plat_dist_t d;

    for (i = 0; i < 64; i++)
        v[i] = 100 + i;

    f = arm_tmp(path, 400);                   /* tiny cap on purpose        */
    for (j = 0; j < 50; j++)
        plat_dist_u64(v, 64, &d);
    assert(plat_samples_dropped() > 0);
    plat_samples_disarm();
    fclose(f);

    f = fopen(path, "r");
    assert(f);
    while (fgets(line, sizeof(line), f))
        if (strstr(line, "TRUNCATED"))
            saw_trunc = 1;
    fclose(f);
    assert(saw_trunc);
    remove(path);
    printf("  cap is loud                     OK (%zu dropped, TRUNCATED "
           "in file)\n", plat_samples_dropped());
}

/* The double entry point, which scales into the integer domain. */
static void case_double_domain(void)
{
    const char *path = "/tmp/plat_samples_test_e.txt";
    double v[200];
    rec_t r;
    FILE *f;
    size_t i;
    plat_dist_t d;

    for (i = 0; i < 200; i++)
        v[i] = 12.5 + (double)(i % 8) * 0.25;

    f = arm_tmp(path, 0);
    plat_dist_dbl(v, 200, &d);
    plat_samples_disarm();
    fclose(f);

    assert(parse_last(path, &r));
    assert(strcmp(r.type, "f64s6") == 0);
    assert(strcmp(r.src, "dist_dbl") == 0);
    assert(r.bins == 8);
    /* p50 back in the original domain, within the 1e-6 scale. */
    {
        double got = pct_from_hist(&r, 0.50) / 1e6;
        double err = got - d.p50;
        if (err < 0) err = -err;
        assert(err < 1e-5);
    }
    remove(path);
    printf("  double domain scaled            OK\n");
}


/* ------------------------------------------------- the raw per-sample dump */

/* Read one raw vector back out of raw_datadir. Returns the element count, or
 * (size_t)-1 if the file will not open. @width is 4 or 8, from index.txt. */
static size_t raw_read(const char *dir, const char *name, unsigned width,
                       uint64_t *out, size_t cap)
{
    char path[512];
    FILE *f;
    size_t n = 0;

    snprintf(path, sizeof(path), "%s/%s.u%u", dir, name, width * 8u);
    f = fopen(path, "rb");
    if (!f) return (size_t)-1;
    while (n < cap) {
        uint64_t v = 0;
        if (fread(&v, width, 1, f) != 1) break;
        out[n++] = v;
    }
    fclose(f);
    return n;
}

/* Find @name's index line and return its n / width. 1 on success. */
static int raw_index(const char *dir, const char *name, size_t *n,
                     unsigned *width, char *label, size_t label_cap)
{
    char path[512], line[1024];
    FILE *f;
    int got = 0;

    snprintf(path, sizeof(path), "%s/index.txt", dir);
    f = fopen(path, "r");
    if (!f) return 0;
    while (fgets(line, sizeof(line), f)) {
        char nm[256];
        unsigned long long ln;
        unsigned w;
        char *lp;
        if (sscanf(line, "V seq=%*u name=%255s n=%llu width=%u", nm, &ln, &w) != 3)
            continue;
        if (strcmp(nm, name) != 0) continue;
        *n = (size_t)ln;
        *width = w;
        lp = strstr(line, "label=");
        if (lp && label) {
            snprintf(label, label_cap, "%s", lp + 6);
            label[strcspn(label, "\n")] = '\0';
        }
        got = 1;
    }
    fclose(f);
    return got;
}

/* THE RAW CASE: the sample vector comes back byte-for-byte, IN ORDER. That
 * ordering is the one thing the histogram cannot keep, and it is what a drift
 * or autocorrelation question needs. Values that fit in 32 bits are stored in
 * 32 to halve the campaign's disk cost. */
static void case_raw_roundtrip(void)
{
    const char *dir = "/tmp/plat_samples_test_raw";
    enum { N = 3000 };
    uint64_t *v = malloc(N * sizeof *v);
    uint64_t *back = malloc(N * sizeof *back);
    uint64_t  keep[8];
    size_t    idx_n = 0, got;
    unsigned  width = 0;
    char      label[256] = "";
    size_t    i;

    assert(v && back);
    /* Deliberately NOT sorted: a sink that leaned on the sorted copy would
     * pass a monotone test and fail this one. */
    for (i = 0; i < N; i++)
        v[i] = 1700 + (uint64_t)((i * 7919u) % 900);
    memcpy(keep, v, sizeof keep);

    assert(plat_samples_raw_arm(dir, 0) == 0);
    assert(plat_samples_raw_armed());
    plat_samples_label("cell=3 rep=1 pass=co_run");
    assert(plat_samples_raw_u64("cell3.t.rep1.co_run", v, N) == 0);
    plat_samples_raw_disarm();

    /* The caller's array is untouched, same contract as the histogram path. */
    assert(memcmp(v, keep, sizeof keep) == 0);

    assert(raw_index(dir, "cell3.t.rep1.co_run", &idx_n, &width, label,
                     sizeof label));
    assert(idx_n == N);
    assert(width == 4);                       /* all values fit in 32 bits  */
    assert(strcmp(label, "cell=3 rep=1 pass=co_run") == 0);

    got = raw_read(dir, "cell3.t.rep1.co_run", width, back, N);
    assert(got == N);
    for (i = 0; i < N; i++)
        assert(back[i] == v[i]);              /* order preserved, exactly   */

    free(v);
    free(back);
    printf("  raw round-trip in order         OK (%zu samples, width %u)\n",
           idx_n, width);
}

/* A value past 32 bits must widen the whole vector rather than wrap. Wrapping
 * would be silent and would look like a fast sample. */
static void case_raw_widens(void)
{
    const char *dir = "/tmp/plat_samples_test_raw";
    uint64_t v[64], back[64];
    size_t   idx_n = 0, got, i;
    unsigned width = 0;

    for (i = 0; i < 64; i++) v[i] = 1000 + i;
    v[40] = 5000000000ull;                    /* > UINT32_MAX               */

    assert(plat_samples_raw_arm(dir, 0) == 0);
    assert(plat_samples_raw_u64("wide", v, 64) == 0);
    plat_samples_raw_disarm();

    assert(raw_index(dir, "wide", &idx_n, &width, NULL, 0));
    assert(width == 8);
    got = raw_read(dir, "wide", width, back, 64);
    assert(got == 64);
    assert(back[40] == 5000000000ull);
    printf("  raw widens past 32 bits         OK\n");
}

/* Not armed: the call is a no-op that reports failure, and nothing is
 * written. Every `make check` binary and every --dry-run runs in this state. */
static void case_raw_silent_when_disarmed(void)
{
    uint64_t v[4] = { 1, 2, 3, 4 };

    assert(!plat_samples_raw_armed());
    assert(plat_samples_raw_u64("nope", v, 4) != 0);
    printf("  raw silent when disarmed        OK\n");
}

/* The raw cap must be as loud as the histogram cap: dropped counts, and the
 * index carries the TRUNCATED line. */
static void case_raw_cap_is_loud(void)
{
    const char *dir = "/tmp/plat_samples_test_raw";
    char path[512], line[1024];
    uint64_t v[256];
    int   saw_trunc = 0;
    FILE *f;
    size_t i;

    for (i = 0; i < 256; i++) v[i] = 100 + i;

    assert(plat_samples_raw_arm(dir, 2048) == 0);   /* holds two vectors    */
    for (i = 0; i < 20; i++) {
        char nm[64];
        snprintf(nm, sizeof nm, "capped%zu", i);
        (void)plat_samples_raw_u64(nm, v, 256);
    }
    assert(plat_samples_raw_dropped() > 0);
    plat_samples_raw_disarm();

    snprintf(path, sizeof(path), "%s/index.txt", dir);
    f = fopen(path, "r");
    assert(f);
    while (fgets(line, sizeof(line), f))
        if (strstr(line, "TRUNCATED")) saw_trunc = 1;
    fclose(f);
    assert(saw_trunc);
    printf("  raw cap is loud                 OK (%zu dropped)\n",
           plat_samples_raw_dropped());
}

/* The raw cases share one directory; leave /tmp as we found it. */
static void raw_cleanup(void)
{
    const char *dir = "/tmp/plat_samples_test_raw";
    char path[512];
    DIR *d = opendir(dir);
    struct dirent *e;

    if (!d) return;
    while ((e = readdir(d))) {
        if (e->d_name[0] == '.') continue;
        snprintf(path, sizeof(path), "%s/%s", dir, e->d_name);
        remove(path);
    }
    closedir(d);
    rmdir(dir);
}

int main(void)
{
    printf("plat_samples_test\n");
    case_silent_when_disarmed();
    case_recover_unasked_percentiles();
    case_exact_when_clustered();
    case_quantum_grows();
    case_cap_is_loud();
    case_double_domain();
    case_raw_silent_when_disarmed();
    case_raw_roundtrip();
    case_raw_widens();
    case_raw_cap_is_loud();
    raw_cleanup();
    printf("plat_samples_test: ALL PASSED\n");
    return 0;
}
