/**
 * File: tests/unit/plat_report_test.c
 * Author: Peichen Guo
 * Description:
 *   Pure unit test (no hardware, no root) for the run-artifact contract in
 *   include/platform/plat_report.h.
 *
 *   What these cases pin, and why each one matters downstream:
 *
 *     - The four artifact paths exist where the Python readers look for them.
 *     - manifest.json is VALID JSON. It is parsed here (python3 -m json.tool,
 *       plus a built-in structural validator so the test never silently skips
 *       on a box without python3), never grepped — a manifest that only
 *       *looks* right in a grep is worthless to json.load().
 *     - kv writes a QUOTED string and kv_int writes a BARE integer. Plotting
 *       code does arithmetic on the kv_int fields, so "64" vs 64 is a real
 *       behavioural difference, not cosmetics.
 *     - "argv" is ALWAYS present, [] when never set, so the reader needs no
 *       missing-key handling.
 *     - report.txt is a byte-exact mirror of say(), and say() reaches stdout
 *       verbatim (checked in a forked child so the parent's stdout survives).
 *       This is the additive contract: existing sweepers regex stdout.
 *     - out_dir == NULL creates nothing at all, and a NULL handle is inert.
 *
 *   Build/run: gcc ... src/platform/plat_report.c tests/unit/plat_report_test.c
 *              && ./plat_report_test   -> prints "plat_report_test: ALL PASS"
 */

/* A -DNDEBUG in some other build profile would silently turn every assert()
 * below into a no-op and make this test pass without checking anything. */
#undef NDEBUG

#include <assert.h>
#include <ctype.h>
#include <dirent.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

#include "platform/plat_report.h"

#define TMPROOT "/tmp/plat_report_test_out"

static char g_buf[1 << 16];

/* ------------------------------------------------------------------ */
/* helpers                                                             */
/* ------------------------------------------------------------------ */

static const char *slurp(const char *path)
{
    FILE *f = fopen(path, "r");
    if (!f) return NULL;
    size_t n = fread(g_buf, 1, sizeof g_buf - 1, f);
    g_buf[n] = '\0';
    fclose(f);
    return g_buf;
}

static int file_exists(const char *path)
{
    struct stat st;
    return stat(path, &st) == 0;
}

static int file_contains(const char *path, const char *needle)
{
    const char *s = slurp(path);
    return s && strstr(s, needle) != NULL;
}

static int file_equals(const char *path, const char *want)
{
    const char *s = slurp(path);
    return s && strcmp(s, want) == 0;
}

static int run(const char *cmd)
{
    int rc = system(cmd);
    return (rc == 0);
}

static int have_python3(void)
{
    return run("command -v python3 >/dev/null 2>&1");
}

static int dir_entry_count(const char *path)
{
    DIR *d = opendir(path);
    if (!d) return -1;
    int n = 0;
    struct dirent *e;
    while ((e = readdir(d)) != NULL) {
        if (strcmp(e->d_name, ".") == 0 || strcmp(e->d_name, "..") == 0)
            continue;
        n++;
    }
    closedir(d);
    return n;
}

/* ------------------------------------------------------------------ */
/* a minimal JSON validator                                            */
/*                                                                     */
/* python3 -m json.tool is the primary check, but a test that quietly  */
/* skips its most important assertion on a box without python3 is a    */
/* test that lies. This covers the subset the manifest can contain.    */
/* ------------------------------------------------------------------ */

static const char *js_value(const char *p);

static const char *js_ws(const char *p)
{
    while (*p == ' ' || *p == '\t' || *p == '\n' || *p == '\r') p++;
    return p;
}

static const char *js_string(const char *p)
{
    if (*p != '"') return NULL;
    p++;
    while (*p && *p != '"') {
        if (*p == '\\') {
            p++;
            switch (*p) {
            case '"': case '\\': case '/': case 'b': case 'f':
            case 'n': case 'r': case 't':
                p++;
                break;
            case 'u':
                p++;
                for (int i = 0; i < 4; i++) {
                    if (!isxdigit((unsigned char)*p)) return NULL;
                    p++;
                }
                break;
            default:
                return NULL;
            }
        } else if ((unsigned char)*p < 0x20) {
            return NULL;                 /* raw control char: invalid JSON */
        } else {
            p++;
        }
    }
    return (*p == '"') ? p + 1 : NULL;
}

static const char *js_number(const char *p)
{
    const char *s = p;
    if (*p == '-') p++;
    if (*p < '0' || *p > '9') return NULL;
    while (*p >= '0' && *p <= '9') p++;
    if (*p == '.') {
        p++;
        if (*p < '0' || *p > '9') return NULL;
        while (*p >= '0' && *p <= '9') p++;
    }
    if (*p == 'e' || *p == 'E') {
        p++;
        if (*p == '+' || *p == '-') p++;
        if (*p < '0' || *p > '9') return NULL;
        while (*p >= '0' && *p <= '9') p++;
    }
    return (p > s) ? p : NULL;
}

static const char *js_array(const char *p)
{
    p = js_ws(p + 1);
    if (*p == ']') return p + 1;
    for (;;) {
        p = js_value(p);
        if (!p) return NULL;
        p = js_ws(p);
        if (*p == ',') { p = js_ws(p + 1); continue; }
        return (*p == ']') ? p + 1 : NULL;
    }
}

static const char *js_object(const char *p)
{
    p = js_ws(p + 1);
    if (*p == '}') return p + 1;
    for (;;) {
        p = js_string(p);
        if (!p) return NULL;
        p = js_ws(p);
        if (*p != ':') return NULL;
        p = js_value(js_ws(p + 1));
        if (!p) return NULL;
        p = js_ws(p);
        if (*p == ',') { p = js_ws(p + 1); continue; }
        return (*p == '}') ? p + 1 : NULL;
    }
}

static const char *js_value(const char *p)
{
    p = js_ws(p);
    switch (*p) {
    case '{': return js_object(p);
    case '[': return js_array(p);
    case '"': return js_string(p);
    case 't': return strncmp(p, "true", 4)  == 0 ? p + 4 : NULL;
    case 'f': return strncmp(p, "false", 5) == 0 ? p + 5 : NULL;
    case 'n': return strncmp(p, "null", 4)  == 0 ? p + 4 : NULL;
    default:  return js_number(p);
    }
}

static int json_is_valid(const char *text)
{
    const char *end = js_value(text);
    return end && *js_ws(end) == '\0';
}

/* ------------------------------------------------------------------ */
/* 1. the full artifact set                                            */
/* ------------------------------------------------------------------ */

static void test_layout_and_manifest(void)
{
    assert(run("rm -rf " TMPROOT));

    char *argv[] = { "bw_run", "--window-bytes", "262144",
                     "--note", "quote\"and\\slash", NULL };

    plat_report_t *r = plat_report_open(TMPROOT, "unit_demo");
    assert(r);
    plat_report_set_argv(r, 5, argv);
    plat_report_kv(r, "page_size", "%s", "2M");
    plat_report_kv(r, "hint", "%s-%d", "shared", 3);
    plat_report_kv_int(r, "lines", 64);
    plat_report_kv_int(r, "neg", -7);
    plat_report_csv_header(r, "corner,median_ns,n");
    plat_report_csv_row(r, "%s,%.1f,%d", "S0.S0_I.S0_R", 117.0, 64);
    plat_report_csv_row(r, "%s,%.1f,%d", "S0.S0_E.S0_R", 47.5, 64);
    plat_report_say(r, "median = %.0f ns\n", 117.0);
    FILE *raw = plat_report_raw(r, "samples.csv");
    assert(raw);
    fprintf(raw, "tick\n42\n");
    assert(plat_report_close(r) == 0);

    /* --- files land at the contracted paths --- */
    assert(file_exists(TMPROOT "/manifest.json"));
    assert(file_exists(TMPROOT "/result.csv"));
    assert(file_exists(TMPROOT "/report.txt"));
    assert(file_exists(TMPROOT "/raw/samples.csv"));

    /* --- result.csv: header first, then the rows in issue order --- */
    assert(file_equals(TMPROOT "/result.csv",
                       "corner,median_ns,n\n"
                       "S0.S0_I.S0_R,117.0,64\n"
                       "S0.S0_E.S0_R,47.5,64\n"));

    /* --- report.txt mirrors say() exactly, no prefix, no extra newline --- */
    assert(file_equals(TMPROOT "/report.txt", "median = 117 ns\n"));

    /* --- raw file content --- */
    assert(file_equals(TMPROOT "/raw/samples.csv", "tick\n42\n"));

    /* --- the manifest parses as JSON (not a grep) --- */
    const char *man = slurp(TMPROOT "/manifest.json");
    assert(man);
    assert(json_is_valid(man));
    if (have_python3())
        assert(run("python3 -m json.tool " TMPROOT "/manifest.json >/dev/null"));

    /* --- kv is QUOTED, kv_int is BARE: the distinction downstream needs --- */
    assert(file_contains(TMPROOT "/manifest.json", "\"page_size\": \"2M\""));
    assert(file_contains(TMPROOT "/manifest.json", "\"hint\": \"shared-3\""));
    assert(file_contains(TMPROOT "/manifest.json", "\"lines\": 64"));
    assert(file_contains(TMPROOT "/manifest.json", "\"neg\": -7"));
    assert(!file_contains(TMPROOT "/manifest.json", "\"lines\": \"64\""));

    /* --- auto fields are all present and non-empty --- */
    assert(file_contains(TMPROOT "/manifest.json", "\"exp\": \"unit_demo\""));
    assert(file_contains(TMPROOT "/manifest.json", "\"date\": \"20"));
    assert(file_contains(TMPROOT "/manifest.json", "\"hostname\": \""));
    assert(file_contains(TMPROOT "/manifest.json", "\"kernel\": \""));
    assert(file_contains(TMPROOT "/manifest.json", "\"git_sha\": \""));

    /* --- argv came through as an array, with JSON escaping applied --- */
    assert(file_contains(TMPROOT "/manifest.json", "\"argv\": ["));
    assert(file_contains(TMPROOT "/manifest.json", "\"bw_run\""));
    assert(file_contains(TMPROOT "/manifest.json", "\"--window-bytes\""));
    assert(file_contains(TMPROOT "/manifest.json", "\"262144\""));
    assert(file_contains(TMPROOT "/manifest.json", "\\\"and\\\\slash"));

    /* --- python reads the types back the way the sweepers will --- */
    /* The checker is written to a FILE, not passed as `python3 -c "..."`.
     * A one-liner would have to survive three escaping layers (C literal ->
     * /bin/sh double quotes -> python literal) just to express one backslash,
     * which is unreadable and was in fact wrong on the first attempt. The
     * manifest deliberately contains a value with both a quote and a
     * backslash, so this test only has value if the escaping is trustworthy. */
    if (have_python3()) {
        FILE *py = fopen(TMPROOT "/check.py", "w");
        assert(py);
        fputs("import json\n"
              "d = json.load(open('" TMPROOT "/manifest.json'))\n"
              "assert d['lines'] == 64 and isinstance(d['lines'], int)\n"
              "assert d['neg'] == -7\n"
              "assert d['page_size'] == '2M' and isinstance(d['page_size'], str)\n"
              "assert d['exp'] == 'unit_demo'\n"
              "assert d['git_sha'] and d['hostname'] and d['kernel'] and d['date']\n"
              "expect = ['bw_run', '--window-bytes', '262144', '--note',\n"
              "          'quote' + chr(34) + 'and' + chr(92) + 'slash']\n"
              "assert d['argv'] == expect, (d['argv'], expect)\n",
              py);
        fclose(py);
        assert(run("python3 " TMPROOT "/check.py"));
    }

    printf("  ok layout, manifest json, kv vs kv_int, csv, say, raw\n");
}

/* ------------------------------------------------------------------ */
/* 2. argv is always present, even when never set                      */
/* ------------------------------------------------------------------ */

static void test_argv_absent_is_empty_array(void)
{
    assert(run("rm -rf " TMPROOT "_noargv"));

    plat_report_t *r = plat_report_open(TMPROOT "_noargv", "no_argv");
    assert(r);
    assert(plat_report_close(r) == 0);

    const char *man = slurp(TMPROOT "_noargv/manifest.json");
    assert(man);
    assert(json_is_valid(man));
    assert(strstr(man, "\"argv\": []") != NULL);
    if (have_python3())
        assert(run("python3 -c \"import json;"
                   "d=json.load(open('" TMPROOT "_noargv/manifest.json'));"
                   "assert d['argv']==[]\""));

    /* An empty run still produces the whole artifact set, so a reader never
     * needs missing-file handling either. */
    assert(file_exists(TMPROOT "_noargv/result.csv"));
    assert(file_exists(TMPROOT "_noargv/report.txt"));
    assert(dir_entry_count(TMPROOT "_noargv/raw") == 0);

    printf("  ok argv defaults to []\n");
}

/* ------------------------------------------------------------------ */
/* 3. csv / raw edge cases                                             */
/* ------------------------------------------------------------------ */

static void test_csv_and_raw_edges(void)
{
    assert(run("rm -rf " TMPROOT "_edge"));

    plat_report_t *r = plat_report_open(TMPROOT "_edge", "edges");
    assert(r);

    /* A header supplied WITH a newline must not produce a blank line, and a
     * second header must not land in the middle of the rows. */
    plat_report_csv_header(r, "a,b\n");
    plat_report_csv_header(r, "SHOULD,NOT,APPEAR");
    plat_report_csv_row(r, "1,2");
    plat_report_csv_row(r, "3,4\n");

    /* Same raw name twice = same stream, appended, not truncated. */
    FILE *f1 = plat_report_raw(r, "d.txt");
    FILE *f2 = plat_report_raw(r, "d.txt");
    assert(f1 && f1 == f2);
    fputs("one\n", f1);
    fputs("two\n", f2);

    /* raw/ is flat: a path-escaping name is refused. */
    assert(plat_report_raw(r, "../escape.txt") == NULL);
    assert(plat_report_raw(r, "sub/dir.txt") == NULL);
    assert(plat_report_raw(r, "") == NULL);
    assert(!file_exists(TMPROOT "_edge/escape.txt"));

    /* raw_data/ is the SECOND subdirectory, and the same name in the two of
     * them must be two different streams. Keying the open-stream table on the
     * bare name would hand this caller f1 back and interleave two artifacts
     * into one file with nothing failing -- so this case is the one that
     * pins the split, not the directory listing. */
    FILE *g1 = plat_report_raw_data(r, "d.txt");
    assert(g1 && g1 != f1);
    assert(g1 == plat_report_raw_data(r, "d.txt"));   /* reopen, not truncate */
    fputs("bulk\n", g1);
    assert(plat_report_raw_data(r, "../escape.txt") == NULL);
    assert(plat_report_raw_data(r, "sub/dir.txt") == NULL);

    /* A key written twice is replaced, not duplicated. */
    plat_report_kv(r, "mode", "%s", "first");
    plat_report_kv(r, "mode", "%s", "second");
    assert(plat_report_close(r) == 0);

    assert(file_equals(TMPROOT "_edge/result.csv", "a,b\n1,2\n3,4\n"));
    assert(file_equals(TMPROOT "_edge/raw/d.txt", "one\ntwo\n"));
    assert(file_equals(TMPROOT "_edge/raw_data/d.txt", "bulk\n"));

    const char *man = slurp(TMPROOT "_edge/manifest.json");
    assert(man);
    assert(json_is_valid(man));
    assert(strstr(man, "\"second\"") != NULL);
    assert(strstr(man, "\"first\"") == NULL);

    printf("  ok csv header/row newline handling, raw reopen, key replace\n");
}

/* ------------------------------------------------------------------ */
/* 4. out_dir == NULL writes nothing anywhere                          */
/* ------------------------------------------------------------------ */

static void test_null_out_dir_creates_nothing(void)
{
    char cwd[PATH_MAX];
    assert(getcwd(cwd, sizeof cwd) != NULL);

    assert(run("rm -rf " TMPROOT "_null && mkdir -p " TMPROOT "_null"));
    assert(chdir(TMPROOT "_null") == 0);

    plat_report_t *r = plat_report_open(NULL, "unit_demo");
    assert(r);
    plat_report_kv(r, "page_size", "%s", "2M");
    plat_report_kv_int(r, "lines", 64);
    plat_report_csv_header(r, "a,b");
    plat_report_csv_row(r, "1,2");
    assert(plat_report_raw(r, "samples.csv") == NULL);
    assert(plat_report_close(r) == 0);

    /* Nothing may appear in the working directory: with no out_dir there is
     * no path to write to, and a relative-path bug would show up right here. */
    assert(dir_entry_count(".") == 0);

    assert(chdir(cwd) == 0);
    printf("  ok out_dir NULL creates nothing\n");
}

/* ------------------------------------------------------------------ */
/* 5. say() reaches stdout verbatim (the additive contract)            */
/* ------------------------------------------------------------------ */

static void test_say_reaches_stdout(void)
{
    const char *cap = TMPROOT "_stdout.txt";
    assert(run("rm -f " TMPROOT "_stdout.txt"));

    /* Drain our own buffered output BEFORE forking: fork duplicates the
     * stdio buffer, and the child's freopen() would flush that copy to the
     * old fd 1 — printing the parent's earlier lines a second time. */
    fflush(stdout);

    /* Redirect in a forked child so the parent's own stdout is untouched. */
    pid_t pid = fork();
    assert(pid >= 0);
    if (pid == 0) {
        if (!freopen(cap, "w", stdout)) _exit(2);
        plat_report_t *r = plat_report_open(NULL, "stdout_only");
        plat_report_say(r, "median = %.0f ns\n", 117.0);
        plat_report_say(r, "no trailing newline here");
        plat_report_say(NULL, "MUST NOT APPEAR\n");   /* NULL handle: no-op */
        plat_report_close(r);
        fflush(stdout);
        _exit(0);
    }
    int st = 0;
    assert(waitpid(pid, &st, 0) == pid);
    assert(WIFEXITED(st) && WEXITSTATUS(st) == 0);

    /* Verbatim: no prefix, no added newline, nothing from the NULL handle. */
    assert(file_equals(cap, "median = 117 ns\nno trailing newline here"));

    printf("  ok say() reaches stdout verbatim\n");
}

/* ------------------------------------------------------------------ */
/* 6. a NULL handle is inert everywhere                                */
/* ------------------------------------------------------------------ */

static void test_null_handle(void)
{
    char *argv[] = { "prog", NULL };

    plat_report_set_argv(NULL, 1, argv);
    plat_report_kv(NULL, "k", "%s", "v");
    plat_report_kv_int(NULL, "k", 1);
    plat_report_csv_header(NULL, "a,b");
    plat_report_csv_row(NULL, "%d", 1);
    assert(plat_report_raw(NULL, "x") == NULL);
    assert(plat_report_close(NULL) == 0);

    printf("  ok NULL handle is a safe no-op\n");
}

/* ------------------------------------------------------------------ */
/* 7. mkdir -p creates the whole path                                  */
/* ------------------------------------------------------------------ */

static void test_mkdir_p_nested(void)
{
    assert(run("rm -rf " TMPROOT "_deep"));

    plat_report_t *r = plat_report_open(TMPROOT "_deep/a/b/c", "deep");
    assert(r);
    plat_report_say(r, "hi\n");
    assert(plat_report_close(r) == 0);

    assert(file_exists(TMPROOT "_deep/a/b/c/manifest.json"));
    assert(file_exists(TMPROOT "_deep/a/b/c/raw"));
    assert(file_equals(TMPROOT "_deep/a/b/c/report.txt", "hi\n"));

    /* Re-opening an existing directory is fine (mkdir -p, not mkdir). */
    plat_report_t *r2 = plat_report_open(TMPROOT "_deep/a/b/c", "deep");
    assert(r2);
    assert(plat_report_close(r2) == 0);

    printf("  ok mkdir -p nested output dir\n");
}

int main(void)
{
    test_layout_and_manifest();
    test_argv_absent_is_empty_array();
    test_csv_and_raw_edges();
    test_null_out_dir_creates_nothing();
    test_say_reaches_stdout();
    test_null_handle();
    test_mkdir_p_nested();
    printf("plat_report_test: ALL PASS\n");
    return 0;
}
