/* tl_engine_test.c — the event engine and the policy table (plan Task 12).
 *
 * Every expected number is hand-computed against
 * tests/unit/data/tl_profile_eng/, whose service latencies are round cycle
 * counts for exactly that reason:
 *
 *   link 100 | tor 50 | sf 50 | llc 50 | dir 0 | imc_read 160 | imc_write 70
 *   comp 70  | upi 80 | data_fwd 40 | extcmp 50 | push 130 | device 0
 *
 * and the FIFO of ds s3.7 adds ONE cycle per queued node (enqueue at the
 * ceiling of the arrival, dequeue one cycle later).  So a near NC read costs
 *   100 + 50 + 0 + 160 + 70 + 100 = 480 cycles of service
 *   + 4 dequeue cycles (ingress, dir, imc, comp)                 = 484 cycles
 * and every other figure below is derived the same way, in the comment beside
 * it.  A test that has to be re-derived to be believed is not a test. */
#undef NDEBUG
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "tl_engine.h"
#include "tl_policy.h"
#include "tl_stats.h"

#define P  TL_TICKS_PER_CYCLE
#define CY(n) ((tl_tick_t)(n) * P)
#define CHECK(c, msg) do { if (!(c)) { fprintf(stderr, "FAIL: %s\n", msg); return 1; } } while (0)

#define ENG_CSV "tests/unit/data/tl_profile_eng/modules.csv"
#define ENG_KV  "tests/unit/data/tl_profile_eng/host_profile.kv"

static tl_profile_t g_prof;
static tl_addr_map_t g_addr;

static tl_cfg_t base_cfg(tl_policy_t pol, tl_sock_t home)
{
    tl_cfg_t c;
    memset(&c, 0, sizeof c);
    c.policy = pol; c.home = home; c.device_cache_bytes = 4096; c.device_ways = 4;
    c.rate_num = 400000000ULL; c.rate_den = 1;                 /* one access per 6 cycles */
    c.predictor_entries = 1024; c.promotion_threshold = 2; c.counter_max = 3;
    c.predictor_seed = 11; c.predictor_epoch_ticks = 0;
    c.max_events_live = 1u << 24; c.max_txns_live = 1u << 22;
    return c;
}

/* Build the address map the profile describes: identity pages, mod CHA, 4 SF
 * sets, 256 B iMC interleave -- the same map for every policy (gate 11). */
static int addr_setup(void)
{
    const int ncha[2] = { 4, 4 }, nimc[2] = { 2, 2 };
    return tl_addr_init(&g_addr, TL_PMAP_IDENTITY, 4096, 1, 36, ncha, nimc, TL_CHA_MOD, 4, 256);
}

static int run(const tl_cfg_t *cfg, const char *trace, tl_stats_t **out_st, tl_engine_t **out_e)
{
    tl_stats_t *st = tl_stats_new(&g_prof, cfg);
    if (!st) { fprintf(stderr, "tl_stats_new failed\n"); return -2; }
    tl_engine_t *e = tl_engine_new(cfg, &g_prof, &g_addr, st);
    if (!e) { fprintf(stderr, "tl_engine_new failed\n"); tl_stats_free(st); return -2; }
    tl_trace_src_t *s = tl_trace_open_synth(trace);
    if (!s) { fprintf(stderr, "synth trace failed\n"); tl_engine_free(e); tl_stats_free(st); return -2; }
    int rc = tl_engine_run(e, s);
    s->close(s);
    char why[256];
    if (tl_engine_selfcheck(e, why, sizeof why)) { fprintf(stderr, "selfcheck: %s\n", why); rc = -1; }
    *out_st = st; *out_e = e;
    return rc;
}
static void done(tl_stats_t *st, tl_engine_t *e) { tl_engine_free(e); tl_stats_free(st); }

#define C(st, m) tl_stats_count((st), TL_WIN_ISSUE_DRAIN, (m))

/* (a) one NC read, near home.  480 cycles of service + 4 dequeue cycles = 484. */
static int test_one_nc_read(void)
{
    tl_cfg_t c = base_cfg(TL_POLICY_NC, TL_SOCK_LS); tl_stats_t *st; tl_engine_t *e;
    CHECK(run(&c, "R 0x1000 8\n", &st, &e) == 0, "complete");
    CHECK(C(st, "sf_lookup") == 1 && C(st, "sf_insert") == 0, "NC read: 1 sf lookup, 0 insert");
    CHECK(C(st, "dir_lookup") == 1 && C(st, "imc_read") == 1, "1 dir lookup, 1 imc read");
    CHECK(C(st, "tor_alloc_prq") == 1 && C(st, "tor_free_prq") == 1, "requester TOR pair");
    CHECK(C(st, "tor_alloc_ipq") == 1 && C(st, "tor_free_ipq") == 1, "and the OSB's IPQ pair on the other socket (tl_smoke E1)");
    CHECK(C(st, "tor_alloc") == 2 && C(st, "tor_free") == 2, "two entries in all");
    CHECK(C(st, "txn_RdCurr") == 1 && C(st, "fill") == 0, "RdCurr allocates nothing");
    CHECK(C(st, "issued_accesses") == 1 && C(st, "completed_accesses") == 1, "one access in, one out");
    double lat = tl_stats_access_mean_cycles(st, TL_OP_R);
    CHECK(lat >= 480 && lat <= 486, "latency = 480 cycles + <=6 port cycles");
    /* TOR residency = tor 50 + dir 0 + imc 160 + comp 70 (+ port cycles) : 280..286 */
    double res = tl_stats_tor_mean_cycles(st, TL_SOCK_LS, TL_TOR_PRQ);
    CHECK(res >= 280 && res <= 286, "TOR residency spans ingress..comp");
    CHECK(tl_engine_t_issue_end(e) == CY(6), "t_issue_end = N * 6 cycles with N = 1");
    done(st, e);
    return 0;
}

/* (b) the same line read 3x under C: one fill, two pending hits that complete
 * at the fill's ready tick, so the latencies are L, L-6, L-12. */
static int test_repeat_read_c(void)
{
    tl_cfg_t c = base_cfg(TL_POLICY_C, TL_SOCK_LS); tl_stats_t *st; tl_engine_t *e;
    CHECK(run(&c, "R 0x1000 8\nR 0x1000 8\nR 0x1000 8\n", &st, &e) == 0, "complete");
    CHECK(C(st, "txn_RdShared") == 1, "one fill");
    CHECK(C(st, "pending_hit") == 2 && C(st, "ready_hit") == 0, "two pending hits");
    CHECK(C(st, "sf_insert") == 1 && C(st, "llc_lookup") == 1, "one SF insert, one LLC lookup (D9)");
    CHECK(C(st, "dir_update") == 0 && C(st, "imc_write") == 0, "D8: a NEAR device fill writes nothing");
    CHECK(C(st, "tor_alloc_ipq") == 1 && C(st, "tor_free_ipq") == 1, "one OSB snoop entry at the other socket (tl_smoke E1)");
    double l = tl_stats_access_mean_cycles(st, TL_OP_R);
    CHECK(l >= 474 && l <= 480, "mean = fill latency - 6 (the OSB branch dangles: e2e unchanged)");
    CHECK(tl_stats_sf_end_live(st, TL_SOCK_LS) == 1, "one SF entry resident at the end");
    CHECK(tl_engine_dcache_state(e, 0x1000) == TL_DST_S, "the device keeps the line in S");
    done(st, e);
    return 0;
}

/* (c) read then partial write under C: the store is issued while the fill is
 * pending, parks, and is re-decided at ready as an S hit -> RdOwnNoData.
 * The upgrade is an SF UPDATE, not a second insert, and the directory is
 * still read, so imc_read counts 2 over the pair. */
static int test_read_then_partial_write_c(void)
{
    tl_cfg_t c = base_cfg(TL_POLICY_C, TL_SOCK_LS); tl_stats_t *st; tl_engine_t *e;
    CHECK(run(&c, "R 0x1000 8\nW 0x1000 8\n", &st, &e) == 0, "complete");
    CHECK(C(st, "txn_RdShared") == 1 && C(st, "txn_RdOwnNoData") == 1, "fill + upgrade");
    CHECK(C(st, "sf_insert") == 1 && C(st, "sf_update") == 1, "insert once, update once");
    /* 2026-09-08 (tl_smoke A4): the near no-data grant reads neither the
     * directory nor memory, so the pair reads memory ONCE, for the fill. */
    CHECK(C(st, "imc_read") == 1 && C(st, "dir_lookup") == 1, "fill read only: the upgrade reads nothing (tl_smoke A4)");
    CHECK(C(st, "tor_alloc_ipq") == 2 && C(st, "tor_free_ipq") == 2, "the near home OSBs both requests (tl_smoke E1)");
    CHECK(C(st, "upgrade") == 1 && C(st, "pending_hit") == 1, "one upgrade out of one pending hit");
    CHECK(tl_engine_dcache_state(e, 0x1000) == TL_DST_M, "device line ends M");
    done(st, e);
    return 0;
}

/* (d) a full-line overwrite needs permission, not data; the NC arm shows the
 * full / partial split and the RMW read of D10. */
static int test_full_line_overwrite(void)
{
    tl_cfg_t c = base_cfg(TL_POLICY_C, TL_SOCK_LS); tl_stats_t *st; tl_engine_t *e;
    CHECK(run(&c, "W 0x2000 64\n", &st, &e) == 0, "complete");
    CHECK(C(st, "txn_RdOwnNoData") == 1 && C(st, "txn_RdOwn") == 0, "full line -> no data");
    CHECK(tl_engine_dcache_state(e, 0x2000) == TL_DST_M, "ends M");
    done(st, e);

    tl_cfg_t n = base_cfg(TL_POLICY_NC, TL_SOCK_LS);
    CHECK(run(&n, "W 0x2000 64\nW 0x2000 8\n", &st, &e) == 0, "complete nc");
    CHECK(C(st, "txn_WOWrInvF") == 1 && C(st, "txn_WOWrInv") == 1, "full vs partial NC write");
    CHECK(C(st, "imc_write") == 2 && C(st, "imc_read") == 1, "2 writes, 1 RMW read (D10)");
    CHECK(C(st, "tor_alloc_ipq") == 2 && C(st, "tor_free_ipq") == 2,
          "an OSB snoop entry on the other socket per NC write");
    CHECK(C(st, "sf_insert") == 0 && tl_stats_sf_end_live(st, TL_SOCK_LS) == 0,
          "NC leaves no device-tracking behind");
    CHECK(C(st, "dir_update") == 2, "each NC write carries the directory bits");
    done(st, e);
    return 0;
}

/* (e) mix: the predictor admits on the THIRD touch of a box (count 3 > 2), so
 * the first two misses are RdCurr and the third is a cacheable fill. */
static int test_hot_cold_mix(void)
{
    tl_cfg_t c = base_cfg(TL_POLICY_MIX, TL_SOCK_LS); tl_stats_t *st; tl_engine_t *e;
    CHECK(run(&c, "X 3 R 0x1000 0 8\n", &st, &e) == 0, "complete");
    CHECK(C(st, "txn_RdCurr") == 2 && C(st, "txn_RdShared") == 1, "two cold, then hot");
    CHECK(C(st, "predictor_lookup") == 3 && C(st, "predictor_hot") == 1, "one admit in three touches");
    done(st, e);
    return 0;
}

/* (f) the device cache is finite: a fifth line in a four-way set evicts the
 * LRU, and because the line was in S the eviction carries no data. */
static int test_small_cache_eviction(void)
{
    /* the SF is enlarged so this test sees ONLY the device's own replacement:
     * with the fixture's 4 sets x 2 ways all five lines collide in the SF too */
    tl_profile_kv_set(&g_prof, "sf_sets", "64");
    tl_profile_kv_set(&g_prof, "sf_ways", "8");
    tl_cfg_t c = base_cfg(TL_POLICY_C, TL_SOCK_LS);
    c.rate_num = 1000000ULL;                     /* 2400 cycles apart: each fill lands first */
    tl_stats_t *st; tl_engine_t *e;
    int rc = run(&c, "X 5 R 0x0 0x400 8\n", &st, &e);
    tl_profile_kv_set(&g_prof, "sf_sets", "4");
    tl_profile_kv_set(&g_prof, "sf_ways", "2");
    CHECK(rc == 0, "complete");
    CHECK(C(st, "txn_RdShared") == 5, "five fills");
    CHECK(C(st, "txn_CleanEvictNoData") == 1 && C(st, "clean_evict") == 1, "one clean eviction");
    CHECK(C(st, "txn_DirtyEvict") == 0, "an S victim is never dirty");
    CHECK(C(st, "sf_remove") == 1 && C(st, "sf_insert") == 5, "the eviction removes its SF entry");
    CHECK(tl_stats_sf_end_live(st, TL_SOCK_LS) == 4, "four SF entries survive");
    CHECK(tl_engine_dcache_state(e, 0x0) == TL_DST_I, "the LRU line is gone from the device");
    done(st, e);
    return 0;
}

/* (g) the same, but every fill is still in flight when it is replaced: the
 * eviction may not be issued before the fill it displaced has landed. */
static int test_replace_pending_then_touch(void)
{
    tl_profile_kv_set(&g_prof, "sf_sets", "64");
    tl_profile_kv_set(&g_prof, "sf_ways", "8");
    tl_cfg_t c = base_cfg(TL_POLICY_C, TL_SOCK_LS);
    c.rate_num = 9600000000ULL;                  /* 0.25 cycle apart */
    tl_stats_t *st; tl_engine_t *e;
    int rc = run(&c, "X 5 R 0x0 0x400 8\n", &st, &e);
    tl_profile_kv_set(&g_prof, "sf_sets", "4");
    tl_profile_kv_set(&g_prof, "sf_ways", "2");
    CHECK(rc == 0, "complete");
    CHECK(C(st, "txn_CleanEvictNoData") == 1, "still exactly one eviction");
    CHECK(tl_engine_txn_first_tick(e, TL_OPC_CLEANEVICTNODATA) >= CY(484),
          "the deferred eviction waits for the fill it displaced (>= 484 cycles)");
    done(st, e);
    return 0;
}

/* (h) a counter epoch boundary falls exactly on the third access, so the box
 * is cleared first and the access is counted afterwards -- still cold. */
static int test_epoch_boundary(void)
{
    tl_cfg_t c = base_cfg(TL_POLICY_MIX, TL_SOCK_LS);
    c.predictor_epoch_ticks = CY(12);            /* access 2 issues at exactly 12 cycles */
    tl_stats_t *st; tl_engine_t *e;
    CHECK(run(&c, "X 3 R 0x1000 0 8\n", &st, &e) == 0, "complete");
    CHECK(C(st, "txn_RdCurr") == 3 && C(st, "txn_RdShared") == 0, "the reset kept every access cold");
    done(st, e);
    return 0;
}

/* (i) two requests 0.25 cycle apart on the SAME CHA: the FIFO takes one per
 * cycle, so the second completes exactly one cycle after the first -- its
 * latency is 0.75 cycle LONGER, not 0.25 cycle shorter. */
static int test_two_arrivals_one_fifo(void)
{
    tl_cfg_t c = base_cfg(TL_POLICY_NC, TL_SOCK_LS);
    c.rate_num = 9600000000ULL;
    tl_stats_t *st; tl_engine_t *e;
    /* (0x1000 >> 6) % 4 == (0x2000 >> 6) % 4 == 0: one CHA, two lines */
    CHECK(run(&c, "R 0x1000 8\nR 0x2000 8\n", &st, &e) == 0, "complete");
    tl_tick_t c0 = tl_stats_access_complete_tick(st, 0), c1 = tl_stats_access_complete_tick(st, 1);
    CHECK(c0 != UINT64_MAX && c1 != UINT64_MAX, "both complete");
    CHECK(c1 - c0 == P, "one dequeue cycle apart");
    done(st, e);
    return 0;
}

/* (j) a 160-cycle service does NOT serialise the module: 100 requests on one
 * CHA come out one cycle apart, not 160 cycles apart (ds s3.7 pipelining). */
static int test_long_latency_pipelined(void)
{
    tl_cfg_t c = base_cfg(TL_POLICY_NC, TL_SOCK_LS);
    c.rate_num = 9600000000ULL;
    tl_stats_t *st; tl_engine_t *e;
    CHECK(run(&c, "X 100 R 0x0 0x100 8\n", &st, &e) == 0, "complete");
    tl_tick_t c0 = tl_stats_access_complete_tick(st, 0), c99 = tl_stats_access_complete_tick(st, 99);
    CHECK(c0 != UINT64_MAX && c99 != UINT64_MAX, "both complete");
    CHECK(c99 - c0 == 99 * P, "one cycle per request, not 160");
    done(st, e);
    return 0;
}

/* (k) a far home books TWO trackers.  LS: tor 50 | upi 80 | imc 160 | upi 80 |
 * data_fwd 40 = 410 + 2 port cycles = 412.  RS: max(tor 50, imc 160) + comp 70
 * = 230 + 2 port cycles = 232 -- the D7 fork, not 119 + 70 serialised. */
static int test_far_home_two_trackers(void)
{
    tl_cfg_t c = base_cfg(TL_POLICY_C, TL_SOCK_RS); tl_stats_t *st; tl_engine_t *e;
    CHECK(run(&c, "R 0x1000 8\n", &st, &e) == 0, "complete");
    CHECK(C(st, "tor_alloc_rrq") == 1 && C(st, "tor_free_rrq") == 1, "the home books its own tracker");
    CHECK(C(st, "rsf_lookup") == 1 && C(st, "rsf_insert") == 1, "the far home tracks the device in its RSF");
    CHECK(C(st, "llc_lookup") == 2, "one LLC lookup per socket");
    double lr = tl_stats_tor_mean_cycles(st, TL_SOCK_LS, TL_TOR_PRQ);
    double hr = tl_stats_tor_mean_cycles(st, TL_SOCK_RS, TL_TOR_RRQ);
    CHECK(lr >= 406 && lr <= 418, "requester residency ~412 cycles");
    CHECK(hr >= 228 && hr <= 236, "home residency ~232 cycles: the ingress runs beside the memory read");
    done(st, e);
    return 0;
}

/* (k') D8 revised (tl_smoke block C, 2026-09-08): with dir_update_on_device_fill=2
 * a FAR owned fill writes the home directory (one dir_update, one shared-cause
 * imc_write), a far shared fill does not, and no near fill does. */
static int test_far_owned_fill_writes_directory(void)
{
    tl_stats_t *st; tl_engine_t *e;
    CHECK(tl_profile_kv_set(&g_prof, "dir_update_on_device_fill", "2") == 0, "kv set");
    tl_cfg_t c = base_cfg(TL_POLICY_C, TL_SOCK_RS);
    CHECK(run(&c, "W 0x1000 8\n", &st, &e) == 0, "far owned fill completes");
    CHECK(C(st, "txn_RdOwn") == 1, "one RdOwn");
    CHECK(C(st, "dir_update") == 1 && C(st, "imc_write") == 1, "far E/M fill: directory written once, as one iMC write");
    done(st, e);
    CHECK(run(&c, "R 0x1000 8\n", &st, &e) == 0, "far shared fill completes");
    CHECK(C(st, "dir_update") == 0 && C(st, "imc_write") == 0, "far shared fill: directory untouched (undecided on the rig, kept at 0)");
    done(st, e);
    tl_cfg_t n = base_cfg(TL_POLICY_C, TL_SOCK_LS);
    CHECK(run(&n, "W 0x1000 8\n", &st, &e) == 0, "near owned fill completes");
    CHECK(C(st, "dir_update") == 0 && C(st, "imc_write") == 0, "near fill: the home directory tracks remote sockets only");
    done(st, e);
    CHECK(tl_profile_kv_set(&g_prof, "dir_update_on_device_fill", "0") == 0, "kv restored");
    return 0;
}

/* (l) a full SF set recalls its LRU way.  Hand-computed third-access chain:
 *   d2h 100 | ingress 51 -> 151 ; sf lookup 151 -> insert 202 -> RECALL
 *   recall: sf lookup 253 | h2d 353 | invalidate 353 | d2h 453 | ipq 504
 *           sf remove 555  <- the way is handed to its reserver here
 *   reserver: insert re-runs 555 -> 606 ; join 606 ; comp 677 ; h2d 777
 * against 484 for the first access: a difference of 293 cycles. */
static int test_sf_set_conflict_recall(void)
{
    tl_cfg_t c = base_cfg(TL_POLICY_C, TL_SOCK_LS);
    c.rate_num = 1000000ULL;
    tl_stats_t *st; tl_engine_t *e;
    /* 0x0 / 0x100 / 0x200: one CHA, one SF set (4 sets x 2 ways), three device sets */
    CHECK(run(&c, "R 0x0 8\nR 0x100 8\nR 0x200 8\n", &st, &e) == 0, "complete");
    CHECK(C(st, "sf_eviction") == 1 && C(st, "txn_SfRecall") == 1, "one recall");
    CHECK(C(st, "back_invalidation") == 1, "the recall reached the device");
    CHECK(tl_engine_dcache_state(e, 0x0) == TL_DST_I, "the recalled line left the device");
    CHECK(tl_stats_sf_end_live(st, TL_SOCK_LS) == 2, "two SF entries, the ways of one set");
    tl_tick_t l0 = tl_stats_access_complete_tick(st, 0) - 0;
    tl_tick_t l2 = tl_stats_access_complete_tick(st, 2) - CY(2 * 2400);
    CHECK(l0 >= CY(480) && l0 <= CY(490), "the first access is the plain 484-cycle fill");
    CHECK(l2 > l0, "the recall costs the third access");
    long long diff = (long long)l2 - (long long)l0;
    CHECK(diff >= (long long)CY(287) && diff <= (long long)CY(299), "the recall costs 293 cycles");
    done(st, e);
    return 0;
}

/* (m) the same conflict with a DIRTY victim: the recall carries data, and near
 * home that data lands in the device socket's LLC, not in DRAM. */
static int test_dirty_recall(void)
{
    tl_cfg_t c = base_cfg(TL_POLICY_C, TL_SOCK_LS);
    c.rate_num = 1000000ULL;
    tl_stats_t *st; tl_engine_t *e;
    CHECK(run(&c, "W 0x0 64\nR 0x100 8\nR 0x200 8\n", &st, &e) == 0, "complete");
    CHECK(C(st, "txn_SfRecall") == 1 && C(st, "dirty_recall") == 1, "one dirty recall");
    CHECK(C(st, "llc_deposit") == 1, "the dirty line lands in the LS LLC");
    CHECK(C(st, "imc_write") == 0, "and NOT in DRAM: a near home keeps it on die");
    CHECK(C(st, "sf_remove") == 1, "one SF entry removed");
    done(st, e);
    return 0;
}

/* (n) the host and the device reclaim the same line at once: the SF recall is
 * NOT spawned a second time, the line is written back once, and the waiting
 * allocation is still handed the way by the device's own eviction. */
static int test_host_device_meet(void)
{
    tl_cfg_t c = base_cfg(TL_POLICY_C, TL_SOCK_LS);
    c.device_cache_bytes = 128; c.device_ways = 2;    /* one device set, two ways */
    c.rate_num = 1000000ULL;
    tl_stats_t *st; tl_engine_t *e;
    /* 0x0 / 0x100 / 0x200: one device set AND one SF set, both two-way, so the
     * third fill needs a device way and an SF way at the same moment. */
    CHECK(run(&c, "R 0x0 8\nR 0x100 8\nR 0x200 8\n", &st, &e) == 0, "complete");
    CHECK(C(st, "txn_CleanEvictNoData") == 1, "the device gives the line up once");
    CHECK(C(st, "txn_SfRecall") == 0, "the host does not ALSO recall it");
    CHECK(C(st, "sf_remove") == 1, "one SF removal, not two");
    CHECK(C(st, "completed_accesses") == 3, "the third access still completes");
    done(st, e);
    return 0;
}

/* (o) a line the host LLC still holds is served without a directory read or a
 * DRAM read: d2h 100 | (ingress 51 || sf 51+51 || llc 51) join 202 | comp 273
 * | h2d 373 -- 111 cycles shorter than the 484 of the same read on a miss. */
static int test_llc_hit_read(void)
{
    tl_profile_kv_set(&g_prof, "sf_sets", "64");
    tl_profile_kv_set(&g_prof, "sf_ways", "8");
    tl_cfg_t c = base_cfg(TL_POLICY_C, TL_SOCK_LS);
    c.rate_num = 1000000ULL;
    tl_stats_t *st; tl_engine_t *e;
    /* W 0x1000 64 takes the line in E->M; four more lines of the same device
     * set evict it as a DirtyEvict into the LS LLC; the re-read then hits. */
    int rc = run(&c, "W 0x1000 64\nX 4 R 0x1400 0x400 8\nR 0x1000 8\n", &st, &e);
    tl_profile_kv_set(&g_prof, "sf_sets", "4");
    tl_profile_kv_set(&g_prof, "sf_ways", "2");
    CHECK(rc == 0, "complete");
    CHECK(C(st, "txn_DirtyEvict") == 1 && C(st, "llc_deposit") == 1, "the M victim went to the LLC");
    CHECK(C(st, "llc_hit") >= 1, "and the re-read found it there");
    tl_tick_t lat = tl_stats_access_complete_tick(st, 5) - CY(5 * 2400);
    CHECK(lat >= CY(367) && lat <= CY(379), "an LLC hit costs 373 cycles, not 484");
    done(st, e);
    return 0;
}

/* (p) an access that straddles a line boundary is ONE access with TWO line
 * sub-accesses, and it completes when the later of the two does. */
static int test_cross_line_access(void)
{
    tl_cfg_t c = base_cfg(TL_POLICY_NC, TL_SOCK_LS); tl_stats_t *st; tl_engine_t *e;
    CHECK(run(&c, "R 0x103c 8\n", &st, &e) == 0, "complete");
    CHECK(C(st, "issued_accesses") == 1 && C(st, "line_accesses") == 2, "one access, two line accesses");
    CHECK(C(st, "txn_RdCurr") == 2, "one transaction per line");
    CHECK(tl_stats_access_n(st, 2) == 1, "one latency sample, not two");
    done(st, e);
    return 0;
}

/* (q) gate 2: the three policies see exactly the same offered workload. */
static int test_workload_equality(void)
{
    static const char *TR = "X 40 R 0x0 0x40 8\nX 40 W 0x800 0x40 32\nX 20 R 0x0 0x100 8\n";
    uint64_t n0 = 0; tl_tick_t end0 = 0;
    for (int p = 0; p < 3; p++) {
        tl_cfg_t c = base_cfg((tl_policy_t)p, TL_SOCK_LS); tl_stats_t *st; tl_engine_t *e;
        CHECK(run(&c, TR, &st, &e) == 0, "complete");
        uint64_t n = C(st, "issued_accesses");
        tl_tick_t end = tl_engine_t_issue_end(e);
        if (!p) { n0 = n; end0 = end; }
        CHECK(n == n0 && end == end0, "same access count and same issue schedule for every policy");
        CHECK(C(st, "completed_accesses") == n, "and every access completes");
        done(st, e);
    }
    return 0;
}

/* (r) gate 3 / gate 4 over a longer mixed trace, in every policy and both
 * homes: the FIFO identities hold and nothing is left in flight. */
static int test_conservation(void)
{
    static const char *TR =
        "X 400 R 0x0 0x40 8\n" "X 300 W 0x10000 0x40 64\n" "X 300 R 0x20000 0x140 8\n"
        "X 200 W 0x0 0x40 4\n"  "X 400 R 0x30000 0x40 64\n" "X 400 R 0x0 0x1000 8\n";
    for (int p = 0; p < 3; p++)
        for (int h = 0; h < 2; h++) {
            tl_cfg_t c = base_cfg((tl_policy_t)p, (tl_sock_t)h);
            c.rate_num = 2400000000ULL;
            tl_stats_t *st; tl_engine_t *e;
            CHECK(run(&c, TR, &st, &e) == 0, "complete");
            CHECK(C(st, "issued_accesses") == 2000, "2000 accesses");
            CHECK(C(st, "completed_accesses") == 2000, "all completed");
            /* every FIFO of every CHA saw as many completions as arrivals */
            tl_host_t *ho = tl_engine_host(e);
            for (int s = 0; s < TL_SOCK_N; s++)
                for (int i = 0; i < ho->n_cha[s]; i++) {
                    tl_cha_t *ch = &ho->cha[s][i];
                    for (int f = 0; f < ch->n_fifo; f++) {
                        tl_fifo_t *q = &ch->fifo[f];
                        CHECK(q->arrivals == q->enqueues && q->enqueues == q->dequeues &&
                              q->dequeues == q->completions, "FIFO identity");
                    }
                    for (int k = 0; k < TL_TORCLASS_N; k++)
                        CHECK(ch->tor[k].allocs == ch->tor[k].frees && ch->tor[k].live == 0, "TOR pairs");
                }
            done(st, e);
        }
    return 0;
}

/* (s) THE MATRIX FUZZ.  Everything above is hand-computed and therefore small;
 * every deadlock and accounting leak this model has had came from a corner the
 * hand cases never reached -- an SF set thrashing while a fill is in flight, a
 * line reclaimed by the host and the device at once, a generation superseded
 * before its own SF insert ran.  So this case sweeps the ds section 4.1 axes
 * over pseudo-random traces and asserts only the invariants: the run drains,
 * every access completes, and no SF set ever holds two entries for one line.
 *
 * Deterministic: one LCG, no rand(), no clock. */
static uint64_t lcg(uint64_t *s) { *s = *s * 6364136223846793005ULL + 1442695040888963407ULL; return *s >> 17; }

static void gen_trace(char *buf, size_t cap, uint64_t seed, int n)
{
    /* Six lines congruent in BOTH the device cache and the SF (stride 0x100 =
     * 16 lines, so they share device set 0 and SF set 0 for every geometry
     * below), interleaved with a wide cold stream.  That is the mix that makes
     * the device and the host reclaim the same line at once, and that queues a
     * re-fill behind an eviction on one line chain. */
    static const uint64_t HOT[] = { 0x0, 0x100, 0x200, 0x300, 0x400, 0x500 };
    size_t used = 0;
    uint64_t st = seed * 2654435761ULL + 12345;
    for (int i = 0; i < n && used + 64 < cap; i++) {
        uint64_t r = lcg(&st);
        int write = (r & 3) == 0;
        uint64_t line = ((r >> 2) & 1) ? HOT[(r >> 8) % 6] : (((r >> 16) & 0x3ff) * 0x40);
        unsigned size = (r & 0x30) == 0 ? 64 : ((r & 0x30) == 0x10 ? 8 : 32);
        int n2 = snprintf(buf + used, cap - used, "%c 0x%llx %u\n",
                          write ? 'W' : 'R', (unsigned long long)line, size);
        if (n2 < 0 || (size_t)n2 >= cap - used) break;
        used += (size_t)n2;
    }
    buf[used] = 0;
}

static int test_matrix_fuzz(void)
{
    static const uint64_t CACHE[] = { 128, 256, 4096, 65536 };
    static const uint64_t RATE[]  = { 400000000ULL, 4800000000ULL, 9600000000ULL };
    /* 1x2 is the pathological one: every line of every CHA in ONE set, so a
     * fill, its eviction and a recall all contend for the same two ways. */
    static const char *const SF[][2] = { { "1", "2" }, { "4", "2" }, { "64", "8" } };
    static char trace[1 << 16];
    int cells = 0;
    for (size_t g = 0; g < sizeof SF / sizeof SF[0]; g++) {
        tl_profile_kv_set(&g_prof, "sf_sets", SF[g][0]);
        tl_profile_kv_set(&g_prof, "sf_ways", SF[g][1]);
        for (int pol = 0; pol < 3; pol++)
            for (int home = 0; home < 2; home++)
                for (size_t ci = 0; ci < sizeof CACHE / sizeof CACHE[0]; ci++)
                    for (size_t ri = 0; ri < sizeof RATE / sizeof RATE[0]; ri++) {
                        gen_trace(trace, sizeof trace,
                                  (uint64_t)(((g * 3 + (size_t)pol) * 2 + (size_t)home) * 4 + ci) * 3 + ri, 400);
                        tl_cfg_t c = base_cfg((tl_policy_t)pol, (tl_sock_t)home);
                        c.device_cache_bytes = CACHE[ci];
                        c.device_ways = 2;
                        c.rate_num = RATE[ri];
                        tl_stats_t *st; tl_engine_t *e;
                        int rc = run(&c, trace, &st, &e);
                        if (rc != 0) {
                            fprintf(stderr, "  cell sf=%sx%s policy=%s home=%s cache=%llu rate=%llu\n",
                                    SF[g][0], SF[g][1], tl_policy_name[pol], tl_sock_name[home],
                                    (unsigned long long)CACHE[ci], (unsigned long long)RATE[ri]);
                            CHECK(0, "every matrix cell must drain");
                        }
                        uint64_t iss = C(st, "issued_accesses"), don = C(st, "completed_accesses");
                        if (iss != don)
                            fprintf(stderr, "  issued %llu completed %llu (sf=%sx%s %s %s cache=%llu rate=%llu)\n",
                                    (unsigned long long)iss, (unsigned long long)don, SF[g][0], SF[g][1],
                                    tl_policy_name[pol], tl_sock_name[home],
                                    (unsigned long long)CACHE[ci], (unsigned long long)RATE[ri]);
                        CHECK(iss == don, "every issued access completes");
                        /* the one SF invariant that can actually fail */
                        tl_host_t *ho = tl_engine_host(e);
                        for (int sk = 0; sk < TL_SOCK_N; sk++)
                            for (int i = 0; i < ho->n_cha[sk]; i++) {
                                tl_cha_t *ch = &ho->cha[sk][i];
                                for (uint32_t set = 0; set < ch->sf_sets; set++) {
                                    CHECK(!tl_sf_set_duplicate(ch, set), "no SF set holds one line twice");
                                    CHECK(tl_sf_set_live(ch, set) <= ch->sf_ways, "live + reserved <= ways, per set");
                                }
                            }
                        done(st, e);
                        cells++;
                    }
    }
    tl_profile_kv_set(&g_prof, "sf_sets", "4");
    tl_profile_kv_set(&g_prof, "sf_ways", "2");
    CHECK(cells == 216, "216 cells swept");
    return 0;
}

/* (t) ONE CHA, ONE SF SET.  The hardest corner the model has: every line of
 * the trace lands on the same CHA and contends for the same two SF ways, so a
 * fill, its own eviction, a re-fill queued behind that eviction, and a host
 * recall of the same line are all in flight together.  Both traces below are
 * regressions -- each wedged the engine before the recall's wait rules were
 * fixed (a recall waiting on a fill that had not STARTED, and two recalls
 * parked on one generation where only the second was ever woken). */
static int test_single_cha_conflict(void)
{
    static const char *const TR[] = {
        "R 0x100 72\nW 0x40 64\nR 0x0 8\nW 0x80 72\nR 0x140 8\nR 0x0 72\nW 0x80 72\nR 0x148 8\n",
        "X 5 R 0x0 0x40 8\nX 5 R 0x0 0x40 8\nX 5 R 0x0 0x40 8\nX 5 R 0x0 0x40 8\n"
        "X 5 W 0x0 0x40 8\nX 5 R 0x0 0x40 8\nX 5 W 0x0 0x40 64\nX 5 R 0x0 0x40 8\n",
        "X 60 R 0x0 0x40 8\nX 60 W 0x0 0x40 64\nX 60 R 0x0 0x40 32\n",
    };
    static const char *const SFG[][2] = { { "1", "2" }, { "2", "2" } };
    const int ncha1[2] = { 1, 1 }, nimc1[2] = { 1, 1 };
    int rc_all = 0;
    for (size_t g = 0; g < sizeof SFG / sizeof SFG[0]; g++) {
        tl_profile_kv_set(&g_prof, "n_cha_ls", "1"); tl_profile_kv_set(&g_prof, "n_cha_rs", "1");
        tl_profile_kv_set(&g_prof, "n_imc_ls", "1"); tl_profile_kv_set(&g_prof, "n_imc_rs", "1");
        tl_profile_kv_set(&g_prof, "sf_sets", SFG[g][0]); tl_profile_kv_set(&g_prof, "sf_ways", SFG[g][1]);
        tl_addr_map_t saved = g_addr;
        tl_addr_map_t one;
        if (tl_addr_init(&one, TL_PMAP_IDENTITY, 4096, 1, 36, ncha1, nimc1, TL_CHA_MOD,
                         (uint32_t)atoi(SFG[g][0]), 256)) { fprintf(stderr, "FAIL: addr\n"); return 1; }
        g_addr = one;
        for (size_t ti = 0; ti < sizeof TR / sizeof TR[0]; ti++)
            for (int pol = 0; pol < 3; pol++)
                for (uint64_t rate = 100000000ULL; rate <= 9600000000ULL; rate *= 4) {
                    tl_cfg_t c = base_cfg((tl_policy_t)pol, TL_SOCK_LS);
                    c.device_cache_bytes = 256; c.device_ways = 2; c.rate_num = rate;
                    tl_stats_t *st; tl_engine_t *e;
                    int rc = run(&c, TR[ti], &st, &e);
                    if (rc != 0) {
                        fprintf(stderr, "  sf=%sx%s trace %zu policy %s rate %llu\n",
                                SFG[g][0], SFG[g][1], ti, tl_policy_name[pol], (unsigned long long)rate);
                        rc_all = 1;
                    } else if (C(st, "issued_accesses") != C(st, "completed_accesses")) {
                        fprintf(stderr, "  sf=%sx%s trace %zu policy %s: %llu issued, %llu completed\n",
                                SFG[g][0], SFG[g][1], ti, tl_policy_name[pol],
                                (unsigned long long)C(st, "issued_accesses"),
                                (unsigned long long)C(st, "completed_accesses"));
                        rc_all = 1;
                    }
                    if (rc == 0) done(st, e);
                }
        tl_addr_free(&one);
        g_addr = saved;
    }
    tl_profile_kv_set(&g_prof, "n_cha_ls", "4"); tl_profile_kv_set(&g_prof, "n_cha_rs", "4");
    tl_profile_kv_set(&g_prof, "n_imc_ls", "2"); tl_profile_kv_set(&g_prof, "n_imc_rs", "2");
    tl_profile_kv_set(&g_prof, "sf_sets", "4"); tl_profile_kv_set(&g_prof, "sf_ways", "2");
    CHECK(rc_all == 0, "every single-CHA conflict cell drains with every access complete");
    return 0;
}

int main(void)
{
    if (tl_profile_load(&g_prof, ENG_CSV, ENG_KV, TL_ROUND_NEAREST)) { fprintf(stderr, "FAIL: profile\n"); return 1; }
    if (addr_setup()) { fprintf(stderr, "FAIL: addr\n"); return 1; }
    static int (*const T[])(void) = {
        test_one_nc_read, test_repeat_read_c, test_read_then_partial_write_c, test_full_line_overwrite,
        test_hot_cold_mix, test_small_cache_eviction, test_replace_pending_then_touch, test_epoch_boundary,
        test_two_arrivals_one_fifo, test_long_latency_pipelined, test_far_home_two_trackers,
        test_far_owned_fill_writes_directory, test_sf_set_conflict_recall, test_dirty_recall, test_host_device_meet, test_llc_hit_read,
        test_cross_line_access, test_workload_equality, test_conservation, test_matrix_fuzz, test_single_cha_conflict,
    };
    static const char *const N[] = {
        "one_nc_read", "repeat_read_c", "read_then_partial_write_c", "full_line_overwrite",
        "hot_cold_mix", "small_cache_eviction", "replace_pending_then_touch", "epoch_boundary",
        "two_arrivals_one_fifo", "long_latency_pipelined", "far_home_two_trackers", "far_owned_fill_writes_directory",
        "sf_set_conflict_recall", "dirty_recall", "host_device_meet", "llc_hit_read",
        "cross_line_access", "workload_equality", "conservation", "matrix_fuzz", "single_cha_conflict",
    };
    for (size_t i = 0; i < sizeof T / sizeof T[0]; i++) {
        if (T[i]()) { fprintf(stderr, "  in test_%s\n", N[i]); return 1; }
    }
    tl_addr_free(&g_addr);
    tl_profile_free(&g_prof);
    printf("tl_engine_test: ALL PASS (%zu cases)\n", sizeof T / sizeof T[0]);
    return 0;
}
