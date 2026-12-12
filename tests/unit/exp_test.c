/*
 * tests/unit/exp_test.c -- exp_init / exp_finish, the L3 preamble.
 *
 * NO ROOT NEEDED: the demo experiment declares an empty preflight, so
 * exp_init does CLI + report + timer calibration and nothing privileged.
 *
 * What is pinned here, and why each one matters:
 *   - an unknown option must return NULL, not run with defaults;
 *   - --out-dir must produce the four-file run directory;
 *   - the manifest must carry every option's RESOLVED value, including the
 *     ones the user never typed (that is the difference between the manifest
 *     and argv, and it is the whole point of step 6);
 *   - no --out-dir must still give a valid context (stdout-only mode).
 *
 * --help exits(0) from inside exp_init, so it is not exercised here; usage
 * rendering is already covered by plat_cli_test.
 */
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "exp.h"

static int         g_node   = -1;
static const char *g_mode   = NULL;
static int         g_lines  = 64;      /* never passed: default must survive */
static double      g_frac   = 0.5;
static long long   g_bytes  = 1048576;

static const plat_opt_t OPTS[] = {
    { "node",  PLAT_OPT_INT, &g_node,  "numa node" },
    { "mode",  PLAT_OPT_STR, &g_mode,  "construction mode" },
    { "lines", PLAT_OPT_INT, &g_lines, "target lines" },
    { "frac",  PLAT_OPT_DBL, &g_frac,  "a fraction" },
    { "bytes", PLAT_OPT_U64, &g_bytes, "buffer size" },
    { 0 }
};

static const plat_pre_cfg_t PRE = { 0 };   /* no root, no MSR, no BAR */

static int file_has(const char *path, const char *needle)
{
    FILE *f = fopen(path, "r");
    if (!f) return 0;
    static char buf[65536];
    size_t n = fread(buf, 1, sizeof buf - 1, f);
    buf[n] = 0;
    fclose(f);
    return strstr(buf, needle) != NULL;
}

int main(void)
{
    if (system("rm -rf /tmp/exp_test_out") != 0) { /* fine if it did not exist */ }

    /* an unknown option is an ERROR, never a silent skip */
    char *bv[] = { "exp_demo", "--nope", NULL };
    assert(exp_init(2, bv, "exp_demo", "demo", OPTS, &PRE) == NULL);

    /* normal run */
    char *av[] = { "exp_demo", "--node", "1", "--mode", "two_core",
                   "--out-dir", "/tmp/exp_test_out", NULL };
    exp_ctx_t *ctx = exp_init(7, av, "exp_demo", "demo", OPTS, &PRE);
    assert(ctx != NULL);
    assert(ctx->rep != NULL);
    assert(ctx->out_dir && strcmp(ctx->out_dir, "/tmp/exp_test_out") == 0);
    assert(ctx->name && strcmp(ctx->name, "exp_demo") == 0);
    assert(ctx->dry_run == 0);
    assert(g_node == 1 && g_mode && strcmp(g_mode, "two_core") == 0);
    assert(g_lines == 64);                       /* untouched default */

    plat_report_csv_header(ctx->rep, "k,v");
    plat_report_csv_row(ctx->rep, "%s,%d", "node", g_node);
    assert(exp_finish(ctx) == 0);

    const char *mf = "/tmp/exp_test_out/manifest.json";
    /* values the user typed */
    assert(file_has(mf, "\"node\": 1"));
    assert(file_has(mf, "\"mode\": \"two_core\""));
    /* values the user did NOT type -- this is the reproducibility claim */
    assert(file_has(mf, "\"lines\": 64"));
    assert(file_has(mf, "\"bytes\": 1048576"));
    assert(file_has(mf, "\"frac\": 0.5"));
    /* provenance + preflight findings */
    assert(file_has(mf, "\"exp\": \"exp_demo\""));
    assert(file_has(mf, "\"git_sha\""));
    assert(file_has(mf, "\"argv\""));
    assert(file_has(mf, "\"dry_run\": false"));
    assert(file_has(mf, "\"preflight_ok\": true"));
    assert(file_has(mf, "\"root\":"));
    assert(file_has(mf, "\"bar_command\":"));
    assert(file_has("/tmp/exp_test_out/result.csv", "node,1"));

    /* --dry-run must be visible in the manifest, because a dry run's numbers
     * are not measurements and a later reader must be able to tell. */
    char *dv[] = { "exp_demo", "--node", "0", "--dry-run",
                   "--out-dir", "/tmp/exp_test_out_dry", NULL };
    exp_ctx_t *c3 = exp_init(6, dv, "exp_demo", "demo", OPTS, &PRE);
    assert(c3 != NULL && c3->dry_run == 1);
    assert(exp_finish(c3) == 0);
    assert(file_has("/tmp/exp_test_out_dry/manifest.json", "\"dry_run\": true"));

    /* a preflight that CANNOT pass must still not fail a dry run */
    static const plat_pre_cfg_t HARD = { .need_root = 1, .need_bar = 1 };
    char *hv[] = { "exp_demo", "--dry-run", NULL };
    exp_ctx_t *c4 = exp_init(2, hv, "exp_demo", "demo", OPTS, &HARD);
    assert(c4 != NULL);
    assert(exp_finish(c4) == 0);

    /* no --out-dir: stdout only, still a valid context */
    char *nv[] = { "exp_demo", "--node", "0", NULL };
    exp_ctx_t *c2 = exp_init(3, nv, "exp_demo", "demo", OPTS, &PRE);
    assert(c2 != NULL && c2->out_dir == NULL);
    assert(exp_finish(c2) == 0);

    printf("exp_test: ALL PASS\n");
    return 0;
}
