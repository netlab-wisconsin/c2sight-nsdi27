# src/experiments/cacheline_latency/module.mk — single-corner protocol latency.
#
# The flagship experiment: one home / start-holder / start-state / op-node / op
# corner, measured with all four instruments at once (host TSC, FPGA cycle
# count, CHA PMON, CLST trace).
# python/experiments/cacheline_latency/cacheline_state_lat_sweep.py sweeps it.
#
# Split out of a single 1923-line file. csl_internal.h carries the shared types
# and the cross-file declarations; it is private to this directory.

CSL_D := src/experiments/cacheline_latency

# $(COHERENCE_SIEVE_SRCS) supplies the ONE hammer loop + argmax/clarity gate
# (cha_sieve_hammer_loop / cha_sieve_pick) that calibrate_home_cha() and
# probe_line_cha() used to carry a copy of each. It is a superset of
# $(COHERENCE_LS_SRCS); $(sort) in make_prog deduplicates.
PROG_cacheline_state_latency_SRCS := \
    $(COHERENCE_SIEVE_SRCS) \
    $(CSL_D)/main.c \
    $(CSL_D)/host_arm.c \
    $(CSL_D)/device_arm.c \
    $(CSL_D)/pmon_figs.c \
    $(CSL_D)/report.c \
    $(COH_CELL_CLST_SRCS) \
    src/platform/plat_msr.c src/platform/plat_cpu.c
PROG_cacheline_state_latency_LIBS := -lnuma
$(eval $(call make_prog,cacheline_state_latency))
TESTS += cacheline_state_latency
