/**
 * File: tests/unit/plat_cli_test.c
 * Author: Peichen Guo
 * Description:
 *   Pure unit test (no hardware, no root) for the declarative option table in
 *   include/platform/plat_cli.h.
 *
 *   The cases here pin the property the module exists for: an input that does
 *   not match the table must FAIL, not be silently ignored. Every historical
 *   argv chain in this repo dropped a typo'd option and ran with the default,
 *   and every one of them used atoi(), which turns '--node abc' into node 0.
 *   Node 0 is the remote socket on this host, i.e. a real corner — so that bug
 *   yields a plausible wrong number rather than a crash. The negative cases
 *   below (unknown option, missing value, non-numeric, out-of-range) are
 *   therefore the load-bearing ones, and they also assert that the error
 *   message names the offending option, since an unnamed error is nearly as
 *   hard to debug as no error.
 *
 *   Build/run: gcc ... tests/unit/plat_cli_test.c src/platform/plat_cli.c
 *              && ./plat_cli_test   -> prints "plat_cli_test: ALL PASS"
 */

/* A -DNDEBUG in some other build profile would silently turn every assert()
 * below into a no-op and make this test pass without checking anything. */
#undef NDEBUG

#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "platform/plat_cli.h"

/* ------------------------------------------------------------------ */
/* helpers                                                              */
/* ------------------------------------------------------------------ */

/* Destinations for the shared table. Reset before each case that cares. */
static int         g_node;
static long long   g_iters;
static double      g_frac;
static const char *g_mode;
static int         g_dry;

static void reset_dst(void)
{
    g_node  = -1;
    g_iters = 0;
    g_frac  = 0.0;
    g_mode  = NULL;
    g_dry   = 0;
}

/* Matches the table shape the refactor plan's tools will write, including the
 * `{ 0 }` terminator. */
static const plat_opt_t g_opts[] = {
    { "node",  PLAT_OPT_INT,  &g_node,  "numa node" },
    { "iters", PLAT_OPT_U64,  &g_iters, "iterations" },
    { "frac",  PLAT_OPT_DBL,  &g_frac,  "fraction" },
    { "mode",  PLAT_OPT_STR,  &g_mode,  "mode name" },
    { "dry",   PLAT_OPT_FLAG, &g_dry,   "dry run" },
    { 0 }
};

/* Run a parse with stderr captured, so the expected diagnostics do not spray
 * over the test output AND so we can assert on their content. Returns the
 * parse result; the captured text is copied into @buf. */
static int parse_capture_stderr(int argc, char **argv, const plat_opt_t *opts,
                                char *buf, size_t buflen)
{
    int   saved, rc;
    FILE *tmp;
    long  n;

    buf[0] = '\0';

    tmp = tmpfile();
    assert(tmp);

    fflush(stderr);
    saved = dup(STDERR_FILENO);
    assert(saved >= 0);
    assert(dup2(fileno(tmp), STDERR_FILENO) >= 0);

    rc = plat_cli_parse(argc, argv, opts, "prog", "desc");

    fflush(stderr);
    assert(dup2(saved, STDERR_FILENO) >= 0);
    close(saved);

    fflush(tmp);
    n = ftell(tmp);
    assert(n >= 0);
    if ((size_t)n > buflen - 1)
        n = (long)(buflen - 1);
    rewind(tmp);
    n = (long)fread(buf, 1, (size_t)n, tmp);
    buf[n] = '\0';
    fclose(tmp);
    return rc;
}

/* Render usage into a heap string via open_memstream (glibc/_GNU_SOURCE). */
static char *usage_string(const plat_opt_t *opts)
{
    char  *buf = NULL;
    size_t len = 0;
    FILE  *ms  = open_memstream(&buf, &len);
    assert(ms);
    plat_cli_usage(opts, "prog", "desc", ms);
    fclose(ms);
    assert(buf);
    return buf;
}

/* ------------------------------------------------------------------ */
/* 1. all five kinds parse                                              */
/* ------------------------------------------------------------------ */
static void test_all_kinds(void)
{
    char *argv[] = { "prog", "--node", "1", "--iters", "4096",
                     "--frac", "0.25", "--mode", "two_core", "--dry", NULL };

    reset_dst();
    assert(plat_cli_parse(10, argv, g_opts, "prog", "desc") == 0);
    assert(g_node == 1);
    assert(g_iters == 4096);
    assert(g_frac == 0.25);          /* 0.25 is exact in binary floating point */
    assert(g_dry == 1);
    assert(g_mode && strcmp(g_mode, "two_core") == 0);

    /* STR borrows the argv pointer; it must not be a copy. A copy would raise
     * an ownership/lifetime question this module deliberately does not have. */
    assert(g_mode == argv[8]);
    printf("  ok all five kinds parse\n");
}

/* ------------------------------------------------------------------ */
/* 2. defaults survive when the option is absent                        */
/* ------------------------------------------------------------------ */
static void test_absent_untouched(void)
{
    char *argv[] = { "prog", "--node", "3", NULL };

    reset_dst();
    g_dry   = 7;   /* deliberately not 0/1: an absent FLAG must not be reset */
    g_iters = 99;
    g_frac  = 1.5;
    g_mode  = "preset";

    assert(plat_cli_parse(3, argv, g_opts, "prog", "desc") == 0);
    assert(g_node == 3);
    assert(g_dry == 7);
    assert(g_iters == 99);
    assert(g_frac == 1.5);
    assert(strcmp(g_mode, "preset") == 0);

    /* Empty command line touches nothing at all. */
    char *only_prog[] = { "prog", NULL };
    assert(plat_cli_parse(1, only_prog, g_opts, "prog", "desc") == 0);
    assert(g_node == 3 && g_dry == 7 && g_iters == 99);
    printf("  ok absent options leave defaults untouched\n");
}

/* ------------------------------------------------------------------ */
/* 3. --help returns 1                                                  */
/* ------------------------------------------------------------------ */
static void test_help(void)
{
    char *argv[] = { "prog", "--help", NULL };
    int   saved, rc;
    FILE *tmp;

    reset_dst();

    /* --help prints to STDOUT (it is requested output, not an error). Capture
     * it so the test output stays clean, and check it really went to stdout. */
    tmp = tmpfile();
    assert(tmp);
    fflush(stdout);
    saved = dup(STDOUT_FILENO);
    assert(saved >= 0);
    assert(dup2(fileno(tmp), STDOUT_FILENO) >= 0);

    rc = plat_cli_parse(2, argv, g_opts, "prog", "desc");

    fflush(stdout);
    assert(dup2(saved, STDOUT_FILENO) >= 0);
    close(saved);

    assert(rc == 1);
    assert(ftell(tmp) > 0);          /* something was printed to stdout */
    fclose(tmp);
    printf("  ok --help returns 1 and prints to stdout\n");
}

/* ------------------------------------------------------------------ */
/* 4. unknown option                                                    */
/* ------------------------------------------------------------------ */
static void test_unknown(void)
{
    char *argv[] = { "prog", "--nope", "1", NULL };
    char  err[4096];

    reset_dst();
    assert(parse_capture_stderr(3, argv, g_opts, err, sizeof err) == -1);
    assert(strstr(err, "--nope"));             /* names the offender */
    assert(strstr(err, "usage:"));             /* and prints the usage */
    assert(g_node == -1);                      /* nothing applied */

    /* A short option is "unknown" too: this parser has none, and accepting
     * '-n' would fork the syntax across tools again. */
    char *shortopt[] = { "prog", "-n", "1", NULL };
    assert(parse_capture_stderr(3, shortopt, g_opts, err, sizeof err) == -1);
    assert(strstr(err, "-n"));

    /* '--name=value' is not accepted; it must fail loudly, not half-parse. */
    char *eqform[] = { "prog", "--node=1", NULL };
    assert(parse_capture_stderr(2, eqform, g_opts, err, sizeof err) == -1);
    assert(g_node == -1);

    /* A bare positional argument is an error, since there is no way to hand
     * one back to the caller. */
    char *positional[] = { "prog", "somefile", NULL };
    assert(parse_capture_stderr(2, positional, g_opts, err, sizeof err) == -1);
    assert(strstr(err, "somefile"));
    printf("  ok unknown option / short option / '=' form / positional\n");
}

/* ------------------------------------------------------------------ */
/* 5. missing value                                                     */
/* ------------------------------------------------------------------ */
static void test_missing_value(void)
{
    char *argv[] = { "prog", "--node", NULL };
    char  err[4096];

    reset_dst();
    assert(parse_capture_stderr(2, argv, g_opts, err, sizeof err) == -1);
    assert(strstr(err, "--node"));
    assert(g_node == -1);

    /* Same for every value-taking kind, not just INT. */
    char *s[] = { "prog", "--mode", NULL };
    assert(parse_capture_stderr(2, s, g_opts, err, sizeof err) == -1);
    assert(g_mode == NULL);

    char *d[] = { "prog", "--frac", NULL };
    assert(parse_capture_stderr(2, d, g_opts, err, sizeof err) == -1);

    /* The value-less option in the MIDDLE is a different shape: '--node' is
     * followed by '--dry', which the old strcmp chains would have swallowed
     * as node's value. Here it is consumed as a value and rejected as
     * non-numeric — either way it must not silently succeed. */
    char *mid[] = { "prog", "--node", "--dry", NULL };
    assert(parse_capture_stderr(3, mid, g_opts, err, sizeof err) == -1);
    assert(g_node == -1 && g_dry == 0);
    printf("  ok missing value\n");
}

/* ------------------------------------------------------------------ */
/* 6. numeric validation — the atoi() replacement                       */
/* ------------------------------------------------------------------ */
static void test_numeric_errors(void)
{
    char err[4096];

    /* The headline case: atoi("abc") == 0 == NUMA node 0 == the remote
     * socket. It must be an error. */
    reset_dst();
    char *abc[] = { "prog", "--node", "abc", NULL };
    assert(parse_capture_stderr(3, abc, g_opts, err, sizeof err) == -1);
    assert(strstr(err, "--node"));
    assert(strstr(err, "abc"));
    assert(g_node == -1);

    /* Trailing garbage must not be truncated to a valid-looking prefix. */
    reset_dst();
    char *trail[] = { "prog", "--node", "1x", NULL };
    assert(parse_capture_stderr(3, trail, g_opts, err, sizeof err) == -1);
    assert(g_node == -1);

    reset_dst();
    char *unit[] = { "prog", "--iters", "4096K", NULL };
    assert(parse_capture_stderr(3, unit, g_opts, err, sizeof err) == -1);
    assert(g_iters == 0);

    /* Empty value. */
    reset_dst();
    char *empty[] = { "prog", "--node", "", NULL };
    assert(parse_capture_stderr(3, empty, g_opts, err, sizeof err) == -1);
    assert(g_node == -1);

    /* Out of int range: a long long that does not fit must be rejected, not
     * wrapped. */
    reset_dst();
    char *big[] = { "prog", "--node", "4294967296", NULL };
    assert(parse_capture_stderr(3, big, g_opts, err, sizeof err) == -1);
    assert(g_node == -1);

    /* Out of long long range entirely (ERANGE). */
    reset_dst();
    char *huge[] = { "prog", "--iters", "99999999999999999999999", NULL };
    assert(parse_capture_stderr(3, huge, g_opts, err, sizeof err) == -1);
    assert(g_iters == 0);

    /* U64 is a count/size: a negative is a bug, not a wide signed value. */
    reset_dst();
    char *neg[] = { "prog", "--iters", "-1", NULL };
    assert(parse_capture_stderr(3, neg, g_opts, err, sizeof err) == -1);
    assert(g_iters == 0);

    /* Doubles: non-numeric, and the non-finite literals strtod accepts. */
    reset_dst();
    char *badf[] = { "prog", "--frac", "half", NULL };
    assert(parse_capture_stderr(3, badf, g_opts, err, sizeof err) == -1);
    assert(g_frac == 0.0);

    reset_dst();
    char *nanf[] = { "prog", "--frac", "nan", NULL };
    assert(parse_capture_stderr(3, nanf, g_opts, err, sizeof err) == -1);
    assert(g_frac == 0.0);

    reset_dst();
    char *inff[] = { "prog", "--frac", "inf", NULL };
    assert(parse_capture_stderr(3, inff, g_opts, err, sizeof err) == -1);
    assert(g_frac == 0.0);
    printf("  ok numeric validation rejects what atoi() would have eaten\n");
}

/* ------------------------------------------------------------------ */
/* 7. numeric forms that MUST work                                      */
/* ------------------------------------------------------------------ */
static void test_numeric_accepts(void)
{
    /* Hex: umasks and physical addresses are written in hex throughout this
     * repo, so base 0 is required, not a nicety. */
    reset_dst();
    char *hex[] = { "prog", "--iters", "0x1000", "--node", "-1", NULL };
    assert(plat_cli_parse(5, hex, g_opts, "prog", "desc") == 0);
    assert(g_iters == 4096);
    assert(g_node == -1);            /* INT does accept a negative */

    /* Negative and exponent-form doubles. */
    reset_dst();
    char *dbl[] = { "prog", "--frac", "-1.5e-3", NULL };
    assert(plat_cli_parse(3, dbl, g_opts, "prog", "desc") == 0);
    assert(g_frac > -1.5001e-3 && g_frac < -1.4999e-3);

    /* Zero is a legitimate value for every numeric kind, and is exactly what
     * the atoi() failure mode also produced — so it has to be reachable. */
    reset_dst();
    char *zero[] = { "prog", "--node", "0", "--iters", "0", "--frac", "0", NULL };
    assert(plat_cli_parse(7, zero, g_opts, "prog", "desc") == 0);
    assert(g_node == 0 && g_iters == 0 && g_frac == 0.0);

    /* A repeated option keeps the last value (defaults-then-override). */
    reset_dst();
    char *dup2v[] = { "prog", "--node", "1", "--node", "2", NULL };
    assert(plat_cli_parse(5, dup2v, g_opts, "prog", "desc") == 0);
    assert(g_node == 2);

    /* A value that looks like an option is still a value for STR. */
    reset_dst();
    char *dashy[] = { "prog", "--mode", "--weird", NULL };
    assert(plat_cli_parse(3, dashy, g_opts, "prog", "desc") == 0);
    assert(g_mode && strcmp(g_mode, "--weird") == 0);
    printf("  ok hex / negative / exponent / zero / repeat / dashy string\n");
}

/* ------------------------------------------------------------------ */
/* 8. usage lists every option                                          */
/* ------------------------------------------------------------------ */
static void test_usage_lists_options(void)
{
    char *u = usage_string(g_opts);
    const plat_opt_t *o;

    assert(strstr(u, "usage:"));
    assert(strstr(u, "prog"));
    assert(strstr(u, "desc"));
    for (o = g_opts; o->name; o++) {
        char want[64];
        snprintf(want, sizeof want, "--%s", o->name);
        assert(strstr(u, want));
        assert(o->help == NULL || strstr(u, o->help));
    }
    assert(strstr(u, "--help"));
    free(u);

    /* An empty / NULL table must still produce usable usage, not crash. */
    static const plat_opt_t none[] = { { 0 } };
    char *u2 = usage_string(none);
    assert(strstr(u2, "usage:") && strstr(u2, "--help"));
    free(u2);

    char *u3 = usage_string(NULL);
    assert(strstr(u3, "usage:"));
    free(u3);
    printf("  ok usage lists every option\n");
}

/* ------------------------------------------------------------------ */
/* 9. the table is const and stays untouched                            */
/* ------------------------------------------------------------------ */
static void test_table_not_modified(void)
{
    plat_opt_t before[sizeof g_opts / sizeof g_opts[0]];
    char      *argv[] = { "prog", "--node", "1", "--dry", NULL };
    char       err[4096];

    memcpy(before, g_opts, sizeof g_opts);

    reset_dst();
    assert(plat_cli_parse(4, argv, g_opts, "prog", "desc") == 0);
    assert(memcmp(before, g_opts, sizeof g_opts) == 0);

    /* The error path must not scribble on it either. */
    char *bad[] = { "prog", "--nope", NULL };
    assert(parse_capture_stderr(2, bad, g_opts, err, sizeof err) == -1);
    assert(memcmp(before, g_opts, sizeof g_opts) == 0);
    printf("  ok opts table is not modified\n");
}

/* ------------------------------------------------------------------ */
/* 10. degenerate inputs and NULL dst                                   */
/* ------------------------------------------------------------------ */
static void test_degenerate(void)
{
    char err[4096];

    /* NULL dst = "accept and discard": useful for an option kept for CLI
     * compatibility after the code behind it went away. */
    static const plat_opt_t nulldst[] = {
        { "gone",  PLAT_OPT_INT,  NULL, "accepted, ignored" },
        { "gonef", PLAT_OPT_FLAG, NULL, "accepted, ignored" },
        { "gones", PLAT_OPT_STR,  NULL, NULL },
        { 0 }
    };
    char *argv[] = { "prog", "--gone", "5", "--gonef", "--gones", "x", NULL };
    assert(plat_cli_parse(6, argv, nulldst, "prog", "desc") == 0);

    /* ...but a bad value for a discarded option is still an error. */
    char *badv[] = { "prog", "--gone", "zzz", NULL };
    assert(parse_capture_stderr(3, badv, nulldst, err, sizeof err) == -1);

    /* NULL table: only --help is recognised. */
    char *h[] = { "prog", "--help", NULL };
    int   saved = dup(STDOUT_FILENO);
    FILE *tmp   = tmpfile();
    assert(saved >= 0 && tmp);
    fflush(stdout);
    assert(dup2(fileno(tmp), STDOUT_FILENO) >= 0);
    int rc = plat_cli_parse(2, h, NULL, "prog", "desc");
    fflush(stdout);
    assert(dup2(saved, STDOUT_FILENO) >= 0);
    close(saved);
    fclose(tmp);
    assert(rc == 1);

    char *any[] = { "prog", "--x", NULL };
    assert(parse_capture_stderr(2, any, NULL, err, sizeof err) == -1);

    /* argc 0 / NULL argv must not walk off anything. */
    assert(plat_cli_parse(0, NULL, g_opts, "prog", "desc") == 0);
    assert(plat_cli_parse(0, (char **)NULL, g_opts, NULL, NULL) == 0);

    /* A NULL prog falls back to argv[0]. */
    char *np[] = { "mytool", "--nope", NULL };
    char  err2[4096];
    int   saved2 = dup(STDERR_FILENO);
    FILE *t2     = tmpfile();
    assert(saved2 >= 0 && t2);
    fflush(stderr);
    assert(dup2(fileno(t2), STDERR_FILENO) >= 0);
    int rc2 = plat_cli_parse(2, np, g_opts, NULL, NULL);
    fflush(stderr);
    assert(dup2(saved2, STDERR_FILENO) >= 0);
    close(saved2);
    rewind(t2);
    size_t n = fread(err2, 1, sizeof err2 - 1, t2);
    err2[n] = '\0';
    fclose(t2);
    assert(rc2 == -1);
    assert(strstr(err2, "mytool"));
    printf("  ok NULL dst / NULL table / argc 0 / NULL prog\n");
}

/* ------------------------------------------------------------------ */
/* 11. a table-defined "help" shadows the built-in                      */
/* ------------------------------------------------------------------ */
static void test_table_help_wins(void)
{
    int own_help = 0;
    const plat_opt_t opts[] = {
        { "help", PLAT_OPT_FLAG, &own_help, "tool prints its own help" },
        { 0 }
    };
    char *argv[] = { "prog", "--help", NULL };

    assert(plat_cli_parse(2, argv, opts, "prog", "desc") == 0);
    assert(own_help == 1);
    printf("  ok table-defined --help wins over the built-in\n");
}

/* ------------------------------------------------------------------ */
/* 12. the stdin FIRE gate                                              */
/* ------------------------------------------------------------------ */
static void test_wait_stdin(void)
{
    FILE *tmp = tmpfile();
    int   saved;

    assert(tmp);
    fputs("go\nrest\n", tmp);
    fflush(tmp);
    rewind(tmp);

    saved = dup(STDIN_FILENO);
    assert(saved >= 0);
    assert(dup2(fileno(tmp), STDIN_FILENO) >= 0);

    plat_cli_wait_stdin();          /* consumes "go\n" and nothing more */
    assert(getchar() == 'r');       /* next line is still there */

    plat_cli_wait_stdin();          /* consumes the rest of "rest\n" */
    assert(getchar() == EOF);
    plat_cli_wait_stdin();          /* at EOF it must return, not spin */

    assert(dup2(saved, STDIN_FILENO) >= 0);
    close(saved);
    fclose(tmp);
    printf("  ok wait_stdin consumes exactly one line, returns at EOF\n");
}

int main(void)
{
    test_all_kinds();
    test_absent_untouched();
    test_help();
    test_unknown();
    test_missing_value();
    test_numeric_errors();
    test_numeric_accepts();
    test_usage_lists_options();
    test_table_not_modified();
    test_degenerate();
    test_table_help_wins();
    test_wait_stdin();              /* last: it rewires fd 0 */

    printf("plat_cli_test: ALL PASS\n");
    return 0;
}
