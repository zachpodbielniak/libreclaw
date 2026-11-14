/*
 * test-bridge-mcp-shim.c - End-to-end test for libreclaw-bridge-mcp
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * Brings up the same live fixture as test-bridge-rest-api.c (LcApiServer
 * + LcBridgeServer + LcBridgeClient + McpServer with two tools), then
 * spawns the libreclaw-bridge-mcp binary pointed at the fixture's API
 * port and exercises it over stdio MCP (NDJSON framing).
 *
 * The shim is what Claude Code spawns on the libreclaw server box.  If
 * this round-trip works in CI, the user-facing flow (claude-code →
 * shim → REST → bridge → cmacs tool) is wired correctly end to end.
 *
 *   1. /lc/bridge/shim/help  — `--help` exits cleanly.
 *   2. /lc/bridge/shim/no-token — no --token, no env: usage error (exit 2).
 *   3. /lc/bridge/shim/round-trip — initialize → tools/list → tools/call.
 *
 * The round-trip case is the load-bearing one; the smoke cases catch
 * regressions in arg parsing without needing the full fixture.
 */

#include "libreclaw.h"

#include <mcp.h>
#include <libsoup/soup.h>
#include <json-glib/json-glib.h>
#include <gio/gio.h>
#include <glib/gstdio.h>

/* The shim binary lives in build/{release,debug}/.  We pick the one
 * matching this test's build via the BUILD_OUTDIR macro injected from
 * the Makefile.  Default to release for safety. */
#ifndef BUILD_OUTDIR
#  define BUILD_OUTDIR "build/release"
#endif
#define SHIM_PATH BUILD_OUTDIR "/libreclaw-bridge-mcp"

/* ── tool that the bridge client exposes ──────────────────────────── */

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

/* ── fixture (same shape as test-bridge-rest-api.c) ───────────────── */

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
    LcChannel            *the_channel;
} Fixture;

static void
on_channel_registered (LcChannelManager *m, LcChannel *channel, gpointer ud)
{
    Fixture *f = ud;
    (void) m;
    f->bridge_seen = TRUE;
    f->the_channel = channel;
}

typedef struct { gboolean done; gboolean ok; GError *error; } ConnDone;
static void
on_client_connect_done (GObject *s, GAsyncResult *r, gpointer ud)
{
    ConnDone *d = ud;
    d->ok = lc_bridge_client_connect_finish (LC_BRIDGE_CLIENT (s), r, &d->error);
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
            if (has) return TRUE;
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
    gchar *cred_path;
    static const gchar creds[] =
        "keys:\n"
        "  - name: shim-test\n"
        "    key: shimsecret\n"
        "    scopes: [bridge.read, bridge.invoke]\n";

    f->mctx = g_main_context_new ();
    g_main_context_push_thread_default (f->mctx);

    f->mgr  = lc_channel_manager_new ();
    f->reg  = lc_bridge_tool_registry_new ();
    f->bsrv = lc_bridge_server_new (f->mgr, f->reg);
    f->asrv = lc_api_server_new (NULL, NULL, NULL, NULL, NULL, NULL, NULL);
    lc_api_server_set_bridge_registry (f->asrv, f->reg);

    f->keys = g_ptr_array_new_with_free_func ((GDestroyNotify) lc_api_key_free);
    {
        const gchar * const scopes[] = { "bridge", NULL };
        g_ptr_array_add (f->keys, lc_api_key_new ("bridge-tx", "bridgesecret",
                                                   (GStrv) scopes, NULL, NULL));
    }
    lc_bridge_server_set_api_keys (f->bsrv, f->keys);

    cred_path = g_build_filename (g_get_tmp_dir (),
                                    "lc-bridge-shim-creds.yaml", NULL);
    g_file_set_contents (cred_path, creds, -1, &error);
    g_assert_no_error (error);
    g_assert_true (lc_api_server_load_credentials (f->asrv, cred_path, &error));
    g_assert_no_error (error);
    g_remove (cred_path);
    g_free (cred_path);

    g_assert_true (lc_bridge_server_start (f->bsrv, "127.0.0.1", 0, &error));
    g_assert_no_error (error);
    f->bridge_port = lc_bridge_server_get_port (f->bsrv);
    g_assert_cmpuint (f->bridge_port, !=, 0);
    g_assert_true (lc_api_server_start (f->asrv, "127.0.0.1", 0, &error));
    g_assert_no_error (error);
    f->api_port = lc_api_server_get_port (f->asrv);
    g_assert_cmpuint (f->api_port, !=, 0);

    f->mcp_srv = mcp_server_new ("shim-test", "1.0");
    echo_tool  = mcp_tool_new ("echo", "echo back text");
    ping_tool  = mcp_tool_new ("ping", "respond with pong");
    mcp_server_add_tool (f->mcp_srv, echo_tool, echo_tool_handler, NULL, NULL);
    mcp_server_add_tool (f->mcp_srv, ping_tool, echo_tool_handler, NULL, NULL);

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

/* ── NDJSON stdio helpers ─────────────────────────────────────────── */

static void
send_line (GOutputStream *out, const gchar *json)
{
    g_autoptr(GError) error = NULL;
    g_autofree gchar *line = g_strconcat (json, "\n", NULL);
    g_output_stream_write_all (out, line, strlen (line), NULL, NULL, &error);
    g_assert_no_error (error);
    g_output_stream_flush (out, NULL, &error);
    g_assert_no_error (error);
}

static gchar *
read_line (GDataInputStream *in, guint deadline_ms)
{
    g_autoptr(GError) error = NULL;
    gchar  *line = NULL;
    gint64  deadline = g_get_monotonic_time () + (gint64) deadline_ms * 1000;

    (void) deadline;
    line = g_data_input_stream_read_line (in, NULL, NULL, &error);
    g_assert_no_error (error);
    return line;
}

static JsonObject *
read_response_with_id (GDataInputStream *in,
                        const gchar      *want_id,
                        JsonParser       *parser)
{
    g_autoptr(GError) error = NULL;
    /* Drain lines until we see a response with our id.  Notifications
     * (no id) and other ids are skipped. */
    for (;;)
    {
        g_autofree gchar *line = read_line (in, 5000);
        JsonObject *obj;
        const gchar *id;
        if (line == NULL)
            return NULL;
        if (line[0] == '\0')
            continue;
        if (!json_parser_load_from_data (parser, line, -1, &error))
        {
            g_test_message ("ignoring non-json from shim: %s", line);
            g_clear_error (&error);
            continue;
        }
        obj = json_node_get_object (json_parser_get_root (parser));
        if (obj == NULL)
            continue;
        id = json_object_has_member (obj, "id")
            ? json_object_get_string_member (obj, "id")
            : NULL;
        if (id != NULL && g_str_equal (id, want_id))
            return obj;
        /* Different id or notification — keep reading. */
    }
}

/* ── tests ───────────────────────────────────────────────────────── */

static void
test_shim_help (void)
{
    g_autoptr(GError) error = NULL;
    g_autoptr(GSubprocess) sp = NULL;
    g_autofree gchar *out = NULL;

    sp = g_subprocess_new (G_SUBPROCESS_FLAGS_STDOUT_PIPE
                              | G_SUBPROCESS_FLAGS_STDERR_MERGE,
                            &error, SHIM_PATH, "--help", NULL);
    if (sp == NULL)
    {
        g_test_skip ("libreclaw-bridge-mcp not built yet — skipping");
        g_clear_error (&error);
        return;
    }
    g_subprocess_communicate_utf8 (sp, NULL, NULL, &out, NULL, &error);
    g_assert_no_error (error);
    g_assert_nonnull (out);
    g_assert_true (g_strstr_len (out, -1, "api-url") != NULL);
    g_subprocess_wait (sp, NULL, &error);
    g_assert_no_error (error);
}

static void
test_shim_no_token (void)
{
    g_autoptr(GError) error = NULL;
    g_autoptr(GSubprocess) sp = NULL;
    g_autofree gchar *err = NULL;

    /* Make sure the default env var is unset. */
    g_unsetenv ("LIBRECLAW_BRIDGE_TOKEN");
    sp = g_subprocess_new (G_SUBPROCESS_FLAGS_STDERR_PIPE
                              | G_SUBPROCESS_FLAGS_STDOUT_SILENCE,
                            &error, SHIM_PATH,
                            "--api-url", "http://127.0.0.1:1",
                            NULL);
    if (sp == NULL)
    {
        g_test_skip ("libreclaw-bridge-mcp not built yet — skipping");
        g_clear_error (&error);
        return;
    }
    g_subprocess_communicate_utf8 (sp, NULL, NULL, NULL, &err, &error);
    g_assert_no_error (error);
    g_subprocess_wait (sp, NULL, &error);
    g_assert_no_error (error);
    g_assert_false (g_subprocess_get_successful (sp));
    g_assert_nonnull (err);
    g_assert_true (g_strstr_len (err, -1, "token") != NULL);
}

static void
test_shim_round_trip (void)
{
    Fixture *f;
    g_autoptr(GError) error = NULL;
    g_autoptr(GSubprocess) sp = NULL;
    g_autofree gchar *url = NULL;
    GOutputStream    *stdin_stream;
    GInputStream     *stdout_stream;
    g_autoptr(GDataInputStream) in_buf = NULL;
    g_autoptr(JsonParser) parser = json_parser_new ();
    JsonObject *obj;
    JsonArray  *tools = NULL;
    g_autofree gchar *call_body = NULL;
    g_autofree gchar *qualified = NULL;
    guint            i, n;

    if (!g_file_test (SHIM_PATH, G_FILE_TEST_IS_EXECUTABLE))
    {
        g_test_skip ("libreclaw-bridge-mcp not built — skipping");
        return;
    }

    f   = fixture_setup ();
    url = g_strdup_printf ("http://127.0.0.1:%u", f->api_port);

    /* Spawn the shim with stdin/stdout pipes. */
    {
        g_autoptr(GSubprocessLauncher) lc = g_subprocess_launcher_new (
            G_SUBPROCESS_FLAGS_STDIN_PIPE
            | G_SUBPROCESS_FLAGS_STDOUT_PIPE
            | G_SUBPROCESS_FLAGS_STDERR_MERGE);
        g_subprocess_launcher_setenv (lc, "LIBRECLAW_BRIDGE_TOKEN",
                                       "shimsecret", TRUE);
        sp = g_subprocess_launcher_spawn (lc, &error,
                                            SHIM_PATH,
                                            "--api-url", url,
                                            NULL);
        g_assert_no_error (error);
        g_assert_nonnull (sp);
    }
    stdin_stream  = g_subprocess_get_stdin_pipe  (sp);
    stdout_stream = g_subprocess_get_stdout_pipe (sp);
    in_buf = g_data_input_stream_new (stdout_stream);
    g_data_input_stream_set_newline_type (in_buf,
        G_DATA_STREAM_NEWLINE_TYPE_LF);

    /* The shim enumerates tools BEFORE entering its stdio loop.  Until
     * the REST GET completes the shim isn't reading stdin yet, but
     * that's fine — our writes buffer and the kernel pipe absorbs
     * them.  Meanwhile we must keep pumping the fixture's main
     * context so the GET we just kicked off completes server-side. */

    /* Send: initialize. */
    send_line (stdin_stream,
        "{\"jsonrpc\":\"2.0\",\"id\":\"init\",\"method\":\"initialize\","
        "\"params\":{\"protocolVersion\":\"2024-11-05\",\"capabilities\":{},"
        "\"clientInfo\":{\"name\":\"shim-test\",\"version\":\"1.0\"}}}");
    /* Then acknowledge it.  mcp-glib v1.0.1 holds every request but
     * initialize/ping until the client has sent this, as the MCP spec
     * requires -- and as every real client (Claude Code among them)
     * does.  Without it tools/list is refused. */
    send_line (stdin_stream,
        "{\"jsonrpc\":\"2.0\",\"method\":\"notifications/initialized\"}");
    /* And: tools/list. */
    send_line (stdin_stream,
        "{\"jsonrpc\":\"2.0\",\"id\":\"tl\",\"method\":\"tools/list\"}");

    /* Pump the fixture context while waiting on the shim — the shim's
     * REST GET hits our LcApiServer on f->mctx and won't complete
     * unless we iterate. */
    {
        gint64 deadline = g_get_monotonic_time () + 8 * G_USEC_PER_SEC;
        while (g_get_monotonic_time () < deadline)
        {
            g_main_context_iteration (f->mctx, FALSE);
            g_thread_yield ();
            /* Cheap break: if the shim has produced *any* output we
             * fall through to the blocking read.  The kernel pipe
             * lets us detect that with a non-blocking poll. */
            if (g_pollable_input_stream_is_readable (
                    G_POLLABLE_INPUT_STREAM (stdout_stream)))
                break;
        }
    }

    /* Read initialize response. */
    obj = read_response_with_id (in_buf, "init", parser);
    g_assert_nonnull (obj);
    g_assert_true (json_object_has_member (obj, "result"));

    /* Read tools/list response. */
    obj = read_response_with_id (in_buf, "tl", parser);
    g_assert_nonnull (obj);
    g_assert_true (json_object_has_member (obj, "result"));
    tools = json_object_get_array_member (
        json_object_get_object_member (obj, "result"), "tools");
    g_assert_nonnull (tools);
    n = json_array_get_length (tools);
    g_assert_cmpuint (n, ==, 2);
    /* Pick the echo tool (qualified bridge__ep__echo). */
    for (i = 0; i < n; i++)
    {
        JsonObject  *t  = json_array_get_object_element (tools, i);
        const gchar *qn = json_object_get_string_member (t, "name");
        if (g_str_has_suffix (qn, "__ep__echo"))
        {
            qualified = g_strdup (qn);
            break;
        }
    }
    g_assert_nonnull (qualified);

    /* tools/call echo. */
    call_body = g_strdup_printf (
        "{\"jsonrpc\":\"2.0\",\"id\":\"tc\",\"method\":\"tools/call\","
        "\"params\":{\"name\":\"%s\",\"arguments\":{\"text\":\"hi from shim\"}}}",
        qualified);
    send_line (stdin_stream, call_body);

    {
        gint64 deadline = g_get_monotonic_time () + 8 * G_USEC_PER_SEC;
        while (g_get_monotonic_time () < deadline)
        {
            g_main_context_iteration (f->mctx, FALSE);
            g_thread_yield ();
            if (g_pollable_input_stream_is_readable (
                    G_POLLABLE_INPUT_STREAM (stdout_stream)))
                break;
        }
    }
    obj = read_response_with_id (in_buf, "tc", parser);
    g_assert_nonnull (obj);
    {
        JsonObject *result_obj = json_object_get_object_member (obj, "result");
        JsonArray  *content    = json_object_get_array_member (result_obj,
                                                                  "content");
        JsonObject *first;
        const gchar *text;
        g_assert_nonnull (content);
        g_assert_cmpuint (json_array_get_length (content), >=, 1);
        first = json_array_get_object_element (content, 0);
        text  = json_object_get_string_member (first, "text");
        g_assert_cmpstr (text, ==, "hi from shim");
    }

    /* Clean teardown: close stdin so the shim exits, wait for it. */
    g_output_stream_close (stdin_stream, NULL, &error);
    g_clear_error (&error);
    g_subprocess_force_exit (sp);
    g_subprocess_wait (sp, NULL, &error);
    g_clear_error (&error);

    fixture_teardown (f);
}

int
main (int argc, char **argv)
{
    g_test_init (&argc, &argv, NULL);

    g_test_add_func ("/lc/bridge/shim/help",       test_shim_help);
    g_test_add_func ("/lc/bridge/shim/no-token",   test_shim_no_token);
    g_test_add_func ("/lc/bridge/shim/round-trip", test_shim_round_trip);

    return g_test_run ();
}
