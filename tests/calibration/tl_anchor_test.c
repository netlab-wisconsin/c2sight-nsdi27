/* tl_anchor_test.c — gate 9 of ds section 5.3: at a rate low enough that
 * nothing queues, does the model reproduce the measured single-operation
 * corners it was built from?
 *
 * Plan: doc/specs/2026-09-08-track-less-trace-sim-plan.zh.md Task 15.
 * Results: doc/opened_issues/track_less_trace_sim/README.md, section "Anchor
 * check" -- this is the ONE place the execution sheet allows a number table.
 *
 * NOT a unit test, and deliberately not in `make check`: it reads the frozen
 * profile and the breakdown data and answers "what does this instrument
 * measure?", which is what tests/calibration is for.  Run it by hand and put
 * the table in the results document.
 *
 * It runs the v1_dcoh profile, not v1_ideal: the measured end-to-end numbers
 * include this DCOH's lookup and install time, and comparing them against an
 * ideal device would be comparing two different quantities.
 *
 * The tolerances are PRE-REGISTERED (plan D13) and are printed with the table:
 *     end-to-end   |model - measured| <= max(10 %, 15 ns)
 *     TOR residency|model - measured| <= 20 ns
 * A miss is REPORTED, never tuned away.  The exit status is the number of
 * comparisons outside tolerance. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "tl_engine.h"
#include "tl_stats.h"

#define PROFILE_DIR "src/experiments/track_less_trace_sim/profiles/v1_dcoh"
#define MODULES     PROFILE_DIR "/modules.csv"
#define HOST_KV     PROFILE_DIR "/host_profile.kv"

/* The measured column, copied from
 * doc/writing/plots/breakdown/path24/data/tor_residency.csv (path 2 = a near
 * home, path 4 = a far home; only rows with quotable_req = 1).
 * R_home is quoted only where quotable_home = 1. */
struct anchor {
    const char *corner;
    tl_opcode_t opc;
    tl_sock_t home;
    tl_policy_t policy;
    const char *trace;
    int nc_push;
    double e2e_ns, r_req_ns, r_home_ns;   /* r_home_ns < 0 = not quotable */
};

static const struct anchor A[] = {
    /* path 2 -- the device's own socket is the home */
    { "S1.S0_I.CXL_R-shared",  TL_OPC_RDSHARED,    TL_SOCK_LS, TL_POLICY_C,  "R 0x40000 8\n",   0, 540.0, 111.613, -1 },
    { "S1.S0_I.CXL_R-owned",   TL_OPC_RDOWN,       TL_SOCK_LS, TL_POLICY_C,  "W 0x40000 8\n",   0, 540.0, 111.417, -1 },
    { "S1.S0_I.CXL_W-owned",   TL_OPC_RDOWNNODATA, TL_SOCK_LS, TL_POLICY_C,  "W 0x40000 64\n",  0, 477.0,  98.809, -1 },
    { "S1.S0_I.CXL_W-nc",      TL_OPC_WOWRINVF,    TL_SOCK_LS, TL_POLICY_NC, "W 0x40000 64\n",  0, 485.0, 156.461, -1 },
    { "S1.S0_I.CXL_W-nc_push", TL_OPC_ITOMWR,      TL_SOCK_LS, TL_POLICY_NC, "W 0x40000 64\n",  1, 455.0, 197.530, -1 },
    /* path 4 -- the far socket is the home */
    { "S0.S0_I.CXL_R-shared",  TL_OPC_RDSHARED,    TL_SOCK_RS, TL_POLICY_C,  "R 0x40000 8\n",   0, 592.0, 162.170, 102.630 },
    { "S0.S0_I.CXL_R-owned",   TL_OPC_RDOWN,       TL_SOCK_RS, TL_POLICY_C,  "W 0x40000 8\n",   0, 592.0, 159.809, 103.101 },
    { "S0.S0_I.CXL_W-owned",   TL_OPC_RDOWNNODATA, TL_SOCK_RS, TL_POLICY_C,  "W 0x40000 64\n",  0, 593.5, 221.587, 123.224 },
    { "S0.S0_I.CXL_W-nc",      TL_OPC_WOWRINVF,    TL_SOCK_RS, TL_POLICY_NC, "W 0x40000 64\n",  0, 610.0, 278.570,  10.714 },
    { "S0.S0_I.CXL_W-nc_push", TL_OPC_ITOMWR,      TL_SOCK_RS, TL_POLICY_NC, "W 0x40000 64\n",  1, 572.0, 318.913, 122.796 },
};
#define N_A ((int)(sizeof A / sizeof A[0]))

static int within_e2e(double model, double meas)
{
    double tol = meas * 0.10;
    if (tol < 15.0) tol = 15.0;
    double d = model - meas;
    return (d < 0 ? -d : d) <= tol;
}
static int within_res(double model, double meas)
{
    double d = model - meas;
    return (d < 0 ? -d : d) <= 20.0;
}

/* argv[1], when given, is a directory: the table also lands there as
 * anchor.json plus a gate-9 fragment a run's gates.json can be checked against
 * (plan D13: "a flow outside its tolerance is marked anchor=fail with its
 * residual"). */
int main(int argc, char **argv)
{
    const char *out_dir = (argc > 1) ? argv[1] : NULL;
    FILE *js = NULL;
    if (out_dir) {
        char path[512];
        snprintf(path, sizeof path, "%s/anchor.json", out_dir);
        js = fopen(path, "w");
        if (!js) { fprintf(stderr, "tl_anchor_test: cannot write %s\n", path); return 100; }
        fprintf(js, "{\n \"schema_version\": 1,\n \"gate\": 9,\n \"name\": \"low_rate_anchor\",\n"
                    " \"profile\": \"%s\",\n"
                    " \"tolerance\": {\"e2e\": \"max(10%%, 15 ns)\", \"tor_residency_ns\": 20},\n"
                    " \"anchors\": [\n", PROFILE_DIR);
    }
    tl_profile_t prof;
    if (tl_profile_load(&prof, MODULES, HOST_KV, TL_ROUND_NEAREST)) {
        fprintf(stderr, "tl_anchor_test: run me from the repo root; %s must exist\n", MODULES);
        return 100;
    }
    /* Enlarge the SF so a single-operation anchor can never trip a recall. */
    tl_profile_kv_set(&prof, "sf_sets", "2048");
    tl_profile_kv_set(&prof, "sf_ways", "24");

    const int ncha[TL_SOCK_N] = { (int)32, (int)32 }, nimc[TL_SOCK_N] = { 8, 8 };
    printf("tl_anchor_test -- gate 9, model vs measured, one operation at 1 Maccess/s\n");
    printf("profile %s   tolerances: e2e <= max(10%%, 15 ns), TOR residency <= 20 ns (plan D13)\n\n",
           PROFILE_DIR);
    printf("%-24s %-13s %-7s | %8s %8s %8s | %8s %8s %8s | %8s %8s %8s | %s\n",
           "corner", "opcode", "home", "e2e_mdl", "e2e_msr", "resid",
           "Rreq_mdl", "Rreq_msr", "resid", "Rhom_mdl", "Rhom_msr", "resid", "verdict");

    int fails = 0;
    for (int i = 0; i < N_A; i++) {
        const struct anchor *a = &A[i];
        tl_addr_map_t addr;
        if (tl_addr_init(&addr, TL_PMAP_IDENTITY, 4096, 1, 36, ncha, nimc, TL_CHA_MOD, 2048, 256)) {
            fprintf(stderr, "tl_anchor_test: address map init failed\n"); return 100;
        }
        tl_cfg_t c;
        memset(&c, 0, sizeof c);
        c.policy = a->policy; c.home = a->home;
        c.device_cache_bytes = 1u << 20; c.device_ways = 4;
        c.rate_num = 1000000ULL; c.rate_den = 1;
        c.predictor_entries = 1024; c.promotion_threshold = 2; c.counter_max = 3; c.predictor_seed = 11;
        c.max_events_live = 1u << 22; c.max_txns_live = 1u << 20;
        c.nc_push = a->nc_push;

        tl_stats_t *st = tl_stats_new(&prof, &c);
        tl_engine_t *e = st ? tl_engine_new(&c, &prof, &addr, st) : NULL;
        tl_trace_src_t *src = e ? tl_trace_open_synth(a->trace) : NULL;
        if (!src) { fprintf(stderr, "tl_anchor_test: setup failed for %s\n", a->corner); return 100; }
        int rc = tl_engine_run(e, src);
        src->close(src);
        char why[256];
        if (rc || tl_engine_selfcheck(e, why, sizeof why))
            fprintf(stderr, "  !! %s: %s\n", a->corner, rc ? "incomplete" : why);

        char m[48];
        snprintf(m, sizeof m, "txn_%s", tl_opcode_name[a->opc]);
        uint64_t n_txn = tl_stats_count(st, TL_WIN_ISSUE_DRAIN, m);

        double e2e = tl_stats_access_mean_cycles(st, 2) * 1e9 / (double)TL_UNCORE_HZ;
        double rreq = tl_stats_tor_mean_cycles(st, TL_SOCK_LS, TL_TOR_PRQ) * 1e9 / (double)TL_UNCORE_HZ;
        double rhom = tl_stats_tor_mean_cycles(st, a->home, TL_TOR_RRQ) * 1e9 / (double)TL_UNCORE_HZ;

        int ok_e2e = within_e2e(e2e, a->e2e_ns);
        int ok_req = within_res(rreq, a->r_req_ns);
        int ok_hom = (a->r_home_ns < 0) || within_res(rhom, a->r_home_ns);
        if (!ok_e2e) fails++;
        if (!ok_req) fails++;
        if (!ok_hom) fails++;

        printf("%-24s %-13s %-7s | %8.1f %8.1f %+8.1f | %8.1f %8.1f %+8.1f | ",
               a->corner, tl_opcode_name[a->opc], tl_sock_name[a->home],
               e2e, a->e2e_ns, e2e - a->e2e_ns, rreq, a->r_req_ns, rreq - a->r_req_ns);
        /* No RRQ entry exists on a near home, so print "-" rather than a 0.0 that
         * reads like a measurement of zero residency. */
        if (a->r_home_ns < 0) printf("%8s %8s %8s | ", "-", "-", "-");
        else                  printf("%8.1f %8.1f %+8.1f | ", rhom, a->r_home_ns, rhom - a->r_home_ns);
        printf("%s%s%s%s\n",
               ok_e2e ? "" : "E2E_FAIL ", ok_req ? "" : "RREQ_FAIL ", ok_hom ? "" : "RHOME_FAIL ",
               (ok_e2e && ok_req && ok_hom) ? "pass" : "");
        if (js) {
            fprintf(js, "  {\"corner\": \"%s\", \"opcode\": \"%s\", \"home\": \"%s\", \"anchor\": \"%s\",\n"
                        "   \"e2e_model_ns\": %.3f, \"e2e_measured_ns\": %.3f, \"e2e_resid_ns\": %.3f,\n"
                        "   \"r_req_model_ns\": %.3f, \"r_req_measured_ns\": %.3f, \"r_req_resid_ns\": %.3f,\n",
                    a->corner, tl_opcode_name[a->opc], tl_sock_name[a->home],
                    (ok_e2e && ok_req && ok_hom) ? "pass" : "fail",
                    e2e, a->e2e_ns, e2e - a->e2e_ns, rreq, a->r_req_ns, rreq - a->r_req_ns);
            if (a->r_home_ns < 0) fprintf(js, "   \"r_home_model_ns\": null,\n");
            else fprintf(js, "   \"r_home_model_ns\": %.3f, \"r_home_measured_ns\": %.3f, "
                             "\"r_home_resid_ns\": %.3f,\n", rhom, a->r_home_ns, rhom - a->r_home_ns);
            fprintf(js, "   \"e2e\": \"%s\", \"r_req\": \"%s\", \"r_home\": \"%s\"}%s\n",
                    ok_e2e ? "pass" : "fail", ok_req ? "pass" : "fail",
                    a->r_home_ns < 0 ? "na" : (ok_hom ? "pass" : "fail"), i + 1 < N_A ? "," : "");
        }
        if (n_txn != 1)
            printf("%-24s   ** the run produced %llu %s transactions, not 1: the corner is not the one named **\n",
                   "", (unsigned long long)n_txn, tl_opcode_name[a->opc]);

        tl_engine_free(e); tl_stats_free(st); tl_addr_free(&addr);
    }
    if (js) {
        fprintf(js, " ],\n \"comparisons_outside_tolerance\": %d,\n"
                    " \"pass\": %s,\n"
                    " \"note\": \"residuals are reported, never tuned away: no parameter is fitted here\"\n}\n",
                fails, fails ? "false" : "true");
        fclose(js);
    }
    printf("\n%d comparison%s outside the pre-registered tolerance.\n", fails, fails == 1 ? "" : "s");
    printf("Residuals are REPORTED, not tuned away: no parameter is fitted to this table.\n");
    tl_profile_free(&prof);
    return fails;
}
