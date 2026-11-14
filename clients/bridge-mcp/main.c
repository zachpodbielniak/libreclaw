/*
 * libreclaw-bridge-mcp - stdio MCP shim for libreclaw's agent bridge
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * Bridges Claude Code (or any MCP client that speaks stdio) into
 * libreclaw's bridge tool registry over the REST API.  Spawned by
 * Claude Code via its `.mcp.json`; on startup it enumerates the
 * tools every connected agent-bridge exposes, registers each one on
 * a local McpServer, and forwards every `tools/call` to libreclaw's
 * `POST /api/v1/bridge/tools/call`.
 *
 * Usage:
 *   libreclaw-bridge-mcp [--api-url URL] [--token-env VAR] [--token TOKEN]
 *
 * Auth: bearer token, either inline (--token, easier to leak) or
 * from an environment variable (--token-env, less leaky in `ps`).
 * The token must carry the `bridge.read` and `bridge.invoke` scopes.
 *
 * Example `.mcp.json` entry:
 *   {
 *     "mcpServers": {
 *       "cmacs-via-bridge": {
 *         "command": "libreclaw-bridge-mcp",
 *         "args": ["--api-url", "http://127.0.0.1:8081",
 *                  "--token-env", "LIBRECLAW_BRIDGE_TOKEN"]
 *       }
 *     }
 *   }
 */

#include <glib.h>
#include <gio/gio.h>
#include <libsoup/soup.h>
#include <json-glib/json-glib.h>
#include <mcp.h>

#include "lc-http.h"

#include <locale.h>
#include <stdlib.h>
#include <string.h>

/* ── shared state ─────────────────────────────────────────────────── */

typedef struct
{
    gchar       *api_url;          /* base, e.g. http://127.0.0.1:8081 */
    gchar       *token;             /* bearer token */
    SoupSession *session;           /* libsoup3 HTTP client */
    McpServer   *server;            /* the MCP server we expose on stdio */
    GMainLoop   *loop;
} App;

/* ── helpers ───────────────────────────────────────────────────────── */

static gchar *
build_url (App *app, const gchar *path)
{
    if (g_str_has_suffix (app->api_url, "/") && path[0] == '/')
        return g_strconcat (app->api_url, path + 1, NULL);
    if (!g_str_has_suffix (app->api_url, "/") && path[0] != '/')
        return g_strconcat (app->api_url, "/", path, NULL);
    return g_strconcat (app->api_url, path, NULL);
}

/* Issue a synchronous HTTP request to libreclaw's REST API, returning
 * the parsed JSON body or NULL on error (with @error set). */
static JsonNode *
http_request_sync (App *app,
                   const gchar *method,
                   const gchar *path,
                   JsonNode    *body,
                   GError     **error)
{
    g_autoptr(SoupMessage) msg = NULL;
    g_autofree gchar *url = NULL;
    g_autoptr(GBytes) request_bytes = NULL;
    g_autoptr(GBytes) response_bytes = NULL;
    g_autoptr(JsonParser) parser = NULL;
    g_autofree gchar *body_str = NULL;

    url = build_url (app, path);
    /* The bridge token rides in Authorization: never redirected. */
    msg = lc_http_message_new (method, url,
                               app->token != NULL
                                   ? LC_HTTP_CARRIES_CREDENTIALS
                                   : LC_HTTP_NO_CREDENTIALS);
    if (msg == NULL)
    {
        g_set_error (error, G_IO_ERROR, G_IO_ERROR_FAILED,
                     "invalid URL: %s", url);
        return NULL;
    }

    if (app->token != NULL)
    {
        g_autofree gchar *auth =
            g_strdup_printf ("Bearer %s", app->token);
        soup_message_headers_replace (
            soup_message_get_request_headers (msg),
            "Authorization", auth);
    }

    if (body != NULL)
    {
        JsonGenerator *gen = json_generator_new ();
        json_generator_set_root (gen, body);
        body_str = json_generator_to_data (gen, NULL);
        g_object_unref (gen);
        request_bytes = g_bytes_new (body_str, strlen (body_str));
        soup_message_set_request_body_from_bytes (msg, "application/json",
                                                   request_bytes);
    }

    response_bytes = lc_http_send_and_read (app->session, msg,
                                             NULL, error);
    if (response_bytes == NULL)
        return NULL;

    {
        SoupStatus status = soup_message_get_status (msg);
        if (status < 200 || status >= 300)
        {
            gsize sz = 0;
            const gchar *txt = g_bytes_get_data (response_bytes, &sz);
            g_set_error (error, G_IO_ERROR, G_IO_ERROR_FAILED,
                         "HTTP %d: %.*s", status, (int) sz, txt);
            return NULL;
        }
    }

    parser = json_parser_new ();
    {
        gsize sz = 0;
        const gchar *txt = g_bytes_get_data (response_bytes, &sz);
        if (!json_parser_load_from_data (parser, txt, (gssize) sz, error))
            return NULL;
    }
    return json_node_copy (json_parser_get_root (parser));
}

/* ── tool handler: forward to libreclaw ───────────────────────────── */

static McpToolResult *
forward_tool_call (McpServer   *server,
                   const gchar *name,
                   JsonObject  *arguments,
                   gpointer     user_data)
{
    App *app = user_data;
    g_autoptr(JsonBuilder) b = json_builder_new ();
    g_autoptr(JsonNode) request = NULL;
    g_autoptr(JsonNode) response = NULL;
    g_autoptr(GError) error = NULL;
    McpToolResult *result;

    (void) server;

    /* Body: { "name": <qualified-name>, "arguments": {...} } */
    json_builder_begin_object (b);
    json_builder_set_member_name (b, "name");
    json_builder_add_string_value (b, name);
    json_builder_set_member_name (b, "arguments");
    if (arguments != NULL)
    {
        JsonNode *an = json_node_new (JSON_NODE_OBJECT);
        json_node_set_object (an, arguments);
        json_builder_add_value (b, an);
    }
    else
    {
        json_builder_begin_object (b);
        json_builder_end_object (b);
    }
    json_builder_end_object (b);
    request = json_builder_get_root (b);

    response = http_request_sync (app, "POST", "/api/v1/bridge/tools/call",
                                   request, &error);
    if (error != NULL)
    {
        result = mcp_tool_result_new (TRUE);  /* is_error = true */
        mcp_tool_result_add_text (result, error->message);
        return result;
    }

    /* Unwrap the JSON-RPC response { "result": {"content": [...]} } */
    if (response != NULL && JSON_NODE_HOLDS_OBJECT (response))
    {
        JsonObject *resp = json_node_get_object (response);
        if (json_object_has_member (resp, "result"))
        {
            JsonObject *result_obj =
                json_object_get_object_member (resp, "result");
            if (result_obj != NULL
                && json_object_has_member (result_obj, "content"))
            {
                JsonArray *arr =
                    json_object_get_array_member (result_obj, "content");
                guint n = json_array_get_length (arr);
                guint i;
                result = mcp_tool_result_new (FALSE);
                for (i = 0; i < n; i++)
                {
                    JsonObject *c = json_array_get_object_element (arr, i);
                    if (c != NULL && json_object_has_member (c, "text"))
                        mcp_tool_result_add_text (result,
                            json_object_get_string_member (c, "text"));
                }
                return result;
            }
        }
        if (json_object_has_member (resp, "error"))
        {
            JsonObject *e = json_object_get_object_member (resp, "error");
            result = mcp_tool_result_new (TRUE);
            if (e != NULL && json_object_has_member (e, "message"))
                mcp_tool_result_add_text (result,
                    json_object_get_string_member (e, "message"));
            else
                mcp_tool_result_add_text (result, "remote returned error");
            return result;
        }
    }

    /* Fallback: stringify the whole response as text. */
    {
        JsonGenerator *gen = json_generator_new ();
        g_autofree gchar *str = NULL;
        if (response != NULL)
            json_generator_set_root (gen, response);
        str = json_generator_to_data (gen, NULL);
        g_object_unref (gen);
        result = mcp_tool_result_new (FALSE);
        mcp_tool_result_add_text (result, str != NULL ? str : "");
        return result;
    }
}

/* ── tool registration from libreclaw's tool inventory ────────────── */

static gboolean
register_remote_tools (App *app, GError **error)
{
    g_autoptr(JsonNode) inventory = NULL;
    JsonObject *body;
    JsonArray  *tools;
    guint       n, i;

    inventory = http_request_sync (app, "GET", "/api/v1/bridge/tools",
                                    NULL, error);
    if (inventory == NULL)
        return FALSE;

    if (!JSON_NODE_HOLDS_OBJECT (inventory))
    {
        g_set_error_literal (error, G_IO_ERROR, G_IO_ERROR_FAILED,
                             "expected JSON object from /bridge/tools");
        return FALSE;
    }
    body = json_node_get_object (inventory);
    if (!json_object_has_member (body, "tools"))
    {
        g_set_error_literal (error, G_IO_ERROR, G_IO_ERROR_FAILED,
                             "missing 'tools' member in response");
        return FALSE;
    }
    tools = json_object_get_array_member (body, "tools");
    n = json_array_get_length (tools);

    for (i = 0; i < n; i++)
    {
        JsonObject *t = json_array_get_object_element (tools, i);
        const gchar *qname;
        const gchar *desc = NULL;
        g_autoptr(McpTool) tool = NULL;

        if (t == NULL || !json_object_has_member (t, "name"))
            continue;
        qname = json_object_get_string_member (t, "name");
        if (json_object_has_member (t, "description"))
            desc = json_object_get_string_member (t, "description");

        tool = mcp_tool_new (qname, desc != NULL ? desc : "");

        if (json_object_has_member (t, "input_schema"))
        {
            JsonNode *sn = json_object_get_member (t, "input_schema");
            if (sn != NULL && JSON_NODE_HOLDS_OBJECT (sn))
                mcp_tool_set_input_schema (tool, sn);
        }

        mcp_server_add_tool (app->server, tool, forward_tool_call,
                              app, NULL);
        g_info ("registered %s", qname);
    }
    g_info ("libreclaw-bridge-mcp: %u tool(s) registered", n);
    return TRUE;
}

/* ── arg parsing + main ───────────────────────────────────────────── */

int
main (int argc, char **argv)
{
    g_autoptr(GError) error = NULL;
    g_autoptr(GOptionContext) opts = NULL;
    App app = { 0 };
    gchar *api_url   = NULL;
    gchar *token     = NULL;
    gchar *token_env = NULL;
    g_autoptr(McpStdioTransport) transport = NULL;

    /*
     * GOption converts argv from the locale encoding, and GLib reads
     * that encoding from the C runtime locale -- which stays "C", i.e.
     * ASCII, until somebody calls setlocale().  Nobody did, so any
     * argument containing an em dash, a curly quote, an accent or an
     * emoji was rejected outright with "Invalid byte sequence in
     * conversion input", no matter how correct $LANG was.
     *
     * LC_NUMERIC is deliberately pinned back to "C".  A locale that
     * writes decimals with a comma would otherwise reach every "%f" we
     * format, which is not a trade worth making to fix argv parsing.
     */
    setlocale(LC_ALL, "");
    setlocale(LC_NUMERIC, "C");

    GOptionEntry entries[] = {
        { "api-url",   'u', 0, G_OPTION_ARG_STRING, &api_url,
          "libreclaw REST API base URL (default http://127.0.0.1:8081)",
          "URL" },
        { "token",     't', 0, G_OPTION_ARG_STRING, &token,
          "bearer token (inline — visible in `ps`; prefer --token-env)",
          "TOKEN" },
        { "token-env", 'e', 0, G_OPTION_ARG_STRING, &token_env,
          "env var holding the bearer token (default LIBRECLAW_BRIDGE_TOKEN)",
          "NAME" },
        { NULL }
    };

    opts = g_option_context_new ("- libreclaw bridge MCP shim");
    g_option_context_add_main_entries (opts, entries, NULL);
    if (!g_option_context_parse (opts, &argc, &argv, &error))
    {
        g_printerr ("libreclaw-bridge-mcp: %s\n", error->message);
        return 2;
    }

    app.api_url = api_url ? api_url : g_strdup ("http://127.0.0.1:8081");
    if (token != NULL)
    {
        app.token = token;
    }
    else
    {
        const gchar *env = g_getenv (token_env ? token_env
                                                : "LIBRECLAW_BRIDGE_TOKEN");
        if (env == NULL || env[0] == '\0')
        {
            g_printerr ("libreclaw-bridge-mcp: no token — set $%s or pass --token\n",
                        token_env ? token_env : "LIBRECLAW_BRIDGE_TOKEN");
            return 2;
        }
        app.token = g_strdup (env);
    }

    app.session = soup_session_new ();
    app.server  = mcp_server_new ("libreclaw-bridge-mcp", "0.21.0");

    if (!register_remote_tools (&app, &error))
    {
        g_printerr ("libreclaw-bridge-mcp: tool enumeration failed: %s\n",
                    error->message);
        return 1;
    }

    transport = mcp_stdio_transport_new ();
    mcp_server_set_transport (app.server, MCP_TRANSPORT (transport));
    mcp_server_start_async (app.server, NULL, NULL, NULL);

    app.loop = g_main_loop_new (NULL, FALSE);
    g_main_loop_run (app.loop);

    g_main_loop_unref (app.loop);
    g_object_unref (app.server);
    g_object_unref (app.session);
    g_free (app.api_url);
    g_free (app.token);
    g_free (token_env);
    return 0;
}
