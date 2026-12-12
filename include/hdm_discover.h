/**
 * File: include/hdm_discover.h
 * Author: Peichen Guo
 *
 * COMPATIBILITY SHIM -- NOT THE REAL HEADER.
 *
 * The real one is include/device/hdm_discover.h. This forwarder exists for exactly
 * one caller: src/bandwidth/, which a separate workstream owns and which must
 * not be edited from here (its files carry uncommitted work). Every other
 * caller in the tree already includes "device/hdm_discover.h" directly.
 *
 * DELETE THIS FILE when the bandwidth harness migrates to
 * src/experiments/bandwidth/ (plan Task 4.7). The check is one grep:
 *
 *     grep -rn '"hdm_discover.h"' src/ include/ tests/
 *
 * If that prints nothing, this file is dead. Do not add new includers.
 */
#ifndef __SHIM_HDM_DISCOVER_H__
#define __SHIM_HDM_DISCOVER_H__
#include "device/hdm_discover.h"
#endif
