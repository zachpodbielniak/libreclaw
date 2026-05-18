# Hooks

Lifecycle hooks let you run shell commands at specific points in LibreClaw's
message processing pipeline. Each hook point accepts a list of commands that
execute sequentially; their stdout is captured and injected into the pipeline
as described below.

## Configuration

Hooks are configured in the top-level `hooks:` section of `config.yaml`.
They must be explicitly enabled with `enabled: true`.

```yaml
hooks:
  enabled: true
  session_start:
    - "agent_memories bootstrap --format markdown"
    - "/path/to/custom-bootstrap.sh"
  pre_prompt:
    - "echo 'Current time:' $(date -u +%Y-%m-%dT%H:%M:%SZ)"
  # pre_receive: []
  # post_receive: []
  # post_prompt: []
```

If the `hooks:` section is missing or has `enabled: false`, no hooks fire.

### Per-channel hook overrides (Since 0.21.0)

The optional `channels:` subsection lets you register hook commands
scoped to a specific channel.  Each key under `channels:` is a channel
id; values mirror the top-level hook-point shape.

```yaml
hooks:
  enabled: true

  # Global hooks — run for any channel that doesn't have a
  # per-channel override for this hook point.
  pre_receive:
    - "echo from global pre_receive"

  channels:
    matrix:
      # Replaces the global pre_receive ONLY for matrix messages.
      pre_receive:
        - "echo matrix-specific pre_receive"
      # Adds a matrix-only post_prompt (no global counterpart).
      post_prompt:
        - "/usr/local/bin/matrix-notify.sh"

    email:
      # Email needs DKIM stripping before the AI sees the body.
      pre_receive:
        - "/usr/local/bin/strip-email-headers.sh"

    bridge:
      # Matches every remote bridge connection.  Pin to one
      # specific bridge by using the exact id as the key, e.g.
      # "bridge:cmacs-zach:1".
      session_start:
        - "echo 'remote tool host connected'"
```

**Built-in channel ids** the matcher recognises:

| Channel | YAML key | Notes |
|---|---|---|
| Matrix         | `matrix`   | LcMatrixChannel |
| Local CLI      | `local`    | LcLocalChannel |
| Email          | `email`    | LcEmailChannel (IMAP/SMTP) |
| Webhook        | `webhook`  | LcWebhookChannel |
| cmacs          | `cmacs`    | LcCmacsChannel (in-process) |
| Agent bridge   | `bridge`   | LcBridgeChannel — see resolution rules below |

**Resolution order** for a given (channel-id, hook-point):

1. Exact match on the channel id (e.g. `bridge:cmacs-zach:1`).
2. The substring before the first `:` in the id (so a `bridge:` key
   matches every per-connection bridge id like
   `bridge:cmacs-zach:1`).
3. Fall back to the global hook commands at the top of the
   `hooks:` block.

**Replace semantics** — per-channel commands fully *replace* the
global commands for that (channel, point) combination; there is no
auto-merge.  If you want both, copy the global commands into the
channel block explicitly.  This keeps behaviour predictable: looking
at a per-channel block tells you exactly what will run.

## Hook Points

| Hook Point      | When it fires                                        | stdout behavior                       |
|-----------------|------------------------------------------------------|---------------------------------------|
| `session_start` | New AI session created (not on `--resume`)           | Appended to the system prompt         |
| `pre_receive`   | Message arrives from channel, before plugin filters  | Prepended to the message body         |
| `post_receive`  | After plugin filters, before routing to AI session   | Prepended to the message body         |
| `pre_prompt`    | Just before the AI chat call (in worker thread)      | Prepended to the user message         |
| `post_prompt`   | After AI response is received (in worker thread)     | Appended to the AI response           |
| `compaction`    | Context window compacted (token count dropped)       | Discarded (fire-and-forget)           |

### Execution context

- `session_start`, `pre_prompt`, `post_prompt`, and `compaction` run in a
  **GTask worker thread** inside the session. Blocking is safe.
- `pre_receive` and `post_receive` run on the **main thread** in the
  `on_message_received` signal handler. Keep these commands fast to avoid
  blocking the event loop.

### Processing flow

```
Channel
  │
  ▼
pre_receive hooks  ← stdout prepended to body
  │
  ▼
Command handlers (short-circuit if matched)
  │
  ▼
Plugin inbound filters
  │
  ▼
post_receive hooks ← stdout prepended to body
  │
  ▼
Router → Session Manager → Session
  │
  ▼
session_start hooks (first message only) ← stdout → system prompt
  │
  ▼
pre_prompt hooks   ← stdout prepended to user message
  │
  ▼
AI chat call (claude -p)
  │
  ▼
compaction hooks   ← if token count dropped (stdout discarded)
  │
  ▼
post_prompt hooks  ← stdout appended to AI response
  │
  ▼
Plugin outbound filters
  │
  ▼
Channel (send response)
```

## Environment Variables

Every hook command receives the following environment variables (in addition
to the inherited process environment):

| Variable          | Description                                              |
|-------------------|----------------------------------------------------------|
| `LC_HOOK_POINT`   | The hook point name (`session_start`, `pre_receive`, etc.) |
| `LC_HOOK_CHANNEL` | Channel ID (e.g. `matrix`, `local`). Nullable.           |
| `LC_HOOK_ROOM`    | Room/group ID. Nullable.                                 |
| `LC_HOOK_SENDER`  | Sender user ID. Nullable.                                |
| `LC_HOOK_SESSION` | Session key string. Nullable for `pre_receive`/`post_receive`. |
| `LC_HOOK_BODY`    | Message body (or AI response for `post_prompt`). Nullable. |
| `LC_HOOK_PREV_TOKENS` | Input token count before compaction. Only set for `compaction`. |
| `LC_HOOK_CURR_TOKENS` | Input token count after compaction. Only set for `compaction`. |

Nullable means the variable is omitted (not set) when the value is not
available for the given hook point.

## Error Handling

- Commands that fail (non-zero exit code or spawn error) are logged as
  warnings but **do not abort** the remaining commands or the pipeline.
- Failed commands do not contribute stdout to the output.
- If all commands produce empty output, the hook has no effect (no
  augmentation of the prompt/body/response).

## Examples

### Inject dynamic context into every AI call

```yaml
hooks:
  enabled: true
  pre_prompt:
    - "echo '## Current Date'; date -u +%Y-%m-%dT%H:%M:%SZ"
    - "echo '## Active Tickets'; curl -s https://api.example.com/tickets?status=open | jq -r '.[] | .title'"
```

### Bootstrap new sessions with memories

```yaml
hooks:
  enabled: true
  session_start:
    - "agent_memories bootstrap --format markdown"
```

### Log all messages for auditing

```yaml
hooks:
  enabled: true
  pre_receive:
    - "logger -t libreclaw \"Message from $LC_HOOK_SENDER in $LC_HOOK_ROOM\""
```

Note: `pre_receive` runs before plugin filters, so `logger` (which produces
no stdout) has no effect on the message body.

### Log context window compaction events

```yaml
hooks:
  enabled: true
  compaction:
    - "echo \"COMPACTED: $LC_HOOK_PREV_TOKENS -> $LC_HOOK_CURR_TOKENS\" >> /tmp/compaction.log"
```

The `compaction` hook fires when the AI's context window is compacted
(input token count drops between consecutive calls). The hook's stdout is
discarded — use it for logging, notifications, or re-injection of context
via other hooks. Detection is inference-based via the
`AiClaudeCodeClient::context-compacted` signal from ai-glib.

## API Reference

The hooks system is implemented by the `LcHooks` boxed type
(`src/hooks/lc-hooks.h`).

### Key functions

- `lc_hooks_new()` - Create empty hooks
- `lc_hooks_copy()` / `lc_hooks_free()` - Deep copy / free
- `lc_hooks_set_commands(hooks, point, commands)` - Set commands for a point
- `lc_hooks_get_commands(hooks, point)` - Get commands for a point
- `lc_hooks_has_commands(hooks, point)` - Check if any commands are set
- `lc_hooks_run(hooks, point, channel, room, sender, session, body, prev_tokens, curr_tokens)` -
  Execute all commands for a hook point and return concatenated stdout

### Config integration

- `lc_config_get_hooks(config)` - Returns parsed `LcHooks *` from config
  (cached, returns same pointer on repeated calls). Returns `NULL` if hooks
  are not configured or not enabled.
