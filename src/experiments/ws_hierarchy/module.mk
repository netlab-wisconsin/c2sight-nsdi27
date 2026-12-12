# src/experiments/ws_hierarchy/module.mk -- the hierarchy ladder's host
# latency probe. Design spec: doc/specs/2026-09-03-ws-hierarchy-ds.zh.md.
#
# The other three arms of the experiment need no new binary: device latency
# and the all-core bandwidth ladder are bin/bw_run (--serialize and the
# --share-window mode added for this experiment), and the device bandwidth
# ladder is the frozen dualport_rerun F3 run.
#
# plat_pmon_imc.c is NOT in PLAT_FULL_SRCS (the per-box iMC reader), so it is
# named here for the cas_rd witness.

WSH_D := src/experiments/ws_hierarchy

PROG_ws_lat_probe_SRCS := $(WSH_D)/ws_lat_probe.c $(WSH_D)/wsh_ring.c \
    $(PLAT_FULL_SRCS) src/platform/plat_pmon_imc.c
PROG_ws_lat_probe_LIBS := -lnuma
$(eval $(call make_prog,ws_lat_probe))
TESTS += ws_lat_probe
