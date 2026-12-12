/**
 * File: tests/unit/rswb_plan_test.c
 * Author: Peichen Guo (harness scaffolded with Claude)
 * Email: pguo36@wisc.edu
 * Description:
 *   The pure half of `rsf_ws_bwlat`
 *   (doc/specs/2026-08-28-rsf-ws-bwlat-ds.zh.md): the vocabulary, the three
 *   ladders, the shard split, the affine permutation's coverage, the pacing
 *   arithmetic, the write payload codec, the gate engine, the frozen CSV
 *   schema, the cell order, and the PMON event encodings.
 *
 *   NO ROOT, NO MSR, NO PMU, NO HUGEPAGES, NO FPGA. It links
 *   src/experiments/rsf_ws_bwlat/rswb_plan.c and rswb_pmon.c, and nothing
 *   else -- which is exactly why those two files are separate from
 *   rswb_worker.c and the probe.
 *
 *   WHAT EACH GROUP PINS, and why it is the check that matters:
 *
 *   t_vocab    The predecessor study's figure tokens ("Cross-Socket") must
 *              NOT parse. That study's `Cross-Socket` means "victim and fill
 *              are on two different sockets"; this one's `s0_s1dram` means
 *              "S0 cores read node-1 DRAM". A token that parses in both is
 *              how two result sets merge by accident. Also: the CSV
 *              namespace (`s0_hdm`) and the display namespace (`RS->HDM`)
 *              must never be the same string.
 *   t_ladder   `MB` is 2^20. If it ever becomes 10^6 the whole x axis shifts
 *              by 4.9% and stops meeting the old figures' points, which is
 *              the one thing ds §2 asks the conversion to preserve. Also
 *              pins the dense-rep band and the single ABSOLUTE B ladder.
 *   t_shard    A shard split that leaves a HOLE keeps every other witness
 *              clean while silently shrinking the working set on the x axis.
 *              And rule 1's floor on this rig (32 MiB over a 2 MiB L2 at
 *              0.75) must be 22 -- a smaller worker count makes the DRAM and
 *              LS-HDM controls hit private-cache capacity first, and then
 *              every path shows a knee.
 *   t_perm     One epoch must touch every active line exactly once. A
 *              permutation that repeats or skips turns the "footprint" on
 *              the x axis into a reuse distribution, which is precisely the
 *              failure ds §3.4 rejects random-with-replacement for. The
 *              64-bit product is checked at a shard size the top of the
 *              ladder actually reaches.
 *   t_pace     A token's duration must scale inversely with the pool target
 *              and directly with the worker count, and an unpaced request
 *              must come back as 0 so the worker needs no second code path.
 *   t_payload  The write cleanup's proof: tampering with the magic, the
 *              worker id or the index must all fail.
 *   t_gates    A set bit means FAILED. An unpaced cell must SKIP the
 *              achieved/target ratio but still be judged on its bin CV. And
 *              a blind counter must leave `perf_admitted` true -- collapsing
 *              the two verdicts into one boolean is what ds §5.4 forbids.
 *   t_csv      Header width == row width == RSWB_CSV_NCOL, and a NaN must
 *              serialise as the EMPTY field so a reader can tell "never
 *              opened" from "measured zero".
 *   t_order    A/C must alternate within a rep, and every rep's B order must
 *              be a COMPLETE permutation of the ladder.
 *   t_queue_load
 *              The 2026-08-29 queue-load patch: two rows with different
 *              ceilings must produce DIFFERENT absolute targets for the same
 *              `target_fraction` (never a minimum over rows); the per-row
 *              calibration must refuse a ceiling the machine did not hold
 *              still; and at or above that ceiling an undershoot must be
 *              `load_saturated` -- a datum that ENTERS the figure -- rather
 *              than a gate that deletes the curve's most important point.
 *   t_pmon     Every occupancy event must sit in slot 0 (it is counter-0
 *              only on this part and reads a silent 0 anywhere else), and
 *              the primary pass's IPQ/SNOOPS_SENT encodings must match
 *              re_rsf_probe's BI_SLOT bit for bit.
 */

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "platform/plat_msr.h"

#include "../../src/experiments/rsf_ws_bwlat/rswb_plan.h"
#include "../../src/experiments/rsf_ws_bwlat/rswb_pmon.h"

static int fails;
#define CHECK(c, ...) do {                                                     \
        if (!(c)) { fails++; printf("  FAIL "); printf(__VA_ARGS__);            \
                    printf("  (%s:%d)\n", __FILE__, __LINE__); }               \
    } while (0)

/* ------------------------------------------------------------------------ */

static void t_vocab(void)
{
    rswb_path_t p;
    CHECK(rswb_path_parse("s0_hdm", &p) == 0 && p == RSWB_PATH_S0_HDM, "s0_hdm");
    CHECK(rswb_path_parse("S0_S1DRAM", &p) == 0 && p == RSWB_PATH_S0_S1DRAM,
          "case-insensitive");
    CHECK(rswb_path_parse("Cross-Socket", &p) != 0,
          "the predecessor's figure token must NOT parse");
    CHECK(rswb_path_parse("Same-Socket", &p) != 0, "nor its sibling");
    CHECK(rswb_path_parse("", &p) != 0 && rswb_path_parse(NULL, &p) != 0,
          "empty and NULL are not paths");

    /* Two namespaces, ds §2. They must never be the same string. */
    CHECK(!strcmp(rswb_path_id(RSWB_PATH_S0_HDM), "s0_hdm"), "csv namespace");
    CHECK(!strcmp(rswb_path_label(RSWB_PATH_S0_HDM), "RS->HDM"), "display namespace");
    for (int i = 0; i < RSWB_PATH_N; i++)
        CHECK(strcmp(rswb_path_id((rswb_path_t)i),
                     rswb_path_label((rswb_path_t)i)) != 0,
              "path %d: id and label are distinct spellings", i);

    /* ds §3.1's table, one property per column. */
    CHECK(rswb_path_requester_socket(RSWB_PATH_S0_S0DRAM) == 0 &&
          rswb_path_requester_socket(RSWB_PATH_S0_S1DRAM) == 0 &&
          rswb_path_requester_socket(RSWB_PATH_S0_HDM)    == 0 &&
          rswb_path_requester_socket(RSWB_PATH_S1_HDM)    == 1,
          "requester sockets are 0,0,0,1");
    CHECK(!strcmp(rswb_path_target_kind(RSWB_PATH_S0_S1DRAM), "dram") &&
          !strcmp(rswb_path_target_kind(RSWB_PATH_S1_HDM), "hdm"), "target kind");
    int ntreat = 0;
    for (int i = 0; i < RSWB_PATH_N; i++) ntreat += rswb_path_is_treatment(i);
    CHECK(ntreat == 1 && rswb_path_is_treatment(RSWB_PATH_S0_HDM),
          "exactly one treatment path, and it is s0_hdm");

    rswb_op_t o; rswb_pat_t pat; rswb_mode_t m;
    CHECK(rswb_op_parse("write", &o) == 0 && o == RSWB_OP_WRITE, "op write");
    CHECK(rswb_op_parse("nt_write", &o) != 0, "NT store is not an op (ds 3.5)");
    CHECK(rswb_pat_parse("permute", &pat) == 0 && pat == RSWB_PAT_PERMUTE, "pattern");
    CHECK(rswb_pat_parse("random", &pat) != 0,
          "random-with-replacement is not a pattern here (ds 3.4)");
    CHECK(rswb_mode_parse("queue", &m) == 0 && m == RSWB_MODE_QUEUE, "mode");
    CHECK(rswb_mode_parse("fixed", &m) == 0 && m == RSWB_MODE_FIXED,
          "the 2026-09-11 fixed mode parses");
}

static void t_ladder(void)
{
    CHECK(RSWB_NWS == 13, "13 dense working-set points");
    CHECK(RSWB_WS_MB[0] == 1 && RSWB_WS_MB[RSWB_NWS - 1] == 32, "1 .. 32 MB");
    for (int i = 1; i < RSWB_NWS; i++)
        CHECK(RSWB_WS_MB[i] > RSWB_WS_MB[i - 1], "the ladder ascends at %d", i);

    /* THE conversion. 20 * 2^20, never 20e6. */
    CHECK(rswb_ws_bytes(20) == (size_t)20 * 1048576u, "MB is 2^20, not 10^6");
    CHECK(rswb_ws_bytes(32) == RSWB_MAX_ALLOC_B, "the top rung is the allocation");
    CHECK(rswb_ws_bytes(13) == 0 && rswb_ws_bytes(0) == 0,
          "a value off the ladder has no byte count");

    /* ds §4.4's dense band -- fixed in advance, not added after the curve. */
    for (int mb = 14; mb <= 24; mb += 2)
        CHECK(rswb_ws_reps(mb, 5, 7) == 7, "%d MB is in the rep=7 band", mb);
    CHECK(rswb_ws_reps(12, 5, 7) == 5 && rswb_ws_reps(28, 5, 7) == 5,
          "12 and 28 MB stay at rep=5");

    /* ds §4.2: one ABSOLUTE ladder for all six queue rows. */
    double t[RSWB_NTARGET];
    CHECK(rswb_target_ladder(100.0, t) == 0, "ladder from a ceiling");
    CHECK(fabs(t[0] - 5.0) < 1e-12 && fabs(t[RSWB_NTARGET - 1] - 97.0) < 1e-12,
          "0.05 and 0.97 of the ceiling");
    for (int i = 1; i < RSWB_NTARGET; i++)
        CHECK(t[i] > t[i - 1], "targets ascend at %d", i);
    CHECK(rswb_target_ladder(0.0, t) != 0 && rswb_target_ladder(-1.0, t) != 0 &&
          rswb_target_ladder(NAN, t) != 0 && rswb_target_ladder(INFINITY, t) != 0,
          "a ceiling that is not finite and positive is refused");

    /* The six queue rows: three s0_hdm anchors, three 28 MB controls. */
    CHECK(RSWB_NQROW == 6, "six queue rows");
    int nhdm = 0, nctl = 0;
    for (int i = 0; i < RSWB_NQROW; i++) {
        if (RSWB_QROW[i].path == RSWB_PATH_S0_HDM) nhdm++;
        else { nctl++; CHECK(RSWB_QROW[i].ws_mb == 28,
                             "control row %d is at 28 MB", i); }
        CHECK(rswb_ws_index(RSWB_QROW[i].ws_mb) >= 0,
              "queue row %d sits on the dense ladder", i);
    }
    CHECK(nhdm == 3 && nctl == 3, "3 treatment anchors + 3 controls");
    CHECK(RSWB_QROW[0].ws_mb == 12 && RSWB_QROW[1].ws_mb == 20 &&
          RSWB_QROW[2].ws_mb == 28, "below / knee / above");
}

static void t_shard(void)
{
    rswb_shard_t sh[RSWB_MAX_WORKERS];

    /* THE RIG FACT: 32 MiB working set over a 2 MiB per-core L2 at 0.75. */
    CHECK(rswb_min_worker_count(32u << 20, 2u << 20, 0.75) == 22,
          "ds 3.3 rule 1 floor on this rig is 22 workers");
    CHECK(rswb_min_worker_count(32u << 20, 2u << 20, 0.75) * 0 == 0, "no crash");
    CHECK(rswb_min_worker_count(0, 2u << 20, 0.75) == -1 &&
          rswb_min_worker_count(32u << 20, 0, 0.75) == -1 &&
          rswb_min_worker_count(32u << 20, 2u << 20, 0.0) == -1,
          "bad arguments are refused, not defaulted");

    /* An exact division and a ragged one. */
    for (long total = 16384; total <= 524288; total *= 2) {
        for (int nw = 22; nw <= 30; nw += 2) {
            CHECK(rswb_shard_split(total, nw, sh, RSWB_MAX_WORKERS) == nw,
                  "split %ld over %d", total, nw);
            CHECK(rswb_shard_ok(sh, nw, total),
                  "%ld over %d is disjoint and exactly covering", total, nw);
            CHECK(sh[0].n - sh[nw - 1].n <= 1,
                  "sizes differ by at most one line (%ld over %d)", total, nw);
            CHECK((long)rswb_shard_max_bytes(sh, nw) == sh[0].n * 64,
                  "max shard bytes is the largest shard");
        }
    }

    /* A HOLE must fail. This is the failure that leaves every other witness
     * clean while the x axis silently shrinks. */
    rswb_shard_split(16384, 22, sh, RSWB_MAX_WORKERS);
    sh[3].n -= 1;
    CHECK(!rswb_shard_ok(sh, 22, 16384), "one missing line is caught");
    rswb_shard_split(16384, 22, sh, RSWB_MAX_WORKERS);
    sh[5].first += 1;
    CHECK(!rswb_shard_ok(sh, 22, 16384), "an overlap is caught");

    CHECK(rswb_shard_split(1024, 0, sh, RSWB_MAX_WORKERS) == -1 &&
          rswb_shard_split(1024, 8, sh, 4) == -1,
          "a bad worker count or a short output is refused");
}

static void t_perm(void)
{
    /* Coverage over a wide spread of shard sizes, including primes, powers of
     * two and the ragged sizes a 22-way split actually produces. */
    static unsigned char scratch[(524288 + 7) / 8];
    const long sizes[] = { 1, 2, 3, 4, 5, 7, 8, 15, 16, 17, 63, 64, 100, 257,
                           744, 745, 1024, 4095, 4096, 23831, 65536 };
    for (size_t i = 0; i < sizeof(sizes) / sizeof(sizes[0]); i++) {
        const long n = sizes[i];
        const long a = rswb_perm_a(n, 0x1234567800ULL);
        const long b = rswb_perm_b(n, 0x1234567800ULL);
        CHECK(rswb_gcd(a, n) == 1, "gcd(a=%ld, n=%ld) == 1", a, n);
        CHECK(b >= 0 && b < n, "b=%ld is in [0,%ld)", b, n);
        CHECK(rswb_perm_verify(a, b, n, scratch),
              "n=%ld: one epoch touches every line exactly once", n);
    }

    /* The affine identity itself. */
    CHECK(rswb_perm_at(3, 5, 7, 0) == 5, "(3*0+5) mod 7");
    CHECK(rswb_perm_at(3, 5, 7, 1) == 1, "(3*1+5) mod 7");
    CHECK(rswb_perm_at(3, 5, 7, 4) == 3, "(3*4+5) mod 7");

    /* THE 64-BIT PRODUCT. The top of the ladder gives a 22-way split of
     * 524288 lines, so a * i reaches ~2^38. A 32-bit product wraps and the
     * walk stops being a permutation without any other symptom. */
    const long big = 524288;
    const long ab = rswb_perm_a(big, 99), bb = rswb_perm_b(big, 99);
    CHECK(ab > 1 && rswb_gcd(ab, big) == 1, "a=%ld coprime to 2^19", ab);
    CHECK(rswb_perm_verify(ab, bb, big, scratch),
          "a full 32 MB single-shard epoch is still a permutation");

    /* Determinism: the same seed must give the same walk in another process,
     * or the raw sample vectors cannot be replayed against the addresses. */
    CHECK(rswb_perm_a(4096, 7) == rswb_perm_a(4096, 7) &&
          rswb_perm_b(4096, 7) == rswb_perm_b(4096, 7), "deterministic in seed");
    CHECK(rswb_perm_a(4096, 7) != rswb_perm_a(4096, 8) ||
          rswb_perm_b(4096, 7) != rswb_perm_b(4096, 8),
          "a different seed rotates the walk");

    /* The multiplier must not degenerate to a small stride: that would put
     * consecutive accesses on adjacent lines and hand the spatial locality
     * back (ds 3.4). */
    for (uint64_t s = 0; s < 64; s++) {
        const long a = rswb_perm_a(65536, s);
        CHECK(a > 4 && a < 65536 - 4, "seed %llu: a=%ld is not a tiny stride",
              (unsigned long long)s, a);
    }

    /* THE STEPPER AND THE DEFINITION MUST AGREE FOR EVERY i. The worker walks
     * rswb_perm_next() because rswb_perm_at()'s two 64-bit modulos would make
     * the loop compute-bound; that is only safe while the two are the same
     * sequence, so it is proved rather than asserted in a comment. */
    for (size_t si = 0; si < sizeof(sizes) / sizeof(sizes[0]); si++) {
        const long n = sizes[si];
        const long a = rswb_perm_a(n, 0xFEEDULL), b = rswb_perm_b(n, 0xFEEDULL);
        long k = b;
        for (long i = 0; i < n; i++, k = rswb_perm_next(k, a, n))
            if (k != rswb_perm_at(a, b, n, i)) {
                CHECK(0, "n=%ld i=%ld: stepper %ld != definition %ld",
                      n, i, k, rswb_perm_at(a, b, n, i));
                break;
            }
    }
    /* And it must never leave [0, n). */
    CHECK(rswb_perm_next(9, 5, 10) == 4 && rswb_perm_next(4, 5, 10) == 9,
          "the stepper wraps with one conditional subtract");

    CHECK(!rswb_perm_verify(2, 0, 4, scratch), "a NON-coprime a is rejected");
    CHECK(!rswb_perm_verify(1, 0, 0, scratch) &&
          !rswb_perm_verify(1, 0, 4, NULL), "bad arguments are rejected");
}

static void t_pace(void)
{
    /* 8 lines per token, 20 workers, a pool target of 1e9 ops/s:
     * per worker 5e7 ops/s -> 160 ns per token -> 160 * 2.4 = 384 ticks. */
    const double t = rswb_pace_ticks(1e9, 20, 8, 2.4);
    CHECK(fabs(t - 384.0) < 1e-6, "token is %.6f ticks, want 384", t);
    /* Inversely proportional to the pool target. */
    CHECK(fabs(rswb_pace_ticks(2e9, 20, 8, 2.4) - 192.0) < 1e-6, "2x rate, half");
    /* Directly proportional to the worker count: more workers means each one
     * gets a smaller share, so its token lasts longer. */
    CHECK(fabs(rswb_pace_ticks(1e9, 40, 8, 2.4) - 768.0) < 1e-6, "2x workers");
    /* And to the token size. */
    CHECK(fabs(rswb_pace_ticks(1e9, 20, 16, 2.4) - 768.0) < 1e-6, "2x batch");

    /* Every "no throttle" spelling must come back as 0 so the worker needs no
     * second code path for an unpaced window. */
    CHECK(rswb_pace_ticks(RSWB_UNPACED_TARGET, 20, 8, 2.4) == 0.0, "unpaced");
    CHECK(rswb_pace_ticks(0.0, 20, 8, 2.4) == 0.0, "zero target");
    CHECK(rswb_pace_ticks(NAN, 20, 8, 2.4) == 0.0, "NaN target");
    CHECK(rswb_pace_ticks(1e9, 0, 8, 2.4) == 0.0, "no workers");
    CHECK(rswb_pace_ticks(1e9, 20, 0, 2.4) == 0.0, "no batch");
    CHECK(rswb_pace_ticks(1e9, 20, 8, 0.0) == 0.0, "uncalibrated TSC");

    CHECK(rswb_pace_q16(1.0) == 65536ULL, "q16 of one tick");
    CHECK(rswb_pace_q16(384.0) == 384ULL * 65536ULL, "q16 of the token above");
    CHECK(rswb_pace_q16(0.0) == 0 && rswb_pace_q16(NAN) == 0, "q16 of nothing");
    /* A sub-tick token must NOT quantise to zero -- that is the whole reason
     * the deadline is fixed point rather than a double. */
    CHECK(rswb_pace_q16(0.01) > 0, "a 0.01-tick token survives quantisation");
}

static void t_payload(void)
{
    const uint64_t v = rswb_payload(7, 3, 0x12345);
    CHECK(rswb_payload_ok(v, 7, 0x12345), "round trip");
    CHECK(!rswb_payload_ok(v, 8, 0x12345), "a different worker fails");
    CHECK(!rswb_payload_ok(v, 7, 0x12346), "a different line fails");
    CHECK(!rswb_payload_ok(v ^ (1ULL << 50), 7, 0x12345), "a broken magic fails");
    CHECK(!rswb_payload_ok(0, 7, 0x12345), "a zeroed page fails");
    /* The epoch rides along but is deliberately NOT verified: the last epoch
     * to touch a given line is not knowable from outside the worker. */
    CHECK(rswb_payload_ok(rswb_payload(7, 999, 0x12345), 7, 0x12345),
          "any epoch verifies");
    CHECK(rswb_payload(7, 3, 0x12345) != rswb_payload(7, 4, 0x12345),
          "but the epoch IS carried");
}

static void t_gates(void)
{
    rswb_thresh_t th; rswb_thresh_default(&th);
    rswb_metrics_t m;

    /* A fully clean cell. */
    memset(&m, 0, sizeof m);
    m.topology_ok = m.page_ok = m.disjoint_ok = m.prefetch_ok = 1;
    m.reset_ok = m.shard_ok = m.coverage_ok = m.recovery_ok = m.freq_ok = 1;
    m.l2_bytes = 2u << 20; m.max_shard_bytes = 1u << 20;
    m.worst_ramp_ns = 21.0;
    m.unpaced = 0; m.target_mops = 100.0; m.achieved_mops = 100.0;
    m.rate_bin_cv = 0.01;
    /* NAN = "the uniform bins were not taken", so every case below that only
     * sets rate_bin_cv keeps being judged on the aggregate, exactly as a paced
     * cell is. The cases that DO exercise the uniform gate set it explicitly. */
    m.uniform_rate_bin_cv = NAN;
    m.pool_balance = 1.02;
    m.warm_epochs = 4; m.measure_epochs = 10;
    m.warm_rate_rel = 0.01; m.warm_bi_rel = 0.02;
    m.sample_count = 9000;
    m.pmon_open = 1; m.delta_ok = 1;
    m.clockticks_s0 = 1e9; m.clockticks_s1 = 1e9;
    CHECK(rswb_gates(&m, &th) == 0, "a clean cell sets no bit (got 0x%x)",
          rswb_gates(&m, &th));
    CHECK(rswb_perf_admitted(0) && rswb_counter_admitted(0), "clean is admitted");
    CHECK(!strcmp(rswb_reject_reason(0), ""), "and has no reject reason");

    /* ds §5.4: an unpaced cell skips the achieved/target ratio -- but its bin
     * CV is still judged, or "achieved" could be one burst and a silence. */
    rswb_metrics_t u = m;
    u.unpaced = 1; u.target_mops = 0.0; u.achieved_mops = 12345.0;
    CHECK(!(rswb_gates(&u, &th) & RSWB_G_RATE), "unpaced skips the target ratio");
    u.rate_bin_cv = 0.20;
    CHECK(rswb_gates(&u, &th) & RSWB_G_RATE, "unpaced is still judged on bin CV");

    /* A paced cell outside the band. */
    rswb_metrics_t r = m; r.achieved_mops = 80.0;
    CHECK(rswb_gates(&r, &th) & RSWB_G_RATE, "achieved/target 0.80 fails");
    r.achieved_mops = 97.0;
    CHECK(!(rswb_gates(&r, &th) & RSWB_G_RATE), "0.97 is inside [0.95,1.05]");

    /* G_SHARD's second condition: a shard over 0.75 * L2. THIS is what stops
     * the controls from showing a private-cache knee. */
    rswb_metrics_t s = m; s.max_shard_bytes = (size_t)(1.6 * (double)(2u << 20));
    CHECK(rswb_gates(&s, &th) & RSWB_G_SHARD, "a shard past 0.75*L2 fails");

    /* AN UNBALANCED POOL IS *NOT* A TOPOLOGY FAILURE (ds rev 2 §5.4).
     *
     * Rev 1 set G_TOPOLOGY on the spread, which made a co-tenant and the
     * measured capacity effect the same event. The read campaign then lost
     * every repetition at 16, 18 and 22 MB. The 34x spread observed at 18 MB
     * must now set G_POOL_SPLIT and LEAVE G_TOPOLOGY CLEAR. */
    /* G_RATE JUDGES THE UNIFORM-PROGRESS BINS (ds rev 2 §4.4). Under the
     * epoch-lead credit a blocked worker contributes no operations, so the
     * AGGREGATE's bins are bursty by construction -- gating on them rejected
     * the credit-bounded mode for doing what the credit asks (measured at
     * 14 MB: aggregate CV 0.07-0.19 against a 0.05 ceiling while the pool was
     * advancing uniformly). */
    rswb_metrics_t cv = m;
    cv.rate_bin_cv = 0.19; cv.uniform_rate_bin_cv = 0.01;
    CHECK(!(rswb_gates(&cv, &th) & RSWB_G_RATE),
          "a bursty aggregate with steady uniform progress PASSES G_RATE");
    cv.uniform_rate_bin_cv = 0.19;
    CHECK(rswb_gates(&cv, &th) & RSWB_G_RATE,
          "bursty uniform progress fails it");
    cv.rate_bin_cv = 0.01; cv.uniform_rate_bin_cv = NAN;
    CHECK(!(rswb_gates(&cv, &th) & RSWB_G_RATE),
          "with no uniform bins it falls back to the aggregate");
    cv.rate_bin_cv = 0.19;
    CHECK(rswb_gates(&cv, &th) & RSWB_G_RATE,
          "and the fallback still judges a paced cell exactly as before");

    rswb_metrics_t bal = m; bal.balance_no_sampler = 34.0;
    unsigned fbal = rswb_gates(&bal, &th);
    CHECK(fbal & RSWB_G_POOL_SPLIT, "a 34x spread sets G_POOL_SPLIT");
    CHECK(!(fbal & RSWB_G_TOPOLOGY), "and does NOT set G_TOPOLOGY");
    CHECK(!strcmp(rswb_reject_reason(fbal), "G_POOL_SPLIT"),
          "reject_reason says G_POOL_SPLIT, got %s", rswb_reject_reason(fbal));
    bal.balance_no_sampler = 1.10;
    CHECK(!(rswb_gates(&bal, &th) & RSWB_G_POOL_SPLIT),
          "a 1.10x spread passes");
    bal.balance_no_sampler = NAN;
    CHECK(!(rswb_gates(&bal, &th) & RSWB_G_POOL_SPLIT),
          "an unmeasured balance is not a failure");

    /* The RAW balance -- sampler included -- no longer sets any gate. At
     * 22 MB it read 1.27-1.33 against a 1.25 ceiling, and the fixed sample
     * worker is the denominator of that ratio. */
    rswb_metrics_t raw = m; raw.pool_balance = 1.33;
    CHECK(rswb_gates(&raw, &th) == 0,
          "the raw sampler-inclusive balance sets nothing (0x%x)",
          rswb_gates(&raw, &th));

    /* A REAL topology error still sets G_TOPOLOGY and is performance-fatal. */
    rswb_metrics_t topo = m; topo.topology_ok = 0;
    const unsigned ft = rswb_gates(&topo, &th);
    CHECK(ft & RSWB_G_TOPOLOGY, "a socket/node mismatch sets G_TOPOLOGY");
    CHECK(!rswb_perf_admitted(ft), "and is performance-fatal");
    CHECK(!rswb_split_admitted(ft), "and is fatal to the split diagnostic too");

    /* A `balanced` cell that broke its own credit did not run the workload
     * its mode column claims. */
    rswb_metrics_t cr = m; cr.lead_max = 4; cr.lead_worst = 9;
    CHECK(rswb_gates(&cr, &th) & RSWB_G_POOL_SPLIT,
          "an over-credit lead sets G_POOL_SPLIT");
    cr.lead_worst = 4;
    CHECK(!(rswb_gates(&cr, &th) & RSWB_G_POOL_SPLIT),
          "a lead exactly at the credit is inside it");

    /* G_FREQ: a downclocked core is partly clock, not protocol. */
    rswb_metrics_t f = m; f.worst_ramp_ns = 44.0;
    CHECK(rswb_gates(&f, &th) & RSWB_G_FREQ, "a 44 ns ramp floor fails");

    /* THE VERDICT SPLIT. A blind counter must not cost the latency point. */
    rswb_metrics_t b = m; b.blind = RSWB_CB_S1_RRQ;
    const unsigned fb = rswb_gates(&b, &th);
    CHECK(fb == RSWB_G_AMBIENT, "only G_AMBIENT (got 0x%x)", fb);
    CHECK(rswb_perf_admitted(fb), "a blind counter keeps perf_admitted");
    CHECK(!rswb_counter_admitted(fb), "but not counter_admitted");

    /* The counters were never opened: same split. */
    rswb_metrics_t np = m; np.pmon_open = 0;
    const unsigned fp = rswb_gates(&np, &th);
    CHECK(fp == RSWB_G_PMON, "no PMON is G_PMON alone (got 0x%x)", fp);
    CHECK(rswb_perf_admitted(fp) && !rswb_counter_admitted(fp),
          "an absent counter never kills the latency cell");

    /* But a construction failure kills BOTH. */
    rswb_metrics_t bad = m; bad.page_ok = 0;
    CHECK(!rswb_perf_admitted(rswb_gates(&bad, &th)) &&
          !rswb_counter_admitted(rswb_gates(&bad, &th)),
          "a 4 KiB fallback invalidates the performance too");

    /* A missing BI/op stationarity witness is a COUNTER problem, not a
     * steadiness failure -- it must not fail G_STEADY. */
    rswb_metrics_t nb = m; nb.warm_bi_rel = NAN;
    CHECK(!(rswb_gates(&nb, &th) & RSWB_G_STEADY),
          "an unmeasured BI/op does not fail G_STEADY");
    /* A missing RATE stationarity witness, however, IS a steadiness failure. */
    nb = m; nb.warm_rate_rel = NAN;
    CHECK(rswb_gates(&nb, &th) & RSWB_G_STEADY,
          "an unmeasured warm rate DOES fail G_STEADY");

    CHECK(rswb_gates(NULL, &th) == RSWB_G_ALL, "NULL metrics fail everything");

    /* Names, and the two namespaces that must never be OR'd. */
    for (unsigned bit = 1; bit <= RSWB_G_ALL; bit <<= 1)
        CHECK(strcmp(rswb_gate_name(bit), "?") != 0, "gate 0x%x is named", bit);
    for (unsigned bit = 1; bit <= RSWB_CB_ALL; bit <<= 1)
        CHECK(strcmp(rswb_blind_name(bit), "?") != 0, "blind 0x%x is named", bit);
    CHECK(!strcmp(rswb_reject_reason(RSWB_G_PAGE | RSWB_G_RATE), "G_PAGE"),
          "reject_reason names the FIRST failing gate");
}

static void t_csv(void)
{
    CHECK(rswb_csv_count_fields(RSWB_CSV_HEADER) == RSWB_CSV_NCOL,
          "header has %d fields, RSWB_CSV_NCOL says %d",
          rswb_csv_count_fields(RSWB_CSV_HEADER), RSWB_CSV_NCOL);

    /* ds §7's first column, and the version it is frozen at. */
    CHECK(!strncmp(RSWB_CSV_HEADER, "schema_version,", 15),
          "schema_version is the first column");
    CHECK(RSWB_SCHEMA_VERSION == 6, "the schema is at version 6");
    /* Every column ds §7 lists must be present. Spot-check the ones a
     * refactor is most likely to rename. */
    const char *must[] = { ",ws_bytes,", ",ws_display_mb,", ",achieved_line_gbps,",
                           ",s0_tor_ipq,", ",s1_snoops_sent,", ",s0_sf_evict,",
                           ",s1_sf_evict,", ",s1_wbq,", ",s0_ipq_tor_ns,",
                           ",perf_admitted,", ",counter_admitted,",
                           ",counter_blind,", ",reject_reason,",
                           /* ds rev 2 §7's tail */
                           ",raw_aggregate_mops,", ",uniform_progress_mops,",
                           ",uniform_progress_line_gbps,",
                           ",worker_rate_p10,", ",worker_rate_p90,",
                           ",fast_worker_count,", ",slow_worker_count,",
                           ",worker_balance_no_sampler,",
                           ",uniform_perf_admitted,", ",split_admitted,",
                           ",pool_split,", ",epoch_lead_max,", ",sampling,",
                           /* schema 4: the 2026-08-29 queue-load patch */
                           ",queue_arm,", ",own_ceiling_mops,",
                           ",target_fraction,", ",achieved_fraction,",
                           ",load_saturated,", ",queue_load_admitted,",
                           ",sample_worker_index,", ",s0_tor_ipq_per_s,",
                           /* schema 6: the 2026-09-11 fixed-rate rerun */
                           ",fixed_admitted,", ",fixed_saturated,",
                           "ceiling_ref_mops" };
    for (size_t i = 0; i < sizeof(must) / sizeof(must[0]); i++)
        CHECK(strstr(RSWB_CSV_HEADER, must[i]) != NULL,
              "the header carries %s", must[i]);

    char buf[8192];
    rswb_row_t r;
    rswb_row_init(&r);
    r.run_id = "t"; r.logical_cell_id = "c"; r.pass_id = "primary";
    r.phase = "AC"; r.mode = RSWB_MODE_UNPACED; r.rep = 2;
    r.op = RSWB_OP_READ; r.pattern = RSWB_PAT_PERMUTE; r.path = RSWB_PATH_S0_HDM;
    r.page_policy = "2M"; r.worker_cpus = "4|5|6"; r.reject_reason = "";
    r.git_sha = "abc"; r.host_id = "h"; r.boot_id = "b"; r.lowrate_source = "";
    const int w = rswb_row_fmt(&r, buf, sizeof buf);
    CHECK(w > 0 && (size_t)w < sizeof buf, "the row fits (%d bytes)", w);
    CHECK(rswb_csv_count_fields(buf) == RSWB_CSV_NCOL,
          "row has %d fields, want %d", rswb_csv_count_fields(buf), RSWB_CSV_NCOL);

    /* A NaN must be the EMPTY field: "never opened" != "measured zero". */
    CHECK(strstr(buf, ",,") != NULL, "an unmeasured column serialises empty");
    { const size_t L = strlen(buf);
      CHECK(L >= 3 && !strcmp(buf + L - 3, ",,,"),
            "schema 6's three fixed columns are EMPTY from the probe"); }
    CHECK(strstr(buf, ",nan,") == NULL && strstr(buf, ",NaN,") == NULL &&
          strstr(buf, ",-nan,") == NULL, "no NaN literal ever reaches the CSV");
    /* A measured zero must still be a zero. */
    r.s0_tor_ipq = 0.0;
    rswb_row_fmt(&r, buf, sizeof buf);
    CHECK(strstr(buf, ",0,") != NULL, "a measured zero is written as 0");

    /* worker_cpus must be '|'-separated: a comma there widens every row. */
    CHECK(strchr("4|5|6", ',') == NULL, "the list separator is not a comma");

    /* The machine namespace, not the display one, reaches the CSV. */
    CHECK(strstr(buf, ",s0_hdm,") != NULL, "path_id is the CSV token");
    CHECK(strstr(buf, "RS->HDM") == NULL, "a display label never reaches the CSV");

    /* Truncation must be detectable, not silent. */
    char tiny[16];
    CHECK(rswb_row_fmt(&r, tiny, sizeof tiny) > (int)sizeof tiny,
          "a short buffer reports the length it WOULD have needed");
}

static void t_order(void)
{
    /* A/C alternate within a rep (ds §4.4) -- over the 13-point ladder the
     * unpaced cell must not always be first or always second. */
    int first = 0;
    for (int rep = 0; rep < 7; rep++)
        for (int i = 0; i < RSWB_NWS; i++)
            first += rswb_ac_first_is_unpaced(rep, i, 0xC0FFEEULL);
    CHECK(first > 10 && first < 7 * RSWB_NWS - 10,
          "unpaced goes first %d/%d times -- neither always nor never",
          first, 7 * RSWB_NWS);
    CHECK(rswb_ac_first_is_unpaced(3, 5, 1) == rswb_ac_first_is_unpaced(3, 5, 1),
          "and it is reproducible");

    /* Every rep's B order is a COMPLETE permutation of the ladder. */
    int ord[RSWB_NTARGET], seen[RSWB_NTARGET];
    for (int rep = 0; rep < 5; rep++) {
        CHECK(rswb_target_order(RSWB_NTARGET, rep, 0xABCDULL, ord,
                                RSWB_NTARGET) == RSWB_NTARGET,
              "rep %d order", rep);
        memset(seen, 0, sizeof seen);
        for (int i = 0; i < RSWB_NTARGET; i++) {
            CHECK(ord[i] >= 0 && ord[i] < RSWB_NTARGET, "in range");
            seen[ord[i]]++;
        }
        for (int i = 0; i < RSWB_NTARGET; i++)
            CHECK(seen[i] == 1, "rep %d visits target %d exactly once", rep, i);
    }
    /* Balanced: even reps ascend, odd reps descend, so a monotone drift
     * cannot masquerade as a rate effect. */
    int a0[RSWB_NTARGET], a1[RSWB_NTARGET];
    rswb_target_order(RSWB_NTARGET, 0, 0, a0, RSWB_NTARGET);
    rswb_target_order(RSWB_NTARGET, 1, 0, a1, RSWB_NTARGET);
    CHECK(a0[0] != a1[0] || RSWB_NTARGET == 1, "rep 0 and rep 1 differ");
    CHECK(rswb_target_order(RSWB_NTARGET, 0, 0, a0, 2) == -1,
          "a short output is refused, not truncated");

    char buf[128], buf2[128];
    CHECK(!strcmp(rswb_cell_id(RSWB_OP_WRITE, RSWB_PATH_S0_HDM, 20,
                               RSWB_MODE_LOWRATE, 2e7, 3, buf, sizeof buf),
                  "write.s0_hdm.20MB.lowrate.20M.r3"), "cell id: %s", buf);
    CHECK(!strcmp(rswb_cell_id(RSWB_OP_READ, RSWB_PATH_S1_HDM, 28,
                               RSWB_MODE_UNPACED, -1.0, 0, buf, sizeof buf),
                  "read.s1_hdm.28MB.unpaced.unpaced.r0"), "cell id: %s", buf);
    /* THE RATE IS PART OF THE IDENTITY. Two targets of one sweep-B row must
     * NOT share an id: if they do, the pass join ties a queue pass at one
     * offered load to a primary pass at another, and the reducer reads ten
     * different measurements as repetitions of one. */
    rswb_cell_id(RSWB_OP_READ, RSWB_PATH_S0_HDM, 28, RSWB_MODE_QUEUE,
                 1e7, 0, buf, sizeof buf);
    rswb_cell_id(RSWB_OP_READ, RSWB_PATH_S0_HDM, 28, RSWB_MODE_QUEUE,
                 9.7e7, 0, buf2, sizeof buf2);
    CHECK(strcmp(buf, buf2) != 0,
          "two targets of one queue row have distinct ids (%s vs %s)", buf, buf2);
}

static void t_disjoint(void)
{
    const uint64_t alo[] = { 0x1000, 0x4000 }, ahi[] = { 0x2000, 0x5000 };
    const uint64_t blo[] = { 0x2000 }, bhi[] = { 0x4000 };
    CHECK(rswb_pa_disjoint(alo, ahi, 2, blo, bhi, 1), "adjacent, not overlapping");
    const uint64_t clo[] = { 0x1800 }, chi[] = { 0x1900 };
    CHECK(!rswb_pa_disjoint(alo, ahi, 2, clo, chi, 1), "contained ranges overlap");
    const uint64_t dlo[] = { 0x0, 0x0 }, dhi[] = { 0xFFFFFFFF, 0x0 };
    CHECK(!rswb_pa_disjoint(alo, ahi, 2, dlo, dhi, 2), "a spanning range overlaps");
    CHECK(rswb_pa_disjoint(alo, ahi, 0, blo, bhi, 1), "an empty set is disjoint");
}

static void t_pmon(void)
{
    /* OCCUPANCY IS COUNTER-0 ONLY on this part (TOR_OCCUPANCY: uncore guide
     * Table 2-76; RxC_OCCUPANCY: Table 2-109). A group that puts one anywhere
     * else reads a silent zero, and a residency computed from it is a
     * fabricated number rather than a missing one. */
    for (int g = 0; g < RSWB_PMON_NPASS; g++) {
        const rswb_pmon_pass_t *p = rswb_pmon_pass(g);
        CHECK(p != NULL, "pass %d exists", g);
        if (!p) continue;
        CHECK(p->name && *p->name, "pass %d is named", g);
        for (int s = 0; s < RSWB_PMON_NSLOT; s++) {
            const int occ = (p->evt[s].event == CHA_EV_TOR_OCCUPANCY ||
                             p->evt[s].event == CHA_EV_RxC_OCCUPANCY);
            CHECK(!occ || s == 0,
                  "pass %s slot %d holds an occupancy event outside counter 0",
                  p->name, s);
        }
    }

    /* Only ONE occupancy event per pass -- two would both want counter 0. */
    for (int g = 0; g < RSWB_PMON_NPASS; g++) {
        const rswb_pmon_pass_t *p = rswb_pmon_pass(g);
        int nocc = 0;
        for (int s = 0; s < RSWB_PMON_NSLOT; s++)
            nocc += (p->evt[s].event == CHA_EV_TOR_OCCUPANCY ||
                     p->evt[s].event == CHA_EV_RxC_OCCUPANCY);
        CHECK(nocc <= 1, "pass %s asks for %d counter-0 events", p->name, nocc);
    }

    /* The primary pass must match re_rsf_probe's BI_SLOT bit for bit -- ds
     * §5.1 makes that file the authority for these encodings. */
    const rswb_pmon_pass_t *pr = rswb_pmon_pass(RSWB_PMON_PRIMARY);
    CHECK(pr->evt[RSWB_PM_IPQ].event == CHA_EV_TOR_INSERTS &&
          pr->evt[RSWB_PM_IPQ].umask == TOR_UMASK_IPQ &&
          pr->evt[RSWB_PM_IPQ].umask_ext ==
              ((uint64_t)TOR_XTRA_NOFILT << TOR_XTRA_SHIFT),
          "primary IPQ == BI_SLOT's TOR_INSERTS.IPQ");
    CHECK(pr->evt[RSWB_PM_SNOOP].event == CHA_EV_SNOOPS_SENT &&
          pr->evt[RSWB_PM_SNOOP].umask == SNOOPS_SENT_PMON_UMASK_ALL_MASK &&
          pr->evt[RSWB_PM_SNOOP].umask_ext == 0,
          "primary SNOOP == BI_SLOT's SNOOPS_SENT.ALL");
    CHECK(pr->evt[RSWB_PM_SFEV].event == CHA_EV_SF_EVICTION &&
          pr->evt[RSWB_PM_SFEV].umask == UM_SF_EVICTION_ANY,
          "primary SF_EVICTION covers M|E|S");
    CHECK(pr->evt[RSWB_PM_CLK].event == CHA_EV_CLOCKTICKS,
          "primary carries the shutter validator");

    /* Every pass needs a shutter validator or a G_PMON zero is unreadable --
     * except the reject pass, whose four slots are all reject/retry counters
     * plus a clocktick. */
    for (int g = 0; g < RSWB_PMON_NPASS; g++) {
        const rswb_pmon_pass_t *p = rswb_pmon_pass(g);
        int nclk = 0;
        for (int s = 0; s < RSWB_PMON_NSLOT; s++)
            nclk += (p->evt[s].event == CHA_EV_CLOCKTICKS);
        CHECK(nclk >= 1, "pass %s has no CLOCKTICKS validator", p->name);
    }

    /* Residency: uncore cycles per insert, converted with the RECORDED uncore
     * frequency. A zero denominator must give NaN, not a huge number. */
    CHECK(fabs(rswb_residency_ns(2300, 1, 2.3e9) - 1000.0) < 1e-6,
          "2300 cycles at 2.3 GHz per insert is 1000 ns");
    CHECK(isnan(rswb_residency_ns(2300, 0, 2.3e9)), "no inserts -> NaN");
    CHECK(isnan(rswb_residency_ns(2300, 1, 0.0)), "no frequency -> NaN");
    CHECK(isnan(rswb_residency_ns(-1, 1, 2.3e9)), "a clamped delta -> NaN");
}

/* ---- ds rev 2: the two bandwidth metrics, the split, the credit --------- */

static void t_pool_split(void)
{
    /* THE SPLIT MEASURED AT 18 MB, as raw ops. Two survivors at DRAM-class
     * rate, six shards that lost their tracking entry. Both metrics are
     * computed from the SAME window and they must disagree by ~10x -- that
     * disagreement is the whole reason rev 2 exists. */
    const uint64_t ops[8]  = { 480000, 480000, 15000, 15000,
                               15000,  15000,  15000, 15000 };
    long           nl[8];
    for (int i = 0; i < 8; i++) nl[i] = 1000;
    const long active = 8000;

    const double raw = 480000.0 * 2 + 15000.0 * 6;
    const double uni = rswb_uniform_progress_ops(ops, nl, 8, active);
    /* min_i(ops_i/n_i) = 15 epochs; 15 * 8000 lines = 120000 operations. */
    CHECK(fabs(uni - 120000.0) < 1e-6, "uniform progress is 120000, got %.1f", uni);
    CHECK(raw / uni > 8.0, "the two metrics differ by %.1fx", raw / uni);

    /* A uniform pool: the two agree exactly. */
    uint64_t u8[8]; for (int i = 0; i < 8; i++) u8[i] = 40000;
    CHECK(fabs(rswb_uniform_progress_ops(u8, nl, 8, active) - 320000.0) < 1e-6,
          "a uniform pool's two metrics agree");

    /* A shard with no lines is a split bug, not a slow worker. */
    long bad[8]; for (int i = 0; i < 8; i++) bad[i] = 1000;
    bad[3] = 0;
    CHECK(rswb_uniform_progress_ops(ops, bad, 8, active) == 0.0,
          "an empty shard refuses to produce a number");
    CHECK(rswb_uniform_progress_ops(NULL, nl, 8, active) == 0.0, "NULL ops");
    CHECK(rswb_uniform_progress_ops(ops, nl, 0, active) == 0.0, "empty pool");

    /* THE SAMPLER IS THE DENOMINATOR. The 22 MB shape: a pool that is
     * uniform apart from worker 0, which carries the serialized sampler.
     * Included it reads 1.30 and trips a 1.25 ceiling; excluded it is 1.02. */
    const uint64_t s22[6] = { 77000, 100000, 99000, 98000, 100000, 99000 };
    const double with_s = rswb_balance_excl(s22, 6, -1);
    const double no_s   = rswb_balance_excl(s22, 6, 0);
    CHECK(with_s > 1.25, "sampler included: %.3f trips the ceiling", with_s);
    CHECK(no_s < 1.25, "sampler excluded: %.3f does not", no_s);
    CHECK(!isfinite(rswb_balance_excl(s22, 1, 0)), "one worker has no spread");
    const uint64_t z[3] = { 0, 10, 20 };
    CHECK(!isfinite(rswb_balance_excl(z, 3, -1)), "a zero minimum is not a ratio");

    /* WORKER RATE, NOT WORKER OPS. Under the epoch-lead credit every worker
     * ends with nearly the same op count; the split then shows only in how
     * long each one was allowed to run. */
    const uint64_t bops[4]  = { 100000, 100000, 100000, 100000 };
    const uint64_t busy[4]  = { 1000000000ULL, 1000000000ULL,
                                9000000000ULL, 9000000000ULL };
    uint64_t rate[4];
    CHECK(rswb_worker_rates(bops, busy, 4, rate) == 0, "rates computed");
    CHECK(rate[0] == 100000 && rate[2] == 11111,
          "rate is ops/s: %llu %llu",
          (unsigned long long)rate[0], (unsigned long long)rate[2]);
    CHECK(rswb_balance_excl(bops, 4, -1) == 1.0,
          "the OP counts look perfectly balanced");

    int fast = -1, slow = -1;
    const uint64_t med = rswb_split_classify(rate, 4, 0.5, &fast, &slow);
    CHECK(med > 0, "a median rate came back");
    CHECK(fast == 2 && slow == 2, "2 fast / 2 slow, got %d / %d", fast, slow);

    uint64_t flat[4]; for (int i = 0; i < 4; i++) flat[i] = 50000;
    rswb_split_classify(flat, 4, 0.5, &fast, &slow);
    CHECK(fast == 4 && slow == 0, "a uniform pool is 4 fast / 0 slow");

    /* THE 18 MB SHAPE, and the reason the reference is the MAX.
     * Measured 2026-08-29: twenty of twenty-two workers at ~22 Mop/s and two
     * survivors at ~498. The MEDIAN is then 22 -- inside the slow group -- so
     * "below half the median" is "below 11" and classifies NOBODY, on the rung
     * with the largest split in the whole campaign. Against the max it is
     * 20 slow / 2 fast, which is what the per-worker rates show. */
    uint64_t m18[22];
    for (int i = 0; i < 22; i++) m18[i] = (i < 2) ? 498000000u : 22000000u;
    rswb_split_classify(m18, 22, 0.5, &fast, &slow);
    CHECK(slow == 20 && fast == 2,
          "the 18 MB shape is 20 slow / 2 fast, got %d / %d", slow, fast);
    CHECK(rswb_split_classify(m18, 22, 0.5, NULL, NULL) == 22000000u,
          "and the returned median is still the pool median, not the reference");
    CHECK(rswb_split_classify(NULL, 4, 0.5, &fast, &slow) == 0, "NULL rates");

    /* THE CREDIT. Pure, so the worker's wait condition is testable with no
     * threads at all. */
    CHECK(!rswb_credit_blocked(10, 10, 4), "level with the pool: run");
    CHECK(!rswb_credit_blocked(14, 10, 4), "exactly at the credit: run");
    CHECK(rswb_credit_blocked(15, 10, 4), "one past the credit: wait");
    CHECK(!rswb_credit_blocked(99, 10, 0), "credit 0 disables the check");
    /* A worker can read a pool minimum published a moment after its own
     * counter advanced. That transient must not wrap into a huge lead. */
    CHECK(!rswb_credit_blocked(3, 7, 4), "min ahead of me is not a lead");

    const uint64_t g[5] = { 9, 4, 7, 12, 4 };
    CHECK(rswb_group_min(g, 5) == 4, "group min");
    CHECK(rswb_group_min(NULL, 5) == 0, "NULL groups");

    /* ---- the four admission verdicts ---- */
    CHECK(rswb_mode_progress_bounded(RSWB_MODE_BALANCED), "balanced is bounded");
    CHECK(rswb_mode_progress_bounded(RSWB_MODE_LOWRATE), "paced is bounded");
    CHECK(!rswb_mode_progress_bounded(RSWB_MODE_UNPACED),
          "free-running unpaced is NOT bounded");
    CHECK(rswb_mode_is_unpaced(RSWB_MODE_BALANCED) &&
          rswb_mode_is_unpaced(RSWB_MODE_UNPACED), "both carry no target");
    CHECK(!rswb_mode_needs_sampling(RSWB_MODE_BALANCED) &&
          !rswb_mode_needs_sampling(RSWB_MODE_UNPACED),
          "bandwidth cells do not sample");
    CHECK(rswb_mode_needs_sampling(RSWB_MODE_LOWRATE), "lowrate does");
    /* spec 2026-09-11 §3.2: `fixed` is paced, progress-bounded and sampled,
     * so one cell can publish both its latency and its bandwidth. */
    CHECK(rswb_mode_progress_bounded(RSWB_MODE_FIXED), "fixed is bounded");
    CHECK(!rswb_mode_is_unpaced(RSWB_MODE_FIXED), "fixed carries a target");
    CHECK(rswb_mode_needs_sampling(RSWB_MODE_FIXED), "fixed samples");
    CHECK(!strcmp(rswb_mode_name(RSWB_MODE_FIXED), "fixed"),
          "fixed names itself");
    { rswb_mode_t mm;
      CHECK(rswb_mode_parse("balanced_unpaced", &mm) == 0 &&
            mm == RSWB_MODE_BALANCED, "the mode token round-trips");
      CHECK(!strcmp(rswb_mode_name(RSWB_MODE_BALANCED), "balanced_unpaced"),
            "and names itself the same way"); }

    const unsigned sp = RSWB_G_POOL_SPLIT;
    CHECK(rswb_perf_admitted(sp), "a split cell keeps perf_admitted");
    CHECK(!rswb_uniform_admitted(sp, 1), "but never uniform_perf_admitted");
    CHECK(rswb_split_admitted(sp), "and IS admitted to the split diagnostic");
    CHECK(!rswb_uniform_admitted(0, 0),
          "a clean but free-running cell is still not uniform");
    CHECK(rswb_uniform_admitted(0, 1), "a clean bounded cell is");
    CHECK(rswb_uniform_admitted(RSWB_G_PMON | RSWB_G_AMBIENT, 1),
          "a blind counter does not cost the uniform point");
    CHECK(!rswb_uniform_admitted(RSWB_G_RATE, 1), "but a rate failure does");
    CHECK(rswb_split_admitted(RSWB_G_RATE | RSWB_G_STEADY | RSWB_G_SAMPLE),
          "rate/steady/sample failures keep the split observation");
    CHECK(!rswb_split_admitted(RSWB_G_SHARD), "a bad shard split does not");

    /* SAMPLING OFF IS LEGAL ON A BANDWIDTH CELL, and must not read as a
     * missing measurement (ds rev 2 §3.5). */
    rswb_thresh_t th; rswb_thresh_default(&th);
    rswb_metrics_t m;
    memset(&m, 0, sizeof m);
    m.topology_ok = m.page_ok = m.disjoint_ok = m.prefetch_ok = 1;
    m.reset_ok = m.shard_ok = m.coverage_ok = m.recovery_ok = m.freq_ok = 1;
    m.l2_bytes = 2u << 20; m.max_shard_bytes = 1u << 20;
    m.worst_ramp_ns = 24.0; m.unpaced = 1;
    m.achieved_mops = 100.0; m.target_mops = NAN; m.rate_bin_cv = 0.01;
    m.pool_balance = NAN; m.balance_no_sampler = 1.05;
    m.warm_epochs = 4; m.measure_epochs = 12;
    m.warm_rate_rel = 0.01; m.warm_bi_rel = 0.02;
    m.sample_count = 0; m.sampling_required = 0;
    m.pmon_open = 1; m.delta_ok = 1;
    m.clockticks_s0 = 1e9; m.clockticks_s1 = 1e9;
    m.progress_bounded = 1; m.lead_max = 4; m.lead_worst = 3;
    unsigned f0 = rswb_gates(&m, &th);
    CHECK(f0 == 0, "a sampling-off bandwidth cell is clean (0x%x)", f0);
    CHECK(rswb_uniform_admitted(f0, m.progress_bounded),
          "and is uniform_perf_admitted");
    m.sampling_required = 1;
    CHECK(rswb_gates(&m, &th) & RSWB_G_SAMPLE,
          "the same zero count fails a cell that MUST sample");
}


/* ------------------------------------------------------------------------
 * The 2026-08-29 queue-load patch (B-relative). Regression items 1-5 and 8 of
 * its section 8 live here; 6, 7, 9 and 10 are the reducer's and live in
 * python/experiments/rsf_ws_bwlat/test_reduce.py.
 * --------------------------------------------------------------------- */

/* A clean relative cell, so each test below has to say what it breaks. */
static void rel_metrics(rswb_metrics_t *m, double frac, double achieved,
                        double target)
{
    memset(m, 0, sizeof *m);
    m->topology_ok = m->page_ok = m->disjoint_ok = m->prefetch_ok = 1;
    m->reset_ok = m->shard_ok = m->coverage_ok = m->recovery_ok = 1;
    m->freq_ok = 1;
    m->l2_bytes = 2u << 20; m->max_shard_bytes = 1u << 20;
    m->worst_ramp_ns = 24.0;
    m->queue_relative = 1;
    m->target_fraction = frac;
    m->achieved_mops = achieved;
    m->target_mops = target;
    m->rate_bin_cv = 0.01;
    m->uniform_rate_bin_cv = 0.01;
    m->pool_balance = NAN; m->balance_no_sampler = 1.05;
    m->progress_bounded = 1;
    m->warm_epochs = 4; m->measure_epochs = 12;
    m->warm_rate_rel = 0.01; m->warm_bi_rel = 0.02;
    m->sample_count = 100000; m->sampling_required = 1;
    m->pmon_open = 1; m->delta_ok = 1;
    m->clockticks_s0 = 1e9; m->clockticks_s1 = 1e9;
}

static void t_queue_load(void)
{
    rswb_thresh_t th; rswb_thresh_default(&th);

    /* --- 1. two rows with different ceilings, same fraction, DIFFERENT
     *        absolute targets. Never a minimum over rows. --------------- */
    double la[RSWB_NRTARGET], lb[RSWB_NRTARGET];
    CHECK(rswb_relative_ladder(100.0, la) == 0 &&
          rswb_relative_ladder(40.0, lb) == 0, "two rows calibrate");
    for (int i = 0; i < RSWB_NRTARGET; i++) {
        CHECK(fabs(la[i] - RSWB_REL_FRAC[i] * 100.0) < 1e-9 &&
              fabs(lb[i] - RSWB_REL_FRAC[i] * 40.0) < 1e-9,
              "rung %d is the row's OWN fraction", i);
        CHECK(la[i] > lb[i],
              "rung %d differs between rows (%.3f vs %.3f) -- no min() ever",
              i, la[i], lb[i]);
    }
    CHECK(RSWB_NRTARGET == 10 && RSWB_NRUNG == 11 &&
          RSWB_RUNG_UNPACED == RSWB_NRTARGET,
          "ten fractions plus the unpaced endpoint");
    CHECK(RSWB_REL_FRAC[0] == 0.05 && RSWB_REL_FRAC[RSWB_NRTARGET - 1] == 1.15,
          "the ladder spans 0.05 to 1.15 of the row's own ceiling");
    /* THE TWO LADDERS ARE NOT THE SAME LADDER. B-common's nine fractions stop
     * at 0.97 by design: it never probes above saturation, which is the whole
     * point of the relative arm. */
    CHECK(RSWB_NTARGET != RSWB_NRTARGET,
          "B-common and B-relative do not share a ladder");
    CHECK(rswb_relative_ladder(0.0, la) != 0 &&
          rswb_relative_ladder(NAN, la) != 0 &&
          rswb_relative_ladder(-3.0, la) != 0,
          "a non-positive ceiling produces no ladder");

    /* --- 2. calibration refuses below three admitted cells, or above the
     *        IQR/median ceiling. ---------------------------------------- */
    rswb_ceiling_t c;
    const double tight[5] = { 99.0, 100.0, 100.5, 101.0, 100.2 };
    CHECK(rswb_ceiling_calibrate(tight, 5, 3, 0.05, &c) == 0 && c.ok,
          "five tight cells calibrate (median %.3f, IQR/med %.4f)",
          c.median, c.iqr_over_median);
    CHECK(c.n == 5 && c.median > 99.0 && c.median < 101.0,
          "the ceiling is the MEDIAN of the admitted values");
    const double two[2] = { 100.0, 100.1 };
    CHECK(rswb_ceiling_calibrate(two, 2, 3, 0.05, &c) != 0 && !c.ok &&
          c.reason && *c.reason, "two admitted cells refuse, with a reason");
    const double wide[5] = { 60.0, 80.0, 100.0, 120.0, 140.0 };
    CHECK(rswb_ceiling_calibrate(wide, 5, 3, 0.05, &c) != 0 && !c.ok,
          "IQR/median %.3f above 0.05 refuses", c.iqr_over_median);
    CHECK(rswb_ceiling_calibrate(wide, 5, 3, 1.00, &c) == 0 && c.ok,
          "and the SAME values pass a loosened ceiling -- it is the "
          "threshold that refused them, not the data");
    /* A rejected cell never reaches this function: the caller filters on
     * uniform_perf_admitted, so three of five admitted is legal. */
    const double three[3] = { 100.0, 101.0, 99.5 };
    CHECK(rswb_ceiling_calibrate(three, 3, 3, 0.05, &c) == 0 && c.ok && c.n == 3,
          "exactly three admitted cells are enough");

    /* --- 3. below the ceiling, missing the target is a GATE. ----------- */
    rswb_metrics_t m;
    rel_metrics(&m, 0.50, 40.0, 50.0);            /* achieved/target = 0.80 */
    unsigned f = rswb_gates(&m, &th);
    CHECK(f & RSWB_G_QUEUE_RATE,
          "f=0.50 with achieved/target 0.80 sets G_QUEUE_RATE (0x%x)", f);
    CHECK(!(f & RSWB_G_RATE),
          "and NOT G_RATE -- a relative cell is judged by one bit only");
    CHECK(!rswb_queue_load_admitted(f), "so it is not admitted");
    CHECK(!rswb_load_saturated(&m, &th),
          "and it is NOT saturation: it was asked for half the ceiling");
    rel_metrics(&m, 0.50, 50.0, 50.0);
    CHECK(rswb_gates(&m, &th) == 0, "a rung that hits its target is clean");

    /* --- 4. at/above the ceiling, missing the target is a RESULT. ------ */
    rel_metrics(&m, 1.05, 40.0, 52.5);            /* achieved/target = 0.76 */
    f = rswb_gates(&m, &th);
    CHECK(f == 0, "f=1.05 undershooting sets NO gate (0x%x)", f);
    CHECK(rswb_load_saturated(&m, &th), "it sets load_saturated");
    CHECK(rswb_queue_load_admitted(f),
          "and it ENTERS the relative figure -- the saturation point is the "
          "most important point on the curve, not a cell to delete");
    rel_metrics(&m, 0.95, 40.0, 47.5);
    CHECK(rswb_gates(&m, &th) == 0 && rswb_load_saturated(&m, &th),
          "0.95 is on the saturation side of the rule, not the pacing side");
    rel_metrics(&m, 1.15, 100.0, 57.5);           /* achieved/target = 1.74 */
    CHECK(rswb_gates(&m, &th) & RSWB_G_QUEUE_RATE,
          "but OVERSHOOTING a high rung is still a defect");

    /* --- 5. a bursty window is refused at every rung. ------------------ */
    rel_metrics(&m, 1.05, 40.0, 52.5);
    m.uniform_rate_bin_cv = 0.09;
    CHECK(rswb_gates(&m, &th) & RSWB_G_QUEUE_RATE,
          "bin CV 0.09 fails a saturated rung");
    rel_metrics(&m, 0.05, 2.5, 2.5);
    m.uniform_rate_bin_cv = NAN; m.rate_bin_cv = NAN;
    CHECK(rswb_gates(&m, &th) & RSWB_G_QUEUE_RATE,
          "a MISSING bin CV fails too");
    /* The unpaced endpoint is judged on its bins and on nothing else. */
    rel_metrics(&m, NAN, 61.0, 0.0);
    m.unpaced = 1;
    CHECK(rswb_gates(&m, &th) == 0, "the unpaced endpoint is clean");
    CHECK(!rswb_load_saturated(&m, &th),
          "and is never called saturated -- it asked for nothing");
    m.uniform_rate_bin_cv = 0.30;
    CHECK(rswb_gates(&m, &th) & RSWB_G_QUEUE_RATE,
          "a bursty unpaced endpoint still fails");

    /* The tolerated set, verbatim from patch section 4. */
    CHECK(rswb_queue_load_admitted(RSWB_G_PMON | RSWB_G_AMBIENT |
                                   RSWB_G_POOL_SPLIT),
          "blind counters and a pool split do not cost the queue point");
    CHECK(!rswb_queue_load_admitted(RSWB_G_STEADY) &&
          !rswb_queue_load_admitted(RSWB_G_SAMPLE) &&
          !rswb_queue_load_admitted(RSWB_G_TOPOLOGY) &&
          !rswb_queue_load_admitted(RSWB_G_PASS_MATCH) &&
          !rswb_queue_load_admitted(RSWB_G_QUEUE_RATE),
          "the fatal set is fatal");
    CHECK(RSWB_G_QUEUE_RATE == 0x10000u && RSWB_G_ALL == 0x1ffffu,
          "the new bit and the widened mask");
    CHECK(!strcmp(rswb_gate_name(RSWB_G_QUEUE_RATE), "G_QUEUE_RATE"),
          "the bit has a name -- the reducer mirrors this table");
    CHECK(!strcmp(rswb_reject_reason(RSWB_G_QUEUE_RATE), "G_QUEUE_RATE"),
          "and reject_reason reaches the new bit (it is above the old mask)");

    /* A NON-relative cell must be judged exactly as schema 3 judged it. */
    rswb_metrics_t old;
    rel_metrics(&old, NAN, 40.0, 50.0);
    old.queue_relative = 0;
    unsigned fo = rswb_gates(&old, &th);
    CHECK((fo & RSWB_G_RATE) && !(fo & RSWB_G_QUEUE_RATE),
          "a B-common cell missing its band still sets G_RATE and only G_RATE");
    CHECK(!rswb_load_saturated(&old, &th),
          "load_saturated needs a target_fraction, which only the relative "
          "arm has");

    /* --- 8. the sampler rotation is deterministic and covers the pool. -- */
    CHECK(rswb_sample_worker_index(0, 0, 0, 22) == 0 &&
          rswb_sample_worker_index(1, 2, 3, 22) == 6 &&
          rswb_sample_worker_index(3, 5, 9, 22) == 17,
          "(rep + row + rung) mod nworker, verbatim");
    CHECK(rswb_sample_worker_index(2, 1, 4, 22) ==
          rswb_sample_worker_index(2, 1, 4, 22), "deterministic");
    CHECK(rswb_sample_worker_index(0, 0, 0, 0) == -1 &&
          rswb_sample_worker_index(-1, 0, 0, 22) == -1,
          "a bad argument is refused, not wrapped");
    int seen[RSWB_MAX_WORKERS];
    memset(seen, 0, sizeof seen);
    for (int rep = 0; rep < 5; rep++)
        for (int r = 0; r < RSWB_NQROW; r++)
            for (int k = 0; k < RSWB_NRUNG; k++)
                seen[rswb_sample_worker_index(rep, r, k, 22)]++;
    int covered = 0;
    for (int i = 0; i < 22; i++) if (seen[i]) covered++;
    /* 20 OF 22, AND THAT IS ARITHMETIC, NOT A BUG. The largest index the
     * formula can reach in a 5-rep campaign is
     * (5-1) + (RSWB_NQROW-1) + (RSWB_NRUNG-1) = 4 + 5 + 10 = 19, so the two
     * highest-numbered workers never carry the sampler. The rotation's job is
     * to break the FIXED-survivor bias of a single sampler (ds §3.5), and 20
     * distinct shards do that; it was never a claim of full coverage. The
     * number is pinned here so a change to the rep count, the row count or
     * the ladder length shows up as a test failure rather than as a silently
     * different sampled population. */
    CHECK(covered == 20,
          "a 5-rep campaign samples 20 of the 22 workers, got %d", covered);
    CHECK(!seen[20] && !seen[21],
          "the two highest worker indices are unreachable at rep < 5");
    /* With more repetitions the reachable set grows, which is the check that
     * this is a range property and not an accident of the modulus. */
    memset(seen, 0, sizeof seen);
    for (int rep = 0; rep < 7; rep++)
        for (int r = 0; r < RSWB_NQROW; r++)
            for (int k = 0; k < RSWB_NRUNG; k++)
                seen[rswb_sample_worker_index(rep, r, k, 22)]++;
    covered = 0;
    for (int i = 0; i < 22; i++) if (seen[i]) covered++;
    CHECK(covered == 22, "7 reps reach every worker (%d)", covered);

    /* The rung order: a COMPLETE permutation per rep, and the unpaced
     * endpoint must not be pinned to one position (patch section 3.2). */
    int ord[RSWB_NRUNG], hist[RSWB_NRUNG];
    memset(hist, 0, sizeof hist);
    for (int rep = 0; rep < 40; rep++) {
        CHECK(rswb_relative_order(RSWB_NRUNG, rep, 20260829ULL, ord,
                                  RSWB_NRUNG) == RSWB_NRUNG, "rep %d", rep);
        int cnt[RSWB_NRUNG];
        memset(cnt, 0, sizeof cnt);
        for (int i = 0; i < RSWB_NRUNG; i++) {
            CHECK(ord[i] >= 0 && ord[i] < RSWB_NRUNG, "in range");
            cnt[ord[i]]++;
            if (ord[i] == RSWB_RUNG_UNPACED) hist[i]++;
        }
        for (int i = 0; i < RSWB_NRUNG; i++)
            CHECK(cnt[i] == 1, "rep %d visits rung %d exactly once", rep, i);
    }
    CHECK(hist[RSWB_NRUNG - 1] < 40,
          "the unpaced endpoint is not always last (%d/40)",
          hist[RSWB_NRUNG - 1]);
    CHECK(hist[0] < 40, "and not always first (%d/40)", hist[0]);
    int ascending = 0;
    rswb_relative_order(RSWB_NRUNG, 0, 20260829ULL, ord, RSWB_NRUNG);
    for (int i = 0; i < RSWB_NRUNG; i++) ascending += (ord[i] == i);
    CHECK(ascending < RSWB_NRUNG, "rep 0 is not the identity order");
    int o2[RSWB_NRUNG];
    rswb_relative_order(RSWB_NRUNG, 0, 20260829ULL, o2, RSWB_NRUNG);
    CHECK(!memcmp(ord, o2, sizeof ord), "and it is reproducible from the seed");
    CHECK(rswb_relative_order(RSWB_NRUNG, 0, 1, ord, 3) == -1,
          "a short output is refused, not truncated");

    /* The relative-only columns are EMPTY on a row that is not relative
     * (patch section 6). */
    char buf[8192];
    rswb_row_t rr;
    rswb_row_init(&rr);
    rr.run_id = "t"; rr.logical_cell_id = "c"; rr.pass_id = "primary";
    rr.phase = "AC"; rr.page_policy = "2M"; rr.worker_cpus = "4|5";
    rr.reject_reason = ""; rr.git_sha = ""; rr.host_id = ""; rr.boot_id = "";
    rr.lowrate_source = "";
    CHECK(rr.queue_arm && !strcmp(rr.queue_arm, "na"),
          "an untouched row's queue_arm is the token `na`, not empty");
    rswb_row_fmt(&rr, buf, sizeof buf);
    CHECK(strstr(buf, ",na,") != NULL, "and it serialises");
    CHECK(rswb_csv_count_fields(buf) == RSWB_CSV_NCOL, "still %d fields",
          RSWB_CSV_NCOL);
}

int main(void)
{
    t_vocab();
    t_ladder();
    t_shard();
    t_perm();
    t_pace();
    t_payload();
    t_gates();
    t_csv();
    t_order();
    t_disjoint();
    t_pmon();
    t_pool_split();
    t_queue_load();
    printf(fails ? "rswb_plan_test: %d FAILURE(S)\n" : "rswb_plan_test: ok\n",
           fails);
    return fails ? 1 : 0;
}
