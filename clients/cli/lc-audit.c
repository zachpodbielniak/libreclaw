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

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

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
static gchar *
resolve_config_path(const gchar *override)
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

/* ── Entry point ──────────────────────────────────────────── */

gint
lc_audit_run(
    gint    argc,
    gchar **argv
)
{
    g_autoptr(GOptionContext)     ctx          = NULL;
    g_autoptr(GError)            error        = NULL;
    g_autoptr(LcConfig)          config       = NULL;
    g_autoptr(LcSqliteDatabase)  sqlite       = NULL;
    g_autoptr(LcAuditLog)        audit_log    = NULL;
    g_autofree gchar            *config_path  = NULL;
    g_autofree gchar            *db_path      = NULL;
    g_autofree gchar            *output       = NULL;
    const gchar                 *persist_dir;
    gint64                       since_ts     = 0;

    /* ---- 1. Parse audit-specific options ---- */
    ctx = g_option_context_new("- query the LibreClaw audit log");
    g_option_context_add_main_entries(ctx, audit_entries, NULL);
    g_option_context_set_summary(ctx,
        "Queries the SQLite audit log and prints matching entries.\n"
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
    config_path = resolve_config_path(audit_config_path);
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

    /* ---- 3. Find persist_dir and open database ---- */
    persist_dir = lc_config_get_session_persist_dir(config);
    if (persist_dir == NULL) {
        g_printerr("audit: no session.persist_dir configured.\n");
        return EXIT_FAILURE;
    }

    db_path = g_build_filename(persist_dir, "libreclaw.db", NULL);
    if (!g_file_test(db_path, G_FILE_TEST_EXISTS)) {
        g_printerr("audit: database not found: %s\n", db_path);
        g_printerr("  The audit log requires SQLite persistence.\n");
        g_printerr("  Run libreclaw normally first to create the database.\n");
        return EXIT_FAILURE;
    }

    sqlite = lc_sqlite_database_new();
    if (!lc_database_open(LC_DATABASE(sqlite), db_path, &error)) {
        g_printerr("audit: failed to open database '%s': %s\n",
                    db_path, error->message);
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
    audit_log = lc_audit_log_new(LC_DATABASE(sqlite));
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
    lc_database_close(LC_DATABASE(sqlite));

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
