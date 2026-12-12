# src/experiments/device_admission/module.mk -- the device_admission runner.
# Specs: doc/specs/2026-09-08-device-outstanding-window-ds.zh.md
#        doc/specs/2026-09-08-device-allocation-replacement-ds.zh.md
# Plan:  doc/specs/2026-09-08-device-admission-plan.zh.md
#
# One L3 program, two experiments (--experiment window|replacement). It calls
# no other L3.
#
# Dependencies outside the four layers, and why each one:
#   src/bandwidth/bw_alloc.c    the NUMA-bound 1 GiB hugepage AND
#                               bw_buf_pa_outside_node(), the proof that the
#                               window is host-attached and not HDM.
#   src/bandwidth/bw_pmon.c     bw_imc_open/read -- the CAS-per-op witness that
#                               decides R_SOURCE (dram vs mixed). Comes as
#                               $(COMPAT_BW_PMON_SRCS) because the socket-level
#                               readers are wrappers over plat_pmon_imc.
#   $(COHERENCE_INST_SRCS)      the L2 WORK-IDLE CHA window (instruments.c).
#   $(PLAT_WALK_SRCS)           plat_walk_addr/acc, the golden address model
#                               the walker readback is checked against.

DA_D := src/experiments/device_admission

PROG_device_admission_probe_SRCS := \
    $(DA_D)/device_admission_probe.c $(DA_D)/da_addr.c $(DA_D)/da_metrics.c \
    $(PLAT_FULL_SRCS) $(PLAT_WALK_SRCS) $(COHERENCE_INST_SRCS) \
    $(DEV_TGEN_SRCS) $(DEV_HDM_SRCS) \
    src/bandwidth/bw_alloc.c $(COMPAT_BW_PMON_SRCS)
PROG_device_admission_probe_LIBS := -lnuma -lm
$(eval $(call make_prog,device_admission_probe))
TESTS += device_admission_probe
