/* tlt_format.h -- Track-Less Trace container v1.
 *
 * Design spec:     doc/specs/2026-09-08-track-less-trace-sim-ds.zh.md section 7.2
 * Execution sheet: doc/specs/2026-09-08-track-less-trace-plan.zh.md section 0.2-0.3
 *
 * Shared by the QEMU plugin (writer) and by tlt_trace_tool / the simulator
 * loader (readers), so it is libc only: no zstd, no glib, no repo layer above
 * L0.  Nothing here allocates except the map at the bottom.
 *
 * A trace file is one zstd stream whose plaintext is
 *     64 B struct tlt_header  +  N x 16 B struct tlt_rec
 * little-endian, no padding, no trailer.  The record count and the ROI
 * boundaries are NOT in the header -- a streaming writer cannot seek back to
 * fix them up -- they live in plugin_counts.kv and are carried redundantly by
 * the ROI records themselves. */
#ifndef TLT_FORMAT_H
#define TLT_FORMAT_H

#include <stddef.h>
#include <stdint.h>

#define TLT_MAGIC           "TLTRACE1"
#define TLT_FORMAT_VERSION  1u
#define TLT_HEADER_BYTES    64u
#define TLT_RECORD_BYTES    16u
#define TLT_LINE_BYTES      64u
#define TLT_PAGE_SHIFT      12u
#define TLT_ISA_X86_64      1u
#define TLT_ADDR_GUEST_VA   1u
#define TLT_FLAG_SINGLE_THREAD  1u
#define TLT_FLAG_ROI_MARKER     2u
#define TLT_FLAG_ROI_COUNT      4u
#define TLT_PC_ID_MAX       ((1u << 24) - 1u)
#define TLT_FNV_INIT        0xcbf29ce484222325ull

enum tlt_kind  { TLT_K_MEM = 0, TLT_K_FENCE = 1, TLT_K_SYSCALL = 2, TLT_K_ESCAPE = 3,
                 TLT_K_ROI_BEGIN = 4, TLT_K_ROI_END = 5, TLT_K_N = 6 };
enum tlt_op    { TLT_OP_R = 0, TLT_OP_W = 1 };
enum tlt_fence { TLT_FENCE_L = 1, TLT_FENCE_M = 2, TLT_FENCE_S = 3 };
enum tlt_class { TLT_C_PLAIN = 0, TLT_C_LOCK, TLT_C_XCHG_MEM, TLT_C_FENCE, TLT_C_NT_STORE,
                 TLT_C_REP_STRING, TLT_C_SYSCALL, TLT_C_MARKER_BEGIN, TLT_C_MARKER_END, TLT_C_N };

extern const char *const tlt_class_name[TLT_C_N];
extern const char *const tlt_kind_name[TLT_K_N];

/* Field order is 8/2/2/2/1/1/4/4/4/36 -- naturally packed to exactly 64 B
 * under gcc's default x86_64 alignment, so no __attribute__((packed)) and no
 * hole for uninitialised bytes to hide in.  tlt_format_test asserts the size. */
struct tlt_header {
    char     magic[8];
    uint16_t format_version, record_bytes, isa;
    uint8_t  page_shift, address_kind;
    uint32_t thread_id, address_space_id, flags;
    uint8_t  reserved[36];
};

struct tlt_rec { uint64_t addr; uint32_t insn_delta; uint32_t meta; };

/* One 64 B line touched by one access; a straddling access yields several. */
struct tlt_sub { uint64_t line_address; uint64_t byte_mask; };

/* meta = [31:8] pc_id | [7:5] size_log2 or fence type | [4:3] op | [2:0] kind */
static inline uint32_t tlt_meta(uint32_t pc_id, unsigned sz, unsigned op, unsigned kind)
{ return (pc_id << 8) | ((sz & 7u) << 5) | ((op & 3u) << 3) | (kind & 7u); }
#define TLT_META_PC(m)   ((uint32_t)(m) >> 8)
#define TLT_META_SZ(m)   (((m) >> 5) & 7u)
#define TLT_META_OP(m)   (((m) >> 3) & 3u)
#define TLT_META_KIND(m) ((m) & 7u)

void           tlt_header_init(struct tlt_header *h, uint32_t flags);
int            tlt_header_check(const struct tlt_header *h);   /* 0 ok, <0 why */

/* Classify one instruction from its bytes.  No disassembler: this box's QEMU
 * is not linked against capstone, and the plugin only needs the nine classes
 * of section 0.3.  @fence_type receives TLT_FENCE_* for TLT_C_FENCE, else 0. */
enum tlt_class tlt_classify(const uint8_t *b, size_t n, unsigned *fence_type);

/* Split one architectural access into its 64 B line pieces.  Returns the
 * number written (0 for a zero-length access, at most 3 for the largest
 * access the frozen -cpu can produce). */
int            tlt_split(uint64_t addr, unsigned size_bytes, struct tlt_sub out[3]);

uint64_t       tlt_fnv1a64(uint64_t h, const void *p, size_t n);

/* --- uint64 -> uint64 open-addressing map --------------------------------
 * One implementation, four users: tlt_stats keeps three (last-touch time per
 * line, saturating touch count per line, the 4 KiB page set) and the QEMU
 * plugin keeps one (pc -> pc_id).  Linear probing, power-of-two capacity,
 * doubled when the load would pass 1/2.  A slot is empty when its stored key
 * word is 0, so keys are stored as k+1 and UINT64_MAX is not a usable key. */
struct tlt_map { uint64_t *key; uint64_t *val; size_t cap, n; };

int    tlt_map_init(struct tlt_map *m, size_t cap_pow2);          /* 0 ok, <0 OOM */
void   tlt_map_free(struct tlt_map *m);
int    tlt_map_get(const struct tlt_map *m, uint64_t k, uint64_t *v);  /* 1 found, 0 not */
int    tlt_map_put(struct tlt_map *m, uint64_t k, uint64_t v);    /* 0 ok, <0 OOM/bad key */
size_t tlt_map_count(const struct tlt_map *m);
/* Iterate: start *it at 0; returns 1 while it yields a live slot, 0 at the end. */
int    tlt_map_next(const struct tlt_map *m, size_t *it, uint64_t *k, uint64_t *v);

#endif /* TLT_FORMAT_H */
