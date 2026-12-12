# src/experiments/host_directory/module.mk — the host's own coherence
# bookkeeping: the in-memory directory and the HitMe cache in front of it.
#
# See README.md; the settled results live in doc/opened_issues/event_latency.md
# and the events_verify docs.

HDIR_D := src/experiments/host_directory

PROG_hitme_dir_probe_SRCS := $(HDIR_D)/hitme_dir_probe.c \
    $(PLAT_CORE_SRCS) $(PLAT_STATS_SRCS) src/platform/plat_cpu.c \
    src/platform/plat_pmon_cha.c $(DEV_TGEN_SRCS)
PROG_hitme_dir_probe_LIBS := -lnuma
$(eval $(call make_prog,hitme_dir_probe))
TESTS += hitme_dir_probe

# $(PLAT_FULL_SRCS) since 2026-08-16: the probe was converted to the
# exp_init/exp_finish preamble + run-artifact contract when --pmon-smoke was
# added (CLAUDE.md: convert a probe each time you touch it for another reason).
# + plat_addr_map.c since 2026-08-22: --hitme-setxways enumerates its
# candidates with plat_addr_cha_of()/plat_addr_set_of() instead of a per-line
# PMON calibration pass, and measures the delta table with
# plat_addr_cha_probe() inside its own 1 GiB window.
# + hitme_maskscan_gf2.c since 2026-08-22: --hitme-maskscan's pure half (mask
# parsing, the GF(2) span/rank arithmetic, the closure check and the verdict
# rule table) lives in its own file so tests/unit/maskscan_rank_test.c can pin
# it without root or the rig. Same binary -- no new program is declared.
# + hitme_build_steps.c since 2026-08-22: the step enum, the two arm tables
# and -- the reason it is its own file -- hb_step_twocore(), the predicate
# that says which steps the two-core builder implements. A build sequence
# naming an unimplemented step used to be dropped silently, which produces a
# flat K ladder that reads like a real negative result (ds 2026-08-22-hitme-
# remote-m-oracle section 9.1); tests/unit/hitme_steps_test.c pins the arm
# tables against that predicate with no root and no rig.
# + hitme_setcount_enum.c since 2026-08-22: --hitme-setcount's pure half (the
# two candidate enumerators, the phase-A verdict rule table, the A2 fold rule,
# the 2^(nbits + h_A + h_C) class reduction and the B2 bisection bookkeeping).
# Two of that mode's failure modes are pure logic and no hardware gate can see
# them -- a silently short fill reads as "no aliasing", which IS the headline
# result, and a wrong class exponent reads as a measurement -- so they are
# gated by tests/unit/setcount_enum_test.c instead. Same binary, no new program.
PROG_hitme_warm_cold_probe_SRCS := $(HDIR_D)/hitme_warm_cold_probe.c \
    $(HDIR_D)/hitme_maskscan_gf2.c $(HDIR_D)/hitme_build_steps.c \
    $(HDIR_D)/hitme_setcount_enum.c \
    src/platform/plat_addr_map.c $(PLAT_FULL_SRCS)
PROG_hitme_warm_cold_probe_LIBS := -lnuma
$(eval $(call make_prog,hitme_warm_cold_probe))
TESTS += hitme_warm_cold_probe

# No $(COMPAT_FREQPIN_SRCS): plat_cpu.c replaces freqpin, and its pin table is
# sized to the host instead of the old FREQPIN_MAX of 2 -- which is why this
# probe (four pinned cpus) changes numbers. See README.md.
PROG_dir_upgrade_probe_SRCS := $(HDIR_D)/dir_upgrade_probe.c \
    $(PLAT_CORE_SRCS) $(PLAT_STATS_SRCS) src/platform/plat_cpu.c \
    src/platform/plat_mem.c src/platform/plat_pmon_cha.c
PROG_dir_upgrade_probe_LIBS := -lnuma
$(eval $(call make_prog,dir_upgrade_probe))
TESTS += dir_upgrade_probe

# The socket-wide snoop-filter capacity ladder. $(PLAT_FULL_SRCS) because it
# uses the exp_init/exp_finish preamble and the run-artifact contract.
#
# $(DEV_TGEN_SRCS) + $(DEV_HDM_SRCS) since 2026-08-13: --mode hmc-pressure
# drives TGEN_MODE[3] active-set pressure from inside the same process that
# owns the host measurement (task A1 of the two-sided pressure plan). The HDM
# leaf is NOT decoration -- pressure mode refuses target_hdm, so an HDM PA
# would be driven with target_hdm=0 and wedge the DCOH MSHR past every reset,
# and hdm_discover() is how --device-node is proved host-attached by name.
# --mode host-only stays device-free: it opens no BAR and demands none.
PROG_sf_cliff_probe_SRCS := $(HDIR_D)/sf_cliff_probe.c $(PLAT_FULL_SRCS) \
    $(DEV_TGEN_SRCS) $(DEV_HDM_SRCS)
PROG_sf_cliff_probe_LIBS := -lnuma
$(eval $(call make_prog,sf_cliff_probe))
TESTS += sf_cliff_probe
