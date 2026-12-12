# src/experiments/remote_sf/module.mk — the host Remote Snoop Filter.
#
# The ~18 MiB cap on how much device memory a REMOTE host socket can cache.
# Host-only: no BAR, no traffic generator, no target_hdm bit. See README.md
# and doc/opened_issues/hdm_remote_socket_cache_cap.md.
#
# Fully migrated off src/compat: pinning + P-state ramp + prefetch control come
# from plat_cpu, the CHA counters from plat_pmon_cha, the percentiles from
# plat_stats. No COMPAT_* group is referenced any more.

PROG_dcoh_dir_probe_SRCS := src/experiments/remote_sf/dcoh_dir_probe.c \
    $(DEV_HDM_SRCS) \
    src/platform/plat_ops.c \
    src/platform/plat_timer.c \
    src/platform/plat_msr.c \
    src/platform/plat_cpu.c \
    src/platform/plat_mem.c \
    src/platform/plat_pmon_cha.c \
    $(PLAT_STATS_SRCS)
PROG_dcoh_dir_probe_LIBS := -lnuma
$(eval $(call make_prog,dcoh_dir_probe))
TESTS += dcoh_dir_probe

# Do the LOCAL snoop filter and the REMOTE snoop filter share one array?
# Pressure only the Remote SF (an s0 fill of HDM) and watch a socket-1 core's
# own private-cache victims. No PMON: both verdicts are latency votes.
PROG_sf_rsf_share_probe_SRCS := src/experiments/remote_sf/sf_rsf_share_probe.c \
    $(DEV_HDM_SRCS) \
    src/platform/plat_ops.c \
    src/platform/plat_timer.c \
    src/platform/plat_msr.c \
    src/platform/plat_cpu.c \
    src/platform/plat_mem.c \
    $(PLAT_STATS_SRCS)
PROG_sf_rsf_share_probe_LIBS := -lnuma
$(eval $(call make_prog,sf_rsf_share_probe))
TESTS += sf_rsf_share_probe
