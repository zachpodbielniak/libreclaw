/*
 * lc-bridge-client.c - Outbound bridge client
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#include "libreclaw.h"
#include "bridge/lc-bridge-private.h"
#include "util/lc-http.h"

#include <libsoup/soup.h>
#include <mcp-mux-transport.h>
#include <mcp-server.h>

#include <string.h>

/* ── per-endpoint record ──────────────────────────────────────────── */

typedef struct
{
    gchar           *endpoint_id;
    gchar           *display_name;
    McpServer       *server;        /* owned (ref'd from caller) */
    McpMuxTransport *transport;     /* owned */
} EndpointRec;

static void
endpoint_rec_free (gpointer data)
{
    EndpointRec *rec = data;
    if (rec == NULL) return;

    /* The caller still holds the server, and the server the transport and
     * its callback: without this a later notification or a late tool
     * answer goes through mux_send_cb() with this freed record.  A server
     * added again since has another transport and is not touched. */
    mcp_mux_transport_set_send_callback (rec->transport, NULL, NULL, NULL);
    if (mcp_server_get_transport (rec->server)
        == MCP_TRANSPORT (rec->transport))
        g_object_set_data (G_OBJECT (rec->server), "lc-bridge-client", NULL);
    mcp_mux_transport_set_connected (rec->transport, FALSE);

    g_clear_object (&rec->server);
    g_clear_object (&rec->transport);
    g_free (rec->endpoint_id);
    g_free (rec->display_name);
    g_free (rec);
}

/* ── object ───────────────────────────────────────────────────────── */

struct _LcBridgeClient
{
    GObject parent_instance;

    GMainContext            *context;        /* owned */
    SoupSession             *session;        /* owned */
    SoupWebsocketConnection *connection;     /* owned */
    gulong                   on_message_id;
    gulong                   on_closed_id;
    gulong                   on_error_id;

    gchar                   *url;
    gchar                   *bearer_token;
    gchar                   *display_name;
    gchar                   *local_user_id;      /* owned; attached to chat.message_out */
    gchar                   *remote_agent_name;  /* owned; from welcome */

    /* endpoint_id (owned) → EndpointRec (owned) */
    GHashTable              *endpoints;

    gboolean                 is_connected;
};

enum {
    SIG_CONNECTED,
    SIG_DISCONNECTED,
    SIG_CHAT_MESSAGE_RECEIVED,
    SIG_CHAT_ROOM_ADDED,
    SIG_CHAT_ROOM_REMOVED,
    SIG_ERROR,
    N_SIGNALS
};

static guint signals[N_SIGNALS];

G_DEFINE_TYPE (LcBridgeClient, lc_bridge_client, G_TYPE_OBJECT)

static void reset_endpoint_sessions (LcBridgeClient *self);

/* ── helpers ──────────────────────────────────────────────────────── */

static void
send_envelope_node (LcBridgeClient *self, JsonNode *envelope)
{
    g_autofree gchar *str = NULL;
    JsonGenerator *gen;

    if (self->connection == NULL || !self->is_connected)
        return;

    gen = json_generator_new ();
    json_generator_set_root (gen, envelope);
    str = json_generator_to_data (gen, NULL);
    g_object_unref (gen);
    soup_websocket_connection_send_text (self->connection, str);
}

static void
send_envelope (LcBridgeClient    *self,
               LcBridgeFrameKind  kind,
               const gchar       *id,
               JsonObject        *payload)
{
    g_autoptr(JsonNode) env = lc_bridge_proto_encode (kind, id, payload);
    send_envelope_node (self, env);
}

static void
mux_send_cb (McpMuxTransport *transport,
             JsonNode        *frame,
             gpointer         user_data)
{
    EndpointRec    *rec  = user_data;
    LcBridgeClient *self;
    g_autoptr(JsonObject) payload = json_object_new ();
    JsonNode       *frame_copy;
    LcBridgeFrameKind k = LC_BRIDGE_FRAME_MCP_NOTIFY;
    JsonObject     *o;

    (void) transport;

    self = g_object_get_data (G_OBJECT (rec->server), "lc-bridge-client");
    if (self == NULL) return;

    o = json_node_get_object (frame);
    if (o != NULL
        && json_object_has_member (o, "id")
        && (json_object_has_member (o, "result")
            || json_object_has_member (o, "error")))
        k = LC_BRIDGE_FRAME_MCP_RESPONSE;
    else if (o != NULL
             && json_object_has_member (o, "id")
             && json_object_has_member (o, "method"))
        /* The bridge client should not be originating MCP requests
         * in v1 — the model is server-drives-client.  But if a server
         * is later attached that needs to push requests, we'd encode
         * them here. */
        k = LC_BRIDGE_FRAME_MCP_REQUEST;

    json_object_set_string_member (payload, "endpoint", rec->endpoint_id);
    frame_copy = json_node_copy (frame);
    json_object_set_member (payload, "frame", frame_copy);

    send_envelope (self, k, NULL, payload);
}

static void
endpoints_announce (LcBridgeClient *self)
{
    g_autoptr(JsonObject) payload = json_object_new ();
    g_autoptr(JsonArray)  arr     = json_array_new ();
    GHashTableIter it;
    gpointer key, value;

    g_hash_table_iter_init (&it, self->endpoints);
    while (g_hash_table_iter_next (&it, &key, &value))
    {
        EndpointRec *rec = value;
        JsonObject  *eo  = json_object_new ();
        json_object_set_string_member (eo, "id",   rec->endpoint_id);
        json_object_set_string_member (eo, "name", rec->display_name);
        json_array_add_object_element (arr, eo);
    }

    {
        JsonNode *anode = json_node_new (JSON_NODE_ARRAY);
        json_node_take_array (anode, g_steal_pointer (&arr));
        json_object_set_member (payload, "mcp_endpoints", anode);
    }
    send_envelope (self, LC_BRIDGE_FRAME_MCP_ENDPOINTS_CHANGED,
                   NULL, payload);
}

static void
send_hello (LcBridgeClient *self)
{
    g_autoptr(JsonObject) payload  = json_object_new ();
    g_autoptr(JsonObject) caps     = json_object_new ();
    g_autoptr(JsonArray)  eparr    = json_array_new ();
    GHashTableIter it;
    gpointer key, value;

    json_object_set_int_member    (payload, "protocol_version",
                                    LC_BRIDGE_PROTOCOL_VERSION);
    json_object_set_string_member (payload, "client_name",
                                    self->display_name != NULL
                                        ? self->display_name : "libreclaw-client");

    json_object_set_boolean_member (caps, "chat", TRUE);
    json_object_set_boolean_member (caps, "mcp",  TRUE);
    {
        JsonNode *cnode = json_node_new (JSON_NODE_OBJECT);
        json_node_take_object (cnode, json_object_ref (caps));
        json_object_set_member (payload, "capabilities", cnode);
    }

    g_hash_table_iter_init (&it, self->endpoints);
    while (g_hash_table_iter_next (&it, &key, &value))
    {
        EndpointRec *rec = value;
        JsonObject  *eo  = json_object_new ();
        json_object_set_string_member (eo, "id",   rec->endpoint_id);
        json_object_set_string_member (eo, "name", rec->display_name);
        json_array_add_object_element (eparr, eo);
    }
    {
        JsonNode *enode = json_node_new (JSON_NODE_ARRAY);
        json_node_take_array (enode, g_steal_pointer (&eparr));
        json_object_set_member (payload, "mcp_endpoints", enode);
    }

    send_envelope (self, LC_BRIDGE_FRAME_CONTROL_HELLO, NULL, payload);
}

/* ── frame dispatch ───────────────────────────────────────────────── */

static void
handle_chat_message_in (LcBridgeClient *self, const LcBridgeFrame *frame)
{
    JsonObject *p = frame->payload;
    const gchar *room_id   = NULL;
    const gchar *sender_id = NULL;
    const gchar *sender_nm = NULL;
    const gchar *body      = NULL;
    gint64       timestamp = 0;
    LcInboundMessage *msg;

    if (p == NULL) return;
    if (json_object_has_member (p, "room_id"))
        room_id = json_object_get_string_member (p, "room_id");
    if (json_object_has_member (p, "sender_id"))
        sender_id = json_object_get_string_member (p, "sender_id");
    if (json_object_has_member (p, "sender_name"))
        sender_nm = json_object_get_string_member (p, "sender_name");
    if (json_object_has_member (p, "body"))
        body = json_object_get_string_member (p, "body");
    if (json_object_has_member (p, "timestamp"))
        timestamp = json_object_get_int_member (p, "timestamp");
    if (body == NULL) return;

    /* sender_name fallback chain: per-frame sender_name → the
     * agent_name announced in control.welcome → empty.  Without
     * the welcome fallback the local cmacs renders an empty heading
     * when the server forgets to stamp the per-message field. */
    if ((sender_nm == NULL || sender_nm[0] == '\0')
        && self->remote_agent_name != NULL)
        sender_nm = self->remote_agent_name;

    /* timestamp fallback: if the server didn't stamp it, use "now"
     * so the org buffer doesn't render 1970-01-01. */
    if (timestamp <= 0)
        timestamp = (gint64) (g_get_real_time () / G_USEC_PER_SEC);

    msg = lc_inbound_message_new ("bridge",
                                  sender_id != NULL ? sender_id : "",
                                  sender_nm, room_id, NULL, body,
                                  timestamp);
    g_signal_emit (self, signals[SIG_CHAT_MESSAGE_RECEIVED], 0, msg);
    lc_inbound_message_free (msg);
}

static void
handle_mcp_frame_to_endpoint (LcBridgeClient *self,
                              const LcBridgeFrame *frame)
{
    JsonObject *p = frame->payload;
    const gchar *endpoint_id;
    JsonNode    *inner;
    EndpointRec *rec;

    if (p == NULL) return;
    if (!json_object_has_member (p, "endpoint")
        || !json_object_has_member (p, "frame"))
        return;
    endpoint_id = json_object_get_string_member (p, "endpoint");
    inner       = json_object_get_member        (p, "frame");
    if (endpoint_id == NULL || inner == NULL) return;
    rec = g_hash_table_lookup (self->endpoints, endpoint_id);
    if (rec == NULL) return;
    mcp_mux_transport_dispatch_frame (rec->transport, inner);
}

static void
dispatch_envelope (LcBridgeClient *self, JsonNode *envelope)
{
    LcBridgeFrame frame;
    g_autoptr(GError) error = NULL;

    if (!lc_bridge_proto_decode (envelope, &frame, &error))
        return;

    switch (frame.kind)
    {
    case LC_BRIDGE_FRAME_CONTROL_WELCOME:
        /* Stash the server-advertised agent name so inbound chat
         * frames that don't carry a per-message sender_name can
         * fall back to it. */
        if (frame.payload != NULL
            && json_object_has_member (frame.payload, "agent_name"))
        {
            const gchar *an = json_object_get_string_member (
                                  frame.payload, "agent_name");
            g_free (self->remote_agent_name);
            self->remote_agent_name = (an != NULL && an[0] != '\0')
                                          ? g_strdup (an) : NULL;
        }
        /* All endpoints flip to CONNECTED after welcome arrives. */
        {
            GHashTableIter it;
            gpointer key, value;
            g_hash_table_iter_init (&it, self->endpoints);
            while (g_hash_table_iter_next (&it, &key, &value))
            {
                EndpointRec *rec = value;
                mcp_mux_transport_set_connected (rec->transport, TRUE);
            }
        }
        break;
    case LC_BRIDGE_FRAME_CONTROL_PING:
        send_envelope (self, LC_BRIDGE_FRAME_CONTROL_PONG, frame.id, NULL);
        break;
    case LC_BRIDGE_FRAME_CHAT_MESSAGE_IN:
        handle_chat_message_in (self, &frame);
        break;
    case LC_BRIDGE_FRAME_CHAT_ROOM_ADD:
        if (frame.payload && json_object_has_member (frame.payload, "room_id"))
            g_signal_emit (self, signals[SIG_CHAT_ROOM_ADDED], 0,
                            json_object_get_string_member (frame.payload, "room_id"));
        break;
    case LC_BRIDGE_FRAME_CHAT_ROOM_REMOVE:
        if (frame.payload && json_object_has_member (frame.payload, "room_id"))
            g_signal_emit (self, signals[SIG_CHAT_ROOM_REMOVED], 0,
                            json_object_get_string_member (frame.payload, "room_id"));
        break;
    case LC_BRIDGE_FRAME_MCP_REQUEST:
    case LC_BRIDGE_FRAME_MCP_NOTIFY:
        handle_mcp_frame_to_endpoint (self, &frame);
        break;
    case LC_BRIDGE_FRAME_MCP_RESPONSE:
    case LC_BRIDGE_FRAME_MCP_ENDPOINTS_CHANGED:
    case LC_BRIDGE_FRAME_CONTROL_HELLO:
    case LC_BRIDGE_FRAME_CONTROL_BYE:
    case LC_BRIDGE_FRAME_CONTROL_PONG:
    case LC_BRIDGE_FRAME_CONTROL_ERROR:
    case LC_BRIDGE_FRAME_CHAT_TYPING:
    case LC_BRIDGE_FRAME_UNKNOWN:
    default:
        break;
    }
}

/* ── soup callbacks ───────────────────────────────────────────────── */

static void
on_ws_message (SoupWebsocketConnection *conn,
               gint                     data_type,
               GBytes                  *message,
               gpointer                 user_data)
{
    LcBridgeClient *self = user_data;
    g_autoptr(JsonParser) parser = json_parser_new ();
    g_autoptr(GError) error = NULL;
    gsize size;
    const guchar *bytes;

    (void) conn;
    if (data_type != SOUP_WEBSOCKET_DATA_TEXT) return;
    bytes = g_bytes_get_data (message, &size);
    if (!json_parser_load_from_data (parser, (const gchar *) bytes,
                                      (gssize) size, &error))
        return;
    dispatch_envelope (self, json_parser_get_root (parser));
}

/* Emitted before "closed" when this end refuses a frame. */
static void
on_ws_error (SoupWebsocketConnection *conn, GError *error, gpointer user_data)
{
    LcBridgeClient *self = user_data;
    g_autofree gchar *reason = lc_bridge_too_large_reason (conn, error);

    if (reason != NULL)
        g_warning ("Bridge to %s: closing: %s", self->url, reason);
}

static void
on_ws_closed (SoupWebsocketConnection *conn, gpointer user_data)
{
    LcBridgeClient *self = user_data;
    GHashTableIter it;
    gpointer key, value;

    (void) conn;
    if (!self->is_connected) return;
    self->is_connected = FALSE;
    g_hash_table_iter_init (&it, self->endpoints);
    while (g_hash_table_iter_next (&it, &key, &value))
    {
        EndpointRec *rec = value;
        mcp_mux_transport_set_connected (rec->transport, FALSE);
    }
    g_signal_emit (self, signals[SIG_DISCONNECTED], 0);
}

static void
on_connect_ready (GObject *source, GAsyncResult *result, gpointer user_data)
{
    g_autoptr(GTask) task = G_TASK (user_data);
    LcBridgeClient *self  = LC_BRIDGE_CLIENT (g_task_get_source_object (task));
    g_autoptr(GError) error = NULL;
    SoupWebsocketConnection *conn;

    conn = soup_session_websocket_connect_finish (SOUP_SESSION (source),
                                                   result, &error);
    if (conn == NULL)
    {
        /* The handshake carries the bridge bearer, so it refused to
         * follow a redirect.  libsoup reports that as a generic failed
         * handshake; say what actually happened, and where it pointed,
         * so the fix (the configured URL) is obvious. */
        SoupMessage *msg = g_task_get_task_data (task);
        g_autoptr(GError) refusal = NULL;

        if (msg != NULL && !lc_http_check_redirect (msg, &refusal))
        {
            g_task_return_error (task, g_steal_pointer (&refusal));
            return;
        }
        g_task_return_error (task, g_steal_pointer (&error));
        return;
    }

    g_clear_object (&self->connection);
    self->connection   = conn;
    lc_bridge_accept_large_messages (conn);
    self->is_connected = TRUE;

    self->on_message_id = g_signal_connect (conn, "message",
                                             G_CALLBACK (on_ws_message), self);
    self->on_closed_id  = g_signal_connect (conn, "closed",
                                             G_CALLBACK (on_ws_closed),  self);
    self->on_error_id   = g_signal_connect (conn, "error",
                                             G_CALLBACK (on_ws_error),   self);

    reset_endpoint_sessions (self);
    send_hello (self);

    g_signal_emit (self, signals[SIG_CONNECTED], 0);
    g_task_return_boolean (task, TRUE);
}

/*
 * Make every endpoint's McpServer accept a fresh `initialize`.
 *
 * Handshake state in mcp-glib is per McpServer, and an McpServer is
 * reused across bridge connections -- it belongs to the caller of
 * lc_bridge_client_add_mcp_endpoint(), not to one socket.  When a
 * connection drops, the mux transport goes DISCONNECTED and the server
 * with it; when the next one comes up nothing moves it back to
 * CONNECTING, which is the only state that takes `initialize`.  The
 * server side is a new LcBridgeChannel that will initialize each
 * endpoint again, so without this every call after a reconnect fails
 * with "invalid in the current initialization state".
 *
 * Called before control.hello goes out, so the restart (whose last step
 * is an idle on this context) has run long before the remote can have
 * answered the hello and sent `initialize`.  A server that is already
 * CONNECTING -- the first connection -- is left alone.
 */
static void
reset_endpoint_sessions (LcBridgeClient *self)
{
    GHashTableIter it;
    gpointer key, value;

    g_hash_table_iter_init (&it, self->endpoints);
    while (g_hash_table_iter_next (&it, &key, &value))
    {
        EndpointRec *rec = value;

        if (mcp_session_get_state (MCP_SESSION (rec->server))
            == MCP_SESSION_STATE_CONNECTING)
            continue;

        mcp_server_stop (rec->server);
        mcp_mux_transport_set_connected (rec->transport, TRUE);
        mcp_server_start_async (rec->server, NULL, NULL, NULL);
    }
}

/* ── public API ────────────────────────────────────────────────────── */

LcBridgeClient *
lc_bridge_client_new (GMainContext *context)
{
    LcBridgeClient *self = g_object_new (LC_TYPE_BRIDGE_CLIENT, NULL);
    self->context = (context != NULL)
        ? g_main_context_ref (context)
        : g_main_context_ref_thread_default ();
    return self;
}

void
lc_bridge_client_set_url (LcBridgeClient *self, const gchar *url)
{
    g_return_if_fail (LC_IS_BRIDGE_CLIENT (self));
    g_free (self->url);
    self->url = g_strdup (url);
}

void
lc_bridge_client_set_bearer_token (LcBridgeClient *self, const gchar *token)
{
    g_return_if_fail (LC_IS_BRIDGE_CLIENT (self));
    g_free (self->bearer_token);
    self->bearer_token = g_strdup (token);
}

void
lc_bridge_client_set_display_name (LcBridgeClient *self, const gchar *name)
{
    g_return_if_fail (LC_IS_BRIDGE_CLIENT (self));
    g_free (self->display_name);
    self->display_name = g_strdup (name);
}

void
lc_bridge_client_set_local_user_id (LcBridgeClient *self, const gchar *user_id)
{
    g_return_if_fail (LC_IS_BRIDGE_CLIENT (self));
    g_free (self->local_user_id);
    self->local_user_id = g_strdup (user_id);
}

void
lc_bridge_client_add_mcp_endpoint (LcBridgeClient *self,
                                   const gchar    *endpoint_id,
                                   const gchar    *display_name,
                                   McpServer      *server)
{
    EndpointRec *rec;

    g_return_if_fail (LC_IS_BRIDGE_CLIENT (self));
    g_return_if_fail (endpoint_id != NULL);
    g_return_if_fail (MCP_IS_SERVER (server));

    if (g_hash_table_contains (self->endpoints, endpoint_id))
        return;

    rec = g_new0 (EndpointRec, 1);
    rec->endpoint_id  = g_strdup (endpoint_id);
    rec->display_name = g_strdup (display_name != NULL
                                    ? display_name : endpoint_id);
    rec->server       = g_object_ref (server);
    rec->transport    = mcp_mux_transport_new (self->context);

    g_object_set_data (G_OBJECT (rec->server), "lc-bridge-client", self);
    mcp_mux_transport_set_send_callback (rec->transport,
                                          mux_send_cb, rec, NULL);
    mcp_server_set_transport (rec->server, MCP_TRANSPORT (rec->transport));
    /* Required: McpServer connects its transport signal handlers
     * inside start_async.  Without this call tools/list and
     * tools/call frames arrive on the mux transport, fire the
     * message-received signal, and are silently dropped because
     * nobody is listening yet. */
    mcp_server_start_async (rec->server, NULL, NULL, NULL);

    g_hash_table_insert (self->endpoints, g_strdup (endpoint_id), rec);

    if (self->is_connected)
        endpoints_announce (self);
}

void
lc_bridge_client_remove_mcp_endpoint (LcBridgeClient *self,
                                      const gchar    *endpoint_id)
{
    g_return_if_fail (LC_IS_BRIDGE_CLIENT (self));
    g_return_if_fail (endpoint_id != NULL);

    if (g_hash_table_remove (self->endpoints, endpoint_id)
        && self->is_connected)
        endpoints_announce (self);
}

void
lc_bridge_client_connect_async (LcBridgeClient      *self,
                                GCancellable        *cancellable,
                                GAsyncReadyCallback  callback,
                                gpointer             user_data)
{
    GTask *task = g_task_new (self, cancellable, callback, user_data);
    SoupMessage *msg;

    g_return_if_fail (LC_IS_BRIDGE_CLIENT (self));

    if (self->url == NULL)
    {
        g_task_return_new_error (task, LC_BRIDGE_ERROR,
                                  LC_BRIDGE_ERROR_TRANSPORT,
                                  "no URL configured");
        g_object_unref (task);
        return;
    }

    if (self->session == NULL)
        self->session = soup_session_new ();

    msg = lc_http_message_new ("GET", self->url,
                               self->bearer_token != NULL
                                   ? LC_HTTP_CARRIES_CREDENTIALS
                                   : LC_HTTP_NO_CREDENTIALS);
    if (msg == NULL)
    {
        g_task_return_new_error (task, LC_BRIDGE_ERROR,
                                  LC_BRIDGE_ERROR_TRANSPORT,
                                  "invalid URL \"%s\"", self->url);
        g_object_unref (task);
        return;
    }
    if (self->bearer_token != NULL)
    {
        g_autofree gchar *auth =
            g_strdup_printf ("Bearer %s", self->bearer_token);
        soup_message_headers_replace (soup_message_get_request_headers (msg),
                                       "Authorization", auth);
    }

    /* Kept on the task so on_connect_ready() can tell a refused
     * redirect from any other failed handshake. */
    g_task_set_task_data (task, g_object_ref (msg), g_object_unref);
    soup_session_websocket_connect_async (self->session, msg, NULL, NULL,
                                           G_PRIORITY_DEFAULT, cancellable,
                                           on_connect_ready, task);
    g_object_unref (msg);
}

gboolean
lc_bridge_client_connect_finish (LcBridgeClient *self,
                                 GAsyncResult   *result,
                                 GError        **error)
{
    g_return_val_if_fail (LC_IS_BRIDGE_CLIENT (self), FALSE);
    return g_task_propagate_boolean (G_TASK (result), error);
}

void
lc_bridge_client_disconnect_async (LcBridgeClient      *self,
                                   GCancellable        *cancellable,
                                   GAsyncReadyCallback  callback,
                                   gpointer             user_data)
{
    g_autoptr(GTask) task = g_task_new (self, cancellable, callback, user_data);

    if (self->connection != NULL)
        soup_websocket_connection_close (self->connection,
                                          SOUP_WEBSOCKET_CLOSE_NORMAL, NULL);
    g_task_return_boolean (task, TRUE);
}

gboolean
lc_bridge_client_disconnect_finish (LcBridgeClient *self,
                                    GAsyncResult   *result,
                                    GError        **error)
{
    g_return_val_if_fail (LC_IS_BRIDGE_CLIENT (self), FALSE);
    return g_task_propagate_boolean (G_TASK (result), error);
}

gboolean
lc_bridge_client_is_connected (LcBridgeClient *self)
{
    g_return_val_if_fail (LC_IS_BRIDGE_CLIENT (self), FALSE);
    return self->is_connected;
}

const gchar *
lc_bridge_client_get_remote_agent_name (LcBridgeClient *self)
{
    g_return_val_if_fail (LC_IS_BRIDGE_CLIENT (self), NULL);
    return self->remote_agent_name;
}

gboolean
lc_bridge_client_send_message (LcBridgeClient    *self,
                               LcOutboundMessage *msg,
                               GError           **error)
{
    g_autoptr(JsonObject) payload = json_object_new ();
    const gchar *body  = lc_outbound_message_get_body        (msg);
    const gchar *room  = lc_outbound_message_get_target_room (msg);
    const gchar *html  = lc_outbound_message_get_html_body   (msg);
    const gchar *thread = lc_outbound_message_get_thread_id  (msg);

    g_return_val_if_fail (LC_IS_BRIDGE_CLIENT (self), FALSE);
    if (!self->is_connected)
    {
        g_set_error_literal (error, LC_BRIDGE_ERROR,
                             LC_BRIDGE_ERROR_TRANSPORT,
                             "bridge not connected");
        return FALSE;
    }
    if (body  != NULL) json_object_set_string_member (payload, "body",       body);
    if (room  != NULL) json_object_set_string_member (payload, "room_id",    room);
    if (html  != NULL) json_object_set_string_member (payload, "html_body",  html);
    if (thread!= NULL) json_object_set_string_member (payload, "thread_id",  thread);
    /* Attach a stable sender_id so server-side command_allowed_users
     * matching can pin a fixed identity (rather than the per-connection
     * bridge id).  Absent when the caller hasn't set one — the server
     * falls back to the bridge id in that case. */
    if (self->local_user_id != NULL)
        json_object_set_string_member (payload, "sender_id",
                                        self->local_user_id);

    send_envelope (self, LC_BRIDGE_FRAME_CHAT_MESSAGE_OUT, NULL, payload);
    return TRUE;
}

/* ── lifecycle ────────────────────────────────────────────────────── */

static void
lc_bridge_client_dispose (GObject *object)
{
    LcBridgeClient *self = LC_BRIDGE_CLIENT (object);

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
    g_clear_object (&self->session);
    G_OBJECT_CLASS (lc_bridge_client_parent_class)->dispose (object);
}

static void
lc_bridge_client_finalize (GObject *object)
{
    LcBridgeClient *self = LC_BRIDGE_CLIENT (object);

    g_clear_pointer (&self->endpoints, g_hash_table_unref);
    g_clear_pointer (&self->context,   g_main_context_unref);
    g_free (self->url);
    g_free (self->bearer_token);
    g_free (self->display_name);
    g_free (self->local_user_id);
    g_free (self->remote_agent_name);
    G_OBJECT_CLASS (lc_bridge_client_parent_class)->finalize (object);
}

static void
lc_bridge_client_class_init (LcBridgeClientClass *klass)
{
    GObjectClass *object_class = G_OBJECT_CLASS (klass);
    object_class->dispose  = lc_bridge_client_dispose;
    object_class->finalize = lc_bridge_client_finalize;

    signals[SIG_CONNECTED] =
        g_signal_new ("connected",
                       LC_TYPE_BRIDGE_CLIENT, G_SIGNAL_RUN_LAST,
                       0, NULL, NULL, NULL,
                       G_TYPE_NONE, 0);
    signals[SIG_DISCONNECTED] =
        g_signal_new ("disconnected",
                       LC_TYPE_BRIDGE_CLIENT, G_SIGNAL_RUN_LAST,
                       0, NULL, NULL, NULL,
                       G_TYPE_NONE, 0);
    signals[SIG_CHAT_MESSAGE_RECEIVED] =
        g_signal_new ("chat-message-received",
                       LC_TYPE_BRIDGE_CLIENT, G_SIGNAL_RUN_LAST,
                       0, NULL, NULL, NULL,
                       G_TYPE_NONE, 1, LC_TYPE_INBOUND_MESSAGE);
    signals[SIG_CHAT_ROOM_ADDED] =
        g_signal_new ("chat-room-added",
                       LC_TYPE_BRIDGE_CLIENT, G_SIGNAL_RUN_LAST,
                       0, NULL, NULL, NULL,
                       G_TYPE_NONE, 1, G_TYPE_STRING);
    signals[SIG_CHAT_ROOM_REMOVED] =
        g_signal_new ("chat-room-removed",
                       LC_TYPE_BRIDGE_CLIENT, G_SIGNAL_RUN_LAST,
                       0, NULL, NULL, NULL,
                       G_TYPE_NONE, 1, G_TYPE_STRING);
    signals[SIG_ERROR] =
        g_signal_new ("error",
                       LC_TYPE_BRIDGE_CLIENT, G_SIGNAL_RUN_LAST,
                       0, NULL, NULL, NULL,
                       G_TYPE_NONE, 1, G_TYPE_ERROR);
}

static void
lc_bridge_client_init (LcBridgeClient *self)
{
    self->endpoints = g_hash_table_new_full (g_str_hash, g_str_equal,
                                              g_free, endpoint_rec_free);
}
