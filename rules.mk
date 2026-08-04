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
                   $(MCP_GLIB_STATIC) $(HTMX_GLIB_STATIC) | $(OUTDIR)/tests
	$(CC) $(CFLAGS) -I$(SRCDIR) -DBUILD_OUTDIR='"$(OUTDIR)"' \
		$< -o $@ $(LIB_STATIC) $(LDFLAGS)

$(OUTDIR)/tests: | $(OUTDIR)
	mkdir -p $@

# Clean current build type and deps
.PHONY: clean
clean:
	rm -rf $(BUILDDIR)/$(BUILD_TYPE)
	rm -f $(PROJECT_NAME)-1.0.pc
	$(MAKE) -C $(AI_GLIB_DIR) clean 2>/dev/null || true
	$(MAKE) -C $(YAML_GLIB_DIR) clean 2>/dev/null || true
	$(MAKE) -C $(PODOMATION_DIR) clean DEBUG=0 2>/dev/null || true
	$(MAKE) -C $(MCP_GLIB_DIR) clean 2>/dev/null || true
	$(MAKE) -C $(HTMX_GLIB_DIR) clean DEBUG=0 2>/dev/null || true

# Clean everything including deps
.PHONY: clean-all
clean-all:
	rm -rf $(BUILDDIR)
	rm -f $(PROJECT_NAME)-1.0.pc
	$(MAKE) -C $(AI_GLIB_DIR) clean 2>/dev/null || true
	$(MAKE) -C $(YAML_GLIB_DIR) clean 2>/dev/null || true
	$(MAKE) -C $(PODOMATION_DIR) clean DEBUG=0 2>/dev/null || true
	$(MAKE) -C $(MCP_GLIB_DIR) clean 2>/dev/null || true
	$(MAKE) -C $(HTMX_GLIB_DIR) clean DEBUG=0 2>/dev/null || true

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
	@echo "  clean        - Remove current build type ($(BUILD_TYPE)) and dep builds"
	@echo "  clean-all    - Remove all build artifacts and dep builds"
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
