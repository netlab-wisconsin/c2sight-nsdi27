/* Deterministic single-line host NTW timing; design:
 * doc/specs/2026-09-12-path12-host-ntw-bw-lat-ds.zh.md §3.2. */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <errno.h>
#include <immintrin.h>
#include <inttypes.h>
#include <numa.h>
#include <pthread.h>
#include <stdint.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

#include "exp.h"
#include "platform/plat_cpu.h"
#include "platform/plat_timer.h"
#include "platform/plat_mem.h"

#define LINE 64u
#define DEFAULT_POOL (64u << 10)
#define DEFAULT_SAMPLES 10240

typedef struct {
    const char *path;
    int probe_cpu, holder_cpu, home_node, samples, reps, payload_bytes, verify;
    uint64_t pool_bytes;
} cfg_t;

typedef struct {
    _Atomic unsigned request;
    _Atomic int ready, done, stop;
    char *line;
    int cpu;
} __attribute__((aligned(64))) holder_ctl_t;

typedef struct { uint64_t cycles; double ns, corrected; int aux; } sample_t;

static int cmp_double(const void *a, const void *b)
{
    const double x = *(const double *)a, y = *(const double *)b;
    return (x > y) - (x < y);
}

static double percentile(const double *in, size_t n, double q)
{
    if (!n) return 0.0;
    double *v = malloc(n * sizeof(*v));
    if (!v) return 0.0;
    memcpy(v, in, n * sizeof(*v)); qsort(v, n, sizeof(*v), cmp_double);
    size_t i = (size_t)(q * (double)(n - 1));
    double r = v[i]; free(v); return r;
}

static void summary(plat_report_t *r, const char *prefix, const double *v, size_t n)
{
    double mean = 0.0;
    for (size_t i = 0; i < n; i++) mean += v[i];
    mean /= n ? (double)n : 1.0;
    char key[64];
#define OUT(name, q) do { snprintf(key, sizeof(key), "%s_" name "_ns", prefix); \
    plat_report_kv_dbl(r, key, percentile(v, n, q)); } while (0)
    OUT("p25", .25); OUT("p50", .50); OUT("p75", .75); OUT("p95", .95); OUT("p99", .99);
#undef OUT
    snprintf(key, sizeof(key), "%s_mean_ns", prefix); plat_report_kv_dbl(r, key, mean);
}

static void *holder_main(void *arg)
{
    holder_ctl_t *c = arg;
    if (plat_cpu_pin_and_ramp(c->cpu) == 0) {
        c->ready = -1;
        return NULL;
    }
    unsigned seen = 0;
    while (!c->stop) {
        while (!c->stop && c->request == seen) _mm_pause();
        if (c->stop) break;
        seen = c->request;
        for (int j = 0; j < 8; j++)
            ((volatile uint64_t *)c->line)[j] = UINT64_C(0xa5a5a5a5a5a5a5a5);
        _mm_mfence();
        c->ready = 1;
        while (!c->stop && !c->done) _mm_pause();
        c->done = 0;
        c->ready = 0;
    }
    return NULL;
}

#pragma GCC push_options
#pragma GCC target("avx2")
static uint64_t ntw(char *p, int bytes)
{
    const __m256i x = _mm256_set1_epi64x((long long)UINT64_C(0x5a5a5a5a5a5a5a5a));
    uint64_t t0 = host_tsc_begin();
    _mm256_stream_si256((__m256i *)p, x);
    if (bytes == 64) _mm256_stream_si256((__m256i *)(p + 32), x);
    _mm_mfence();
    return host_tsc_end(t0);
}
#pragma GCC pop_options

static uint64_t frame_ticks(void)
{
    uint64_t t0 = host_tsc_begin();
    _mm_mfence();
    return host_tsc_end(t0);
}

int main(int argc, char **argv)
{
    cfg_t c = { .path = "P1_M", .probe_cpu = 48, .holder_cpu = 32,
                .home_node = 1, .samples = DEFAULT_SAMPLES, .reps = 1,
                .pool_bytes = DEFAULT_POOL, .payload_bytes = 64, .verify = 0 };
    const plat_opt_t opts[] = {
        { "path", PLAT_OPT_STR, &c.path, "P1_M | P2_I | P3_M (remote holder, local home) | P4_I (remote home)" },
        { "payload-bytes", PLAT_OPT_INT, &c.payload_bytes, "32 (NTW partial) | 64 (NTWF full)" },
        { "verify", PLAT_OPT_INT, &c.verify, "1 checks written/retained bytes after every sample (smoke only)" },
        { "probe-cpu", PLAT_OPT_INT, &c.probe_cpu, "timed issuer CPU" },
        { "holder-cpu", PLAT_OPT_INT, &c.holder_cpu, "P1_M setup holder CPU" },
        { "home-node", PLAT_OPT_INT, &c.home_node, "NUMA node for target pool" },
        { "samples", PLAT_OPT_INT, &c.samples, "actual one-op samples per rep" },
        { "reps", PLAT_OPT_INT, &c.reps, "repetitions in this process" },
        { "pool-bytes", PLAT_OPT_U64, &c.pool_bytes, "aligned target pool (default 64 KiB)" },
        { NULL, 0, NULL, NULL }
    };
    const plat_pre_cfg_t pre = { .need_root = 1, .need_msr = 1, .need_bar = 0,
                                 .bdf = NULL, .unfreeze_pmon = 0 };
    exp_ctx_t *ctx = exp_init(argc, argv, "host_ntw_probe",
        "deterministic one-line host NTW timing", opts, &pre);
    if (!ctx) return 1;
    const int p1 = !strcmp(c.path, "P1_M"), p2 = !strcmp(c.path, "P2_I");
    const int p3 = !strcmp(c.path, "P3_M"), p4 = !strcmp(c.path, "P4_I");
    const int held = p1 || p3;
    if ((!p1 && !p2 && !p3 && !p4) || c.samples < 1 || c.reps < 1 || c.pool_bytes < LINE ||
        (c.payload_bytes != 32 && c.payload_bytes != 64) ||
        (c.verify != 0 && c.verify != 1) ||
        plat_cpu_pkg(c.probe_cpu) != 1 || c.home_node != (p4 ? 0 : 1) ||
        c.pool_bytes % LINE || c.probe_cpu == c.holder_cpu ||
        (held && plat_cpu_pkg(c.holder_cpu) != (p3 ? 0 : 1)) ||
        (held && plat_cpu_pkg(c.probe_cpu) == plat_cpu_pkg(c.holder_cpu) &&
         plat_cpu_core_id(c.probe_cpu) == plat_cpu_core_id(c.holder_cpu))) {
        fprintf(stderr, "REFUSED: invalid path/sample/pool or probe/holder topology\n");
        exp_finish(ctx); return 2;
    }
    plat_report_kv(ctx->rep, "path", "%s", c.path);
    plat_report_kv_int(ctx->rep, "samples_per_rep", c.samples);
    plat_report_kv_int(ctx->rep, "payload_bytes", c.payload_bytes);
    plat_report_kv(ctx->rep, "arm", "%s", c.payload_bytes == 64 ? "NTWF" : "NTW");
    plat_report_csv_header(ctx->rep,
        "rep,sample_id,line_id,raw_cycles,raw_ns,frame_p50_ns,corrected_ns,tsc_aux\n");
    if (ctx->dry_run) {
        plat_report_say(ctx->rep, "[dry-run] %s probe=%d holder=%d node=%d samples=%d reps=%d\n",
                        c.path, c.probe_cpu, c.holder_cpu, c.home_node, c.samples, c.reps);
        return exp_finish(ctx) ? 1 : 0;
    }
    if (plat_cpu_pin_and_ramp(c.probe_cpu) == 0) { exp_finish(ctx); return 1; }
    long long pf_probe = plat_cpu_prefetch_disable(c.probe_cpu);
    long long pf_holder = held ? plat_cpu_prefetch_disable(c.holder_cpu) : -1;
    plat_buf_t buf = {0};
    if (plat_buf_alloc(&buf, (size_t)c.pool_bytes + 2 * LINE, c.home_node, PLAT_PAGE_4K) != 0) {
        fprintf(stderr, "REFUSED: NUMA allocation or mlock failed: %s\n", strerror(errno));
        if (pf_probe >= 0) plat_cpu_prefetch_restore(c.probe_cpu, pf_probe);
        if (pf_holder >= 0) plat_cpu_prefetch_restore(c.holder_cpu, pf_holder);
        exp_finish(ctx); return 1;
    }
    char *pool = (char *)buf.base + LINE;
    memset(buf.base, 0xa5, buf.bytes);
    plat_report_kv(ctx->rep, "numa_verified", "true");
    plat_report_kv(ctx->rep, "page_size", "4K");
    holder_ctl_t ctl; memset(&ctl, 0, sizeof(ctl)); ctl.cpu = c.holder_cpu;
    pthread_t holder; int holder_started = 0;
    if (held && pthread_create(&holder, NULL, holder_main, &ctl) == 0) holder_started = 1;
    if (held && !holder_started) {
        fprintf(stderr, "holder thread creation failed\n"); plat_buf_free(&buf);
        if (pf_probe >= 0) plat_cpu_prefetch_restore(c.probe_cpu, pf_probe);
        if (pf_holder >= 0) plat_cpu_prefetch_restore(c.holder_cpu, pf_holder);
        exp_finish(ctx); return 1;
    }
    const size_t n = (size_t)c.samples;
    sample_t *s = calloc(n, sizeof(*s)); double *raw = calloc(n, sizeof(*raw));
    double *frame = calloc(n, sizeof(*frame)); double *corr = calloc(n, sizeof(*corr));
    int rc = (!s || !raw || !frame || !corr);
    for (int rep = 1; !rc && rep <= c.reps; rep++) {
        for (size_t i = 0; i < n; i++) {
            const size_t line = (i * 997u) % (c.pool_bytes / LINE);
            char *p = pool + line * LINE;
            if (c.verify) memset(p, 0xa5, LINE);
            _mm_clflush(p); _mm_mfence();
            if (held) {
                ctl.line = p; __sync_synchronize(); ctl.request++;
                while (!ctl.ready) _mm_pause();
                if (ctl.ready < 0) { rc = 1; break; }
            }
            s[i].cycles = ntw(p, c.payload_bytes); s[i].ns = (double)host_tsc_to_ns(s[i].cycles);
            { unsigned aux; (void)__rdtscp(&aux); s[i].aux = (int)aux; }
            raw[i] = s[i].ns;
            frame[i] = (double)host_tsc_to_ns(frame_ticks());
            if (c.verify) {
                for (int j = 0; j < (int)LINE; j++)
                    if ((unsigned char)p[j] != (j < c.payload_bytes ? 0x5a : 0xa5)) rc = 1;
                for (int j = 0; j < (int)LINE; j++)
                    if ((unsigned char)((char *)buf.base)[j] != 0xa5 ||
                        (unsigned char)pool[c.pool_bytes+j] != 0xa5) rc = 1;
            }
            if (held) { ctl.done = 1; while (ctl.ready) _mm_pause(); }
            if (rc) { fprintf(stderr, "FAIL: byte correctness sample %zu\n", i); break; }
        }
        if (rc) break;
        const double frame50 = percentile(frame, n, .50);
        for (size_t i = 0; i < n; i++) { corr[i] = raw[i] - frame50; s[i].corrected = corr[i]; }
        plat_report_kv_dbl(ctx->rep, "frame_p50_ns", frame50);
        summary(ctx->rep, "raw", raw, n); summary(ctx->rep, "corrected", corr, n);
        for (size_t i = 0; i < n; i++)
            plat_report_csv_row(ctx->rep, "%d,%zu,%zu,%" PRIu64 ",%.3f,%.3f,%.3f,%d",
                rep, i, (i * 997u) % (c.pool_bytes / LINE), s[i].cycles, raw[i], frame50,
                corr[i], s[i].aux);
    }
    if (held) { ctl.stop = 1; ctl.request++; pthread_join(holder, NULL); }
    plat_report_kv(ctx->rep, "byte_check", "%s", c.verify ? (rc ? "FAIL" : "PASS") : "not_requested");
    free(corr); free(frame); free(raw); free(s); plat_buf_free(&buf);
    if (pf_probe >= 0) plat_cpu_prefetch_restore(c.probe_cpu, pf_probe);
    if (pf_holder >= 0) plat_cpu_prefetch_restore(c.holder_cpu, pf_holder);
    return exp_finish(ctx) || rc ? 1 : 0;
}
