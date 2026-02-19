# Configuration Reference

LibreClaw uses a single YAML configuration file. All options, their
types, defaults, and behavior are documented here.

## Quick Start

Generate a fully commented starter config:

```bash
mkdir -p ~/.libreclaw
libreclaw --generate-config > ~/.libreclaw/config.yaml
```

Then open `~/.libreclaw/config.yaml` and edit to taste.

## Config File Location

LibreClaw searches for configuration in this order:

1. Path given via `-c` / `--config` CLI flag
2. `~/.libreclaw/config.yaml`

If neither is found, LibreClaw exits with an error.

## General Notes

- **Tilde expansion**: All path values support `~` for the home
  directory (e.g., `~/Documents/mybot`). This is expanded at load time.
- **Boolean values**: Recognized as `true/yes/1` (TRUE) or
  `false/no/0` (FALSE), case-insensitive.
- **Missing keys**: Most keys are optional with sensible defaults. Only
  the `agent` and `ai` sections are required for a functional config.

## Complete Example

See `data/default-config.yaml` in the repository for a full example
config file. A copy is reproduced below with annotations.

```yaml
# ──────────────────────────────────────────────────────────
# Agent Identity
# ──────────────────────────────────────────────────────────
agent:
  name: "libreclaw"
  workspace: "~/Documents/libreclaw"
  identity_files:
    - SOUL.md
    - IDENTITY.md
    - AGENTS.md
    - TOOLS.md
    - USER.md

# ──────────────────────────────────────────────────────────
# AI Provider
# ──────────────────────────────────────────────────────────
ai:
  model: "opus"

# ──────────────────────────────────────────────────────────
# Channels
# ──────────────────────────────────────────────────────────
channels:
  matrix:
    enabled: true
    homeserver: "https://matrix.example.com"
    user_id: "@libreclaw:matrix.example.com"
    access_token_file: "~/.libreclaw/credentials/matrix_credentials.json"
    rooms:
      - "!abc123:matrix.example.com"
      - "!def456:matrix.example.com"
    require_mention: true
    allowed_without_mention:
      - "!dm-room:matrix.example.com"
  local:
    enabled: true

# ──────────────────────────────────────────────────────────
# Plugins
# ──────────────────────────────────────────────────────────
plugins:
  enabled: true
  dirs:
    - "~/.config/libreclaw/plugins"
  example:
    some_key: "value"

# ──────────────────────────────────────────────────────────
# Session Management
# ──────────────────────────────────────────────────────────
session:
  max_sessions: 10
  timeout_minutes: 30
  persist_dir: "~/.libreclaw/sessions"
  # routing_mode: "sender_room"  # or "room" for shared per-room sessions

# ──────────────────────────────────────────────────────────
# Hooks
# ──────────────────────────────────────────────────────────
# hooks:
#   enabled: true
#   session_start:
#     - "agent_memories bootstrap --format markdown"
#   pre_prompt:
#     - "echo 'Current time:' $(date -u +%Y-%m-%dT%H:%M:%SZ)"

# ──────────────────────────────────────────────────────────
# Cron Jobs
# ──────────────────────────────────────────────────────────
cron:
  - name: "vimban-check"
    interval_seconds: 1800
    payload_kind: "ai_prompt"
    prompt: "Check vimban for any assigned tickets in ready status"
    enabled: true
  - name: "health-ping"
    interval_seconds: 3600
    payload_kind: "shell_command"
    command: "echo healthy"
    enabled: true
```

---

## Section: `agent`

Defines the agent's identity and workspace.

| Key | Type | Required | Default | Description |
|-----|------|----------|---------|-------------|
| `name` | string | yes | — | Display name for the agent. Used in logging. |
| `workspace` | string | yes | — | Path to the agent's workspace directory. Tilde-expanded. Identity files are loaded relative to this path. |
| `identity_files` | list of strings | yes | — | Filenames (relative to `workspace`) that are concatenated into the AI system prompt. Each file gets a `# filename.md` section header. |

### How Identity Files Work

LibreClaw reads each file listed in `identity_files` from the
`workspace` directory and concatenates them in order into a single
system prompt. This prompt is passed to `claude -p` for every new
session.

Example workspace layout:

```
~/Documents/mybot/
├── SOUL.md         # Core personality and purpose
├── IDENTITY.md     # Name, background, constraints
├── TOOLS.md        # Available tools and how to use them
└── USER.md         # Information about the user
```

Missing files produce an `LC_ERROR_AGENT_IDENTITY` error and are logged
but do not prevent startup (remaining files are still loaded).

---

## Section: `ai`

Configures the AI backend.

| Key | Type | Required | Default | Description |
|-----|------|----------|---------|-------------|
| `model` | string | yes | — | Model identifier passed to `claude -p --model`. Common values: `"opus"`, `"sonnet"`, `"haiku"`. |

The model string is passed directly to ai-glib's `AiClaudeCodeClient`,
which maps it to the appropriate `--model` flag for the `claude` CLI.

---

## Section: `channels`

Defines messaging backends. Each channel has its own sub-section.
Currently supported: `matrix` and `local`.

### `channels.matrix`

Connects to a Matrix homeserver via the Client-Server API (libsoup3
HTTP).

| Key | Type | Required | Default | Description |
|-----|------|----------|---------|-------------|
| `enabled` | boolean | no | `false` | Enable or disable the Matrix channel. |
| `homeserver` | string | yes (if enabled) | — | Full URL of the Matrix homeserver (e.g., `https://matrix.example.com`). |
| `user_id` | string | yes (if enabled) | — | Fully qualified Matrix user ID for the bot (e.g., `@bot:example.com`). |
| `access_token_file` | string | yes (if enabled) | — | Path to a file containing the Matrix access token. Tilde-expanded. |
| `rooms` | list of strings | no | — | List of Matrix room IDs to monitor (e.g., `!abc123:example.com`). If omitted, the bot monitors all joined rooms. |
| `require_mention` | boolean | no | `false` | When `true`, only process messages that mention the bot's user ID. |
| `allowed_without_mention` | list of strings | no | — | Room IDs that bypass `require_mention`. Useful for DM rooms where you always want the bot to respond. |

#### Access Token File Format

The `access_token_file` should be a plain text file containing just the
Matrix access token, or a JSON file with an `access_token` field. The
bot reads this at startup.

Example (plain text):

```
syt_your_access_token_here
```

Keep this file permission-restricted (`chmod 600`).

#### How `/sync` Works

LcMatrixChannel uses the Matrix `/sync` endpoint with long-polling. On
first connect, it performs an initial sync (backfill is skipped) to
establish a `since` token, then long-polls for incremental updates.
Only `m.room.message` events are processed. Connection failures trigger
exponential-backoff reconnection.

### `channels.local`

Provides a stdin/stdout interactive CLI channel.

| Key | Type | Required | Default | Description |
|-----|------|----------|---------|-------------|
| `enabled` | boolean | no | `false` | Enable or disable the local CLI channel. |

When enabled, LibreClaw presents a `> ` prompt on stdout and reads
lines from stdin. Each line is treated as an inbound message. The
channel ID is `"local"` and the display name is `"Local CLI"`.

---

## Section: `session`

Controls AI session lifecycle and persistence.

| Key | Type | Required | Default | Description |
|-----|------|----------|---------|-------------|
| `max_sessions` | integer | no | `10` | Maximum number of concurrent AI sessions. New messages for a new session key are rejected with `LC_ERROR_SESSION_LIMIT` when the limit is reached. |
| `timeout_minutes` | integer | no | `30` | Inactivity timeout in minutes. Sessions with no activity for this long are reaped (closed and removed). The reaper runs every 60 seconds. |
| `persist_dir` | string | no | — | Directory where `sessions.yaml` is stored for session persistence across restarts. Tilde-expanded. If omitted, sessions are not persisted. |
| `routing_mode` | string | no | `"sender_room"` | Controls how messages are mapped to AI sessions. `"sender_room"` creates one session per sender per room. `"room"` creates one shared session per room (all senders share it). DMs always fall back to per-sender regardless of mode. Unknown values warn and default to `"sender_room"`. |

### Session Persistence

When `persist_dir` is set, LibreClaw saves the session map to
`sessions.yaml` after every successful AI response. On startup, it
loads this file and recreates sessions with their stored AI session IDs,
enabling `claude -p --resume` to continue conversations.

The file format:

```yaml
sessions:
  "matrix:!room:@user": "session-uuid-here"
  "local:dm:local-user": "another-uuid"
  "cron::heartbeat": "cron-session-uuid"
```

### Session Keys

Sessions are identified by a composite key whose format depends on
the `routing_mode`:

**`sender_room`** (default):

```
channel:room:sender[:thread]
```

**`room`**:

```
channel:room[:thread]
```

Key components:

- **channel**: The channel ID (e.g., `"matrix"`, `"local"`)
- **room**: The room ID, or `"dm"` if no room (direct messages)
- **sender**: The sender's user ID (omitted in `room` mode for room
  messages, always present for DMs)
- **thread**: Optional thread ID (if the message is in a thread)

DMs (no room_id) always include the sender regardless of routing mode.
Cron-originated sessions use the format `"cron::job_name"`.

---

## Section: `plugins`

Controls the plugin system. See [Plugin Development](plugins.md) for
how to write plugins.

| Key | Type | Required | Default | Description |
|-----|------|----------|---------|-------------|
| `enabled` | boolean | no | `true` (if section exists) | Master switch for the plugin system. Set to `false` to disable all plugins. |
| `dirs` | list of strings | no | — | Additional directories to scan for plugin `.so` files. Tilde-expanded. |

### Per-Plugin Configuration

Any key under `plugins` that is not `enabled` or `dirs` is treated as
a plugin ID section. Plugins access their config via:

- `lc_config_get_plugin_string(config, "plugin_id", "key")`
- `lc_config_get_plugin_boolean(config, "plugin_id", "key", default)`

Example:

```yaml
plugins:
  enabled: true
  dirs:
    - "~/.config/libreclaw/plugins"
  my_plugin:
    api_key: "secret123"
    verbose: true
```

The plugin with ID `"my_plugin"` can then read `api_key` and `verbose`
from its `configure()` vfunc.

### Plugin Search Order

The plugin manager scans directories in this order (first match wins
for duplicate filenames):

1. `$LC_PLUGIN_PATH` environment variable (colon-separated)
2. Directories listed in `plugins.dirs`
3. `~/.config/libreclaw/plugins/`
4. `LC_PLUGIN_DIR` (compile-time, default: `/usr/local/lib/libreclaw/plugins`)
5. `<exe_dir>/plugins/` (relative to the libreclaw binary)

Missing directories are silently skipped.

---

## Section: `hooks`

Lifecycle hooks execute shell commands at key points in the message
pipeline. See [Hooks](hooks.md) for full documentation.

| Key | Type | Required | Default | Description |
|-----|------|----------|---------|-------------|
| `enabled` | boolean | yes | — | Master switch. Must be `true` for any hooks to fire. |
| `session_start` | list of strings | no | — | Commands run when a new AI session starts. stdout appended to system prompt. |
| `pre_receive` | list of strings | no | — | Commands run when a message arrives, before plugin filters. stdout prepended to message body. |
| `post_receive` | list of strings | no | — | Commands run after plugin filters, before routing. stdout prepended to message body. |
| `pre_prompt` | list of strings | no | — | Commands run before the AI chat call. stdout prepended to user message. |
| `post_prompt` | list of strings | no | — | Commands run after AI response. stdout appended to response. |

All hook commands receive `LC_HOOK_*` environment variables with message
context. See [Hooks - Environment Variables](hooks.md#environment-variables).

---

## Section: `cron`

A list of scheduled jobs that fire at fixed intervals. Each job is
either a shell command or an AI prompt.

| Key | Type | Required | Default | Description |
|-----|------|----------|---------|-------------|
| `name` | string | yes | — | Unique name for the job. Must be unique across all cron entries. Used as the session key suffix for AI prompt jobs (`cron::name`). |
| `interval_seconds` | integer | yes | — | How often the job fires, in seconds. Must be greater than 0. |
| `payload_kind` | string | no | `"shell_command"` | Type of payload: `"shell_command"` or `"ai_prompt"`. Unknown values produce a warning and default to `"shell_command"`. |
| `command` | string | conditional | — | Shell command to execute. Required when `payload_kind` is `"shell_command"`. Executed via `/bin/sh -c`. |
| `prompt` | string | conditional | — | AI prompt to send. Required when `payload_kind` is `"ai_prompt"`. Routed through a dedicated session keyed as `cron::name`. |
| `enabled` | boolean | no | `true` | Enable or disable this job. |
| `output` | mapping | no | — | Optional output routing. If set, job results are sent to the specified channel. |
| `output.channel` | string | no | — | Channel ID to send results to (e.g., `"matrix"`, `"local"`). Required for output to work. |
| `output.room` | string | no | — | Target room ID within the channel. Optional. |
| `output.thread` | string | no | — | Target thread ID within the room. Optional. |

Jobs with missing required fields, invalid `interval_seconds`, or
duplicate names are skipped with a warning.

### Cron Job Examples

**Shell command** -- run a health check every hour:

```yaml
cron:
  - name: "health-check"
    interval_seconds: 3600
    payload_kind: "shell_command"
    command: "curl -s https://example.com/health | logger -t libreclaw"
    enabled: true
```

**AI prompt** -- have the agent check something every 30 minutes:

```yaml
cron:
  - name: "ticket-check"
    interval_seconds: 1800
    payload_kind: "ai_prompt"
    prompt: "Check for any new tickets assigned to me"
    enabled: true
```

**AI prompt with output** -- send results to a Matrix room:

```yaml
cron:
  - name: "daily-report"
    interval_seconds: 86400
    payload_kind: "ai_prompt"
    prompt: "Generate a daily summary of activity"
    enabled: true
    output:
      channel: "matrix"
      room: "!reports:example.com"
```

AI prompt jobs get their own persistent session (keyed as
`cron::job_name`), so the AI maintains context across invocations.

---

## Environment Variables

| Variable | Description |
|----------|-------------|
| `LC_PLUGIN_PATH` | Colon-separated list of directories to scan for plugins. Highest priority in the plugin search order. |

---

## CLI Options

| Flag | Long | Argument | Description |
|------|------|----------|-------------|
| `-c` | `--config` | `FILE` | Path to the configuration YAML file. |
| `-V` | `--version` | — | Print version and exit. |
| `-h` | `--help` | — | Print help text and exit. |
| — | `--generate-config` | — | Print a starter config YAML to stdout and exit. |
| — | `--generate-systemd-service` | — | Print a systemd user service unit to stdout and exit. |

---

## Minimal Configs

### Local-only (no Matrix)

```yaml
agent:
  name: "testbot"
  workspace: "~/Documents/testbot"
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
  timeout_minutes: 5
  persist_dir: "~/.libreclaw/sessions"
```

### Matrix-only (no local CLI)

```yaml
agent:
  name: "matrixbot"
  workspace: "~/Documents/matrixbot"
  identity_files:
    - SOUL.md
    - IDENTITY.md

ai:
  model: "opus"

channels:
  matrix:
    enabled: true
    homeserver: "https://matrix.example.com"
    user_id: "@matrixbot:example.com"
    access_token_file: "~/.libreclaw/matrix-token"
    rooms:
      - "!abc123:example.com"
    require_mention: true
    allowed_without_mention:
      - "!dm-room:example.com"
  local:
    enabled: false

session:
  max_sessions: 10
  timeout_minutes: 30
  persist_dir: "~/.libreclaw/sessions"
```

### Full-featured (both channels, plugins, cron)

See the [Complete Example](#complete-example) at the top of this page.
