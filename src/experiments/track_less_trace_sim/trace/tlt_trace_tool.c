/* tlt_trace_tool.c -- verify / stat / dump over one trace directory.
 *
 * Execution sheet: doc/specs/2026-09-08-track-less-trace-plan.zh.md Task 6.
 *
 *   tlt_trace_tool verify <dir>    gates G-T1, G-T5, G-T6; key=value on stdout,
 *                                  exit 0 on pass, 1 on fail
 *   tlt_trace_tool stat   <dir>    section 0.5 statistics as JSON on stdout
 *   tlt_trace_tool dump   <dir>    the per-access CSV of ds section 7.2
 *
 * L3, offline: libc + libzstd + plat_cli.  It opens no device, reads no MSR
 * and needs no root, so it runs anywhere a trace directory does. */
#include <stdio.h>
#include <string.h>

#include "platform/plat_cli.h"
#include "tlt_stats.h"

#define PROG "tlt_trace_tool"
#define DESC "verify | stat | dump a track-less trace directory\n" \
             "  usage: " PROG " verify|stat|dump <dir> [options]"

static long long g_limit = 0;
static int g_split = 0, g_roi_rel = 0;

static const plat_opt_t opts[] = {
    { "limit",        PLAT_OPT_U64,  &g_limit,   "dump: stop after N records (0 = all)" },
    { "split",        PLAT_OPT_FLAG, &g_split,   "dump: one row per 64 B sub-access, with sub_seq,line_address,byte_mask" },
    { "roi-relative", PLAT_OPT_FLAG, &g_roi_rel, "dump: count instruction_seq from the first ROI_BEGIN" },
    { NULL, 0, NULL, NULL }
};

static int run_verify(const char *dir)
{
    struct tlt_verify v;
    int rc = tlt_verify_run(dir, &v);
    printf("dir=%s\n", dir);
    printf("verify=%s\n", rc == 0 ? "pass" : "fail");
    printf("records=%llu\n", (unsigned long long)v.records);
    for (unsigned k = 0; k < TLT_K_N; k++)
        printf("kind_%s=%llu\n", tlt_kind_name[k], (unsigned long long)v.kind_cnt[k]);
    printf("first_instruction_seq=%llu\n", (unsigned long long)v.first_seq);
    printf("last_instruction_seq=%llu\n", (unsigned long long)v.last_seq);
    printf("max_size_log2=%u\n", v.max_size_log2);
    printf("pc_table_rows=%llu\n", (unsigned long long)v.pc_rows);
    printf("payload_fnv1a64=0x%016llx\n", (unsigned long long)v.fnv);
    printf("failed_gate=%s\n", v.gate);
    printf("why=%s\n", v.why);
    return rc == 0 ? 0 : 1;
}

static int run_stat(const char *dir)
{
    struct tlt_stats s;
    if (tlt_stats_run(dir, &s) < 0) {
        fprintf(stderr, PROG ": cannot read the trace in %s\n", dir);
        return 1;
    }
    tlt_stats_json(&s, stdout);
    return 0;
}

static int run_dump(const char *dir)
{
    if (tlt_dump(dir, stdout, (uint64_t)g_limit, g_split, g_roi_rel) < 0) {
        fprintf(stderr, PROG ": cannot read the trace in %s\n", dir);
        return 1;
    }
    return 0;
}

int main(int argc, char **argv)
{
    if (argc >= 2 && (!strcmp(argv[1], "--help") || !strcmp(argv[1], "-h"))) {
        plat_cli_usage(opts, PROG, DESC, stdout);
        return 0;
    }
    if (argc < 3) {
        plat_cli_usage(opts, PROG, DESC, stderr);
        return 1;
    }

    const char *sub = argv[1];
    const char *dir = argv[2];

    /* plat_cli_parse takes no positional arguments and skips argv[0] as the
     * program name, so hand it a window that starts at the subcommand slot
     * with the program name written back into it. */
    argv[2] = argv[0];
    int rc = plat_cli_parse(argc - 2, argv + 2, opts, PROG, DESC);
    if (rc == 1) return 0;
    if (rc < 0) return 1;

    if (!strcmp(sub, "verify")) return run_verify(dir);
    if (!strcmp(sub, "stat"))   return run_stat(dir);
    if (!strcmp(sub, "dump"))   return run_dump(dir);

    fprintf(stderr, PROG ": '%s' is not verify, stat or dump\n", sub);
    plat_cli_usage(opts, PROG, DESC, stderr);
    return 1;
}
