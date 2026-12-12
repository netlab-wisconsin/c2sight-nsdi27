# src/experiments/home_interference/module.mk — coherence-interference probe.
# Spec: doc/specs/2026-08-18-home-interference-ds.zh.md
# Plan: doc/specs/2026-08-18-home-interference-plan.zh.md
#
# Since 2026-08-21 it also carries the GDir bw-lat rows (gdir_intraC /
# gdir_interC / gdir_hdm, doc/specs/2026-08-21-gdir-bwlat-ds.zh.md), where the
# SAME cold-read probe runs against a pressure pool on its own socket that can
# be pointed either at a disjoint region (`unrel`, the queueing curve) or at
# the probe's own extent a fixed Wa blocks ahead of it (`shared`, the
# same-address curve).  That adds hi_press.c -- the address bijection and
# coverage bitmap those rows' x axis and dose axis are built from.
#
# home_interf_probe drives an s1 gdir-access victim (a single-pass
# blocked-random chase over a multi-GiB extent) against seven shapes of s0
# coherence traffic, and reports the loaded-minus-solo latency per cell.
#
# Since 2026-08-20 it also carries the path1 v3 rows (p1_intraC / p1_interC,
# doc/specs/2026-08-20-path1-l2-forward-bwlat-ds.zh.md), where the same probe
# reads lines held M in ANOTHER core's L2.  That adds hi_pair.c -- the paired
# forwarding-bandwidth generator that supplies those rows' x axis -- and puts
# bw_pmon.c's per-core reader (bw_vcore_open_set) on the critical path, which
# the file already linked for the iMC pair.
#
# Dependencies outside the four layers, all deliberate:
#   src/bandwidth/bw_alloc.c   the NUMA-bound, PA-resolved hugepage allocator
#                              for the four arenas (ring / extent / unrel
#                              region / pressure).
#   src/bandwidth/bw_pmon.c    bw_imc_open/read (the iMC CAS pair, ds §6) and
#                              the BW_PMON_GROUPS[BW_PMON_TOR_DRD |
#                              BW_PMON_SNOOP] event tables --cha-group
#                              resolves to, feeding plat_cha_sampler_start_ex
#                              directly (plan Task 7).
#   $(PLAT_CHA_SAMPLER_SRCS)   plat_pmon_sampler.c -- NOT in PLAT_FULL_SRCS;
#                              the read_now() / long-interval bracket pattern
#                              that reads a window's own net with no settle
#                              wait (plan Task 7, same shape as
#                              host_bw_lat_probe.c and host_hdm_bw_lat_probe.c).
#   src/device/hdm_discover.c  hdm_discover() resolves the memory node for
#                              --row h_hdm.  Read-only discovery: the h_* rows
#                              never drive the FPGA, so no BAR, no avmm, and
#                              preflight has need_bar=0.  Same reason
#                              src/experiments/host_hdm_bw_lat/module.mk names
#                              this one file and not $(DEV_*) bundles.
#   $(PLAT_FULL_SRCS)          exp_init/exp_finish, plat_cpu (pin+ramp, the
#                              0x1a4 prefetch bracket), plat_stats, plat_report.
#
# Since 2026-08-22 it also carries the ldir_sf_busy rows (sfb_intraC /
# sfb_interC, doc/specs/2026-08-21-ldir-sf-busy-ds.zh.md), where the pressure
# is AIMED at the probe's own CHA instead of being spread over all 32 by the
# PA->CHA hash.  That adds three things:
#   $(HI_D)/hi_sfb.c           the vocabulary, the cell order and the gates
#   $(COHERENCE_LISTS_SRCS)    hi_lists.c -- which lines of a hugepage pool
#                              home to one CHA and land in one band of SF sets
#   $(COHERENCE_SIEVE_SRCS)    cha_sieve.c, for its HAMMER: every enumerated
#                              list is re-verified against the machine before
#                              it is used (gate G7).  The enumeration is the
#                              model's; the evidence is the hardware's.
# Both bundles drag plat_addr_map.c, the measured slice table they read.
#
# Since 2026-08-23 it also carries the ldir_sf_busy DEVICE rows (sfb_interD_* /
# sfb_interCD_*, plan doc/specs/2026-08-23-ldir-sf-busy-device-rows-plan.zh.md),
# where the probe is the CXL device walking a walker family under
# TGEN_MODE_SERIALIZE.  That adds:
#   $(HI_D)/hi_dev.c           the device actor: window, family, G12 shadow,
#                              the BSTAT poller that publishes the cursor
#   $(DEV_CLST_SRCS)           the CLST monitor, opt-in via --clst (2026-08-25).
#                              It is the ONLY instrument that can see a host ->
#                              device back-invalidation: the host-side PRQ
#                              counter sees the device's RE-FETCH, which does
#                              not happen if the device never notices it was
#                              invalidated.  ldir_sf_busy v2.1 needs exactly
#                              that distinction (ds section 14.11 item 19)
#   $(DEV_TGEN_SRCS)           the traffic generator + its walker mirror (L1)
#   $(PLAT_WALK_SRCS)          the GF(2) solver and golden model (L0)
#   $(HI_D)/hi_poke.c          the freshness witness (ds 2026-08-25-device-tracked-driver)
# The h_* / p1_* / gdir_* / ldir_* / host sfb rows still open no BAR
# (preflight need_bar is decided from --row before exp_init).
#
# $(sort) inside make_prog deduplicates, so naming a file that a bundle
# already carries is safe.

HI_D := src/experiments/home_interference

PROG_home_interf_probe_SRCS := $(HI_D)/home_interf_probe.c \
    $(HI_D)/hi_chain.c $(HI_D)/hi_window.c $(HI_D)/hi_plan.c $(HI_D)/hi_interf.c \
    $(HI_D)/hi_pair.c $(HI_D)/hi_press.c $(HI_D)/hi_cover.c $(HI_D)/hi_sfb.c \
    $(HI_D)/hi_dev.c \
    $(HI_D)/hi_poke.c \
    $(DEV_TGEN_SRCS) $(PLAT_WALK_SRCS) $(DEV_CLST_SRCS) \
    $(PLAT_FULL_SRCS) \
    $(PLAT_CHA_SAMPLER_SRCS) \
    $(COHERENCE_LISTS_SRCS) \
    $(COHERENCE_SIEVE_SRCS) \
    src/bandwidth/bw_alloc.c \
    $(COMPAT_BW_PMON_SRCS) \
    src/device/hdm_discover.c
PROG_home_interf_probe_LIBS := -lnuma -lm
$(eval $(call make_prog,home_interf_probe))
TESTS += home_interf_probe
