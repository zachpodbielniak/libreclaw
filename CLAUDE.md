# CLAUDE.md - LibreClaw

## Build and Test Commands

```bash
# Build (inside dev distrobox - host lacks libsoup3-devel)
distrobox enter dev

# Release build
make

# Debug build
make DEBUG=1

# Clean current build type
make clean              # cleans build/release/
make DEBUG=1 clean      # cleans build/debug/

# Clean everything
make clean-all

# Run tests
make test               # release tests
make DEBUG=1 test       # debug tests
make test-verbose       # verbose output

# Full rebuild
make clean all
make DEBUG=1 clean all
```

## Build Environment

This project must be built inside the `dev` distrobox (Fedora 42). The immutable host does not have `libsoup3-devel`.

Required Fedora packages:
- `gcc`, `make`
- `glib2-devel`, `libsoup3-devel`, `json-glib-1.0-devel`
- `libyaml-devel`
- `cmark-devel`

## Build Output

- `make` -> `build/release/` (`-O2 -DNDEBUG`)
- `make DEBUG=1` -> `build/debug/` (`-O0 -g3 -DDEBUG`)
- Both build types can coexist simultaneously

Output files per build type:
- `liblc-1.0.so.0.1.0` - Shared library
- `liblc-1.0.a` - Static library
- `libreclaw` - CLI binary
- `lc-version.h` - Generated version header
- `tests/` - Test binaries

## Code Style

- C standard: `gnu89` with `gcc`
- Symbol prefix: `lc_` (types: `Lc`, macros: `LC_`)
- GObject conventions: `G_DECLARE_FINAL_TYPE`, `G_DEFINE_BOXED_TYPE`, `G_DECLARE_INTERFACE`
- Comments: `/* */` only, no `//`
- GObject Introspection compatible comments on all public API
- License header: AGPL-3.0-or-later SPDX on every file

## Architecture

```
LcApp (orchestrator)
├── LcAgentContext (identity/system prompt)
├── LcConfig (YAML config via yaml-glib)
├── LcChannelManager
│   ├── LcMatrixChannel (libsoup3 sync loop)
│   └── LcLocalChannel (stdin/stdout)
├── LcRouter (message -> session key)
├── LcSessionManager
│   └── LcSession (wraps AiClaudeCodeClient from ai-glib)
└── LcCronScheduler
    └── LcCronJob (periodic tasks)
```

Message flow: Channel -> ChannelManager -> Router -> SessionManager -> Session -> ai-glib -> claude -p -> response -> Channel

## Dependencies

Bundled as git submodules under `deps/`:
- `ai-glib` - GObject AI provider wrappers (provides `AiClaudeCodeClient`)
- `yaml-glib` - GObject YAML parser

System (via pkg-config):
- `glib-2.0`, `gobject-2.0`, `gio-2.0`, `gio-unix-2.0`
- `libsoup-3.0`
- `json-glib-1.0`
- `yaml-0.1` (libyaml, used by yaml-glib)

## Key API Notes

### yaml-glib API gotchas
- `yaml_parser_get_document()` is transfer-none; use `yaml_parser_dup_document()` with `g_autoptr`
- No `YAML_IS_MAPPING()` macro; use `yaml_node_get_node_type(node) == YAML_NODE_MAPPING`
- No `YAML_MAPPING()` cast; use `yaml_node_get_mapping(node)`
- No `yaml_node_get_value()`; use `yaml_node_get_string(node)`
- `YamlMapping` is a ref-counted boxed type, NOT a GObject; use `yaml_mapping_ref/unref`, not `g_object_ref/unref`

### GLib enum registration
- `g_once_init_enter` in gatomic.h triggers `-Wdiscarded-qualifiers` (GLib bug)
- Suppressed via `#pragma GCC diagnostic` in `lc-enums.c`

### Boxed types and g_autoptr
- All boxed types need `G_DEFINE_AUTOPTR_CLEANUP_FUNC` in their headers
- See `lc-message.h`, `lc-session-key.h`, `lc-channel-info.h`, `lc-cron-job.h`

## Things to NEVER Do

- Run `local_postgres drop`
- Push directly to main without approval
- Create public repos without approval
