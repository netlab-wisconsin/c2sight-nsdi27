/**
 * File: include/platform/plat_report.h
 * Author: Peichen Guo
 * Description:
 *   The run-artifact output contract: one directory per run, always the same
 *   shape, always self-describing.
 *
 *   WHY this exists. Every tool in this repo used to print free-form prose to
 *   stdout, and the Python side then regex-parsed that prose with a different
 *   parser per tool — so adding a column to a C tool broke a sweeper nobody
 *   remembered owning. Worse, a run's own *validity conditions* (was the core
 *   frequency pinned? was the PCIe BAR armed? what page size was the working
 *   set on? which git tree produced the binary?) lived only in a human's
 *   memory. Numbers had to be retracted precisely
 *   because a stale CSV could not be audited months later. A run that carries
 *   its own manifest can be audited; one that does not, cannot.
 *
 *   The contract is ADDITIVE, and that is the whole design constraint:
 *   plat_report_say() writes to BOTH stdout and report.txt, verbatim, with no
 *   added prefix and no added newline. A tool ported to this module prints
 *   byte-identical stdout to what it printed before, so every existing Python
 *   sweeper keeps working unchanged. Never "improve" a message's text while
 *   porting it — that is the one change that silently breaks a parser.
 *
 *   Layout written under @out_dir:
 *
 *     manifest.json   run provenance: exp/date/hostname/kernel/git_sha/argv
 *                     plus every caller key. Hand-written JSON, no library.
 *     result.csv      the machine-readable result; first line is the header.
 *     report.txt      a mirror of everything passed to plat_report_say().
 *     raw/<name>      per-run raw dumps, opened on demand.
 *
 *   Two value kinds in the manifest, and downstream code depends on the
 *   difference: plat_report_kv() always writes a QUOTED string, while
 *   plat_report_kv_int() writes a BARE integer. Use kv_int for anything a
 *   plotting script will do arithmetic on.
 *
 *   Every entry point tolerates a NULL plat_report_t*, so error paths and
 *   "reporting disabled" builds need no null checks at the call site.
 */

#ifndef __PLAT_REPORT_H__
#define __PLAT_REPORT_H__

#include <stdio.h>

typedef struct plat_report plat_report_t;

/* Open a run directory and capture the auto manifest fields (date, hostname,
 * kernel, git_sha) right now — at open, not at close, so they describe the
 * machine state the run STARTED on.
 *
 * @out_dir is created with mkdir -p, together with @out_dir/raw. Passing
 * out_dir == NULL (or "") gives a valid object that writes no files at all:
 * say() still reaches stdout, everything else is a no-op. That is the mode a
 * tool runs in when the user did not ask for an output directory — so a
 * missing --out-dir needs no special case at the call site.
 *
 * Returns NULL on allocation failure or if the directory could not be created
 * (with one line on stderr — never on stdout). That failure is deliberately
 * loud rather than a silent degrade to stdout-only: numbers printed with no
 * manifest beside them are the unauditable artifact this module exists to
 * prevent. A tool that would rather keep running should retry explicitly with
 * plat_report_open(NULL, exp_name), because a NULL handle prints nothing. */
plat_report_t *plat_report_open(const char *out_dir, const char *exp_name);

/* Record the command line into the manifest's "argv" array. The array is
 * emitted whether or not this is ever called (as [] when it is not), so the
 * Python reader never needs missing-key handling. Calling it twice replaces
 * the previous value. */
void plat_report_set_argv(plat_report_t *r, int argc, char **argv);

/* Add a manifest key whose value is a QUOTED JSON string, printf-formatted.
 * Re-using a key replaces its value in place (keeping its original position),
 * so a late correction cannot leave two conflicting entries behind. */
void plat_report_kv(plat_report_t *r, const char *key, const char *fmt, ...)
    __attribute__((format(printf, 3, 4)));

/* Add a manifest key whose value is a BARE JSON integer. */
void plat_report_kv_int(plat_report_t *r, const char *key, long long v);

/* Add a manifest key whose value is a BARE JSON number, printed with %.17g so
 * it round-trips exactly. A manifest is an audit record, not a display
 * surface: the value must come back out of Python as the same double that
 * went in. Non-finite values (nan, inf) are written as the JSON string
 * "nan"/"inf" instead, because bare NaN is not valid JSON and a manifest that
 * cannot be parsed is worse than one that is slightly awkward. */
void plat_report_kv_dbl(plat_report_t *r, const char *key, double v);

/* Add a manifest key whose value is the BARE JSON literal true or false.
 * Used for a run's validity conditions (was the BAR armed, was PMON found
 * frozen, was this a dry run) so the Python reader tests them as booleans
 * instead of string-comparing "1". Any non-zero @v is true. */
void plat_report_kv_bool(plat_report_t *r, const char *key, int v);

/* Write the first line of result.csv. Only the FIRST call has an effect: the
 * file has exactly one header by contract, and a second header landing in the
 * middle of the rows would be worse than dropping it. A trailing newline is
 * added if @header_line does not already end in one. */
void plat_report_csv_header(plat_report_t *r, const char *header_line);

/* Append one row to result.csv. A trailing newline is added if the formatted
 * row does not already end in one, so callers may write either style. */
void plat_report_csv_row(plat_report_t *r, const char *fmt, ...)
    __attribute__((format(printf, 2, 3)));

/* Open (or return the already-open) raw/@name stream. The report OWNS the
 * FILE* and closes it in plat_report_close() — do not fclose() it yourself.
 * Asking for the same @name twice returns the same stream rather than
 * truncating the file. raw/ is flat by contract: a @name containing '/' is
 * rejected (returns NULL) so a stray name cannot escape the run directory.
 * Returns NULL when the report has no output directory. */
FILE *plat_report_raw(plat_report_t *r, const char *name);

/* The same, into raw_data/ instead of raw/ -- the run's BULK MEASUREMENT
 * artifacts, as opposed to raw/'s per-cell logs and traces.
 *
 * THE SPLIT IS A GIT DECISION, NOT A TIDINESS ONE. raw/ holds small,
 * reviewable per-cell logs; raw_data/ holds the volume -- sample histograms
 * and anything else that scales with the sample count. `raw_data/` is in
 * .gitignore, so a bulk artifact can never be committed by accident and the
 * frozen CSVs stay the thing under review. Created on first use, so a run
 * that captures nothing leaves no empty directory.
 *
 * Same contract as plat_report_raw otherwise: the report owns the FILE*, a
 * repeated @name returns the same stream, '/' in @name is rejected. */
FILE *plat_report_raw_data(plat_report_t *r, const char *name);

/* Print to stdout AND to report.txt, verbatim. No prefix, no added newline:
 * stdout must stay byte-identical to what the tool printed before it was
 * ported to this module. Like every other entry point, a NULL @r is a no-op —
 * stdout-only mode is plat_report_open(NULL, exp), not a NULL handle. */
void plat_report_say(plat_report_t *r, const char *fmt, ...)
    __attribute__((format(printf, 2, 3)));

/* Flush manifest.json, close every open stream, free the object. Returns 0 on
 * success, -1 if any write failed (a run whose manifest did not land should be
 * treated as unauditable). Safe on NULL (returns 0). */
int plat_report_close(plat_report_t *r);

#endif /* __PLAT_REPORT_H__ */
