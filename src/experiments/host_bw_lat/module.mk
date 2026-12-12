# src/experiments/host_bw_lat/module.mk — the host DRAM bandwidth-latency knee
# probe.  Plan: doc/specs/2026-08-14-host-bw-lat-knee-queue-plan.zh.md
#
# host_bw_lat_probe answers the plan's question with two actors on the device
# socket (socket 1): a paced all-core read pressure and a dependent-read
# latency victim, host-only (no FPGA, need_bar=0).
#
# Dependencies outside the four layers, all deliberate:
#   src/bandwidth/bw_alloc.c  the NUMA-bound hugepage allocator AND the PA
#                             disjointness proof (pressure vs victim ring).
#   src/bandwidth/bw_pmon.c   bw_imc_open/read (the iMC CAS witness) and the
#                             BW_PMON_GROUPS[BW_PMON_OCC] event table, which
#                             feeds plat_cha_sampler_start_ex directly.
#   $(PLAT_CHA_SAMPLER_SRCS)  plat_pmon_sampler.c — NOT in PLAT_FULL_SRCS;
#                             the read_now / long-interval window pattern.
#   home_interference/hi_*.c  the third-party interferer pool behind
#                             --interf-group, linked rather than reimplemented
#                             (the same pool device_bw_lat_probe uses).  The
#                             path1 `ring_*` groups reuse the inwin machinery
#                             with the victim cursor pinned at 0, which turns
#                             its sliding window into a uniform draw over the
#                             victim's whole resident ring — see the probe
#                             README.
#
# $(sort) inside make_prog deduplicates, so naming a file that a bundle
# already carries (plat_ops.c, ...) is safe.

HBL_D := src/experiments/host_bw_lat

#   $(PLAT_WALK_SRCS)         plat_walk.c + plat_addr_map.c: the (CHA -> coset
#                             of one 1 GiB window) solver the THREAD LADDER's
#                             probe walks (ds 2026-09-03 host-selfload-threads
#                             section 8).  plat_pmon_cha.c inside it is already
#                             in PLAT_FULL_SRCS; $(sort) dedupes.
#   $(COHERENCE_SIEVE_SRCS)   cha_sieve.c: the per-line CHA witness.  The
#                             solver is the one part of the family that can be
#                             wrong SILENTLY, so the model's answer is not
#                             evidence and this is -- gate G-cha 1 hammers 64
#                             sampled members before the sweep starts.

PROG_host_bw_lat_probe_SRCS := $(HBL_D)/host_bw_lat_probe.c \
    $(PLAT_FULL_SRCS) \
    src/bandwidth/bw_alloc.c $(COMPAT_BW_PMON_SRCS) \
    $(PLAT_CHA_SAMPLER_SRCS) \
    $(PLAT_WALK_SRCS) $(COHERENCE_SIEVE_SRCS) \
    src/experiments/home_interference/hi_interf.c \
    src/experiments/home_interference/hi_window.c \
    src/experiments/home_interference/hi_chain.c \
    src/experiments/home_interference/hi_plan.c
PROG_host_bw_lat_probe_LIBS := -lnuma -lm
$(eval $(call make_prog,host_bw_lat_probe))
TESTS += host_bw_lat_probe
