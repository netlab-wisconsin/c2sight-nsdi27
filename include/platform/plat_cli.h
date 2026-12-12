/**
 * File: include/platform/plat_cli.h
 * Author: Peichen Guo
 * Description:
 *   A declarative option table, so a tool DESCRIBES its command line instead
 *   of hand-rolling a parse loop.
 *
 *   Why this exists: ~38 tools in this repo each open-code their own argv
 *   walk — about half with getopt_long, the rest with a strcmp chain. Three
 *   concrete costs came out of that:
 *
 *     1. Inconsistent error handling. Most of the strcmp chains are written
 *        `!strcmp(argv[i], "--node") && i+1 < argc`, so a typo'd or
 *        value-less option falls through the chain and is SILENTLY IGNORED.
 *        The tool then runs with the default and reports a clean-looking
 *        number for the wrong configuration.
 *     2. atoi(). Every one of those chains converts with atoi/atol, which
 *        maps un-parseable text to 0 with no error. `--node abc` becoming
 *        node 0 is exactly the failure that produces a plausible but wrong
 *        measurement — and NUMA node 0 is the remote socket here, which is a
 *        real corner, so the result does not even look impossible.
 *     3. No tool can enumerate its own options. That is what blocks writing
 *        the resolved option values into a run manifest, which the evidence
 *        standard (doc/project_goals.md §7) requires of every claim.
 *
 *   The table fixes all three: parsing is one implementation with one error
 *   policy, every conversion is checked, and the table is walkable at runtime
 *   so plat_report can dump the resolved values next to the results.
 *
 *   Accepted syntax is deliberately tiny:
 *
 *       --name value     INT / U64 / DBL / STR
 *       --name           FLAG (sets the int at dst to 1)
 *       --help           prints usage to stdout, parse returns 1
 *
 *   No short options (no tool in this repo uses one), no `--name=value`, no
 *   positional arguments, no option clustering. Anything else is an error
 *   with a message naming the offending token, never a silent skip.
 */

#ifndef __PLAT_CLI_H__
#define __PLAT_CLI_H__

#include <stdio.h>

/* The C type behind each kind is fixed — see plat_opt_t::dst below. The kind
 * is also the type tag a manifest writer needs to format the value back out,
 * which is why STR is distinct from FLAG even though both are "no number". */
typedef enum {
    PLAT_OPT_INT,     /* int       */
    PLAT_OPT_U64,     /* long long */
    PLAT_OPT_DBL,     /* double    */
    PLAT_OPT_STR,     /* const char *  (borrowed from argv, not copied) */
    PLAT_OPT_FLAG     /* int, set to 1 when the bare option is present */
} plat_opt_kind_t;

typedef struct {
    const char     *name;   /* long name, no leading "--"; NULL terminates */
    plat_opt_kind_t kind;
    void           *dst;    /* int* / long long* / double* / const char** / int* */
    const char     *help;   /* one line, shown by plat_cli_usage; may be NULL */
} plat_opt_t;

/*
 * Parse @argv against @opts. argv[0] is skipped as the program name.
 *
 * Returns:
 *    0  every argument consumed, all destinations written
 *    1  --help was seen; usage has been printed to stdout, nothing else
 *       is guaranteed about the destinations (options before --help are
 *       still applied). Callers should exit(0).
 *   -1  parse error; a message naming the offending option plus the full
 *       usage have been printed to stderr. Callers should exit(1).
 *
 * Semantics worth knowing:
 *   - Destinations are written in argv order, so a repeated option keeps the
 *     LAST value. Options not present on the command line are never touched,
 *     which is how defaults survive: initialise the variable, then parse.
 *   - STR stores the argv pointer itself. No allocation, no copy — valid for
 *     as long as argv is, i.e. the whole run. Do not free it.
 *   - Numbers go through strtoll/strtod with endptr checking. Trailing
 *     garbage, an empty value, or an out-of-range magnitude is an ERROR, not
 *     a truncated value. Integers use base 0, so 0x40 and 64 both work (with
 *     the usual C consequence that a leading 0 means octal).
 *   - PLAT_OPT_U64 rejects a negative value. The kind is a count/size; use
 *     PLAT_OPT_INT when the value can legitimately be negative.
 *   - A NULL dst is allowed and means "accept and discard".
 *   - @opts is const and is never modified.
 *   - If the table itself defines an option named "help", that entry wins and
 *     the built-in --help handling does not run — the tool takes over.
 */
int  plat_cli_parse(int argc, char **argv, const plat_opt_t *opts,
                    const char *prog, const char *desc);

/* Print `usage: <prog>`, @desc, and one line per option (plus --help) to
 * @out. @out NULL means stdout; @opts NULL means "no options". Safe to call
 * independently of plat_cli_parse, e.g. from a tool's own -h handling. */
void plat_cli_usage(const plat_opt_t *opts, const char *prog,
                    const char *desc, FILE *out);

/* Read and discard one newline-terminated line from stdin (also returns at
 * EOF). This is the "FIRE" gate the Python wrappers use to hold a probe at a
 * known point: the probe prints a token, flushes, and blocks here until the
 * wrapper has armed PMON / attached a monitor and writes a line back.
 * Migrated verbatim from sr_probe_common.c::sr_wait_stdin — it lives in the
 * CLI module because it is part of the same host<->wrapper protocol as the
 * argument list, not because it parses anything. */
void plat_cli_wait_stdin(void);

#endif /* __PLAT_CLI_H__ */
