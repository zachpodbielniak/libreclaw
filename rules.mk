# rules.mk - Common build rules for libreclaw
#
# Copyright (C) 2026
# SPDX-License-Identifier: AGPL-3.0-or-later

# Generic pattern rule for object files (handles subdirectories)
$(OBJDIR)/%.o: $(SRCDIR)/%.c | $(OBJDIR)
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) -c $< -o $@

# Create build directories
$(BUILDDIR):
	mkdir -p $(BUILDDIR)

$(OBJDIR):
	mkdir -p $(OBJDIR)

# Test compilation rule
$(BUILDDIR)/tests/%: $(TESTDIR)/%.c $(LIB_STATIC)
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) -I$(SRCDIR) $< -o $@ $(LIB_STATIC) $(LDFLAGS)

# Clean rule
.PHONY: clean
clean:
	rm -rf $(BUILDDIR)
	rm -f $(PROJECT_NAME)-1.0.pc
	$(MAKE) -C $(AI_GLIB_DIR) clean 2>/dev/null || true
	$(MAKE) -C $(YAML_GLIB_DIR) clean 2>/dev/null || true

# Distclean rule
.PHONY: distclean
distclean: clean
	rm -f build/config.h
	rm -f build/lc-version.h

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
	@echo "  clean        - Remove build artifacts"
	@echo "  distclean    - Remove all generated files"
	@echo "  help         - Show this help"
	@echo ""
	@echo "Build options:"
	@echo "  DEBUG=1      - Build with debug symbols and no optimization"
	@echo "  ASAN=1       - Enable address sanitizer"
	@echo "  UBSAN=1      - Enable undefined behavior sanitizer"
	@echo "  PREFIX=/path - Set installation prefix (default: /usr/local)"
