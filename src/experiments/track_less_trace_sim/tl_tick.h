/* tl_tick.h — ns/cycle -> tick arithmetic and the ds s2.1 issue schedule.
 * Time is INTEGER ticks everywhere; double appears only in the conversions
 * here and in the final report. */
#ifndef TL_TICK_H
#define TL_TICK_H
#include "tl_types.h"
typedef enum { TL_ROUND_NEAREST = 0, TL_ROUND_UP = 1, TL_ROUND_DOWN = 2 } tl_round_t;
extern const char *const tl_round_name[3];   /* "nearest","up","down" -> manifest */

tl_tick_t tl_ns_to_ticks(double ns, tl_round_t how);
double    tl_ticks_to_ns(tl_tick_t t);
/* @cycles of a clock at @src_hz -> physical ns -> ticks. Used for sources whose
 * unit is "uncore cycles" under a DIFFERENT clock label (ds s3.9, D5). */
tl_tick_t tl_cycles_to_ticks(double cycles, uint64_t src_hz, tl_round_t how);
tl_tick_t tl_ceil_to_cycle(tl_tick_t t);
/* ds s2.1: t0 + floor(idx * TL_UNCORE_HZ * 1024 * rate_den / rate_num) */
tl_tick_t tl_issue_tick(tl_tick_t t0, uint64_t idx, uint64_t rate_num, uint64_t rate_den);
#endif
