# src/experiments/device_cha_set_walker/module.mk -- the TGEN walker's M3 witness.
# Design: doc/specs/2026-08-22-device-cha-set-walker-ds.zh.md; execution sheet for
# this minimal form: doc/specs/2026-08-23-ldir-sf-busy-device-rows-plan.zh.md Task 3.
#
#   $(PLAT_WALK_SRCS)          the GF(2) solver + golden model (+ plat_addr_map)
#   $(COHERENCE_SIEVE_SRCS)    cha_sieve_hammer, the per-line CHA witness (G0, G_solve)
#   src/bandwidth/bw_alloc.c   the 1 GiB window + the HDM-range proof
#   platform/plat_pmon_imc.c   the per-box iMC reader. It is NOT in PLAT_FULL_SRCS.
#                              Added 2026-09-02 for E5-p0's G_WR gate: a walked
#                              WOWrInvF task has to be shown to reach memory, and
#                              CAS_COUNT.WR over the node's boxes is that witness.
#                              ONE handle, two events on four counters -- never the
#                              multiplexing shape audited in
#                              doc/opened_issues/host_bw_lat/imc_mux_audit.md.
WP_D := src/experiments/device_cha_set_walker

PROG_walker_probe_SRCS := $(WP_D)/walker_probe.c \
    $(PLAT_FULL_SRCS) $(PLAT_WALK_SRCS) $(COHERENCE_SIEVE_SRCS) \
    $(DEV_TGEN_SRCS) $(DEV_HDM_SRCS) \
    src/platform/plat_pmon_imc.c \
    src/bandwidth/bw_alloc.c
PROG_walker_probe_LIBS := -lnuma -lm
$(eval $(call make_prog,walker_probe))
TESTS += walker_probe
