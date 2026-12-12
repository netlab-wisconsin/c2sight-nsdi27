# src/re/module.mk — the SPR uncore re-verification probes.
#
# One directory for the paper-background re-tests
# (doc/writing/appendix/bg_spr_coherence/re_tests/PLAN.md): re-verify the LLC ways,
# the local-SF apparent size, whether the local SF and the LLC tag directory
# share capacity, the Remote-SF capacity/location/lazy-maintenance facts, and
# whether the Remote SF shares structure with the local SF / LLC / HitMe.
#
# All four are HOST-ONLY: no BAR, no traffic generator, no target_hdm bit.
# Every probe uses exp_init/exp_finish (include/exp.h) and supports
# --out-dir / --dry-run, so `make check` can smoke its argument handling
# with no root and no FPGA. See src/re/README.md.

PROG_re_cache_geom_probe_SRCS := src/re/re_cache_geom_probe.c $(PLAT_FULL_SRCS)
PROG_re_cache_geom_probe_LIBS := -lnuma
$(eval $(call make_prog,re_cache_geom_probe))
TESTS += re_cache_geom_probe

# Migrated from src/experiments/remote_sf/dcoh_dir_probe.c — same core
# behaviour (--capacity/--step0/--optime/--snoop-cha), new name, exp_*
# wrapper, CSV output. See PLAN.md section 7.
PROG_re_rsf_probe_SRCS := src/re/re_rsf_probe.c $(PLAT_FULL_SRCS) $(DEV_HDM_SRCS) $(COHERENCE_CPOOL_SRCS)
# -lm: the --ways-stability runs test needs sqrt() for the Z score.
PROG_re_rsf_probe_LIBS := -lnuma -lm
$(eval $(call make_prog,re_rsf_probe))
TESTS += re_rsf_probe

# Migrated from src/experiments/remote_sf/sf_rsf_share_probe.c — do the
# Remote SF and the local SF share one visible capacity pool? PLAN.md §8.
PROG_re_rsf_share_probe_SRCS := src/re/re_rsf_share_probe.c $(PLAT_FULL_SRCS) $(DEV_HDM_SRCS)
PROG_re_rsf_share_probe_LIBS := -lnuma
$(eval $(call make_prog,re_rsf_share_probe))
TESTS += re_rsf_share_probe

# Does the Remote SF share a visible capacity pool with the LLC (cldemote
# victims) or with the HitMe cache (warm_e_fwd entries)? PLAN.md §9.
PROG_re_rsf_xstruct_probe_SRCS := src/re/re_rsf_xstruct_probe.c $(PLAT_FULL_SRCS) $(DEV_HDM_SRCS)
PROG_re_rsf_xstruct_probe_LIBS := -lnuma
$(eval $(call make_prog,re_rsf_xstruct_probe))
TESTS += re_rsf_xstruct_probe

# SF_SIZE_SHARED_POOL_PLAN.md: socket-wide AGGREGATE local-SF capacity
# (e-only / llc-only ladders) and the SF/LLC shared-pool matrix, with the
# clflush / remote / half-helper controls. Host-only. See src/re/README.md.
PROG_re_local_sf_capacity_SRCS := src/re/re_local_sf_capacity.c $(PLAT_FULL_SRCS)
PROG_re_local_sf_capacity_LIBS := -lnuma
$(eval $(call make_prog,re_local_sf_capacity))
TESTS += re_local_sf_capacity

# specs/local_sf_silent_evict_readout.md: the local-SF clean silent-eviction
# readout — uT/hT/sT/cL entry-lifecycle gate (owner + probe core on one SNC
# cluster, PMON window over the probe reads only) plus the owner-reread
# calibration gate. Host-only. See src/re/README.md.
PROG_re_local_sf_silent_evict_SRCS := src/re/re_local_sf_silent_evict.c $(PLAT_FULL_SRCS)
PROG_re_local_sf_silent_evict_LIBS := -lnuma
$(eval $(call make_prog,re_local_sf_silent_evict))
TESTS += re_local_sf_silent_evict

# specs/sf_set_index_nail.md: nail this die's address decomposition — measure
# PA->CHA over one 1 GiB window (single-bit flip scan + XOR composition test)
# and pin the SF set index by congruent-group eviction with the same-slice /
# same-set controls. Produces addr_map.txt, the cha_of()/set_of() pair the
# Section 19 way ramp consumes. Host-only. See src/re/README.md.
PROG_re_addr_map_probe_SRCS := src/re/re_addr_map_probe.c src/re/am_tier.c \
                               src/re/am_xstruct.c \
                               src/platform/plat_addr_map.c $(PLAT_FULL_SRCS)
PROG_re_addr_map_probe_LIBS := -lnuma -lpthread
$(eval $(call make_prog,re_addr_map_probe))
TESTS += re_addr_map_probe
