/*
 * main.c - libreclaw_client CLI binary
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * A command-line client for the LibreClaw REST API.
 *
 * Usage:
 *   libreclaw_client [options] <command> [command-options]
 *
 * Global options:
 *   -u, --url URL      Base URL (default: $LIBRECLAW_API_URL or http://127.0.0.1:8081)
 *   -k, --key KEY      API key (default: $LIBRECLAW_API_KEY)
 *   -j, --json         Raw JSON output (no pretty-printing)
 *   -V, --version      Print version and exit
 *
 * The `mcp` subcommand starts an stdio MCP server that exposes LibreClaw
 * API endpoints as MCP tools, allowing AI assistants to interact with
 * the running LibreClaw instance directly.
 */

#include "lc-client.h"

#include "mcp.h"

#include <glib.h>
#include <json-glib/json-glib.h>
#include <stdio.h>
#include <locale.h>
#include <stdlib.h>
#include <string.h>

/* ===================================================================== */
/* Version                                                                */
/* ===================================================================== */

#define CLIENT_VERSION "1.0.0"

/* ===================================================================== */
/* Global state                                                           */
/* ===================================================================== */

static gchar    *opt_url     = NULL;
static gchar    *opt_key     = NULL;
static gboolean  opt_json    = FALSE;
static gboolean  opt_version = FALSE;

/* Config file defaults (~/.libreclaw/client.yaml) */
static gchar    *cfg_url         = NULL;
static gchar    *cfg_key         = NULL;
static gchar    *cfg_alias       = NULL;
static gchar    *cfg_reply_alias = NULL;

static GOptionEntry global_entries[] = {
    {
        "url", 'u', 0, G_OPTION_ARG_STRING, &opt_url,
        "Base URL of the LibreClaw API server", "URL"
    },
    {
        "key", 'k', 0, G_OPTION_ARG_STRING, &opt_key,
        "API bearer token", "KEY"
    },
    {
        "json", 'j', 0, G_OPTION_ARG_NONE, &opt_json,
        "Output raw JSON", NULL
    },
    {
        "version", 'V', 0, G_OPTION_ARG_NONE, &opt_version,
        "Print version and exit", NULL
    },
    { NULL }
};

/* ===================================================================== */
/* Output helpers                                                         */
/* ===================================================================== */

static void
print_json (JsonNode *node)
{
    g_autoptr(JsonGenerator) gen = json_generator_new ();
    g_autofree gchar        *str = NULL;

    if (!opt_json)
        json_generator_set_pretty (gen, TRUE);

    json_generator_set_root (gen, node);
    str = json_generator_to_data (gen, NULL);
    g_print ("%s\n", str);
}

static void
print_error (GError *error)
{
    g_printerr ("error: %s\n", error ? error->message : "unknown error");
}

/* ===================================================================== */
/* Config file loader                                                     */
/* ===================================================================== */

/*
 * Reads ~/.libreclaw/client.yaml (flat key: value format).
 * Populates cfg_url, cfg_key, cfg_alias, cfg_reply_alias.
 *
 * Format example:
 *   # LibreClaw client config
 *   url: http://localhost:8081
 *   key: mysecretkey
 *   alias: dm
 *   reply_alias: dm
 *
 * Only flat key: value lines are supported. Complex YAML is ignored.
 * Lines starting with '#' are treated as comments.
 * Values are stripped of leading/trailing whitespace and optional quotes.
 */
static void
load_client_config (void)
{
    g_autofree gchar *path     = NULL;
    g_autofree gchar *contents = NULL;
    gchar           **lines;
    gint              i;

    path = g_build_filename (g_get_home_dir (), ".libreclaw", "client.yaml", NULL);
    if (!g_file_get_contents (path, &contents, NULL, NULL))
        return;

    lines = g_strsplit (contents, "\n", -1);
    for (i = 0; lines[i] != NULL; i++) {
        gchar *line  = g_strstrip (lines[i]);
        gchar *colon;
        gchar *kstr;
        gchar *vstr;
        gsize  vlen;

        if (line[0] == '#' || line[0] == '\0')
            continue;

        colon = strchr (line, ':');
        if (colon == NULL)
            continue;

        *colon = '\0';
        kstr = g_strstrip (line);
        vstr = g_strstrip (colon + 1);

        /* Strip optional surrounding quotes from value */
        vlen = strlen (vstr);
        if (vlen >= 2
            && ((vstr[0] == '"'  && vstr[vlen - 1] == '"')
             || (vstr[0] == '\'' && vstr[vlen - 1] == '\''))) {
            vstr[vlen - 1] = '\0';
            vstr++;
        }

        if (vstr[0] == '\0')
            continue;

        if (g_str_equal (kstr, "url") && cfg_url == NULL)
            cfg_url = g_strdup (vstr);
        else if (g_str_equal (kstr, "key") && cfg_key == NULL)
            cfg_key = g_strdup (vstr);
        else if (g_str_equal (kstr, "alias") && cfg_alias == NULL)
            cfg_alias = g_strdup (vstr);
        else if ((g_str_equal (kstr, "reply_alias")
               || g_str_equal (kstr, "reply-alias"))
              && cfg_reply_alias == NULL)
            cfg_reply_alias = g_strdup (vstr);
    }
    g_strfreev (lines);
}

/* ===================================================================== */
/* Client factory                                                         */
/* ===================================================================== */

static LcClient *
make_client (void)
{
    const gchar *url = opt_url;
    const gchar *key = opt_key;

    if (url == NULL)
        url = g_getenv ("LIBRECLAW_API_URL");
    if (url == NULL)
        url = cfg_url;
    if (url == NULL)
        url = "http://127.0.0.1:8081";

    if (key == NULL)
        key = g_getenv ("LIBRECLAW_API_KEY");
    if (key == NULL)
        key = cfg_key;

    return lc_client_new (url, key);
}

/* ===================================================================== */
/* Subcommands                                                            */
/* ===================================================================== */

static int
cmd_health (int argc, char **argv)
{
    g_autoptr(LcClient)  client = make_client ();
    g_autoptr(JsonNode)  node   = NULL;
    g_autoptr(GError)    error  = NULL;
    GOptionContext      *ctx;
    GError              *oerr   = NULL;

    ctx = g_option_context_new ("- server liveness probe");
    g_option_context_set_summary (ctx,
        "Returns HTTP 200 if the server process is alive and responding.\n"
        "Does not check AI providers or database connectivity.");
    g_option_context_set_description (ctx,
        "Examples:\n"
        "  libreclaw_client health\n"
        "  libreclaw_client -u http://myserver:8483 -k APIKEY health\n");
    if (!g_option_context_parse (ctx, &argc, &argv, &oerr)) {
        g_printerr ("health: %s\n", oerr->message);
        g_error_free (oerr);
        g_option_context_free (ctx);
        return 1;
    }
    g_option_context_free (ctx);

    node = lc_client_health (client, &error);
    if (node == NULL) { print_error (error); return 1; }
    print_json (node);
    return 0;
}

static int
cmd_ready (int argc, char **argv)
{
    g_autoptr(LcClient)  client = make_client ();
    g_autoptr(JsonNode)  node   = NULL;
    g_autoptr(GError)    error  = NULL;
    GOptionContext      *ctx;
    GError              *oerr   = NULL;

    ctx = g_option_context_new ("- server readiness probe");
    g_option_context_set_summary (ctx,
        "Returns HTTP 200 when the server is fully initialised and ready to\n"
        "accept requests (channels connected, AI providers configured, etc).");
    g_option_context_set_description (ctx,
        "Examples:\n"
        "  libreclaw_client ready\n"
        "  libreclaw_client -u http://myserver:8483 -k APIKEY ready\n");
    if (!g_option_context_parse (ctx, &argc, &argv, &oerr)) {
        g_printerr ("ready: %s\n", oerr->message);
        g_error_free (oerr);
        g_option_context_free (ctx);
        return 1;
    }
    g_option_context_free (ctx);

    node = lc_client_ready (client, &error);
    if (node == NULL) { print_error (error); return 1; }
    print_json (node);
    return 0;
}

static int
cmd_status (int argc, char **argv)
{
    g_autoptr(LcClient)  client = make_client ();
    g_autoptr(JsonNode)  node   = NULL;
    g_autoptr(GError)    error  = NULL;
    GOptionContext      *ctx;
    GError              *oerr   = NULL;

    ctx = g_option_context_new ("- instance overview");
    g_option_context_set_summary (ctx,
        "Returns a summary of the running LibreClaw instance: version,\n"
        "uptime, channels, active sessions, and configured AI providers.");
    g_option_context_set_description (ctx,
        "Examples:\n"
        "  libreclaw_client status\n"
        "  libreclaw_client -j status   # raw JSON\n");
    if (!g_option_context_parse (ctx, &argc, &argv, &oerr)) {
        g_printerr ("status: %s\n", oerr->message);
        g_error_free (oerr);
        g_option_context_free (ctx);
        return 1;
    }
    g_option_context_free (ctx);

    node = lc_client_get_status (client, &error);
    if (node == NULL) { print_error (error); return 1; }
    print_json (node);
    return 0;
}

static int
cmd_stats (int argc, char **argv)
{
    g_autoptr(LcClient)  client = make_client ();
    g_autoptr(JsonNode)  node   = NULL;
    g_autoptr(GError)    error  = NULL;
    GOptionContext      *ctx;
    GError              *oerr   = NULL;

    ctx = g_option_context_new ("- detailed statistics");
    g_option_context_set_summary (ctx,
        "Returns detailed runtime statistics: session counts, message\n"
        "throughput, channel health, database usage, and more.");
    g_option_context_set_description (ctx,
        "Examples:\n"
        "  libreclaw_client stats\n"
        "  libreclaw_client -j stats   # raw JSON for scripting\n");
    if (!g_option_context_parse (ctx, &argc, &argv, &oerr)) {
        g_printerr ("stats: %s\n", oerr->message);
        g_error_free (oerr);
        g_option_context_free (ctx);
        return 1;
    }
    g_option_context_free (ctx);

    node = lc_client_get_stats (client, &error);
    if (node == NULL) { print_error (error); return 1; }
    print_json (node);
    return 0;
}

static int
cmd_channels (int argc, char **argv)
{
    g_autoptr(LcClient)  client = make_client ();
    g_autoptr(JsonNode)  node   = NULL;
    g_autoptr(GError)    error  = NULL;
    GOptionContext      *ctx;
    GError              *oerr   = NULL;

    ctx = g_option_context_new ("- list channels");
    g_option_context_set_summary (ctx,
        "Lists all configured communication channels (Matrix rooms, webhooks,\n"
        "local channels, etc.) with their IDs and connection status.");
    g_option_context_set_description (ctx,
        "Examples:\n"
        "  libreclaw_client channels\n"
        "  libreclaw_client -j channels | jq '.[].id'\n");
    if (!g_option_context_parse (ctx, &argc, &argv, &oerr)) {
        g_printerr ("channels: %s\n", oerr->message);
        g_error_free (oerr);
        g_option_context_free (ctx);
        return 1;
    }
    g_option_context_free (ctx);

    node = lc_client_list_channels (client, &error);
    if (node == NULL) { print_error (error); return 1; }
    print_json (node);
    return 0;
}

static int
cmd_sessions (int argc, char **argv)
{
    g_autoptr(LcClient)  client = make_client ();
    g_autoptr(JsonNode)  node   = NULL;
    g_autoptr(GError)    error  = NULL;
    GOptionContext      *ctx;
    GError              *oerr   = NULL;

    ctx = g_option_context_new ("- list active AI sessions");
    g_option_context_set_summary (ctx,
        "Lists all active AI conversation sessions. Each session corresponds\n"
        "to a channel+room combination and holds conversation history.");
    g_option_context_set_description (ctx,
        "Examples:\n"
        "  libreclaw_client sessions\n"
        "  libreclaw_client -j sessions | jq 'keys'\n");
    if (!g_option_context_parse (ctx, &argc, &argv, &oerr)) {
        g_printerr ("sessions: %s\n", oerr->message);
        g_error_free (oerr);
        g_option_context_free (ctx);
        return 1;
    }
    g_option_context_free (ctx);

    node = lc_client_list_sessions (client, &error);
    if (node == NULL) { print_error (error); return 1; }
    print_json (node);
    return 0;
}

static int
cmd_session (int argc, char **argv)
{
    g_autoptr(LcClient)  client = make_client ();
    g_autoptr(JsonNode)  node   = NULL;
    g_autoptr(GError)    error  = NULL;
    GOptionContext      *ctx;
    GError              *oerr   = NULL;

    ctx = g_option_context_new ("<key> - get session detail");
    g_option_context_set_summary (ctx,
        "Fetches the full detail of a single AI session by its key.\n"
        "Session keys are in the form 'channel:room' (use 'sessions' to list them).");
    g_option_context_set_description (ctx,
        "Examples:\n"
        "  libreclaw_client sessions                    # find keys first\n"
        "  libreclaw_client session matrix:!abc:srv.com\n");
    if (!g_option_context_parse (ctx, &argc, &argv, &oerr)) {
        g_printerr ("session: %s\n", oerr->message);
        g_error_free (oerr);
        g_option_context_free (ctx);
        return 1;
    }
    g_option_context_free (ctx);

    if (argc < 2) {
        g_printerr ("session: missing required argument <key>\n"
                    "Run 'libreclaw_client session --help' for usage.\n");
        return 1;
    }

    node = lc_client_get_session (client, argv[1], &error);
    if (node == NULL) { print_error (error); return 1; }
    print_json (node);
    return 0;
}

static int
cmd_session_clear (int argc, char **argv)
{
    g_autoptr(LcClient)  client = make_client ();
    g_autoptr(GError)    error  = NULL;
    GOptionContext      *ctx;
    GError              *oerr   = NULL;

    ctx = g_option_context_new ("<key> - archive session history");
    g_option_context_set_summary (ctx,
        "Clears the conversation history for the given session, starting\n"
        "the AI with a clean slate on the next message.");
    g_option_context_set_description (ctx,
        "Examples:\n"
        "  libreclaw_client sessions                       # find session keys\n"
        "  libreclaw_client session-clear matrix:!abc:srv\n");
    if (!g_option_context_parse (ctx, &argc, &argv, &oerr)) {
        g_printerr ("session-clear: %s\n", oerr->message);
        g_error_free (oerr);
        g_option_context_free (ctx);
        return 1;
    }
    g_option_context_free (ctx);

    if (argc < 2) {
        g_printerr ("session-clear: missing required argument <key>\n"
                    "Run 'libreclaw_client session-clear --help' for usage.\n");
        return 1;
    }

    if (!lc_client_delete_session_history (client, argv[1], &error)) {
        print_error (error);
        return 1;
    }

    g_print ("archived\n");
    return 0;
}

static int
cmd_messages (int argc, char **argv)
{
    g_autoptr(LcClient)  client = make_client ();
    g_autoptr(JsonNode)  node   = NULL;
    g_autoptr(GError)    error  = NULL;
    GOptionContext      *ctx;
    GError              *oerr   = NULL;

    ctx = g_option_context_new ("- list in-flight messages");
    g_option_context_set_summary (ctx,
        "Lists messages currently being processed by the server\n"
        "(queued, in-progress, or recently completed).");
    g_option_context_set_description (ctx,
        "Examples:\n"
        "  libreclaw_client messages\n");
    if (!g_option_context_parse (ctx, &argc, &argv, &oerr)) {
        g_printerr ("messages: %s\n", oerr->message);
        g_error_free (oerr);
        g_option_context_free (ctx);
        return 1;
    }
    g_option_context_free (ctx);

    node = lc_client_list_messages (client, &error);
    if (node == NULL) { print_error (error); return 1; }
    print_json (node);
    return 0;
}

static int
cmd_cron (int argc, char **argv)
{
    g_autoptr(LcClient)  client = make_client ();
    g_autoptr(JsonNode)  node   = NULL;
    g_autoptr(GError)    error  = NULL;
    GOptionContext      *ctx;
    GError              *oerr   = NULL;

    ctx = g_option_context_new ("- list cron jobs");
    g_option_context_set_summary (ctx,
        "Lists all configured cron jobs: names, schedules, last run\n"
        "time, and last run result.");
    g_option_context_set_description (ctx,
        "Examples:\n"
        "  libreclaw_client cron\n"
        "  libreclaw_client -j cron | jq '.[].name'\n");
    if (!g_option_context_parse (ctx, &argc, &argv, &oerr)) {
        g_printerr ("cron: %s\n", oerr->message);
        g_error_free (oerr);
        g_option_context_free (ctx);
        return 1;
    }
    g_option_context_free (ctx);

    node = lc_client_list_cron_jobs (client, &error);
    if (node == NULL) { print_error (error); return 1; }
    print_json (node);
    return 0;
}

static int
cmd_cron_run (int argc, char **argv)
{
    g_autoptr(LcClient)  client = make_client ();
    g_autoptr(GError)    error  = NULL;
    GOptionContext      *ctx;
    GError              *oerr   = NULL;

    ctx = g_option_context_new ("<name> - trigger a cron job immediately");
    g_option_context_set_summary (ctx,
        "Runs the named cron job right now, regardless of its schedule.\n"
        "Use 'cron' to list available job names.");
    g_option_context_set_description (ctx,
        "Examples:\n"
        "  libreclaw_client cron              # list job names first\n"
        "  libreclaw_client cron-run heartbeat\n"
        "  libreclaw_client cron-run daily-summary\n");
    if (!g_option_context_parse (ctx, &argc, &argv, &oerr)) {
        g_printerr ("cron-run: %s\n", oerr->message);
        g_error_free (oerr);
        g_option_context_free (ctx);
        return 1;
    }
    g_option_context_free (ctx);

    if (argc < 2) {
        g_printerr ("cron-run: missing required argument <name>\n"
                    "Run 'libreclaw_client cron-run --help' for usage.\n");
        return 1;
    }

    if (!lc_client_run_cron_job (client, argv[1], &error)) {
        print_error (error);
        return 1;
    }

    g_print ("triggered\n");
    return 0;
}

static int
cmd_aliases (int argc, char **argv)
{
    g_autoptr(LcClient)  client = make_client ();
    g_autoptr(JsonNode)  node   = NULL;
    g_autoptr(GError)    error  = NULL;
    GOptionContext      *ctx;
    GError              *oerr   = NULL;

    ctx = g_option_context_new ("- list all aliases");
    g_option_context_set_summary (ctx,
        "Lists all defined channel aliases. An alias maps a short name to\n"
        "a channel+room pair, making it easier to reference channels in\n"
        "send/inject/broadcast commands.");
    g_option_context_set_description (ctx,
        "Examples:\n"
        "  libreclaw_client aliases\n"
        "  libreclaw_client -j aliases | jq 'keys'\n");
    if (!g_option_context_parse (ctx, &argc, &argv, &oerr)) {
        g_printerr ("aliases: %s\n", oerr->message);
        g_error_free (oerr);
        g_option_context_free (ctx);
        return 1;
    }
    g_option_context_free (ctx);

    node = lc_client_list_aliases (client, &error);
    if (node == NULL) { print_error (error); return 1; }
    print_json (node);
    return 0;
}

static int
cmd_alias (int argc, char **argv)
{
    g_autoptr(LcClient)  client = make_client ();
    g_autoptr(JsonNode)  node   = NULL;
    g_autoptr(GError)    error  = NULL;
    GOptionContext      *ctx;
    GError              *oerr   = NULL;

    ctx = g_option_context_new ("<name> - get alias detail");
    g_option_context_set_summary (ctx,
        "Fetches the channel+room mapping for a single alias by name.\n"
        "Use 'aliases' to see all defined alias names.");
    g_option_context_set_description (ctx,
        "Examples:\n"
        "  libreclaw_client aliases        # list all names first\n"
        "  libreclaw_client alias dm\n"
        "  libreclaw_client alias alerts\n");
    if (!g_option_context_parse (ctx, &argc, &argv, &oerr)) {
        g_printerr ("alias: %s\n", oerr->message);
        g_error_free (oerr);
        g_option_context_free (ctx);
        return 1;
    }
    g_option_context_free (ctx);

    if (argc < 2) {
        g_printerr ("alias: missing required argument <name>\n"
                    "Run 'libreclaw_client alias --help' for usage.\n");
        return 1;
    }

    node = lc_client_get_alias (client, argv[1], &error);
    if (node == NULL) { print_error (error); return 1; }
    print_json (node);
    return 0;
}

static int
cmd_alias_create (int argc, char **argv)
{
    g_autoptr(LcClient)  client  = make_client ();
    g_autoptr(GError)    error   = NULL;
    gchar               *name    = NULL;
    gchar               *channel = NULL;
    gchar               *room    = NULL;

    GOptionEntry entries[] = {
        { "name",    'n', 0, G_OPTION_ARG_STRING, &name,    "Alias name",    "NAME"    },
        { "channel", 'c', 0, G_OPTION_ARG_STRING, &channel, "Channel ID",    "CHANNEL" },
        { "room",    'r', 0, G_OPTION_ARG_STRING, &room,    "Room ID",       "ROOM"    },
        { NULL }
    };
    GOptionContext *ctx   = g_option_context_new ("- create a channel alias");
    GError         *oerr = NULL;

    (void)argc; (void)argv;

    g_option_context_set_summary (ctx,
        "Creates a new alias that maps a short name to a channel+room pair.\n"
        "Aliases make it easier to reference channels in send/inject commands.");
    g_option_context_set_description (ctx,
        "Examples:\n"
        "  libreclaw_client alias-create --name dm --channel matrix --room '!abc:srv'\n"
        "  libreclaw_client alias-create --name alerts --channel webhook\n");
    g_option_context_add_main_entries (ctx, entries, NULL);

    if (!g_option_context_parse (ctx, &argc, &argv, &oerr)) {
        g_printerr ("alias-create: %s\n", oerr->message);
        g_error_free (oerr);
        g_option_context_free (ctx);
        return 1;
    }
    g_option_context_free (ctx);

    if (name == NULL) {
        g_printerr ("alias-create: --name is required\n");
        return 1;
    }

    if (!lc_client_create_alias (client, name, channel, room, &error)) {
        print_error (error);
        g_free (name); g_free (channel); g_free (room);
        return 1;
    }

    g_print ("created\n");
    g_free (name); g_free (channel); g_free (room);
    return 0;
}

static int
cmd_alias_update (int argc, char **argv)
{
    g_autoptr(LcClient)  client  = make_client ();
    g_autoptr(GError)    error   = NULL;
    gchar               *channel = NULL;
    gchar               *room    = NULL;

    GOptionEntry entries[] = {
        { "channel", 'c', 0, G_OPTION_ARG_STRING, &channel, "New channel ID", "CHANNEL" },
        { "room",    'r', 0, G_OPTION_ARG_STRING, &room,    "New room ID",    "ROOM"    },
        { NULL }
    };
    GOptionContext *ctx   = g_option_context_new ("<name> - update an alias");
    GError         *oerr = NULL;

    g_option_context_set_summary (ctx,
        "Updates the channel and/or room for an existing alias.\n"
        "Only the fields you specify are changed.");
    g_option_context_set_description (ctx,
        "Examples:\n"
        "  libreclaw_client alias-update dm --room '!newroom:srv'\n"
        "  libreclaw_client alias-update alerts --channel webhook2\n");
    g_option_context_add_main_entries (ctx, entries, NULL);

    if (!g_option_context_parse (ctx, &argc, &argv, &oerr)) {
        g_printerr ("alias-update: %s\n", oerr->message);
        g_error_free (oerr);
        g_option_context_free (ctx);
        return 1;
    }
    g_option_context_free (ctx);

    if (argc < 2) {
        g_printerr ("alias-update: missing required argument <name>\n"
                    "Run 'libreclaw_client alias-update --help' for usage.\n");
        return 1;
    }

    if (!lc_client_update_alias (client, argv[1], channel, room, &error)) {
        print_error (error);
        g_free (channel); g_free (room);
        return 1;
    }

    g_print ("updated\n");
    g_free (channel); g_free (room);
    return 0;
}

static int
cmd_alias_delete (int argc, char **argv)
{
    g_autoptr(LcClient)  client = make_client ();
    g_autoptr(GError)    error  = NULL;
    GOptionContext      *ctx;
    GError              *oerr   = NULL;

    ctx = g_option_context_new ("<name> - delete an alias");
    g_option_context_set_summary (ctx,
        "Permanently removes an alias. Does not affect the underlying channel.");
    g_option_context_set_description (ctx,
        "Examples:\n"
        "  libreclaw_client aliases           # list names first\n"
        "  libreclaw_client alias-delete dm\n");
    if (!g_option_context_parse (ctx, &argc, &argv, &oerr)) {
        g_printerr ("alias-delete: %s\n", oerr->message);
        g_error_free (oerr);
        g_option_context_free (ctx);
        return 1;
    }
    g_option_context_free (ctx);

    if (argc < 2) {
        g_printerr ("alias-delete: missing required argument <name>\n"
                    "Run 'libreclaw_client alias-delete --help' for usage.\n");
        return 1;
    }

    if (!lc_client_delete_alias (client, argv[1], &error)) {
        print_error (error);
        return 1;
    }

    g_print ("deleted\n");
    return 0;
}

static int
cmd_send (int argc, char **argv)
{
    g_autoptr(LcClient)  client  = make_client ();
    g_autoptr(GError)    error   = NULL;
    gchar               *alias   = NULL;
    gchar               *channel = NULL;
    gchar               *room    = NULL;
    gchar               *message = NULL;
    gchar               *send_at = NULL;

    GOptionEntry entries[] = {
        { "alias",   'a', 0, G_OPTION_ARG_STRING, &alias,   "Alias name",       "ALIAS"   },
        { "channel", 'c', 0, G_OPTION_ARG_STRING, &channel, "Channel ID",       "CHANNEL" },
        { "room",    'r', 0, G_OPTION_ARG_STRING, &room,    "Room ID",          "ROOM"    },
        { "message", 'm', 0, G_OPTION_ARG_STRING, &message, "Message to send",  "TEXT"    },
        { "send-at", 0,   0, G_OPTION_ARG_STRING, &send_at, "Schedule (ISO 8601)", "TIME" },
        { NULL }
    };
    GOptionContext *ctx   = g_option_context_new ("- send a message to a channel");
    GError         *oerr = NULL;

    (void)argc; (void)argv;

    g_option_context_set_summary (ctx,
        "Sends a plain text message to a channel. Specify the destination\n"
        "using --alias (recommended) or --channel + --room.\n"
        "Use --send-at to schedule delivery at a future time (ISO 8601).");
    g_option_context_set_description (ctx,
        "Examples:\n"
        "  libreclaw_client send --alias dm --message 'Hello!'\n"
        "  libreclaw_client send --alias dm -m 'Hello!'    # -m shorthand\n"
        "  libreclaw_client send --alias dm -m 'Scheduled' --send-at 2026-03-01T09:00:00Z\n"
        "  libreclaw_client send --channel matrix --room '!abc:srv' -m 'Hi'\n");
    g_option_context_add_main_entries (ctx, entries, NULL);

    if (!g_option_context_parse (ctx, &argc, &argv, &oerr)) {
        g_printerr ("send: %s\n", oerr->message);
        g_error_free (oerr);
        g_option_context_free (ctx);
        return 1;
    }
    g_option_context_free (ctx);

    if (message == NULL && argc >= 1)
        message = g_strdup (argv[0]);

    /* Apply config file defaults when not specified on CLI */
    if (alias == NULL && channel == NULL && cfg_alias != NULL)
        alias = g_strdup (cfg_alias);

    if (message == NULL) {
        g_printerr ("send: --message is required\n");
        g_free (alias); g_free (channel); g_free (room); g_free (send_at);
        return 1;
    }

    if (!lc_client_send (client, alias, channel, room, message, send_at, &error)) {
        print_error (error);
        g_free (alias); g_free (channel); g_free (room);
        g_free (message); g_free (send_at);
        return 1;
    }

    g_print ("sent\n");
    g_free (alias); g_free (channel); g_free (room);
    g_free (message); g_free (send_at);
    return 0;
}

static int
cmd_broadcast (int argc, char **argv)
{
    g_autoptr(LcClient)  client  = make_client ();
    g_autoptr(JsonNode)  node    = NULL;
    g_autoptr(GError)    error   = NULL;
    gchar               *message = NULL;
    gchar              **al_list = NULL;
    const gchar *const  *aliases;

    GOptionEntry entries[] = {
        { "message", 'm', 0, G_OPTION_ARG_STRING,       &message, "Message to broadcast", "TEXT"    },
        { "alias",   'a', 0, G_OPTION_ARG_STRING_ARRAY, &al_list, "Alias (repeat for multiple)", "ALIAS" },
        { NULL }
    };
    GOptionContext *ctx   = g_option_context_new ("- broadcast a message to multiple aliases");
    GError         *oerr = NULL;

    (void)argc; (void)argv;

    g_option_context_set_summary (ctx,
        "Sends the same message to multiple channel aliases simultaneously.\n"
        "Repeat --alias for each destination.");
    g_option_context_set_description (ctx,
        "Examples:\n"
        "  libreclaw_client broadcast -m 'Maintenance at 9PM' --alias dm --alias alerts\n"
        "  libreclaw_client broadcast --message 'Done!' -a dm -a ops -a logs\n");
    g_option_context_add_main_entries (ctx, entries, NULL);

    if (!g_option_context_parse (ctx, &argc, &argv, &oerr)) {
        g_printerr ("broadcast: %s\n", oerr->message);
        g_error_free (oerr);
        g_option_context_free (ctx);
        return 1;
    }
    g_option_context_free (ctx);

    /* Apply config alias when no --alias given on CLI */
    if (al_list == NULL && cfg_alias != NULL) {
        al_list    = g_new0 (gchar *, 2);
        al_list[0] = g_strdup (cfg_alias);
        al_list[1] = NULL;
    }

    if (message == NULL || al_list == NULL) {
        g_printerr ("broadcast: --message and at least one --alias are required\n");
        g_free (message); g_strfreev (al_list);
        return 1;
    }

    aliases = (const gchar *const *) al_list;
    node    = lc_client_broadcast (client, message, aliases, &error);
    g_free (message);
    g_strfreev (al_list);

    if (node == NULL) { print_error (error); return 1; }
    print_json (node);
    return 0;
}

static int
cmd_inject (int argc, char **argv)
{
    g_autoptr(LcClient)  client      = make_client ();
    g_autoptr(JsonNode)  node        = NULL;
    g_autoptr(GError)    error       = NULL;
    gchar               *alias       = NULL;
    gchar               *channel     = NULL;
    gchar               *room        = NULL;
    gchar               *message     = NULL;
    gchar               *sender      = NULL;
    gchar               *reply_alias = NULL;

    GOptionEntry entries[] = {
        { "alias",       'a', 0, G_OPTION_ARG_STRING, &alias,       "Alias name",                       "ALIAS"  },
        { "channel",     'c', 0, G_OPTION_ARG_STRING, &channel,     "Channel ID",                       "CHAN"   },
        { "room",        'r', 0, G_OPTION_ARG_STRING, &room,        "Room ID",                          "ROOM"   },
        { "message",     'm', 0, G_OPTION_ARG_STRING, &message,     "Message to inject",                "TEXT"   },
        { "sender",      's', 0, G_OPTION_ARG_STRING, &sender,      "Sender identity",                  "SENDER" },
        { "reply-alias", 'R', 0, G_OPTION_ARG_STRING, &reply_alias, "Alias to route AI reply back to",  "ALIAS"  },
        { NULL }
    };
    GOptionContext *ctx   = g_option_context_new ("- inject a message for AI processing");
    GError         *oerr = NULL;

    (void)argc; (void)argv;

    g_option_context_set_summary (ctx,
        "Injects a message into an AI session for processing. The AI's response\n"
        "is returned in the HTTP reply (synchronous) unless --reply-alias is set,\n"
        "in which case the server responds 202 immediately and routes the AI reply\n"
        "to the specified channel when ready.");
    g_option_context_set_description (ctx,
        "Examples:\n"
        "  # Synchronous: get AI reply back in the terminal\n"
        "  libreclaw_client inject --alias dm --message 'What is 2+2?'\n\n"
        "  # Fire-and-forget: AI reply goes to the 'dm' channel\n"
        "  libreclaw_client inject --alias dm -m 'Hello' --reply-alias dm\n\n"
        "  # Inject as a custom sender\n"
        "  libreclaw_client inject --alias dm -m 'Hi' --sender 'cronbot'\n");
    g_option_context_add_main_entries (ctx, entries, NULL);

    if (!g_option_context_parse (ctx, &argc, &argv, &oerr)) {
        g_printerr ("inject: %s\n", oerr->message);
        g_error_free (oerr);
        g_option_context_free (ctx);
        return 1;
    }
    g_option_context_free (ctx);

    /* Apply config file defaults when not specified on CLI */
    if (alias == NULL && channel == NULL && cfg_alias != NULL)
        alias = g_strdup (cfg_alias);
    if (reply_alias == NULL && cfg_reply_alias != NULL)
        reply_alias = g_strdup (cfg_reply_alias);

    if (message == NULL) {
        g_printerr ("inject: --message is required\n");
        g_free (alias); g_free (channel); g_free (room); g_free (sender); g_free (reply_alias);
        return 1;
    }

    node = lc_client_inject (client, alias, channel, room, message, sender, reply_alias, &error);
    g_free (alias); g_free (channel); g_free (room); g_free (message); g_free (sender); g_free (reply_alias);

    if (node == NULL) { print_error (error); return 1; }
    print_json (node);
    return 0;
}

static int
cmd_metrics (int argc, char **argv)
{
    g_autoptr(LcClient)  client  = make_client ();
    g_autoptr(GError)    error   = NULL;
    g_autofree gchar    *metrics = NULL;
    GOptionContext      *ctx;
    GError              *oerr    = NULL;

    ctx = g_option_context_new ("- Prometheus metrics");
    g_option_context_set_summary (ctx,
        "Returns Prometheus-format metrics for scraping by a monitoring stack.\n"
        "Output is plain text (not JSON), compatible with /metrics endpoints.");
    g_option_context_set_description (ctx,
        "Examples:\n"
        "  libreclaw_client metrics\n"
        "  libreclaw_client metrics | grep libreclaw_messages\n");
    if (!g_option_context_parse (ctx, &argc, &argv, &oerr)) {
        g_printerr ("metrics: %s\n", oerr->message);
        g_error_free (oerr);
        g_option_context_free (ctx);
        return 1;
    }
    g_option_context_free (ctx);

    metrics = lc_client_get_metrics (client, &error);
    if (metrics == NULL) { print_error (error); return 1; }
    g_print ("%s", metrics);
    return 0;
}

static int
cmd_reload (int argc, char **argv)
{
    g_autoptr(LcClient)  client = make_client ();
    g_autoptr(GError)    error  = NULL;
    GOptionContext      *ctx;
    GError              *oerr   = NULL;

    ctx = g_option_context_new ("- hot-reload configuration");
    g_option_context_set_summary (ctx,
        "Signals the server to reload its YAML configuration file without\n"
        "restarting. Most settings take effect immediately.");
    g_option_context_set_description (ctx,
        "Examples:\n"
        "  libreclaw_client reload\n");
    if (!g_option_context_parse (ctx, &argc, &argv, &oerr)) {
        g_printerr ("reload: %s\n", oerr->message);
        g_error_free (oerr);
        g_option_context_free (ctx);
        return 1;
    }
    g_option_context_free (ctx);

    if (!lc_client_reload (client, &error)) {
        print_error (error);
        return 1;
    }

    g_print ("reloaded\n");
    return 0;
}

static int
cmd_typing (int argc, char **argv)
{
    g_autoptr(LcClient)  client = make_client ();
    g_autoptr(GError)    error  = NULL;
    GOptionContext      *ctx;
    GError              *oerr   = NULL;

    ctx = g_option_context_new ("<alias> - send typing indicator");
    g_option_context_set_summary (ctx,
        "Sends a 'is typing...' indicator to the channel identified by the\n"
        "given alias. Useful for signalling activity before a slow response.");
    g_option_context_set_description (ctx,
        "Examples:\n"
        "  libreclaw_client typing dm\n"
        "  libreclaw_client typing alerts\n");
    if (!g_option_context_parse (ctx, &argc, &argv, &oerr)) {
        g_printerr ("typing: %s\n", oerr->message);
        g_error_free (oerr);
        g_option_context_free (ctx);
        return 1;
    }
    g_option_context_free (ctx);

    if (argc < 2) {
        g_printerr ("typing: missing required argument <alias>\n"
                    "Run 'libreclaw_client typing --help' for usage.\n");
        return 1;
    }

    if (!lc_client_set_typing (client, argv[1], TRUE, &error)) {
        print_error (error);
        return 1;
    }

    g_print ("ok\n");
    return 0;
}

/* ===================================================================== */
/* Events subcommand                                                      */
/* ===================================================================== */

static void
on_sse_event (const gchar *event_type,
               const gchar *data,
               gpointer     user_data)
{
    (void)user_data;

    if (opt_json) {
        g_print ("{\"event\":\"%s\",\"data\":%s}\n", event_type, data);
    } else {
        g_print ("event: %s\ndata:  %s\n\n", event_type, data);
    }
    fflush (stdout);
}

static int
cmd_events (int argc, char **argv)
{
    g_autoptr(LcClient)      client      = make_client ();
    g_autoptr(GCancellable)  cancellable = g_cancellable_new ();
    g_autoptr(GError)        error       = NULL;
    GOptionContext          *ctx;
    GError                  *oerr        = NULL;

    ctx = g_option_context_new ("- stream real-time events (SSE)");
    g_option_context_set_summary (ctx,
        "Opens a Server-Sent Events (SSE) stream and prints events as they\n"
        "arrive. Press Ctrl-C to stop. Useful for debugging message flow.");
    g_option_context_set_description (ctx,
        "Examples:\n"
        "  libreclaw_client events\n"
        "  libreclaw_client -j events   # raw JSON per event\n");
    if (!g_option_context_parse (ctx, &argc, &argv, &oerr)) {
        g_printerr ("events: %s\n", oerr->message);
        g_error_free (oerr);
        g_option_context_free (ctx);
        return 1;
    }
    g_option_context_free (ctx);

    g_print ("# Connecting to event stream... (Ctrl-C to stop)\n");
    fflush (stdout);

    lc_client_stream_events (client, cancellable, on_sse_event, NULL, &error);

    if (error != NULL) {
        print_error (error);
        return 1;
    }

    return 0;
}

/* ===================================================================== */
/* MCP subcommand                                                         */
/* ===================================================================== */

/*
 * MCP tool handlers — each calls the synchronous LcClient API and returns
 * the result as a text content item in McpToolResult.
 *
 * user_data for all handlers is the LcClient*.
 */

/* Helper: serialise JsonNode to string */
static gchar *
node_to_str (JsonNode *node)
{
    g_autoptr(JsonGenerator) gen = json_generator_new ();
    json_generator_set_pretty (gen, TRUE);
    json_generator_set_root (gen, node);
    return json_generator_to_data (gen, NULL);
}

/* Helper: get string argument from JsonObject, or NULL */
static const gchar *
arg_str (JsonObject *args, const gchar *key)
{
    if (args == NULL || !json_object_has_member (args, key))
        return NULL;
    return json_object_get_string_member (args, key);
}

/* ------------------------------------------------------------------ */
/* Tool: get_status                                                    */
/* ------------------------------------------------------------------ */

static McpToolResult *
tool_get_status (McpServer   *server,
                  const gchar *name,
                  JsonObject  *args,
                  gpointer     user_data)
{
    LcClient      *client = LC_CLIENT (user_data);
    McpToolResult *result;
    GError        *error  = NULL;
    JsonNode      *node;

    (void)server; (void)name; (void)args;

    node = lc_client_get_status (client, &error);
    result = mcp_tool_result_new (node == NULL);

    if (node != NULL) {
        g_autofree gchar *str = node_to_str (node);
        mcp_tool_result_add_text (result, str);
        json_node_unref (node);
    } else {
        mcp_tool_result_add_text (result, error ? error->message : "error");
        g_clear_error (&error);
    }

    return result;
}

/* ------------------------------------------------------------------ */
/* Tool: get_stats                                                     */
/* ------------------------------------------------------------------ */

static McpToolResult *
tool_get_stats (McpServer   *server,
                 const gchar *name,
                 JsonObject  *args,
                 gpointer     user_data)
{
    LcClient      *client = LC_CLIENT (user_data);
    McpToolResult *result;
    GError        *error  = NULL;
    JsonNode      *node;

    (void)server; (void)name; (void)args;

    node   = lc_client_get_stats (client, &error);
    result = mcp_tool_result_new (node == NULL);

    if (node != NULL) {
        g_autofree gchar *str = node_to_str (node);
        mcp_tool_result_add_text (result, str);
        json_node_unref (node);
    } else {
        mcp_tool_result_add_text (result, error ? error->message : "error");
        g_clear_error (&error);
    }

    return result;
}

/* ------------------------------------------------------------------ */
/* Tool: list_sessions                                                 */
/* ------------------------------------------------------------------ */

static McpToolResult *
tool_list_sessions (McpServer   *server,
                     const gchar *name,
                     JsonObject  *args,
                     gpointer     user_data)
{
    LcClient      *client = LC_CLIENT (user_data);
    McpToolResult *result;
    GError        *error  = NULL;
    JsonNode      *node;

    (void)server; (void)name; (void)args;

    node   = lc_client_list_sessions (client, &error);
    result = mcp_tool_result_new (node == NULL);

    if (node != NULL) {
        g_autofree gchar *str = node_to_str (node);
        mcp_tool_result_add_text (result, str);
        json_node_unref (node);
    } else {
        mcp_tool_result_add_text (result, error ? error->message : "error");
        g_clear_error (&error);
    }

    return result;
}

/* ------------------------------------------------------------------ */
/* Tool: list_aliases                                                  */
/* ------------------------------------------------------------------ */

static McpToolResult *
tool_list_aliases (McpServer   *server,
                    const gchar *name,
                    JsonObject  *args,
                    gpointer     user_data)
{
    LcClient      *client = LC_CLIENT (user_data);
    McpToolResult *result;
    GError        *error  = NULL;
    JsonNode      *node;

    (void)server; (void)name; (void)args;

    node   = lc_client_list_aliases (client, &error);
    result = mcp_tool_result_new (node == NULL);

    if (node != NULL) {
        g_autofree gchar *str = node_to_str (node);
        mcp_tool_result_add_text (result, str);
        json_node_unref (node);
    } else {
        mcp_tool_result_add_text (result, error ? error->message : "error");
        g_clear_error (&error);
    }

    return result;
}

/* ------------------------------------------------------------------ */
/* Tool: list_channels                                                 */
/* ------------------------------------------------------------------ */

static McpToolResult *
tool_list_channels (McpServer   *server,
                     const gchar *name,
                     JsonObject  *args,
                     gpointer     user_data)
{
    LcClient      *client = LC_CLIENT (user_data);
    McpToolResult *result;
    GError        *error  = NULL;
    JsonNode      *node;

    (void)server; (void)name; (void)args;

    node   = lc_client_list_channels (client, &error);
    result = mcp_tool_result_new (node == NULL);

    if (node != NULL) {
        g_autofree gchar *str = node_to_str (node);
        mcp_tool_result_add_text (result, str);
        json_node_unref (node);
    } else {
        mcp_tool_result_add_text (result, error ? error->message : "error");
        g_clear_error (&error);
    }

    return result;
}

/* ------------------------------------------------------------------ */
/* Tool: send_message                                                  */
/* ------------------------------------------------------------------ */

static McpToolResult *
tool_send_message (McpServer   *server,
                    const gchar *name,
                    JsonObject  *args,
                    gpointer     user_data)
{
    LcClient      *client  = LC_CLIENT (user_data);
    McpToolResult *result;
    GError        *error   = NULL;
    const gchar   *alias   = arg_str (args, "alias");
    const gchar   *channel = arg_str (args, "channel");
    const gchar   *room    = arg_str (args, "room");
    const gchar   *message = arg_str (args, "message");
    const gchar   *send_at = arg_str (args, "send_at");
    gboolean       ok;

    (void)server; (void)name;

    if (message == NULL) {
        result = mcp_tool_result_new (TRUE);
        mcp_tool_result_add_text (result, "message is required");
        return result;
    }

    ok     = lc_client_send (client, alias, channel, room, message, send_at, &error);
    result = mcp_tool_result_new (!ok);
    mcp_tool_result_add_text (result,
                               ok ? "sent" : (error ? error->message : "error"));
    g_clear_error (&error);

    return result;
}

/* ------------------------------------------------------------------ */
/* Tool: inject_message                                                */
/* ------------------------------------------------------------------ */

static McpToolResult *
tool_inject_message (McpServer   *server,
                      const gchar *name,
                      JsonObject  *args,
                      gpointer     user_data)
{
    LcClient      *client  = LC_CLIENT (user_data);
    McpToolResult *result;
    GError        *error   = NULL;
    const gchar   *alias   = arg_str (args, "alias");
    const gchar   *channel = arg_str (args, "channel");
    const gchar   *room    = arg_str (args, "room");
    const gchar   *message = arg_str (args, "message");
    const gchar   *sender  = arg_str (args, "sender");
    JsonNode      *node;

    (void)server; (void)name;

    if (message == NULL) {
        result = mcp_tool_result_new (TRUE);
        mcp_tool_result_add_text (result, "message is required");
        return result;
    }

    node   = lc_client_inject (client, alias, channel, room, message, sender, NULL, &error);
    result = mcp_tool_result_new (node == NULL);

    if (node != NULL) {
        g_autofree gchar *str = node_to_str (node);
        mcp_tool_result_add_text (result, str);
        json_node_unref (node);
    } else {
        mcp_tool_result_add_text (result, error ? error->message : "error");
        g_clear_error (&error);
    }

    return result;
}

/* ------------------------------------------------------------------ */
/* Tool: run_cron_job                                                  */
/* ------------------------------------------------------------------ */

static McpToolResult *
tool_run_cron_job (McpServer   *server,
                    const gchar *name,
                    JsonObject  *args,
                    gpointer     user_data)
{
    LcClient      *client = LC_CLIENT (user_data);
    McpToolResult *result;
    GError        *error  = NULL;
    const gchar   *job    = arg_str (args, "name");
    gboolean       ok;

    (void)server; (void)name;

    if (job == NULL) {
        result = mcp_tool_result_new (TRUE);
        mcp_tool_result_add_text (result, "name is required");
        return result;
    }

    ok     = lc_client_run_cron_job (client, job, &error);
    result = mcp_tool_result_new (!ok);
    mcp_tool_result_add_text (result,
                               ok ? "triggered" : (error ? error->message : "error"));
    g_clear_error (&error);

    return result;
}

/* ------------------------------------------------------------------ */
/* Tools: subagent (Since 0.24.0)                                      */
/* ------------------------------------------------------------------ */

/* Shared tail: render a JsonNode result or the error text. */
static McpToolResult *
subagent_json_result (JsonNode *node, GError *error)
{
    McpToolResult *result;

    result = mcp_tool_result_new (node == NULL);

    if (node != NULL) {
        g_autofree gchar *str = node_to_str (node);
        mcp_tool_result_add_text (result, str);
        json_node_unref (node);
    } else {
        mcp_tool_result_add_text (result, error ? error->message : "error");
    }
    g_clear_error (&error);

    return result;
}

static McpToolResult *
tool_subagent_list (McpServer   *server,
                     const gchar *name,
                     JsonObject  *args,
                     gpointer     user_data)
{
    LcClient *client = LC_CLIENT (user_data);
    GError   *error  = NULL;

    (void)server; (void)name; (void)args;

    return subagent_json_result (
        lc_client_list_subagent_jobs (client, &error), error);
}

static McpToolResult *
tool_subagent_status (McpServer   *server,
                       const gchar *name,
                       JsonObject  *args,
                       gpointer     user_data)
{
    LcClient      *client = LC_CLIENT (user_data);
    GError        *error  = NULL;
    const gchar   *job_id = arg_str (args, "id");
    McpToolResult *result;

    (void)server; (void)name;

    if (job_id == NULL) {
        result = mcp_tool_result_new (TRUE);
        mcp_tool_result_add_text (result, "id is required");
        return result;
    }

    return subagent_json_result (
        lc_client_get_subagent_job (client, job_id, &error), error);
}

static McpToolResult *
tool_subagent_dispatch (McpServer   *server,
                         const gchar *name,
                         JsonObject  *args,
                         gpointer     user_data)
{
    LcClient      *client  = LC_CLIENT (user_data);
    GError        *error   = NULL;
    const gchar   *command = arg_str (args, "command");
    McpToolResult *result;

    (void)server; (void)name;

    if (command == NULL) {
        result = mcp_tool_result_new (TRUE);
        mcp_tool_result_add_text (result, "command is required");
        return result;
    }

    return subagent_json_result (
        lc_client_dispatch_subagent (client, command,
                                      arg_str (args, "label"),
                                      arg_str (args, "channel"),
                                      arg_str (args, "room"),
                                      arg_str (args, "thread"),
                                      arg_str (args, "session_key"),
                                      &error),
        error);
}

static McpToolResult *
tool_subagent_reap (McpServer   *server,
                     const gchar *name,
                     JsonObject  *args,
                     gpointer     user_data)
{
    LcClient *client = LC_CLIENT (user_data);
    GError   *error  = NULL;

    (void)server; (void)name; (void)args;

    return subagent_json_result (
        lc_client_reap_subagent_jobs (client, &error), error);
}

/* ------------------------------------------------------------------ */
/* Tool: clear_session_history                                         */
/* ------------------------------------------------------------------ */

static McpToolResult *
tool_clear_session_history (McpServer   *server,
                              const gchar *name,
                              JsonObject  *args,
                              gpointer     user_data)
{
    LcClient      *client = LC_CLIENT (user_data);
    McpToolResult *result;
    GError        *error  = NULL;
    const gchar   *key    = arg_str (args, "key");
    gboolean       ok;

    (void)server; (void)name;

    if (key == NULL) {
        result = mcp_tool_result_new (TRUE);
        mcp_tool_result_add_text (result, "key is required");
        return result;
    }

    ok     = lc_client_delete_session_history (client, key, &error);
    result = mcp_tool_result_new (!ok);
    mcp_tool_result_add_text (result,
                               ok ? "archived" : (error ? error->message : "error"));
    g_clear_error (&error);

    return result;
}

/* ------------------------------------------------------------------ */
/* Tool: reload_config                                                 */
/* ------------------------------------------------------------------ */

static McpToolResult *
tool_reload_config (McpServer   *server,
                     const gchar *name,
                     JsonObject  *args,
                     gpointer     user_data)
{
    LcClient      *client = LC_CLIENT (user_data);
    McpToolResult *result;
    GError        *error  = NULL;
    gboolean       ok;

    (void)server; (void)name; (void)args;

    ok     = lc_client_reload (client, &error);
    result = mcp_tool_result_new (!ok);
    mcp_tool_result_add_text (result,
                               ok ? "reloaded" : (error ? error->message : "error"));
    g_clear_error (&error);

    return result;
}

/* ------------------------------------------------------------------ */
/* Schema builder helper                                               */
/* ------------------------------------------------------------------ */

static JsonNode *
make_schema (const gchar *first_name, ...)
{
    g_autoptr(JsonBuilder) builder = NULL;
    va_list args;
    const gchar *pname;

    builder = json_builder_new ();
    json_builder_begin_object (builder);
    json_builder_set_member_name (builder, "type");
    json_builder_add_string_value (builder, "object");
    json_builder_set_member_name (builder, "properties");
    json_builder_begin_object (builder);

    va_start (args, first_name);
    pname = first_name;
    while (pname != NULL) {
        const gchar *desc     = va_arg (args, const gchar *);
        gboolean     required = va_arg (args, gboolean);

        (void)required; /* Used for required array below */

        json_builder_set_member_name (builder, pname);
        json_builder_begin_object (builder);
        json_builder_set_member_name (builder, "type");
        json_builder_add_string_value (builder, "string");
        json_builder_set_member_name (builder, "description");
        json_builder_add_string_value (builder, desc);
        json_builder_end_object (builder);

        pname = va_arg (args, const gchar *);
    }
    va_end (args);

    json_builder_end_object (builder); /* properties */

    /* Build required array (second pass) */
    json_builder_set_member_name (builder, "required");
    json_builder_begin_array (builder);
    va_start (args, first_name);
    pname = first_name;
    while (pname != NULL) {
        const gchar *desc     = va_arg (args, const gchar *);
        gboolean     required = va_arg (args, gboolean);

        (void)desc;
        if (required)
            json_builder_add_string_value (builder, pname);

        pname = va_arg (args, const gchar *);
    }
    va_end (args);
    json_builder_end_array (builder);

    json_builder_end_object (builder);
    return json_builder_get_root (builder);
}

/* ------------------------------------------------------------------ */
/* No-property schema helper                                           */
/* ------------------------------------------------------------------ */

static JsonNode *
make_empty_schema (void)
{
    g_autoptr(JsonBuilder) builder = json_builder_new ();

    json_builder_begin_object (builder);
    json_builder_set_member_name (builder, "type");
    json_builder_add_string_value (builder, "object");
    json_builder_set_member_name (builder, "properties");
    json_builder_begin_object (builder);
    json_builder_end_object (builder);
    json_builder_end_object (builder);

    return json_builder_get_root (builder);
}

/* ------------------------------------------------------------------ */
/* MCP subcommand entry point                                          */
/* ------------------------------------------------------------------ */

static int
cmd_mcp (int argc, char **argv)
{
    g_autoptr(LcClient)         client    = make_client ();
    g_autoptr(McpServer)        server    = NULL;
    g_autoptr(McpStdioTransport) transport = NULL;
    g_autoptr(McpTool)          tool      = NULL;
    g_autoptr(JsonNode)         schema    = NULL;
    g_autoptr(GError)           error     = NULL;
    GOptionContext              *ctx;
    GError                      *oerr     = NULL;

    ctx = g_option_context_new ("- start MCP stdio server");
    g_option_context_set_summary (ctx,
        "Starts a Model Context Protocol (MCP) server over stdio, exposing\n"
        "LibreClaw API endpoints as MCP tools. Designed to be used as a\n"
        "subprocess by AI assistants (Claude, Cursor, etc.).");
    g_option_context_set_description (ctx,
        "Tools exposed:\n"
        "  get_status, get_stats, list_sessions, list_aliases, list_channels,\n"
        "  send_message, inject_message, run_cron_job,\n"
        "  subagent_list, subagent_status, subagent_dispatch, subagent_reap,\n"
        "  clear_session_history, reload_config\n\n"
        "Examples:\n"
        "  libreclaw_client mcp                    # run interactively\n"
        "  # In Claude desktop config (mcpServers):\n"
        "  #   command: libreclaw_client\n"
        "  #   args: [\"-u\", \"http://...\", \"-k\", \"KEY\", \"mcp\"]\n");
    if (!g_option_context_parse (ctx, &argc, &argv, &oerr)) {
        g_printerr ("mcp: %s\n", oerr->message);
        g_error_free (oerr);
        g_option_context_free (ctx);
        return 1;
    }
    g_option_context_free (ctx);

    server = mcp_server_new ("libreclaw-mcp", "1.0.0");
    mcp_server_set_instructions (server,
        "LibreClaw API bridge. Use these tools to interact with a running "
        "LibreClaw instance: send messages, inspect sessions, manage aliases, "
        "trigger cron jobs, and more. All operations require the server to be "
        "reachable at the configured URL with a valid API key.");

    /* ---- get_status ---- */
    tool   = mcp_tool_new ("get_status", "Get overview of the running LibreClaw instance");
    schema = make_empty_schema ();
    mcp_tool_set_input_schema (tool, schema);
    mcp_server_add_tool (server, tool, tool_get_status, client, NULL);
    g_clear_object (&tool);
    g_clear_pointer (&schema, json_node_unref);

    /* ---- get_stats ---- */
    tool   = mcp_tool_new ("get_stats", "Get detailed statistics (sessions, channels, messages, database)");
    schema = make_empty_schema ();
    mcp_tool_set_input_schema (tool, schema);
    mcp_server_add_tool (server, tool, tool_get_stats, client, NULL);
    g_clear_object (&tool);
    g_clear_pointer (&schema, json_node_unref);

    /* ---- list_sessions ---- */
    tool   = mcp_tool_new ("list_sessions", "List all active AI sessions");
    schema = make_empty_schema ();
    mcp_tool_set_input_schema (tool, schema);
    mcp_server_add_tool (server, tool, tool_list_sessions, client, NULL);
    g_clear_object (&tool);
    g_clear_pointer (&schema, json_node_unref);

    /* ---- list_aliases ---- */
    tool   = mcp_tool_new ("list_aliases", "List all configured channel aliases");
    schema = make_empty_schema ();
    mcp_tool_set_input_schema (tool, schema);
    mcp_server_add_tool (server, tool, tool_list_aliases, client, NULL);
    g_clear_object (&tool);
    g_clear_pointer (&schema, json_node_unref);

    /* ---- list_channels ---- */
    tool   = mcp_tool_new ("list_channels", "List all channels and their connection state");
    schema = make_empty_schema ();
    mcp_tool_set_input_schema (tool, schema);
    mcp_server_add_tool (server, tool, tool_list_channels, client, NULL);
    g_clear_object (&tool);
    g_clear_pointer (&schema, json_node_unref);

    /* ---- send_message ---- */
    tool   = mcp_tool_new ("send_message",
                            "Send a message to a channel via alias or explicit channel+room. "
                            "Provide either 'alias' or ('channel' + 'room'). "
                            "Optional 'send_at' (ISO 8601) schedules delivery.");
    schema = make_schema (
        "alias",   "Named channel alias (use instead of channel+room)", FALSE,
        "channel", "Channel ID (e.g. 'matrix')",                        FALSE,
        "room",    "Room ID (e.g. '!roomid:server.com')",               FALSE,
        "message", "The message text to send",                          TRUE,
        "send_at", "Optional ISO 8601 timestamp to schedule delivery",  FALSE,
        NULL);
    mcp_tool_set_input_schema (tool, schema);
    mcp_server_add_tool (server, tool, tool_send_message, client, NULL);
    g_clear_object (&tool);
    g_clear_pointer (&schema, json_node_unref);

    /* ---- inject_message ---- */
    tool   = mcp_tool_new ("inject_message",
                            "Submit a message for AI processing. The AI response is returned. "
                            "Provide either 'alias' or ('channel' + 'room').");
    schema = make_schema (
        "alias",   "Named channel alias",                               FALSE,
        "channel", "Channel ID",                                        FALSE,
        "room",    "Room ID",                                           FALSE,
        "message", "The message to process",                            TRUE,
        "sender",  "Sender identity (optional)",                        FALSE,
        NULL);
    mcp_tool_set_input_schema (tool, schema);
    mcp_server_add_tool (server, tool, tool_inject_message, client, NULL);
    g_clear_object (&tool);
    g_clear_pointer (&schema, json_node_unref);

    /* ---- run_cron_job ---- */
    tool   = mcp_tool_new ("run_cron_job", "Manually trigger a named cron job");
    schema = make_schema (
        "name", "Name of the cron job to trigger", TRUE,
        NULL);
    mcp_tool_set_input_schema (tool, schema);
    mcp_server_add_tool (server, tool, tool_run_cron_job, client, NULL);
    g_clear_object (&tool);
    g_clear_pointer (&schema, json_node_unref);

    /* ---- subagent_list ---- */
    tool   = mcp_tool_new ("subagent_list",
                            "List background subagent jobs and their status");
    mcp_server_add_tool (server, tool, tool_subagent_list, client, NULL);
    g_clear_object (&tool);

    /* ---- subagent_status ---- */
    tool   = mcp_tool_new ("subagent_status",
                            "Get one subagent job's status and captured output");
    schema = make_schema (
        "id", "Job id returned by subagent_dispatch", TRUE,
        NULL);
    mcp_tool_set_input_schema (tool, schema);
    mcp_server_add_tool (server, tool, tool_subagent_status, client, NULL);
    g_clear_object (&tool);
    g_clear_pointer (&schema, json_node_unref);

    /* ---- subagent_dispatch ---- */
    tool   = mcp_tool_new ("subagent_dispatch",
                            "Run a shell command as a detached background job "
                            "that survives the current reply. Returns a job id "
                            "immediately; the result is delivered to the "
                            "originating channel when it finishes.");
    schema = make_schema (
        "command",     "Shell command to run on the LibreClaw host", TRUE,
        "label",       "Short human-readable description of the job", FALSE,
        "channel",     "Channel id to deliver the result to", FALSE,
        "room",        "Room id to deliver the result to", FALSE,
        "thread",      "Thread id to deliver the result to", FALSE,
        "session_key", "Session key requesting the job", FALSE,
        NULL);
    mcp_tool_set_input_schema (tool, schema);
    mcp_server_add_tool (server, tool, tool_subagent_dispatch, client, NULL);
    g_clear_object (&tool);
    g_clear_pointer (&schema, json_node_unref);

    /* ---- subagent_reap ---- */
    tool   = mcp_tool_new ("subagent_reap",
                            "Drop finished subagent jobs older than the "
                            "configured TTL");
    mcp_server_add_tool (server, tool, tool_subagent_reap, client, NULL);
    g_clear_object (&tool);

    /* ---- clear_session_history ---- */
    tool   = mcp_tool_new ("clear_session_history",
                            "Archive a session's conversation history. "
                            "The key is in format 'channel|room|user'.");
    schema = make_schema (
        "key", "Session key (e.g. 'matrix|!room:server|@user:server')", TRUE,
        NULL);
    mcp_tool_set_input_schema (tool, schema);
    mcp_server_add_tool (server, tool, tool_clear_session_history, client, NULL);
    g_clear_object (&tool);
    g_clear_pointer (&schema, json_node_unref);

    /* ---- reload_config ---- */
    tool   = mcp_tool_new ("reload_config", "Hot-reload the LibreClaw configuration file");
    schema = make_empty_schema ();
    mcp_tool_set_input_schema (tool, schema);
    mcp_server_add_tool (server, tool, tool_reload_config, client, NULL);
    g_clear_object (&tool);
    g_clear_pointer (&schema, json_node_unref);

    /* Set up stdio transport and run */
    transport = mcp_stdio_transport_new ();
    mcp_server_set_transport (server, MCP_TRANSPORT (transport));

    if (!mcp_server_run (server, &error)) {
        g_printerr ("mcp: server error: %s\n",
                    error ? error->message : "unknown");
        return 1;
    }

    return 0;
}

/* ===================================================================== */
/* Subcommand dispatch table                                              */
/* ===================================================================== */

typedef struct {
    const gchar *name;
    int        (*fn) (int argc, char **argv);
    const gchar *description;
} SubCommand;

static SubCommand subcommands[] = {
    { "health",         cmd_health,         "Liveness probe"                           },
    { "ready",          cmd_ready,          "Readiness probe"                          },
    { "status",         cmd_status,         "Instance overview"                        },
    { "stats",          cmd_stats,          "Detailed statistics"                      },
    { "channels",       cmd_channels,       "List channels"                            },
    { "sessions",       cmd_sessions,       "List active sessions"                     },
    { "session",        cmd_session,        "Get session detail <key>"                 },
    { "session-clear",  cmd_session_clear,  "Archive session history <key>"            },
    { "messages",       cmd_messages,       "List in-flight messages"                  },
    { "cron",           cmd_cron,           "List cron jobs"                           },
    { "cron-run",       cmd_cron_run,       "Trigger cron job <name>"                  },
    { "aliases",        cmd_aliases,        "List aliases"                             },
    { "alias",          cmd_alias,          "Get alias detail <name>"                  },
    { "alias-create",   cmd_alias_create,   "Create alias [--name N --channel C ...]"  },
    { "alias-update",   cmd_alias_update,   "Update alias <name> [--channel C ...]"    },
    { "alias-delete",   cmd_alias_delete,   "Delete alias <name>"                      },
    { "send",           cmd_send,           "Send message [--alias A --message M]"     },
    { "broadcast",      cmd_broadcast,      "Broadcast [--alias A -m M ...]"           },
    { "inject",         cmd_inject,         "Inject for AI [--alias A --message M]"    },
    { "metrics",        cmd_metrics,        "Prometheus metrics (plain text)"          },
    { "reload",         cmd_reload,         "Hot-reload configuration"                 },
    { "typing",         cmd_typing,         "Send typing indicator <alias>"            },
    { "events",         cmd_events,         "Stream real-time events (SSE)"            },
    { "mcp",            cmd_mcp,            "Start MCP stdio server"                   },
    { NULL }
};

static void
print_usage (void)
{
    size_t i;

    g_print ("Usage: libreclaw_client [options] <command> [command-options]\n\n");
    g_print ("Global options:\n");
    g_print ("  -u, --url URL    Base URL (default: $LIBRECLAW_API_URL or http://127.0.0.1:8081)\n");
    g_print ("  -k, --key KEY    API key  (default: $LIBRECLAW_API_KEY)\n");
    g_print ("  -j, --json       Raw JSON output\n");
    g_print ("  -V, --version    Print version\n\n");
    g_print ("Commands:\n");

    for (i = 0; subcommands[i].name != NULL; i++) {
        g_print ("  %-18s %s\n",
                 subcommands[i].name,
                 subcommands[i].description);
    }

    g_print ("\nExamples:\n");
    g_print ("  libreclaw_client status\n");
    g_print ("  libreclaw_client -u http://myserver:8483 -k APIKEY status\n");
    g_print ("  libreclaw_client send --alias dm --message 'Hello!'\n");
    g_print ("  libreclaw_client inject --alias dm -m 'Ask AI' --reply-alias dm\n");
    g_print ("  libreclaw_client broadcast -m 'Hi all' --alias dm --alias alerts\n");
    g_print ("\nRun 'libreclaw_client <command> --help' for per-command help.\n");
}

/* ===================================================================== */
/* main                                                                   */
/* ===================================================================== */

int
main (int argc, char *argv[])
{
    GOptionContext *ctx;
    GError         *error = NULL;
    gint            i;
    gint            sub_argc;
    gchar         **sub_argv;
    const gchar    *sub_name;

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

    /* Load ~/.libreclaw/client.yaml before parsing CLI args so that
     * CLI flags can override the config values. */
    load_client_config ();

    {
        GString *desc = g_string_new ("Commands:\n");
        gint     j;

        for (j = 0; subcommands[j].name != NULL; j++) {
            g_string_append_printf (desc, "  %-18s %s\n",
                                    subcommands[j].name,
                                    subcommands[j].description);
        }

        ctx = g_option_context_new ("<command> [command-options]");
        /* Disable built-in --help so it passes through to subcommands.
         * We handle --help/-h at the top level ourselves. */
        g_option_context_set_help_enabled (ctx, FALSE);
        g_option_context_set_ignore_unknown_options (ctx, TRUE);
        g_option_context_add_main_entries (ctx, global_entries, NULL);
        g_option_context_set_description (ctx, desc->str);
        g_string_free (desc, TRUE);
    }

    if (!g_option_context_parse (ctx, &argc, &argv, &error)) {
        g_printerr ("libreclaw_client: %s\n", error->message);
        g_error_free (error);
        g_option_context_free (ctx);
        return 1;
    }
    g_option_context_free (ctx);

    if (opt_version) {
        g_print ("libreclaw_client %s\n", CLIENT_VERSION);
        return 0;
    }

    /* No subcommand, or bare --help/-h → show top-level usage */
    if (argc < 2
        || g_str_equal (argv[1], "--help")
        || g_str_equal (argv[1], "-h")) {
        print_usage ();
        return (argc < 2) ? 1 : 0;
    }

    sub_name = argv[1];
    /* Pass argv+1 so the subcommand name becomes argv[0] for any
     * internal g_option_context_parse() — GOptionContext skips argv[0]
     * as the program name, so the first real option lands at argv[1]. */
    sub_argc = argc - 1;
    sub_argv = argv + 1;

    for (i = 0; subcommands[i].name != NULL; i++) {
        if (g_str_equal (sub_name, subcommands[i].name)) {
            return subcommands[i].fn (sub_argc, sub_argv);
        }
    }

    g_printerr ("libreclaw_client: unknown command '%s'\n", sub_name);
    g_printerr ("Run 'libreclaw_client --help' for a list of commands.\n");
    return 1;
}
