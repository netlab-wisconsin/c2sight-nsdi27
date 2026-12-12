/**
 * File: tests/unit/ipm_map_test.c
 * Author: Peichen Guo (harness scaffolded with Claude)
 * Description:
 *   The PURE half of the PA -> memory-controller census
 *   (src/experiments/imc_pa_mapping/ipm_vector.c, ipm_model.c, ipm_topo.c's
 *   box_map_gate), driven with SYNTHETIC vectors and a synthetic machine.
 *   Spec: doc/specs/done/2026-08-27-imc-pa-mapping-ds.zh.md §3.5, §5.2, §7.1.
 *
 *   WHY SYNTHETIC IS THE STRONGER GATE HERE. On the rig every one of these
 *   functions is exercised only through cells that PASS -- a purity threshold
 *   that never rejects, a stability check whose reps always agree, and a
 *   box_map_gate that sees one machine's population. The failure paths are
 *   exactly the ones that decide whether a wrong label reaches
 *   addr_imc_map.csv, so they are the ones that need a test.
 *
 *   What is pinned:
 *     1. WORK - IDLE, dominance and purity -- including the two ways purity
 *        must come out 0 (empty vector, ambient bigger than the signal).
 *     2. Both halves of G_SIGNAL and the G_PURITY threshold, and that a cell
 *        with zero completed ops fails REGARDLESS of how the counters moved.
 *     3. G_STABLE: reps that disagree yield NO label, not a majority vote.
 *     4. The GF(2) model composes, and REFUSES to extrapolate over a bit it
 *        never measured -- the property that keeps an unmeasured PA `unknown`.
 *     5. box_map_gate: passes only when BOTH evidences agree, and leaves the
 *        physical columns empty on every failure.
 *     6. The frozen schema-1 header still has its 28 columns.
 */
#include <stdio.h>
#include <string.h>

#include "../../src/experiments/imc_pa_mapping/ipm_model.h"
#include "../../src/experiments/imc_pa_mapping/ipm_topo.h"
#include "../../src/experiments/imc_pa_mapping/ipm_vector.h"

static int fails;
#define CHECK(c, ...)                                                   \
    do {                                                                \
        if (!(c)) {                                                     \
            fails++;                                                    \
            fprintf(stderr, "FAIL %s:%d: ", __FILE__, __LINE__);        \
            fprintf(stderr, __VA_ARGS__);                               \
            fputc('\n', stderr);                                        \
        }                                                               \
    } while (0)

/* ---------------------------------------------------------------- vectors -- */

static void mkvec(ipm_vec_t *v, int nbox, const int64_t *work, const int64_t *idle)
{
    memset(v, 0, sizeof(*v));
    v->nbox = nbox;
    for (int i = 0; i < nbox; i++) {
        v->work[i] = work[i];
        v->idle[i] = idle ? idle[i] : 0;
    }
    ipm_vec_net(v);
}

static void test_vectors(void)
{
    ipm_vec_t v;

    /* A clean single-line classification: one box carries nearly everything. */
    const int64_t w1[8] = { 12, 20000, 9, 4, 0, 0, 0, 0 };
    const int64_t i1[8] = {  6,     8, 3, 2, 0, 0, 0, 0 };
    mkvec(&v, 8, w1, i1);
    int64_t dom = 0, run = 0;
    CHECK(ipm_vec_dominant(&v, &dom, &run) == 1, "dominant box should be slot 1");
    CHECK(dom == 19992, "dominant net = %lld", (long long)dom);
    CHECK(run == 6, "runner-up net = %lld", (long long)run);
    CHECK(ipm_vec_total(&v) == 19992 + 6 + 6 + 2, "total = %lld",
          (long long)ipm_vec_total(&v));
    CHECK(ipm_vec_purity(&v) > 0.999, "purity = %.5f", ipm_vec_purity(&v));
    CHECK(ipm_vec_gates(&v, 20000, IPM_PURITY_SINGLE) == 0, "clean cell should pass");

    /* IDLE >= WORK on every box: the net is all zeros, so there is NO label.
     * This is the shape a cell has when the classifier never fired. */
    const int64_t w2[4] = { 100, 90, 80, 70 };
    const int64_t i2[4] = { 200, 90, 90, 70 };
    mkvec(&v, 4, w2, i2);
    CHECK(ipm_vec_dominant(&v, NULL, NULL) == -1, "an all-zero net has no dominant box");
    CHECK(ipm_vec_purity(&v) == 0.0, "purity of an empty net must be 0");
    CHECK(ipm_vec_gates(&v, 20000, IPM_PURITY_SINGLE) & IPM_G_SIGNAL, "G_SIGNAL must fire");

    /* Signal present but SMEARED across two boxes: G_PURITY must fire even
     * though the window is obviously alive. This is the case that would
     * otherwise write a coin-flip label into addr_imc_map.csv. */
    const int64_t w3[4] = { 10000, 9000, 10, 10 };
    const int64_t i3[4] = {     5,    5,  5,  5 };
    mkvec(&v, 4, w3, i3);
    unsigned g = ipm_vec_gates(&v, 20000, IPM_PURITY_SINGLE);
    CHECK(g & IPM_G_PURITY, "a 53/47 split must fail G_PURITY");
    CHECK(!(g & IPM_G_SIGNAL), "...but not G_SIGNAL: the window was alive");
    CHECK(ipm_vec_gates(&v, 20000, 0.50) == 0, "a batch-grade bar would accept it");

    /* Zero completed ops is fatal on its own: the counters may have moved for
     * somebody else's reason. */
    mkvec(&v, 8, w1, i1);
    CHECK(ipm_vec_gates(&v, 0, IPM_PURITY_SINGLE) & IPM_G_SIGNAL,
          "0 completed ops must fail G_SIGNAL whatever the counters did");

    /* Above the ratio bar but below the absolute floor: a handful of CAS is
     * not a classification. */
    const int64_t w4[4] = { 4, 40, 2, 1 };
    const int64_t i4[4] = { 0,  0, 0, 0 };
    mkvec(&v, 4, w4, i4);
    CHECK(ipm_vec_gates(&v, 40, IPM_PURITY_SINGLE) & IPM_G_SIGNAL,
          "40 CAS is below IPM_SIGNAL_MIN_CAS and must fail");

    /* THE RATIO IS PER DOMINANT BOX. Here the socket totals look healthy
     * (60600 work against 20200 idle, 3x) but the box being labelled carries
     * only twice its own ambient -- that box is not dominated by the
     * classifier, and a socket-total ratio would have let it through. */
    const int64_t w5[4] = { 40000, 200, 200, 200 };
    const int64_t i5[4] = { 20000,   0,   0,   0 };
    mkvec(&v, 4, w5, i5);
    CHECK(ipm_vec_gates(&v, 20000, IPM_PURITY_SINGLE) & IPM_G_SIGNAL,
          "a dominant box carrying 2x its own ambient must fail G_SIGNAL");

    /* Mirror image: ambient concentrated on OTHER boxes must not veto a clean
     * labelled box -- the case a socket-total ratio would wrongly reject. */
    const int64_t w6[4] = { 20000, 30000, 30000, 30000 };
    const int64_t i6[4] = {     8, 29900, 29900, 29900 };
    mkvec(&v, 4, w6, i6);
    CHECK(ipm_vec_gates(&v, 20000, IPM_PURITY_SINGLE) == 0,
          "heavy ambient on the OTHER boxes is subtracted, not a veto");
}

/* -------------------------------------------------------------- stability -- */

static void test_stable(void)
{
    int nv = 0;
    const int agree[5]   = { 3, 3, 3, 3, 3 };
    const int oneoff[5]  = { 3, 3, 5, 3, 3 };
    const int partial[5] = { -1, 3, -1, 3, -1 };
    const int none[3]    = { -1, -1, -1 };

    CHECK(ipm_label_agree(agree, 5, &nv) == 3 && nv == 5, "five agreeing reps");
    CHECK(ipm_label_agree(oneoff, 5, &nv) == -1,
          "ONE disagreeing rep must withhold the label, not be outvoted 4:1");
    CHECK(ipm_label_agree(partial, 5, &nv) == 3 && nv == 2,
          "unlabelled reps are skipped, not counted as disagreement");
    CHECK(ipm_label_agree(none, 3, &nv) == -1 && nv == 0, "no label at all");
}

/* ------------------------------------------------------------------ pools -- */

static void test_pools(void)
{
    const uint64_t a[4] = { 0x1000, 0x2000, 0x3000, 0x4000 };
    const uint64_t b[3] = { 0x5000, 0x6000, 0x7000 };
    const uint64_t c[3] = { 0x9000, 0x2000, 0x8000 };
    const uint64_t d[3] = { 0x1000, 0x1000, 0x2000 };

    CHECK(!ipm_pool_overlap(a, 4, b, 3), "disjoint pools");
    CHECK(ipm_pool_overlap(a, 4, c, 3), "0x2000 is in both");
    CHECK(!ipm_pool_has_dup(a, 4), "no duplicate");
    CHECK(ipm_pool_has_dup(d, 3), "a pool padded with a repeated PA must be caught");
}

/* ------------------------------------------------------------------ model -- */

/* A synthetic 4-box interleave: box = XOR of PA bits 6, 8 (low bit) and
 * 7, 12 (high bit) -- i.e. delta[6]=1, delta[8]=1, delta[7]=2, delta[12]=2. */
static int synth_box(uint64_t pa)
{
    int lo = ((pa >> 6) ^ (pa >> 8)) & 1;
    int hi = ((pa >> 7) ^ (pa >> 12)) & 1;
    return lo | (hi << 1);
}

static void test_model(void)
{
    ipm_model_t m;
    ipm_model_init(&m);
    CHECK(ipm_model_box_of(&m, 0x1000) == -1, "an empty model answers nothing");

    const uint64_t base = 0x40000000ULL;
    m.base_pa  = base;
    m.base_box = synth_box(base);
    const int bits[4] = { 6, 7, 8, 12 };
    for (int i = 0; i < 4; i++) {
        uint64_t pa = base ^ (1ULL << bits[i]);
        m.delta[bits[i]] = synth_box(pa) ^ m.base_box;
    }

    /* It composes over the bits it measured... */
    for (int i = 0; i < 4; i++)
        for (int j = i + 1; j < 4; j++) {
            uint64_t pa = base ^ (1ULL << bits[i]) ^ (1ULL << bits[j]);
            CHECK(ipm_model_box_of(&m, pa) == synth_box(pa),
                  "composition of bits %d,%d", bits[i], bits[j]);
        }

    /* ...and REFUSES over one it did not. This is the property that keeps an
     * unmeasured PA `unknown` instead of getting a plausible guess. */
    CHECK(ipm_model_box_of(&m, base ^ (1ULL << 9)) == -1,
          "bit 9 was never flipped: the model must return -1, not extrapolate");

    /* ipm_model_check tallies, and one mismatch withdraws linearity. */
    ipm_model_init(&m);
    m.base_pa = base; m.base_box = synth_box(base);
    for (int i = 0; i < 4; i++)
        m.delta[bits[i]] = synth_box(base ^ (1ULL << bits[i])) ^ m.base_box;
    for (int i = 0; i < 4; i++) {
        uint64_t pa = base ^ (1ULL << bits[i]) ^ (1ULL << bits[(i + 1) % 4]);
        CHECK(ipm_model_check(&m, pa, synth_box(pa)) == 1, "check agrees");
    }
    ipm_model_settle(&m, 4);
    CHECK(m.linear == 1 && m.lin_ok == 4 && m.lin_tested == 4, "4/4 -> linear");

    CHECK(ipm_model_check(&m, base ^ (1ULL << 6), (synth_box(base ^ (1ULL << 6)) + 1) & 3) == 0,
          "a wrong observation must be reported as a mismatch");
    ipm_model_settle(&m, 4);
    CHECK(m.linear == 0, "ONE mismatch withdraws the XOR model -- it does not degrade it");

    /* A model that was barely tested is not linear either. */
    ipm_model_init(&m);
    m.base_pa = base; m.base_box = 0; m.delta[6] = 1;
    m.lin_tested = 1; m.lin_ok = 1;
    ipm_model_settle(&m, 8);
    CHECK(m.linear == 0, "1 of a required 8 compositions is not a verdict");
}

/* ------------------------------------------------------------ box_map_gate -- */

/* Two controllers per socket, one populated channel each -> 2 active boxes. */
static void synth_topo(ipm_topo_t *t, int n_mc, int chan_max)
{
    memset(t, 0, sizeof(*t));
    t->nsock = 2;
    for (int s = 0; s < IPM_MAX_SOCK; s++) {
        t->mc_per_sock[s] = n_mc;
        t->chan_max_sock[s] = chan_max;
    }
}

static void mkbm(ipm_boxmap_t *bm, int nbox, const int *active, const int *m2m)
{
    memset(bm, 0, sizeof(*bm));
    bm->nbox = nbox;
    for (int b = 0; b < nbox; b++) {
        bm->box_id[b] = b;
        bm->active[b] = active[b];
        bm->m2m_of[b] = m2m[b];
    }
}

static void test_boxmap(void)
{
    ipm_topo_t t;
    ipm_boxmap_t bm;

    /* PASS: 4 controllers x 1 channel = 4 active boxes, each on its own M2M. */
    synth_topo(&t, 4, 0);
    {
        const int act[8] = { 1, 0, 1, 0, 1, 0, 1, 0 };
        const int m2m[8] = { 0, -1, 1, -1, 2, -1, 3, -1 };
        mkbm(&bm, 8, act, m2m);
        CHECK(ipm_boxmap_decide(&bm, &t, 0) == 0, "both evidences agree: %s", bm.why);
        CHECK(bm.passed == 1, "passed flag");
        CHECK(bm.imc_id[0] == 0 && bm.imc_id[2] == 1 && bm.imc_id[6] == 3,
              "imc_id follows the measured M2M pairing");
        CHECK(bm.channel_id[0] == 0 && bm.channel_id[6] == 0,
              "one populated channel per controller -> channel_id 0");
        CHECK(bm.imc_id[1] == -1, "an inactive box gets no physical name");
    }

    /* FAIL E1: EDAC says 4 controllers, only 3 boxes carried traffic. */
    {
        const int act[8] = { 1, 0, 1, 0, 1, 0, 0, 0 };
        const int m2m[8] = { 0, -1, 1, -1, 2, -1, -1, -1 };
        mkbm(&bm, 8, act, m2m);
        CHECK(ipm_boxmap_decide(&bm, &t, 0) != 0, "3 != 4 must fail E1");
        CHECK(bm.passed == 0 && bm.imc_id[0] == -1,
              "a failed gate leaves the physical columns EMPTY");
    }

    /* FAIL E2: the right number of active boxes, but two share one M2M box --
     * which would be two channels of one controller, and EDAC says there is
     * only one populated channel each. */
    {
        const int act[8] = { 1, 1, 1, 0, 1, 0, 0, 0 };
        const int m2m[8] = { 0, 0, 1, -1, 2, -1, -1, -1 };
        mkbm(&bm, 8, act, m2m);
        CHECK(ipm_boxmap_decide(&bm, &t, 0) != 0, "3 M2M groups != 4 controllers");
        CHECK(bm.passed == 0 && bm.imc_id[0] == -1, "columns stay empty");
    }

    /* FAIL E2: an active box that never named an M2M box. Without the M2M arm
     * there is only ONE evidence, and one is not enough. */
    {
        const int act[8] = { 1, 0, 1, 0, 1, 0, 1, 0 };
        const int m2m[8] = { 0, -1, 1, -1, -1, -1, 3, -1 };
        mkbm(&bm, 8, act, m2m);
        CHECK(ipm_boxmap_decide(&bm, &t, 0) != 0, "unpaired active box must fail");
        CHECK(bm.passed == 0, "passed flag stays clear");
    }

    /* PASS with two channels per controller: 2 controllers x 2 channels. */
    synth_topo(&t, 2, 1);
    {
        const int act[8] = { 1, 1, 1, 1, 0, 0, 0, 0 };
        const int m2m[8] = { 0, 0, 1, 1, -1, -1, -1, -1 };
        mkbm(&bm, 8, act, m2m);
        CHECK(ipm_boxmap_decide(&bm, &t, 0) == 0, "2x2 agrees: %s", bm.why);
        CHECK(bm.channel_id[0] == 0 && bm.channel_id[1] == 1,
              "channel_id ranks the boxes inside their controller");
        CHECK(bm.imc_id[2] == 1 && bm.channel_id[2] == 0, "second controller");
    }

    /* No EDAC data at all: refuse rather than assume. */
    memset(&t, 0, sizeof(t));
    {
        const int act[8] = { 1, 0, 1, 0, 1, 0, 1, 0 };
        const int m2m[8] = { 0, -1, 1, -1, 2, -1, 3, -1 };
        mkbm(&bm, 8, act, m2m);
        CHECK(ipm_boxmap_decide(&bm, &t, 0) != 0, "no EDAC census -> no physical names");
    }
}

/* ----------------------------------------------------------------- schema -- */

#define IPM_CSV_HEADER_COPY \
    "schema_version,run_id,phase,cell_seq,rep,socket,node,page_kind,window_id," \
    "candidate_pa,offset,cha_pred,set_pred,classifier,classifier_cpu,classifier_ops," \
    "elapsed_ns,completed_ops,dominant_box,imc_id,channel_id,cas_total,cas_dominant," \
    "purity,m2m_dominant,model_name,model_pred_box,gate_flags"

static void test_schema(void)
{
    /* ds §7.1 froze 28 columns. A silent widening is how two readers of one
     * CSV drift apart, so the count is pinned here rather than trusted. */
    int n = 1;
    for (const char *p = IPM_CSV_HEADER_COPY; *p; p++) if (*p == ',') n++;
    CHECK(n == 28, "schema 1 has 28 columns, found %d", n);
}

int main(void)
{
    test_vectors();
    test_stable();
    test_pools();
    test_model();
    test_boxmap();
    test_schema();
    if (fails) { fprintf(stderr, "ipm_map_test: %d FAILURES\n", fails); return 1; }
    printf("ipm_map_test: all checks passed\n");
    return 0;
}
