/* tl_profile_test.c — the modules.csv / host_profile.kv loader (plan Task 8).
 * Pins: the frozen 15-column header, ns and cycles -> ticks with the recorded
 * rounding, socket scoping, `unknown` never becoming 0, and the two schema
 * refusals (a queued row without port intervals, a duplicate row). */
#undef NDEBUG
#include <stdio.h>
#include <string.h>
#include "tl_profile.h"
#define CHECK(c, msg) do { if (!(c)) { fprintf(stderr, "FAIL: %s\n", msg); return 1; } } while (0)

#define MIN_CSV "tests/unit/data/tl_profile_min/modules.csv"
#define MIN_KV  "tests/unit/data/tl_profile_min/host_profile.kv"

static int write_bad(const char *path, const char *body)
{
    FILE *f = fopen(path, "w");
    if (!f) return -1;
    fputs("module_id,socket,instance,queue_group,service_kind,operation,latency_value,latency_unit,"
          "source_clock_hz,enqueue_interval_cycles,dequeue_interval_cycles,evidence,source_path,source_key,notes\n", f);
    fputs(body, f);
    fclose(f);
    return 0;
}

int main(void)
{
    tl_profile_t p;
    CHECK(tl_profile_load(&p, MIN_CSV, MIN_KV, TL_ROUND_NEAREST) == 0, "loads");
    CHECK(p.n_rows == 5, "row count");
    CHECK(p.n_kv == 15, "kv count: 10 of Task 8 + llc_sets/llc_ways + the three keys tl_host_init demands");
    const tl_mod_row_t *r = tl_profile_find(&p, "host_ingress", "prq", TL_SOCK_RS);
    CHECK(r && r->queued && r->latency_ticks == 54067 && r->enq_iv_cycles == 1, "22 ns -> 54067 ticks, both sockets");
    CHECK(!strcmp(r->queue_group, "ingress_prq") && !strcmp(r->instance, "cha*"), "queue group + instance");
    r = tl_profile_find(&p, "cxl_d2h", "cross", TL_SOCK_RS);
    CHECK(r == NULL, "LS-only row is absent on RS");
    r = tl_profile_find(&p, "cxl_d2h", "cross", TL_SOCK_LS);
    CHECK(r && !r->queued && r->latency_ticks == tl_ns_to_ticks(45.0, TL_ROUND_NEAREST), "LS-only row is present on LS");
    r = tl_profile_find(&p, "upi_ls2rs", "cross", TL_SOCK_LS);
    CHECK(r && !r->queued && r->latency_ticks == 82276, "77 cycles @2.3 GHz = 33.478 ns = 82276 ticks");
    CHECK(r->source_clock_hz == 2300000000ULL, "the source clock is kept, not rescaled (D5)");
    r = tl_profile_find(&p, "llc_service", "deposit", TL_SOCK_LS);
    CHECK(r && r->latency_ticks == TL_LAT_UNKNOWN && !strcmp(r->evidence, "unknown"), "unknown is not 0");
    uint64_t v; CHECK(tl_profile_kv_u64(&p, "sf_ways", &v) == 0 && v == 2, "kv u64");
    CHECK(tl_profile_kv(&p, "nope") == NULL, "absent kv");
    CHECK(!strcmp(tl_profile_kv(&p, "profile_id"), "test_min"), "kv string");
    CHECK(p.modules_hash != 0 && p.host_kv_hash != 0, "hashes");
    /* an override is applied AND recorded, so the manifest shows the run was not the frozen profile */
    CHECK(tl_profile_kv_set(&p, "sf_ways", "8") == 0, "kv_set");
    CHECK(tl_profile_kv_u64(&p, "sf_ways", &v) == 0 && v == 8, "override took");
    CHECK(strstr(p.kv_overrides, "sf_ways=8"), "override recorded");
    CHECK(tl_profile_kv_set(&p, "brand_new", "1") == 0 && tl_profile_kv(&p, "brand_new") != NULL, "kv_set can add");
    tl_profile_free(&p);

    /* a queued row with an empty interval must be rejected (ds s7.3) */
    CHECK(write_bad("/tmp/tl_bad_modules.csv", "sf_service,both,cha*,sf,queued,lookup,22,ns,,,,assumed,,,\n") == 0, "write fixture");
    CHECK(tl_profile_load(&p, "/tmp/tl_bad_modules.csv", MIN_KV, TL_ROUND_NEAREST) == -1, "queued row without intervals rejected");
    /* a delay_only row that carries an interval would silently become a FIFO */
    CHECK(write_bad("/tmp/tl_bad_modules.csv", "cxl_d2h,LS,link,,delay_only,cross,45,ns,,1,1,assumed,,,\n") == 0, "write fixture");
    CHECK(tl_profile_load(&p, "/tmp/tl_bad_modules.csv", MIN_KV, TL_ROUND_NEAREST) == -1, "delay_only row with intervals rejected");
    /* cycles without a source clock cannot be converted */
    CHECK(write_bad("/tmp/tl_bad_modules.csv", "upi_ls2rs,both,upi,,delay_only,cross,77,cycles,,,,derived,x,y,\n") == 0, "write fixture");
    CHECK(tl_profile_load(&p, "/tmp/tl_bad_modules.csv", MIN_KV, TL_ROUND_NEAREST) == -1, "cycles without source_clock_hz rejected");
    /* a duplicate (module_id, operation, socket) would make find() order-dependent */
    CHECK(write_bad("/tmp/tl_bad_modules.csv",
                    "sf_service,both,cha*,sf,queued,lookup,22,ns,,1,1,assumed,,,\n"
                    "sf_service,LS,cha*,sf,queued,lookup,30,ns,,1,1,assumed,,,\n") == 0, "write fixture");
    CHECK(tl_profile_load(&p, "/tmp/tl_bad_modules.csv", MIN_KV, TL_ROUND_NEAREST) == -1, "duplicate row rejected");
    /* a renamed column is a load error, not a silent mis-read */
    {
        FILE *f = fopen("/tmp/tl_bad_modules.csv", "w");
        CHECK(f != NULL, "open");
        fputs("module_id,socket,instance,queue_group,service_kind,op,latency_value,latency_unit,"
              "source_clock_hz,enqueue_interval_cycles,dequeue_interval_cycles,evidence,source_path,source_key,notes\n", f);
        fclose(f);
    }
    CHECK(tl_profile_load(&p, "/tmp/tl_bad_modules.csv", MIN_KV, TL_ROUND_NEAREST) == -1, "renamed column rejected");
    /* an unparsable evidence level */
    CHECK(write_bad("/tmp/tl_bad_modules.csv", "sf_service,both,cha*,sf,queued,lookup,22,ns,,1,1,guess,,,\n") == 0, "write fixture");
    CHECK(tl_profile_load(&p, "/tmp/tl_bad_modules.csv", MIN_KV, TL_ROUND_NEAREST) == -1, "bad evidence rejected");

    puts("tl_profile_test: ALL PASS");
    return 0;
}
