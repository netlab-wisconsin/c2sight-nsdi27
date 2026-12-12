/* tl_profile.c — load modules.csv + host_profile.kv, convert every latency to
 * ticks, and re-emit both plus a per-row provenance record into raw/.
 *
 * ds s3.9: a parameter carries its evidence level, its source and its original
 * unit and clock.  `unknown` is NOT zero -- it becomes TL_LAT_UNKNOWN, and the
 * engine marks every output that depends on it invalid rather than quietly
 * substituting another opcode's number. */
#include <ctype.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "tl_profile.h"

/* The frozen ds s7.3 column set, compared verbatim. */
static const char *const COLS[] = {
    "module_id", "socket", "instance", "queue_group", "service_kind", "operation",
    "latency_value", "latency_unit", "source_clock_hz", "enqueue_interval_cycles",
    "dequeue_interval_cycles", "evidence", "source_path", "source_key", "notes" };
#define N_COLS ((int)(sizeof COLS / sizeof COLS[0]))

uint64_t tl_fnv1a_bytes(const void *buf, size_t n)
{
    const unsigned char *p = (const unsigned char *)buf;
    uint64_t h = 1469598103934665603ULL;
    for (size_t i = 0; i < n; i++) { h ^= p[i]; h *= 1099511628211ULL; }
    return h;
}

uint64_t tl_fnv1a_file(const char *path)
{
    FILE *f = fopen(path, "rb");
    if (!f) return 0;
    uint64_t h = 1469598103934665603ULL;
    unsigned char buf[8192]; size_t n;
    while ((n = fread(buf, 1, sizeof buf, f)) > 0)
        for (size_t i = 0; i < n; i++) { h ^= buf[i]; h *= 1099511628211ULL; }
    fclose(f);
    return h;
}

static char *trim(char *s)
{
    while (*s == ' ' || *s == '\t') s++;
    size_t n = strlen(s);
    while (n && (s[n-1] == ' ' || s[n-1] == '\t' || s[n-1] == '\r' || s[n-1] == '\n')) s[--n] = 0;
    return s;
}

/* Split @line on commas into at most @cap fields.  The frozen schema has no
 * quoting and no embedded comma; a field containing '"' is rejected by the
 * caller so a quoted CSV can never be half-parsed. */
static int split_csv(char *line, char **out, int cap)
{
    int n = 0;
    char *p = line;
    for (;;) {
        if (n >= cap) return -1;
        out[n++] = p;
        char *c = strchr(p, ',');
        if (!c) break;
        *c = 0; p = c + 1;
    }
    for (int i = 0; i < n; i++) out[i] = trim(out[i]);
    return n;
}

/* Truncation is a provenance loss, so it is reported rather than silent. */
static int g_truncated;

static void copy_field(char *dst, size_t cap, const char *src)
{
    size_t n = strlen(src);
    if (n >= cap) { n = cap - 1; g_truncated++; }
    memcpy(dst, src, n);
    dst[n] = 0;
}

static int parse_u32(const char *s, uint32_t *out)
{
    if (!*s) return -1;
    char *end = NULL; errno = 0;
    unsigned long long v = strtoull(s, &end, 10);
    if (errno || !end || *end || v > 0xffffffffULL) return -1;
    *out = (uint32_t)v;
    return 0;
}

static int parse_u64(const char *s, uint64_t *out)
{
    if (!*s) return -1;
    char *end = NULL; errno = 0;
    unsigned long long v = strtoull(s, &end, 0);
    if (errno || !end || *end) return -1;
    *out = (uint64_t)v;
    return 0;
}

static int parse_dbl(const char *s, double *out)
{
    if (!*s) return -1;
    char *end = NULL; errno = 0;
    double v = strtod(s, &end);
    if (errno || !end || *end) return -1;
    *out = v;
    return 0;
}

static int kv_push(tl_profile_t *p, const char *key, const char *val)
{
    if (p->n_kv == p->kv_cap) {
        size_t nc = p->kv_cap ? p->kv_cap * 2 : 32;
        tl_kv_t *nk = (tl_kv_t *)realloc(p->kv, nc * sizeof *nk);
        if (!nk) return -1;
        p->kv = nk; p->kv_cap = nc;
    }
    copy_field(p->kv[p->n_kv].key, sizeof p->kv[0].key, key);
    copy_field(p->kv[p->n_kv].val, sizeof p->kv[0].val, val);
    p->n_kv++;
    return 0;
}

static int load_kv(tl_profile_t *p, const char *path)
{
    FILE *f = fopen(path, "r");
    if (!f) { fprintf(stderr, "tl_profile: cannot open %s: %s\n", path, strerror(errno)); return -1; }
    char line[512];
    int lineno = 0;
    while (fgets(line, sizeof line, f)) {
        lineno++;
        char *s = trim(line);
        if (!*s || *s == '#') continue;
        char *eq = strchr(s, '=');
        if (!eq) { fprintf(stderr, "tl_profile: %s:%d: not key=value: %s\n", path, lineno, s); fclose(f); return -1; }
        *eq = 0;
        char *k = trim(s), *v = trim(eq + 1);
        if (!*k) { fprintf(stderr, "tl_profile: %s:%d: empty key\n", path, lineno); fclose(f); return -1; }
        if (tl_profile_kv(p, k)) { fprintf(stderr, "tl_profile: %s:%d: duplicate key '%s'\n", path, lineno, k); fclose(f); return -1; }
        if (kv_push(p, k, v)) { fclose(f); return -1; }
    }
    fclose(f);
    return 0;
}

static int sock_mask_of(const char *s, uint8_t *out)
{
    if (!strcmp(s, "LS"))   { *out = 1u; return 0; }
    if (!strcmp(s, "RS"))   { *out = 2u; return 0; }
    if (!strcmp(s, "both")) { *out = 3u; return 0; }
    return -1;
}

static int evidence_ok(const char *s)
{
    return !strcmp(s, TL_EV_MEASURED) || !strcmp(s, TL_EV_DERIVED) ||
           !strcmp(s, TL_EV_ASSUMED)  || !strcmp(s, TL_EV_UNKNOWN);
}

int tl_profile_load(tl_profile_t *p, const char *modules_csv, const char *host_kv, tl_round_t rounding)
{
    memset(p, 0, sizeof *p);
    g_truncated = 0;
    p->rounding = rounding;
    copy_field(p->modules_path, sizeof p->modules_path, modules_csv);
    copy_field(p->host_kv_path, sizeof p->host_kv_path, host_kv);

    if (load_kv(p, host_kv)) { tl_profile_free(p); return -1; }

    FILE *f = fopen(modules_csv, "r");
    if (!f) {
        fprintf(stderr, "tl_profile: cannot open %s: %s\n", modules_csv, strerror(errno));
        tl_profile_free(p); return -1;
    }
    char line[1024]; char *fld[N_COLS + 1];
    int lineno = 0;
    size_t cap = 0;
    while (fgets(line, sizeof line, f)) {
        lineno++;
        size_t len = strlen(line);
        while (len && (line[len-1] == '\n' || line[len-1] == '\r')) line[--len] = 0;
        if (!len) continue;
        if (strchr(line, '"')) {
            fprintf(stderr, "tl_profile: %s:%d: quoted field -- the frozen schema has none\n", modules_csv, lineno);
            fclose(f); tl_profile_free(p); return -1;
        }
        int n = split_csv(line, fld, N_COLS + 1);
        if (n != N_COLS) {
            fprintf(stderr, "tl_profile: %s:%d: %d fields, want %d\n", modules_csv, lineno, n, N_COLS);
            fclose(f); tl_profile_free(p); return -1;
        }
        if (lineno == 1) {
            for (int i = 0; i < N_COLS; i++)
                if (strcmp(fld[i], COLS[i])) {
                    fprintf(stderr, "tl_profile: %s: column %d is '%s', want '%s'\n", modules_csv, i, fld[i], COLS[i]);
                    fclose(f); tl_profile_free(p); return -1;
                }
            continue;
        }
        if (p->n_rows == cap) {
            size_t nc = cap ? cap * 2 : 32;
            tl_mod_row_t *nr = (tl_mod_row_t *)realloc(p->rows, nc * sizeof *nr);
            if (!nr) { fclose(f); tl_profile_free(p); return -1; }
            p->rows = nr; cap = nc;
        }
        tl_mod_row_t *r = &p->rows[p->n_rows];
        memset(r, 0, sizeof *r);
        copy_field(r->module_id,   sizeof r->module_id,   fld[0]);
        if (sock_mask_of(fld[1], &r->sock_mask)) {
            fprintf(stderr, "tl_profile: %s:%d: socket '%s' not in {LS,RS,both}\n", modules_csv, lineno, fld[1]);
            fclose(f); tl_profile_free(p); return -1;
        }
        copy_field(r->instance,    sizeof r->instance,    fld[2]);
        copy_field(r->queue_group, sizeof r->queue_group, fld[3]);
        if (!strcmp(fld[4], "queued"))          r->queued = 1;
        else if (!strcmp(fld[4], "delay_only")) r->queued = 0;
        else {
            fprintf(stderr, "tl_profile: %s:%d: service_kind '%s' not in {queued,delay_only}\n", modules_csv, lineno, fld[4]);
            fclose(f); tl_profile_free(p); return -1;
        }
        copy_field(r->operation,   sizeof r->operation,   fld[5]);
        copy_field(r->latency_unit, sizeof r->latency_unit, fld[7]);
        copy_field(r->evidence,    sizeof r->evidence,    fld[11]);
        copy_field(r->source_path, sizeof r->source_path, fld[12]);
        copy_field(r->source_key,  sizeof r->source_key,  fld[13]);
        copy_field(r->notes,       sizeof r->notes,       fld[14]);

        if (!evidence_ok(r->evidence)) {
            fprintf(stderr, "tl_profile: %s:%d: evidence '%s' not in {measured,derived,assumed,unknown}\n",
                    modules_csv, lineno, r->evidence);
            fclose(f); tl_profile_free(p); return -1;
        }
        if (strcmp(r->latency_unit, "ns") && strcmp(r->latency_unit, "cycles")) {
            fprintf(stderr, "tl_profile: %s:%d: latency_unit '%s' not in {ns,cycles}\n", modules_csv, lineno, r->latency_unit);
            fclose(f); tl_profile_free(p); return -1;
        }
        int unknown = !strcmp(r->evidence, TL_EV_UNKNOWN);
        if (!*fld[6]) {
            if (!unknown) {
                fprintf(stderr, "tl_profile: %s:%d: empty latency_value but evidence=%s\n", modules_csv, lineno, r->evidence);
                fclose(f); tl_profile_free(p); return -1;
            }
            r->latency_value = 0.0;
        } else if (parse_dbl(fld[6], &r->latency_value) || r->latency_value < 0.0) {
            fprintf(stderr, "tl_profile: %s:%d: latency_value '%s' is not a non-negative number\n", modules_csv, lineno, fld[6]);
            fclose(f); tl_profile_free(p); return -1;
        }
        if (!strcmp(r->latency_unit, "cycles")) {
            if (parse_u64(fld[8], &r->source_clock_hz) || r->source_clock_hz == 0) {
                fprintf(stderr, "tl_profile: %s:%d: latency_unit=cycles needs a non-zero source_clock_hz\n", modules_csv, lineno);
                fclose(f); tl_profile_free(p); return -1;
            }
        } else if (*fld[8]) {
            fprintf(stderr, "tl_profile: %s:%d: source_clock_hz is set on an 'ns' row\n", modules_csv, lineno);
            fclose(f); tl_profile_free(p); return -1;
        }
        if (r->queued) {
            if (parse_u32(fld[9], &r->enq_iv_cycles) || r->enq_iv_cycles == 0 ||
                parse_u32(fld[10], &r->deq_iv_cycles) || r->deq_iv_cycles == 0) {
                fprintf(stderr, "tl_profile: %s:%d: a queued row needs non-zero enqueue/dequeue_interval_cycles "
                                "(ds s7.3: a zero interval would fake infinite bandwidth)\n", modules_csv, lineno);
                fclose(f); tl_profile_free(p); return -1;
            }
            if (!*r->queue_group) {
                fprintf(stderr, "tl_profile: %s:%d: a queued row needs a queue_group\n", modules_csv, lineno);
                fclose(f); tl_profile_free(p); return -1;
            }
        } else {
            if (*fld[9] || *fld[10]) {
                fprintf(stderr, "tl_profile: %s:%d: delay_only rows leave the port intervals empty\n", modules_csv, lineno);
                fclose(f); tl_profile_free(p); return -1;
            }
            if (*r->queue_group) {
                fprintf(stderr, "tl_profile: %s:%d: delay_only rows leave queue_group empty\n", modules_csv, lineno);
                fclose(f); tl_profile_free(p); return -1;
            }
        }
        if (unknown)
            r->latency_ticks = TL_LAT_UNKNOWN;
        else if (!strcmp(r->latency_unit, "cycles"))
            r->latency_ticks = tl_cycles_to_ticks(r->latency_value, r->source_clock_hz, rounding);
        else
            r->latency_ticks = tl_ns_to_ticks(r->latency_value, rounding);

        for (size_t k = 0; k < p->n_rows; k++)
            if (!strcmp(p->rows[k].module_id, r->module_id) &&
                !strcmp(p->rows[k].operation, r->operation) &&
                (p->rows[k].sock_mask & r->sock_mask)) {
                fprintf(stderr, "tl_profile: %s:%d: duplicate (%s,%s) on socket mask 0x%x\n",
                        modules_csv, lineno, r->module_id, r->operation, p->rows[k].sock_mask & r->sock_mask);
                fclose(f); tl_profile_free(p); return -1;
            }
        p->n_rows++;
    }
    fclose(f);
    if (!p->n_rows) {
        fprintf(stderr, "tl_profile: %s has no rows\n", modules_csv);
        tl_profile_free(p); return -1;
    }
    p->modules_hash = tl_fnv1a_file(modules_csv);
    p->host_kv_hash = tl_fnv1a_file(host_kv);
    if (g_truncated)
        fprintf(stderr, "tl_profile: %d field(s) were longer than their column and were truncated; "
                        "raw/ will not carry the whole value\n", g_truncated);
    return 0;
}

void tl_profile_free(tl_profile_t *p)
{
    if (!p) return;
    free(p->rows); free(p->kv);
    p->rows = NULL; p->kv = NULL;
    p->n_rows = p->n_kv = p->kv_cap = 0;
}

const tl_mod_row_t *tl_profile_find(const tl_profile_t *p, const char *module_id,
                                    const char *operation, tl_sock_t sock)
{
    uint8_t want = (sock == TL_SOCK_LS) ? 1u : 2u;
    for (size_t i = 0; i < p->n_rows; i++)
        if ((p->rows[i].sock_mask & want) &&
            !strcmp(p->rows[i].module_id, module_id) &&
            !strcmp(p->rows[i].operation, operation))
            return &p->rows[i];
    return NULL;
}

const char *tl_profile_kv(const tl_profile_t *p, const char *key)
{
    for (size_t i = 0; i < p->n_kv; i++)
        if (!strcmp(p->kv[i].key, key)) return p->kv[i].val;
    return NULL;
}

int tl_profile_kv_u64(const tl_profile_t *p, const char *key, uint64_t *out)
{
    const char *v = tl_profile_kv(p, key);
    if (!v) return -1;
    return parse_u64(v, out);
}

int tl_profile_kv_set(tl_profile_t *p, const char *key, const char *val)
{
    for (size_t i = 0; i < p->n_kv; i++)
        if (!strcmp(p->kv[i].key, key)) { copy_field(p->kv[i].val, sizeof p->kv[i].val, val); goto note; }
    if (kv_push(p, key, val)) return -1;
note:
    {
        size_t used = strlen(p->kv_overrides);
        int n = snprintf(p->kv_overrides + used, sizeof p->kv_overrides - used, "%s=%s;", key, val);
        if (n < 0 || (size_t)n >= sizeof p->kv_overrides - used) p->kv_overrides[used] = 0;   /* full: keep what fits */
    }
    return 0;
}

/* JSON string escape for the few characters our own files can contain. */
static void json_str(FILE *o, const char *s)
{
    fputc('"', o);
    for (; *s; s++) {
        unsigned char c = (unsigned char)*s;
        if (c == '"' || c == '\\') { fputc('\\', o); fputc(c, o); }
        else if (c < 0x20) fprintf(o, "\\u%04x", c);
        else fputc(c, o);
    }
    fputc('"', o);
}

static const char *sock_mask_name(uint8_t m)
{
    return m == 1u ? "LS" : m == 2u ? "RS" : "both";
}

int tl_profile_emit(const tl_profile_t *p, plat_report_t *rep)
{
    FILE *o = plat_report_raw(rep, "modules.csv");
    if (o) {   /* byte copy: the run carries exactly the file it consumed */
        FILE *in = fopen(p->modules_path, "rb");
        if (!in) return -1;
        char buf[8192]; size_t n;
        while ((n = fread(buf, 1, sizeof buf, in)) > 0) fwrite(buf, 1, n, o);
        fclose(in);
    }
    o = plat_report_raw(rep, "host_profile.json");
    if (o) {
        fputs("{\n", o);
        for (size_t i = 0; i < p->n_kv; i++) {
            fputs("  ", o); json_str(o, p->kv[i].key); fputs(": ", o); json_str(o, p->kv[i].val);
            fputs(i + 1 < p->n_kv ? ",\n" : "\n", o);
        }
        fputs("}\n", o);
    }
    o = plat_report_raw(rep, "parameter_sources.json");
    if (o) {
        fprintf(o, "{\n  \"schema_version\": 1,\n  \"rounding\": \"%s\",\n"
                   "  \"uncore_clock_hz\": %llu,\n  \"ticks_per_cycle\": %llu,\n  \"rows\": [\n",
                tl_round_name[p->rounding], (unsigned long long)TL_UNCORE_HZ,
                (unsigned long long)TL_TICKS_PER_CYCLE);
        for (size_t i = 0; i < p->n_rows; i++) {
            const tl_mod_row_t *r = &p->rows[i];
            fputs("    {", o);
            fputs("\"module_id\": ", o);  json_str(o, r->module_id);
            fputs(", \"operation\": ", o); json_str(o, r->operation);
            fputs(", \"socket\": ", o);    json_str(o, sock_mask_name(r->sock_mask));
            fputs(", \"evidence\": ", o);  json_str(o, r->evidence);
            if (!strcmp(r->evidence, TL_EV_UNKNOWN)) fputs(", \"latency_value\": null", o);
            else fprintf(o, ", \"latency_value\": %.17g", r->latency_value);
            fputs(", \"latency_unit\": ", o); json_str(o, r->latency_unit);
            fprintf(o, ", \"source_clock_hz\": %llu", (unsigned long long)r->source_clock_hz);
            if (r->latency_ticks == TL_LAT_UNKNOWN) fputs(", \"latency_ticks\": null", o);
            else fprintf(o, ", \"latency_ticks\": %llu", (unsigned long long)r->latency_ticks);
            fputs(", \"rounding\": ", o);  json_str(o, tl_round_name[p->rounding]);
            fputs(", \"source_path\": ", o); json_str(o, r->source_path);
            fputs(", \"source_key\": ", o);  json_str(o, r->source_key);
            fputs(", \"notes\": ", o);       json_str(o, r->notes);
            fputs(i + 1 < p->n_rows ? "},\n" : "}\n", o);
        }
        fputs("  ]\n}\n", o);
    }
    return 0;
}
