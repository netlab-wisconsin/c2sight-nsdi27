/**
 * File: src/platform/plat_cli.c
 * Author: Peichen Guo
 * Description:
 *   Implementation of the declarative option table. See platform/plat_cli.h
 *   for the rationale; this file only records the parsing decisions.
 *
 *   The governing rule is LOUD OR NOTHING: every input that is not exactly
 *   what the table describes ends the parse with -1 and a message. The old
 *   hand-rolled `!strcmp(...) && i+1 < argc` chains failed the other way —
 *   they dropped the argument and ran anyway — and a measurement produced
 *   with a silently-defaulted flag is worse than no measurement, because it
 *   looks valid. Nothing here is permissive "for convenience".
 */

#include "platform/plat_cli.h"

#include <errno.h>
#include <float.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* ------------------------------------------------------------------ */
/* value conversion                                                     */
/* ------------------------------------------------------------------ */

/*
 * strtoll with the endptr actually checked. Base 0 so hex (0x3C umasks, raw
 * PAs) is accepted alongside decimal.
 *
 * Rejects: empty string, no digits at all, ANY trailing character, and
 * ERANGE. strtoll's own leading-whitespace skip is left in place — a value
 * that arrives as " 4096" from a shell wrapper is unambiguous — but nothing
 * is allowed after the number, so "4096 " and "4096x" are both errors rather
 * than a silently truncated 4096.
 */
static int str_to_ll(const char *s, long long *out)
{
    char     *end = NULL;
    long long v;

    if (!s || *s == '\0')
        return -1;

    errno = 0;
    v = strtoll(s, &end, 0);
    if (end == s || *end != '\0')
        return -1;
    if (errno == ERANGE)
        return -1;

    *out = v;
    return 0;
}

/*
 * strtod with the same endptr discipline, plus a finiteness check.
 *
 * "nan" and "inf" are valid strtod input and would otherwise flow into a
 * measurement as a value that poisons every later arithmetic step without
 * ever raising an error. Both are rejected here. The test is written without
 * math.h (v != v for NaN, |v| > DBL_MAX for infinity) so this module does not
 * drag a -lm requirement into every tool that links it.
 *
 * ERANGE is deliberately NOT treated as fatal: strtod also sets it on
 * underflow, where the returned denormal/zero is a legitimate answer. The
 * overflow half of ERANGE is caught by the DBL_MAX comparison instead.
 */
static int str_to_dbl(const char *s, double *out)
{
    char  *end = NULL;
    double v;

    if (!s || *s == '\0')
        return -1;

    errno = 0;
    v = strtod(s, &end);
    if (end == s || *end != '\0')
        return -1;
    if (v != v)                      /* NaN */
        return -1;
    if (v > DBL_MAX || v < -DBL_MAX) /* +/-inf */
        return -1;

    *out = v;
    return 0;
}

/* ------------------------------------------------------------------ */
/* table walking                                                        */
/* ------------------------------------------------------------------ */

static const plat_opt_t *find_opt(const plat_opt_t *opts, const char *name)
{
    const plat_opt_t *o;

    for (o = opts; o && o->name; o++)
        if (strcmp(o->name, name) == 0)
            return o;
    return NULL;
}

/* The value placeholder shown in usage. Doubles as the human-readable type
 * name in error messages, so the two never drift apart. */
static const char *kind_arg(plat_opt_kind_t k)
{
    switch (k) {
    case PLAT_OPT_INT:  return " <int>";
    case PLAT_OPT_U64:  return " <u64>";
    case PLAT_OPT_DBL:  return " <float>";
    case PLAT_OPT_STR:  return " <str>";
    case PLAT_OPT_FLAG: return "";
    }
    return "";
}

static const char *kind_expect(plat_opt_kind_t k)
{
    switch (k) {
    case PLAT_OPT_INT:  return "an integer";
    case PLAT_OPT_U64:  return "a non-negative integer";
    case PLAT_OPT_DBL:  return "a finite number";
    case PLAT_OPT_STR:  return "a string";
    case PLAT_OPT_FLAG: return "no value";
    }
    return "a value";
}

void plat_cli_usage(const plat_opt_t *opts, const char *prog,
                    const char *desc, FILE *out)
{
    const plat_opt_t *o;
    size_t            w = sizeof("--help") - 1;

    if (!out)
        out = stdout;
    if (!prog)
        prog = "(prog)";

    fprintf(out, "usage: %s [options]\n", prog);
    if (desc && *desc)
        fprintf(out, "\n%s\n", desc);
    fprintf(out, "\noptions:\n");

    /* One pass to size the left column so the help text lines up. Capped so
     * one pathologically long option name cannot push every other help string
     * off an 80-column terminal. */
    for (o = opts; o && o->name; o++) {
        size_t n = 2u + strlen(o->name) + strlen(kind_arg(o->kind));
        if (n > w)
            w = n;
    }
    if (w > 34u)
        w = 34u;

    for (o = opts; o && o->name; o++) {
        char lhs[160];
        snprintf(lhs, sizeof lhs, "--%s%s", o->name, kind_arg(o->kind));
        if (o->help && *o->help)
            fprintf(out, "  %-*s  %s\n", (int)w, lhs, o->help);
        else
            fprintf(out, "  %s\n", lhs);
    }

    /* Only advertise the built-in --help if the table has not claimed it;
     * a table entry named "help" shadows the built-in handling. */
    if (!find_opt(opts, "help"))
        fprintf(out, "  %-*s  %s\n", (int)w, "--help",
                "print this message and exit");
}

/* ------------------------------------------------------------------ */
/* parse                                                                */
/* ------------------------------------------------------------------ */

static int fail(const plat_opt_t *opts, const char *prog, const char *desc)
{
    plat_cli_usage(opts, prog, desc, stderr);
    return -1;
}

int plat_cli_parse(int argc, char **argv, const plat_opt_t *opts,
                   const char *prog, const char *desc)
{
    int i;

    if (!prog)
        prog = (argc > 0 && argv && argv[0]) ? argv[0] : "(prog)";

    for (i = 1; i < argc && argv; i++) {
        const char       *arg = argv[i];
        const char       *name;
        const char       *val;
        const plat_opt_t *o;
        long long         llv;
        double            dv;

        /* argv[argc] is NULL by C99 5.1.2.2.1; stop early if a caller passed
         * an argc larger than the real vector rather than walking off it. */
        if (!arg)
            break;

        if (arg[0] != '-' || arg[1] != '-' || arg[2] == '\0') {
            fprintf(stderr,
                    "%s: unexpected argument '%s'; options are long form only "
                    "(--name [value]), and there are no positional arguments\n",
                    prog, arg);
            return fail(opts, prog, desc);
        }

        name = arg + 2;
        o    = find_opt(opts, name);

        if (!o) {
            if (strcmp(name, "help") == 0) {
                plat_cli_usage(opts, prog, desc, stdout);
                return 1;
            }
            fprintf(stderr, "%s: unknown option '--%s'\n", prog, name);
            return fail(opts, prog, desc);
        }

        if (o->kind == PLAT_OPT_FLAG) {
            if (o->dst)
                *(int *)o->dst = 1;
            continue;
        }

        /* Value-taking option. The i+1 < argc test is the one the old strcmp
         * chains folded into their && condition, which turned a missing value
         * into a silent skip; here it is a hard error. */
        if (i + 1 >= argc || argv[i + 1] == NULL) {
            fprintf(stderr, "%s: option '--%s' requires %s, but it is the "
                            "last argument\n",
                    prog, name, kind_expect(o->kind));
            return fail(opts, prog, desc);
        }
        val = argv[++i];

        switch (o->kind) {
        case PLAT_OPT_INT:
            if (str_to_ll(val, &llv) != 0) {
                fprintf(stderr, "%s: option '--%s' expects %s, got '%s'\n",
                        prog, name, kind_expect(o->kind), val);
                return fail(opts, prog, desc);
            }
            if (llv < INT_MIN || llv > INT_MAX) {
                fprintf(stderr, "%s: option '--%s' value '%s' does not fit "
                                "in an int\n", prog, name, val);
                return fail(opts, prog, desc);
            }
            if (o->dst)
                *(int *)o->dst = (int)llv;
            break;

        case PLAT_OPT_U64:
            if (str_to_ll(val, &llv) != 0 || llv < 0) {
                fprintf(stderr, "%s: option '--%s' expects %s, got '%s'\n",
                        prog, name, kind_expect(o->kind), val);
                return fail(opts, prog, desc);
            }
            if (o->dst)
                *(long long *)o->dst = llv;
            break;

        case PLAT_OPT_DBL:
            if (str_to_dbl(val, &dv) != 0) {
                fprintf(stderr, "%s: option '--%s' expects %s, got '%s'\n",
                        prog, name, kind_expect(o->kind), val);
                return fail(opts, prog, desc);
            }
            if (o->dst)
                *(double *)o->dst = dv;
            break;

        case PLAT_OPT_STR:
            /* Borrowed from argv — no copy, so no ownership question and no
             * allocation failure path in option parsing. */
            if (o->dst)
                *(const char **)o->dst = val;
            break;

        case PLAT_OPT_FLAG:
            break; /* handled above; listed so -Wswitch stays useful */
        }
    }

    return 0;
}

/* ------------------------------------------------------------------ */
/* stdin FIRE gate                                                      */
/* ------------------------------------------------------------------ */

void plat_cli_wait_stdin(void)
{
    int c;

    while ((c = getchar()) != EOF && c != '\n')
        ;
}
