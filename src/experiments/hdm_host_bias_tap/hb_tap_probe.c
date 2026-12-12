/* Host HDM initial-pass throughput with a narrow media trace.
 * Design: doc/specs/2026-09-08-hdm-host-bias-tap-rerun-ds.zh.md.
 * Reuses the original bandwidth actors; never launches a device request.
 */
#include <immintrin.h>
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include "exp.h"
#include "bandwidth/bw_alloc.h"
#include "bandwidth/bw_host.h"
#include "device/hdm_discover.h"
#include "device/hdm_drain.h"
#include "device/hdm_monitor.h"
#include "platform/plat_cpu.h"

static const char *state = "M", *bdf = "0000:bd:00.1";
static int readers = 8, rounds = 50, warmup = 3000, tap_lines = 1, no_tap, idle_control;
static long long window = 8LL << 20, tap_offset = 512LL << 10, tap_delta;
static const plat_opt_t OPTS[] = {
    {"state", PLAT_OPT_STR, &state, "RS holder state: M, E, or I"},
    {"bdf", PLAT_OPT_STR, &bdf, "device PF1 BDF"},
    {"readers", PLAT_OPT_INT, &readers, "LS reader cores, 1..16"},
    {"rounds", PLAT_OPT_INT, &rounds, "measured rebuild/read rounds"},
    {"warmup-ms", PLAT_OPT_INT, &warmup, "discarded warm-up duration"},
    {"window-bytes", PLAT_OPT_U64, &window, "HDM window, multiple of 2 MiB"},
    {"tap-offset", PLAT_OPT_U64, &tap_offset, "sample byte offset in allocation"},
    {"tap-delta-bytes", PLAT_OPT_U64, &tap_delta, "previously calibrated device offset minus PA (this rig: 0)"},
    {"tap-lines", PLAT_OPT_INT, &tap_lines, "sample window in 64 B lines, 1..32"},
    {"no-tap", PLAT_OPT_FLAG, &no_tap, "bandwidth twin with capture disabled"},
    {"idle-control", PLAT_OPT_FLAG, &idle_control, "rebuild and capture an idle 2 ms window without a measured read"},
    {0}
};

typedef struct {
    exp_ctx_t *exp;
    bw_buf_t *buf;
    bw_holder_t *holder;
    hdm_drain_t *tap;
    uint64_t first_line;
    unsigned round;
    int bad;
    hdm_drain_counts_t before;
} run_t;

static void flush_bytes(char *p, size_t n)
{
    for (size_t i = 0; i < n; i += 64) _mm_clflush(p + i);
    _mm_mfence();
}

static int setup(void *arg)
{
    run_t *x = arg;
    if (x->bad) return -1;
    if (x->holder) return bw_holder_reestablish(x->holder);
    for (int c = 0; c < x->buf->nchunks; c++)
        flush_bytes(x->buf->chunks[c].virt, x->buf->chunks[c].bytes);
    return 0;
}

/* Stop capture only after the read's response tail; wait for the small ring
 * to drain before examining its buffer. Neither wait is in the read timer. */
static int finish_capture(hdm_drain_t *d)
{
    usleep(2000);
    if (hdm_drain_run_stop(d)) return -1;
    unsigned prev = 0;
    int stable = 0;
    for (int i = 0; i < 100 && stable < 3; i++) {
        usleep(1000);
        unsigned n = hdm_drain_capture_n(d);
        stable = n == prev ? stable + 1 : 0;
        prev = n;
    }
    hdm_drain_capture_disarm(d);
    return hdm_drain_err(d) || stable < 3 ? -1 : 0;
}

static void mark(void *arg, int begin)
{
    run_t *x = arg;
    if (!x->tap || x->bad) return;
    if (begin) {
        hdm_drain_counts(x->tap, &x->before);
        hdm_drain_capture_arm(x->tap);
        if (hdm_drain_run_start(x->tap)) x->bad = 1;
        return;
    }
    if (finish_capture(x->tap)) x->bad = 1;
    hdm_drain_counts_t after;
    hdm_drain_counts(x->tap, &after);
    unsigned n = hdm_drain_capture_n(x->tap);
    const trace_evt_t *ev = hdm_drain_capture_buf(x->tap);
    uint64_t cnt[4] = {0};
    for (unsigned i = 0; i < n; i++) {
        if (ev[i].source != TRC_HDM || ev[i].sub > HDM_PH_B) { x->bad = 1; continue; }
        cnt[ev[i].sub]++;
        if ((ev[i].sub == HDM_PH_AR || ev[i].sub == HDM_PH_AW) &&
            (ev[i].addr < x->first_line || ev[i].addr >= x->first_line + tap_lines))
            x->bad = 1;
    }
    /* A narrow sample should leave orders of magnitude of FIFO headroom.
     * This gate detects excess traffic, not priority or BEAT_DONE loss.
     * A valid row is not a proof that every media event was captured. */
    uint64_t lost = after.cap_lost - x->before.cap_lost;
    if (n >= 256 || lost) x->bad = 1;
    char name[64];
    snprintf(name, sizeof(name), "pass_%03u.csv", ++x->round);
    FILE *f = plat_report_raw(x->exp->rep, name);
    if (!f) x->bad = 1;
    else hdm_drain_capture_dump(x->tap, f);
    plat_report_csv_row(x->exp->rep,
        "%u,%s,%d,%lld,%d,%" PRIu64 ",%" PRIu64 ",%" PRIu64 ",%" PRIu64 ",%u,%" PRIu64 ",%d",
        x->round, state, readers, tap_offset, tap_lines,
        cnt[HDM_PH_AR], cnt[HDM_PH_AW], cnt[HDM_PH_R], cnt[HDM_PH_B], n, lost, !x->bad);
}

static int calibrate(run_t *x)
{
    uint64_t off = (uint64_t)tap_offset;
    bw_chunk_t *chunk = NULL;
    for (int i = 0; i < x->buf->nchunks; i++) {
        if (off < x->buf->chunks[i].bytes) { chunk = &x->buf->chunks[i]; break; }
        off -= x->buf->chunks[i].bytes;
    }
    if (!chunk || off + 4096 > chunk->bytes) return -1;
    char *p = (char *)chunk->virt + off;
    uint64_t pa = chunk->phys + off;
    /* Recheck the previously discovered mapping with a filtered 4 KiB
     * walk, then verify it with a second independent cold walk. */
    long long delta = 0;
    unsigned ar = 0, stride = 0;
    for (int attempt = 0; attempt < 2; attempt++) {
        flush_bytes(p, 4096);
        usleep(3000);
        if (attempt == 0 && hdm_drain_filter(x->tap, pa + tap_delta, 64)) return -1;
        hdm_drain_capture_arm(x->tap);
        if (hdm_drain_run_start(x->tap)) return -1;
        uint64_t acc = 0;
        for (unsigned i = 0; i < 64; i++) {
            acc += *(volatile uint64_t *)(p + 64*i);
            _mm_lfence();
            usleep(100);
        }
        __asm__ __volatile__("" :: "r"(acc));
        if (finish_capture(x->tap)) return -1;
        FILE *f = plat_report_raw(x->exp->rep, attempt ? "calibration.csv" : "discovery.csv");
        if (!f) return -1;
        hdm_drain_capture_dump(x->tap, f);
        const trace_evt_t *ev = hdm_drain_capture_buf(x->tap);
        unsigned n = hdm_drain_capture_n(x->tap);
        if (attempt == 0) {
            unsigned matches = 0;
            for (unsigned i = 0; i < n; i++) {
                if (ev[i].source != TRC_HDM || ev[i].sub != HDM_PH_AR || ev[i].addr % 64) continue;
                trace_evt_t candidate[128];
                unsigned nc = 0;
                for (unsigned j = 0; j < n; j++)
                    if (ev[j].source == TRC_HDM && ev[j].sub == HDM_PH_AR &&
                        ev[j].addr >= ev[i].addr && ev[j].addr < ev[i].addr + 64) {
                        if (nc == 128) break;
                        candidate[nc++] = ev[j];
                    }
                long long d = 0;
                unsigned a = 0, s = 0;
                if (!hdm_offset_delta(candidate, nc, pa/64, 64, &d, &a, &s)) {
                    matches++; delta=d; ar=a; stride=s;
                }
            }
            if (matches != 1) {
                plat_report_say(x->exp->rep, "DISCOVERY FAILED: %u candidate walks\n", matches);
                return -1;
            }
            x->first_line = (uint64_t)((long long)(pa/64) + delta);
            if (hdm_drain_filter(x->tap, x->first_line*64, 64)) return -1;
        } else if (hdm_offset_delta(ev, n, pa/64, 64, &delta, &ar, &stride) ||
                   (uint64_t)((long long)(pa/64) + delta) != x->first_line) {
            plat_report_say(x->exp->rep, "CALIBRATION FAILED: %u ARs; inspect raw/calibration.csv\n", ar);
            return -1;
        }
    }
    x->first_line = (uint64_t)((long long)(pa/64) + delta);
    plat_report_kv_int(x->exp->rep, "tap_pa", pa);
    plat_report_kv_int(x->exp->rep, "tap_device_offset", x->first_line*64);
    plat_report_kv_int(x->exp->rep, "calibration_ar", ar);
    plat_report_kv_int(x->exp->rep, "ar_stride", stride);
    plat_report_say(x->exp->rep, "CALIBRATION pa=0x%llx device_offset=0x%llx AR=%u stride=%u\n",
                    (unsigned long long)pa, (unsigned long long)(x->first_line*64), ar, stride);
    for (unsigned parity = 0; parity < 2; parity++) {
        flush_bytes(p, 4096);
        usleep(3000);
        hdm_drain_capture_arm(x->tap);
        if (hdm_drain_run_start(x->tap)) return -1;
        uint64_t acc = 0;
        for (unsigned i = parity; i < 64; i += 2) {
            acc += *(volatile uint64_t *)(p + 64*i);
            _mm_lfence();
            usleep(100);
        }
        __asm__ __volatile__("" :: "r"(acc));
        if (finish_capture(x->tap)) return -1;
        FILE *f = plat_report_raw(x->exp->rep, parity ? "cal_odd.csv" : "cal_even.csv");
        if (!f) return -1;
        hdm_drain_capture_dump(x->tap, f);
        uint64_t cnt[4] = {0};
        const trace_evt_t *ev = hdm_drain_capture_buf(x->tap);
        for (unsigned i = 0; i < hdm_drain_capture_n(x->tap); i++) cnt[ev[i].sub]++;
        plat_report_say(x->exp->rep, "PARITY %u AR=%llu AW=%llu R=%llu B=%llu\n", parity,
            (unsigned long long)cnt[0], (unsigned long long)cnt[2],
            (unsigned long long)cnt[1], (unsigned long long)cnt[3]);
        plat_report_kv_int(x->exp->rep, parity ? "cal_odd_ar" : "cal_even_ar", cnt[0]);
    }
    return hdm_drain_filter(x->tap, x->first_line*64, (uint32_t)tap_lines);
}

int main(int argc, char **argv)
{
    plat_pre_cfg_t pre = {.need_root=1, .need_msr=1, .need_bar=1};
    exp_ctx_t *exp = exp_init(argc, argv, "hb_tap_probe",
        "host HDM initial-pass throughput and sampled media AR/AW", OPTS, &pre);
    if (!exp) return 1;
    int rc = 1;
    run_t x = {.exp=exp};
    if (strlen(state) != 1 || !strchr("MEI", state[0]) || readers < 1 || readers > 16 ||
        rounds < 1 || warmup < 0 || window < (2LL<<20) || window > (16LL<<20) ||
        window % (2LL<<20) || tap_offset < 0 || tap_offset % 4096 ||
        tap_offset + 4096 > window || tap_lines < 1 || tap_lines > 32 || !exp->out_dir) {
        fprintf(stderr, "Invalid state/readers/rounds/window/tap range, or missing --out-dir\n");
        goto out;
    }
    if (exp->dry_run) { rc = 0; goto out; }
    if (plat_cpu_pin(30)) goto out;
    for (int cpu = 0; cpu < 8; cpu++) if (plat_cpu_prefetch_off(cpu) < 0) goto out;
    for (int cpu = 48; cpu < 48+readers; cpu++) if (plat_cpu_prefetch_off(cpu) < 0) goto out;
    if (plat_cpu_prefetch_off(30) < 0) goto out;
    int node = -1;
    if (hdm_discover(&node) || node < 0) goto out;
    x.buf = bw_alloc((size_t)window, node, BW_HP_2M);
    if (!x.buf || !x.buf->used_hugetlb || bw_buf_pa_within_node(x.buf, node) != 1) goto out;
    if (!no_tap) {
        hdm_drain_cfg_t dc = {.bdf=bdf, .cap_max=4096, .poll_ns=2000};
        x.tap = hdm_drain_start(&dc);
        if (!x.tap || calibrate(&x)) goto out;
    }
    if (state[0] != 'I') {
        bw_hold_cfg_t hc = {.mode=state[0]=='M' ? BW_HOLD_DIRTY : BW_HOLD_SHARED,
                           .ncpus=8, .split=BW_SPLIT_CONTIG, .window_bytes=(uint64_t)window};
        for (int i = 0; i < 8; i++) hc.cpus[i] = i;
        x.holder = bw_holder_start(x.buf, &hc);
        if (!x.holder || bw_holder_placed_bytes(x.holder) != (uint64_t)window) goto out;
    }
    int cpus[16];
    for (int i = 0; i < readers; i++) cpus[i] = 48+i;
    bw_host_cfg_t cfg = {.nthreads=readers, .cpus=cpus, .warm_pass=1,
        .warm_rounds=(uint64_t)rounds, .window_bytes=(uint64_t)window,
        .cond_cpu_want=31, .round_setup=setup, .round_setup_ctx=&x,
        .round_mark=mark, .round_mark_ctx=&x};
    bw_host_res_t result;
    if (warmup) {
        bw_host_cfg_t wc = cfg;
        wc.warm_rounds=1; wc.warm_warmup_ms=warmup; wc.round_mark=NULL;
        if (bw_host_stream(x.buf, &wc, &result)) goto out;
    }
    plat_report_csv_header(exp->rep, "round,state,readers,tap_offset,tap_lines,ar,aw,r,b,events,cap_lost,valid");
    if (idle_control) {
        memset(&result, 0, sizeof(result));
        for (int r = 0; r < rounds; r++) {
            if (setup(&x)) goto out;
            mark(&x, 1);
            usleep(2000);
            mark(&x, 0);
            if (x.bad) goto out;
        }
    } else if (bw_host_stream(x.buf, &cfg, &result) || x.bad) goto out;
    double gbs = result.seconds > 0 ? (double)result.bytes_done / result.seconds / 1e9 : 0;
    plat_report_kv_dbl(exp->rep, "active_bw_gb_s", gbs);
    plat_report_kv_dbl(exp->rep, "active_seconds", result.seconds);
    plat_report_kv_int(exp->rep, "completed_bytes", result.bytes_done);
    plat_report_say(exp->rep, "RESULT state=%s readers=%d rounds=%d tap=%d active_gb_s=%.6f active_s=%.9f bytes=%llu\n",
        state, readers, rounds, !no_tap, gbs, result.seconds, (unsigned long long)result.bytes_done);
    rc=0;
out:
    if (x.tap) {
        if (hdm_drain_run_stop(x.tap) || hdm_drain_filter(x.tap, 0, 0)) rc=1;
        hdm_drain_stop(x.tap);
    }
    if (x.holder) bw_holder_stop(x.holder);
    if (x.buf) bw_free(x.buf);
    plat_report_kv_bool(exp->rep, "valid", rc == 0);
    if (exp_finish(exp)) rc=1;
    return rc;
}
