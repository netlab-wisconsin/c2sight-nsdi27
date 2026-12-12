# src/experiments/sf_cliff_two_sided/module.mk — the reciprocal of sf_cliff.
#
# host_ws_knee_probe measures the host-SF pressure axis the other way round:
# the HOST working set per physical core is the ladder, and the DEVICE's
# 256 KiB RdShared hit-loop is the victim.  Plan:
#   doc/opened_issues/sf_cliff_two_sided/host_ws_knee_device_hit_loop_plan.zh.md
#
# The ladder is per PHYSICAL core (both SMT siblings share one prefix via
# even/odd 64 B line phases), 1 MiB -> 4 MiB in 256 KiB steps, so the 2 MiB
# L2 boundary and the host SF pressure both sit on the x axis.
#
# Dependencies outside the four layers, all deliberate:
#   src/bandwidth/bw_alloc.c  the PA-contiguous hugepage allocator AND the
#                             node-PA-window proof.  The device victim must be
#                             provably OUTSIDE the HDM window (target_hdm=0)
#                             and the host/device buffers provably disjoint.
#   src/bandwidth/bw_host.c   bw_setup_state("cold") — the cell-start purge
#                             (tgen_ext_flush_host + CLFLUSH).
#   src/bandwidth/bw_tgen.c   bw_dev_stream — the device hit-loop engine with
#                             BSTAT arming/identity checks inside.
#   src/bandwidth/bw_pmon.c   bw_h2d_open/read — the CXL.cache H2D request
#                             channel counters, the only device-side witness
#                             that survives a host antagonist (MEMORY.md trap 16).
#   src/bandwidth/bw_stats.c  the trace-pairing helpers bw_tgen.c's trace
#                             window links against.
#   src/device/clst_monitor_host.c  clst_global_{reset,start,stop}, which the
#                             same trace window needs.
#   $(COMPAT_FREQPIN_SRCS)    bw_host.c's bw_pin_and_ramp still calls the
#                             compat freqpin layer (src/bandwidth is not yet
#                             migrated; see src/compat/README.md).
#
# $(sort) inside make_prog deduplicates, so naming a file that a bundle
# already carries (avmm.c, plat_ops.c, ...) is safe.

SF2_D := src/experiments/sf_cliff_two_sided

# src/platform/plat_pace.c: the L0 issue-paced bucket that holds the
# antagonist at a fixed offered rate (schema 2, spec
# doc/specs/2026-09-11-fixed-rate-ws-rerun-ds.zh.md §3.1).  It is not in
# $(PLAT_FULL_SRCS), so it is named here, as dram_rw_bwlat does.
PROG_host_ws_knee_probe_SRCS := $(SF2_D)/host_ws_knee_probe.c \
    $(PLAT_FULL_SRCS) $(DEV_TGEN_SRCS) $(DEV_HDM_SRCS) \
    src/platform/plat_pace.c \
    src/bandwidth/bw_alloc.c $(COMPAT_BW_PMON_SRCS) \
    src/bandwidth/bw_host.c src/bandwidth/bw_tgen.c \
    src/bandwidth/bw_stats.c src/device/clst_monitor_host.c \
    $(COMPAT_FREQPIN_SRCS)
PROG_host_ws_knee_probe_LIBS := -lnuma -lm
$(eval $(call make_prog,host_ws_knee_probe))
TESTS += host_ws_knee_probe

PROG_sf_knee_lifetime_clst_probe_SRCS := $(SF2_D)/sf_knee_lifetime_clst_probe.c \
    $(SF2_D)/sfl_walk.c \
    $(PLAT_FULL_SRCS) $(DEV_TGEN_SRCS) $(DEV_CLST_SRCS) $(DEV_HDM_SRCS) \
    src/bandwidth/bw_alloc.c $(COMPAT_BW_PMON_SRCS) \
    src/bandwidth/bw_host.c src/bandwidth/bw_tgen.c \
    src/bandwidth/bw_stats.c \
    $(COMPAT_FREQPIN_SRCS)
PROG_sf_knee_lifetime_clst_probe_LIBS := -lnuma -lm
$(eval $(call make_prog,sf_knee_lifetime_clst_probe))
TESTS += sf_knee_lifetime_clst_probe
