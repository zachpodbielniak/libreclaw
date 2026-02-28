# Commands

LibreClaw has three layers of command handling. All commands are
triggered by a `!` prefix and short-circuit the AI pipeline -- the
response comes directly from the command handler, not from the AI
session.

## Dispatch Order

When a `!`-prefixed message arrives, LibreClaw checks handlers in
this order:

1. **Plugin commands** -- loaded from shared libraries via
   `LcPluginManager`. Matched by prefix (e.g., `!ping`).
2. **Built-in commands** -- hardcoded in `LcApp` (`!help`,
   `!messages`, session management commands).
3. **Config-defined commands** -- declared in `config.yaml` under
   `commands:`. Matched by name and optionally restricted to
   specific rooms.
4. **Bang passthrough gate** -- if no command matched, the message is
   either dropped (default) or forwarded to the AI if the room is
   listed in `allow_bang_passthrough`.

The first match wins. If a plugin command has the same prefix as a
built-in or config-defined command, the plugin takes priority.

---

## Built-in Commands

### `!help`

Shows all available commands. The output is context-sensitive:

- Config-defined commands filtered by the current room (via the
  `channels` restriction on each command).
- Plugin commands from all loaded plugins.
- `!help` itself (always shown).
- Message tracking commands (`!messages`, `!rm_message`) -- only
  shown if the sender is in `messages.command_allowed_users`.
- Session management commands (`!list_sessions`, `!close_session`,
  `!switch_session`, `!rm_session`) -- only shown if the sender is
  in `session.command_allowed_users`.
- Bang passthrough status for the current room.

### `!messages`

Lists all in-flight messages across all channels. Each entry shows
the message ID, session key, sender, channel, room, body preview,
and timestamp.

**Permission:** `messages.command_allowed_users`

If no messages are in flight, responds with "No in-flight messages."

### `!rm_message <id>`

Removes an in-flight message from the tracker by its ID. This does
not cancel an already-running AI session -- it only removes the
tracking entry so the message will not be resumed on restart.

**Permission:** `messages.command_allowed_users`

**Usage:** `!rm_message msg-1708473600-a1b2`

### `!list_sessions`

Lists all active sessions and archived sessions. Each entry shows
the session key, AI session UUID (truncated), sender, channel, room,
prompt preview, and creation time.

**Permission:** `session.command_allowed_users`

### `!close_session`

Archives the caller's current session. The AI session UUID is moved
to the session archive, and the active session slot is cleared. The
next message from this sender/room starts a fresh conversation with
full identity bootstrap.

**Permission:** `session.command_allowed_users`

### `!switch_session <uuid>`

Restores an archived session by swapping it into the active slot.
The currently active session (if any) is archived first. After
switching, subsequent messages continue the restored conversation.

**Permission:** `session.command_allowed_users`

**Usage:** `!switch_session a1b2c3d4-e5f6-7890-abcd-ef1234567890`

The UUID can be found in the output of `!list_sessions`.

### `!rm_session <uuid>`

Permanently removes a session from the archive. If the UUID matches
the currently active session, it is also cleared (equivalent to
close + remove).

**Permission:** `session.command_allowed_users`

**Usage:** `!rm_session a1b2c3d4-e5f6-7890-abcd-ef1234567890`

### `!stop` / `!kill`

Cancels the in-flight AI task for the caller's current session.
Sends "Stopped." if a task was running, or "No active task to stop."
if the session was idle. The AI response is silently discarded --
no error message is sent to the room.

**Permission:** `session.command_allowed_users`

**Notes:**

- Only cancels the AI call in progress for the session associated
  with the current room and sender. It does not affect other users'
  sessions.
- After cancellation the session remains open; the next message
  continues the conversation normally.
- Uses `GCancellable` under the hood, so cancellation propagates
  into the underlying CLI process.

---

### `!model`

Shows the AI model currently in use for the caller's active session.

**Permission:** `session.command_allowed_users`

**Example response:** `Current model: claude-sonnet-4-6`

### `!swap_model <model> [session_key]`

Changes the AI model for a session at runtime.

- `!swap_model sonnet` -- changes the model for the caller's current
  session.
- `!swap_model haiku cron::email-check` -- changes the model for a
  specific session by key.

**Permission:** `session.command_allowed_users`

**Notes:**

- The new model takes effect immediately for the next AI call.
- If the room has a `model:` override in `channels.matrix.rooms`, the
  per-room model is re-applied on each incoming message and will
  reset any `!swap_model` change.
- Session keys can be found via `!list_sessions`.

---

## Permissions

Built-in session and message commands are gated by user whitelists.
By default, nobody can run them -- they are hidden from `!help` and
silently ignored if an unauthorized user sends them.

```yaml
session:
  command_allowed_users:
    - "@admin:matrix.example.com"
    - "@zach:matrix.example.com"

messages:
  command_allowed_users:
    - "@admin:matrix.example.com"
```

| Config key | Gates |
|------------|-------|
| `session.command_allowed_users` | `!list_sessions`, `!close_session`, `!switch_session`, `!rm_session`, `!model`, `!swap_model`, `!stop`, `!kill` |
| `messages.command_allowed_users` | `!messages`, `!rm_message` |

Sender IDs are matched exactly. For Matrix, this is the full MXID
(e.g., `@user:server.com`). For the local CLI channel, the sender ID
is `local-user`.

---

## Config-Defined Commands

Custom commands are declared in the `commands:` section of
`config.yaml`. They are dispatched when an inbound message matches
`!<name>`.

### Configuration

```yaml
commands:
  - name: "healthcheck"
    description: "Check service health"
    payload_kind: "shell_command"
    command: "systemctl --user is-active libreclaw.service"

  - name: "logs"
    description: "Show recent service logs"
    payload_kind: "shell_command"
    command: "journalctl --user -u libreclaw.service --no-pager -n 50"
    channels:
      - "!dmroom:matrix.example.com"

  - name: "status"
    description: "Ask AI for a system status report"
    payload_kind: "ai_prompt"
    prompt: "Give a brief status update on all running services and any recent errors"
```

### Fields

| Field | Type | Required | Description |
|-------|------|----------|-------------|
| `name` | string | yes | Trigger word without the `!` prefix |
| `description` | string | no | One-line description shown in `!help` |
| `payload_kind` | string | yes | `"shell_command"`, `"ai_prompt"`, or `"thread_dump"` |
| `command` | string | conditional | Shell command (when `payload_kind` is `shell_command`) |
| `prompt` | string | conditional | AI prompt (when `payload_kind` is `ai_prompt`) |
| `channels` | string[] | no | Room IDs where this command is available. Omit for all rooms. |

### Payload Kinds

**`shell_command`** -- Runs the `command` string via `/bin/sh -c`.
Stdout (merged with stderr) is sent as the response. If the process
fails to spawn, an error message is returned instead.

**`ai_prompt`** -- Sends the `prompt` string through a dedicated AI
session (session key: `command::<name>`). The AI's response is
returned. This session is separate from the user's conversation
session.

**`thread_dump`** -- Captures a stack trace of all threads in the
LibreClaw process and returns it as a markdown codeblock. This is a
built-in diagnostic command that requires no `command` or `prompt`
field. See the `!thread_dump` section below.

### Room Restriction

If `channels` is set, the command is only available in the listed
rooms. It is hidden from `!help` in other rooms and will not match
if invoked there. If `channels` is omitted, the command is available
everywhere.

### `!thread_dump` Command

The `thread_dump` command captures an in-process stack backtrace of all
threads in LibreClaw and returns it as a markdown codeblock response.

**Configuration:**

```yaml
commands:
  - name: "thread_dump"
    description: "Capture in-process stack backtrace"
    payload_kind: "thread_dump"
    channels:
      - "!admin-room:matrix.example.com"
```

**Behavior:**

1. **Prefers gdb**: If `gdb` is found in PATH, it spawns `gdb --batch -q`
   to attach to the LibreClaw process and runs `thread apply all bt full`
   to get a full stack backtrace of all threads.

2. **Fallback to backtrace()**: If gdb is not available or fails to spawn,
   LibreClaw falls back to the in-process `backtrace()` function from
   libc. This captures only the current thread's stack.

3. **Ptrace permissions**: On systems with Yama LSM (ptrace_scope=1),
   gdb normally requires `sudo` or CAP_SYS_PTRACE. The thread_dump
   command uses `prctl(PR_SET_PTRACER, PR_SET_PTRACER_ANY)` to allow
   gdb to attach without elevated privileges.

4. **Output**: The result is formatted as a markdown codeblock and posted
   back to the channel where the command was requested.

**Journalctl logging:**

When the SIGUSR1 signal is sent to LibreClaw (e.g., from the command
line), a thread dump is also logged to journalctl via the GLib logging
system.

```bash
kill -USR1 $(pgrep libreclaw)
journalctl --user -u libreclaw.service | grep "Thread dump"
```

**Example configuration:**

```yaml
commands:
  - name: "thread_dump"
    description: "Capture LibreClaw stack backtrace (all threads via gdb, fallback to current thread)"
    payload_kind: "thread_dump"
    channels:
      - "!admin-room:matrix.example.com"
```

---

## Plugin Commands

Plugins can implement the `LcCommandHandler` interface to provide
custom commands. See [Plugin Development](plugins.md) for details.

Plugin commands:
- Are checked first in the dispatch order (before built-in and
  config-defined commands).
- Define a prefix string (e.g., `!ping`). Any message starting with
  that prefix is passed to the plugin's handler.
- Return an `LcOutboundMessage` if they handled the command, or
  `NULL` to pass through to the next handler.
- Are always shown in `!help` (no room restriction or permission
  gating).

---

## Bang Passthrough

By default, any `!`-prefixed message that does not match a known
command is silently dropped. This prevents accidental AI prompts
that look like commands.

To allow unrecognized `!` messages through to the AI in specific
rooms, list them in `allow_bang_passthrough`:

```yaml
allow_bang_passthrough:
  - "!roomid:matrix.example.com"
  - "!dmroom:matrix.example.com"
```

When bang passthrough is enabled for a room:
- Unmatched `!` messages are forwarded to the AI session as normal
  messages.
- `!help` shows a note: "Bang passthrough is ENABLED for this room."

When bang passthrough is disabled (default):
- Unmatched `!` messages are silently dropped.
- `!help` shows a note: "Bang passthrough is DISABLED for this room."

---

## CLI Flags

Session and message state can also be inspected from the command line
without starting the daemon:

```bash
libreclaw --sessions    # Print all active and archived sessions
libreclaw --messages    # Print all in-flight messages
```

Both flags read from the state files in `session.persist_dir` and
exit immediately.
