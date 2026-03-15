# Getting Started

This guide walks you through building LibreClaw from source, creating a
configuration file, scaffolding an agent workspace, and running your
first AI session.

## Prerequisites

LibreClaw must be built on a system with the required development
headers. A Fedora-based distrobox works well on immutable hosts that
lack `libsoup3-devel` natively.

### Required Packages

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

### Required Tools

At least one of:

- `claude` CLI (Anthropic's Claude Code) — installed and authenticated.
  LibreClaw invokes it via `claude -p`.
- `opencode` CLI — as an alternative AI provider via `opencode run`.

Also:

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

You should see the version string (e.g., `libreclaw 0.9.8`).

### 5. Run Tests

```bash
make test
```

All tests should pass. For verbose output: `make test-verbose`.

## First Run: Local CLI Mode

The fastest way to try LibreClaw is with the local CLI channel, which
reads from stdin and writes to stdout — no Matrix server required.

### 1. Generate a Starter Config

LibreClaw can generate a fully commented config file for you:

```bash
mkdir -p ~/.libreclaw
./build/release/libreclaw --generate-config > ~/.libreclaw/config.yaml
```

Open `~/.libreclaw/config.yaml` in your editor. At minimum, set:

```yaml
agent:
  name: "mybot"
  workspace: "~/Documents/mybot"   # where identity files live
ai:
  model: "sonnet"
  # provider: "opencode"           # uncomment to use OpenCode instead
```

See the [Configuration Reference](configuration.md) for every option.

### 2. Scaffold the Agent Workspace with `hatch`

Rather than writing identity files by hand, use `libreclaw hatch`. It
opens an interactive AI session that guides you through creating each
file, then writes them directly to `agent.workspace`.

```bash
./build/release/libreclaw hatch
```

The AI will walk you through:

| File | Purpose |
|------|---------|
| `SOUL.md` | Core personality, values, and purpose |
| `IDENTITY.md` | Operational role and channels |
| `USER.md` | Operator profile (name, expertise, communication style) |
| `TOOLS.md` | Tool and command capabilities |
| `HEARTBEAT.md` | Periodic self-check instructions |

Type `exit` or `quit` (or press Ctrl+D) to end the hatch session once
the files are written.

> **Pre-supply files:** If you already have a SOUL.md or other
> identity file, pass it with a flag and hatch will copy it in
> automatically, then let the AI fill in the rest:
>
> ```bash
> libreclaw hatch --soul-md ~/templates/my-soul.md
> ```

See [Hatch](hatch.md) for the full reference.

#### Manual Alternative

If you prefer to skip hatch and write files by hand:

```bash
mkdir -p ~/Documents/mybot
cat > ~/Documents/mybot/SOUL.md << 'EOF'
# Identity

You are a helpful assistant. You respond concisely and accurately.
EOF
```

### 3. Create the Sessions Directory

```bash
mkdir -p ~/.libreclaw/sessions
```

### 4. Run It

```bash
./build/release/libreclaw
```

You should see a `> ` prompt. Type a message and press Enter. The AI
will respond via `claude -p` (or `opencode run`) and print the result
to stdout.

Press `Ctrl+C` to quit.

### 5. Using a Custom Config Path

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
./build/release/libreclaw --generate-systemd-service > ~/.config/systemd/user/libreclaw.service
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

## Querying the Audit Log

LibreClaw writes an audit trail to a SQLite database in
`session.persist_dir`. Use the `audit` subcommand to query it:

```bash
./build/release/libreclaw audit               # Last 50 entries
./build/release/libreclaw audit -n 200        # Last 200 entries
./build/release/libreclaw audit --action message_received
./build/release/libreclaw audit --sender @user:server.com
./build/release/libreclaw audit --since 2026-01-01
./build/release/libreclaw audit --channel matrix
./build/release/libreclaw audit --help        # All options
```

## Setting Up Credential Files

Channels that require authentication (Matrix, email) read credentials from
separate files rather than embedding secrets in the main config. Both YAML
and JSON formats are accepted; YAML (`.yaml` / `.yml` extension) is
recommended for new setups.

### Generating Templates

Use `--generate-credential-yaml` to create a pre-commented starter file:

```bash
mkdir -p ~/.libreclaw

# Matrix access token
libreclaw --generate-credential-yaml matrix \
    > ~/.libreclaw/matrix-credentials.yaml

# IMAP credentials (email receiving)
libreclaw --generate-credential-yaml imap \
    > ~/.libreclaw/imap-credentials.yaml

# SMTP credentials (email sending)
libreclaw --generate-credential-yaml smtp \
    > ~/.libreclaw/smtp-credentials.yaml
```

Then open each file and fill in your real values.

### Matrix

```yaml
# ~/.libreclaw/matrix-credentials.yaml
access_token: syt_your_access_token_here
```

Obtain a token from Element Web: **Settings → Help & About → Access Token**,
or via the login API:

```bash
curl -XPOST 'https://matrix.example.com/_matrix/client/v3/login' \
     -H 'Content-Type: application/json' \
     -d '{"type":"m.login.password","user":"@bot:server","password":"pass"}'
```

Reference it in `config.yaml`:

```yaml
channels:
  - type: matrix
    credentials_file: ~/.libreclaw/matrix-credentials.yaml
    homeserver: https://matrix.example.com
    user_id: "@mybot:example.com"
```

### Email (IMAP + SMTP)

```yaml
# ~/.libreclaw/imap-credentials.yaml  (and smtp-credentials.yaml)
username: mybot@gmail.com
password: abcd efgh ijkl mnop   # Gmail App Password
```

> **Gmail:** Use an App Password, not your account password.
> Google Account → Security → 2-Step Verification → App passwords.

Reference them in `config.yaml`:

```yaml
channels:
  - type: email
    imap_host: imap.gmail.com
    imap_port: 993
    smtp_host: smtp.gmail.com
    smtp_port: 587
    from_address: mybot@gmail.com
    imap_credentials_file: ~/.libreclaw/imap-credentials.yaml
    smtp_credentials_file: ~/.libreclaw/smtp-credentials.yaml
```

### File Permissions

Keep credential files readable only by your user:

```bash
chmod 600 ~/.libreclaw/*-credentials.yaml
```

### Legacy JSON Format

Existing JSON credential files continue to work — the format is auto-detected
from the file extension. Files without a `.yaml` or `.yml` extension are
treated as JSON.

```json
{ "access_token": "syt_your_token" }
{ "username": "user@example.com", "password": "app_password" }
```

## Programmatic Access (Optional)

If you want to send messages or query the gateway from scripts, automation, or other programs, enable the REST API in your config and use the client:

```yaml
api:
  enabled: true
  port: 8081
  bind_address: "127.0.0.1"
  credentials_file: "~/.libreclaw/api-credentials.yaml"
```

Then use either:
- **CLI binary** — `libreclaw_client send -m "Hello"`
- **C library** — `liblc-client-1.0` GObject bindings
- **Raw HTTP** — `curl` with bearer token auth

See [REST API Documentation](api.md) and [Client Library and CLI Guide](client.md) for details.

## Next Steps

- [Hatch](hatch.md) -- full reference for the workspace scaffolding wizard
- [Configuration Reference](configuration.md) -- every config option
  explained with examples
- [Matrix Channel Setup](channels.md#matrix) -- connect to a Matrix
  homeserver
- [Plugin Development](plugins.md) -- write your own command handlers
  and message filters
- [Architecture](architecture.md) -- understand the internals
- [REST API](api.md) -- enable and use the HTTP API
- [Client Library and CLI](client.md) -- programmatic access options
