/**
 * File: src/platform/plat_samples.c
 * Author: Peichen Guo
 * Description: Implementation of platform/plat_samples.h.
 *
 *   THE FILE FORMAT is line-oriented text, because the first thing anyone
 *   does with a new artifact is `head` it. Two lines per record:
 *
 *     R seq=12 n=7000 unit=2 min=1620 max=9812 type=u64 label=cell=0 pass=co_run
 *     H 0:3 1:12 5:400 6:1024 ...
 *
 *   `label=` is LAST on the R line and runs to end-of-line, so a label may
 *   contain spaces and a reader can split on the first '=' after "label".
 *   H holds only the NON-EMPTY bins, ascending by key; bin k covers
 *   [min + k*unit, min + (k+1)*unit). Recovering a percentile is a running
 *   sum over H.
 *
 *   WHY unit IS CHOSEN BY DOUBLING rather than computed once. The obvious
 *   formula unit = span/MAX_BINS + 1 bounds the KEY SPACE but not the number
 *   of non-empty bins... which is what actually costs bytes, and which for
 *   clustered latency data is far smaller. So the code starts at unit = 1
 *   (exact) and doubles only while the data really does need more than
 *   MAX_BINS bins. A distribution with 60 distinct tick values is therefore
 *   stored EXACTLY, not quantised to 1/4096 of its span.
 *
 *   THE DOUBLING TERMINATES because every doubling at least halves the bin
 *   count once unit exceeds the smallest gap, and unit is capped at the span
 *   itself (one bin). The loop is bounded by 64 iterations by construction.
 *
 *   DOUBLES ARE CAPTURED AS SCALED INTEGERS. plat_dist_dbl's callers pass
 *   ns and GiB/s, so a fixed 1e6 scale keeps six decimals and lets one
 *   integer histogram serve both entry points. Values that overflow the
 *   scale fall back to unscaled, and the R line says which happened via
 *   `type=f64s6` vs `type=f64`.
 *
 *   THE RAW DUMP AT THE BOTTOM OF THIS FILE is the other half, and it is
 *   text-plus-binary rather than text: <dir>/index.txt is the head-able part
 *   and each vector is a bare little-endian array beside it. Binary because
 *   order is the whole point of keeping it -- 65 536 samples per pass, 45
 *   passes per host_bw_lat run -- and 4 bytes a sample is what makes a 36-run
 *   campaign cost 120 MB instead of a third of a gigabyte on a root
 *   filesystem that is already 100 %% full.
 */

#include <errno.h>
#include <stdarg.h>
#include <stdlib.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/types.h>

#include "platform/plat_samples.h"

#define LABEL_MAX   200u
#define SCALE_F64   1000000.0        /* 1e6: six decimals on ns and GiB/s */
#define PATH_MAX_S  1024u            /* run dirs here are short; this is slack */

static FILE   *g_sink;
static size_t  g_cap;                /* 0 = no cap                        */
static size_t  g_bytes;
static size_t  g_records;
static size_t  g_dropped;
static int     g_truncated;
static char    g_label[LABEL_MAX + 1] = "?";

int plat_samples_arm(FILE *sink, size_t cap_bytes)
{
    if (!sink || g_sink)
        return -1;
    g_sink      = sink;
    g_cap       = cap_bytes;
    g_bytes     = 0;
    g_records   = 0;
    g_dropped   = 0;
    g_truncated = 0;
    strcpy(g_label, "?");
    g_bytes += (size_t)fprintf(g_sink,
        "# plat_samples v1 -- sparse histograms of every distribution this "
        "run summarised.\n"
        "# R seq= n= unit= min= max= type= src= label=<to end of line>\n"
        "# H <key>:<count> ...   bin k covers [min + k*unit, min + (k+1)*unit)\n"
        "# cap_bytes=%zu\n", cap_bytes);
    return 0;
}

void plat_samples_disarm(void)
{
    if (!g_sink)
        return;
    fprintf(g_sink, "# end records=%zu bytes=%zu dropped=%zu%s\n",
            g_records, g_bytes, g_dropped,
            g_truncated ? "  TRUNCATED -- SAMPLES WERE LOST" : "");
    fflush(g_sink);
    g_sink = NULL;
}

int    plat_samples_armed(void)   { return g_sink != NULL; }
size_t plat_samples_bytes(void)   { return g_bytes; }
size_t plat_samples_records(void) { return g_records; }
size_t plat_samples_dropped(void) { return g_dropped; }

void plat_samples_label(const char *fmt, ...)
{
    va_list ap;

    if (!fmt) {
        strcpy(g_label, "?");
        return;
    }
    va_start(ap, fmt);
    vsnprintf(g_label, sizeof(g_label), fmt, ap);
    va_end(ap);
    /* A newline in the label would forge a record boundary. */
    for (char *p = g_label; *p; p++)
        if (*p == '\n' || *p == '\r')
            *p = ' ';
}

/* Count the non-empty bins @sorted lands in at this quantum. One pass, and
 * it stops early once the count is already over the budget. */
static size_t bins_at(const uint64_t *sorted, size_t n, uint64_t unit,
                      uint64_t base, size_t budget)
{
    size_t   bins = 1;
    uint64_t prev = (sorted[0] - base) / unit;

    for (size_t i = 1; i < n; i++) {
        uint64_t k = (sorted[i] - base) / unit;
        if (k != prev) {
            prev = k;
            if (++bins > budget)
                return bins;
        }
    }
    return bins;
}

/* The one writer. @type names the value domain, @src the plat_dist_* entry
 * point that produced this copy.
 *
 * NO DEDUPLICATION, ON PURPOSE. Several probes call plat_dist_q_u64() and
 * plat_dist_u64() back to back on the SAME array (device_bw_lat_probe.c:878
 * and :879 do), so that array lands here twice. Collapsing the pair would
 * need a "same pointer, same n, same endpoints" test -- and two genuinely
 * identical consecutive distributions would then be silently merged, which
 * is the exact failure this module exists to end. Both records are written
 * and @src tells them apart. */
static void emit(const uint64_t *sorted, size_t n, const char *type,
                 const char *src)
{
    uint64_t base, span, unit;
    size_t   i;

    if (!g_sink || n == 0)
        return;
    if (g_cap && g_bytes >= g_cap) {
        if (!g_truncated) {
            g_truncated = 1;
            fprintf(g_sink, "# TRUNCATED at %zu bytes: the cap is reached and "
                            "every record from here on is LOST.\n", g_bytes);
            fflush(g_sink);
        }
        g_dropped++;
        return;
    }

    base = sorted[0];
    span = sorted[n - 1] - base;

    /* unit = 1 is EXACT; only widen it if the data genuinely needs more bins
     * than the budget. See the file comment for why this is not a formula. */
    unit = 1;
    while (bins_at(sorted, n, unit, base, PLAT_SAMPLES_MAX_BINS)
               > PLAT_SAMPLES_MAX_BINS
           && unit <= span)
        unit *= 2;

    g_bytes += (size_t)fprintf(g_sink,
        "R seq=%zu n=%zu unit=%llu min=%llu max=%llu type=%s src=%s label=%s\n",
        g_records, n, (unsigned long long)unit,
        (unsigned long long)base, (unsigned long long)sorted[n - 1],
        type, src, g_label);
    g_bytes += (size_t)fputc('H', g_sink);

    i = 0;
    while (i < n) {
        uint64_t k = (sorted[i] - base) / unit;
        size_t   c = 0;
        while (i < n && (sorted[i] - base) / unit == k) { c++; i++; }
        g_bytes += (size_t)fprintf(g_sink, " %llu:%zu",
                                   (unsigned long long)k, c);
    }
    g_bytes += (size_t)fputc('\n', g_sink);
    g_records++;
}

void plat_samples_capture_u64(const uint64_t *sorted, size_t n,
                              const char *src)
{
    if (!g_sink || !sorted || n == 0)
        return;
    emit(sorted, n, "u64", src ? src : "?");
}

void plat_samples_capture_dbl(const double *sorted, size_t n,
                              const char *src)
{
    uint64_t stack[128];
    uint64_t *c;
    int    scaled = 1;
    size_t i;

    if (!g_sink || !sorted || n == 0)
        return;

    /* Negative or huge values cannot ride the fixed scale. Fall back to a
     * plain truncation and SAY SO on the R line, rather than silently
     * clamping -- a histogram whose domain is a guess is worse than none. */
    for (i = 0; i < n; i++) {
        if (!(sorted[i] >= 0.0) || sorted[i] > 9.0e12) {
            scaled = 0;
            break;
        }
    }

    c = (n <= 128) ? stack : (uint64_t *)malloc(n * sizeof(*c));
    if (!c)
        return;
    for (i = 0; i < n; i++) {
        double v = sorted[i];
        if (!(v >= 0.0))
            v = 0.0;                       /* keeps the domain unsigned     */
        c[i] = scaled ? (uint64_t)(v * SCALE_F64) : (uint64_t)v;
    }
    emit(c, n, scaled ? "f64s6" : "f64", src ? src : "?");
    if (c != stack)
        free(c);
}

/* ------------------------------------------------------------------------ */
/* The raw per-sample dump                                                   */
/*                                                                           */
/*   Separate state from the histogram sink on purpose: the two answer        */
/*   different questions, cost two orders of magnitude apart, and a campaign  */
/*   turns them on independently. The histogram is always worth its bytes;    */
/*   the raw dump is worth its bytes only when someone will ask an ordering   */
/*   question. See the raw section of platform/plat_samples.h.                */
/* ------------------------------------------------------------------------ */

static char   g_raw_dir[PATH_MAX_S];
static FILE  *g_raw_index;
static size_t g_raw_cap;             /* 0 = no cap                          */
static size_t g_raw_bytes;           /* payload bytes only, not the index   */
static size_t g_raw_files;
static size_t g_raw_dropped;
static int    g_raw_truncated;

int plat_samples_raw_arm(const char *dir, size_t cap_bytes)
{
    char path[PATH_MAX_S + 16];

    if (!dir || !*dir || g_raw_index)
        return -1;
    if (strlen(dir) >= sizeof(g_raw_dir))
        return -1;
    /* EEXIST is the normal case on a re-arm or a resumed run; anything else
     * means the caller named somewhere it cannot write, and arming would
     * then lie about keeping the samples. */
    if (mkdir(dir, 0777) != 0 && errno != EEXIST)
        return -1;

    snprintf(path, sizeof(path), "%s/index.txt", dir);
    g_raw_index = fopen(path, "w");
    if (!g_raw_index)
        return -1;

    snprintf(g_raw_dir, sizeof(g_raw_dir), "%s", dir);
    g_raw_cap       = cap_bytes;
    g_raw_bytes     = 0;
    g_raw_files     = 0;
    g_raw_dropped   = 0;
    g_raw_truncated = 0;
    fprintf(g_raw_index,
        "# plat_samples raw v1 -- per-sample vectors, IN MEASUREMENT ORDER.\n"
        "# V seq= name= n= width= min= max= label=<to end of line>\n"
        "# <name>.u32 / .u64 holds n little-endian values and nothing else:\n"
        "#   numpy.fromfile(path, dtype=\"<u4\")   (or \"<u8\" when width=8)\n"
        "# cap_bytes=%zu\n", cap_bytes);
    fflush(g_raw_index);
    return 0;
}

void plat_samples_raw_disarm(void)
{
    if (!g_raw_index)
        return;
    fprintf(g_raw_index, "# end files=%zu bytes=%zu dropped=%zu%s\n",
            g_raw_files, g_raw_bytes, g_raw_dropped,
            g_raw_truncated ? "  TRUNCATED -- VECTORS WERE LOST" : "");
    fclose(g_raw_index);
    g_raw_index = NULL;
}

int    plat_samples_raw_armed(void)   { return g_raw_index != NULL; }
size_t plat_samples_raw_bytes(void)   { return g_raw_bytes; }
size_t plat_samples_raw_files(void)   { return g_raw_files; }
size_t plat_samples_raw_dropped(void) { return g_raw_dropped; }

/* A stem must not be able to escape the directory or collide with index.txt.
 * The rule is deliberately narrow rather than a blacklist: probes build these
 * names from cell indices and pass names, so [A-Za-z0-9._-] costs nothing. */
static int stem_ok(const char *name)
{
    if (!name || !*name || strlen(name) > 200)
        return 0;
    if (strcmp(name, "index") == 0)
        return 0;
    for (const char *p = name; *p; p++) {
        if ((*p >= 'A' && *p <= 'Z') || (*p >= 'a' && *p <= 'z')
            || (*p >= '0' && *p <= '9') || *p == '.' || *p == '_' || *p == '-')
            continue;
        return 0;
    }
    /* ".." and friends are already excluded by the first character having to
     * carry information, but say it outright. */
    return name[0] != '.';
}

int plat_samples_raw_u32(const char *name, const uint32_t *v, size_t n)
{
    /* THE HISTOGRAM'S WRITER (host self-load ds 2026-09-03 s7.1).  Same file
     * format, same index line, same cap accounting as the u64 sibling below --
     * only the source width differs, and it differs for a reason: a 262 145-bin
     * histogram widened to 64 bits would be a 2 MiB temporary per pass, and a
     * probe mid-sweep must not need one.  Values are always stored 4 bytes
     * wide, because a uint32_t cannot exceed 32 bits. */
    char     path[PATH_MAX_S + 256];
    uint32_t mn, mx;
    const unsigned width = 4;
    size_t   i, payload;
    FILE    *f;

    if (!g_raw_index || !v || n == 0 || !stem_ok(name))
        return -1;

    mn = mx = v[0];
    for (i = 1; i < n; i++) {
        if (v[i] < mn) mn = v[i];
        if (v[i] > mx) mx = v[i];
    }
    payload = n * width;

    if (g_raw_cap && g_raw_bytes + payload > g_raw_cap) {
        if (!g_raw_truncated) {
            g_raw_truncated = 1;
            fprintf(g_raw_index,
                    "# TRUNCATED at %zu bytes: the cap is reached and every "
                    "vector from here on is LOST.\n", g_raw_bytes);
            fflush(g_raw_index);
        }
        g_raw_dropped++;
        return -1;
    }

    snprintf(path, sizeof(path), "%s/%s.u%u", g_raw_dir, name, width * 8u);
    f = fopen(path, "wb");
    if (!f) {
        g_raw_dropped++;
        return -1;
    }
    {
        unsigned char buf[4096];
        size_t used = 0, ok = 1;
        for (i = 0; i < n && ok; i++) {
            if (used + width > sizeof(buf)) {
                ok = fwrite(buf, 1, used, f) == used;
                used = 0;
            }
            for (unsigned b = 0; b < width; b++)
                buf[used + b] = (unsigned char)(v[i] >> (8u * b));
            used += width;
        }
        if (ok && used)
            ok = fwrite(buf, 1, used, f) == used;
        if (!ok || fclose(f) != 0) {
            remove(path);                 /* a short file is worse than none */
            g_raw_dropped++;
            return -1;
        }
    }

    fprintf(g_raw_index,
            "V seq=%zu name=%s n=%zu width=%u min=%llu max=%llu label=%s\n",
            g_raw_files, name, n, width,
            (unsigned long long)mn, (unsigned long long)mx, g_label);
    fflush(g_raw_index);
    g_raw_bytes += payload;
    g_raw_files++;
    return 0;
}

int plat_samples_raw_u64(const char *name, const uint64_t *v, size_t n)
{
    char     path[PATH_MAX_S + 256];
    uint64_t mn, mx;
    unsigned width = 4;
    size_t   i, payload;
    FILE    *f;

    if (!g_raw_index || !v || n == 0 || !stem_ok(name))
        return -1;

    mn = mx = v[0];
    for (i = 1; i < n; i++) {
        if (v[i] < mn) mn = v[i];
        if (v[i] > mx) mx = v[i];
    }
    /* One value past 32 bits widens the WHOLE vector. Storing the rest narrow
     * and that one wrapped would be silent, and a wrapped tick reads as a
     * fast sample -- the exact kind of invisible corruption this repo's
     * "no silent caps" rule is about. */
    if (mx > 0xffffffffull)
        width = 8;
    payload = n * width;

    if (g_raw_cap && g_raw_bytes + payload > g_raw_cap) {
        if (!g_raw_truncated) {
            g_raw_truncated = 1;
            fprintf(g_raw_index,
                    "# TRUNCATED at %zu bytes: the cap is reached and every "
                    "vector from here on is LOST.\n", g_raw_bytes);
            fflush(g_raw_index);
        }
        g_raw_dropped++;
        return -1;
    }

    snprintf(path, sizeof(path), "%s/%s.u%u", g_raw_dir, name, width * 8u);
    f = fopen(path, "wb");
    if (!f) {
        g_raw_dropped++;
        return -1;
    }
    /* Written in blocks from a small stack buffer rather than one fwrite of a
     * converted copy: n can be 65 536 and a probe that is mid-sweep should
     * not need a second allocation to keep its samples. */
    {
        unsigned char buf[4096];
        size_t used = 0, ok = 1;
        for (i = 0; i < n && ok; i++) {
            if (used + width > sizeof(buf)) {
                ok = fwrite(buf, 1, used, f) == used;
                used = 0;
            }
            for (unsigned b = 0; b < width; b++)
                buf[used + b] = (unsigned char)(v[i] >> (8u * b));
            used += width;
        }
        if (ok && used)
            ok = fwrite(buf, 1, used, f) == used;
        if (!ok || fclose(f) != 0) {
            remove(path);                 /* a short file is worse than none */
            g_raw_dropped++;
            return -1;
        }
    }

    fprintf(g_raw_index,
            "V seq=%zu name=%s n=%zu width=%u min=%llu max=%llu label=%s\n",
            g_raw_files, name, n, width,
            (unsigned long long)mn, (unsigned long long)mx, g_label);
    fflush(g_raw_index);                  /* a killed run keeps its index    */
    g_raw_bytes += payload;
    g_raw_files++;
    return 0;
}
