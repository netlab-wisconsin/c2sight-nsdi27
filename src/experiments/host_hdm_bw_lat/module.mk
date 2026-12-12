# src/experiments/host_hdm_bw_lat/module.mk — the host->HDM bandwidth-latency
# knee probe.  Plan: doc/specs/2026-08-14-host-hdm-bw-lat-knee-queue-plan.zh.md
#
# host_hdm_bw_lat_probe is the HDM sibling of host_bw_lat_probe: a paced
# all-core read pressure and a dependent-read latency victim, both on the
# device socket (socket 1) against the device HDM NUMA node.  It is host-plus-
# FPGA: the HDM media witness lives in the FPGA BAR2 (avmm_arb slave 0x300),
# so need_bar=1 in preflight and the device layer (avmm) is linked.
#
# Dependencies outside the four layers, all deliberate:
#   src/bandwidth/bw_alloc.c      the NUMA-bound hugepage allocator AND the
#                                 HDM PA-window proof (bw_buf_pa_within_node).
#   src/bandwidth/bw_pmon.c       bw_imc_open/read (ambient CAS sanity only),
#                                 bw_h2d_open/read (CXL.cache H2D request
#                                 channel — NOT CXL.mem data, SPR has none),
#                                 and the BW_PMON_GROUPS[BW_PMON_OCC] event
#                                 table feeding plat_cha_sampler_start_ex.
#   $(PLAT_CHA_SAMPLER_SRCS)      plat_pmon_sampler.c — NOT in PLAT_FULL_SRCS;
#                                 the read_now / long-interval window pattern.
#   src/device/avmm.c             BAR2 MMIO (the HDM monitor's frame).
#   src/device/clst_monitor_host.c  clst_global_* run control that gates the
#                                 HDM frame — self-contained, does NOT pull
#                                 traffic_generator (clst_mon.c would).
#   src/device/hdm_discover.c     hdm_discover() for --target-node auto.
#
# $(sort) inside make_prog deduplicates, so naming a file that a bundle
# already carries is safe.

HHD_D := src/experiments/host_hdm_bw_lat

PROG_host_hdm_bw_lat_probe_SRCS := $(HHD_D)/host_hdm_bw_lat_probe.c \
    $(PLAT_FULL_SRCS) \
    src/bandwidth/bw_alloc.c $(COMPAT_BW_PMON_SRCS) \
    $(PLAT_CHA_SAMPLER_SRCS) \
    src/device/avmm.c src/device/clst_monitor_host.c \
    src/device/hdm_discover.c
PROG_host_hdm_bw_lat_probe_LIBS := -lnuma -lm
$(eval $(call make_prog,host_hdm_bw_lat_probe))
TESTS += host_hdm_bw_lat_probe
