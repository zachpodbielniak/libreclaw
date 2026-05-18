# LibreClaw

AGPL-3.0 AI agent gateway written in C with GLib/GObject. Connects AI
agent sessions to messaging channels (Matrix, local CLI) using
`claude -p` and `opencode run` via
[ai-glib](https://gitlab.com/zachpodbielniak/ai-glib). Supports
Anthropic, OpenAI, and Google models through configurable providers
with smart per-message routing that automatically selects the optimal
model based on prompt complexity.

## Documentation

- [Getting Started](docs/getting-started.md) -- build, configure, and
  run your first session
- [Hatch](docs/hatch.md) -- AI-guided workspace scaffolding wizard
- [Configuration Reference](docs/configuration.md) -- every config
  option with types, defaults, and examples
- [Channel Setup](docs/channels.md) -- Matrix and local CLI channel
  configuration
- [Bridge Subsystem](docs/bridge.md) -- agent-bridge channel (0.21.0+) for
  remote tool hosts (cmacs editor, etc.) to dial in and expose MCP tools.
  Includes the `libreclaw-bridge-mcp` stdio shim that lets a server-side
  Claude Code drive bridge tools via REST
- [REST API](docs/api.md) -- HTTP API for programmatic access
- [Client Library and CLI](docs/client.md) -- standalone C library and
  CLI binary (`libreclaw_client`) for convenient API access
- [Plugin Development](docs/plugins.md) -- write command handlers,
  message filters, and channel backends
- [Commands](docs/commands.md) -- built-in and config-defined bot
  commands
- [Architecture](docs/architecture.md) -- internals, message flow,
  type system, and build system

## Quick Start

```bash
# Clone with submodules
git clone --recurse-submodules git@gitlab.com:zachpodbielniak/libreclaw.git
cd libreclaw

# Build (inside dev distrobox or any Fedora with dev headers)
distrobox enter dev
make

# Generate a starter config
mkdir -p ~/.libreclaw
./build/release/libreclaw --generate-config > ~/.libreclaw/config.yaml
# Edit agent.workspace in config.yaml to point at your workspace directory

# Use hatch to scaffold the workspace interactively
./build/release/libreclaw hatch
# An AI session opens and guides you through creating:
#   SOUL.md, IDENTITY.md, USER.md, TOOLS.md, HEARTBEAT.md

# Run
./build/release/libreclaw
```

See [Getting Started](docs/getting-started.md) for the full walkthrough.

## REST API and CLI Client

LibreClaw includes a REST API (enabled via config) for programmatic access to send messages, inject AI prompts, manage sessions, and more. The `libreclaw_client` binary provides a convenient CLI wrapper around the REST API with support for both synchronous calls and fire-and-forget operations.

See [REST API Documentation](docs/api.md) and [Client CLI Guide](docs/client.md) for full details.

Example:
```bash
# Create a config file for the client
mkdir -p ~/.libreclaw
cat > ~/.libreclaw/client.yaml << EOF
url: http://localhost:8081
key: mysecretkey
alias: dm
reply_alias: dm
EOF

# Use the client
./build/release/libreclaw_client status
./build/release/libreclaw_client send -m "Hello!"
./build/release/libreclaw_client inject -m "What time is it?" --reply-alias dm
libreclaw_client mcp  # Start MCP stdio server for AI assistants
```

## Subcommands

LibreClaw has three subcommands:

| Subcommand | Description |
|------------|-------------|
| `libreclaw` | Run the AI gateway daemon (default) |
| `libreclaw hatch` | Interactive AI-guided workspace scaffolding wizard |
| `libreclaw audit` | Query the audit log database |

### `libreclaw hatch`

Creates and populates an agent workspace by opening an AI session that
guides you through writing each identity file. Reads `agent.workspace`
from your config, creates the directory, and launches a REPL where the
AI asks questions and writes the files directly to disk.

```bash
libreclaw hatch                        # Interactive setup from config
libreclaw hatch --soul-md ~/my-soul.md # Pre-supply a file, AI fills the rest
libreclaw hatch --overwrite-in-place   # Modify an existing workspace (2x YES required)
```

Identity files it creates:

| File | Purpose |
|------|---------|
| `SOUL.md` | Core personality, values, and purpose |
| `IDENTITY.md` | Operational role, channels, how to introduce itself |
| `USER.md` | Operator profile (name, expertise, preferences) |
| `TOOLS.md` | Tool and command capabilities |
| `HEARTBEAT.md` | Periodic self-check instructions |

See [docs/hatch.md](docs/hatch.md) for the full reference.

### `libreclaw audit`

Query the SQLite audit log stored in `session.persist_dir`:

```bash
libreclaw audit                             # Last 50 entries
libreclaw audit -n 100                      # Last 100 entries
libreclaw audit --action message_received   # Filter by action
libreclaw audit --sender @user:server.com   # Filter by sender
libreclaw audit --since 2026-01-01          # Since a date
libreclaw audit --channel matrix            # Filter by channel
```

## Architecture

LibreClaw is a library (`liblc-1.0`) and CLI binary that routes
messages between messaging channels and AI sessions.

```
Channel (Matrix/Local)
    │
    ▼
ChannelManager ──► Router ──► SmartRouter ──► SessionManager ──► Session
    ▲                         (score prompt,       │            (ai-glib)
    │                          pick provider)      │               │
    │                                              │               ▼
    └─────────────────── Response ◄────────────────┘◄──── claude -p / opencode
```

Plugins hook into the pipeline as command handlers (short-circuit
before AI) or message filters (modify/drop messages before and after
AI processing). Smart routing scores each prompt (< 1 ms, in-process)
and selects the optimal provider based on configurable tier-to-model
mappings.

### Core Types

| Type | Kind | Description |
|------|------|-------------|
| `LcApp` | GObject | Top-level orchestrator with GLib main loop |
| `LcChannel` | Interface | Abstract messaging channel |
| `LcMatrixChannel` | GObject | Matrix Client-Server API via libsoup3 |
| `LcLocalChannel` | GObject | stdin/stdout interactive channel |
| `LcChannelManager` | GObject | Channel registry and message dispatch |
| `LcRouter` | GObject | Resolves inbound messages to session keys |
| `LcSession` | GObject | Wraps `AiCliClient` (Claude Code or OpenCode) for one conversation |
| `LcSessionManager` | GObject | Session pool with expiry, persistence, and archive |
| `LcMessageTracker` | GObject | In-flight message tracking with resume-on-restart |
| `LcConfig` | GObject | YAML configuration loader |
| `LcSmartRouter` | GObject | Per-message prompt scoring and provider selection (< 1 ms) |
| `LcRoutingConfig` | GObject | Routing profile configuration (tier → model mappings) |
| `LcCronScheduler` | GObject | Timer-based periodic task runner |
| `LcAgentContext` | GObject | Identity file loader and system prompt builder |
| `LcPlugin` | GObject (derivable) | Plugin base class |
| `LcPluginManager` | GObject | GModule-based plugin loader |
| `LcMessageFilter` | Interface | Pre/post AI message filtering |
| `LcCommandHandler` | Interface | Bot command handling |

All public symbols use the `lc_` prefix (types: `Lc`, macros: `LC_`).

## Dependencies

### System packages

**Fedora:**

```bash
sudo dnf install gcc make \
    glib2-devel libsoup3-devel json-glib-devel libyaml-devel cmark-devel \
    sqlite-devel libetpan-devel libpq-devel libdex-devel \
    libssh2-devel libvirt-devel
```

**Ubuntu/Debian:**

```bash
sudo apt install build-essential \
    libglib2.0-dev libsoup-3.0-dev libjson-glib-dev libyaml-dev libcmark-dev \
    libsqlite3-dev libetpan-dev libpq-dev libdex-1-dev \
    libssh2-1-dev libvirt-dev
```

**Arch:**

```bash
sudo pacman -S base-devel \
    glib2 libsoup3 json-glib libyaml cmark \
    sqlite libetpan postgresql-libs libdex \
    libssh2 libvirt
```

### Bundled (git submodules)

- [ai-glib](https://gitlab.com/zachpodbielniak/ai-glib) -- GObject
  wrapper for AI CLI providers (Claude Code, OpenCode)
- [yaml-glib](https://gitlab.com/copyleft-games/yaml-glib) -- GObject
  YAML parser

## Building

Must be built inside the `dev` distrobox (or any Fedora system with
`libsoup3-devel`).

```bash
make                    # Release build
make DEBUG=1            # Debug build
make DEBUG=1 ASAN=1     # Debug with AddressSanitizer
make test               # Run all tests
make plugins            # Build plugins
make help               # Show all targets
```

Output goes to `build/release/` or `build/debug/`. Both can coexist.

| Option | Default | Description |
|--------|---------|-------------|
| `DEBUG` | `0` | Debug build with `-O0 -g3` |
| `ASAN` | `0` | AddressSanitizer |
| `UBSAN` | `0` | UndefinedBehaviorSanitizer |
| `GIR` | `0` | GObject Introspection (generates `.gir`/`.typelib`) |
| `PREFIX` | `/usr/local` | Installation prefix |

## Usage

```bash
./build/release/libreclaw                         # Default config (~/.libreclaw/config.yaml)
./build/release/libreclaw -c path/to/config.yaml  # Custom config
./build/release/libreclaw --generate-config       # Print annotated starter config
./build/release/libreclaw --generate-systemd-service  # Print systemd unit file
./build/release/libreclaw -V                      # Show version
./build/release/libreclaw -h                      # Show help

./build/release/libreclaw hatch                   # Scaffold agent workspace
./build/release/libreclaw hatch --help            # Hatch options

./build/release/libreclaw audit                   # Query audit log
./build/release/libreclaw audit --help            # Audit options
```

## Testing

24 test suites using GLib GTest:

```bash
make test                       # Release tests
make DEBUG=1 test               # Debug tests
make DEBUG=1 ASAN=1 test        # With AddressSanitizer
make test-verbose               # Verbose output
```

## Project Structure

```
libreclaw/
├── Makefile, config.mk, rules.mk   # Build system
├── src/
│   ├── libreclaw.h                  # Umbrella header
│   ├── core/                        # LcApp, LcRouter, LcMessage
│   ├── channel/                     # LcChannel, Matrix, Local
│   ├── session/                     # LcSession, SessionManager, MessageTracker
│   ├── config/                      # LcConfig (YAML)
│   ├── cron/                        # LcCronScheduler, LcCronJob
│   ├── agent/                       # LcAgentContext
│   ├── routing/                     # LcSmartRouter, LcRoutingConfig
│   ├── command/                     # Config-defined bot commands
│   ├── hooks/                       # Lifecycle hooks
│   ├── audit/                       # Audit log (SQLite)
│   ├── interfaces/                  # LcMessageFilter, LcCommandHandler, LcHealthMonitor
│   └── plugin/                      # LcPlugin, LcPluginManager
├── clients/
│   ├── cli/                         # Main daemon CLI entry point, hatch, audit
│   └── client/                      # Client library (liblc-client-1.0) and libreclaw_client binary
├── plugins/example/                 # Example !ping plugin
├── tests/                           # GTest unit tests (24 suites)
├── deps/                            # ai-glib, yaml-glib (submodules)
├── data/                            # Example config files
└── docs/                            # Full documentation
```

## Related Projects

- [mcp-matrix-glib](https://gitlab.com/zachpodbielniak/mcp-matrix-glib) --
  Standalone MCP server for Matrix built with GObject/GLib. Provides
  Matrix tools (send/read messages, reactions, media upload/download,
  room management) directly to AI assistants via the Model Context
  Protocol. Useful as a complement to LibreClaw when you want the AI
  session itself to have native Matrix access through MCP rather than
  routing through the gateway.

## License

GNU Affero General Public License v3.0 or later. See [LICENSE](LICENSE).
