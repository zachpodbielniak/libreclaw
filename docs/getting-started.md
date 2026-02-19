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

### 1. Generate a Starter Config

LibreClaw can generate a fully commented config file for you:

```bash
mkdir -p ~/.libreclaw
libreclaw --generate-config > ~/.libreclaw/config.yaml
```

This produces a config with the local CLI channel enabled by default.
Open `~/.libreclaw/config.yaml` in your editor and adjust as needed.

See the [Configuration Reference](configuration.md) for every option.

> **Tip**: If you already know what you want, you can write a minimal
> config by hand instead. See [Minimal Configs](configuration.md#minimal-configs).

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

## Running as a systemd Service

For always-on operation (e.g., a Matrix bot), run LibreClaw as a
systemd user service.

### 1. Generate the Unit File

```bash
mkdir -p ~/.config/systemd/user
libreclaw --generate-systemd-service > ~/.config/systemd/user/libreclaw.service
```

The generated unit file automatically uses the absolute path of the
`libreclaw` binary that produced it. If you move the binary later,
re-run the command to regenerate.

### 2. Enable and Start

```bash
systemctl --user daemon-reload
systemctl --user enable --now libreclaw
```

### 3. Check Logs

```bash
journalctl --user -u libreclaw -f
```

### 4. Restart After Config Changes

```bash
systemctl --user restart libreclaw
```

## Next Steps

- [Configuration Reference](configuration.md) -- every config option
  explained with examples
- [Matrix Channel Setup](channels.md#matrix) -- connect to a Matrix
  homeserver
- [Plugin Development](plugins.md) -- write your own command handlers
  and message filters
- [Architecture](architecture.md) -- understand the internals
