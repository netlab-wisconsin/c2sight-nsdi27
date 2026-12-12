# build.mk — generic build machinery for the four-layer tree.
#
# There are exactly three moving parts, and nothing else about the build is
# allowed to be special:
#
# 1. COMPILE — one path-mirroring pattern rule. Objects land at
#    build/<full/source/path>.o, so two sources with the same basename in
#    different directories can never collide, a source shared by 30 programs
#    is compiled exactly once, and no per-program compile rules exist.
#
#    Per-directory extra flags use a pattern-specific variable, declared in
#    that directory's module.mk:
#        $(BUILD_DIR)/src/bandwidth/%.o: EXTRA_CFLAGS += -mavx2
#
# 2. LINK — declared per program in its directory's module.mk:
#        PROG_foo_SRCS := src/experiments/x/foo.c $(PLAT_FULL_SRCS)
#        PROG_foo_LIBS := -lnuma
#        $(eval $(call make_prog,foo))
#        TESTS += foo                     # or BINS += foo
#
# 3. SOURCE GROUPS — the per-layer bundles ($(PLAT_*), $(DEV_*), ...) live in
#    src/layers.mk, which the root Makefile includes BEFORE any module.mk.
#
# A module.mk contains DECLARATIONS ONLY. If you find yourself writing a
# recipe (a tab-indented command line) in one, it is in the wrong file.

# repo-relative .c paths -> build/<path>.o
obj_of = $(addprefix $(BUILD_DIR)/,$(addsuffix .o,$(basename $(1))))

$(BUILD_DIR)/%.o: %.c
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) $(EXTRA_CFLAGS) -c $< -o $@

# $(sort) is load-bearing, not cosmetic: it DEDUPLICATES. Source groups
# compose (DEV_TGEN_SRCS and DEV_CLST_SRCS both pull in avmm.c), and handing
# the linker the same object twice is a multiple-definition error. Sorting the
# object list makes composition safe, at the cost of link order — which does
# not matter here because every program links whole objects, not archives.
define make_prog
$(BIN_DIR)/$(1): $(sort $(call obj_of,$(PROG_$(1)_SRCS))) | $(BIN_DIR)
	$$(CC) $$(CFLAGS) -o $$@ $$^ $$(LDFLAGS) $(PROG_$(1)_LIBS)
.PHONY: $(1)
$(1): $(BIN_DIR)/$(1)
endef
