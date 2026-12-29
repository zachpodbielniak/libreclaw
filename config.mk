# config.mk - Build configuration for libreclaw
#
# Copyright (C) 2026
# SPDX-License-Identifier: AGPL-3.0-or-later

# Project information
PROJECT_NAME = libreclaw
VERSION_MAJOR = 0
VERSION_MINOR = 51
VERSION_MICRO = 5
VERSION = $(VERSION_MAJOR).$(VERSION_MINOR).$(VERSION_MICRO)

# Installation paths
PREFIX ?= /usr/local
INCLUDEDIR ?= $(PREFIX)/include
LIBDIR ?= $(PREFIX)/lib
PKGCONFIGDIR = $(LIBDIR)/pkgconfig

# Bundled dependencies whose headers a *consumer* of the installed
# library reaches, and which `install` therefore has to ship.
#
# src/libreclaw.h includes <ai-glib.h>, podomation/lc-pod-module.h
# includes <podomation.h> and bridge/lc-bridge-client.h includes
# <mcp-server.h> -- so `pkg-config --cflags libreclaw-1.0` used to
# succeed and gcc then failed on somebody else's header, which is the
# worst diagnostic in the whole chain.  Established by staging an
# install and compiling a real consumer, then dropping one module at a
# time: yaml-glib and htmx-glib are linked into the library but nothing
# an installed header includes reaches them, so they are deliberately
# absent.
#
# They go under a private subdirectory of our own include tree rather
# than into $(INCLUDEDIR)/ai-glib-1.0, which belongs to ai-glib.  The
# code is already ours to ship -- all five archives are linked into
# liblc-1.0.so and their symbols are exported from it -- so this ships
# the headers for code that is already in the library, and installs
# nothing under a name another project owns.
BUNDLED_DEPS = ai-glib podomation mcp-glib
BUNDLED_SUBDIR = $(PROJECT_NAME)-1.0/bundled
BUNDLED_INCLUDE_ROOT = $(INCLUDEDIR)/$(BUNDLED_SUBDIR)

# The same directories spelled for the .pc, where they must stay
# relative to ${includedir} so a relocated install still resolves.
# One definition, so the Makefile's install and the .pc it generates
# cannot name two different places.
BUNDLED_PC_CFLAGS = $(BUNDLED_DEPS:%=-I$${includedir}/$(BUNDLED_SUBDIR)/%-1.0)

# Compiler settings
CC = gcc
CSTD = -std=gnu89
WARNINGS = -Wall -Wextra -Wno-unused-parameter -Wformat=2 -Wshadow
CFLAGS_BASE = $(CSTD) $(WARNINGS) -fPIC

# pkg-config dependencies.
# libdex-1 was added in 0.21.0 so the bundled mcp-glib can be embedded
# in the main lib (the bridge subsystem uses McpClient + McpMuxTransport).
# gstreamer-1.0 and gstreamer-app-1.0 are ai-glib's, not ours: ai-glib 0.6
# grew voice sessions on GStreamer, and the static archive linked into
# liblc names their symbols, so the shared library and every program
# linking it fail on undefined gst_* references without them.
PKG_DEPS = glib-2.0 gobject-2.0 gio-2.0 gio-unix-2.0 gmodule-2.0 libsoup-3.0 json-glib-1.0 libcmark sqlite3 libetpan libpq libdex-1 gstreamer-1.0 gstreamer-app-1.0

# Get flags from pkg-config
PKG_CFLAGS := $(shell pkg-config --cflags $(PKG_DEPS))
PKG_LIBS := $(shell pkg-config --libs $(PKG_DEPS))

# ai-glib (bundled under deps/ai-glib, built as static lib).
# Always built with DEBUG=0 — deps use release output regardless of parent DEBUG.
AI_GLIB_DIR = deps/ai-glib
AI_GLIB_OUTDIR = $(AI_GLIB_DIR)/build/release
AI_GLIB_STATIC = $(AI_GLIB_OUTDIR)/libai-glib-1.0.a
AI_GLIB_CFLAGS = -I$(AI_GLIB_DIR)/src -I$(AI_GLIB_OUTDIR)
# A static archive brings no dependencies of its own: add the libraries
# ai-glib's .pc requires that PKG_DEPS does not already cover (its voice
# code uses GStreamer, its markup libxml2), as YAML_GLIB_LIBS does for yaml.
AI_GLIB_LIBS = $(AI_GLIB_STATIC) $(shell pkg-config --libs libxml-2.0 gstreamer-1.0 gstreamer-app-1.0)

# onnxruntime, which ai-glib >= 0.13 links when it finds it (its
# AiOnnxSpeakerEmbedder: voiceprints computed in process).  The archive
# then references Ort* symbols, and liblc's .so -- which the GIR scanner
# links -- fails on OrtGetApiBase unless the library is on our line too.
#
# The same question ai-glib's config.mk asks, with the same variable, and
# the answer is handed down to ai-glib's build (see the Makefile) so the
# two cannot disagree: HAVE_ONNXRUNTIME=0 builds both without it on a
# host that has it.  Fedora: onnxruntime-devel.
HAVE_ONNXRUNTIME ?= $(shell pkg-config --exists libonnxruntime 2>/dev/null && echo 1 || echo 0)

ifeq ($(HAVE_ONNXRUNTIME),1)
AI_GLIB_LIBS += $(shell pkg-config --libs libonnxruntime)
endif

# yaml-glib (bundled under deps/yaml-glib, built as static lib)
YAML_GLIB_DIR = deps/yaml-glib
YAML_GLIB_STATIC = $(YAML_GLIB_DIR)/build/release/libyaml-glib-1.0.a
YAML_GLIB_CFLAGS = -I$(YAML_GLIB_DIR)/src
YAML_GLIB_LIBS = $(YAML_GLIB_STATIC) $(shell pkg-config --libs yaml-0.1)

# podomation (bundled under deps/podomation, built as static lib)
# Always built with DEBUG=0 — deps use release output regardless of parent DEBUG.
PODOMATION_DIR = deps/podomation

# The dep directories to hand podomation when this project is itself
# pointed at shared checkouts.  Only the ones podomation actually has
# variables for; each is empty unless the embedder set it, so a
# standalone build passes nothing and podomation uses its own.
# podomation vendors crispy and links its archive into ours.  Naming
# $(PODOMATION_DIR)/deps/crispy directly is wrong the moment an embedder
# points CRISPY_DIR at a shared checkout: podomation then builds nothing
# there and the link fails on a missing archive.  Follow CRISPY_DIR when
# it is set, and podomation's own copy when it is not.
LR_CRISPY_DIR = $(if $(CRISPY_DIR),$(CRISPY_DIR),$(PODOMATION_DIR)/deps/crispy)
LR_CRISPY_STATIC = $(LR_CRISPY_DIR)/build/release/libcrispy.a

POD_DEP_DIRS = \
	$(if $(CRISPY_DIR),CRISPY_DIR=$(abspath $(CRISPY_DIR))) \
	$(if $(YAML_GLIB_DIR),YAML_GLIB_DIR=$(abspath $(YAML_GLIB_DIR))) \
	$(if $(MCP_GLIB_DIR),MCP_GLIB_DIR=$(abspath $(MCP_GLIB_DIR))) \
	$(if $(BACON_DIR),BACON_DIR=$(abspath $(BACON_DIR))) \
	$(if $(AI_GLIB_DIR),AI_GLIB_DIR=$(abspath $(AI_GLIB_DIR)))
# Every invocation of ai-glib in this tree must hand it the same
# configuration.  ai-glib records its effective flags and rebuilds
# everything when they change, and pod-modules builds it through
# podomation with $(POD_DEP_DIRS) -- absolute yaml-glib and mcp-glib
# paths -- while the other two calls let it default to relative ones.
# So every plain `make` rebuilt ai-glib from scratch twice, and under
# -j a test linked against the archive while it was being rewritten
# ("file format not recognized").  A sanitizer from the command line
# (make ASAN=1) must not reach the release-mode deps either.
AI_GLIB_MAKEVARS = DEBUG=0 ASAN=0 UBSAN=0 \
	YAML_GLIB_DIR=$(abspath $(YAML_GLIB_DIR)) \
	MCP_GLIB_DIR=$(abspath $(MCP_GLIB_DIR))
PODOMATION_OUTDIR = $(PODOMATION_DIR)/build/release
PODOMATION_STATIC = $(PODOMATION_OUTDIR)/libpodomation-1.0.a
PODOMATION_CFLAGS = -I$(PODOMATION_DIR)/src -I$(PODOMATION_DIR)/src/module \
                    -I$(PODOMATION_DIR)/src/interfaces -I$(PODOMATION_DIR)/src/core \
                    -I$(PODOMATION_OUTDIR)
# Plain archive, for liblc-1.0.so.  GIR_BUNDLED_LIBS already
# --whole-archive's this same archive (and links crispy) into the shared
# library; repeating that here would hand the .so two copies.
PODOMATION_LIBS = $(PODOMATION_STATIC)

# Executables that dlopen podomation modules.  The modules under
# $(OUTDIR)/modules (libpod-module-*.so) are loaded by the libreclaw
# binary (src/podomation/lc-podomation.c, pod_engine_load_modules) and
# resolve their pod_* calls against that executable.  Out of the plain
# archive above, the executable carries only the podomation objects its
# own code referenced, so a module dies at the first call the binary
# never happened to pull:
#   symbol lookup error: ... libpod-module-container.so:
#   undefined symbol: pod_subprocess_run_sync
# Modules are opened lazily, so nothing fails at load time.
# --whole-archive makes the executable carry all of libpodomation, the
# API a module is built against.  The test binaries use the same link:
# one that pulls lc-podomation.o (tests/test-podomation.c) is a loader
# too.  tests/test-pod-module-symbols.sh checks it.
#
# Not libpodomation.so.  A second copy of podomation in the process
# would register every Pod* GType twice.  --whole-archive pulls the one
# archive's objects in, so there is still exactly one copy.
#
# The whole archive includes pod-config-compiler.o, which nothing of
# ours calls and which needs crispy_*.  libreclaw does not otherwise
# link crispy on an executable (the shared library does, via
# GIR_BUNDLED_LIBS, and only there).  This adds podomation's vendored
# libcrispy.a once, plain, so only the members that object reaches are
# pulled.  LR_CRISPY_DIR follows CRISPY_DIR when an embedder set it.
#
# --export-dynamic is spelled out rather than left to gmodule-2.0's
# pkg-config --libs, which happens to carry it: without it the
# executable exports nothing and no module can load at all.
PODOMATION_HOST_LIBS = -Wl,--export-dynamic \
	-Wl,--whole-archive $(PODOMATION_STATIC) -Wl,--no-whole-archive \
	$(LR_CRISPY_STATIC)

# mcp-glib (bundled under deps/mcp-glib, built as static lib).
# The bridge subsystem embeds an McpClient per remote endpoint so the
# main library links mcp-glib statically.  The client binary also
# uses these symbols (mcp subcommand).
MCP_GLIB_DIR    = deps/mcp-glib
MCP_GLIB_STATIC = $(MCP_GLIB_DIR)/build/libmcp-glib-1.0.a
MCP_GLIB_CFLAGS = -I$(MCP_GLIB_DIR)/src
MCP_GLIB_LIBS   = $(MCP_GLIB_STATIC)

# htmx-glib: server-rendered HTMX dashboard (0.24.0+).
HTMX_GLIB_DIR    = deps/htmx-glib
HTMX_GLIB_STATIC = $(HTMX_GLIB_DIR)/build/release/libhtmx-glib-1.0.a
HTMX_GLIB_CFLAGS = -I$(HTMX_GLIB_DIR)/src -I$(HTMX_GLIB_DIR)/src/core \
                   -I$(HTMX_GLIB_DIR)/src/element \
                   -I$(HTMX_GLIB_DIR)/src/model \
                   -I$(HTMX_GLIB_DIR)/src/extensions \
                   -I$(HTMX_GLIB_DIR)/build/release
HTMX_GLIB_LIBS   = $(HTMX_GLIB_STATIC)

# Build directories
BUILDDIR := build
OBJDIR_DEBUG := $(BUILDDIR)/debug/obj
OBJDIR_RELEASE := $(BUILDDIR)/release/obj
BINDIR_DEBUG := $(BUILDDIR)/debug
BINDIR_RELEASE := $(BUILDDIR)/release

# Build options (0 or 1)
DEBUG ?= 0
ASAN ?= 0
UBSAN ?= 0

# Select build directories based on DEBUG
ifeq ($(DEBUG),1)
    OBJDIR := $(OBJDIR_DEBUG)
    OUTDIR := $(BINDIR_DEBUG)
    BUILD_TYPE := debug
    CFLAGS_OPT = -O0 -g3 -DDEBUG
else
    OBJDIR := $(OBJDIR_RELEASE)
    OUTDIR := $(BINDIR_RELEASE)
    BUILD_TYPE := release
    CFLAGS_OPT = -O2 -DNDEBUG
endif

# Sanitizer flags
ifeq ($(ASAN),1)
    CFLAGS_SAN = -fsanitize=address -fno-omit-frame-pointer
    LDFLAGS_SAN = -fsanitize=address -lasan
endif

ifeq ($(UBSAN),1)
    CFLAGS_SAN += -fsanitize=undefined
    LDFLAGS_SAN += -fsanitize=undefined
endif

# OpenTelemetry OTLP/HTTP exporter (opt-in: make OTEL=1)
OTEL ?= 0

# Source and test directories
SRCDIR = src
TESTDIR = tests
DOCSDIR = docs

# Git version info (computed in Makefile, will be defined there)
GIT_SHA ?= unknown

# Combined flags
CFLAGS = $(CFLAGS_BASE) $(CFLAGS_OPT) $(CFLAGS_SAN) $(PKG_CFLAGS) \
         $(AI_GLIB_CFLAGS) $(YAML_GLIB_CFLAGS) $(PODOMATION_CFLAGS) \
         $(MCP_GLIB_CFLAGS) $(HTMX_GLIB_CFLAGS) \
         -DLC_COMPILATION \
         -DLC_VERSION_MAJOR=$(VERSION_MAJOR) \
         -DLC_VERSION_MINOR=$(VERSION_MINOR) \
         -DLC_VERSION_MICRO=$(VERSION_MICRO) \
         -DLC_GIT_SHA=\"$(GIT_SHA)\" \
         -DLC_PLUGIN_DIR=\"$(PLUGIN_SYSTEM_DIR)\" \
         -DG_LOG_DOMAIN=\"LibreClaw\" \
         -I$(SRCDIR) -I$(OUTDIR)

# backtrace(3) (lc-app.c's thread dumps) is in libc on glibc and in
# libexecinfo on the BSDs.
EXECINFO_LIBS := $(if $(filter FreeBSD DragonFly NetBSD OpenBSD,$(shell uname -s)),-lexecinfo)

LDFLAGS = $(LDFLAGS_SAN) $(AI_GLIB_LIBS) $(YAML_GLIB_LIBS) $(PODOMATION_LIBS) $(MCP_GLIB_LIBS) $(HTMX_GLIB_LIBS) $(PKG_LIBS) $(EXECINFO_LIBS) -lm

# ---------------------------------------------------------------------------
# matrix-glib: the Matrix channel with end-to-end encryption (VENTURE #467:
# #472 the channel, #473 its per-agent crypto state)
#
# Opt-in.  `make MATRIX_GLIB=1` builds deps/matrix-glib and our matrix code
# (src/matrix/, one archive, liblc-matrix-1.0.a) and links them into the
# standalone `libreclaw` executable -- and only there.  With it off nothing
# here is built or linked and the default build is unchanged.
#
# matrix-glib's store is SQLCipher, and SQLCipher and plain SQLite export
# the same sqlite3_* symbols: the executable's NEEDED list decides which
# one every reference in the process binds to.  So SQLCipher lives only in
# that one executable (docs/design/sqlcipher-sqlite.org, option 3,
# decision 0b6f1393).  liblc-1.0 never references liblc-matrix-1.0.a, so
# clawtilla and cmacs, which link liblc, never pull matrix-glib, orm-glib,
# the vodozemac shim or SQLCipher in (tests/test-embedded-no-matrix-glib.sh).
#
# Fedora: sqlcipher-devel libsecret-devel openssl-devel
# gstreamer1-plugins-bad-free-devel (calls) and cargo (matrix-glib's
# vodozemac shim is Rust; its crates come from crates.io unless matrix-glib
# has run `make vendor`).
# ---------------------------------------------------------------------------
MATRIX_GLIB ?= 0
MATRIX_GLIB_DIR       ?= deps/matrix-glib
MATRIX_GLIB_OUTDIR     = $(MATRIX_GLIB_DIR)/build/release
MATRIX_GLIB_STATIC     = $(MATRIX_GLIB_OUTDIR)/libmatrix-glib-1.0.a

# MatrixRTC, matrix-glib's library of its own for calls (VENTURE #1050),
# and what it and src/matrix/lc-matrix-call*.c need of the system: the
# GStreamer libraries matrix-glib's config.mk lists (RTC_PKG_DEPS), and
# gstreamer-audio for our resampler.  Fedora: gstreamer1-devel
# gstreamer1-plugins-base-devel gstreamer1-plugins-bad-free-devel.
MATRIX_RTC_STATIC      = $(MATRIX_GLIB_OUTDIR)/libmatrix-glib-rtc-1.0.a
MATRIX_RTC_PKG_DEPS    = gstreamer-1.0 gstreamer-base-1.0 gstreamer-app-1.0 \
                         gstreamer-audio-1.0 gstreamer-rtp-1.0 \
                         gstreamer-sdp-1.0 gstreamer-webrtc-1.0

# matrix-glib's own vendored orm-glib (one copy per process) and the
# vodozemac shim, named as matrix-glib's config.mk names them.  orm-glib
# names its archive after its API version (major.minor), read from its
# own config.mk so a minor bump there needs no edit here.
MATRIX_ORM_GLIB_DIR    = $(MATRIX_GLIB_DIR)/deps/orm-glib
MATRIX_ORM_GLIB_API    = $(shell sed -n 's/^VERSION_MAJOR *:= *//p' $(MATRIX_ORM_GLIB_DIR)/config.mk 2>/dev/null).$(shell sed -n 's/^VERSION_MINOR *:= *//p' $(MATRIX_ORM_GLIB_DIR)/config.mk 2>/dev/null)
MATRIX_ORM_GLIB_STATIC = $(MATRIX_ORM_GLIB_DIR)/build/release/liborm-glib-$(MATRIX_ORM_GLIB_API).a
MATRIX_MVZ_STATIC      = $(MATRIX_GLIB_DIR)/build/cargo/release/libmvz.a

# matrix-glib is always a release build without GIR here: its two static
# libraries are linked, and only into one executable.  RTC=1 rather than
# matrix-glib's own detection: an agent that cannot take a call because a
# -devel package was missing is a build that should have failed.
MATRIX_GLIB_MAKEVARS   = GIR=0 RTC=1 DEBUG=0 ASAN=0 UBSAN=0

# Headers for src/matrix/, clients/cli/main.c and tests/matrix/ only, never
# the global CFLAGS.  Plain -I, not -isystem: matrix-glib is ours, and its
# headers get the same warnings as everything else (zero of them).
MATRIX_GLIB_CFLAGS     = -I$(MATRIX_GLIB_DIR)/src -I$(MATRIX_GLIB_OUTDIR) \
                         -I$(MATRIX_ORM_GLIB_DIR)/src \
                         -I$(MATRIX_GLIB_DIR)/src/rtc \
                         $(shell pkg-config --cflags libcrypto $(MATRIX_RTC_PKG_DEPS) 2>/dev/null) \
                         -DLC_HAVE_MATRIX_GLIB

# The matrix suites also see matrix-glib's test mocks (its tests/mock-*.c
# homeserver) and private headers, as matrix-glib's own suites are built.
MATRIX_TEST_CFLAGS     = -I$(MATRIX_GLIB_DIR)/tests -DMATRIX_COMPILATION

# lc-sqlite-database.c compiled a second time against SQLCipher's header
# (MATRIX_SQLITE_OBJECT in the Makefile), so no object in the executable
# was compiled against one sqlite3.h and runs on the other library.
MATRIX_SQLCIPHER_CFLAGS = $(shell pkg-config --cflags sqlcipher 2>/dev/null) -DSQLITE_HAS_CODEC

# What the vodozemac shim (a Rust staticlib) needs from the system
# (matrix-glib's MVZ_NATIVE_LIBS).
MATRIX_MVZ_NATIVE_LIBS = -lgcc_s -lutil -lrt -lpthread -lm -ldl -lc

# The one link line, for the executable and every tests/matrix/ suite, so
# a test checks the link the executable has and not another one:
#
#   1. the archives in one group (they call each other both ways: our
#      matrix code calls liblc and matrix-glib, matrix-glib calls orm-glib
#      and the shim);
#   2. -lsqlcipher -lcrypto, the first shared libraries named, so
#      libsqlcipher is first in NEEDED and wins every sqlite3_* lookup in
#      the process, libsoup's own libsqlite3 dependency included;
#   3. podomation, whole-archive (PODOMATION_HOST_LIBS);
#   4. LDFLAGS without -lsqlite3 (PKG_DEPS minus sqlite3), plus libsecret.
#
# No -lsqlite3 appears at all (tests/test-link-order.sh).
MATRIX_LIB_NAME        = liblc-matrix-1.0
MATRIX_PKG_DEPS        = $(filter-out sqlite3,$(PKG_DEPS)) libsecret-1
MATRIX_PKG_LIBS        = $(shell pkg-config --libs $(MATRIX_PKG_DEPS) 2>/dev/null)
MATRIX_RTC_PKG_LIBS    = $(shell pkg-config --libs $(MATRIX_RTC_PKG_DEPS) 2>/dev/null)
MATRIX_SQLCIPHER_LIBS  = $(shell pkg-config --libs sqlcipher libcrypto 2>/dev/null)
MATRIX_LINK            = -Wl,--start-group $(MATRIX_LIB_STATIC) $(LIB_STATIC) \
                         $(MATRIX_RTC_STATIC) $(MATRIX_GLIB_STATIC) \
                         $(MATRIX_ORM_GLIB_STATIC) $(MATRIX_MVZ_STATIC) \
                         -Wl,--end-group \
                         $(MATRIX_SQLCIPHER_LIBS) $(PODOMATION_HOST_LIBS) \
                         $(LDFLAGS_SAN) $(AI_GLIB_LIBS) $(YAML_GLIB_LIBS) \
                         $(PODOMATION_LIBS) $(MCP_GLIB_LIBS) $(HTMX_GLIB_LIBS) \
                         $(MATRIX_PKG_LIBS) $(MATRIX_RTC_PKG_LIBS) $(EXECINFO_LIBS) -lm \
                         $(MATRIX_MVZ_NATIVE_LIBS)

# Append OTEL flag after CFLAGS is fully defined (ifeq before = would be overwritten)
ifeq ($(OTEL),1)
    CFLAGS += -DLC_OTEL_ENABLED
endif

# Library names
LIB_NAME = liblc-1.0
LIB_SHARED = $(OUTDIR)/$(LIB_NAME).so.$(VERSION)
LIB_SONAME = $(LIB_NAME).so.$(VERSION_MAJOR)
LIB_STATIC = $(OUTDIR)/$(LIB_NAME).a

# The matrix code's own archive (MATRIX_GLIB=1 only); see above.
MATRIX_LIB_STATIC = $(OUTDIR)/$(MATRIX_LIB_NAME).a

# Binary name
BIN_NAME = libreclaw
BIN_TARGET = $(OUTDIR)/$(BIN_NAME)

# GObject Introspection
#
# Default behaviour (Since 0.19.4): auto-detect.  If g-ir-scanner is
# on PATH we build .gir/.typelib; if not (e.g. building on a host that
# lacks gobject-introspection but dispatches to a distrobox for other
# deps), we silently skip it instead of failing the entire build with
# "g-ir-scanner: No such file or directory".
#
# Explicit overrides still take precedence:
#   make GIR=1  — force ON (fails hard if tools are missing)
#   make GIR=0  — force OFF
GIR_SCANNER = g-ir-scanner
GIR_COMPILER = g-ir-compiler

# A sanitizer build cannot produce GIR.  g-ir-scanner links a temporary
# dump binary against the freshly built library and RUNS it; with ASAN
# compiled into that library but the ASan runtime not preloaded, it dies
# with "ASan runtime does not come first in initial library list" and the
# whole build fails at the .gir step.  So `make ASAN=1` -- which is
# exactly what someone reaches for when chasing a bug -- failed for a
# reason that has nothing to do with their bug.
#
# Auto-disable rather than fail: the sanitizer is what was asked for and
# introspection metadata is not what a sanitizer run is about.  An
# explicit GIR=1 still wins, and still fails, because at that point the
# combination was requested deliberately.
ifeq ($(origin GIR),undefined)
    ifneq ($(filter 1,$(ASAN) $(UBSAN)),)
        GIR := 0
        GIR_SAN_DISABLED := 1
    else ifeq ($(shell command -v $(GIR_SCANNER) 2>/dev/null),)
        GIR := 0
        GIR_AUTO_DISABLED := 1
    else
        GIR := 1
    endif
endif

# GIR=1 together with a sanitizer is only reachable by asking for it
# explicitly (the auto-detect above turns GIR off for sanitizer builds).
# Honour the request rather than refuse it.
#
# g-ir-scanner runs a throwaway dump binary linked against the
# instrumented library, and two things go wrong there.  It aborts with
# "ASan runtime does not come first in initial library list", which names
# its own fix -- preload the runtime.  Then LeakSanitizer reports the
# dump binary's own allocations and exits non-zero, failing the build for
# leaks in a program whose entire job is to print a type dump and exit;
# turn that off for the scanner only.  Neither setting touches the
# library being built or how the tests run it.
ifeq ($(GIR),1)
    ifneq ($(filter 1,$(ASAN) $(UBSAN)),)
        GIR_SAN_RT := $(shell $(CC) -print-file-name=libasan.so.8 2>/dev/null)
        ifneq ($(wildcard $(GIR_SAN_RT)),)
            GIR_SAN_PRELOAD := ASAN_OPTIONS=detect_leaks=0 LD_PRELOAD=$(GIR_SAN_RT)
        endif
    endif
endif

GIR_NAMESPACE = Lc
GIR_VERSION = 1.0
GIR_FILE = $(OUTDIR)/$(GIR_NAMESPACE)-$(GIR_VERSION).gir
TYPELIB_FILE = $(OUTDIR)/$(GIR_NAMESPACE)-$(GIR_VERSION).typelib

# Plugin system
PLUGINS_SRCDIR = plugins
PLUGIN_OUTDIR = $(OUTDIR)/plugins
PLUGIN_SYSTEM_DIR = $(LIBDIR)/$(PROJECT_NAME)/plugins
# libreclaw.h includes the headers of the bundled libraries, so a plugin
# needs their include paths too.
PLUGIN_CFLAGS = $(CFLAGS_BASE) $(CFLAGS_OPT) $(PKG_CFLAGS) \
                $(AI_GLIB_CFLAGS) $(YAML_GLIB_CFLAGS) $(PODOMATION_CFLAGS) \
                $(MCP_GLIB_CFLAGS) $(HTMX_GLIB_CFLAGS) \
                -DLC_COMPILATION -I$(SRCDIR) -I$(OUTDIR)
PLUGIN_LDFLAGS = -shared $(PKG_LIBS)
