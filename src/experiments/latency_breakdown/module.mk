# src/experiments/latency_breakdown/module.mk — where a latency number goes.
#
# Decomposes an end-to-end cache-line latency into named legs (mesh route,
# home service, snoop round trip, DRAM). Primary doc:
# doc/opened_issues/event_latency.md. See README.md in this directory.

LATBRK_D := src/experiments/latency_breakdown

PROG_latency_refs_SRCS := $(LATBRK_D)/latency_refs.c \
    $(PLAT_CORE_SRCS) src/platform/plat_cpu.c $(PLAT_STATS_SRCS) \
    $(DEV_HDM_SRCS)
PROG_latency_refs_LIBS := -lnuma
$(eval $(call make_prog,latency_refs))
TESTS += latency_refs

PROG_tor_residency_probe_SRCS := $(LATBRK_D)/tor_residency_probe.c \
    $(PLAT_CORE_SRCS) src/platform/plat_cpu.c $(PLAT_STATS_SRCS)
PROG_tor_residency_probe_LIBS := -lnuma
$(eval $(call make_prog,tor_residency_probe))
TESTS += tor_residency_probe

PROG_cha_mesh_probe_SRCS := $(LATBRK_D)/cha_mesh_probe.c \
    $(PLAT_CORE_SRCS) src/platform/plat_cpu.c $(PLAT_STATS_SRCS) \
    src/platform/plat_pmon_cha.c $(DEV_TGEN_SRCS)
PROG_cha_mesh_probe_LIBS := -lnuma
$(eval $(call make_prog,cha_mesh_probe))
TESTS += cha_mesh_probe

PROG_holder_dist_probe_SRCS := $(LATBRK_D)/holder_dist_probe.c \
    $(PLAT_CORE_SRCS) src/platform/plat_cpu.c $(PLAT_STATS_SRCS) \
    src/platform/plat_pmon_cha.c
PROG_holder_dist_probe_LIBS := -lnuma
$(eval $(call make_prog,holder_dist_probe))
TESTS += holder_dist_probe

# Two load generators: no instruments, they only make the machine busy while
# something else measures. They still take plat_cpu (+ the L0 core it needs)
# for the ONE affinity call, so that the CPU_SETSIZE range check and the
# pin/ramp policy live in one place rather than in a local cpu_set_t block.
PROG_s1_mem_pressure_SRCS := $(LATBRK_D)/s1_mem_pressure.c \
    $(PLAT_CORE_SRCS) src/platform/plat_cpu.c
PROG_s1_mem_pressure_LIBS := -lnuma
$(eval $(call make_prog,s1_mem_pressure))
TESTS += s1_mem_pressure

PROG_imc_cas_workload_SRCS := $(LATBRK_D)/imc_cas_workload.c \
    $(PLAT_CORE_SRCS) src/platform/plat_cpu.c
PROG_imc_cas_workload_LIBS := -lnuma
$(eval $(call make_prog,imc_cas_workload))
TESTS += imc_cas_workload

PROG_imc_cas_corner_SRCS := $(LATBRK_D)/imc_cas_corner.c \
    $(PLAT_CORE_SRCS) src/platform/plat_cpu.c $(DEV_TGEN_SRCS) $(DEV_HDM_SRCS)
PROG_imc_cas_corner_LIBS := -lnuma
$(eval $(call make_prog,imc_cas_corner))
TESTS += imc_cas_corner
