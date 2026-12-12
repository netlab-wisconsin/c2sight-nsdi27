# src/layers.mk — the shared source bundles, one per architectural layer.
#
# Included by the root Makefile BEFORE any module.mk, so every directory can
# refer to these groups regardless of the order the wildcard happens to pick.
# That ordering guarantee is the entire reason this is a separate file: with
# the groups defined inside src/platform/module.mk, a module.mk that sorted
# earlier in the wildcard would silently expand them to nothing and link a
# program with half its objects missing.
#
# Rule for adding a group: it belongs here only if MORE THAN ONE directory
# uses it. A bundle used by a single program belongs in that program's
# PROG_<name>_SRCS.

# --- L0  platform: the host machine, no experiment semantics ---------------

# Timing + cache-line primitives + raw MSR. No libnuma.
PLAT_CORE_SRCS := \
    src/platform/plat_timer.c \
    src/platform/plat_ops.c \
    src/platform/plat_msr.c

# The summarisers plus the sample sink they feed. ONE BUNDLE, NOT TWO NAMES:
# plat_stats.c calls plat_samples_capture_*() from inside plat_dist_*, so a
# program that links plat_stats.c alone no longer links. Seventeen module.mk
# lines named plat_stats.c directly before 2026-08-20; they all say
# $(PLAT_STATS_SRCS) now. Adding a third file here fixes all of them at once.
PLAT_STATS_SRCS := \
    src/platform/plat_stats.c \
    src/platform/plat_samples.c

# Pure logic: no hardware, no libraries beyond libc, no privilege.
# plat_samples.c writes to a FILE* its caller opened, and -- for the optional
# raw dump -- mkdir()s and fopen()s under a directory its caller names. That
# is libc and nothing else, so every program already on this bundle's linker
# line keeps building unchanged.
PLAT_PURE_SRCS := \
    $(PLAT_STATS_SRCS) \
    src/platform/plat_cli.c

# Everything the three-line preamble in include/exp.h needs. Needs -lnuma.
# An experiment that says `$(PLAT_FULL_SRCS)` gets exp_init/exp_finish, the
# run-artifact contract and preflight without naming them one by one.
PLAT_FULL_SRCS := \
    $(PLAT_CORE_SRCS) \
    $(PLAT_PURE_SRCS) \
    src/platform/plat_cpu.c \
    src/platform/plat_mem.c \
    src/platform/plat_pmon_cha.c \
    src/platform/plat_report.c \
    src/platform/plat_preflight.c \
    src/platform/exp.c

# The walker's host half: the GF(2) (CHA, set) solver and the golden address
# model. plat_walk.c is pure, but plat_addr_map.c -- the measured slice table
# it consumes -- carries the PMON measurement primitive, so the bundle drags
# plat_pmon_cha/plat_cpu and the timing core the same way addr_map_hi_test's
# line does. Named here rather than in one module.mk because the L3 probe and
# tests/unit both take it.
PLAT_WALK_SRCS := \
    src/platform/plat_walk.c \
    src/platform/plat_addr_map.c \
    src/platform/plat_pmon_cha.c \
    src/platform/plat_cpu.c \
    $(PLAT_CORE_SRCS)

# The perf-counter leaf. Separate from PLAT_CORE because only the older
# coh_test-based tools use it.
PLAT_PERF_SRCS := src/platform/plat_perf.c

# --- L1  device: the FPGA / CXL interface ----------------------------------

DEV_AVMM_SRCS := src/device/avmm.c

# Traffic generator (the device-side actor). Always drags in AVMM.
DEV_TGEN_SRCS := src/device/traffic_generator.c $(DEV_AVMM_SRCS)

# CLST monitor (the device-side observer): threaded library + per-channel BAR
# register access + the algo1a helper it shares.
DEV_CLST_SRCS := \
    src/device/clst_mon.c \
    src/device/clst_monitor_host.c \
    src/device/compliance_test_algo1a.c \
    $(DEV_AVMM_SRCS)

# HDM NUMA-node discovery. Needs -lnuma.
DEV_HDM_SRCS := src/device/hdm_discover.c

# The timestamped device event frames (HDM-AXI monitor + TGEN self-report),
# drained by one thread into a filterable capture. Drags in the clst_global_*
# run control that gates them -- clst_monitor_host.c is self-contained, so
# this does NOT pull clst_mon.c and its four channels.
DEV_HDM_TRACE_SRCS := \
    src/device/hdm_drain.c \
    src/device/clst_monitor_host.c \
    $(DEV_AVMM_SRCS)

# --- L2  coherence: this project's experiment vocabulary -------------------

# The corner naming layer. Pure logic, no libraries.
COHERENCE_CORNER_SRCS := src/coherence/corner.c

# Start-state construction. Drives the traffic generator for the
# device-assisted builds and thrashes via libnuma, so it drags both in.
COHERENCE_LS_SRCS := \
    src/coherence/line_state.c \
    $(COHERENCE_CORNER_SRCS) \
    src/platform/plat_ops.c \
    src/platform/plat_timer.c \
    $(DEV_TGEN_SRCS)

# One WORK-IDLE measurement window over the CHA PMU.
COHERENCE_INST_SRCS := \
    src/coherence/instruments.c \
    src/platform/plat_pmon_cha.c \
    src/platform/plat_cpu.c \
    $(PLAT_CORE_SRCS)

# The CHA sieve: hammer a line to its CHA, the PA[16:6] candidate list, the
# oracle walk. It reads the CHA PMU (plat_pmon_cha) and reuses line_state's
# ls_settle_us for the post-op drain rather than growing a second spin, which
# is why $(COHERENCE_LS_SRCS) is here -- the sieve itself builds no line state.
COHERENCE_SIEVE_SRCS := \
    src/coherence/cha_sieve.c \
    src/platform/plat_addr_map.c \
    src/platform/plat_pmon_cha.c \
    src/platform/plat_cpu.c \
    $(PLAT_CORE_SRCS) \
    $(COHERENCE_LS_SRCS)

# The congruent-pool enumerator (ds 2026-08-22-rsf-congruent-geometry section
# 3.5): pick the lines of a buffer that share a victim's CHA slice and/or set
# index. Pure over plat_addr_map (the measured slice table) and plat_mem's
# chunk descriptors -- it dereferences neither, which is what lets tests/unit
# drive it with a synthetic map. plat_addr_map.c carries the PMON measurement
# primitive, so the bundle drags plat_pmon_cha/plat_cpu the same way
# PLAT_WALK_SRCS does. Named here because both the L3 probe and tests/unit
# take it.
# The ldir_sf_busy ADDRESS LISTS (ds 2026-08-21-ldir-sf-busy §3.1): pick out of
# ordinary hugepages every line that homes to ONE CHA slice and lands in a
# chosen band of snoop-filter sets.  L2, and PURE -- it reads chunk descriptors
# and calls plat_addr_cha_of()/plat_addr_set_of(), so it drags the address map
# and nothing else.
COHERENCE_LISTS_SRCS := \
    src/coherence/hi_lists.c \
    src/platform/plat_addr_map.c

# The RSF saturated-reset protocol (ds 2026-08-28-rsf-ws-bwlat section 3.6),
# extracted from src/re/re_rsf_probe.c. L2 START-STATE CONSTRUCTION, the same
# family as line_state.c: the Remote SF is lazy-maintained, so "clear it" does
# not exist and the only reproducible starting point is a saturated
# full-of-stale background. It calls plat_buf_alloc and plat_cpu_pin and
# nothing else, both of which every caller already links via PLAT_FULL_SRCS --
# hence a one-file bundle rather than a composed one.
COHERENCE_RSFRESET_SRCS := src/coherence/rsf_reset.c

COHERENCE_CPOOL_SRCS := \
    src/coherence/congruent_pool.c \
    src/platform/plat_addr_map.c \
    src/platform/plat_mem.c \
    src/platform/plat_pmon_cha.c \
    src/platform/plat_cpu.c \
    $(PLAT_CORE_SRCS)

# The helper-core hold pool: N pinned cores keep a congruent group resident so
# one other core can be the only inserter. It needs plat_ops (the timed load),
# plat_cpu (pin + ramp + prefetch) and plat_timer; -pthread is in the common
# CFLAGS. Bundled separately from the sieve because a caller can want the pool
# without the CHA hammer (a fill ladder with a latency oracle needs no PMON).
COHERENCE_HOLD_SRCS := \
    src/coherence/hold_pool.c \
    src/platform/plat_cpu.c \
    src/platform/plat_ops.c \
    src/platform/plat_timer.c

# --- L2/L3 shared experiment bodies ----------------------------------------

# coh_cell.c is the shared "one host op against one device op on one line"
# body. Several probes outside coh_matrix drive it directly, which is why it
# is a group rather than private to that directory. Merging its duplicate
# state construction with cacheline_latency's is plan Task 3.3 and needs
# hardware discriminators — see doc/testing.md.
COH_CELL_SRCS := \
    src/experiments/coh_matrix/coh_cell.c \
    src/platform/plat_ops.c \
    src/platform/plat_timer.c \
    $(PLAT_PERF_SRCS) \
    $(DEV_HDM_SRCS) \
    $(DEV_TGEN_SRCS)

# The same, plus the CLST monitor: the object set for any probe that has to
# watch device-visible beats while it drives a cell.
COH_CELL_CLST_SRCS := $(COH_CELL_SRCS) $(DEV_CLST_SRCS)

# --- compat: superseded, still linked, scheduled for deletion --------------
#
# See src/compat/README.md. Each of these is replaced by an L0 module; they
# survive only because a caller has not migrated yet.

# Only ONE left, and only src/bandwidth/ still links it. sr_probe_common.c is
# gone (zero callers) and cha_mon.c was promoted to src/platform/ as
# plat_pmon_sampler.c -- it was never broken, only mis-filed.
COMPAT_FREQPIN_SRCS := src/compat/freqpin.c           # -> plat_cpu

# bw_pmon.c's SOCKET-AGGREGATE iMC readers (bw_imc_*, bw_imc_queue_*) are now
# thin wrappers over the L0 per-box module, so every caller of them needs
# plat_pmon_imc.o on its link line. SIX module.mk files name bw_pmon.c
# directly; this bundle is what stops them from each learning that dependency
# from an undefined-symbol error.
COMPAT_BW_PMON_SRCS := \
    src/bandwidth/bw_pmon.c \
    src/platform/plat_pmon_imc.c

# The periodic CHA uncore sampler. L0, not compat: it was mis-filed, not
# broken. src/bandwidth/ still reaches it through the include/cha_mon.h shim.
PLAT_CHA_SAMPLER_SRCS := src/platform/plat_pmon_sampler.c
