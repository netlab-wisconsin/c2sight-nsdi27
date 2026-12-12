/* tl_trace.c — the line-access record producer.
 * ds 2026-09-08-track-less-trace-sim s7.2: the loader owns line splitting, so
 * every consumer downstream sees 64 B sub-accesses with a byte mask.
 * Plan D1: two producers behind one vtable — the synthetic text DSL used by
 * every unit test and anchor, and the tlt v1 file reader (Task 16 stub here). */
#include <errno.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "tl_trace.h"

uint32_t tl_trace_split(uint64_t access_seq, uint64_t instruction_seq,
                        uint64_t address, uint32_t size_bytes, tl_op_t op,
                        tl_line_access_t *out, uint32_t cap)
{
    if (size_bytes == 0) return 0;
    /* The record's size_bytes field is 16-bit: anything wider would be stored
     * truncated, so refuse it rather than hand back a record that lies. */
    if (size_bytes > UINT16_MAX) return 0;
    /* An access that runs off the end of the address space would wrap `last`
     * below `first`; the mask shift below is then out of range (UB) and every
     * line after the wrap is wrong.  No real access does this. */
    if (address > UINT64_MAX - (uint64_t)(size_bytes - 1)) return 0;
    uint64_t first = address & ~(uint64_t)(TL_LINE_BYTES - 1);
    uint64_t last  = (address + size_bytes - 1) & ~(uint64_t)(TL_LINE_BYTES - 1);
    uint32_t n = (uint32_t)((last - first) / TL_LINE_BYTES) + 1;
    if (n > cap) return 0;
    for (uint32_t i = 0; i < n; i++) {
        uint64_t line = first + (uint64_t)i * TL_LINE_BYTES;
        uint64_t lo = (line < address) ? address - line : 0;               /* first byte in line */
        uint64_t hi = (address + size_bytes) - line;                       /* one past last */
        if (hi > TL_LINE_BYTES) hi = TL_LINE_BYTES;
        /* a 64-wide shift is UB, so the full line is spelled out */
        uint64_t mask = (hi - lo == TL_LINE_BYTES) ? TL_FULL_LINE_MASK
                                                   : (((1ULL << (hi - lo)) - 1) << lo);
        out[i] = (tl_line_access_t){ access_seq, instruction_seq, i, n, address,
                                     (uint16_t)size_bytes, line, mask, (uint8_t)op };
    }
    return n;
}

/* ------------------------------------------------------------------ synth */

typedef struct {
    char    *text;              /* mutable copy; lines are NUL-terminated in place */
    size_t   pos;
    size_t   line_no;
    uint64_t access_seq;
    uint64_t insn_seq;
    tl_line_access_t pending[TL_SYNTH_MAX_SUB];
    uint32_t n_pending;
    uint32_t i_pending;
    uint64_t x_left;            /* an X repeat still in flight */
    uint64_t x_addr;
    uint64_t x_stride;
    uint32_t x_size;
    tl_op_t  x_op;
    int      failed;
} synth_t;

static int synth_fail(tl_trace_src_t *s, synth_t *sy, const char *fmt, ...)
    __attribute__((format(printf, 3, 4)));

static int synth_fail(tl_trace_src_t *s, synth_t *sy, const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(s->err, sizeof s->err, fmt, ap);
    va_end(ap);
    sy->failed = 1;
    errno = EINVAL;
    return -1;
}

/* Hand back the next line (NUL-terminated in place); 0 at end of text. */
static int synth_next_line(synth_t *sy, char **line_out)
{
    if (sy->text[sy->pos] == '\0') return 0;
    char *start = sy->text + sy->pos;
    char *nl = strchr(start, '\n');
    if (nl) { *nl = '\0'; sy->pos = (size_t)(nl - sy->text) + 1; }
    else    { sy->pos += strlen(start); }
    sy->line_no++;
    *line_out = start;
    return 1;
}

/* "hex (0x...) or decimal", exactly as the header promises: base 0 would read
 * a leading zero as octal, and strtoull() would silently wrap a negative token
 * into a huge address, so both are spelled out here. */
static int synth_u64(const char *tok, uint64_t *out)
{
    if (tok == NULL || tok[0] == '\0' || tok[0] == '-') return -1;
    const char *p = (tok[0] == '+') ? tok + 1 : tok;
    int base = (p[0] == '0' && (p[1] == 'x' || p[1] == 'X')) ? 16 : 10;
    char *end = NULL;
    errno = 0;
    unsigned long long v = strtoull(p, &end, base);
    if (errno != 0 || end == p || *end != '\0') return -1;
    *out = (uint64_t)v;
    return 0;
}

/* Nothing may follow a directive's operands except a '#' comment; a typo'd
 * extra token would otherwise be dropped and change the trace in silence.
 * 0 = line ends cleanly, -1 = failed (err set). */
static int synth_line_end(tl_trace_src_t *s, synth_t *sy, char **save,
                          const char *what)
{
    char *extra = strtok_r(NULL, " \t\r", save);
    if (extra == NULL || extra[0] == '#') return 0;
    return synth_fail(s, sy, "line %zu: %s takes no token after its operands, got \"%s\"",
                      sy->line_no, what, extra);
}

/* Turn one access into the pending sub-access queue.  Costs one instruction. */
static int synth_emit(tl_trace_src_t *s, synth_t *sy,
                      uint64_t addr, uint64_t size, tl_op_t op)
{
    if (size == 0 || size > (uint64_t)TL_SYNTH_MAX_SUB * TL_LINE_BYTES)
        return synth_fail(s, sy, "line %zu: size %llu out of range",
                          sy->line_no, (unsigned long long)size);
    uint32_t n = tl_trace_split(sy->access_seq, sy->insn_seq, addr, (uint32_t)size, op,
                                sy->pending, TL_SYNTH_MAX_SUB);
    if (n == 0)
        return synth_fail(s, sy, "line %zu: access spans more than %u lines",
                          sy->line_no, TL_SYNTH_MAX_SUB);
    sy->n_pending = n;
    sy->i_pending = 0;
    sy->access_seq++;
    sy->insn_seq++;                 /* the access itself is one instruction */
    s->n_accesses++;
    return 1;
}

/* Refill the pending queue: 1 = filled, 0 = end of text, -1 = DSL error. */
static int synth_refill(tl_trace_src_t *s, synth_t *sy)
{
    for (;;) {
        if (sy->x_left > 0) {
            uint64_t addr = sy->x_addr;
            sy->x_addr += sy->x_stride;
            sy->x_left--;
            return synth_emit(s, sy, addr, sy->x_size, sy->x_op);
        }
        char *line = NULL;
        if (!synth_next_line(sy, &line)) return 0;

        char *save = NULL;
        char *tok = strtok_r(line, " \t\r", &save);
        if (tok == NULL || tok[0] == '#') continue;         /* blank or comment */

        if (strcmp(tok, "I") == 0) {
            uint64_t n_insn;
            if (synth_u64(strtok_r(NULL, " \t\r", &save), &n_insn) != 0)
                return synth_fail(s, sy, "line %zu: I needs one count", sy->line_no);
            if (synth_line_end(s, sy, &save, "I") != 0) return -1;
            sy->insn_seq += n_insn;
            continue;
        }
        if (strcmp(tok, "R") == 0 || strcmp(tok, "W") == 0) {
            tl_op_t op = (tok[0] == 'R') ? TL_OP_R : TL_OP_W;
            uint64_t addr, size;
            if (synth_u64(strtok_r(NULL, " \t\r", &save), &addr) != 0 ||
                synth_u64(strtok_r(NULL, " \t\r", &save), &size) != 0)
                return synth_fail(s, sy, "line %zu: %s needs <addr> <size>",
                                  sy->line_no, tok);
            if (synth_line_end(s, sy, &save, tok) != 0) return -1;
            return synth_emit(s, sy, addr, size, op);
        }
        if (strcmp(tok, "X") == 0) {
            uint64_t count, addr, stride, size;
            char *opt;
            if (synth_u64(strtok_r(NULL, " \t\r", &save), &count) != 0)
                return synth_fail(s, sy, "line %zu: X needs <count>", sy->line_no);
            opt = strtok_r(NULL, " \t\r", &save);
            if (opt == NULL || opt[1] != '\0' || (opt[0] != 'R' && opt[0] != 'W'))
                return synth_fail(s, sy, "line %zu: X needs R or W, got \"%s\"",
                                  sy->line_no, opt ? opt : "");
            if (synth_u64(strtok_r(NULL, " \t\r", &save), &addr) != 0 ||
                synth_u64(strtok_r(NULL, " \t\r", &save), &stride) != 0 ||
                synth_u64(strtok_r(NULL, " \t\r", &save), &size) != 0)
                return synth_fail(s, sy, "line %zu: X needs <count> R|W <addr> <stride> <size>",
                                  sy->line_no);
            if (size == 0 || size > (uint64_t)TL_SYNTH_MAX_SUB * TL_LINE_BYTES)
                return synth_fail(s, sy, "line %zu: size %llu out of range",
                                  sy->line_no, (unsigned long long)size);
            if (synth_line_end(s, sy, &save, "X") != 0) return -1;
            sy->x_left   = count;
            sy->x_addr   = addr;
            sy->x_stride = stride;
            sy->x_size   = (uint32_t)size;
            sy->x_op     = (opt[0] == 'R') ? TL_OP_R : TL_OP_W;
            continue;                                        /* the loop emits it */
        }
        return synth_fail(s, sy, "line %zu: unknown directive \"%s\"", sy->line_no, tok);
    }
}

static int synth_next(tl_trace_src_t *s, tl_line_access_t *out)
{
    synth_t *sy = (synth_t *)s->priv;
    if (sy->failed) return -1;
    if (sy->i_pending >= sy->n_pending) {
        int rc = synth_refill(s, sy);
        s->n_instructions = sy->insn_seq;
        if (rc <= 0) return rc;
    }
    *out = sy->pending[sy->i_pending++];
    s->n_line_accesses++;
    s->n_instructions = sy->insn_seq;
    return 1;
}

static void synth_close(tl_trace_src_t *s)
{
    if (s == NULL) return;
    synth_t *sy = (synth_t *)s->priv;
    if (sy != NULL) { free(sy->text); free(sy); }
    free(s);
}

tl_trace_src_t *tl_trace_open_synth(const char *text)
{
    if (text == NULL) { errno = EINVAL; return NULL; }
    tl_trace_src_t *s = calloc(1, sizeof *s);
    synth_t *sy = calloc(1, sizeof *sy);
    char *copy = malloc(strlen(text) + 1);
    if (s == NULL || sy == NULL || copy == NULL) {
        free(s); free(sy); free(copy);
        errno = ENOMEM;
        return NULL;
    }
    memcpy(copy, text, strlen(text) + 1);
    sy->text = copy;
    s->priv  = sy;
    s->next  = synth_next;
    s->close = synth_close;
    return s;
}

/* The file reader (tl_trace_open_file / tl_trace_verify_dir) is Task 16 and
 * lives in tl_trace_tlt.c. */
