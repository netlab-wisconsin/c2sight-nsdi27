# src/experiments/dualport_bw/module.mk — is the TGEN's second AXI port real?
#
# One program, one question. It links the L1 traffic generator (for the two-port
# command path and the BSTAT counter file), hdm_discover (--node puts the
# power-cycle-only HDM/target_hdm trap one keystroke away, so the node is PROVED
# host-attached before a single byte is allocated), and the full L0 bundle
# because the BAR-armed gate is plat_preflight(), which pulls plat_cpu /
# plat_msr / plat_report behind it.
#
# PLAT_FULL_SRCS rather than a hand-picked file list: the bundle is the
# documented way to say "this program uses L0", and naming the individual files
# here would just be a copy of it that goes stale.
#
# Not in `make check`: it needs root, the BAR armed, and the FPGA. Its own
# README.md §3 has the run order.

PROG_dualport_bw_SRCS := src/experiments/dualport_bw/dualport_bw.c \
    $(DEV_TGEN_SRCS) $(DEV_HDM_SRCS) $(PLAT_FULL_SRCS)
PROG_dualport_bw_LIBS := -lnuma
$(eval $(call make_prog,dualport_bw))
TESTS += dualport_bw
