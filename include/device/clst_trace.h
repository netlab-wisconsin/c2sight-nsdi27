/**
 * File: include/device/clst_trace.h
 * Author: Peichen Guo
 * Email: pguo36@wisc.edu
 * Date: 2026-06-26
 * Description:
 *   One unified host event record for the unified event trace. The CLST, HDM
 *   and TGEN frame pollers each decode their frame into a trace_evt_t and push
 *   it to a single shared buffer; on stop the buffer is sorted once by
 *   (timestamp, source, seq) and dumped as one merged, time-ordered trace per
 *   cell. Because the traffic generator issues device ops serially, the merged
 *   trace reads as the causal chain
 *     TGEN issue -> CLST state change(s) -> HDM DRAM access -> TGEN complete.
 *
 *   Spec: doc/specs/done/2026-06-26-unified-event-trace-host.md
 */
#ifndef __CLST_TRACE_H__
#define __CLST_TRACE_H__

#include <stdint.h>

typedef enum { TRC_CLST = 0, TRC_HDM = 1, TRC_TGEN = 2 } trc_src_t;

typedef struct {
    uint64_t  ts;      /* 48-bit shared timestamp (0.4 GHz -> ns = ts / 0.4)    */
    trc_src_t source;  /* TRC_CLST / TRC_HDM / TRC_TGEN                          */
    uint8_t   sub;     /* CLST: ch d0/d1/h0/h1; HDM: AR/R/AW/B; TGEN: issue/done */
    uint8_t   dir;     /* read/write where meaningful                           */
    uint64_t  addr;    /* line addr — space differs per source (sanity/filter)  */
    uint16_t  op_id;   /* TGEN/HDM id (req<->rsp match / tiebreak)              */
    uint32_t  aux;     /* CLST:{orig,final,src}; HDM:{resp,wpartial}; TGEN:{hint,target,bypass,resp} */
    uint32_t  seq;     /* per-source ring seq (final tiebreak)                  */
} trace_evt_t;

/* qsort comparator: order by timestamp, then source (issue < state < dram on
 * an exact tie), then per-source ring seq. Comparisons (not subtraction) so
 * 64-bit ts and 32-bit seq never overflow an int. */
static inline int trace_evt_cmp(const void *pa, const void *pb)
{
    const trace_evt_t *a = pa, *b = pb;
    if (a->ts     != b->ts)     return a->ts     < b->ts     ? -1 : 1;
    if (a->source != b->source) return a->source < b->source ? -1 : 1;
    if (a->seq    != b->seq)    return a->seq    < b->seq    ? -1 : 1;
    return 0;
}

#endif /* __CLST_TRACE_H__ */
