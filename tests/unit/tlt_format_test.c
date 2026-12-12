/* tests/unit/tlt_format_test.c — the tlt v1 record contract.
 *
 * Plan: doc/specs/2026-09-08-track-less-trace-plan.zh.md section 0.2 / 0.3,
 * Task 2.  Everything here is pure logic: no file IO, no zstd, no hardware.
 *
 * The last section covers the open-addressing map that lives in tlt_format.c
 * because three separate readers need one (tlt_stats keeps three of them, the
 * QEMU plugin keeps a pc table).  This binary links ONLY tlt_format.c, which
 * is why the map may not live anywhere else. */
#undef NDEBUG
#include <assert.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../../src/experiments/track_less_trace_sim/trace/tlt_format.h"

static void test_meta(void)
{
    uint32_t m = tlt_meta(0xABCDEF, 4, TLT_OP_W, TLT_K_MEM);
    assert(TLT_META_PC(m) == 0xABCDEF && TLT_META_SZ(m) == 4 && TLT_META_OP(m) == TLT_OP_W && TLT_META_KIND(m) == TLT_K_MEM);
    assert(TLT_META_PC(tlt_meta(TLT_PC_ID_MAX, 7, 3, 7)) == TLT_PC_ID_MAX);
    assert(sizeof(struct tlt_rec) == 16 && sizeof(struct tlt_header) == 64);
}

static void test_header(void)
{
    struct tlt_header h; tlt_header_init(&h, 1u);
    assert(tlt_header_check(&h) == 0);
    assert(memcmp(h.magic, "TLTRACE1", 8) == 0 && h.record_bytes == 16 && h.page_shift == 12 && h.address_kind == 1);
    h.magic[0] = 'X'; assert(tlt_header_check(&h) < 0);
}

static void test_split(void)
{
    struct tlt_sub s[3];
    assert(tlt_split(0x1000, 8, s) == 1 && s[0].line_address == 0x1000 && s[0].byte_mask == 0xffull);
    assert(tlt_split(0x1038, 8, s) == 1 && s[0].byte_mask == 0xff00000000000000ull);
    assert(tlt_split(0x103c, 8, s) == 2 && s[0].line_address == 0x1000 && s[0].byte_mask == 0xf000000000000000ull
           && s[1].line_address == 0x1040 && s[1].byte_mask == 0xfull);
    assert(tlt_split(0x1000, 64, s) == 1 && s[0].byte_mask == ~0ull);
    assert(tlt_split(0x1001, 64, s) == 2 && s[0].byte_mask == ~1ull && s[1].byte_mask == 1ull);
    assert(tlt_split(0x1007, 1, s) == 1 && s[0].byte_mask == (1ull << 7));
    assert(tlt_split(0x1000, 0, s) == 0);
    /* a 128 B access starting mid-line touches three lines */
    assert(tlt_split(0x2020, 128, s) == 3);
    assert(s[0].line_address == 0x2000 && s[0].byte_mask == 0xffffffff00000000ull);
    assert(s[1].line_address == 0x2040 && s[1].byte_mask == ~0ull);
    assert(s[2].line_address == 0x2080 && s[2].byte_mask == 0x00000000ffffffffull);
    /* the 16 B write of the stats fixture */
    assert(tlt_split(0x103c, 16, s) == 2 && s[0].line_address == 0x1000 && s[0].byte_mask == 0xf000000000000000ull
           && s[1].line_address == 0x1040 && s[1].byte_mask == 0xfffull);
}

static void cls(const char *what, enum tlt_class want, unsigned want_fence, size_t n, ...)
{
    uint8_t b[16]; va_list ap; va_start(ap, n);
    for (size_t i = 0; i < n; i++) b[i] = (uint8_t)va_arg(ap, int);
    va_end(ap);
    unsigned f = 0; enum tlt_class got = tlt_classify(b, n, &f);
    if (got != want || f != want_fence) { fprintf(stderr, "FAIL %s: got %d/%u want %d/%u\n", what, got, f, want, want_fence); assert(0); }
}

static void test_classify(void)
{
    cls("marker begin", TLT_C_MARKER_BEGIN, 0, 3, 0x48, 0x87, 0xdb);
    cls("marker end",   TLT_C_MARKER_END,   0, 3, 0x48, 0x87, 0xc9);
    cls("mov (%rdi),%rax", TLT_C_PLAIN, 0, 3, 0x48, 0x8b, 0x07);
    cls("lock cmpxchg", TLT_C_LOCK, 0, 5, 0xf0, 0x48, 0x0f, 0xb1, 0x0f);
    cls("xchg %rax,(%rdi)", TLT_C_XCHG_MEM, 0, 3, 0x48, 0x87, 0x07);
    cls("xchg %rax,%rbx reg", TLT_C_PLAIN, 0, 3, 0x48, 0x87, 0xd8);
    cls("mfence", TLT_C_FENCE, 2, 3, 0x0f, 0xae, 0xf0);
    cls("lfence", TLT_C_FENCE, 1, 3, 0x0f, 0xae, 0xe8);
    cls("sfence", TLT_C_FENCE, 3, 3, 0x0f, 0xae, 0xf8);
    cls("rep movsq", TLT_C_REP_STRING, 0, 3, 0xf3, 0x48, 0xa5);
    cls("rep stosb", TLT_C_REP_STRING, 0, 2, 0xf3, 0xaa);
    cls("movdqu (%rdi),%xmm0 (f3 0f prefix)", TLT_C_PLAIN, 0, 4, 0xf3, 0x0f, 0x6f, 0x07);
    cls("movntdq", TLT_C_NT_STORE, 0, 4, 0x66, 0x0f, 0xe7, 0x07);
    cls("movnti", TLT_C_NT_STORE, 0, 3, 0x0f, 0xc3, 0x07);
    cls("movntps", TLT_C_NT_STORE, 0, 3, 0x0f, 0x2b, 0x07);
    cls("syscall", TLT_C_SYSCALL, 0, 2, 0x0f, 0x05);
    cls("nop", TLT_C_PLAIN, 0, 1, 0x90);
    cls("empty", TLT_C_PLAIN, 0, 0);
    assert(strcmp(tlt_class_name[TLT_C_NT_STORE], "nt_store") == 0);
    assert(strcmp(tlt_kind_name[TLT_K_ROI_BEGIN], "roi_begin") == 0);
}

static void test_fnv(void)
{
    uint64_t h = tlt_fnv1a64(TLT_FNV_INIT, "", 0);
    assert(h == TLT_FNV_INIT);
    assert(tlt_fnv1a64(TLT_FNV_INIT, "a", 1) == 0xaf63dc4c8601ec8cull);   /* FNV-1a 64 test vector */
    assert(tlt_fnv1a64(TLT_FNV_INIT, "foobar", 6) == 0x85944171f73967e8ull);
    /* streaming in two calls must equal one call over the whole buffer */
    assert(tlt_fnv1a64(tlt_fnv1a64(TLT_FNV_INIT, "foo", 3), "bar", 3) == 0x85944171f73967e8ull);
}

/* --- the shared open-addressing map ------------------------------------- */

#define MAP_N 100000u

static void test_map(void)
{
    struct tlt_map m;
    uint64_t v;
    assert(tlt_map_init(&m, 16) == 0);
    assert(tlt_map_count(&m) == 0);
    assert(tlt_map_get(&m, 7, &v) == 0);

    /* keys spread over the whole 64-bit range so the hash actually works */
    for (uint64_t i = 0; i < MAP_N; i++)
        assert(tlt_map_put(&m, i * 0x9E3779B97F4A7C15ull + 1ull, i) == 0);
    assert(tlt_map_count(&m) == MAP_N);
    for (uint64_t i = 0; i < MAP_N; i++) {
        assert(tlt_map_get(&m, i * 0x9E3779B97F4A7C15ull + 1ull, &v) == 1);
        assert(v == i);
    }
    /* a key that was never inserted must not be found */
    assert(tlt_map_get(&m, 0, &v) == 0);

    /* overwrite: same key, new value, count unchanged */
    for (uint64_t i = 0; i < MAP_N; i += 3)
        assert(tlt_map_put(&m, i * 0x9E3779B97F4A7C15ull + 1ull, i + 1000000ull) == 0);
    assert(tlt_map_count(&m) == MAP_N);
    for (uint64_t i = 0; i < MAP_N; i++) {
        assert(tlt_map_get(&m, i * 0x9E3779B97F4A7C15ull + 1ull, &v) == 1);
        assert(v == (i % 3 == 0 ? i + 1000000ull : i));
    }

    /* a full iteration yields every key exactly once */
    unsigned char *seen = calloc(MAP_N, 1); assert(seen);
    size_t it = 0, seen_n = 0; uint64_t k;
    while (tlt_map_next(&m, &it, &k, &v) == 1) {
        uint64_t i = (k - 1ull) * 0xf1de83e19937733dull;   /* modular inverse of the multiplier above, mod 2^64 */
        assert(i < MAP_N);
        assert(seen[i] == 0);
        seen[i] = 1; seen_n++;
        assert(v == (i % 3 == 0 ? i + 1000000ull : i));
    }
    assert(seen_n == MAP_N);
    for (uint64_t i = 0; i < MAP_N; i++) assert(seen[i] == 1);
    free(seen);

    /* value 0 is a legal value; slot emptiness is decided by the key alone */
    assert(tlt_map_put(&m, 0xdeadbeefull, 0) == 0);
    assert(tlt_map_get(&m, 0xdeadbeefull, &v) == 1 && v == 0);
    assert(tlt_map_count(&m) == MAP_N + 1);

    /* a NULL value pointer is allowed: "is this key present?" */
    assert(tlt_map_get(&m, 0xdeadbeefull, NULL) == 1);

    tlt_map_free(&m);
    assert(m.key == NULL && m.cap == 0 && m.n == 0);
}

int main(void)
{
    test_meta(); test_header(); test_split(); test_classify(); test_fnv(); test_map();
    puts("tlt_format_test: ALL PASS");
    return 0;
}
