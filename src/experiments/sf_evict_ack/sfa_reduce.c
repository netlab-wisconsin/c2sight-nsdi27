/**
 * File: src/experiments/sf_evict_ack/sfa_reduce.c
 * Author: Peichen Guo (harness scaffolded with Claude)
 * Description:
 *   Implementation of the pure half. Contract and rationale are in
 *   sfa_reduce.h; the methodology is doc/specs/done/2026-08-21-sf-evict-ack-ds.zh.md.
 */
#include "sfa_reduce.h"

sfa_ev_t sfa_classify(long clst_fill, long clst_ins)
{
    if (clst_fill < 0 || clst_ins < 0) return SFA_EV_BAD;
    if (clst_fill == 0 && clst_ins == 0) return SFA_EV_NONE;
    if (clst_fill == 0 && clst_ins == 1) return SFA_EV_INSERT;
    if (clst_fill >= 1 && clst_ins == 0) return SFA_EV_FILL;
    return SFA_EV_BAD;
}

const char *sfa_ev_name(sfa_ev_t e)
{
    switch (e) {
    case SFA_EV_NA:     return "n/a";
    case SFA_EV_NONE:   return "none";
    case SFA_EV_FILL:   return "fill";
    case SFA_EV_INSERT: return "insert";
    default:            return "bad";
    }
}

double sfa_d_ack(double med_evicting, double med_control)
{
    return med_evicting - med_control;
}

int sfa_gate_flags(int a1, int a2, int a3, int a6, int a7)
{
    return (a1 ? SFA_A1 : 0) | (a2 ? SFA_A2 : 0) | (a3 ? SFA_A3 : 0)
         | (a6 ? SFA_A6 : 0) | (a7 ? SFA_A7 : 0);
}

int sfa_startup_flags(int m1, int m2, int m3)
{
    return (m1 ? SFA_M1 : 0) | (m2 ? SFA_M2 : 0) | (m3 ? SFA_M3 : 0);
}
