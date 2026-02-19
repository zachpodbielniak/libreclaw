# LibreClaw

AGPL-3.0 AI agent gateway written in C with GLib/GObject. Connects AI agent sessions to messaging channels (Matrix, local CLI) using `claude -p` via [ai-glib](https://gitlab.com/zachpodbielniak/ai-glib).

## Architecture

LibreClaw is a library (`liblc-1.0`) and CLI binary that routes messages between messaging channels and AI sessions.

```
Channel (Matrix/Local)
    |
    v
ChannelManager --> Router --> SessionManager --> Session (ai-glib)
                                                    |
                                                    v
                                              claude -p (CLI)
```

### Core Types

| Type | Kind | Description |
|------|------|-------------|
| `LcChannel` | Interface | Abstract messaging channel (connect, send, receive) |
| `LcMatrixChannel` | GObject | Matrix Client-Server API implementation via libsoup3 |
| `LcLocalChannel` | GObject | stdin/stdout interactive channel |
| `LcChannelManager` | GObject | Registry that dispatches messages from all channels |
| `LcRouter` | GObject | Resolves inbound messages to session keys |
| `LcSession` | GObject | Wraps `AiClaudeCodeClient` for a single conversation |
| `LcSessionKey` | Boxed | Hash key: `channel:room:sender[:thread]` |
| `LcSessionManager` | GObject | Session pool with automatic expiry and reaping |
| `LcConfig` | GObject | YAML configuration loader via yaml-glib |
| `LcCronScheduler` | GObject | Timer-based periodic task runner |
| `LcCronJob` | Boxed | Cron job definition (shell command or AI prompt) |
| `LcAgentContext` | GObject | Identity file loader and system prompt builder |
| `LcApp` | GObject | Top-level orchestrator with GLib main loop |
| `LcInboundMessage` | Boxed | Incoming message with sender, room, body |
| `LcOutboundMessage` | Boxed | Outgoing message with target, HTML body, mentions |
| `LcChannelInfo` | Boxed | Channel metadata (id, display name, type) |

### Symbol Prefix

All public symbols use the `lc_` prefix (types: `Lc`, macros: `LC_`).

## Dependencies

### System packages (Fedora)

```bash
sudo dnf install gcc glib2-devel libsoup3-devel json-glib-1.0-devel libyaml-devel
```

### Bundled (git submodules)

- [ai-glib](https://gitlab.com/zachpodbielniak/ai-glib) - GObject wrapper for AI providers
- [yaml-glib](https://gitlab.com/zachpodbielniak/yaml-glib) - GObject YAML parser

## Building

```bash
git clone --recurse-submodules git@gitlab.com:zachpodbielniak/libreclaw.git
cd libreclaw

# Release build
make

# Debug build
make DEBUG=1

# With address sanitizer
make DEBUG=1 ASAN=1
```

Output goes to `build/release/` or `build/debug/` respectively. Both can coexist.

### Build Targets

| Target | Description |
|--------|-------------|
| `make` | Release build (shared lib + static lib + CLI binary) |
| `make DEBUG=1` | Debug build with symbols and no optimization |
| `make test` | Build and run all GTest unit tests |
| `make test-verbose` | Run tests with verbose output |
| `make install` | Install to `PREFIX` (default: `/usr/local`) |
| `make clean` | Remove current build type only |
| `make clean-all` | Remove all build artifacts including dep builds |
| `make vars` | Print build variable values |
| `make help` | Show all targets and options |

### Build Options

| Option | Default | Description |
|--------|---------|-------------|
| `DEBUG` | `0` | Debug build (`build/debug/`) |
| `ASAN` | `0` | Enable AddressSanitizer |
| `UBSAN` | `0` | Enable UndefinedBehaviorSanitizer |
| `PREFIX` | `/usr/local` | Installation prefix |

## Configuration

LibreClaw uses YAML configuration. Default location: `~/.libreclaw/config.yaml`

See `data/default-config.yaml` for a complete example.

```yaml
agent:
  name: "myagent"
  workspace: "~/my-workspace"
  identity_files:
    - SOUL.md
    - IDENTITY.md

ai:
  model: "opus"

channels:
  matrix:
    enabled: true
    homeserver: "https://matrix.example.com"
    user_id: "@bot:example.com"
    access_token_file: "~/.libreclaw/matrix-token.json"
    rooms:
      - "!roomid:example.com"
    require_mention: true
  local:
    enabled: true

session:
  max_sessions: 10
  timeout_minutes: 30
  persist_dir: "~/.libreclaw/sessions"

cron:
  - name: "health-check"
    interval_seconds: 3600
    payload_kind: "shell_command"
    command: "echo healthy"
    enabled: true
```

## Usage

```bash
# Start with config file
./build/release/libreclaw -c ~/.libreclaw/config.yaml

# Show version
./build/release/libreclaw -V

# Show help
./build/release/libreclaw -h
```

## Testing

```bash
# Run all tests (release)
make test

# Run all tests (debug, with sanitizers)
make DEBUG=1 ASAN=1 test

# Verbose output
make test-verbose
```

7 test suites, 25 tests covering: messages, session keys, router, channel info, cron jobs, agent context, and configuration loading.

## Project Structure

```
libreclaw/
├── Makefile              # Main build file
├── config.mk             # Build configuration
├── rules.mk              # Common build rules
├── libreclaw-1.0.pc.in   # pkg-config template
├── src/
│   ├── libreclaw.h       # Umbrella header
│   ├── lc-types.h        # Forward declarations
│   ├── lc-enums.{h,c}    # Enumeration types
│   ├── lc-error.{h,c}    # Error domain and codes
│   ├── lc-version.h.in   # Version macros template
│   ├── core/
│   │   ├── lc-message.{h,c}         # Inbound/outbound messages
│   │   ├── lc-router.{h,c}          # Session key resolver
│   │   └── lc-app.{h,c}             # Application orchestrator
│   ├── channel/
│   │   ├── lc-channel.{h,c}         # Channel interface
│   │   ├── lc-channel-info.{h,c}    # Channel metadata
│   │   ├── lc-channel-manager.{h,c} # Channel registry
│   │   ├── lc-matrix-channel.{h,c}  # Matrix implementation
│   │   └── lc-local-channel.{h,c}   # stdin/stdout implementation
│   ├── session/
│   │   ├── lc-session-key.{h,c}     # Session hash key
│   │   ├── lc-session.{h,c}         # AI session wrapper
│   │   └── lc-session-manager.{h,c} # Session pool
│   ├── config/
│   │   └── lc-config.{h,c}          # YAML config loader
│   ├── cron/
│   │   ├── lc-cron-job.{h,c}        # Cron job definition
│   │   └── lc-cron-scheduler.{h,c}  # Timer-based scheduler
│   └── agent/
│       └── lc-agent-context.{h,c}   # Identity and system prompt
├── clients/
│   └── cli/
│       └── main.c                    # CLI entry point
├── tests/                            # GTest unit tests
├── deps/
│   ├── ai-glib/                      # AI provider library (submodule)
│   └── yaml-glib/                    # YAML parser (submodule)
└── data/
    └── default-config.yaml           # Example configuration
```

## License

GNU Affero General Public License v3.0 or later. See [LICENSE](LICENSE).
