/*
 * lc-audit.c - audit subcommand: query the audit log
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of libreclaw.
 */

#include "libreclaw.h"
#include "lc-audit.h"

#include <json-glib/json-glib.h>
#include <libpq-fe.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <yaml-glib.h>

/* ── CLI option variables ─────────────────────────────────── */

static gchar   *audit_config_path  = NULL;
static gchar   *audit_action       = NULL;
static gchar   *audit_channel      = NULL;
static gchar   *audit_sender       = NULL;
static gchar   *audit_since        = NULL;
static gint     audit_limit        = 50;
static gboolean audit_messages     = FALSE;
static gboolean audit_responses    = FALSE;

static GOptionEntry audit_entries[] = {
    {
        "config", 'c', 0, G_OPTION_ARG_FILENAME, &audit_config_path,
        "Path to configuration YAML file", "FILE"
    },
    {
        "action", 'a', 0, G_OPTION_ARG_STRING, &audit_action,
        "Filter by action type (e.g. message_received, command_executed)",
        "ACTION"
    },
    {
        "channel", 0, 0, G_OPTION_ARG_STRING, &audit_channel,
        "Filter by channel", "CHANNEL"
    },
    {
        "sender", 's', 0, G_OPTION_ARG_STRING, &audit_sender,
        "Filter by sender user ID", "SENDER"
    },
    {
        "since", 0, 0, G_OPTION_ARG_STRING, &audit_since,
        "Show entries after this date (ISO 8601: YYYY-MM-DD or "
        "YYYY-MM-DDTHH:MM:SS)", "DATE"
    },
    {
        "limit", 'n', 0, G_OPTION_ARG_INT, &audit_limit,
        "Maximum number of entries to show (default: 50)", "N"
    },
    {
        "messages", 0, 0, G_OPTION_ARG_NONE, &audit_messages,
        "Include inbound message bodies (message_received entries)", NULL
    },
    {
        "responses", 0, 0, G_OPTION_ARG_NONE, &audit_responses,
        "Include AI response bodies (ai_response_sent entries)", NULL
    },
    { NULL }
};

/* ── Helpers ──────────────────────────────────────────────── */

/**
 * parse_iso_date:
 * @date_str: an ISO 8601 date string (YYYY-MM-DD or YYYY-MM-DDTHH:MM:SS)
 *
 * Parses @date_str into a Unix timestamp. If only a date is given,
 * midnight UTC is assumed.
 *
 * Returns: Unix timestamp, or 0 on parse failure
 */
static gint64
parse_iso_date(const gchar *date_str)
{
    GDateTime *dt = NULL;
    GTimeZone *utc;
    gint64     result;

    if (date_str == NULL)
        return 0;

    utc = g_time_zone_new_utc();

    /* Try full datetime first (YYYY-MM-DDTHH:MM:SS) */
    dt = g_date_time_new_from_iso8601(date_str, utc);

    if (dt == NULL) {
        /* Try date-only (YYYY-MM-DD) -> midnight UTC */
        gint year = 0, month = 0, day = 0;

        if (sscanf(date_str, "%d-%d-%d", &year, &month, &day) == 3) {
            dt = g_date_time_new(utc, year, month, day, 0, 0, 0.0);
        }
    }

    g_time_zone_unref(utc);

    if (dt == NULL)
        return 0;

    result = g_date_time_to_unix(dt);
    g_date_time_unref(dt);

    return result;
}

/**
 * resolve_config_path:
 * @override: (nullable): explicit --config argument, or %NULL
 *
 * If @override is not %NULL, returns a duplicate of it.
 * Otherwise checks for the default ~/.libreclaw/config.yaml.
 *
 * Returns: (transfer full) (nullable): resolved path, or %NULL if
 *   no config was found
 */
gchar *
lc_audit_resolve_config_path(const gchar *override)
{
    g_autofree gchar *default_path = NULL;

    if (override != NULL)
        return g_strdup(override);

    default_path = g_build_filename(
        g_get_home_dir(), ".libreclaw", "config.yaml", NULL
    );

    if (g_file_test(default_path, G_FILE_TEST_EXISTS))
        return g_steal_pointer(&default_path);

    return NULL;
}

static gchar *
escape_connstr_value(const gchar *val)
{
    GString *out;

    if (val == NULL)
        return g_strdup("''");

    out = g_string_new("'");
    while (*val) {
        if (*val == '\'' || *val == '\\')
            g_string_append_c(out, '\\');
        g_string_append_c(out, *val);
        val++;
    }
    g_string_append_c(out, '\'');
    return g_string_free(out, FALSE);
}

static void
append_connstr_field(GString *connstr, const gchar *key, const gchar *val)
{
    if (val != NULL) {
        g_autofree gchar *ev = escape_connstr_value(val);
        g_string_append_printf(connstr, "%s=%s ", key, ev);
    }
}

/**
 * read_pg_connstr:
 * @path: path to YAML or JSON credentials file
 * @error: return location for #GError
 *
 * Reads a PostgreSQL credentials file and builds a libpq connection
 * string.
 *
 * Returns: (transfer full) (nullable): connection string
 */
static gchar *
read_pg_connstr(const gchar *path, GError **error)
{
    GString *connstr;

    if (path == NULL) {
        g_set_error_literal(error, LC_ERROR, LC_ERROR_CONFIG_IO,
                            "PostgreSQL credentials file path is NULL");
        return NULL;
    }

    /* YAML branch */
    if (g_str_has_suffix(path, ".yaml") || g_str_has_suffix(path, ".yml")) {
        g_autoptr(YamlParser)   parser   = NULL;
        g_autoptr(YamlDocument) document = NULL;
        YamlNode    *root_node;
        YamlMapping *mapping;

        parser = yaml_parser_new();
        if (!yaml_parser_load_from_file(parser, path, error))
            return NULL;

        document = yaml_parser_dup_document(parser, 0);
        if (document == NULL) {
            g_set_error(error, LC_ERROR, LC_ERROR_CONFIG_INVALID,
                        "PostgreSQL credentials YAML is empty");
            return NULL;
        }

        root_node = yaml_document_get_root(document);
        if (root_node == NULL ||
            yaml_node_get_node_type(root_node) != YAML_NODE_MAPPING)
        {
            g_set_error(error, LC_ERROR, LC_ERROR_CONFIG_INVALID,
                        "PostgreSQL credentials must be a YAML mapping");
            return NULL;
        }

        mapping = yaml_node_get_mapping(root_node);
        connstr = g_string_new("");
        append_connstr_field(connstr, "host",
            yaml_mapping_get_string_member(mapping, "host"));
        append_connstr_field(connstr, "port",
            yaml_mapping_get_string_member(mapping, "port"));
        append_connstr_field(connstr, "dbname",
            yaml_mapping_get_string_member(mapping, "dbname"));
        append_connstr_field(connstr, "user",
            yaml_mapping_get_string_member(mapping, "user"));
        append_connstr_field(connstr, "password",
            yaml_mapping_get_string_member(mapping, "password"));
        append_connstr_field(connstr, "sslmode",
            yaml_mapping_get_string_member(mapping, "sslmode"));

        return g_string_free(connstr, FALSE);
    }

    /* JSON branch */
    {
        g_autoptr(GFile)      file     = NULL;
        g_autofree gchar     *contents = NULL;
        g_autoptr(JsonParser) parser   = NULL;
        JsonNode   *root;
        JsonObject *obj;
        const gchar *keys[] = {
            "host", "port", "dbname", "user", "password", "sslmode"
        };
        guint i;

        file = g_file_new_for_path(path);
        if (!g_file_load_contents(file, NULL, &contents, NULL, NULL, error))
            return NULL;

        parser = json_parser_new();
        if (!json_parser_load_from_data(parser, contents, -1, error))
            return NULL;

        root = json_parser_get_root(parser);
        if (root == NULL || !JSON_NODE_HOLDS_OBJECT(root)) {
            g_set_error(error, LC_ERROR, LC_ERROR_CONFIG_INVALID,
                        "PostgreSQL credentials is not a JSON object");
            return NULL;
        }

        obj = json_node_get_object(root);
        connstr = g_string_new("");

        for (i = 0; i < G_N_ELEMENTS(keys); i++) {
            if (json_object_has_member(obj, keys[i]))
                append_connstr_field(connstr, keys[i],
                    json_object_get_string_member(obj, keys[i]));
        }

        return g_string_free(connstr, FALSE);
    }
}

/* ── Entry point ──────────────────────────────────────────── */

/**
 * lc_audit_open_database:
 *
 * Shared by the `audit` and `usage` subcommands.  Both are read-only
 * reporting tools that must work against a stopped daemon, so each opens
 * its own connection rather than going through the REST API.
 */
LcDatabase *
lc_audit_open_database(LcConfig     *config,
                       const gchar  *tool,
                       GObject     **out_obj,
                       GError      **error)
{
    const gchar *provider;
    GObject     *db_obj;
    LcDatabase  *db;

    g_return_val_if_fail(config != NULL, NULL);
    g_return_val_if_fail(out_obj != NULL, NULL);

    *out_obj = NULL;
    provider = lc_config_get_database_provider(config);

    if (g_strcmp0(provider, "postgres") == 0) {
        const gchar      *creds_file;
        g_autofree gchar *connstr = NULL;

        creds_file = lc_config_get_database_credentials_file(config);
        if (creds_file == NULL) {
            g_set_error(error, LC_ERROR, LC_ERROR_CONFIG_INVALID,
                        "%s: database.provider is 'postgres' but "
                        "database.credentials_file is not set", tool);
            return NULL;
        }

        connstr = read_pg_connstr(creds_file, error);
        if (connstr == NULL)
            return NULL;

        db_obj = G_OBJECT(lc_postgres_database_new());
        db     = LC_DATABASE(db_obj);
        if (!lc_database_open(db, connstr, error)) {
            g_object_unref(db_obj);
            return NULL;
        }
    } else {
        /* SQLite (default) */
        const gchar      *persist_dir;
        g_autofree gchar *db_path = NULL;

        persist_dir = lc_config_get_session_persist_dir(config);
        if (persist_dir == NULL) {
            g_set_error(error, LC_ERROR, LC_ERROR_CONFIG_INVALID,
                        "%s: no session.persist_dir configured", tool);
            return NULL;
        }

        db_path = g_build_filename(persist_dir, "libreclaw.db", NULL);
        if (!g_file_test(db_path, G_FILE_TEST_EXISTS)) {
            g_set_error(error, LC_ERROR, LC_ERROR_CONFIG_IO,
                        "%s: database not found: %s "
                        "(run libreclaw normally first to create it)",
                        tool, db_path);
            return NULL;
        }

        db_obj = G_OBJECT(lc_sqlite_database_new());
        db     = LC_DATABASE(db_obj);
        if (!lc_database_open(db, db_path, error)) {
            g_object_unref(db_obj);
            return NULL;
        }
    }

    *out_obj = db_obj;
    return db;
}

gint
lc_audit_run(
    gint    argc,
    gchar **argv
)
{
    g_autoptr(GOptionContext)     ctx          = NULL;
    g_autoptr(GError)            error        = NULL;
    g_autoptr(LcConfig)          config       = NULL;
    GObject                     *db_obj       = NULL;
    LcDatabase                  *db           = NULL;
    g_autoptr(LcAuditLog)        audit_log    = NULL;
    g_autofree gchar            *config_path  = NULL;
    g_autofree gchar            *output       = NULL;
    gint64                       since_ts     = 0;

    /* ---- 1. Parse audit-specific options ---- */
    ctx = g_option_context_new("- query the LibreClaw audit log");
    g_option_context_add_main_entries(ctx, audit_entries, NULL);
    g_option_context_set_summary(ctx,
        "Queries the audit log and prints matching entries.\n"
        "\n"
        "The audit log records messages received, AI responses sent,\n"
        "commands executed, cron jobs run, and session lifecycle events."
    );
    g_option_context_set_description(ctx,
        "Examples:\n"
        "  libreclaw audit\n"
        "  libreclaw audit -n 100\n"
        "  libreclaw audit --action message_received\n"
        "  libreclaw audit --since 2026-01-01 --limit 20\n"
        "  libreclaw audit --sender @user:matrix.example.com\n"
        "  libreclaw audit --channel matrix --action command_executed\n"
        "\n"
        "Action types:\n"
        "  message_received   - Inbound message from a channel\n"
        "  ai_response_sent   - AI response delivered to a channel\n"
        "  command_executed    - Bang command dispatched\n"
        "  cron_job_run       - Cron job triggered\n"
        "  session_created    - New session started\n"
        "  session_archived   - Session archived (closed)\n"
        "  session_restored   - Archived session restored\n"
        "  session_removed    - Session permanently removed\n"
        "  error              - Processing error\n"
        "\n"
        "License: AGPL-3.0-or-later\n"
    );

    if (!g_option_context_parse(ctx, &argc, &argv, &error)) {
        g_printerr("audit: %s\n", error->message);
        return EXIT_FAILURE;
    }

    /* ---- 2. Resolve and load config ---- */
    config_path = lc_audit_resolve_config_path(audit_config_path);
    if (config_path == NULL) {
        g_autofree gchar *dflt = g_build_filename(
            g_get_home_dir(), ".libreclaw", "config.yaml", NULL
        );
        g_printerr("audit: no config file found.\n");
        g_printerr("  Use:    libreclaw audit -c <config.yaml>\n");
        g_printerr("  Or create: %s\n", dflt);
        return EXIT_FAILURE;
    }

    config = lc_config_new();
    if (!lc_config_load_from_path(config, config_path, &error)) {
        g_printerr("audit: failed to load config '%s': %s\n",
                    config_path, error->message);
        return EXIT_FAILURE;
    }

    /* ---- 3. Open database (provider-aware) ---- */
    db = lc_audit_open_database(config, "audit", &db_obj, &error);
    if (db == NULL) {
        if (error != NULL)
            g_printerr("audit: %s\n", error->message);
        return EXIT_FAILURE;
    }

    /* ---- 4. Parse --since date ---- */
    if (audit_since != NULL) {
        since_ts = parse_iso_date(audit_since);
        if (since_ts == 0) {
            g_printerr("audit: invalid date format: '%s'\n", audit_since);
            g_printerr("  Expected: YYYY-MM-DD or YYYY-MM-DDTHH:MM:SS\n");
            return EXIT_FAILURE;
        }
    }

    /* ---- 5. Query and print ---- */
    audit_log = lc_audit_log_new(db);
    output = lc_audit_log_query_formatted(
        audit_log,
        audit_action,
        audit_channel,
        audit_sender,
        since_ts,
        audit_limit,
        audit_messages,
        audit_responses
    );

    g_print("%s", output);

    /* ---- 6. Cleanup ---- */
    lc_database_close(db);
    g_object_unref(db_obj);

    /* Free static option strings */
    g_free(audit_config_path);
    g_free(audit_action);
    g_free(audit_channel);
    g_free(audit_sender);
    g_free(audit_since);
    audit_config_path = NULL;
    audit_action = NULL;
    audit_channel = NULL;
    audit_sender = NULL;
    audit_since = NULL;

    return EXIT_SUCCESS;
}
