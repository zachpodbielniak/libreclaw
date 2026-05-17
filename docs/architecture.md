# Architecture

LibreClaw is a C/GLib/GObject gateway that connects AI sessions (via
`claude -p` or `opencode run`) to messaging channels. This document
covers the internals.

## High-Level Overview

```
┌──────────────────────────────────────────────────────┐
│                      LcApp                           │
│              (top-level coordinator)                 │
│                                                      │
│  ┌──────────────┐  ┌────────────┐  ┌──────────────┐ │
│  │ LcChannelMgr │  │  LcRouter  │  │ LcSessionMgr │ │
│  └──────┬───────┘  └─────┬──────┘  └──────┬───────┘ │
│         │                │                 │         │
│  ┌──────┴───────┐        │          ┌──────┴───────┐ │
│  │  LcChannel   │        │          │  LcSession   │ │
│  │  (interface)  │        │          │  (ai-glib)   │ │
│  └──────┬───────┘        │          └──────────────┘ │
│         │                │                           │
│  ┌──────┴──────────────┐ │  ┌──────────────────────┐ │
│  │ LcMatrixChannel     │ │  │ LcSmartRouter        │ │
│  │ LcLocalChannel      │ │  │ LcRoutingConfig      │ │
│  │ (+ plugin channels) │ │  │ (prompt scoring)     │ │
│  └─────────────────────┘ │  └──────────────────────┘ │
│                          │                           │
│  ┌───────────────┐       │  ┌──────────────────────┐ │
│  │ LcConfig      │       │  │ LcCronScheduler      │ │
│  │ (yaml-glib)   │       │  │ LcCronJob            │ │
│  └───────────────┘       │  └──────────────────────┘ │
│                          │                           │
│  ┌───────────────┐       │  ┌──────────────────────┐ │
│  │ LcChannelInfo │       │  │ LcPluginManager      │ │
│  └───────────────┘       │  │ (GModule loader)     │ │
│                          │  └──────────────────────┘ │
│                          │                           │
│                          │  ┌──────────────────────┐ │
│                          │  │ LcAgentContext       │ │
│                          │  │ (system prompt)      │ │
│                          │  └──────────────────────┘ │
│                          │                           │
│                          │  ┌──────────────────────┐ │
│                          │  │ LcPodomation         │ │
│                          │  │ (DSL event pipeline) │ │
│                          │  └──────────────────────┘ │
└──────────────────────────────────────────────────────┘
```

## Message Flow

This is the complete path a message takes from arrival to response.

```
[Matrix Homeserver]              [stdin]
       │                            │
   /sync HTTP                   readline
       │                            │
       ▼                            ▼
  LcMatrixChannel            LcLocalChannel
  (emits "message-received")  (emits "message-received")
       │                            │
       └────► LcChannelManager ◄────┘
                     │
              ┌──────┴──────┐
              │  LcApp      │
              │  callback   │
              └──────┬──────┘
                     │
         ┌───────────┤ 1. Check LcCommandHandler plugins
         │           │    (prefix match → short-circuit reply)
         │           │
         │           │ 2. Run inbound LcMessageFilter chain
         │           │    (priority-sorted, may modify/drop)
         │           │
         │           │ 3. Send typing=true (+ 25s refresh timer)
         │           │
         │           ▼
         │       LcRouter
         │       (resolve session key)
         │           │
         │           ▼
         │    LcSessionManager
         │    (get_or_create session)
         │           │
         │           │ 3b. Smart routing (if enabled):
         │           │     score prompt → classify tier →
         │           │     select provider from profile mapping
         │           │     (LcSmartRouter, < 1 ms, in-process)
         │           │
         │           ▼
         │      LcSession
         │    (queued, sequential processing)
         │           │
         │           ▼
         │  AiClaudeCodeClient / AiOpenCodeClient
         │  (claude -p / opencode run
         │   --model <model> --resume <id>)
         │           │
         │           ▼
         │       AI Response
         │    (markdown → HTML for Matrix)
         │           │
         │           │ 4. Send typing=false (cancel timer)
         │           │
         │           │ 5. Run outbound LcMessageFilter chain
         │           │    (priority-sorted, may modify/suppress)
         │           │
         ├───────────┘
         │
         ▼
  LcChannelManager
  (route to originating channel)
         │
  ┌──────┴──────┐
  │              │
  ▼              ▼
LcMatrixChannel  LcLocalChannel
(HTTP PUT)       (write stdout)
```

## Module Details

### Core (`src/core/`)

**LcApp** -- Top-level application coordinator. Owns the GMainLoop and
all manager objects. Wires up signal handlers between channels, router,
session manager, and cron scheduler.

Bootstrap sequence (`lc_app_run`):

1. Load config YAML
2. Build agent context (read identity files, assemble system prompt)
3. Create session manager (with persistence directory)
4. Create channel manager
5. Register channels from config (Matrix and/or local)
6. Start cron scheduler
7. Load and activate plugins (scan dirs, register channel plugins,
   categorize filter/command plugins)
8. Start podomation engine (if enabled): load embedded config,
   register lc_event module, parse DSL, connect signals
9. Connect all channels
10. Run GMainLoop

Shutdown sequence (`lc_app_quit`):

1. Stop podomation engine (disconnect signals, graceful shutdown)
2. Deactivate plugins (reverse load order)
3. Clear cron scheduler
4. Disconnect all channels
5. Persist sessions to disk

**LcRouter** -- Resolves an `LcInboundMessage` into a session key
string. The key format is `"channel:room:sender"` for channel messages,
`"channel:room:sender:thread"` when a thread is present, and
`"cron::job_name"` for cron-originated prompts. When room is NULL
(direct messages), the string `"dm"` is used.

**LcMessage** -- Two boxed types for normalized messages:

- `LcInboundMessage`: channel_id, sender_id, sender_name, room_id,
  thread_id, body, timestamp
- `LcOutboundMessage`: channel_id, target_room, target_user, body,
  html_body, mentions (GPtrArray), thread_id

### Channel Abstraction (`src/channel/`)

**LcChannel** -- GInterface that all messaging backends implement.

Virtual methods:
- `get_id` -- unique channel identifier string
- `get_display_name` -- human-readable name
- `is_connected` -- current connection state
- `connect_async` / `connect_finish` -- async connection
- `disconnect_async` / `disconnect_finish` -- async disconnection
- `send_message_async` / `send_message_finish` -- async message send
- `set_typing` -- send typing indicator (optional, NULL = no-op)

Signals:
- `"message-received"` -- emitted with an `LcInboundMessage`
- `"connection-changed"` -- emitted with an `LcChannelState` enum
- `"error"` -- emitted with a `GError`

**LcChannelManager** -- Registry of active channels. Aggregates
`"message-received"` signals from all registered channels and dispatches
outbound messages to the correct channel by ID.

**LcMatrixChannel** -- Matrix homeserver integration via libsoup3 HTTP.
Implements the `/sync` long-poll loop. Parses `m.room.message` events.
Sends responses with `m.mentions` and HTML `formatted_body`. Features
exponential-backoff reconnection, room/mention filtering, and automatic
reply context fetching (fetches the original event for Matrix replies
and prepends it to the message body).

**LcLocalChannel** -- stdin/stdout channel using `GDataInputStream` for
async readline. Always available as a local CLI interface.

**LcChannelInfo** -- Read-only boxed snapshot: id, display_name,
connected.

### Session Layer (`src/session/`)

**LcSession** -- Wraps an ai-glib CLI client (`AiClaudeCodeClient` or
`AiOpenCodeClient`) from ai-glib. Each session represents one ongoing
AI conversation. The underlying client can be swapped at runtime (e.g.,
via `!swap_model` or per-room config). Features:

- **Message queue**: Messages enqueued in a `GQueue`, processed
  sequentially (one CLI subprocess at a time per session).
- **Session persistence**: AI session IDs tracked for `--resume`.
- **Markdown-to-HTML**: AI responses converted from markdown to HTML
  for Matrix `formatted_body` (fenced code blocks, inline code, bold,
  italic, line breaks).
- **Inactivity tracking**: `last_activity` timestamp for timeout-based
  reaping.

GObject properties: `"state"` (LcSessionState), `"session-key"` (string).

**LcSessionKey** -- Boxed type that parses session key strings into
components: channel, room, sender, thread. Implements `GHashFunc` and
`GEqualFunc` for use as hash table keys.

**LcSessionManager** -- Hash table (`gchar* -> LcSession*`) with:

- Maximum session limit enforcement
- Periodic reap timer (every 60 seconds) for expired sessions
- Persistence to/from `sessions.yaml` via yaml-glib (enriched format
  with conversation metadata: sender, channel, room, prompt preview,
  creation time)
- Session archive for closed sessions (archive/restore/remove)
- Get-or-create semantics

**LcMessageTracker** -- Tracks in-flight messages from "received" to
"AI response delivered". Persists to `messages.yaml` via yaml-glib.
Features:

- Per-channel opt-in via `track_messages: true`
- Auto-generated message IDs (`msg-<seq>-<timestamp>`)
- Body preview truncation (~50 chars at word boundary)
- Auto-save on add/remove
- Resume-on-startup: resends "continue" for messages still in-flight
  after a restart

### Smart Routing (`src/routing/`)

**LcSmartRouter** -- Per-message routing function. Given a prompt and
routing config, scores the prompt using ai-glib's `AiPromptScorer`
(14 weighted dimensions, sigmoid-calibrated confidence, < 1 ms) and
selects the appropriate provider from the tier mapping for the active
profile. Returns an `LcRouteDecision` or NULL if routing is disabled
or the profile is OFF.

Routing runs in the main thread (`on_message_received` in LcApp) because
it needs access to the provider table to resolve provider names to
model+cli_type. The route decision is stored on the session before the
worker thread is spawned.

**LcRoutingConfig** -- Boxed type holding the parsed `routing:` YAML
section. Contains: enabled flag, default profile, debug_output flag,
per-profile tier mappings (`LcTierMapping`), and optional scorer config
overrides (`AiScorerConfig`).

**LcTierMapping** -- Boxed type mapping four complexity tiers
(simple, moderate, complex, reasoning) to provider name strings.

**LcRouteDecision** -- Boxed type returned by `lc_smart_router_route()`.
Contains: selected provider name, assigned tier, active profile, full
`AiScoringResult`, and a `format_debug()` method for response footer
injection.

### Configuration (`src/config/`)

**LcConfig** -- Loads YAML via yaml-glib. See
[Configuration Reference](configuration.md) for all options.

Accessor pattern: `lc_config_get_<section>_<field>()`. Channel and
plugin config use generic accessors with ID parameters.

### Cron Scheduler (`src/cron/`)

**LcCronScheduler** -- GLib timer-based job scheduler. Emits
`"job-triggered"` signal when jobs fire. Start/stop lifecycle is
idempotent. Supports two scheduling modes:

- **Interval mode**: one `g_timeout_add_seconds()` timer per job.
- **Schedule mode**: a single shared one-shot timer fires at the top
  of each minute (aligned to the minute boundary). The callback checks
  all schedule-mode jobs against the current local time using standard
  5-field cron expression matching, then reschedules itself.

**LcCronJob** -- Boxed type: name, `interval_seconds` (interval mode)
or `schedule` cron expression (schedule mode), `payload_kind`
(`SHELL_COMMAND`, `AI_PROMPT`, or `REPORT`), payload string, enabled
flag, optional output routing, optional model override.

Job execution (wired in LcApp):

- **Shell commands**: Executed via `GSubprocess` with `/bin/sh -c`
- **AI prompts**: Routed through sessions keyed as `"cron::job_name"`

### Agent Identity (`src/agent/`)

**LcAgentContext** -- Loads identity files from the workspace and
concatenates them into a system prompt with `# filename.md` section
headers.

### Plugin System (`src/plugin/`, `src/interfaces/`)

**LcPlugin** -- Derivable base class (`G_DECLARE_DERIVABLE_TYPE`).
Lifecycle vfuncs: `get_name`, `get_version`, `get_description`,
`configure`, `activate`, `deactivate`. Uses
`G_DEFINE_TYPE_WITH_PRIVATE` for internal plugin_id storage.

**LcPluginManager** -- Scans directories for `.so` files, loads them
via `g_module_open(G_MODULE_BIND_LOCAL)`, resolves `lc_plugin_register`,
validates the returned GType, instantiates, configures, auto-detects
interfaces, and activates.

Signals: `"plugin-loaded"`, `"plugin-activated"`,
`"plugin-deactivated"`, `"plugin-error"`.

**LcMessageFilter** (interface) -- `filter_inbound` / `filter_outbound`
/ `get_priority`. Returning NULL from a filter drops/suppresses the
message. Filters are sorted by priority (lower value = earlier in
chain, default 100).

**LcCommandHandler** (interface) -- `get_command_prefix` /
`handle_command`. Command handlers are checked before the filter chain.
If a handler matches the message prefix and returns a non-NULL response,
the AI session is bypassed entirely.

See [Plugin Development](plugins.md) for a full guide.

### Podomation Integration (`src/podomation/`)

**LcPodomation** -- Embeds a `PodEngine` into the application, bridging
libreclaw's GObject signals into podomation's DSL-driven event pipeline.
When enabled, creates a PodEngine from the embedded config, registers
the `lc_event` module, connects to component signals, and starts the
engine alongside the application lifecycle. Provides synchronous
in-flight message filtering (block or modify messages before processing).

**LcPodModule** -- The `lc_event` module implementation. Implements both
`PodEventSource` and `PodEventHandler` interfaces. Emits 20 event types
(messages, provider health, sessions, channels, cron, etc.) and handles
12 actions (send messages, block/modify in-flight messages, set models,
reset sessions, etc.).

**LcPodInterceptCtx** -- Mutable context for synchronous in-flight
message interception. Shared between the message filter and the
podomation handler during event dispatch. Carries the verdict (ALLOW,
BLOCK, MODIFY) and any modified body or block reason.

See [Podomation Integration](podomation.md) for configuration and DSL
usage.

### Bridge subsystem (libreclaw 0.21.0+)

`LcBridgeServer` / `LcBridgeChannel` / `LcBridgeClient` /
`LcBridgeToolRegistry` together expose a generic "agent bridge"
endpoint at `/api/v1/bridge` (separate libsoup3 SoupServer) that
remote tool hosts can dial in to.  Each accepted WSS connection is
registered with `LcChannelManager` as an `LcChannel` *and* with
`LcBridgeToolRegistry` as a source of MCP tool endpoints.

The bridge is generic (not tied to any particular host) and uses
mcp-glib's `McpMuxTransport` to tunnel MCP frames inside its
envelope.  See [Bridge Subsystem](bridge.md) for the wire protocol,
component layout, and end-to-end examples.

## Dependencies

| Dependency | Type | Purpose |
|-----------|------|---------|
| glib-2.0 | System | Core utilities, main loop, data structures |
| gobject-2.0 | System | Type system, signals, properties |
| gio-2.0 | System | Async I/O, subprocess, file operations |
| gio-unix-2.0 | System | Unix-specific GIO (stdin channel) |
| gmodule-2.0 | System | Dynamic module loading for plugins |
| libsoup-3.0 | System | HTTP client for Matrix API |
| json-glib-1.0 | System | JSON parsing for Matrix sync responses |
| ai-glib | Bundled | AI CLI wrappers (`AiClaudeCodeClient`, `AiOpenCodeClient`) |
| yaml-glib | Bundled | YAML config parsing and session persistence |
| podomation | Bundled | DSL-driven event pipeline engine |

### Bundled Submodules

Both are under `deps/` and built as static libraries:

**ai-glib** (`deps/ai-glib/`) -- GObject wrapper for AI CLI providers.
LibreClaw uses `AiClaudeCodeClient` (wrapping `claude -p`) and
`AiOpenCodeClient` (wrapping `opencode run`) for multi-provider
support (Anthropic, OpenAI, Google). Both use JSON output, model
selection, and session resume. Prompts are piped via stdin to avoid
`ARG_MAX` limits. Built via `make -C deps/ai-glib static`.

**yaml-glib** (`deps/yaml-glib/`) -- GObject YAML library built on
libyaml. Provides `YamlParser`, `YamlDocument`, `YamlNode`,
`YamlMapping`, `YamlSequence`. Built via `make -C deps/yaml-glib
lib-static`.

**podomation** (`deps/podomation/`) -- DSL-driven event pipeline engine.
Provides `PodEngine`, `PodPod`, `PodBinding`, DSL parser, and module
interfaces (`PodEventSource`, `PodEventHandler`). LibreClaw embeds its
config directly in `config.yaml` under `podomation.config` and registers
the `lc_event` module for bidirectional signal bridging. Built via
`make -C deps/podomation static`.

## Build System

GNU Make with gcc (`-std=gnu89`). Three files:

- `config.mk` -- Variables, compiler flags, pkg-config integration
- `rules.mk` -- Pattern rules, directory creation, clean/help targets
- `Makefile` -- Source lists, targets, install/uninstall

See [Building](getting-started.md#building) for build instructions.

### Build Targets

| Target | Description |
|--------|-------------|
| `make` (default) | Release build: shared lib + static lib + CLI binary |
| `make DEBUG=1` | Debug build with `-O0 -g3 -DDEBUG` |
| `make test` | Build and run all GTest unit tests |
| `make test-verbose` | Run tests with `G_TEST_VERBOSE=1` |
| `make plugins` | Build all plugins in `plugins/*/` |
| `make install` | Install to PREFIX (default `/usr/local`) |
| `make uninstall` | Remove installed files |
| `make GIR=1 gir` | Generate `.gir` and `.typelib` (opt-in) |
| `make clean` | Remove current build type and rebuild deps |
| `make clean-all` | Remove all build artifacts and rebuild deps |
| `make vars` | Print build variable values |
| `make help` | Show all targets |

### Build Options

| Option | Default | Description |
|--------|---------|-------------|
| `DEBUG` | `0` | Debug build (`build/debug/`) |
| `ASAN` | `0` | Enable AddressSanitizer |
| `UBSAN` | `0` | Enable UndefinedBehaviorSanitizer |
| `GIR` | `0` | Enable GObject Introspection |
| `PREFIX` | `/usr/local` | Installation prefix |

### Output Structure

```
build/
├── release/                    # or debug/ with DEBUG=1
│   ├── liblc-1.0.so.0.1.0     # Shared library
│   ├── liblc-1.0.so.0 →       # Soname symlink
│   ├── liblc-1.0.so →         # Dev symlink
│   ├── liblc-1.0.a            # Static library
│   ├── libreclaw               # CLI binary
│   ├── lc-version.h            # Generated version header
│   ├── libreclaw-1.0.pc        # pkg-config file
│   ├── obj/                    # Compiled .o files
│   ├── tests/                  # Test binaries
│   └── plugins/                # Plugin .so files
```

## GObject Type Summary

### Interfaces (`G_DECLARE_INTERFACE`)

- `LcChannel` -- messaging channel
- `LcMessageFilter` -- message filtering (priority-sorted)
- `LcCommandHandler` -- bot command handling (short-circuits AI)
- `LcHealthMonitor` -- health status reporting

### Derivable Types (`G_DECLARE_DERIVABLE_TYPE`)

- `LcPlugin` -- plugin base class (subclassed by plugin authors)

### Final Types (`G_DECLARE_FINAL_TYPE`)

- `LcApp`, `LcRouter`, `LcChannelManager`, `LcMatrixChannel`,
  `LcLocalChannel`, `LcSessionManager`, `LcSession`,
  `LcMessageTracker`, `LcCronScheduler`, `LcConfig`,
  `LcAgentContext`, `LcPluginManager`, `LcPodomation`,
  `LcPodModule`

### Boxed Types (`G_DEFINE_BOXED_TYPE`)

- `LcInboundMessage`, `LcOutboundMessage`, `LcSessionKey`,
  `LcCronJob`, `LcChannelInfo`, `LcAttachment`, `LcHooks`,
  `LcRoutingConfig`, `LcTierMapping`, `LcRouteDecision`,
  `LcPodInterceptCtx`

### Enumerations

| Enum | Values |
|------|--------|
| `LcChannelState` | `DISCONNECTED`, `CONNECTING`, `CONNECTED`, `RECONNECTING`, `ERROR` |
| `LcSessionState` | `IDLE`, `PROCESSING`, `ERROR` |
| `LcCronPayloadKind` | `SHELL_COMMAND`, `AI_PROMPT` |
| `LcMessageOrigin` | `CHANNEL`, `CRON`, `INTERNAL` |
| `LcAttachmentKind` | `IMAGE`, `FILE`, `AUDIO`, `VIDEO` |
| `LcHealthStatus` | `HEALTHY`, `DEGRADED`, `UNHEALTHY` |
| `LcChannelCapability` | `SEND_TEXT`, `SEND_HTML`, `TYPING_INDICATOR`, `THREADS`, `REACTIONS`, `ATTACHMENTS` (bitmask) |
| `LcRoutingProfile` | `OFF`, `ECO`, `AUTO`, `PREMIUM`, `FREE` |
| `LcRoutingMode` | `SENDER_ROOM`, `ROOM` |
| `LcPodVerdict` | `ALLOW`, `BLOCK`, `MODIFY` |

## Error Handling

All errors use the `LC_ERROR` GError domain:

| Code | Meaning |
|------|---------|
| `LC_ERROR_CONFIG_PARSE` | YAML syntax error in config file |
| `LC_ERROR_CONFIG_INVALID` | Missing or invalid config values |
| `LC_ERROR_CONFIG_IO` | Config file I/O failure |
| `LC_ERROR_CHANNEL_CONNECTION` | Channel connect/disconnect failure |
| `LC_ERROR_CHANNEL_SEND` | Failed to send outbound message |
| `LC_ERROR_CHANNEL_AUTH` | Authentication failure (bad token) |
| `LC_ERROR_SESSION_LIMIT` | Maximum session count reached |
| `LC_ERROR_SESSION_TIMEOUT` | Session expired due to inactivity |
| `LC_ERROR_AI_INVOCATION` | `claude -p` subprocess failure |
| `LC_ERROR_AI_PARSE` | Failed to parse AI response JSON |
| `LC_ERROR_CRON_SCHEDULE` | Cron job scheduling error |
| `LC_ERROR_AGENT_IDENTITY` | Identity file loading failure |
| `LC_ERROR_PLUGIN_LOAD` | Failed to load plugin `.so` |
| `LC_ERROR_PLUGIN_REGISTER` | Plugin registration function failed |
| `LC_ERROR_PLUGIN_ACTIVATE` | Plugin activation failed |

## GObject Introspection

GIR support is opt-in to avoid requiring `gobject-introspection` as a
build dependency:

```bash
make GIR=1 gir
```

This generates `Lc-1.0.gir` and `Lc-1.0.typelib`, enabling language
bindings (Python, JavaScript, Vala, etc.) via the standard GObject
Introspection toolchain.

## Testing

18 test suites with 151 test cases using GLib's GTest framework.
Tests compile against the static library.

| Test Suite | Tests | Coverage |
|------------|-------|----------|
| `test-message` | 5 | Inbound/outbound creation, copy, mentions |
| `test-session-key` | 5 | Parsing, to_string, hash/equal, copy |
| `test-router` | 6 | Resolve with room, DM, thread, room mode |
| `test-channel-info` | 2 | Creation, copy |
| `test-attachment` | 7 | New, nulls, copy, boxed type, message integration |
| `test-enums` | 6 | Channel state, attachment kind, message status, capabilities |
| `test-cron-job` | 9 | Shell command, AI prompt, copy, output routing, model override, schedule mode |
| `test-cron-scheduler` | 5 | New, add/remove jobs, start/stop, multiple |
| `test-config` | 14 | Valid load, missing file, channels, cron, hooks, heartbeat, permissions |
| `test-agent-context` | 3 | New, identity loading, missing files |
| `test-plugin` | 9 | Type hierarchy, lifecycle, interfaces, manager |
| `test-channel-manager` | 5 | Register, duplicate, unregister, list, lookup |
| `test-local-channel` | 3 | Defaults, prompt, interface check |
| `test-hooks` | 13 | New, set/get, copy, run, env vars, multiple commands, hook points |
| `test-session` | 9 | Initial state, activity, expiry, properties, hooks, metadata |
| `test-session-manager` | 18 | Create, lookup, limit, remove, list, hooks, persistence, archive, restore, format |
| `test-message-tracker` | 13 | New, add/remove, list, body preview, format, persistence, null handling |
| `test-prompt-scorer` | 17 | Tier classification, scoring, confidence, signals, config, copy, debug format |
| `test-smart-router` | 21 | Profiles, tier mappings, routing config, route decisions, session integration |

Run tests:

```bash
make test                       # release
make DEBUG=1 test               # debug
make DEBUG=1 ASAN=1 test        # with AddressSanitizer
make test-verbose               # verbose output
```

## Project Structure

```
libreclaw/
├── Makefile                    # Main build file
├── config.mk                  # Build configuration
├── rules.mk                   # Common build rules
├── libreclaw-1.0.pc.in        # pkg-config template
├── src/
│   ├── libreclaw.h             # Umbrella header (include this)
│   ├── lc-types.h              # Forward declarations
│   ├── lc-enums.{h,c}         # Enumeration types
│   ├── lc-error.{h,c}         # Error domain and codes
│   ├── lc-version.h.in        # Version macros (generated)
│   ├── core/
│   │   ├── lc-app.{h,c}       # Application orchestrator
│   │   ├── lc-message.{h,c}   # Inbound/outbound messages
│   │   └── lc-router.{h,c}    # Session key resolver
│   ├── channel/
│   │   ├── lc-channel.{h,c}           # Channel interface
│   │   ├── lc-channel-info.{h,c}      # Channel metadata
│   │   ├── lc-channel-manager.{h,c}   # Channel registry
│   │   ├── lc-matrix-channel.{h,c}    # Matrix implementation
│   │   └── lc-local-channel.{h,c}     # stdin/stdout channel
│   ├── session/
│   │   ├── lc-session.{h,c}           # AI session wrapper
│   │   ├── lc-session-key.{h,c}       # Session hash key
│   │   ├── lc-session-manager.{h,c}   # Session pool with archive
│   │   └── lc-message-tracker.{h,c}   # In-flight message tracker
│   ├── config/
│   │   └── lc-config.{h,c}            # YAML config loader
│   ├── cron/
│   │   ├── lc-cron-job.{h,c}          # Cron job definition
│   │   └── lc-cron-scheduler.{h,c}    # Timer-based scheduler
│   ├── command/
│   │   └── lc-command.{h,c}           # Config-defined bot commands
│   ├── hooks/
│   │   └── lc-hooks.{h,c}            # Lifecycle hooks
│   ├── agent/
│   │   └── lc-agent-context.{h,c}     # Identity / system prompt
│   ├── routing/
│   │   ├── lc-routing-config.{h,c}    # Routing config, profiles, tier mappings
│   │   └── lc-smart-router.{h,c}      # Per-message prompt scoring and routing
│   ├── interfaces/
│   │   ├── lc-message-filter.{h,c}    # Message filter interface
│   │   ├── lc-command-handler.{h,c}   # Command handler interface
│   │   └── lc-health-monitor.{h,c}    # Health monitoring interface
│   ├── plugin/
│   │   ├── lc-plugin.{h,c}            # Plugin base class
│   │   └── lc-plugin-manager.{h,c}    # Plugin loader/manager
│   └── podomation/
│       ├── lc-podomation.{h,c}        # Engine integration
│       ├── lc-pod-module.{h,c}        # lc_event source/handler module
│       └── lc-pod-event-types.{h,c}   # Event names, handler names, verdict
├── clients/
│   └── cli/
│       └── main.c                      # CLI entry point
├── plugins/
│   └── example/                        # Example !ping plugin
│       ├── lc-plugin-example.h
│       └── lc-plugin-example.c
├── tests/                              # GTest unit tests (13 suites)
├── deps/
│   ├── ai-glib/                        # AI provider library (submodule)
│   ├── yaml-glib/                      # YAML parser (submodule)
│   └── podomation/                     # DSL event pipeline (submodule)
├── data/
│   ├── default-config.yaml             # Full example config
│   └── test-local-config.yaml          # Minimal test config
└── docs/                               # Documentation
```
