# Channel Setup

LibreClaw ships with several built-in channels: Matrix, Local CLI,
Email, Webhook, and (as of 0.21.0) the **Agent Bridge** channel
(`LcBridgeChannel`).  Additional channels can be added via
[plugins](plugins.md).

The bridge channel is created automatically when a remote tool host
connects to `/api/v1/bridge` — there's no static YAML configuration
for it.  See the dedicated [Bridge Subsystem](bridge.md) doc for
details on the wire protocol and how to enable the bridge listener.

## Local CLI Channel

The local channel provides a stdin/stdout interactive interface. It is
the simplest way to test LibreClaw without any external services.

### Configuration

```yaml
channels:
  local:
    enabled: true
```

That is the entire configuration. When enabled, LibreClaw presents a
`> ` prompt and reads input line by line.

### Behavior

- Channel ID: `"local"`
- Display name: `"Local CLI"`
- Sender ID: `"local-user"`
- Room ID: none (treated as a DM, session key uses `"dm"`)
- Input: async readline via `GDataInputStream` on stdin
- Output: writes to stdout

The local channel is always available and requires no authentication.
It is useful for development, testing, and local-only deployments.

## Matrix Channel

The Matrix channel connects to a Matrix homeserver using the
Client-Server API over HTTP (libsoup3). It participates in rooms,
handles mentions, and sends HTML-formatted responses.

### Prerequisites

1. A Matrix homeserver (self-hosted or public, e.g., matrix.org)
2. A registered bot account on that homeserver
3. An access token for the bot account

### Getting a Matrix Access Token

Using `curl`:

```bash
curl -X POST \
    "https://matrix.example.com/_matrix/client/v3/login" \
    -H "Content-Type: application/json" \
    -d '{
        "type": "m.login.password",
        "identifier": {
            "type": "m.id.user",
            "user": "botusername"
        },
        "password": "your-password-here"
    }'
```

The response contains an `access_token` field. Save this to a file:

```bash
mkdir -p ~/.libreclaw/credentials
echo 'syt_your_token_here' > ~/.libreclaw/credentials/matrix_token
chmod 600 ~/.libreclaw/credentials/matrix_token
```

### Joining Rooms

The bot must be invited to (and join) rooms before it can monitor them.
To join a room:

```bash
curl -X POST \
    "https://matrix.example.com/_matrix/client/v3/join/%21roomid%3Aexample.com" \
    -H "Authorization: Bearer syt_your_token_here" \
    -H "Content-Type: application/json" \
    -d '{}'
```

Note: The `!` in room IDs must be URL-encoded as `%21` and `:` as
`%3A`.

### Configuration

```yaml
channels:
  matrix:
    enabled: true
    homeserver: "https://matrix.example.com"
    user_id: "@mybot:example.com"
    access_token_file: "~/.libreclaw/credentials/matrix_token"
    progress_enabled: true             # send "still working" messages (default: true)
    progress_interval: 300             # seconds between progress messages (default: 300)
    rooms:
      - room_id: "!abc123:example.com"
      - room_id: "!def456:example.com"
        model: "sonnet"                  # optional: use sonnet for this room
        routing_profile: "eco"           # optional: use eco routing profile
      - room_id: "!quiet:example.com"
        progress_enabled: false          # disable progress for this room
    require_mention: true
    reply_context_limit: 500       # max chars of quoted message in replies (0 = unlimited)
    allowed_without_mention:
      - "!dm-room:example.com"
```

### Configuration Options

| Key | Type | Required | Default | Description |
|-----|------|----------|---------|-------------|
| `enabled` | boolean | no | `false` | Enable the Matrix channel |
| `homeserver` | string | yes | — | Full URL of the homeserver |
| `user_id` | string | yes | — | Bot's fully qualified Matrix user ID |
| `access_token_file` | string | yes | — | Path to the access token file (tilde-expanded) |
| `progress_enabled` | boolean | no | `true` | Send periodic "still working" messages while the AI processes long requests. Defaults to `true` for matrix, `false` for email. |
| `progress_interval` | integer | no | `300` | Seconds between progress messages. |
| `rooms` | list of objects | no | — | Rooms to monitor. Each entry has `room_id` (required), `model` (optional), `routing_profile` (optional), `progress_enabled` (optional), and `progress_interval` (optional). Per-room settings override the channel-level defaults. See [Per-Room Configuration](configuration.md#per-room-configuration). |
| `require_mention` | boolean | no | `false` | Only respond to messages that mention the bot |
| `reply_context_limit` | integer | no | `500` | Max characters of the original message to include when a user replies. Set to `0` for unlimited. See [Reply Context](#reply-context). |
| `allowed_without_mention` | list | no | — | Rooms where the bot responds to all messages regardless of mention |

### How It Works

1. **Initial sync**: On connect, the bot performs a Matrix `/sync`
   call to establish a `since` token. Historical messages from this
   initial sync are skipped (no backfill).

2. **Long-poll loop**: After the initial sync, the bot enters a
   long-poll loop using `/sync?since=<token>&timeout=30000`. New
   `m.room.message` events are parsed and emitted as
   `LcInboundMessage` signals.

3. **Filtering**: If `require_mention` is `true`, messages that do not
   contain the bot's user ID are silently dropped, except in rooms
   listed in `allowed_without_mention`.

4. **Sending responses**: Outbound messages are sent via HTTP PUT to
   the Matrix `/send` endpoint. If `html_body` is present, the message
   includes `formatted_body` with `org.matrix.custom.html` format.
   User mentions are included in the `m.mentions` field.

5. **Reconnection**: If the `/sync` request fails, the bot waits with
   exponential backoff before retrying. The connection state transitions
   through `CONNECTING -> CONNECTED -> RECONNECTING -> CONNECTED`.

### Typing Indicators

When the bot receives a message and begins AI processing, it
automatically sends a typing notification to the Matrix room. Users
see "ClawdBot is typing..." (or whatever the bot's display name is)
while the AI generates a response.

- The typing indicator is sent via `PUT /_matrix/client/v3/rooms/{roomId}/typing/{userId}`
- Matrix servers expire typing notifications after ~30 seconds, so
  LibreClaw automatically refreshes the indicator every 25 seconds
  during long-running AI calls
- When the AI response is ready (or if processing fails), a
  `typing=false` notification is sent immediately
- This is entirely automatic -- no configuration needed. If the
  Matrix channel is enabled, typing indicators work out of the box.
- Typing notifications are best-effort and fire-and-forget. Failures
  are logged at debug level but do not affect message processing.

The local CLI channel does not support typing indicators (no-op).

### Progress Messages

When an AI task runs for a long time, users can't tell whether the
bot is stuck or actually working. Progress messages solve this by
sending periodic status updates while processing is in-flight:

```
⏳ Still working... (5m elapsed)
Task: "Can you analyze the entire libreclaw source and tell me..."
```

**Resolution hierarchy** (highest priority wins):

1. **Per-room config** -- `progress_enabled` / `progress_interval` in a
   room entry under `channels.matrix.rooms[]`
2. **Channel-level config** -- `progress_enabled` / `progress_interval`
   at the channel level (e.g. `channels.matrix.progress_enabled`)
3. **Channel-type default** -- Matrix defaults to **enabled** at 300 s.
   Email defaults to **disabled** (progress spam in a mailbox would be
   annoying).

If the original message was sent in a thread, the progress message
replies in the same thread to keep noise contained.

The timer is cancelled the moment the AI response completes, errors
out, or is stopped via `!stop` / `!kill`.

### Reply Context

When a user replies to a message in Matrix, the bot automatically
fetches the original message and prepends it as context. This allows
the AI to see what is being replied to, even if the original message
was sent long ago or by a different user.

For example, if someone replies to "What's the weather today?", the
AI receives:

```
[reply to zach: What's the weather today?]

It's sunny and 72F!
```

The original message body is truncated to `reply_context_limit`
characters (default: 500) to prevent very long messages from
dominating the AI prompt. If the original message exceeds the limit,
it is cut and `...` is appended. Set `reply_context_limit: 0` to
disable truncation and always include the full original body.

```yaml
channels:
  matrix:
    reply_context_limit: 1000  # include up to 1000 chars of the original message
```

- The original event is fetched via
  `GET /_matrix/client/v3/rooms/{roomId}/event/{eventId}`
- The legacy Matrix reply fallback (`> ` quoted lines) is stripped
  from the reply body to avoid duplication
- Display names are resolved from the room member cache when
  available
- If the fetch fails (deleted message, network error), the message
  is processed normally without context -- no error is raised

### Mention Filtering

The `require_mention` option is useful in group rooms where you do not
want the bot to respond to every message. When enabled:

- The bot only processes messages containing its user ID (e.g.,
  `@mybot:example.com`)
- DM rooms can be added to `allowed_without_mention` so the bot
  always responds there
- The mention text is stripped from the message body before passing it
  to the AI

### Example: Full Matrix Setup

```yaml
agent:
  name: "clawdbot"
  workspace: "~/Documents/clawdbot"
  identity_files:
    - SOUL.md
    - IDENTITY.md

ai:
  model: "opus"

channels:
  matrix:
    enabled: true
    homeserver: "https://matrix.notsuspicious.net"
    user_id: "@clawdbot:matrix.notsuspicious.net"
    access_token_file: "~/.libreclaw/credentials/matrix_credentials.json"
    rooms:
      - room_id: "!publicroom:matrix.notsuspicious.net"
      - room_id: "!devroom:matrix.notsuspicious.net"
        routing_profile: "eco"         # save costs in dev room
    require_mention: true
    reply_context_limit: 500
    allowed_without_mention:
      - "!dm-room:matrix.notsuspicious.net"
  local:
    enabled: false

session:
  max_sessions: 10
  timeout_minutes: 30
  persist_dir: "~/.libreclaw/sessions"
```

## Email Channel

The email channel connects to an IMAP server to receive emails and an
SMTP server to send AI responses. It provides a unified messaging
interface for email-based workflows.

### Prerequisites

1. An IMAP-enabled email account (Gmail, Outlook, self-hosted, etc.)
2. An SMTP-enabled email account (usually the same provider)
3. App-specific passwords or regular credentials (depending on provider)

### Credentials File Format

Create JSON files for IMAP and SMTP credentials:

```json
/* ~/.libreclaw/credentials/imap_credentials.json */
{
  "username": "mybot@gmail.com",
  "password": "app-specific-password"
}

/* ~/.libreclaw/credentials/smtp_credentials.json */
{
  "username": "mybot@gmail.com",
  "password": "app-specific-password"
}
```

For Gmail, you'll need to use an [App Password](https://support.google.com/accounts/answer/185833).
For other providers, use regular credentials or generate an app-specific password.

### Security: Sender Allowlist

**CRITICAL**: The email channel requires an `allowed_senders` configuration.
Only emails from senders matching these patterns are processed. This
prevents prompt injection from unknown senders.

```yaml
channels:
  email:
    allowed_senders:
      - "@company.com"        # matches anyone@company.com
      - "alerts@github.com"   # specific address
```

### Configuration

```yaml
channels:
  email:
    enabled: true
    
    # IMAP (receive emails)
    imap_host: "imap.gmail.com"
    imap_port: 993
    imap_credentials_file: "~/.libreclaw/credentials/imap_credentials.json"
    folders:
      - "INBOX"
    poll_interval_seconds: 30
    
    # SMTP (send responses)
    smtp_host: "smtp.gmail.com"
    smtp_port: 587
    smtp_credentials_file: "~/.libreclaw/credentials/smtp_credentials.json"
    from_address: "mybot@gmail.com"
    
    # Reply routing
    # Options: off, reply-to-sender, fixed-address
    reply_mode: "reply-to-sender"
    # output_address: "inbox@company.com"  # only for fixed-address mode
    
    # Security (REQUIRED)
    allowed_senders:
      - "@company.com"
    
    # Optional
    attachment_dir: "attachments"
    max_email_size: 10485760
    html_handling: "raw-text"
    # html_converter_command: "w3m -T text/html"

    # Thread replies: prepend "Re:" to subject, quote original body, set threading headers
    # thread_replies: false
```

### Configuration Options

| Key | Type | Required | Default | Description |
|-----|------|----------|---------|-------------|
| `enabled` | boolean | no | `false` | Enable the email channel |
| `imap_host` | string | yes (if enabled) | — | IMAP server hostname |
| `imap_port` | integer | no | `993` | IMAP server port |
| `imap_credentials_file` | string | yes (if enabled) | — | Path to IMAP credentials JSON |
| `folders` | list | no | `["INBOX"]` | IMAP folders to monitor |
| `poll_interval_seconds` | integer | no | `30` | Polling interval for folders |
| `smtp_host` | string | yes (if enabled) | — | SMTP server hostname |
| `smtp_port` | integer | no | `587` | SMTP server port |
| `smtp_credentials_file` | string | yes (if enabled) | — | Path to SMTP credentials JSON |
| `from_address` | string | yes (if enabled) | — | Email address to send from |
| `reply_mode` | string | no | `reply-to-sender` | How to route AI responses: `off`, `reply-to-sender`, `fixed-address` |
| `output_address` | string | no | — | Fixed address for responses (when reply_mode=`fixed-address`) |
| `allowed_senders` | list | **yes** | — | Allowed sender patterns (domain prefixes or full addresses) |
| `attachment_dir` | string | no | `attachments` | Directory for saved attachments |
| `max_email_size` | integer | no | `10485760` | Maximum email size in bytes |
| `html_handling` | string | no | `raw-text` | How to handle HTML: `raw-text`, `raw-html`, `convert` |
| `html_converter_command` | string | no | — | Command for HTML conversion (e.g., `w3m -T text/html`) |
| `thread_replies` | boolean | no | `false` | When enabled, replies prepend "Re:" to the original subject, quote the original email body below the AI response, and add `In-Reply-To` / `References` headers so mail clients group messages into threads |

### How It Works

1. **Receiving emails**: The channel connects to the IMAP server and
   monitors the configured folders for new messages. It uses IDLE when
   available, falling back to polling at the configured interval.

2. **Security filtering**: Only emails from senders matching
   `allowed_senders` are processed. This is critical for preventing
   prompt injection attacks.

3. **Email parsing**: The email subject becomes message context, and
   the body (processed according to `html_handling`) becomes the message
   content passed to the AI.

4. **Sending responses**: Based on `reply_mode`:
   - `off`: No responses sent (listen-only)
   - `reply-to-sender`: Reply to the original sender (only if they are
     in `allowed_senders`)
   - `fixed-address`: Always reply to `output_address`

5. **Attachments**: Email attachments are downloaded and saved to the
   configured `attachment_dir` (relative to the workspace).

6. **Thread replies** (when `thread_replies: true`): The channel fetches
   the original email body alongside the headers. When replying, the
   subject is prefixed with "Re:" (unless already present), the original
   body is quoted below the AI response with a separator line, and the
   outgoing email includes `In-Reply-To` and `References` headers pointing
   to the original `Message-ID`. This lets mail clients (Thunderbird,
   Apple Mail, Gmail, etc.) group messages into conversations.

### HTML Handling

| Mode | Behavior |
|------|----------|
| `raw-text` | Strip all HTML tags, keep plain text |
| `raw-html` | Keep original HTML (passed to AI as-is) |
| `convert` | Pipe HTML through `html_converter_command` |

For `convert` mode, the HTML is piped to stdin of the configured command,
and stdout is used as the plain text result. Example with w3m:

```yaml
html_handling: "convert"
html_converter_command: "w3m -T text/html"
```

If the command fails or is not configured, it falls back to `raw-text`.

### Session Keys

Emails are routed to AI sessions using the following key format:

```
email:folder:sender
```

For example:
- `email:INBOX:alice@company.com` - email from Alice in INBOX
- `email:INBOX:newsletter@reddit.com` - newsletter in INBOX

## Channel Interface

Both built-in channels implement the `LcChannel` GInterface. If you
need a channel for a different protocol (IRC, Discord, Slack, etc.),
you can implement one as a [plugin](plugins.md).

The interface requires:
- `get_id` / `get_display_name` -- identification
- `is_connected` -- connection state query
- `connect_async` / `disconnect_async` -- lifecycle
- `send_message_async` -- outbound message delivery
- `"message-received"` signal emission for inbound messages

See `src/channel/lc-channel.h` for the full interface definition and
`src/channel/lc-local-channel.c` for the simplest implementation
reference.
