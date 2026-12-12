/**
 * File: src/coherence/instruments.c
 * Author: Peichen Guo
 * Description:
 *   Implementation of instruments.h — window mechanics over plat_pmon_cha.
 *
 *   The one piece of arithmetic this file owns is the signed WORK−IDLE
 *   subtraction. Everything counter-shaped (48-bit masking, negative-delta
 *   clamping of a single window, per-CHA layout) is plat_pmon_cha's job and
 *   is not repeated here.
 */

#include <stdlib.h>
#include <string.h>

#include "coherence/instruments.h"

struct inst {
    plat_cha_t       *cha;
    plat_cha_snap_t   a, b;          /* the current/last window's endpoints  */
    plat_cha_delta_t  last;          /* delta of the last completed window   */
    plat_cha_delta_t  idle;          /* the marked IDLE baseline             */
    int               have_last;
    int               have_idle;
};

inst_t *inst_open(const plat_cha_evt_t *evts, int nevts, int nsock)
{
    inst_t *in = calloc(1, sizeof *in);
    if (!in) return NULL;

    in->cha = plat_cha_open(nsock);
    if (!in->cha) { free(in); return NULL; }
    /* plat_cha_program returns the number of ACTIVE CHAs (positive on
     * success), -1 on bad arguments. Zero active boxes is equally useless.
     * (The write_msr EIO chatter during programming is the by-design
     * existence probe hitting absent CHA indices — not a failure.) */
    if (plat_cha_program(in->cha, evts, nevts) <= 0) {
        plat_cha_close(in->cha);
        free(in);
        return NULL;
    }
    plat_cha_shutter(in->cha, 1);            /* nothing counts until begin() */
    return in;
}

void inst_begin(inst_t *in)
{
    if (!in) return;
    plat_cha_shutter(in->cha, 0);
    plat_cha_snap(in->cha, &in->a);
}

void inst_end(inst_t *in)
{
    if (!in) return;
    plat_cha_snap(in->cha, &in->b);
    plat_cha_shutter(in->cha, 1);
    plat_cha_delta(&in->a, &in->b, &in->last);
    in->have_last = 1;
}

void inst_mark_idle(inst_t *in)
{
    if (!in || !in->have_last) return;
    in->idle = in->last;
    in->have_idle = 1;
}

int inst_net(const inst_t *in, plat_cha_delta_t *out)
{
    if (!out) return -1;
    memset(out, 0, sizeof *out);
    if (!in || !in->have_last || !in->have_idle) return -1;

    for (int s = 0; s < PLAT_CHA_SOCKETS; s++)
        for (int c = 0; c < PLAT_CHA_MAX; c++)
            for (int e = 0; e < PLAT_CHA_SLOTS; e++)
                out->d[s][c][e] = in->last.d[s][c][e] - in->idle.d[s][c][e];
    return 0;
}

void inst_last(const inst_t *in, plat_cha_delta_t *out)
{
    if (!out) return;
    if (!in || !in->have_last) { memset(out, 0, sizeof *out); return; }
    *out = in->last;
}

int inst_nactive(const inst_t *in, int sock)
{
    return in ? plat_cha_nactive(in->cha, sock) : 0;
}

int inst_close(inst_t *in)
{
    if (!in) return 0;
    plat_cha_close(in->cha);                 /* reopens the global freeze */
    free(in);
    return 0;
}
