/* tl_trace_tlt.c — the tlt v1 directory reader (execution sheet Task 16).
 *
 * Trace plan (the producer's contract): doc/specs/2026-09-08-track-less-trace-plan.zh.md
 *   s0.1 the directory, s0.2 header / record / instruction_seq recovery,
 *   s0.4 the unsupported_in_roi formula, Task 10's hand-over table.
 * C-model plan: doc/specs/2026-09-08-track-less-trace-sim-plan.zh.md Task 16.
 *
 * Two entry points over ONE record loop:
 *   tl_trace_verify_dir  the counting pass: gate 1 (ds s5.3 #1) against
 *                        plugin_counts.kv, and the instruction total that lets
 *                        t_issue_end be known before the run starts;
 *   tl_trace_open_file   verify first, then a streaming producer of
 *                        tl_line_access_t for the engine.
 *
 * zstd decoding comes from tlt_reader_* (trace plan Task 3); this file does
 * not include zstd.h and does not know the container is compressed.  The kv
 * is read with a 30-line parser of its own: tl_profile's loader is static and
 * builds a profile, and a profile is not what a trace directory is. */
#include <errno.h>
#include <stdarg.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "tl_trace.h"
#include "trace/tlt_format.h"
#include "trace/tlt_io.h"

/* ------------------------------------------------------------ the kv file */

typedef struct { char key[48]; char val[64]; } kv_t;
typedef struct { kv_t *e; size_t n, cap; } kvs_t;

static void kvs_free(kvs_t *k) { free(k->e); k->e = NULL; k->n = k->cap = 0; }

static int kvs_load(kvs_t *k, const char *path)
{
    FILE *f = fopen(path, "r");
    if (!f) return -1;
    char line[256];
    k->e = NULL; k->n = k->cap = 0;
    while (fgets(line, sizeof line, f)) {
        char *eq = strchr(line, '=');
        if (!eq || line[0] == '#') continue;
        *eq = 0;
        char *v = eq + 1, *nl = strpbrk(v, "\r\n");
        if (nl) *nl = 0;
        if (k->n == k->cap) {
            size_t nc = k->cap ? k->cap * 2 : 64;
            kv_t *ne = realloc(k->e, nc * sizeof *ne);
            if (!ne) { fclose(f); kvs_free(k); errno = ENOMEM; return -1; }
            k->e = ne; k->cap = nc;
        }
        snprintf(k->e[k->n].key, sizeof k->e[k->n].key, "%.47s", line);
        snprintf(k->e[k->n].val, sizeof k->e[k->n].val, "%.63s", v);
        k->n++;
    }
    fclose(f);
    return 0;
}

static const char *kvs_get(const kvs_t *k, const char *key)
{
    for (size_t i = 0; i < k->n; i++)
        if (!strcmp(k->e[i].key, key)) return k->e[i].val;
    return NULL;
}

/* A missing key reads as 0 with *present = 0: the s0.4 formula says
 * mmap_file_in_roi defaults to 0, and a count the plugin never emitted is
 * not a count of zero for the gate (the caller decides per key). */
static uint64_t kvs_u64(const kvs_t *k, const char *key, int *present)
{
    const char *v = kvs_get(k, key);
    if (present) *present = (v != NULL);
    return v ? strtoull(v, NULL, 0) : 0;
}

/* trace plan s0.4: the syscalls a supported ROI may contain. */
static int syscall_whitelisted(unsigned nr)
{
    switch (nr) {
    case 96: case 228:                       /* gettimeofday, clock_gettime */
    case 9: case 10: case 11: case 12: case 28:   /* mmap, mprotect, munmap, brk, madvise */
        return 1;
    default:
        return 0;
    }
}

static uint64_t unsupported_from_kv(const kvs_t *k)
{
    uint64_t u = kvs_u64(k, "class_lock", NULL) + kvs_u64(k, "class_xchg_mem", NULL)
               + kvs_u64(k, "class_nt_store", NULL) + kvs_u64(k, "class_rep_string", NULL)
               + kvs_u64(k, "records_fence", NULL) + kvs_u64(k, "mmap_file_in_roi", NULL);
    for (size_t i = 0; i < k->n; i++)
        if (!strncmp(k->e[i].key, "syscall_", 8)) {
            unsigned nr = (unsigned)strtoul(k->e[i].key + 8, NULL, 10);
            if (!syscall_whitelisted(nr)) u += strtoull(k->e[i].val, NULL, 0);
        }
    return u;
}

/* ------------------------------------------------------------ the pass */

static void why(tl_trace_info_t *info, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
static void why(tl_trace_info_t *info, const char *fmt, ...)
{
    if (info->gate1_why[0]) return;          /* the first reason is the one reported */
    va_list ap; va_start(ap, fmt);
    vsnprintf(info->gate1_why, sizeof info->gate1_why, fmt, ap);
    va_end(ap);
}

static int path_join(char *out, size_t n, const char *dir, const char *file)
{
    int k = snprintf(out, n, "%s/%s", dir, file);
    return (k > 0 && (size_t)k < n) ? 0 : -1;
}

/* Header rules the loader insists on (Task 10 hand-over table). */
static int header_ok(const struct tlt_header *h, tl_trace_info_t *info)
{
    if (h->address_kind != TLT_ADDR_GUEST_VA) { why(info, "header: address_kind %u is not guest VA", h->address_kind); return 0; }
    if (h->thread_id != 0 || h->address_space_id != 0) {
        why(info, "header: thread_id %u / address_space_id %u (loader takes 0/0 only)", h->thread_id, h->address_space_id);
        return 0;
    }
    if (h->page_shift != TLT_PAGE_SHIFT) { why(info, "header: page_shift %u", h->page_shift); return 0; }
    return 1;
}

int tl_trace_verify_dir(const char *dir, tl_trace_info_t *info)
{
    tl_trace_info_t local;
    if (!info) info = &local;
    memset(info, 0, sizeof *info);
    if (!dir) { errno = ENOENT; why(info, "no directory"); return -1; }

    char p_trace[1024], p_kv[1024];
    if (path_join(p_trace, sizeof p_trace, dir, "trace.tlt.zst") || path_join(p_kv, sizeof p_kv, dir, "plugin_counts.kv")) {
        errno = ENAMETOOLONG; why(info, "path too long"); return -1;
    }
    kvs_t kv;
    if (kvs_load(&kv, p_kv)) { int e = errno ? errno : ENOENT; why(info, "plugin_counts.kv: %s", strerror(e)); errno = e; return -1; }

    struct tlt_header h;
    struct tlt_reader *r = tlt_reader_open(p_trace, &h);
    if (!r) {
        int e = errno;
        FILE *probe = fopen(p_trace, "rb");
        if (!probe) { kvs_free(&kv); why(info, "trace.tlt.zst: %s", strerror(e ? e : ENOENT)); errno = ENOENT; return -1; }
        fclose(probe);
        kvs_free(&kv); why(info, "trace.tlt.zst: bad header (magic/version)"); errno = EPROTO; return -1;
    }
    if (!header_ok(&h, info)) { tlt_reader_close(r); kvs_free(&kv); errno = EPROTO; return -1; }

    /* the record pass */
    struct tlt_rec rec;
    uint64_t seq_abs = 0;
    int have_first = 0, rc;
    unsigned last_kind = TLT_K_N;
    while ((rc = tlt_reader_next(r, &rec)) == 1) {
        unsigned kind = TLT_META_KIND(rec.meta);
        info->records_total++;
        if (kind >= TLT_K_N) { why(info, "record %llu: kind %u", (unsigned long long)info->records_total, kind); break; }
        if (!have_first) {
            if (kind != TLT_K_ROI_BEGIN) { why(info, "first record is %s, not ROI_BEGIN", tlt_kind_name[kind]); break; }
            info->first_instruction_seq_abs = rec.addr; have_first = 1;
        }
        switch (kind) {
        case TLT_K_MEM:
            if (TLT_META_SZ(rec.meta) > 7) { why(info, "record %llu: size_log2 %u", (unsigned long long)info->records_total, TLT_META_SZ(rec.meta)); goto out; }
            seq_abs += rec.insn_delta; info->records_mem++; break;
        case TLT_K_FENCE:     seq_abs += rec.insn_delta; info->records_fence++; break;
        case TLT_K_SYSCALL:   seq_abs += rec.insn_delta; info->records_syscall++; break;
        case TLT_K_ESCAPE:    seq_abs = rec.addr; info->records_escape++; break;
        case TLT_K_ROI_BEGIN: seq_abs = rec.addr; info->records_roi_begin++; break;
        case TLT_K_ROI_END:   seq_abs = rec.addr; info->records_roi_end++; info->last_instruction_seq_abs = rec.addr; break;
        default: break;
        }
        last_kind = kind;
    }
out:
    if (rc < 0) why(info, "trace.tlt.zst: stream error or cut short after %llu records", (unsigned long long)info->records_total);
    info->payload_fnv1a64 = tlt_reader_fnv(r);
    tlt_reader_close(r);
    if (!info->gate1_why[0] && last_kind != TLT_K_ROI_END) why(info, "last record is not ROI_END");
    if (info->records_roi_begin && info->last_instruction_seq_abs >= info->first_instruction_seq_abs)
        info->n_instructions = info->last_instruction_seq_abs - info->first_instruction_seq_abs + 1;

    /* the kv comparison */
    static const struct { const char *key; size_t off; } CNT[] = {
        { "records_total",     offsetof(tl_trace_info_t, records_total) },
        { "records_mem",       offsetof(tl_trace_info_t, records_mem) },
        { "records_fence",     offsetof(tl_trace_info_t, records_fence) },
        { "records_syscall",   offsetof(tl_trace_info_t, records_syscall) },
        { "records_escape",    offsetof(tl_trace_info_t, records_escape) },
        { "records_roi_begin", offsetof(tl_trace_info_t, records_roi_begin) },
        { "records_roi_end",   offsetof(tl_trace_info_t, records_roi_end) },
    };
    for (size_t i = 0; i < sizeof CNT / sizeof CNT[0]; i++) {
        int present; uint64_t want = kvs_u64(&kv, CNT[i].key, &present);
        uint64_t got = *(const uint64_t *)((const char *)info + CNT[i].off);
        if (!present) why(info, "plugin_counts.kv: no %s", CNT[i].key);
        else if (want != got) why(info, "%s: file %llu vs kv %llu", CNT[i].key, (unsigned long long)got, (unsigned long long)want);
    }
    {
        int present; uint64_t want = kvs_u64(&kv, "payload_fnv1a64", &present);
        if (!present) why(info, "plugin_counts.kv: no payload_fnv1a64");
        else if (want != info->payload_fnv1a64)
            why(info, "payload fnv: file %016llx vs kv %016llx", (unsigned long long)info->payload_fnv1a64, (unsigned long long)want);
    }
    info->vcpus_multi_seen = (int)kvs_u64(&kv, "vcpus_multi_seen", NULL);
    info->roi_complete = (int)kvs_u64(&kv, "roi_complete", NULL);
    if (info->vcpus_multi_seen) why(info, "vcpus_multi_seen=%d", info->vcpus_multi_seen);
    if (info->roi_complete != 1) why(info, "roi_complete=%d", info->roi_complete);
    info->unsupported_in_roi = unsupported_from_kv(&kv);
    if (info->unsupported_in_roi)
        why(info, "roi unsupported: %llu (lock/xchg/nt/rep/fence/mmap-file/non-whitelisted syscalls)",
            (unsigned long long)info->unsupported_in_roi);
    {
        int present; uint64_t k_first = kvs_u64(&kv, "roi_first_instruction_seq", &present);
        if (present && k_first != info->first_instruction_seq_abs)
            why(info, "roi_first_instruction_seq: file %llu vs kv %llu",
                (unsigned long long)info->first_instruction_seq_abs, (unsigned long long)k_first);
    }
    kvs_free(&kv);
    if (info->gate1_why[0]) { errno = EPROTO; return -1; }
    return 0;
}

/* ------------------------------------------------------------ the producer */

typedef struct {
    struct tlt_reader *r;
    uint64_t first, seq_abs, access_seq;
    tl_line_access_t pend[4]; uint32_t pend_n, pend_i;
    int eof;
} tlt_src_t;

static int tlt_next(tl_trace_src_t *s, tl_line_access_t *out)
{
    tlt_src_t *t = s->priv;
    for (;;) {
        if (t->pend_i < t->pend_n) {
            *out = t->pend[t->pend_i++];
            s->n_line_accesses++;
            return 1;
        }
        if (t->eof) return 0;
        struct tlt_rec rec;
        int rc = tlt_reader_next(t->r, &rec);
        if (rc == 0) { t->eof = 1; return 0; }
        if (rc < 0) { snprintf(s->err, sizeof s->err, "trace.tlt.zst: stream error after %llu accesses", (unsigned long long)s->n_accesses); errno = EIO; return -1; }
        unsigned kind = TLT_META_KIND(rec.meta);
        switch (kind) {
        case TLT_K_MEM: {
            t->seq_abs += rec.insn_delta;
            uint64_t insn = t->seq_abs - t->first;
            uint32_t size = 1u << TLT_META_SZ(rec.meta);
            tl_op_t op = TLT_META_OP(rec.meta) == TLT_OP_W ? TL_OP_W : TL_OP_R;
            uint32_t n = tl_trace_split(t->access_seq, insn, rec.addr, size, op, t->pend, 4);
            if (n == 0) { snprintf(s->err, sizeof s->err, "access %llu: unsplittable (addr %llx size %u)", (unsigned long long)t->access_seq, (unsigned long long)rec.addr, size); errno = EPROTO; return -1; }
            t->pend_n = n; t->pend_i = 0;
            t->access_seq++; s->n_accesses++;
            s->n_instructions = t->seq_abs - t->first + 1;
            break;
        }
        case TLT_K_FENCE: case TLT_K_SYSCALL:
            t->seq_abs += rec.insn_delta; s->n_instructions = t->seq_abs - t->first + 1; break;
        case TLT_K_ESCAPE: case TLT_K_ROI_BEGIN: case TLT_K_ROI_END:
            t->seq_abs = rec.addr;                     /* an inner ROI boundary re-anchors and continues */
            if (t->seq_abs >= t->first) s->n_instructions = t->seq_abs - t->first + 1;
            break;
        default:
            snprintf(s->err, sizeof s->err, "record kind %u", kind); errno = EPROTO; return -1;
        }
    }
}

static void tlt_close(tl_trace_src_t *s)
{
    if (!s) return;
    tlt_src_t *t = s->priv;
    if (t) { if (t->r) tlt_reader_close(t->r); free(t); }
    free(s);
}

tl_trace_src_t *tl_trace_open_file(const char *dir)
{
    tl_trace_info_t info;
    if (tl_trace_verify_dir(dir, &info)) return NULL;           /* errno set by verify */
    char p_trace[1024];
    if (path_join(p_trace, sizeof p_trace, dir, "trace.tlt.zst")) { errno = ENAMETOOLONG; return NULL; }
    tl_trace_src_t *s = calloc(1, sizeof *s);
    tlt_src_t *t = calloc(1, sizeof *t);
    if (!s || !t) { free(s); free(t); errno = ENOMEM; return NULL; }
    t->r = tlt_reader_open(p_trace, NULL);
    if (!t->r) { free(s); free(t); errno = EPROTO; return NULL; }
    t->first = info.first_instruction_seq_abs;
    t->seq_abs = t->first;
    s->priv = t; s->next = tlt_next; s->close = tlt_close;
    s->n_instructions = 1;                                       /* ROI_BEGIN's own instruction is seq 0 */
    return s;
}
