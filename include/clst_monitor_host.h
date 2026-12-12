/**
 * File: include/clst_monitor_host.h
 * Author: Peichen Guo
 *
 * COMPATIBILITY SHIM -- NOT THE REAL HEADER.
 *
 * The real one is include/device/clst_monitor_host.h. This forwarder exists for exactly
 * one caller: src/bandwidth/, which a separate workstream owns and which must
 * not be edited from here (its files carry uncommitted work). Every other
 * caller in the tree already includes "device/clst_monitor_host.h" directly.
 *
 * DELETE THIS FILE when the bandwidth harness migrates to
 * src/experiments/bandwidth/ (plan Task 4.7). The check is one grep:
 *
 *     grep -rn '"clst_monitor_host.h"' src/ include/ tests/
 *
 * If that prints nothing, this file is dead. Do not add new includers.
 */
#ifndef __SHIM_CLST_MONITOR_HOST_H__
#define __SHIM_CLST_MONITOR_HOST_H__
#include "device/clst_monitor_host.h"
#endif
