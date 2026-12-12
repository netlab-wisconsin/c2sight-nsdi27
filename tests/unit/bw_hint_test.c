/* tests/unit/bw_hint_test.c — NO ROOT, NO FPGA.  Pins the one table
 * bw_run's post-run host-cache flush keys on: which (dir, hint) pairs leave
 * a line in the DCOH host cache.  A wrong row here is a silent coherence
 * hazard on the next cell, not a wrong number. */
#include <assert.h>
#include <stdio.h>
#include "bandwidth/bw_hint.h"

int main(void)
{
    assert(!bw_hint_allocates(0, TGEN_HINT_RD_NC));        /* RdCurr       */
    assert( bw_hint_allocates(0, TGEN_HINT_RD_SHARED));    /* RdShared     */
    assert( bw_hint_allocates(0, TGEN_HINT_RD_OWNED));     /* RdOwn        */
    assert(!bw_hint_allocates(1, TGEN_HINT_WR_NC));        /* WOWrInvF     */
    assert( bw_hint_allocates(1, TGEN_HINT_WR_OWNED));     /* RdOwnNoData  */
    assert(!bw_hint_allocates(1, TGEN_HINT_WR_NC_PUSH));   /* ItoMWr       */
    puts("bw_hint_test: ok");
    return 0;
}
