# REST API

LibreClaw includes a built-in REST API for programmatic access to all
subsystems. It is designed for external integrations such as Home Assistant,
monitoring dashboards, automation scripts, and custom tooling.

The API server runs on its own port, authenticates via bearer tokens, and
enforces scoped permissions per key.

## Quick Start (REST API)

For programmatic access to the REST API from any language, use the raw HTTP endpoints below.

For a more convenient C client library and CLI wrapper, see the [Client Library and CLI Guide](client.md).

### Quick Start (Raw HTTP)

1. Enable the API in your config:

```yaml
api:
  enabled: true
  port: 8081
  bind_address: "127.0.0.1"
  credentials_file: "~/.libreclaw/api-credentials.yaml"
  aliases:
    - name: "main"
      channel: "matrix"
      room: "!roomid:server.com"
```

2. Create a credentials file at `~/.libreclaw/api-credentials.yaml`:

```yaml
keys:
  - name: "homeassistant"
    key: "your-secret-token-here"
    scopes: ["send", "read"]
    rate_limit: "60/min"
    allowed_ips: ["192.168.1.0/24"]

  - name: "admin"
    key: "admin-secret-here"
    scopes: ["*"]
```

3. Test it:

```bash
# Health check (no auth required)
curl http://localhost:8081/health

# Authenticated request
curl -H "Authorization: Bearer your-secret-token-here" \
     http://localhost:8081/api/v1/status
```

## Authentication

All `/api/v1/` endpoints require a bearer token. Provide it via:

- **Authorization header** (preferred): `Authorization: Bearer <token>`
- **Query parameter** (fallback): `?token=<token>`

Unauthenticated requests receive a `401` response.

## Scopes

Each API key has a list of scopes that control access. The wildcard `*`
grants access to everything.

| Scope | Endpoints |
|-------|-----------|
| `read` | GET status, stats, channels, sessions, messages, cron, aliases, events |
| `send` | POST send, typing |
| `broadcast` | POST broadcast |
| `inject` | POST inject |
| `sessions.manage` | DELETE session history |
| `cron.run` | POST trigger cron jobs |
| `aliases.manage` | POST/PUT/DELETE alias CRUD |
| `metrics` | GET Prometheus metrics |
| `admin` | POST config reload |
| `bridge.read` | GET bridge tool registry (`/api/v1/bridge/tools`) — `read` also accepted |
| `bridge.invoke` | POST `/api/v1/bridge/tools/call` to invoke a bridge tool |
| `bridge` | Authenticate a bridge WSS connection (see [bridge.md](bridge.md)) |
| `*` | All of the above |

## Rate Limiting

Keys can have an optional `rate_limit` in the format `<count>/<window>`:

- `60/min` — 60 requests per minute
- `1000/hour` — 1000 requests per hour
- `10/sec` — 10 requests per second

When exceeded, the API returns `429 Too Many Requests` with a
`Retry-After` header.

## IP Allowlist

Keys can restrict access to specific IP ranges using CIDR notation:

```yaml
allowed_ips: ["192.168.1.0/24", "10.0.0.0/8"]
```

Requests from disallowed IPs receive a `403 Forbidden` response.

## Aliases

Aliases provide named shortcuts for channel+room pairs, so you don't need
to remember room IDs:

```yaml
aliases:
  - name: "main"
    channel: "matrix"
    room: "!abc123:server.com"
  - name: "alerts"
    channel: "email"
```

Use alias names in send/inject/broadcast requests instead of raw
channel+room IDs.

## Endpoints

### Unauthenticated

#### `GET /health`

Liveness probe. Always returns 200.

```json
{"status": "ok"}
```

#### `GET /ready`

Readiness probe. Returns whether all channels are connected.

```json
{"ready": true}
```

### Read Scope

#### `GET /api/v1/status`

Overview of the running instance.

```json
{
  "version": "0.14.3",
  "uptime_seconds": 3600,
  "sessions": 5,
  "channels": 3,
  "messages_in_flight": 2
}
```

#### `GET /api/v1/stats`

Detailed statistics breakdown.

```json
{
  "sessions": {
    "total": 5,
    "active": 3,
    "idle": 2
  },
  "channels": {
    "total": 3,
    "connected": 3
  },
  "messages": {
    "in_flight": 2,
    "total_processed": 1234
  },
  "database": {
    "provider": "sqlite"
  }
}
```

#### `GET /api/v1/channels`

List all channels with their connection state.

```json
{
  "channels": [
    {
      "id": "matrix",
      "type": "matrix",
      "connected": true,
      "health": "healthy"
    }
  ]
}
```

#### `GET /api/v1/sessions`

List all active sessions.

```json
{
  "sessions": [
    {
      "key": "matrix|!room:server|@user:server",
      "state": "ready",
      "model": "claude-sonnet-4-20250514",
      "queue_length": 0,
      "last_activity": "2026-02-28T12:00:00Z"
    }
  ]
}
```

#### `GET /api/v1/sessions/{key}`

Single session detail. URL-encode the session key.

#### `GET /api/v1/messages`

List in-flight messages.

```json
{
  "messages": [
    {
      "id": "msg-123",
      "session_key": "matrix|!room:server|@user:server",
      "state": "processing",
      "age_seconds": 5
    }
  ]
}
```

#### `GET /api/v1/cron`

List cron jobs.

```json
{
  "jobs": [
    {
      "name": "daily-report",
      "schedule": "0 9 * * *",
      "last_run": "2026-02-28T09:00:00Z",
      "next_run": "2026-03-01T09:00:00Z"
    }
  ]
}
```

#### `GET /api/v1/aliases`

List all configured aliases.

```json
{
  "aliases": [
    {
      "name": "main",
      "channel": "matrix",
      "room": "!abc123:server.com"
    }
  ]
}
```

#### `GET /api/v1/aliases/{name}`

Single alias detail.

#### `GET /api/v1/events`

Server-Sent Events stream. Receives real-time events as they occur:

```
event: message
data: {"channel":"matrix","room":"!room:server","sender":"@user:server","body":"hello"}

event: session
data: {"key":"...","state":"ready"}
```

Connect with:
```bash
curl -N -H "Authorization: Bearer token" \
     http://localhost:8081/api/v1/events
```

### Send Scope

#### `POST /api/v1/send`

Send a message to a channel via alias or explicit channel+room.

**Request:**
```json
{
  "alias": "main",
  "message": "Hello from the API!",
  "send_at": "2026-02-28T15:00:00Z"
}
```

Or without alias:
```json
{
  "channel": "matrix",
  "room": "!room:server.com",
  "message": "Hello!"
}
```

The optional `send_at` field schedules the message for later delivery
(ISO 8601 format).

**Response:**
```json
{"status": "sent"}
```

Or for scheduled messages:
```json
{"status": "scheduled", "send_at": "2026-02-28T15:00:00Z"}
```

#### `POST /api/v1/channels/{alias}/typing`

Send a typing indicator.

```json
{"timeout_ms": 5000}
```

### Broadcast Scope

#### `POST /api/v1/broadcast`

Send a message to multiple aliases.

**Request:**
```json
{
  "aliases": ["main", "alerts", "dm"],
  "message": "System maintenance in 30 minutes"
}
```

**Response:**
```json
{
  "sent": 3,
  "failed": 0,
  "results": [
    {"alias": "main", "status": "sent"},
    {"alias": "alerts", "status": "sent"},
    {"alias": "dm", "status": "sent"}
  ]
}
```

### Inject Scope

#### `POST /api/v1/inject`

Submit a message for AI processing. The AI response is returned
synchronously (the HTTP connection is held open until the AI responds).

**Request:**
```json
{
  "alias": "main",
  "message": "What's the weather like?",
  "sender": "api-user"
}
```

**Response:**
```json
{
  "status": "ok",
  "response": "I don't have access to weather data, but..."
}
```

### Sessions.manage Scope

#### `DELETE /api/v1/sessions/{key}/history`

Archive a session's conversation history.

```json
{"status": "archived"}
```

### Cron.run Scope

#### `POST /api/v1/cron/{name}/run`

Manually trigger a cron job.

```json
{"status": "triggered", "job": "daily-report"}
```

### Aliases.manage Scope

#### `POST /api/v1/aliases`

Create a new runtime alias.

**Request:**
```json
{
  "name": "new-room",
  "channel": "matrix",
  "room": "!newroom:server.com"
}
```

#### `PUT /api/v1/aliases/{name}`

Update an existing alias.

**Request:**
```json
{
  "channel": "matrix",
  "room": "!updated:server.com"
}
```

#### `DELETE /api/v1/aliases/{name}`

Delete an alias.

```json
{"status": "deleted"}
```

### Bridge.read Scope (Since 0.21.0)

#### `GET /api/v1/bridge/tools`

Lists every tool exposed by every currently connected agent bridge.
Tool names are namespaced as `<bridge-id>__<endpoint-id>__<tool>`
to avoid collisions across bridges.

```json
{
  "tools": [
    {
      "name": "bridge:cmacs-zach:1__cmacs__cmacs-eval",
      "bridge_id": "bridge:cmacs-zach:1",
      "endpoint_id": "cmacs",
      "description": "Evaluate an Elisp form",
      "input_schema": {"type": "object", "properties": {"form": {"type": "string"}}}
    }
  ]
}
```

Accepts `bridge.read` or `read`.  The `read` fallback keeps existing
read-only keys working without an upgrade.

### Bridge.invoke Scope (Since 0.21.0)

#### `POST /api/v1/bridge/tools/call`

Invoke a tool returned by the listing endpoint.  The response is the
raw JSON-RPC envelope returned by the remote MCP server — the
libreclaw-bridge-mcp shim is what unwraps `result.content[]` into
MCP text blocks for stdio clients.

Request:

```json
{
  "name": "bridge:cmacs-zach:1__cmacs__cmacs-eval",
  "arguments": {"form": "(+ 1 2)"}
}
```

Response:

```json
{
  "jsonrpc": "2.0",
  "id": "api-12345",
  "result": {
    "content": [{"type": "text", "text": "3"}]
  }
}
```

A JSON-RPC error returned by the remote tool comes back as the
`error` member of the envelope; transport-level failures (unknown
bridge, bridge disconnected, body unparseable) come back as a normal
HTTP error response with `{"error": "..."}`.

See [bridge.md](bridge.md) for the full bridge subsystem doc and the
`libreclaw-bridge-mcp` shim that wraps these endpoints into a stdio
MCP server suitable for Claude Code's `.mcp.json`.

### Metrics Scope

#### `GET /api/v1/metrics`

Prometheus text exposition format.

```
# HELP libreclaw_uptime_seconds Uptime in seconds
# TYPE libreclaw_uptime_seconds gauge
libreclaw_uptime_seconds 3600
# HELP libreclaw_sessions_active Active session count
# TYPE libreclaw_sessions_active gauge
libreclaw_sessions_active 5
# HELP libreclaw_messages_in_flight Messages currently being processed
# TYPE libreclaw_messages_in_flight gauge
libreclaw_messages_in_flight 2
# HELP libreclaw_api_requests_total Total API requests served
# TYPE libreclaw_api_requests_total counter
libreclaw_api_requests_total 1234
```

### Admin Scope

#### `POST /api/v1/reload`

Hot-reload the configuration file.

```json
{"status": "reloaded"}
```

## Error Responses

All errors return JSON with an `error` field:

```json
{"error": "Authentication required"}
```

| Status | Meaning |
|--------|---------|
| 400 | Bad request (missing/invalid fields) |
| 401 | Authentication required or invalid token |
| 403 | Insufficient scope or IP not allowed |
| 404 | Endpoint or resource not found |
| 429 | Rate limit exceeded |
| 500 | Internal server error |

## Request Headers

| Header | Purpose |
|--------|---------|
| `Authorization` | Bearer token authentication |
| `X-Request-Id` | Optional request ID (echoed back in response) |
| `Content-Type` | `application/json` for POST/PUT bodies |

## CORS

The API supports CORS preflight requests (`OPTIONS`) and sets the
following headers:

- `Access-Control-Allow-Origin: *`
- `Access-Control-Allow-Methods: GET, POST, PUT, DELETE, OPTIONS`
- `Access-Control-Allow-Headers: Authorization, Content-Type, X-Request-Id`

## Audit Logging

All authenticated requests are logged to the audit trail with:

- Key name (never the secret)
- Request path
- HTTP method
- Response status
- Request ID (if provided)

## CLI Client Wrapper

For convenience, LibreClaw includes a standalone `libreclaw_client` command-line binary that wraps the REST API. This eliminates the need to manually construct HTTP requests or parse JSON.

See the [Client Library and CLI Guide](client.md) for full documentation of:
- **CLI binary** — all subcommands with examples
- **Configuration file** — `~/.libreclaw/client.yaml` for defaults
- **C library** — `liblc-client-1.0` GObject bindings for programmatic access
- **Async/streaming** — handling fire-and-forget operations and server-sent events

Quick example:
```bash
libreclaw_client send -m "Hello from the CLI"
libreclaw_client inject -m "What time is it?" --reply-alias dm
libreclaw_client status
```
