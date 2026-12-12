# tests/unit/module.mk — logic tests. NO root, NO FPGA, run by `make check`.
#
# The rule for this directory: if a test needs root, the MSR device, cpufreq
# sysfs, or the CXL BAR, it does not belong here -- it belongs in tests/smoke/.
# A test here must pass on a laptop with a fresh clone. That is what makes
# `make check` a usable gate rather than a machine-specific ritual.
#
# tests/unit/README.md lists what each test pins, and how to run the Python
# unit tests (PYTHONPATH=python python3 -m pytest tests/unit -q).

PROG_plat_stats_test_SRCS := tests/unit/plat_stats_test.c \
                             $(PLAT_STATS_SRCS)
$(eval $(call make_prog,plat_stats_test))
TESTS += plat_stats_test

PROG_plat_samples_test_SRCS := tests/unit/plat_samples_test.c \
                               $(PLAT_STATS_SRCS)
$(eval $(call make_prog,plat_samples_test))
TESTS += plat_samples_test

PROG_plat_cli_test_SRCS := tests/unit/plat_cli_test.c \
                           src/platform/plat_cli.c
$(eval $(call make_prog,plat_cli_test))
TESTS += plat_cli_test

PROG_plat_report_test_SRCS := tests/unit/plat_report_test.c \
                              src/platform/plat_report.c
$(eval $(call make_prog,plat_report_test))
TESTS += plat_report_test

# exp_init/exp_finish. Links the whole L0 set because the preamble touches
# most of it; the demo experiment declares an empty preflight so nothing here
# needs root.
PROG_exp_test_SRCS := tests/unit/exp_test.c $(PLAT_FULL_SRCS)
PROG_exp_test_LIBS := -lnuma
$(eval $(call make_prog,exp_test))
TESTS += exp_test

# plat_cpu links the timing/ops primitives it ramps on; the topology half under
# test needs no root, the rest self-skips.
PROG_plat_cpu_test_SRCS := tests/unit/plat_cpu_test.c \
                           src/platform/plat_cpu.c \
                           $(PLAT_CORE_SRCS)
PROG_plat_cpu_test_LIBS := -lnuma
$(eval $(call make_prog,plat_cpu_test))
TESTS += plat_cpu_test

# Only the pure delta/sum logic is exercised; plat_cha_open is never called, but
# the objects it references must still link.
PROG_plat_pmon_cha_test_SRCS := tests/unit/plat_pmon_cha_test.c \
                                src/platform/plat_pmon_cha.c \
                                src/platform/plat_cpu.c \
                                $(PLAT_CORE_SRCS)
PROG_plat_pmon_cha_test_LIBS := -lnuma
$(eval $(call make_prog,plat_pmon_cha_test))
TESTS += plat_pmon_cha_test

# Two logic tests inherited from the old src/test/: they need no root and no
# FPGA, which is exactly what makes them unit tests rather than smokes.
PROG_host_leaves_test_SRCS := tests/unit/host_leaves_test.c \
                              $(PLAT_CORE_SRCS) $(PLAT_PERF_SRCS)
$(eval $(call make_prog,host_leaves_test))
TESTS += host_leaves_test

PROG_trace_decode_test_SRCS := tests/unit/trace_decode_test.c
$(eval $(call make_prog,trace_decode_test))
TESTS += trace_decode_test

# The pure half of the TGEN driver: the cache-hint packer, the pressure launch
# guard, the BSTAT identity checker and the BSTAT index map. It links the whole
# driver ($(DEV_TGEN_SRCS) = traffic_generator.c + avmm.c) because those four
# functions live in it, but it calls NOTHING that opens the device -- no
# tgen_open, no reg_rd64/reg_wr64, no BAR. Nothing here needs root or the FPGA.
PROG_tgen_abi_test_SRCS := tests/unit/tgen_abi_test.c $(DEV_TGEN_SRCS)
$(eval $(call make_prog,tgen_abi_test))
TESTS += tgen_abi_test

# The two-port task splitters as pure arithmetic: even/odd (same lines,
# interleaved) and contiguous halves (disjoint ranges, one prototype per port,
# which is what lets one engine read while the other writes). Same link set as
# tgen_abi_test and for the same reason -- neither opens the device.
PROG_tgen_split_test_SRCS := tests/unit/tgen_split_test.c $(DEV_TGEN_SRCS)
$(eval $(call make_prog,tgen_split_test))
TESTS += tgen_split_test

# The L2 corner vocabulary: round-trips every axis combination through
# corner_format/corner_parse and pins the machine-vs-display naming split.
PROG_corner_test_SRCS := tests/unit/corner_test.c $(COHERENCE_CORNER_SRCS)
$(eval $(call make_prog,corner_test))
TESTS += corner_test

# home_interference's chase-chain builder: no root, no FPGA, pure memory.
PROG_hi_chain_test_SRCS := tests/unit/hi_chain_test.c \
                           src/experiments/home_interference/hi_chain.c
$(eval $(call make_prog,hi_chain_test))
TESTS += hi_chain_test

# home_interference's behind picker + ahead admission: pure functions, no
# root, no FPGA.
PROG_hi_window_test_SRCS := tests/unit/hi_window_test.c \
                            src/experiments/home_interference/hi_window.c \
                            src/experiments/home_interference/hi_chain.c
$(eval $(call make_prog,hi_window_test))
TESTS += hi_window_test

# home_interference's cell expander + frozen CSV schema: pure function, no
# root, no FPGA, no dependency on hi_chain/hi_window.
PROG_hi_plan_test_SRCS := tests/unit/hi_plan_test.c \
                          src/experiments/home_interference/hi_plan.c
$(eval $(call make_prog,hi_plan_test))

# hi_press: the GDir `shared` pressure mode's address bijection and coverage
# bitmap (doc/specs/2026-08-21-gdir-bwlat-ds.zh.md §2.3, §4). Pure functions --
# the pool that calls them lives inside home_interf_probe.c, but the two
# properties that make its x axis honest (every line at most once, any prefix
# scattered) are testable without a thread, a NUMA node or a counter.
PROG_hi_press_shared_test_SRCS := tests/unit/hi_press_shared_test.c \
                                  src/experiments/home_interference/hi_press.c
$(eval $(call make_prog,hi_press_shared_test))
TESTS += hi_press_shared_test
TESTS += hi_plan_test

# home_interference's s0 interferer pool: threads, wave pacing and the slaved
# ahead sweeper, all on malloc'd memory with pin_freq=0 (no root, no NUMA node,
# no P-state ramp). It links $(PLAT_FULL_SRCS) -- a superset -- because the
# pool calls plat_cpu_pin/plat_cpu_pin_and_ramp; $(sort) in make_prog
# deduplicates, so naming a file a bundle already carries is safe.
PROG_hi_interf_test_SRCS := tests/unit/hi_interf_test.c \
                            src/experiments/home_interference/hi_interf.c \
                            src/experiments/home_interference/hi_window.c \
                            src/experiments/home_interference/hi_chain.c \
                            $(PLAT_FULL_SRCS)
PROG_hi_interf_test_LIBS := -lnuma
$(eval $(call make_prog,hi_interf_test))
TESTS += hi_interf_test

# hi_pair: the path1 v3 paired forwarding-pressure generator. Same laptop mode
# as hi_interf_test (pin_freq=0, malloc'd arena) -- it pins the HANDSHAKE, not
# the coherence traffic, which needs the rig's counters and lives in the
# probe's G1 gate.
PROG_hi_pair_test_SRCS := tests/unit/hi_pair_test.c \
                          src/experiments/home_interference/hi_pair.c \
                          src/experiments/home_interference/hi_cover.c \
                          src/experiments/home_interference/hi_window.c \
                          src/experiments/home_interference/hi_chain.c \
                          $(PLAT_FULL_SRCS)
PROG_hi_pair_test_LIBS := -lnuma -lm
$(eval $(call make_prog,hi_pair_test))
TESTS += hi_pair_test

# sf_cliff_two_sided's pressure-mode names and blocked-walk arithmetic. Pure
# integer math over (W, block) pairs plus a name table -- no root, no FPGA, no
# threads. The walk loops themselves stay in the probe's worker (they spin on
# a control block another thread writes) and are deliberately not here.
# The evict-dest three-way latency tier (priv / llc / dram) and the ruler
# gate that refuses a collapsed hot/llc/cold triple. Pure integer arithmetic
# split out of re_addr_map_probe so it can be tested with no root and no PMON.
# doc/specs/2026-08-23-sf-evict-destination-ds.zh.md Section 8.
PROG_am_tier_test_SRCS := tests/unit/am_tier_test.c src/re/am_tier.c
$(eval $(call make_prog,am_tier_test))
TESTS += am_tier_test

# The ED/TD floating-ways arithmetic (--mode xstruct, spec
# 2026-08-23-ed-td-floating-ways section 6/8): pool sizing, the probe
# rotation, the 50 % crossing of a drop curve and the W_dir it implies.
# W_dir = 39 versus 37 IS that experiment's verdict and it is COMPUTED, not
# measured, so both off-by-one hazards are pinned here rather than by a
# hardware gate that could not see them.
PROG_am_xstruct_test_SRCS := tests/unit/am_xstruct_test.c src/re/am_xstruct.c
PROG_am_xstruct_test_LIBS := -lm
$(eval $(call make_prog,am_xstruct_test))
TESTS += am_xstruct_test

PROG_sfl_walk_test_SRCS := tests/unit/sfl_walk_test.c \
                           src/experiments/sf_cliff_two_sided/sfl_walk.c
$(eval $(call make_prog,sfl_walk_test))
TESTS += sfl_walk_test

# The two decision functions in the HDM/TGEN frame drain: the PA ->
# device-offset solver and the AR/R pairing. It links the whole L1 drain
# module because they live in it, but calls NOTHING that opens the device --
# no hdm_drain_start, no BAR, no thread. Nothing here needs root or the FPGA.
PROG_hdm_drain_test_SRCS := tests/unit/hdm_drain_test.c \
                            $(DEV_HDM_TRACE_SRCS)
$(eval $(call make_prog,hdm_drain_test))
TESTS += hdm_drain_test

# The press_cover ring bitmap (ldir_bw_lat, ds 2026-08-21 §5): pure functions,
# no threads, no root.
PROG_hi_cover_test_SRCS := tests/unit/hi_cover_test.c \
                           src/experiments/home_interference/hi_cover.c
PROG_hi_cover_test_LIBS := -lm
$(eval $(call make_prog,hi_cover_test))
TESTS += hi_cover_test

# The holder pool's redirty mode (ldir_bw_lat, ds 2026-08-21 §3.2): the ahead
# sweeper re-writing its lead window, laptop mode like hi_interf_test.
PROG_hi_redirty_test_SRCS := tests/unit/hi_redirty_test.c \
                             src/experiments/home_interference/hi_interf.c \
                             src/experiments/home_interference/hi_window.c \
                             src/experiments/home_interference/hi_chain.c \
                             $(PLAT_FULL_SRCS)
PROG_hi_redirty_test_LIBS := -lnuma
$(eval $(call make_prog,hi_redirty_test))
TESTS += hi_redirty_test

# hi_pair's `shared` shape (ldir_bw_lat, ds 2026-08-21 §3.4): consumer-only
# draws from the probe's lead window, plus the cover bitmap's retire thread.
PROG_hi_pair_shared_test_SRCS := tests/unit/hi_pair_shared_test.c \
                                 src/experiments/home_interference/hi_pair.c \
                                 src/experiments/home_interference/hi_cover.c \
                                 src/experiments/home_interference/hi_window.c \
                                 src/experiments/home_interference/hi_chain.c \
                                 $(PLAT_FULL_SRCS)
PROG_hi_pair_shared_test_LIBS := -lnuma -lm
$(eval $(call make_prog,hi_pair_shared_test))
TESTS += hi_pair_shared_test

# The CHA sieve's pure half: the PA[16:6] candidate list, the hammer's argmax
# + clarity gate, the gate_flags encoding and k_spread. It links the whole L2
# module (and the CHA PMU it reads) because those functions live there, but
# calls NOTHING that opens a counter -- no plat_cha_open, no MSR, no FPGA.
PROG_cha_sieve_test_SRCS := tests/unit/cha_sieve_test.c \
                            $(COHERENCE_SIEVE_SRCS)
PROG_cha_sieve_test_LIBS := -lnuma
$(eval $(call make_prog,cha_sieve_test))
TESTS += cha_sieve_test

# sf_evict_ack's oracle classifier, d_ack and gate encoding. The pin that
# matters: which (fill, insert) snoop pairs mean "the timed load did it".
PROG_sf_evict_ack_test_SRCS := tests/unit/sf_evict_ack_test.c \
                               src/experiments/sf_evict_ack/sfa_reduce.c
$(eval $(call make_prog,sf_evict_ack_test))
TESTS += sf_evict_ack_test

# The OPTIONAL high table on plat_addr_map (c0 + hi_delta[30..63]) that
# doc/specs/2026-08-22-cha-hash-verify-ds.zh.md added: v1 files still load and
# still refuse outside their window, the round trip is lossless, both code
# paths agree inside the window, and an unidentified high bit gives -1 rather
# than an extrapolated slice. Pure logic -- plat_addr_cha_probe() is never
# called, but plat_addr_map.c's PMON include must still link.
PROG_addr_map_hi_test_SRCS := tests/unit/addr_map_hi_test.c \
                              src/platform/plat_addr_map.c \
                              src/platform/plat_pmon_cha.c \
                              src/platform/plat_cpu.c \
                              $(PLAT_CORE_SRCS)
PROG_addr_map_hi_test_LIBS := -lnuma
$(eval $(call make_prog,addr_map_hi_test))
TESTS += addr_map_hi_test

# The HitMe flip-mask scan's pure half (spec 2026-08-22-hitme-class-maskscan):
# mask parsing, the GF(2) span/rank/apparent-class arithmetic, the XOR closure
# check and the per-mask verdict rule table. It links ONE file -- everything
# that needs the rig (PMON windows, the two-core build, the eviction oracle)
# stays in hitme_warm_cold_probe.c. No root, no FPGA, no MSR.
PROG_maskscan_rank_test_SRCS := tests/unit/maskscan_rank_test.c \
                                src/experiments/host_directory/hitme_maskscan_gf2.c
$(eval $(call make_prog,maskscan_rank_test))
TESTS += maskscan_rank_test

# The two-core builder's STEP CONTRACT (ds 2026-08-22-hitme-remote-m-oracle
# section 9.1). sx_do_step() used to drop an unimplemented build step
# silently, which turns a broken construction into a flat -- and entirely
# plausible -- negative result. This test pins the arm tables against
# hb_step_twocore(), the predicate the builder now hard-fails on. It links ONE
# file: everything that needs the rig stays in hitme_warm_cold_probe.c.
PROG_hitme_steps_test_SRCS := tests/unit/hitme_steps_test.c \
                              src/experiments/host_directory/hitme_build_steps.c
$(eval $(call make_prog,hitme_steps_test))
TESTS += hitme_steps_test

# The walker's L0 half (doc/tgen_walker_host_guide.md §3): the GF(2) solver,
# the golden address model, the rotate-XOR digest, the predicate sweep and the
# two-port split. Pins the spec §6.7 demo vectors, the ACC degeneracy rule and
# 1000 random XOR-linear maps. It is the ONLY gate on the walker's one silent
# failure mode -- a bad elimination yields self-consistent addresses in the
# wrong bucket, which no hardware check can see. --emit-vectors feeds the
# Verilator TB. Pure: no root, no FPGA, no counter opened.
PROG_plat_walk_test_SRCS := tests/unit/plat_walk_test.c $(PLAT_WALK_SRCS)
PROG_plat_walk_test_LIBS := -lnuma
$(eval $(call make_prog,plat_walk_test))
TESTS += plat_walk_test

# rsf_bwlat (ds 2026-09-05): the pressure pool's Gray-code cursor and split,
# header-only in src/experiments/host_bw_lat/hbl_fam.h; plat_walk_addr() is
# the golden model it is checked against.
PROG_hbl_fam_test_SRCS := tests/unit/hbl_fam_test.c $(PLAT_WALK_SRCS)
PROG_hbl_fam_test_LIBS := -lnuma
$(eval $(call make_prog,hbl_fam_test))
TESTS += hbl_fam_test
# The HitMe set-count scan's pure half (spec 2026-08-22-hitme-set-count
# section 8.7): the two candidate enumerators, the phase-A per-bit verdict
# rule table, the A2 fold rule, the 2^(nbits + h_A + h_C) class reduction and
# the phase-B2 bisection bookkeeping. Two of that run's failure modes are pure
# logic -- a silently short fill reads as "no aliasing", which IS the headline
# result, and a wrong class exponent reads as a measurement -- so they are
# gated here rather than only by a hardware gate that cannot see them. It
# links plat_addr_map.c because the enumerators are predicates over a measured
# map; nothing here opens a counter or touches a page.
PROG_setcount_enum_test_SRCS := tests/unit/setcount_enum_test.c \
                                src/experiments/host_directory/hitme_setcount_enum.c \
                                src/platform/plat_addr_map.c \
                                src/platform/plat_pmon_cha.c \
                                src/platform/plat_cpu.c \
                                $(PLAT_CORE_SRCS)
PROG_setcount_enum_test_LIBS := -lnuma
$(eval $(call make_prog,setcount_enum_test))
TESTS += setcount_enum_test

# dcoh_geometry's family builder (spec 2026-08-24-dcoh-geometry-ds §3.2, G-A):
# the walker families are pure affine subspaces over single PA bits, and the
# probe must never hand the device an address outside its 1 GiB window.
PROG_dcoh_geom_test_SRCS := tests/unit/dcoh_geom_test.c \
                            src/experiments/dcoh_geometry/dg_family.c \
                            $(PLAT_WALK_SRCS)
PROG_dcoh_geom_test_LIBS := -lnuma
$(eval $(call make_prog,dcoh_geom_test))
TESTS += dcoh_geom_test
# ldir_sf_busy's pure half (hi_sfb.c): the vocabulary, the matrix's pruning
# rules, the cell ORDER (cha_rel innermost -- `same` minus `diff` on
# TOR_OCCUPANCY is a primary signal and blocking the two puts minutes of uncore
# drift inside the subtraction), every gate predicate, and the frozen schema-4
# / 5 / 6 headers. It links hi_plan.c for the gate-bit names. Pure: no root, no
# FPGA, no counter, no thread.
#
# ADDED 2026-08-24 WITH v2.1'S PIN GATES.  The file was written on 2026-08-22
# but never declared here, so `make check` did not run it and hi_sfb.c's gates
# were unguarded for two days. The stale bin/hi_sfb_test from a hand build is
# what hid it.
PROG_hi_sfb_test_SRCS := tests/unit/hi_sfb_test.c \
                         src/experiments/home_interference/hi_sfb.c \
                         src/experiments/home_interference/hi_plan.c
$(eval $(call make_prog,hi_sfb_test))
TESTS += hi_sfb_test

# device_tracked_driver (ds 2026-08-25): the arena leg's TIMES per mode.
# Header-only -- hi_dev.h declares, hi_dev_arena_times() is a static inline.
PROG_hi_arena_test_SRCS := tests/unit/hi_arena_test.c
$(eval $(call make_prog,hi_arena_test))
TESTS += hi_arena_test

# device_tracked_driver (ds 2026-08-25): the poke thread's pure half.  Pure --
# no root, no FPGA, no thread; the thread body is not exercised here.
PROG_hi_poke_test_SRCS := tests/unit/hi_poke_test.c \
                          src/experiments/home_interference/hi_poke.c \
                          src/platform/plat_cpu.c \
                          $(PLAT_CORE_SRCS)
PROG_hi_poke_test_LIBS := -lnuma
$(eval $(call make_prog,hi_poke_test))
TESTS += hi_poke_test

# The CHA event GROUP TABLE's structural rules (bw_pmon.c): occupancy events
# are counter-0-only, so one per group and in slot 0 -- a violation reads 0
# instead of failing, and a residency of 0 is also what "nothing queued" looks
# like. Also pins the ldir_sf_busy passes (ds 2026-08-21-ldir-sf-busy §5.2):
# pass 2 must be the SET-1 reject event and pass 3 the SET-0 one, because the
# two are near-identical and answer opposite questions (structure vs credit).
#
# RE-DECLARED 2026-08-25.  It was added with commit 93ac0e5e and had vanished
# from this file again by 2026-08-25, so `make check` had stopped building it
# and a stale bin/ copy is what hid that -- the same way hi_sfb_test went
# unrun for two days (see its note above).  If it disappears a third time,
# suspect a concurrent edit of this file, not a rebase.
# bw_pmon.c is linked with nothing but its own L0 leaf: nothing here opens a
# counter or a perf fd, but bw_imc_* now call plat_pmon_imc.
PROG_bw_pmon_group_test_SRCS := tests/unit/bw_pmon_group_test.c \
                                $(COMPAT_BW_PMON_SRCS)
$(eval $(call make_prog,bw_pmon_group_test))
TESTS += bw_pmon_group_test

# The v2.3 QUEUE CENSUS group table (ds 2026-08-25-ldir-sf-busy-update §8):
# the CMS slot policy and its one exempt A/B group, counter 3 of the Q-D
# opcode passes staying the unfiltered denominator, which groups carry a tid
# role, where the undocumented encodings are allowed to appear, and the five
# encodings the 2026-08-25 manual verification found the ds had wrong.
PROG_bw_pmon_sfb_test_SRCS := tests/unit/bw_pmon_sfb_test.c \
                              $(COMPAT_BW_PMON_SRCS)
$(eval $(call make_prog,bw_pmon_sfb_test))
TESTS += bw_pmon_sfb_test

# The CHA FILTER0 thread/core-ID encoding (ds 2026-08-25-ldir-sf-busy-update
# §8): the field layout, the register offset, the tid_en bit, and the rule
# that "no filter" is never spelled 0 -- core 0 thread 0 is a legal tid, so a
# zero default would silently filter every counter in the repo onto core 0.
# The hardware half (is sysfs core_id the id the CHA means?) is gate U10 on
# the rig, not a unit test.
PROG_plat_pmon_cha_filter_test_SRCS := tests/unit/plat_pmon_cha_filter_test.c \
                                       src/platform/plat_pmon_cha.c \
                                       src/platform/plat_cpu.c \
                                       $(PLAT_CORE_SRCS)
PROG_plat_pmon_cha_filter_test_LIBS := -lnuma
$(eval $(call make_prog,plat_pmon_cha_filter_test))
TESTS += plat_pmon_cha_filter_test

# The PA -> memory-controller census's pure half (ds 2026-08-27-imc-pa-mapping
# §3.5/§5.2/§7.1): WORK-IDLE dominance and purity, both halves of G_SIGNAL,
# G_STABLE refusing to take a majority vote, the GF(2) model refusing to
# extrapolate over an unflipped bit, and the box_map_gate leaving the physical
# columns EMPTY on every failure. No counter, no perf fd, no FPGA.
PROG_ipm_map_test_SRCS := tests/unit/ipm_map_test.c \
                          src/experiments/imc_pa_mapping/ipm_vector.c \
                          src/experiments/imc_pa_mapping/ipm_model.c \
                          src/experiments/imc_pa_mapping/ipm_topo.c
$(eval $(call make_prog,ipm_map_test))
TESTS += ipm_map_test

# The HitMe bw-lat experiment's pure half (ds 2026-08-27-hitme-bwlat §3.5,
# §5.3, §7.1): the FROZEN result.csv schema held to its own column count, the
# gate encoding and the admitted rule, the measured PA -> iMC XOR box function
# and the controller-reachability half a diff-CHA must share, pool selection
# and one-shot hand-out, and the pressure permutation's full-cycle property.
# hb_press.c is on the line for hb_press_perm_at() alone -- the pool itself
# needs root and two sockets, the permutation does not.
PROG_hb_plan_test_SRCS := tests/unit/hb_plan_test.c \
                          src/experiments/hitme_bwlat/hb_plan.c \
                          src/experiments/hitme_bwlat/hb_pool.c \
                          src/experiments/hitme_bwlat/hb_press.c \
                          src/platform/plat_addr_map.c \
                          src/platform/plat_pmon_cha.c \
                          src/platform/plat_cpu.c \
                          $(PLAT_CORE_SRCS)
PROG_hb_plan_test_LIBS := -lnuma -lm
$(eval $(call make_prog,hb_plan_test))
TESTS += hb_plan_test

# cha_imc_bottleneck's PA -> imc_box model (legacy InterC schema 2):
# the term-set spelling and its four refusals, the stable imc_model_id, the
# odd-box seed refusal, the four documented bit moves (PA[14] by 2, PA[25] by
# 4, PA[8] by 6, PA[7:6] not at all), agreement with the direct XOR formula on
# 4096 random PAs, and the shadow set's both-parities coverage. This is the one
# place in that experiment where a wrong answer is INVISIBLE on the rig -- a
# mislabelled PA still allocates, still paces and still passes every placement
# gate, because the gates measure the share that hit the box the model NAMED.
# It links ONE file; nothing here touches a page, a counter or the FPGA.
PROG_gd_map_test_SRCS := tests/unit/gd_map_test.c \
                         src/experiments/cha_imc_bottleneck/gd_map.c
$(eval $(call make_prog,gd_map_test))
TESTS += gd_map_test

# cha_imc_bottleneck's legacy DECISION half (schema 2 placement matrix,
# §5.2, §7.1): the loc_rel vocabulary and the cha_mode that follows from it,
# the rung ladder's round trip and its refusals, the companion-CHA selector on
# a SYNTHETIC reachability table shaped like this machine (an out-of-Y
# --pool-cha-y is a REFUSAL, because an unreachable companion generates no
# traffic and traffic that was never generated has no share to fail a
# placement gate with), the gate judge -- clean = 0, one bit per input, the
# parked rung's six skips, and a MISSING witness SETTING its gate rather than
# passing by NaN comparison -- the frozen 60-column schema with its NaN-to-
# empty rule, and the Latin-square cell order. It links ONE file: everything
# that needs the rig lives in gd_pmon.c / gd_press.c / gd_probe.c.
PROG_gd_plan_test_SRCS := tests/unit/gd_plan_test.c \
                          src/experiments/cha_imc_bottleneck/gd_plan.c
PROG_gd_plan_test_LIBS := -lm
$(eval $(call make_prog,gd_plan_test))
TESTS += gd_plan_test

# The S1-home HitMe A-entry batch experiment's pure half (ds
# 2026-08-28-hitme-bwlat-s1-batch): the frozen result.csv schema, the batch
# FSM's LEGAL and illegal transitions -- an ALLOC pass over a batch already at
# M@S0 counts no allocation and would still be labelled `alloc`, so the refusal
# is the test -- the gate encoding, and the (CHA, visible set, iMC) enumerator
# with its reserved victim set and its holder-sharding cap, all over a
# synthetic address map. hb_pool.c comes along because hs_pool.c reads the ONE
# measured PA -> iMC table from it.
PROG_hs_plan_test_SRCS := tests/unit/hs_plan_test.c \
                          src/experiments/hitme_s1_batch/hs_plan.c \
                          src/experiments/hitme_s1_batch/hs_pool.c \
                          src/experiments/hitme_bwlat/hb_pool.c \
                          src/platform/plat_addr_map.c \
                          src/platform/plat_pmon_cha.c \
                          src/platform/plat_cpu.c \
                          $(PLAT_CORE_SRCS)
PROG_hs_plan_test_LIBS := -lnuma -lm
$(eval $(call make_prog,hs_plan_test))
TESTS += hs_plan_test

# The DRAM bandwidth-latency experiment's pure half (ds 2026-08-28-dram-bwlat):
# the four-path vocabulary and its REFUSAL of the sibling experiment's
# SS/SD/DS/DD tokens, the common home-CHA set C over this rig's measured
# reachability (CHA 0-15 reach imc boxes {0,2}, CHA 16-31 reach {4,6}, so a
# (M,D) pair from two halves has an EMPTY C and the caller must hard-fail
# rather than fall back to one CHA), the COMMON absolute ladder built from
# min(ceiling_M, ceiling_D), the gate judge -- clean = 0, one bit per input, a
# MISSING witness SETTING its gate instead of passing by NaN comparison, the
# parked rung's skips, the queue pass judging none of the base witnesses, and
# DB_G_CHA_MATCH never being set because it compares two cells -- the frozen
# 83-column schema with its NaN-to-empty rule and its no-duplicate-name rule,
# and the cell expansion order (path outermost, then imc_rel, then rate). It
# links ONE file: everything that needs a page, a counter, a thread or the BAR
# lives in db_pool.c / db_dev.c / dram_bwlat_probe.c.
PROG_db_plan_test_SRCS := tests/unit/db_plan_test.c \
                          src/experiments/dram_bwlat/db_plan.c
PROG_db_plan_test_LIBS := -lm
$(eval $(call make_prog,db_plan_test))
TESTS += db_plan_test

# The UPI link-layer PMON entry's pure half (ds 2026-08-28-osb-upi-bwlat
# Task 1): the combined-umask split -- TxL_FLITS.NON_DATA is 0x97, a value
# with bit 7 set, and a packer that spills it into the ext field programs a
# different event and still returns a plausible number -- the event/umask
# encodings pinned against the uncore guide pp.194-208, the three-LINKS-per-
# package shape, and the per-link share arithmetic that catches one saturated
# link hiding inside an aggregate. plat_upi_open() is never called: no root,
# no perf fd, no counter.
PROG_plat_pmon_upi_test_SRCS := tests/unit/plat_pmon_upi_test.c \
                                src/platform/plat_pmon_imc.c
$(eval $(call make_prog,plat_pmon_upi_test))
TESTS += plat_pmon_upi_test

# L2's batch construction PLANS (ds 2026-08-28-osb-upi-bwlat Task 2): the op
# sequence `remote_m dram`, `remote_m fwd` and `clean_e` drive. Every one of
# these fails silently when a step is dropped or moved -- a `fwd` without its
# home store allocates no HitMe entry and the HitMe control quietly becomes a
# second GDir arm -- so the order is pinned here rather than only by a
# hardware gate that cannot see it. Pure: ls_plan_* and the executors'
# argument refusals only, no page, no pin, no counter. It links the whole L2
# bundle because the plans live beside the builders.
PROG_line_state_plan_test_SRCS := tests/unit/line_state_plan_test.c \
                                  $(COHERENCE_LS_SRCS)
PROG_line_state_plan_test_LIBS := -lnuma
$(eval $(call make_prog,line_state_plan_test))
TESTS += line_state_plan_test

# The UPI-pressure x OSB experiment's pure half (ds 2026-08-28-osb-upi-bwlat
# sections 4, 5.2, 5.3, 7): the cell order -- gdir/hitme ADJACENT and matched,
# because the headline is their difference, and `off` on exactly ONE rung --
# the seeded reproducibility of that order, the SIGNED subtraction (a net
# below the noise band is a reject that KEEPS its negative value, never a
# clamp to zero), the gate requirement table (a gdir row is not asked for a
# HitMe hit; a parked row is not asked to prove pressure it never drove), the
# bimodal detector refusing to promote one outlier to a mode, and the frozen
# 61-column schema with its NA-writes-EMPTY rule. It links ONE file:
# everything that needs a page, a counter or a thread lives in ou_press.c /
# ou_pmon.c / osb_upi_bwlat_probe.c.
PROG_ou_plan_test_SRCS := tests/unit/ou_plan_test.c \
                          src/experiments/osb_upi_bwlat/ou_plan.c
PROG_ou_plan_test_LIBS := -lm
$(eval $(call make_prog,ou_plan_test))
TESTS += ou_plan_test

# The PEER-MEMORY COLD-READ UPI pressure actor (ds 2026-08-28-osb-upi-bwlat
# §3.2, rewritten 2026-08-29): the state machine's refusal of COUNTED -> REARM
# (a rearm inside a counted slice re-flushes the pool with the shutter open, so
# the loaded window carries CLFLUSH traffic the pressure-only bracket does
# not), the FULL-CYCLE walk permutation that makes "one shot" true -- a
# repeated index means the second read hits the reader's own cache and
# generates no link traffic while the actor still reports running -- the shard
# partition (the owner both flushes and reads its lines), the warm-up prefix
# being SKIPPED by the counted cursor rather than replayed, and the pacing
# arithmetic including the sub-tick period degrading to unpaced rather than to
# a 1-tick spin. NO $(COHERENCE_LS_SRCS): the cold read builds no cache state,
# so ls_clean_e_batch() has left this experiment with the retired clean-E
# traffic class. The threaded half runs in LAPTOP MODE: malloc'd lines,
# pin_freq = 0, no NUMA node, no root, no counter.
PROG_ou_press_test_SRCS := tests/unit/ou_press_test.c \
                           src/experiments/osb_upi_bwlat/ou_press.c \
                           src/experiments/osb_upi_bwlat/ou_plan.c \
                           src/platform/plat_cpu.c $(PLAT_CORE_SRCS)
PROG_ou_press_test_LIBS := -lnuma -lm
$(eval $(call make_prog,ou_press_test))
TESTS += ou_press_test

# The three-domain window instrument's pure half (ds 2026-08-28-osb-upi-bwlat
# §5.1/§5.2, plan Task 5): the DIRECTION MAPPING (`fwd` is S1's Tx counter --
# read S0's instead and nothing fails, the rev column simply gets the fwd
# number and the conclusion inverts), the by-NAME slot lookup (slot 1 is
# SNOOPS_SENT.LOCAL in pass O and OSB.OFF_PWRHEURISTIC in pass Q), the
# per-pass encodings including RxL_INSERTS needing all three slot bits where
# its Tx twin needs none, the duration normalisation that makes two windows of
# different lengths subtractable at all, and the link-share denominator
# returning "unknown" rather than a share computed out of a vector with a hole
# in it. ou_pmon_open() is never called: no root, no perf fd, no MSR.
PROG_ou_pmon_math_test_SRCS := tests/unit/ou_pmon_math_test.c \
                               src/experiments/osb_upi_bwlat/ou_pmon.c \
                               src/experiments/osb_upi_bwlat/ou_plan.c \
                               src/platform/plat_pmon_cha.c \
                               src/platform/plat_pmon_imc.c \
                               src/platform/plat_cpu.c \
                               src/platform/plat_msr.c \
                               $(PLAT_CORE_SRCS)
PROG_ou_pmon_math_test_LIBS := -lnuma -lm
$(eval $(call make_prog,ou_pmon_math_test))
TESTS += ou_pmon_math_test

# The pure half of rsf_ws_bwlat (ds 2026-08-28-rsf-ws-bwlat): the vocabulary,
# the three ladders, the shard split, the affine permutation's coverage, the
# pacing arithmetic, the write payload codec, the gates, the frozen CSV and the
# CHA event encodings. rswb_pmon.c is on the line because it is a constant
# table plus two conversions -- it opens nothing, so the encoding cross-check
# against plat_msr.h runs with no root.
PROG_rswb_plan_test_SRCS := tests/unit/rswb_plan_test.c \
                            src/platform/plat_stats.c \
                            src/platform/plat_samples.c \
                            src/experiments/rsf_ws_bwlat/rswb_plan.c \
                            src/experiments/rsf_ws_bwlat/rswb_pmon.c
PROG_rswb_plan_test_LIBS := -lm
$(eval $(call make_prog,rswb_plan_test))
TESTS += rswb_plan_test

# The 2026-08-29 review's three regressions (execution plan section 12.2):
# which PMON pass the warm phase may be measured against, the warm state
# machine, and the two-phase start barrier as pure logic.
PROG_rswb_warm_test_SRCS := tests/unit/rswb_warm_test.c \
                            src/platform/plat_stats.c \
                            src/platform/plat_samples.c \
                            src/experiments/rsf_ws_bwlat/rswb_plan.c \
                            src/experiments/rsf_ws_bwlat/rswb_pmon.c
PROG_rswb_warm_test_LIBS := -lm
$(eval $(call make_prog,rswb_warm_test))
TESTS += rswb_warm_test

# The same barrier, stressed with REAL THREADS over many short windows -- the
# shape that produced the lost wakeup. pin_freq/prefetch_off are off, so it
# needs no root and runs in `make check` on a laptop.
PROG_rswb_pool_test_SRCS := tests/unit/rswb_pool_test.c \
                            src/platform/plat_stats.c \
                            src/platform/plat_samples.c \
                            src/experiments/rsf_ws_bwlat/rswb_worker.c \
                            src/experiments/rsf_ws_bwlat/rswb_plan.c \
                            src/platform/plat_cpu.c \
                            $(PLAT_CORE_SRCS)
PROG_rswb_pool_test_LIBS := -lnuma -lm
$(eval $(call make_prog,rswb_pool_test))
TESTS += rswb_pool_test

# rw_plan_test — dram_rw_bwlat's two added axes, its figure grouping, its two
# added gates and its frozen CSV. Design spec
# doc/specs/2026-08-31-dram-bwlat-path2-path4-ds.zh.md, plan Task 1.
# BOTH sources are PURE, so the test links them alone — no platform, no device.
# db_plan.c comes along because rw_plan is a one-axis extension of it: the
# paths, the IMC relation, the ladder, the eleven base gates and 89 of the 105
# columns are ITS, and a test that stubbed them would stop noticing when the
# two drift apart.
PROG_rw_plan_test_SRCS := tests/unit/rw_plan_test.c \
    src/experiments/dram_rw_bwlat/rw_plan.c \
    src/experiments/dram_bwlat/db_plan.c
PROG_rw_plan_test_LIBS := -lm
$(eval $(call make_prog,rw_plan_test))
TESTS += rw_plan_test

# plat_pace_test — the L0 issue-paced token bucket lifted out of gd_press.c so
# a second pressure actor (rw_pressure.c) does not hand-write a second copy.
# Design spec doc/specs/2026-08-31-dram-bwlat-path2-path4-ds.zh.md §3.3.
PROG_plat_pace_test_SRCS := tests/unit/plat_pace_test.c \
    src/platform/plat_pace.c src/platform/plat_timer.c
PROG_plat_pace_test_LIBS := -lm
$(eval $(call make_prog,plat_pace_test))
TESTS += plat_pace_test


# The DCOH-allocation table bw_run's post-run host-cache flush keys on.
# Header-only (include/bandwidth/bw_hint.h) -- no source to link, and that is
# the point: one table, one place, both bw_run and this test read it.
# Spec doc/specs/2026-09-02-wr-saturation-ds.zh.md §10 危险动作 1.
PROG_bw_hint_test_SRCS := tests/unit/bw_hint_test.c
$(eval $(call make_prog,bw_hint_test))
TESTS += bw_hint_test

# ws_hierarchy's ring builder: one Sattolo cycle over every line, across
# chunk boundaries. Pure -- only the header's struct types are needed.
PROG_wsh_ring_test_SRCS := tests/unit/wsh_ring_test.c \
                           src/experiments/ws_hierarchy/wsh_ring.c
$(eval $(call make_prog,wsh_ring_test))
TESTS += wsh_ring_test

# --- track_less_trace_sim, trace half (pure logic, no hardware) ---
# doc/specs/2026-09-08-track-less-trace-plan.zh.md Tasks 2, 3, 6.
PROG_tlt_format_test_SRCS := tests/unit/tlt_format_test.c $(TLT_D)/tlt_format.c
$(eval $(call make_prog,tlt_format_test))
TESTS += tlt_format_test

PROG_tlt_io_test_SRCS := tests/unit/tlt_io_test.c $(TLT_D)/tlt_stats.c $(TLT_LIB_SRCS)
PROG_tlt_io_test_LIBS := -lzstd
$(eval $(call make_prog,tlt_io_test))
TESTS += tlt_io_test

# --- track_less_trace_sim (pure logic, no hardware) -------------------------
# The offline C model of doc/specs/2026-09-08-track-less-trace-sim-ds.zh.md.
# $(TL_CORE_SRCS) / $(TL_TEST_DEPS) come from
# src/experiments/track_less_trace_sim/module.mk, which the root wildcard reads
# BEFORE this file (src/ sorts before tests/).
#
# Every test links the WHOLE model plus the platform bundle: the modules are
# layered, and a test that stubbed a lower layer would stop noticing when the
# two drift apart.  Nothing here opens a device -- plat_addr_map.c is linked
# for its pure predicates and its PMON half is never called.
define tl_unit_test
PROG_$(1)_SRCS := tests/unit/$(1).c $$(TL_CORE_SRCS) $$(TL_TEST_DEPS)
PROG_$(1)_LIBS := -lnuma -lm -lzstd
$$(eval $$(call make_prog,$(1)))
TESTS += $(1)
endef

$(eval $(call tl_unit_test,tl_tick_test))
$(eval $(call tl_unit_test,tl_heap_test))
$(eval $(call tl_unit_test,tl_fifo_test))
$(eval $(call tl_unit_test,tl_trace_test))
$(eval $(call tl_unit_test,tl_addr_test))
$(eval $(call tl_unit_test,tl_predictor_test))
$(eval $(call tl_unit_test,tl_dcache_test))
$(eval $(call tl_unit_test,tl_profile_test))
$(eval $(call tl_unit_test,tl_flows_test))
$(eval $(call tl_unit_test,tl_host_test))
$(eval $(call tl_unit_test,tl_engine_test))

# device_admission's two PURE modules (specs 2026-09-08-device-{outstanding-window,
# allocation-replacement}-ds).  da_addr_test drives the address construction
# against the MEASURED DCOH geometry (bucket bits {6,8..16}, tag bits {7,17..26},
# W = 4) and checks the four properties that break the experiment silently:
# an uneven T, a T/P overlap, a short prefill, and two ports sharing a bucket.
# da_metrics_test drives the reducer with the unit/denominator/time-window
# fixtures the specs name by hand -- a two-port weighted stall, entries vs
# residency, and a host envelope 40x wider than the batch.  Pure: no root, no
# FPGA, no counter.
PROG_da_addr_test_SRCS := tests/unit/da_addr_test.c \
                          src/experiments/device_admission/da_addr.c \
                          $(PLAT_WALK_SRCS)
PROG_da_addr_test_LIBS := -lnuma -lm
$(eval $(call make_prog,da_addr_test))
TESTS += da_addr_test

PROG_da_metrics_test_SRCS := tests/unit/da_metrics_test.c \
                             src/experiments/device_admission/da_metrics.c
PROG_da_metrics_test_LIBS := -lm
$(eval $(call make_prog,da_metrics_test))
TESTS += da_metrics_test

# >>> cxl_corner_pmon_refresh BEGIN -- owned by
# doc/specs/2026-09-08-cxl-corner-pmon-refresh-plan.zh.md (Tasks 2 and 3).
# Two PURE modules of that campaign.  ccr_plan_test pins the 84-cell demand
# matrix and the 26-cell flush matrix against the frozen coverage csv files --
# the ds's named arithmetic trap is 96, from counting state I once per flusher
# when I has no holder.  ccr_stat_test pins the SIGNED background subtraction,
# the block-level t interval (five blocks = four degrees of freedom) and the
# three pre-registered verdicts.  No root, no FPGA, no counters.
PROG_ccr_plan_test_SRCS := tests/unit/ccr_plan_test.c \
                           src/experiments/cxl_corner_pmon_refresh/ccr_plan.c
$(eval $(call make_prog,ccr_plan_test))
TESTS += ccr_plan_test

# The HDM Host-Bias breakdown refresh's matrix generator.  It pins the nine
# plotted case strings against the figure's own PLOTTED list -- the join that
# lets a new run REPLACE a legacy pointer instead of being filed beside it --
# plus target_hdm, the plain/fenced split and the rsf_history ladder.
PROG_hhb_plan_test_SRCS := tests/unit/hhb_plan_test.c \
        src/experiments/hdm_host_bias_breakdown_refresh/hhb_plan.c \
        src/experiments/cxl_corner_pmon_refresh/ccr_plan.c
$(eval $(call make_prog,hhb_plan_test))
TESTS += hhb_plan_test

PROG_ccr_stat_test_SRCS := tests/unit/ccr_stat_test.c \
                           src/experiments/cxl_corner_pmon_refresh/ccr_stat.c
PROG_ccr_stat_test_LIBS := -lm
$(eval $(call make_prog,ccr_stat_test))
TESTS += ccr_stat_test

PROG_ccr_walk_test_SRCS := tests/unit/ccr_walk_test.c \
                           src/experiments/cxl_corner_pmon_refresh/ccr_walk.c \
                           src/experiments/cha_imc_bottleneck/gd_map.c \
                           $(PLAT_FULL_SRCS) $(PLAT_WALK_SRCS)
PROG_ccr_walk_test_LIBS := -lnuma -lm
$(eval $(call make_prog,ccr_walk_test))
TESTS += ccr_walk_test

PROG_tgen_prepare_test_SRCS := tests/unit/tgen_prepare_test.c $(DEV_TGEN_SRCS)
PROG_tgen_prepare_test_LIBS := -Wl,--wrap=avmm_mem_read64 -Wl,--wrap=avmm_mem_write64
$(eval $(call make_prog,tgen_prepare_test))
TESTS += tgen_prepare_test
# <<< cxl_corner_pmon_refresh END
