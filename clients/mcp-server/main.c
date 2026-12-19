/*
 * main.c - libreclaw-mcp-server: scoped MCP stdio server for LibreClaw
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of libreclaw.
 *
 *  ┌────────────────┐ stdio MCP ┌──────────────────────┐ HTTP/REST ┌───────────┐
 *  │ any MCP client │ ────────► │ libreclaw-mcp-server │ ────────► │ libreclaw │
 *  │ (claude-code,  │           │     (this binary)    │           │  /api/v1  │
 *  │  opencode, …)  │           └──────────────────────┘           └───────────┘
 *  └────────────────┘
 *
 * Exposes the LibreClaw REST surface as MCP tools, filtered by an
 * explicit allow/deny policy.  The policy exists because the tool set
 * is not uniformly safe: subagent_dispatch runs an arbitrary shell
 * command on the daemon host, and an MCP client wired up carelessly
 * should not inherit that by default.
 *
 * Default policy is therefore every read-only tool and nothing else.
 *
 * Since: 0.25.0
 */

#include "lc-mcp-tools.h"

#include <locale.h>
#include <stdlib.h>
#include <string.h>

#define DEFAULT_API_URL   "http://127.0.0.1:8081"
#define DEFAULT_TOKEN_ENV "LIBRECLAW_API_TOKEN"

/* Exit codes match clients/bridge-mcp: 2 usage, 1 runtime, 0 clean. */
#define EXIT_USAGE 2

/* ------------------------------------------------------------------ */
/* Policy                                                             */
/* ------------------------------------------------------------------ */

typedef enum {
    POLICY_READ_ONLY = 0,   /* no flags: read-only tools */
    POLICY_ALLOW_LIST,      /* --allow */
    POLICY_DENY_LIST,       /* --dont-allow (implies allow-all) */
    POLICY_ALLOW_ALL        /* --allow-all */
} PolicyMode;

/*
 * Flatten repeated and comma-separated occurrences into one list, so
 * `--allow a,b --allow c` and `--allow a --allow b --allow c` agree.
 */
static GPtrArray *
split_csv_list (gchar **raw)
{
    GPtrArray *out = g_ptr_array_new_with_free_func (g_free);
    gsize      i;

    for (i = 0; raw != NULL && raw[i] != NULL; i++) {
        g_auto(GStrv) parts = g_strsplit (raw[i], ",", -1);
        gsize         j;

        for (j = 0; parts[j] != NULL; j++) {
            gchar *trimmed = g_strstrip (g_strdup (parts[j]));

            if (trimmed[0] == '\0')
                g_free (trimmed);
            else
                g_ptr_array_add (out, trimmed);
        }
    }

    return out;
}

/*
 * Every token must name a tool or a category.  A typo is a usage error,
 * never a silent no-op: quietly ignoring an unmatched --dont-allow entry
 * would leave the tool it was meant to block exposed.
 */
static gboolean
validate_tokens (GPtrArray *tokens, const gchar *flag)
{
    const LcMcpToolDef *tools;
    gsize               n_tools;
    guint               i;
    gboolean            ok = TRUE;

    tools = lc_mcp_tools (&n_tools);

    for (i = 0; i < tokens->len; i++) {
        const gchar *tok = g_ptr_array_index (tokens, i);
        gboolean     found = FALSE;
        gsize        t;

        if (lc_mcp_category_from_name (tok, NULL))
            continue;

        for (t = 0; t < n_tools; t++) {
            if (g_ascii_strcasecmp (tok, tools[t].name) == 0) {
                found = TRUE;
                break;
            }
        }

        if (!found) {
            g_printerr ("libreclaw-mcp-server: %s: unknown tool or "
                        "category '%s'\n", flag, tok);
            ok = FALSE;
        }
    }

    return ok;
}

static gboolean
token_matches (GPtrArray *tokens, const LcMcpToolDef *def)
{
    guint i;

    for (i = 0; i < tokens->len; i++) {
        const gchar *tok = g_ptr_array_index (tokens, i);
        LcMcpCategory cat;

        if (g_ascii_strcasecmp (tok, def->name) == 0)
            return TRUE;

        if (lc_mcp_category_from_name (tok, &cat) && cat == def->category)
            return TRUE;
    }

    return FALSE;
}

static gboolean
tool_is_enabled (const LcMcpToolDef *def,
                 PolicyMode          mode,
                 GPtrArray          *allow,
                 GPtrArray          *deny)
{
    switch (mode) {
    case POLICY_ALLOW_ALL:  return TRUE;
    case POLICY_ALLOW_LIST: return token_matches (allow, def);
    case POLICY_DENY_LIST:  return !token_matches (deny, def);
    case POLICY_READ_ONLY:  break;
    }
    return def->read_only;
}

/* ------------------------------------------------------------------ */
/* --list-tools                                                       */
/* ------------------------------------------------------------------ */

static void
list_tools (PolicyMode mode, GPtrArray *allow, GPtrArray *deny)
{
    const LcMcpToolDef *tools;
    gsize               n, i;
    guint               enabled = 0;

    tools = lc_mcp_tools (&n);

    g_print ("%-26s %-10s %-9s %s\n",
             "TOOL", "CATEGORY", "ACCESS", "ENABLED");
    g_print ("%-26s %-10s %-9s %s\n",
             "--------------------------", "----------", "---------",
             "-------");

    for (i = 0; i < n; i++) {
        gboolean on = tool_is_enabled (&tools[i], mode, allow, deny);

        if (on)
            enabled++;

        g_print ("%-26s %-10s %-9s %s\n",
                 tools[i].name,
                 lc_mcp_category_name (tools[i].category),
                 tools[i].destructive ? "destruct"
                                      : (tools[i].read_only ? "read"
                                                            : "write"),
                 on ? "yes" : "no");
    }

    g_print ("\n%u of %" G_GSIZE_FORMAT " tools enabled under the current "
             "policy.\n", enabled, n);

    if (mode == POLICY_READ_ONLY) {
        g_print ("Default policy: read-only tools. Use --allow, "
                 "--dont-allow or --allow-all to widen it.\n");
    }
}

/* ------------------------------------------------------------------ */
/* Config                                                             */
/* ------------------------------------------------------------------ */

/*
 * ~/.libreclaw/client.yaml, same flat key: value format the client
 * binary reads.  Only url and key are meaningful here.
 */
static void
load_client_config (gchar **out_url, gchar **out_key)
{
    g_autofree gchar *path     = NULL;
    g_autofree gchar *contents = NULL;
    g_auto(GStrv)     lines    = NULL;
    gsize             i;

    path = g_build_filename (g_get_home_dir (), ".libreclaw",
                             "client.yaml", NULL);
    if (!g_file_get_contents (path, &contents, NULL, NULL))
        return;

    lines = g_strsplit (contents, "\n", -1);
    for (i = 0; lines[i] != NULL; i++) {
        gchar *line = g_strstrip (lines[i]);
        gchar *colon;
        gchar *value;
        gsize  vlen;

        if (line[0] == '\0' || line[0] == '#')
            continue;

        colon = strchr (line, ':');
        if (colon == NULL)
            continue;

        *colon = '\0';
        value  = g_strstrip (colon + 1);
        g_strstrip (line);

        /* strip one layer of matching quotes */
        vlen = strlen (value);
        if (vlen >= 2 &&
            ((value[0] == '"'  && value[vlen - 1] == '"') ||
             (value[0] == '\'' && value[vlen - 1] == '\''))) {
            value[vlen - 1] = '\0';
            value++;
        }

        if (g_str_equal (line, "url") && *out_url == NULL)
            *out_url = g_strdup (value);
        else if (g_str_equal (line, "key") && *out_key == NULL)
            *out_key = g_strdup (value);
    }
}

/* ------------------------------------------------------------------ */
/* main                                                               */
/* ------------------------------------------------------------------ */

int
main (int argc, char **argv)
{
    g_autoptr(GOptionContext)    opts      = NULL;
    g_autoptr(GError)            error     = NULL;
    g_autoptr(LcClient)          client    = NULL;
    g_autoptr(McpServer)         server    = NULL;
    g_autoptr(McpStdioTransport) transport = NULL;
    g_autoptr(GPtrArray)         allow     = NULL;
    g_autoptr(GPtrArray)         deny      = NULL;
    g_autofree gchar            *api_url   = NULL;
    g_autofree gchar            *token     = NULL;
    g_autofree gchar            *cfg_url   = NULL;
    g_autofree gchar            *cfg_key   = NULL;
    const LcMcpToolDef          *tools;
    gsize                        n_tools, i;
    guint                        registered = 0;
    PolicyMode                   mode;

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

    gchar    **allow_raw    = NULL;
    gchar    **deny_raw     = NULL;
    gboolean   allow_all    = FALSE;
    gboolean   want_list    = FALSE;
    gboolean   had_allow    = FALSE;
    gboolean   had_deny     = FALSE;
    gchar     *opt_url      = NULL;
    gchar     *opt_token    = NULL;
    gchar     *opt_tokenenv = NULL;

    GOptionEntry entries[] = {
        { "allow", 'a', 0, G_OPTION_ARG_STRING_ARRAY, &allow_raw,
          "Expose only these tools/categories (CSV, repeatable)", "LIST" },
        { "dont-allow", 'd', 0, G_OPTION_ARG_STRING_ARRAY, &deny_raw,
          "Expose everything except these tools/categories (CSV, repeatable)",
          "LIST" },
        { "allow-all", 0, 0, G_OPTION_ARG_NONE, &allow_all,
          "Expose every tool, including destructive ones", NULL },
        { "list-tools", 'l', 0, G_OPTION_ARG_NONE, &want_list,
          "Print the tool table and exit", NULL },
        { "api-url", 'u', 0, G_OPTION_ARG_STRING, &opt_url,
          "libreclaw REST base URL (default " DEFAULT_API_URL ")", "URL" },
        { "token", 't', 0, G_OPTION_ARG_STRING, &opt_token,
          "Bearer token inline (visible in `ps`; prefer --token-env)",
          "TOKEN" },
        { "token-env", 'e', 0, G_OPTION_ARG_STRING, &opt_tokenenv,
          "Env var holding the bearer token (default "
          DEFAULT_TOKEN_ENV ")", "NAME" },
        { NULL }
    };

    opts = g_option_context_new ("- scoped MCP stdio server for LibreClaw");
    g_option_context_add_main_entries (opts, entries, NULL);
    g_option_context_set_summary (opts,
        "Exposes the LibreClaw REST API as MCP tools over stdio.\n"
        "\n"
        "The default policy is every read-only tool and nothing else.\n"
        "Widen it deliberately: subagent_dispatch runs an arbitrary\n"
        "shell command on the daemon host.");
    g_option_context_set_description (opts,
        "Policy:\n"
        "  (no flags)          read-only tools only\n"
        "  --allow LIST        only these tools/categories\n"
        "  --dont-allow LIST   everything except these\n"
        "  --allow-all         everything, destructive included\n"
        "\n"
        "--allow and --dont-allow are mutually exclusive. Both accept\n"
        "tool names and category names interchangeably.\n"
        "\n"
        "Examples:\n"
        "  libreclaw-mcp-server --list-tools\n"
        "  libreclaw-mcp-server --allow status,costs,skills\n"
        "  libreclaw-mcp-server --dont-allow subagent,admin\n"
        "  libreclaw-mcp-server --allow-all --token-env "
        DEFAULT_TOKEN_ENV "\n");

    if (!g_option_context_parse (opts, &argc, &argv, &error)) {
        g_printerr ("libreclaw-mcp-server: %s\n", error->message);
        return EXIT_USAGE;
    }

    /* ---- Resolve the policy ---- */
    had_allow = (allow_raw != NULL);
    had_deny  = (deny_raw != NULL);

    allow = split_csv_list (allow_raw);
    deny  = split_csv_list (deny_raw);
    g_strfreev (allow_raw);
    g_strfreev (deny_raw);

    /*
     * Presence of the flag, not the length of the parsed list: `--allow ""`
     * must be a usage error rather than silently falling through to the
     * default policy. It fails closed either way, but a flag that was
     * passed and did nothing is worse than an error.
     */
    if (had_allow && had_deny) {
        g_printerr ("libreclaw-mcp-server: --allow and --dont-allow are "
                    "mutually exclusive\n");
        return EXIT_USAGE;
    }
    if (had_allow && allow_all) {
        g_printerr ("libreclaw-mcp-server: --allow and --allow-all are "
                    "mutually exclusive\n");
        return EXIT_USAGE;
    }
    if (had_allow && allow->len == 0) {
        g_printerr ("libreclaw-mcp-server: --allow given but empty\n");
        return EXIT_USAGE;
    }
    if (had_deny && deny->len == 0) {
        g_printerr ("libreclaw-mcp-server: --dont-allow given but empty\n");
        return EXIT_USAGE;
    }

    if (!validate_tokens (allow, "--allow") ||
        !validate_tokens (deny, "--dont-allow")) {
        g_printerr ("Run --list-tools to see valid names.\n");
        return EXIT_USAGE;
    }

    if (deny->len > 0)        mode = POLICY_DENY_LIST;
    else if (allow->len > 0)  mode = POLICY_ALLOW_LIST;
    else if (allow_all)       mode = POLICY_ALLOW_ALL;
    else                      mode = POLICY_READ_ONLY;

    /*
     * --list-tools writes to stdout, which becomes the JSON-RPC channel
     * the moment the stdio transport starts. Print and exit before any
     * transport exists.
     */
    if (want_list) {
        list_tools (mode, allow, deny);
        g_free (opt_url); g_free (opt_token); g_free (opt_tokenenv);
        return EXIT_SUCCESS;
    }

    /* ---- Resolve URL and token ---- */
    load_client_config (&cfg_url, &cfg_key);

    if (opt_url != NULL)                      api_url = g_strdup (opt_url);
    else if (g_getenv ("LIBRECLAW_API_URL"))  api_url = g_strdup (g_getenv ("LIBRECLAW_API_URL"));
    else if (cfg_url != NULL)                 api_url = g_strdup (cfg_url);
    else                                      api_url = g_strdup (DEFAULT_API_URL);

    if (opt_token != NULL) {
        token = g_strdup (opt_token);
    } else {
        const gchar *var = opt_tokenenv ? opt_tokenenv : DEFAULT_TOKEN_ENV;
        const gchar *env = g_getenv (var);

        if (env != NULL && env[0] != '\0')
            token = g_strdup (env);
        else if (g_getenv ("LIBRECLAW_API_KEY"))
            token = g_strdup (g_getenv ("LIBRECLAW_API_KEY"));
        else if (cfg_key != NULL)
            token = g_strdup (cfg_key);
    }

    g_free (opt_url); g_free (opt_token); g_free (opt_tokenenv);

    if (token == NULL) {
        g_printerr ("libreclaw-mcp-server: no API token. Pass --token, set "
                    "$%s, or put `key:` in ~/.libreclaw/client.yaml\n",
                    DEFAULT_TOKEN_ENV);
        return EXIT_USAGE;
    }

    /* ---- Build the server ---- */
    client = lc_client_new (api_url, token);
    server = mcp_server_new ("libreclaw-mcp-server", "0.25.0");

    mcp_server_set_instructions (server,
        "Tools for inspecting and driving a running LibreClaw instance: "
        "status and statistics, sessions, channels, cron jobs, aliases, "
        "skills and their activation history, token spend, background "
        "subagent jobs, and bridge-hosted tools. Which of these are "
        "present depends on the policy the server was started with; call "
        "tools/list to see what is actually available.");

    tools = lc_mcp_tools (&n_tools);

    for (i = 0; i < n_tools; i++) {
        const LcMcpToolDef  *def = &tools[i];
        g_autoptr(McpTool)   tool = NULL;
        g_autoptr(JsonNode)  schema = NULL;

        /*
         * Skip disabled tools rather than registering then removing:
         * mcp_server_add_tool() enables the tools capability as a side
         * effect, so registering something we intend to drop is both
         * wasted work and a needless capability mutation.
         */
        if (!tool_is_enabled (def, mode, allow, deny))
            continue;

        tool = mcp_tool_new (def->name, def->description);

        if (def->schema != NULL) {
            schema = def->schema ();
            mcp_tool_set_input_schema (tool, schema);
        }

        /* Publish the same classification the filter used, so clients
         * can reason about risk without re-deriving it. */
        mcp_tool_set_read_only_hint (tool, def->read_only);
        mcp_tool_set_destructive_hint (tool, def->destructive);

        if (def->deferred != NULL)
            mcp_server_add_deferred_tool (server, tool, def->deferred,
                                          client, NULL);
        else
            mcp_server_add_tool (server, tool, def->handler, client, NULL);
        registered++;
    }

    if (registered == 0) {
        g_printerr ("libreclaw-mcp-server: policy enabled no tools; "
                    "nothing to serve\n");
        return EXIT_USAGE;
    }

    /* stderr, never stdout — stdout is the JSON-RPC channel. */
    g_info ("libreclaw-mcp-server: %u of %" G_GSIZE_FORMAT
            " tool(s) registered against %s", registered, n_tools, api_url);

    transport = mcp_stdio_transport_new ();
    mcp_server_set_transport (server, MCP_TRANSPORT (transport));

    if (!mcp_server_run (server, &error)) {
        /*
         * An MCP client ends a session by closing our stdin. The transport
         * surfaces that as CONNECTION_CLOSED, which is a normal shutdown,
         * not a failure -- exiting non-zero on it makes every clean
         * disconnect look like a crash to whatever supervises us.
         */
        if (g_error_matches (error, MCP_ERROR, MCP_ERROR_CONNECTION_CLOSED))
            return EXIT_SUCCESS;

        g_printerr ("libreclaw-mcp-server: %s\n",
                    error ? error->message : "server error");
        return EXIT_FAILURE;
    }

    return EXIT_SUCCESS;
}
