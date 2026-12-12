# src/experiments/rsf_ws_bwlat/module.mk
#
# RSF working-set bw-lat: a host socket runs a steady-state read/write loop over
# a fixed working set, and the sweep asks whether `s0_hdm` -- the remote socket
# caching device memory -- is the ONLY one of four paths whose latency,
# achieved bandwidth and back-invalidation consequence change as the working set
# crosses the old Remote-SF knee band.
#
# Design spec:    doc/specs/2026-08-28-rsf-ws-bwlat-ds.zh.md
# Execution plan: doc/specs/2026-08-28-rsf-ws-bwlat-plan.zh.md
#
# The program declaration lands here in plan Task 6.

# Why each non-layer dependency is on the line:
#   rswb_plan.c    the vocabulary, the three ladders, the shard/permutation/
#                  pacing arithmetic, the gates and the frozen CSV. PURE, and
#                  tests/unit/rswb_plan_test.c links it alone.
#   rswb_worker.c  the pinned steady-state pool: the affine permutation walk,
#                  the per-worker fixed-point issue pacer, the serialized
#                  sampler and the ballast loop the matched IDLE window needs.
#   rswb_pmon.c    this experiment's CHA event tables ONLY. The program/snap/
#                  delta machinery is plat_pmon_cha's and is never copied.
#   rsf_reset.c    (L2) the saturated-reset protocol, extracted from
#                  src/re/re_rsf_probe.c. The RSF is lazy-maintained, so a
#                  reproducible full-of-stale background is the only "reset"
#                  there is, and every cell must start from the same one.
#   PLAT_PERF_SRCS the sample worker's MEM_LOAD_RETIRED level mix (ds 5.3),
#                  recorded at the anchors under --core-witness.
#   DEV_HDM_SRCS   hdm_discover(), for the HDM NUMA node the two HDM paths
#                  allocate on. Needs -lnuma. This experiment drives NO device
#                  register: it never opens the BAR and never sets target_hdm.
RSWB_D := src/experiments/rsf_ws_bwlat
PROG_rsf_ws_bwlat_probe_SRCS := \
    $(RSWB_D)/rsf_ws_bwlat_probe.c \
    $(RSWB_D)/rswb_plan.c \
    $(RSWB_D)/rswb_worker.c \
    $(RSWB_D)/rswb_pmon.c \
    $(COHERENCE_RSFRESET_SRCS) \
    $(PLAT_FULL_SRCS) $(PLAT_PERF_SRCS) $(DEV_HDM_SRCS)
PROG_rsf_ws_bwlat_probe_LIBS := -lnuma -lm
$(eval $(call make_prog,rsf_ws_bwlat_probe))
TESTS += rsf_ws_bwlat_probe
