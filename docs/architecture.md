# LibreClaw Architecture

LibreClaw is an AGPL-3.0 licensed C/GLib/GObject gateway that connects
AI sessions (via `claude -p`) to messaging channels. It replaces the
OpenClaw dependency with a purpose-built library and CLI tool.

## Overview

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
│  │ LcMatrixChannel     │ │  │ LcCronScheduler      │ │
│  │ LcLocalChannel      │ │  │ LcCronJob            │ │
│  │ (+ plugin channels) │ │  └──────────────────────┘ │
│  └─────────────────────┘ │                           │
│                          │  ┌──────────────────────┐ │
│  ┌───────────────┐  ┌────┴──┐ LcPluginManager     │ │
│  │ LcConfig      │  │ Agent ││ (GModule loader)    │ │
│  │ (yaml-glib)   │  │Context│└──────────────────────┘ │
│  └───────────────┘  └───────┘                        │
│  └───────────────┘  └───────────────┘               │
└──────────────────────────────────────────────────────┘
```

## Message Flow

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
                     ▼
                 LcRouter
               (resolve session key)
                     │
                     ▼
              LcSessionManager
              (get_or_create session)
                     │
                     ▼
                LcSession
              (queued, sequential processing)
                     │
                     ▼
            AiClaudeCodeClient (ai-glib)
            (claude -p --output-format json
             --model opus --resume <session-id>)
                     │
                     ▼
                 AI Response
              (markdown → HTML)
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

## Modules

### Core (`src/core/`)

**LcApp** — Top-level application coordinator. Owns the GMainLoop and
all manager objects. Wires up signal handlers between channels, router,
session manager, and cron scheduler. Handles session persistence
(load on startup, save after each successful AI response).

**LcRouter** — Resolves an `LcInboundMessage` into a session key string.
The key format is `"channel:room:sender"` for channel messages and
`"cron::job_name"` for cron-originated prompts.

**LcMessage** — Boxed types for normalized messages:
- `LcInboundMessage`: channel_id, sender_id, sender_name, room_id,
  thread_id, body, timestamp, origin
- `LcOutboundMessage`: channel_id, target_room, target_user, body,
  html_body, mentions, thread_id

### Channel Abstraction (`src/channel/`)

**LcChannel** — GInterface that all messaging backends implement.
Methods: `get_id`, `get_display_name`, `is_connected`, `connect_async`,
`disconnect_async`, `send_message_async`.
Signals: `"message-received"`, `"connection-changed"`, `"error"`.

**LcChannelManager** — Registry of active channels. Routes inbound
`"message-received"` signals to the application layer and dispatches
outbound messages to the correct channel by ID.

**LcMatrixChannel** — Matrix homeserver integration via libsoup3 HTTP.
Implements the `/sync` long-poll loop, parses `m.room.message` events,
sends responses with `m.mentions` and HTML `formatted_body`. Supports
exponential-backoff reconnection and room/mention filtering.

**LcLocalChannel** — stdin/stdout fallback channel using
`GDataInputStream` for async readline and `GOutputStream` for output.
Always available as a local CLI interface.

**LcChannelInfo** — Boxed metadata type: id, display_name, connected.

### Session Layer (`src/session/`)

**LcSession** — Wraps `AiClaudeCodeClient` from ai-glib. Each session
represents one ongoing AI conversation. Features:
- **Message queue**: Messages are enqueued in a `GQueue` and processed
  sequentially (one `claude -p` subprocess at a time per session).
- **Session persistence**: AI session IDs are tracked for `--resume`
  support across process restarts.
- **Markdown-to-HTML**: AI responses are converted from markdown to
  HTML for Matrix `formatted_body` rendering. Handles fenced code
  blocks, inline code, bold, italic, and line breaks.
- **Inactivity tracking**: `last_activity` timestamp for timeout-based
  reaping.

**LcSessionKey** — Boxed type that parses session key strings into
their component parts: channel, room, sender, thread.

**LcSessionManager** — Hash table (`gchar* → LcSession*`) with:
- Maximum session limit enforcement
- Periodic reap timer (every 60 seconds) for expired sessions
- Persistence to/from `sessions.yaml` via yaml-glib
- Thread-safe get-or-create semantics

### Configuration (`src/config/`)

**LcConfig** — Loads YAML configuration via yaml-glib. Sections:
- `agent`: name, workspace path, identity file list
- `ai`: model identifier
- `channels.matrix`: homeserver, user_id, access_token_file, rooms,
  require_mention, allowed_without_mention
- `channels.local`: enabled flag
- `session`: max_sessions, timeout_minutes, persist_dir
- `cron`: list of scheduled jobs with name, interval, payload_kind,
  prompt/command

### Cron Scheduler (`src/cron/`)

**LcCronScheduler** — GLib timer-based job scheduler using
`g_timeout_add_seconds()`. Emits `"job-triggered"` signals when jobs
fire. Start/stop lifecycle is idempotent.

**LcCronJob** — Boxed type defining a scheduled task: name,
interval_seconds, payload_kind (`SHELL_COMMAND` or `AI_PROMPT`),
payload string, enabled flag.

Job execution (wired in LcApp):
- **Shell commands**: Executed via `GSubprocess` with `/bin/sh -c`
- **AI prompts**: Routed through dedicated sessions keyed as
  `"cron::job_name"` using the standard session manager

### Agent Identity (`src/agent/`)

**LcAgentContext** — Loads identity files (SOUL.md, IDENTITY.md, etc.)
from the agent workspace and concatenates them into a system prompt
for AI sessions.

## Dependencies

| Dependency | Type | Purpose |
|-----------|------|---------|
| glib-2.0 | System | Core utilities, main loop, data structures |
| gobject-2.0 | System | Type system, signals, properties |
| gio-2.0 | System | Async I/O, subprocess, file operations |
| gio-unix-2.0 | System | Unix-specific GIO features |
| libsoup-3.0 | System | HTTP client for Matrix API |
| json-glib-1.0 | System | JSON parsing for Matrix sync responses |
| ai-glib | Bundled | Claude Code CLI wrapper (`AiClaudeCodeClient`) |
| yaml-glib | Bundled | YAML config parsing and session persistence |

## Build System

GNU Make with gcc (gnu89 standard). Three files:
- `config.mk`: Variables, compiler flags, pkg-config integration
- `rules.mk`: Pattern rules, directory creation, clean/help targets
- `Makefile`: Source lists, targets, install/uninstall

### Build Targets

```
make                    # Release build (shared + static lib + CLI binary)
make DEBUG=1            # Debug build with -O0 -g3
make DEBUG=1 ASAN=1     # Debug build with AddressSanitizer
make test               # Build and run all tests
make install            # Install to PREFIX (default /usr/local)
make plugins            # Build all plugins in plugins/*/
make GIR=1 gir          # Generate .gir and .typelib (opt-in)
make vars               # Print build variables for debugging
make help               # Show all targets
```

### Output Structure

```
build/
├── release/            # or debug/ with DEBUG=1
│   ├── liblc-1.0.so.0.1.0
│   ├── liblc-1.0.so.0 → liblc-1.0.so.0.1.0
│   ├── liblc-1.0.so   → liblc-1.0.so.0
│   ├── liblc-1.0.a
│   ├── libreclaw       # CLI binary
│   ├── lc-version.h
│   ├── obj/            # Compiled .o files
│   ├── tests/          # Test binaries
│   └── plugins/        # Plugin .so files
```

## Plugin System

LibreClaw supports dynamically loaded plugins via GModule. Plugins are
shared objects (`.so`) that export a single entry point and derive from
the `LcPlugin` base class.

### Architecture

```
LcPluginManager (owned by LcApp)
  ├── Scans directories for *.so files
  ├── g_module_open() + resolve "lc_plugin_register" symbol
  ├── g_object_new(returned_GType) → LcPlugin instance
  ├── lc_plugin_configure(plugin, config, id)
  ├── Auto-detect interfaces via g_type_is_a():
  │     LC_TYPE_CHANNEL         → register with LcChannelManager
  │     LC_TYPE_MESSAGE_FILTER  → append to filter chain (priority-sorted)
  │     LC_TYPE_COMMAND_HANDLER → append to command handlers
  ├── lc_plugin_activate(plugin)
  └── Signals: plugin-loaded, plugin-activated, plugin-deactivated, plugin-error
```

### Plugin Search Order

Following the GST multi-directory scanning pattern:

1. `$LC_PLUGIN_PATH` (colon-separated, highest priority)
2. Directories from config `plugins.dirs` sequence
3. `~/.config/libreclaw/plugins/` (XDG user config)
4. `LC_PLUGIN_DIR` (compile-time system directory)
5. `<exe_dir>/plugins/` (executable-relative)

Missing directories are silently skipped.

### Plugin .so Contract

Every plugin must export exactly one symbol:

```c
G_MODULE_EXPORT GType lc_plugin_register(void);
```

The returned GType must derive from `LcPlugin` (`G_DECLARE_DERIVABLE_TYPE`).
The plugin manager instantiates the type and calls the lifecycle vfuncs.

### Plugin Interfaces

Plugins auto-register for capabilities by implementing GInterfaces:

| Interface | Purpose | Key vfuncs |
|-----------|---------|------------|
| `LcChannel` | New messaging channel | connect, disconnect, send_message |
| `LcMessageFilter` | Pre/post AI message filtering | filter_inbound, filter_outbound, get_priority |
| `LcCommandHandler` | Bot command handling (short-circuits AI) | get_command_prefix, handle_command |

### Message Flow with Plugins

```
on_message_received:
  1. Check command handlers → short-circuit if matched
  2. Run inbound filters (priority-sorted chain)
  3. Route to AI session (existing flow)

on_process_message_finish:
  4. Run outbound filters (priority-sorted chain)
  5. Send to channel (existing flow)
```

### Plugin Configuration

```yaml
plugins:
  enabled: true
  dirs:
    - "~/.config/libreclaw/plugins"
    - "/usr/lib/libreclaw/plugins"
  example:
    some_key: "value"
```

Per-plugin config is accessed via `lc_config_get_plugin_string()` and
`lc_config_get_plugin_boolean()` using the plugin's ID as the key.

### Building Plugins

```
make plugins              # Build all plugins in plugins/*/
make DEBUG=1 plugins      # Debug build of plugins
```

Plugins are output to `build/{release,debug}/plugins/`.

## Error Handling

All errors use the `LC_ERROR` GError domain with specific codes:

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
| `LC_ERROR_AI_INVOCATION` | claude -p subprocess failure |
| `LC_ERROR_AI_PARSE` | Failed to parse AI response JSON |
| `LC_ERROR_CRON_SCHEDULE` | Cron job scheduling error |
| `LC_ERROR_AGENT_IDENTITY` | Identity file loading failure |
| `LC_ERROR_PLUGIN_LOAD` | Failed to load plugin .so |
| `LC_ERROR_PLUGIN_REGISTER` | Plugin registration function failed |
| `LC_ERROR_PLUGIN_ACTIVATE` | Plugin activation failed |

## GObject Type Summary

### Interfaces (`G_DECLARE_INTERFACE`)
- `LcChannel` - messaging channel
- `LcMessageFilter` - pre/post AI message filtering
- `LcCommandHandler` - bot command handling

### Derivable Types (`G_DECLARE_DERIVABLE_TYPE`)
- `LcPlugin` - plugin base class (subclassed by plugins)

### Final Types (`G_DECLARE_FINAL_TYPE`)
- `LcApp`, `LcRouter`, `LcChannelManager`, `LcMatrixChannel`,
  `LcLocalChannel`, `LcSessionManager`, `LcSession`,
  `LcCronScheduler`, `LcConfig`, `LcAgentContext`,
  `LcPluginManager`

### Boxed Types (`G_DEFINE_BOXED_TYPE`)
- `LcInboundMessage`, `LcOutboundMessage`, `LcSessionKey`,
  `LcCronJob`, `LcChannelInfo`

### Enumerations
- `LcChannelState`: DISCONNECTED, CONNECTING, CONNECTED,
  RECONNECTING, ERROR
- `LcSessionState`: IDLE, PROCESSING, ERROR
- `LcCronPayloadKind`: SHELL_COMMAND, AI_PROMPT
- `LcMessageOrigin`: CHANNEL, CRON, INTERNAL

## Session Persistence

Sessions survive process restarts via YAML-based persistence:

1. On startup, `LcSessionManager` loads `sessions.yaml` from
   `persist_dir` and recreates sessions with their stored AI
   session IDs.
2. After each successful AI response, the full session map is
   saved back to disk.
3. The YAML format maps session keys to AI session UUIDs:

```yaml
sessions:
  "matrix:!room:@user": "uuid-here"
  "cron::heartbeat": "uuid-here"
```

This allows `--resume` to pick up conversations where they left off.

## GObject Introspection

GIR support is opt-in to avoid requiring `gobject-introspection` as
a build dependency:

```
make GIR=1 gir     # generates Lc-1.0.gir and Lc-1.0.typelib
```

This enables language bindings (Python, JavaScript, Vala, etc.)
via the standard GObject Introspection toolchain.
