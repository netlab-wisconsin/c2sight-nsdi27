/* tl_sim.c — the Track-less trace-driven C model, as a run.
 *
 * Design spec:    doc/specs/2026-09-08-track-less-trace-sim-ds.zh.md
 * Execution sheet: doc/specs/2026-09-08-track-less-trace-sim-plan.zh.md
 * Results:        doc/opened_issues/track_less_trace_sim/README.md
 *
 * OFFLINE.  Nothing here opens the FPGA, reads an MSR or programs a counter,
 * so exp_init's preflight is `NULL` -- "check nothing" -- and the whole binary
 * runs unprivileged inside `make check`.
 *
 * One invocation is ONE cell of the ds s4.1 matrix: one policy, one device
 * cache size, one issue rate, one home.  Everything that decided the numbers
 * goes into manifest.json and raw/, because a result.csv without the profile,
 * the flow table and the assumption list beside it cannot be audited.
 *
 * Exit status: 0 complete, 1 error, 2 the trace could not be read (or failed
 * its gate), 3 an operation cap fired and the run is INCOMPLETE. */
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/resource.h>
#include <time.h>

#include "exp.h"
#include "platform/plat_cli.h"
#include "platform/plat_report.h"

#include "tl_engine.h"
#include "tl_flows.h"
#include "tl_profile.h"
#include "tl_stats.h"
#include "tl_trace.h"

/* ------------------------------------------------------------------ opts */

static const char *o_profile = NULL, *o_trace = NULL, *o_synth = NULL;
static const char *o_policy = NULL, *o_home = NULL;
static const char *o_issue_clock = "memory_access", *o_rounding = "nearest";
static const char *o_workload = NULL, *o_roi = NULL, *o_run_id = NULL;
static long long o_cache_bytes = 0, o_rate = 0, o_rate_den = 1;
static long long o_pred_entries = 0, o_pred_thresh = -1, o_counter_max = 0, o_pred_seed = -1;
static long long o_pred_epoch_cycles = -1;
static long long o_max_events = 0, o_max_txns = 0, o_events_sample = 0;
static int o_nc_push = 0;

static const plat_opt_t OPTS[] = {
    { "profile",             PLAT_OPT_STR, &o_profile,     "directory holding modules.csv and host_profile.kv (required)" },
    { "trace",               PLAT_OPT_STR, &o_trace,       "tlt v1 trace directory (Task 16); mutually exclusive with --trace-synth" },
    { "trace-synth",         PLAT_OPT_STR, &o_synth,       "synthetic trace text; '\\n' is a line break" },
    { "policy",              PLAT_OPT_STR, &o_policy,      "nc | c | mix (required)" },
    { "home",                PLAT_OPT_STR, &o_home,        "LS | RS (required)" },
    { "cache-bytes",         PLAT_OPT_U64, &o_cache_bytes, "device_cache_bytes; 64 * ways * a power of two (required)" },
    { "rate",                PLAT_OPT_U64, &o_rate,        "issue rate numerator, in access/s (required)" },
    { "rate-den",            PLAT_OPT_U64, &o_rate_den,    "issue rate denominator (default 1)" },
    { "issue-clock",         PLAT_OPT_STR, &o_issue_clock, "memory_access (default) | instruction" },
    { "workload-id",         PLAT_OPT_STR, &o_workload,    "result.csv workload_id (default: synth or the trace dir name)" },
    { "roi-id",              PLAT_OPT_STR, &o_roi,         "result.csv roi_id" },
    { "run-id",              PLAT_OPT_STR, &o_run_id,      "result.csv run_id (default: policy_cache_rate_home)" },
    { "latency-rounding",    PLAT_OPT_STR, &o_rounding,    "nearest (default) | up | down" },
    { "predictor-entries",   PLAT_OPT_U64, &o_pred_entries,   "mix only; default from host_profile.kv" },
    { "promotion-threshold", PLAT_OPT_U64, &o_pred_thresh,    "mix only; default from host_profile.kv" },
    { "counter-max",         PLAT_OPT_U64, &o_counter_max,    "mix only; default from host_profile.kv" },
    { "predictor-seed",      PLAT_OPT_U64, &o_pred_seed,      "mix only; default from host_profile.kv" },
    { "predictor-epoch-cycles", PLAT_OPT_U64, &o_pred_epoch_cycles, "mix only; 0 = never reset" },
    { "nc-push",             PLAT_OPT_FLAG, &o_nc_push,    "write-policy sensitivity: ItoMWr instead of a full-line WOWrInvF" },
    { "max-events-live",     PLAT_OPT_U64, &o_max_events,  "operation cap; default 2^26" },
    { "max-txns-live",       PLAT_OPT_U64, &o_max_txns,    "operation cap; default 2^24" },
    { "events-sample",       PLAT_OPT_U64, &o_events_sample, "write every n-th node completion to raw/events_sample.csv (0 = off)" },
    { NULL, 0, NULL, NULL }
};

/* ------------------------------------------------------------------ util */

static int name_to_policy(const char *s, tl_policy_t *out)
{
    for (int i = 0; i < 3; i++) if (!strcmp(s, tl_policy_name[i])) { *out = (tl_policy_t)i; return 0; }
    return -1;
}
static int name_to_sock(const char *s, tl_sock_t *out)
{
    for (int i = 0; i < TL_SOCK_N; i++) if (!strcmp(s, tl_sock_name[i])) { *out = (tl_sock_t)i; return 0; }
    return -1;
}
static int name_to_round(const char *s, tl_round_t *out)
{
    for (int i = 0; i < 3; i++) if (!strcmp(s, tl_round_name[i])) { *out = (tl_round_t)i; return 0; }
    return -1;
}

/* "a\nb" (two characters backslash n) -> a real newline. */
static char *unescape(const char *s)
{
    size_t n = strlen(s);
    char *o = (char *)malloc(n + 2);
    if (!o) return NULL;
    size_t j = 0;
    for (size_t i = 0; i < n; i++) {
        if (s[i] == '\\' && i + 1 < n && s[i + 1] == 'n') { o[j++] = '\n'; i++; }
        else o[j++] = s[i];
    }
    if (!j || o[j - 1] != '\n') o[j++] = '\n';
    o[j] = 0;
    return o;
}

static uint64_t kv_u64_or(const tl_profile_t *p, const char *key, uint64_t dflt)
{
    uint64_t v;
    return tl_profile_kv_u64(p, key, &v) == 0 ? v : dflt;
}

static const char *base_name(const char *path)
{
    const char *b = strrchr(path, '/');
    while (b && b[1] == 0 && b != path) {          /* a trailing slash names the directory above */
        char *tmp = NULL; (void)tmp;
        break;
    }
    return b && b[1] ? b + 1 : path;
}

/* Every profile row that is not a measurement, joined for the manifest. */
static void assumptions_of(const tl_profile_t *p, char *buf, size_t cap)
{
    size_t used = 0;
    buf[0] = 0;
    for (size_t i = 0; i < p->n_rows; i++) {
        const tl_mod_row_t *r = &p->rows[i];
        if (strcmp(r->evidence, TL_EV_ASSUMED) && strcmp(r->evidence, TL_EV_UNKNOWN)) continue;
        int n = snprintf(buf + used, cap - used, "%s%s/%s=%s",
                         used ? ";" : "", r->module_id, r->operation, r->evidence);
        if (n < 0 || (size_t)n >= cap - used) { snprintf(buf + used, cap - used, "%s...", used ? ";" : ""); return; }
        used += (size_t)n;
    }
}

int main(int argc, char **argv)
{
    struct timespec t_start;
    clock_gettime(CLOCK_MONOTONIC, &t_start);

    exp_ctx_t *ctx = exp_init(argc, argv, "tl_sim",
                              "Track-less trace-driven C model (ds 2026-09-08); offline, no hardware",
                              OPTS, NULL);
    if (!ctx) return 1;
    plat_report_t *rep = ctx->rep;

    tl_policy_t policy; tl_sock_t home; tl_round_t rounding;
    if (!o_profile || !o_policy || !o_home || !o_cache_bytes || !o_rate) {
        plat_report_say(rep, "tl_sim: --profile, --policy, --home, --cache-bytes and --rate are all required\n");
        exp_finish(ctx); return 1;
    }
    if (name_to_policy(o_policy, &policy) || name_to_sock(o_home, &home) ||
        name_to_round(o_rounding, &rounding)) {
        plat_report_say(rep, "tl_sim: --policy / --home / --latency-rounding out of range\n");
        exp_finish(ctx); return 1;
    }
    if (o_trace && o_synth) {
        plat_report_say(rep, "tl_sim: --trace and --trace-synth are mutually exclusive\n");
        exp_finish(ctx); return 1;
    }
    int issue_instr = !strcmp(o_issue_clock, "instruction");
    if (!issue_instr && strcmp(o_issue_clock, "memory_access")) {
        plat_report_say(rep, "tl_sim: --issue-clock must be memory_access or instruction\n");
        exp_finish(ctx); return 1;
    }

    char modules_csv[512], host_kv[512];
    snprintf(modules_csv, sizeof modules_csv, "%s/modules.csv", o_profile);
    snprintf(host_kv, sizeof host_kv, "%s/host_profile.kv", o_profile);
    tl_profile_t prof;
    if (tl_profile_load(&prof, modules_csv, host_kv, rounding)) { exp_finish(ctx); return 1; }
    if (tl_flows_validate()) {
        plat_report_say(rep, "tl_sim: the flow table does not validate\n");
        tl_profile_free(&prof); exp_finish(ctx); return 1;
    }

    /* CLI overrides land in the kv so the manifest shows what actually ran. */
    char tmp[32];
    if (o_pred_entries)      { snprintf(tmp, sizeof tmp, "%lld", o_pred_entries);      tl_profile_kv_set(&prof, "predictor_entries", tmp); }
    if (o_pred_thresh >= 0)  { snprintf(tmp, sizeof tmp, "%lld", o_pred_thresh);       tl_profile_kv_set(&prof, "promotion_threshold", tmp); }
    if (o_counter_max)       { snprintf(tmp, sizeof tmp, "%lld", o_counter_max);       tl_profile_kv_set(&prof, "counter_max", tmp); }
    if (o_pred_seed >= 0)    { snprintf(tmp, sizeof tmp, "%lld", o_pred_seed);         tl_profile_kv_set(&prof, "predictor_seed", tmp); }
    if (o_pred_epoch_cycles >= 0) { snprintf(tmp, sizeof tmp, "%lld", o_pred_epoch_cycles); tl_profile_kv_set(&prof, "predictor_epoch_cycles", tmp); }

    tl_cfg_t cfg;
    memset(&cfg, 0, sizeof cfg);
    cfg.policy = policy; cfg.home = home;
    cfg.device_cache_bytes = (uint64_t)o_cache_bytes;
    cfg.device_ways = (uint32_t)kv_u64_or(&prof, "device_ways", 4);
    cfg.rate_num = (uint64_t)o_rate; cfg.rate_den = (uint64_t)(o_rate_den > 0 ? o_rate_den : 1);
    cfg.issue_clock_instruction = issue_instr;
    cfg.predictor_entries = kv_u64_or(&prof, "predictor_entries", 1024);
    cfg.promotion_threshold = kv_u64_or(&prof, "promotion_threshold", 2);
    cfg.counter_max = kv_u64_or(&prof, "counter_max", 3);
    cfg.predictor_seed = kv_u64_or(&prof, "predictor_seed", 1);
    cfg.predictor_epoch_ticks = (tl_tick_t)kv_u64_or(&prof, "predictor_epoch_cycles", 0) * TL_TICKS_PER_CYCLE;
    cfg.max_events_live = o_max_events ? (uint64_t)o_max_events : (1ULL << 26);
    cfg.max_txns_live = o_max_txns ? (uint64_t)o_max_txns : (1ULL << 24);
    cfg.nc_push = o_nc_push;
    cfg.events_sample = (uint64_t)o_events_sample;

    char run_id[192];
    if (o_run_id) snprintf(run_id, sizeof run_id, "%s", o_run_id);
    else snprintf(run_id, sizeof run_id, "%s_%lluB_%llu_%s", tl_policy_name[policy],
                  (unsigned long long)cfg.device_cache_bytes, (unsigned long long)cfg.rate_num,
                  tl_sock_name[home]);
    const char *workload = o_workload ? o_workload : (o_trace ? base_name(o_trace) : "synth");
    const char *roi = o_roi ? o_roi : (o_trace ? "full" : "synth");

    /* ------------------------------------------------------------ manifest */
    const tl_mod_row_t *dl = tl_profile_find(&prof, "dev_lookup", "lookup", TL_SOCK_LS);
    const tl_mod_row_t *di = tl_profile_find(&prof, "dev_install", "install", TL_SOCK_LS);
    int ideal_device = dl && di && dl->latency_ticks == 0 && di->latency_ticks == 0;
    char assume[2048];
    assumptions_of(&prof, assume, sizeof assume);

    plat_report_kv(rep, "run_id", "%s", run_id);
    plat_report_kv(rep, "workload_id", "%s", workload);
    plat_report_kv(rep, "roi_id", "%s", roi);
    plat_report_kv(rep, "profile_dir", "%s", o_profile);
    plat_report_kv(rep, "profile_id", "%s", tl_profile_kv(&prof, "profile_id") ? tl_profile_kv(&prof, "profile_id") : "?");
    plat_report_kv(rep, "modules_hash", "%016llx", (unsigned long long)prof.modules_hash);
    plat_report_kv(rep, "host_kv_hash", "%016llx", (unsigned long long)prof.host_kv_hash);
    plat_report_kv(rep, "kv_overrides", "%s", prof.kv_overrides);
    plat_report_kv_int(rep, "ticks_per_cycle", (long long)TL_TICKS_PER_CYCLE);
    plat_report_kv_int(rep, "uncore_clock_hz", (long long)TL_UNCORE_HZ);
    plat_report_kv(rep, "latency_rounding", "%s", tl_round_name[rounding]);
    plat_report_kv(rep, "policy", "%s", tl_policy_name[policy]);
    plat_report_kv(rep, "home", "%s", tl_sock_name[home]);
    plat_report_kv(rep, "issue_clock", "%s", o_issue_clock);
    plat_report_kv_int(rep, "issue_width", 1);
    plat_report_kv_int(rep, "issue_rate_num", (long long)cfg.rate_num);
    plat_report_kv_int(rep, "issue_rate_den", (long long)cfg.rate_den);
    plat_report_kv(rep, "issue_rate_unit", "%s", issue_instr ? "instruction/s" : "access/s");
    plat_report_kv_int(rep, "device_cache_bytes", (long long)cfg.device_cache_bytes);
    plat_report_kv_int(rep, "device_ways", (long long)cfg.device_ways);
    plat_report_kv(rep, "device_replacement", "%s", tl_profile_kv(&prof, "device_replacement") ? tl_profile_kv(&prof, "device_replacement") : "lru");
    plat_report_kv_int(rep, "n_cha_ls", (long long)kv_u64_or(&prof, "n_cha_ls", 0));
    plat_report_kv_int(rep, "n_cha_rs", (long long)kv_u64_or(&prof, "n_cha_rs", 0));
    plat_report_kv_int(rep, "n_imc_ls", (long long)kv_u64_or(&prof, "n_imc_ls", 0));
    plat_report_kv_int(rep, "n_imc_rs", (long long)kv_u64_or(&prof, "n_imc_rs", 0));
    plat_report_kv(rep, "imc_map", "%s", "(sim_pa / imc_interleave_bytes) % n_imc[home]");
    /* ds s7.3: a TOR total without the sharing relation is not enough. */
    plat_report_kv(rep, "tor_pools", "%s",
                   "PRQ, RRQ and IPQ are three SEPARATE unbounded pools per socket x CHA; "
                   "no pool is shared between classes and none has a capacity reference in v1");
    plat_report_kv_int(rep, "sf_sets", (long long)kv_u64_or(&prof, "sf_sets", 0));
    plat_report_kv_int(rep, "sf_ways", (long long)kv_u64_or(&prof, "sf_ways", 0));
    plat_report_kv(rep, "sf_replacement", "%s", tl_profile_kv(&prof, "sf_replacement") ? tl_profile_kv(&prof, "sf_replacement") : "?");
    plat_report_kv_int(rep, "sf_seed", (long long)kv_u64_or(&prof, "sf_seed", 0));
    plat_report_kv_int(rep, "llc_sets", (long long)kv_u64_or(&prof, "llc_sets", 0));
    plat_report_kv_int(rep, "llc_ways", (long long)kv_u64_or(&prof, "llc_ways", 0));
    plat_report_kv(rep, "llc_replacement", "%s", tl_profile_kv(&prof, "llc_replacement") ? tl_profile_kv(&prof, "llc_replacement") : "?");
    plat_report_kv(rep, "page_map", "%s", tl_profile_kv(&prof, "page_map") ? tl_profile_kv(&prof, "page_map") : "?");
    plat_report_kv_int(rep, "page_bytes", (long long)kv_u64_or(&prof, "page_bytes", 4096));
    plat_report_kv_int(rep, "page_seed", (long long)kv_u64_or(&prof, "page_seed", 1));
    plat_report_kv_int(rep, "pa_bits", (long long)kv_u64_or(&prof, "pa_bits", 36));
    plat_report_kv(rep, "cha_map", "%s", tl_profile_kv(&prof, "cha_map") ? tl_profile_kv(&prof, "cha_map") : "?");
    plat_report_kv_int(rep, "cha_seed", (long long)kv_u64_or(&prof, "cha_seed", 1));
    plat_report_kv(rep, "sf_set_map", "%s", tl_profile_kv(&prof, "sf_set_map") ? tl_profile_kv(&prof, "sf_set_map") : "mod");
    plat_report_kv_int(rep, "imc_interleave_bytes", (long long)kv_u64_or(&prof, "imc_interleave_bytes", 256));
    plat_report_kv(rep, "addr_seed_note", "%s",
                   "v1 tl_addr takes ONE seed; page_seed is used and cha_seed must match it");
    plat_report_kv_int(rep, "predictor_entries", (long long)cfg.predictor_entries);
    plat_report_kv_int(rep, "promotion_threshold", (long long)cfg.promotion_threshold);
    plat_report_kv_int(rep, "counter_max", (long long)cfg.counter_max);
    plat_report_kv_int(rep, "predictor_seed", (long long)cfg.predictor_seed);
    plat_report_kv_int(rep, "predictor_epoch_cycles", (long long)kv_u64_or(&prof, "predictor_epoch_cycles", 0));
    plat_report_kv(rep, "predictor_epoch_clock", "%s", tl_profile_kv(&prof, "predictor_epoch_clock") ? tl_profile_kv(&prof, "predictor_epoch_clock") : "uncore");
    plat_report_kv(rep, "initial_host_private_state", "I");
    plat_report_kv(rep, "same_address_rule", "serialize_per_line_v1");
    plat_report_kv(rep, "recall_rule", "%s",
                   "host recalls and LLC writebacks bypass the per-line chain (ds s3.2.1 anti-deadlock)");
    plat_report_kv(rep, "transport_mode", "%s", tl_profile_kv(&prof, "transport_mode") ? tl_profile_kv(&prof, "transport_mode") : "delay_only");
    plat_report_kv(rep, "tor_capacity_mode", "%s", tl_profile_kv(&prof, "tor_capacity_mode") ? tl_profile_kv(&prof, "tor_capacity_mode") : "unbounded");
    plat_report_kv_bool(rep, "ideal_device", ideal_device);
    plat_report_kv_bool(rep, "nc_push", cfg.nc_push);
    plat_report_kv_int(rep, "max_events_live", (long long)cfg.max_events_live);
    plat_report_kv_int(rep, "max_txns_live", (long long)cfg.max_txns_live);
    plat_report_kv_int(rep, "n_flows", tl_flows_count());
    plat_report_kv(rep, "assumptions", "%s", assume);

    /* The eviction destinations are baked into the flow table (D11), not read
     * at run time.  A profile that says something else would otherwise be
     * accepted and quietly produce the main-line numbers. */
    {
        static const struct { const char *k, *v; } DST[] = {
            { "evict_dst_dirty_near", "llc" }, { "evict_dst_clean_near", "llc" },
            { "evict_dst_dirty_far",  "dram" }, { "evict_dst_clean_far",  "llc" },
            { "recall_dirty_dst",     "llc" },
        };
        for (size_t i = 0; i < sizeof DST / sizeof DST[0]; i++) {
            const char *got = tl_profile_kv(&prof, DST[i].k);
            if (got && strcmp(got, DST[i].v)) {
                plat_report_say(rep, "tl_sim: %s=%s, but the v1 flow table implements '%s'. "
                                     "The destination is a flow-table property, not a run-time switch "
                                     "(D11) -- change tl_flows.c, not the profile.\n",
                                DST[i].k, got, DST[i].v);
                tl_profile_free(&prof); exp_finish(ctx); return 1;
            }
        }
    }

    tl_profile_emit(&prof, rep);
    uint64_t flows_hash = 0;
    {
        FILE *fj = plat_report_raw(rep, "flows.json");
        if (fj) tl_flows_emit_json(fj);
        /* hash the emitted text itself, so the manifest pins the exact table */
        FILE *mem = tmpfile();
        if (mem) {
            tl_flows_emit_json(mem);
            long n = ftell(mem);
            rewind(mem);
            char *b = (char *)malloc((size_t)(n > 0 ? n : 1));
            if (b && n > 0 && fread(b, 1, (size_t)n, mem) == (size_t)n)
                flows_hash = tl_fnv1a_bytes(b, (size_t)n);
            free(b);
            fclose(mem);
        }
    }
    plat_report_kv(rep, "flows_hash", "%016llx", (unsigned long long)flows_hash);

    if (ctx->dry_run) {
        /* Same eleven-element shape as a real run, so one reader parses both. */
        FILE *g = plat_report_raw(rep, "gates.json");
        if (g) {
            static const char *const NAME[12] = { "",
                "trace_integrity", "equal_work", "fifo_contract", "conservation",
                "time_and_causality", "cache_tracking", "area_identity", "profile_traceability",
                "low_rate_anchor", "output_reporting", "architecture_and_clocks" };
            fprintf(g, "[\n");
            for (int i = 1; i <= 11; i++) {
                if (i == 8)
                    fprintf(g, "  {\"gate\": 8, \"name\": \"profile_traceability\", \"pass\": true, "
                               "\"detail\": \"%zu module rows loaded, %d flows validated, every assumed or "
                               "unknown row listed in manifest.assumptions\"}", prof.n_rows, tl_flows_count());
                else
                    fprintf(g, "  {\"gate\": %d, \"name\": \"%s\", \"pass\": null, "
                               "\"detail\": \"a dry run simulates nothing\"}", i, NAME[i]);
                fprintf(g, "%s\n", i == 11 ? "" : ",");
            }
            fprintf(g, "]\n");
        }
        plat_report_kv_bool(rep, "dry_run", 1);
        /* An EMPTY result.csv is indistinguishable from a run that produced
         * nothing; a header-only one says which it was. */
        plat_report_csv_header(rep,
            "schema_version,run_id,workload_id,roi_id,policy,device_cache_bytes,issue_clock,"
            "issue_rate_num,issue_rate_den,issue_rate_unit,uncore_clock_hz,home,window,socket,"
            "instance,txn_class,metric,value,unit,evidence,gate_flags");
        plat_report_say(rep, "tl_sim: dry run -- profile loaded, flow table validated, nothing simulated\n");
        plat_report_say(rep, "  profile      %s (%zu rows, %zu keys)\n", o_profile, prof.n_rows, prof.n_kv);
        plat_report_say(rep, "  flows        %d\n", tl_flows_count());
        plat_report_say(rep, "  ideal_device %s\n", ideal_device ? "true" : "false");
        tl_profile_free(&prof);
        return exp_finish(ctx) ? 1 : 0;
    }

    /* --------------------------------------------------------- the trace */
    char *synth_text = NULL;
    tl_trace_src_t *src = NULL;
    tl_trace_info_t tinfo;
    memset(&tinfo, 0, sizeof tinfo);
    if (o_trace) {
        /* Task 16: verify first (gate 1, ds s5.3 #1), then open.  A failed
         * verify is exit 2 with the reason in gates.json AND report.txt. */
        errno = 0;
        int vrc = tl_trace_verify_dir(o_trace, &tinfo);
        if (vrc == 0) { errno = 0; src = tl_trace_open_file(o_trace); }
        if (vrc || !src) {
            int e = errno;
            const char *whyv = tinfo.gate1_why[0] ? tinfo.gate1_why : strerror(e);
            plat_report_say(rep, "tl_sim: trace %s refused: %s (%s)\n", o_trace, whyv, strerror(e));
            plat_report_kv(rep, "trace_dir", "%s", o_trace);
            plat_report_kv_bool(rep, "trace_gate1", 0);
            plat_report_kv(rep, "trace_gate1_why", "%s", whyv);
            FILE *g = plat_report_raw(rep, "gates.json");
            if (g) {
                fprintf(g, "[\n {\"gate\": 1, \"name\": \"trace_integrity\", \"pass\": false,\n  \"detail\": ");
                fputc('"', g);
                for (const char *c = whyv; *c; c++) { if (*c == '"' || *c == '\\') fputc('\\', g); fputc(*c, g); }
                fprintf(g, "}\n]\n");
            }
            tl_profile_free(&prof); exp_finish(ctx); return 2;
        }
        plat_report_kv(rep, "trace_dir", "%s", o_trace);
        plat_report_kv(rep, "trace_id", "%s", base_name(o_trace));
        {
            char p_trace[1024];
            snprintf(p_trace, sizeof p_trace, "%s/trace.tlt.zst", o_trace);
            plat_report_kv(rep, "trace_file_fnv1a64", "%016llx", (unsigned long long)tl_fnv1a_file(p_trace));
        }
        plat_report_kv(rep, "trace_payload_fnv1a64", "%016llx", (unsigned long long)tinfo.payload_fnv1a64);
        plat_report_kv_int(rep, "trace_records_mem", (long long)tinfo.records_mem);
        plat_report_kv_int(rep, "trace_n_instructions", (long long)tinfo.n_instructions);
        plat_report_kv_int(rep, "trace_unsupported_in_roi", (long long)tinfo.unsupported_in_roi);
        plat_report_kv_bool(rep, "trace_gate1", 1);
        /* raw/trace_manifest.json: the producer's manifest, byte for byte (no
         * JSON parsing in C); raw/trace_loader.kv: what this pass saw. */
        {
            char p_in[1024]; snprintf(p_in, sizeof p_in, "%s/trace_manifest.json", o_trace);
            FILE *in = fopen(p_in, "rb");
            FILE *out = plat_report_raw(rep, "trace_manifest.json");
            if (in && out) { char buf[8192]; size_t n; while ((n = fread(buf, 1, sizeof buf, in)) > 0) fwrite(buf, 1, n, out); }
            if (in) fclose(in);
            if (!in) plat_report_say(rep, "tl_sim: note: %s has no trace_manifest.json to copy\n", o_trace);
            FILE *lk = plat_report_raw(rep, "trace_loader.kv");
            if (lk) {
                fprintf(lk, "trace_dir=%s\nrecords_total=%llu\nrecords_mem=%llu\nrecords_fence=%llu\nrecords_syscall=%llu\n"
                            "records_escape=%llu\nrecords_roi_begin=%llu\nrecords_roi_end=%llu\nfirst_instruction_seq_abs=%llu\n"
                            "last_instruction_seq_abs=%llu\nn_instructions=%llu\npayload_fnv1a64=0x%016llx\nunsupported_in_roi=%llu\n"
                            "roi_complete=%d\nvcpus_multi_seen=%d\ngate1=pass\n",
                        o_trace, (unsigned long long)tinfo.records_total, (unsigned long long)tinfo.records_mem,
                        (unsigned long long)tinfo.records_fence, (unsigned long long)tinfo.records_syscall,
                        (unsigned long long)tinfo.records_escape, (unsigned long long)tinfo.records_roi_begin,
                        (unsigned long long)tinfo.records_roi_end, (unsigned long long)tinfo.first_instruction_seq_abs,
                        (unsigned long long)tinfo.last_instruction_seq_abs, (unsigned long long)tinfo.n_instructions,
                        (unsigned long long)tinfo.payload_fnv1a64, (unsigned long long)tinfo.unsupported_in_roi,
                        tinfo.roi_complete, tinfo.vcpus_multi_seen);
            }
        }
    } else if (o_synth) {
        synth_text = unescape(o_synth);
        if (!synth_text) { tl_profile_free(&prof); exp_finish(ctx); return 1; }
        src = tl_trace_open_synth(synth_text);
        if (!src) {
            plat_report_say(rep, "tl_sim: the synthetic trace text could not be opened\n");
            free(synth_text); tl_profile_free(&prof); exp_finish(ctx); return 1;
        }
        plat_report_kv(rep, "trace_hash", "%016llx",
                       (unsigned long long)tl_fnv1a_bytes(synth_text, strlen(synth_text)));
    } else {
        plat_report_say(rep, "tl_sim: one of --trace or --trace-synth is required\n");
        tl_profile_free(&prof); exp_finish(ctx); return 1;
    }

    /* ------------------------------------------------------ address map */
    tl_addr_map_t addr;
    {
        const char *pm = tl_profile_kv(&prof, "page_map");
        const char *cm = tl_profile_kv(&prof, "cha_map");
        tl_pmap_mode_t pmap = (pm && !strcmp(pm, "hash")) ? TL_PMAP_HASH : TL_PMAP_IDENTITY;
        tl_cha_mode_t cmode = (cm && !strcmp(cm, "hashmod")) ? TL_CHA_HASHMOD
                            : (cm && !strcmp(cm, "measured")) ? TL_CHA_MEASURED : TL_CHA_MOD;
        if (cmode == TL_CHA_MEASURED) {
            plat_report_say(rep, "tl_sim: cha_map=measured needs a frozen plat_addr_map, which v1 does not load\n");
            src->close(src); free(synth_text); tl_profile_free(&prof); exp_finish(ctx); return 1;
        }
        int ncha[TL_SOCK_N] = { (int)kv_u64_or(&prof, "n_cha_ls", 0), (int)kv_u64_or(&prof, "n_cha_rs", 0) };
        int nimc[TL_SOCK_N] = { (int)kv_u64_or(&prof, "n_imc_ls", 0), (int)kv_u64_or(&prof, "n_imc_rs", 0) };
        if (tl_addr_init(&addr, pmap, kv_u64_or(&prof, "page_bytes", 4096),
                         kv_u64_or(&prof, "page_seed", 1), (int)kv_u64_or(&prof, "pa_bits", 36),
                         ncha, nimc, cmode, (uint32_t)kv_u64_or(&prof, "sf_sets", 2048),
                         (uint32_t)kv_u64_or(&prof, "imc_interleave_bytes", 256))) {
            plat_report_say(rep, "tl_sim: the address map could not be built from host_profile.kv\n");
            src->close(src); free(synth_text); tl_profile_free(&prof); exp_finish(ctx); return 1;
        }
    }

    /* ------------------------------------------------------------- run */
    tl_stats_t *st = tl_stats_new(&prof, &cfg);
    tl_engine_t *e = st ? tl_engine_new(&cfg, &prof, &addr, st) : NULL;
    if (!e) {
        plat_report_say(rep, "tl_sim: the engine could not be built (check the geometry keys)\n");
        if (st) tl_stats_free(st);
        src->close(src); tl_addr_free(&addr); free(synth_text); tl_profile_free(&prof);
        exp_finish(ctx); return 1;
    }
    if (cfg.events_sample) tl_engine_set_events_csv(e, plat_report_raw(rep, "events_sample.csv"));

    int rc = tl_engine_run(e, src);
    char why[256] = "";
    int sc = (rc >= 0) ? tl_engine_selfcheck(e, why, sizeof why) : 1;
    if (rc < 0 && !why[0]) snprintf(why, sizeof why, "the engine stopped with an error");

    /* --------------------------------------------------------- artifacts */
    if (!o_trace) {                      /* a real trace's manifest was copied byte for byte above */
        FILE *tm = plat_report_raw(rep, "trace_manifest.json");
        if (tm)
            fprintf(tm, "{\n \"schema_version\": 1,\n \"source\": \"%s\",\n \"path\": \"%s\",\n"
                        " \"n_accesses\": %llu,\n \"n_line_accesses\": %llu,\n \"n_instructions\": %llu,\n"
                        " \"unsupported_ops\": 0\n}\n",
                    o_trace ? "tlt_v1" : "synth", o_trace ? o_trace : "(inline)",
                    (unsigned long long)src->n_accesses, (unsigned long long)src->n_line_accesses,
                    (unsigned long long)src->n_instructions);
    }
    if (o_trace) {
        char d[192];
        snprintf(d, sizeof d, "tlt v1 %s: %llu mem records, %llu instructions, fnv %016llx == plugin_counts.kv, unsupported 0",
                 base_name(o_trace), (unsigned long long)tinfo.records_mem, (unsigned long long)tinfo.n_instructions,
                 (unsigned long long)tinfo.payload_fnv1a64);
        tl_stats_set_trace_gate(st, 1, d);
    }
    tl_stats_write(st, rep, run_id, workload, roi);
    tl_stats_write_gates(st, rep, rc == 0, why);
    tl_stats_write_module_counters(st, rep);

    struct rusage ru;
    getrusage(RUSAGE_SELF, &ru);
    struct timespec t_end;
    clock_gettime(CLOCK_MONOTONIC, &t_end);
    double wall = (double)(t_end.tv_sec - t_start.tv_sec) + 1e-9 * (double)(t_end.tv_nsec - t_start.tv_nsec);

    plat_report_kv_int(rep, "t_issue_end_tick", (long long)tl_engine_t_issue_end(e));
    plat_report_kv_int(rep, "t_drain_end_tick", (long long)tl_engine_t_drain_end(e));
    plat_report_kv_int(rep, "peak_events_live", (long long)tl_engine_peak_events(e));
    plat_report_kv_int(rep, "peak_txns_live", (long long)tl_engine_peak_txns(e));
    plat_report_kv_int(rep, "peak_rss_kb", (long long)ru.ru_maxrss);
    plat_report_kv_dbl(rep, "wall_time_s", wall);
    plat_report_kv_bool(rep, "incomplete", rc == 1);
    plat_report_kv_bool(rep, "selfcheck_pass", sc == 0);
    plat_report_kv(rep, "selfcheck_why", "%s", why);
    plat_report_kv_int(rep, "trace_accesses", (long long)src->n_accesses);
    plat_report_kv_int(rep, "trace_line_accesses", (long long)src->n_line_accesses);
    plat_report_kv_int(rep, "trace_instructions", (long long)src->n_instructions);

    /* ----------------------------------------------------------- report */
    plat_report_say(rep, "tl_sim %s  policy=%s home=%s cache=%llu B rate=%llu/%llu %s\n",
                    run_id, tl_policy_name[policy], tl_sock_name[home],
                    (unsigned long long)cfg.device_cache_bytes,
                    (unsigned long long)cfg.rate_num, (unsigned long long)cfg.rate_den,
                    issue_instr ? "instruction/s" : "access/s");
    plat_report_say(rep, "  profile      %s  (%zu rows, ideal_device=%s)\n",
                    o_profile, prof.n_rows, ideal_device ? "true" : "false");
    plat_report_say(rep, "  trace        %s  %llu accesses / %llu line accesses\n",
                    workload, (unsigned long long)src->n_accesses,
                    (unsigned long long)src->n_line_accesses);
    plat_report_say(rep, "  issue end    %.1f ns   drain end %.1f ns\n",
                    tl_ticks_to_ns(tl_engine_t_issue_end(e)), tl_ticks_to_ns(tl_engine_t_drain_end(e)));
    plat_report_say(rep, "  accesses     issued %llu  completed %llu\n",
                    (unsigned long long)tl_stats_count(st, TL_WIN_ISSUE_DRAIN, "issued_accesses"),
                    (unsigned long long)tl_stats_count(st, TL_WIN_ISSUE_DRAIN, "completed_accesses"));
    plat_report_say(rep, "  device       ready_hit %llu  pending_hit %llu  fill %llu  upgrade %llu\n",
                    (unsigned long long)tl_stats_count(st, TL_WIN_ISSUE_DRAIN, "ready_hit"),
                    (unsigned long long)tl_stats_count(st, TL_WIN_ISSUE_DRAIN, "pending_hit"),
                    (unsigned long long)tl_stats_count(st, TL_WIN_ISSUE_DRAIN, "fill"),
                    (unsigned long long)tl_stats_count(st, TL_WIN_ISSUE_DRAIN, "upgrade"));
    plat_report_say(rep, "  eviction     clean %llu  dirty %llu  sf_recall %llu\n",
                    (unsigned long long)tl_stats_count(st, TL_WIN_ISSUE_DRAIN, "clean_evict"),
                    (unsigned long long)tl_stats_count(st, TL_WIN_ISSUE_DRAIN, "dirty_evict"),
                    (unsigned long long)tl_stats_count(st, TL_WIN_ISSUE_DRAIN, "txn_SfRecall"));
    plat_report_say(rep, "  host SF      lookup %llu  insert %llu  update %llu  remove %llu  eviction %llu\n",
                    (unsigned long long)tl_stats_count(st, TL_WIN_ISSUE_DRAIN, "sf_lookup"),
                    (unsigned long long)tl_stats_count(st, TL_WIN_ISSUE_DRAIN, "sf_insert"),
                    (unsigned long long)tl_stats_count(st, TL_WIN_ISSUE_DRAIN, "sf_update"),
                    (unsigned long long)tl_stats_count(st, TL_WIN_ISSUE_DRAIN, "sf_remove"),
                    (unsigned long long)tl_stats_count(st, TL_WIN_ISSUE_DRAIN, "sf_eviction"));
    plat_report_say(rep, "  host memory  dir_lookup %llu  dir_update %llu  imc_read %llu  imc_write %llu\n",
                    (unsigned long long)tl_stats_count(st, TL_WIN_ISSUE_DRAIN, "dir_lookup"),
                    (unsigned long long)tl_stats_count(st, TL_WIN_ISSUE_DRAIN, "dir_update"),
                    (unsigned long long)tl_stats_count(st, TL_WIN_ISSUE_DRAIN, "imc_read"),
                    (unsigned long long)tl_stats_count(st, TL_WIN_ISSUE_DRAIN, "imc_write"));
    plat_report_say(rep, "  TOR          alloc %llu  free %llu\n",
                    (unsigned long long)tl_stats_count(st, TL_WIN_ISSUE_DRAIN, "tor_alloc"),
                    (unsigned long long)tl_stats_count(st, TL_WIN_ISSUE_DRAIN, "tor_free"));
    plat_report_say(rep, "  latency      mean %.1f ns over %llu accesses\n",
                    tl_stats_access_mean_cycles(st, 2) * 1e9 / (double)TL_UNCORE_HZ,
                    (unsigned long long)tl_stats_access_n(st, 2));
    plat_report_say(rep, "  peak         %llu events, %llu transactions, %lld KiB RSS, %.2f s wall\n",
                    (unsigned long long)tl_engine_peak_events(e),
                    (unsigned long long)tl_engine_peak_txns(e), (long long)ru.ru_maxrss, wall);
    if (rc == 1) plat_report_say(rep, "  INCOMPLETE: an operation cap fired; the windows are partial (ds s9)\n");
    if (sc) {
        plat_report_say(rep, "  SELFCHECK FAILED: %s\n", why);
        FILE *rt = plat_report_raw(rep, "stuck_transactions.txt");
        if (rt) tl_engine_dump_stuck(e, rt);
    }

    tl_engine_free(e);
    tl_stats_free(st);
    src->close(src);
    tl_addr_free(&addr);
    free(synth_text);
    tl_profile_free(&prof);
    int fin = exp_finish(ctx);
    if (fin) return 1;
    if (rc < 0 || sc) return 1;
    return rc == 1 ? 3 : 0;
}
