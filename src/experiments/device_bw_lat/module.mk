# src/experiments/device_bw_lat/module.mk — the device-side bandwidth-latency
# curve.  Design: doc/specs/2026-08-17-device-bw-lat-ds.zh.md
#
# One two-port batch per cell: port 0 is an open-loop rate-capped load, port 1
# is a TGEN_MODE_SERIALIZE latency victim, and the answer is read out of the
# BSTAT counter file with tgen_bstat_sample().
#
# Dependencies outside the four layers, both deliberate:
#   src/bandwidth/bw_alloc.c   the NUMA-bound hugepage allocator AND the HDM
#                              PA-window proof (bw_buf_pa_within_node) that
#                              derives target_hdm from where the buffer IS.
#   src/bandwidth/bw_tgen.c    bw_dev_stream, which bw_setup_state calls for
#                              the dcoh_warm setups.  Pulled in as bw_host.c's
#                              link dependency, not called from here.
#   $(COMPAT_FREQPIN_SRCS)     freqpin_cpu/freqpin_ramp_op_cpu, likewise:
#                              src/bandwidth/ has not been migrated off compat
#                              yet (src/bandwidth/module.mk, src/compat/README).
#                              No new code in THIS file calls it.
#   src/bandwidth/bw_host.c    bw_setup_state/bw_holder_stop behind --host-hold:
#                              the k-core host placements (host_dirty_split /
#                              host_llc_split) that put the device's working
#                              set in a NAMED host cache level, so a device
#                              read can be measured against a host-cache
#                              source instead of DRAM.
#   src/bandwidth/bw_pmon.c    bw_imc_open/read — the "did this reach DRAM or
#                              the host LLC" witness for the host-attached rows,
#                              AND the BW_PMON_GROUPS event tables that feed
#                              plat_cha_sampler_start_ex for --cha-group.
#   $(PLAT_CHA_SAMPLER_SRCS)   plat_pmon_sampler.c — NOT in PLAT_FULL_SRCS.
#                              The read_now / long-interval window pattern, so
#                              a 40-215 ms cell can be bracketed without the
#                              sampler's own syscalls landing inside it.
#   $(DEV_HDM_TRACE_SRCS)      the HDM/TGEN frame drain behind --trace-rates
#                              (hdm_drain.c + the clst_global_* run control
#                              that gates it; clst_monitor_host.c is
#                              self-contained and does NOT pull clst_mon.c).

DBL_D := src/experiments/device_bw_lat

PROG_device_bw_lat_probe_SRCS := $(DBL_D)/device_bw_lat_probe.c \
    $(PLAT_FULL_SRCS) $(PLAT_CHA_SAMPLER_SRCS) \
    src/bandwidth/bw_alloc.c $(COMPAT_BW_PMON_SRCS) \
    src/bandwidth/bw_host.c src/bandwidth/bw_tgen.c src/bandwidth/bw_stats.c \
    $(COMPAT_FREQPIN_SRCS) \
    $(DEV_TGEN_SRCS) $(DEV_HDM_SRCS) $(DEV_HDM_TRACE_SRCS) \
    src/experiments/home_interference/hi_interf.c \
    src/experiments/home_interference/hi_window.c \
    src/experiments/home_interference/hi_chain.c \
    src/experiments/home_interference/hi_plan.c
PROG_device_bw_lat_probe_LIBS := -lnuma -lm
$(eval $(call make_prog,device_bw_lat_probe))
TESTS += device_bw_lat_probe
