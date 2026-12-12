/* include/bandwidth/bw_hint.h — which device hints leave a line in the DCOH.
 *
 * Spec: doc/specs/2026-09-02-wr-saturation-ds.zh.md §10 危险动作 1.
 * nc / nc_push allocate nothing.  A shared / owned READ fills the DCOH host
 * cache in S / E-M; an owned WRITE (RdOwnNoData) leaves the line Modified
 * there.  Anything that allocates must be flushed out of the DCOH before the
 * window is freed, or a recycled page carries a device-held copy.
 */
#pragma once
#include "device/traffic_generator.h"

static inline int bw_hint_allocates(int is_write, unsigned hint4)
{
    if (is_write)
        return hint4 == TGEN_HINT_WR_OWNED;
    return hint4 == TGEN_HINT_RD_SHARED || hint4 == TGEN_HINT_RD_OWNED;
}
