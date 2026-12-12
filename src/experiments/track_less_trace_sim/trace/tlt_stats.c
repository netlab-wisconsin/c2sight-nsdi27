/* tlt_stats.c -- gate checks, selection statistics and CSV export over a trace
 * directory.  See tlt_stats.h.
 *
 * Execution sheet: doc/specs/2026-09-08-track-less-trace-plan.zh.md Task 6,
 * gates in section 0.8, statistics in section 0.5. */
#include "tlt_stats.h"

#include <stdarg.h>
#include <stdlib.h>
#include <string.h>

#include "tlt_io.h"

/* ------------------------------------------------------------------ paths */

/* Truncating copy.  snprintf("%s") would do the same thing, but gcc rightly
 * warns about a 512 B line landing in a 64 B field, and the truncation here
 * is deliberate: a key or value longer than 63 bytes is not one of ours. */
static void kv_copy(char *dst, size_t n, const char *src)
{
    size_t i = 0;
    while (i + 1 < n && src[i]) { dst[i] = src[i]; i++; }
    dst[i] = '\0';
}

static void join(char *buf, size_t n, const char *dir, const char *name)
{
    snprintf(buf, n, "%s/%s", dir, name);
}

/* ------------------------------------------------------------ counts .kv */

int tlt_kv_load(const char *path, struct tlt_kv **out, size_t *n)
{
    *out = NULL; *n = 0;
    FILE *f = fopen(path, "r");
    if (!f) return -1;

    size_t cap = 64, cnt = 0;
    struct tlt_kv *v = malloc(cap * sizeof *v);
    if (!v) { fclose(f); return -1; }

    char line[512];
    while (fgets(line, sizeof line, f)) {
        char *nl = strpbrk(line, "\r\n");
        if (nl) *nl = '\0';
        if (line[0] == '\0' || line[0] == '#') continue;
        char *eq = strchr(line, '=');
        if (!eq) continue;
        *eq = '\0';
        if (cnt == cap) {
            size_t nc = cap * 2;
            struct tlt_kv *nv = realloc(v, nc * sizeof *nv);
            if (!nv) { free(v); fclose(f); return -1; }
            v = nv; cap = nc;
        }
        kv_copy(v[cnt].key, sizeof v[cnt].key, line);
        kv_copy(v[cnt].val, sizeof v[cnt].val, eq + 1);
        cnt++;
    }
    fclose(f);
    *out = v; *n = cnt;
    return 0;
}

const char *tlt_kv_str(const struct tlt_kv *kv, size_t n, const char *key)
{
    const char *hit = NULL;
    for (size_t i = 0; i < n; i++)
        if (!strcmp(kv[i].key, key)) hit = kv[i].val;    /* last wins */
    return hit;
}

int tlt_kv_u64(const struct tlt_kv *kv, size_t n, const char *key, uint64_t *out)
{
    const char *s = tlt_kv_str(kv, n, key);
    if (!s) return -1;
    char *end = NULL;
    unsigned long long v = strtoull(s, &end, 0);          /* base 0: 0x... works */
    if (end == s || *end != '\0') return -2;
    *out = (uint64_t)v;
    return 0;
}

/* --------------------------------------------------------------- pcs.csv */

/* Data rows only -- the header line does not count. */
static long pcs_rows(const char *path)
{
    FILE *f = fopen(path, "r");
    if (!f) return -1;
    long rows = 0;
    char line[1024];
    int first = 1;
    while (fgets(line, sizeof line, f)) {
        if (line[0] == '\n' || line[0] == '\r' || line[0] == '\0') continue;
        if (first) { first = 0; if (!strncmp(line, "pc_id", 5)) continue; }
        rows++;
    }
    fclose(f);
    return rows;
}

/* pc_id -> pc.  Returns 0 when the table was read, -1 when the file could not
 * be opened; the map is initialised (and left empty) either way, so a caller
 * that chooses to continue still has a usable map.
 *
 * The return value matters because an empty map is not a harmless default:
 * every pc_id then resolves to 0, and pc is an input to content_fnv1a64, so a
 * missing pcs.csv silently produces a DIFFERENT digest for the same trace --
 * and that digest is what determinism.content_identical compares. */
static int pcs_load(const char *path, struct tlt_map *m)
{
    tlt_map_init(m, 1024);
    FILE *f = fopen(path, "r");
    if (!f) return -1;
    char line[1024];
    while (fgets(line, sizeof line, f)) {
        if (!strncmp(line, "pc_id", 5)) continue;
        char *end = NULL;
        unsigned long long id = strtoull(line, &end, 0);
        if (end == line || *end != ',') continue;
        char *p = end + 1;
        unsigned long long pc = strtoull(p, &end, 0);
        if (end == p) continue;
        tlt_map_put(m, (uint64_t)id, (uint64_t)pc);
    }
    fclose(f);
    return 0;
}

/* ---------------------------------------------------------------- verify */

static int fail(struct tlt_verify *v, const char *fmt, ...)
    __attribute__((format(printf, 2, 3)));

static int fail(struct tlt_verify *v, const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(v->why, sizeof v->why, fmt, ap);
    va_end(ap);
    if (!v->gate[0]) kv_copy(v->gate, sizeof v->gate, "G-T1");
    v->rc = -1;
    return -1;
}

/* One kv value compared against one measured value. */
static int kv_eq(struct tlt_verify *v, const struct tlt_kv *kv, size_t nkv,
                 const char *key, uint64_t got)
{
    uint64_t want = 0;
    int rc = tlt_kv_u64(kv, nkv, key, &want);
    if (rc == -1) return fail(v, "plugin_counts.kv has no %s", key);
    if (rc == -2) return fail(v, "plugin_counts.kv %s is not a number", key);
    if (want != got)
        return fail(v, "%s mismatch: trace %llu, plugin_counts.kv %llu",
                    key, (unsigned long long)got, (unsigned long long)want);
    return 0;
}

int tlt_verify_run(const char *dir, struct tlt_verify *v)
{
    memset(v, 0, sizeof *v);

    char path[1024];
    struct tlt_kv *kv = NULL; size_t nkv = 0;
    join(path, sizeof path, dir, TLT_COUNTS_FILE);
    if (tlt_kv_load(path, &kv, &nkv) < 0) return fail(v, "cannot read %s", path);

    join(path, sizeof path, dir, TLT_PCS_FILE);
    long rows = pcs_rows(path);
    if (rows < 0) { free(kv); return fail(v, "cannot read %s", path); }
    v->pc_rows = (uint64_t)rows;

    join(path, sizeof path, dir, TLT_TRACE_FILE);
    struct tlt_header h;
    struct tlt_reader *rd = tlt_reader_open(path, &h);
    if (!rd) { free(kv); return fail(v, "cannot open %s, or its header is not tlt v1", path); }

    struct tlt_rec r;
    uint64_t seq = 0, n = 0;
    unsigned last_kind = 0;
    int rc, bad = 0;
    while ((rc = tlt_reader_next(rd, &r)) == 1) {
        unsigned kind = TLT_META_KIND(r.meta);
        unsigned sz   = TLT_META_SZ(r.meta);
        uint32_t pcid = TLT_META_PC(r.meta);

        if (kind >= TLT_K_N) { bad = fail(v, "record %llu: kind %u is not defined",
                                          (unsigned long long)n, kind); break; }
        if (n == 0 && kind != TLT_K_ROI_BEGIN) { bad = fail(v, "first record is %s, not roi_begin",
                                                            tlt_kind_name[kind]); break; }
        if (kind == TLT_K_ESCAPE || kind == TLT_K_ROI_BEGIN || kind == TLT_K_ROI_END) seq = r.addr;
        else seq += r.insn_delta;
        if (n == 0) v->first_seq = seq;

        /* size_log2 is three bits wide, so "<= 7" holds by construction; the
         * same field carries the fence type, and THAT can be wrong. */
        if (kind == TLT_K_FENCE && (sz < TLT_FENCE_L || sz > TLT_FENCE_S)) {
            bad = fail(v, "record %llu: fence type %u is not l/m/s", (unsigned long long)n, sz); break;
        }
        if (kind == TLT_K_MEM) {
            /* op is two bits wide but only R and W are defined.  An out-of-range
             * value is silently counted as a read by tlt_stats_run, which would
             * move accesses between op_r and op_w with nothing to show for it. */
            unsigned op = TLT_META_OP(r.meta);
            if (op != TLT_OP_R && op != TLT_OP_W) {
                bad = fail(v, "record %llu: op %u is neither R nor W",
                           (unsigned long long)n, op); break;
            }
            if (sz > v->max_size_log2) v->max_size_log2 = sz;
        }
        if (kind != TLT_K_SYSCALL && kind != TLT_K_ESCAPE && (uint64_t)pcid >= v->pc_rows) {
            bad = fail(v, "record %llu: pc_id %u is past the %llu rows of pcs.csv",
                       (unsigned long long)n, pcid, (unsigned long long)v->pc_rows); break;
        }
        v->kind_cnt[kind]++;
        last_kind = kind;
        n++;
    }
    if (!bad && rc < 0) bad = fail(v, "trace is truncated or corrupt at record %llu", (unsigned long long)n);
    v->records = tlt_reader_records(rd);
    v->fnv     = tlt_reader_fnv(rd);
    v->last_seq = seq;
    tlt_reader_close(rd);
    if (bad) { free(kv); return -1; }

    if (n == 0)                     { free(kv); return fail(v, "trace has no records"); }
    if (last_kind != TLT_K_ROI_END) { free(kv); return fail(v, "last record is %s, not roi_end",
                                                            tlt_kind_name[last_kind]); }

    /* G-T1: what the plugin says it wrote is what is in the file. */
    int e = 0;
    e = e || kv_eq(v, kv, nkv, "records_total",     v->records);
    e = e || kv_eq(v, kv, nkv, "records_mem",       v->kind_cnt[TLT_K_MEM]);
    e = e || kv_eq(v, kv, nkv, "records_fence",     v->kind_cnt[TLT_K_FENCE]);
    e = e || kv_eq(v, kv, nkv, "records_syscall",   v->kind_cnt[TLT_K_SYSCALL]);
    e = e || kv_eq(v, kv, nkv, "records_escape",    v->kind_cnt[TLT_K_ESCAPE]);
    e = e || kv_eq(v, kv, nkv, "records_roi_begin", v->kind_cnt[TLT_K_ROI_BEGIN]);
    e = e || kv_eq(v, kv, nkv, "records_roi_end",   v->kind_cnt[TLT_K_ROI_END]);
    e = e || kv_eq(v, kv, nkv, "roi_first_instruction_seq", v->first_seq);
    e = e || kv_eq(v, kv, nkv, "roi_last_instruction_seq",  v->last_seq);
    if (e) { free(kv); return -1; }

    uint64_t u = 0;
    if (tlt_kv_u64(kv, nkv, "payload_fnv1a64", &u) != 0) { free(kv); return fail(v, "plugin_counts.kv has no payload_fnv1a64"); }
    if (u != v->fnv) {
        free(kv);
        return fail(v, "payload_fnv1a64 mismatch: trace 0x%016llx, plugin_counts.kv 0x%016llx",
                    (unsigned long long)v->fnv, (unsigned long long)u);
    }
    if (tlt_kv_u64(kv, nkv, "vcpus_multi_seen", &u) != 0) { free(kv); return fail(v, "plugin_counts.kv has no vcpus_multi_seen"); }
    if (u != 0) { free(kv); return fail(v, "vcpus_multi_seen=%llu: the trace is not single-threaded", (unsigned long long)u); }
    if (tlt_kv_u64(kv, nkv, "roi_complete", &u) != 0) { free(kv); return fail(v, "plugin_counts.kv has no roi_complete"); }
    if (u != 1) {
        /* Section 0.8 lists roi_complete=1 under G-T1 AND under G-T6, and the
         * two readings differ in what they send the reader looking for.  The
         * file here is intact -- every record parsed, every count matched, the
         * FNV agreed; what went wrong is that the ROI the capture asked for
         * never finished.  That is a selection failure, so blame G-T6 rather
         * than send someone hunting for a corrupt trace that does not exist. */
        free(kv);
        kv_copy(v->gate, sizeof v->gate, "G-T6");
        return fail(v, "G-T6: roi_complete=0: the process left the ROI unfinished");
    }
    /* The plugin's own self-witnesses.  Each is documented "must be 0" in
     * tlt_memtrace.c, and until they were read here nothing checked them:
     *   seq_backward          a record whose instruction_seq went backwards,
     *                         which corrupts every delta after it;
     *   calib_late            a marker/fence callback fired before the
     *                         udata-vs-inline order was measured, so its
     *                         instruction_seq may be off by one;
     *   access_shift_overflow an access wider than 128 B, whose size_log2 was
     *                         clamped -- G-T5 would then judge a clamped value.
     * A trace written by an older plugin has none of these keys; that is not a
     * failure, so an absent key is accepted and a present one is enforced. */
    static const char *const witness[] = { "seq_backward", "calib_late", "access_shift_overflow" };
    for (size_t i = 0; i < sizeof witness / sizeof *witness; i++) {
        uint64_t w = 0;
        if (tlt_kv_u64(kv, nkv, witness[i], &w) == 0 && w != 0) {
            free(kv);
            /* access_shift_overflow fires only on an access wider than 128 B,
             * which is precisely what G-T5 forbids -- the frozen -cpu/-march
             * did not hold.  The other two really are integrity: a backwards
             * instruction_seq corrupts every later delta, and a late
             * calibration puts a marker's seq off by one. */
            if (!strcmp(witness[i], "access_shift_overflow")) {
                kv_copy(v->gate, sizeof v->gate, "G-T5");
                return fail(v, "G-T5: access_shift_overflow=%llu: an access wider than "
                               "128 B was clamped, so the capture environment was not "
                               "the frozen one", (unsigned long long)w);
            }
            return fail(v, "%s=%llu: the plugin flagged its own output as unsound",
                        witness[i], (unsigned long long)w);
        }
    }
    if (tlt_kv_u64(kv, nkv, "pc_table_rows", &u) != 0) { free(kv); return fail(v, "plugin_counts.kv has no pc_table_rows"); }
    if (u != v->pc_rows) {
        free(kv);
        return fail(v, "pc_table_rows mismatch: pcs.csv has %llu rows, plugin_counts.kv says %llu",
                    (unsigned long long)v->pc_rows, (unsigned long long)u);
    }

    /* G-T5: the frozen -cpu and -march must keep every access at most 16 B,
     * so size_log2 5 (32 B), 6 (64 B) and 7 (128 B) may not appear. */
    if (v->max_size_log2 > 4) {
        free(kv);
        kv_copy(v->gate, sizeof v->gate, "G-T5");
        return fail(v, "G-T5: max_size_log2 %u -- an access wider than 16 B means the "
                       "capture environment was not the frozen one", v->max_size_log2);
    }

    /* G-T6: the ROI the plugin was asked for is the ROI it got.
     *
     * Two kinds of failure live in this block and they get different gates.
     * A ROI that did not happen -- too few marker pairs, a roi_end past the
     * end of the run -- is G-T6.  A plugin_counts.kv that does not SAY which
     * ROI was asked for (no roi_mode, an unknown mode, a mode whose parameters
     * are missing) is a malformed counts file, which is G-T1's business:
     * nothing here can be judged, so there is no G-T6 verdict to give. */
    const char *mode = tlt_kv_str(kv, nkv, "roi_mode");
    if (!mode) { free(kv); return fail(v, "plugin_counts.kv has no roi_mode"); }
    if (!strcmp(mode, "marker")) {
        uint64_t seen = 0, skip = 0, count = 0;
        if (tlt_kv_u64(kv, nkv, "roi_pairs_seen_total", &seen) ||
            tlt_kv_u64(kv, nkv, "roi_skip", &skip) ||
            tlt_kv_u64(kv, nkv, "roi_count", &count)) {
            free(kv); return fail(v, "roi_mode=marker but roi_pairs_seen_total / roi_skip / roi_count is missing");
        }
        if (seen < skip + count) {
            free(kv);
            kv_copy(v->gate, sizeof v->gate, "G-T6");
            return fail(v, "G-T6: only %llu marker pairs ran, roi_skip+roi_count needs %llu",
                        (unsigned long long)seen, (unsigned long long)(skip + count));
        }
    } else if (!strcmp(mode, "count")) {
        uint64_t total = 0, end = 0;
        if (tlt_kv_u64(kv, nkv, "instructions_total", &total) || tlt_kv_u64(kv, nkv, "roi_end", &end)) {
            free(kv); return fail(v, "roi_mode=count but instructions_total / roi_end is missing");
        }
        if (total <= end) {
            free(kv);
            kv_copy(v->gate, sizeof v->gate, "G-T6");
            return fail(v, "G-T6: the process ran %llu instructions, roi_end is %llu",
                        (unsigned long long)total, (unsigned long long)end);
        }
    } else {
        free(kv);
        return fail(v, "roi_mode=%s is neither marker nor count", mode);
    }

    free(kv);
    v->rc = 0;
    v->why[0] = '\0';
    return 0;
}

/* ------------------------------------------------------------------ stats */

/* Fenwick tree over time positions 1..T, one mark per line at its LATEST
 * occurrence.  Every position holds 0 or 1, so every node holds a
 * non-negative sum and uint32_t counters never have to represent a negative
 * number, even though the updates are +1/-1. */
static size_t lowbit(size_t i) { return i & (~i + 1u); }

static void bit_add(uint32_t *t, size_t n, size_t i, int d)
{
    for (; i <= n; i += lowbit(i)) t[i] += (uint32_t)d;
}

static uint64_t bit_sum(const uint32_t *t, size_t i)
{
    uint64_t s = 0;
    for (; i; i -= lowbit(i)) s += t[i];
    return s;
}

/* Bucket k covers [2^(k-1), 2^k); bucket 0 is distance 0 (the same line twice
 * in a row).  Bucket TLT_REUSE_COLD is RESERVED for a first touch, so a real
 * distance that would land there or beyond saturates one below it -- an
 * aliased cold bucket would corrupt the histogram silently. */
static unsigned bucket(uint64_t d)
{
    if (d == 0) return 0;
    unsigned b = 1;
    while (d >>= 1) b++;
    return b < TLT_REUSE_COLD ? b : TLT_REUSE_COLD - 1;
}

struct reuse_ctx {
    struct tlt_map last_touch;   /* line -> time of its latest access */
    struct tlt_map touch_cnt;    /* line -> 1 or 2 (saturating) */
    struct tlt_map pages;        /* 4 KiB page -> 1 */
    uint32_t *bit;
    size_t    T;
    uint64_t  seg_start;         /* time index the current marker pair began at */
    size_t    cur_pair;
    int       in_gap;            /* between an inner ROI_END and the next BEGIN */
    int       oom;               /* a map insert failed: the statistics are void */
};

static void reuse_touch(struct tlt_stats *s, struct reuse_ctx *c,
                        uint64_t line, uint64_t t, int is_w)
{
    uint64_t tp;
    if (tlt_map_get(&c->last_touch, line, &tp)) {
        uint64_t d = bit_sum(c->bit, (size_t)(t - 1)) - bit_sum(c->bit, (size_t)tp);
        unsigned b = bucket(d);
        s->reuse_hist[b]++;
        if (is_w) s->reuse_hist_w[b]++;
        bit_add(c->bit, c->T, (size_t)tp, -1);
        if (tp < c->seg_start && !c->in_gap) s->pair[c->cur_pair].unique_lines++;
        uint64_t cnt = 0;
        tlt_map_get(&c->touch_cnt, line, &cnt);
        if (cnt < 2 && tlt_map_put(&c->touch_cnt, line, cnt + 1) < 0) c->oom = 1;
    } else {
        s->reuse_hist[TLT_REUSE_COLD]++;
        if (is_w) s->reuse_hist_w[TLT_REUSE_COLD]++;
        if (!c->in_gap) s->pair[c->cur_pair].unique_lines++;
        if (tlt_map_put(&c->touch_cnt, line, 1) < 0) c->oom = 1;
        if (tlt_map_put(&c->pages, line >> TLT_PAGE_SHIFT, 1) < 0) c->oom = 1;
    }
    bit_add(c->bit, c->T, (size_t)t, +1);
    /* An insert that fails leaves this line with no last-touch time, so every
     * later touch of it counts as cold and the reuse histogram quietly shifts
     * mass into bucket 40.  There is no way to notice that in the output, so
     * the run has to fail instead. */
    if (tlt_map_put(&c->last_touch, line, t) < 0) c->oom = 1;
}

/* Pass 1: how many 64 B sub-accesses are there, and where does the ROI start
 * and end?  The Fenwick tree has to be sized before pass 2 can run. */
static int stats_pass1(const char *path, uint64_t *T, uint64_t *first_seq, uint64_t *last_seq)
{
    struct tlt_header h;
    struct tlt_reader *rd = tlt_reader_open(path, &h);
    if (!rd) return -1;
    struct tlt_rec r;
    struct tlt_sub sub[3];
    uint64_t n = 0, seq = 0, total = 0;
    int rc;
    while ((rc = tlt_reader_next(rd, &r)) == 1) {
        unsigned kind = TLT_META_KIND(r.meta);
        if (kind == TLT_K_ESCAPE || kind == TLT_K_ROI_BEGIN || kind == TLT_K_ROI_END) seq = r.addr;
        else seq += r.insn_delta;
        if (n == 0) *first_seq = seq;
        if (kind == TLT_K_MEM)
            total += (uint64_t)tlt_split(r.addr, 1u << TLT_META_SZ(r.meta), sub);
        n++;
    }
    *last_seq = seq;
    tlt_reader_close(rd);
    if (rc < 0) return -1;
    *T = total;
    return 0;
}

int tlt_stats_run(const char *dir, struct tlt_stats *s)
{
    memset(s, 0, sizeof *s);

    char path[1024];
    join(path, sizeof path, dir, TLT_TRACE_FILE);

    uint64_t T = 0, first_seq = 0, last_seq = 0;
    if (stats_pass1(path, &T, &first_seq, &last_seq) < 0) return -1;
    s->instructions_in_roi = last_seq >= first_seq ? last_seq - first_seq + 1 : 0;

    struct reuse_ctx c;
    memset(&c, 0, sizeof c);
    c.T = (size_t)T;
    c.seg_start = 1;
    c.bit = calloc(c.T + 2, sizeof *c.bit);
    if (!c.bit) return -1;
    if (tlt_map_init(&c.last_touch, 1024) < 0 || tlt_map_init(&c.touch_cnt, 1024) < 0 ||
        tlt_map_init(&c.pages, 1024) < 0) {
        free(c.bit); tlt_map_free(&c.last_touch); tlt_map_free(&c.touch_cnt); tlt_map_free(&c.pages);
        return -1;
    }

    struct tlt_header h;
    struct tlt_reader *rd = tlt_reader_open(path, &h);
    if (!rd) { free(c.bit); tlt_map_free(&c.last_touch); tlt_map_free(&c.touch_cnt); tlt_map_free(&c.pages); return -1; }

    struct tlt_map pcmap;
    join(path, sizeof path, dir, TLT_PCS_FILE);
    if (pcs_load(path, &pcmap) < 0) {
        /* Loud, and fatal.  Continuing would emit a content_fnv1a64 computed
         * over pc = 0 for every record: a plausible-looking digest that no
         * other run of this trace can reproduce. */
        fprintf(stderr, "tlt_stats: cannot read %s -- refusing to compute "
                        "statistics, because content_fnv1a64 hashes the pc each "
                        "pc_id resolves to and would be wrong for this trace\n", path);
        tlt_map_free(&pcmap);
        tlt_reader_close(rd);
        free(c.bit);
        tlt_map_free(&c.last_touch); tlt_map_free(&c.touch_cnt); tlt_map_free(&c.pages);
        return -1;
    }
    join(path, sizeof path, dir, TLT_TRACE_FILE);

    struct tlt_rec r;
    struct tlt_sub sub[3];
    uint64_t t = 0;
    int seen_begin = 0, in_gap = 0, rc;
    s->content_fnv = TLT_FNV_INIT;
    while ((rc = tlt_reader_next(rd, &r)) == 1) {
        unsigned kind = TLT_META_KIND(r.meta);
        {   /* content digest -- see tlt_stats.h.  pc_id is replaced by the pc
             * it resolves to, and the absolute-seq payload is blanked. */
            uint64_t pc = 0;
            tlt_map_get(&pcmap, (uint64_t)TLT_META_PC(r.meta), &pc);
            struct { uint64_t addr, pc; uint32_t delta; uint32_t low; } q;
            q.addr  = (kind == TLT_K_ESCAPE || kind == TLT_K_ROI_BEGIN ||
                       kind == TLT_K_ROI_END) ? 0 : r.addr;
            q.pc    = pc;
            q.delta = r.insn_delta;
            q.low   = r.meta & 0xffu;          /* size_log2 | op | kind */
            s->content_fnv = tlt_fnv1a64(s->content_fnv, &q, sizeof q);
        }
        if (kind == TLT_K_ROI_BEGIN) {
            if (seen_begin) {
                if (c.cur_pair + 1 < TLT_MAX_PAIRS) c.cur_pair++;
                else s->pairs_truncated = 1;
            }
            seen_begin = 1;
            in_gap = c.in_gap = 0;
            c.seg_start = t + 1;
            continue;
        }
        /* Section 0.7: with roi_count > 1 the accesses between an inner
         * ROI_END and the next ROI_BEGIN are still recorded -- but they are
         * not inside any marker pair, so they are counted apart rather than
         * charged to the pair that just closed. */
        if (kind == TLT_K_ROI_END) { in_gap = c.in_gap = 1; continue; }
        if (kind != TLT_K_MEM) continue;

        unsigned szl = TLT_META_SZ(r.meta);
        unsigned op  = TLT_META_OP(r.meta);
        int is_w = (op == TLT_OP_W);
        s->records_mem++;
        s->size_hist[szl]++;
        if (szl > s->max_size_log2) s->max_size_log2 = szl;
        if (is_w) s->op_w++; else s->op_r++;
        if (in_gap) {
            s->gap_mem++;
        } else {
            s->pair[c.cur_pair].mem++;
            if (is_w) s->pair[c.cur_pair].op_w++;
        }

        int k = tlt_split(r.addr, 1u << szl, sub);
        s->line_accesses += (uint64_t)k;
        if (k > 1) s->cross_line_accesses++;
        for (int i = 0; i < k; i++) reuse_touch(s, &c, sub[i].line_address, ++t, is_w);
    }
    tlt_reader_close(rd);
    tlt_map_free(&pcmap);

    if (rc < 0 || c.oom) {
        free(c.bit); tlt_map_free(&c.last_touch); tlt_map_free(&c.touch_cnt); tlt_map_free(&c.pages);
        return -1;
    }

    s->unique_lines_64b = (uint64_t)tlt_map_count(&c.last_touch);
    s->unique_pages_4k  = (uint64_t)tlt_map_count(&c.pages);
    size_t it = 0; uint64_t key, val;
    while (tlt_map_next(&c.touch_cnt, &it, &key, &val) == 1)
        if (val == 1) s->lines_touched_once++;
    s->n_pairs = seen_begin ? c.cur_pair + 1 : 0;

    free(c.bit);
    tlt_map_free(&c.last_touch); tlt_map_free(&c.touch_cnt); tlt_map_free(&c.pages);
    return 0;
}

static void json_hist(FILE *f, const char *key, const uint64_t *v, size_t n, const char *tail)
{
    fprintf(f, "  \"%s\": [", key);
    for (size_t i = 0; i < n; i++) fprintf(f, "%s%llu", i ? ", " : "", (unsigned long long)v[i]);
    fprintf(f, "]%s\n", tail);
}

void tlt_stats_json(const struct tlt_stats *s, FILE *f)
{
    double api = s->instructions_in_roi ? (double)s->records_mem / (double)s->instructions_in_roi : 0.0;
    double clf = s->records_mem ? (double)s->cross_line_accesses / (double)s->records_mem : 0.0;
    double ltf = s->unique_lines_64b ? (double)s->lines_touched_once / (double)s->unique_lines_64b : 0.0;

    fprintf(f, "{\n");
    fprintf(f, "  \"records_mem\": %llu,\n", (unsigned long long)s->records_mem);
    fprintf(f, "  \"instructions_in_roi\": %llu,\n", (unsigned long long)s->instructions_in_roi);
    fprintf(f, "  \"accesses_per_instruction\": %.9g,\n", api);
    fprintf(f, "  \"op_r\": %llu,\n", (unsigned long long)s->op_r);
    fprintf(f, "  \"op_w\": %llu,\n", (unsigned long long)s->op_w);
    if (s->op_w) fprintf(f, "  \"rw_ratio\": %.9g,\n", (double)s->op_r / (double)s->op_w);
    else         fprintf(f, "  \"rw_ratio\": null,\n");
    /* size_hist is an OBJECT keyed by byte count, not an array: gate G-T5 in
     * tlt_manifest.py reads stats["size_hist"]["32"|"64"|"128"], and section
     * 0.4's manifest carries the same {"1":n ... "128":n} shape.  An array
     * here does not fail loudly -- .get() on a list raises inside
     * build_manifest() and no manifest is written at all.  reuse_hist stays an
     * array because its buckets are indexed positionally (bucket 40 = cold). */
    fprintf(f, "  \"size_hist\": {");
    for (unsigned i = 0; i < 8; i++)
        fprintf(f, "%s\"%u\": %llu", i ? ", " : "", 1u << i,
                (unsigned long long)s->size_hist[i]);
    fprintf(f, "},\n");
    fprintf(f, "  \"gap_mem\": %llu,\n", (unsigned long long)s->gap_mem);
    fprintf(f, "  \"content_fnv1a64\": \"0x%016llx\",\n", (unsigned long long)s->content_fnv);
    fprintf(f, "  \"line_accesses\": %llu,\n", (unsigned long long)s->line_accesses);
    fprintf(f, "  \"cross_line_accesses\": %llu,\n", (unsigned long long)s->cross_line_accesses);
    fprintf(f, "  \"cross_line_fraction\": %.9g,\n", clf);
    fprintf(f, "  \"unique_lines_64b\": %llu,\n", (unsigned long long)s->unique_lines_64b);
    fprintf(f, "  \"footprint_bytes\": %llu,\n", (unsigned long long)(s->unique_lines_64b * TLT_LINE_BYTES));
    fprintf(f, "  \"unique_pages_4k\": %llu,\n", (unsigned long long)s->unique_pages_4k);
    fprintf(f, "  \"lines_touched_once\": %llu,\n", (unsigned long long)s->lines_touched_once);
    fprintf(f, "  \"lines_touched_once_fraction\": %.9g,\n", ltf);
    fprintf(f, "  \"max_size_log2\": %u,\n", s->max_size_log2);
    json_hist(f, "reuse_hist",   s->reuse_hist,   TLT_REUSE_BUCKETS, ",");
    json_hist(f, "reuse_hist_w", s->reuse_hist_w, TLT_REUSE_BUCKETS, ",");
    fprintf(f, "  \"per_pair\": [");
    for (size_t i = 0; i < s->n_pairs; i++)
        fprintf(f, "%s{\"mem\": %llu, \"unique_lines\": %llu, \"op_w\": %llu}",
                i ? ", " : "", (unsigned long long)s->pair[i].mem,
                (unsigned long long)s->pair[i].unique_lines,
                (unsigned long long)s->pair[i].op_w);
    fprintf(f, "],\n");
    fprintf(f, "  \"pairs_truncated\": %s\n", s->pairs_truncated ? "true" : "false");
    fprintf(f, "}\n");
}

/* ------------------------------------------------------------------- dump */

int tlt_dump(const char *dir, FILE *f, uint64_t limit, int split, int roi_relative)
{
    char path[1024];
    struct tlt_map pcs;
    join(path, sizeof path, dir, TLT_PCS_FILE);
    /* dump survives a missing pcs.csv: every row's `pc` column comes out
     * empty, which a reader SEES.  stat does not, because there the same
     * absence turns into a wrong 64-bit digest that looks right. */
    if (pcs_load(path, &pcs) < 0)
        fprintf(stderr, "tlt_stats: cannot read %s -- the pc column will be "
                        "empty on every row\n", path);

    join(path, sizeof path, dir, TLT_TRACE_FILE);
    struct tlt_header h;
    struct tlt_reader *rd = tlt_reader_open(path, &h);
    if (!rd) { tlt_map_free(&pcs); return -1; }

    fprintf(f, "access_seq,instruction_seq,thread_id,pc,address_space_id,address,address_kind,size_bytes,op");
    if (split) fprintf(f, ",sub_seq,line_address,byte_mask");
    fputc('\n', f);

    struct tlt_rec r;
    struct tlt_sub sub[3];
    uint64_t n = 0, seq = 0, access_seq = 0, roi_base = 0;
    int seen_begin = 0, rc = 1;
    /* The limit is part of the loop condition so that a bounded dump does not
     * consume a record it will not print. */
    while (!(limit && n >= limit) && (rc = tlt_reader_next(rd, &r)) == 1) {
        unsigned kind = TLT_META_KIND(r.meta);
        if (kind == TLT_K_ESCAPE || kind == TLT_K_ROI_BEGIN || kind == TLT_K_ROI_END) seq = r.addr;
        else seq += r.insn_delta;
        if (kind == TLT_K_ROI_BEGIN && !seen_begin) { seen_begin = 1; roi_base = seq; }
        n++;

        uint64_t shown_seq = roi_relative && seen_begin ? seq - roi_base : seq;

        /* pc_id means nothing for a syscall or an escape (section 0.2 pins it
         * at 0), so those rows leave the pc column empty rather than pointing
         * at whatever instruction happens to be pc_id 0. */
        char pc[32] = "";
        if (kind != TLT_K_SYSCALL && kind != TLT_K_ESCAPE) {
            uint64_t v;
            if (tlt_map_get(&pcs, TLT_META_PC(r.meta), &v))
                snprintf(pc, sizeof pc, "0x%llx", (unsigned long long)v);
        }

        if (kind != TLT_K_MEM) {
            fprintf(f, ",%llu,%u,%s,%u,0x%llx,guest_va,,%s",
                    (unsigned long long)shown_seq, h.thread_id, pc, h.address_space_id,
                    (unsigned long long)r.addr, tlt_kind_name[kind]);
            if (split) fprintf(f, ",,,");
            fputc('\n', f);
            continue;
        }

        unsigned size = 1u << TLT_META_SZ(r.meta);
        const char *op = TLT_META_OP(r.meta) == TLT_OP_W ? "W" : "R";
        if (!split) {
            fprintf(f, "%llu,%llu,%u,%s,%u,0x%llx,guest_va,%u,%s\n",
                    (unsigned long long)access_seq, (unsigned long long)shown_seq, h.thread_id, pc,
                    h.address_space_id, (unsigned long long)r.addr, size, op);
        } else {
            int k = tlt_split(r.addr, size, sub);
            for (int i = 0; i < k; i++)
                fprintf(f, "%llu,%llu,%u,%s,%u,0x%llx,guest_va,%u,%s,%d,0x%llx,0x%016llx\n",
                        (unsigned long long)access_seq, (unsigned long long)shown_seq, h.thread_id, pc,
                        h.address_space_id, (unsigned long long)r.addr, size, op,
                        i, (unsigned long long)sub[i].line_address, (unsigned long long)sub[i].byte_mask);
        }
        access_seq++;
    }
    tlt_reader_close(rd);
    tlt_map_free(&pcs);
    return rc < 0 ? -1 : 0;
}
