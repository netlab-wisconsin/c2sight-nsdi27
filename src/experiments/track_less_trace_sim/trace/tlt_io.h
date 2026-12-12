/* tlt_io.h -- streaming zstd writer and reader for a tlt v1 trace file.
 *
 * Execution sheet: doc/specs/2026-09-08-track-less-trace-plan.zh.md Task 3.
 *
 * The file is ONE zstd stream: header first, then records, nothing after.  A
 * writer therefore cannot go back and patch a record count into the header,
 * which is why the count and the FNV-1a of the record bytes come out of
 * tlt_writer_close() and are written to plugin_counts.kv instead.  The reader
 * recomputes both, and gate G-T1 compares them.
 *
 * The FNV covers the RECORD bytes only, never the header. */
#ifndef TLT_IO_H
#define TLT_IO_H

#include <stdint.h>
#include "tlt_format.h"

struct tlt_writer;
struct tlt_reader;

/* @level is the zstd compression level (3, single-threaded, for determinism). */
struct tlt_writer *tlt_writer_open(const char *path, const struct tlt_header *h, int zstd_level);
int  tlt_writer_put(struct tlt_writer *w, const struct tlt_rec *r);             /* 0 ok, <0 err */
/* Ends the frame, closes the file and FREES @w -- valid even after an earlier
 * error, and even on a writer that failed to open.  @records / @fnv may be
 * NULL.  Returns 0 only if every byte reached the file. */
int  tlt_writer_close(struct tlt_writer *w, uint64_t *records, uint64_t *fnv);

/* Returns NULL if the file cannot be opened or its header fails
 * tlt_header_check(); @h_out may be NULL. */
struct tlt_reader *tlt_reader_open(const char *path, struct tlt_header *h_out);
/* 1 = record written to @out, 0 = clean end of stream, <0 = error.  A file cut
 * short is always <0, including when the cut lands on a record boundary: the
 * zstd frame is then unfinished and the reader reports it. */
int  tlt_reader_next(struct tlt_reader *r, struct tlt_rec *out);
uint64_t tlt_reader_records(const struct tlt_reader *r);
uint64_t tlt_reader_fnv(const struct tlt_reader *r);
void tlt_reader_close(struct tlt_reader *r);

#endif /* TLT_IO_H */
