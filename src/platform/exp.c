/**
 * File: src/platform/exp.c
 * Author: Peichen Guo
 * Description:
 *   Implementation of exp.h. See that header for the ordering contract --
 *   the steps below are numbered to match it.
 *
 *   One implementation note. The built-in options are appended to a HEAP COPY
 *   of the caller's table, and the copy is kept alive for the lifetime of the
 *   context rather than freed at the end of exp_init(). It has to be: the
 *   copy's PLAT_OPT_STR entries hand out pointers into argv, and step 6 walks
 *   the table again to dump values. Freeing it early would work by accident
 *   today and break the first time someone wants the table after init.
 */

#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/statvfs.h>
#include <sys/stat.h>

#include "exp.h"
#include "platform/plat_cpu.h"
#include "platform/plat_samples.h"
#include "platform/plat_timer.h"

/* ---- machine-state restore, on EVERY exit path -------------------------
 *
 * A probe that dies between "disable the prefetchers" and "restore them"
 * leaves MSR 0x1a4 = 0x2f, and a probe that dies after pinning cpufreq
 * leaves scaling_min_freq pinned. Both outlive the process on a SHARED box
 * and silently corrupt every later measurement on it, including other
 * people's. exp_finish() is not enough -- a Ctrl-C never reaches it.
 *
 * The handler is installed only where the disposition is still SIG_DFL, so a
 * tool that already runs its own restore handler (cacheline_latency does)
 * keeps it. Async-signal-safe: both restore_all() calls are bare pwrites on
 * fds opened during setup, and _exit() skips the non-reentrant atexit path.
 */
static void exp_restore_machine(void)
{
    plat_cpu_prefetch_restore_all();
    plat_cpu_freq_restore_all();
}

static void exp_restore_sig(int sig)
{
    exp_restore_machine();
    _exit(128 + sig);
}

/* A FAULT handler, and it must not swallow the fault.  SA_RESETHAND put the
 * default disposition back before this ran, so re-raising kills the process
 * the way it would have died -- same exit status, same core dump -- with the
 * machine restored first. */
static void exp_restore_fault(int sig)
{
    exp_restore_machine();
    raise(sig);
    _exit(128 + sig);
}

static void exp_install_restore_hooks(void)
{
    static int done = 0;
    if (done) return;
    done = 1;

    atexit(exp_restore_machine);

    struct sigaction cur;
    /* SIGINT and SIGTERM are the interactive exits; the four FAULT signals
     * are here because a CRASH leaves the machine exactly as broken as a
     * Ctrl-C does, and neither atexit nor the two terminating signals cover
     * it.  MEASURED 2026-09-02: a segfaulting smoke of host_bw_lat_probe left
     * MSR 0x1a4 = 0x2f on 64 cpus, and the next EIGHT runs then read 0x2f as
     * their own as-found value and faithfully restored it -- the cascade
     * python/lib/prefetch_msr.py's docstring warns about, arriving through a
     * crash rather than through nesting.  Their measurements are unaffected
     * (the prefetchers were meant to be off) and their manifests say
     * msr_1a4_before_run = 0x2f, so the artifact is self-documenting; the
     * MACHINE was left wrong for everyone else on it, which is the part this
     * fixes.
     *
     * The handler re-raises with the default disposition rather than
     * _exit()ing, so a fault still produces the core dump and the shell still
     * reports 139: swallowing a SIGSEGV to tidy an MSR would trade a loud
     * bug for a quiet one. */
    const int sigs[] = { SIGINT, SIGTERM };
    for (unsigned i = 0; i < sizeof(sigs) / sizeof(sigs[0]); i++) {
        if (sigaction(sigs[i], NULL, &cur) != 0) continue;
        if (cur.sa_handler != SIG_DFL) continue;   /* the tool owns it */
        struct sigaction sa;
        memset(&sa, 0, sizeof(sa));
        sa.sa_handler = exp_restore_sig;
        sigemptyset(&sa.sa_mask);
        (void)sigaction(sigs[i], &sa, NULL);
    }
    const int faults[] = { SIGSEGV, SIGBUS, SIGILL, SIGFPE, SIGABRT };
    for (unsigned i = 0; i < sizeof(faults) / sizeof(faults[0]); i++) {
        if (sigaction(faults[i], NULL, &cur) != 0) continue;
        if (cur.sa_handler != SIG_DFL) continue;   /* the tool owns it */
        struct sigaction sa;
        memset(&sa, 0, sizeof(sa));
        sa.sa_handler = exp_restore_fault;
        sigemptyset(&sa.sa_mask);
        sa.sa_flags = SA_RESETHAND | SA_NODEFER;   /* then die for real */
        (void)sigaction(faults[i], &sa, NULL);
    }
}

/* Built-in option storage. One process runs one experiment, so file-scope is
 * the honest lifetime here -- these must outlive exp_init() because the
 * option table points at them. */
/* The sample sink's two knobs, and the free-space floor below which arming it
 * is refused. 2 GiB of headroom is the floor because a mid-sweep ENOSPC costs
 * the whole run, not one file. Both are measured choices, both dated
 * 2026-08-20; change them together with the note in
 * doc/opened_issues/sample_data_discarded.md.
 *
 * THE HISTOGRAM CAP WAS 64 MiB FOR HALF A DAY AND THAT WAS TOO SMALL.
 * It was sized against a root filesystem with 3.7 GB free, on the assumption
 * that a run produces a few thousand small records. A home_interference row
 * does not: 17 victim rungs x 7 groups x 3 repetitions is 357 cell-reps at
 * ~131 KB of records each -- 48 MB typical, 68 MB worst -- because its
 * records already sit at the PLAT_SAMPLES_MAX_BINS ceiling (31 401 bytes,
 * measured). That row is 37 minutes of machine time and would have truncated.
 * The disk constraint is also gone: the two ancient 52 GB runs moved to /data
 * on 2026-08-20 and root went to 54 GB free.
 *
 * The obvious workaround -- splitting such a row into one run per group -- is
 * WRONG and worth recording so nobody re-proposes it. home_interf_probe
 * orders its cells target-major with the groups interleaved, so today the
 * seven conditions at one victim rung run seconds apart under the same
 * thermal and drift conditions, which is exactly the comparison the figure
 * makes. Splitting by group would put `none` and `inwin_wr` half an hour
 * apart and quietly convert a within-rung comparison into a between-run one:
 * a storage problem traded for a measurement problem. Raise the cap instead.
 *
 * 256 MiB now, matching the raw cap below. Both are far past any measured run
 * and still bounded, so one runaway probe cannot eat a campaign's disk. */
#define EXP_SAMPLES_CAP_B      (256ull * 1024 * 1024)
#define EXP_SAMPLES_FREE_MIN_B (2ull * 1024 * 1024 * 1024)

/* The raw dump's own cap. Only probes that call plat_samples_raw_u64() write
 * anything, so an empty raw_datadir/ is removed again at exp_finish rather
 * than left as litter in every run directory. Measured cost: a 36-run
 * host_bw_lat campaign is 120 MB of vectors, ~3.3 MB per run. */
#define EXP_SAMPLES_RAW_CAP_B  (256ull * 1024 * 1024)
#define EXP_SAMPLES_RAW_DIR    "raw_datadir"

/* THE KEY IS `sample_capture` AND NOT `samples` because an option named
 * --samples exists (host_bw_lat_probe's per-cell sample count) and dump_opts()
 * runs AFTER this, so a manifest key of the same name is silently overwritten
 * by the option's value.  That is exactly the failure this module exists to
 * prevent, one level up: a run whose manifest cannot say whether it kept its
 * samples.  Measured 2026-08-20: the smoke run's manifest read
 * "samples": 16000 where the sink had written "on". */
static void exp_arm_samples(exp_ctx_t *ctx)
{
    struct statvfs vfs;
    unsigned long long freeb = 0;
    FILE *sink;

    if (!ctx->out_dir) {
        plat_report_kv(ctx->rep, "sample_capture", "off:no-out-dir");
        return;
    }
    if (ctx->dry_run) {
        plat_report_kv(ctx->rep, "sample_capture", "off:dry-run");
        return;
    }
    if (statvfs(ctx->out_dir, &vfs) == 0) {
        freeb = (unsigned long long)vfs.f_bavail * (unsigned long long)vfs.f_frsize;
        if (freeb < EXP_SAMPLES_FREE_MIN_B) {
            plat_report_kv(ctx->rep, "sample_capture", "off:disk-low");
            plat_report_kv_int(ctx->rep, "samples_free_bytes", (long long)freeb);
            fprintf(stderr, "[exp] sample capture OFF: only %.1f GB free on "
                            "%s, floor is %.1f GB. THIS RUN KEEPS NO "
                            "DISTRIBUTIONS.\n",
                    (double)freeb / 1e9, ctx->out_dir,
                    (double)EXP_SAMPLES_FREE_MIN_B / 1e9);
            return;
        }
    }

    /* raw_data/, NOT raw/: this file scales with the sample count, and
     * raw_data/ is gitignored so bulk artifacts can never be committed by
     * accident (user, 2026-08-20). */
    sink = plat_report_raw_data(ctx->rep, "samples.txt");
    if (!sink) {
        plat_report_kv(ctx->rep, "sample_capture", "off:open-failed");
        return;
    }
    if (plat_samples_arm(sink, (size_t)EXP_SAMPLES_CAP_B) != 0) {
        plat_report_kv(ctx->rep, "sample_capture", "off:arm-failed");
        return;
    }
    plat_report_kv(ctx->rep, "sample_capture", "on");
    plat_report_kv_int(ctx->rep, "samples_cap_bytes", (long long)EXP_SAMPLES_CAP_B);
    plat_report_kv_int(ctx->rep, "samples_free_bytes", (long long)freeb);

    /* The raw per-sample dump rides the same disk decision -- if there is no
     * room for histograms there is certainly none for the vectors they were
     * compressed from. It is armed for every exp_* binary because arming is
     * free: the directory only gains files if the probe hands over a vector,
     * and only host_bw_lat_probe does so far. */
    {
        char raw[1024];
        snprintf(raw, sizeof(raw), "%s/%s", ctx->out_dir, EXP_SAMPLES_RAW_DIR);
        if (plat_samples_raw_arm(raw, (size_t)EXP_SAMPLES_RAW_CAP_B) == 0) {
            plat_report_kv(ctx->rep, "sample_capture_raw", "on");
            plat_report_kv(ctx->rep, "sample_capture_raw_dir", "%s",
                           EXP_SAMPLES_RAW_DIR);
            plat_report_kv_int(ctx->rep, "samples_raw_cap_bytes",
                               (long long)EXP_SAMPLES_RAW_CAP_B);
        } else {
            plat_report_kv(ctx->rep, "sample_capture_raw", "off:arm-failed");
        }
    }
}

static const char *g_exp_out_dir;
static int         g_exp_dry_run;

struct exp_priv {
    exp_ctx_t    pub;        /* must be first: exp_ctx_t* aliases this */
    plat_opt_t  *table;      /* heap copy of caller table + built-ins  */
};

static size_t opts_len(const plat_opt_t *o)
{
    size_t n = 0;
    if (o) while (o[n].name) n++;
    return n;
}

/* Step 1: caller's table + --out-dir + --dry-run, in a fresh allocation. */
static plat_opt_t *build_table(const plat_opt_t *user)
{
    size_t n = opts_len(user);
    plat_opt_t *t = calloc(n + 3, sizeof *t);   /* +2 built-ins +1 terminator */
    if (!t) return NULL;

    if (n) memcpy(t, user, n * sizeof *t);

    t[n + 0] = (plat_opt_t){ "out-dir", PLAT_OPT_STR, &g_exp_out_dir,
                             "write manifest.json/result.csv/report.txt here" };
    t[n + 1] = (plat_opt_t){ "dry-run", PLAT_OPT_FLAG, &g_exp_dry_run,
                             "parse and preflight only; touch no hardware" };
    /* calloc already NULL-terminated t[n+2] */
    return t;
}

/* Step 6: every option's resolved value into the manifest.
 *
 * Keys are the option names verbatim, so a manifest key matches the flag a
 * human would type. The two built-ins are dumped too -- out_dir in particular
 * is worth recording, because a run directory that does not know its own name
 * cannot be cross-checked against the sweeper's log. */
static void dump_opts(plat_report_t *rep, const plat_opt_t *t)
{
    for (size_t i = 0; t && t[i].name; i++) {
        const void *d = t[i].dst;
        if (!d) continue;                       /* "accept and discard" */

        switch (t[i].kind) {
        case PLAT_OPT_INT:
            plat_report_kv_int(rep, t[i].name, *(const int *)d);
            break;
        case PLAT_OPT_FLAG:
            /* a flag is a yes/no question; write it as one */
            plat_report_kv_bool(rep, t[i].name, *(const int *)d);
            break;
        case PLAT_OPT_U64:
            plat_report_kv_int(rep, t[i].name, *(const long long *)d);
            break;
        case PLAT_OPT_DBL:
            plat_report_kv_dbl(rep, t[i].name, *(const double *)d);
            break;
        case PLAT_OPT_STR: {
            const char *s = *(const char *const *)d;
            /* An unset string stays a JSON null rather than "" -- "not given"
             * and "given as empty" are different run configurations. */
            if (s) plat_report_kv(rep, t[i].name, "%s", s);
            break;
        }
        }
    }
}

exp_ctx_t *exp_init(int argc, char **argv, const char *name, const char *desc,
                    const plat_opt_t *opts, const plat_pre_cfg_t *pre)
{
    g_exp_out_dir = NULL;
    g_exp_dry_run = 0;

    struct exp_priv *p = calloc(1, sizeof *p);
    if (!p) return NULL;

    /* 1. table */
    p->table = build_table(opts);
    if (!p->table) { free(p); return NULL; }

    /* 2. parse */
    const char *prog = (name && *name) ? name
                     : ((argc > 0 && argv && argv[0]) ? argv[0] : "exp");
    int rc = plat_cli_parse(argc, argv, p->table, prog, desc);
    if (rc == 1) {                       /* --help: usage already on stdout */
        free(p->table);
        free(p);
        exit(0);
    }
    if (rc < 0) {                        /* error + usage already on stderr */
        free(p->table);
        free(p);
        return NULL;
    }

    /* 2b. restore hooks, BEFORE anything can pin a clock or an MSR. Installed
     *     here rather than in exp_finish's caller so no probe has to remember
     *     it -- see exp_restore_machine() above for why a missed restore is a
     *     machine-wide, not a run-local, failure. */
    exp_install_restore_hooks();

    /* 3. TSC calibration -- BEFORE any core ramp. See the header. */
    host_timer_calibrate();

    /* 4/5. report */
    p->pub.rep = plat_report_open(g_exp_out_dir, name);
    if (!p->pub.rep) {
        free(p->table);
        free(p);
        return NULL;
    }
    p->pub.out_dir = g_exp_out_dir;
    p->pub.name    = name;
    p->pub.dry_run = g_exp_dry_run;

    plat_report_set_argv(p->pub.rep, argc, argv);
    plat_report_kv_bool(p->pub.rep, "dry_run", p->pub.dry_run);

    /* 5b. THE SAMPLE SINK. Every probe here used to reduce thousands of
     *     per-sample latencies to four or five numbers and free() the array,
     *     so no run on disk carried a percentile nobody computed at run time
     *     (doc/opened_issues/sample_data_discarded.md). Arming the sink here
     *     is what makes that stop being true for every exp_* binary at once
     *     -- plat_stats.c does the capturing, so no probe body changes.
     *
     *     Two refusals, both recorded in the manifest rather than silent:
     *     no --out-dir (nowhere to put it) and a nearly full filesystem. The
     *     second is not hypothetical -- root on this box sat at 100 % with
     *     3.7 GB free on 2026-08-20, and a run that fills the disk mid-sweep
     *     destroys the whole campaign, not just its samples. */
    exp_arm_samples(&p->pub);

    /* 6. resolved option values */
    dump_opts(p->pub.rep, p->table);

    /* 7. preflight. Under --dry-run the findings are still recorded but the
     *    verdict cannot fail the run -- that is what makes a no-root, no-FPGA
     *    `make check` smoke possible. */
    int pf = plat_preflight(pre, p->pub.rep);
    if (pf != 0 && !p->pub.dry_run) {
        plat_report_close(p->pub.rep);
        free(p->table);
        free(p);
        return NULL;
    }

    return &p->pub;
}

int exp_finish(exp_ctx_t *ctx)
{
    if (!ctx) return 0;
    struct exp_priv *p = (struct exp_priv *)ctx;

    /* Machine state first: hand the box back before any file I/O can fail and
     * skip it. A box left with scaling_min_freq pinned -- or with MSR 0x1a4
     * still 0x2f -- poisons every later measurement on it, including other
     * people's. Both calls are idempotent, so the atexit hook installed by
     * exp_init() re-running them after this is a no-op. */
    exp_restore_machine();

    /* The sink borrows a stream plat_report_close() owns, so the trailer has
     * to be written BEFORE that close. Totals go to the manifest here rather
     * than at arm time, because `dropped` is only known at the end -- and a
     * truncated capture that looks complete is the failure this whole module
     * exists to prevent. */
    if (plat_samples_armed()) {
        plat_report_kv_int(ctx->rep, "samples_records",
                           (long long)plat_samples_records());
        plat_report_kv_int(ctx->rep, "samples_bytes",
                           (long long)plat_samples_bytes());
        plat_report_kv_int(ctx->rep, "samples_dropped",
                           (long long)plat_samples_dropped());
        if (plat_samples_dropped())
            fprintf(stderr, "[exp] WARNING: the sample cap dropped %zu "
                            "records -- distributions were LOST.\n",
                    plat_samples_dropped());
        plat_samples_disarm();
    }

    /* The raw dump, same contract. An empty directory is removed rather than
     * left behind: every exp_* binary arms it, but only a probe that hands
     * over a vector fills it, and a stray empty raw_datadir/ in thirty run
     * directories would read as "the samples are here" when they are not. */
    if (plat_samples_raw_armed()) {
        size_t files   = plat_samples_raw_files();
        size_t dropped = plat_samples_raw_dropped();
        plat_report_kv_int(ctx->rep, "samples_raw_files",   (long long)files);
        plat_report_kv_int(ctx->rep, "samples_raw_bytes",
                           (long long)plat_samples_raw_bytes());
        plat_report_kv_int(ctx->rep, "samples_raw_dropped", (long long)dropped);
        if (dropped)
            fprintf(stderr, "[exp] WARNING: the raw-sample cap dropped %zu "
                            "vectors -- per-sample data was LOST.\n", dropped);
        plat_samples_raw_disarm();
        if (files == 0 && ctx->out_dir) {
            char raw[1024], idx[1088];
            snprintf(raw, sizeof(raw), "%s/%s", ctx->out_dir,
                     EXP_SAMPLES_RAW_DIR);
            snprintf(idx, sizeof(idx), "%s/index.txt", raw);
            remove(idx);
            rmdir(raw);
        }
    }

    int rc = plat_report_close(ctx->rep);
    free(p->table);
    free(p);
    return rc;
}
