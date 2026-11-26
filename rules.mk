# rules.mk - Common build rules for libreclaw
#
# Copyright (C) 2026
# SPDX-License-Identifier: AGPL-3.0-or-later

# Object subdirectories (derived from source list)
OBJ_DIRS := $(sort $(dir $(LIB_OBJECTS)))

# All object directories are created up front in a single mkdir via one stamp
# target.  Concurrent per-object "mkdir -p" calls under a parallel build (make
# -j) race on shared parent components and intermittently fail with
# "can't create ...o: No such file or directory"; one mkdir in one process does
# not.  The pattern rule depends on the stamp order-only so it is made exactly
# once before any compilation.
OBJ_DIRS_STAMP := $(OBJDIR)/.dirs-stamp

$(OBJ_DIRS_STAMP):
	@mkdir -p $(OBJ_DIRS)
	@touch $@

# Generic pattern rule for object files
$(OBJDIR)/%.o: $(SRCDIR)/%.c | $(OBJ_DIRS_STAMP)
	$(CC) $(CFLAGS) -c $< -o $@

# Create build directories
$(OUTDIR):
	mkdir -p $(OUTDIR)

$(OBJDIR):
	mkdir -p $(OBJDIR)

# Test compilation rule
#
# The bundled static libs are prerequisites, not just link arguments:
# without them a fix in a dep rebuilt its .a but never relinked the
# tests, so the suite kept exercising the old code and the failure
# looked like the fix not working.
#
# BUILD_OUTDIR lets a test that spawns one of our binaries find the one
# matching its own build type.  Without it those tests fall back to
# build/release, so `make DEBUG=1 test` would exercise release binaries
# -- or skip silently if only the debug tree exists.
$(OUTDIR)/tests/%: $(TESTDIR)/%.c $(LIB_STATIC) $(AI_GLIB_STATIC) \
                   $(YAML_GLIB_STATIC) $(PODOMATION_STATIC) \
                   $(LR_CRISPY_STATIC) \
                   $(MCP_GLIB_STATIC) $(HTMX_GLIB_STATIC) | $(OUTDIR)/tests
	$(CC) $(CFLAGS) -I$(SRCDIR) -DBUILD_OUTDIR='"$(OUTDIR)"' \
		$< -o $@ $(LIB_STATIC) $(PODOMATION_HOST_LIBS) $(LDFLAGS)

$(OUTDIR)/tests: | $(OUTDIR)
	mkdir -p $@

# Clean current build type.
#
# This used to clean the dependency tree as well, which made the command
# people run twenty times a day cost minutes of rebuilding -- and did it
# incompletely, so it was slow *and* wrong.  Cleaning the deps is
# `clean-deps` now, and `clean-all` is both.
.PHONY: clean
clean:
	rm -rf $(BUILDDIR)/$(BUILD_TYPE)
	rm -f $(PROJECT_NAME)-1.0.pc

# Every vendored project below this one, at any depth, in both build
# types.
#
# The list is found rather than written down, because the written one
# named the five direct deps and there are fourteen: podomation brings
# six of its own and ai-glib brings one, and those nine were never
# cleaned at all -- the next build reused them.  It also pinned DEBUG=0
# for podomation and htmx-glib, so a debug tree survived every clean
# there had ever been.
#
# A project root is a directory holding a Makefile whose parent is named
# `deps`.  That is what separates a vendored project from podomation's
# per-module Makefiles under `modules/`, which are not standalone.
# Walking the filesystem rather than asking git, so it works in an
# exported tree with no .git in it.
DEP_ROOTS = $(shell find deps -name Makefile -type f 2>/dev/null \
	| while read -r mk; do \
		dir=$$(dirname "$$mk"); \
		[ "$$(basename "$$(dirname "$$dir")")" = deps ] && echo "$$dir"; \
	done | sort)

# A missing Makefile is an uninitialised submodule and never reaches the
# loop; a clean that runs and fails names the dep and the build type and
# fails the target.  Every step used to be `2>/dev/null || true`, which
# made a dep that failed to clean indistinguishable from one that
# cleaned perfectly.
.PHONY: clean-deps
clean-deps:
	@failed=""; \
	for dir in $(DEP_ROOTS); do \
		echo "Cleaning $$dir..."; \
		for build_type in "DEBUG=0" "DEBUG=1"; do \
			$(MAKE) --no-print-directory -C "$$dir" clean $$build_type \
				>/dev/null 2>&1 || failed="$$failed $$dir($$build_type)"; \
		done; \
	done; \
	if [ -n "$$failed" ]; then \
		echo "clean-deps: these did not clean:$$failed" >&2; \
		exit 1; \
	fi

# Clean everything including deps
.PHONY: clean-all
clean-all: clean-deps
	rm -rf $(BUILDDIR)
	rm -f $(PROJECT_NAME)-1.0.pc

# Distclean rule
.PHONY: distclean
distclean: clean-all

# Help
.PHONY: help
help:
	@echo "libreclaw build system"
	@echo ""
	@echo "Targets:"
	@echo "  all          - Build library and CLI binary (default)"
	@echo "  shared       - Build shared library only"
	@echo "  static       - Build static library only"
	@echo "  binary       - Build CLI binary only"
	@echo "  test         - Build and run tests"
	@echo "  test-verbose - Build and run tests with verbose output"
	@echo "  install      - Install library, headers, and binary"
	@echo "  uninstall    - Uninstall library, headers, and binary"
	@echo "  clean        - Remove current build type ($(BUILD_TYPE)), deps left built"
	@echo "  clean-deps   - Clean every vendored dep, recursively, both build types"
	@echo "  clean-all    - Remove all build artifacts, deps included"
	@echo "  distclean    - Same as clean-all"
	@echo "  help         - Show this help"
	@echo ""
	@echo "Build options:"
	@echo "  DEBUG=1      - Build with debug symbols and no optimization"
	@echo "  ASAN=1       - Enable address sanitizer (turns GIR off; GIR=1 re-enables)"
	@echo "  UBSAN=1      - Enable undefined behavior sanitizer"
	@echo "  PREFIX=/path - Set installation prefix (default: /usr/local)"
	@echo ""
	@echo "Output directories:"
	@echo "  make         -> build/release/"
	@echo "  make DEBUG=1 -> build/debug/"
