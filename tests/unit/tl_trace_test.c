/* tests/unit/tl_trace_test.c — unit test for tl_trace (plan Task 4):
 * the line splitter, the synthetic trace DSL, and the D1 file-reader stub.
 * No hardware, no root.  Every CHECK below is the plan's specification. */
#undef NDEBUG
#include <errno.h>
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include "tl_trace.h"
#include "trace/tlt_format.h"      /* -I$(TL_D): the trace half lives in $(TL_D)/trace */
#define CHECK(c, msg) do { if (!(c)) { fprintf(stderr, "FAIL: %s\n", msg); return 1; } } while (0)

/* Task 16: the two splitters must agree on the shared vectors (trace plan Task 10) */
static int test_split_agrees_with_tlt(void)
{
    static const struct { uint64_t a; unsigned n; } v[] = {
        {0x1000, 8}, {0x1038, 8}, {0x103c, 8}, {0x1000, 64}, {0x1001, 64}, {0x1007, 1}, {0x2020, 128} };
    for (size_t i = 0; i < sizeof v / sizeof v[0]; i++) {
        struct tlt_sub a[3]; tl_line_access_t b[4];
        int na = tlt_split(v[i].a, v[i].n, a);
        uint32_t nb = tl_trace_split(0, 0, v[i].a, v[i].n, TL_OP_R, b, 4);
        CHECK((uint32_t)na == nb, "sub count agrees");
        for (int k = 0; k < na; k++)
            CHECK(a[k].line_address == b[k].line_address && a[k].byte_mask == b[k].byte_mask, "line + mask agree");
    }
    return 0;
}

/* Task 16: the sample directory from the trace plan's Task 10: synth_hotcold_4k --lines 16 */
static int test_open_sample_dir(void)
{
    const char *dir = "tests/unit/data/tlt_sample";
    tl_trace_info_t info;
    CHECK(tl_trace_verify_dir(dir, &info) == 0, info.gate1_why);
    CHECK(info.records_mem == 32 && info.records_roi_begin == 1 && info.records_roi_end == 1
          && info.unsupported_in_roi == 0, "sample counts");
    CHECK(info.n_instructions == info.last_instruction_seq_abs - info.first_instruction_seq_abs + 1, "n_instructions");
    CHECK(info.roi_complete == 1 && info.vcpus_multi_seen == 0 && info.gate1_why[0] == 0, "gate 1 clean");
    tl_trace_src_t *s = tl_trace_open_file(dir);
    CHECK(s != NULL, "opens");
    tl_line_access_t r; uint64_t n = 0, last_access = 0, last_insn = 0;
    /* hotcold --lines 16: R 8 B on one hot line, then W 1 B on a different line, alternating (trace plan s0.9) */
    while (s->next(s, &r) == 1) {
        CHECK(r.access_seq >= last_access && r.instruction_seq >= last_insn, "monotone seqs");
        CHECK(r.instruction_seq >= 1, "ROI_BEGIN's own instruction is seq 0, so every access is >= 1");
        if (r.op == TL_OP_W) CHECK(r.size_bytes == 1 && r.byte_mask == (1ULL << 7), "cold 1 B store at line offset 7");
        if (r.op == TL_OP_R) CHECK(r.size_bytes == 8, "hot 8 B load");
        CHECK(r.n_sub == 1 && r.sub_seq == 0, "no sample access crosses a line");
        last_access = r.access_seq; last_insn = r.instruction_seq; n++;
    }
    CHECK(n == 32 && s->n_accesses == 32 && s->n_line_accesses == 32, "32 accesses, none crosses a line");
    CHECK(s->n_instructions == info.n_instructions, "close-time instruction count");
    CHECK(s->next(s, &r) == 0, "EOF stays EOF");
    s->close(s);
    return 0;
}

/* Task 16: a kv whose payload fnv disagrees with the file is gate-1 EPROTO */
static int test_verify_rejects_a_bad_kv(void)
{
    const char *src = "tests/unit/data/tlt_sample", *bad = "/tmp/tl_bad_sample";
    char cmd[512];
    snprintf(cmd, sizeof cmd,
             "rm -rf %s && mkdir -p %s && for f in trace.tlt.zst pcs.csv trace_manifest.json; do "
             "ln -sf \"$PWD/%s/$f\" %s/$f; done && sed 's/^payload_fnv1a64=.*/payload_fnv1a64=0x0/' %s/plugin_counts.kv > %s/plugin_counts.kv",
             bad, bad, src, bad, src, bad);
    CHECK(system(cmd) == 0, "bad sample staged");
    tl_trace_info_t info;
    errno = 0;
    CHECK(tl_trace_verify_dir(bad, &info) == -1 && errno == EPROTO, "bad fnv is EPROTO");
    CHECK(strstr(info.gate1_why, "fnv") != NULL, "gate1_why names the fnv");
    errno = 0;
    CHECK(tl_trace_open_file(bad) == NULL && errno == EPROTO, "open refuses what verify refuses");
    /* a directory with the trace but no kv is ENOENT, not a gate-1 verdict */
    snprintf(cmd, sizeof cmd, "rm -f %s/plugin_counts.kv", bad);
    CHECK(system(cmd) == 0, "kv removed");
    errno = 0;
    CHECK(tl_trace_verify_dir(bad, &info) == -1 && errno == ENOENT, "missing kv is ENOENT");
    return 0;
}

int main(void)
{
    tl_line_access_t la[4]; uint32_t n;
    /* 8 B at 0x1000: one sub, mask bits 0..7 */
    n = tl_trace_split(0, 0, 0x1000, 8, TL_OP_R, la, 4);
    CHECK(n == 1 && la[0].line_address == 0x1000 && la[0].byte_mask == 0xffULL && la[0].n_sub == 1, "8 B in-line");
    /* 8 B at 0x103c: crosses -> two subs: 0x1000 bytes 60..63, 0x1040 bytes 0..3 */
    n = tl_trace_split(1, 5, 0x103c, 8, TL_OP_W, la, 4);
    CHECK(n == 2, "cross-line count");
    CHECK(la[0].line_address == 0x1000 && la[0].byte_mask == (0xfULL << 60) && la[0].sub_seq == 0, "first half");
    CHECK(la[1].line_address == 0x1040 && la[1].byte_mask == 0xfULL && la[1].sub_seq == 1 && la[1].n_sub == 2, "second half");
    CHECK(la[1].access_seq == 1 && la[1].instruction_seq == 5 && la[1].op == TL_OP_W && la[1].size_bytes == 8, "carried fields");
    /* 64 B aligned = full line */
    n = tl_trace_split(2, 6, 0x2000, 64, TL_OP_W, la, 4);
    CHECK(n == 1 && la[0].byte_mask == TL_FULL_LINE_MASK, "full line");
    /* 128 B at 0x2020 -> three lines */
    n = tl_trace_split(3, 7, 0x2020, 128, TL_OP_R, la, 4);
    CHECK(n == 3 && la[1].byte_mask == TL_FULL_LINE_MASK, "128 B spans three");
    CHECK(tl_trace_split(3, 7, 0x2020, 128, TL_OP_R, la, 2) == 0, "cap too small -> 0");

    /* synth DSL */
    tl_trace_src_t *s = tl_trace_open_synth(
        "# two loads, one non-memory gap, one crossing store\n"
        "R 0x1000 8\n" "I 3\n" "R 0x1000 8\n" "W 0x103c 8\n" "X 2 R 0x4000 64 4\n");
    CHECK(s != NULL, "synth opens");
    tl_line_access_t r;
    CHECK(s->next(s, &r) == 1 && r.access_seq == 0 && r.instruction_seq == 0, "1st");
    CHECK(s->next(s, &r) == 1 && r.access_seq == 1 && r.instruction_seq == 4, "2nd after I 3 (insn 1,2,3 are the gap)");
    CHECK(s->next(s, &r) == 1 && r.access_seq == 2 && r.sub_seq == 0, "store sub 0");
    CHECK(s->next(s, &r) == 1 && r.access_seq == 2 && r.sub_seq == 1 && r.instruction_seq == 5, "store sub 1 same access");
    CHECK(s->next(s, &r) == 1 && r.access_seq == 3 && r.line_address == 0x4000, "X #1");
    CHECK(s->next(s, &r) == 1 && r.access_seq == 4 && r.line_address == 0x4040, "X #2");
    CHECK(s->next(s, &r) == 0, "end");
    CHECK(s->n_accesses == 5 && s->n_line_accesses == 6 && s->n_instructions == 8, "counts");
    s->close(s);
    tl_trace_src_t *bad = tl_trace_open_synth("Q 1 2\n");
    CHECK(bad && bad->next(bad, &r) == -1 && strstr(bad->err, "Q"), "unknown directive names the token");
    bad->close(bad);
    errno = 0;
    CHECK(tl_trace_open_file("/nonexistent") == NULL && errno == ENOENT, "Task 16: a missing directory is ENOENT (the ENOSYS stub is gone)");
    if (test_split_agrees_with_tlt()) return 1;
    if (test_open_sample_dir()) return 1;
    if (test_verify_rejects_a_bad_kv()) return 1;

    /* ---- review additions: paths the plan's listing leaves untested but the
     * later tasks (12, 14, 16) walk.  Every CHECK above this line is the plan's
     * listing verbatim; nothing above was reordered or weakened. ---- */

    /* cap boundary: cap == n must succeed (the guard is `n > cap`, not `>=`). */
    CHECK(tl_trace_split(0, 0, 0x2020, 128, TL_OP_R, la, 3) == 3, "cap == n exactly is enough");
    CHECK(tl_trace_split(0, 0, 0x1000, 8, TL_OP_R, la, 1) == 1, "cap == n == 1");
    CHECK(tl_trace_split(0, 0, 0x1000, 8, TL_OP_R, la, 0) == 0, "cap 0 -> 0");
    /* zero size, a 16-bit-overflowing size, and an access that wraps the
     * address space are all unrepresentable -> 0, never a truncated or
     * out-of-range-shifted record. */
    CHECK(tl_trace_split(0, 0, 0x1000, 0, TL_OP_R, la, 4) == 0, "size 0 -> 0");
    {
        tl_line_access_t big[1100];
        CHECK(tl_trace_split(0, 0, 0x1000, 65536u + 8u, TL_OP_R, big, 1100) == 0,
              "size > UINT16_MAX -> 0 (the size_bytes field would truncate)");
        CHECK(tl_trace_split(0, 0, UINT64_MAX - 3, 8, TL_OP_R, big, 1100) == 0,
              "access wrapping the address space -> 0 (no out-of-range shift)");
        CHECK(tl_trace_split(0, 0, UINT64_MAX - 63, 64, TL_OP_R, big, 1100) == 1,
              "the very last line still splits");
        CHECK(big[0].line_address == (UINT64_MAX - 63) && big[0].byte_mask == TL_FULL_LINE_MASK,
              "last line is a full line");
    }

    /* Task 12 test_conservation drives `X` with W and with crossing accesses:
     * one instruction per repeat, both subs carry that access's seq numbers. */
    {
        tl_trace_src_t *x = tl_trace_open_synth("X 2 W 0x103c 0x1000 8\n");
        tl_line_access_t q;
        CHECK(x->next(x, &q) == 1 && q.op == TL_OP_W && q.access_seq == 0 &&
              q.instruction_seq == 0 && q.sub_seq == 0 && q.n_sub == 2 &&
              q.line_address == 0x1000 && q.byte_mask == (0xfULL << 60), "X W sub 0");
        CHECK(x->next(x, &q) == 1 && q.access_seq == 0 && q.instruction_seq == 0 &&
              q.sub_seq == 1 && q.line_address == 0x1040, "X W sub 1 shares the instruction");
        CHECK(x->next(x, &q) == 1 && q.access_seq == 1 && q.instruction_seq == 1 &&
              q.line_address == 0x2000, "X repeat 2 is the next instruction");
        CHECK(x->next(x, &q) == 1 && q.access_seq == 1 && q.line_address == 0x2040, "X repeat 2 sub 1");
        CHECK(x->next(x, &q) == 0 && x->n_accesses == 2 && x->n_line_accesses == 4 &&
              x->n_instructions == 2, "X W counts");
        x->close(x);
    }

    /* Task 12 test_epoch_boundary writes `I 0`; the CLI in Task 14 passes a
     * trace with no trailing newline (`--trace-synth 'R 0x1000 8'`). */
    {
        tl_line_access_t q;
        tl_trace_src_t *z = tl_trace_open_synth("R 0x1000 8\nI 0\nR 0x1000 8\n");
        CHECK(z->next(z, &q) == 1 && q.instruction_seq == 0, "I 0: first");
        CHECK(z->next(z, &q) == 1 && q.instruction_seq == 1, "I 0 advances nothing");
        CHECK(z->next(z, &q) == 0 && z->n_instructions == 2, "I 0 counts");
        z->close(z);
        tl_trace_src_t *nn = tl_trace_open_synth("R 0x1000 8");
        CHECK(nn->next(nn, &q) == 1 && nn->next(nn, &q) == 0 && nn->n_accesses == 1,
              "a last line with no newline still counts");
        nn->close(nn);
        tl_trace_src_t *e = tl_trace_open_synth("");
        CHECK(e->next(e, &q) == 0 && e->n_accesses == 0 && e->n_line_accesses == 0 &&
              e->n_instructions == 0, "empty trace ends at once");
        e->close(e);
        errno = 0;
        CHECK(tl_trace_open_synth(NULL) == NULL && errno == EINVAL, "NULL text is rejected");
    }

    /* A DSL error is sticky and stops the trace where it went wrong. */
    {
        tl_line_access_t q;
        tl_trace_src_t *st = tl_trace_open_synth("R 0x1000 8\nZ 1\nR 0x2000 8\n");
        CHECK(st->next(st, &q) == 1, "good prefix is delivered");
        CHECK(st->next(st, &q) == -1 && strstr(st->err, "line 2"), "error names the line");
        CHECK(st->next(st, &q) == -1, "error is sticky, never resumes past it");
        CHECK(st->n_accesses == 1 && st->n_line_accesses == 1, "counts stop at the error");
        st->close(st);
    }

    /* Numbers are "hex (0x...) or decimal" as documented: no octal from a
     * leading zero, and no negative token silently wrapping into a huge
     * address.  A malformed operand must fail, not produce a different trace. */
    {
        tl_line_access_t q;
        tl_trace_src_t *d = tl_trace_open_synth("R 0100 8\n");
        CHECK(d->next(d, &q) == 1 && q.line_address == 64 && q.byte_mask == (0xffULL << 36),
              "0100 is one hundred decimal, not octal 64");
        d->close(d);
        tl_trace_src_t *neg = tl_trace_open_synth("R -64 8\n");
        CHECK(neg->next(neg, &q) == -1, "a negative address is rejected, not wrapped");
        neg->close(neg);
        tl_trace_src_t *hx = tl_trace_open_synth("R 0X1040 8\n");
        CHECK(hx->next(hx, &q) == 1 && q.line_address == 0x1040, "0X uppercase hex");
        hx->close(hx);
    }

    /* A trailing token is a typo, not something to drop in silence; a '#'
     * comment after the operands is still fine. */
    {
        tl_line_access_t q;
        tl_trace_src_t *j = tl_trace_open_synth("R 0x1000 8 garbage\n");
        CHECK(j->next(j, &q) == -1 && strstr(j->err, "garbage"), "trailing token named");
        j->close(j);
        tl_trace_src_t *c2 = tl_trace_open_synth("R 0x1000 8 # a load\nX 1 R 0x2000 64 8 # again\n");
        CHECK(c2->next(c2, &q) == 1 && q.line_address == 0x1000, "inline comment ok (R)");
        CHECK(c2->next(c2, &q) == 1 && q.line_address == 0x2000, "inline comment ok (X)");
        CHECK(c2->next(c2, &q) == 0, "inline-comment trace ends");
        c2->close(c2);
    }

    /* The synth cap is a clean DSL error, never a pending-queue overrun. */
    {
        tl_line_access_t q;
        tl_trace_src_t *b1 = tl_trace_open_synth("R 0x1004 4096\n");   /* 65 lines, fits */
        int got = 0; while (b1->next(b1, &q) == 1) got++;
        CHECK(got == 65 && b1->n_accesses == 1, "4096 B unaligned = 65 sub-accesses");
        b1->close(b1);
        tl_trace_src_t *b2 = tl_trace_open_synth("R 0x1004 4224\n");   /* 67 lines, does not */
        CHECK(b2->next(b2, &q) == -1 && strstr(b2->err, "lines"), "over-long access is a DSL error");
        b2->close(b2);
        tl_trace_src_t *b3 = tl_trace_open_synth("R 0x1000 4225\n");
        CHECK(b3->next(b3, &q) == -1 && strstr(b3->err, "range"), "over-size directive is a DSL error");
        b3->close(b3);
    }

    puts("tl_trace_test: ALL PASS");
    return 0;
}
