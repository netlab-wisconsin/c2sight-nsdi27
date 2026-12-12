# src/experiments/host_line_state/module.mk — what state is the host line
# ACTUALLY in?
#
# Every corner in this project starts by constructing a coherence state, and
# the construction is what has been wrong most often (a device-built "S" that
# was really E cost a whole matrix re-run). These probes are the
# discriminators: they build a state one way and then measure something that
# only one state can produce. See README.md.

HLS_D := src/experiments/host_line_state

# host_s_evict_probe is the REFERENCE implementation of the exp_init/exp_finish
# preamble, so it links the whole L0 bundle: $(PLAT_FULL_SRCS) is stats + cli +
# cpu + mem + pmon_cha + report + preflight + exp. -lnuma is plat_mem's mbind.
PROG_host_s_evict_probe_SRCS := $(HLS_D)/host_s_evict_probe.c $(PLAT_FULL_SRCS)
PROG_host_s_evict_probe_LIBS := -lnuma
$(eval $(call make_prog,host_s_evict_probe))
TESTS += host_s_evict_probe

PROG_host_s_build_state_probe_SRCS := $(HLS_D)/host_s_build_state_probe.c \
    $(PLAT_CORE_SRCS) $(PLAT_STATS_SRCS) src/platform/plat_cpu.c \
    src/platform/plat_mem.c $(DEV_TGEN_SRCS)
PROG_host_s_build_state_probe_LIBS := -lnuma
$(eval $(call make_prog,host_s_build_state_probe))
TESTS += host_s_build_state_probe

# plat_cli.c is here for plat_cli_wait_stdin() -- the --gated FIRE handshake
# that python/sr_probe/sharer_evict_run.py drives, not for argument parsing.
PROG_host_s_sharer_evict_probe_SRCS := $(HLS_D)/host_s_sharer_evict_probe.c \
    $(PLAT_CORE_SRCS) $(PLAT_PURE_SRCS) src/platform/plat_cpu.c \
    src/platform/plat_mem.c $(DEV_TGEN_SRCS)
PROG_host_s_sharer_evict_probe_LIBS := -lnuma
$(eval $(call make_prog,host_s_sharer_evict_probe))
TESTS += host_s_sharer_evict_probe

# No plat_mem here on purpose: this probe's buffer comes from hdm_alloc() under
# --hdm and from numa_alloc_onnode() otherwise, which plat_buf_alloc cannot
# express in one call. See README.md "Known blind spots".
PROG_host_m_final_state_probe_SRCS := $(HLS_D)/host_m_final_state_probe.c \
    $(PLAT_CORE_SRCS) $(PLAT_STATS_SRCS) src/platform/plat_cpu.c \
    $(DEV_TGEN_SRCS) $(DEV_HDM_SRCS)
PROG_host_m_final_state_probe_LIBS := -lnuma
$(eval $(call make_prog,host_m_final_state_probe))
TESTS += host_m_final_state_probe

PROG_partial_write_postread_probe_SRCS := $(HLS_D)/partial_write_postread_probe.c \
    $(PLAT_FULL_SRCS) $(DEV_TGEN_SRCS) $(DEV_HDM_SRCS) src/platform/plat_pmon_imc.c
PROG_partial_write_postread_probe_LIBS := -lnuma
$(eval $(call make_prog,partial_write_postread_probe))
TESTS += partial_write_postread_probe
