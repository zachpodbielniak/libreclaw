/*
 * test-bridge-end-to-end.c - Live LcBridgeServer ↔ LcBridgeClient round trip
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * Spins up an LcBridgeServer on 127.0.0.1:<ephemeral>, connects an
 * LcBridgeClient that exposes a single MCP server with one "echo"
 * tool, and exercises:
 *
 *   1. WSS handshake + auth
 *   2. Chat round trip (client → server, server → client)
 *   3. MCP tool call from the server side that runs on the client
 *      and returns a result
 *   4. Clean teardown
 *
 * This is the highest-fidelity check for the bridge subsystem — if it
 * passes, every layer (proto codec, mux transport, channel, server,
 * client) is wired together correctly.
 */

#include "libreclaw.h"

#include <mcp.h>
#include <libsoup/soup.h>

/* ── echo tool on the client side ─────────────────────────────────── */

static McpToolResult *
echo_tool_handler (McpServer    *server,
                   const gchar  *name,
                   JsonObject   *arguments,
                   gpointer      user_data)
{
    const gchar *text = "";
    McpToolResult *result;

    (void) server;
    (void) name;
    (void) user_data;

    if (arguments != NULL && json_object_has_member (arguments, "text"))
        text = json_object_get_string_member (arguments, "text");
    result = mcp_tool_result_new (FALSE);
    mcp_tool_result_add_text (result, text);
    return result;
}

/* ── server side: detect when a bridge connects ───────────────────── */

typedef struct
{
    GMainLoop      *loop;
    gboolean        bridge_seen;
    LcChannel      *the_channel;       /* borrowed (manager owns) */
    GQueue         *inbound_messages;  /* element-type LcInboundMessage* (owned) */
} ServerCtx;

static ServerCtx *
server_ctx_new (GMainContext *ctx)
{
    ServerCtx *s = g_new0 (ServerCtx, 1);
    s->loop = g_main_loop_new (ctx, FALSE);
    s->inbound_messages = g_queue_new ();
    return s;
}

static void
server_ctx_free (ServerCtx *s)
{
    g_queue_free_full (s->inbound_messages,
                        (GDestroyNotify) lc_inbound_message_free);
    g_main_loop_unref (s->loop);
    g_free (s);
}

static void
on_channel_message_received (LcChannel       *channel,
                              LcInboundMessage *msg,
                              gpointer         user_data)
{
    ServerCtx *s = user_data;
    (void) channel;
    g_queue_push_tail (s->inbound_messages, lc_inbound_message_copy (msg));
}

static void
on_channel_registered (LcChannelManager *mgr,
                       LcChannel        *channel,
                       gpointer          user_data)
{
    ServerCtx *s = user_data;
    (void) mgr;
    s->bridge_seen = TRUE;
    s->the_channel = channel;
    g_signal_connect (channel, "message-received",
                       G_CALLBACK (on_channel_message_received), s);
}

/* ── client side: connection callback ─────────────────────────────── */

typedef struct
{
    gboolean   connected;
    GMainLoop *loop;
    GError    *error;
    GQueue    *received_chats;      /* element-type LcInboundMessage* (owned) */
} ClientCtx;

static ClientCtx *
client_ctx_new (GMainContext *ctx)
{
    ClientCtx *c = g_new0 (ClientCtx, 1);
    c->loop = g_main_loop_new (ctx, FALSE);
    c->received_chats = g_queue_new ();
    return c;
}

static void
client_ctx_free (ClientCtx *c)
{
    g_queue_free_full (c->received_chats,
                        (GDestroyNotify) lc_inbound_message_free);
    g_main_loop_unref (c->loop);
    g_clear_error (&c->error);
    g_free (c);
}

static void
on_client_connect_done (GObject *source, GAsyncResult *res, gpointer user_data)
{
    ClientCtx *c = user_data;
    c->connected = lc_bridge_client_connect_finish (LC_BRIDGE_CLIENT (source),
                                                    res, &c->error);
}

static void
on_client_chat_message (LcBridgeClient   *client,
                        LcInboundMessage *msg,
                        gpointer          user_data)
{
    ClientCtx *c = user_data;
    (void) client;
    g_queue_push_tail (c->received_chats, lc_inbound_message_copy (msg));
}

/* ── pump helper ──────────────────────────────────────────────────── */

static gboolean
pump_until (GMainContext *ctx,
            gboolean    (*cond) (gpointer),
            gpointer      data,
            guint         deadline_ms)
{
    gint64 deadline = g_get_monotonic_time () + (gint64) deadline_ms * 1000;
    while (!cond (data) && g_get_monotonic_time () < deadline)
        g_main_context_iteration (ctx, TRUE);
    return cond (data);
}

static gboolean
client_connected (gpointer data) { return ((ClientCtx *) data)->connected; }

static gboolean
server_saw_bridge (gpointer data) { return ((ServerCtx *) data)->bridge_seen; }

static gboolean
client_got_one_chat (gpointer data)
{ return g_queue_get_length (((ClientCtx *) data)->received_chats) >= 1; }

/* True once the server-side channel has received control.hello and
 * therefore knows about at least one MCP endpoint.  The bridge channel
 * is registered with the channel manager at WSS-accept time, so
 * server_saw_bridge alone races the announcement. */
static gboolean
server_has_endpoints (gpointer data)
{
    ServerCtx *s = data;
    GList *eps;
    gboolean has;

    if (s->the_channel == NULL)
        return FALSE;
    eps = lc_bridge_list_mcp_endpoints (LC_BRIDGE (s->the_channel));
    has = (eps != NULL);
    g_list_free_full (eps,
                      (GDestroyNotify) lc_bridge_mcp_endpoint_info_free);
    return has;
}

static gboolean
server_got_one_chat (gpointer data)
{ return g_queue_get_length (((ServerCtx *) data)->inbound_messages) >= 1; }

/* ── the integration test ─────────────────────────────────────────── */

typedef struct
{
    JsonNode *result;
    GError   *error;
    gboolean  done;
} CallCtx;

static void
on_call_mcp_done (GObject *source, GAsyncResult *res, gpointer user_data)
{
    CallCtx *cc = user_data;
    cc->result = lc_bridge_call_mcp_finish (LC_BRIDGE (source), res, &cc->error);
    cc->done = TRUE;
}

static gboolean
call_done_pred (gpointer data) { return ((CallCtx *) data)->done; }

static void
test_full_round_trip (void)
{
    g_autoptr(GMainContext) mctx = g_main_context_new ();
    g_autoptr(LcChannelManager) mgr  = NULL;
    g_autoptr(LcBridgeToolRegistry) reg = NULL;
    g_autoptr(LcBridgeServer) srv  = NULL;
    g_autoptr(LcBridgeClient) cli  = NULL;
    g_autoptr(McpServer)      mcp_srv  = NULL;
    g_autoptr(McpTool)        echo_tool = NULL;
    g_autoptr(GError) error = NULL;
    g_autoptr(GPtrArray) keys = NULL;
    ServerCtx *sctx;
    ClientCtx *cctx;
    GSList *uris;
    g_autofree gchar *url = NULL;
    GSList *l;
    guint    port = 0;
    const gchar *bridge_id;

    g_main_context_push_thread_default (mctx);

    /* ── server side ── */
    mgr = lc_channel_manager_new ();
    reg = lc_bridge_tool_registry_new ();
    srv = lc_bridge_server_new (mgr, reg);

    keys = g_ptr_array_new_with_free_func ((GDestroyNotify) lc_api_key_free);
    {
        const gchar * const scopes[] = { "bridge", NULL };
        g_ptr_array_add (keys, lc_api_key_new ("e2e-test",
                                                "supersecret",
                                                (GStrv) scopes,
                                                NULL, NULL));
    }
    lc_bridge_server_set_api_keys (srv, keys);

    /* LcBridgeServer doesn't expose its ephemeral port via a getter
     * in 0.21.0; pick a deterministic high port for the test. */
    port = 47733;
    g_assert_true (lc_bridge_server_start (srv, "127.0.0.1", port, &error));
    g_assert_no_error (error);

    sctx = server_ctx_new (mctx);
    g_signal_connect (mgr, "channel-registered",
                       G_CALLBACK (on_channel_registered), sctx);

    /* ── client side ── */
    mcp_srv = mcp_server_new ("test-edge", "1.0.0");
    echo_tool = mcp_tool_new ("echo", "echo the text arg");
    mcp_server_add_tool (mcp_srv, echo_tool, echo_tool_handler, NULL, NULL);

    cli = lc_bridge_client_new (mctx);
    url = g_strdup_printf ("ws://127.0.0.1:%u/api/v1/bridge", port);
    lc_bridge_client_set_url          (cli, url);
    lc_bridge_client_set_bearer_token (cli, "supersecret");
    lc_bridge_client_set_display_name (cli, "test-client");
    lc_bridge_client_add_mcp_endpoint (cli, "echoer", "echo endpoint", mcp_srv);

    cctx = client_ctx_new (mctx);
    g_signal_connect (cli, "chat-message-received",
                       G_CALLBACK (on_client_chat_message), cctx);

    lc_bridge_client_connect_async (cli, NULL, on_client_connect_done, cctx);

    /* ── pump until both sides report connection ── */
    g_assert_true (pump_until (mctx, client_connected, cctx, 5000));
    g_assert_no_error (cctx->error);
    g_assert_true (lc_bridge_client_is_connected (cli));

    g_assert_true (pump_until (mctx, server_saw_bridge, sctx, 5000));
    g_assert_true (sctx->bridge_seen);
    g_assert_nonnull (sctx->the_channel);

    bridge_id = lc_channel_get_id (sctx->the_channel);
    g_assert_nonnull (bridge_id);
    g_assert_true (g_str_has_prefix (bridge_id, "bridge:"));

    /* ── chat: server → client ── */
    {
        g_autoptr(LcOutboundMessage) msg =
            lc_outbound_message_new (lc_channel_get_id (sctx->the_channel),
                                      "room-1", NULL,
                                      "hello from server", NULL, NULL);
        lc_channel_send_message_async (sctx->the_channel, msg, NULL,
                                        NULL, NULL);
    }
    g_assert_true (pump_until (mctx, client_got_one_chat, cctx, 5000));
    {
        LcInboundMessage *m = g_queue_pop_head (cctx->received_chats);
        g_assert_cmpstr (lc_inbound_message_get_body (m), ==,
                         "hello from server");
        g_assert_cmpstr (lc_inbound_message_get_room_id (m), ==, "room-1");
        lc_inbound_message_free (m);
    }

    /* ── chat: client → server ── */
    {
        g_autoptr(LcOutboundMessage) msg =
            lc_outbound_message_new ("bridge", "room-1", NULL,
                                      "hello from client", NULL, NULL);
        g_autoptr(GError) e = NULL;
        g_assert_true (lc_bridge_client_send_message (cli, msg, &e));
    }
    g_assert_true (pump_until (mctx, server_got_one_chat, sctx, 5000));
    {
        LcInboundMessage *m = g_queue_pop_head (sctx->inbound_messages);
        g_assert_cmpstr (lc_inbound_message_get_body (m), ==,
                         "hello from client");
        lc_inbound_message_free (m);
    }

    /* ── MCP tool call: server → client → tool → result back ── */
    {
        g_autoptr(JsonBuilder) b = json_builder_new ();
        g_autoptr(JsonNode) request = NULL;
        CallCtx cc = { NULL, NULL, FALSE };

        json_builder_begin_object (b);
        json_builder_set_member_name (b, "jsonrpc");
        json_builder_add_string_value (b, "2.0");
        json_builder_set_member_name (b, "id");
        json_builder_add_string_value (b, "1");
        json_builder_set_member_name (b, "method");
        json_builder_add_string_value (b, "tools/call");
        json_builder_set_member_name (b, "params");
        json_builder_begin_object (b);
        json_builder_set_member_name (b, "name");
        json_builder_add_string_value (b, "echo");
        json_builder_set_member_name (b, "arguments");
        json_builder_begin_object (b);
        json_builder_set_member_name (b, "text");
        json_builder_add_string_value (b, "round-trip-text");
        json_builder_end_object (b);
        json_builder_end_object (b);
        json_builder_end_object (b);
        request = json_builder_get_root (b);

        lc_bridge_call_mcp_async (LC_BRIDGE (sctx->the_channel),
                                   "echoer", request, NULL,
                                   on_call_mcp_done, &cc);

        g_assert_true (pump_until (mctx, call_done_pred, &cc, 5000));
        g_assert_no_error (cc.error);
        g_assert_nonnull (cc.result);
        /* The result is the raw JSON-RPC response: { jsonrpc, id,
         * result: { content: [...] } }. */
        g_assert_true (JSON_NODE_HOLDS_OBJECT (cc.result));
        {
            JsonObject *resp = json_node_get_object (cc.result);
            JsonObject *result_obj;
            JsonArray  *content;
            JsonObject *first;

            g_assert_true (json_object_has_member (resp, "result"));
            result_obj = json_object_get_object_member (resp, "result");
            g_assert_nonnull (result_obj);
            g_assert_true (json_object_has_member (result_obj, "content"));
            content = json_object_get_array_member (result_obj, "content");
            g_assert_cmpuint (json_array_get_length (content), >=, 1);
            first = json_array_get_object_element (content, 0);
            g_assert_cmpstr (json_object_get_string_member (first, "text"),
                              ==, "round-trip-text");
        }
        json_node_unref (cc.result);
    }

    /* ── teardown ── */
    lc_bridge_client_disconnect_async (cli, NULL, NULL, NULL);
    {
        gint64 deadline = g_get_monotonic_time () + 1 * G_USEC_PER_SEC;
        while (lc_bridge_client_is_connected (cli)
               && g_get_monotonic_time () < deadline)
            g_main_context_iteration (mctx, FALSE);
    }
    lc_bridge_server_stop (srv);

    /* Drain pending sources so finalizers run on the right context. */
    while (g_main_context_pending (mctx))
        g_main_context_iteration (mctx, FALSE);

    server_ctx_free (sctx);
    client_ctx_free (cctx);
    g_main_context_pop_thread_default (mctx);

    /* Suppress -Wunused warnings on uris. */
    (void) uris; (void) l;
}

static void
test_auth_failure_drops_connection (void)
{
    g_autoptr(GMainContext) mctx = g_main_context_new ();
    g_autoptr(LcChannelManager) mgr = NULL;
    g_autoptr(LcBridgeToolRegistry) reg = NULL;
    g_autoptr(LcBridgeServer) srv  = NULL;
    g_autoptr(LcBridgeClient) cli  = NULL;
    g_autoptr(McpServer)      mcp_srv = NULL;
    g_autoptr(McpTool)        echo  = NULL;
    g_autoptr(GError) error = NULL;
    g_autoptr(GPtrArray) keys = NULL;
    ClientCtx *cctx;
    g_autofree gchar *url = NULL;
    guint port = 47734;

    g_main_context_push_thread_default (mctx);

    mgr = lc_channel_manager_new ();
    reg = lc_bridge_tool_registry_new ();
    srv = lc_bridge_server_new (mgr, reg);

    keys = g_ptr_array_new_with_free_func ((GDestroyNotify) lc_api_key_free);
    {
        const gchar * const scopes[] = { "bridge", NULL };
        g_ptr_array_add (keys, lc_api_key_new ("only-valid",
                                                "rightkey",
                                                (GStrv) scopes,
                                                NULL, NULL));
    }
    lc_bridge_server_set_api_keys (srv, keys);
    g_assert_true (lc_bridge_server_start (srv, "127.0.0.1", port, &error));
    g_assert_no_error (error);

    mcp_srv = mcp_server_new ("ae", "1");
    echo    = mcp_tool_new ("echo", "echo");
    mcp_server_add_tool (mcp_srv, echo, echo_tool_handler, NULL, NULL);

    cli = lc_bridge_client_new (mctx);
    url = g_strdup_printf ("ws://127.0.0.1:%u/api/v1/bridge", port);
    lc_bridge_client_set_url          (cli, url);
    /* Wrong token — should be rejected before/at WSS upgrade. */
    lc_bridge_client_set_bearer_token (cli, "wrongkey");
    lc_bridge_client_add_mcp_endpoint (cli, "echoer", NULL, mcp_srv);

    cctx = client_ctx_new (mctx);
    lc_bridge_client_connect_async (cli, NULL, on_client_connect_done, cctx);

    /* libsoup may report success at handshake then the server closes
     * immediately with POLICY_VIOLATION; either way, the client must
     * NOT end up in a sustained connected state. */
    {
        gint64 deadline = g_get_monotonic_time () + 2 * G_USEC_PER_SEC;
        while (g_get_monotonic_time () < deadline)
            g_main_context_iteration (mctx, FALSE);
    }
    g_assert_false (lc_bridge_client_is_connected (cli));

    lc_bridge_server_stop (srv);
    while (g_main_context_pending (mctx))
        g_main_context_iteration (mctx, FALSE);

    client_ctx_free (cctx);
    g_main_context_pop_thread_default (mctx);
}

/* ── live tools/list aggregation (Since 0.21.0) ───────────────────── */

typedef struct {
    GList    *infos;
    GError   *error;
    gboolean  done;
} ToolsListResult;

static void
on_tools_list_done (GObject *source, GAsyncResult *res, gpointer user_data)
{
    ToolsListResult *r = user_data;
    (void) source;
    r->infos = lc_bridge_tool_registry_list_tools_live_finish (
        NULL, res, &r->error);
    r->done = TRUE;
}

static gboolean
tools_list_pred (gpointer data) { return ((ToolsListResult *) data)->done; }

static void
test_tool_registry_lists_live_tools (void)
{
    g_autoptr(GMainContext) mctx = g_main_context_new ();
    g_autoptr(LcChannelManager) mgr  = NULL;
    g_autoptr(LcBridgeToolRegistry) reg = NULL;
    g_autoptr(LcBridgeServer) srv = NULL;
    g_autoptr(LcBridgeClient) cli = NULL;
    g_autoptr(McpServer)      mcp_srv  = NULL;
    g_autoptr(McpTool)        echo_tool = NULL;
    g_autoptr(McpTool)        ping_tool = NULL;
    g_autoptr(GError) error = NULL;
    g_autoptr(GPtrArray) keys = NULL;
    ClientCtx *cctx;
    ServerCtx *sctx;
    g_autofree gchar *url = NULL;
    guint port = 47735;
    ToolsListResult res = { NULL, NULL, FALSE };

    g_main_context_push_thread_default (mctx);

    mgr = lc_channel_manager_new ();
    reg = lc_bridge_tool_registry_new ();
    srv = lc_bridge_server_new (mgr, reg);

    keys = g_ptr_array_new_with_free_func ((GDestroyNotify) lc_api_key_free);
    {
        const gchar * const scopes[] = { "bridge", NULL };
        g_ptr_array_add (keys, lc_api_key_new ("listtest", "supersecret",
                                                (GStrv) scopes, NULL, NULL));
    }
    lc_bridge_server_set_api_keys (srv, keys);
    g_assert_true (lc_bridge_server_start (srv, "127.0.0.1", port, &error));
    g_assert_no_error (error);

    mcp_srv   = mcp_server_new ("list-test", "1.0");
    echo_tool = mcp_tool_new ("echo", "echo back");
    ping_tool = mcp_tool_new ("ping", "respond with pong");
    mcp_server_add_tool (mcp_srv, echo_tool, echo_tool_handler, NULL, NULL);
    mcp_server_add_tool (mcp_srv, ping_tool, echo_tool_handler, NULL, NULL);

    cli  = lc_bridge_client_new (mctx);
    url  = g_strdup_printf ("ws://127.0.0.1:%u/api/v1/bridge", port);
    lc_bridge_client_set_url          (cli, url);
    lc_bridge_client_set_bearer_token (cli, "supersecret");
    lc_bridge_client_add_mcp_endpoint (cli, "ep", "endpoint", mcp_srv);

    cctx = client_ctx_new (mctx);
    sctx = server_ctx_new (mctx);
    g_signal_connect (mgr, "channel-registered",
                       G_CALLBACK (on_channel_registered), sctx);
    lc_bridge_client_connect_async (cli, NULL, on_client_connect_done, cctx);
    g_assert_true (pump_until (mctx, client_connected, cctx, 5000));
    g_assert_true (pump_until (mctx, server_saw_bridge, sctx, 5000));
    /* Wait for control.hello to land so endpoint info is populated.
     * Without this the bridge has zero endpoints and tools/list
     * aggregation returns trivially. */
    g_assert_true (pump_until (mctx, server_has_endpoints, sctx, 5000));

    /* Drive the live tools/list aggregation against the registry. */
    lc_bridge_tool_registry_list_tools_live_async (reg, NULL,
        on_tools_list_done, &res);
    g_assert_true (pump_until (mctx, tools_list_pred, &res, 5000));
    g_assert_no_error (res.error);
    /* Two tools registered on the one bridge/endpoint. */
    g_assert_cmpuint (g_list_length (res.infos), ==, 2);
    {
        gboolean saw_echo = FALSE, saw_ping = FALSE;
        GList *it;
        for (it = res.infos; it != NULL; it = it->next)
        {
            LcBridgeToolInfo *info = it->data;
            const gchar *n = lc_bridge_tool_info_get_tool_name (info);
            if (g_str_equal (n, "echo")) saw_echo = TRUE;
            if (g_str_equal (n, "ping")) saw_ping = TRUE;
            g_assert_cmpstr (lc_bridge_tool_info_get_endpoint_id (info),
                              ==, "ep");
            g_assert_true (g_str_has_prefix (
                lc_bridge_tool_info_get_bridge_id (info), "bridge:"));
        }
        g_assert_true (saw_echo);
        g_assert_true (saw_ping);
    }
    g_list_free_full (res.infos, (GDestroyNotify) lc_bridge_tool_info_free);

    lc_bridge_client_disconnect_async (cli, NULL, NULL, NULL);
    while (g_main_context_pending (mctx))
        g_main_context_iteration (mctx, FALSE);
    lc_bridge_server_stop (srv);
    while (g_main_context_pending (mctx))
        g_main_context_iteration (mctx, FALSE);

    client_ctx_free (cctx);
    server_ctx_free (sctx);
    g_main_context_pop_thread_default (mctx);
}

static void
test_tool_registry_empty_when_no_bridges (void)
{
    g_autoptr(LcBridgeToolRegistry) reg = lc_bridge_tool_registry_new ();
    ToolsListResult res = { NULL, NULL, FALSE };
    g_autoptr(GMainContext) mctx = g_main_context_new ();

    g_main_context_push_thread_default (mctx);
    lc_bridge_tool_registry_list_tools_live_async (reg, NULL,
        on_tools_list_done, &res);
    /* No bridges = immediate completion with empty list. */
    g_assert_true (pump_until (mctx, tools_list_pred, &res, 1000));
    g_assert_no_error (res.error);
    g_assert_null (res.infos);
    g_main_context_pop_thread_default (mctx);
}

/* ── local_user_id propagation (Since 0.21.0) ─────────────────────── */

static void
test_local_user_id_propagates_as_sender (void)
{
    g_autoptr(GMainContext) mctx = g_main_context_new ();
    g_autoptr(LcChannelManager) mgr  = NULL;
    g_autoptr(LcBridgeToolRegistry) reg = NULL;
    g_autoptr(LcBridgeServer) srv = NULL;
    g_autoptr(LcBridgeClient) cli = NULL;
    g_autoptr(LcOutboundMessage) out = NULL;
    g_autoptr(GError) error = NULL;
    g_autoptr(GPtrArray) keys = NULL;
    ClientCtx *cctx;
    ServerCtx *sctx;
    g_autofree gchar *url = NULL;
    guint port = 47745;
    LcInboundMessage *received;

    g_main_context_push_thread_default (mctx);

    mgr = lc_channel_manager_new ();
    reg = lc_bridge_tool_registry_new ();
    srv = lc_bridge_server_new (mgr, reg);

    keys = g_ptr_array_new_with_free_func ((GDestroyNotify) lc_api_key_free);
    {
        const gchar * const scopes[] = { "bridge", NULL };
        g_ptr_array_add (keys, lc_api_key_new ("usertest", "supersecret",
                                                (GStrv) scopes, NULL, NULL));
    }
    lc_bridge_server_set_api_keys (srv, keys);
    g_assert_true (lc_bridge_server_start (srv, "127.0.0.1", port, &error));
    g_assert_no_error (error);

    cli = lc_bridge_client_new (mctx);
    url = g_strdup_printf ("ws://127.0.0.1:%u/api/v1/bridge", port);
    lc_bridge_client_set_url           (cli, url);
    lc_bridge_client_set_bearer_token  (cli, "supersecret");
    /* Pin a stable sender that can be referenced in
     * session.command_allowed_users on the server side. */
    lc_bridge_client_set_local_user_id (cli, "zach");

    cctx = client_ctx_new (mctx);
    sctx = server_ctx_new (mctx);
    g_signal_connect (mgr, "channel-registered",
                       G_CALLBACK (on_channel_registered), sctx);
    lc_bridge_client_connect_async (cli, NULL, on_client_connect_done, cctx);
    g_assert_true (pump_until (mctx, client_connected, cctx, 5000));
    g_assert_true (pump_until (mctx, server_saw_bridge, sctx, 5000));

    /* Send a chat message through the bridge; expect sender_id="zach"
     * on the inbound side (NOT the bridge id). */
    out = lc_outbound_message_new ("bridge", "local", NULL,
                                    "hello", NULL, NULL);
    g_assert_true (lc_bridge_client_send_message (cli, out, &error));
    g_assert_no_error (error);

    g_assert_true (pump_until (mctx, server_got_one_chat, sctx, 5000));
    received = g_queue_peek_head (sctx->inbound_messages);
    g_assert_nonnull (received);
    g_assert_cmpstr (lc_inbound_message_get_sender_id (received), ==, "zach");
    /* And the channel id is still the bridge id — the two are distinct. */
    g_assert_true (g_str_has_prefix (
        lc_inbound_message_get_channel_id (received), "bridge:"));

    lc_bridge_client_disconnect_async (cli, NULL, NULL, NULL);
    while (g_main_context_pending (mctx))
        g_main_context_iteration (mctx, FALSE);
    lc_bridge_server_stop (srv);
    while (g_main_context_pending (mctx))
        g_main_context_iteration (mctx, FALSE);

    client_ctx_free (cctx);
    server_ctx_free (sctx);
    g_main_context_pop_thread_default (mctx);
}

static void
test_no_local_user_id_falls_back_to_bridge_id (void)
{
    g_autoptr(GMainContext) mctx = g_main_context_new ();
    g_autoptr(LcChannelManager) mgr  = NULL;
    g_autoptr(LcBridgeToolRegistry) reg = NULL;
    g_autoptr(LcBridgeServer) srv = NULL;
    g_autoptr(LcBridgeClient) cli = NULL;
    g_autoptr(LcOutboundMessage) out = NULL;
    g_autoptr(GError) error = NULL;
    g_autoptr(GPtrArray) keys = NULL;
    ClientCtx *cctx;
    ServerCtx *sctx;
    g_autofree gchar *url = NULL;
    guint port = 47746;
    LcInboundMessage *received;
    const gchar *sender;

    g_main_context_push_thread_default (mctx);
    mgr = lc_channel_manager_new ();
    reg = lc_bridge_tool_registry_new ();
    srv = lc_bridge_server_new (mgr, reg);
    keys = g_ptr_array_new_with_free_func ((GDestroyNotify) lc_api_key_free);
    {
        const gchar * const scopes[] = { "bridge", NULL };
        g_ptr_array_add (keys, lc_api_key_new ("fallback", "supersecret",
                                                (GStrv) scopes, NULL, NULL));
    }
    lc_bridge_server_set_api_keys (srv, keys);
    g_assert_true (lc_bridge_server_start (srv, "127.0.0.1", port, &error));
    g_assert_no_error (error);

    cli = lc_bridge_client_new (mctx);
    url = g_strdup_printf ("ws://127.0.0.1:%u/api/v1/bridge", port);
    lc_bridge_client_set_url           (cli, url);
    lc_bridge_client_set_bearer_token  (cli, "supersecret");
    /* Deliberately no local_user_id. */

    cctx = client_ctx_new (mctx);
    sctx = server_ctx_new (mctx);
    g_signal_connect (mgr, "channel-registered",
                       G_CALLBACK (on_channel_registered), sctx);
    lc_bridge_client_connect_async (cli, NULL, on_client_connect_done, cctx);
    g_assert_true (pump_until (mctx, client_connected, cctx, 5000));
    g_assert_true (pump_until (mctx, server_saw_bridge, sctx, 5000));

    out = lc_outbound_message_new ("bridge", "local", NULL,
                                    "hello", NULL, NULL);
    g_assert_true (lc_bridge_client_send_message (cli, out, &error));
    g_assert_no_error (error);

    g_assert_true (pump_until (mctx, server_got_one_chat, sctx, 5000));
    received = g_queue_peek_head (sctx->inbound_messages);
    g_assert_nonnull (received);
    /* Falls back to the bridge id when no local_user_id is set. */
    sender = lc_inbound_message_get_sender_id (received);
    g_assert_true (g_str_has_prefix (sender, "bridge:fallback:"));

    lc_bridge_client_disconnect_async (cli, NULL, NULL, NULL);
    while (g_main_context_pending (mctx))
        g_main_context_iteration (mctx, FALSE);
    lc_bridge_server_stop (srv);
    while (g_main_context_pending (mctx))
        g_main_context_iteration (mctx, FALSE);
    client_ctx_free (cctx);
    server_ctx_free (sctx);
    g_main_context_pop_thread_default (mctx);
}

/* ── main ─────────────────────────────────────────────────────────── */

int
main (int argc, char **argv)
{
    g_test_init (&argc, &argv, NULL);
    g_test_add_func ("/lc/bridge/e2e/full-round-trip",     test_full_round_trip);
    g_test_add_func ("/lc/bridge/e2e/auth-failure-drops",
                     test_auth_failure_drops_connection);
    g_test_add_func ("/lc/bridge/e2e/tool-registry/lists-live",
                     test_tool_registry_lists_live_tools);
    g_test_add_func ("/lc/bridge/e2e/tool-registry/empty-no-bridges",
                     test_tool_registry_empty_when_no_bridges);
    g_test_add_func ("/lc/bridge/e2e/local-user-id/propagates",
                     test_local_user_id_propagates_as_sender);
    g_test_add_func ("/lc/bridge/e2e/local-user-id/fallback",
                     test_no_local_user_id_falls_back_to_bridge_id);
    return g_test_run ();
}
