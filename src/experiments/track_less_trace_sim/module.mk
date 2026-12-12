# >>> tl_sim (C model) BEGIN -- owned by 2026-09-08-track-less-trace-sim-plan.zh.md
# src/experiments/track_less_trace_sim/module.mk — the Track-less trace-driven
# C model.  Plan: doc/specs/2026-09-08-track-less-trace-sim-plan.zh.md
# Design spec:  doc/specs/2026-09-08-track-less-trace-sim-ds.zh.md
#
# THIS FILE IS SHARED with the twin trace sheet
# (doc/specs/2026-09-08-track-less-trace-plan.zh.md), which owns the
# `# ---- trace half ----` section below.  Edit ONE section, never rewrite the
# whole file: the two halves are written independently.
#
# No hardware: L3 over plat_cli / plat_report / exp only.  Nothing here opens
# a device, reads an MSR or touches the BAR, so every target below runs in
# `make check` on a laptop.
TL_D := src/experiments/track_less_trace_sim
$(BUILD_DIR)/$(TL_D)/%.o: EXTRA_CFLAGS += -I$(TL_D)
$(BUILD_DIR)/tests/unit/tl_%.o: EXTRA_CFLAGS += -I$(TL_D)
$(BUILD_DIR)/tests/calibration/tl_%.o: EXTRA_CFLAGS += -I$(TL_D)

# One bundle, not eleven names: every unit test links the whole model, because
# the modules are layered (tl_engine over tl_host over tl_fifo ...) and a test
# that stubbed a lower layer would stop noticing when the two drift apart.
TL_CORE_SRCS := \
    $(TL_D)/tl_tick.c \
    $(TL_D)/tl_heap.c \
    $(TL_D)/tl_fifo.c \
    $(TL_D)/tl_trace.c \
    $(TL_D)/tl_trace_tlt.c \
    $(TL_D)/trace/tlt_format.c \
    $(TL_D)/trace/tlt_io.c \
    $(TL_D)/tl_addr.c \
    $(TL_D)/tl_predictor.c \
    $(TL_D)/tl_dcache.c \
    $(TL_D)/tl_profile.c \
    $(TL_D)/tl_flows.c \
    $(TL_D)/tl_host.c \
    $(TL_D)/tl_policy.c \
    $(TL_D)/tl_stats.c \
    $(TL_D)/tl_engine.c

# plat_addr_map.c carries the PMON measurement primitive, so it drags
# plat_pmon_cha / plat_cpu / the timing core the same way PLAT_WALK_SRCS does.
# Linked, never called: nothing here opens a device.
TL_TEST_DEPS := src/platform/plat_addr_map.c src/platform/plat_pmon_cha.c \
                src/platform/plat_cpu.c src/platform/plat_report.c $(PLAT_CORE_SRCS)

TL_PLAT_SRCS := $(PLAT_FULL_SRCS) src/platform/plat_addr_map.c
PROG_tl_sim_SRCS := $(TL_D)/tl_sim.c $(TL_CORE_SRCS) $(TL_PLAT_SRCS)
PROG_tl_sim_LIBS := -lnuma -lm -lzstd        # -lzstd: the tlt v1 reader (Task 16)
$(eval $(call make_prog,tl_sim))
TESTS += tl_sim
# <<< tl_sim (C model) END


# >>> trace half BEGIN -- owned by 2026-09-08-track-less-trace-plan.zh.md
# ---- trace half (doc/specs/2026-09-08-track-less-trace-plan.zh.md) ------
# Format library, QEMU plugin, trace tool, synthetic workload.  Nothing here
# touches the FPGA, PMON or MSRs; nothing needs root.  The plugin needs
# qemu-plugin.h from OUTSIDE the repo, so `tlt_plugin` is a phony target that
# is NOT in `all` and fails with a clear message when QEMU_PLUGIN_INC is unset.
TLT_D := $(TL_D)/trace
TLT_ROOT ?= $(CURDIR)/log/track_less_trace_sim
QEMU_PLUGIN_INC ?= $(TLT_ROOT)/toolchain
TLT_LIB_SRCS := $(TLT_D)/tlt_format.c $(TLT_D)/tlt_io.c

PROG_tlt_trace_tool_SRCS := $(TLT_D)/tlt_trace_tool.c $(TLT_D)/tlt_stats.c \
                            $(TLT_LIB_SRCS) src/platform/plat_cli.c
PROG_tlt_trace_tool_LIBS := -lzstd
$(eval $(call make_prog,tlt_trace_tool))
TESTS += tlt_trace_tool

PROG_tlt_synth_SRCS := $(TLT_D)/tlt_synth.c src/platform/plat_cli.c
$(eval $(call make_prog,tlt_synth))
TESTS += tlt_synth

# The one recipe in this tree, and it is here on purpose: make_prog links host
# executables from the shared non-PIC object cache in build/, and a QEMU plugin
# is neither (it is a -fPIC shared object built against a header that lives
# outside the repo).  Expressing it as a second make_prog variant would put a
# QEMU-only special case into build.mk that every other program would carry.
# One self-contained rule, kept out of `all`, is the smaller cost.
.PHONY: tlt_plugin
tlt_plugin: $(BIN_DIR)/libtlt_memtrace.so
$(BIN_DIR)/libtlt_memtrace.so: $(TLT_D)/tlt_memtrace.c $(TLT_LIB_SRCS) \
                               $(TLT_D)/tlt_format.h $(TLT_D)/tlt_io.h | $(BIN_DIR)
	@test -f $(QEMU_PLUGIN_INC)/qemu-plugin.h || { echo "tlt_plugin: $(QEMU_PLUGIN_INC)/qemu-plugin.h missing -- run trace plan Task 1 (QEMU_PLUGIN_INC=...)"; exit 1; }
	$(CC) -Wall -Wextra -O2 -std=gnu11 -D_GNU_SOURCE -shared -fPIC -fvisibility=hidden \
	    -I. -Iinclude -I$(QEMU_PLUGIN_INC) -o $@ $(filter %.c,$^) -lzstd
# <<< trace half END
