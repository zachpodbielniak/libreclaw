# Getting Started

This guide walks you through building LibreClaw from source, creating a
configuration file, and running your first AI session.

## Prerequisites

LibreClaw must be built inside a Fedora-based distrobox (or any Fedora
system with development headers). The immutable host typically lacks
`libsoup3-devel`.

### Required Packages (Fedora)

```bash
sudo dnf install gcc make \
    glib2-devel libsoup3-devel json-glib-1.0-devel libyaml-devel
```

### Required Tools

- `claude` CLI (Anthropic's Claude Code) must be installed and
  authenticated. LibreClaw invokes it via `claude -p`.
- `git` for cloning and submodule initialization.

## Building

### 1. Clone the Repository

```bash
git clone --recurse-submodules git@gitlab.com:zachpodbielniak/libreclaw.git
cd libreclaw
```

If you already cloned without `--recurse-submodules`:

```bash
git submodule update --init --recursive
```

### 2. Enter Your Build Environment

If you use distrobox:

```bash
distrobox enter dev
```

### 3. Build

```bash
# Release build (recommended for running)
make

# Debug build (recommended for development)
make DEBUG=1
```

Both build types can coexist. Output goes to `build/release/` or
`build/debug/` respectively.

### 4. Verify the Build

```bash
./build/release/libreclaw -V
```

You should see the version string (e.g., `libreclaw 0.1.0`).

### 5. Run Tests

```bash
make test
```

All tests should pass. For verbose output: `make test-verbose`.

## First Run: Local CLI Mode

The fastest way to try LibreClaw is with the local CLI channel, which
reads from stdin and writes to stdout -- no Matrix server required.

### 1. Create the Config Directory

```bash
mkdir -p ~/.libreclaw
```

### 2. Create a Minimal Config

Create `~/.libreclaw/config.yaml`:

```yaml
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
```

### 3. Create the Agent Workspace

The workspace directory holds identity files that define the AI agent's
personality and system prompt.

```bash
mkdir -p ~/Documents/mybot
```

Create `~/Documents/mybot/SOUL.md`:

```markdown
# Identity

You are a helpful assistant. You respond concisely and accurately.
```

LibreClaw concatenates all identity files listed in the config into a
single system prompt, with each file separated by a `# filename.md`
header.

### 4. Create the Sessions Directory

```bash
mkdir -p ~/.libreclaw/sessions
```

### 5. Run It

```bash
./build/release/libreclaw
```

You should see a `> ` prompt. Type a message and press Enter. The AI
will respond via `claude -p` and print the result to stdout.

Press `Ctrl+C` to quit.

### 6. Using a Custom Config Path

If your config is not at `~/.libreclaw/config.yaml`:

```bash
./build/release/libreclaw -c /path/to/my-config.yaml
```

## Next Steps

- [Configuration Reference](configuration.md) -- every config option
  explained with examples
- [Matrix Channel Setup](channels.md#matrix) -- connect to a Matrix
  homeserver
- [Plugin Development](plugins.md) -- write your own command handlers
  and message filters
- [Architecture](architecture.md) -- understand the internals
