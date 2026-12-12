/* tlt_io.c -- streaming zstd writer / reader.  See tlt_io.h.
 *
 * Execution sheet: doc/specs/2026-09-08-track-less-trace-plan.zh.md Task 3. */
#include "tlt_io.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <zstd.h>

#define TLT_WBUF_RECS 65536u          /* 1 MiB of records between compress calls */

struct tlt_writer {
    FILE *f;
    ZSTD_CStream *cs;
    struct tlt_rec *buf;
    size_t n;
    uint8_t *obuf;
    size_t ocap;
    uint64_t records, fnv;
    int err;
};

static int w_compress(struct tlt_writer *w, const void *p, size_t len, ZSTD_EndDirective mode)
{
    ZSTD_inBuffer in = { p, len, 0 };
    for (;;) {
        ZSTD_outBuffer out = { w->obuf, w->ocap, 0 };
        size_t r = ZSTD_compressStream2(w->cs, &out, &in, mode);
        if (ZSTD_isError(r)) return -1;
        if (out.pos && fwrite(w->obuf, 1, out.pos, w->f) != out.pos) return -1;
        if (mode == ZSTD_e_end ? r == 0 : in.pos == in.size) return 0;
    }
}

static int w_flush(struct tlt_writer *w)
{
    if (!w->n) return 0;
    int rc = w_compress(w, w->buf, w->n * sizeof *w->buf, ZSTD_e_continue);
    w->n = 0;
    return rc;
}

struct tlt_writer *tlt_writer_open(const char *path, const struct tlt_header *h, int level)
{
    struct tlt_writer *w = calloc(1, sizeof *w);
    if (!w) return NULL;
    w->f    = fopen(path, "wb");
    w->cs   = ZSTD_createCStream();
    w->buf  = malloc(TLT_WBUF_RECS * sizeof *w->buf);
    w->ocap = ZSTD_CStreamOutSize();
    w->obuf = malloc(w->ocap);
    w->fnv  = TLT_FNV_INIT;
    /* Marking the writer failed BEFORE closing keeps tlt_writer_close from
     * trying to end a frame through a NULL output buffer. */
    if (!w->f || !w->cs || !w->buf || !w->obuf) { w->err = 1; tlt_writer_close(w, NULL, NULL); return NULL; }
    ZSTD_CCtx_setParameter(w->cs, ZSTD_c_compressionLevel, level);
    ZSTD_CCtx_setParameter(w->cs, ZSTD_c_nbWorkers, 0);
    if (w_compress(w, h, sizeof *h, ZSTD_e_continue)) { w->err = 1; tlt_writer_close(w, NULL, NULL); return NULL; }
    return w;
}

int tlt_writer_put(struct tlt_writer *w, const struct tlt_rec *r)
{
    if (w->err) return -1;
    w->buf[w->n++] = *r;
    w->records++;
    w->fnv = tlt_fnv1a64(w->fnv, r, sizeof *r);
    if (w->n == TLT_WBUF_RECS && w_flush(w)) w->err = 1;
    return w->err ? -1 : 0;
}

int tlt_writer_close(struct tlt_writer *w, uint64_t *records, uint64_t *fnv)
{
    if (!w) return -1;
    int rc = w->err ? -1 : 0;
    if (!rc && w->f && w->cs) { if (w_flush(w) || w_compress(w, NULL, 0, ZSTD_e_end)) rc = -1; }
    if (w->f && fclose(w->f)) rc = -1;
    if (records) *records = w->records;
    if (fnv) *fnv = w->fnv;
    if (w->cs) ZSTD_freeCStream(w->cs);
    free(w->buf); free(w->obuf); free(w);
    return rc;
}

struct tlt_reader {
    FILE *f;
    ZSTD_DStream *ds;
    uint8_t *ibuf;
    size_t icap;
    ZSTD_inBuffer in;
    uint8_t *obuf;
    size_t ocap, opos, olen;      /* decompressed bytes live in [opos, olen) */
    uint64_t records, fnv;
    size_t zrc;                   /* last ZSTD_decompressStream return: 0 = frame complete */
    int eof_in, err;
};

/* Make at least @need decompressed bytes available at obuf+opos, compacting
 * first.  Returns the bytes available (which may be less than @need at end of
 * input) or <0 on a zstd error. */
static long r_fill(struct tlt_reader *r, size_t need)
{
    if (r->olen - r->opos >= need) return (long)(r->olen - r->opos);
    memmove(r->obuf, r->obuf + r->opos, r->olen - r->opos);
    r->olen -= r->opos;
    r->opos = 0;
    while (r->olen < need) {
        if (r->in.pos == r->in.size) {
            if (r->eof_in) return (long)r->olen;
            size_t n = fread(r->ibuf, 1, r->icap, r->f);
            if (n == 0) { r->eof_in = 1; return (long)r->olen; }
            r->in = (ZSTD_inBuffer){ r->ibuf, n, 0 };
        }
        ZSTD_outBuffer out = { r->obuf + r->olen, r->ocap - r->olen, 0 };
        size_t rc = ZSTD_decompressStream(r->ds, &out, &r->in);
        if (ZSTD_isError(rc)) return -1;
        r->zrc = rc;
        r->olen += out.pos;
        if (out.pos == 0 && r->in.pos == r->in.size && r->eof_in) return (long)r->olen;
    }
    return (long)r->olen;
}

struct tlt_reader *tlt_reader_open(const char *path, struct tlt_header *h_out)
{
    struct tlt_reader *r = calloc(1, sizeof *r);
    if (!r) return NULL;
    r->f    = fopen(path, "rb");
    r->ds   = ZSTD_createDStream();
    r->icap = ZSTD_DStreamInSize();
    r->ibuf = malloc(r->icap);
    r->ocap = ZSTD_DStreamOutSize() + 4096;
    r->obuf = malloc(r->ocap);
    r->fnv  = TLT_FNV_INIT;
    r->zrc  = 1;                                  /* "frame not finished yet" */
    if (!r->f || !r->ds || !r->ibuf || !r->obuf) { tlt_reader_close(r); return NULL; }
    ZSTD_initDStream(r->ds);
    if (r_fill(r, TLT_HEADER_BYTES) < (long)TLT_HEADER_BYTES) { tlt_reader_close(r); return NULL; }
    struct tlt_header h;
    memcpy(&h, r->obuf + r->opos, sizeof h);
    r->opos += sizeof h;
    if (tlt_header_check(&h)) { tlt_reader_close(r); return NULL; }
    if (h_out) *h_out = h;
    return r;
}

int tlt_reader_next(struct tlt_reader *r, struct tlt_rec *out)
{
    if (r->err) return -1;
    long avail = r_fill(r, TLT_RECORD_BYTES);
    if (avail < 0) { r->err = 1; return -1; }
    if (avail == 0) {
        /* No bytes left.  Clean only if the zstd frame actually ended: a file
         * cut on a record boundary looks identical here otherwise, and the
         * caller would read a short trace as a complete one. */
        if (r->zrc != 0) { r->err = 1; return -3; }
        return 0;
    }
    if (avail < (long)TLT_RECORD_BYTES) { r->err = 1; return -2; }      /* truncated mid-record */
    memcpy(out, r->obuf + r->opos, TLT_RECORD_BYTES);
    r->opos += TLT_RECORD_BYTES;
    r->records++;
    r->fnv = tlt_fnv1a64(r->fnv, out, TLT_RECORD_BYTES);
    return 1;
}

uint64_t tlt_reader_records(const struct tlt_reader *r) { return r->records; }
uint64_t tlt_reader_fnv(const struct tlt_reader *r) { return r->fnv; }

void tlt_reader_close(struct tlt_reader *r)
{
    if (!r) return;
    if (r->f) fclose(r->f);
    if (r->ds) ZSTD_freeDStream(r->ds);
    free(r->ibuf); free(r->obuf); free(r);
}
