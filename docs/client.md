# Client Library and CLI

LibreClaw provides a minimal, standalone C client library (`liblc-client-1.0`) and command-line binary (`libreclaw_client`) for programmatic access to the REST API.

The client has **no dependencies** on the main LibreClaw library. It only requires `glib-2.0`, `gobject-2.0`, `gio-2.0`, `libsoup-3.0`, and `json-glib-1.0`.

## Building the Client

The client library and binary build independently:

```bash
# Build ONLY the client (standalone, no main library deps)
make client

# Build the client library
make client-lib

# Build the client CLI binary
make client-binary

# Run client tests
make test-client
```

Output binaries:
- `build/release/liblc-client-1.0.a` — static library
- `build/release/libreclaw_client` — CLI binary

## Configuration File

The `libreclaw_client` CLI reads configuration from `~/.libreclaw/client.yaml` to set default values. This allows you to avoid typing `--url` and `--key` every time.

### Create a Config File

```yaml
# ~/.libreclaw/client.yaml
url: http://127.0.0.1:8081
key: your-secret-api-key-here
alias: main
reply_alias: main
```

### Configuration Fields

| Field | Type | Description | Example |
|-------|------|-------------|---------|
| `url` | string | Base URL of the LibreClaw REST API server | `http://127.0.0.1:8081` |
| `key` | string | API key (bearer token) | `secrettoken123` |
| `alias` | string | Default alias for send/inject commands | `main` |
| `reply_alias` | string | Default reply alias for async inject responses | `dm` |

### Configuration Priority

Settings are resolved in this order (highest to lowest priority):

1. **CLI flags** — explicit `--url`, `--key`, etc.
2. **Environment variables** — `LIBRECLAW_API_URL`, `LIBRECLAW_API_KEY`
3. **Config file** — `~/.libreclaw/client.yaml`
4. **Built-in defaults** — `http://127.0.0.1:8081`, no key

Example resolution:
```bash
# This uses the CLI --key value, config file --url, then default
LIBRECLAW_API_URL=http://custom:8081 ./build/release/libreclaw_client \
    -k mykey status

# Results in: url=http://custom:8081, key=mykey
```

## CLI Binary Usage

### Global Options

```
libreclaw_client [OPTIONS] <command> [command-options]
```

| Option | Env Variable | Config Key | Description |
|--------|--------------|-----------|-------------|
| `-u, --url URL` | `LIBRECLAW_API_URL` | `url` | Base URL (default: http://127.0.0.1:8081) |
| `-k, --key KEY` | `LIBRECLAW_API_KEY` | `key` | API key (bearer token) |
| `-j, --json` | — | — | Raw JSON output (no pretty-printing) |
| `-V, --version` | — | — | Print version |
| `-h, --help` | — | — | Show help |

### Help System

```bash
libreclaw_client --help              # Show main help with command list
libreclaw_client <command> --help    # Show help for specific command
```

Each command includes a summary, description, and usage examples.

### Commands

#### Status and Health

**`health`** — Liveness check (no auth required)
```bash
libreclaw_client health
# Output: {"status": "ok"}
```

**`ready`** — Readiness check (all channels connected?)
```bash
libreclaw_client ready
# Output: {"ready": true}
```

**`status`** — Get running instance status
```bash
libreclaw_client status
```

**`stats`** — Get detailed statistics
```bash
libreclaw_client stats
```

#### Channels and Sessions

**`channels`** — List all channels with connection state
```bash
libreclaw_client channels
```

**`sessions`** — List all active sessions
```bash
libreclaw_client sessions
```

**`session <key>`** — Get details for a single session
```bash
libreclaw_client session "matrix|!room:server|@user:server"
```

**`session-clear <key>`** — Archive a session's conversation history
```bash
libreclaw_client session-clear "matrix|!room:server|@user:server"
```

**`messages`** — List in-flight messages
```bash
libreclaw_client messages
```

#### Messaging

**`send`** — Send a message to a channel
```bash
# Using alias from config
libreclaw_client send -m "Hello there!"

# Using explicit alias
libreclaw_client send --alias main -m "Hello there!"

# Using channel + room (no alias)
libreclaw_client send --channel matrix --room "!abc:server" -m "Hello!"

# Schedule for later (ISO 8601)
libreclaw_client send -m "Reminder" --send-at "2026-02-28T15:00:00Z"
```

**`broadcast`** — Send to multiple aliases
```bash
libreclaw_client broadcast --aliases main,alerts,dm -m "System maintenance in 30 min"
```

**`inject`** — Send a message for AI processing
```bash
# Synchronous: block until AI responds
libreclaw_client inject -m "What's the weather?" --alias main

# Asynchronous: return immediately, route response to another alias
libreclaw_client inject -m "What's the weather?" \
    --alias main --reply-alias dm

# With explicit channel + room
libreclaw_client inject --channel matrix --room "!xyz:server" \
    -m "Hello" --sender api-user
```

**`typing <alias>`** — Send a typing indicator
```bash
libreclaw_client typing main --timeout-ms 5000
```

#### Aliases

**`aliases`** — List all configured aliases
```bash
libreclaw_client aliases
```

**`alias <name>`** — Get details for a single alias
```bash
libreclaw_client alias main
```

**`alias-create`** — Create a new runtime alias
```bash
libreclaw_client alias-create --name newroom \
    --channel matrix --room "!newroom:server"
```

**`alias-update <name>`** — Update an existing alias
```bash
libreclaw_client alias-update main \
    --channel matrix --room "!updated:server"
```

**`alias-delete <name>`** — Delete an alias
```bash
libreclaw_client alias-delete newroom
```

#### Cron Jobs

**`cron`** — List all cron jobs
```bash
libreclaw_client cron
```

**`cron-run <name>`** — Manually trigger a cron job
```bash
libreclaw_client cron-run daily-report
```

#### Real-Time Events

**`events`** — Connect to server-sent events stream (blocks until disconnected)
```bash
libreclaw_client events
# Streams events as they occur:
# event: message
# data: {"channel":"matrix","room":"!room:server",...}
```

#### Metrics and Admin

**`metrics`** — Get Prometheus-format metrics
```bash
libreclaw_client metrics
# Output: Prometheus text exposition format
```

**`reload`** — Hot-reload the server config
```bash
libreclaw_client reload
```

#### MCP Server

**`mcp`** — Start an MCP stdio server for AI assistants
```bash
libreclaw_client mcp
```

This makes the client's functionality available to Claude Code, OpenCode, and other AI tools via the Model Context Protocol.

## Library Usage (C API)

The `liblc-client-1.0` library provides GObject-based bindings for all endpoints.

### Header Files

```c
#include <lc-client.h>
#include <lc-client-error.h>
```

### Creating a Client

```c
LcClient *client = lc_client_new("http://127.0.0.1:8081", "mytoken");
g_object_set(client, "timeout", 30, NULL);
```

### Properties

| Property | Type | Writable | Description |
|----------|------|----------|-------------|
| `base-url` | string | CONSTRUCT_ONLY | Server URL |
| `api-key` | string | YES | Bearer token |
| `timeout` | uint | YES | Request timeout in seconds (default: 30) |

### Synchronous Calls

All endpoints have synchronous variants:

```c
GError *error = NULL;
JsonNode *result = lc_client_get_status(client, &error);
if (error) {
    g_warning("Error: %s", error->message);
    g_error_free(error);
} else {
    /* Use result */
    json_node_free(result);
}
```

### Asynchronous Calls

Every endpoint has `_async()` and `_finish()` variants for non-blocking operations:

```c
static void
on_status_ready(GObject *source, GAsyncResult *res, gpointer user_data)
{
    LcClient *client = LC_CLIENT(source);
    GError *error = NULL;
    JsonNode *result = lc_client_get_status_finish(client, res, &error);
    if (error) {
        g_warning("Error: %s", error->message);
        g_error_free(error);
    } else {
        /* Use result */
        json_node_free(result);
    }
}

/* Start async call */
lc_client_get_status_async(client, NULL, on_status_ready, NULL);
```

### Common Endpoint Methods

**Read (return JsonNode*)**
- `lc_client_health()` / `lc_client_health_async()`
- `lc_client_ready()` / `lc_client_ready_async()`
- `lc_client_get_status()` / `lc_client_get_status_async()`
- `lc_client_get_stats()` / `lc_client_get_stats_async()`
- `lc_client_list_channels()` / `lc_client_list_channels_async()`
- `lc_client_list_sessions()` / `lc_client_list_sessions_async()`
- `lc_client_get_session()` / `lc_client_get_session_async()`
- `lc_client_list_messages()` / `lc_client_list_messages_async()`
- `lc_client_list_cron_jobs()` / `lc_client_list_cron_jobs_async()`
- `lc_client_list_aliases()` / `lc_client_list_aliases_async()`
- `lc_client_get_alias()` / `lc_client_get_alias_async()`

**Write (return gboolean)**
- `lc_client_send()` / `lc_client_send_async()`
- `lc_client_create_alias()` / `lc_client_create_alias_async()`
- `lc_client_update_alias()` / `lc_client_update_alias_async()`
- `lc_client_delete_alias()` / `lc_client_delete_alias_async()`
- `lc_client_delete_session_history()` / `lc_client_delete_session_history_async()`
- `lc_client_run_cron_job()` / `lc_client_run_cron_job_async()`
- `lc_client_set_typing()` / `lc_client_set_typing_async()`
- `lc_client_reload()` / `lc_client_reload_async()`

**Fire-and-Forget**
- `lc_client_inject()` / `lc_client_inject_async()` — with optional `reply_alias`
- `lc_client_broadcast()` / `lc_client_broadcast_async()`

**Streaming**
- `lc_client_get_metrics()` — returns plain text (gchar*)
- `lc_client_connect_events()` — emits `sse-event` and `sse-error` signals
- `lc_client_disconnect_events()`
- `lc_client_is_events_connected()` → gboolean

### Signals

#### `sse-event`

Emitted when an event arrives from the server-sent events stream:

```c
g_signal_connect(client, "sse-event",
                 G_CALLBACK(on_sse_event), NULL);

static void
on_sse_event(LcClient *client, gchar *event_type, JsonNode *data,
             gpointer user_data)
{
    g_message("Event: %s", event_type);
    /* Use data */
}
```

#### `sse-error`

Emitted when the SSE connection encounters an error:

```c
g_signal_connect(client, "sse-error",
                 G_CALLBACK(on_sse_error), NULL);

static void
on_sse_error(LcClient *client, GError *error, gpointer user_data)
{
    g_warning("SSE Error: %s", error->message);
}
```

### Error Handling

The client uses the `LC_CLIENT_ERROR` domain:

```c
#define LC_CLIENT_ERROR (lc_client_error_quark())

typedef enum {
    LC_CLIENT_ERROR_CONNECTION,     /* Can't reach server */
    LC_CLIENT_ERROR_AUTH,           /* 401 Unauthorized */
    LC_CLIENT_ERROR_FORBIDDEN,      /* 403 Forbidden (scope/IP) */
    LC_CLIENT_ERROR_NOT_FOUND,      /* 404 Not found */
    LC_CLIENT_ERROR_BAD_REQUEST,    /* 400 Bad request */
    LC_CLIENT_ERROR_RATE_LIMITED,   /* 429 Rate limited */
    LC_CLIENT_ERROR_SERVER,         /* 5xx Server error */
    LC_CLIENT_ERROR_PARSE           /* JSON parse failure */
} LcClientError;
```

## Examples

### Quick Query from CLI

```bash
# Set up config once
mkdir -p ~/.libreclaw
cat > ~/.libreclaw/client.yaml << EOF
url: http://127.0.0.1:8081
key: mytoken
alias: main
reply_alias: main
EOF

# Quick queries
libreclaw_client status
libreclaw_client stats
libreclaw_client channels

# Send a message
libreclaw_client send -m "Hello, this is a test"

# Send with AI processing
libreclaw_client inject -m "What time is it?" --reply-alias main
```

### Integration with Home Automation

```bash
#!/bin/bash
# Send a notification to LibreClaw
libreclaw_client -u http://192.168.1.100:8081 \
                 -k $LIBRECLAW_API_KEY \
                 send -m "Motion detected at front door" --alias alerts
```

### Programmatic Library Usage

```c
#include <glib.h>
#include <lc-client.h>

int main(void) {
    g_autoptr(LcClient) client = lc_client_new(
        "http://127.0.0.1:8081", "mytoken");

    GError *error = NULL;
    g_autoptr(JsonNode) stats = lc_client_get_stats(client, &error);

    if (error) {
        g_printerr("Error: %s\n", error->message);
        return 1;
    }

    JsonObject *obj = json_node_get_object(stats);
    gint active_sessions = json_object_get_int_member(obj, "active");
    g_print("Active sessions: %d\n", active_sessions);

    return 0;
}
```

Build with:
```bash
gcc -o myapp myapp.c `pkg-config --cflags --libs glib-2.0 gobject-2.0 json-glib-1.0 liblc-client-1.0`
```

## Linking with the Client Library

If you're building standalone C code against `liblc-client-1.0`:

```makefile
CLIENT_CFLAGS := $(shell pkg-config --cflags glib-2.0 gobject-2.0 json-glib-1.0 liblc-client-1.0)
CLIENT_LDFLAGS := $(shell pkg-config --libs glib-2.0 gobject-2.0 json-glib-1.0 liblc-client-1.0)

myapp: myapp.c
	gcc -o myapp myapp.c $(CLIENT_CFLAGS) $(CLIENT_LDFLAGS)
```

## Comparing Approaches

| Approach | Pros | Cons | When to Use |
|----------|------|------|------------|
| REST API (curl) | Simple, language-agnostic | Manual HTTP, JSON parsing | Quick one-offs, shell scripts |
| CLI binary | Easy to script, built-in help | Less flexible, overhead per call | Automation, CI/CD, simple tasks |
| C library | Type-safe, efficient, async | GLib/GObject learning curve | Embedded use, performance-critical |

## Troubleshooting

### `HTTP 401: Invalid or missing API key`

The server rejected your authentication. Check:
- `-k` flag is set and correct
- `LIBRECLAW_API_KEY` env var is set (if using config)
- Key is not expired or revoked
- Server's credentials file is valid

### `HTTP 400: Must specify alias or channel`

For send/inject commands, provide either:
- `--alias <name>` (uses alias from config), or
- `--channel <ch> --room <room>` (explicit values)

### `HTTP 404: Not found`

The endpoint doesn't exist. Check:
- Command name is spelled correctly
- Server version supports the endpoint
- Run `libreclaw_client --help` to see available commands

### `Timeout waiting for response`

The server took too long to respond. Try:
- Increase timeout: `--timeout <seconds>` (if supported)
- Check server logs: `journalctl --user -u libreclaw -f`
- For `inject` with AI processing, use `--reply-alias` for async mode

## See Also

- [REST API Documentation](api.md) — full endpoint reference
- [Getting Started](getting-started.md) — server setup and configuration
- [Configuration Reference](configuration.md) — server-side config options
