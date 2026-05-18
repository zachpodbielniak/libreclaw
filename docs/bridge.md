# Bridge Subsystem

Added in **libreclaw 0.21.0**.

The bridge subsystem lets a libreclaw server expose a generic
"agent bridge" endpoint that remote tool hosts can dial in to.  The
connection is a single full-duplex WebSocket carrying three
multiplexed planes — chat, control, and MCP — so the remote host
appears in the channel registry as a first-class chat channel **and**
exposes MCP endpoints whose tools the server can invoke.

Cmacs is the first consumer (its "libreclaw-remote" mode), but the
bridge is fully tool-host-agnostic — any process that speaks the
wire protocol can connect.

## Why a bridge?

LibreClaw already federates chat (Matrix, email, webhook, local) into
sessions that drive an LLM.  But the LLM frequently wants to call
*tools* that live in the user's editor or workstation — opening a
file, screenshotting a frame, running a query.  Without the bridge
the LLM and the tools must run in the same process.

The bridge inverts that constraint: the libreclaw server stays in
the cloud / VM / homelab, while the editor / workstation dials out
and offers its local MCP tool surface back across the same connection.
The server can then route tool calls to the right host without
opening any inbound ports on the user's machine.

## Architecture

```
[ libreclaw server (cloud)         ]              [ tool host (e.g. cmacs) ]

 LcBridgeServer   (libsoup3)  ←─── WSS ───→  LcBridgeClient
   ↓ on accept                                   ↓ per endpoint
 LcBridgeChannel  (impl LcChannel +              McpServer
                   LcBridge)                    (tools/resources/prompts
   ↓                                             registered locally)
 LcChannelManager (existing)                     ↓
   ↓                                             McpMuxTransport
 LcSession / ai-glib ←  LcBridgeToolRegistry          ↑
                        aggregates all              both sides use the
                        bridge tools                same wire frames
```

Both endpoints use `McpMuxTransport` from mcp-glib.  On the server
side the transport is fed by the bridge channel; on the client side
it's fed by the bridge client.  In between is a flat WebSocket
carrying our envelope.

## Wire protocol (v1)

Each frame is a single WebSocket text message containing one JSON
envelope.  The codec is in `lc-bridge-proto.{h,c}` and is pure-
function (no GObject), so both sides share it.

### Envelope

```json
{ "v": 1, "kind": "<kind>", "id": "<corr?>", "payload": { ... } }
```

| Field     | Type   | Required | Notes                                              |
|-----------|--------|----------|----------------------------------------------------|
| `v`       | int    | yes      | Protocol major version.  Must be `1` for v1.       |
| `kind`    | string | yes      | One of the kinds below; unknown kinds are ignored. |
| `id`      | string | no       | Correlation id for request/response pairs.         |
| `payload` | object | no       | Kind-specific body.                                |

Receivers must **tolerate unknown fields** at the top level for
forward compatibility.  A non-string `id` or non-object `payload`
surfaces as absent rather than triggering a decode error — the
codec is deliberately lenient on receive and strict on emit.

### Kind matrix

| Plane     | Kind                          | Direction | Purpose                                        |
|-----------|-------------------------------|-----------|------------------------------------------------|
| control.* | `control.hello`               | C → S     | Initial handshake (capabilities + endpoints)   |
|           | `control.welcome`             | S → C     | Reply to hello (bridge id, server caps)        |
|           | `control.ping` / `pong`       | both      | Keepalive                                      |
|           | `control.bye`                 | both      | Clean shutdown intent                          |
|           | `control.error`               | both      | Protocol-level error (`{code, message}`)       |
| chat.*    | `chat.message_in`             | S → C     | Deliver an inbound chat message to the host    |
|           | `chat.message_out`            | C → S     | Host posts a chat message                      |
|           | `chat.typing`                 | both      | Typing indicator                               |
|           | `chat.room.add` / `room.remove` | S → C   | Room membership churn                          |
| mcp.*     | `mcp.request`                 | both      | JSON-RPC request directed at a named endpoint  |
|           | `mcp.response`                | both      | JSON-RPC response                              |
|           | `mcp.notify`                  | both      | JSON-RPC notification                          |
|           | `mcp.endpoints_changed`       | C → S     | Host re-broadcasts its endpoint roster         |

### MCP frame payload

```json
{
  "endpoint": "<name>",
  "frame": { /* raw JSON-RPC body */ }
}
```

The `endpoint` field selects one of the named MCP servers the host
exposes — a single bridge connection multiplexes any number.
Correlation between request and response uses the **inner JSON-RPC
`id`** (not the envelope-level `id`), so the McpServer on the
remote side can round-trip it unchanged.

### Authentication

Bearer token on the WSS upgrade `Authorization` header, validated
against an `LcApiKey` set installed on the bridge server.  Keys
need the **`bridge`** scope.  The existing per-key rate limit and IP
allowlist that the REST API uses are also honoured.

## Components

| Type                            | Role                                         | File                                  |
|---------------------------------|----------------------------------------------|---------------------------------------|
| `LcBridge` (interface)          | Generic "bridge" contract                    | `src/bridge/lc-bridge.h`              |
| `LcBridgeChannel` (final)       | Server-side: one per accepted WSS connection. Implements both `LcChannel` and `LcBridge` | `src/bridge/lc-bridge-channel.h` |
| `LcBridgeClient` (final)        | Tool-host side: outbound WSS, hosts McpServer(s) | `src/bridge/lc-bridge-client.h`   |
| `LcBridgeServer` (final)        | Listener; binds to a `SoupServer`, accepts connections, creates channels | `src/bridge/lc-bridge-server.h` |
| `LcBridgeToolRegistry` (boxed)  | Aggregates tools across all connected bridges | `src/bridge/lc-bridge-tool-registry.h` |
| `LcBridgeMcpEndpointInfo` (boxed) | Lightweight endpoint metadata               | `src/bridge/lc-bridge-mcp-endpoint.h` |
| `LcBridgeFrameKind` + codec     | Pure-function envelope codec                 | `src/bridge/lc-bridge-proto.h`        |

## Server-side quick start

### YAML config (recommended)

Add a `bridge:` block to your libreclaw config (defaults shown):

```yaml
bridge:
  enabled:         true
  port:            7077
  bind_address:    "127.0.0.1"          # opt in to 0.0.0.0 explicitly
  path:            "/api/v1/bridge"     # WSS upgrade path
  max_connections: 8                    # 0 = unlimited
  credentials_file: "~/.libreclaw/bridge-credentials.yaml"
```

And a credentials file (same shape as the api server's, but the keys
need the `bridge` scope):

```yaml
keys:
  - name:        cmacs-zach
    key:         "<long random secret>"
    scopes:      ["bridge"]
    rate_limit:  "600/min"
    # Optional CIDR allowlist:
    # allowed_ips: ["10.0.0.0/24", "192.168.1.5/32"]
```

Restart libreclaw.  `LcApp` instantiates `LcBridgeToolRegistry` +
`LcBridgeServer` on startup when `enabled: true`, registers accepted
bridges with the channel manager, and shuts everything down cleanly
on exit.  No code required.

If `enabled: true` but `credentials_file` is unset, libreclaw logs
a startup warning — no client will be able to authenticate.

### Programmatic embedding (advanced)

If you're embedding libreclaw rather than running the stock
`libreclaw` binary, you can drive the bridge server directly:

```c
#include <libreclaw.h>

/* The bridge server attaches to an existing channel manager.  Create
 * the registry up front — it's also shared with LcSessionManager so
 * the AI flow sees the bridge tools. */
g_autoptr(LcChannelManager) mgr  = lc_channel_manager_new ();
g_autoptr(LcBridgeToolRegistry) reg = lc_bridge_tool_registry_new ();
g_autoptr(LcBridgeServer) srv = lc_bridge_server_new (mgr, reg);

/* Either load credentials from YAML... */
g_autoptr(GError) error = NULL;
if (!lc_bridge_server_load_credentials (srv,
        "~/.libreclaw/bridge-credentials.yaml", &error))
{
    g_warning ("creds: %s", error->message);
}

/* ...or build them programmatically: */
g_autoptr(GPtrArray) keys = g_ptr_array_new_with_free_func (
    (GDestroyNotify) lc_api_key_free);
const gchar * const scopes[] = { "bridge", NULL };
g_ptr_array_add (keys, lc_api_key_new ("cmacs-zach", "<token>",
                                        (GStrv) scopes, "600/min", NULL));
lc_bridge_server_set_api_keys (srv, keys);

/* Bind and listen. */
if (!lc_bridge_server_start (srv, "0.0.0.0", 7077, &error))
{
    g_warning ("bridge: %s", error->message);
    return;
}

/* Each accepted connection appears in the channel manager as
 * "bridge:<key-name>:<seq>" and in the tool registry as a source of
 * MCP endpoints.  Nothing else to do on the server side. */
```

## Client-side quick start

```c
#include <libreclaw.h>
#include <mcp.h>

g_autoptr(LcBridgeClient) cli = lc_bridge_client_new (NULL);
lc_bridge_client_set_url          (cli, "wss://bridge.example/api/v1/bridge");
lc_bridge_client_set_bearer_token (cli, "<token>");
lc_bridge_client_set_display_name (cli, "my-editor");

/* Build an McpServer locally with the tools you want to expose. */
g_autoptr(McpServer) mcp = mcp_server_new ("my-tools", "1.0");
g_autoptr(McpTool) screenshot = mcp_tool_new ("screenshot",
                                               "capture the screen");
mcp_server_add_tool (mcp, screenshot, screenshot_handler, NULL, NULL);

/* Hand it to the bridge client — endpoint id "editor" is the wire
 * identifier the remote will use when routing tool calls. */
lc_bridge_client_add_mcp_endpoint (cli, "editor", "My Editor", mcp);

g_signal_connect (cli, "chat-message-received",
                   G_CALLBACK (on_chat), NULL);

lc_bridge_client_connect_async (cli, NULL, on_connected, NULL);
```

After `connect_async` succeeds and the server returns `control.welcome`,
the bridge client automatically flips its `McpMuxTransport`(s) to
CONNECTED and the McpServer(s) start responding to incoming
`mcp.request` frames.

## Calling a remote tool from server-side code

```c
/* From an LcSession or any other server-side code that has a
 * borrowed bridge pointer. */
g_autoptr(JsonBuilder) b = json_builder_new ();
json_builder_begin_object (b);
json_builder_set_member_name (b, "jsonrpc");
json_builder_add_string_value (b, "2.0");
json_builder_set_member_name (b, "id");
json_builder_add_string_value (b, "req-42");
json_builder_set_member_name (b, "method");
json_builder_add_string_value (b, "tools/call");
json_builder_set_member_name (b, "params");
json_builder_begin_object (b);
json_builder_set_member_name (b, "name");
json_builder_add_string_value (b, "screenshot");
json_builder_set_member_name (b, "arguments");
json_builder_begin_object (b);
json_builder_end_object (b);
json_builder_end_object (b);
json_builder_end_object (b);
g_autoptr(JsonNode) request = json_builder_get_root (b);

lc_bridge_call_mcp_async (LC_BRIDGE (channel), "editor",
                           request, NULL,
                           on_screenshot_done, NULL);

/* In the callback: */
g_autoptr(GError) err = NULL;
g_autoptr(JsonNode) response = lc_bridge_call_mcp_finish (
    LC_BRIDGE (source), res, &err);
/* response is the raw JSON-RPC response — { jsonrpc, id, result|error }. */
```

The pending request is tracked by the inner JSON-RPC `id`.  If the
remote disconnects before responding, the pending GTask completes
with an error.

## Signals

### `LcBridge`

- `mcp-endpoints-changed` — the remote re-broadcast its endpoint list;
  refresh any cached tool maps.
- `disconnected` — terminal disconnect; no further methods will
  succeed.
- `error` (GError) — non-fatal protocol error observed on the wire.

### `LcBridgeClient`

- `connected` — handshake completed.
- `disconnected` — connection torn down.
- `chat-message-received` (LcInboundMessage) — server delivered a
  chat frame.
- `chat-room-added` / `chat-room-removed` (string) — room membership.
- `error` (GError) — wire-level error.

### `LcChannelManager`

Bridges show up via the normal `channel-registered` signal.  The
channel's `id` is `bridge:<key-name>:<seq>`; its `get_capabilities()`
matches the standard `LcChannel` defaults.

## Tool registry semantics

`LcBridgeToolRegistry` aggregates the endpoints from every connected
bridge.  It tracks bridges by id and uses a **weak pointer** to the
bridge instance — so if a bridge is freed before the registry, the
registry cleans up gracefully rather than dangling.

Listeners receive a notification callback whenever the aggregate
changes (a bridge connects, a bridge disconnects, or a connected
bridge re-broadcasts its endpoint list).  `LcSessionManager`
subscribes once at startup and re-builds the tool list it hands to
ai-glib whenever the notification fires.

Tool names are namespaced as `<bridge-id>__<endpoint-id>__<tool>` to
avoid collisions when two bridges expose tools of the same name.
`lc_bridge_tool_registry_lookup_route()` reverses the namespacing to
find the bridge + endpoint that owns a given namespaced tool.

## Enabling bot commands (`!help`, `!close_session`, …) on a bridge

Bot commands fall into three permission classes:

| Class                    | Examples                                       | Gated by                                       |
|--------------------------|------------------------------------------------|------------------------------------------------|
| Always-on builtins       | `!help`, `!version`                            | nothing — always run                           |
| Session-management       | `!close_session`, `!swap_model`, `!stop`, `!sessions`, `!status`, `!stats`, `!debug`, `!upgrade`, `!restart` | `session.command_allowed_users` |
| Message-tracking         | `!messages`, `!rm_message`                     | `messages.command_allowed_users`               |
| Config-defined / plugins | `!yourcmd` from `commands:` or a plugin        | per-command room filter                        |

These permission classes are not channel-specific — they match
against the inbound message's `sender_id`.  By default, the bridge
channel uses its own connection id (`bridge:<key-name>:<seq>`) as the
sender, which changes on every reconnect.  To pin a stable identity
that you can put in the allowed-users list, set
`lc_bridge_client_set_local_user_id()` on the client (or
`cmacs-libreclaw-remote-user-id` from Elisp).

Example end-to-end:

```yaml
# libreclaw config.yaml
session:
  command_allowed_users:
    - "zach"           # matches sender_id sent by the cmacs side

messages:
  command_allowed_users:
    - "zach"
```

```elisp
;; cmacs side
(setq cmacs-libreclaw-remote-user-id "zach")
(cmacs-libreclaw-remote-connect "libreclaw-00")
```

After that, `!help` on the bridge lists every command the user is
allowed to run, and `!close_session` / `!swap_model` / `!stop` /
`!sessions` etc. all work.

If you forget to set `cmacs-libreclaw-remote-user-id`, the bridge id
still works as a sender — just remember to put the exact
`bridge:<key-name>:<seq>` string in the allowlist, and remember that
`<seq>` resets every time libreclaw restarts and increments on every
reconnect within a single libreclaw run.

## Per-channel model default (Since 0.21.0)

`channels.bridge.model` in your libreclaw config pins the AI model
for every accepted bridge connection.  When set, smart routing is
suppressed for those turns — the configured model is used as a hard
default unless a per-message `$OVERRIDE(model=<x>)` directive
supersedes it (which itself also skips routing).

```yaml
channels:
  bridge:
    model: "opus"
```

This is the right knob when you want chat coming from cmacs (or any
other bridge tool host) to land on a specific tier without affecting
matrix or email traffic.  There is no per-bridge or per-room version
of this setting yet — every accepted bridge gets the same default
because remote tool hosts pick their own room ids on the wire.

## REST surface (Since 0.21.0)

The same `LcBridgeToolRegistry` that the in-process AI flow consults is
also exposed over the existing REST API so external MCP clients (e.g.
Claude Code) can drive bridge-side tools without speaking the bridge
wire protocol themselves.  Both endpoints live under the API server
that already serves `/api/v1/*`.

| Endpoint                          | Method | Required scope    | Body / Result |
|-----------------------------------|--------|-------------------|---------------|
| `/api/v1/bridge/tools`            | GET    | `bridge.read` (or `read`) | `{"tools":[{name, bridge_id, endpoint_id, description, input_schema}, …]}` |
| `/api/v1/bridge/tools/call`       | POST   | `bridge.invoke`   | Request `{name, arguments}`; response is the raw JSON-RPC envelope (`{jsonrpc, id, result|error}`) returned by the remote MCP server |

`name` is the qualified form `<bridge-id>__<endpoint-id>__<tool>` (the
same form `lc_bridge_tool_registry_list_tools` uses).  This avoids
collisions when two bridges happen to expose tools with the same
unqualified name.

The `/tools/call` response is the raw JSON-RPC envelope, not the
unwrapped `McpToolResult`.  The libreclaw-bridge-mcp shim (below)
unwraps `result.content[]` into MCP `text` blocks for the stdio client
it serves.  Server-side callers that already speak JSON-RPC can keep
the envelope verbatim.

### Authorisation

The REST endpoints honour the same `LcApiKey` infrastructure as the
rest of `/api/v1/*` — per-key rate limit, IP allowlist, audit log
entries.  Two new scopes were added in 0.21.0:

- `bridge.read` — list connected bridges and their tools.
- `bridge.invoke` — call a bridge tool.

`read` is also accepted on `/bridge/tools` so existing readonly keys
work without an upgrade.

### Wiring into LcApp

`lc_app_new_*` connects the registry to the API server automatically:
when `bridge.enabled: true` in YAML, `LcApp` builds an
`LcBridgeToolRegistry`, hands it to `LcBridgeServer`, and also passes
it to `LcApiServer` via `lc_api_server_set_bridge_registry()`.  No
embedding code needed.

## libreclaw-bridge-mcp shim (Since 0.21.0)

The shim is a small stdio-MCP binary that proxies tool dispatch from
any MCP-speaking client into the REST endpoints above.  It is what
makes a Claude Code instance running on the libreclaw server box able
to drive cmacs tools through the bridge.

```
┌────────────────┐ stdio MCP ┌─────────────────────────┐ HTTP/REST ┌──────────────┐
│ claude-code    │ ────────► │ libreclaw-bridge-mcp    │ ────────► │ libreclaw    │ ◄── WSS ── tool host (cmacs, …)
│  (server-side) │           │  (shim, this binary)    │           │  /api/v1/*   │
└────────────────┘           └─────────────────────────┘           └──────────────┘
```

### Invocation

```bash
libreclaw-bridge-mcp \
    --api-url http://127.0.0.1:8081 \
    --token-env LIBRECLAW_BRIDGE_TOKEN
```

| Flag             | Default                        | Notes                                |
|------------------|--------------------------------|--------------------------------------|
| `--api-url URL`  | `http://127.0.0.1:8081`        | libreclaw REST base URL              |
| `--token TOKEN`  | _none_                         | Bearer token inline (visible in `ps`) |
| `--token-env VAR`| `LIBRECLAW_BRIDGE_TOKEN`       | Env var holding the bearer token (preferred) |

The token must have **both** `bridge.read` and `bridge.invoke`.  If
both `--token` and `--token-env` are supplied, `--token` wins.  If
neither resolves, the shim exits non-zero with a one-line usage error.

### `.mcp.json` entry for Claude Code

```json
{
  "mcpServers": {
    "cmacs-via-bridge": {
      "command": "libreclaw-bridge-mcp",
      "args": ["--api-url", "http://127.0.0.1:8081",
                "--token-env", "LIBRECLAW_BRIDGE_TOKEN"]
    }
  }
}
```

The shim:

1. GETs `/api/v1/bridge/tools` at startup and registers each one as a
   local `McpTool` on the stdio `McpServer` it exposes.
2. For each `tools/call`, POSTs to `/api/v1/bridge/tools/call` with
   `{name, arguments}` and unwraps `result.content[]` into MCP text
   blocks for the client.
3. Exits when stdin closes (the standard MCP-stdio teardown signal).

### Multi-user caveat

The shim runs under whatever uid/credentials the spawning process has,
and that token's authorisation gates **every** tool call.  If you give
a server-side claude-code a key with `bridge.invoke`, that claude-code
can call every tool every connected bridge exposes — there's no
per-user scoping yet.  Issue separate keys per spawned shim if you
want narrow audit trails; rotate them via the existing
`/api/v1/credentials/reload` endpoint.

## Versioning

The wire protocol carries a `v` field; v1 is the only defined
version.  Decoders reject mismatched versions with
`LC_BRIDGE_ERROR_VERSION_MISMATCH`.  Forward-compatible additions
(new kinds, new envelope fields) are made under `v=1` and surface as
unknown-but-tolerated values on older receivers.

## Testing

The bridge subsystem ships a comprehensive test suite under
`tests/`:

| Test                              | Coverage                                           |
|-----------------------------------|----------------------------------------------------|
| `test-bridge-proto.c`             | 26 cases — codec round trips, all kinds, decode malformed/lenient inputs, version checks, error envelope |
| `test-bridge-mcp-endpoint.c`      | 13 cases — boxed type construct/copy/free/touch, getter guards, autoptr  |
| `test-bridge-tool-registry.c`     | 19 cases — register/unregister, duplicate, listener fire, auto-unregister on disconnect, lookup-route, multi-bridge aggregation, NULL guards  |
| `test-bridge-end-to-end.c`        | 4 cases — full WSS round trip with chat in both directions, MCP tools/call from server to client, auth failure, live tools/list aggregation across endpoints |
| `test-bridge-tool-info.c`         | 11 cases — `LcBridgeToolInfo` boxed type: construct, copy, free, qualified-name, NULL guards, autoptr |
| `test-bridge-rest-api.c`          | 6 cases — REST `GET /bridge/tools` and `POST /bridge/tools/call` end-to-end: listing, calling, scope/auth rejection, unknown tool, malformed body |
| `test-bridge-mcp-shim.c`          | 3 cases — `libreclaw-bridge-mcp` subprocess: `--help`, missing-token usage error, full round-trip via stdio MCP (initialize → tools/list → tools/call) |

Run with `make test` from the libreclaw repo root.
