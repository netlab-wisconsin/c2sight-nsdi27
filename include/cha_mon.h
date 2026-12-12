/**
 * File: include/cha_mon.h
 * Author: Peichen Guo
 *
 * COMPATIBILITY SHIM -- NOT THE REAL HEADER.
 *
 * The periodic CHA uncore sampler moved to L0 and is now
 * include/platform/plat_pmon_sampler.h, with a plat_cha_sampler_* API. It was
 * never broken code -- only mis-filed -- so it was promoted rather than
 * retired, and it picked up the 48-bit counter mask on the way.
 *
 * This forwarder exists for exactly one caller: src/bandwidth/, which a
 * separate workstream owns and which must not be edited from here (its files
 * carry uncommitted work). Every other caller uses the real names.
 *
 * DELETE THIS FILE when the bandwidth harness migrates (plan Task 4.7):
 *
 *     grep -rn '"cha_mon.h"\|cha_mon_' src/ include/ tests/
 *
 * Do not add new includers.
 */
#ifndef __SHIM_CHA_MON_H__
#define __SHIM_CHA_MON_H__

#include "platform/plat_pmon_sampler.h"

#define CHA_MON_MAX_EVENTS  PLAT_CHA_SAMPLER_MAX_EVENTS
#define CHA_MON_MAX_SOCKETS PLAT_CHA_SAMPLER_MAX_SOCKETS

typedef plat_cha_sampler_t     cha_mon_t;
typedef plat_cha_sampler_cfg_t cha_mon_cfg_t;
typedef plat_cha_sampler_evt_t cha_mon_evt_t;

static inline cha_mon_t *cha_mon_start(const cha_mon_cfg_t *c)
{ return plat_cha_sampler_start(c); }
static inline cha_mon_t *cha_mon_start_ex(const cha_mon_cfg_t *c,
                                          const cha_mon_evt_t *e, int n)
{ return plat_cha_sampler_start_ex(c, e, n); }
static inline int cha_mon_stop(cha_mon_t *m)
{ return plat_cha_sampler_stop(m); }
static inline int cha_mon_num_sockets(const cha_mon_t *m)
{ return plat_cha_sampler_nsockets(m); }
static inline int cha_mon_num_events(const cha_mon_t *m)
{ return plat_cha_sampler_nevents(m); }
static inline const char *cha_mon_event_name(const cha_mon_t *m, int e)
{ return plat_cha_sampler_event_name(m, e); }
static inline void cha_mon_snapshot(const cha_mon_t *m,
        uint64_t out[PLAT_CHA_SAMPLER_MAX_SOCKETS][PLAT_CHA_SAMPLER_MAX_EVENTS])
{ plat_cha_sampler_snapshot(m, out); }
static inline void cha_mon_read_now(cha_mon_t *m,
        uint64_t out[PLAT_CHA_SAMPLER_MAX_SOCKETS][PLAT_CHA_SAMPLER_MAX_EVENTS])
{ plat_cha_sampler_read_now(m, out); }

#endif /* __SHIM_CHA_MON_H__ */
