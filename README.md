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
- [Configuration Reference](docs/configuration.md) -- every config
  option with types, defaults, and examples
- [Channel Setup](docs/channels.md) -- Matrix and local CLI channel
  configuration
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

# Create minimal config
mkdir -p ~/.libreclaw ~/Documents/mybot
cat > ~/.libreclaw/config.yaml << 'EOF'
agent:
  name: "mybot"
  workspace: "~/Documents/mybot"
  identity_files:
    - SOUL.md
ai:
  model: "sonnet"
channels:
  matrix:
    enabled: false
  local:
    enabled: true
session:
  max_sessions: 1
  timeout_minutes: 30
  persist_dir: "~/.libreclaw/sessions"
EOF

# Create identity file
echo "# Identity\nYou are a helpful assistant." > ~/Documents/mybot/SOUL.md
mkdir -p ~/.libreclaw/sessions

# Run
./build/release/libreclaw
```

See [Getting Started](docs/getting-started.md) for the full walkthrough.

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
    └─────────────────── Response ◄────────────────┘◄──── claude -p (CLI)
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
| `LcSession` | GObject | Wraps `AiClaudeCodeClient` for one conversation |
| `LcSessionManager` | GObject | Session pool with expiry, persistence, and archive |
| `LcMessageTracker` | GObject | In-flight message tracking with resume-on-restart |
| `LcConfig` | GObject | YAML configuration loader |
| `LcCronScheduler` | GObject | Timer-based periodic task runner |
| `LcAgentContext` | GObject | Identity file loader and system prompt builder |
| `LcPlugin` | GObject (derivable) | Plugin base class |
| `LcPluginManager` | GObject | GModule-based plugin loader |
| `LcMessageFilter` | Interface | Pre/post AI message filtering |
| `LcCommandHandler` | Interface | Bot command handling |

All public symbols use the `lc_` prefix (types: `Lc`, macros: `LC_`).

## Dependencies

### System packages (Fedora)

```bash
sudo dnf install gcc make \
    glib2-devel libsoup3-devel json-glib-1.0-devel libyaml-devel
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
./build/release/libreclaw                       # Default config (~/.libreclaw/config.yaml)
./build/release/libreclaw -c path/to/config.yaml  # Custom config
./build/release/libreclaw -V                    # Show version
./build/release/libreclaw -h                    # Show help
```

## Testing

18 test suites, 151 test cases using GLib GTest:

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
│   ├── routing/                     # Smart per-message routing (LcSmartRouter, LcRoutingConfig)
│   ├── command/                     # Config-defined bot commands
│   ├── hooks/                       # Lifecycle hooks
│   ├── interfaces/                  # LcMessageFilter, LcCommandHandler, LcHealthMonitor
│   └── plugin/                      # LcPlugin, LcPluginManager
├── clients/cli/                     # CLI entry point
├── plugins/example/                 # Example !ping plugin
├── tests/                           # GTest unit tests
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
