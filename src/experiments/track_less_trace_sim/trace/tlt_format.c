/* tlt_format.c -- record encoding, instruction classification, line splitting,
 * FNV-1a, and the shared uint64->uint64 map.  See tlt_format.h.
 *
 * Execution sheet: doc/specs/2026-09-08-track-less-trace-plan.zh.md Task 2. */
#include "tlt_format.h"

#include <stdlib.h>
#include <string.h>

const char *const tlt_class_name[TLT_C_N] = {
    "plain", "lock", "xchg_mem", "fence", "nt_store", "rep_string",
    "syscall", "marker_begin", "marker_end"
};
const char *const tlt_kind_name[TLT_K_N] = {
    "mem", "fence", "syscall", "escape", "roi_begin", "roi_end"
};

void tlt_header_init(struct tlt_header *h, uint32_t flags)
{
    memset(h, 0, sizeof *h);
    memcpy(h->magic, TLT_MAGIC, 8);
    h->format_version = (uint16_t)TLT_FORMAT_VERSION;
    h->record_bytes   = (uint16_t)TLT_RECORD_BYTES;
    h->isa            = (uint16_t)TLT_ISA_X86_64;
    h->page_shift     = (uint8_t)TLT_PAGE_SHIFT;
    h->address_kind   = (uint8_t)TLT_ADDR_GUEST_VA;
    h->thread_id      = 0;
    h->address_space_id = 0;
    h->flags          = flags;
}

int tlt_header_check(const struct tlt_header *h)
{
    if (memcmp(h->magic, TLT_MAGIC, 8)) return -1;
    if (h->format_version != TLT_FORMAT_VERSION) return -2;
    if (h->record_bytes != TLT_RECORD_BYTES) return -3;
    if (h->isa != TLT_ISA_X86_64 || h->address_kind != TLT_ADDR_GUEST_VA) return -4;
    return 0;
}

enum tlt_class tlt_classify(const uint8_t *b, size_t n, unsigned *fence_type)
{
    if (fence_type) *fence_type = 0;
    /* The two ROI markers are exact three-byte instructions, checked first so
     * that no prefix walk can mistake them for a plain register xchg. */
    if (n == 3 && b[0] == 0x48 && b[1] == 0x87 && b[2] == 0xdb) return TLT_C_MARKER_BEGIN;
    if (n == 3 && b[0] == 0x48 && b[1] == 0x87 && b[2] == 0xc9) return TLT_C_MARKER_END;

    size_t i = 0;
    int lock = 0, rep = 0;
    while (i < n) {
        uint8_t p = b[i];
        if (p == 0xf0) lock = 1;
        else if (p == 0xf2 || p == 0xf3) rep = 1;
        else if (!(p == 0x66 || p == 0x67 || p == 0x2e || p == 0x36 ||
                   p == 0x3e || p == 0x26 || p == 0x64 || p == 0x65)) break;
        i++;
    }
    if (i < n && (b[i] & 0xf0) == 0x40) i++;                 /* REX */
    if (i >= n) return TLT_C_PLAIN;

    uint8_t op = b[i];
    if (op == 0x0f && i + 1 < n) {
        uint8_t op2 = b[i + 1];
        if (op2 == 0x05) return TLT_C_SYSCALL;
        if (op2 == 0xae && i + 2 < n && b[i + 2] >= 0xe8) {
            if (fence_type)
                *fence_type = b[i + 2] < 0xf0 ? TLT_FENCE_L
                            : b[i + 2] < 0xf8 ? TLT_FENCE_M : TLT_FENCE_S;
            return TLT_C_FENCE;
        }
        if (op2 == 0xc3 || op2 == 0x2b || op2 == 0xe7) return TLT_C_NT_STORE;
        if (lock) return TLT_C_LOCK;
        return TLT_C_PLAIN;
    }
    if (lock) return TLT_C_LOCK;
    /* xchg with a memory operand carries an implicit lock. */
    if ((op == 0x86 || op == 0x87) && i + 1 < n && (b[i + 1] >> 6) != 3) return TLT_C_XCHG_MEM;
    if (rep && op >= 0xa4 && op <= 0xaf && op != 0xa8 && op != 0xa9) return TLT_C_REP_STRING;
    return TLT_C_PLAIN;
}

int tlt_split(uint64_t addr, unsigned size, struct tlt_sub out[3])
{
    if (size == 0) return 0;
    int k = 0;
    uint64_t end = addr + size;
    uint64_t line = addr & ~(uint64_t)(TLT_LINE_BYTES - 1);
    while (line < end && k < 3) {
        uint64_t lo = addr > line ? addr - line : 0;
        uint64_t hi = end - line;
        if (hi > TLT_LINE_BYTES) hi = TLT_LINE_BYTES;
        uint64_t w = hi - lo;
        out[k].line_address = line;
        out[k].byte_mask = w >= 64 ? ~0ull : (((1ull << w) - 1ull) << lo);
        k++;
        line += TLT_LINE_BYTES;
    }
    return k;
}

uint64_t tlt_fnv1a64(uint64_t h, const void *p, size_t n)
{
    const uint8_t *b = (const uint8_t *)p;
    for (size_t i = 0; i < n; i++) { h ^= b[i]; h *= 0x100000001b3ull; }
    return h;
}

/* --- the shared map ------------------------------------------------------
 * Fibonacci hashing: the HIGH bits of k * 2^64/phi are the well-mixed ones,
 * which matters here because the keys are cache-line addresses whose low six
 * bits are always zero and whose next bits are highly regular. */

#define TLT_MAP_MIN_CAP 8u

static size_t map_slot(size_t cap, uint64_t k)
{
    unsigned shift = 64u - (unsigned)__builtin_ctzll((unsigned long long)cap);
    return (size_t)((k * 0x9E3779B97F4A7C15ull) >> shift);
}

int tlt_map_init(struct tlt_map *m, size_t cap_pow2)
{
    size_t cap = TLT_MAP_MIN_CAP;
    while (cap < cap_pow2) cap <<= 1;
    m->key = (uint64_t *)calloc(cap, sizeof *m->key);
    m->val = (uint64_t *)calloc(cap, sizeof *m->val);
    if (!m->key || !m->val) { free(m->key); free(m->val); m->key = m->val = NULL; m->cap = m->n = 0; return -1; }
    m->cap = cap;
    m->n   = 0;
    return 0;
}

void tlt_map_free(struct tlt_map *m)
{
    if (!m) return;
    free(m->key); free(m->val);
    m->key = m->val = NULL;
    m->cap = m->n = 0;
}

size_t tlt_map_count(const struct tlt_map *m) { return m->n; }

int tlt_map_get(const struct tlt_map *m, uint64_t k, uint64_t *v)
{
    if (!m->cap || k == UINT64_MAX) return 0;
    uint64_t stored = k + 1ull;
    size_t mask = m->cap - 1;
    for (size_t i = map_slot(m->cap, k);; i = (i + 1) & mask) {
        if (m->key[i] == 0) return 0;
        if (m->key[i] == stored) { if (v) *v = m->val[i]; return 1; }
    }
}

static int map_grow(struct tlt_map *m)
{
    struct tlt_map nm;
    if (tlt_map_init(&nm, m->cap * 2) < 0) return -1;
    size_t mask = nm.cap - 1;
    for (size_t i = 0; i < m->cap; i++) {
        if (!m->key[i]) continue;
        uint64_t k = m->key[i] - 1ull;
        size_t j = map_slot(nm.cap, k);
        while (nm.key[j]) j = (j + 1) & mask;
        nm.key[j] = m->key[i];
        nm.val[j] = m->val[i];
        nm.n++;
    }
    free(m->key); free(m->val);
    *m = nm;
    return 0;
}

int tlt_map_put(struct tlt_map *m, uint64_t k, uint64_t v)
{
    if (k == UINT64_MAX) return -2;         /* reserved: k+1 would read as "empty" */
    if (!m->cap && tlt_map_init(m, TLT_MAP_MIN_CAP) < 0) return -1;
    if ((m->n + 1) * 2 > m->cap && map_grow(m) < 0) return -1;

    uint64_t stored = k + 1ull;
    size_t mask = m->cap - 1;
    for (size_t i = map_slot(m->cap, k);; i = (i + 1) & mask) {
        if (m->key[i] == 0) { m->key[i] = stored; m->val[i] = v; m->n++; return 0; }
        if (m->key[i] == stored) { m->val[i] = v; return 0; }
    }
}

int tlt_map_next(const struct tlt_map *m, size_t *it, uint64_t *k, uint64_t *v)
{
    for (size_t i = *it; i < m->cap; i++) {
        if (!m->key[i]) continue;
        if (k) *k = m->key[i] - 1ull;
        if (v) *v = m->val[i];
        *it = i + 1;
        return 1;
    }
    *it = m->cap;
    return 0;
}
