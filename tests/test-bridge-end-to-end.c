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
 *   4. A tool result larger than libsoup's default message limit
 *   5. Clean teardown
 *
 * This is the highest-fidelity check for the bridge subsystem — if it
 * passes, every layer (proto codec, mux transport, channel, server,
 * client) is wired together correctly.
 */

#include "libreclaw.h"

#include <mcp.h>
#include <libsoup/soup.h>

#include <string.h>
#include <sys/socket.h>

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

/* A tools/call of "echo" with @text, under the id "1". */
static JsonNode *
echo_request (const gchar *text)
{
    JsonNode *node = json_from_string (
        "{\"jsonrpc\":\"2.0\",\"id\":\"1\",\"method\":\"tools/call\","
        "\"params\":{\"name\":\"echo\",\"arguments\":{}}}", NULL);

    json_object_set_string_member (
        json_object_get_object_member (
            json_object_get_object_member (json_node_get_object (node),
                                           "params"), "arguments"),
        "text", text);
    return node;
}

/* @cc got the echo of @text, under the id "1"; frees its result. */
static void
assert_echoed (CallCtx     *cc,
               const gchar *text)
{
    JsonObject *response;

    g_assert_no_error (cc->error);
    g_assert_nonnull (cc->result);
    response = json_node_get_object (cc->result);
    g_assert_cmpstr (json_object_get_string_member (response, "id"), ==, "1");
    g_assert_cmpstr (json_object_get_string_member (
        json_array_get_object_element (
            json_object_get_array_member (
                json_object_get_object_member (response, "result"),
                "content"), 0), "text"), ==, text);
    g_clear_pointer (&cc->result, json_node_unref);
}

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

    /* Port 0, read back: a fixed port failed in TIME_WAIT right after a
     * previous run (VENTURE #714). */
    port = 0;
    g_assert_true (lc_bridge_server_start (srv, "127.0.0.1", port, &error));
    g_assert_no_error (error);
    port = lc_bridge_server_get_port (srv);
    g_assert_cmpuint (port, !=, 0);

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

    /* ── two calls whose callers both picked the id "1" at once: each
     * is answered with its own result, under the id it used ── */
    {
        CallCtx one = { NULL, NULL, FALSE };
        CallCtx two = { NULL, NULL, FALSE };
        g_autoptr(JsonNode) r1 = echo_request ("first");
        g_autoptr(JsonNode) r2 = echo_request ("second");

        lc_bridge_call_mcp_async (LC_BRIDGE (sctx->the_channel), "echoer",
                                   r1, NULL, on_call_mcp_done, &one);
        lc_bridge_call_mcp_async (LC_BRIDGE (sctx->the_channel), "echoer",
                                   r2, NULL, on_call_mcp_done, &two);
        g_assert_true (pump_until (mctx, call_done_pred, &one, 5000));
        g_assert_true (pump_until (mctx, call_done_pred, &two, 5000));
        assert_echoed (&one, "first");
        assert_echoed (&two, "second");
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
    guint port = 0;  /* ephemeral, read back after start (#714) */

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
    port = lc_bridge_server_get_port (srv);
    g_assert_cmpuint (port, !=, 0);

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
    guint port = 0;  /* ephemeral, read back after start (#714) */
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
    port = lc_bridge_server_get_port (srv);
    g_assert_cmpuint (port, !=, 0);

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

    /* Two listings at once -- two agents' starts, a page and an API call
     * -- both complete, each with everything. */
    {
        ToolsListResult one = { NULL, NULL, FALSE };
        ToolsListResult two = { NULL, NULL, FALSE };

        lc_bridge_tool_registry_list_tools_live_async (reg, NULL,
            on_tools_list_done, &one);
        lc_bridge_tool_registry_list_tools_live_async (reg, NULL,
            on_tools_list_done, &two);
        g_assert_true (pump_until (mctx, tools_list_pred, &one, 5000));
        g_assert_true (pump_until (mctx, tools_list_pred, &two, 5000));
        g_assert_cmpuint (g_list_length (one.infos), ==, 2);
        g_assert_cmpuint (g_list_length (two.infos), ==, 2);
        g_list_free_full (one.infos,
                          (GDestroyNotify) lc_bridge_tool_info_free);
        g_list_free_full (two.infos,
                          (GDestroyNotify) lc_bridge_tool_info_free);
    }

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
    guint port = 0;  /* ephemeral, read back after start (#714) */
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
    port = lc_bridge_server_get_port (srv);
    g_assert_cmpuint (port, !=, 0);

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
    guint port = 0;  /* ephemeral, read back after start (#714) */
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
    port = lc_bridge_server_get_port (srv);
    g_assert_cmpuint (port, !=, 0);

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

/* ── MCP handshake: once per endpoint per connection ──────────────── */

/*
 * mcp-glib v1.0.1 refuses every request but initialize/ping until the
 * peer has initialized, so the bridge channel initializes each endpoint
 * on first use and caches that for the connection.  Pinned here:
 *
 *   - two calls issued back to back, before any handshake, both succeed
 *     and cause exactly one `initialize` (the second queues behind the
 *     first rather than racing it);
 *   - a later call on the same connection causes none;
 *   - after a reconnect of the SAME LcBridgeClient -- whose McpServer
 *     the previous connection left initialized -- calls work again,
 *     which needs the client to reset its servers and the new channel
 *     to initialize once more.
 */

static void
on_client_initialized (McpServer *server, gpointer user_data)
{
    guint *count = user_data;
    (void) server;
    (*count)++;
}

static JsonNode *
build_echo_call (const gchar *id, const gchar *text)
{
    g_autoptr(JsonBuilder) b = json_builder_new ();

    json_builder_begin_object (b);
    json_builder_set_member_name (b, "jsonrpc");
    json_builder_add_string_value (b, "2.0");
    json_builder_set_member_name (b, "id");
    json_builder_add_string_value (b, id);
    json_builder_set_member_name (b, "method");
    json_builder_add_string_value (b, "tools/call");
    json_builder_set_member_name (b, "params");
    json_builder_begin_object (b);
    json_builder_set_member_name (b, "name");
    json_builder_add_string_value (b, "echo");
    json_builder_set_member_name (b, "arguments");
    json_builder_begin_object (b);
    json_builder_set_member_name (b, "text");
    json_builder_add_string_value (b, text);
    json_builder_end_object (b);
    json_builder_end_object (b);
    json_builder_end_object (b);
    return json_builder_get_root (b);
}

/* The echoed text of a finished call, asserting it is a result. */
static const gchar *
echo_text_of (CallCtx *cc)
{
    JsonObject *resp;
    JsonObject *result_obj;
    JsonArray  *content;

    g_assert_no_error (cc->error);
    g_assert_nonnull (cc->result);
    resp = json_node_get_object (cc->result);
    g_assert_true (json_object_has_member (resp, "result"));
    result_obj = json_object_get_object_member (resp, "result");
    content = json_object_get_array_member (result_obj, "content");
    g_assert_cmpuint (json_array_get_length (content), >=, 1);
    return json_object_get_string_member (
        json_array_get_object_element (content, 0), "text");
}

static gboolean
both_calls_done (gpointer data)
{
    CallCtx *cc = data;
    return cc[0].done && cc[1].done;
}

static gboolean
client_disconnected (gpointer data)
{
    return !lc_bridge_client_is_connected (LC_BRIDGE_CLIENT (data));
}

static void
test_handshake_once_per_connection (void)
{
    g_autoptr(GMainContext) mctx = g_main_context_new ();
    g_autoptr(LcChannelManager) mgr = NULL;
    g_autoptr(LcBridgeToolRegistry) reg = NULL;
    g_autoptr(LcBridgeServer) srv = NULL;
    g_autoptr(LcBridgeClient) cli = NULL;
    g_autoptr(McpServer) mcp_srv = NULL;
    g_autoptr(McpTool) echo = NULL;
    g_autoptr(GError) error = NULL;
    g_autoptr(GPtrArray) keys = NULL;
    g_autofree gchar *url = NULL;
    ServerCtx *sctx;
    ClientCtx *cctx;
    guint port = 0;  /* ephemeral, read back after start (#714) */
    guint inits = 0;

    g_main_context_push_thread_default (mctx);

    mgr = lc_channel_manager_new ();
    reg = lc_bridge_tool_registry_new ();
    srv = lc_bridge_server_new (mgr, reg);
    keys = g_ptr_array_new_with_free_func ((GDestroyNotify) lc_api_key_free);
    {
        const gchar * const scopes[] = { "bridge", NULL };
        g_ptr_array_add (keys, lc_api_key_new ("hs", "hssecret",
                                                (GStrv) scopes, NULL, NULL));
    }
    lc_bridge_server_set_api_keys (srv, keys);
    g_assert_true (lc_bridge_server_start (srv, "127.0.0.1", port, &error));
    g_assert_no_error (error);
    port = lc_bridge_server_get_port (srv);
    g_assert_cmpuint (port, !=, 0);

    sctx = server_ctx_new (mctx);
    g_signal_connect (mgr, "channel-registered",
                       G_CALLBACK (on_channel_registered), sctx);

    mcp_srv = mcp_server_new ("hs-edge", "1.0.0");
    echo    = mcp_tool_new ("echo", "echo the text arg");
    mcp_server_add_tool (mcp_srv, echo, echo_tool_handler, NULL, NULL);
    g_signal_connect (mcp_srv, "client-initialized",
                       G_CALLBACK (on_client_initialized), &inits);

    cli = lc_bridge_client_new (mctx);
    url = g_strdup_printf ("ws://127.0.0.1:%u/api/v1/bridge", port);
    lc_bridge_client_set_url          (cli, url);
    lc_bridge_client_set_bearer_token (cli, "hssecret");
    lc_bridge_client_add_mcp_endpoint (cli, "echoer", NULL, mcp_srv);

    cctx = client_ctx_new (mctx);
    lc_bridge_client_connect_async (cli, NULL, on_client_connect_done, cctx);
    g_assert_true (pump_until (mctx, client_connected, cctx, 5000));
    g_assert_true (pump_until (mctx, server_has_endpoints, sctx, 5000));

    /* Two calls before any handshake: one initialize, both answered. */
    {
        CallCtx cc[2] = { { NULL, NULL, FALSE }, { NULL, NULL, FALSE } };
        g_autoptr(JsonNode) r1 = build_echo_call ("a", "first");
        g_autoptr(JsonNode) r2 = build_echo_call ("b", "second");

        lc_bridge_call_mcp_async (LC_BRIDGE (sctx->the_channel), "echoer",
                                   r1, NULL, on_call_mcp_done, &cc[0]);
        lc_bridge_call_mcp_async (LC_BRIDGE (sctx->the_channel), "echoer",
                                   r2, NULL, on_call_mcp_done, &cc[1]);
        g_assert_true (pump_until (mctx, both_calls_done, cc, 5000));
        g_assert_cmpstr (echo_text_of (&cc[0]), ==, "first");
        g_assert_cmpstr (echo_text_of (&cc[1]), ==, "second");
        json_node_unref (cc[0].result);
        json_node_unref (cc[1].result);
    }
    g_assert_cmpuint (inits, ==, 1);

    /* Same connection: the handshake is cached. */
    {
        CallCtx cc = { NULL, NULL, FALSE };
        g_autoptr(JsonNode) r = build_echo_call ("c", "third");

        lc_bridge_call_mcp_async (LC_BRIDGE (sctx->the_channel), "echoer",
                                   r, NULL, on_call_mcp_done, &cc);
        g_assert_true (pump_until (mctx, call_done_pred, &cc, 5000));
        g_assert_cmpstr (echo_text_of (&cc), ==, "third");
        json_node_unref (cc.result);
    }
    g_assert_cmpuint (inits, ==, 1);

    /* Reconnect the same client: a new channel, a fresh handshake. */
    lc_bridge_client_disconnect_async (cli, NULL, NULL, NULL);
    g_assert_true (pump_until (mctx, client_disconnected, cli, 5000));

    sctx->bridge_seen = FALSE;
    sctx->the_channel = NULL;
    cctx->connected   = FALSE;
    lc_bridge_client_connect_async (cli, NULL, on_client_connect_done, cctx);
    g_assert_true (pump_until (mctx, client_connected, cctx, 5000));
    g_assert_no_error (cctx->error);
    g_assert_true (pump_until (mctx, server_has_endpoints, sctx, 5000));

    {
        CallCtx cc = { NULL, NULL, FALSE };
        g_autoptr(JsonNode) r = build_echo_call ("d", "after-reconnect");

        lc_bridge_call_mcp_async (LC_BRIDGE (sctx->the_channel), "echoer",
                                   r, NULL, on_call_mcp_done, &cc);
        g_assert_true (pump_until (mctx, call_done_pred, &cc, 5000));
        g_assert_cmpstr (echo_text_of (&cc), ==, "after-reconnect");
        json_node_unref (cc.result);
    }
    g_assert_cmpuint (inits, ==, 2);

    lc_bridge_client_disconnect_async (cli, NULL, NULL, NULL);
    pump_until (mctx, client_disconnected, cli, 1000);
    lc_bridge_server_stop (srv);
    while (g_main_context_pending (mctx))
        g_main_context_iteration (mctx, FALSE);

    server_ctx_free (sctx);
    client_ctx_free (cctx);
    g_main_context_pop_thread_default (mctx);
}

/* ── an endpoint is removed, a frame is malformed (VENTURE #1002) ──── */

typedef struct
{
    GMainContext         *mctx;
    LcChannelManager     *mgr;
    LcBridgeToolRegistry *reg;
    LcBridgeServer       *srv;
    ServerCtx            *sctx;
    guint                 port;
} Listener;

static void
listener_open (Listener *l)
{
    const gchar * const scopes[] = { "bridge", NULL };
    g_autoptr(GPtrArray) keys =
        g_ptr_array_new_with_free_func ((GDestroyNotify) lc_api_key_free);
    g_autoptr(GError) error = NULL;

    l->mctx = g_main_context_new ();
    g_main_context_push_thread_default (l->mctx);
    l->mgr = lc_channel_manager_new ();
    l->reg = lc_bridge_tool_registry_new ();
    l->srv = lc_bridge_server_new (l->mgr, l->reg);
    g_ptr_array_add (keys, lc_api_key_new ("rm", "rmsecret", (GStrv) scopes,
                                            NULL, NULL));
    lc_bridge_server_set_api_keys (l->srv, keys);
    g_assert_true (lc_bridge_server_start (l->srv, "127.0.0.1", 0, &error));
    g_assert_no_error (error);
    l->port = lc_bridge_server_get_port (l->srv);
    l->sctx = server_ctx_new (l->mctx);
    g_signal_connect (l->mgr, "channel-registered",
                       G_CALLBACK (on_channel_registered), l->sctx);
}

static void
listener_close (Listener *l)
{
    lc_bridge_server_stop (l->srv);
    while (g_main_context_pending (l->mctx))
        g_main_context_iteration (l->mctx, FALSE);
    server_ctx_free (l->sctx);
    g_object_unref (l->srv);
    lc_bridge_tool_registry_unref (l->reg);
    g_object_unref (l->mgr);
    g_main_context_pop_thread_default (l->mctx);
    g_main_context_unref (l->mctx);
}

static McpServer *
echo_server_new (const gchar *name)
{
    McpServer *server = mcp_server_new (name, "1.0.0");
    g_autoptr(McpTool) echo = mcp_tool_new ("echo", "echo the text arg");

    mcp_server_add_tool (server, echo, echo_tool_handler, NULL, NULL);
    return server;
}

static void
test_removed_endpoint (void)
{
    Listener l = { 0 };
    g_autoptr(LcBridgeClient) cli = NULL;
    g_autoptr(McpServer) kept = echo_server_new ("kept");
    g_autoptr(McpServer) removed = echo_server_new ("removed");
    g_autoptr(McpTool) late = mcp_tool_new ("late", "added afterwards");
    g_autoptr(JsonNode) request = echo_request ("x");
    g_autofree gchar *url = NULL;
    ClientCtx *cctx;
    CallCtx call = { NULL, NULL, FALSE };
    ToolsListResult res = { NULL, NULL, FALSE };

    listener_open (&l);
    cli = lc_bridge_client_new (l.mctx);
    url = g_strdup_printf ("ws://127.0.0.1:%u/api/v1/bridge", l.port);
    lc_bridge_client_set_url (cli, url);
    lc_bridge_client_set_bearer_token (cli, "rmsecret");
    lc_bridge_client_add_mcp_endpoint (cli, "kept", NULL, kept);
    lc_bridge_client_add_mcp_endpoint (cli, "removed", NULL, removed);
    cctx = client_ctx_new (l.mctx);
    lc_bridge_client_connect_async (cli, NULL, on_client_connect_done, cctx);
    g_assert_true (pump_until (l.mctx, client_connected, cctx, 5000));
    g_assert_true (pump_until (l.mctx, server_has_endpoints, l.sctx, 5000));

    /* Both answer, so both are initialized and would notify. */
    lc_bridge_tool_registry_list_tools_live_async (l.reg, NULL,
                                                   on_tools_list_done, &res);
    g_assert_true (pump_until (l.mctx, tools_list_pred, &res, 5000));
    g_assert_cmpuint (g_list_length (res.infos), ==, 2);
    g_list_free_full (res.infos, (GDestroyNotify) lc_bridge_tool_info_free);

    /* A call is on its way when the endpoint goes: it is answered. */
    lc_bridge_call_mcp_async (LC_BRIDGE (l.sctx->the_channel), "removed",
                               request, NULL, on_call_mcp_done, &call);
    lc_bridge_client_remove_mcp_endpoint (cli, "removed");
    g_assert_true (pump_until (l.mctx, call_done_pred, &call, 5000));
    g_assert_error (call.error, LC_BRIDGE_ERROR, LC_BRIDGE_ERROR_TRANSPORT);
    g_clear_error (&call.error);

    /* The caller still holds the server, which has news to send. */
    mcp_server_add_tool (removed, late, echo_tool_handler, NULL, NULL);
    mcp_server_notify_tools_changed (removed);
    while (g_main_context_pending (l.mctx))
        g_main_context_iteration (l.mctx, FALSE);

    /* A listing asks the endpoint that is left and completes. */
    memset (&res, 0, sizeof (res));
    lc_bridge_tool_registry_list_tools_live_async (l.reg, NULL,
                                                   on_tools_list_done, &res);
    g_assert_true (pump_until (l.mctx, tools_list_pred, &res, 5000));
    g_assert_cmpuint (g_list_length (res.infos), ==, 1);
    g_assert_cmpstr (lc_bridge_tool_info_get_endpoint_id (res.infos->data),
                     ==, "kept");
    g_list_free_full (res.infos, (GDestroyNotify) lc_bridge_tool_info_free);

    /* The same server may be offered again. */
    lc_bridge_client_add_mcp_endpoint (cli, "again", NULL, removed);
    {
        gint64 deadline = g_get_monotonic_time () + 5 * G_USEC_PER_SEC;
        guint n = 0;

        while (n != 2 && g_get_monotonic_time () < deadline)
        {
            GList *eps;

            g_main_context_iteration (l.mctx, FALSE);
            eps = lc_bridge_list_mcp_endpoints (
                LC_BRIDGE (l.sctx->the_channel));
            n = g_list_length (eps);
            g_list_free_full (eps,
                (GDestroyNotify) lc_bridge_mcp_endpoint_info_free);
        }
        g_assert_cmpuint (n, ==, 2);
    }
    memset (&call, 0, sizeof (call));
    lc_bridge_call_mcp_async (LC_BRIDGE (l.sctx->the_channel), "again",
                               request, NULL, on_call_mcp_done, &call);
    g_assert_true (pump_until (l.mctx, call_done_pred, &call, 5000));
    assert_echoed (&call, "x");

    /* The client goes first; its servers are still ours. */
    g_clear_object (&cli);
    {
        g_autoptr(McpTool) last = mcp_tool_new ("last", "after the client");

        mcp_server_add_tool (kept, last, echo_tool_handler, NULL, NULL);
        mcp_server_notify_tools_changed (kept);
    }
    client_ctx_free (cctx);
    listener_close (&l);
}

static void
on_raw_message (SoupWebsocketConnection *conn,
                gint                     type,
                GBytes                  *message,
                gpointer                 user_data)
{
    gchar **out = user_data;

    (void) conn;
    (void) type;
    if (*out == NULL)
        *out = g_strndup (g_bytes_get_data (message, NULL),
                          g_bytes_get_size (message));
}

static void
on_raw_connected (GObject *source, GAsyncResult *res, gpointer user_data)
{
    SoupWebsocketConnection **out = user_data;

    *out = soup_session_websocket_connect_finish (SOUP_SESSION (source),
                                                  res, NULL);
}

static gboolean
pointer_set (gpointer data) { return *(gpointer *) data != NULL; }

/* A frame that is not one of ours is answered with one control.error whose
 * payload is {code, message}; it used to hold a whole second envelope,
 * and each one leaked. */
static void
test_malformed_frame_answer (void)
{
    Listener l = { 0 };
    g_autoptr(SoupSession) session = NULL;
    g_autoptr(SoupMessage) msg = NULL;
    g_autoptr(SoupWebsocketConnection) conn = NULL;
    g_autoptr(JsonNode) reply = NULL;
    g_autofree gchar *url = NULL;
    g_autofree gchar *text = NULL;
    JsonObject *payload;

    listener_open (&l);
    session = soup_session_new ();
    url = g_strdup_printf ("ws://127.0.0.1:%u/api/v1/bridge", l.port);
    msg = soup_message_new ("GET", url);
    soup_message_headers_replace (soup_message_get_request_headers (msg),
                                  "Authorization", "Bearer rmsecret");
    soup_session_websocket_connect_async (session, msg, NULL, NULL,
                                          G_PRIORITY_DEFAULT, NULL,
                                          on_raw_connected, &conn);
    g_assert_true (pump_until (l.mctx, pointer_set, &conn, 5000));
    g_signal_connect (conn, "message", G_CALLBACK (on_raw_message), &text);
    soup_websocket_connection_send_text (conn, "{\"v\":1}");
    g_assert_true (pump_until (l.mctx, pointer_set, &text, 5000));

    reply = json_from_string (text, NULL);
    g_assert_cmpstr (json_object_get_string_member (
        json_node_get_object (reply), "kind"), ==, "control.error");
    payload = json_object_get_object_member (json_node_get_object (reply),
                                             "payload");
    g_assert_false (json_object_has_member (payload, "kind"));
    g_assert_cmpint (json_object_get_int_member (payload, "code"), ==,
                     LC_BRIDGE_ERROR_MALFORMED);
    g_assert_cmpstr (json_object_get_string_member (payload, "message"), ==,
                     "missing or non-string \"kind\"");

    soup_websocket_connection_close (conn, SOUP_WEBSOCKET_CLOSE_NORMAL, NULL);
    listener_close (&l);
}

/* ── a result past libsoup's 128 KiB default (VENTURE #1001) ─────── */

#define LARGE_RESULT_BYTES (300 * 1024)

typedef struct
{
    gboolean  arrived;
    GError   *error;
} LargeProbe;

static void
on_probe_message (SoupWebsocketConnection *conn,
                  gint                     type,
                  GBytes                  *message,
                  gpointer                 user_data)
{
    LargeProbe *probe = user_data;

    (void) conn;
    (void) type;
    probe->arrived = g_bytes_get_size (message) == LARGE_RESULT_BYTES;
}

static void
on_probe_error (SoupWebsocketConnection *conn,
                GError                  *error,
                gpointer                 user_data)
{
    LargeProbe *probe = user_data;

    (void) conn;
    if (probe->error == NULL)
        probe->error = g_error_copy (error);
}

static gboolean
probe_done (gpointer data)
{
    LargeProbe *probe = data;

    return probe->arrived || probe->error != NULL;
}

/* One end of a WebSocket on @fd, taking messages as large as a bridge's. */
static SoupWebsocketConnection *
probe_end_new (int                         fd,
               SoupWebsocketConnectionType type)
{
    g_autoptr(GError) error = NULL;
    g_autoptr(GSocket) socket = g_socket_new_from_fd (fd, &error);
    g_autoptr(GSocketConnection) stream = NULL;
    g_autoptr(GUri) uri = NULL;
    SoupWebsocketConnection *conn;

    g_assert_no_error (error);
    stream = g_socket_connection_factory_create_connection (socket);
    uri = g_uri_parse ("ws://127.0.0.1/", SOUP_HTTP_URI_FLAGS, &error);
    g_assert_no_error (error);
    conn = soup_websocket_connection_new (G_IO_STREAM (stream), uri, type,
                                          NULL, NULL, NULL);
    soup_websocket_connection_set_max_incoming_payload_size (
        conn, LC_BRIDGE_MAX_MESSAGE_BYTES);
    return conn;
}

/*
 * Whether this libsoup closes a server's WebSocket on a large message
 * and leaves a program no way to ask otherwise.
 *
 * libsoup 3.8 limits a whole message to 128 KiB on a server's connection
 * and has the property "max-total-message-size" to raise it, which the
 * bridge does.  Fedora 44's 3.6.6 has the limit, as part of its patch for
 * CVE-2026-15709, with the number compiled in and no property.  A version
 * number does not tell its packages apart, so a connection is asked: two
 * ends on a socketpair, none of them the bridge's.
 *
 * With the property there, the answer is always no: the bridge has to
 * have raised it.
 */
static gboolean
libsoup_limit_is_fixed (GMainContext *mctx)
{
    g_autoptr(SoupWebsocketConnection) server = NULL;
    g_autoptr(SoupWebsocketConnection) client = NULL;
    g_autofree gchar *text = g_strnfill (LARGE_RESULT_BYTES, 'x');
    LargeProbe probe = { FALSE, NULL };
    gboolean fixed;
    int fds[2];

    g_assert_cmpint (socketpair (AF_UNIX, SOCK_STREAM, 0, fds), ==, 0);
    server = probe_end_new (fds[0], SOUP_WEBSOCKET_CONNECTION_SERVER);
    client = probe_end_new (fds[1], SOUP_WEBSOCKET_CONNECTION_CLIENT);
    if (g_object_class_find_property (G_OBJECT_GET_CLASS (server),
                                      "max-total-message-size") != NULL)
        return FALSE;

    g_signal_connect (server, "message", G_CALLBACK (on_probe_message),
                      &probe);
    g_signal_connect (server, "error", G_CALLBACK (on_probe_error), &probe);
    soup_websocket_connection_send_text (client, text);
    g_assert_true (pump_until (mctx, probe_done, &probe, 5000));
    fixed = g_error_matches (probe.error, SOUP_WEBSOCKET_ERROR,
                             SOUP_WEBSOCKET_CLOSE_TOO_BIG);
    g_clear_error (&probe.error);
    g_signal_handlers_disconnect_by_data (server, &probe);
    return fixed;
}

/* @cli, offering @server as "echoer", connected to @l. */
static void
connect_large (Listener       *l,
               LcBridgeClient *cli,
               ClientCtx      *cctx,
               McpServer      *server)
{
    g_autofree gchar *url = g_strdup_printf (
        "ws://127.0.0.1:%u/api/v1/bridge", l->port);

    lc_bridge_client_set_url (cli, url);
    lc_bridge_client_set_bearer_token (cli, "rmsecret");
    lc_bridge_client_add_mcp_endpoint (cli, "echoer", NULL, server);
    lc_bridge_client_connect_async (cli, NULL, on_client_connect_done, cctx);
    g_assert_true (pump_until (l->mctx, client_connected, cctx, 5000));
    g_assert_true (pump_until (l->mctx, server_has_endpoints, l->sctx,
                               5000));
}

/* A result of 300 KiB arrives, and the bridge is still there. */
static void
test_large_result (void)
{
    Listener l = { 0 };
    g_autoptr(LcBridgeClient) cli = NULL;
    g_autoptr(McpServer) server = echo_server_new ("large");
    g_autofree gchar *text = g_strnfill (LARGE_RESULT_BYTES, 'x');
    g_autoptr(JsonNode) request = echo_request (text);
    ClientCtx *cctx;
    CallCtx big = { NULL, NULL, FALSE };

    listener_open (&l);
    if (libsoup_limit_is_fixed (l.mctx))
    {
        g_autofree gchar *why = g_strdup_printf (
            "this libsoup (%u.%u.%u) closes a server's WebSocket on a "
            "message over 128 KiB and has no setting for it, as Fedora "
            "44's libsoup3-3.6.6-11 does (CVE-2026-15709): a larger tool "
            "result drops the bridge here", soup_get_major_version (),
            soup_get_minor_version (), soup_get_micro_version ());

        g_test_skip (why);
        listener_close (&l);
        return;
    }

    cli = lc_bridge_client_new (l.mctx);
    cctx = client_ctx_new (l.mctx);
    connect_large (&l, cli, cctx, server);

    lc_bridge_call_mcp_async (LC_BRIDGE (l.sctx->the_channel), "echoer",
                               request, NULL, on_call_mcp_done, &big);
    g_assert_true (pump_until (l.mctx, call_done_pred, &big, 5000));
    assert_echoed (&big, text);
    g_assert_true (lc_bridge_client_is_connected (cli));

    lc_bridge_client_disconnect_async (cli, NULL, NULL, NULL);
    pump_until (l.mctx, client_disconnected, cli, 1000);
    client_ctx_free (cctx);
    listener_close (&l);
}

/* Answers with as many bytes as @user_data points at. */
static McpToolResult *
bulk_tool_handler (McpServer    *server,
                   const gchar  *name,
                   JsonObject   *arguments,
                   gpointer      user_data)
{
    McpToolResult *result = mcp_tool_result_new (FALSE);
    g_autofree gchar *text = g_strnfill (*(gsize *) user_data, 'x');

    (void) server;
    (void) name;
    (void) arguments;
    mcp_tool_result_add_text (result, text);
    return result;
}

/* Collects warnings. */
static void
on_bridge_warning (const gchar    *domain,
                   GLogLevelFlags  level,
                   const gchar    *message,
                   gpointer        user_data)
{
    (void) domain;
    (void) level;
    g_string_append_printf (user_data, "%s\n", message);
}

/*
 * A result past the limit there is closes the bridge, and then the call's
 * error and the log say that a message was too large, and which limit it
 * met (VENTURE #1100).  That is libsoup's 128 KiB where it cannot
 * be raised, else our own 32 MiB.
 */
static void
test_too_large_result (void)
{
    Listener l = { 0 };
    g_autoptr(LcBridgeClient) cli = NULL;
    g_autoptr(McpServer) server = mcp_server_new ("bulk", "1.0.0");
    g_autoptr(McpTool) tool = mcp_tool_new ("echo", "answers in bulk");
    g_autoptr(JsonNode) request = echo_request ("x");
    g_autoptr(GString) warnings = g_string_new (NULL);
    ClientCtx *cctx;
    CallCtx call = { NULL, NULL, FALSE };
    const gchar *limit;
    GLogLevelFlags old_fatal;
    gsize bytes;
    guint handler;

    listener_open (&l);
    if (libsoup_limit_is_fixed (l.mctx))
    {
        bytes = LARGE_RESULT_BYTES;
        limit = "a message was larger than the 128 KiB that this libsoup";
    }
    else
    {
        bytes = LC_BRIDGE_MAX_MESSAGE_BYTES + 1;
        limit = "a message was larger than the bridge's limit of 32 MiB";
    }
    mcp_server_add_tool (server, tool, bulk_tool_handler, &bytes, NULL);
    cli = lc_bridge_client_new (l.mctx);
    cctx = client_ctx_new (l.mctx);
    connect_large (&l, cli, cctx, server);

    old_fatal = g_log_set_always_fatal (G_LOG_FATAL_MASK
                                        | G_LOG_LEVEL_CRITICAL);
    handler = g_log_set_handler ("LibreClaw", G_LOG_LEVEL_WARNING,
                                 on_bridge_warning, warnings);
    lc_bridge_call_mcp_async (LC_BRIDGE (l.sctx->the_channel), "echoer",
                               request, NULL, on_call_mcp_done, &call);
    g_assert_true (pump_until (l.mctx, call_done_pred, &call, 20000));
    g_assert_true (pump_until (l.mctx, client_disconnected, cli, 5000));
    g_log_remove_handler ("LibreClaw", handler);
    g_log_set_always_fatal (old_fatal);

    g_assert_error (call.error, LC_BRIDGE_ERROR, LC_BRIDGE_ERROR_TRANSPORT);
    g_assert_nonnull (strstr (call.error->message, limit));
    g_assert_nonnull (strstr (warnings->str, limit));
    g_clear_error (&call.error);
    client_ctx_free (cctx);
    listener_close (&l);
}

int
main (int argc, char **argv)
{
    g_test_init (&argc, &argv, NULL);
    g_test_add_func ("/lc/bridge/e2e/full-round-trip",     test_full_round_trip);
    g_test_add_func ("/lc/bridge/e2e/handshake/once-per-connection",
                     test_handshake_once_per_connection);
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
    g_test_add_func ("/lc/bridge/e2e/endpoint/removed",
                     test_removed_endpoint);
    g_test_add_func ("/lc/bridge/e2e/malformed-frame",
                     test_malformed_frame_answer);
    g_test_add_func ("/lc/bridge/e2e/large-result",
                     test_large_result);
    g_test_add_func ("/lc/bridge/e2e/too-large-result",
                     test_too_large_result);
    return g_test_run ();
}
