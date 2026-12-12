/* tests/unit/tlt_io_test.c — the zstd stream writer/reader, and the trace
 * statistics built on top of it.
 *
 * Plan: doc/specs/2026-09-08-track-less-trace-plan.zh.md Task 3 (roundtrip,
 * truncation) and Task 6 (verify / stat on a hand-built eight-record trace).
 * The /tmp paths here are mkstemp/mkdtemp scratch, not experiment output. */
#undef NDEBUG
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "../../src/experiments/track_less_trace_sim/trace/tlt_format.h"
#include "../../src/experiments/track_less_trace_sim/trace/tlt_io.h"
#include "../../src/experiments/track_less_trace_sim/trace/tlt_stats.h"

static void test_roundtrip(void)
{
    char path[] = "/tmp/tlt_io_test_XXXXXX";
    int fd = mkstemp(path); assert(fd >= 0); close(fd);
    struct tlt_header h; tlt_header_init(&h, TLT_FLAG_SINGLE_THREAD | TLT_FLAG_ROI_MARKER);
    struct tlt_writer *w = tlt_writer_open(path, &h, 3); assert(w);
    const uint64_t N = 300000;                         /* > one 65536-record buffer */
    uint64_t fnv = TLT_FNV_INIT;
    for (uint64_t i = 0; i < N; i++) {
        struct tlt_rec r = { .addr = 0x10000 + (i * 8) % 4096, .insn_delta = (uint32_t)(i & 3),
                             .meta = tlt_meta((uint32_t)(i % 1000), 3, (unsigned)(i & 1), TLT_K_MEM) };
        if (i == 0) r = (struct tlt_rec){ .addr = 42, .insn_delta = 0, .meta = tlt_meta(0, 0, 0, TLT_K_ROI_BEGIN) };
        assert(tlt_writer_put(w, &r) == 0);
        fnv = tlt_fnv1a64(fnv, &r, sizeof r);
    }
    uint64_t n_out = 0, fnv_out = 0;
    assert(tlt_writer_close(w, &n_out, &fnv_out) == 0 && n_out == N && fnv_out == fnv);

    struct tlt_header h2; struct tlt_reader *rd = tlt_reader_open(path, &h2); assert(rd);
    assert(memcmp(&h, &h2, sizeof h) == 0);
    struct tlt_rec r; uint64_t n = 0;
    while (tlt_reader_next(rd, &r) == 1) {
        if (n == 0) assert(TLT_META_KIND(r.meta) == TLT_K_ROI_BEGIN && r.addr == 42);
        else assert(TLT_META_PC(r.meta) == n % 1000 && r.insn_delta == (n & 3));
        n++;
    }
    assert(n == N && tlt_reader_records(rd) == N && tlt_reader_fnv(rd) == fnv);
    tlt_reader_close(rd);

    /* a truncated file is an error, not a short success */
    FILE *f = fopen(path, "r+"); assert(f); fseek(f, 0, SEEK_END); long sz = ftell(f); fclose(f);
    assert(truncate(path, sz / 2) == 0);
    rd = tlt_reader_open(path, &h2); assert(rd);
    int rc; while ((rc = tlt_reader_next(rd, &r)) == 1) ;
    assert(rc < 0);
    tlt_reader_close(rd);

    /* Truncation that lands exactly on a decompressed record boundary must
     * still fail.  zstd emits 128 KiB blocks and a reader only ever sees
     * whole blocks, so a cut inside block k+1 hands back exactly k blocks of
     * plaintext -- a whole number of records, with an unfinished frame.  A
     * reader that only checked "are there 16 bytes left" would call that a
     * clean end of stream and silently report a short trace. */
    struct tlt_header h3; tlt_header_init(&h3, TLT_FLAG_SINGLE_THREAD);
    w = tlt_writer_open(path, &h3, 3); assert(w);
    const uint64_t M = 200000;                        /* ~3.2 MB: many zstd blocks */
    for (uint64_t i = 0; i < M; i++) {
        struct tlt_rec q = { .addr = i * 64, .insn_delta = 1, .meta = tlt_meta(1, 3, TLT_OP_R, TLT_K_MEM) };
        assert(tlt_writer_put(w, &q) == 0);
    }
    assert(tlt_writer_close(w, NULL, NULL) == 0);
    f = fopen(path, "r+"); assert(f); fseek(f, 0, SEEK_END); sz = ftell(f); fclose(f);
    int cuts_with_records = 0, cuts_opened = 0;
    /* Cut points must shrink monotonically: truncate() EXTENDS a file with
     * zero bytes, so an increasing sweep would test zero padding, not
     * truncation, and every read would fail for the wrong reason. */
    for (long cut = sz - 1; cut > sz / 64; cut -= sz / 64) {
        assert(truncate(path, cut) == 0);
        rd = tlt_reader_open(path, &h2);
        if (!rd) continue;                            /* not even 64 B of header yet */
        cuts_opened++;
        uint64_t got = 0;
        while ((rc = tlt_reader_next(rd, &r)) == 1) got++;
        if (rc >= 0) { fprintf(stderr, "FAIL: cut at %ld of %ld read clean after %llu records\n",
                               cut, sz, (unsigned long long)got); assert(0); }
        if (got > 0 && got < M) cuts_with_records++;
        tlt_reader_close(rd);
    }
    assert(cuts_opened > 0);
    /* Every one of those cuts stops on a whole number of records -- zstd
     * hands back whole blocks and a block is a multiple of 16 B here -- so
     * a reader without the frame-completeness check would call all of them
     * a clean end of stream. */
    assert(cuts_with_records > 0);
    assert(cuts_with_records > 0);                    /* the boundary path really ran */

    unlink(path);
}


/* Eight records, hand-derived.  Line accesses run t = 1..7 with L0 = 0x1000,
 * L1 = 0x1040, L2 = 0x1080, L3 = 0x10c0:
 *   t1 L0 cold, t2 L1 cold, t3 L2 cold, t4 L3 cold,
 *   t5 L0   (last touch t1; L1 L2 L3 in between -> distance 3 -> bucket 2),
 *   t6 L0   (first half of the 16 B write at 0x103c; nothing in between
 *            -> distance 0 -> bucket 0),
 *   t7 L1   (second half of that write; last touch t2, with L2 L3 L0 in
 *            between -> distance 3 -> bucket 2).
 * So reuse_hist = {[40]:4, [2]:2, [0]:1} and the write's two halves land in
 * reuse_hist_w = {[0]:1, [2]:1}.  Touch counts: L0 three, L1 two, L2 one,
 * L3 one -> lines_touched_once = 2.  instructions_in_roi = 107-100+1 = 8. */
static void test_stats_on_written_trace(void)
{
    char dir[] = "/tmp/tlt_stats_XXXXXX"; assert(mkdtemp(dir));
    char p[512]; snprintf(p, sizeof p, "%s/trace.tlt.zst", dir);
    struct tlt_header h; tlt_header_init(&h, TLT_FLAG_SINGLE_THREAD | TLT_FLAG_ROI_MARKER);
    struct tlt_writer *w = tlt_writer_open(p, &h, 3); assert(w);
    struct tlt_rec r[8] = {
        { 100, 0, tlt_meta(1, 0, 0, TLT_K_ROI_BEGIN) },
        { 0x1000, 1, tlt_meta(2, 3, TLT_OP_R, TLT_K_MEM) }, { 0x1040, 1, tlt_meta(2, 3, TLT_OP_R, TLT_K_MEM) },
        { 0x1080, 1, tlt_meta(2, 3, TLT_OP_R, TLT_K_MEM) }, { 0x10c0, 1, tlt_meta(2, 3, TLT_OP_R, TLT_K_MEM) },
        { 0x1000, 1, tlt_meta(2, 3, TLT_OP_R, TLT_K_MEM) }, { 0x103c, 1, tlt_meta(3, 4, TLT_OP_W, TLT_K_MEM) },
        { 107, 0, tlt_meta(4, 0, 0, TLT_K_ROI_END) } };
    uint64_t fnv = TLT_FNV_INIT;
    for (int i = 0; i < 8; i++) { assert(tlt_writer_put(w, &r[i]) == 0); fnv = tlt_fnv1a64(fnv, &r[i], 16); }
    assert(tlt_writer_close(w, NULL, NULL) == 0);

    snprintf(p, sizeof p, "%s/plugin_counts.kv", dir); FILE *f = fopen(p, "w"); assert(f);
    fprintf(f, "records_total=8\nrecords_mem=6\nrecords_fence=0\nrecords_syscall=0\nrecords_escape=0\nrecords_roi_begin=1\nrecords_roi_end=1\n"
               "roi_mode=marker\nroi_skip=0\nroi_count=1\nroi_pairs_seen_total=1\nroi_first_instruction_seq=100\nroi_last_instruction_seq=107\n"
               "roi_complete=1\ninstructions_total=200\nvcpus_multi_seen=0\npc_table_rows=5\npayload_fnv1a64=0x%016llx\n"
               "size_8=5\nsize_16=1\nsize_32=0\nsize_64=0\nsize_128=0\n", (unsigned long long)fnv); fclose(f);
    snprintf(p, sizeof p, "%s/pcs.csv", dir); f = fopen(p, "w"); assert(f);
    fputs("pc_id,pc,insn_len,class,bytes_hex\n0,0x400000,1,plain,90\n1,0x400001,3,marker_begin,4887db\n2,0x400004,3,plain,488b07\n3,0x400007,4,plain,660f7f07\n4,0x40000b,3,marker_end,4887c9\n", f); fclose(f);

    struct tlt_verify v;
    if (tlt_verify_run(dir, &v) != 0) { fprintf(stderr, "verify: %s\n", v.why); assert(0); }
    assert(v.records == 8 && v.kind_cnt[TLT_K_MEM] == 6 && v.first_seq == 100 && v.last_seq == 107 && v.max_size_log2 == 4);
    assert(v.kind_cnt[TLT_K_ROI_BEGIN] == 1 && v.kind_cnt[TLT_K_ROI_END] == 1 && v.pc_rows == 5 && v.fnv == fnv);

    struct tlt_stats s; assert(tlt_stats_run(dir, &s) == 0);
    assert(s.records_mem == 6 && s.instructions_in_roi == 8 && s.op_r == 5 && s.op_w == 1);
    assert(s.line_accesses == 7 && s.cross_line_accesses == 1);             /* the 16 B write at 0x103c spans 2 lines */
    assert(s.unique_lines_64b == 4 && s.unique_pages_4k == 1 && s.lines_touched_once == 2);
    assert(s.reuse_hist[40] == 4);                                          /* 4 cold */
    assert(s.reuse_hist[2] == 2 && s.reuse_hist[0] == 1);                   /* see the hand trace above */
    assert(s.reuse_hist_w[2] == 1 && s.reuse_hist_w[0] == 1 && s.reuse_hist_w[40] == 0);
    assert(s.size_hist[3] == 5 && s.size_hist[4] == 1 && s.max_size_log2 == 4);
    assert(s.n_pairs == 1 && s.pair[0].mem == 6 && s.pair[0].unique_lines == 4 && s.pair[0].op_w == 1);
    uint64_t hist_sum = 0;
    for (int i = 0; i < TLT_REUSE_BUCKETS; i++) hist_sum += s.reuse_hist[i];
    assert(hist_sum == s.line_accesses);                                    /* every line access is bucketed once */

    /* the JSON carries section 0.5's keys, derived ratios included */
    char *json = NULL; size_t json_n = 0;
    FILE *ms = open_memstream(&json, &json_n); assert(ms);
    tlt_stats_json(&s, ms); fclose(ms);
    const char *keys[] = { "records_mem", "instructions_in_roi", "accesses_per_instruction", "op_r", "op_w",
                           "rw_ratio", "size_hist", "line_accesses", "cross_line_accesses", "cross_line_fraction",
                           "unique_lines_64b", "footprint_bytes", "unique_pages_4k", "lines_touched_once",
                           "lines_touched_once_fraction", "reuse_hist", "reuse_hist_w", "per_pair", "max_size_log2" };
    for (size_t i = 0; i < sizeof keys / sizeof keys[0]; i++) {
        char pat[64]; snprintf(pat, sizeof pat, "\"%s\":", keys[i]);
        if (!strstr(json, pat)) { fprintf(stderr, "FAIL: stats json has no %s\n", keys[i]); assert(0); }
    }
    assert(strstr(json, "\"footprint_bytes\": 256"));
    assert(strstr(json, "\"accesses_per_instruction\": 0.75"));
    free(json);

    /* dump: one row per record, plus one row per sub-access with --split */
    char *csv = NULL; size_t csv_n = 0;
    ms = open_memstream(&csv, &csv_n); assert(ms);
    assert(tlt_dump(dir, ms, 0, 0, 0) == 0); fclose(ms);
    assert(strncmp(csv, "access_seq,instruction_seq,thread_id,pc,address_space_id,address,address_kind,size_bytes,op\n", 92) == 0);
    unsigned lines = 0; for (const char *c = csv; *c; c++) if (*c == '\n') lines++;
    assert(lines == 1 + 8);
    assert(strstr(csv, ",roi_begin\n") && strstr(csv, ",roi_end\n"));
    free(csv);
    ms = open_memstream(&csv, &csv_n); assert(ms);
    assert(tlt_dump(dir, ms, 0, 1, 1) == 0); fclose(ms);
    assert(strstr(csv, "sub_seq,line_address,byte_mask"));
    lines = 0; for (const char *c = csv; *c; c++) if (*c == '\n') lines++;
    assert(lines == 1 + 2 + 7);                       /* header + 2 ROI records + 7 sub-accesses */
    /* --roi-relative: the ROI_BEGIN row has an empty access_seq and
     * instruction_seq 0; the first memory access is one instruction later. */
    assert(strstr(csv, "\n,0,0,"));
    assert(strstr(csv, "\n0,1,0,"));
    free(csv);

    /* forge a bad fnv and expect verify to fail */
    snprintf(p, sizeof p, "%s/plugin_counts.kv", dir); f = fopen(p, "a"); assert(f);
    fputs("payload_fnv1a64=0x0\n", f); fclose(f);
    assert(tlt_verify_run(dir, &v) < 0 && strstr(v.why, "fnv"));

    const char *names[] = { "trace.tlt.zst", "plugin_counts.kv", "pcs.csv" };
    for (int i = 0; i < 3; i++) { snprintf(p, sizeof p, "%s/%s", dir, names[i]); unlink(p); }
    rmdir(dir);
}


/* The two reuse shapes the pre-registration table (plan section 0.9) claims
 * for the synthetic workloads, checked here so a bucket-boundary mistake
 * surfaces without QEMU, tlt_synth or a capture run.
 *
 *   scan2  : 1024 lines walked twice.  Pass 1 is all cold (bucket 40).  In
 *            pass 2 every line has exactly 1023 distinct lines since its last
 *            touch, and 1023 is in [2^9, 2^10) -- bucket 10.
 *   hotcold: one hot line alternating with a fresh cold line.  The hot line
 *            always has exactly 1 distinct line in between -- bucket 1. */
static void write_trace(const char *dir, const struct tlt_rec *r, size_t n)
{
    char p[512]; snprintf(p, sizeof p, "%s/trace.tlt.zst", dir);
    struct tlt_header h; tlt_header_init(&h, TLT_FLAG_SINGLE_THREAD | TLT_FLAG_ROI_MARKER);
    struct tlt_writer *w = tlt_writer_open(p, &h, 3); assert(w);
    uint32_t max_pc = 0;
    for (size_t i = 0; i < n; i++) {
        assert(tlt_writer_put(w, &r[i]) == 0);
        if (TLT_META_PC(r[i].meta) > max_pc) max_pc = TLT_META_PC(r[i].meta);
    }
    assert(tlt_writer_close(w, NULL, NULL) == 0);

    /* A trace directory always carries pcs.csv (section 0.1), and since
     * content_fnv1a64 hashes the pc each pc_id resolves to, tlt_stats_run
     * refuses to run without it rather than emit a digest that is quietly
     * wrong.  So the fixture has to be a WELL-FORMED directory, not just a
     * record stream: write a table covering every pc_id the records use. */
    snprintf(p, sizeof p, "%s/pcs.csv", dir);
    FILE *f = fopen(p, "w"); assert(f);
    fputs("pc_id,pc,insn_len,class,bytes_hex\n", f);
    for (uint32_t i = 0; i <= max_pc; i++)
        fprintf(f, "%u,0x%x,3,plain,488b07\n", i, 0x400000u + i * 3u);
    assert(fclose(f) == 0);
}

static void drop_trace(char *dir)
{
    static const char *const names[] = { "trace.tlt.zst", "pcs.csv" };
    char p[512];
    for (size_t i = 0; i < sizeof names / sizeof *names; i++) {
        snprintf(p, sizeof p, "%s/%s", dir, names[i]);
        unlink(p);
    }
    rmdir(dir);
}

static void test_stats_reuse_shapes(void)
{
    const uint64_t L = 1024, BASE = 0x100000;
    struct tlt_rec *r = malloc((2 * L + 2) * sizeof *r); assert(r);
    size_t n = 0;
    r[n++] = (struct tlt_rec){ 0, 0, tlt_meta(1, 0, 0, TLT_K_ROI_BEGIN) };
    for (int pass = 0; pass < 2; pass++)
        for (uint64_t i = 0; i < L; i++)
            r[n++] = (struct tlt_rec){ BASE + i * TLT_LINE_BYTES, 1, tlt_meta(2, 3, TLT_OP_R, TLT_K_MEM) };
    r[n++] = (struct tlt_rec){ 2 * L + 1, 0, tlt_meta(3, 0, 0, TLT_K_ROI_END) };

    char dir[] = "/tmp/tlt_scan2_XXXXXX"; assert(mkdtemp(dir));
    write_trace(dir, r, n);
    struct tlt_stats s; assert(tlt_stats_run(dir, &s) == 0);
    assert(s.records_mem == 2 * L && s.line_accesses == 2 * L && s.cross_line_accesses == 0);
    assert(s.unique_lines_64b == L && s.lines_touched_once == 0);
    assert(s.reuse_hist[TLT_REUSE_COLD] == L);
    assert(s.reuse_hist[10] == L);                    /* distance 1023 in [512, 1024) */
    uint64_t elsewhere = 0;
    for (int b = 0; b < TLT_REUSE_BUCKETS; b++)
        if (b != 10 && b != TLT_REUSE_COLD) elsewhere += s.reuse_hist[b];
    assert(elsewhere == 0);
    drop_trace(dir);

    /* hot/cold */
    n = 0;
    r[n++] = (struct tlt_rec){ 0, 0, tlt_meta(1, 0, 0, TLT_K_ROI_BEGIN) };
    for (uint64_t i = 0; i < L; i++) {
        r[n++] = (struct tlt_rec){ BASE, 1, tlt_meta(2, 3, TLT_OP_R, TLT_K_MEM) };
        r[n++] = (struct tlt_rec){ BASE + (i + 1) * TLT_LINE_BYTES + 7, 1, tlt_meta(3, 0, TLT_OP_W, TLT_K_MEM) };
    }
    r[n++] = (struct tlt_rec){ 2 * L + 1, 0, tlt_meta(4, 0, 0, TLT_K_ROI_END) };
    char dir2[] = "/tmp/tlt_hotcold_XXXXXX"; assert(mkdtemp(dir2));
    write_trace(dir2, r, n);
    assert(tlt_stats_run(dir2, &s) == 0);
    assert(s.unique_lines_64b == L + 1 && s.op_r == L && s.op_w == L);
    assert(s.reuse_hist[TLT_REUSE_COLD] == L + 1);    /* the hot line plus L cold ones */
    assert(s.reuse_hist[1] == L - 1);                 /* every hot re-read, distance 1 */
    assert(s.reuse_hist_w[TLT_REUSE_COLD] == L && s.reuse_hist_w[1] == 0);
    assert(s.lines_touched_once == L);                /* only the hot line is touched twice+ */
    assert(s.size_hist[0] == L && s.size_hist[3] == L);
    drop_trace(dir2);
    free(r);
}

/* The committed sample trace directory (plan Task 10): a whole capture, small
 * enough that every number in it was worked out by hand.  This is the fixture
 * the C model's loader is written against, so if the container ever stops
 * reading it, that loader breaks too -- and it would break on data no one can
 * regenerate without QEMU.  Skipped, loudly, when run from a directory where
 * the fixture is not reachable. */
static void test_committed_sample(void)
{
    const char *dir = getenv("TLT_SAMPLE_DIR");
    if (!dir) dir = "tests/unit/data/tlt_sample";
    char probe[512];
    snprintf(probe, sizeof probe, "%s/trace.tlt.zst", dir);
    FILE *f = fopen(probe, "rb");
    if (!f) {
        printf("tlt_io_test: SKIPPED test_committed_sample (%s not reachable "
               "from this cwd; set TLT_SAMPLE_DIR)\n", probe);
        return;
    }
    fclose(f);

    struct tlt_verify v;
    assert(tlt_verify_run(dir, &v) == 0);
    assert(v.records == 34);
    assert(v.kind_cnt[TLT_K_MEM] == 32);
    assert(v.kind_cnt[TLT_K_ROI_BEGIN] == 1 && v.kind_cnt[TLT_K_ROI_END] == 1);
    assert(v.kind_cnt[TLT_K_FENCE] == 0 && v.kind_cnt[TLT_K_SYSCALL] == 0);
    assert(v.max_size_log2 == 3);              /* the 8 B read is the widest */

    /* The FNV the reader computes must equal the one the plugin wrote; that
     * pair is the whole integrity argument of gate G-T1. */
    struct tlt_kv *kv = NULL; size_t nkv = 0;
    char p2[512]; snprintf(p2, sizeof p2, "%s/plugin_counts.kv", dir);
    assert(tlt_kv_load(p2, &kv, &nkv) == 0);
    uint64_t want = 0;
    assert(tlt_kv_u64(kv, nkv, "payload_fnv1a64", &want) == 0 && want == v.fnv);
    free(kv);

    struct tlt_stats s;
    assert(tlt_stats_run(dir, &s) == 0);
    assert(s.records_mem == 32 && s.op_r == 16 && s.op_w == 16);
    assert(s.unique_lines_64b == 17);          /* 1 hot + 16 cold */
    assert(s.cross_line_accesses == 0);
    assert(s.reuse_hist[TLT_REUSE_COLD] == 17);
    assert(s.reuse_hist[1] == 15);             /* hot line, one cold between */
    puts("tlt_io_test: committed sample OK");
}

int main(void)
{
    test_roundtrip();
    test_stats_on_written_trace();
    test_stats_reuse_shapes();
    test_committed_sample();
    puts("tlt_io_test: ALL PASS");
    return 0;
}
