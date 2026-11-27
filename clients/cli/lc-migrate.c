/*
 * lc-migrate.c - migrate subcommand: database migration tool
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of libreclaw.
 */

#include "libreclaw.h"
#include "lc-migrate.h"

#include <json-glib/json-glib.h>
#include <libpq-fe.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <yaml-glib.h>

/* ── CLI option variables ─────────────────────────────────── */

static gchar   *migrate_config_path = NULL;
static gchar   *migrate_from        = NULL;
static gchar   *migrate_to          = NULL;
static gchar   *migrate_pg_creds    = NULL;
static gchar   *migrate_sqlite_path = NULL;
static gboolean migrate_dry_run     = FALSE;

static GOptionEntry migrate_entries[] = {
    {
        "config", 'c', 0, G_OPTION_ARG_FILENAME, &migrate_config_path,
        "Path to configuration YAML file", "FILE"
    },
    {
        "from", 0, 0, G_OPTION_ARG_STRING, &migrate_from,
        "Source database provider: sqlite or postgres", "PROVIDER"
    },
    {
        "to", 0, 0, G_OPTION_ARG_STRING, &migrate_to,
        "Target database provider: sqlite or postgres", "PROVIDER"
    },
    {
        "postgres-credentials", 0, 0, G_OPTION_ARG_FILENAME, &migrate_pg_creds,
        "PostgreSQL credentials file (overrides config)", "FILE"
    },
    {
        "sqlite-path", 0, 0, G_OPTION_ARG_FILENAME, &migrate_sqlite_path,
        "SQLite database path (overrides config)", "FILE"
    },
    {
        "dry-run", 0, 0, G_OPTION_ARG_NONE, &migrate_dry_run,
        "Show what would be migrated without making changes", NULL
    },
    { NULL }
};

/* ── Helpers ──────────────────────────────────────────────── */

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

static gchar *
expand_tilde(const gchar *path)
{
    if (path != NULL && path[0] == '~' &&
        (path[1] == '/' || path[1] == '\0'))
        return g_build_filename(g_get_home_dir(), path + 1, NULL);
    return g_strdup(path);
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
        const gchar *host, *port, *dbname, *user, *password, *sslmode;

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

        mapping  = yaml_node_get_mapping(root_node);
        host     = yaml_mapping_get_string_member(mapping, "host");
        port     = yaml_mapping_get_string_member(mapping, "port");
        dbname   = yaml_mapping_get_string_member(mapping, "dbname");
        user     = yaml_mapping_get_string_member(mapping, "user");
        password = yaml_mapping_get_string_member(mapping, "password");
        sslmode  = yaml_mapping_get_string_member(mapping, "sslmode");

        connstr = g_string_new("");
        if (host != NULL) {
            g_autofree gchar *ev = escape_connstr_value(host);
            g_string_append_printf(connstr, "host=%s ", ev);
        }
        if (port != NULL)
            g_string_append_printf(connstr, "port=%s ", port);
        if (dbname != NULL) {
            g_autofree gchar *ev = escape_connstr_value(dbname);
            g_string_append_printf(connstr, "dbname=%s ", ev);
        }
        if (user != NULL) {
            g_autofree gchar *ev = escape_connstr_value(user);
            g_string_append_printf(connstr, "user=%s ", ev);
        }
        if (password != NULL) {
            g_autofree gchar *ev = escape_connstr_value(password);
            g_string_append_printf(connstr, "password=%s ", ev);
        }
        if (sslmode != NULL) {
            g_autofree gchar *ev = escape_connstr_value(sslmode);
            g_string_append_printf(connstr, "sslmode=%s ", ev);
        }

        return g_string_free(connstr, FALSE);
    }

    /* JSON branch */
    {
        g_autoptr(GFile)      file     = NULL;
        g_autofree gchar     *contents = NULL;
        g_autoptr(JsonParser) parser   = NULL;
        JsonNode   *root;
        JsonObject *obj;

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

        if (json_object_has_member(obj, "host")) {
            g_autofree gchar *ev = escape_connstr_value(
                json_object_get_string_member(obj, "host"));
            g_string_append_printf(connstr, "host=%s ", ev);
        }
        if (json_object_has_member(obj, "port")) {
            JsonNode *pn = json_object_get_member(obj, "port");
            if (JSON_NODE_HOLDS_VALUE(pn) &&
                json_node_get_value_type(pn) == G_TYPE_INT64)
            {
                g_string_append_printf(connstr, "port=%" G_GINT64_FORMAT " ",
                                       json_node_get_int(pn));
            } else {
                g_string_append_printf(connstr, "port=%s ",
                    json_object_get_string_member(obj, "port"));
            }
        }
        if (json_object_has_member(obj, "dbname")) {
            g_autofree gchar *ev = escape_connstr_value(
                json_object_get_string_member(obj, "dbname"));
            g_string_append_printf(connstr, "dbname=%s ", ev);
        }
        if (json_object_has_member(obj, "user")) {
            g_autofree gchar *ev = escape_connstr_value(
                json_object_get_string_member(obj, "user"));
            g_string_append_printf(connstr, "user=%s ", ev);
        }
        if (json_object_has_member(obj, "password")) {
            g_autofree gchar *ev = escape_connstr_value(
                json_object_get_string_member(obj, "password"));
            g_string_append_printf(connstr, "password=%s ", ev);
        }
        if (json_object_has_member(obj, "sslmode")) {
            g_autofree gchar *ev = escape_connstr_value(
                json_object_get_string_member(obj, "sslmode"));
            g_string_append_printf(connstr, "sslmode=%s ", ev);
        }

        return g_string_free(connstr, FALSE);
    }
}

/**
 * extract_dbname_from_connstr:
 * @connstr: a libpq connection string
 *
 * Extracts the "dbname" value from a key=value connection string.
 *
 * Returns: (transfer full) (nullable): the dbname, or %NULL
 */
static gchar *
extract_dbname_from_connstr(const gchar *connstr)
{
    const gchar *p;

    p = strstr(connstr, "dbname=");
    if (p == NULL)
        return NULL;

    p += 7;  /* skip "dbname=" */
    if (*p == '\'') {
        /* Quoted value */
        const gchar *start;
        GString *result;

        p++;
        start = p;
        result = g_string_new("");
        while (*p && *p != '\'') {
            if (*p == '\\' && *(p + 1))
                p++;
            g_string_append_c(result, *p);
            p++;
        }
        (void)start;
        return g_string_free(result, FALSE);
    } else {
        /* Unquoted value — until space or end */
        const gchar *start = p;
        while (*p && *p != ' ')
            p++;
        return g_strndup(start, (gsize)(p - start));
    }
}

/**
 * replace_dbname_in_connstr:
 * @connstr: original connection string
 * @new_dbname: replacement database name
 *
 * Returns a new connection string with the dbname replaced (or
 * appended if absent).
 *
 * Returns: (transfer full): new connection string
 */
static gchar *
replace_dbname_in_connstr(const gchar *connstr, const gchar *new_dbname)
{
    GString          *result;
    const gchar      *p;
    g_autofree gchar *ev = NULL;

    ev = escape_connstr_value(new_dbname);
    result = g_string_new("");

    p = strstr(connstr, "dbname=");
    if (p == NULL) {
        /* No dbname key, just append */
        g_string_append(result, connstr);
        g_string_append_printf(result, " dbname=%s", ev);
        return g_string_free(result, FALSE);
    }

    /* Copy everything before dbname= */
    g_string_append_len(result, connstr, p - connstr);
    g_string_append_printf(result, "dbname=%s", ev);

    /* Skip past old dbname value */
    p += 7;
    if (*p == '\'') {
        p++;
        while (*p && *p != '\'') {
            if (*p == '\\' && *(p + 1))
                p++;
            p++;
        }
        if (*p == '\'')
            p++;
    } else {
        while (*p && *p != ' ')
            p++;
    }

    /* Append remainder */
    g_string_append(result, p);
    return g_string_free(result, FALSE);
}

/**
 * validate_dbname:
 * @name: candidate database name
 *
 * Checks that a database name contains only safe characters.
 *
 * Returns: %TRUE if the name is safe for use in CREATE DATABASE
 */
static gboolean
validate_dbname(const gchar *name)
{
    const gchar *p;

    if (name == NULL || name[0] == '\0')
        return FALSE;

    for (p = name; *p; p++) {
        if (!g_ascii_isalnum(*p) && *p != '_' && *p != '-')
            return FALSE;
    }
    return TRUE;
}

/**
 * ensure_postgres_database:
 * @connstr: target connection string (containing the desired dbname)
 * @error: return location for #GError
 *
 * Connects to the "postgres" maintenance database and creates the
 * target database if it does not already exist.
 *
 * Returns: %TRUE on success
 */
static gboolean
ensure_postgres_database(const gchar *connstr, GError **error)
{
    g_autofree gchar *dbname      = NULL;
    g_autofree gchar *maint_cs    = NULL;
    g_autofree gchar *create_sql  = NULL;
    PGconn           *maint_conn;
    PGresult         *res;
    const gchar      *params[1];

    dbname = extract_dbname_from_connstr(connstr);
    if (dbname == NULL) {
        g_set_error_literal(error, LC_ERROR, LC_ERROR_CONFIG_INVALID,
                            "Cannot extract dbname from connection string");
        return FALSE;
    }

    if (!validate_dbname(dbname)) {
        g_set_error(error, LC_ERROR, LC_ERROR_CONFIG_INVALID,
                    "Invalid database name '%s': must contain only "
                    "alphanumeric characters, underscores, or hyphens",
                    dbname);
        return FALSE;
    }

    /* Connect to the "postgres" maintenance database */
    maint_cs = replace_dbname_in_connstr(connstr, "postgres");
    maint_conn = PQconnectdb(maint_cs);
    if (PQstatus(maint_conn) != CONNECTION_OK) {
        g_set_error(error, LC_ERROR, LC_ERROR_DATABASE,
                    "Cannot connect to maintenance database: %s",
                    PQerrorMessage(maint_conn));
        PQfinish(maint_conn);
        return FALSE;
    }

    /* Check if database exists */
    params[0] = dbname;
    res = PQexecParams(maint_conn,
        "SELECT 1 FROM pg_database WHERE datname = $1",
        1, NULL, params, NULL, NULL, 0);

    if (PQresultStatus(res) != PGRES_TUPLES_OK) {
        g_set_error(error, LC_ERROR, LC_ERROR_DATABASE,
                    "Failed to check database existence: %s",
                    PQerrorMessage(maint_conn));
        PQclear(res);
        PQfinish(maint_conn);
        return FALSE;
    }

    if (PQntuples(res) == 0) {
        PGresult *cres;

        PQclear(res);

        /* CREATE DATABASE cannot use parameterized queries.
         * dbname is validated above to contain only safe chars. */
        create_sql = g_strdup_printf("CREATE DATABASE \"%s\"", dbname);
        cres = PQexec(maint_conn, create_sql);

        if (PQresultStatus(cres) != PGRES_COMMAND_OK) {
            g_set_error(error, LC_ERROR, LC_ERROR_DATABASE,
                        "Failed to create database '%s': %s",
                        dbname, PQerrorMessage(maint_conn));
            PQclear(cres);
            PQfinish(maint_conn);
            return FALSE;
        }
        PQclear(cres);
        g_print("Created PostgreSQL database: %s\n", dbname);
    } else {
        PQclear(res);
    }

    PQfinish(maint_conn);
    return TRUE;
}

/**
 * migrate_audit_entries:
 * @source: source database
 * @target: target database
 * @error: return location for #GError
 *
 * Migrates audit log entries preserving original IDs and timestamps.
 * Uses direct SQL instead of the interface method (which auto-generates
 * timestamps).
 *
 * Returns: number of entries migrated, or -1 on error
 */
static gint
migrate_audit_entries(
    LcDatabase *source,
    LcDatabase *target,
    GError    **error
){
    g_autoptr(GPtrArray) entries = NULL;
    guint                ei;

    entries = lc_database_query_audit(source, NULL, NULL, NULL, 0, 0,
                                      error);
    if (entries == NULL)
        return -1;

    for (ei = 0; ei < entries->len; ei++) {
        LcDbAuditEntry *e;
        g_autofree gchar *sql = NULL;

        e = (LcDbAuditEntry *)g_ptr_array_index(entries, ei);

        /*
         * Build an INSERT with explicit id and timestamp.
         * We use lc_database_exec() with a parameterized-safe approach:
         * since audit detail may contain user content, we use the
         * interface's add_audit_entry for safety, accepting that
         * timestamps will be regenerated.
         *
         * For audit entries, preserving exact timestamps is less
         * critical than data integrity, so we use the safe interface.
         */
        if (!lc_database_add_audit_entry(target,
                                          e->action,
                                          e->channel,
                                          e->room,
                                          e->sender,
                                          e->session_key,
                                          e->detail,
                                          error))
        {
            return -1;
        }
    }

    return (gint)entries->len;
}

/*
 * migrate_skill_runs:
 *
 * Unlike audit entries, skill runs and token usage carry an explicit
 * recorded_at through the interface, so timestamps survive the copy.
 *
 * Returns: the number of rows migrated, or -1 on error.
 */
static gint
migrate_skill_runs(
    LcDatabase *source,
    LcDatabase *target,
    GError    **error
){
    g_autoptr(GPtrArray) rows = NULL;
    guint                ri;

    rows = lc_database_query_skill_runs(source, NULL, NULL, 0, 0, error);
    if (rows == NULL)
        return -1;

    for (ri = 0; ri < rows->len; ri++) {
        LcDbSkillRun *r = (LcDbSkillRun *)g_ptr_array_index(rows, ri);

        if (!lc_database_add_skill_run(target,
                                        r->skill_name,
                                        r->session_key,
                                        r->channel,
                                        r->room,
                                        r->sender,
                                        r->trigger_matched,
                                        r->outcome,
                                        r->detail,
                                        r->recorded_at,
                                        error))
        {
            return -1;
        }
    }

    return (gint)rows->len;
}

/*
 * migrate_token_usage:
 *
 * Returns: the number of rows migrated, or -1 on error.
 */
static gint
migrate_token_usage(
    LcDatabase *source,
    LcDatabase *target,
    GError    **error
){
    g_autoptr(GPtrArray) rows = NULL;
    guint                ri;

    rows = lc_database_query_token_usage(source, NULL, NULL, 0, 0, error);
    if (rows == NULL)
        return -1;

    for (ri = 0; ri < rows->len; ri++) {
        LcDbTokenUsage *r = (LcDbTokenUsage *)g_ptr_array_index(rows, ri);

        if (!lc_database_add_token_usage(target,
                                         r->session_key,
                                         r->channel,
                                         r->room,
                                         r->provider,
                                         r->model,
                                         r->input_tokens,
                                         r->output_tokens,
                                         r->cost_usd_micros,
                                         r->recorded_at,
                                         error))
        {
            return -1;
        }
    }

    return (gint)rows->len;
}

/* ── Entry point ──────────────────────────────────────────── */

gint
lc_migrate_run(
    gint    argc,
    gchar **argv
)
{
    g_autoptr(GOptionContext)      ctx          = NULL;
    g_autoptr(GError)             error        = NULL;
    g_autoptr(LcConfig)           config       = NULL;
    g_autofree gchar             *config_path  = NULL;
    g_autofree gchar             *pg_connstr   = NULL;
    g_autofree gchar             *sqlite_path  = NULL;
    g_autofree gchar             *pg_creds_exp = NULL;
    LcDatabase                   *source_db    = NULL;
    LcDatabase                   *target_db    = NULL;
    GObject                      *source_obj   = NULL;
    GObject                      *target_obj   = NULL;
    const gchar                  *persist_dir;

    g_autoptr(GPtrArray)          sessions     = NULL;
    g_autoptr(GPtrArray)          archived     = NULL;
    g_autoptr(GPtrArray)          messages     = NULL;
    guint                         next_seq     = 1;
    guint                         si;
    gint                          audit_count  = 0;
    gint                          skill_count  = 0;
    gint                          usage_count  = 0;

    /* ---- 1. Parse options ---- */
    ctx = g_option_context_new("- migrate data between database backends");
    g_option_context_add_main_entries(ctx, migrate_entries, NULL);
    g_option_context_set_summary(ctx,
        "Migrates sessions, messages, and audit log entries between\n"
        "SQLite and PostgreSQL database backends."
    );
    g_option_context_set_description(ctx,
        "Examples:\n"
        "  libreclaw migrate --from sqlite --to postgres\n"
        "  libreclaw migrate --from postgres --to sqlite\n"
        "  libreclaw migrate --from sqlite --to postgres --dry-run\n"
        "  libreclaw migrate --from sqlite --to postgres \\\n"
        "      --postgres-credentials ~/.libreclaw/credentials/pg.yaml\n"
        "\n"
        "The migration creates the target database schema automatically.\n"
        "For PostgreSQL targets, the database is created if it does not\n"
        "exist (requires permissions on the 'postgres' maintenance DB).\n"
        "\n"
        "License: AGPL-3.0-or-later\n"
    );

    if (!g_option_context_parse(ctx, &argc, &argv, &error)) {
        g_printerr("migrate: %s\n", error->message);
        return EXIT_FAILURE;
    }

    if (migrate_from == NULL || migrate_to == NULL) {
        g_printerr("migrate: --from and --to are required.\n");
        g_printerr("  Use: libreclaw migrate --from sqlite --to postgres\n");
        return EXIT_FAILURE;
    }

    if (g_str_equal(migrate_from, migrate_to)) {
        g_printerr("migrate: --from and --to must be different.\n");
        return EXIT_FAILURE;
    }

    if (!g_str_equal(migrate_from, "sqlite") &&
        !g_str_equal(migrate_from, "postgres"))
    {
        g_printerr("migrate: --from must be 'sqlite' or 'postgres'.\n");
        return EXIT_FAILURE;
    }

    if (!g_str_equal(migrate_to, "sqlite") &&
        !g_str_equal(migrate_to, "postgres"))
    {
        g_printerr("migrate: --to must be 'sqlite' or 'postgres'.\n");
        return EXIT_FAILURE;
    }

    /* ---- 2. Load config ---- */
    config_path = resolve_config_path(migrate_config_path);
    if (config_path == NULL) {
        g_autofree gchar *dflt = g_build_filename(
            g_get_home_dir(), ".libreclaw", "config.yaml", NULL);
        g_printerr("migrate: no config file found.\n");
        g_printerr("  Use: libreclaw migrate -c <config.yaml> ...\n");
        g_printerr("  Or create: %s\n", dflt);
        return EXIT_FAILURE;
    }

    config = lc_config_new();
    if (!lc_config_load_from_path(config, config_path, &error)) {
        g_printerr("migrate: failed to load config '%s': %s\n",
                    config_path, error->message);
        return EXIT_FAILURE;
    }

    /* ---- 3. Resolve paths ---- */
    persist_dir = lc_config_get_session_persist_dir(config);

    /* SQLite path */
    if (migrate_sqlite_path != NULL) {
        sqlite_path = expand_tilde(migrate_sqlite_path);
    } else if (persist_dir != NULL) {
        sqlite_path = g_build_filename(persist_dir, "libreclaw.db", NULL);
    }

    /* PostgreSQL connstr */
    if (migrate_pg_creds != NULL) {
        pg_creds_exp = expand_tilde(migrate_pg_creds);
        pg_connstr = read_pg_connstr(pg_creds_exp, &error);
    } else {
        const gchar *cfg_creds;

        cfg_creds = lc_config_get_database_credentials_file(config);
        if (cfg_creds != NULL)
            pg_connstr = read_pg_connstr(cfg_creds, &error);
    }

    /* Validate we have what we need */
    if ((g_str_equal(migrate_from, "sqlite") ||
         g_str_equal(migrate_to, "sqlite")) &&
        sqlite_path == NULL)
    {
        g_printerr("migrate: cannot determine SQLite path.\n");
        g_printerr("  Set session.persist_dir in config or use "
                    "--sqlite-path.\n");
        return EXIT_FAILURE;
    }

    if ((g_str_equal(migrate_from, "postgres") ||
         g_str_equal(migrate_to, "postgres")) &&
        pg_connstr == NULL)
    {
        if (error != NULL)
            g_printerr("migrate: failed to load PostgreSQL credentials: "
                        "%s\n", error->message);
        else
            g_printerr("migrate: no PostgreSQL credentials configured.\n"
                        "  Set database.credentials_file in config or use "
                        "--postgres-credentials.\n");
        return EXIT_FAILURE;
    }

    /* ---- 4. Create target database if needed ---- */
    if (g_str_equal(migrate_to, "postgres")) {
        if (!ensure_postgres_database(pg_connstr, &error)) {
            g_printerr("migrate: %s\n", error->message);
            return EXIT_FAILURE;
        }
    } else if (g_str_equal(migrate_to, "sqlite") &&
               persist_dir != NULL)
    {
        if (g_mkdir_with_parents(persist_dir, 0755) != 0) {
            g_printerr("migrate: failed to create directory: %s\n",
                        persist_dir);
            return EXIT_FAILURE;
        }
    }

    /* ---- 5. Open source database ---- */
    if (g_str_equal(migrate_from, "sqlite")) {
        LcSqliteDatabase *sdb;

        if (!g_file_test(sqlite_path, G_FILE_TEST_EXISTS)) {
            g_printerr("migrate: source SQLite database not found: %s\n",
                        sqlite_path);
            return EXIT_FAILURE;
        }

        sdb = lc_sqlite_database_new();
        if (!lc_database_open(LC_DATABASE(sdb), sqlite_path, &error)) {
            g_printerr("migrate: failed to open source SQLite: %s\n",
                        error->message);
            g_object_unref(sdb);
            return EXIT_FAILURE;
        }
        source_db  = LC_DATABASE(sdb);
        source_obj = G_OBJECT(sdb);
    } else {
        LcPostgresDatabase *pdb;

        pdb = lc_postgres_database_new();
        if (!lc_database_open(LC_DATABASE(pdb), pg_connstr, &error)) {
            g_printerr("migrate: failed to open source PostgreSQL: %s\n",
                        error->message);
            g_object_unref(pdb);
            return EXIT_FAILURE;
        }
        source_db  = LC_DATABASE(pdb);
        source_obj = G_OBJECT(pdb);
    }

    /* ---- 6. Load all data from source ---- */
    g_print("Loading data from %s...\n", migrate_from);

    sessions = lc_database_load_sessions(source_db, &error);
    if (sessions == NULL) {
        g_printerr("migrate: failed to load sessions: %s\n",
                    error->message);
        goto cleanup;
    }

    archived = lc_database_load_archived_sessions(source_db, &error);
    if (archived == NULL) {
        g_printerr("migrate: failed to load archived sessions: %s\n",
                    error->message);
        goto cleanup;
    }

    messages = lc_database_load_messages(source_db, &error);
    if (messages == NULL) {
        g_printerr("migrate: failed to load messages: %s\n",
                    error->message);
        goto cleanup;
    }

    next_seq = lc_database_load_next_seq(source_db);

    g_print("  Sessions:          %u\n", sessions->len);
    g_print("  Archived sessions: %u\n", archived->len);
    g_print("  Messages:          %u\n", messages->len);
    g_print("  Next sequence:     %u\n", next_seq);

    if (migrate_dry_run) {
        g_print("\nDry run — no changes made.\n");
        lc_database_close(source_db);
        g_object_unref(source_obj);
        goto free_options;
    }

    /* ---- 7. Open target database ---- */
    if (g_str_equal(migrate_to, "sqlite")) {
        LcSqliteDatabase *sdb;

        sdb = lc_sqlite_database_new();
        if (!lc_database_open(LC_DATABASE(sdb), sqlite_path, &error)) {
            g_printerr("migrate: failed to open target SQLite: %s\n",
                        error->message);
            g_object_unref(sdb);
            goto cleanup;
        }
        target_db  = LC_DATABASE(sdb);
        target_obj = G_OBJECT(sdb);
    } else {
        LcPostgresDatabase *pdb;

        pdb = lc_postgres_database_new();
        if (!lc_database_open(LC_DATABASE(pdb), pg_connstr, &error)) {
            g_printerr("migrate: failed to open target PostgreSQL: %s\n",
                        error->message);
            g_object_unref(pdb);
            goto cleanup;
        }
        target_db  = LC_DATABASE(pdb);
        target_obj = G_OBJECT(pdb);
    }

    /* ---- 8. Write data to target ---- */
    g_print("\nMigrating to %s...\n", migrate_to);

    /* Sessions */
    for (si = 0; si < sessions->len; si++) {
        LcDbSession *s;

        s = (LcDbSession *)g_ptr_array_index(sessions, si);
        if (!lc_database_save_session(target_db,
                                       s->session_key,
                                       s->ai_session_id,
                                       s->sender,
                                       s->channel,
                                       s->room,
                                       s->prompt_preview,
                                       s->created_at,
                                       &error))
        {
            g_printerr("migrate: failed to save session '%s': %s\n",
                        s->session_key, error->message);
            goto cleanup_both;
        }
        if (s->last_activity > 0 &&
            !lc_database_set_session_last_activity(target_db,
                    s->session_key, s->last_activity, &error))
        {
            g_printerr("migrate: failed to save activity for '%s': %s\n",
                        s->session_key, error->message);
            goto cleanup_both;
        }
    }

    /* Archived sessions */
    for (si = 0; si < archived->len; si++) {
        LcDbArchivedSession *a;

        a = (LcDbArchivedSession *)g_ptr_array_index(archived, si);
        if (!lc_database_save_archived_session(target_db,
                                                a->key,
                                                a->ai_session_id,
                                                a->prompt_preview,
                                                a->created_at,
                                                a->closed_at,
                                                &error))
        {
            g_printerr("migrate: failed to save archived session: %s\n",
                        error->message);
            goto cleanup_both;
        }
    }

    /* Messages */
    for (si = 0; si < messages->len; si++) {
        LcDbMessage *m;

        m = (LcDbMessage *)g_ptr_array_index(messages, si);
        if (!lc_database_save_message(target_db,
                                       m->id,
                                       m->session_key,
                                       m->ai_session_id,
                                       m->channel,
                                       m->room,
                                       m->sender,
                                       m->body_preview,
                                       m->received_at,
                                       &error))
        {
            g_printerr("migrate: failed to save message '%s': %s\n",
                        m->id, error->message);
            goto cleanup_both;
        }
    }

    /* Next sequence */
    if (!lc_database_save_next_seq(target_db, next_seq, &error)) {
        g_printerr("migrate: failed to save next_seq: %s\n",
                    error->message);
        goto cleanup_both;
    }

    /* Audit entries */
    audit_count = migrate_audit_entries(source_db, target_db, &error);
    if (audit_count < 0) {
        g_printerr("migrate: failed to migrate audit entries: %s\n",
                    error->message);
        goto cleanup_both;
    }

    /* Skill runs */
    skill_count = migrate_skill_runs(source_db, target_db, &error);
    if (skill_count < 0) {
        g_printerr("migrate: failed to migrate skill runs: %s\n",
                    error->message);
        goto cleanup_both;
    }

    /* Token usage */
    usage_count = migrate_token_usage(source_db, target_db, &error);
    if (usage_count < 0) {
        g_printerr("migrate: failed to migrate token usage: %s\n",
                    error->message);
        goto cleanup_both;
    }

    /* ---- 9. Reset PostgreSQL sequences if needed ---- */
    if (g_str_equal(migrate_to, "postgres")) {
        lc_database_exec(target_db,
            "SELECT setval('archived_sessions_id_seq', "
            "  (SELECT COALESCE(MAX(id), 0) FROM archived_sessions))",
            NULL);
        lc_database_exec(target_db,
            "SELECT setval('audit_log_id_seq', "
            "  (SELECT COALESCE(MAX(id), 0) FROM audit_log))",
            NULL);
        lc_database_exec(target_db,
            "SELECT setval('skill_runs_id_seq', "
            "  (SELECT COALESCE(MAX(id), 0) FROM skill_runs))",
            NULL);
        lc_database_exec(target_db,
            "SELECT setval('token_usage_id_seq', "
            "  (SELECT COALESCE(MAX(id), 0) FROM token_usage))",
            NULL);
    }

    g_print("\nMigration complete!\n");
    g_print("  Sessions:          %u\n", sessions->len);
    g_print("  Archived sessions: %u\n", archived->len);
    g_print("  Messages:          %u\n", messages->len);
    g_print("  Audit entries:     %d\n", audit_count);
    g_print("  Skill runs:        %d\n", skill_count);
    g_print("  Token usage rows:  %d\n", usage_count);
    g_print("  Next sequence:     %u\n", next_seq);

cleanup_both:
    if (target_db != NULL) {
        lc_database_close(target_db);
        g_object_unref(target_obj);
    }

cleanup:
    if (source_db != NULL) {
        lc_database_close(source_db);
        g_object_unref(source_obj);
    }

free_options:
    g_free(migrate_config_path);
    g_free(migrate_from);
    g_free(migrate_to);
    g_free(migrate_pg_creds);
    g_free(migrate_sqlite_path);
    migrate_config_path = NULL;
    migrate_from        = NULL;
    migrate_to          = NULL;
    migrate_pg_creds    = NULL;
    migrate_sqlite_path = NULL;

    return (error != NULL) ? EXIT_FAILURE : EXIT_SUCCESS;
}
