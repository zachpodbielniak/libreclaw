# Makefile - Main build file for libreclaw
#
# Copyright (C) 2026
# SPDX-License-Identifier: AGPL-3.0-or-later
#
# Usage:
#   make                 - Release build to build/release/
#   make DEBUG=1         - Debug build to build/debug/
#   make test            - Run tests (`make tests` is the same target)
#   make install         - Install to PREFIX
#   make help            - Show all targets

# When clean and build targets appear together (e.g. make clean all -j),
# serialize them via sub-make so clean finishes before the build starts.
ifneq ($(filter clean clean-all distclean,$(MAKECMDGOALS)),)
ifneq ($(filter-out clean clean-all distclean,$(MAKECMDGOALS)),)

.PHONY: $(MAKECMDGOALS) __serialize
$(MAKECMDGOALS): __serialize ;
__serialize:
	$(MAKE) --no-print-directory $(filter clean clean-all distclean,$(MAKECMDGOALS))
	$(MAKE) --no-print-directory $(filter-out clean clean-all distclean,$(MAKECMDGOALS))

__MIXED := 1
endif
endif

ifndef __MIXED

# Capture git commit SHA for version info; append -UNSTAGED if working tree is dirty
GIT_SHA_BASE := $(shell git rev-parse --short=12 HEAD 2>/dev/null || echo "unknown")
GIT_DIRTY    := $(shell git diff --quiet && git diff --cached --quiet || echo "-UNSTAGED")
GIT_SHA      := $(GIT_SHA_BASE)$(GIT_DIRTY)

include config.mk

# rules.mk is included further down and its first rule would otherwise
# become the default goal, so a bare `make` built a directory stamp and
# nothing else.  Pin the default explicitly.
.DEFAULT_GOAL := all

# Public headers (to be installed)
PUBLIC_HEADERS = \
	$(SRCDIR)/libreclaw.h \
	$(SRCDIR)/lc-types.h \
	$(SRCDIR)/lc-enums.h \
	$(SRCDIR)/lc-error.h \
	$(SRCDIR)/core/lc-app.h \
	$(SRCDIR)/core/lc-router.h \
	$(SRCDIR)/core/lc-audio-manager.h \
	$(SRCDIR)/core/lc-attachment.h \
	$(SRCDIR)/core/lc-message.h \
	$(SRCDIR)/core/lc-reaction.h \
	$(SRCDIR)/core/lc-turn-step.h \
	$(SRCDIR)/core/lc-reply-delta.h \
	$(SRCDIR)/channel/lc-channel.h \
	$(SRCDIR)/util/lc-emoji.h \
	$(SRCDIR)/channel/lc-channel-manager.h \
	$(SRCDIR)/channel/lc-channel-info.h \
	$(SRCDIR)/channel/lc-matrix-channel.h \
	$(SRCDIR)/channel/lc-matrix-backend.h \
	$(SRCDIR)/channel/lc-device-verifier.h \
	$(SRCDIR)/channel/lc-matrix-tools.h \
	$(SRCDIR)/channel/lc-call-carrier.h \
	$(SRCDIR)/channel/lc-local-channel.h \
	$(SRCDIR)/channel/lc-cmacs-channel.h \
	$(SRCDIR)/channel/lc-clawtilla-channel.h \
	$(SRCDIR)/channel/lc-email-channel.h \
	$(SRCDIR)/channel/lc-webhook-endpoint.h \
	$(SRCDIR)/channel/lc-webhook-channel.h \
	$(SRCDIR)/bridge/lc-bridge-proto.h \
	$(SRCDIR)/bridge/lc-bridge-mcp-endpoint.h \
	$(SRCDIR)/bridge/lc-bridge-tool-info.h \
	$(SRCDIR)/bridge/lc-bridge.h \
	$(SRCDIR)/bridge/lc-bridge-tool-registry.h \
	$(SRCDIR)/bridge/lc-bridge-channel.h \
	$(SRCDIR)/bridge/lc-bridge-server.h \
	$(SRCDIR)/bridge/lc-bridge-client.h \
	$(SRCDIR)/session/lc-session.h \
	$(SRCDIR)/session/lc-failover.h \
	$(SRCDIR)/session/lc-session-key.h \
	$(SRCDIR)/session/lc-client-factory.h \
	$(SRCDIR)/session/lc-session-manager.h \
	$(SRCDIR)/session/lc-session-mcp.h \
	$(SRCDIR)/session/lc-message-tracker.h \
	$(SRCDIR)/session/lc-steer-journal.h \
	$(SRCDIR)/config/lc-config.h \
	$(SRCDIR)/config/lc-room-config.h \
	$(SRCDIR)/config/lc-provider-config.h \
	$(SRCDIR)/config/lc-provider-resolve.h \
	$(SRCDIR)/config/lc-audio-config.h \
	$(SRCDIR)/config/lc-attachments-config.h \
	$(SRCDIR)/cron/lc-cron-scheduler.h \
	$(SRCDIR)/cron/lc-cron-job.h \
	$(SRCDIR)/command/lc-command.h \
	$(SRCDIR)/hooks/lc-hooks.h \
	$(SRCDIR)/agent/lc-agent-context.h \
	$(SRCDIR)/agent/lc-subagent.h \
	$(SRCDIR)/interfaces/lc-message-filter.h \
	$(SRCDIR)/interfaces/lc-command-handler.h \
	$(SRCDIR)/interfaces/lc-health-monitor.h \
	$(SRCDIR)/interfaces/lc-stt-provider.h \
	$(SRCDIR)/interfaces/lc-tts-provider.h \
	$(SRCDIR)/interfaces/lc-audio-filter.h \
	$(SRCDIR)/interfaces/lc-audit-hook.h \
	$(SRCDIR)/db/lc-database.h \
	$(SRCDIR)/db/lc-sqlite-database.h \
	$(SRCDIR)/db/lc-postgres-database.h \
	$(SRCDIR)/audit/lc-audit-log.h \
	$(SRCDIR)/skill/lc-skill.h \
	$(SRCDIR)/skill/lc-skill-manager.h \
	$(SRCDIR)/dashboard/lc-dashboard.h \
	$(SRCDIR)/api/lc-api-key.h \
	$(SRCDIR)/api/lc-api-alias.h \
	$(SRCDIR)/api/lc-api-server.h \
	$(SRCDIR)/providers/lc-whisper-stt.h \
	$(SRCDIR)/providers/lc-whisper-cpp-stt.h \
	$(SRCDIR)/providers/lc-whisper-cli-stt.h \
	$(SRCDIR)/providers/lc-elevenlabs-tts.h \
	$(SRCDIR)/providers/lc-command-tts.h \
	$(SRCDIR)/providers/lc-http-tts.h \
	$(SRCDIR)/plugin/lc-plugin.h \
	$(SRCDIR)/plugin/lc-plugin-manager.h \
	$(SRCDIR)/podomation/lc-pod-event-types.h \
	$(SRCDIR)/podomation/lc-pod-module.h \
	$(SRCDIR)/podomation/lc-podomation.h \
	$(SRCDIR)/hatch/lc-hatch.h \
	$(SRCDIR)/otel/lc-otel.h \
	$(SRCDIR)/routing/lc-routing-config.h \
	$(SRCDIR)/routing/lc-smart-router.h \
	$(SRCDIR)/routing/lc-provider-health.h \
	$(SRCDIR)/routing/lc-cost-budget.h \
	$(SRCDIR)/routing/lc-model-price.h \
	$(SRCDIR)/core/lc-delivery-queue.h \
	$(SRCDIR)/core/lc-loop-detector.h \
	$(SRCDIR)/guardian/lc-guardian-result.h \
	$(SRCDIR)/guardian/lc-guardian-constraint.h \
	$(SRCDIR)/guardian/lc-guardian.h \
	$(SRCDIR)/guardian/lc-guardian-config.h \
	$(SRCDIR)/guardian/lc-constraint-guardian.h \
	$(SRCDIR)/guardian/lc-model-guardian.h \
	$(SRCDIR)/guardian/lc-guardian-manager.h

# Library source files
LIB_SOURCES = \
	$(SRCDIR)/lc-enums.c \
	$(SRCDIR)/lc-error.c \
	$(SRCDIR)/core/lc-attachment.c \
	$(SRCDIR)/core/lc-message.c \
	$(SRCDIR)/core/lc-reaction.c \
	$(SRCDIR)/core/lc-turn-step.c \
	$(SRCDIR)/core/lc-reply-delta.c \
	$(SRCDIR)/core/lc-router.c \
	$(SRCDIR)/core/lc-app.c \
	$(SRCDIR)/core/lc-job-work.c \
	$(SRCDIR)/core/lc-audio-manager.c \
	$(SRCDIR)/channel/lc-channel.c \
	$(SRCDIR)/channel/lc-channel-manager.c \
	$(SRCDIR)/channel/lc-channel-info.c \
	$(SRCDIR)/channel/lc-matrix-channel.c \
	$(SRCDIR)/channel/lc-mention-pill.c \
	$(SRCDIR)/channel/lc-matrix-backend.c \
	$(SRCDIR)/channel/lc-device-verifier.c \
	$(SRCDIR)/channel/lc-matrix-tools.c \
	$(SRCDIR)/channel/lc-call-carrier.c \
	$(SRCDIR)/channel/lc-local-channel.c \
	$(SRCDIR)/channel/lc-cmacs-channel.c \
	$(SRCDIR)/channel/lc-clawtilla-channel.c \
	$(SRCDIR)/channel/lc-email-channel.c \
	$(SRCDIR)/channel/lc-email-mime.c \
	$(SRCDIR)/channel/lc-email-transport.c \
	$(SRCDIR)/channel/lc-webhook-endpoint.c \
	$(SRCDIR)/channel/lc-webhook-channel.c \
	$(SRCDIR)/session/lc-session.c \
	$(SRCDIR)/session/lc-failover.c \
	$(SRCDIR)/session/lc-client-factory.c \
	$(SRCDIR)/session/lc-session-key.c \
	$(SRCDIR)/session/lc-session-manager.c \
	$(SRCDIR)/session/lc-session-mcp.c \
	$(SRCDIR)/session/lc-message-tracker.c \
	$(SRCDIR)/session/lc-steer-journal.c \
	$(SRCDIR)/config/lc-config.c \
	$(SRCDIR)/config/lc-room-config.c \
	$(SRCDIR)/config/lc-provider-config.c \
	$(SRCDIR)/config/lc-provider-resolve.c \
	$(SRCDIR)/config/lc-audio-config.c \
	$(SRCDIR)/config/lc-attachments-config.c \
	$(SRCDIR)/cron/lc-cron-scheduler.c \
	$(SRCDIR)/cron/lc-cron-job.c \
	$(SRCDIR)/command/lc-command.c \
	$(SRCDIR)/hooks/lc-hooks.c \
	$(SRCDIR)/agent/lc-agent-context.c \
	$(SRCDIR)/agent/lc-subagent.c \
	$(SRCDIR)/interfaces/lc-message-filter.c \
	$(SRCDIR)/interfaces/lc-command-handler.c \
	$(SRCDIR)/interfaces/lc-health-monitor.c \
	$(SRCDIR)/interfaces/lc-stt-provider.c \
	$(SRCDIR)/interfaces/lc-tts-provider.c \
	$(SRCDIR)/interfaces/lc-audio-filter.c \
	$(SRCDIR)/interfaces/lc-audit-hook.c \
	$(SRCDIR)/db/lc-database.c \
	$(SRCDIR)/db/lc-sqlite-database.c \
	$(SRCDIR)/db/lc-postgres-database.c \
	$(SRCDIR)/routing/lc-routing-config.c \
	$(SRCDIR)/routing/lc-smart-router.c \
	$(SRCDIR)/routing/lc-model-price.c \
	$(SRCDIR)/routing/lc-provider-health.c \
	$(SRCDIR)/routing/lc-cost-budget.c \
	$(SRCDIR)/core/lc-delivery-queue.c \
	$(SRCDIR)/core/lc-loop-detector.c \
	$(SRCDIR)/guardian/lc-guardian.c \
	$(SRCDIR)/guardian/lc-guardian-result.c \
	$(SRCDIR)/guardian/lc-guardian-constraint.c \
	$(SRCDIR)/guardian/lc-constraint-guardian.c \
	$(SRCDIR)/guardian/lc-model-guardian.c \
	$(SRCDIR)/guardian/lc-guardian-config.c \
	$(SRCDIR)/guardian/lc-guardian-manager.c \
	$(SRCDIR)/audit/lc-audit-log.c \
	$(SRCDIR)/skill/lc-skill.c \
	$(SRCDIR)/skill/lc-skill-manager.c \
	$(SRCDIR)/dashboard/lc-dashboard.c \
	$(SRCDIR)/dashboard/lc-dashboard-render.c \
	$(SRCDIR)/dashboard/lc-dashboard-pages.c \
	$(SRCDIR)/api/lc-api-key.c \
	$(SRCDIR)/api/lc-api-alias.c \
	$(SRCDIR)/api/lc-api-server.c \
	$(SRCDIR)/bridge/lc-bridge-proto.c \
	$(SRCDIR)/bridge/lc-bridge-mcp-endpoint.c \
	$(SRCDIR)/bridge/lc-bridge-tool-info.c \
	$(SRCDIR)/bridge/lc-bridge.c \
	$(SRCDIR)/bridge/lc-bridge-tool-registry.c \
	$(SRCDIR)/bridge/lc-bridge-channel.c \
	$(SRCDIR)/bridge/lc-bridge-server.c \
	$(SRCDIR)/bridge/lc-bridge-client.c \
	$(SRCDIR)/providers/lc-whisper-stt.c \
	$(SRCDIR)/providers/lc-whisper-cpp-stt.c \
	$(SRCDIR)/providers/lc-whisper-cli-stt.c \
	$(SRCDIR)/providers/lc-elevenlabs-tts.c \
	$(SRCDIR)/providers/lc-command-tts.c \
	$(SRCDIR)/providers/lc-http-tts.c \
	$(SRCDIR)/plugin/lc-plugin.c \
	$(SRCDIR)/plugin/lc-plugin-manager.c \
	$(SRCDIR)/podomation/lc-pod-event-types.c \
	$(SRCDIR)/podomation/lc-pod-filter.c \
	$(SRCDIR)/podomation/lc-pod-module.c \
	$(SRCDIR)/podomation/lc-podomation.c \
	$(SRCDIR)/hatch/lc-hatch.c \
	$(SRCDIR)/otel/lc-otel.c \
	$(SRCDIR)/util/lc-guarded-file.c \
	$(SRCDIR)/util/lc-image-file.c \
	$(SRCDIR)/util/lc-secret.c \
	$(SRCDIR)/util/lc-source.c \
	$(SRCDIR)/util/lc-spawn.c \
	$(SRCDIR)/util/lc-output.c \
	$(SRCDIR)/util/lc-http.c \
	$(SRCDIR)/util/lc-text-transform.c \
	$(SRCDIR)/util/lc-text-split.c \
	$(SRCDIR)/util/lc-emoji.c \
	$(SRCDIR)/util/lc-emoji-table.c \
	$(SRCDIR)/util/lc-audio-compress.c

# Object files
LIB_OBJECTS = $(patsubst $(SRCDIR)/%.c,$(OBJDIR)/%.o,$(LIB_SOURCES))

# Our Matrix code with end-to-end encryption (VENTURE #467, MATRIX_GLIB=1
# only; see config.mk): the matrix-glib channel (#472) and the per-agent
# crypto state it opens (#473).  One archive, liblc-matrix-1.0.a, never
# part of LIB_SOURCES, the GIR or the installed headers; only the
# libreclaw executable and the tests/matrix/ suites link it.  Its tests
# live under tests/matrix/, outside the test-*.c wildcard below, so with
# the flag off none of it is compiled.
MATRIX_SOURCES = \
	$(SRCDIR)/matrix/lc-matrix-crypto-util.c \
	$(SRCDIR)/matrix/lc-matrix-secret-store-file.c \
	$(SRCDIR)/matrix/lc-matrix-crypto-state.c \
	$(SRCDIR)/matrix/lc-matrix-glib-channel.c \
	$(SRCDIR)/matrix/lc-matrix-glib-tools.c \
	$(SRCDIR)/matrix/lc-matrix-call-media.c \
	$(SRCDIR)/matrix/lc-matrix-call.c \
	$(SRCDIR)/matrix/lc-matrix-glib-calls.c
MATRIX_OBJECTS = $(patsubst $(SRCDIR)/%.c,$(OBJDIR)/%.o,$(MATRIX_SOURCES))

# lc-sqlite-database.c compiled a second time against SQLCipher's header,
# for every MATRIX_LINK: no object linked there was compiled against one
# sqlite3.h and runs on the other library.  It stays a loose object, ahead
# of the archive group, and not a member of liblc-matrix-1.0.a: a loose
# object is always linked, so liblc's own lc-sqlite-database.o is never
# pulled in, whereas inside the group the linker could take either copy
# first, depending on which archive asked for the symbol.
MATRIX_SQLITE_OBJECT = $(OBJDIR)/matrix/lc-sqlite-database-sqlcipher.o

MATRIX_TEST_SOURCES = $(wildcard $(TESTDIR)/matrix/test-*.c)
MATRIX_TEST_BINARIES = $(patsubst $(TESTDIR)/matrix/%.c,$(OUTDIR)/tests/%,$(MATRIX_TEST_SOURCES))

# Test files
TEST_SOURCES = $(wildcard $(TESTDIR)/test-*.c)
TEST_BINARIES = $(patsubst $(TESTDIR)/%.c,$(OUTDIR)/tests/%,$(TEST_SOURCES))
ifeq ($(MATRIX_GLIB),1)
TEST_BINARIES += $(MATRIX_TEST_BINARIES)
endif

# Include common rules
include rules.mk

# Build bundled dependencies
#
# Each dependency build directory is built by exactly one rule here.
#
# AI_GLIB_MAKEVARS points ai-glib at *our* yaml-glib and mcp-glib, and
# ai-glib's own Makefile builds those two whenever their archives are
# missing (`make -C $(MCP_GLIB_DIR) build/libmcp-glib-1.0.a`, `make -C
# $(YAML_GLIB_DIR) lib`).  With nothing ordering them, deps-static
# under -j ran ai-glib's sub-make and our $(MCP_GLIB_STATIC) and
# $(YAML_GLIB_STATIC) rules at the same time, in the same directories:
# every clean build compiled and archived mcp-glib and yaml-glib twice,
# and now and then one `ranlib` read libmcp-glib-1.0.a while the other
# `ar` rewrote it -- "Bus error (core dumped)" at mcp-glib's Makefile:286
# (VENTURE #466).  The second archive also landed after ai-glib had
# compiled its first objects, so the pod-modules pass found those
# objects older than libmcp-glib-1.0.a and rebuilt and re-archived
# ai-glib as well.
#
# Order-only, so ours always run first and ai-glib finds both archives
# up to date and builds neither.  Not a normal prerequisite: this rule
# has no sources to compare against, and ai-glib's own Makefile already
# rebuilds its objects when either archive is newer.
$(AI_GLIB_STATIC): | $(MCP_GLIB_STATIC) $(YAML_GLIB_STATIC)
	@echo "Building ai-glib..."
	$(MAKE) -C $(AI_GLIB_DIR) static $(AI_GLIB_MAKEVARS) HAVE_ONNXRUNTIME=$(HAVE_ONNXRUNTIME)

$(HTMX_GLIB_STATIC):
	@echo "Building htmx-glib..."
	$(MAKE) -C $(HTMX_GLIB_DIR) static DEBUG=0 ASAN=0 UBSAN=0

$(YAML_GLIB_STATIC):
	@echo "Building yaml-glib..."
	$(MAKE) -C $(YAML_GLIB_DIR) lib DEBUG=0 ASAN=0 UBSAN=0

$(PODOMATION_STATIC):
	@echo "Building podomation..."
	$(MAKE) -C $(PODOMATION_DIR) static DEBUG=0 ASAN=0 UBSAN=0

# Build podomation loadable modules into $(OUTDIR)/modules/ so the
# locally-built binary finds them instead of system-installed ones.
.PHONY: emoji-table emoji-table-check

# The emoji table (src/util/lc-emoji-table.c) is generated from the
# vendored data in data/emoji/ and committed, so a build needs neither
# yq nor the data.  Regenerate after updating data/emoji/ (see
# data/emoji/PROVENANCE.org); emoji-table-check fails if the committed
# table no longer matches the data.
emoji-table:
	@bash tools/gen-emoji-table.sh

emoji-table-check:
	@bash $(TESTDIR)/test-emoji-table.sh

.PHONY: pod-modules
pod-modules: $(PODOMATION_STATIC) $(PODOMATION_VERSION_H)
	@echo "Building podomation modules..."
	@# podomation's "modules" target depends on neither "version" (which
	@# generates pod-version.h) nor "deps" (which builds ai-glib, needed to link
	@# the AI modules), so under -j the modules would race ahead of both.  We
	@# generate pod-version.h ourselves ($(PODOMATION_VERSION_H), a prerequisite
	@# above) and build the deps to completion first, then the modules -- never
	@# invoking podomation's "version" target, whose intermediate-file handling
	@# deletes pod-version.h out from under the module and libreclaw compiles.
	$(MAKE) -C $(PODOMATION_DIR) deps DEBUG=0 ASAN=0 UBSAN=0
	@# Build the modules with the jobserver disabled (MAKEFLAGS cleared) so the
	@# explicit -j1 is honoured.  Under the parent's jobserver the module builds
	@# run in parallel and non-deterministically drop pod-version.h; a genuinely
	@# serial module build never does.
	@# Clearing MAKEFLAGS does not clear the environment, and make
	@# exports command-line variables into it: ASAN=1 from
	@# `make DEBUG=1 ASAN=1` reached ai-glib through here and rebuilt
	@# the release archive instrumented.  So the sanitizers are pinned.
	@# Clearing MAKEFLAGS also drops the command-line variables an
	@# embedder set -- CRISPY_DIR and friends -- so podomation would fall
	@# back to its own bundled copies, which an embedder sharing one
	@# checkout does not have.  Pass them explicitly.
	MAKEFLAGS= $(MAKE) -j1 -C $(PODOMATION_DIR) modules DEBUG=0 \
		ASAN=0 UBSAN=0 HAVE_ONNXRUNTIME=$(HAVE_ONNXRUNTIME) $(POD_DEP_DIRS)
	@mkdir -p $(OUTDIR)/modules
	@# Copied to a temporary name and renamed into place, never written
	@# over the file that is already there.
	@#
	@# `cp` opens the destination with O_TRUNC, and truncating a file
	@# something has mmap'd unmaps those pages from every mapping of it --
	@# including the private, already-relocated ones, because truncate
	@# zaps COW pages too.  A long-running process with these modules
	@# loaded therefore faults the *new* file's text back in at the old
	@# addresses, over a .got.plt that has lost its relocations: the next
	@# lazily-bound call jumps to the un-based PLT stub address and the
	@# process dies with a PC of a few hundred bytes.  clawtillad did,
	@# nine seconds after a rebuild, in a podman event thread -- the only
	@# crash it has ever had, and it read as a fault in the module rather
	@# than as one in this line.
	@#
	@# rename(2) is atomic and gives the new file its own inode, so a
	@# process that already mapped the old one keeps it, intact, until it
	@# exits.  `cp -u` is kept: the common no-op case copies nothing.
	@#
	@# The temporary name is unique (mktemp, in the destination's own
	@# directory so the rename stays on one filesystem).  A fixed
	@# `$$dst.tmp` was shared by two makes copying the same module at once
	@# -- two worktrees' tests, or a parallel embedder -- and one could
	@# rename the other's half-written copy into place (VENTURE #410).
	@# A failed copy leaves its temporary file for the next clean.
	@#
	@# `bacon` is no module: it is the program the bacon module starts copies
	@# of its shell with, and looks for beside itself.  Without it a `$( )`
	@# in a rule's bacon script can hang this process (VENTURE #1020).
	@for so in $(PODOMATION_OUTDIR)/modules/*.so \
		   $(PODOMATION_OUTDIR)/modules/bacon; do \
		[ -e "$$so" ] || continue; \
		dst="$(OUTDIR)/modules/$$(basename $$so)"; \
		if [ ! -e "$$dst" ] || [ "$$so" -nt "$$dst" ]; then \
			tmp=$$(mktemp "$$dst.XXXXXX") || exit 1; \
			cp "$$so" "$$tmp" && chmod 0755 "$$tmp" && \
				mv -f "$$tmp" "$$dst" || exit 1; \
		fi; \
	done
	@echo "Podomation modules copied to $(OUTDIR)/modules/"

# ============================================================
# Client library + binary (liblc-client-1.0 + libreclaw_client)
# ============================================================

# mcp-glib bundled dependency.  MCP_GLIB_DIR / MCP_GLIB_STATIC /
# MCP_GLIB_CFLAGS / MCP_GLIB_LIBS are defined in config.mk and reused
# here so the main library and the client binary share one build.

# Minimal client library deps (no sqlite, libetpan, libpq, yaml-glib, ai-glib)
CLIENT_PKG_DEPS    = glib-2.0 gobject-2.0 gio-2.0 libsoup-3.0 json-glib-1.0
CLIENT_PKG_CFLAGS := $(shell pkg-config --cflags $(CLIENT_PKG_DEPS))
CLIENT_PKG_LIBS   := $(shell pkg-config --libs   $(CLIENT_PKG_DEPS))

# Binary deps = client deps + mcp-glib deps (superset)
CLBIN_PKG_DEPS    = glib-2.0 gobject-2.0 gio-2.0 gio-unix-2.0 libsoup-3.0 json-glib-1.0 libdex-1
CLBIN_PKG_CFLAGS := $(shell pkg-config --cflags $(CLBIN_PKG_DEPS))
# -lm: the clients link the static mcp-glib, which uses isfinite(); glibc
# inlines it, FreeBSD's libm provides it.
CLBIN_PKG_LIBS   := $(shell pkg-config --libs   $(CLBIN_PKG_DEPS)) -lm

CLIENT_SRCDIR  = clients/client
CLIENT_OBJDIR  = $(OBJDIR)/client

CLIENT_CFLAGS  = $(CFLAGS_BASE) $(CFLAGS_OPT) $(CFLAGS_SAN) $(CLIENT_PKG_CFLAGS) \
                 -DG_LOG_DOMAIN=\"LcClient\" \
                 -I$(CLIENT_SRCDIR) -I$(SRCDIR)/util

CLBIN_CFLAGS   = $(CFLAGS_BASE) $(CFLAGS_OPT) $(CFLAGS_SAN) $(CLBIN_PKG_CFLAGS) \
                 $(MCP_GLIB_CFLAGS) \
                 -DG_LOG_DOMAIN=\"libreclaw_client\" \
                 -I$(CLIENT_SRCDIR)

CLIENT_LIB_NAME   = liblc-client-1.0
CLIENT_LIB_TARGET = $(OUTDIR)/$(CLIENT_LIB_NAME).a

CLIENT_BIN_NAME   = libreclaw_client
CLIENT_BIN_TARGET = $(OUTDIR)/$(CLIENT_BIN_NAME)

CLIENT_SOURCES = \
	$(CLIENT_SRCDIR)/lc-client-error.c \
	$(CLIENT_SRCDIR)/lc-client.c

# src/util/lc-http.c is compiled into this library as well as into
# liblc-1.0: every request the client sends carries the API key, so it
# needs the same redirect refusal, and it links nothing of liblc's.  The
# helper depends on GLib, GIO and libsoup only, for exactly this reason.
CLIENT_HTTP_OBJECT = $(CLIENT_OBJDIR)/lc-http.o

CLIENT_OBJECTS = $(patsubst $(CLIENT_SRCDIR)/%.c,$(CLIENT_OBJDIR)/%.o,$(CLIENT_SOURCES)) \
                 $(CLIENT_HTTP_OBJECT)

# Build mcp-glib (default target builds both shared + static)
#
# This is now the only rule that builds $(MCP_GLIB_DIR) in a build (see
# $(AI_GLIB_STATIC)), so it pins the release configuration the way
# every other dependency rule does.  Unpinned, `make DEBUG=1` handed
# DEBUG=1 to mcp-glib through MAKEFLAGS, and the archive every release
# dependency links came out -O0.
$(MCP_GLIB_STATIC):
	@echo "Building mcp-glib..."
	$(MAKE) -C $(MCP_GLIB_DIR) DEBUG=0 ASAN=0 UBSAN=0

# Compile client library sources
$(CLIENT_OBJDIR)/%.o: $(CLIENT_SRCDIR)/%.c | $(CLIENT_OBJDIR)
	$(CC) $(CLIENT_CFLAGS) -c $< -o $@

$(CLIENT_HTTP_OBJECT): $(SRCDIR)/util/lc-http.c $(SRCDIR)/util/lc-http.h | $(CLIENT_OBJDIR)
	$(CC) $(CLIENT_CFLAGS) -c $< -o $@

$(CLIENT_OBJDIR):
	@mkdir -p $@

# Client static library
$(CLIENT_LIB_TARGET): $(CLIENT_OBJECTS) | $(OUTDIR)
	@echo "Creating $(CLIENT_LIB_NAME)..."
	$(AR) rcs $@ $(CLIENT_OBJECTS)

# Client binary (links client lib + mcp-glib)
$(CLIENT_BIN_TARGET): $(CLIENT_SRCDIR)/main.c $(CLIENT_LIB_TARGET) $(MCP_GLIB_STATIC) | $(OUTDIR)
	@echo "Building $(CLIENT_BIN_NAME)..."
	$(CC) $(CLBIN_CFLAGS) $< -o $@ \
		$(CLIENT_LIB_TARGET) $(MCP_GLIB_STATIC) \
		$(CLBIN_PKG_LIBS) $(LDFLAGS_SAN)

.PHONY: client-lib client-binary client
client-lib:    $(CLIENT_LIB_TARGET)
client-binary: $(CLIENT_LIB_TARGET) $(MCP_GLIB_STATIC) $(CLIENT_BIN_TARGET)
client:        client-binary

# ============================================================
# bridge-mcp shim (libreclaw-bridge-mcp)
# ------------------------------------------------------------
# Stdio MCP server that proxies tool dispatch into the bridge
# tool registry over libreclaw's REST API.  Goes in a Claude
# Code `.mcp.json' so claude-code sees bridge-exposed tools.
# Links against system libsoup3/json-glib + bundled mcp-glib.
# ============================================================

BRIDGE_MCP_SRCDIR  = clients/bridge-mcp
BRIDGE_MCP_BIN     = $(OUTDIR)/libreclaw-bridge-mcp

BRIDGE_MCP_CFLAGS  = $(CFLAGS_BASE) $(CFLAGS_OPT) $(CFLAGS_SAN) \
                     $(CLBIN_PKG_CFLAGS) $(MCP_GLIB_CFLAGS) \
                     -DG_LOG_DOMAIN=\"libreclaw-bridge-mcp\" \
                     -I$(SRCDIR)/util

# The shim sends the bridge token on every request, so it shares
# liblc's redirect refusal (src/util/lc-http.c) -- compiled in directly,
# since the shim links neither liblc nor liblc-client.
BRIDGE_MCP_SOURCES = $(BRIDGE_MCP_SRCDIR)/main.c $(SRCDIR)/util/lc-http.c

$(BRIDGE_MCP_BIN): $(BRIDGE_MCP_SOURCES) $(SRCDIR)/util/lc-http.h $(MCP_GLIB_STATIC) | $(OUTDIR)
	@echo "Building libreclaw-bridge-mcp..."
	$(CC) $(BRIDGE_MCP_CFLAGS) $(BRIDGE_MCP_SOURCES) -o $@ \
		$(MCP_GLIB_STATIC) \
		$(CLBIN_PKG_LIBS) $(LDFLAGS_SAN)

.PHONY: bridge-mcp
bridge-mcp: $(BRIDGE_MCP_BIN)

# ============================================================
# libreclaw-mcp-server
# ------------------------------------------------------------
# Scoped stdio MCP server exposing the LibreClaw REST surface
# to any MCP client.  Unlike bridge-mcp it links the client
# library rather than raw libsoup, since most endpoints already
# have LcClient wrappers.  Multi-file, so it needs its own
# object dir and pattern rule.
# ============================================================

MCP_SERVER_SRCDIR = clients/mcp-server
MCP_SERVER_BIN    = $(OUTDIR)/libreclaw-mcp-server
MCP_SERVER_SOURCES = $(MCP_SERVER_SRCDIR)/main.c \
                     $(MCP_SERVER_SRCDIR)/lc-mcp-tools.c

MCP_SERVER_CFLAGS = $(CFLAGS_BASE) $(CFLAGS_OPT) $(CFLAGS_SAN) \
                    $(CLBIN_PKG_CFLAGS) $(MCP_GLIB_CFLAGS) \
                    -DG_LOG_DOMAIN=\"libreclaw-mcp-server\" \
                    -I$(CLIENT_SRCDIR) -I$(MCP_SERVER_SRCDIR)

$(MCP_SERVER_BIN): $(MCP_SERVER_SOURCES) $(CLIENT_LIB_TARGET) $(MCP_GLIB_STATIC) | $(OUTDIR)
	@echo "Building libreclaw-mcp-server..."
	$(CC) $(MCP_SERVER_CFLAGS) $(MCP_SERVER_SOURCES) -o $@ \
		$(CLIENT_LIB_TARGET) $(MCP_GLIB_STATIC) \
		$(CLBIN_PKG_LIBS) $(LDFLAGS_SAN)

.PHONY: mcp-server
mcp-server: $(MCP_SERVER_BIN)

# These tests spawn the binary under test, so it has to exist before
# they run.  Without this `make test` on a clean tree skips the MCP
# ones, and a skipped policy test looks exactly like a passing one.
# test-subagent-run execs $(BIN_TARGET).  `make clean` deletes that
# binary, and linking the test does not rebuild the CLI, so the suite
# failed unless `make all` had already run.
$(OUTDIR)/tests/test-mcp-server:       $(MCP_SERVER_BIN)
$(OUTDIR)/tests/test-mcp-server:       $(TESTDIR)/slow-api.h
$(OUTDIR)/tests/test-bridge-mcp-shim:  $(BRIDGE_MCP_BIN)
$(OUTDIR)/tests/test-subagent-run:     $(BIN_TARGET)

# test-plugin loads a real plugin module (VENTURE #853), built from
# tests/plugin-fixtures/ -- outside the test-*.c wildcard -- as a shared
# object whose LcPlugin symbols stay undefined: the test binary is linked
# with --export-dynamic (PODOMATION_HOST_LIBS) and supplies them, as the
# libreclaw executable does for a deployed plugin.  Never put it in
# tests/plugins/: the manager scans <exe_dir>/plugins/ for every test.
TEST_PLUGIN_DIR = $(OUTDIR)/tests/plugin-fixtures
TEST_PLUGINS = $(TEST_PLUGIN_DIR)/liblc-plugin-fail-activate.so

$(TEST_PLUGIN_DIR)/liblc-plugin-%.so: $(TESTDIR)/plugin-fixtures/%.c $(LIB_STATIC) | $(OUTDIR)/tests
	mkdir -p $(TEST_PLUGIN_DIR)
	$(CC) $(CFLAGS) -fPIC -shared -I$(SRCDIR) $< -o $@ $(LDFLAGS_SAN)

# The plugins under plugins/, built by the recipe of `make plugins` itself
# and loaded by test-plugin.  Nothing else ran that recipe, and it stayed
# broken from the day libreclaw.h included a bundled header (VENTURE
# #1100).  Not into $(PLUGIN_OUTDIR): $(BIN_TARGET) loads what is there.
TEST_SHIPPED_DIR = $(OUTDIR)/tests/shipped-plugins
TEST_SHIPPED = $(TEST_SHIPPED_DIR)/liblc-plugin-example.so

$(TEST_SHIPPED): $(wildcard $(PLUGINS_SRCDIR)/*/*.[ch]) config.mk $(LIB_STATIC) | $(OUTDIR)/tests
	$(MAKE) --no-print-directory plugins PLUGIN_OUTDIR=$(TEST_SHIPPED_DIR)

$(OUTDIR)/tests/test-plugin: $(TEST_PLUGINS) $(TEST_SHIPPED)
$(OUTDIR)/tests/test-plugin: private CFLAGS += \
	-DTEST_PLUGIN_DIR='"$(abspath $(TEST_PLUGIN_DIR))"' \
	-DTEST_SHIPPED_DIR='"$(abspath $(TEST_SHIPPED_DIR))"'

# rewrite.so is a filter the reply-parts test loads by path.  Not in
# TEST_PLUGIN_DIR: test-plugin scans that directory, and a plugin that
# activates would be one more loaded module than that test counts.
REPLY_PLUGIN_DIR = $(OUTDIR)/tests/reply-plugins
SUPPRESS_PLUGIN_DIR = $(OUTDIR)/tests/suppress-plugins
REPLY_PLUGIN = $(REPLY_PLUGIN_DIR)/liblc-plugin-rewrite.so
SUPPRESS_PLUGIN = $(SUPPRESS_PLUGIN_DIR)/liblc-plugin-suppress.so

$(REPLY_PLUGIN): $(TESTDIR)/plugin-fixtures/rewrite.c $(LIB_STATIC) | $(OUTDIR)/tests
	mkdir -p $(REPLY_PLUGIN_DIR)
	$(CC) $(CFLAGS) -fPIC -shared -I$(SRCDIR) $< -o $@ $(LDFLAGS_SAN)

$(SUPPRESS_PLUGIN): $(TESTDIR)/plugin-fixtures/suppress.c $(LIB_STATIC) | $(OUTDIR)/tests
	mkdir -p $(SUPPRESS_PLUGIN_DIR)
	$(CC) $(CFLAGS) -fPIC -shared -I$(SRCDIR) $< -o $@ $(LDFLAGS_SAN)

$(OUTDIR)/tests/test-reply-parts-live: $(REPLY_PLUGIN) $(SUPPRESS_PLUGIN)
$(OUTDIR)/tests/test-reply-parts-live: private CFLAGS += \
	-DTEST_REPLY_PLUGIN='"$(abspath $(REPLY_PLUGIN))"' \
	-DTEST_SUPPRESS_PLUGIN='"$(abspath $(SUPPRESS_PLUGIN))"'

# test-client-async exercises liblc-client, which liblc does not contain
# (VENTURE #704), so it links the client library instead.
$(OUTDIR)/tests/test-client-async: $(TESTDIR)/test-client-async.c \
                                   $(TESTDIR)/slow-api.h \
                                   $(CLIENT_LIB_TARGET) | $(OUTDIR)/tests
	$(CC) $(CLIENT_CFLAGS) $< -o $@ $(CLIENT_LIB_TARGET) \
		$(CLIENT_PKG_LIBS) $(LDFLAGS_SAN)

# Default target
#
# Under a parallel build (make -j) the bundled dependency sub-makes
# (podomation, ai-glib, yaml-glib, mcp-glib) generate headers such as
# pod-version.h and their own object trees that libreclaw's compilation
# depends on.  Those recursive sub-makes share the jobserver and race against
# libreclaw's own object compilation, which intermittently fails with
# "pod-version.h: No such file" or "can't create ...o".  Build the bundled
# static libraries to completion in a first serialized pass, then build the
# rest of the tree with the dependencies already in place.
.PHONY: all all-impl deps-static check-submodules

# Every bundled dependency, for the staleness check below.
BUNDLED_SUBMODULES = $(AI_GLIB_DIR) $(YAML_GLIB_DIR) $(PODOMATION_DIR) \
                     $(MCP_GLIB_DIR) $(HTMX_GLIB_DIR) $(MATRIX_GLIB_DIR)

#
# Warn when a bundled dependency is BEHIND the commit this tree records.
#
# `git pull` does not update submodules unless submodule.recurse is set,
# and it is not set by default.  So a perfectly ordinary pull leaves
# deps/ at whatever it was, the build links that older code without
# complaint, and the resulting binary does not behave like its source.
# That has now twice produced a bug report against a fix that was
# already committed -- the second time costing an evening and five
# failed production jobs -- with nothing anywhere saying why.
#
# Deliberately only fires when the submodule is behind, never when it is
# AHEAD: working in a dependency and bumping the gitlink afterwards is
# the normal way to change one, and a warning on every build during that
# is noise that trains people to ignore it.  "Behind" means the recorded
# commit is not reachable from the submodule's HEAD.
#
# A warning rather than an error for the same reason.  Silent is the
# failure mode being fixed here; blocking someone mid-change is not an
# improvement on it.
#
check-submodules:
	@git rev-parse --git-dir >/dev/null 2>&1 || exit 0; \
	stale=""; \
	for d in $(BUNDLED_SUBMODULES); do \
	    want=`git rev-parse "HEAD:$$d" 2>/dev/null` || continue; \
	    [ -d "$$d/.git" ] || [ -f "$$d/.git" ] || continue; \
	    git -C "$$d" cat-file -e "$$want^{commit}" 2>/dev/null || { \
	        stale="$$stale $$d"; continue; }; \
	    git -C "$$d" merge-base --is-ancestor "$$want" HEAD 2>/dev/null || \
	        stale="$$stale $$d"; \
	done; \
	if [ -n "$$stale" ]; then \
	    echo ""; \
	    echo "  ============================================================"; \
	    echo "  WARNING: bundled dependencies are BEHIND this tree:"; \
	    for d in $$stale; do echo "      $$d"; done; \
	    echo ""; \
	    echo "  You are about to build against older dependency code than"; \
	    echo "  this commit records, so the binary will not behave like its"; \
	    echo "  source.  Fix with:"; \
	    echo ""; \
	    echo "      git submodule update --init --recursive"; \
	    echo ""; \
	    echo "  ('git pull' does not do this unless submodule.recurse is set.)"; \
	    echo "  ============================================================"; \
	    echo ""; \
	fi

all:
	@$(MAKE) --no-print-directory check-submodules
	@$(MAKE) --no-print-directory deps-static
	@$(MAKE) --no-print-directory pod-modules
	@$(MAKE) --no-print-directory all-impl

# Phase 1: the bundled static libraries.  Their recursive sub-makes share the
# jobserver and generate headers/object trees that later phases depend on.
deps-static: $(AI_GLIB_STATIC) $(YAML_GLIB_STATIC) $(PODOMATION_STATIC) $(MCP_GLIB_STATIC) $(HTMX_GLIB_STATIC) \
             $(if $(filter 1,$(MATRIX_GLIB)),$(MATRIX_GLIB_STATIC))

# Phase 2: pod-modules runs on its own (see the pod-modules recipe) so that
# podomation's fragile module sub-builds do not race against the sibling
# dependency builds of phase 1 or libreclaw's compilation in phase 3.
#
# Phase 3: libreclaw's own native compilation, with every dependency already
# built, so no recursive sub-make is in flight to race against it.
all-impl: $(OUTDIR)/lc-version.h shared static binary $(PROJECT_NAME)-1.0.pc client bridge-mcp mcp-server gir

# Generate lc-version.h from template.
#
# config.mk is a prerequisite, not just the template: the version numbers
# live there, so without it a version bump does not regenerate the header.
# The build then links liblc-1.0.so.<new> while lc-version.h still reports
# the old numbers -- and LC_CHECK_VERSION(<new>) returns FALSE against a
# library that genuinely is that version.  That is a silent wrong answer,
# and it survives any number of rebuilds until someone happens to touch the
# template or run clean.
$(OUTDIR)/lc-version.h: $(SRCDIR)/lc-version.h.in config.mk | $(OUTDIR)
	@echo "Generating lc-version.h..."
	@sed -e 's/@VERSION_MAJOR@/$(VERSION_MAJOR)/g' \
	     -e 's/@VERSION_MINOR@/$(VERSION_MINOR)/g' \
	     -e 's/@VERSION_MICRO@/$(VERSION_MICRO)/g' \
	     $< > $@

# What the matrix-glib archives were built from (VENTURE #601).
#
# The archive rule below used to have no prerequisites, so it ran only
# when an archive was missing -- and `make clean` leaves
# deps/matrix-glib/build alone.  Moving the gitlink in an existing tree
# (a pin bump, a checkout, a bisect) then linked the OLD matrix-glib
# without a word: the first test of the v0.22.2 security fix ran against
# v0.22.1's archive.  matrix-glib's own orm-glib rule has the same shape
# one level down, so asking its make to decide is not enough either.
#
# The stamp holds matrix-glib's HEAD, the commits of its submodules
# (orm-glib, vodozemac) and a hash of uncommitted changes in all three.
# It is recomputed on every build and rewritten only when it differs, so
# an unchanged tree relinks nothing; a changed one makes the archive rule
# below run, which removes the three archives so that every level
# rebuilds what changed (objects by their own mtimes, the shim by cargo's
# own fingerprinting).  Outside git the fingerprint is a constant and the
# old behaviour -- build when missing -- is what is left.
MATRIX_GLIB_STAMP = $(MATRIX_GLIB_DIR)/build/.libreclaw-source-stamp

.PHONY: matrix-glib-stamp-force
$(MATRIX_GLIB_STAMP): matrix-glib-stamp-force
	@mkdir -p $(dir $@)
	@{ for d in $(MATRIX_GLIB_DIR) $(MATRIX_ORM_GLIB_DIR) $(MATRIX_GLIB_DIR)/deps/vodozemac; do \
	    git -C "$$d" rev-parse --is-inside-work-tree >/dev/null 2>&1 || continue; \
	    echo "$$d `git -C "$$d" rev-parse HEAD 2>/dev/null`" \
	         "`git -C "$$d" diff HEAD 2>/dev/null | cksum`"; \
	  done; } > $@.tmp
	@if cmp -s $@.tmp $@; then rm -f $@.tmp; else mv -f $@.tmp $@; fi

# matrix-glib and what it links (orm-glib with SQLCipher, the vodozemac
# shim), built by one recipe: a grouped target, so -j never runs it twice.
# No GIR; MatrixRTC because an agent can be called (VENTURE #1050).  The `rm` is what makes
# a changed stamp a rebuild: see MATRIX_GLIB_STAMP above.
$(MATRIX_GLIB_STATIC) $(MATRIX_RTC_STATIC) $(MATRIX_ORM_GLIB_STATIC) $(MATRIX_MVZ_STATIC) &: $(MATRIX_GLIB_STAMP)
	@if [ ! -f $(MATRIX_GLIB_DIR)/Makefile ] || [ ! -f $(MATRIX_ORM_GLIB_DIR)/Makefile ]; then \
	    echo "MATRIX_GLIB=1 needs $(MATRIX_GLIB_DIR) and its submodules:" \
	         "git submodule update --init --recursive $(MATRIX_GLIB_DIR)" >&2; \
	    exit 1; \
	fi
	@missing=""; for p in $(MATRIX_RTC_PKG_DEPS); do pkg-config --exists $$p || missing="$$missing $$p"; done; \
	if [ -n "$$missing" ]; then \
	    echo "MATRIX_GLIB=1 needs these pkg-config packages for calls:$$missing" >&2; \
	    echo "Fedora: gstreamer1-devel gstreamer1-plugins-base-devel gstreamer1-plugins-bad-free-devel" >&2; \
	    exit 1; \
	fi
	@echo "Building bundled matrix-glib..."
	rm -f $(MATRIX_GLIB_STATIC) $(MATRIX_RTC_STATIC) $(MATRIX_ORM_GLIB_STATIC) $(MATRIX_MVZ_STATIC)
	$(MAKE) --no-print-directory -C $(MATRIX_GLIB_DIR) $(MATRIX_GLIB_MAKEVARS) \
		deps build/release/libmatrix-glib-1.0.a \
		build/release/libmatrix-glib-rtc-1.0.a

# The matrix objects see matrix-glib's headers; nothing else does.
# liblc is order-only: it brings lc-version.h and every other bundled
# dependency's generated headers with it.
$(MATRIX_OBJECTS): $(OBJDIR)/%.o: $(SRCDIR)/%.c $(MATRIX_GLIB_STATIC) | $(LIB_STATIC)
	@mkdir -p $(@D)
	$(CC) $(CFLAGS) $(MATRIX_GLIB_CFLAGS) -c $< -o $@

# liblc's SQLite backend again, against SQLCipher's sqlite3.h (see
# MATRIX_SQLITE_OBJECT above).  SQLCipher's include directory comes first.
$(MATRIX_SQLITE_OBJECT): $(SRCDIR)/db/lc-sqlite-database.c | $(LIB_STATIC)
	@mkdir -p $(@D)
	$(CC) $(MATRIX_SQLCIPHER_CFLAGS) $(CFLAGS) -c $< -o $@

$(MATRIX_LIB_STATIC): $(MATRIX_OBJECTS) | $(OUTDIR)
	@echo "Creating matrix library..."
	@rm -f $@
	$(AR) rcs $@ $(MATRIX_OBJECTS)

# Everything MATRIX_LINK names, as prerequisites: a rebuilt archive
# relinks the executable and the suites (the rules.mk rule's reasoning).
MATRIX_LINK_DEPS = $(MATRIX_SQLITE_OBJECT) $(MATRIX_LIB_STATIC) $(LIB_STATIC) \
                   $(MATRIX_RTC_STATIC) $(MATRIX_GLIB_STATIC) $(MATRIX_ORM_GLIB_STATIC) $(MATRIX_MVZ_STATIC) \
                   $(AI_GLIB_STATIC) $(YAML_GLIB_STATIC) $(PODOMATION_STATIC) \
                   $(LR_CRISPY_STATIC) $(MCP_GLIB_STATIC) $(HTMX_GLIB_STATIC)

# The suites of the matrix code link exactly what the executable links
# (MATRIX_LINK, SQLCipher as the process's SQLite) and also see
# matrix-glib's test mocks and private headers (MATRIX_TEST_CFLAGS).
$(MATRIX_TEST_BINARIES): $(OUTDIR)/tests/%: $(TESTDIR)/matrix/%.c $(TESTDIR)/matrix/mock-livekit.c $(MATRIX_LINK_DEPS) | $(OUTDIR)/tests
	$(CC) $(CFLAGS) $(MATRIX_GLIB_CFLAGS) $(MATRIX_TEST_CFLAGS) \
		-I$(SRCDIR) -DBUILD_OUTDIR='"$(OUTDIR)"' \
		$< $(MATRIX_SQLITE_OBJECT) -o $@ $(MATRIX_LINK)

# Compiled against the SQLCipher header, like the object it probes.
$(OUTDIR)/tests/test-matrix-sqlcipher: private CFLAGS += $(MATRIX_SQLCIPHER_CFLAGS)

.PHONY: matrix
matrix: $(MATRIX_LIB_STATIC)

ifeq ($(MATRIX_GLIB),1)
all-impl: $(MATRIX_LIB_STATIC)
endif

# Shared library
.PHONY: shared
shared: $(LIB_SHARED)

$(LIB_SHARED): $(LIB_OBJECTS) $(MCP_GLIB_STATIC) | $(OUTDIR)
	@echo "Linking shared library..."
	$(CC) -shared -Wl,-soname,$(LIB_SONAME) -o $@ $(LIB_OBJECTS) $(GIR_BUNDLED_LIBS) $(LDFLAGS)
	@cd $(OUTDIR) && ln -sf $(notdir $(LIB_SHARED)) $(LIB_SONAME) 2>/dev/null || true
	@cd $(OUTDIR) && ln -sf $(LIB_SONAME) $(LIB_NAME).so 2>/dev/null || true

# Static library
.PHONY: static
static: $(LIB_STATIC)

$(LIB_STATIC): $(LIB_OBJECTS) $(MCP_GLIB_STATIC) | $(OUTDIR)
	@echo "Creating static library..."
	$(AR) rcs $@ $(LIB_OBJECTS)

# CLI binary
.PHONY: binary
binary: $(BIN_TARGET)

CLI_SOURCES = clients/cli/main.c clients/cli/lc-hatch.c clients/cli/lc-audit.c clients/cli/lc-migrate.c clients/cli/lc-subagent-cli.c clients/cli/lc-subagent-run.c clients/cli/lc-usage.c clients/cli/lc-skill-cli.c clients/cli/lc-matrix-verify.c

# Embed data/default-config.yaml into a generated C header at build time.
# The awk script escapes backslashes and double-quotes, then wraps each line
# in a C string literal so main.c can #include it directly.
DEFAULT_CONFIG_SRC = data/default-config.yaml
DEFAULT_CONFIG_H   = $(OUTDIR)/lc-default-config.h

$(DEFAULT_CONFIG_H): $(DEFAULT_CONFIG_SRC) | $(OUTDIR)
	@echo "Generating $(notdir $@) from $(DEFAULT_CONFIG_SRC)..."
	@printf 'static const gchar default_config_yaml[] =\n' > $@
	@awk '{ gsub(/\\/, "\\\\"); gsub(/"/, "\\\""); printf "    \"%s\\n\"\n", $$0 }' $< >> $@
	@printf '    ;\n' >> $@

ifeq ($(MATRIX_GLIB),1)
# With the matrix-glib channel: main() installs its factory, and the link
# line is MATRIX_LINK (SQLCipher in place of SQLite; see config.mk).
$(BIN_TARGET): $(CLI_SOURCES) $(MATRIX_LINK_DEPS) $(DEFAULT_CONFIG_H) | $(OUTDIR) $(OUTDIR)/lc-version.h $(PODOMATION_VERSION_H)
	@echo "Building CLI binary (matrix-glib, SQLCipher)..."
	$(CC) $(CFLAGS) $(MATRIX_GLIB_CFLAGS) -I$(SRCDIR) $(CLI_SOURCES) $(MATRIX_SQLITE_OBJECT) -o $@ $(MATRIX_LINK)
else
$(BIN_TARGET): $(CLI_SOURCES) $(LIB_STATIC) $(LR_CRISPY_STATIC) $(DEFAULT_CONFIG_H) | $(OUTDIR) $(OUTDIR)/lc-version.h $(PODOMATION_VERSION_H)
	@echo "Building CLI binary..."
	$(CC) $(CFLAGS) -I$(SRCDIR) $(CLI_SOURCES) -o $@ $(LIB_STATIC) $(PODOMATION_HOST_LIBS) $(LDFLAGS)
endif

# A guard on the link order (docs/design/sqlcipher-sqlite.org): SQLCipher in
# the executable's NEEDED list, ahead of any plain SQLite.  `make test` runs
# it with MATRIX_GLIB=1.
.PHONY: link-order-check
link-order-check: $(BIN_TARGET)
	@bash $(TESTDIR)/test-link-order.sh $(BIN_TARGET)

# Ensure lc-version.h and deps exist before compiling.
# htmx-glib is listed because its build generates htmx-version.h, which
# src/htmx-glib.h includes -- so the dashboard objects cannot compile until
# htmx-glib has been built.  Without this the "static" target (used by
# downstreams that do not go through "all"/"deps-static") fails on a missing
# htmx-version.h.
$(LIB_OBJECTS): $(OUTDIR)/lc-version.h $(AI_GLIB_STATIC) $(YAML_GLIB_STATIC) $(PODOMATION_STATIC) $(HTMX_GLIB_STATIC)

# podomation.h (included transitively by libreclaw's sources) pulls in
# pod-version.h, which podomation only generates via its "version" target -- and
# its module build treats it as intermediate and removes it on exit (flakily,
# under the shared jobserver).  Rather than depend on podomation's build to keep
# it alive, generate it directly from podomation's template into podomation's
# output dir (where our -I already points), as an order-only prerequisite of
# every target that compiles a podomation-including source.  Order-only so a
# newer header does not force a rebuild.
PODOMATION_VERSION_H = $(PODOMATION_OUTDIR)/pod-version.h
$(PODOMATION_VERSION_H): $(PODOMATION_DIR)/src/pod-version.h.in
	@mkdir -p $(dir $@)
	@maj=`sed -n 's/^VERSION_MAJOR *= *//p' $(PODOMATION_DIR)/config.mk`; \
	 min=`sed -n 's/^VERSION_MINOR *= *//p' $(PODOMATION_DIR)/config.mk`; \
	 mic=`sed -n 's/^VERSION_MICRO *= *//p' $(PODOMATION_DIR)/config.mk`; \
	 sed -e "s/@VERSION_MAJOR@/$$maj/g" \
	     -e "s/@VERSION_MINOR@/$$min/g" \
	     -e "s/@VERSION_MICRO@/$$mic/g" $< > $@

$(LIB_OBJECTS): | $(PODOMATION_VERSION_H)

# pkg-config file
#
# config.mk is a prerequisite, not just the template -- the same rule the
# generated version header already follows, and for the same reason:
# PREFIX, LIBDIR, INCLUDEDIR, VERSION and BUNDLED_DEPS all live there, so
# editing one has to reach the file that reports them.
#
# That is not the whole of it, because PREFIX is `?=` and usually arrives
# on the *command line*, which changes no file at all.  A .pc generated
# once at the default prefix therefore stays newer than both
# prerequisites for ever, and `make install PREFIX=/somewhere` installs a
# file naming /usr/local -- so `pkg-config --cflags` points a consumer at
# a directory nothing was written to and the compile fails on a missing
# header with nothing to say the prefix was the reason.  Reproduced
# exactly that way against a staged install, which is why `install`
# regenerates it below rather than trusting the timestamp.
$(PROJECT_NAME)-1.0.pc: $(PROJECT_NAME)-1.0.pc.in config.mk
	@echo "Generating pkg-config file..."
	@sed -e 's|@PREFIX@|$(PREFIX)|g' \
	     -e 's|@LIBDIR@|$(LIBDIR)|g' \
	     -e 's|@INCLUDEDIR@|$(INCLUDEDIR)|g' \
	     -e 's|@VERSION@|$(VERSION)|g' \
	     -e 's|@BUNDLED_CFLAGS@|$(BUNDLED_PC_CFLAGS)|g' \
	     $< > $@

# Force a regeneration.  The prefix a .pc names is only settled by the
# command line that installs it, and no prerequisite can see that.
.PHONY: pkgconfig
pkgconfig:
	@rm -f $(PROJECT_NAME)-1.0.pc
	@$(MAKE) --no-print-directory $(PROJECT_NAME)-1.0.pc

# Tests
#
# Every test binary runs through tests/cli-guard.sh (VENTURE #733): a
# stand-in for each AI CLI is first on PATH, so a fixture that reaches
# a real one fails, naming it, instead of running it.
#
# `tests` is also a directory, so without .PHONY `make tests` (and
# `make clean tests`) decides the directory is up to date and never
# builds $(BIN_TARGET) or runs anything.
.PHONY: test tests
tests: test
test: $(BIN_TARGET) $(TEST_BINARIES) pod-modules
	@echo "Running tests..."
	@for test in $(TEST_BINARIES); do \
		echo "Running $$test..."; \
		bash $(TESTDIR)/cli-guard.sh run $(OUTDIR)/tests/cli-guard $$test || exit 1; \
	done
	@echo "Running build-system tests..."
	@LC_BUILD_DIR=$(OUTDIR) bash $(TESTDIR)/test-cli-guard.sh || exit 1
	@bash $(TESTDIR)/test-gir-autodetect.sh || exit 1
	@bash $(TESTDIR)/test-submodule-check.sh || exit 1
	@bash $(TESTDIR)/test-matrix-glib-rebuild.sh || exit 1
	@LC_BUILD_DIR=$(abspath $(OUTDIR)) bash $(TESTDIR)/test-version-header.sh || exit 1
	@bash $(TESTDIR)/test-pkgconfig.sh || exit 1
	@bash $(TESTDIR)/test-source-helpers.sh || exit 1
	@bash $(TESTDIR)/test-loop-spawn.sh || exit 1
	@bash $(TESTDIR)/test-http-constructors.sh || exit 1
	@bash $(TESTDIR)/test-dashboard-routes.sh || exit 1
	@bash $(TESTDIR)/test-emoji-table.sh || exit 1
	@LC_BUILD_DIR=$(OUTDIR) bash $(TESTDIR)/test-embedded-no-matrix-glib.sh || exit 1
	@if [ "$(MATRIX_GLIB)" = 1 ]; then bash $(TESTDIR)/test-link-order.sh $(BIN_TARGET) || exit 1; fi
	@if [ "$(MATRIX_GLIB)" = 1 ]; then bash $(TESTDIR)/test-matrix-forget.sh $(BIN_TARGET) || exit 1; fi
	@rc=0; LC_BUILD_DIR=$(OUTDIR) LC_POD_MODULE_DIR=$(abspath $(OUTDIR)/modules) \
		bash $(TESTDIR)/test-pod-module-symbols.sh || rc=$$?; \
		if [ "$$rc" -eq 77 ]; then echo "test-pod-module-symbols.sh skipped (exit 77)"; \
		elif [ "$$rc" -ne 0 ]; then exit "$$rc"; fi
	@echo "All tests passed!"

.PHONY: test-verbose
test-verbose: $(BIN_TARGET) $(TEST_BINARIES) pod-modules
	@echo "Running tests (verbose)..."
	@for test in $(TEST_BINARIES); do \
		echo "Running $$test..."; \
		G_TEST_VERBOSE=1 bash $(TESTDIR)/cli-guard.sh run $(OUTDIR)/tests/cli-guard $$test || exit 1; \
	done
	@echo "Running build-system tests..."
	@LC_BUILD_DIR=$(OUTDIR) bash $(TESTDIR)/test-cli-guard.sh || exit 1
	@bash $(TESTDIR)/test-gir-autodetect.sh || exit 1
	@bash $(TESTDIR)/test-submodule-check.sh || exit 1
	@bash $(TESTDIR)/test-matrix-glib-rebuild.sh || exit 1
	@LC_BUILD_DIR=$(abspath $(OUTDIR)) bash $(TESTDIR)/test-version-header.sh || exit 1
	@bash $(TESTDIR)/test-pkgconfig.sh || exit 1
	@bash $(TESTDIR)/test-source-helpers.sh || exit 1
	@bash $(TESTDIR)/test-loop-spawn.sh || exit 1
	@bash $(TESTDIR)/test-http-constructors.sh || exit 1
	@bash $(TESTDIR)/test-dashboard-routes.sh || exit 1
	@rc=0; LC_BUILD_DIR=$(OUTDIR) LC_POD_MODULE_DIR=$(abspath $(OUTDIR)/modules) \
		bash $(TESTDIR)/test-pod-module-symbols.sh || rc=$$?; \
		if [ "$$rc" -eq 77 ]; then echo "test-pod-module-symbols.sh skipped (exit 77)"; \
		elif [ "$$rc" -ne 0 ]; then exit "$$rc"; fi
	@echo "All tests passed!"

# Installation
.PHONY: install
install: all install-gir install-visualizer
	@echo "Installing to $(PREFIX)..."
	@# Before anything else: PREFIX usually arrives on the command line,
	@# so the .pc sitting in the tree may name whatever prefix the last
	@# build used.  Installing that one hands every consumer an
	@# includedir nothing was written to.
	@$(MAKE) --no-print-directory pkgconfig
	install -d $(DESTDIR)$(LIBDIR)
	install -d $(DESTDIR)$(INCLUDEDIR)/$(PROJECT_NAME)-1.0
	install -d $(DESTDIR)$(INCLUDEDIR)/$(PROJECT_NAME)-1.0/core
	install -d $(DESTDIR)$(INCLUDEDIR)/$(PROJECT_NAME)-1.0/channel
	install -d $(DESTDIR)$(INCLUDEDIR)/$(PROJECT_NAME)-1.0/session
	install -d $(DESTDIR)$(INCLUDEDIR)/$(PROJECT_NAME)-1.0/config
	install -d $(DESTDIR)$(INCLUDEDIR)/$(PROJECT_NAME)-1.0/cron
	install -d $(DESTDIR)$(INCLUDEDIR)/$(PROJECT_NAME)-1.0/command
	install -d $(DESTDIR)$(INCLUDEDIR)/$(PROJECT_NAME)-1.0/hooks
	install -d $(DESTDIR)$(INCLUDEDIR)/$(PROJECT_NAME)-1.0/agent
	install -d $(DESTDIR)$(INCLUDEDIR)/$(PROJECT_NAME)-1.0/interfaces
	install -d $(DESTDIR)$(INCLUDEDIR)/$(PROJECT_NAME)-1.0/db
	install -d $(DESTDIR)$(INCLUDEDIR)/$(PROJECT_NAME)-1.0/audit
	install -d $(DESTDIR)$(INCLUDEDIR)/$(PROJECT_NAME)-1.0/skill
	install -d $(DESTDIR)$(INCLUDEDIR)/$(PROJECT_NAME)-1.0/dashboard
	install -d $(DESTDIR)$(INCLUDEDIR)/$(PROJECT_NAME)-1.0/providers
	install -d $(DESTDIR)$(INCLUDEDIR)/$(PROJECT_NAME)-1.0/plugin
	install -d $(DESTDIR)$(INCLUDEDIR)/$(PROJECT_NAME)-1.0/podomation
	install -d $(DESTDIR)$(INCLUDEDIR)/$(PROJECT_NAME)-1.0/hatch
	install -d $(DESTDIR)$(INCLUDEDIR)/$(PROJECT_NAME)-1.0/api
	install -d $(DESTDIR)$(INCLUDEDIR)/$(PROJECT_NAME)-1.0/bridge
	install -d $(DESTDIR)$(INCLUDEDIR)/$(PROJECT_NAME)-1.0/guardian
	install -d $(DESTDIR)$(INCLUDEDIR)/$(PROJECT_NAME)-1.0/otel
	install -d $(DESTDIR)$(INCLUDEDIR)/$(PROJECT_NAME)-1.0/routing
	install -d $(DESTDIR)$(PKGCONFIGDIR)
	install -d $(DESTDIR)$(PREFIX)/bin
	install -m 644 $(LIB_SHARED) $(DESTDIR)$(LIBDIR)/
	install -m 644 $(LIB_STATIC) $(DESTDIR)$(LIBDIR)/
	cd $(DESTDIR)$(LIBDIR) && ln -sf $(notdir $(LIB_SHARED)) $(LIB_SONAME)
	cd $(DESTDIR)$(LIBDIR) && ln -sf $(LIB_SONAME) $(LIB_NAME).so
	install -m 755 $(BIN_TARGET) $(DESTDIR)$(PREFIX)/bin/
	install -m 755 $(MCP_SERVER_BIN) $(DESTDIR)$(PREFIX)/bin/
	install -m 755 $(BRIDGE_MCP_BIN) $(DESTDIR)$(PREFIX)/bin/
	install -m 755 $(CLIENT_BIN_TARGET) $(DESTDIR)$(PREFIX)/bin/
	install -m 644 $(SRCDIR)/libreclaw.h $(DESTDIR)$(INCLUDEDIR)/$(PROJECT_NAME)-1.0/
	install -m 644 $(SRCDIR)/lc-types.h $(DESTDIR)$(INCLUDEDIR)/$(PROJECT_NAME)-1.0/
	install -m 644 $(OUTDIR)/lc-version.h $(DESTDIR)$(INCLUDEDIR)/$(PROJECT_NAME)-1.0/
	install -m 644 $(SRCDIR)/lc-enums.h $(DESTDIR)$(INCLUDEDIR)/$(PROJECT_NAME)-1.0/
	install -m 644 $(SRCDIR)/lc-error.h $(DESTDIR)$(INCLUDEDIR)/$(PROJECT_NAME)-1.0/
	install -m 644 $(SRCDIR)/core/*.h $(DESTDIR)$(INCLUDEDIR)/$(PROJECT_NAME)-1.0/core/
	install -m 644 $(SRCDIR)/channel/*.h $(DESTDIR)$(INCLUDEDIR)/$(PROJECT_NAME)-1.0/channel/
	install -m 644 $(SRCDIR)/session/*.h $(DESTDIR)$(INCLUDEDIR)/$(PROJECT_NAME)-1.0/session/
	install -m 644 $(SRCDIR)/config/*.h $(DESTDIR)$(INCLUDEDIR)/$(PROJECT_NAME)-1.0/config/
	install -m 644 $(SRCDIR)/cron/*.h $(DESTDIR)$(INCLUDEDIR)/$(PROJECT_NAME)-1.0/cron/
	install -m 644 $(SRCDIR)/command/*.h $(DESTDIR)$(INCLUDEDIR)/$(PROJECT_NAME)-1.0/command/
	install -m 644 $(SRCDIR)/hooks/*.h $(DESTDIR)$(INCLUDEDIR)/$(PROJECT_NAME)-1.0/hooks/
	install -m 644 $(SRCDIR)/agent/*.h $(DESTDIR)$(INCLUDEDIR)/$(PROJECT_NAME)-1.0/agent/
	install -m 644 $(SRCDIR)/interfaces/*.h $(DESTDIR)$(INCLUDEDIR)/$(PROJECT_NAME)-1.0/interfaces/
	install -m 644 $(SRCDIR)/db/*.h $(DESTDIR)$(INCLUDEDIR)/$(PROJECT_NAME)-1.0/db/
	install -m 644 $(SRCDIR)/audit/*.h $(DESTDIR)$(INCLUDEDIR)/$(PROJECT_NAME)-1.0/audit/
	install -m 644 $(SRCDIR)/skill/*.h $(DESTDIR)$(INCLUDEDIR)/$(PROJECT_NAME)-1.0/skill/
	install -m 644 $(SRCDIR)/dashboard/lc-dashboard.h $(DESTDIR)$(INCLUDEDIR)/$(PROJECT_NAME)-1.0/dashboard/
	install -m 644 $(SRCDIR)/providers/*.h $(DESTDIR)$(INCLUDEDIR)/$(PROJECT_NAME)-1.0/providers/
	install -m 644 $(SRCDIR)/plugin/*.h $(DESTDIR)$(INCLUDEDIR)/$(PROJECT_NAME)-1.0/plugin/
	install -m 644 $(SRCDIR)/podomation/*.h $(DESTDIR)$(INCLUDEDIR)/$(PROJECT_NAME)-1.0/podomation/
	install -m 644 $(SRCDIR)/hatch/*.h $(DESTDIR)$(INCLUDEDIR)/$(PROJECT_NAME)-1.0/hatch/
	install -m 644 $(SRCDIR)/api/*.h $(DESTDIR)$(INCLUDEDIR)/$(PROJECT_NAME)-1.0/api/
	install -m 644 $(SRCDIR)/bridge/*.h $(DESTDIR)$(INCLUDEDIR)/$(PROJECT_NAME)-1.0/bridge/
	install -m 644 $(SRCDIR)/guardian/*.h $(DESTDIR)$(INCLUDEDIR)/$(PROJECT_NAME)-1.0/guardian/
	install -m 644 $(SRCDIR)/otel/*.h $(DESTDIR)$(INCLUDEDIR)/$(PROJECT_NAME)-1.0/otel/
	install -m 644 $(SRCDIR)/routing/*.h $(DESTDIR)$(INCLUDEDIR)/$(PROJECT_NAME)-1.0/routing/
	install -m 644 $(PROJECT_NAME)-1.0.pc $(DESTDIR)$(PKGCONFIGDIR)/
	@$(MAKE) --no-print-directory install-bundled-headers
	@echo "Installation complete!"

# The headers of the bundled deps that an installed libreclaw's own
# headers include.  Which three, and why not all five, is in config.mk
# above BUNDLED_DEPS.
#
# The whole *.h tree of each is installed rather than a list of the
# hundred-odd files a consumer's compile happens to reach today: a
# hand-kept list would go stale the first time one of those projects
# added a header, and the symptom would again be gcc failing on a header
# name that says nothing about libreclaw.  Deliberately excluded is each
# dep's generated build directory except for the one version header the
# public umbrella includes -- ai-glib generates a `config.h` in there,
# and putting a directory containing a file by that name on a consumer's
# include path would shadow the consumer's own.
.PHONY: install-bundled-headers
install-bundled-headers:
	@# The source directory comes from each dep's own *_DIR variable
	@# rather than a literal deps/<name>: an embedder that points those
	@# at one shared checkout does not clone the bundled copies at all,
	@# and this then failed on a directory that is empty on purpose --
	@# while telling the reader to run `git submodule update', which
	@# would have been exactly the wrong advice.
	@for dep in $(BUNDLED_DEPS); do \
		case "$$dep" in \
		ai-glib)    src=$(AI_GLIB_DIR)/src ;; \
		podomation) src=$(PODOMATION_DIR)/src ;; \
		mcp-glib)   src=$(MCP_GLIB_DIR)/src ;; \
		yaml-glib)  src=$(YAML_GLIB_DIR)/src ;; \
		htmx-glib)  src=$(HTMX_GLIB_DIR)/src ;; \
		*)          src=deps/$$dep/src ;; \
		esac; \
		if [ ! -d "$$src" ]; then \
			echo "install: $$src is missing, so the bundled" \
			     "$$dep headers cannot be installed." >&2; \
			echo "install: run 'git submodule update --init" \
			     "--recursive' and build again." >&2; \
			exit 1; \
		fi; \
		dst=$(DESTDIR)$(BUNDLED_INCLUDE_ROOT)/$$dep-1.0; \
		echo "Installing bundled $$dep headers to $$dst..."; \
		for hdr in $$(find "$$src" -name '*.h'); do \
			rel=$${hdr#$$src/}; \
			install -d "$$dst/$$(dirname $$rel)" || exit 1; \
			install -m 644 "$$hdr" "$$dst/$$rel" || exit 1; \
		done; \
	done
	@# Generated, so they are not under src/ and each is named on its own.
	install -m 644 $(AI_GLIB_OUTDIR)/ai-version.h \
		$(DESTDIR)$(BUNDLED_INCLUDE_ROOT)/ai-glib-1.0/
	install -m 644 $(PODOMATION_OUTDIR)/pod-version.h \
		$(DESTDIR)$(BUNDLED_INCLUDE_ROOT)/podomation-1.0/

# VISUALIZER_DIR: install destination for the mission-control UI.
# Served by libreclaw at /visualizer when dashboard.visualizer_path is set.
# Override at build time: make install-visualizer VISUALIZER_DIR=/srv/www
VISUALIZER_DIR ?= $(DESTDIR)$(PREFIX)/share/$(PROJECT_NAME)/visualizer

.PHONY: install-visualizer
install-visualizer:
	@echo "Installing visualizer to $(VISUALIZER_DIR)..."
	install -d $(VISUALIZER_DIR)
	install -d $(VISUALIZER_DIR)/js
	install -d $(VISUALIZER_DIR)/js/modules
	install -d $(VISUALIZER_DIR)/LICENSES
	install -m 644 visualizer/index.html $(VISUALIZER_DIR)/
	install -m 644 visualizer/js/*.js $(VISUALIZER_DIR)/js/
	install -m 644 visualizer/js/modules/*.js $(VISUALIZER_DIR)/js/modules/
	install -m 644 visualizer/LICENSES/* $(VISUALIZER_DIR)/LICENSES/
	@echo "Visualizer installed.  Point dashboard.visualizer_path at $(VISUALIZER_DIR)"

.PHONY: uninstall
uninstall:
	@echo "Uninstalling from $(PREFIX)..."
	rm -f $(DESTDIR)$(LIBDIR)/$(LIB_NAME).so*
	rm -f $(DESTDIR)$(LIBDIR)/$(LIB_NAME).a
	rm -rf $(DESTDIR)$(INCLUDEDIR)/$(PROJECT_NAME)-1.0
	rm -f $(DESTDIR)$(PKGCONFIGDIR)/$(PROJECT_NAME)-1.0.pc
	rm -f $(DESTDIR)$(PREFIX)/bin/$(BIN_NAME)
	rm -f $(DESTDIR)$(PREFIX)/bin/libreclaw-mcp-server
	rm -f $(DESTDIR)$(PREFIX)/bin/libreclaw-bridge-mcp
	rm -f $(DESTDIR)$(PREFIX)/bin/$(CLIENT_BIN_NAME)
	@echo "Uninstallation complete!"

# GObject Introspection (Since 0.18.0: built by default.
# Since 0.19.4: auto-detect — see GIR block in config.mk.)
#
# These namespaces are embedded in liblc. Export every described symbol,
# including dependency APIs that libreclaw itself never calls. Podomation's
# embedded C compiler needs crispy as its private link dependency.
#
# With or without GIR: podomation's loadable modules resolve pod_* from
# the host library, so a liblc built with GIR off (a sanitizer build, or
# a host without g-ir-scanner) used to keep only the archive members
# libreclaw itself calls, and test-pod-module-symbols.sh failed every
# `make DEBUG=1 ASAN=1 test` on symbols no module could then load.
GIR_BUNDLED_LIBS = -Wl,--whole-archive $(AI_GLIB_STATIC) $(PODOMATION_STATIC) $(MCP_GLIB_STATIC) -Wl,--no-whole-archive $(LR_CRISPY_STATIC) $(shell pkg-config --libs libxml-2.0)

# Embedders like cmacs rely on GIR being on by default so
# `(gi-require "Lc" "1.0")` works without an explicit opt-in.
ifeq ($(GIR),1)

$(OUTDIR)/tests/test-gir-metadata: private CFLAGS += -DLC_TEST_WITH_GIR
$(OUTDIR)/tests/test-gir-metadata: gir

# Build metadata from the same bundled sources as the library. System copies
# can describe an incompatible API even when their namespace version matches.
BUNDLED_GIR_NAMES = AiGlib-1.0 Podomation-1.0 Mcp-1.0
BUNDLED_GIRS = $(BUNDLED_GIR_NAMES:%=$(OUTDIR)/%.gir)
BUNDLED_TYPELIBS = $(BUNDLED_GIR_NAMES:%=$(OUTDIR)/%.typelib)

.PHONY: bundled-gir
bundled-gir:
	$(MAKE) -C $(AI_GLIB_DIR) $(AI_GLIB_MAKEVARS) HAVE_ONNXRUNTIME=$(HAVE_ONNXRUNTIME) GIR=1 GIR_SCANNER='$(GIR_SCANNER) --warn-error' static gir
	$(MAKE) -C $(PODOMATION_DIR) DEBUG=0 ASAN=0 UBSAN=0 static typelib
	$(MAKE) -C $(MCP_GLIB_DIR) ASAN=0 UBSAN=0 build/libmcp-glib-1.0.a gir

$(LIB_SHARED): $(BUNDLED_GIRS) Makefile config.mk

$(OUTDIR)/AiGlib-1.0.gir: $(AI_GLIB_OUTDIR)/AiGlib-1.0.gir | bundled-gir $(OUTDIR)
	@sed 's/shared-library="[^"]*"/shared-library="$(LIB_SONAME)"/' $< > $@.tmp
	@cmp -s $@.tmp $@ || cp $@.tmp $@

$(OUTDIR)/Podomation-1.0.gir: $(PODOMATION_OUTDIR)/Podomation-1.0.gir | bundled-gir $(OUTDIR)
	@sed 's/shared-library="[^"]*"/shared-library="$(LIB_SONAME)"/' $< > $@.tmp
	@cmp -s $@.tmp $@ || cp $@.tmp $@

$(OUTDIR)/Mcp-1.0.gir: $(MCP_GLIB_DIR)/build/Mcp-1.0.gir | bundled-gir $(OUTDIR)
	@sed 's/shared-library="[^"]*"/shared-library="$(LIB_SONAME)"/' $< > $@.tmp
	@cmp -s $@.tmp $@ || cp $@.tmp $@

# Recursive makes create these files on a clean checkout.
$(AI_GLIB_OUTDIR)/AiGlib-1.0.gir $(PODOMATION_OUTDIR)/Podomation-1.0.gir $(MCP_GLIB_DIR)/build/Mcp-1.0.gir: bundled-gir
	@test -f $@

$(BUNDLED_TYPELIBS): $(OUTDIR)/%.typelib: $(OUTDIR)/%.gir
	$(GIR_COMPILER) --includedir=$(OUTDIR) --output=$@ $<

.PHONY: gir
gir: $(GIR_FILE) $(TYPELIB_FILE) $(BUNDLED_TYPELIBS)

$(GIR_FILE): $(LIB_SHARED) $(PUBLIC_HEADERS) $(BUNDLED_GIRS) Makefile | $(OUTDIR) $(PODOMATION_VERSION_H)
	@echo "Generating GIR file..."
	$(GIR_SAN_PRELOAD) $(GIR_SCANNER) \
		--namespace=$(GIR_NAMESPACE) \
		--nsversion=$(GIR_VERSION) \
		--library=lc-1.0 \
		--library-path=$(OUTDIR) \
		--include=GLib-2.0 \
		--include=GObject-2.0 \
		--include=Gio-2.0 \
		--include=Json-1.0 --include=Soup-3.0 \
		--include-uninstalled=$(OUTDIR)/AiGlib-1.0.gir \
		--include-uninstalled=$(OUTDIR)/Podomation-1.0.gir \
		--include-uninstalled=$(OUTDIR)/Mcp-1.0.gir \
		--pkg glib-2.0 --pkg gobject-2.0 --pkg gio-2.0 \
		--pkg json-glib-1.0 --pkg libsoup-3.0 \
		-I$(SRCDIR) -I$(OUTDIR) \
		-I$(AI_GLIB_DIR)/src -I$(AI_GLIB_OUTDIR) \
		-I$(YAML_GLIB_DIR)/src \
		-I$(PODOMATION_DIR)/src -I$(PODOMATION_OUTDIR) \
		-I$(PODOMATION_DIR)/src/module \
		-I$(PODOMATION_DIR)/src/interfaces \
		-I$(PODOMATION_DIR)/src/core \
		-I$(MCP_GLIB_DIR)/src \
		-DLC_COMPILATION \
		--warn-all --warn-error \
		--output=$@ \
		$(PUBLIC_HEADERS) $(LIB_SOURCES)

$(TYPELIB_FILE): $(GIR_FILE)
	@echo "Generating typelib..."
	$(GIR_COMPILER) --includedir=$(OUTDIR) --output=$@ $<

# Install the .gir and .typelib into PREFIX so system consumers
# (cmacs, python-gi, gjs) can find them via standard GI search paths.
.PHONY: install-gir
install-gir: gir
	install -d $(DESTDIR)$(LIBDIR)/girepository-1.0
	install -m 644 $(TYPELIB_FILE) \
		$(DESTDIR)$(LIBDIR)/girepository-1.0/$(GIR_NAMESPACE)-$(GIR_VERSION).typelib
	install -d $(DESTDIR)$(PREFIX)/share/gir-1.0
	install -m 644 $(GIR_FILE) \
		$(DESTDIR)$(PREFIX)/share/gir-1.0/$(GIR_NAMESPACE)-$(GIR_VERSION).gir
	install -m 644 $(BUNDLED_GIRS) $(DESTDIR)$(PREFIX)/share/gir-1.0/
	install -m 644 $(BUNDLED_TYPELIBS) $(DESTDIR)$(LIBDIR)/girepository-1.0/

else

.PHONY: gir install-gir
gir install-gir:
ifdef GIR_AUTO_DISABLED
	@echo "GIR auto-disabled: g-ir-scanner not found on PATH."
	@echo "Install gobject-introspection (Fedora: gobject-introspection-devel)"
	@echo "or run the build inside a distrobox where it is available."
	@echo "Pass GIR=1 to force the GIR build and fail if the tools are missing."
else ifdef GIR_SAN_DISABLED
	@echo "GIR auto-disabled: sanitizer build (ASAN/UBSAN)."
	@echo "g-ir-scanner runs a dump binary linked against the library; with"
	@echo "a sanitizer compiled in and its runtime not preloaded that binary"
	@echo "aborts, which would fail the whole build at the .gir step."
	@echo "Build without ASAN=1/UBSAN=1 to produce .gir/.typelib."
else
	@echo "GIR disabled (GIR=0). Re-build with GIR=1 to produce .gir/.typelib."
endif

endif

# Plugins (build external plugin .so files)
.PHONY: plugins
plugins: $(LIB_STATIC)
	@mkdir -p $(PLUGIN_OUTDIR)
	@for dir in $(PLUGINS_SRCDIR)/*/; do \
		name=$$(basename $$dir); \
		srcs=$$(ls $$dir/*.c 2>/dev/null); \
		if [ -n "$$srcs" ]; then \
			echo "Building plugin: $$name..."; \
			$(CC) $(PLUGIN_CFLAGS) -fPIC $$srcs -o $(PLUGIN_OUTDIR)/liblc-plugin-$$name.so \
				$(PLUGIN_LDFLAGS) || exit 1; \
		fi; \
	done
	@echo "Plugins built in $(PLUGIN_OUTDIR)/"

# Print variables (for debugging)
.PHONY: vars
vars:
	@echo "PROJECT_NAME  = $(PROJECT_NAME)"
	@echo "VERSION       = $(VERSION)"
	@echo "BUILD_TYPE    = $(BUILD_TYPE)"
	@echo "CC            = $(CC)"
	@echo "CFLAGS        = $(CFLAGS)"
	@echo "LDFLAGS       = $(LDFLAGS)"
	@echo "OUTDIR        = $(OUTDIR)"
	@echo "OBJDIR        = $(OBJDIR)"
	@echo "PREFIX        = $(PREFIX)"
	@echo "GIR           = $(GIR)"
	@echo "LIB_SOURCES   = $(LIB_SOURCES)"
	@echo "LIB_OBJECTS   = $(LIB_OBJECTS)"
	@echo "TEST_SOURCES  = $(TEST_SOURCES)"
	@echo "TEST_BINARIES = $(TEST_BINARIES)"

# Download Three.js vendor deps for offline/air-gapped visualizer deployments.
# After fetching, use rewrite-importmap-local to point the HTML at local copies.
VISUALIZER_VENDOR ?= visualizer/vendor
UNPKG_CDN        := https://unpkg.com/three@0.152.0

.PHONY: fetch-visualizer-deps
fetch-visualizer-deps:
	@mkdir -p $(VISUALIZER_VENDOR)/postprocessing
	@mkdir -p $(VISUALIZER_VENDOR)/shaders
	curl -sL "$(UNPKG_CDN)/build/three.module.js" -o $(VISUALIZER_VENDOR)/three.module.js
	curl -sL "$(UNPKG_CDN)/examples/jsm/controls/OrbitControls.js" -o $(VISUALIZER_VENDOR)/OrbitControls.js
	curl -sL "$(UNPKG_CDN)/examples/jsm/postprocessing/EffectComposer.js" -o $(VISUALIZER_VENDOR)/postprocessing/EffectComposer.js
	curl -sL "$(UNPKG_CDN)/examples/jsm/postprocessing/RenderPass.js" -o $(VISUALIZER_VENDOR)/postprocessing/RenderPass.js
	curl -sL "$(UNPKG_CDN)/examples/jsm/postprocessing/UnrealBloomPass.js" -o $(VISUALIZER_VENDOR)/postprocessing/UnrealBloomPass.js
	curl -sL "$(UNPKG_CDN)/examples/jsm/postprocessing/ShaderPass.js" -o $(VISUALIZER_VENDOR)/postprocessing/ShaderPass.js
	curl -sL "$(UNPKG_CDN)/examples/jsm/postprocessing/Pass.js" -o $(VISUALIZER_VENDOR)/postprocessing/Pass.js
	curl -sL "$(UNPKG_CDN)/examples/jsm/postprocessing/MaskPass.js" -o $(VISUALIZER_VENDOR)/postprocessing/MaskPass.js
	curl -sL "$(UNPKG_CDN)/examples/jsm/shaders/CopyShader.js" -o $(VISUALIZER_VENDOR)/shaders/CopyShader.js
	curl -sL "$(UNPKG_CDN)/examples/jsm/shaders/LuminosityHighPassShader.js" -o $(VISUALIZER_VENDOR)/shaders/LuminosityHighPassShader.js
	@echo "Vendor deps downloaded to $(VISUALIZER_VENDOR)/"

# Rewrite the import map in index.html to use local vendor paths instead of CDN.
.PHONY: rewrite-importmap-local
rewrite-importmap-local:
	sed -i 's|$(UNPKG_CDN)/build/three.module.js|/visualizer/vendor/three.module.js|g' visualizer/index.html
	sed -i 's|$(UNPKG_CDN)/examples/jsm/controls/OrbitControls.js|/visualizer/vendor/OrbitControls.js|g' visualizer/index.html
	sed -i 's|$(UNPKG_CDN)/examples/jsm/postprocessing/EffectComposer.js|/visualizer/vendor/postprocessing/EffectComposer.js|g' visualizer/index.html
	sed -i 's|$(UNPKG_CDN)/examples/jsm/postprocessing/RenderPass.js|/visualizer/vendor/postprocessing/RenderPass.js|g' visualizer/index.html
	sed -i 's|$(UNPKG_CDN)/examples/jsm/postprocessing/UnrealBloomPass.js|/visualizer/vendor/postprocessing/UnrealBloomPass.js|g' visualizer/index.html
	sed -i 's|$(UNPKG_CDN)/examples/jsm/postprocessing/ShaderPass.js|/visualizer/vendor/postprocessing/ShaderPass.js|g' visualizer/index.html
	@echo "Import map rewritten to use local vendor paths."

endif # ifndef __MIXED
