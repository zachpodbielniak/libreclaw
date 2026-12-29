/*
 * lc-bridge-channel.c - Server-side bridge channel
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#include "libreclaw.h"
#include "bridge/lc-bridge-private.h"

#include <mcp-mux-transport.h>
#include <mcp-client.h>
#include <mcp-version.h>

#include <string.h>

/* ── per-endpoint record ──────────────────────────────────────────── */

/*
 * Where this connection stands with one endpoint's McpServer.
 *
 * mcp-glib (since bdee88b, in v1.0.1) answers anything but `initialize`
 * and `ping` with "Request is invalid in the current initialization
 * state" until the peer has sent `initialize` and then
 * `notifications/initialized` -- which is what the MCP spec says, and
 * what libreclaw's raw tools/list and tools/call never did.  So each
 * endpoint is initialized once per bridge connection, on first use, and
 * the result is cached here; a call made while that is in flight waits
 * for it rather than racing it.
 *
 * Per connection is the right lifetime because a bridge reconnect is a
 * new LcBridgeChannel, and the client resets its McpServers on reconnect
 * so they accept a fresh `initialize`.
 */
typedef enum
{
    HANDSHAKE_NONE = 0,     /* nothing sent yet, or the last one failed */
    HANDSHAKE_PENDING,      /* initialize sent, waiting for its result */
    HANDSHAKE_READY         /* initialized; calls go straight out */
} HandshakeState;

/* A call that arrived before its endpoint was initialized. */
typedef struct
{
    GTask    *task;         /* owned */
    JsonNode *request;      /* owned; already carries its id */
    gchar    *corr_id;      /* owned */
} QueuedCall;

static void
queued_call_free (gpointer data)
{
    QueuedCall *qc = data;

    if (qc == NULL)
        return;
    g_clear_object (&qc->task);
    g_clear_pointer (&qc->request, json_node_unref);
    g_free (qc->corr_id);
    g_free (qc);
}

typedef struct
{
    gchar                   *endpoint_id;
    gchar                   *display_name;
    LcBridgeMcpEndpointInfo *info;          /* owned snapshot */
    McpMuxTransport         *transport;     /* owned */
    McpClient               *client;        /* owned */

    HandshakeState           handshake;
    gchar                   *init_id;       /* owned; id of our initialize */
    GQueue                  *waiting;       /* element-type QueuedCall (owned) */
} EndpointRec;

static void
endpoint_rec_free (gpointer data)
{
    EndpointRec *rec = data;

    if (rec == NULL)
        return;
    /* Anything still queued is dropped with its task; the channel fails
     * them first on a disconnect (fail_endpoint_waiters()), so reaching
     * here with waiters only happens at finalize. */
    if (rec->waiting != NULL)
        g_queue_free_full (rec->waiting, queued_call_free);
    g_free (rec->init_id);
    mcp_mux_transport_set_send_callback (rec->transport, NULL, NULL, NULL);
    g_clear_object (&rec->client);
    g_clear_object (&rec->transport);
    g_clear_pointer (&rec->info, lc_bridge_mcp_endpoint_info_free);
    g_free (rec->endpoint_id);
    g_free (rec->display_name);
    g_free (rec);
}

/* ── object ───────────────────────────────────────────────────────── */

struct _LcBridgeChannel
{
    GObject parent_instance;

    gchar                   *bridge_id;            /* owned */
    gchar                   *agent_name;           /* owned; nullable */
    SoupWebsocketConnection *connection;           /* owned */
    gboolean                 started;
    gboolean                 is_connected;

    /* endpoint_id (owned) → EndpointRec (owned) */
    GHashTable              *endpoints;

    /* corr-id (owned) → GTask (owned for completion) */
    GHashTable              *pending_calls;
    guint64                  next_corr_id;

    gulong                   on_message_id;
    gulong                   on_closed_id;
    gulong                   on_error_id;
    gchar                   *too_large;     /* owned; what we refused */
};

static void lc_bridge_channel_iface_channel_init (LcChannelInterface *iface);
static void lc_bridge_channel_iface_bridge_init  (LcBridgeInterface  *iface);

G_DEFINE_TYPE_WITH_CODE (LcBridgeChannel, lc_bridge_channel, G_TYPE_OBJECT,
    G_IMPLEMENT_INTERFACE (LC_TYPE_CHANNEL, lc_bridge_channel_iface_channel_init)
    G_IMPLEMENT_INTERFACE (LC_TYPE_BRIDGE,  lc_bridge_channel_iface_bridge_init))

/* ── helpers ───────────────────────────────────────────────────────── */

static void
send_envelope (LcBridgeChannel   *self,
               LcBridgeFrameKind  kind,
               const gchar       *id,
               JsonObject        *payload)
{
    g_autoptr(JsonNode) env = lc_bridge_proto_encode (kind, id, payload);
    g_autofree gchar *str   = NULL;
    JsonGenerator *gen;

    if (self->connection == NULL || !self->is_connected)
        return;

    gen = json_generator_new ();
    json_generator_set_root (gen, env);
    str = json_generator_to_data (gen, NULL);
    g_object_unref (gen);

    soup_websocket_connection_send_text (self->connection, str);
}

static void
mux_send_cb (McpMuxTransport *transport,
             JsonNode        *frame,
             gpointer         user_data)
{
    EndpointRec     *rec  = user_data;
    LcBridgeChannel *self;
    g_autoptr(JsonObject) payload = json_object_new ();
    JsonNode        *frame_copy;

    (void) transport;

    /* Wrap the bare MCP JSON-RPC frame in our envelope and ship.
     * We need to know which channel owns this endpoint — store a
     * back-pointer via qdata to avoid a circular ref. */
    self = g_object_get_data (G_OBJECT (rec->client), "lc-bridge-channel");
    if (self == NULL)
        return;

    json_object_set_string_member (payload, "endpoint", rec->endpoint_id);
    frame_copy = json_node_copy (frame);
    json_object_set_member (payload, "frame", frame_copy);

    /* Classify the frame as request / response / notify by inspecting
     * its method/id structure.  McpClient is the originator so it
     * sends requests and notifications; treat everything with an "id"
     * as a request and the rest as notifications. */
    {
        JsonObject *o = json_node_get_object (frame);
        LcBridgeFrameKind k = LC_BRIDGE_FRAME_MCP_NOTIFY;

        if (o != NULL
            && json_object_has_member (o, "id")
            && json_object_has_member (o, "method"))
            k = LC_BRIDGE_FRAME_MCP_REQUEST;
        else if (o != NULL
                 && json_object_has_member (o, "id")
                 && (json_object_has_member (o, "result")
                     || json_object_has_member (o, "error")))
            k = LC_BRIDGE_FRAME_MCP_RESPONSE;

        send_envelope (self, k, NULL, payload);
    }
}

static EndpointRec *
ensure_endpoint (LcBridgeChannel *self,
                 const gchar     *endpoint_id,
                 const gchar     *display_name)
{
    EndpointRec *rec;

    rec = g_hash_table_lookup (self->endpoints, endpoint_id);
    if (rec != NULL)
    {
        if (display_name != NULL && g_strcmp0 (display_name,
                                                rec->display_name) != 0)
        {
            g_free (rec->display_name);
            rec->display_name = g_strdup (display_name);
        }
        return rec;
    }

    rec = g_new0 (EndpointRec, 1);
    rec->endpoint_id  = g_strdup (endpoint_id);
    rec->display_name = g_strdup (display_name != NULL ? display_name
                                                       : endpoint_id);
    rec->transport    = mcp_mux_transport_new (NULL);
    rec->client       = mcp_client_new ("libreclaw-bridge-server", "1.0.0");
    rec->info = lc_bridge_mcp_endpoint_info_new (endpoint_id, display_name,
                                                  -1, -1, -1);
    rec->handshake = HANDSHAKE_NONE;
    rec->waiting   = g_queue_new ();

    /* Stash back-pointer so the mux callback can find us without a
     * cycle (g_object_set_data does not ref the value). */
    g_object_set_data (G_OBJECT (rec->client), "lc-bridge-channel", self);

    mcp_mux_transport_set_send_callback (rec->transport,
                                          mux_send_cb, rec, NULL);
    mcp_client_set_transport (rec->client, MCP_TRANSPORT (rec->transport));

    g_hash_table_insert (self->endpoints, g_strdup (endpoint_id), rec);
    return rec;
}

/* ── MCP handshake, once per endpoint per connection ──────────────── */

/* A call's own JSON-RPC id (a JsonNode), on its GTask. */
#define CALLER_ID_KEY "lc-bridge-caller-id"

/* The endpoint a call went to (a string), on its GTask. */
#define ENDPOINT_KEY "lc-bridge-endpoint"

/*
 * A copy of the JSON-RPC frame @frame whose id is @id, or @frame's own
 * when @id is NULL.  json_node_copy() shares the object, so setting a
 * member on one would write into the other.
 */
static JsonNode *
frame_with_id (JsonNode *frame,
               JsonNode *id)
{
    g_autoptr(JsonObject) copy = NULL;
    JsonObjectIter iter;
    const gchar *name;
    JsonNode *value;
    JsonNode *node;

    if (id == NULL || !JSON_NODE_HOLDS_OBJECT (frame))
        return json_node_copy (frame);

    copy = json_object_new ();
    json_object_iter_init (&iter, json_node_get_object (frame));
    while (json_object_iter_next (&iter, &name, &value))
        json_object_set_member (copy, name, json_node_ref (value));
    json_object_set_member (copy, "id", json_node_ref (id));

    node = json_node_new (JSON_NODE_OBJECT);
    json_node_set_object (node, copy);
    return node;
}

/* Put one correlated mcp.request on the wire.  Takes @task. */
static void
send_call (LcBridgeChannel *self,
           EndpointRec     *rec,
           GTask           *task,
           const gchar     *corr_id,
           JsonNode        *request)
{
    g_autoptr(JsonObject) payload = json_object_new ();

    g_object_set_data_full (G_OBJECT (task), ENDPOINT_KEY,
                            g_strdup (rec->endpoint_id), g_free);
    g_hash_table_insert (self->pending_calls, g_strdup (corr_id), task);

    json_object_set_string_member (payload, "endpoint", rec->endpoint_id);
    json_object_set_member (payload, "frame", json_node_copy (request));

    send_envelope (self, LC_BRIDGE_FRAME_MCP_REQUEST, corr_id, payload);
    lc_bridge_mcp_endpoint_info_touch (rec->info);
}

/*
 * Send `initialize` to @rec's McpServer.
 *
 * The id is ours, like every id on this connection: a call goes out as
 * "c<n>" whatever its caller named it, never with this prefix.  Its
 * response is recognised by that id in handle_mcp_response() and never
 * reaches pending_calls.
 */
static void
start_handshake (LcBridgeChannel *self,
                 EndpointRec     *rec)
{
    g_autoptr(JsonBuilder) b = json_builder_new ();
    g_autoptr(JsonNode) request = NULL;
    g_autoptr(JsonObject) payload = json_object_new ();
    g_autofree gchar *version = NULL;

    g_free (rec->init_id);
    rec->init_id = g_strdup_printf ("lc-bridge-init-%" G_GUINT64_FORMAT,
                                    self->next_corr_id++);
    rec->handshake = HANDSHAKE_PENDING;

    version = g_strdup_printf ("%d.%d.%d", LC_VERSION_MAJOR,
                               LC_VERSION_MINOR, LC_VERSION_MICRO);

    /* McpServer requires all three: protocolVersion, capabilities and
     * clientInfo with name and version. */
    json_builder_begin_object (b);
    json_builder_set_member_name (b, "jsonrpc");
    json_builder_add_string_value (b, "2.0");
    json_builder_set_member_name (b, "id");
    json_builder_add_string_value (b, rec->init_id);
    json_builder_set_member_name (b, "method");
    json_builder_add_string_value (b, "initialize");
    json_builder_set_member_name (b, "params");
    json_builder_begin_object (b);
    json_builder_set_member_name (b, "protocolVersion");
    json_builder_add_string_value (b, MCP_PROTOCOL_VERSION);
    json_builder_set_member_name (b, "capabilities");
    json_builder_begin_object (b);
    json_builder_end_object (b);
    json_builder_set_member_name (b, "clientInfo");
    json_builder_begin_object (b);
    json_builder_set_member_name (b, "name");
    json_builder_add_string_value (b, "libreclaw-bridge");
    json_builder_set_member_name (b, "version");
    json_builder_add_string_value (b, version);
    json_builder_end_object (b);
    json_builder_end_object (b);
    json_builder_end_object (b);
    request = json_builder_get_root (b);

    json_object_set_string_member (payload, "endpoint", rec->endpoint_id);
    json_object_set_member (payload, "frame", json_node_ref (request));
    send_envelope (self, LC_BRIDGE_FRAME_MCP_REQUEST, rec->init_id, payload);
}

/* Fail every call waiting on @rec's handshake with a copy of @error. */
static void
fail_waiters (EndpointRec  *rec,
              const GError *error)
{
    QueuedCall *qc;

    while ((qc = g_queue_pop_head (rec->waiting)) != NULL)
    {
        g_task_return_error (qc->task, g_error_copy (error));
        queued_call_free (qc);
    }
}

/* The handshake finished: send everything that waited for it, in order. */
static void
flush_waiters (LcBridgeChannel *self,
               EndpointRec     *rec)
{
    QueuedCall *qc;

    while ((qc = g_queue_pop_head (rec->waiting)) != NULL)
    {
        send_call (self, rec, g_steal_pointer (&qc->task),
                   qc->corr_id, qc->request);
        queued_call_free (qc);
    }
}

/*
 * The reply to our `initialize`.  A result completes the handshake with
 * `notifications/initialized` and releases the queue; an error fails
 * the queue and leaves the endpoint un-initialized, so the next call
 * tries again rather than every later call failing for ever.
 */
static void
finish_handshake (LcBridgeChannel *self,
                  EndpointRec     *rec,
                  JsonObject      *reply)
{
    g_clear_pointer (&rec->init_id, g_free);

    if (reply != NULL && json_object_has_member (reply, "result"))
    {
        g_autoptr(JsonObject) payload = json_object_new ();
        g_autoptr(JsonObject) note = json_object_new ();

        json_object_set_string_member (note, "jsonrpc", "2.0");
        json_object_set_string_member (note, "method",
                                       "notifications/initialized");
        json_object_set_string_member (payload, "endpoint", rec->endpoint_id);
        json_object_set_object_member (payload, "frame",
                                       json_object_ref (note));
        send_envelope (self, LC_BRIDGE_FRAME_MCP_NOTIFY, NULL, payload);

        rec->handshake = HANDSHAKE_READY;
        flush_waiters (self, rec);
        return;
    }

    {
        const gchar *why = "no result in the reply";
        g_autoptr(GError) error = NULL;

        if (reply != NULL && json_object_has_member (reply, "error"))
        {
            JsonObject *eo = json_object_get_object_member (reply, "error");

            if (eo != NULL && json_object_has_member (eo, "message"))
                why = json_object_get_string_member (eo, "message");
        }
        error = g_error_new (LC_BRIDGE_ERROR, LC_BRIDGE_ERROR_TRANSPORT,
                             "endpoint \"%s\" refused the MCP handshake: %s",
                             rec->endpoint_id, why != NULL ? why : "?");
        g_info ("bridge-channel: %s", error->message);
        rec->handshake = HANDSHAKE_NONE;
        fail_waiters (rec, error);
    }
}

/* ── frame handlers ───────────────────────────────────────────────── */

/*
 * Fail the calls on the wire to @endpoint_id, or to every endpoint when it
 * is NULL, with a copy of @error.  They are taken out of the table first:
 * returning a task can re-enter and touch it.
 */
static void
fail_pending (LcBridgeChannel *self,
              const gchar     *endpoint_id,
              const GError    *error)
{
    GHashTableIter it;
    gpointer value;
    GList *tasks = NULL;
    GList *l;

    g_hash_table_iter_init (&it, self->pending_calls);
    while (g_hash_table_iter_next (&it, NULL, &value))
    {
        if (endpoint_id != NULL
            && g_strcmp0 (g_object_get_data (G_OBJECT (value), ENDPOINT_KEY),
                          endpoint_id) != 0)
            continue;
        tasks = g_list_prepend (tasks, g_object_ref (value));
        g_hash_table_iter_remove (&it);
    }
    for (l = tasks; l != NULL; l = l->next)
        g_task_return_error (G_TASK (l->data), g_error_copy (error));
    g_list_free_full (tasks, g_object_unref);
}

/*
 * Make our endpoints the ones in @arr, which is always the client's whole
 * list: hello and mcp.endpoints_changed both send every endpoint it has.
 * One that is missing was removed there.  It used to stay here, and since
 * the client drops a request for an endpoint it does not have, every tool
 * listing afterwards waited for ever (VENTURE #1002).  A call already on
 * its way to it is answered with an error for the same reason.
 */
static void
sync_endpoints (LcBridgeChannel *self,
                JsonArray       *arr)
{
    g_autoptr(GHashTable) named = g_hash_table_new (g_str_hash, g_str_equal);
    g_autoptr(GPtrArray) gone = g_ptr_array_new_with_free_func (g_free);
    GHashTableIter it;
    gpointer key;
    guint n = json_array_get_length (arr);
    guint i;

    for (i = 0; i < n; i++)
    {
        JsonObject *eo = json_array_get_object_element (arr, i);
        const gchar *eid;
        const gchar *ename;

        if (eo == NULL)
            continue;
        eid = json_object_has_member (eo, "id")
              ? json_object_get_string_member (eo, "id") : NULL;
        ename = json_object_has_member (eo, "name")
                ? json_object_get_string_member (eo, "name") : NULL;
        if (eid == NULL)
            continue;
        ensure_endpoint (self, eid, ename);
        g_hash_table_add (named, (gpointer) eid);
    }

    g_hash_table_iter_init (&it, self->endpoints);
    while (g_hash_table_iter_next (&it, &key, NULL))
        if (!g_hash_table_contains (named, key))
            g_ptr_array_add (gone, g_strdup (key));

    for (i = 0; i < gone->len; i++)
    {
        const gchar *eid = g_ptr_array_index (gone, i);
        g_autoptr(GError) error = NULL;
        EndpointRec *rec = NULL;

        /* Out of the table before anybody is told: a caller may call
         * again from its callback. */
        if (!g_hash_table_steal_extended (self->endpoints, eid, &key,
                                          (gpointer *) &rec))
            continue;
        g_free (key);
        error = g_error_new (LC_BRIDGE_ERROR, LC_BRIDGE_ERROR_TRANSPORT,
                             "endpoint \"%s\" was removed by the bridge "
                             "client before it answered", eid);
        fail_waiters (rec, error);
        fail_pending (self, eid, error);
        endpoint_rec_free (rec);
    }
}

static void
handle_hello (LcBridgeChannel *self,
              const LcBridgeFrame *frame)
{
    JsonObject *p = frame->payload;
    g_autoptr(JsonObject) welcome = json_object_new ();
    gboolean changed = FALSE;

    json_object_set_string_member (welcome, "bridge_id", self->bridge_id);
    json_object_set_int_member    (welcome, "protocol_version",
                                    LC_BRIDGE_PROTOCOL_VERSION);
    /* The remote uses this as the default sender name when rendering
     * inbound chat that doesn't carry an explicit sender_name. */
    if (self->agent_name != NULL)
        json_object_set_string_member (welcome, "agent_name",
                                        self->agent_name);

    /* Pre-register the endpoints the client announced.  Each one
     * gets an McpClient + McpMuxTransport so libreclaw can call into
     * them via lc_bridge_call_mcp_async. */
    if (p != NULL && json_object_has_member (p, "mcp_endpoints"))
    {
        JsonArray *arr = json_object_get_array_member (p, "mcp_endpoints");

        if (arr != NULL)
        {
            sync_endpoints (self, arr);
            changed = TRUE;
        }
    }

    send_envelope (self, LC_BRIDGE_FRAME_CONTROL_WELCOME, frame->id, welcome);
    if (changed)
        lc_bridge_emit_mcp_endpoints_changed (LC_BRIDGE (self));
}

static void
handle_endpoints_changed (LcBridgeChannel *self,
                          const LcBridgeFrame *frame)
{
    JsonObject *p = frame->payload;
    JsonArray  *arr;

    if (p == NULL || !json_object_has_member (p, "mcp_endpoints"))
        return;
    arr = json_object_get_array_member (p, "mcp_endpoints");
    if (arr == NULL)
        return;
    sync_endpoints (self, arr);
    lc_bridge_emit_mcp_endpoints_changed (LC_BRIDGE (self));
}

static void
handle_chat_message_out (LcBridgeChannel *self,
                         const LcBridgeFrame *frame)
{
    JsonObject *p = frame->payload;
    const gchar *room_id   = NULL;
    const gchar *sender_id = NULL;
    const gchar *body      = NULL;
    LcInboundMessage *msg;

    if (p == NULL)
        return;
    if (json_object_has_member (p, "room_id"))
        room_id = json_object_get_string_member (p, "room_id");
    if (json_object_has_member (p, "sender_id"))
        sender_id = json_object_get_string_member (p, "sender_id");
    if (json_object_has_member (p, "body"))
        body = json_object_get_string_member (p, "body");
    if (body == NULL)
        return;

    msg = lc_inbound_message_new (self->bridge_id,
                                  sender_id != NULL ? sender_id
                                                     : self->bridge_id,
                                  NULL, room_id, NULL, body, 0);
    /* LcChannel signal id is emitted by the helper below.  We don't
     * have a dedicated helper exported, so emit by name directly. */
    g_signal_emit_by_name (self, "message-received", msg);
    lc_inbound_message_free (msg);
}

static void
handle_mcp_response (LcBridgeChannel     *self,
                     const LcBridgeFrame *frame)
{
    JsonObject *p = frame->payload;
    const gchar *endpoint_id;
    JsonNode    *inner;
    EndpointRec *rec;
    GTask       *task;

    if (p == NULL)
        return;
    if (!json_object_has_member (p, "endpoint")
        || !json_object_has_member (p, "frame"))
        return;
    endpoint_id = json_object_get_string_member (p, "endpoint");
    inner       = json_object_get_member       (p, "frame");
    if (endpoint_id == NULL || inner == NULL)
        return;

    rec = g_hash_table_lookup (self->endpoints, endpoint_id);
    if (rec != NULL)
        lc_bridge_mcp_endpoint_info_touch (rec->info);

    /* Correlation is by the INNER JSON-RPC id — the McpServer on the
     * other side preserves it.  Envelope-level id is ignored on
     * responses (we don't generate it for our pong-style frames).
     * Try the inner id first; fall back to envelope id for
     * back-compat with hand-rolled clients. */
    {
        const gchar *corr_id = NULL;
        if (JSON_NODE_HOLDS_OBJECT (inner))
        {
            JsonObject *o = json_node_get_object (inner);
            if (json_object_has_member (o, "id"))
                corr_id = json_object_get_string_member (o, "id");
        }
        if (corr_id == NULL)
            corr_id = frame->id;
        if (corr_id == NULL)
            return;

        /* Our own `initialize` -- never a caller's. */
        if (rec != NULL && rec->init_id != NULL
            && g_strcmp0 (corr_id, rec->init_id) == 0)
        {
            finish_handshake (self, rec,
                              JSON_NODE_HOLDS_OBJECT (inner)
                                  ? json_node_get_object (inner) : NULL);
            return;
        }

        task = g_hash_table_lookup (self->pending_calls, corr_id);
        if (task == NULL)
            return;
        g_object_ref (task);
        g_hash_table_remove (self->pending_calls, corr_id);
        g_task_return_pointer (task,
                                frame_with_id (inner,
                                    g_object_get_data (G_OBJECT (task),
                                                       CALLER_ID_KEY)),
                                (GDestroyNotify) json_node_unref);
        g_object_unref (task);
    }
}

static void
dispatch_frame_root (LcBridgeChannel *self, JsonNode *envelope)
{
    LcBridgeFrame frame;
    g_autoptr(GError) error = NULL;

    if (!lc_bridge_proto_decode (envelope, &frame, &error))
    {
        g_autoptr(JsonObject) payload = json_object_new ();

        /* The payload alone: lc_bridge_proto_encode_error() builds a whole
         * envelope, which went out as this one's payload and was never
         * freed (VENTURE #1002). */
        json_object_set_int_member (payload, "code",
                                    error != NULL ? error->code : 0);
        json_object_set_string_member (payload, "message",
                                       error != NULL ? error->message
                                                     : "decode failed");
        send_envelope (self, LC_BRIDGE_FRAME_CONTROL_ERROR, NULL, payload);
        return;
    }

    switch (frame.kind)
    {
    case LC_BRIDGE_FRAME_CONTROL_HELLO:
        handle_hello (self, &frame);
        break;
    case LC_BRIDGE_FRAME_CONTROL_PING:
        send_envelope (self, LC_BRIDGE_FRAME_CONTROL_PONG, frame.id, NULL);
        break;
    case LC_BRIDGE_FRAME_CONTROL_PONG:
    case LC_BRIDGE_FRAME_CONTROL_WELCOME:
        /* server-only; ignore from client side */
        break;
    case LC_BRIDGE_FRAME_CONTROL_BYE:
        if (self->connection != NULL)
            soup_websocket_connection_close (self->connection,
                                              SOUP_WEBSOCKET_CLOSE_NORMAL, NULL);
        break;
    case LC_BRIDGE_FRAME_CONTROL_ERROR:
        {
            g_autoptr(GError) e = g_error_new_literal (LC_BRIDGE_ERROR,
                                                       LC_BRIDGE_ERROR_TRANSPORT,
                                                       "remote reported error");
            lc_bridge_emit_error (LC_BRIDGE (self), e);
        }
        break;
    case LC_BRIDGE_FRAME_CHAT_MESSAGE_OUT:
        handle_chat_message_out (self, &frame);
        break;
    case LC_BRIDGE_FRAME_CHAT_MESSAGE_IN:
    case LC_BRIDGE_FRAME_CHAT_ROOM_ADD:
    case LC_BRIDGE_FRAME_CHAT_ROOM_REMOVE:
        /* server-originated kinds — ignore inbound */
        break;
    case LC_BRIDGE_FRAME_CHAT_TYPING:
        /* TODO: surface typing indicator via LcChannel optional vfunc */
        break;
    case LC_BRIDGE_FRAME_MCP_REQUEST:
    case LC_BRIDGE_FRAME_MCP_NOTIFY:
        /* The server (this side) is the requester; receiving a
         * request from the client is a protocol violation in v1. */
        break;
    case LC_BRIDGE_FRAME_MCP_RESPONSE:
        handle_mcp_response (self, &frame);
        break;
    case LC_BRIDGE_FRAME_MCP_ENDPOINTS_CHANGED:
        handle_endpoints_changed (self, &frame);
        break;
    case LC_BRIDGE_FRAME_UNKNOWN:
    default:
        /* forward-compat: ignore */
        break;
    }
}

/* ── soup signal handlers ─────────────────────────────────────────── */

static void
on_ws_message (SoupWebsocketConnection *conn,
               gint                     data_type,
               GBytes                  *message,
               gpointer                 user_data)
{
    LcBridgeChannel *self = user_data;
    g_autoptr(JsonParser) parser = json_parser_new ();
    g_autoptr(GError) error = NULL;
    gsize size;
    const guchar *bytes;
    JsonNode *root;

    (void) conn;
    if (data_type != SOUP_WEBSOCKET_DATA_TEXT)
        return;
    bytes = g_bytes_get_data (message, &size);
    if (!json_parser_load_from_data (parser, (const gchar *) bytes,
                                      (gssize) size, &error))
        return;
    root = json_parser_get_root (parser);
    if (root != NULL)
        dispatch_frame_root (self, root);
}

/* Emitted before "closed" when this end refuses a frame. */
static void
on_ws_error (SoupWebsocketConnection *conn, GError *error, gpointer user_data)
{
    LcBridgeChannel *self = user_data;

    if (self->too_large != NULL)
        return;
    self->too_large = lc_bridge_too_large_reason (conn, error);
    if (self->too_large != NULL)
        g_warning ("Bridge %s: closing: %s", self->bridge_id,
                   self->too_large);
}

static void
on_ws_closed (SoupWebsocketConnection *conn, gpointer user_data)
{
    LcBridgeChannel *self = user_data;

    (void) conn;
    if (!self->is_connected)
        return;
    self->is_connected = FALSE;

    /* Nothing waiting on this connection can be answered any more: fail
     * it now rather than leave the callers waiting for ever.  That
     * covers calls queued behind a handshake and calls on the wire. */
    {
        g_autoptr(GError) gone = g_error_new (
            LC_BRIDGE_ERROR, LC_BRIDGE_ERROR_TRANSPORT,
            "bridge disconnected before the endpoint answered%s%s",
            self->too_large != NULL ? ": " : "",
            self->too_large != NULL ? self->too_large : "");
        GHashTableIter it;
        gpointer key, value;

        g_hash_table_iter_init (&it, self->endpoints);
        while (g_hash_table_iter_next (&it, &key, &value))
        {
            EndpointRec *rec = value;

            fail_waiters (rec, gone);
            g_clear_pointer (&rec->init_id, g_free);
            rec->handshake = HANDSHAKE_NONE;
        }

        fail_pending (self, NULL, gone);
    }

    g_signal_emit_by_name (self, "connection-changed", FALSE);
    lc_bridge_emit_disconnected (LC_BRIDGE (self));
}

/* ── LcChannel impl ───────────────────────────────────────────────── */

static const gchar *
ch_get_id (LcChannel *channel)
{
    LcBridgeChannel *self = LC_BRIDGE_CHANNEL (channel);
    return self->bridge_id;
}

static const gchar *
ch_get_display_name (LcChannel *channel)
{
    return ch_get_id (channel);
}

static gboolean
ch_is_connected (LcChannel *channel)
{
    return LC_BRIDGE_CHANNEL (channel)->is_connected;
}

static void
ch_connect_async (LcChannel          *channel,
                  GCancellable       *cancellable,
                  GAsyncReadyCallback callback,
                  gpointer            user_data)
{
    g_autoptr(GTask) task = g_task_new (channel, cancellable, callback, user_data);
    g_task_return_boolean (task, TRUE);
}

static gboolean
ch_connect_finish (LcChannel *channel, GAsyncResult *result, GError **error)
{
    (void) channel;
    return g_task_propagate_boolean (G_TASK (result), error);
}

static void
ch_disconnect_async (LcChannel          *channel,
                     GCancellable       *cancellable,
                     GAsyncReadyCallback callback,
                     gpointer            user_data)
{
    LcBridgeChannel *self = LC_BRIDGE_CHANNEL (channel);
    g_autoptr(GTask) task = g_task_new (channel, cancellable, callback, user_data);

    if (self->connection != NULL)
        soup_websocket_connection_close (self->connection,
                                          SOUP_WEBSOCKET_CLOSE_NORMAL, NULL);
    g_task_return_boolean (task, TRUE);
}

static gboolean
ch_disconnect_finish (LcChannel *channel, GAsyncResult *result, GError **error)
{
    (void) channel;
    return g_task_propagate_boolean (G_TASK (result), error);
}

static void
ch_send_message_async (LcChannel          *channel,
                       LcOutboundMessage  *msg,
                       GCancellable       *cancellable,
                       GAsyncReadyCallback callback,
                       gpointer            user_data)
{
    LcBridgeChannel *self = LC_BRIDGE_CHANNEL (channel);
    g_autoptr(GTask) task = g_task_new (channel, cancellable, callback, user_data);
    g_autoptr(JsonObject) payload = json_object_new ();
    const gchar *body  = lc_outbound_message_get_body        (msg);
    const gchar *room  = lc_outbound_message_get_target_room (msg);
    const gchar *user  = lc_outbound_message_get_target_user (msg);
    const gchar *html  = lc_outbound_message_get_html_body   (msg);
    const gchar *thread = lc_outbound_message_get_thread_id  (msg);

    if (body  != NULL) json_object_set_string_member (payload, "body",       body);
    if (room  != NULL) json_object_set_string_member (payload, "room_id",    room);
    if (user  != NULL) json_object_set_string_member (payload, "target_user", user);
    if (html  != NULL) json_object_set_string_member (payload, "html_body",  html);
    if (thread!= NULL) json_object_set_string_member (payload, "thread_id",  thread);

    /* sender_name: the agent's friendly name from config.yaml's
     * agent.name (set via lc_bridge_channel_set_agent_name).
     * The remote uses this to render the heading; otherwise the
     * receiver falls back to the welcome-time agent_name, then
     * to the connection's sender id. */
    if (self->agent_name != NULL)
        json_object_set_string_member (payload, "sender_name",
                                        self->agent_name);

    /* timestamp: unix seconds.  Without this the remote renders
     * 1970-01-01 (epoch) because LcOutboundMessage carries no
     * timestamp of its own. */
    json_object_set_int_member (payload, "timestamp",
                                 (gint64) (g_get_real_time ()
                                           / G_USEC_PER_SEC));

    send_envelope (self, LC_BRIDGE_FRAME_CHAT_MESSAGE_IN, NULL, payload);
    g_task_return_boolean (task, TRUE);
}

static gboolean
ch_send_message_finish (LcChannel *channel, GAsyncResult *result, GError **error)
{
    (void) channel;
    return g_task_propagate_boolean (G_TASK (result), error);
}

static void
lc_bridge_channel_iface_channel_init (LcChannelInterface *iface)
{
    iface->get_id             = ch_get_id;
    iface->get_display_name   = ch_get_display_name;
    iface->is_connected       = ch_is_connected;
    iface->connect_async      = ch_connect_async;
    iface->connect_finish     = ch_connect_finish;
    iface->disconnect_async   = ch_disconnect_async;
    iface->disconnect_finish  = ch_disconnect_finish;
    iface->send_message_async = ch_send_message_async;
    iface->send_message_finish= ch_send_message_finish;
}

/* ── LcBridge impl ────────────────────────────────────────────────── */

static const gchar *
br_get_id (LcBridge *bridge)
{
    return LC_BRIDGE_CHANNEL (bridge)->bridge_id;
}

static GList *
br_list_mcp_endpoints (LcBridge *bridge)
{
    LcBridgeChannel *self = LC_BRIDGE_CHANNEL (bridge);
    GList *out = NULL;
    GHashTableIter it;
    gpointer key, value;

    g_hash_table_iter_init (&it, self->endpoints);
    while (g_hash_table_iter_next (&it, &key, &value))
    {
        EndpointRec *rec = value;
        out = g_list_prepend (out,
                              lc_bridge_mcp_endpoint_info_copy (rec->info));
    }
    return g_list_reverse (out);
}

/* Direct correlated frame routing: we send raw mcp.request envelopes
 * with a generated correlation id, track the pending GTask in
 * self->pending_calls, and complete the task when the matching
 * mcp.response arrives.
 *
 * The bridge still has to be an MCP *client* to the extent of the
 * handshake: since mcp-glib v1.0.1 an McpServer rejects every request
 * but initialize/ping until it has been initialized.  The first call to
 * an endpoint therefore sends `initialize` (then
 * `notifications/initialized`) and waits; the result is cached on the
 * EndpointRec for the life of this connection, and calls that arrive
 * meanwhile queue behind it in order.  See HandshakeState. */
static void
br_call_mcp_async (LcBridge            *bridge,
                   const gchar         *endpoint_id,
                   JsonNode            *request,
                   GCancellable        *cancellable,
                   GAsyncReadyCallback  callback,
                   gpointer             user_data)
{
    LcBridgeChannel *self = LC_BRIDGE_CHANNEL (bridge);
    GTask *task = g_task_new (bridge, cancellable, callback, user_data);
    EndpointRec *rec;
    g_autofree gchar *corr_id = NULL;
    g_autoptr(JsonNode) own_id = NULL;
    g_autoptr(JsonNode) wire = NULL;

    rec = g_hash_table_lookup (self->endpoints, endpoint_id);
    if (rec == NULL)
    {
        g_task_return_new_error (task, LC_BRIDGE_ERROR,
                                  LC_BRIDGE_ERROR_INVALID_PAYLOAD,
                                  "unknown endpoint \"%s\"", endpoint_id);
        g_object_unref (task);
        return;
    }
    if (!self->is_connected)
    {
        g_task_return_new_error (task, LC_BRIDGE_ERROR,
                                  LC_BRIDGE_ERROR_TRANSPORT,
                                  "bridge not connected");
        g_object_unref (task);
        return;
    }

    /* The call goes out under an id of our own and its response comes
     * back under the caller's.  Callers do not know of each other: two
     * tool listings both count from "tl-1", and an API client may name
     * every call "1".  With their ids as the key the second call replaced
     * the first, whose task was dropped and never answered (VENTURE
     * #1001). */
    corr_id = g_strdup_printf ("c%" G_GUINT64_FORMAT, self->next_corr_id++);
    if (JSON_NODE_HOLDS_OBJECT (request))
    {
        JsonNode *caller_id =
            json_object_get_member (json_node_get_object (request), "id");

        if (caller_id != NULL)
            g_object_set_data_full (G_OBJECT (task), CALLER_ID_KEY,
                                    json_node_copy (caller_id),
                                    (GDestroyNotify) json_node_unref);
    }
    own_id = json_node_init_string (json_node_alloc (), corr_id);
    wire = frame_with_id (request, own_id);

    if (rec->handshake == HANDSHAKE_READY)
    {
        send_call (self, rec, task, corr_id, wire);
        return;
    }

    /* Not initialized on this connection yet: queue behind the
     * handshake, starting it if this is the first call to get here. */
    {
        QueuedCall *qc = g_new0 (QueuedCall, 1);

        qc->task    = task;
        qc->request = json_node_ref (wire);
        qc->corr_id = g_strdup (corr_id);
        g_queue_push_tail (rec->waiting, qc);
    }
    if (rec->handshake == HANDSHAKE_NONE)
        start_handshake (self, rec);
}

static JsonNode *
br_call_mcp_finish (LcBridge *bridge, GAsyncResult *result, GError **error)
{
    (void) bridge;
    return g_task_propagate_pointer (G_TASK (result), error);
}

static void
br_disconnect_async (LcBridge            *bridge,
                     GCancellable        *cancellable,
                     GAsyncReadyCallback  callback,
                     gpointer             user_data)
{
    LcBridgeChannel *self = LC_BRIDGE_CHANNEL (bridge);
    g_autoptr(GTask) task = g_task_new (bridge, cancellable, callback, user_data);

    if (self->connection != NULL)
        soup_websocket_connection_close (self->connection,
                                          SOUP_WEBSOCKET_CLOSE_NORMAL, NULL);
    g_task_return_boolean (task, TRUE);
}

static gboolean
br_disconnect_finish (LcBridge *bridge, GAsyncResult *result, GError **error)
{
    (void) bridge;
    return g_task_propagate_boolean (G_TASK (result), error);
}

static void
lc_bridge_channel_iface_bridge_init (LcBridgeInterface *iface)
{
    iface->get_id             = br_get_id;
    iface->list_mcp_endpoints = br_list_mcp_endpoints;
    iface->call_mcp_async     = br_call_mcp_async;
    iface->call_mcp_finish    = br_call_mcp_finish;
    iface->disconnect_async   = br_disconnect_async;
    iface->disconnect_finish  = br_disconnect_finish;
}

/* ── lifecycle ─────────────────────────────────────────────────────── */

static void
lc_bridge_channel_dispose (GObject *object)
{
    LcBridgeChannel *self = LC_BRIDGE_CHANNEL (object);

    if (self->on_message_id != 0 && self->connection != NULL)
    {
        g_signal_handler_disconnect (self->connection, self->on_message_id);
        self->on_message_id = 0;
    }
    if (self->on_closed_id != 0 && self->connection != NULL)
    {
        g_signal_handler_disconnect (self->connection, self->on_closed_id);
        self->on_closed_id = 0;
    }
    if (self->on_error_id != 0 && self->connection != NULL)
    {
        g_signal_handler_disconnect (self->connection, self->on_error_id);
        self->on_error_id = 0;
    }
    g_clear_object (&self->connection);
    G_OBJECT_CLASS (lc_bridge_channel_parent_class)->dispose (object);
}

static void
lc_bridge_channel_finalize (GObject *object)
{
    LcBridgeChannel *self = LC_BRIDGE_CHANNEL (object);

    g_clear_pointer (&self->endpoints,     g_hash_table_unref);
    g_clear_pointer (&self->pending_calls, g_hash_table_unref);
    g_free (self->bridge_id);
    g_free (self->too_large);
    g_free (self->agent_name);
    G_OBJECT_CLASS (lc_bridge_channel_parent_class)->finalize (object);
}

static void
lc_bridge_channel_class_init (LcBridgeChannelClass *klass)
{
    GObjectClass *object_class = G_OBJECT_CLASS (klass);
    object_class->dispose  = lc_bridge_channel_dispose;
    object_class->finalize = lc_bridge_channel_finalize;
}

static void
lc_bridge_channel_init (LcBridgeChannel *self)
{
    self->endpoints     = g_hash_table_new_full (g_str_hash, g_str_equal,
                                                  g_free, endpoint_rec_free);
    self->pending_calls = g_hash_table_new_full (g_str_hash, g_str_equal,
                                                  g_free, g_object_unref);
    self->next_corr_id  = 1;
    self->is_connected  = FALSE;
}

/* ── public API ────────────────────────────────────────────────────── */

LcBridgeChannel *
lc_bridge_channel_new_for_connection (const gchar             *bridge_id,
                                      SoupWebsocketConnection *connection)
{
    LcBridgeChannel *self;

    g_return_val_if_fail (bridge_id != NULL, NULL);
    g_return_val_if_fail (SOUP_IS_WEBSOCKET_CONNECTION (connection), NULL);

    self = g_object_new (LC_TYPE_BRIDGE_CHANNEL, NULL);
    self->bridge_id  = g_strdup (bridge_id);
    self->connection = g_object_ref (connection);
    lc_bridge_accept_large_messages (connection);
    return self;
}

void
lc_bridge_channel_set_agent_name (LcBridgeChannel *self,
                                  const gchar     *agent_name)
{
    g_return_if_fail (LC_IS_BRIDGE_CHANNEL (self));

    g_free (self->agent_name);
    self->agent_name = (agent_name != NULL && agent_name[0] != '\0')
                          ? g_strdup (agent_name)
                          : NULL;
}

void
lc_bridge_channel_start (LcBridgeChannel *self)
{
    g_return_if_fail (LC_IS_BRIDGE_CHANNEL (self));
    if (self->started)
        return;
    self->started = TRUE;
    self->is_connected = TRUE;

    self->on_message_id = g_signal_connect (self->connection, "message",
                                             G_CALLBACK (on_ws_message),
                                             self);
    self->on_closed_id  = g_signal_connect (self->connection, "closed",
                                             G_CALLBACK (on_ws_closed),
                                             self);
    self->on_error_id   = g_signal_connect (self->connection, "error",
                                             G_CALLBACK (on_ws_error), self);
    g_signal_emit_by_name (self, "connection-changed", TRUE);
}
