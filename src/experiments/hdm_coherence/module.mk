# src/experiments/hdm_coherence/module.mk — coherence on DEVICE-attached
# memory (HDM), where the rules differ from host-attached memory.
#
# hdm_xsocket_snoop is the repo's reference CHA-PMON methodology ("oq3"):
# 4 passes x 4 counters = 16 figures, per-CHA WORK-IDLE net, reported as
# mean[min,max]. Copy its shape, not someone else's. See README.md.

HDMC_D := src/experiments/hdm_coherence

PROG_hdm_owner_probe_SRCS := $(HDMC_D)/hdm_owner_probe.c $(COH_CELL_CLST_SRCS) \
    src/platform/plat_cpu.c src/platform/plat_msr.c
PROG_hdm_owner_probe_LIBS := -lnuma
$(eval $(call make_prog,hdm_owner_probe))
TESTS += hdm_owner_probe

PROG_hdm_owner_store_timing_SRCS := $(HDMC_D)/hdm_owner_store_timing.c $(COH_CELL_CLST_SRCS) \
    src/platform/plat_cpu.c src/platform/plat_msr.c $(PLAT_STATS_SRCS)
PROG_hdm_owner_store_timing_LIBS := -lnuma
$(eval $(call make_prog,hdm_owner_store_timing))
TESTS += hdm_owner_store_timing

PROG_hdm_xsocket_snoop_SRCS := $(HDMC_D)/hdm_xsocket_snoop.c $(COH_CELL_CLST_SRCS) \
    src/platform/plat_msr.c src/platform/plat_cpu.c src/platform/plat_pmon_cha.c
PROG_hdm_xsocket_snoop_LIBS := -lnuma
$(eval $(call make_prog,hdm_xsocket_snoop))
TESTS += hdm_xsocket_snoop

PROG_hdm_pingpong_perf_SRCS := $(HDMC_D)/hdm_pingpong_perf.c $(COH_CELL_CLST_SRCS) \
    src/platform/plat_msr.c src/platform/plat_cpu.c src/platform/plat_pmon_cha.c \
    $(PLAT_STATS_SRCS)
PROG_hdm_pingpong_perf_LIBS := -lnuma
$(eval $(call make_prog,hdm_pingpong_perf))
TESTS += hdm_pingpong_perf
