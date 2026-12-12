/**
 * File: src/platform/plat_report.c
 * Author: Peichen Guo
 * Description:
 *   Implementation of plat_report.h — the run-artifact output contract.
 *
 *   Two implementation notes worth keeping:
 *
 *   1. The JSON is hand-written. Pulling in a third-party JSON library for
 *      twenty scalar keys would add a build dependency to a repo whose whole
 *      host side is plain C11 + pthread, and the manifest is write-only from
 *      C (only Python ever reads it back). What we DO owe the reader is valid
 *      JSON, so string values are escaped properly — not just the \" and \\
 *      the contract names, but control characters too, because a literal
 *      newline inside a JSON string is a parse error and an argv element or a
 *      device path can easily carry one.
 *
 *   2. manifest.json is written at close, but its auto fields are captured at
 *      open. That ordering is deliberate: the manifest must describe the
 *      machine state the run STARTED on (a run that reboots the frequency
 *      governor half way through should not report the post-run governor),
 *      while caller keys added during the run still make it into the file.
 */

#include <errno.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/utsname.h>
#include <time.h>
#include <unistd.h>

#include "platform/plat_report.h"

/* ------------------------------------------------------------------ */
/* internal types                                                      */
/* ------------------------------------------------------------------ */

struct kv_ent {
    char *key;
    char *val;      /* a finished JSON token: quoted string, or bare integer */
};

struct raw_ent {
    char *name;
    FILE *fp;
};

struct plat_report {
    char *dir;              /* NULL => stdout-only mode, no files at all */
    FILE *csv;
    FILE *txt;
    int   csv_header_done;

    struct kv_ent *kv;
    size_t n_kv, cap_kv;
    size_t n_auto;          /* how many leading kv entries are auto fields;
                             * "argv" is emitted right after them */

    char **argv_tok;        /* pre-quoted JSON tokens, one per argv element */
    size_t n_argv;

    struct raw_ent *raw;
    size_t n_raw, cap_raw;

    int err;
};

/* ------------------------------------------------------------------ */
/* small helpers                                                       */
/* ------------------------------------------------------------------ */

/* printf into a freshly malloc'd string. Two-pass vsnprintf rather than
 * vasprintf so the module has no glibc-only dependency in its core path. */
static char *xvsprintf(const char *fmt, va_list ap)
{
    va_list ap2;
    va_copy(ap2, ap);
    int n = vsnprintf(NULL, 0, fmt, ap2);
    va_end(ap2);
    if (n < 0) return NULL;

    char *s = malloc((size_t)n + 1);
    if (!s) return NULL;
    vsnprintf(s, (size_t)n + 1, fmt, ap);
    return s;
}

/* Wrap @s in quotes and escape it into a valid JSON string token.
 * Bytes >= 0x80 pass through untouched: they are assumed to be UTF-8, which
 * JSON accepts verbatim. Bytes < 0x20 become \u00xx, which is what keeps a
 * stray newline in an argv element from corrupting the whole manifest. */
static char *json_quote(const char *s)
{
    if (!s) s = "";
    size_t n = strlen(s);
    /* worst case per byte is \u00xx = 6 chars, plus two quotes and the NUL */
    char *out = malloc(n * 6 + 3);
    if (!out) return NULL;

    char *p = out;
    *p++ = '"';
    for (size_t i = 0; i < n; i++) {
        unsigned char c = (unsigned char)s[i];
        switch (c) {
        case '"':  *p++ = '\\'; *p++ = '"';  break;
        case '\\': *p++ = '\\'; *p++ = '\\'; break;
        case '\n': *p++ = '\\'; *p++ = 'n';  break;
        case '\r': *p++ = '\\'; *p++ = 'r';  break;
        case '\t': *p++ = '\\'; *p++ = 't';  break;
        default:
            if (c < 0x20) {
                int k = sprintf(p, "\\u%04x", (unsigned)c);
                if (k > 0) p += k;
            } else {
                *p++ = (char)c;
            }
            break;
        }
    }
    *p++ = '"';
    *p = '\0';
    return out;
}

static char *path_join(const char *a, const char *b)
{
    size_t la = strlen(a), lb = strlen(b);
    char *s = malloc(la + lb + 2);
    if (!s) return NULL;
    memcpy(s, a, la);
    s[la] = '/';
    memcpy(s + la + 1, b, lb + 1);
    return s;
}

/* mkdir -p. Intermediate components that already exist are fine; a component
 * that exists as a non-directory is caught later by the fopen() that fails. */
static int mkdir_p(const char *path)
{
    size_t len = strlen(path);
    if (len == 0) return -1;

    char *tmp = malloc(len + 1);
    if (!tmp) return -1;
    memcpy(tmp, path, len + 1);
    while (len > 1 && tmp[len - 1] == '/')
        tmp[--len] = '\0';

    for (char *p = tmp + 1; *p; p++) {
        if (*p != '/') continue;
        *p = '\0';
        if (mkdir(tmp, 0755) != 0 && errno != EEXIST) { free(tmp); return -1; }
        *p = '/';
    }
    if (mkdir(tmp, 0755) != 0 && errno != EEXIST) { free(tmp); return -1; }
    free(tmp);
    return 0;
}

/* Store @valtok (ownership taken) under @key. An existing key is replaced in
 * place so a corrected value cannot leave a contradictory duplicate behind. */
static void kv_set(plat_report_t *r, const char *key, char *valtok)
{
    if (!valtok) { r->err = 1; return; }
    if (!key) { free(valtok); return; }

    for (size_t i = 0; i < r->n_kv; i++) {
        if (strcmp(r->kv[i].key, key) == 0) {
            free(r->kv[i].val);
            r->kv[i].val = valtok;
            return;
        }
    }
    if (r->n_kv == r->cap_kv) {
        size_t nc = r->cap_kv ? r->cap_kv * 2 : 16;
        struct kv_ent *nk = realloc(r->kv, nc * sizeof *nk);
        if (!nk) { free(valtok); r->err = 1; return; }
        r->kv = nk;
        r->cap_kv = nc;
    }
    char *k = strdup(key);
    if (!k) { free(valtok); r->err = 1; return; }
    r->kv[r->n_kv].key = k;
    r->kv[r->n_kv].val = valtok;
    r->n_kv++;
}

static void kv_set_str(plat_report_t *r, const char *key, const char *val)
{
    kv_set(r, key, json_quote(val));
}

/* ------------------------------------------------------------------ */
/* auto manifest fields                                                */
/* ------------------------------------------------------------------ */

static void capture_date(plat_report_t *r)
{
    struct timespec ts;
    char buf[64] = "unknown";

    if (clock_gettime(CLOCK_REALTIME, &ts) == 0) {
        struct tm tmv;
        if (localtime_r(&ts.tv_sec, &tmv))
            strftime(buf, sizeof buf, "%Y-%m-%dT%H:%M:%S%z", &tmv);
    }
    kv_set_str(r, "date", buf);
}

static void capture_hostname(plat_report_t *r)
{
    char buf[256];
    if (gethostname(buf, sizeof buf) != 0)
        strcpy(buf, "unknown");
    buf[sizeof buf - 1] = '\0';
    kv_set_str(r, "hostname", buf);
}

static void capture_kernel(plat_report_t *r)
{
    struct utsname u;
    kv_set_str(r, "kernel", (uname(&u) == 0) ? u.release : "unknown");
}

/* git_sha via popen: the repo's own build never links libgit, and the short
 * sha is the only thing that makes a stale CSV traceable back to the code that
 * produced it. Any failure (no git, not a work tree, detached weirdness)
 * degrades to "unknown" rather than to a missing key. */
static void capture_git_sha(plat_report_t *r)
{
    char buf[64] = "";
    FILE *p = popen("git rev-parse --short HEAD 2>/dev/null", "r");
    if (p) {
        if (!fgets(buf, sizeof buf, p))
            buf[0] = '\0';
        pclose(p);
    }
    buf[strcspn(buf, "\r\n")] = '\0';
    kv_set_str(r, "git_sha", buf[0] ? buf : "unknown");
}

/* ------------------------------------------------------------------ */
/* open / close                                                        */
/* ------------------------------------------------------------------ */

plat_report_t *plat_report_open(const char *out_dir, const char *exp_name)
{
    plat_report_t *r = calloc(1, sizeof *r);
    if (!r) return NULL;

    if (out_dir && *out_dir) {
        r->dir = strdup(out_dir);
        if (!r->dir) { free(r); return NULL; }

        char *rawdir = path_join(r->dir, "raw");
        if (!rawdir || mkdir_p(r->dir) != 0 || mkdir_p(rawdir) != 0) {
            /* Fail loudly instead of degrading to stdout-only: a run that
             * prints numbers with no manifest beside them is exactly the
             * unauditable artifact this module exists to prevent. stderr, not
             * stdout — stdout stays byte-identical for the sweepers. */
            fprintf(stderr, "plat_report: cannot create output dir '%s': %s\n",
                    out_dir, strerror(errno));
            free(rawdir);
            free(r->dir);
            free(r);
            return NULL;
        }
        free(rawdir);

        /* result.csv and report.txt are created eagerly, even if the run never
         * writes a row or a line. A reader that can rely on the files existing
         * needs no missing-file handling — the same reason the manifest always
         * carries an "argv" key. */
        char *p_csv = path_join(r->dir, "result.csv");
        char *p_txt = path_join(r->dir, "report.txt");
        if (p_csv) r->csv = fopen(p_csv, "w");
        if (p_txt) r->txt = fopen(p_txt, "w");
        free(p_csv);
        free(p_txt);
        if (!r->csv || !r->txt) r->err = 1;
    }

    /* Auto fields first, in the documented order; "argv" is emitted after
     * them (see write_manifest), and caller keys follow. */
    kv_set_str(r, "exp", (exp_name && *exp_name) ? exp_name : "unknown");
    capture_date(r);
    capture_hostname(r);
    capture_kernel(r);
    capture_git_sha(r);
    r->n_auto = r->n_kv;

    return r;
}

static void emit_pair(FILE *f, int *first, const char *key, const char *valtok)
{
    char *kq = json_quote(key);
    if (!*first) fputs(",\n", f);
    *first = 0;
    fprintf(f, "  %s: %s", kq ? kq : "\"?\"", valtok);
    free(kq);
}

static void emit_argv(FILE *f, int *first, const plat_report_t *r)
{
    char *kq = json_quote("argv");
    if (!*first) fputs(",\n", f);
    *first = 0;
    fprintf(f, "  %s: [", kq ? kq : "\"argv\"");
    free(kq);
    for (size_t i = 0; i < r->n_argv; i++)
        fprintf(f, "%s%s", i ? ", " : "", r->argv_tok[i]);
    fputc(']', f);
}

static int write_manifest(plat_report_t *r)
{
    char *path = path_join(r->dir, "manifest.json");
    if (!path) return -1;

    FILE *f = fopen(path, "w");
    free(path);
    if (!f) return -1;

    int first = 1;
    fputs("{\n", f);
    for (size_t i = 0; i < r->n_kv; i++) {
        if (i == r->n_auto)
            emit_argv(f, &first, r);
        emit_pair(f, &first, r->kv[i].key, r->kv[i].val);
    }
    if (r->n_kv <= r->n_auto)          /* no caller keys: argv still goes out */
        emit_argv(f, &first, r);
    fputs("\n}\n", f);

    int bad = ferror(f);
    if (fclose(f) != 0) bad = 1;
    return bad ? -1 : 0;
}

int plat_report_close(plat_report_t *r)
{
    if (!r) return 0;

    for (size_t i = 0; i < r->n_raw; i++) {
        if (r->raw[i].fp) {
            if (fflush(r->raw[i].fp) != 0 || ferror(r->raw[i].fp)) r->err = 1;
            if (fclose(r->raw[i].fp) != 0) r->err = 1;
        }
        free(r->raw[i].name);
    }
    free(r->raw);

    if (r->csv) {
        if (ferror(r->csv)) r->err = 1;
        if (fclose(r->csv) != 0) r->err = 1;
    }
    if (r->txt) {
        if (ferror(r->txt)) r->err = 1;
        if (fclose(r->txt) != 0) r->err = 1;
    }
    if (r->dir && write_manifest(r) != 0)
        r->err = 1;

    for (size_t i = 0; i < r->n_kv; i++) {
        free(r->kv[i].key);
        free(r->kv[i].val);
    }
    free(r->kv);
    for (size_t i = 0; i < r->n_argv; i++)
        free(r->argv_tok[i]);
    free(r->argv_tok);
    free(r->dir);

    int rc = r->err ? -1 : 0;
    free(r);
    return rc;
}

/* ------------------------------------------------------------------ */
/* manifest keys                                                       */
/* ------------------------------------------------------------------ */

void plat_report_set_argv(plat_report_t *r, int argc, char **argv)
{
    if (!r) return;

    for (size_t i = 0; i < r->n_argv; i++)
        free(r->argv_tok[i]);
    free(r->argv_tok);
    r->argv_tok = NULL;
    r->n_argv = 0;

    if (!argv || argc <= 0) return;

    r->argv_tok = calloc((size_t)argc, sizeof *r->argv_tok);
    if (!r->argv_tok) { r->err = 1; return; }
    for (int i = 0; i < argc; i++) {
        char *t = json_quote(argv[i] ? argv[i] : "");
        if (!t) { r->err = 1; return; }        /* keep what we have so far */
        r->argv_tok[r->n_argv++] = t;
    }
}

void plat_report_kv(plat_report_t *r, const char *key, const char *fmt, ...)
{
    if (!r || !key || !fmt) return;

    va_list ap;
    va_start(ap, fmt);
    char *val = xvsprintf(fmt, ap);
    va_end(ap);
    if (!val) { r->err = 1; return; }

    kv_set(r, key, json_quote(val));
    free(val);
}

void plat_report_kv_int(plat_report_t *r, const char *key, long long v)
{
    if (!r || !key) return;

    char buf[32];
    snprintf(buf, sizeof buf, "%lld", v);       /* BARE, no quotes */
    char *tok = strdup(buf);
    if (!tok) { r->err = 1; return; }
    kv_set(r, key, tok);
}

void plat_report_kv_dbl(plat_report_t *r, const char *key, double v)
{
    if (!r || !key) return;

    char buf[48];
    /* v != v is the <math.h>-free NaN test; the magnitude test catches both
     * infinities without pulling in isfinite() and thus -lm into every link. */
    if (v != v || v > 1e308 || v < -1e308) {
        kv_set(r, key, json_quote(v != v ? "nan" : (v > 0 ? "inf" : "-inf")));
        return;
    }
    snprintf(buf, sizeof buf, "%.17g", v);      /* BARE, no quotes */
    char *tok = strdup(buf);
    if (!tok) { r->err = 1; return; }
    kv_set(r, key, tok);
}

void plat_report_kv_bool(plat_report_t *r, const char *key, int v)
{
    if (!r || !key) return;

    char *tok = strdup(v ? "true" : "false");   /* BARE JSON literal */
    if (!tok) { r->err = 1; return; }
    kv_set(r, key, tok);
}

/* ------------------------------------------------------------------ */
/* result.csv                                                          */
/* ------------------------------------------------------------------ */

/* Write @s to @f, guaranteeing exactly one trailing newline. Callers write
 * rows both ways ("...\n" and "..."), and a CSV with a missing or doubled
 * line break breaks pandas in two different ways. */
static void put_line(FILE *f, const char *s)
{
    size_t n = strlen(s);
    while (n > 0 && (s[n - 1] == '\n' || s[n - 1] == '\r'))
        n--;
    fwrite(s, 1, n, f);
    fputc('\n', f);
}

void plat_report_csv_header(plat_report_t *r, const char *header_line)
{
    if (!r || !r->csv || !header_line) return;
    if (r->csv_header_done) return;             /* exactly one header, ever */
    r->csv_header_done = 1;
    put_line(r->csv, header_line);
}

void plat_report_csv_row(plat_report_t *r, const char *fmt, ...)
{
    if (!r || !r->csv || !fmt) return;

    va_list ap;
    va_start(ap, fmt);
    char *row = xvsprintf(fmt, ap);
    va_end(ap);
    if (!row) { r->err = 1; return; }

    put_line(r->csv, row);
    free(row);
}

/* ------------------------------------------------------------------ */
/* raw/ and report.txt                                                 */
/* ------------------------------------------------------------------ */

/* The shared body of the two raw openers. @sub is the subdirectory under the
 * run directory ("raw" or "raw_data"); it is created on first use, because a
 * run that never captures anything should not leave an empty directory behind.
 *
 * THE DEDUP KEY IS "<sub>/<name>", not @name. Both subdirectories may hold a
 * file of the same name, and keying on the bare name would hand the second
 * caller the FIRST one's stream -- two different artifacts interleaved into
 * one file, with nothing failing. */
static FILE *raw_open(plat_report_t *r, const char *sub, const char *name)
{
    if (!r || !r->dir || !name || !*name) return NULL;
    /* Both subdirectories are flat by contract: rejecting '/' (and the dot
     * names) keeps a caller-supplied string from writing outside the run
     * directory. */
    if (strchr(name, '/') || strcmp(name, ".") == 0 || strcmp(name, "..") == 0)
        return NULL;

    char key[512];
    snprintf(key, sizeof(key), "%s/%s", sub, name);

    for (size_t i = 0; i < r->n_raw; i++)
        if (strcmp(r->raw[i].name, key) == 0)
            return r->raw[i].fp;                /* never truncate a reopen */

    if (r->n_raw == r->cap_raw) {
        size_t nc = r->cap_raw ? r->cap_raw * 2 : 8;
        struct raw_ent *nr = realloc(r->raw, nc * sizeof *nr);
        if (!nr) { r->err = 1; return NULL; }
        r->raw = nr;
        r->cap_raw = nc;
    }

    char *subdir = path_join(r->dir, sub);
    if (!subdir) { r->err = 1; return NULL; }
    if (mkdir_p(subdir) != 0) { free(subdir); r->err = 1; return NULL; }
    char *path = path_join(subdir, name);
    free(subdir);
    if (!path) { r->err = 1; return NULL; }

    FILE *fp = fopen(path, "w");
    free(path);
    if (!fp) { r->err = 1; return NULL; }

    char *nm = strdup(key);
    if (!nm) { fclose(fp); r->err = 1; return NULL; }
    r->raw[r->n_raw].name = nm;
    r->raw[r->n_raw].fp   = fp;
    r->n_raw++;
    return fp;
}

FILE *plat_report_raw(plat_report_t *r, const char *name)
{
    return raw_open(r, "raw", name);
}

FILE *plat_report_raw_data(plat_report_t *r, const char *name)
{
    return raw_open(r, "raw_data", name);
}

void plat_report_say(plat_report_t *r, const char *fmt, ...)
{
    /* A NULL handle is a no-op here too, for uniformity with every other entry
     * point. The stdout-only mode is plat_report_open(NULL, exp) — which
     * returns a real object — NOT a NULL handle, so nothing is lost by this.
     * A tool whose plat_report_open() failed must fall back to that mode if it
     * still wants its stdout (see the header). */
    if (!r || !fmt) return;

    /* stdout FIRST and verbatim — this is the byte-identical path the Python
     * sweepers parse. report.txt is the mirror, never the master. */
    va_list ap;
    va_start(ap, fmt);
    vfprintf(stdout, fmt, ap);
    va_end(ap);

    if (!r->txt) return;

    va_start(ap, fmt);
    vfprintf(r->txt, fmt, ap);
    va_end(ap);
}
