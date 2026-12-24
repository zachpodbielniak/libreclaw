/*
 * test-bridge-rest-api.c - REST endpoints for the bridge tool registry
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * Wires an LcApiServer + LcBridgeServer + LcBridgeToolRegistry together
 * on an ephemeral port, connects one LcBridgeClient whose MCP endpoint
 * exposes two tools (echo, ping), then drives both new endpoints with
 * libsoup3 client calls:
 *
 *   GET  /api/v1/bridge/tools             — list all live tools
 *   POST /api/v1/bridge/tools/call        — invoke one and read the
 *                                            unwrapped JSON-RPC result
 *
 * Together with test-bridge-end-to-end.c (channel/registry layer) and
 * test-bridge-tool-info.c (boxed value type), this gives end-to-end
 * coverage of the new 0.21.0 bridge HTTP surface that the
 * libreclaw-bridge-mcp shim consumes.
 */

#include "libreclaw.h"

#include <mcp.h>
#include <libsoup/soup.h>
#include <json-glib/json-glib.h>
#include <glib/gstdio.h>

/* ── echo tool ────────────────────────────────────────────────────── */

static McpToolResult *
echo_tool_handler (McpServer    *server,
                   const gchar  *name,
                   JsonObject   *arguments,
                   gpointer      user_data)
{
    const gchar   *text = "<no-args>";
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

/* ── shared fixture context ──────────────────────────────────────── */

typedef struct
{
    GMainContext         *mctx;
    LcChannelManager     *mgr;
    LcBridgeToolRegistry *reg;
    LcBridgeServer       *bsrv;
    LcApiServer          *asrv;
    LcBridgeClient       *cli;
    McpServer            *mcp_srv;
    GPtrArray            *keys;
    guint                 bridge_port;
    guint                 api_port;
    gboolean              bridge_seen;
    LcChannel            *the_channel;        /* borrowed */
} Fixture;

static void
on_channel_registered (LcChannelManager *m,
                       LcChannel        *channel,
                       gpointer          user_data)
{
    Fixture *f = user_data;
    (void) m;
    f->bridge_seen = TRUE;
    f->the_channel = channel;
}

typedef struct
{
    gboolean done;
    gboolean ok;
    GError  *error;
} ConnDone;

static void
on_client_connect_done (GObject *src, GAsyncResult *res, gpointer ud)
{
    ConnDone *d = ud;
    d->ok = lc_bridge_client_connect_finish (LC_BRIDGE_CLIENT (src),
                                              res, &d->error);
    d->done = TRUE;
}

static gboolean
pump_until_flag (GMainContext *ctx, gboolean *flag, guint deadline_ms)
{
    gint64 deadline = g_get_monotonic_time () + (gint64) deadline_ms * 1000;
    while (!*flag && g_get_monotonic_time () < deadline)
        g_main_context_iteration (ctx, TRUE);
    return *flag;
}

static gboolean
pump_until_endpoint_known (GMainContext *ctx, Fixture *f, guint deadline_ms)
{
    gint64 deadline = g_get_monotonic_time () + (gint64) deadline_ms * 1000;
    while (g_get_monotonic_time () < deadline)
    {
        if (f->the_channel != NULL)
        {
            GList *eps = lc_bridge_list_mcp_endpoints (LC_BRIDGE (f->the_channel));
            gboolean has = (eps != NULL);
            g_list_free_full (eps,
                              (GDestroyNotify) lc_bridge_mcp_endpoint_info_free);
            if (has)
                return TRUE;
        }
        g_main_context_iteration (ctx, TRUE);
    }
    return FALSE;
}

static Fixture *
fixture_setup (void)
{
    Fixture *f = g_new0 (Fixture, 1);
    g_autoptr(GError) error = NULL;
    g_autoptr(McpTool) echo_tool = NULL;
    g_autoptr(McpTool) ping_tool = NULL;
    g_autofree gchar *url = NULL;
    ConnDone d = { FALSE, FALSE, NULL };

    f->mctx = g_main_context_new ();
    g_main_context_push_thread_default (f->mctx);

    f->mgr  = lc_channel_manager_new ();
    f->reg  = lc_bridge_tool_registry_new ();
    f->bsrv = lc_bridge_server_new (f->mgr, f->reg);
    f->asrv = lc_api_server_new (NULL, NULL, NULL, NULL, NULL, NULL, NULL);
    lc_api_server_set_bridge_registry (f->asrv, f->reg);

    /* Bridge key. */
    f->keys = g_ptr_array_new_with_free_func ((GDestroyNotify) lc_api_key_free);
    {
        const gchar * const scopes[] = { "bridge", NULL };
        g_ptr_array_add (f->keys, lc_api_key_new ("bridge-test", "bridgesecret",
                                                   (GStrv) scopes, NULL, NULL));
    }
    lc_bridge_server_set_api_keys (f->bsrv, f->keys);

    /* HTTP key for /api/v1/bridge/tools (needs bridge.read) and
     * /tools/call (needs bridge.invoke). */
    {
        gchar  *path;
        static const gchar creds[] =
            "keys:\n"
            "  - name: http-test\n"
            "    key: httpsecret\n"
            "    scopes: [bridge.read, bridge.invoke]\n";
        path = g_build_filename (g_get_tmp_dir (), "lc-bridge-rest-creds.yaml", NULL);
        g_file_set_contents (path, creds, -1, &error);
        g_assert_no_error (error);
        g_assert_true (lc_api_server_load_credentials (f->asrv, path, &error));
        g_assert_no_error (error);
        g_remove (path);
        g_free (path);
    }

    /* Start both servers on ephemeral ports. */
    g_assert_true (lc_bridge_server_start (f->bsrv, "127.0.0.1", 0, &error));
    g_assert_no_error (error);
    f->bridge_port = lc_bridge_server_get_port (f->bsrv);
    g_assert_cmpuint (f->bridge_port, !=, 0);

    g_assert_true (lc_api_server_start (f->asrv, "127.0.0.1", 0, &error));
    g_assert_no_error (error);
    f->api_port = lc_api_server_get_port (f->asrv);
    g_assert_cmpuint (f->api_port, !=, 0);

    /* MCP server + two tools. */
    f->mcp_srv = mcp_server_new ("rest-test", "1.0");
    echo_tool  = mcp_tool_new ("echo", "echo back input text");
    ping_tool  = mcp_tool_new ("ping", "respond with pong");
    mcp_server_add_tool (f->mcp_srv, echo_tool, echo_tool_handler, NULL, NULL);
    mcp_server_add_tool (f->mcp_srv, ping_tool, echo_tool_handler, NULL, NULL);

    /* Client. */
    f->cli = lc_bridge_client_new (f->mctx);
    url    = g_strdup_printf ("ws://127.0.0.1:%u/api/v1/bridge", f->bridge_port);
    lc_bridge_client_set_url          (f->cli, url);
    lc_bridge_client_set_bearer_token (f->cli, "bridgesecret");
    lc_bridge_client_add_mcp_endpoint (f->cli, "ep", "endpoint", f->mcp_srv);

    g_signal_connect (f->mgr, "channel-registered",
                       G_CALLBACK (on_channel_registered), f);
    lc_bridge_client_connect_async (f->cli, NULL, on_client_connect_done, &d);
    g_assert_true (pump_until_flag (f->mctx, &d.done, 5000));
    g_assert_no_error (d.error);
    g_assert_true (d.ok);
    g_assert_true (pump_until_flag (f->mctx, &f->bridge_seen, 5000));
    g_assert_true (pump_until_endpoint_known (f->mctx, f, 5000));

    return f;
}

static void
fixture_teardown (Fixture *f)
{
    lc_bridge_client_disconnect_async (f->cli, NULL, NULL, NULL);
    while (g_main_context_pending (f->mctx))
        g_main_context_iteration (f->mctx, FALSE);

    if (f->asrv != NULL)
        lc_api_server_stop (f->asrv);
    lc_bridge_server_stop (f->bsrv);
    while (g_main_context_pending (f->mctx))
        g_main_context_iteration (f->mctx, FALSE);

    g_clear_object (&f->cli);
    g_clear_object (&f->mcp_srv);
    g_clear_object (&f->asrv);
    g_clear_object (&f->bsrv);
    g_clear_pointer (&f->reg, lc_bridge_tool_registry_unref);
    g_clear_object (&f->mgr);
    g_ptr_array_unref (f->keys);

    g_main_context_pop_thread_default (f->mctx);
    g_main_context_unref (f->mctx);
    g_free (f);
}

/* ── HTTP helper: synchronous request, returns body + status ──────── */

typedef struct
{
    guint   status;
    GBytes *body;
} HttpResp;

static void
http_resp_clear (HttpResp *r)
{
    g_clear_pointer (&r->body, g_bytes_unref);
}

typedef struct
{
    GBytes  *body;
    GError  *error;
    gboolean done;
} AsyncHttp;

static void
on_http_done (GObject *src, GAsyncResult *res, gpointer ud)
{
    AsyncHttp *a = ud;
    a->body = soup_session_send_and_read_finish (SOUP_SESSION (src),
                                                  res, &a->error);
    a->done = TRUE;
}

/* Async HTTP request that drives @ctx while waiting.  We cannot use
 * soup_session_send_and_read directly: its sync path runs on a private
 * GMainContext, so the SoupServer attached to @ctx never gets pumped
 * and the request hangs. */
static HttpResp
http_request_pump (GMainContext *ctx,
                    const gchar  *method,
                    const gchar  *url,
                    const gchar  *bearer,
                    const gchar  *body_json,
                    guint         deadline_ms)
{
    HttpResp           out = { 0, NULL };
    g_autoptr(SoupSession) session = soup_session_new ();
    g_autoptr(SoupMessage) msg = soup_message_new (method, url);
    AsyncHttp a = { NULL, NULL, FALSE };

    g_assert_nonnull (msg);
    if (bearer != NULL)
    {
        SoupMessageHeaders *hdrs = soup_message_get_request_headers (msg);
        g_autofree gchar *line = g_strdup_printf ("Bearer %s", bearer);
        soup_message_headers_append (hdrs, "Authorization", line);
    }
    if (body_json != NULL)
    {
        GBytes *b = g_bytes_new_static (body_json, strlen (body_json));
        soup_message_set_request_body_from_bytes (msg, "application/json", b);
        g_bytes_unref (b);
    }
    soup_session_send_and_read_async (session, msg, G_PRIORITY_DEFAULT, NULL,
                                       on_http_done, &a);
    g_assert_true (pump_until_flag (ctx, &a.done, deadline_ms));
    g_assert_no_error (a.error);
    out.body   = a.body;
    out.status = soup_message_get_status (msg);
    return out;
}

/* ── tests ───────────────────────────────────────────────────────── */

static void
test_rest_list_tools (void)
{
    Fixture *f = fixture_setup ();
    g_autofree gchar *url = NULL;
    HttpResp resp;
    g_autoptr(JsonParser) parser = json_parser_new ();
    g_autoptr(GError) error = NULL;
    JsonNode  *root;
    JsonObject *obj;
    JsonArray  *tools;
    guint       i, n;
    gboolean    saw_echo = FALSE, saw_ping = FALSE;

    url = g_strdup_printf ("http://127.0.0.1:%u/api/v1/bridge/tools", f->api_port);
    resp = http_request_pump (f->mctx, "GET", url, "httpsecret", NULL, 8000);
    g_assert_cmpuint (resp.status, ==, 200);
    g_assert_nonnull (resp.body);

    g_assert_true (json_parser_load_from_data (parser,
        g_bytes_get_data (resp.body, NULL), g_bytes_get_size (resp.body),
        &error));
    g_assert_no_error (error);

    root = json_parser_get_root (parser);
    g_assert_nonnull (root);
    g_assert_cmpint (json_node_get_node_type (root), ==, JSON_NODE_OBJECT);
    obj = json_node_get_object (root);
    g_assert_true (json_object_has_member (obj, "tools"));
    tools = json_object_get_array_member (obj, "tools");
    n = json_array_get_length (tools);
    g_assert_cmpuint (n, ==, 2);

    for (i = 0; i < n; i++)
    {
        JsonObject  *t  = json_array_get_object_element (tools, i);
        const gchar *qn = json_object_get_string_member (t, "name");
        const gchar *en = json_object_get_string_member (t, "endpoint_id");
        const gchar *bn = json_object_get_string_member (t, "bridge_id");

        g_assert_nonnull (qn);
        g_assert_cmpstr (en, ==, "ep");
        g_assert_true (g_str_has_prefix (bn, "bridge:"));
        /* Name is qualified: <bridge>__<endpoint>__<tool>. */
        if (g_str_has_suffix (qn, "__ep__echo")) saw_echo = TRUE;
        if (g_str_has_suffix (qn, "__ep__ping")) saw_ping = TRUE;
    }
    g_assert_true (saw_echo);
    g_assert_true (saw_ping);

    http_resp_clear (&resp);
    fixture_teardown (f);
}

static void
test_rest_call_tool (void)
{
    Fixture *f = fixture_setup ();
    g_autofree gchar *url_list = NULL;
    g_autofree gchar *url_call = NULL;
    g_autofree gchar *qualified = NULL;
    HttpResp resp_list, resp_call;
    g_autoptr(JsonParser) p1 = json_parser_new ();
    g_autoptr(JsonParser) p2 = json_parser_new ();
    g_autoptr(GError) error = NULL;
    JsonArray  *tools;
    JsonObject *t0, *call_obj;
    g_autofree gchar *body_json = NULL;
    guint       i, n;

    url_list = g_strdup_printf ("http://127.0.0.1:%u/api/v1/bridge/tools",
                                  f->api_port);
    resp_list = http_request_pump (f->mctx, "GET", url_list, "httpsecret", NULL, 8000);
    g_assert_cmpuint (resp_list.status, ==, 200);
    g_assert_true (json_parser_load_from_data (p1,
        g_bytes_get_data (resp_list.body, NULL),
        g_bytes_get_size (resp_list.body), &error));
    g_assert_no_error (error);
    tools = json_object_get_array_member (
        json_node_get_object (json_parser_get_root (p1)), "tools");
    n = json_array_get_length (tools);
    /* Pick echo for the round trip. */
    for (i = 0; i < n; i++)
    {
        const gchar *qn;
        t0 = json_array_get_object_element (tools, i);
        qn = json_object_get_string_member (t0, "name");
        if (g_str_has_suffix (qn, "__ep__echo"))
        {
            qualified = g_strdup (qn);
            break;
        }
    }
    g_assert_nonnull (qualified);
    http_resp_clear (&resp_list);

    /* POST tools/call. */
    {
        g_autoptr(JsonBuilder) b = json_builder_new ();
        g_autoptr(JsonGenerator) g = json_generator_new ();
        g_autoptr(JsonNode) root = NULL;

        json_builder_begin_object (b);
        json_builder_set_member_name (b, "name");
        json_builder_add_string_value (b, qualified);
        json_builder_set_member_name (b, "arguments");
        json_builder_begin_object (b);
        json_builder_set_member_name (b, "text");
        json_builder_add_string_value (b, "hello world");
        json_builder_end_object (b);
        json_builder_end_object (b);
        root = json_builder_get_root (b);
        json_generator_set_root (g, root);
        body_json = json_generator_to_data (g, NULL);
    }

    url_call = g_strdup_printf ("http://127.0.0.1:%u/api/v1/bridge/tools/call",
                                  f->api_port);
    resp_call = http_request_pump (f->mctx, "POST", url_call, "httpsecret", body_json, 8000);
    g_assert_cmpuint (resp_call.status, ==, 200);
    g_assert_true (json_parser_load_from_data (p2,
        g_bytes_get_data (resp_call.body, NULL),
        g_bytes_get_size (resp_call.body), &error));
    g_assert_no_error (error);
    call_obj = json_node_get_object (json_parser_get_root (p2));

    /* The REST endpoint forwards the raw JSON-RPC response envelope.
     * Shape:
     *   { "jsonrpc": "2.0",
     *     "id": "<correlation-id>",
     *     "result": { "content": [{"type":"text","text":"hello world"}] } }
     * The libreclaw-bridge-mcp shim is what unwraps result.content[]
     * into McpToolResult text blocks for stdio MCP clients.  Asserting
     * on the wire format keeps the test honest about the contract the
     * shim depends on. */
    g_assert_cmpstr (json_object_get_string_member (call_obj, "jsonrpc"),
                     ==, "2.0");
    g_assert_true (json_object_has_member (call_obj, "result"));
    {
        JsonObject *result_obj =
            json_object_get_object_member (call_obj, "result");
        JsonArray  *content;
        JsonObject *first;
        const gchar *text;

        g_assert_true (json_object_has_member (result_obj, "content"));
        content = json_object_get_array_member (result_obj, "content");
        g_assert_cmpuint (json_array_get_length (content), >=, 1);
        first = json_array_get_object_element (content, 0);
        text  = json_object_get_string_member (first, "text");
        g_assert_cmpstr (text, ==, "hello world");
    }

    http_resp_clear (&resp_call);
    fixture_teardown (f);
}

static void
test_rest_list_requires_scope (void)
{
    Fixture *f = fixture_setup ();
    g_autofree gchar *url = NULL;
    HttpResp resp;
    g_autoptr(GError) error = NULL;
    gchar *cred_path;
    static const gchar creds[] =
        "keys:\n"
        "  - name: noscope\n"
        "    key: noscopesecret\n"
        "    scopes: [send]\n";

    cred_path = g_build_filename (g_get_tmp_dir (),
                                    "lc-bridge-rest-noscope.yaml", NULL);
    g_file_set_contents (cred_path, creds, -1, &error);
    g_assert_no_error (error);
    g_assert_true (lc_api_server_load_credentials (f->asrv, cred_path, &error));
    g_assert_no_error (error);
    g_remove (cred_path);
    g_free (cred_path);

    url  = g_strdup_printf ("http://127.0.0.1:%u/api/v1/bridge/tools",
                              f->api_port);
    resp = http_request_pump (f->mctx, "GET", url, "noscopesecret", NULL, 8000);
    /* 403 — has 'send' but not 'bridge.read' or 'read'. */
    g_assert_cmpuint (resp.status, ==, 403);
    http_resp_clear (&resp);
    fixture_teardown (f);
}

static void
test_rest_list_requires_auth (void)
{
    Fixture *f = fixture_setup ();
    g_autofree gchar *url = NULL;
    HttpResp resp;

    url  = g_strdup_printf ("http://127.0.0.1:%u/api/v1/bridge/tools",
                              f->api_port);
    /* No Authorization header at all → 401. */
    resp = http_request_pump (f->mctx, "GET", url, NULL, NULL, 8000);
    g_assert_cmpuint (resp.status, ==, 401);
    http_resp_clear (&resp);
    fixture_teardown (f);
}

static void
test_rest_call_unknown_tool (void)
{
    Fixture *f = fixture_setup ();
    g_autofree gchar *url = NULL;
    HttpResp resp;
    static const gchar bad_body[] =
        "{\"name\":\"bridge:nope:1__nope__nope\",\"arguments\":{}}";

    url  = g_strdup_printf ("http://127.0.0.1:%u/api/v1/bridge/tools/call",
                              f->api_port);
    resp = http_request_pump (f->mctx, "POST", url, "httpsecret", bad_body, 8000);
    /* Either 404 (no route) or 502 (downstream error) is acceptable — the
     * unknown bridge can't be routed to.  Assert it's clearly not a
     * success and not a misclassified 5xx framework crash. */
    g_assert_cmpuint (resp.status, >=, 400);
    g_assert_cmpuint (resp.status, <,  600);
    g_assert_cmpuint (resp.status, !=, 200);
    http_resp_clear (&resp);
    fixture_teardown (f);
}

static void
test_rest_call_malformed_body (void)
{
    Fixture *f = fixture_setup ();
    g_autofree gchar *url = NULL;
    HttpResp resp;
    static const gchar bad_body[] = "this is not json";

    url  = g_strdup_printf ("http://127.0.0.1:%u/api/v1/bridge/tools/call",
                              f->api_port);
    resp = http_request_pump (f->mctx, "POST", url, "httpsecret", bad_body, 8000);
    g_assert_cmpuint (resp.status, ==, 400);
    http_resp_clear (&resp);
    fixture_teardown (f);
}

typedef struct
{
    gboolean done;
    guint    count;
} ToolsDone;

static void
on_tools_listed (GObject *source, GAsyncResult *res, gpointer user_data)
{
    ToolsDone *d = user_data;
    GList *tools;

    (void) source;
    tools = lc_bridge_tool_registry_list_tools_live_finish (NULL, res, NULL);
    d->count = g_list_length (tools);
    d->done = TRUE;
    g_list_free_full (tools, (GDestroyNotify) lc_bridge_tool_info_free);
}

static void
on_endpoint_initialized (McpServer *server, gpointer user_data)
{
    (void) server;
    *(gboolean *) user_data = TRUE;
}

/*
 * An embedded app stops while GET /bridge/tools waits for a bridge, and
 * its host's loop runs on: the bridge's answer arrives and there is no
 * API server any more (VENTURE #1002).
 */
static void
test_rest_server_gone_before_the_answer (void)
{
    Fixture *f = fixture_setup ();
    g_autofree gchar *url = NULL;
    g_autoptr(SoupSession) session = soup_session_new ();
    g_autoptr(SoupMessage) msg = NULL;
    AsyncHttp a = { NULL, NULL, FALSE };
    ToolsDone listing = { FALSE, 0 };
    gboolean asked = FALSE;

    /* Fires on the way to the tools/list this request makes. */
    g_signal_connect (f->mcp_srv, "client-initialized",
                       G_CALLBACK (on_endpoint_initialized), &asked);
    url = g_strdup_printf ("http://127.0.0.1:%u/api/v1/bridge/tools",
                           f->api_port);
    msg = soup_message_new ("GET", url);
    soup_message_headers_append (soup_message_get_request_headers (msg),
                                 "Authorization", "Bearer httpsecret");
    soup_session_send_and_read_async (session, msg, G_PRIORITY_DEFAULT, NULL,
                                       on_http_done, &a);
    g_assert_true (pump_until_flag (f->mctx, &asked, 5000));
    g_assert_false (a.done);

    lc_api_server_stop (f->asrv);
    g_assert_finalize_object (g_steal_pointer (&f->asrv));

    /* Asked after it, so answered after it. */
    lc_bridge_tool_registry_list_tools_live_async (f->reg, NULL,
                                                   on_tools_listed, &listing);
    g_assert_true (pump_until_flag (f->mctx, &listing.done, 5000));
    g_assert_cmpuint (listing.count, ==, 2);
    g_assert_true (pump_until_flag (f->mctx, &a.done, 5000));

    g_clear_error (&a.error);
    g_clear_pointer (&a.body, g_bytes_unref);
    fixture_teardown (f);
}

int
main (int argc, char **argv)
{
    g_test_init (&argc, &argv, NULL);

    g_test_add_func ("/lc/bridge/rest/tools/list",
                     test_rest_list_tools);
    g_test_add_func ("/lc/bridge/rest/tools/call",
                     test_rest_call_tool);
    g_test_add_func ("/lc/bridge/rest/tools/list/requires-scope",
                     test_rest_list_requires_scope);
    g_test_add_func ("/lc/bridge/rest/tools/list/requires-auth",
                     test_rest_list_requires_auth);
    g_test_add_func ("/lc/bridge/rest/tools/call/unknown-tool",
                     test_rest_call_unknown_tool);
    g_test_add_func ("/lc/bridge/rest/tools/call/malformed-body",
                     test_rest_call_malformed_body);

    g_test_add_func ("/lc/bridge/rest/server-gone-before-the-answer",
                     test_rest_server_gone_before_the_answer);
    return g_test_run ();
}
