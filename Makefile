#############################################################################
# Makefile — host side of the CXL cache-coherence test platform
# Author: Peichen Guo <pguo36@wisc.edu>
#############################################################################
# This file contains NO per-program rules. Every program is declared in its
# own directory's module.mk; the compile and link machinery is in build.mk;
# the shared per-layer source bundles are in src/layers.mk.
#
#   make            build the operational binaries        -> bin/
#   make tests      build the experiments and test binaries
#   make check      build everything, then run every check that needs
#                   NEITHER root NOR the FPGA. Must be green on a fresh clone.
#   make <name>     build one program by name
#   make clean
#
# Adding a program: put PROG_<name>_SRCS / PROG_<name>_LIBS and one
# $(eval $(call make_prog,<name>)) in that directory's module.mk, then append
# the name to BINS (an operational tool) or TESTS (everything else). Nothing
# in this file changes.
#
# Architecture and layout: src/README.md.  Running things: doc/testing.md.

# --- toolchain ---------------------------------------------------------------
CC       := gcc
CFLAGS   := -Wall -Wextra -O2 -std=c11 -D_GNU_SOURCE -MMD -MP \
            -I. -Iinclude -pthread $(EXTRA_CFLAGS)
LDFLAGS  := -pthread

BIN_DIR   := bin
BUILD_DIR := build

# BINS  = operational tools (they produce no measurement data).
# TESTS = experiments, smoke tests, unit tests, calibrations.
# Both are appended to by the module.mk files below.
BINS  :=
TESTS :=

# --- build machinery ---------------------------------------------------------
# Order is load-bearing:
#   build.mk    defines make_prog / obj_of, used by every module.mk
#   layers.mk   defines the $(PLAT_*) / $(DEV_*) / $(COH_*) source bundles,
#               which module.mk files expand IMMEDIATELY -- so it must come
#               before them, or a program silently links with objects missing
#   module.mk   the per-directory declarations
# All three must be read BEFORE the first target, because `all:` and `tests:`
# expand their prerequisite lists at the point the rule is read.
include build.mk
include src/layers.mk
-include $(wildcard src/*/module.mk src/*/*/module.mk tests/*/module.mk)

.PHONY: all
all: $(addprefix $(BIN_DIR)/,$(BINS))

.PHONY: tests
tests: $(addprefix $(BIN_DIR)/,$(TESTS))

# Allow `make clst_monitor` / `make avmm_test` etc.
.PHONY: $(BINS) $(TESTS)
$(BINS) $(TESTS): %: $(BIN_DIR)/%

# --- check -------------------------------------------------------------------
# One-click verification with NO root and NO FPGA. That constraint is the
# definition of this target, not an aspiration: a check that needs the machine
# is a check nobody runs. The measurements themselves are in doc/testing.md.
.PHONY: check
# The path1 c2c core map, in one place because make check and the runner must
# not drift: 16 socket-1 issuers, 16 holders per socket, no SMT sibling shared
# between the two sets (cpu48's sibling is 112, cpu32's is 96).
BW_C2C_ISSUERS := 48,49,50,51,52,53,54,55,56,57,58,59,60,61,62,63
BW_C2C_HOLD1   := host_dirty_split:16:32,33,34,35,36,37,38,39,40,41,42,43,44,45,46,47
BW_C2C_HOLD0   := host_dirty_split:16:0,1,2,3,4,5,6,7,8,9,10,11,12,13,14,15

# Planning uses the original two-socket reachability matrix with a synthetic
# epoch. It must never be selected by a live run.
IMC_DRY_MAP := --map-in results/addr_map_cha_20260821/nail/addr_map.txt --mapping-json tests/unit/data/imc/mapping.json --reach-csv tests/unit/data/imc/reachability.csv

check: all tests
	@echo "== doc link check =="
	python3 scripts/check_doc_links.py --root .
	@echo "== python unit tests =="
	PYTHONPATH=python python3 -m pytest tests/unit -q
	@echo "== python analysis tests (in-tree, next to what they test) =="
	python3 -m pytest python -q
	@echo "== L0 platform unit tests =="
	./$(BIN_DIR)/plat_stats_test
	./$(BIN_DIR)/plat_cli_test
	./$(BIN_DIR)/plat_report_test
	./$(BIN_DIR)/plat_cpu_test
	./$(BIN_DIR)/plat_pmon_cha_test
	./$(BIN_DIR)/plat_pmon_cha_filter_test
	./$(BIN_DIR)/addr_map_hi_test
	./$(BIN_DIR)/plat_walk_test
	./$(BIN_DIR)/hbl_fam_test
	./$(BIN_DIR)/exp_test
	./$(BIN_DIR)/corner_test
	@echo "== L1 device ABI mirror unit tests =="
	./$(BIN_DIR)/tgen_abi_test
	./$(BIN_DIR)/tgen_split_test
	./$(BIN_DIR)/trace_decode_test
	./$(BIN_DIR)/hdm_drain_test
	@echo "== experiment logic unit tests =="
	./$(BIN_DIR)/host_leaves_test
	./$(BIN_DIR)/bw_stats_test
	./$(BIN_DIR)/bw_repeat_frame_test
	./$(BIN_DIR)/bw_pmon_group_test
	./$(BIN_DIR)/bw_pmon_sfb_test
	./$(BIN_DIR)/hi_chain_test
	./$(BIN_DIR)/wsh_ring_test
	./$(BIN_DIR)/hi_window_test
	./$(BIN_DIR)/hi_plan_test
	./$(BIN_DIR)/hi_interf_test
	./$(BIN_DIR)/hi_pair_test
	./$(BIN_DIR)/hi_sfb_test
	./$(BIN_DIR)/hi_cover_test
	./$(BIN_DIR)/hi_redirty_test
	./$(BIN_DIR)/hi_pair_shared_test
	./$(BIN_DIR)/sfl_walk_test
	./$(BIN_DIR)/cha_sieve_test
	./$(BIN_DIR)/sf_evict_ack_test
	./$(BIN_DIR)/maskscan_rank_test
	./$(BIN_DIR)/hitme_steps_test
	./$(BIN_DIR)/setcount_enum_test
	./$(BIN_DIR)/am_tier_test
	./$(BIN_DIR)/am_xstruct_test
	./$(BIN_DIR)/dcoh_geom_test
	./$(BIN_DIR)/ipm_map_test
	./$(BIN_DIR)/gd_map_test
	./$(BIN_DIR)/gd_plan_test
	./$(BIN_DIR)/hs_plan_test
	./$(BIN_DIR)/db_plan_test
	./$(BIN_DIR)/rw_plan_test
	./$(BIN_DIR)/plat_pace_test
	./$(BIN_DIR)/rswb_plan_test
	./$(BIN_DIR)/rswb_warm_test
	./$(BIN_DIR)/rswb_pool_test
	./$(BIN_DIR)/ou_plan_test
	./$(BIN_DIR)/ou_press_test
	./$(BIN_DIR)/ou_pmon_math_test
	./$(BIN_DIR)/plat_pmon_upi_test
	./$(BIN_DIR)/line_state_plan_test
	./$(BIN_DIR)/ccr_plan_test
	./$(BIN_DIR)/ccr_stat_test
	./$(BIN_DIR)/hhb_plan_test
	@echo "== track_less_trace_sim unit tests (offline C model) =="
	./$(BIN_DIR)/tl_tick_test
	./$(BIN_DIR)/tl_heap_test
	./$(BIN_DIR)/tl_fifo_test
	./$(BIN_DIR)/tl_trace_test
	./$(BIN_DIR)/tl_addr_test
	./$(BIN_DIR)/tl_predictor_test
	./$(BIN_DIR)/tl_dcache_test
	./$(BIN_DIR)/tl_profile_test
	./$(BIN_DIR)/tl_flows_test
	./$(BIN_DIR)/tl_host_test
	./$(BIN_DIR)/tl_engine_test
	@echo "== tl_sim dry-run + a 3-access replay (offline model, no hardware) =="
	./$(BIN_DIR)/tl_sim --dry-run --profile src/experiments/track_less_trace_sim/profiles/v1_ideal \
	    --trace-synth 'R 0x1000 8' --policy c --home LS --cache-bytes 65536 --rate 400000000 \
	    --out-dir /tmp/tl_check_dry
	@# ideal_device is the flag that separates the main matrix from the
	@# calibration profile: v1_ideal must have dev_lookup = dev_install = 0,
	@# or every latency in the run carries this DCOH's install cost.
	grep -q '"ideal_device": true' /tmp/tl_check_dry/manifest.json
	./$(BIN_DIR)/tl_sim --profile src/experiments/track_less_trace_sim/profiles/v1_ideal \
	    --trace-synth 'R 0x1000 8\nW 0x1040 64\nR 0x1000 8' --policy c --home LS \
	    --cache-bytes 65536 --rate 400000000 --out-dir /tmp/tl_check_run
	grep -q 'issued_accesses.count' /tmp/tl_check_run/result.csv
	@# A run whose self-check failed must not exit 0 -- the gate is the exit
	@# status, not a line in report.txt that nobody greps.
	grep -q '"selfcheck_pass": true' /tmp/tl_check_run/manifest.json
	@# Task 16: the tlt v1 reader on the hand-checkable sample directory -- gate 1
	@# must be filled by the loader, and the producer's manifest copied byte for byte.
	./$(BIN_DIR)/tl_sim --profile src/experiments/track_less_trace_sim/profiles/v1_ideal \
	    --trace tests/unit/data/tlt_sample --policy c --home LS --cache-bytes 65536 --rate 400000000 \
	    --out-dir /tmp/tl_check_trace
	grep -q '"trace_gate1": true' /tmp/tl_check_trace/manifest.json
	test -s /tmp/tl_check_trace/raw/trace_manifest.json
	@echo "== track_less_trace_sim (trace half) unit tests =="
	./$(BIN_DIR)/tlt_format_test
	./$(BIN_DIR)/tlt_io_test
	@echo "== osb_upi_bwlat dry-run smoke (matrix, window order, event tables) =="
	./$(BIN_DIR)/osb_upi_bwlat_probe --dry-run --map-in /tmp/no_such_map \
	    --dirs off,fwd,rev,bidir --regimes gdir,hitme \
	    --rates parked,unpaced --passes O,Q --reps 1 --out-dir /tmp/ou_check
	@# The matrix, not just a parse: (1 off rung + 3 dirs x 2 rungs) x 2
	@# passes x 2 regimes = 28 cells. gdir and hitme must be ADJACENT --
	@# exposed_gdir_ns is their difference, so anything that drifts between
	@# them lands in the headline.
	grep -q '"cells": 28' /tmp/ou_check/manifest.json
	@# schema v2 = the peer-memory cold-read campaign. v1 was the retired
	@# clean-E forward, and several v2 columns keep a v1-shaped name while
	@# reading the OTHER socket's counter -- so a run that wrote v1 rows from
	@# v2 code would parse and point the wrong way.
	grep -q '"schema_version": 2' /tmp/ou_check/manifest.json
	@# SIXTEEN readers per direction, not eight. Eight is what the previous
	@# campaign used and why it could not load the link.
	grep -q '"fwd_readers": 16' /tmp/ou_check/manifest.json
	grep -q '"rev_readers": 16' /tmp/ou_check/manifest.json
	@# The dry run must state BOTH pool sieves and say they are judged on
	@# different sides -- `rev` on the home CHA, `fwd` on the requester-side
	@# proxy CHA. Getting these two the same way round is the failure that
	@# would give H1 ("fwd is the sensitive direction") a false positive.
	./$(BIN_DIR)/osb_upi_bwlat_probe --dry-run --map-in /tmp/no_such_map \
	    --out-dir /tmp/ou_check3 | grep -q 'sieve: requester-side (S1) CHA not in {15, 31}'
	./$(BIN_DIR)/osb_upi_bwlat_probe --dry-run --map-in /tmp/no_such_map \
	    --out-dir /tmp/ou_check3 | grep -q 'sieve: home-side (S1) CHA not in {15, 31}'
	@# Every flag of the retired clean-E class must REFUSE and name its
	@# replacement. Parsing one and ignoring it would run the defaults and
	@# return a plausible number for a configuration nobody asked for.
	! ./$(BIN_DIR)/osb_upi_bwlat_probe --dry-run --map-in /tmp/no_such_map \
	    --press-node 0 --out-dir /tmp/ou_bad 2>/dev/null
	! ./$(BIN_DIR)/osb_upi_bwlat_probe --dry-run --map-in /tmp/no_such_map \
	    --press-lines-per-holder 24576 --out-dir /tmp/ou_bad 2>/dev/null
	! ./$(BIN_DIR)/osb_upi_bwlat_probe --dry-run --map-in /tmp/no_such_map \
	    --probe-ops 128 --out-dir /tmp/ou_bad 2>/dev/null
	@# The UPI encodings are printed so a manifest reader can check them
	@# against the uncore guide without rebuilding: NON_DATA is 0x97, a value
	@# with bit 7 set, and a packer that spilled it into the ext umask field
	@# would program a different event and still return a plausible number.
	./$(BIN_DIR)/osb_upi_bwlat_probe --dry-run --map-in /tmp/no_such_map \
	    --out-dir /tmp/ou_check2 | grep -q 'txl_non_data .* config 0x9702'
	@# `off` has no rate axis. Without a parked rung it must REFUSE, not
	@# quietly run the parked arm at a fractional rung.
	! ./$(BIN_DIR)/osb_upi_bwlat_probe --dry-run --map-in /tmp/no_such_map \
	    --dirs off,fwd --rates unpaced --out-dir /tmp/ou_bad 2>/dev/null
	@# A repeated rung would enter every fit twice as two independent x
	@# points that are the same measurement.
	! ./$(BIN_DIR)/osb_upi_bwlat_probe --dry-run --map-in /tmp/no_such_map \
	    --rates parked,0.5,0.500 --out-dir /tmp/ou_bad 2>/dev/null
	@echo "== hitme_s1_batch dry-run smoke (frozen CSV schema, role table, refusals) =="
	./$(BIN_DIR)/hitme_s1_batch_probe --dry-run --phase 0 --paths IntraC \
	    --cha-x 15 --cha-y 0 --victim-set 1024 --out-dir /tmp/hs_check
	grep -q '"victim-set": 1024' /tmp/hs_check/manifest.json
	grep -q '"schema_ncol": 64' /tmp/hs_check/manifest.json
	@# Every role's package is a hard refusal, not a silent rebind: a role
	@# quietly moved to the other package turns `Intra` into `Inter` with no
	@# column changing.
	! ./$(BIN_DIR)/hitme_s1_batch_probe --dry-run --cpu-probe 4 \
	    --out-dir /tmp/hs_check_bad 2>/dev/null
	! ./$(BIN_DIR)/hitme_s1_batch_probe --dry-run --cpu-s1 0,1 \
	    --out-dir /tmp/hs_check_bad 2>/dev/null
	! ./$(BIN_DIR)/hitme_s1_batch_probe --dry-run --victim-set 9999 \
	    --out-dir /tmp/hs_check_bad 2>/dev/null
	@# No role on a package's first cpu: every CHA counter read on that
	@# package IPIs it. Measured 2026-08-28 -- with the builder on cpu 32 the
	@# probe census floor carried 4.8 HitMe hits per op.
	! ./$(BIN_DIR)/hitme_s1_batch_probe --dry-run --cpu-b1 32 \
	    --out-dir /tmp/hs_check_bad 2>/dev/null
	! ./$(BIN_DIR)/hitme_s1_batch_probe --dry-run --cpu-s0 0,1,2,3,4,5,6,7 \
	    --out-dir /tmp/hs_check_bad 2>/dev/null
	@# slot k of both sides owns the same lines, so the two lists must match
	! ./$(BIN_DIR)/hitme_s1_batch_probe --dry-run --cpu-s1 37,38 --cpu-s0 1,2,3 \
	    --out-dir /tmp/hs_check_bad 2>/dev/null
	@echo "== cacheline_state_latency --m-construct dry-run smoke (plan line + four refusals) =="
	./$(BIN_DIR)/cacheline_state_latency --dry-run --home S1 --start-node S0 --start-state M \
	    --op-node S1 --op R --op-cpu 36 --cpu-s0 2 --cpu-s1 34 --m-construct fwd \
	    --out-dir /tmp/csl_check | grep -q 'PLAN m_construct=fwd pre_store_cpu=34'
	./$(BIN_DIR)/cacheline_state_latency --dry-run --home S1 --start-node S0 --start-state M \
	    --op-node S1 --op R --out-dir /tmp/csl_check | grep -q 'PLAN m_construct=dram pre_store_cpu=-1'
	@# fwd needs: an M start state, a host start node, a host-DRAM home, start_node != home.
	@# Each is a refusal (rc=2), never a silent fallback to dram -- a fallback would
	@# report a HitMe-miss cell under a hit label.
	! ./$(BIN_DIR)/cacheline_state_latency --dry-run --home S1 --start-node S0 --start-state E \
	    --op-node S1 --op R --m-construct fwd --out-dir /tmp/csl_check 2>/dev/null
	! ./$(BIN_DIR)/cacheline_state_latency --dry-run --home S1 --start-node CXL --start-state M \
	    --op-node S1 --op R --m-construct fwd --out-dir /tmp/csl_check 2>/dev/null
	! ./$(BIN_DIR)/cacheline_state_latency --dry-run --home HDM --start-node S0 --start-state M \
	    --op-node CXL --op R --m-construct fwd --out-dir /tmp/csl_check 2>/dev/null
	! ./$(BIN_DIR)/cacheline_state_latency --dry-run --home S1 --start-node S1 --start-state M \
	    --op-node S1 --op R --m-construct fwd --out-dir /tmp/csl_check 2>/dev/null
	@echo "== python sweeper selftests =="
	python3 python/bandwidth/bw_sweep.py --selftest
	python3 python/experiments/cacheline_latency/cacheline_state_lat_sweep.py --selftest
	python3 python/experiments/device_flush/flush_walk_sweep.py --selftest
	python3 python/experiments/host_queueing/host_device_queueing.py --selftest
	python3 python/experiments/imc_pa_mapping/fit_imc_map.py --selftest
	python3 python/experiments/cha_imc_bottleneck/run_cha_imc_bottleneck.py --selftest
	python3 python/experiments/cha_imc_bottleneck/reduce_cha_imc_bottleneck.py --selftest
	python3 python/experiments/dram_bwlat/run_dram_bwlat.py --selftest
	python3 python/experiments/dram_bwlat/reduce_dram_bwlat.py --selftest
	@echo "== cha_imc_bottleneck legacy InterC: pure selftest + dry-run smoke =="
	./$(BIN_DIR)/cha_imc_bottleneck_probe --selftest
	./$(BIN_DIR)/cha_imc_bottleneck_probe --dry-run $(IMC_DRY_MAP) --rows SS,DS --rungs parked,unpaced \
	    --arena-mib 512 --out-dir /tmp/gdd_check
	grep -q '"rows": "SS,DS"' /tmp/gdd_check/manifest.json
	grep -q '"imc_terms_used": "8,14,22|8,11,17,25"' /tmp/gdd_check/manifest.json
	grep -q '"companion_cha_n"' /tmp/gdd_check/manifest.json
	head -1 /tmp/gdd_check/result.csv | grep -q '^schema_version,run_id,git_sha,'
	! ./$(BIN_DIR)/cha_imc_bottleneck_probe --dry-run $(IMC_DRY_MAP) --imc-terms '8,14,22' \
	    --out-dir /tmp/gdd_check_bad 2>/dev/null
	! ./$(BIN_DIR)/cha_imc_bottleneck_probe --dry-run $(IMC_DRY_MAP) --pool-page 4K \
	    --out-dir /tmp/gdd_check_bad 2>/dev/null
	! ./$(BIN_DIR)/cha_imc_bottleneck_probe --dry-run $(IMC_DRY_MAP) --pool-cha-y 20 \
	    --out-dir /tmp/gdd_check_bad 2>/dev/null
	@echo "== dram_rw_bwlat: pure selftest, dry run, and the refusals =="
	./$(BIN_DIR)/dram_rw_bwlat_probe --selftest
	./$(BIN_DIR)/dram_rw_bwlat_probe --dry-run $(IMC_DRY_MAP) --figures path2 \
	    --probe-dirs read,write --pressure-dirs read,write \
	    --passes base,queue_read,queue_write,deep \
	    --rates parked,0.50 --arena-mib 512 \
	    --out-dir /tmp/rwb_check
	grep -q '"figures": "path2"' /tmp/rwb_check/manifest.json
	grep -q '"probe_dirs": "read,write"' /tmp/rwb_check/manifest.json
	grep -q '"pressure_dirs": "read,write"' /tmp/rwb_check/manifest.json
	grep -q '"pmon_passes": "base,queue_read,queue_write,deep"' /tmp/rwb_check/manifest.json
	grep -q '"experiment_id": "dram_rw_bwlat.p24.v4"' /tmp/rwb_check/manifest.json
	grep -q '"rw_schema_version": 5' /tmp/rwb_check/manifest.json
	grep -q '"press_group"' /tmp/rwb_check/manifest.json
	grep -q '"common_cha_n_s1"' /tmp/rwb_check/manifest.json
	@# The four probes' requested opcodes are on the record, and the device
	@# write one is WOWrInvF -- WrCur is a CXL 3.0 opcode this CXL 1.1/2.0 IP
	@# cannot emit (doc/fpga_spec.md 4.7), so no artifact may name it.
	grep -q '"probe_opcode_requested_devwrite": "WOWrInvF"' /tmp/rwb_check/manifest.json
	grep -q '"probe_opcode_requested_hostwrite": "clflush_writeback"' /tmp/rwb_check/manifest.json
	grep -q '"probe_completion_devwrite": "wowrinvf_barrier"' /tmp/rwb_check/manifest.json
	! grep -q 'WrCur' /tmp/rwb_check/manifest.json
	@# An opcode nobody captured stays EMPTY. Defaulting it to the requested
	@# name would make G_PROBE_OPCODE compare a string with itself.
	grep -q '"probe_opcode_observed_devwrite": ""' /tmp/rwb_check/manifest.json
	head -1 /tmp/rwb_check/result.csv | grep -q '^experiment,rw_schema_version,panel,figure,probe_dir,pressure_dir,line_id,'
	head -1 /tmp/rwb_check/result.csv | grep -q ',x_witness,'
	head -1 /tmp/rwb_check/result.csv | grep -q ',pressure_requester_socket,'
	head -1 /tmp/rwb_check/result.csv | grep -q ',probe_own_cas_sel,'
	head -1 /tmp/rwb_check/result.csv | grep -q ',curve_admitted,pmon_admitted$$'
	@# rev 1's one ambiguous column name must not come back: it meant the
	@# PRESSURE's direction and would now read as either axis.
	! head -1 /tmp/rwb_check/result.csv | grep -q 'traffic_dir'
	@# --figures path2 selects the S1-home paths only, so InterC/InterCD are
	@# dropped by name and the run never builds a socket-0 pool.
	./$(BIN_DIR)/dram_rw_bwlat_probe --dry-run $(IMC_DRY_MAP) --figures path2 \
	    --out-dir /tmp/rwb_check2 >/tmp/rwb_check2.log 2>&1
	grep -q 'InterC belongs to figure path4' /tmp/rwb_check2.log
	@# The withdrawn design's vocabulary (ds 11) must not parse at all.
	! ./$(BIN_DIR)/dram_rw_bwlat_probe --dry-run $(IMC_DRY_MAP) --figures path3 \
	    --out-dir /tmp/rwb_bad 2>/dev/null
	! ./$(BIN_DIR)/dram_rw_bwlat_probe --dry-run $(IMC_DRY_MAP) --imc-rels mixed \
	    --out-dir /tmp/rwb_bad 2>/dev/null
	! ./$(BIN_DIR)/dram_rw_bwlat_probe --dry-run $(IMC_DRY_MAP) --imc-rels SS \
	    --out-dir /tmp/rwb_bad 2>/dev/null
	! ./$(BIN_DIR)/dram_rw_bwlat_probe --dry-run $(IMC_DRY_MAP) --probe-dirs rdwr \
	    --out-dir /tmp/rwb_bad 2>/dev/null
	! ./$(BIN_DIR)/dram_rw_bwlat_probe --dry-run $(IMC_DRY_MAP) --pressure-dirs rdwr \
	    --out-dir /tmp/rwb_bad 2>/dev/null
	@# rev 1's flag is GONE rather than aliased: it named the pressure's
	@# direction, and a script that still passes it must get a hard error
	@# instead of a silently halved matrix.
	! ./$(BIN_DIR)/dram_rw_bwlat_probe --dry-run $(IMC_DRY_MAP) --traffic-dirs read \
	    --out-dir /tmp/rwb_bad 2>/dev/null
	@# WrCur cannot be observed on this IP, so a capture claiming it is a
	@# mislabelled capture and the run refuses to start.
	! ./$(BIN_DIR)/dram_rw_bwlat_probe --dry-run $(IMC_DRY_MAP) \
	    --opcode-observed devwrite=WrCur --out-dir /tmp/rwb_bad 2>/dev/null
	@# Without `base` there is no CAS, so no x axis and nothing for the queue
	@# passes' anchors to be matched against.
	! ./$(BIN_DIR)/dram_rw_bwlat_probe --dry-run $(IMC_DRY_MAP) --passes queue_read \
	    --out-dir /tmp/rwb_bad 2>/dev/null
	! ./$(BIN_DIR)/dram_rw_bwlat_probe --dry-run $(IMC_DRY_MAP) --probe-paths LH-HDM \
	    --out-dir /tmp/rwb_bad 2>/dev/null
	@# A path that belongs to NO selected figure leaves nothing to run.
	! ./$(BIN_DIR)/dram_rw_bwlat_probe --dry-run $(IMC_DRY_MAP) --figures path2 \
	    --probe-paths InterC,InterCD --out-dir /tmp/rwb_bad 2>/dev/null
	@# The two panels must share one pacing token, so a group above the write
	@# ceiling is refused rather than silently applied to the read arm only.
	! ./$(BIN_DIR)/dram_rw_bwlat_probe --dry-run $(IMC_DRY_MAP) --press-group 256 \
	    --out-dir /tmp/rwb_bad 2>/dev/null
	@# The probe core may not also be a pressure worker.
	! ./$(BIN_DIR)/dram_rw_bwlat_probe --dry-run $(IMC_DRY_MAP) --probe-cpu 44 \
	    --out-dir /tmp/rwb_bad 2>/dev/null
	@# A pressure cpu list on the wrong package is the failure RW_G_TOPOLOGY
	@# exists for, and it is caught before any pool is built.
	! ./$(BIN_DIR)/dram_rw_bwlat_probe --dry-run $(IMC_DRY_MAP) --press-cpus-s1 12-27 \
	    --out-dir /tmp/rwb_bad 2>/dev/null
	python3 -m pytest tests/unit/test_dram_bwlat_frozen_data.py \
	    tests/unit/test_dram_rw_bwlat_csv_schema.py -q
	@# The four-line contract (ds 3.1) lives in the frozen figure data, and the
	@# way a retracted design comes back is as a string in a table. This test
	@# needs neither matplotlib nor numpy -- it reads CSV and JSON, and skips
	@# the page-size checks when poppler is absent.
	python3 -m pytest doc/writing/plots/mod_imc/test_plot_path24_rw.py \
	    doc/writing/plots/mod_imc/test_plot_probe_pressure.py -q
	python3 python/experiments/dram_rw_bwlat/run_dram_rw_bwlat.py --selftest
	python3 python/experiments/dram_rw_bwlat/reduce_dram_rw_bwlat.py --selftest
	@echo "== dram_bwlat: pure selftest + dry-run smoke + the refusals =="
	./$(BIN_DIR)/dram_bwlat_probe --selftest
	./$(BIN_DIR)/dram_bwlat_probe --dry-run $(IMC_DRY_MAP) --paths IntraC,InterC \
	    --rates parked,0.50 --arena-mib 512 --out-dir /tmp/dbw_check
	grep -q '"paths": "IntraC,InterC"' /tmp/dbw_check/manifest.json
	grep -q '"imc_terms_used": "8,14,22|8,11,17,25"' /tmp/dbw_check/manifest.json
	grep -q '"imc_box_m": 2' /tmp/dbw_check/manifest.json
	grep -q '"common_cha_n_s1"' /tmp/dbw_check/manifest.json
	grep -q '"schema_version": 3' /tmp/dbw_check/manifest.json
	head -1 /tmp/dbw_check/result.csv | grep -q '^schema_version,run_id,logical_cell_id,'
	head -1 /tmp/dbw_check/result.csv | grep -q ',imc_rel,'
	! head -1 /tmp/dbw_check/result.csv | grep -q 'loc_rel'
#	Every knob with no defensible default REFUSES rather than falling back:
#	the sibling experiment's placement tokens, a (M,D) pair whose halves do
#	not overlap (which would leave a one-CHA set), a 4 KiB arena, and an
#	imc term set that is not the verified one.
	! ./$(BIN_DIR)/dram_bwlat_probe --dry-run $(IMC_DRY_MAP) --rels SS \
	    --out-dir /tmp/dbw_check_bad 2>/dev/null
	! ./$(BIN_DIR)/dram_bwlat_probe --dry-run $(IMC_DRY_MAP) --paths DS \
	    --out-dir /tmp/dbw_check_bad 2>/dev/null
	! ./$(BIN_DIR)/dram_bwlat_probe --dry-run $(IMC_DRY_MAP) --imc-box-d 4 \
	    --out-dir /tmp/dbw_check_bad 2>/dev/null
	! ./$(BIN_DIR)/dram_bwlat_probe --dry-run $(IMC_DRY_MAP) --pool-page 4K \
	    --out-dir /tmp/dbw_check_bad 2>/dev/null
	! ./$(BIN_DIR)/dram_bwlat_probe --dry-run $(IMC_DRY_MAP) --imc-terms '8,14,22' \
	    --out-dir /tmp/dbw_check_bad 2>/dev/null
	! ./$(BIN_DIR)/dram_bwlat_probe --dry-run $(IMC_DRY_MAP) --rates 2.0 \
	    --out-dir /tmp/dbw_check_bad 2>/dev/null
	! ./$(BIN_DIR)/dram_bwlat_probe --dry-run $(IMC_DRY_MAP) --press-cpus-s1 36,44-58 \
	    --out-dir /tmp/dbw_check_bad 2>/dev/null
	@echo "== rsf_ws_bwlat: dry-run smoke + the refusals =="
	./$(BIN_DIR)/rsf_ws_bwlat_probe --dry-run --mode ac --op read \
	    --lowrate-ops-s 1e8 --out-dir /tmp/rswb_check
	grep -q '"schema_version": 6' /tmp/rswb_check/manifest.json
	grep -q '"page_policy": "2M"' /tmp/rswb_check/manifest.json
	grep -q '"worker_floor"' /tmp/rswb_check/manifest.json
	head -1 /tmp/rswb_check/result.csv | grep -q '^schema_version,run_id,logical_cell_id,pass_id,'
	head -1 /tmp/rswb_check/result.csv | grep -q ',counter_blind,reject_reason,'
#	ds rev 2's tail: the two bandwidth metrics and the split's own verdict.
#	`uniform_perf_admitted` is the ONLY column a main-line panel may select on,
#	so a schema that silently lost it would put the wrong points on the figure.
	head -1 /tmp/rswb_check/result.csv | grep -q ',uniform_progress_line_gbps,'
	head -1 /tmp/rswb_check/result.csv | grep -q ',uniform_perf_admitted,split_admitted,pool_split,'
	head -1 /tmp/rswb_check/result.csv | grep -q ',worker_balance_no_sampler,'
#	G_RATE judges the UNIFORM-progress bins, not the aggregate's (ds rev 2 4.4).
#	The aggregate is bursty by construction under the epoch-lead credit.
	head -1 /tmp/rswb_check/result.csv | grep -q ',uniform_rate_bin_cv'
#	Schema 4, the 2026-08-29 queue-load patch: the `B-relative` arm's tail.
#	`queue_arm` is what keeps the two queue arms from being merged into one
#	median, and `load_saturated` is the column that lets a rung at or above the
#	row's own ceiling be a RESULT rather than a rejected cell.
	head -1 /tmp/rswb_check/result.csv | grep -q ',queue_arm,own_ceiling_mops,target_fraction,achieved_fraction,'
	head -1 /tmp/rswb_check/result.csv | grep -q ',load_saturated,queue_load_admitted,sample_worker_index,s0_tor_ipq_per_s'
#	Schema 6, the 2026-09-11 fixed-rate rerun: the `fixed` mode's tail. The
#	probe writes these three empty; reduce.py classifies them against the same
#	run's balanced_unpaced ceiling. (There is no schema 5.)
	head -1 /tmp/rswb_check/result.csv | grep -q ',fixed_admitted,fixed_saturated,ceiling_ref_mops'
#	An A/C run is on NEITHER queue arm and must say so.
	grep -q '"queue_arm": "na"' /tmp/rswb_check/manifest.json
	@echo "== rsf_ws_bwlat: the BR relative queue arm =="
#	The BR dry run must print the six own ceilings, each row's absolute targets,
#	the sampler mapping and the cell count (patch section 8's completion
#	condition). --br-ceilings is what makes that printable with no hardware.
	./$(BIN_DIR)/rsf_ws_bwlat_probe --dry-run --mode br --op read \
	    --br-ceilings 12,10,8,40,30,25 --out-dir /tmp/rswb_check_br
	grep -q '"queue_arm": "relative"' /tmp/rswb_check_br/manifest.json
	grep -q '"relative_target_fractions": "0.05|0.10|0.25|0.50|0.70|0.85|0.95|1.00|1.05|1.15"' /tmp/rswb_check_br/manifest.json
	grep -q '"calibration_min_admitted": 3' /tmp/rswb_check_br/manifest.json
	grep -q '"own_ceilings_supplied": true' /tmp/rswb_check_br/manifest.json
	grep -qE 'own_ceiling +12\.00 Mops' /tmp/rswb_check_br/report.txt
	grep -qE 'own_ceiling +40\.00 Mops' /tmp/rswb_check_br/report.txt
	grep -q 'sampler\[rep 0\] = worker' /tmp/rswb_check_br/report.txt
	grep -q '6 rows x (10 fractions + 1 unpaced) x 5 reps' /tmp/rswb_check_br/report.txt
#	The two rows above have DIFFERENT ceilings, so the same fraction must
#	produce different absolute targets. Taking a minimum over rows is the
#	B-common rule and it is what makes the common ladder unable to answer H4.
	grep -qE 'f=0\.50 +target +6\.00 Mops' /tmp/rswb_check_br/report.txt
	grep -qE 'f=0\.50 +target +20\.00 Mops' /tmp/rswb_check_br/report.txt
#	The unpaced endpoint is a rung of the permutation, not a fixed last cell.
	grep -q '# rep 0 rung order:' /tmp/rswb_check_br/report.txt
#	BR refuses a forced --sampling: its two stages need opposite settings, and
#	one forced value silently breaks whichever stage it does not fit.
	! ./$(BIN_DIR)/rsf_ws_bwlat_probe --dry-run --mode br --op read \
	    --sampling on --out-dir /tmp/rswb_check_bad 2>/dev/null
#	--br-ceilings takes exactly one value per queue row, and only under br.
	! ./$(BIN_DIR)/rsf_ws_bwlat_probe --dry-run --mode br --op read \
	    --br-ceilings 12,10,8 --out-dir /tmp/rswb_check_bad 2>/dev/null
	! ./$(BIN_DIR)/rsf_ws_bwlat_probe --dry-run --mode ac --op read \
	    --lowrate-ops-s 1e8 --br-ceilings 12,10,8,40,30,25 \
	    --out-dir /tmp/rswb_check_bad 2>/dev/null
#	--ac-modes must select at least one cell, or a run reports success having
#	measured nothing.
	! ./$(BIN_DIR)/rsf_ws_bwlat_probe --dry-run --mode ac --op read \
	    --ac-modes queue --lowrate-ops-s 1e8 --out-dir /tmp/rswb_check_bad 2>/dev/null
#	The discriminator (ds rev 2 4.5) runs BEFORE sweep B has selected a rate,
#	and asks no latency question, so it must not need --lowrate-ops-s.
	./$(BIN_DIR)/rsf_ws_bwlat_probe --dry-run --mode ac --op read \
	    --ac-modes unpaced --paths s0_hdm --out-dir /tmp/rswb_check_d
#	The display namespace must never reach the CSV: `RS->HDM` is the figure
#	label, `s0_hdm` is the column value (ds section 2).
	! head -1 /tmp/rswb_check/result.csv | grep -q 'RS->'
#	Every knob with no defensible default REFUSES rather than falling back:
#	a worker count under the ds 3.3 rule-1 floor (below it the per-core shard
#	hits private-cache capacity first and EVERY path grows a knee); sweep A
#	with no rate from sweep B (ds 4.3 forbids choosing it by hand); a working
#	set off the frozen ladder; the predecessor study's figure tokens; and an
#	NT store, which allocates nothing and so leaves the RSF nothing to track.
	! ./$(BIN_DIR)/rsf_ws_bwlat_probe --dry-run --workers 8 \
	    --out-dir /tmp/rswb_check_bad 2>/dev/null
	! ./$(BIN_DIR)/rsf_ws_bwlat_probe --dry-run --mode ac \
	    --out-dir /tmp/rswb_check_bad 2>/dev/null
	! ./$(BIN_DIR)/rsf_ws_bwlat_probe --dry-run --ws-mb 13 \
	    --out-dir /tmp/rswb_check_bad 2>/dev/null
	! ./$(BIN_DIR)/rsf_ws_bwlat_probe --dry-run --paths Cross-Socket \
	    --out-dir /tmp/rswb_check_bad 2>/dev/null
	! ./$(BIN_DIR)/rsf_ws_bwlat_probe --dry-run --op nt_write \
	    --out-dir /tmp/rswb_check_bad 2>/dev/null
	@echo "== imc_pa_map_probe dry-run smoke (topology census + option table) =="
	./$(BIN_DIR)/imc_pa_map_probe --dry-run --nodes 1 --phases AB --ops 4096 \
	    --out-dir /tmp/ipm_check
	grep -q '"phases": "AB"' /tmp/ipm_check/manifest.json
	grep -q '"n_edac_mc"' /tmp/ipm_check/manifest.json
	@echo "== cacheline_state_latency dry-run smokes =="
	./$(BIN_DIR)/cacheline_state_latency --home S0  --start-node S1  --start-state M --op-node S0 --op R --out-dir /tmp/csl_check --dry-run
	./$(BIN_DIR)/cacheline_state_latency --home HDM --start-node CXL --start-state M --op-node S0 --op R --out-dir /tmp/csl_check --dry-run
	@echo "== hitme_warm_cold_probe dry-run smokes (mode exclusivity + mask CLI) =="
	./$(BIN_DIR)/hitme_warm_cold_probe --hitme-maskscan --victims 1 \
	    --mask-list 0x400,0x155 --phases 1,2 --out-dir /tmp/hwc_check --dry-run
	grep -q '"mask-list": "0x400,0x155"' /tmp/hwc_check/manifest.json
	! ./$(BIN_DIR)/hitme_warm_cold_probe --hitme-maskscan --hitme-setxways \
	    --out-dir /tmp/hwc_check_bad --dry-run 2>/dev/null
	! ./$(BIN_DIR)/hitme_warm_cold_probe --hitme-maskscan --mask-list bogus \
	    --out-dir /tmp/hwc_check_bad --dry-run 2>/dev/null
	! ./$(BIN_DIR)/hitme_warm_cold_probe --hitme-maskscan --mask-kladder 64:24 \
	    --out-dir /tmp/hwc_check_bad --dry-run 2>/dev/null
	./$(BIN_DIR)/hitme_warm_cold_probe --hitme-remote-m --victims 1 \
	    --rm-phases 0,0.5,1 --holder-cpus 33,34,35,36 \
	    --out-dir /tmp/hwc_rm_check --dry-run
	grep -q '"rm-phases": "0,0.5,1"' /tmp/hwc_rm_check/manifest.json
	grep -q '"holder-cpus": "33,34,35,36"' /tmp/hwc_rm_check/manifest.json
	! ./$(BIN_DIR)/hitme_warm_cold_probe --hitme-remote-m --hitme-setxways \
	    --out-dir /tmp/hwc_check_bad --dry-run 2>/dev/null
	! ./$(BIN_DIR)/hitme_warm_cold_probe --hitme-remote-m --cand-sample 2 \
	    --out-dir /tmp/hwc_check_bad --dry-run 2>/dev/null
	! ./$(BIN_DIR)/hitme_warm_cold_probe --hitme-remote-m --alloc-ladder bogus \
	    --out-dir /tmp/hwc_check_bad --dry-run 2>/dev/null
	./$(BIN_DIR)/hitme_warm_cold_probe --hitme-setcount --victims 1 \
	    --sc-phases A,B --sc-fill-k 24 --sc-hibits 17-29 \
	    --out-dir /tmp/hwc_sc_check --dry-run
	grep -q '"sc-fill-k": 24' /tmp/hwc_sc_check/manifest.json
	grep -q '"sc-hibits": "17-29"' /tmp/hwc_sc_check/manifest.json
	@# --sc-fill-k is the setxways cliff, a MEASURED result: no default, ever
	! ./$(BIN_DIR)/hitme_warm_cold_probe --hitme-setcount --sc-phases B \
	    --out-dir /tmp/hwc_check_bad --dry-run 2>/dev/null
	! ./$(BIN_DIR)/hitme_warm_cold_probe --hitme-setcount --hitme-maskscan \
	    --out-dir /tmp/hwc_check_bad --dry-run 2>/dev/null
	! ./$(BIN_DIR)/hitme_warm_cold_probe --hitme-setcount --sc-phases Z \
	    --sc-fill-k 24 --out-dir /tmp/hwc_check_bad --dry-run 2>/dev/null
	! ./$(BIN_DIR)/hitme_warm_cold_probe --hitme-setcount --sc-fill-k 24 \
	    --sc-rand-ladder bogus --out-dir /tmp/hwc_check_bad --dry-run 2>/dev/null
	! ./$(BIN_DIR)/hitme_warm_cold_probe --hitme-setcount --sc-fill-k 24 \
	    --sc-targets 5 --out-dir /tmp/hwc_check_bad --dry-run 2>/dev/null
	@echo "== device_bw_lat dry-run smokes (options + refusals) =="
	./$(BIN_DIR)/device_bw_lat_probe --dry-run --row d__hdm_hb \
	    --cha-group prq --trace-rates "off,0" --out-dir /tmp/dbl_check
	grep -q '"cha-group": "prq"' /tmp/dbl_check/manifest.json
	grep -q '"trace-rates": "off,0"' /tmp/dbl_check/manifest.json
	./$(BIN_DIR)/device_bw_lat_probe --dry-run --row d__hdm_hb \
	    --cha-group torq_cxl --out-dir /tmp/dbl_check
	! ./$(BIN_DIR)/device_bw_lat_probe --dry-run --row d__hdm_hb \
	    --cha-group bogus --out-dir /tmp/dbl_check_bad 2>/dev/null
	@# The host-killer rows are refused at EVERY hint, not just the one
	@# each was first caught on. Both documents claimed this guard existed
	@# before the code did, so it gets a test.
	! ./$(BIN_DIR)/device_bw_lat_probe --dry-run --row d__hdm_db \
	    --hint shared --out-dir /tmp/dbl_check_bad 2>/dev/null
	! ./$(BIN_DIR)/device_bw_lat_probe --dry-run --row d__hdm_db \
	    --hint nc --out-dir /tmp/dbl_check_bad 2>/dev/null
# d__s1dram is NO LONGER REFUSED (2026-08-20): the host resets were traced to
# the device's Device Bias implementation, not to node-1 DRAM. It must now be
# ACCEPTED, and the row that stays refused is d__hdm_db, tested above.
	./$(BIN_DIR)/device_bw_lat_probe --dry-run --row d__s1dram \
	    --out-dir /tmp/dbl_check 2>/dev/null | grep -q 'node=1'
	! ./$(BIN_DIR)/device_bw_lat_probe --dry-run --row d__s0dram \
	    --trace-rates off --out-dir /tmp/dbl_check_bad 2>/dev/null
	! ./$(BIN_DIR)/device_bw_lat_probe --dry-run --row d__hdm_hb \
	    --trace-rates off --trace-vic-mops 5 --out-dir /tmp/dbl_check_bad 2>/dev/null
	@echo "== flush_walk_probe dry-run smokes =="
	./$(BIN_DIR)/flush_walk_probe --home s1 --op FH --out-dir /tmp/fwp_check --dry-run
	./$(BIN_DIR)/flush_walk_probe --home s1 --op FD --out-dir /tmp/fwp_check --dry-run
	@echo "== re_* dry-run smokes (no root, no FPGA, no HDM) =="
	./$(BIN_DIR)/re_cache_geom_probe --mode llc-ways --dry-run --out-dir /tmp/re_check
	./$(BIN_DIR)/re_cache_geom_probe --mode sf-size --dry-run --out-dir /tmp/re_check
	./$(BIN_DIR)/re_cache_geom_probe --mode sf-llc-matrix --dry-run --out-dir /tmp/re_check
	./$(BIN_DIR)/re_cache_geom_probe --mode sf-conflict-ways --page 1G --dry-run --out-dir /tmp/re_check
	./$(BIN_DIR)/re_rsf_probe --capacity --dry-run --out-dir /tmp/re_check
	./$(BIN_DIR)/re_rsf_probe --step0 --dry-run --out-dir /tmp/re_check
	./$(BIN_DIR)/re_rsf_probe --optime --dry-run --out-dir /tmp/re_check
	./$(BIN_DIR)/re_rsf_probe --snoop-cha --dry-run --out-dir /tmp/re_check
	./$(BIN_DIR)/re_rsf_share_probe --dry-run --out-dir /tmp/re_check
	./$(BIN_DIR)/re_rsf_xstruct_probe --mode rsf-vs-llc --dry-run --out-dir /tmp/re_check
	./$(BIN_DIR)/re_rsf_xstruct_probe --mode rsf-vs-hitme --dry-run --out-dir /tmp/re_check
	./$(BIN_DIR)/re_local_sf_capacity --mode e-only --dry-run --out-dir /tmp/re_check
	./$(BIN_DIR)/re_local_sf_capacity --mode llc-only --dry-run --out-dir /tmp/re_check
	./$(BIN_DIR)/re_local_sf_capacity --mode mixed-matrix --dry-run --out-dir /tmp/re_check
	./$(BIN_DIR)/re_local_sf_capacity --mode cha-dist --ctrl main --dry-run --out-dir /tmp/re_check
	./$(BIN_DIR)/re_local_sf_capacity --mode cha-dist --ctrl clflush --dry-run --out-dir /tmp/re_check
	./$(BIN_DIR)/re_local_sf_silent_evict --mode readout --dry-run --out-dir /tmp/re_check
	./$(BIN_DIR)/re_local_sf_silent_evict --mode calibration --dry-run --out-dir /tmp/re_check
	./$(BIN_DIR)/re_addr_map_probe --mode slice-scan --dry-run --out-dir /tmp/re_check
	./$(BIN_DIR)/re_addr_map_probe --mode all --dry-run --out-dir /tmp/re_check
	./$(BIN_DIR)/re_addr_map_probe --mode xstruct --dry-run --out-dir /tmp/re_check
	! ./$(BIN_DIR)/re_addr_map_probe --mode bogus --dry-run --out-dir /tmp/re_check_bad 2>/dev/null
# m = 0 has no victim to probe, and a pool bigger than AM_MAX_RAMP would
# silently truncate the pressure half -- both must refuse, not clamp.
	! ./$(BIN_DIR)/re_addr_map_probe --mode xstruct --xs-m 0 --dry-run --out-dir /tmp/re_check_bad 2>/dev/null
	! ./$(BIN_DIR)/re_addr_map_probe --mode xstruct --xs-n 300 --dry-run --out-dir /tmp/re_check_bad 2>/dev/null
	! ./$(BIN_DIR)/re_addr_map_probe --mode xstruct --xs-fill bogus --dry-run --out-dir /tmp/re_check_bad 2>/dev/null
	python3 python/re/analyze_addr_map.py --selftest
	@echo "== cha_hash_verify dry-run smokes =="
	./$(BIN_DIR)/cha_hash_verify --dry-run --out-dir /tmp/chv_check | grep -q 'mode=all'
	./$(BIN_DIR)/cha_hash_verify --mode windows --dry-run --out-dir /tmp/chv_check | grep -q 'mode=windows'
	! ./$(BIN_DIR)/cha_hash_verify --mode bogus --dry-run --out-dir /tmp/chv_bad 2>/dev/null
	! ./$(BIN_DIR)/cha_hash_verify --nodes 0,x --dry-run --out-dir /tmp/chv_bad 2>/dev/null
	! ./$(BIN_DIR)/cha_hash_verify --gib-per-node 0 --dry-run --out-dir /tmp/chv_bad 2>/dev/null
	! ./$(BIN_DIR)/cha_hash_verify --pages-per-win 999 --dry-run --out-dir /tmp/chv_bad 2>/dev/null
	./$(BIN_DIR)/cha_hash_verify --mode random --nodes 2 --gib-per-node 4 --dry-run --out-dir /tmp/chv_check | grep -q 'nodes=2'
	./$(BIN_DIR)/cha_hash_verify --mode windows --page 2m --nodes 2 --gib-per-node 6 --dry-run --out-dir /tmp/chv_check | grep -q 'page=2m'
	! ./$(BIN_DIR)/cha_hash_verify --page bogus --dry-run --out-dir /tmp/chv_bad 2>/dev/null
	python3 python/experiments/cha_hash_verify/fit_hi_delta.py --selftest
	python3 python/experiments/cha_hash_verify/check_cha_hash_verify.py --selftest
	python3 python/experiments/cha_hash_verify/check_cha_hash_hi.py --selftest
	python3 python/re/analyze_xstruct.py --selftest
	python3 python/experiments/hitme_bwlat_s1_batch/reduce_hs.py --selftest
	@echo "== bw_run arg-validation dry-run smokes =="
# --repeat-with-setup for --actor host: R x (rebuild the holder, read it ONCE).
# The accept case has to print what it resolved -- the exit code cannot see
# whether 16 holder cores were parsed or 1, and a cell that silently rebuilt on
# one core would still measure a cross-core forward, just not the intended one.
	./$(BIN_DIR)/bw_run --actor host --dir rd --target dram:1 --dry-run 	    --cpus $(BW_C2C_ISSUERS) --threads 16 --setup $(BW_C2C_HOLD1) 	    --ws-bytes 16777216 --window-bytes 16777216 --repeat-with-setup 4 	    | tee /tmp/bwrun_check.txt
	grep -q '16 holder core(s), placing 16777216' /tmp/bwrun_check.txt
	grep -q 'WARM-PASS (4 x' /tmp/bwrun_check.txt
# A setup with no holder places nothing to re-establish, so rounds 2..R would
# read whatever round 1 left behind under round 1's name.
	! ./$(BIN_DIR)/bw_run --actor host --dir rd --target dram:1 --dry-run 	    --setup cold --repeat-with-setup 4 2>/dev/null
# cold-pass and repeat-with-setup are the two halves of one choice: flush so
# the source is memory, or rebuild a holder so the source is another core.
	! ./$(BIN_DIR)/bw_run --actor host --dir rd --target dram:1 --dry-run 	    --setup $(BW_C2C_HOLD1) --ws-bytes 16777216 --window-bytes 16777216 	    --repeat-with-setup 4 --cold-pass 2>/dev/null
# Under repeat the length is R rounds, not a wall budget.
	! ./$(BIN_DIR)/bw_run --actor host --dir rd --target dram:1 --dry-run 	    --setup $(BW_C2C_HOLD1) --ws-bytes 16777216 --window-bytes 16777216 	    --repeat-with-setup 4 --duration-ms 3000 2>/dev/null
# The rebuild is host coherence traffic on the measured lines and would land
# inside the CHA WORK window with no honest subtraction.
	! ./$(BIN_DIR)/bw_run --actor host --dir rd --target dram:1 --dry-run 	    --setup $(BW_C2C_HOLD1) --ws-bytes 16777216 --window-bytes 16777216 	    --repeat-with-setup 4 --pmon-group 0 2>/dev/null
# The two data-source witnesses must be reachable from the CLI, and named:
# a typo silently falling back to `pend` would report the legacy table's
# events under an xsnp column name.
	./$(BIN_DIR)/bw_run --help 2>&1 | grep -q 'levels | xsnp | remote'
	./$(BIN_DIR)/bw_run --actor host --dir rd --target dram:1 --dry-run 	    --core-pmon --core-set xsnp   | grep -q 'core counters : set=xsnp'
	./$(BIN_DIR)/bw_run --actor host --dir rd --target dram:1 --dry-run 	    --core-pmon --core-set remote | grep -q 'core counters : set=remote'
	! ./$(BIN_DIR)/bw_run --actor host --dir rd --target dram:1 --dry-run 	    --core-pmon --core-set xnsp 2>/dev/null
	@echo "== home_interf_probe dry-run smoke =="
	./$(BIN_DIR)/home_interf_probe --row h_s1dram --victim-cpu 36 --out-dir /tmp/hi_check \
	    --groups none,behind_rd --interf-targets 1 --reps 1 --dry-run
	./$(BIN_DIR)/home_interf_probe --row h_s0dram --victim-cpu 4 --out-dir /tmp/hi_check_s0 \
	    --groups none,behind_rd --interf-targets 1 --reps 1 --dry-run
# The inwin_* groups are paced like unrel/behind, so they must expand over the
# rungs -- 2 rungs x 2 groups + 1 none = 5 cells per victim rung, 10 in all.
# An inwin group planned as a slaved (ahead-style) cell would silently collapse
# that to 5, which the exit code alone cannot see.
	./$(BIN_DIR)/home_interf_probe --row h_s0dram --victim-cpu 4 --out-dir /tmp/hi_check_iw \
	    --groups none,inwin_rd,inwin_wr,inwin_flush_rd,behind_flush_wr --interf-targets "1 2" --victim-targets "0 40" \
	    --w-in-blocks 1 --reps 1 --dry-run
	grep -q '"w_in_blocks": 1' /tmp/hi_check_iw/manifest.json
	./$(BIN_DIR)/home_interf_probe --row h_s0dram --victim-cpu 4 --out-dir /tmp/hi_check_iw \
	    --groups none,inwin_rd --interf-targets 1 --w-in-blocks 0 --reps 1 --dry-run \
	    2>&1 | grep -q 'REFUSED: --w-in-blocks'
# The mirror row's whole point is that --row flips the socket placement.
# A dry-run exit code cannot see that, so assert the resolved ids: if
# h_s0dram ever reverts to a victim on s1 the row measures the wrong
# topology and still exits 0.
	grep -q '"victim_pkg": 0' /tmp/hi_check_s0/manifest.json
	grep -q '"interf_pkg": 1' /tmp/hi_check_s0/manifest.json
	grep -q '"victim_pkg": 1' /tmp/hi_check/manifest.json
# The path1 v3 rows (2026-08-20). Their whole point is that the interferer
# follows the HOLDERS instead of sitting across the link, and on p1_intraC
# that lands it on the victim's own socket -- the exact placement every h_*
# row forbids. A dry-run exit code cannot see that, so assert the resolved
# ids: an interf_pkg of 0 there means the row silently reverted to the h_*
# rule and would measure conflict on the wrong cache.
	./$(BIN_DIR)/home_interf_probe --row p1_intraC --out-dir /tmp/hi_check_p1a \
	    --reps 1 --dry-run
	grep -q '"victim_pkg": 1' /tmp/hi_check_p1a/manifest.json
	grep -q '"interf_pkg": 1' /tmp/hi_check_p1a/manifest.json
	./$(BIN_DIR)/home_interf_probe --row p1_interC --out-dir /tmp/hi_check_p1c \
	    --reps 1 --dry-run
	grep -q '"victim_pkg": 1' /tmp/hi_check_p1c/manifest.json
	grep -q '"interf_pkg": 0' /tmp/hi_check_p1c/manifest.json
# The holder pool IS an ahead_wr sweep, so ahead_* cannot also be a group.
	! ./$(BIN_DIR)/home_interf_probe --row p1_intraC --out-dir /tmp/hi_check_p1a \
	    --groups none,ahead_wr --reps 1 --dry-run 2>/dev/null
# ...and the two path1 v3 options are refused on a row that has no holder pool.
	! ./$(BIN_DIR)/home_interf_probe --row h_s0dram --victim-cpu 4 \
	    --out-dir /tmp/hi_check_p1a --holder-cpus 8-27 --reps 1 --dry-run 2>/dev/null
# The GDir bw-lat rows (2026-08-21). THE REGRESSION THAT MATTERS FIRST: an old
# row must still emit schema 2. The gdir rows brought a second CSV header, and
# a header picked by the wrong predicate would silently re-label every h_* and
# p1_* column while every gate still passed.
	grep -q '"schema_version": 2' /tmp/hi_check/manifest.json
# A FRESH out-dir, not /tmp/hi_check_p1a: the two `!`-prefixed REFUSED dry-runs
# above write that directory too, and a refused run exits before the manifest
# gets a schema_version key -- so asserting against it tests the refusal path,
# not the schema.
	./$(BIN_DIR)/home_interf_probe --row p1_interC --out-dir /tmp/hi_check_p1s \
	    --reps 1 --dry-run
	grep -q '"schema_version": 2' /tmp/hi_check_p1s/manifest.json
	./$(BIN_DIR)/home_interf_probe --row gdir_intraC --out-dir /tmp/hi_check_gda \
	    --reps 1 --dry-run
	grep -q '"schema_version": 3' /tmp/hi_check_gda/manifest.json
	grep -q '"press_mode": "unrel"' /tmp/hi_check_gda/manifest.json
	grep -q '"holder_mode": "off"' /tmp/hi_check_gda/manifest.json
# Wa on a gdir row is the LEAD DISTANCE and defaults to 2, not the h_* rows' 4
# (ds 2026-08-21 §2.4, plan §0.4). A row that silently ran Wa=4 would measure a
# different line age and be uncomparable with path2's own w_in=1 prior.
	grep -q '"wa_blocks": 2' /tmp/hi_check_gda/manifest.json
	./$(BIN_DIR)/home_interf_probe --row gdir_interC --out-dir /tmp/hi_check_gdc \
	    --reps 1 --dry-run --press-mode shared --press-op wr
	grep -q '"press_mode": "shared"' /tmp/hi_check_gdc/manifest.json
	grep -q '"press_op": "wr"' /tmp/hi_check_gdc/manifest.json
	grep -q '"mem_node_from_row": 0' /tmp/hi_check_gdc/manifest.json
# The interferer is retired on a gdir row: any group but `none` is refused
# rather than quietly starting the fixed-rate third party this experiment
# exists to replace.
	! ./$(BIN_DIR)/home_interf_probe --row gdir_intraC --out-dir /tmp/hi_check_gda \
	    --groups none,inwin_rd --reps 1 --dry-run 2>/dev/null
# --holder-mode stale is designed but has no witness yet (ds §11.1): refused,
# not silently downgraded to `off`.
	! ./$(BIN_DIR)/home_interf_probe --row gdir_intraC --out-dir /tmp/hi_check_gda \
	    --holder-mode stale --reps 1 --dry-run 2>/dev/null
	! ./$(BIN_DIR)/home_interf_probe --row gdir_intraC --out-dir /tmp/hi_check_gda \
	    --press-mode bogus --reps 1 --dry-run 2>/dev/null
# ...and the three gdir options are refused on a row that is not a gdir row.
	! ./$(BIN_DIR)/home_interf_probe --row h_s0dram --victim-cpu 4 \
	    --out-dir /tmp/hi_check_gda --press-mode shared --reps 1 --dry-run 2>/dev/null
	@echo "== device_bw_lat_probe path1 v3 dry-run smoke =="
	./$(BIN_DIR)/device_bw_lat_probe --row d1_interD --reps 1 \
	    --out-dir /tmp/dbl_check_p1d --dry-run 2>/dev/null | grep -q 'wa=2'
	./$(BIN_DIR)/device_bw_lat_probe --row d1_interCD --reps 1 \
	    --out-dir /tmp/dbl_check_p1cd --dry-run 2>/dev/null | grep -q 'node=0'
# The three flags that name OTHER caches must not share a run with the holder
# pool, and the path1 v3 options must not appear on a row that has none.
	! ./$(BIN_DIR)/device_bw_lat_probe --row d1_interD --hit --ws-bytes 192K \
	    --out-dir /tmp/dbl_check_p1d --dry-run 2>/dev/null
# The GDir device rows (2026-08-21). In `shared` mode each --rates entry is the
# coverage denominator k, not a rate, so the sentinels a rate ladder carries
# must be refused rather than rounded: k=0 would program a stride of 0 and park
# port 0 on one line for the whole cell.
	./$(BIN_DIR)/device_bw_lat_probe --row gdir_interD --reps 1 \
	    --out-dir /tmp/dbl_check_gd --dry-run 2>/dev/null | grep -q 'node=1'
	./$(BIN_DIR)/device_bw_lat_probe --row gdir_interCD --reps 1 \
	    --out-dir /tmp/dbl_check_gcd --dry-run 2>/dev/null | grep -q 'node=0'
	./$(BIN_DIR)/device_bw_lat_probe --row gdir_interD --reps 1 --press-mode shared \
	    --out-dir /tmp/dbl_check_gds --dry-run 2>/dev/null | grep -q 'rates=7'
	! ./$(BIN_DIR)/device_bw_lat_probe --row gdir_interD --press-mode shared \
	    --rates "off,1.5" --out-dir /tmp/dbl_check_gds --dry-run 2>/dev/null
	! ./$(BIN_DIR)/device_bw_lat_probe --row gdir_interD --press-mode shared \
	    --rates "1,2" --out-dir /tmp/dbl_check_gds --dry-run 2>/dev/null
	! ./$(BIN_DIR)/device_bw_lat_probe --row gdir_interD --press-mode shared \
	    --press-lead-lines 0 --out-dir /tmp/dbl_check_gds --dry-run 2>/dev/null
	! ./$(BIN_DIR)/device_bw_lat_probe --row d__s0dram --press-mode shared \
	    --out-dir /tmp/dbl_check_gds --dry-run 2>/dev/null
	! ./$(BIN_DIR)/device_bw_lat_probe --row d__s0dram --holder-cpus 8-27 \
	    --out-dir /tmp/dbl_check_p1d --dry-run 2>/dev/null
# The port-0 active set has to stay inside the re-dirty cores' L2.
	! ./$(BIN_DIR)/device_bw_lat_probe --row d1_interD --press-bytes 64M \
	    --out-dir /tmp/dbl_check_p1d --dry-run 2>/dev/null
	grep -q '"interf_pkg": 0' /tmp/hi_check/manifest.json
	@echo "== sf_knee_lifetime_clst_probe dry-run smokes =="
	./$(BIN_DIR)/sf_knee_lifetime_clst_probe --dry-run --variants host_e,device_s \
	    --out-dir /tmp/sfl_check
	./$(BIN_DIR)/sf_knee_lifetime_clst_probe --dry-run --no-device \
	    --variants host_e,host_llc --out-dir /tmp/sfl_check_nd
# --no-device does two things a dry-run exit code cannot see: it lowers the
# preflight BAR requirement, and it refuses the device_* variants outright.
# Assert both -- a regression that quietly re-armed need_bar, or that let a
# device variant through to produce a row of zeros, still exits 0 above.
	grep -q '"preflight_need_bar": true' /tmp/sfl_check/manifest.json
	grep -q '"preflight_need_bar": false' /tmp/sfl_check_nd/manifest.json
	! ./$(BIN_DIR)/sf_knee_lifetime_clst_probe --dry-run --no-device \
	    --variants device_s --out-dir /tmp/sfl_check_nd_refuse 2>/dev/null
	./$(BIN_DIR)/sf_knee_lifetime_clst_probe --dry-run --no-device \
	    --variants host_e --pressure-mode demote --pressure-block 64K \
	    --out-dir /tmp/sfl_check_pm
	grep -q '"pressure_mode": "demote"' /tmp/sfl_check_pm/manifest.json
	grep -q '"pressure_block_bytes": 65536' /tmp/sfl_check_pm/manifest.json
# A typo'd mode must REFUSE, never fall back to the legacy read stream: a
# silent fallback reports a number for an experiment nobody ran. Same for a
# block that cannot fit the L2, where the blocked walk places nothing at all.
	! ./$(BIN_DIR)/sf_knee_lifetime_clst_probe --dry-run --no-device \
	    --pressure-mode demoted --out-dir /tmp/sfl_check_pm_bad 2>/dev/null
	! ./$(BIN_DIR)/sf_knee_lifetime_clst_probe --dry-run --no-device \
	    --pressure-block 4M --out-dir /tmp/sfl_check_pm_bad 2>/dev/null
	./$(BIN_DIR)/sf_knee_lifetime_clst_probe --dry-run --no-device \
	    --variants host_e --prefill llc --prefill-bytes 2M --prefill-s 2.5 \
	    --out-dir /tmp/sfl_check_pf
	grep -q '"prefill_mode": "llc"' /tmp/sfl_check_pf/manifest.json
	grep -q '"prefill_bytes_per_core": 2097152' /tmp/sfl_check_pf/manifest.json
# A prefill mode with no footprint (or a footprint with no mode) is a
# half-edited command line. Running it would produce cells with no prefill at
# all, labelled with the f level the operator meant to set.
	! ./$(BIN_DIR)/sf_knee_lifetime_clst_probe --dry-run --no-device \
	    --prefill llc --out-dir /tmp/sfl_check_pf_bad 2>/dev/null
	! ./$(BIN_DIR)/sf_knee_lifetime_clst_probe --dry-run --no-device \
	    --prefill-bytes 2M --out-dir /tmp/sfl_check_pf_bad 2>/dev/null
	./$(BIN_DIR)/sf_knee_lifetime_clst_probe --dry-run --no-device \
	    --variants host_e --pressure-mode block_cycle \
	    --census-target pressure --out-dir /tmp/sfl_check_ct
	grep -q '"census-target": "pressure"' /tmp/sfl_check_ct/manifest.json
	! ./$(BIN_DIR)/sf_knee_lifetime_clst_probe --dry-run --no-device \
	    --census-target bogus --out-dir /tmp/sfl_check_ct_bad 2>/dev/null
# --census-target prefill with nothing to sample is a half-edited command
# line: it would print a Phase Q verdict about a buffer that was never built.
	! ./$(BIN_DIR)/sf_knee_lifetime_clst_probe --dry-run --no-device \
	    --census-target prefill --out-dir /tmp/sfl_check_ct_bad 2>/dev/null
# Every CHA counter here is read per SOCKET, so a --host-socket that is not
# --host-node's package silently reports the other socket's traffic. Node 0 is
# package 0 on any 2S box, so this pair is always wrong and must refuse.
	! ./$(BIN_DIR)/sf_knee_lifetime_clst_probe --dry-run --no-device \
	    --host-node 0 --host-socket 1 --out-dir /tmp/sfl_check_sk 2>/dev/null
# The prefill's CLDEMOTE block has its own ceiling: past 256K the blocked walk
# places nothing at all, which reads as "the prefill had no effect".
	! ./$(BIN_DIR)/sf_knee_lifetime_clst_probe --dry-run --no-device \
	    --prefill llc --prefill-bytes 2M --prefill-block 1M \
	    --out-dir /tmp/sfl_check_pb 2>/dev/null
# parse_size maps garbage to 0, which is also a legal --prefill-bytes, so the
# two must be told apart or "2Q" silently becomes "no prefill".
	! ./$(BIN_DIR)/sf_knee_lifetime_clst_probe --dry-run --no-device \
	    --prefill llc --prefill-bytes 2Q --out-dir /tmp/sfl_check_pz 2>/dev/null
	@echo "== sf_evict_ack dry-run smokes =="
	./$(BIN_DIR)/sf_evict_ack_probe --dry-run --out-dir /tmp/sfa_check 2>/dev/null | grep -q 'ladder'
# The resolved helper set and the ladder's maximum decide whether the fill can
# physically reach the SF way count, so both go in the manifest -- "how many
# lines did each helper actually hold" is not recoverable from argv.
	grep -q '"helper_cpus_resolved"' /tmp/sfa_check/manifest.json
	grep -q '"max_fill"' /tmp/sfa_check/manifest.json
	grep -q '"csv_schema"' /tmp/sfa_check/manifest.json
# The set-index bit range is a HYPOTHESIS on this rig, not a measurement, and
# the manifest has to say so or the pool looks better founded than it is.
	grep -q 'hypothesis' /tmp/sfa_check/manifest.json
# The core_* rows are defined in the spec but deferred: they have no per-trial
# oracle, so they must refuse rather than quietly produce weaker rows.
	! ./$(BIN_DIR)/sf_evict_ack_probe --dry-run --rows none,core_e --out-dir /tmp/sfa_bad 2>/dev/null
	! ./$(BIN_DIR)/sf_evict_ack_probe --dry-run --rows none,bogus --out-dir /tmp/sfa_bad 2>/dev/null
# The pool is P plus the fill, so a pool that cannot cover max(ladder)+1 is a
# ladder that silently stops growing -- refuse instead.
	! ./$(BIN_DIR)/sf_evict_ack_probe --dry-run --pool-n 8 --out-dir /tmp/sfa_bad 2>/dev/null
# Over the L2 cap one helper evicts its own fill and the ladder goes flat for
# the wrong reason. That is v1's failure mode; it must be an error.
	! ./$(BIN_DIR)/sf_evict_ack_probe --dry-run --l2-set-cap 40 --out-dir /tmp/sfa_bad 2>/dev/null
	! ./$(BIN_DIR)/sf_evict_ack_probe --dry-run --helper-cpus 33 --fill-ladder 0,28 --out-dir /tmp/sfa_bad 2>/dev/null
	@echo "== cha_sieve dry-run smokes =="
	./$(BIN_DIR)/cha_sieve --dry-run --out-dir /tmp/cs_check 2>/dev/null | grep -q 'heur pa16_6'
	grep -q '"heur": "pa16_6"' /tmp/cs_check/manifest.json
	grep -q '"holder": "dev"' /tmp/cs_check/manifest.json
	grep -q '"page": "1G"' /tmp/cs_check/manifest.json
	./$(BIN_DIR)/cha_sieve --dry-run --holder host --out-dir /tmp/cs_check_h 2>/dev/null | grep -q 'holder host'
# A typo'd holder or heuristic must REFUSE, never fall back to the default: a
# silent fallback reports a pool built by a method nobody asked for. --heur
# set_hammer is DECLARED but not implemented, so it must refuse too rather than
# quietly running the PA[16:6] guess under the name of a per-line classifier.
	! ./$(BIN_DIR)/cha_sieve --dry-run --holder hsot --out-dir /tmp/cs_check_bad 2>/dev/null
	! ./$(BIN_DIR)/cha_sieve --dry-run --heur pa16-6 --out-dir /tmp/cs_check_bad 2>/dev/null
	! ./$(BIN_DIR)/cha_sieve --dry-run --heur set_hammer --out-dir /tmp/cs_check_bad 2>/dev/null
	! ./$(BIN_DIR)/cha_sieve --dry-run --pages 9 --out-dir /tmp/cs_check_bad 2>/dev/null
	! ./$(BIN_DIR)/cha_sieve --dry-run --victim-index 99999999 --out-dir /tmp/cs_check_bad 2>/dev/null
	@echo "== dcoh_set_assoc: the assoc release (ds 2026-08-24) =="
# `assoc` is dcoh_set_assoc's device `alloc` cell: it claims NO release, so G14
# records the insert ratio instead of judging it (that ratio IS the result),
# and the arena is gated by G-B -- ONE host SF set holding exactly 2^k lines --
# instead of by G14's "at least 32 per set".  The two knobs that make it a
# ladder have no default worth guessing: the arena size IS the axis, and the
# band must be the exact set, so both are refused by name.
	./$(BIN_DIR)/home_interf_probe --row sfb_intraC --dry-run \
	    --press-sf alloc --victim-owner dev --press-release assoc \
	    --arena-lines 16 --num-of-slices 2 --walk-map /dev/null \
	    --m2-log /dev/null --m3-dir /tmp --out-dir /tmp/sfb_assoc \
	    | grep -q 'release=assoc arena=16 lines band_k=1'
	grep -q '"press_release": "assoc"' /tmp/sfb_assoc/manifest.json
	grep -q '"num_of_slices": 2' /tmp/sfb_assoc/manifest.json
	grep -q '"arena_band_k": 1' /tmp/sfb_assoc/manifest.json
	! ./$(BIN_DIR)/home_interf_probe --row sfb_intraC --dry-run \
	    --press-sf alloc --victim-owner dev --press-release assoc \
	    --walk-map /dev/null --m2-log /dev/null --m3-dir /tmp \
	    --out-dir /tmp/sfb_bad 2>/dev/null
	! ./$(BIN_DIR)/home_interf_probe --row sfb_intraC --dry-run \
	    --press-sf alloc --victim-owner dev --press-release assoc \
	    --arena-lines 16 --arena-band-k 32 --walk-map /dev/null \
	    --m2-log /dev/null --m3-dir /tmp --out-dir /tmp/sfb_bad 2>/dev/null
	! ./$(BIN_DIR)/home_interf_probe --row sfb_intraC --dry-run \
	    --press-sf alloc --press-release assoc --arena-lines 16 \
	    --walk-map /dev/null --out-dir /tmp/sfb_bad 2>/dev/null
	@echo "== dcoh_geom_probe dry-run smokes (family enumeration + manifest keys) =="
	./$(BIN_DIR)/dcoh_geom_probe --phase bitscan --hint shared --round 1 --triple 29,28,27 \
	    --out-dir /tmp/dg_check --dry-run | tee /tmp/dg_check.out | grep -c '^\[dry-run\] b' | grep -qx 21
# every bitscan family is T*[0..1] (the top two T* bits) + the tested bit b:
# 8-line, m=3 (spec 2026-08-25 amendment 3.4 -- the 16-line form cannot
# separate bucket from kernel bits under LRU replacement, see below).
	grep -c 'm=3 nlines=8 masks=0x20000000;0x10000000;' /tmp/dg_check.out | grep -qx 21
	grep -q '"t_star": "29,28,27"' /tmp/dg_check/manifest.json
	grep -q '"nlines_scan": 8' /tmp/dg_check/manifest.json
	grep -q '"msr_1a4_before_run": -1' /tmp/dg_check/manifest.json
	grep -q '"ps_tenants": "none"' /tmp/dg_check/manifest.json
	./$(BIN_DIR)/dcoh_geom_probe --phase triple --hint nc --round 2 --out-dir /tmp/dg_check2 --dry-run \
	    | grep -c '^\[dry-run\] T' | grep -qx 8
	! ./$(BIN_DIR)/dcoh_geom_probe --phase bitscan --hint shared --out-dir /tmp/dg_check3 --dry-run 2>/dev/null
# --nlines other than 8 must REFUSE (spec 3.4 amended 2026-08-25): the
# 16-line form cannot separate bucket from kernel bits under LRU replacement
# (smoke #1, 2026-08-25) -- it must not silently run with the old shape.
	! ./$(BIN_DIR)/dcoh_geom_probe --phase bitscan --hint shared --round 1 --triple 29,28,27 \
	    --nlines 16 --out-dir /tmp/dg_n16 --dry-run 2>/dev/null
# DG_MAX_FAM = 256: a 257th pairscan family in one phase must REFUSE, not
# silently truncate the family list.
	! ./$(BIN_DIR)/dcoh_geom_probe --phase pairscan --hint shared --round 1 --triple 29,28,27 \
	    --pairs "$$(python3 -c "print(','.join(['6^7']*257))")" \
	    --out-dir /tmp/dg_fam256 --dry-run 2>/tmp/dg_fam256.err
	grep -q 'more than 256 families' /tmp/dg_fam256.err
	@echo "== ldir_sf_busy v2.1: the PIN construction (ds 2026-08-21 section 14) =="
# The whole line rests on one piece of arithmetic done PER SET: the device
# holds N_dev = arena_lines / K lines that the DCOH is measured to keep, the
# host pins P more, and P + N_dev against the 25 ways of a set decides whether
# the snoop filter must victimise (`victim`, 22 + 4 = 26) or must not (the
# `pinfit` twin, 21 + 4 = 25). Every term is known at parse time, so every way
# of getting it wrong is refused there -- a wrong one would otherwise produce a
# perfectly clean CSV answering a different question.
	./$(BIN_DIR)/home_interf_probe --row sfb_intraC --dry-run \
	    --press-sf alloc --victim-owner dev --press-release victim \
	    --pin-ways 22 --pin-gib-s 5 --arena-lines 128 --arena-band-k 32 \
	    --walk-map /dev/null --m2-log /dev/null --m3-dir /tmp \
	    --out-dir /tmp/sfb_pin \
	    | grep -q 'P=22 + N_dev=4 = 26 against 25 ways -> the filter must victimise'
	@# The resolved option values. The sfb-specific pin_* keys (pin_lines,
	@# pin_hist_min/max, pin_overlap_dev_family) are written after the lists
	@# are BUILT, which a dry run does not do.
	grep -q '"pin-ways": 22' /tmp/sfb_pin/manifest.json
	grep -q '"pin-gib-s": 5' /tmp/sfb_pin/manifest.json
	./$(BIN_DIR)/home_interf_probe --row sfb_intraC --dry-run \
	    --press-sf alloc --victim-owner dev --press-release pinfit \
	    --pin-ways 21 --pin-gib-s 5 --arena-lines 128 --arena-band-k 32 \
	    --walk-map /dev/null --m2-log /dev/null --m3-dir /tmp \
	    --out-dir /tmp/sfb_pinfit \
	    | grep -q 'P=21 + N_dev=4 = 25 against 25 ways -> the filter FITS'
	@# 21 + 4 fits, so it is the twin and cannot be a `victim` line...
	! ./$(BIN_DIR)/home_interf_probe --row sfb_intraC --dry-run \
	    --press-sf alloc --victim-owner dev --press-release victim \
	    --pin-ways 21 --pin-gib-s 5 --arena-lines 128 --arena-band-k 32 \
	    --walk-map /dev/null --m2-log /dev/null --m3-dir /tmp \
	    --out-dir /tmp/sfb_bad 2>/dev/null
	@# ...and 22 + 4 overflows, so it cannot be the twin.
	! ./$(BIN_DIR)/home_interf_probe --row sfb_intraC --dry-run \
	    --press-sf alloc --victim-owner dev --press-release pinfit \
	    --pin-ways 22 --pin-gib-s 5 --arena-lines 128 --arena-band-k 32 \
	    --walk-map /dev/null --m2-log /dev/null --m3-dir /tmp \
	    --out-dir /tmp/sfb_bad 2>/dev/null
	@# A pin pool under any other label is an unaccounted host stream on CHA X.
	! ./$(BIN_DIR)/home_interf_probe --row sfb_intraC --dry-run \
	    --press-sf alloc --victim-owner dev --press-release cleanevict \
	    --pin-ways 22 --pin-gib-s 5 --arena-lines 128 --arena-band-k 32 \
	    --walk-map /dev/null --m2-log /dev/null --m3-dir /tmp \
	    --out-dir /tmp/sfb_bad 2>/dev/null
	@# 8 lines per set is over the N* in [4,8) the DCOH is measured to hold:
	@# the device would release its own lines and f_dev would count those.
	! ./$(BIN_DIR)/home_interf_probe --row sfb_intraC --dry-run \
	    --press-sf alloc --victim-owner dev --press-release victim \
	    --pin-ways 22 --pin-gib-s 5 --arena-lines 256 --arena-band-k 32 \
	    --walk-map /dev/null --m2-log /dev/null --m3-dir /tmp \
	    --out-dir /tmp/sfb_bad 2>/dev/null
	@# The pin pool's RATE decides whether the victim is the device's at all
	@# (ds section 14.5 step 3 measures it), so there is no default.
	! ./$(BIN_DIR)/home_interf_probe --row sfb_intraC --dry-run \
	    --press-sf alloc --victim-owner dev --press-release victim \
	    --pin-ways 22 --arena-lines 128 --arena-band-k 32 \
	    --walk-map /dev/null --m2-log /dev/null --m3-dir /tmp \
	    --out-dir /tmp/sfb_bad 2>/dev/null
	! ./$(BIN_DIR)/home_interf_probe --row sfb_intraC --dry-run \
	    --press-sf alloc --victim-owner dev --press-release victim \
	    --pin-gib-s 5 --walk-map /dev/null --m2-log /dev/null --m3-dir /tmp \
	    --out-dir /tmp/sfb_bad 2>/dev/null
	@# `pinfit` without a pin pool is an ordinary device alloc wearing a
	@# control's name.
	! ./$(BIN_DIR)/home_interf_probe --row sfb_intraC --dry-run \
	    --press-sf alloc --victim-owner dev --press-release pinfit \
	    --walk-map /dev/null --m2-log /dev/null --m3-dir /tmp \
	    --out-dir /tmp/sfb_bad 2>/dev/null
	@echo "== ALL CHECKS PASSED =="

# --- housekeeping ------------------------------------------------------------
$(BIN_DIR) $(BUILD_DIR):
	mkdir -p $@

.PHONY: clean
clean:
	rm -rf $(BUILD_DIR) $(BIN_DIR)

DEPS := $(shell find $(BUILD_DIR) -name '*.d' 2>/dev/null)
-include $(sort $(DEPS))

# Portable, paper-focused checks. The RSF Python suite invokes rswb_plan_test.
ARTIFACT_TESTS := corner_test line_state_plan_test ccr_plan_test ccr_stat_test \
	tgen_abi_test tgen_prepare_test addr_map_hi_test cha_sieve_test \
	plat_pmon_cha_test plat_pmon_cha_filter_test bw_pmon_sfb_test
PYTHON ?= python3
.PHONY: artifact-check
artifact-check: $(ARTIFACT_TESTS) rswb_plan_test
	@set -e; for t in $(ARTIFACT_TESTS); do ./$(BIN_DIR)/$$t; done
	PYTHONPATH=python $(PYTHON) -m pytest -q artifact tests/unit/test_ccr_matrix.py \
		tests/unit/test_ccr_reduce.py python/experiments/dram_rw_bwlat/test_reduce_dram_rw_bwlat.py \
		python/experiments/rsf_ws_bwlat/test_reduce.py python/experiments/device_bw_lat/test_adm_split.py
