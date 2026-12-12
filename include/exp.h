/**
 * File: include/exp.h
 * Author: Peichen Guo
 * Description:
 *   The L3 glue: the three-line preamble every experiment binary shares.
 *
 *   IT IS A LIBRARY, NOT A FRAMEWORK. exp_init() does not take over control
 *   flow and there is no exp_run() callback to fill in. The experiment body
 *   stays in the caller's own main(), free to spawn threads, fork, loop,
 *   or return early. That is deliberate: the experiments here differ wildly
 *   in shape (one times a single cache line, one saturates 32 cores, one
 *   drives an FPGA state machine), and every attempt to give them a common
 *   run loop would end as a pile of flags. What they DO share is a preamble
 *   and an epilogue, and that is all this owns.
 *
 *   WHAT exp_init() DOES, IN ORDER (the order matters, do not reshuffle):
 *
 *     1. Append the built-in --out-dir and --dry-run to a COPY of the
 *        caller's option table. The caller's table is const and untouched.
 *     2. plat_cli_parse(). --help prints usage and exit(0)s from inside
 *        here. A parse error prints usage to stderr and returns NULL.
 *     3. host_timer_calibrate(). Must come before anything that ramps a
 *        core: an uncalibrated TSC makes host_tsc_to_ns() return 0, the
 *        ramp's "floor <= 26 ns" exit condition is then true on the first
 *        iteration, and every later sample is a downclocked lie that passes
 *        the validity check. That bug was real; this ordering is the fix.
 *     4. plat_report_open(out_dir, name).
 *     5. plat_report_set_argv().
 *     6. Walk the option table and write every option's FINAL value into the
 *        manifest. This is the core of reproducibility and it is NOT the
 *        same as argv: argv records what the user typed, the option values
 *        record what actually took effect after defaults were filled in.
 *        Six months later, "the default was 64 back then" is a question the
 *        manifest can answer and argv cannot.
 *     7. plat_preflight(). On failure the report is closed and NULL comes
 *        back -- except under --dry-run (see below).
 *
 *   WHAT exp_finish() DOES:
 *
 *     1. Machine state FIRST -- plat_cpu_prefetch_restore_all() then
 *        plat_cpu_freq_restore_all() -- so the box is handed back before any
 *        file I/O can fail and skip it.
 *     2. plat_report_close().
 *
 *   THE SAME RESTORE ALSO RUNS WITHOUT exp_finish(). exp_init() installs it
 *   on atexit() and on SIGINT/SIGTERM (only where the disposition is still
 *   SIG_DFL, so a tool with its own handler keeps it). A Ctrl-C'd probe that
 *   left MSR 0x1a4 = 0x2f or scaling_min_freq pinned would silently poison
 *   every later measurement on a shared machine -- that is a machine-wide
 *   failure, not a run-local one, and no probe should have to remember it.
 *
 *   --dry-run: sets ctx->dry_run, and downgrades preflight to record-only --
 *   it still runs and still writes its findings to the manifest, but its
 *   verdict cannot fail the run. This is what lets `make check` smoke every
 *   binary's argument handling on a machine with no root and no FPGA. A
 *   dry run is NOT a measurement: the experiment body is expected to check
 *   ctx->dry_run and skip the actual hardware work.
 *
 *   --out-dir: absent means stdout-only. The report object still exists and
 *   plat_report_say() still reaches stdout, so no call site needs a special
 *   case. See include/platform/plat_report.h for the artifact layout.
 */

#ifndef __EXP_H__
#define __EXP_H__

#include "platform/plat_cli.h"
#include "platform/plat_preflight.h"
#include "platform/plat_report.h"

typedef struct {
    plat_report_t *rep;       /* never NULL when exp_init succeeded        */
    const char    *out_dir;   /* NULL when --out-dir was not given         */
    const char    *name;      /* the experiment name passed to exp_init    */
    int            dry_run;   /* 1 when --dry-run was given                */
} exp_ctx_t;

/*
 * Parse, calibrate, open the report, preflight. See the file comment for the
 * exact order and why it is that order.
 *
 * @name  short machine name, e.g. "host_s_evict". Becomes the manifest's
 *        "exp" key and the usage line's program name. Keep it equal to the
 *        binary name -- a mismatch makes a run directory impossible to trace
 *        back to the tool that wrote it.
 * @desc  one line shown by --help.
 * @opts  the caller's option table, NULL-name terminated. May be NULL.
 * @pre   preflight requirements. May be NULL, meaning "check nothing".
 *
 * Returns NULL on a parse error or a failed preflight; the caller should
 * `return 1`. Exits the process directly (status 0) on --help.
 */
exp_ctx_t *exp_init(int argc, char **argv, const char *name, const char *desc,
                    const plat_opt_t *opts, const plat_pre_cfg_t *pre);

/* Restore CPU frequency, flush and close the run artifacts, free @ctx.
 * Returns 0 on success, -1 if any artifact failed to write (which makes the
 * run unauditable -- propagate it as the process exit status). NULL-safe. */
int exp_finish(exp_ctx_t *ctx);

#endif /* __EXP_H__ */
