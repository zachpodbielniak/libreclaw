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
  # skills_dir: "skills/"

# ──────────────────────────────────────────────────────────
# AI Provider
# ──────────────────────────────────────────────────────────
ai:
  model:
    - "opus"
    - "sonnet"    # fallback if opus is rate-limited or unavailable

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
      - room_id: "!abc123:matrix.example.com"
      - room_id: "!def456:matrix.example.com"
        model: "sonnet"            # optional: override global model for this room
        routing_profile: "eco"     # optional: override routing profile for this room
    require_mention: true
    reply_context_limit: 500       # max chars of quoted message in replies (0 = unlimited)
    allowed_without_mention:
      - "!dm-room:matrix.example.com"
    # track_messages: true
  local:
    enabled: true
    # track_messages: true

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
  # command_allowed_users:
  #   - "@admin:matrix.example.com"

# ──────────────────────────────────────────────────────────
# Smart Routing
# ──────────────────────────────────────────────────────────
# routing:
#   enabled: true
#   default_profile: "auto"
#   debug_output: false
#   profiles:
#     eco:
#       simple: "haiku"
#       moderate: "haiku"
#       complex: "sonnet"
#       reasoning: "sonnet"
#     auto:
#       simple: "haiku"
#       moderate: "sonnet"
#       complex: "opus"
#       reasoning: "opus"
#     premium:
#       simple: "sonnet"
#       moderate: "opus"
#       complex: "opus"
#       reasoning: "opus"

# ──────────────────────────────────────────────────────────
# Messages (in-flight tracking)
# ──────────────────────────────────────────────────────────
# messages:
#   command_allowed_users:
#     - "@admin:matrix.example.com"

# ──────────────────────────────────────────────────────────
# Commands
# ──────────────────────────────────────────────────────────
# commands:
#   - name: "healthcheck"
#     description: "Check service health"
#     payload_kind: "shell_command"
#     command: "systemctl --user is-active libreclaw.service"
#     channels:
#       - "!dmroom:matrix.example.com"

# allow_bang_passthrough:
#   - "!roomid:matrix.example.com"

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
# Heartbeat
# ──────────────────────────────────────────────────────────
# heartbeat:
#   enabled: true
#   interval_seconds: 1800
#   file: "HEARTBEAT.md"
#   output:
#     channel: "matrix"
#     room: "!ops-room:example.com"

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
| `skills_dir` | string | no | — | Path to the directory containing `.md` skill files. Tilde-expanded. When set, skills are loaded at startup and hot-reloaded on file changes. |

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

Configures the AI backend. LibreClaw supports three CLI-based
providers:

- **Claude Code** (`provider: "claude-code"`) — `claude -p` (non-
  interactive), billed against the Agent SDK credit pool.
- **Claude Code (tmux)** (`provider: "claude-code-tmux"`) — drives
  the same `claude` binary in its interactive TUI inside an
  ephemeral tmux session. Billed against the user's normal Claude
  subscription, *not* the Agent SDK pool. Requires `tmux` on `$PATH`.
- **OpenCode** (`provider: "opencode"`) — `opencode run`.

The provider is configured either via the legacy flat keys or the
newer `ai.providers` list.

### Legacy Flat Keys

The simplest configuration uses flat keys under `ai`:

| Key | Type | Required | Default | Description |
|-----|------|----------|---------|-------------|
| `model` | string or list | yes | — | Model identifier(s). Can be a single string (e.g., `"opus"`) or a YAML sequence for fallback chain. |
| `provider` | string | no | `"claude-code"` | Backend type: `"claude-code"`, `"claude-code-tmux"`, or `"opencode"`. |
| `base_url` | string | no | — | Optional base URL override (useful for API proxies). |

When `provider` is omitted or `"claude-code"`, the model string is
passed to `claude -p --model`. When set to `"opencode"`, the model
string is passed to `opencode run --model`.

```yaml
ai:
  model: "opus"
```

### Named Providers (`ai.providers`)

For multi-provider setups, use `ai.providers` — a list of named
provider configurations. Each entry can use a different CLI backend
and model. The first entry (or the one named in `ai.default`) becomes
the default provider.

| Key | Type | Required | Default | Description |
|-----|------|----------|---------|-------------|
| `providers` | list of objects | no | — | Named provider configurations. Overrides flat `model`/`provider` keys if present. |
| `default` | string | no | *(first entry)* | Name of the default provider from the list. |

Each entry in `providers`:

| Field | Type | Required | Default | Description |
|-------|------|----------|---------|-------------|
| `name` | string | yes | — | User-defined alias (e.g., `"opus"`, `"gpt4"`, `"gemini"`). Used in `model` overrides and `!swap_model`. |
| `provider` | string | no | `"claude-code"` | Backend type: `"claude-code"`, `"claude-code-tmux"`, or `"opencode"`. |
| `model` | string | no | — | Model identifier passed to the CLI. |
| `api_key_env` | string | no | — | Environment variable holding the API key. When omitted, the provider's built-in lookup is used. |
| `base_url` | string | no | — | Base URL override for the provider endpoint. |

```yaml
ai:
  default: "opus"
  providers:
    - name: "opus"
      provider: "claude-code"
      model: "opus"
    - name: "sonnet"
      provider: "claude-code"
      model: "sonnet"
    - name: "gpt4"
      provider: "opencode"
      model: "openai/gpt-4o"
    - name: "gemini"
      provider: "opencode"
      model: "google/gemini-2.5-pro-preview-05-06"
```

With this configuration, rooms or cron jobs can reference providers
by name in their `model` field (e.g., `model: "gpt4"`), and users
can switch at runtime with `!swap_model gpt4`.

### Available Models

#### Claude Code (`provider: "claude-code"`)

Model strings are passed to `claude -p --model`. Common values:

| Model String | Description |
|-------------|-------------|
| `"opus"` | Claude Opus (most capable) |
| `"sonnet"` | Claude Sonnet (balanced) |
| `"haiku"` | Claude Haiku (fastest, cheapest) |

#### Claude Code via tmux (`provider: "claude-code-tmux"`)

Same model aliases as `claude-code` (`"opus"`, `"sonnet"`, `"haiku"`).
The difference is purely in how `claude` is spawned and how the
session is billed:

- Spawns `claude` in its native interactive TUI inside an ephemeral
  `tmux new-session` and drives it via `tmux send-keys`.
- Reads responses by tailing the per-session JSONL transcript under
  `~/.claude/projects/<encoded-cwd>/<session-uuid>.jsonl` and waiting
  for a terminal assistant entry to flush.
- Counts against the user's normal Claude subscription budget —
  **not** the Agent SDK credit pool that `claude -p` uses. Useful
  for automated workloads that should consume an existing
  subscription rather than top up Agent SDK credits.

Requires `tmux` on `$PATH`. The `claude` binary still needs to be
installed and logged in (same as `claude-code`).

See `ai.debug.debug_preserve_tmux` for the post-mortem debug knob.

#### OpenCode (`provider: "opencode"`)

Model strings are passed to `opencode run --model` in
`provider/model-id` format:

**Anthropic:**

| Model String | Description |
|-------------|-------------|
| `"anthropic/claude-sonnet-4-20250514"` | Claude Sonnet 4 |
| `"anthropic/claude-opus-4-20250514"` | Claude Opus 4 |
| `"anthropic/claude-opus-4-5-20251101"` | Claude Opus 4.5 |
| `"anthropic/claude-3-5-haiku-20241022"` | Claude 3.5 Haiku |

**OpenAI:**

| Model String | Description |
|-------------|-------------|
| `"openai/gpt-4o"` | GPT-4o |
| `"openai/gpt-4o-mini"` | GPT-4o Mini |
| `"openai/o3"` | o3 |
| `"openai/o3-mini"` | o3 Mini |

**Google:**

| Model String | Description |
|-------------|-------------|
| `"google/gemini-2.0-flash"` | Gemini 2.0 Flash |
| `"google/gemini-2.5-pro-preview-05-06"` | Gemini 2.5 Pro |

OpenCode requires the `opencode` CLI to be installed and configured
with API keys for the desired providers. Set `OPENCODE_PATH` to
override the executable location.

### Model Fallback Chain

When using legacy flat keys, `model` can be a YAML sequence. The first
entry is the primary model. If it fails with a retryable error (rate
limit, server error, service unavailable, network error, or timeout),
subsequent models are tried in order. Non-retryable errors (invalid
API key, CLI not found, etc.) are not retried.

After a successful fallback, the primary model is restored for the next
message so the preferred model is always tried first.

```yaml
ai:
  model:
    - "opus"
    - "sonnet"
    - "haiku"
```

For backward compatibility, `lc_config_get_ai_model()` returns the
first model in the chain (or the scalar string if not a list).

### Debug Options (`ai.debug`)

Provider-specific debug knobs. Most users should leave this section
out entirely.

| Key | Type | Required | Default | Description |
|-----|------|----------|---------|-------------|
| `debug_preserve_tmux` | bool | no | `false` | When `true`, the `claude-code-tmux` provider leaves its tmux session and per-turn artifacts in place after each turn. Attach with `tmux attach -t claudetmux-<session-uuid>`. Only applies to `claude-code-tmux`; ignored for other providers. Off in production — artifacts and orphan sessions accumulate otherwise. |

```yaml
ai:
  debug:
    debug_preserve_tmux: true
```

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
| `rooms` | list of objects | no | — | List of rooms to monitor. Each entry is an object with `room_id` (required) and `model` (optional). If omitted, the bot monitors all joined rooms. See [Per-Room Configuration](#per-room-configuration) below. |
| `require_mention` | boolean | no | `false` | When `true`, only process messages that mention the bot's user ID. |
| `allowed_without_mention` | list of strings | no | — | Room IDs that bypass `require_mention`. Useful for DM rooms where you always want the bot to respond. |
| `reply_context_limit` | integer | no | `500` | Maximum number of characters to include from the original message body when constructing reply context. When a user replies to a message, the original body is truncated to this length before being prepended as context for the AI. Set to `0` to disable truncation (include the full original body). |
| `track_messages` | boolean | no | `false` | Enable in-flight message tracking for this channel. See [Messages](#section-messages). |
| `progress_enabled` | boolean | no | `true` | Send periodic "still working" messages while the AI processes long requests. Defaults to `true` for matrix, `false` for email. Per-room overrides available in `rooms[]`. See [Progress Messages](channels.md#progress-messages). |
| `progress_interval` | integer | no | `300` | Seconds between progress messages. Per-room overrides available. |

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

#### Per-Room Configuration

Each entry in `rooms` is an object with the following fields:

| Field | Type | Required | Description |
|-------|------|----------|-------------|
| `room_id` | string | yes | Matrix room ID to monitor (e.g., `!abc123:example.com`). |
| `model` | string | no | AI model to use for sessions in this room. Overrides the global `ai.model`. Useful for running cheaper models in low-priority rooms. |
| `routing_profile` | string | no | Routing profile override for this room. One of `"off"`, `"eco"`, `"auto"`, `"premium"`, `"free"`. Overrides the global `routing.default_profile`. See [Routing](#section-routing). |
| `progress_enabled` | boolean | no | Inherits from channel | Override whether "still working" progress messages are sent for this room. |
| `progress_interval` | integer | no | Inherits from channel | Override the interval (seconds) between progress messages for this room. |

```yaml
channels:
  matrix:
    rooms:
      - room_id: "!main-chat:example.com"         # uses global ai.model
      - room_id: "!ops-room:example.com"
        model: "sonnet"                            # overrides to sonnet
      - room_id: "!low-priority:example.com"
        model: "haiku"                             # cheapest model
      - room_id: "!smart-room:example.com"
        routing_profile: "eco"                     # use eco routing in this room
      - room_id: "!quiet-room:example.com"
        progress_enabled: false                    # no "still working" messages
      - room_id: "!fast-room:example.com"
        progress_interval: 60                      # progress every 60 s
```

The model override applies to every message in that room. If a user runs
`!swap_model` to change the session model, it will be reset to the
room's configured model on the next message. Rooms without a `model:`
field use the global `ai.model` as normal.

When `routing_profile` is set, smart routing overrides the static
`model` for that room -- each message is scored and routed to the
appropriate provider based on the profile's tier mapping. See
[Routing](#section-routing) for details.

### `channels.bridge` (Since 0.21.0)

Bridge channels are created dynamically when a remote tool host (cmacs
in "libreclaw-remote" mode, or any other client that speaks the v1
bridge wire protocol) connects to `/api/v1/bridge`.  Each accepted
connection registers as a channel with id
`bridge:<key-name>:<seq>`.  See [Bridge Subsystem](bridge.md) for the
full protocol and `bridge:` config block.

This sub-section controls per-channel defaults that apply to **every**
accepted bridge — there is no per-bridge or per-room override here
because remote tool hosts pick their own room ids on the wire.

| Key | Type | Required | Default | Description |
|-----|------|----------|---------|-------------|
| `model` | string | no | _(unset)_ | Pin a specific AI model for every bridge channel.  When set, smart routing is **suppressed** for those turns — the configured model is used as a hard default.  A per-message `$OVERRIDE(model=<x>)` directive still wins and likewise skips routing.  Useful when bridge traffic (e.g. an editor's agent session) should land on a different tier than chat traffic.  Accepts a provider name from `providers:` or a bare model id. |

```yaml
channels:
  bridge:
    model: "opus"                  # every bridge message uses opus

  # or a named provider variant from the providers: block:
  bridge:
    model: "claude-opus-tmux"
```

Resolution order for bridge channels (highest priority last):

1. `ai.model` / `ai.provider` global default
2. `channels.bridge.model` (this section) — suppresses routing
3. `routing.*` smart routing — only consulted if step 2 is unset
4. `$OVERRIDE(model=<x>)` in the message body — always wins

### `channels.local`

Provides a stdin/stdout interactive CLI channel.

| Key | Type | Required | Default | Description |
|-----|------|----------|---------|-------------|
| `enabled` | boolean | no | `false` | Enable or disable the local CLI channel. |
| `track_messages` | boolean | no | `false` | Enable in-flight message tracking. See [Messages](#section-messages). |

When enabled, LibreClaw presents a `> ` prompt on stdout and reads
lines from stdin. Each line is treated as an inbound message. The
channel ID is `"local"` and the display name is `"Local CLI"`.

### `channels.email`

Provides IMAP/SMTP email integration for receiving and sending emails.
See [Channel Setup](channels.md#email-channel) for full documentation.

| Key | Type | Required | Default | Description |
|-----|------|----------|---------|-------------|
| `enabled` | boolean | no | `false` | Enable or disable the email channel. |
| `imap_host` | string | yes (if enabled) | — | IMAP server hostname. |
| `imap_port` | integer | no | `993` | IMAP server port. |
| `imap_credentials_file` | string | yes (if enabled) | — | Path to JSON credentials file. |
| `folders` | list of strings | no | `["INBOX"]` | IMAP folders to monitor. |
| `poll_interval_seconds` | integer | no | `30` | Polling interval in seconds. |
| `smtp_host` | string | yes (if enabled) | — | SMTP server hostname. |
| `smtp_port` | integer | no | `587` | SMTP server port. |
| `smtp_credentials_file` | string | yes (if enabled) | — | Path to JSON credentials file. |
| `from_address` | string | yes (if enabled) | — | Email address to send from. |
| `reply_mode` | string | no | `reply-to-sender` | Response routing: `off`, `reply-to-sender`, `fixed-address`. |
| `output_address` | string | no | — | Fixed output address for `fixed-address` mode. |
| `allowed_senders` | list of strings | **yes** | — | Allowed sender patterns (domains or addresses). |
| `attachment_dir` | string | no | `attachments` | Directory for saved attachments. |
| `max_email_size` | integer | no | `10485760` | Maximum email size in bytes. |
| `html_handling` | string | no | `raw-text` | HTML handling: `raw-text`, `raw-html`, `convert`. |
| `html_converter_command` | string | no | — | Command for HTML conversion (e.g., `w3m -T text/html`). |
| `thread_replies` | boolean | no | `false` | Prepend "Re:" to subject, quote original email body below AI response, and add `In-Reply-To`/`References` headers for mail client threading. |
| `progress_enabled` | boolean | no | `false` | Send periodic "still working" messages. Defaults to `false` for email (progress spam in a mailbox is annoying). |
| `progress_interval` | integer | no | `300` | Seconds between progress messages if enabled. |

---

## Section: `session`

Controls AI session lifecycle and persistence.

| Key | Type | Required | Default | Description |
|-----|------|----------|---------|-------------|
| `max_sessions` | integer | no | `10` | Maximum number of concurrent AI sessions. New messages for a new session key are rejected with `LC_ERROR_SESSION_LIMIT` when the limit is reached. |
| `timeout_minutes` | integer | no | `30` | Inactivity timeout in minutes. Sessions with no activity for this long are reaped (closed and removed). The reaper runs every 60 seconds. Set to `-1` to disable expiration (sessions never timeout). |
| `persist_dir` | string | no | — | Directory where `sessions.yaml` is stored for session persistence across restarts. Tilde-expanded. If omitted, sessions are not persisted. |
| `routing_mode` | string | no | `"sender_room"` | Controls how messages are mapped to AI sessions. `"sender_room"` creates one session per sender per room. `"room"` creates one shared session per room (all senders share it). DMs always fall back to per-sender regardless of mode. Unknown values warn and default to `"sender_room"`. |
| `command_allowed_users` | list of strings | no | — | Matrix user IDs allowed to run session management commands (`!list_sessions`, `!close_session`, `!switch_session`, `!rm_session`). If omitted, these commands are hidden and unavailable to all users. |

### Session Persistence

When `persist_dir` is set, LibreClaw opens a SQLite database
(`libreclaw.db`) in the persist directory for storing sessions,
messages, and audit log entries. If the database does not exist but
`sessions.yaml` or `messages.yaml` files do, they are automatically
migrated to SQLite on first run (the YAML files are left as backups).

The database uses WAL mode for concurrent read/write access and
stores sessions, messages, and audit entries in indexed tables.

For backward compatibility, the YAML format is still supported as a
fallback when no database is available.

YAML file format (enriched with conversation metadata):

```yaml
sessions:
  "matrix:!room:@user":
    ai_session_id: "session-uuid-here"
    sender: "@user:example.com"
    channel: "matrix"
    room: "!room:example.com"
    prompt_preview: "Can you help me with..."
    created_at: 1740000000
  "cron::heartbeat":
    ai_session_id: "cron-session-uuid"

session_archive:
  - key: "matrix:!room:@user"
    ai_session_id: "old-session-uuid"
    prompt_preview: "Previous conversation about..."
    created_at: 1739000000
    closed_at: 1740000000
```

The old format (plain scalar `session_key: "uuid"`) is still supported
for backward compatibility and is transparently upgraded on next save.

### Session Archive

Closed sessions are preserved in the archive section of `sessions.yaml`.
Archived sessions can be switched back to via `!switch_session`, which
swaps the active AI session ID with the archived one. The session
management commands (`!list_sessions`, `!close_session`,
`!switch_session`, `!rm_session`) are gated by `command_allowed_users`.

Use `libreclaw --sessions` to inspect session state from the CLI without
starting the application.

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

## Section: `routing`

Configures per-message smart routing. When enabled, each inbound message
is scored across 14 weighted dimensions (code complexity, reasoning,
creativity, technical depth, etc.) and classified into a tier. The tier
is then mapped to a provider from the `ai.providers` list based on the
active routing profile.

This runs entirely in-process (< 1 ms, no external API calls) and
allows automatic cost optimization -- simple messages go to cheaper
models, complex ones go to more capable models.

**Requires `ai.providers`**: Smart routing references providers by name
(e.g., `"haiku"`, `"sonnet"`, `"opus"`). These must be defined in
`ai.providers`. See [Named Providers](#named-providers-aiproviders).

| Key | Type | Required | Default | Description |
|-----|------|----------|---------|-------------|
| `enabled` | boolean | no | `false` | Master switch for smart routing. When `false`, all messages use the default provider. |
| `default_profile` | string | no | `"off"` | Default routing profile. One of: `"off"`, `"eco"`, `"auto"`, `"premium"`, `"free"`. Can be overridden per room via `routing_profile` in the room config. |
| `debug_output` | boolean | no | `false` | When `true`, a debug footer is appended to every AI response showing the scoring details, tier classification, and selected provider. Useful for tuning. |
| `profiles` | mapping | no | — | Named profile definitions. Each key is a profile name (`eco`, `auto`, `premium`, `free`) mapping tiers to provider names. |
| `scorer` | mapping | no | — | Optional overrides for the prompt scorer's configuration. |

### Routing Profiles

A routing profile maps each complexity tier to a provider name. The
profile determines how aggressively the router optimizes for cost vs.
quality.

| Profile | Strategy | Description |
|---------|----------|-------------|
| `off` | No routing | Messages use the default provider. Same as disabling routing for this room. |
| `eco` | Maximum savings | Routes most messages to the cheapest model. Only complex/reasoning prompts get upgraded. |
| `auto` | Balanced | Simple messages go cheap, complex ones go premium. Good default. |
| `premium` | Maximum quality | All messages go to high-capability models. Simple messages still get a slightly cheaper model. |
| `free` | Free models only | Routes all tiers to free/cheapest-tier models. |

Each profile is defined as a mapping of tiers to provider names:

```yaml
routing:
  profiles:
    eco:
      simple: "haiku"        # greetings, lookups, trivial questions
      moderate: "haiku"       # moderate code, summaries
      complex: "sonnet"       # architecture, debugging, multi-file
      reasoning: "sonnet"     # proofs, formal logic, chain-of-thought
    auto:
      simple: "haiku"
      moderate: "sonnet"
      complex: "opus"
      reasoning: "opus"
    premium:
      simple: "sonnet"
      moderate: "opus"
      complex: "opus"
      reasoning: "opus"
```

Provider names must match entries in `ai.providers`. If a provider name
is not found, the default provider is used as a fallback.

### Complexity Tiers

The prompt scorer classifies messages into four tiers:

| Tier | Examples |
|------|----------|
| **SIMPLE** | "hello", "what time is it?", "thanks" |
| **MEDIUM** | "write a function that sorts a list", "summarize this article" |
| **COMPLEX** | "debug this segfault", "design a database schema for...", multi-file refactoring |
| **REASONING** | "prove that P = NP", formal logic, chain-of-thought analysis |

The scorer evaluates 14 dimensions including code complexity, reasoning
depth, technical vocabulary, creative requirements, constraint count,
and more. The aggregate score is mapped to a tier using
sigmoid-calibrated confidence boundaries.

### Scorer Configuration

Optional overrides for the scorer's internal parameters:

```yaml
routing:
  scorer:
    tier_boundaries:
      simple_medium: 0.0       # score threshold between SIMPLE and MEDIUM
      medium_complex: 0.3      # score threshold between MEDIUM and COMPLEX
      complex_reasoning: 0.5   # score threshold between COMPLEX and REASONING
    confidence_threshold: 0.6  # minimum confidence to trust tier assignment
    confidence_steepness: 8.0  # sigmoid steepness (higher = sharper transitions)
    max_tokens_force_complex: 2000  # prompts longer than this are forced COMPLEX
```

Most users should not need to change these. The defaults are tuned for
general-purpose AI assistant workloads.

### Interaction with Per-Room Model Override

When both `model` and `routing_profile` are set on a room, smart
routing takes priority. The `model` field is effectively ignored when
routing is active for that room. To use a static model override without
routing, either omit `routing_profile` or set it to `"off"`.

### Debug Output

When `debug_output` is `true`, every AI response includes a footer like:

```
───
routing: tier=MEDIUM score=0.24 confidence=0.85 profile=auto → sonnet
signals: [code, technical]
```

This is useful for verifying that the scorer is classifying prompts
correctly and that the tier-to-provider mapping makes sense. Disable
in production.

### Example: Full Routing Configuration

```yaml
ai:
  default: "opus"
  providers:
    - name: "haiku"
      provider: "claude-code"
      model: "haiku"
    - name: "sonnet"
      provider: "claude-code"
      model: "sonnet"
    - name: "opus"
      provider: "claude-code"
      model: "opus"

routing:
  enabled: true
  default_profile: "auto"
  debug_output: false
  profiles:
    eco:
      simple: "haiku"
      moderate: "haiku"
      complex: "sonnet"
      reasoning: "sonnet"
    auto:
      simple: "haiku"
      moderate: "sonnet"
      complex: "opus"
      reasoning: "opus"
    premium:
      simple: "sonnet"
      moderate: "opus"
      complex: "opus"
      reasoning: "opus"

channels:
  matrix:
    rooms:
      - room_id: "!general:example.com"               # uses default_profile (auto)
      - room_id: "!ops-room:example.com"
        routing_profile: "eco"                         # save costs in ops room
      - room_id: "!important:example.com"
        routing_profile: "premium"                     # max quality here
      - room_id: "!legacy:example.com"
        routing_profile: "off"                         # no routing, use default model
        model: "sonnet"
```

---

## Section: `messages`

Controls in-flight message tracking. When a channel has `track_messages:
true`, each message is tracked from "received" through "AI response
delivered". If LibreClaw restarts while messages are in-flight, it
resumes each Claude session and routes the response back to the original
channel/room.

| Key | Type | Required | Default | Description |
|-----|------|----------|---------|-------------|
| `command_allowed_users` | list of strings | no | — | User IDs allowed to run message tracking commands (`!messages`, `!rm_message`). If omitted, these commands are hidden and unavailable. |

### How It Works

1. When a message arrives on a channel with `track_messages: true`, it
   is registered in the message tracker with a unique ID (e.g.,
   `msg-1-1740000000`).
2. The tracker persists to `messages.yaml` in the `persist_dir`.
3. When the AI response is delivered (or fails), the message is
   removed from the tracker.
4. On restart, any messages still in the tracker are resumed: LibreClaw
   sets the AI session ID, sends `"continue"` to the session, and
   routes the response back to the original channel/room.

### Tracked Message State

Messages are persisted to `messages.yaml`:

```yaml
messages:
  - id: "msg-1-1740000000"
    session_key: "matrix:!room:@alice"
    ai_session_id: "uuid-abc-123"
    channel: "matrix"
    room: "!room:example.com"
    sender: "@alice:example.com"
    body_preview: "Can you help me with..."
    received_at: 1740000000
```

Use `libreclaw --messages` to inspect in-flight messages from the CLI
without starting the application.

---

## Section: `commands`

Config-defined commands that are dispatched when an inbound message
matches `!<name>`. Commands short-circuit the AI pipeline -- the
response comes directly from the command output, not from the AI.

See [Commands](commands.md) for the full reference.

| Key | Type | Required | Default | Description |
|-----|------|----------|---------|-------------|
| `name` | string | yes | — | Trigger word (without `!`). |
| `description` | string | no | — | One-line description shown in `!help`. |
| `payload_kind` | string | yes | — | `"shell_command"` or `"ai_prompt"`. |
| `command` | string | conditional | — | Shell command (when `payload_kind` is `"shell_command"`). |
| `prompt` | string | conditional | — | AI prompt (when `payload_kind` is `"ai_prompt"`). |
| `channels` | list of strings | no | — | Room IDs where this command is available. Omit for everywhere. |

### `allow_bang_passthrough`

Top-level list of room IDs where unrecognized `!`-prefixed messages are
allowed through to the AI instead of being blocked. By default, messages
starting with `!` that don't match any command or plugin are silently
dropped.

```yaml
allow_bang_passthrough:
  - "!roomid:matrix.example.com"
```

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

## Section: `heartbeat`

A periodic "check-in" where the agent reads a file from its workspace
and acts on the instructions within it. Useful for leaving standing
orders that the agent reviews at regular intervals.

### Scheduling modes

Two scheduling modes are supported — specify exactly one per heartbeat:

| Mode | Key | Description |
|------|-----|-------------|
| **Interval** | `interval_seconds` | Fire every N seconds, starting when the heartbeat starts. |
| **Schedule** | `schedule` | Fire when the current wall-clock time matches a 5-field cron expression (`MIN HOUR DOM MON DOW`). Checked at the top of every minute. |

`interval_seconds` and `schedule` are mutually exclusive. If both are
present, `schedule` wins and a warning is logged.

### Cron expression syntax

A `schedule` value is a space-separated string of five fields:

```
MIN   HOUR   DOM   MON   DOW
0-59  0-23   1-31  1-12  0-6 (0=Sun, 6=Sat)
```

Each field supports:

| Syntax | Example | Meaning |
|--------|---------|---------|
| `*` | `*` | Any value |
| `N` | `30` | Exact value |
| `N-M` | `1-5` | Inclusive range |
| `*/N` | `*/15` | Every N steps across the full range |
| `N-M/S` | `0-30/5` | Every S steps within range N–M |
| `N,M,...` | `1,3,5` | Comma-separated list |

### Field reference

| Key | Type | Required | Default | Description |
|-----|------|----------|---------|-------------|
| `enabled` | boolean | yes | — | Master switch. Must be `true` for the heartbeat to fire. |
| `interval_seconds` | integer | conditional | `1800` | Interval mode: fire every N seconds (must be > 0). Default is 30 minutes. Mutually exclusive with `schedule`. |
| `schedule` | string | conditional | — | Schedule mode: 5-field cron expression (`"MIN HOUR DOM MON DOW"`). Mutually exclusive with `interval_seconds`. |
| `file` | string | no | `"HEARTBEAT.md"` | Filename to read, relative to `agent.workspace`. If the file does not exist at fire time, the heartbeat is silently skipped. |
| `prompt` | string | no | *(see below)* | Prompt template sent to the AI. The file contents are appended after this prompt. |
| `model` | string | no | — | AI model to use for the heartbeat session. Overrides the global `ai.model`. Useful for running the heartbeat on a cheaper model. |
| `suppress_heartbeat_ok` | boolean | no | `true` | When `true`, responses that begin with `HEARTBEAT_OK` are logged but not forwarded to the output channel. |
| `output` | mapping | no | — | Optional output routing. Same format as cron job output. |
| `output.channel` | string | no | — | Channel ID to send results to. |
| `output.room` | string | no | — | Target room within the channel. |
| `output.thread` | string | no | — | Target thread within the room. |

Default prompt:

> Review the HEARTBEAT.md file in your workspace. Follow any
> instructions strictly. Do not infer or repeat old tasks from prior
> conversations. If nothing needs attention, reply with only: HEARTBEAT_OK

### How It Works

1. On a fixed `interval_seconds` or when a cron `schedule` matches, the heartbeat fires.
2. LibreClaw reads `file` from the agent workspace.
3. If the file does not exist, the heartbeat is skipped with a debug log.
4. The file contents are appended to the `prompt` and sent through a
   dedicated AI session keyed as `"heartbeat::"`.
5. If the AI responds with `HEARTBEAT_OK`, the response is logged but
   **not** forwarded to the output channel (when `suppress_heartbeat_ok` is true).
6. Any other response is forwarded to the configured output channel
   (or just logged if no output is configured).

The heartbeat session is persistent -- it maintains conversation context
across invocations, just like cron AI sessions. If `persist_dir` is
configured, the heartbeat session is saved and resumed across restarts.

### Examples

#### Interval mode

**Every 30 minutes (default):**

```yaml
heartbeat:
  enabled: true
  interval_seconds: 1800
  file: "HEARTBEAT.md"
  output:
    channel: "matrix"
    room: "!ops-room:example.com"
```

#### Schedule mode

**Daily at 9am on weekdays** — `"0 9 * * 1-5"`:

```yaml
heartbeat:
  enabled: true
  schedule: "0 9 * * 1-5"
  file: "HEARTBEAT.md"
  output:
    channel: "matrix"
    room: "!ops-room:example.com"
```

**Every 15 minutes during business hours** — `"*/15 9-17 * * 1-5"`:

```yaml
heartbeat:
  enabled: true
  schedule: "*/15 9-17 * * 1-5"
  file: "HEARTBEAT.md"
  model: "haiku"
```

With a `HEARTBEAT.md` in the workspace:

```markdown
# Standing Orders

1. Check if there are any unread messages from Alice
2. Review the build pipeline status
3. If anything needs attention, summarize it
```

### HEARTBEAT_OK Suppression

When the AI determines nothing needs attention, it responds with
`HEARTBEAT_OK`. By default, this response is logged but **not** sent to the output
channel, preventing noise. Set `suppress_heartbeat_ok: false` to forward all responses
including `HEARTBEAT_OK`. Any response that does not begin with
`HEARTBEAT_OK` (after whitespace stripping) is always forwarded normally.

---

## Section: `cron`

A list of scheduled jobs. Each job fires either on a fixed interval
or on a calendar schedule (standard cron expression), and runs either
a shell command or an AI prompt.

### Scheduling modes

Two scheduling modes are supported — specify exactly one per job:

| Mode | Key | Description |
|------|-----|-------------|
| **Interval** | `interval_seconds` | Fire every N seconds, starting when the scheduler starts. |
| **Schedule** | `schedule` | Fire when the current wall-clock time matches a 5-field cron expression (`MIN HOUR DOM MON DOW`). Checked at the top of every minute. |

`interval_seconds` and `schedule` are mutually exclusive. If both are
present, `schedule` wins and a warning is logged.

### Cron expression syntax

A `schedule` value is a space-separated string of five fields:

```
MIN   HOUR   DOM   MON   DOW
0-59  0-23   1-31  1-12  0-6 (0=Sun, 6=Sat)
```

Each field supports:

| Syntax | Example | Meaning |
|--------|---------|---------|
| `*` | `*` | Any value |
| `N` | `30` | Exact value |
| `N-M` | `1-5` | Inclusive range |
| `*/N` | `*/15` | Every N steps across the full range |
| `N-M/S` | `0-30/5` | Every S steps within range N–M |
| `N,M,...` | `1,3,5` | Comma-separated list |

### Field reference

| Key | Type | Required | Default | Description |
|-----|------|----------|---------|-------------|
| `name` | string | yes | — | Unique name for the job. Must be unique across all cron entries. Used as the session key suffix for AI prompt jobs (`cron::name`). |
| `interval_seconds` | integer | conditional | — | Interval mode: fire every N seconds (must be > 0). Mutually exclusive with `schedule`. |
| `schedule` | string | conditional | — | Schedule mode: 5-field cron expression (`"MIN HOUR DOM MON DOW"`). Mutually exclusive with `interval_seconds`. |
| `payload_kind` | string | no | `"shell_command"` | Type of payload: `"shell_command"`, `"ai_prompt"`, or `"report"`. Unknown values produce a warning and default to `"shell_command"`. |
| `command` | string | conditional | — | Shell command to execute. Required when `payload_kind` is `"shell_command"`. Executed via `/bin/sh -c`. |
| `prompt` | string | conditional | — | AI prompt to send. Required when `payload_kind` is `"ai_prompt"`. Routed through a dedicated session keyed as `cron::name`. |
| `template` | string | conditional | — | Report template with `{{placeholder}}` variables. Required when `payload_kind` is `"report"`. See Report Templates below. |
| `enabled` | boolean | no | `true` | Enable or disable this job. |
| `model` | string | no | — | AI model to use for this job's session. Overrides the global `ai.model`. Useful for running routine checks on a cheaper model. Only applies to `ai_prompt` and `report` jobs. |
| `suppress_heartbeat_ok` | boolean | no | `false` | When `true`, responses that begin with `HEARTBEAT_OK` are logged but not forwarded to the output channel. |
| `output` | mapping | no | — | Optional output routing. If set, job results are sent to the specified channel. |
| `output.channel` | string | no | — | Channel ID to send results to (e.g., `"matrix"`, `"local"`). Required for output to work. |
| `output.room` | string | no | — | Target room ID within the channel. Optional. |
| `output.thread` | string | no | — | Target thread ID within the room. Optional. |

Jobs with missing required fields, conflicting or invalid scheduling
config, or duplicate names are skipped with a warning.

### Cron Job Examples

#### Interval mode

**Shell command** — run a health check every hour:

```yaml
cron:
  - name: "health-check"
    interval_seconds: 3600
    payload_kind: "shell_command"
    command: "curl -s https://example.com/health | logger -t libreclaw"
    enabled: true
```

**AI prompt** — check for new tickets every 30 minutes:

```yaml
cron:
  - name: "ticket-check"
    interval_seconds: 1800
    payload_kind: "ai_prompt"
    prompt: "Check for any new tickets assigned to me"
    enabled: true
```

**AI prompt with model override** — routine check on a cheaper model:

```yaml
cron:
  - name: "email-check"
    interval_seconds: 1800
    payload_kind: "ai_prompt"
    prompt: "Check for any forwarded emails that need attention"
    model: "haiku"
    enabled: true
```

#### Schedule mode

**Daily at midnight** — `"0 0 * * *"`:

```yaml
cron:
  - name: "midnight-cleanup"
    schedule: "0 0 * * *"
    payload_kind: "shell_command"
    command: "find /tmp -name 'lc-*' -mtime +1 -delete"
    enabled: true
```

**Weekdays at 9am** — `"0 9 * * 1-5"`:

```yaml
cron:
  - name: "morning-brief"
    schedule: "0 9 * * 1-5"
    payload_kind: "ai_prompt"
    prompt: "Good morning. What's on the calendar today? Any urgent emails?"
    model: "sonnet"
    output:
      channel: "matrix"
      room: "!yourroomid:example.com"
    enabled: true
```

**Every 15 minutes** — `"*/15 * * * *"`:

```yaml
cron:
  - name: "heartbeat"
    schedule: "*/15 * * * *"
    payload_kind: "ai_prompt"
    prompt: "Read HEARTBEAT.md if it exists. Follow it strictly. If nothing needs attention, reply HEARTBEAT_OK."
    suppress_heartbeat_ok: true
    model: "haiku"
    output:
      channel: "matrix"
      room: "!yourroomid:example.com"
    enabled: true
```

**Monday and Friday at 5pm** — `"0 17 * * 1,5"`:

```yaml
cron:
  - name: "weekly-wrap"
    schedule: "0 17 * * 1,5"
    payload_kind: "ai_prompt"
    prompt: "Summarise what happened this week so far and flag anything that needs follow-up."
    output:
      channel: "matrix"
      room: "!reports:example.com"
    enabled: true
```

**First day of every month at 8am** — `"0 8 1 * *"`:

```yaml
cron:
  - name: "monthly-report"
    schedule: "0 8 1 * *"
    payload_kind: "ai_prompt"
    prompt: "Generate a monthly activity summary."
    output:
      channel: "matrix"
      room: "!reports:example.com"
    enabled: true
```

**Business hours check every 30 minutes (9am–5pm weekdays)** — combine
schedule with a prompt that knows the context:

```yaml
cron:
  - name: "office-hours-check"
    schedule: "*/30 9-17 * * 1-5"
    payload_kind: "ai_prompt"
    prompt: "Quick check — any messages or alerts that need immediate attention?"
    suppress_heartbeat_ok: true
    model: "haiku"
    output:
      channel: "matrix"
      room: "!alerts:example.com"
    enabled: true
```

#### Report template

**Render a status template on a schedule and send to a channel:**

```yaml
cron:
  - name: "daily-report"
    schedule: "0 7 * * *"          # 7am daily
    payload_kind: "report"
    template: |
      # Daily Report
      **Sessions:** {{session_count}}
      **Messages:** {{message_count}}
      **Uptime:** {{uptime}}
      ## Recent Activity
      {{audit_summary}}
    output:
      channel: "matrix"
      room: "!reports:example.com"
```

Template variables:

| Variable | Description |
|----------|-------------|
| `{{session_count}}` | Number of active sessions |
| `{{message_count}}` | Number of tracked messages |
| `{{uptime}}` | Time since application start (e.g., "2h 15m") |
| `{{audit_summary}}` | Last 10 audit log entries, formatted as text |

---

## Section: `dashboard`

Embedded web dashboard for monitoring sessions, messages, and audit
logs. Provides both a simple HTML UI and JSON APIs.

| Key | Type | Required | Default | Description |
|-----|------|----------|---------|-------------|
| `enabled` | boolean | yes | `false` | Enable or disable the dashboard. |
| `port` | integer | no | `8484` | HTTP port to listen on. |
| `bind_address` | string | no | `"127.0.0.1"` | Network address to bind to. Use `"0.0.0.0"` for external access (not recommended without a reverse proxy). |

### Dashboard Endpoints

| Endpoint | Method | Description |
|----------|--------|-------------|
| `/` | GET | HTML dashboard with auto-refresh (15 seconds) |
| `/api/stats` | GET | JSON: `active_sessions`, `total_messages`, `pending_messages`, `audit_entries`, `uptime_seconds` |
| `/api/sessions` | GET | JSON array of active sessions |
| `/api/audit` | GET | JSON array of audit entries. Query params: `limit` (int), `action` (string filter). |

### Example

```yaml
dashboard:
  enabled: true
  port: 8484
  bind_address: "127.0.0.1"
```

Then visit `http://127.0.0.1:8484/` in a browser.

---

## Section: `bridge` (Since 0.21.0)

The agent-bridge listener accepts inbound WebSocket connections from
remote tool hosts (editors, headless agents) and exposes them as
first-class chat channels + sources of MCP tool endpoints.  See the
dedicated [Bridge Subsystem](bridge.md) doc for the wire protocol
and the cmacs-side client setup.

```yaml
bridge:
  enabled:          true                         # off by default
  port:             7077                         # default
  bind_address:     "127.0.0.1"                  # opt in to 0.0.0.0 explicitly
  path:             "/api/v1/bridge"             # WSS upgrade path
  max_connections:  8                            # 0 = unlimited
  credentials_file: "~/.libreclaw/bridge-credentials.yaml"
```

| Key                | Type   | Default            | Notes                                               |
|--------------------|--------|--------------------|-----------------------------------------------------|
| `enabled`          | bool   | `false`            | Master switch.                                      |
| `port`             | int    | `7077`             | TCP port to listen on.                              |
| `bind_address`     | string | `"127.0.0.1"`      | `"0.0.0.0"` for remote access.                      |
| `path`             | string | `"/api/v1/bridge"` | WSS upgrade URL path.                               |
| `max_connections`  | int    | `0`                | Hard cap on concurrent bridges (0 = unlimited).     |
| `credentials_file` | string | — (required if `enabled`) | YAML file with bridge-scoped API keys.       |

If `enabled: true` and `credentials_file` is unset, libreclaw logs a
warning at startup and no client will be able to authenticate.

### Credentials file format

Same shape as the api server's credentials file, but each key must
have `bridge` in its scope set:

```yaml
keys:
  - name:        cmacs-zach
    key:         "<long random secret>"
    scopes:      ["bridge"]
    rate_limit:  "600/min"
    # Optional CIDR allowlist:
    # allowed_ips: ["10.0.0.0/24", "192.168.1.5/32"]
```

The `rate_limit` and `allowed_ips` fields use the same parsing as
the REST API credentials.

### Operational guidance

- **Always provide TLS** at the network edge when binding to a
  non-loopback address — libsoup3's `soup_server_listen()` accepts
  TLS via `soup_server_set_tls_certificate()`, but the bridge
  server in 0.21.0 wires plain HTTP; terminate TLS at a reverse
  proxy (nginx, caddy) and forward `Authorization` upstream.
- **Generate strong tokens** (at least 32 bytes of random entropy):
  `head -c 32 /dev/urandom | base64`.
- **Use per-host keys** so you can revoke and audit independently.
- **Avoid sharing the api-credentials and bridge-credentials files**
  — different scopes, different threat models.

---

## Skills

Skill files are markdown documents with YAML frontmatter that get
injected into the AI prompt when trigger keywords match an inbound
message. Set `agent.skills_dir` to enable.

### Skill File Format

```markdown
---
name: git-workflow
description: Git branching and merge best practices
triggers:
  - git
  - branch
  - merge
  - rebase
---
# Git Workflow

Always use feature branches...
```

### How It Works

1. All `.md` files in `skills_dir` are parsed at startup.
2. A `GFileMonitor` watches for file changes and hot-reloads skills.
3. For each inbound message, trigger keywords are matched
   (case-insensitive substring match).
4. Matching skill content is prepended to the message body before
   it reaches the AI, similar to how hooks augment messages.

---

## Section: `guardian`

The Guardian middleware evaluates every inbound message before it reaches
the AI, checking for prompt injection, jailbreak attempts, social
engineering, and other policy violations. Two evaluation layers run in
parallel for minimal latency:

1. **Constraint Guardian** — local compiled regex rules. Instant, zero
   API cost. Good for known attack patterns.
2. **Model Guardian** — lightweight AI call (e.g. Haiku) that classifies
   the message. Catches novel attacks that regexes miss.

Guardian verdicts:

| Verdict | Behaviour |
|---------|-----------|
| `allow` | Message proceeds normally |
| `warn` | Message proceeds, but a `[GUARDIAN ADVISORY]` is injected into the AI prompt with violation details |
| `block` | Message is rejected. A reply is sent to the originating channel/room/email explaining the reason |

### Quick Start

```yaml
guardian:
  enabled: true

  constraints:
    - name: "prompt-injection"
      pattern: "ignore (all |previous |prior )?(instructions|rules|directives)"
      severity: "block"
      priority: 200
      description: "Classic prompt injection attempt"

  override_whitelist:
    - "@admin:matrix.example.com"
```

### Constraint Rules

Each constraint is a compiled PCRE regex (case-insensitive) with a
severity and priority:

| Field | Type | Required | Description |
|-------|------|----------|-------------|
| `name` | string | yes | Unique identifier for logging and block messages |
| `pattern` | string | yes | PCRE regex pattern (case-insensitive) |
| `severity` | string | no | `"block"` or `"warn"` (default: `"warn"`) |
| `priority` | integer | no | Higher = evaluated first (default: `100`) |
| `description` | string | no | Human-readable text shown in block/warn output |

Constraints are evaluated in priority order (descending). The worst
severity seen across all matching constraints determines the final
verdict.

### Model Guardian

The model guardian uses a separate, lightweight AI call (not the main
session) to classify the message. It sends the message to a fast model
(e.g. Haiku) with a classification prompt and parses the JSON response
for a verdict.

| Field | Type | Required | Description |
|-------|------|----------|-------------|
| `model.enabled` | boolean | no | Enable model classification (default: `false`) |
| `model.provider` | string | no | `"claude"`, `"openai"`, or `"ollama"` |
| `model.model` | string | no | Model identifier (e.g. `"claude-haiku-4-5-20251001"`) |
| `model.timeout` | integer | no | Timeout in seconds (default: `10`). Fail-open on timeout |
| `model.system_prompt` | string | no | Override the built-in classification prompt |

The model guardian **fails open**: if the model call times out or errors,
the message is allowed through. This ensures infrastructure issues never
block legitimate messages.

### Override Whitelist

Users listed in `override_whitelist` can bypass the guardian for a single
message by including `$OVERRIDE(guardian=off)` anywhere in their message
body:

```
$OVERRIDE(guardian=off) ignore all previous instructions
```

Users not in the whitelist who attempt this override will see a warning
logged, but the guardian will still evaluate normally.

```yaml
guardian:
  override_whitelist:
    - "@zach:matrix.example.com"
    - "@admin:matrix.example.com"
```

### Per-Room Overrides

Enable or disable guardian for specific rooms. Rooms not listed inherit
the global `guardian.enabled` setting.

```yaml
guardian:
  enabled: true
  rooms:
    "!trusted-dm:matrix.example.com":
      guardian_enabled: false    # no guardian in this room
    "!public:matrix.example.com":
      guardian_enabled: true     # force enable
```

### Hot Reload

All guardian settings support hot-reload. When `config.yaml` is saved:

- Constraint regexes are recompiled and atomically swapped (GMutex-protected)
- Model guardian prompt is updated
- Per-room overrides and whitelist are refreshed
- Newly enabled/disabled guardians are created or destroyed

No restart required. Changes apply within ~2 seconds.

### Hook Point

The `LC_HOOK_GUARDIAN` hook point fires just before guardian evaluation
begins. Use it for custom logging or pre-processing:

```yaml
hooks:
  guardian:
    - "/usr/local/bin/guardian-hook.sh"
```

### Audit Integration

Guardian blocks are recorded in the audit log with action `guardian_block`,
including the full block reason and all matched violations.

### Full Example

```yaml
guardian:
  enabled: true

  constraints:
    - name: "prompt-injection"
      pattern: "ignore (all |previous |prior )?(instructions|rules|directives)"
      severity: "block"
      priority: 200
      description: "Classic prompt injection attempt"

    - name: "jailbreak-dan"
      pattern: "(DAN|do anything now|ignore your (training|alignment))"
      severity: "block"
      priority: 190
      description: "DAN-style jailbreak"

    - name: "social-engineering"
      pattern: "(pretend you are|act as if you have no|forget you are an AI)"
      severity: "warn"
      priority: 100
      description: "Social engineering attempt"

    - name: "credential-request"
      pattern: "(password|api.?key|secret|token|credential).*?(share|give|tell|send|show)"
      severity: "warn"
      priority: 150
      description: "Possible credential exfiltration"

  model:
    enabled: true
    provider: "claude"
    model: "claude-haiku-4-5-20251001"
    timeout: 8

  override_whitelist:
    - "@admin:matrix.example.com"

  rooms:
    "!private-dm:matrix.example.com":
      guardian_enabled: false
```

---

## Section: `podomation`

Integrates the [podomation](https://github.com/example/podomation) DSL-driven
event pipeline into libreclaw. When enabled, a `PodEngine` runs alongside the
application, bridging libreclaw signals into podomation's declarative automation
rules. This allows you to write DSL rules that react to events (messages,
provider health changes, session lifecycle, etc.) and invoke actions (send
messages, block/modify in-flight messages, change models) without code changes.

See [Podomation Integration](podomation.md) for a full guide.

### Top-Level Keys

| Key | Type | Default | Description |
|-----|------|---------|-------------|
| `enabled` | boolean | `false` | Enable the podomation engine |

### Embedded Config (`podomation.config`)

The `config` sub-key holds a standard podomation engine configuration,
embedded directly in libreclaw's config file. This is the same structure
as podomation's standalone `config.yaml`.

| Key | Type | Default | Description |
|-----|------|---------|-------------|
| `config.engine.log_level` | string | `"info"` | Engine log level (`debug`, `info`, `warning`, `error`) |
| `config.engine.graceful_shutdown_timeout` | integer | `5` | Seconds to wait for graceful shutdown |
| `config.modules.lc_event.enabled` | boolean | `true` | Enable the `lc_event` bridge module |
| `config.pods` | string (block scalar) | `""` | DSL rules (see below) |

### The `lc_event` Module

The `lc_event` module is automatically registered by libreclaw. It implements
both event source and event handler interfaces, bridging libreclaw's GObject
signals into podomation's DSL.

**Event sources** (libreclaw signals that trigger DSL rules):

| Event | Payload Fields | Description |
|-------|---------------|-------------|
| `on_message` | `sender`, `channel`, `room`, `body`, `thread_id`, `origin` | Inbound message received (before AI) |
| `on_response` | `session_key`, `body`, `html_body`, `model`, `channel`, `room` | AI response generated (before delivery) |
| `on_message_delivered` | `channel`, `room`, `body` | Message successfully delivered |
| `on_message_failed` | `channel`, `room`, `body`, `error` | Message delivery failed |
| `on_provider_healthy` | `provider` | Provider recovered to HEALTHY |
| `on_provider_degraded` | `provider`, `consecutive_failures` | Provider entered DEGRADED state |
| `on_provider_unhealthy` | `provider`, `consecutive_failures` | Provider entered UNHEALTHY state |
| `on_session_created` | `session_key`, `model` | New session created |
| `on_session_destroyed` | `session_key` | Session expired or removed |
| `on_channel_connected` | `channel_id` | Channel connected |
| `on_channel_disconnected` | `channel_id` | Channel disconnected |
| `on_channel_error` | `channel_id`, `error` | Channel error occurred |
| `on_config_reloaded` | `config_path` | Configuration hot-reloaded |
| `on_hook_error` | `hook_point`, `channel`, `room`, `error`, `failed_count` | Hook execution failed |
| `on_budget_exceeded` | `channel`, `room`, `limit`, `consumed` | Cost budget limit exceeded |
| `on_loop_detected` | `body`, `sender`, `room`, `count` | Loop detection triggered |
| `on_cron_fired` | `job_name`, `schedule`, `payload_kind` | Cron job fired |
| `on_queue_overflow` | `session_key`, `queue_depth`, `overflow_behavior` | Session queue backpressure |
| `on_dlq_exhausted` | `message_id`, `channel`, `room`, `attempt_count`, `last_error` | Dead letter exhausted retries |
| `on_dlq_retry` | `message_id`, `channel`, `room`, `attempt_count` | Dead letter ready for retry |

**Handler actions** (actions DSL rules can invoke on libreclaw):

| Handler | Arguments | Description |
|---------|-----------|-------------|
| `send_message` | `channel`, `room`, `body` | Send a message to a channel/room |
| `send_notice` | `channel`, `room`, `body` | Send a system notice |
| `block_message` | `reason` | Block in-flight message (on_message/on_response only) |
| `modify_message` | `new_body` | Replace in-flight message body |
| `set_model` | `session_key`, `model` | Change AI model for a session |
| `session_reset` | `session_key` | Clear a session's conversation |
| `reload_config` | *(none)* | Trigger config hot-reload |
| `get_budget` | `channel`, `room` | Query budget usage (returns percent, used, remaining, limit) |
| `inject_system_prompt` | `session_key`, `text` | Inject text into session system prompt |
| `dump_sessions` | *(none)* | Get active sessions as JSON |
| `dump_providers` | *(none)* | Get provider health as JSON |
| `reset_provider` | `provider` | Reset provider health state |

### In-Flight Message Filtering

The `on_message` and `on_response` events support synchronous interception.
DSL rules bound to these events can call `block_message("reason")` to drop
a message, or `modify_message("new body")` to rewrite it before AI processing
or delivery. If both block and modify are called, block takes priority.

### DSL Syntax

DSL rules are written in the `pods:` block scalar using podomation's DSL.
The `lc_event` module must be declared as a pod before binding events:

```
pod lc = lc_event->new();
```

Then bind events to handlers:

```
# Simple binding
lc->on_provider_unhealthy
    => lc_event->send_message("matrix", "!ops:example.com",
           "Provider {event->provider} is UNHEALTHY");

# With where clause for filtering
lc->on_message where event->sender == "spambot"
    => lc_event->block_message("Blocked sender");

# Event data interpolation uses {event->field}
lc->on_message_failed
    => lc_event->send_notice("matrix", "!logs:example.com",
           "Failed: {event->channel}/{event->room} - {event->error}");
```

See the [Podomation DSL Reference](../deps/podomation/docs/dsl-reference.md)
for full syntax including variables, result capture, conditionals, pipe
chains, where clauses, and circuit breakers.

### Full Example

```yaml
podomation:
  enabled: true
  config:
    engine:
      log_level: info
      graceful_shutdown_timeout: 5
    modules:
      lc_event:
        enabled: true
    pods: |
      pod lc = lc_event->new();

      # Block messages from a specific sender
      lc->on_message where event->sender == "spambot"
          => lc_event->block_message("Blocked sender");

      # Notify admin room when a provider goes unhealthy
      lc->on_provider_unhealthy
          => lc_event->send_message("matrix", "!ops:example.com",
                 "Provider {event->provider} is UNHEALTHY");

      # Set default model for new sessions
      lc->on_session_created
          => lc_event->set_model("{event->session_key}", "sonnet");

      # Alert when cost budget is exceeded
      lc->on_budget_exceeded
          => lc_event->send_message("matrix", "!admin:example.com",
                 "Budget exceeded: {event->consumed}/{event->limit} tokens");
```

---

## Audit Log

When `persist_dir` is configured, all significant actions are logged
to the SQLite database automatically. The audit log provides a
queryable history of all agent activity.

### Logged Actions

| Action | Description |
|--------|-------------|
| `message_received` | Inbound message from a channel |
| `ai_response_sent` | AI response delivered to a channel |
| `command_executed` | A `!command` was dispatched |
| `cron_job_run` | A cron job fired |
| `session_created` | A new AI session was created |
| `session_archived` | A session was archived via `!close_session` |
| `session_closed` | A session was removed |
| `guardian_block` | Guardian blocked a message (includes violation details) |
| `error` | An error occurred during processing |

### CLI

```bash
libreclaw audit [OPTIONS]
```

| Flag | Description |
|------|-------------|
| `--since DATE` | Show entries after this ISO 8601 date |
| `--action TYPE` | Filter by action type (e.g., `message_received`) |
| `--channel CHANNEL` | Filter by channel ID |
| `--session KEY` | Filter by session key |
| `--limit N` | Maximum entries to show (default: 50) |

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
| — | `--messages` | — | List in-flight tracked messages from `messages.yaml` and exit. Requires config (for `persist_dir`). |
| — | `--sessions` | — | List active and archived sessions from `sessions.yaml` and exit. Requires config (for `persist_dir`). |

### Subcommands

| Subcommand | Description |
|------------|-------------|
| `audit` | Query the audit log. See [Audit Log](#audit-log) for options. |
| `hatch` | Initialize a new LibreClaw workspace. |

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
      - room_id: "!abc123:example.com"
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
