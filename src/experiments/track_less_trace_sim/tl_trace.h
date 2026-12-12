/* tl_trace.h — the record the simulator consumes (ds s7.2 logical fields +
 * the loader's sub-record fields sub_seq,line_address,byte_mask).
 * D1: the FILE reader is a stub until the trace plan lands; the synth DSL is
 * what every test and anchor uses. */
#ifndef TL_TRACE_H
#define TL_TRACE_H
#include "tl_types.h"

typedef struct {
    uint64_t access_seq;        /* ds s2: successful memory access, 0-based within ROI */
    uint64_t instruction_seq;   /* dynamic instruction position, 0-based within ROI */
    uint32_t sub_seq;           /* 0.. within one access, in address order */
    uint32_t n_sub;             /* how many sub-accesses this access has (>=1) */
    uint64_t address;           /* the ACCESS's logical start address */
    uint16_t size_bytes;        /* the ACCESS's size */
    uint64_t line_address;      /* this sub-access's 64 B-aligned logical address */
    uint64_t byte_mask;         /* bit b = byte b of the line touched */
    uint8_t  op;                /* tl_op_t */
} tl_line_access_t;

#define TL_FULL_LINE_MASK UINT64_MAX

/* Split one access into <=cap sub-accesses in address order.  Returns the
 * count (0 if cap too small; an access may span at most 1 + size/64 + 1 lines).
 * 0 is also returned for the three accesses that cannot be represented at all:
 * size_bytes == 0, size_bytes > UINT16_MAX (the record's field is 16-bit), and
 * an access whose last byte would wrap past the end of the address space. */
uint32_t tl_trace_split(uint64_t access_seq, uint64_t instruction_seq,
                        uint64_t address, uint32_t size_bytes, tl_op_t op,
                        tl_line_access_t *out, uint32_t cap);

typedef struct tl_trace_src tl_trace_src_t;
struct tl_trace_src {
    /* 1 = *out filled, 0 = end of trace, -1 = error (errno / msg set) */
    int   (*next)(tl_trace_src_t *s, tl_line_access_t *out);
    void  (*close)(tl_trace_src_t *s);
    void  *priv;
    uint64_t n_accesses;        /* accesses delivered so far */
    uint64_t n_line_accesses;   /* sub-accesses delivered so far */
    uint64_t n_instructions;    /* dynamic instructions seen so far (memory + non-memory) */
    char   err[128];
};

/* Synthetic producer from text, one directive per line:
 *   # comment
 *   I <n>            n non-memory instructions (advances instruction_seq by n)
 *   R <addr> <size>  one load  (one instruction, one access)
 *   W <addr> <size>  one store
 *   X <count> R|W <addr> <stride> <size>   count accesses at addr, addr+stride, ...
 * Addresses are hex (0x...) or decimal.  Any other token -> next() returns -1. */
tl_trace_src_t *tl_trace_open_synth(const char *text);

/* Task 16 (tl_trace_tlt.c): open a tlt v1 trace DIRECTORY (trace plan s0.1).
 * Runs tl_trace_verify_dir first and refuses (NULL) what it refuses:
 *   errno ENOENT  the directory, trace.tlt.zst or plugin_counts.kv is missing
 *   errno EPROTO  gate 1 (ds s5.3 #1) failed; the why is only in verify's info
 * The signature is frozen. */
tl_trace_src_t *tl_trace_open_file(const char *dir);

/* What one verify pass over <dir> found (Task 16). */
typedef struct {
    uint64_t records_total, records_mem, records_fence, records_syscall, records_escape,
             records_roi_begin, records_roi_end;
    uint64_t first_instruction_seq_abs, last_instruction_seq_abs;   /* first ROI_BEGIN.addr, last ROI_END.addr */
    uint64_t n_instructions;                                        /* last - first + 1 */
    uint64_t payload_fnv1a64;                                       /* over record bytes, == kv */
    uint64_t unsupported_in_roi;                                    /* trace-plan s0.4 formula, from the kv */
    int roi_complete, vcpus_multi_seen;
    char gate1_why[160];                                            /* "" when gate 1 passes */
} tl_trace_info_t;

/* One full pass over <dir>/trace.tlt.zst + <dir>/plugin_counts.kv.  Returns 0
 * when gate 1 passes; -1 (errno EPROTO, or ENOENT for a missing file) with
 * *info filled as far as it got.  Cheap next to the simulation (zstd decode
 * only), and it is what lets t_issue_end be known up front. */
int tl_trace_verify_dir(const char *dir, tl_trace_info_t *info);

/* Largest access the synthetic producer will split, in sub-accesses.
 * 66 subs cover any 4096 B access whatever its alignment; a directive whose
 * size exceeds 66 * 64 B, or which would span more than 66 lines, is a DSL
 * error.  (Not part of the frozen interface: the file reader has its own cap.) */
#define TL_SYNTH_MAX_SUB 66u
#endif
