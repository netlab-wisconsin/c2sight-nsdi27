/**
 * File: include/traffic_generator.h
 * Author: Peichen Guo
 *
 * COMPATIBILITY SHIM -- NOT THE REAL HEADER.
 *
 * The real one is include/device/traffic_generator.h. This forwarder exists for exactly
 * one caller: src/bandwidth/, which a separate workstream owns and which must
 * not be edited from here (its files carry uncommitted work). Every other
 * caller in the tree already includes "device/traffic_generator.h" directly.
 *
 * DELETE THIS FILE when the bandwidth harness migrates to
 * src/experiments/bandwidth/ (plan Task 4.7). The check is one grep:
 *
 *     grep -rn '"traffic_generator.h"' src/ include/ tests/
 *
 * If that prints nothing, this file is dead. Do not add new includers.
 */
#ifndef __SHIM_TRAFFIC_GENERATOR_H__
#define __SHIM_TRAFFIC_GENERATOR_H__
#include "device/traffic_generator.h"
#endif
