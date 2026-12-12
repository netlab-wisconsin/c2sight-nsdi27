# tests/smoke/module.mk — hardware / privileged smoke tests.
#
# These need root, and most need the CXL BAR armed. They are NOT part of
# `make check` (which must stay runnable with no hardware); run them by hand
# after a change that could plausibly affect the machine interface, and after
# any FPGA power cycle. doc/testing.md is the order to run them in.
#
# Every smoke test must express its verdict in its EXIT CODE, not only in
# printed numbers a human has to eyeball. A smoke test nobody can automate is
# a demo, not a test.
#
# tests/smoke/README.md is the per-test table: pass criterion, needs-root,
# needs-BAR-armed, and what to check first when one fails. It also records
# which tests are deliberately crash-only and why. Read it before adding a
# program here -- a new smoke test needs a row in that table.

PROG_avmm_test_SRCS := tests/smoke/avmm_test.c $(DEV_AVMM_SRCS)
$(eval $(call make_prog,avmm_test))
TESTS += avmm_test

PROG_tgen_test_SRCS := tests/smoke/tgen_test.c $(COH_CELL_SRCS)
PROG_tgen_test_LIBS := -lnuma
$(eval $(call make_prog,tgen_test))
TESTS += tgen_test

PROG_tgen_test_back2back_SRCS := tests/smoke/tgen_test_back2back.c $(DEV_TGEN_SRCS)
$(eval $(call make_prog,tgen_test_back2back))
TESTS += tgen_test_back2back

PROG_tgen_matrix_test_SRCS := tests/smoke/tgen_matrix_test.c $(DEV_TGEN_SRCS)
$(eval $(call make_prog,tgen_matrix_test))
TESTS += tgen_matrix_test

PROG_tgen_batch_timing_SRCS := tests/smoke/tgen_batch_timing.c $(DEV_TGEN_SRCS)
$(eval $(call make_prog,tgen_batch_timing))
TESTS += tgen_batch_timing

PROG_tgen_serial_batch_cmp_SRCS := tests/smoke/tgen_serial_batch_cmp.c $(DEV_TGEN_SRCS)
$(eval $(call make_prog,tgen_serial_batch_cmp))
TESTS += tgen_serial_batch_cmp

# Byte correctness for a device PARTIAL write (ds 2026-09-10 §5.1, gate
# G_MASK). The ONLY thing in this repo that reads the 64 bytes back: every
# other instrument counts completions or cycles, and a partial write that
# merged from stale memory instead of from the current holder passes all of
# them. Refuses a partial mask on a bitstream without TGEN_PW_ID, because
# there the strobe is dropped and every byte would match. Since 2026-09-11 it
# drives p1, p0 or both with per-port masks and proves an HDM PA before it
# sets target_hdm (ds 2026-09-11 §5), hence the HDM bundle.
PROG_pw_bytes_test_SRCS := tests/smoke/pw_bytes_test.c $(COHERENCE_LS_SRCS) \
                           $(DEV_HDM_SRCS) $(PLAT_CORE_SRCS) \
                           src/platform/plat_mem.c src/platform/plat_cpu.c \
                           src/platform/plat_cli.c
PROG_pw_bytes_test_LIBS := -lnuma
$(eval $(call make_prog,pw_bytes_test))
TESTS += pw_bytes_test

PROG_touch_device_memory_test_SRCS := tests/smoke/touch_device_memory_test.c
PROG_touch_device_memory_test_LIBS := -lnuma
$(eval $(call make_prog,touch_device_memory_test))
TESTS += touch_device_memory_test

PROG_hdm_discover_test_SRCS := tests/smoke/hdm_discover_test.c $(DEV_HDM_SRCS)
PROG_hdm_discover_test_LIBS := -lnuma
$(eval $(call make_prog,hdm_discover_test))
TESTS += hdm_discover_test

PROG_dcoh_probe_SRCS := tests/smoke/dcoh_probe.c $(COH_CELL_CLST_SRCS)
PROG_dcoh_probe_LIBS := -lnuma
$(eval $(call make_prog,dcoh_probe))
TESTS += dcoh_probe

PROG_plat_mem_test_SRCS := tests/smoke/plat_mem_test.c src/platform/plat_mem.c
PROG_plat_mem_test_LIBS := -lnuma
$(eval $(call make_prog,plat_mem_test))
TESTS += plat_mem_test

# The Tier 3a gate: discriminators on the L2 state construction. Root only —
# no FPGA, no BAR (device-free builds). Run after ANY edit to
# src/coherence/line_state.c and at every re-baseline.
PROG_line_state_test_SRCS := tests/smoke/line_state_test.c \
    $(COHERENCE_LS_SRCS) src/platform/plat_cpu.c $(PLAT_STATS_SRCS) \
    src/platform/plat_msr.c
PROG_line_state_test_LIBS := -lnuma
$(eval $(call make_prog,line_state_test))
TESTS += line_state_test

# The L2 measurement window, known-answer test: K forced DRAM reads must net
# ~1..3 TOR IA inserts/op, a spin-vs-spin null must net ~0. Root, no FPGA.
PROG_inst_test_SRCS := tests/smoke/inst_test.c $(COHERENCE_INST_SRCS) \
    $(PLAT_STATS_SRCS)
PROG_inst_test_LIBS := -lnuma
$(eval $(call make_prog,inst_test))
TESTS += inst_test

# --- bitstream 0x2026_0813_0359 bring-up gates -----------------------------
#
# The two programs that exercise what that image added and no earlier host
# binary can reach: the 45-counter BSTAT file and active-set pressure. Both
# share tests/smoke/tgen_smoke_common.h — the verdict idiom, the counter dump,
# and the RECOVERY LADDER, which is the part that must not exist twice.
#
# They take $(PLAT_FULL_SRCS) — the whole L0 bundle, hence -lnuma — and
# hdm_discover, which is NOT decoration: both expose a --node option, and an
# HDM address driven with target_hdm=0 wedges the DCOH MSHR past every reset
# (MEMORY.md §2 trap 3), so both refuse the HDM node by name before allocating.
#
# PLAT_FULL_SRCS rather than a hand-picked list because the BAR-armed gate is
# plat_preflight() (writes to stderr, records the COMMAND value into a
# manifest), NOT the deprecated include/util.h check_pcie_command() shim — and
# plat_preflight pulls plat_cpu / plat_msr / plat_report behind it. The bundle
# is the documented way to say "this program uses L0"; naming six files here
# would just be a copy of it that goes stale.
#
# Neither is in `make check`: they need root and the BAR armed. Run order and
# the exact commands are in tests/smoke/README.md.

PROG_tgen_bstat_smoke_SRCS := tests/smoke/tgen_bstat_smoke.c \
    $(DEV_TGEN_SRCS) $(DEV_HDM_SRCS) $(PLAT_FULL_SRCS)
PROG_tgen_bstat_smoke_LIBS := -lnuma
$(eval $(call make_prog,tgen_bstat_smoke))
TESTS += tgen_bstat_smoke

PROG_tgen_pressure_smoke_SRCS := tests/smoke/tgen_pressure_smoke.c \
    $(DEV_TGEN_SRCS) $(DEV_HDM_SRCS) $(PLAT_FULL_SRCS)
PROG_tgen_pressure_smoke_LIBS := -lnuma
$(eval $(call make_prog,tgen_pressure_smoke))
TESTS += tgen_pressure_smoke

# tgen_p0_only_test -- ONE question, answered in the exit code: will the RTL
# start a batch with PORT 0 armed and PORT 1 not?  ldir_sf_busy v2 puts device
# pressure on the HOST probe rows, where port 1 has nothing to do (ds
# 2026-08-21-ldir-sf-busy §8.5 step 7), and no host-side reasoning settles what
# the CSR does with a half-armed START_BOTH.  It also measures the FALLBACK
# shape in the same run, so one hardware run decides which path hi_dev.c takes.
# Same dependency bundle as the two smokes above, for the same reasons.
PROG_tgen_p0_only_test_SRCS := tests/smoke/tgen_p0_only_test.c \
    $(DEV_TGEN_SRCS) $(DEV_HDM_SRCS) $(PLAT_FULL_SRCS)
PROG_tgen_p0_only_test_LIBS := -lnuma
$(eval $(call make_prog,tgen_p0_only_test))
TESTS += tgen_p0_only_test

# prefetch_guard_test — the ONLY test of the restore path that keeps a shared
# machine from being left at MSR 0x1a4 = 0x2f. Needs root but NOT the BAR and
# NOT the FPGA: it writes one MSR on one cpu and puts it back, so it is safe
# to run at any time, including while the DIMMA1 question is open.
PROG_prefetch_guard_test_SRCS := tests/smoke/prefetch_guard_test.c \
    src/platform/plat_cpu.c src/platform/plat_msr.c src/platform/plat_ops.c \
    src/platform/plat_timer.c
$(eval $(call make_prog,prefetch_guard_test))
TESTS += prefetch_guard_test

# M2 of the TGEN walker (doc/specs/2026-08-22-device-cha-set-walker-test-ds.zh.md
# §4.3): eight rungs, all shadow except rung 6.  Needs root + the BAR armed +
# a bitstream with the walker (TGEN_WALK_ID != 0); needs NO map and NO PMON.
PROG_tgen_walk_shadow_test_SRCS := tests/smoke/tgen_walk_shadow_test.c \
    $(DEV_TGEN_SRCS) $(DEV_HDM_SRCS) $(PLAT_WALK_SRCS) $(PLAT_FULL_SRCS) \
    src/bandwidth/bw_alloc.c
PROG_tgen_walk_shadow_test_LIBS := -lnuma
$(eval $(call make_prog,tgen_walk_shadow_test))
TESTS += tgen_walk_shadow_test
