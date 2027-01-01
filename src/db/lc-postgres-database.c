/*
 * lc-postgres-database.c - PostgreSQL backend for LcDatabase interface
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of libreclaw.
 */

#include "libreclaw.h"
#include "lc-database-private.h"
#include <libpq-fe.h>
#include <poll.h>
#include <string.h>

/* ================================================================= */
/* Schema                                                             */
/* ================================================================= */

static const gchar *SCHEMA_SQL =
    "CREATE TABLE IF NOT EXISTS sessions (\n"
    "    session_key    TEXT PRIMARY KEY,\n"
    "    ai_session_id  TEXT,\n"
    "    sender         TEXT,\n"
    "    channel        TEXT,\n"
    "    room           TEXT,\n"
    "    prompt_preview TEXT,\n"
    "    created_at     BIGINT,\n"
    "    active         INTEGER DEFAULT 1,\n"
    "    last_activity  BIGINT,\n"
    "    generation     BIGINT NOT NULL DEFAULT 0\n"
    ");\n"
    "\n"
    "CREATE TABLE IF NOT EXISTS archived_sessions (\n"
    "    id             BIGSERIAL PRIMARY KEY,\n"
    "    key            TEXT NOT NULL,\n"
    "    ai_session_id  TEXT NOT NULL,\n"
    "    prompt_preview TEXT,\n"
    "    created_at     BIGINT,\n"
    "    closed_at      BIGINT\n"
    ");\n"
    "\n"
    "CREATE TABLE IF NOT EXISTS messages (\n"
    "    id             TEXT PRIMARY KEY,\n"
    "    session_key    TEXT NOT NULL,\n"
    "    ai_session_id  TEXT,\n"
    "    channel        TEXT,\n"
    "    room           TEXT,\n"
    "    sender         TEXT,\n"
    "    body_preview   TEXT,\n"
    "    received_at    BIGINT,\n"
    "    body           TEXT,\n"
    "    body_kept      INTEGER,\n"
    "    turn_started   INTEGER,\n"
    "    relayed        INTEGER,\n"
    "    message_id     TEXT,\n"
    "    thread_id      TEXT,\n"
    "    task_id        TEXT,\n"
    "    task_cgroup    TEXT,\n"
    "    session_dir    TEXT,\n"
    "    turn_facts     INTEGER\n"
    ");\n"
    "\n"
    "CREATE TABLE IF NOT EXISTS metadata (\n"
    "    key   TEXT PRIMARY KEY,\n"
    "    value TEXT\n"
    ");\n"
    "\n"
    "CREATE TABLE IF NOT EXISTS audit_log (\n"
    "    id          BIGSERIAL PRIMARY KEY,\n"
    "    timestamp   BIGINT NOT NULL,\n"
    "    action      TEXT NOT NULL,\n"
    "    channel     TEXT,\n"
    "    room        TEXT,\n"
    "    sender      TEXT,\n"
    "    session_key TEXT,\n"
    "    detail      TEXT\n"
    ");\n"
    "\n"
    "CREATE INDEX IF NOT EXISTS idx_audit_timestamp ON audit_log(timestamp);\n"
    "CREATE INDEX IF NOT EXISTS idx_audit_action    ON audit_log(action);\n"
    "CREATE INDEX IF NOT EXISTS idx_audit_sender    ON audit_log(sender);\n"
    "\n"
    "CREATE TABLE IF NOT EXISTS skill_runs (\n"
    "    id              BIGSERIAL PRIMARY KEY,\n"
    "    recorded_at     BIGINT NOT NULL,\n"
    "    skill_name      TEXT NOT NULL,\n"
    "    session_key     TEXT,\n"
    "    channel         TEXT,\n"
    "    room            TEXT,\n"
    "    sender          TEXT,\n"
    "    trigger_matched TEXT,\n"
    "    outcome         TEXT,\n"
    "    detail          TEXT\n"
    ");\n"
    "\n"
    "CREATE INDEX IF NOT EXISTS idx_skill_runs_time ON skill_runs(recorded_at);\n"
    "CREATE INDEX IF NOT EXISTS idx_skill_runs_name ON skill_runs(skill_name);\n"
    "\n"
    "CREATE TABLE IF NOT EXISTS token_usage (\n"
    "    id              BIGSERIAL PRIMARY KEY,\n"
    "    recorded_at     BIGINT NOT NULL,\n"
    "    session_key     TEXT,\n"
    "    channel         TEXT,\n"
    "    room            TEXT,\n"
    "    provider        TEXT,\n"
    "    model           TEXT,\n"
    "    input_tokens    BIGINT NOT NULL DEFAULT 0,\n"
    "    output_tokens   BIGINT NOT NULL DEFAULT 0,\n"
    "    cost_usd_micros BIGINT NOT NULL DEFAULT 0,\n"
    "    provider_session      TEXT,\n"
    "    provider_total_micros BIGINT\n"
    ");\n"
    "\n"
    "CREATE INDEX IF NOT EXISTS idx_token_usage_time  ON token_usage(recorded_at);\n"
    "CREATE INDEX IF NOT EXISTS idx_token_usage_model ON token_usage(model);\n"
    "CREATE INDEX IF NOT EXISTS idx_token_usage_room  ON token_usage(channel, room);\n"
    "\n"
    "CREATE TABLE IF NOT EXISTS inbox_items (\n"
    "    id          BIGSERIAL PRIMARY KEY,\n"
    "    created_at  BIGINT NOT NULL,\n"
    "    updated_at  BIGINT NOT NULL,\n"
    "    session_key TEXT,\n"
    "    agent       TEXT,\n"
    "    kind        TEXT NOT NULL,\n"
    "    title       TEXT NOT NULL,\n"
    "    body        TEXT,\n"
    "    state       TEXT NOT NULL,\n"
    "    priority    TEXT NOT NULL,\n"
    "    due_at      BIGINT NOT NULL DEFAULT 0,\n"
    "    links       TEXT,\n"
    "    answered_at BIGINT NOT NULL DEFAULT 0,\n"
    "    answer      TEXT\n"
    ");\n"
    "\n"
    "CREATE INDEX IF NOT EXISTS idx_inbox_state   ON inbox_items(state);\n"
    "CREATE INDEX IF NOT EXISTS idx_inbox_created ON inbox_items(created_at);\n"
    "CREATE INDEX IF NOT EXISTS idx_inbox_session ON inbox_items(session_key);\n"
    "\n"
    /*
     * One row per successful turn (Since 0.31.0); see the SQLite schema.
     * id orders the rows for pruning.
     */
    "CREATE TABLE IF NOT EXISTS session_turns (\n"
    "    id             BIGSERIAL PRIMARY KEY,\n"
    "    session_key    TEXT NOT NULL,\n"
    "    login          TEXT NOT NULL,\n"
    "    message_id     TEXT NOT NULL,\n"
    "    cli_session_id TEXT NOT NULL,\n"
    "    recorded_at    BIGINT NOT NULL\n"
    ");\n"
    "\n"
    "CREATE UNIQUE INDEX IF NOT EXISTS idx_session_turns_message\n"
    "    ON session_turns(session_key, message_id);\n";

/* ================================================================= */
/* Private structure                                                  */
/* ================================================================= */

struct _LcPostgresDatabase
{
    GObject   parent_instance;
    PGconn   *conn;
    GMutex    lock;   /* serialize all PGconn access (not thread-safe) */
    guint     conn_failures;  /* consecutive reconnect failures, for
                               * backing off the log during an outage */
    gboolean  created; /* no libreclaw rows were in the database */
};

static void lc_postgres_database_iface_init(LcDatabaseInterface *iface);

G_DEFINE_FINAL_TYPE_WITH_CODE(LcPostgresDatabase, lc_postgres_database,
    G_TYPE_OBJECT,
    G_IMPLEMENT_INTERFACE(LC_TYPE_DATABASE, lc_postgres_database_iface_init))

/* ================================================================= */
/* Helpers                                                            */
/* ================================================================= */

static gboolean
set_pg_error(GError **error, PGconn *conn, const gchar *context)
{
    g_set_error(error, LC_ERROR, LC_ERROR_DATABASE,
                "%s: %s", context, PQerrorMessage(conn));
    return FALSE;
}

static const gchar *
null_safe(const gchar *s)
{
    return s ? s : "";
}

/* ------------------------------------------------------------------ */
/* Connection recovery                                                 */
/* ------------------------------------------------------------------ */

/*
 * Ask whether the peer is still there, without sending anything.
 *
 * PQstatus() cannot answer this: it reports the last state libpq
 * observed, not the state of the socket, so a terminated backend still
 * reads CONNECTION_OK until something tries to use the connection and
 * the I/O fails.  A first version of this consulted only PQstatus() and
 * recovered nothing at all.
 *
 * PQconsumeInput() can answer it -- it is non-blocking, and on a peer
 * that has closed the socket it returns 0 and marks the connection
 * CONNECTION_BAD.  But one call is not enough, which is the subtlety
 * that made this take three attempts: a terminated backend first sends
 * a FATAL notice and only then closes.  The first PQconsumeInput()
 * successfully reads that notice and returns 1 -- looking, from here,
 * exactly like a healthy connection.  The EOF is the byte after it.
 *
 * So drain: consume while the kernel says there is something to read.
 * poll() with a zero timeout is what keeps this honest, and cheap --
 * on a healthy idle connection it reports nothing pending and we make
 * no libpq call at all, so the common path costs one syscall rather
 * than a speculative read per statement.
 *
 * The iteration bound is a backstop against a socket that is
 * continuously readable; it is not expected to be reached.
 */
static gboolean
pg_socket_still_alive(PGconn *conn)
{
    gint fd = PQsocket(conn);
    gint i;

    if (fd < 0)
        return FALSE;

    for (i = 0; i < 8; i++) {
        struct pollfd pfd;

        pfd.fd      = fd;
        pfd.events  = POLLIN;
        pfd.revents = 0;

        if (poll(&pfd, 1, 0) <= 0)
            return TRUE;    /* nothing pending; as far as we can tell, alive */

        if (!PQconsumeInput(conn))
            return FALSE;   /* peer closed */

        if (PQstatus(conn) != CONNECTION_OK)
            return FALSE;
    }

    return TRUE;
}

/*
 * A libpq connection does not survive the server going away, and it does
 * not repair itself.  PQstatus() used to be consulted exactly once, at
 * open, so a PostgreSQL restart under a running daemon left every
 * subsequent write failing with "no connection to the server" until
 * somebody restarted libreclaw.  Nothing surfaced: token usage, audit
 * entries, session saves, message tracking and inbox writes all silently
 * stopped persisting while the daemon looked healthy.  Observed in
 * production as a nine-hour hole.
 *
 * So: check the connection before every statement and PQreset() it when
 * it has died.
 *
 * Deliberately BEFORE the statement and never after.  A reset-and-retry
 * around a failed exec looks tempting and is wrong: once a statement has
 * been sent, a lost connection leaves it genuinely unknown whether the
 * server applied it, and re-sending would duplicate INSERTs -- extra
 * token_usage rows, extra audit entries, none of which have a unique
 * key to collide on.  Checking first is unambiguous, because a statement
 * that was never sent cannot have committed.
 *
 * The cost of that choice is exactly one lost write: the one in flight
 * at the instant the server goes away, whose failure is what marks the
 * connection dead for the check below.  Every statement after it
 * reconnects and succeeds.  Losing one row per outage in exchange for
 * never inventing one is the right side of that trade, and it is still
 * an enormous improvement on losing every row until a human notices.
 *
 * Caller must hold self->lock.
 */
static gboolean
pg_ensure_connected(LcPostgresDatabase *self)
{
    if (self->conn == NULL)
        return FALSE;

    if (PQstatus(self->conn) == CONNECTION_OK)
        (void) pg_socket_still_alive(self->conn);

    if (PQstatus(self->conn) == CONNECTION_OK) {
        if (self->conn_failures > 0) {
            g_message("PostgreSQL: connection restored after %u failed "
                      "statement(s)", self->conn_failures);
            self->conn_failures = 0;
        }
        return TRUE;
    }

    PQreset(self->conn);

    if (PQstatus(self->conn) == CONNECTION_OK) {
        g_message("PostgreSQL: connection lost and re-established%s",
                  self->conn_failures > 0 ? " (writes resume)" : "");
        self->conn_failures = 0;
        return TRUE;
    }

    /*
     * Still down.  Log the first failure and then back off
     * geometrically: an outage lasting hours would otherwise write one
     * line per attempted statement, which is how the last one got lost
     * in the noise.
     */
    self->conn_failures++;
    if (self->conn_failures == 1 ||
        (self->conn_failures & (self->conn_failures - 1)) == 0)
    {
        g_warning("PostgreSQL: connection is down and could not be "
                  "re-established (%u consecutive failures): %s",
                  self->conn_failures, PQerrorMessage(self->conn));
    }
    return FALSE;
}

/*
 * PQexec()/PQexecParams() with the connection checked first.
 *
 * Signature-compatible with the libpq calls they replace, so the call
 * sites differ only in the function name -- there are two dozen of them
 * and a reshaped signature would be two dozen chances to get a
 * parameter order wrong.
 *
 * Returns NULL when the connection cannot be restored.  Callers need no
 * new branch for that: PQresultStatus(NULL) is PGRES_FATAL_ERROR and
 * PQclear(NULL) is a no-op, so the existing error paths handle it, and
 * PQerrorMessage() still reports why.
 */
static PGresult *
pg_exec(LcPostgresDatabase *self, const gchar *sql)
{
    if (!pg_ensure_connected(self))
        return NULL;

    return PQexec(self->conn, sql);
}

static PGresult *
pg_exec_params(LcPostgresDatabase *self,
               const char         *command,
               int                 n_params,
               const Oid          *param_types,
               const char *const  *param_values,
               const int          *param_lengths,
               const int          *param_formats,
               int                 result_format)
{
    if (!pg_ensure_connected(self))
        return NULL;

    return PQexecParams(self->conn, command, n_params, param_types,
                        param_values, param_lengths, param_formats,
                        result_format);
}

/*
 * pg_getval — retrieve a text column from a PGresult, returning NULL
 * for SQL NULL values.
 */
static const gchar *
pg_getval(PGresult *res, int row, int col)
{
    if (PQgetisnull(res, row, col))
        return NULL;
    return PQgetvalue(res, row, col);
}

static gboolean
pg_exec_expect(PGconn *conn, const gchar *sql, gint n_params,
               const gchar *const *params, ExecStatusType want,
               PGresult **out_res)
{
    PGresult *res;

    res = PQexecParams(conn, sql, n_params, NULL, params, NULL, NULL, 0);
    if (PQresultStatus(res) != want) {
        PQclear(res);
        return FALSE;
    }

    if (out_res != NULL)
        *out_res = res;
    else
        PQclear(res);
    return TRUE;
}

static gboolean
pg_token_usage_has_totals(PGconn *conn, gboolean *has)
{
    PGresult *res;

    if (!pg_exec_expect(conn,
            "SELECT 1 FROM information_schema.columns "
            "WHERE table_schema = current_schema() "
            "  AND table_name = 'token_usage' "
            "  AND column_name = 'provider_total_micros'",
            0, NULL, PGRES_TUPLES_OK, &res))
        return FALSE;

    *has = PQntuples(res) > 0;
    PQclear(res);
    return TRUE;
}

/*
 * A nullable text column a database made by an older version has not got.
 * Looked for first: ALTER TABLE locks the table even when there is nothing
 * to add.
 */
static gboolean
pg_add_text_column(
    PGconn      *conn,
    const gchar *table,
    const gchar *column,
    GError     **error
){
    g_autofree gchar *find = g_strdup_printf(
        "SELECT 1 FROM information_schema.columns "
        "WHERE table_schema = current_schema() "
        "  AND table_name = '%s' AND column_name = '%s'", table, column);
    PGresult *res = PQexec(conn, find);
    gboolean ok = PQresultStatus(res) == PGRES_TUPLES_OK;

    if (ok && PQntuples(res) == 0) {
        g_autofree gchar *add = g_strdup_printf(
            "ALTER TABLE %s ADD COLUMN IF NOT EXISTS %s TEXT", table, column);

        PQclear(res);
        res = PQexec(conn, add);
        ok = PQresultStatus(res) == PGRES_COMMAND_OK;
    }
    if (!ok)
        g_set_error(error, LC_ERROR, LC_ERROR_DATABASE,
                    "Failed to add %s.%s: %s", table, column,
                    PQerrorMessage(conn));
    PQclear(res);
    return ok;
}

/*
 * pg_add_text_column for a column whose type is not text.  The caller
 * holds the connection lock.  Looked up first: ALTER TABLE locks the
 * table even when the column is already there.
 */
static gboolean
pg_add_column(
    PGconn      *conn,
    const gchar *table,
    const gchar *column,
    const gchar *sql_type,
    GError     **error
){
    g_autofree gchar *find = g_strdup_printf(
        "SELECT 1 FROM information_schema.columns "
        "WHERE table_schema = current_schema() "
        "  AND table_name = '%s' AND column_name = '%s'", table, column);
    PGresult *res = PQexec(conn, find);
    gboolean ok = PQresultStatus(res) == PGRES_TUPLES_OK;

    if (ok && PQntuples(res) == 0) {
        g_autofree gchar *add = g_strdup_printf(
            "ALTER TABLE %s ADD COLUMN IF NOT EXISTS %s %s",
            table, column, sql_type);

        PQclear(res);
        res = PQexec(conn, add);
        ok = PQresultStatus(res) == PGRES_COMMAND_OK;
    }
    if (!ok)
        g_set_error(error, LC_ERROR, LC_ERROR_DATABASE,
                    "Failed to add %s.%s: %s", table, column,
                    PQerrorMessage(conn));
    PQclear(res);
    return ok;
}

static gboolean
pg_restate_token_usage_totals(PGconn *conn, GError **error)
{
    g_autoptr(GPtrArray)  rows = NULL;
    g_autoptr(GHashTable) cli_sessions = NULL;
    PGresult             *res = NULL;
    gboolean              has = FALSE;
    gint                  ntuples;
    gint                  ri;
    guint                 i;

    if (!pg_token_usage_has_totals(conn, &has))
        return set_pg_error(error, conn, "inspect token_usage columns");
    if (has)
        return TRUE;

    if (!pg_exec_expect(conn,
            "LOCK TABLE token_usage IN ACCESS EXCLUSIVE MODE",
            0, NULL, PGRES_COMMAND_OK, NULL))
        goto fail;
    if (!pg_token_usage_has_totals(conn, &has))
        goto fail;
    if (has)
        return TRUE;

    if (!pg_exec_expect(conn,
            "ALTER TABLE token_usage ADD COLUMN provider_session TEXT, "
            "ADD COLUMN provider_total_micros BIGINT",
            0, NULL, PGRES_COMMAND_OK, NULL))
        goto fail;

    if (!pg_exec_expect(conn,
            "SELECT id, recorded_at, session_key, channel, room, provider, "
            "       model, input_tokens, output_tokens, cost_usd_micros "
            "FROM token_usage ORDER BY id",
            0, NULL, PGRES_TUPLES_OK, &res))
        goto fail;

    rows = g_ptr_array_new_with_free_func(
        (GDestroyNotify)lc_db_token_usage_free);
    ntuples = PQntuples(res);
    for (ri = 0; ri < ntuples; ri++) {
        g_ptr_array_add(rows, lc_db_token_usage_new(
            g_ascii_strtoll(PQgetvalue(res, ri, 0), NULL, 10),
            g_ascii_strtoll(PQgetvalue(res, ri, 1), NULL, 10),
            pg_getval(res, ri, 2),
            pg_getval(res, ri, 3),
            pg_getval(res, ri, 4),
            pg_getval(res, ri, 5),
            pg_getval(res, ri, 6),
            g_ascii_strtoll(PQgetvalue(res, ri, 7), NULL, 10),
            g_ascii_strtoll(PQgetvalue(res, ri, 8), NULL, 10),
            g_ascii_strtoll(PQgetvalue(res, ri, 9), NULL, 10)));
    }
    PQclear(res);

    if (!pg_exec_expect(conn,
            "SELECT session_key, ai_session_id FROM sessions "
            "WHERE ai_session_id IS NOT NULL",
            0, NULL, PGRES_TUPLES_OK, &res))
        goto fail;

    cli_sessions = g_hash_table_new_full(g_str_hash, g_str_equal,
                                         g_free, g_free);
    ntuples = PQntuples(res);
    for (ri = 0; ri < ntuples; ri++) {
        g_hash_table_insert(cli_sessions,
                            g_strdup(PQgetvalue(res, ri, 0)),
                            g_strdup(PQgetvalue(res, ri, 1)));
    }
    PQclear(res);

    lc_db_token_usage_restate_totals(rows, cli_sessions);

    for (i = 0; i < rows->len; i++) {
        LcDbTokenUsage   *row = g_ptr_array_index(rows, i);
        g_autofree gchar *cost_str = NULL;
        g_autofree gchar *total_str = NULL;
        g_autofree gchar *id_str = NULL;
        const gchar      *params[4];

        if (row->provider_total_micros < 0)
            continue;

        cost_str = g_strdup_printf("%" G_GINT64_FORMAT, row->cost_usd_micros);
        total_str = g_strdup_printf("%" G_GINT64_FORMAT,
                                    row->provider_total_micros);
        id_str = g_strdup_printf("%" G_GINT64_FORMAT, row->id);
        params[0] = cost_str;
        params[1] = row->provider_session;
        params[2] = total_str;
        params[3] = id_str;

        if (!pg_exec_expect(conn,
                "UPDATE token_usage SET cost_usd_micros = $1, "
                "provider_session = $2, provider_total_micros = $3 "
                "WHERE id = $4",
                4, params, PGRES_COMMAND_OK, NULL))
            goto fail;
    }

    return TRUE;

fail:
    /* The caller drops the connection, and its transaction with it. */
    return set_pg_error(error, conn, "restate token usage");
}

/* ================================================================= */
/* Interface implementation: lifecycle                                */
/* ================================================================= */

static gboolean
postgres_open(LcDatabase *base, const gchar *connstr, GError **error)
{
    LcPostgresDatabase *self = LC_POSTGRES_DATABASE(base);
    PGresult           *res;
    gboolean            ok = TRUE;
    gboolean            existed = FALSE;

    g_mutex_lock(&self->lock);

    if (self->conn != NULL) {
        g_set_error_literal(error, LC_ERROR, LC_ERROR_DATABASE,
                            "Database already open");
        g_mutex_unlock(&self->lock);
        return FALSE;
    }

    self->conn = PQconnectdb(connstr);
    if (PQstatus(self->conn) != CONNECTION_OK) {
        g_set_error(error, LC_ERROR, LC_ERROR_DATABASE,
                    "Failed to connect to PostgreSQL: %s",
                    PQerrorMessage(self->conn));
        PQfinish(self->conn);
        self->conn = NULL;
        g_mutex_unlock(&self->lock);
        return FALSE;
    }

    /*
     * Created means this open created the schema.  An empty database
     * that already has the tables is not new: a planted messages.yaml
     * must not be imported into it.  The lock serializes two opens
     * creating the schema.  The existence check and the CREATE
     * statements are one transaction.
     */
    res = PQexec(self->conn, "BEGIN");
    if (PQresultStatus(res) != PGRES_COMMAND_OK) {
        g_set_error(error, LC_ERROR, LC_ERROR_DATABASE,
                    "Failed to begin schema transaction: %s",
                    PQerrorMessage(self->conn));
        PQclear(res);
        PQfinish(self->conn);
        self->conn = NULL;
        g_mutex_unlock(&self->lock);
        return FALSE;
    }
    PQclear(res);

    res = PQexec(self->conn,
        "SELECT pg_advisory_xact_lock(hashtext('libreclaw-schema'), 0)");
    if (PQresultStatus(res) != PGRES_TUPLES_OK) {
        g_set_error(error, LC_ERROR, LC_ERROR_DATABASE,
                    "Failed to lock schema creation: %s",
                    PQerrorMessage(self->conn));
        PQclear(res);
        PQfinish(self->conn);
        self->conn = NULL;
        g_mutex_unlock(&self->lock);
        return FALSE;
    }
    PQclear(res);

    res = PQexec(self->conn,
        "SELECT EXISTS ("
        "  SELECT 1 FROM information_schema.tables"
        "  WHERE table_schema = current_schema()"
        "    AND table_name IN ('metadata', 'messages')"
        ")");
    if (PQresultStatus(res) != PGRES_TUPLES_OK || PQntuples(res) != 1) {
        g_set_error(error, LC_ERROR, LC_ERROR_DATABASE,
                    "Failed to inspect schema: %s",
                    PQerrorMessage(self->conn));
        PQclear(res);
        PQfinish(self->conn);
        self->conn = NULL;
        g_mutex_unlock(&self->lock);
        return FALSE;
    }
    existed = g_strcmp0(PQgetvalue(res, 0, 0), "t") == 0;
    PQclear(res);

    /* Create schema */
    res = PQexec(self->conn, SCHEMA_SQL);
    if (PQresultStatus(res) != PGRES_COMMAND_OK) {
        g_set_error(error, LC_ERROR, LC_ERROR_DATABASE,
                    "Failed to create schema: %s",
                    PQerrorMessage(self->conn));
        PQclear(res);
        PQfinish(self->conn);
        self->conn = NULL;
        g_mutex_unlock(&self->lock);
        return FALSE;
    }
    PQclear(res);

    /*
     * last_activity arrived after the sessions table.  CREATE TABLE
     * IF NOT EXISTS does not add a column to a database that already
     * has the table.  NULL loads as "now", not as the epoch.
     */
    res = PQexec(self->conn,
        "SELECT 1 FROM information_schema.columns "
        "WHERE table_schema = current_schema() "
        "  AND table_name = 'sessions' "
        "  AND column_name = 'last_activity'");
    if (PQresultStatus(res) != PGRES_TUPLES_OK) {
        g_set_error(error, LC_ERROR, LC_ERROR_DATABASE,
                    "Failed to inspect sessions columns: %s",
                    PQerrorMessage(self->conn));
        PQclear(res);
        PQfinish(self->conn);
        self->conn = NULL;
        g_mutex_unlock(&self->lock);
        return FALSE;
    }
    if (PQntuples(res) == 0) {
        PQclear(res);
        res = PQexec(self->conn,
            "ALTER TABLE sessions ADD COLUMN IF NOT EXISTS "
            "last_activity BIGINT");
        if (PQresultStatus(res) != PGRES_COMMAND_OK) {
            g_set_error(error, LC_ERROR, LC_ERROR_DATABASE,
                        "Failed to add sessions.last_activity: %s",
                        PQerrorMessage(self->conn));
            PQclear(res);
            PQfinish(self->conn);
            self->conn = NULL;
            g_mutex_unlock(&self->lock);
            return FALSE;
        }
    }
    PQclear(res);

    /*
     * generation is the persist counter a save or a deactivation
     * stamps.  CREATE TABLE IF NOT EXISTS does not add it to a
     * database that already has the table.  0 is older than every
     * write this release makes.
     */
    res = PQexec(self->conn,
        "SELECT 1 FROM information_schema.columns "
        "WHERE table_schema = current_schema() "
        "  AND table_name = 'sessions' "
        "  AND column_name = 'generation'");
    if (PQresultStatus(res) != PGRES_TUPLES_OK) {
        g_set_error(error, LC_ERROR, LC_ERROR_DATABASE,
                    "Failed to inspect sessions columns: %s",
                    PQerrorMessage(self->conn));
        PQclear(res);
        PQfinish(self->conn);
        self->conn = NULL;
        g_mutex_unlock(&self->lock);
        return FALSE;
    }
    if (PQntuples(res) == 0) {
        PQclear(res);
        res = PQexec(self->conn,
            "ALTER TABLE sessions ADD COLUMN IF NOT EXISTS generation "
            "BIGINT NOT NULL DEFAULT 0");
        if (PQresultStatus(res) != PGRES_COMMAND_OK) {
            g_set_error(error, LC_ERROR, LC_ERROR_DATABASE,
                        "Failed to add sessions.generation: %s",
                        PQerrorMessage(self->conn));
            PQclear(res);
            PQfinish(self->conn);
            self->conn = NULL;
            g_mutex_unlock(&self->lock);
            return FALSE;
        }
    }
    PQclear(res);

    /* Whose the ids are: NULL in a row stored before 0.48.0. */
    if (!pg_add_text_column(self->conn, "sessions", "ai_logins", error) ||
        !pg_add_text_column(self->conn, "archived_sessions", "ai_logins",
                            error)) {
        PQfinish(self->conn);
        self->conn = NULL;
        g_mutex_unlock(&self->lock);
        return FALSE;
    }

    if (!pg_restate_token_usage_totals(self->conn, error)) {
        PQfinish(self->conn);
        self->conn = NULL;
        g_mutex_unlock(&self->lock);
        return FALSE;
    }

    /*
     * The text of a tracked message, and whether its turn reached the
     * CLI.  NULL is unknown: a row written before those columns existed.
     */
    if (!pg_add_column(self->conn, "messages", "body", "TEXT", error) ||
        !pg_add_column(self->conn, "messages", "body_kept", "INTEGER",
                       error) ||
        !pg_add_column(self->conn, "messages", "turn_started", "INTEGER",
                       error) ||
        !pg_add_column(self->conn, "messages", "relayed", "INTEGER",
                       error) ||
        !pg_add_column(self->conn, "messages", "message_id", "TEXT",
                       error) ||
        !pg_add_column(self->conn, "messages", "thread_id", "TEXT",
                       error) ||
        !pg_add_column(self->conn, "messages", "task_id", "TEXT",
                       error) ||
        !pg_add_column(self->conn, "messages", "task_cgroup", "TEXT",
                       error) ||
        !pg_add_column(self->conn, "messages", "session_dir", "TEXT",
                       error) ||
        !pg_add_column(self->conn, "messages", "turn_facts", "INTEGER",
                       error)) {
        PQfinish(self->conn);
        self->conn = NULL;
        g_mutex_unlock(&self->lock);
        return FALSE;
    }

    res = PQexec(self->conn,
        "CREATE INDEX IF NOT EXISTS idx_token_usage_provider_session "
        "ON token_usage(provider_session)");
    if (PQresultStatus(res) != PGRES_COMMAND_OK) {
        g_set_error(error, LC_ERROR, LC_ERROR_DATABASE,
                    "Failed to index token_usage.provider_session: %s",
                    PQerrorMessage(self->conn));
        PQclear(res);
        PQfinish(self->conn);
        self->conn = NULL;
        g_mutex_unlock(&self->lock);
        return FALSE;
    }
    PQclear(res);

    res = PQexec(self->conn, "COMMIT");
    if (PQresultStatus(res) != PGRES_COMMAND_OK) {
        g_set_error(error, LC_ERROR, LC_ERROR_DATABASE,
                    "Failed to commit schema: %s",
                    PQerrorMessage(self->conn));
        PQclear(res);
        PQfinish(self->conn);
        self->conn = NULL;
        g_mutex_unlock(&self->lock);
        return FALSE;
    }
    PQclear(res);

    /* After commit: this open created the tables, or they were already there. */
    self->created = !existed;

    g_info("PostgreSQL database opened: %s",
           PQhost(self->conn) ? PQhost(self->conn) : "(local)");

    g_mutex_unlock(&self->lock);
    return ok;
}

static void
postgres_close(LcDatabase *base)
{
    LcPostgresDatabase *self = LC_POSTGRES_DATABASE(base);

    g_mutex_lock(&self->lock);
    if (self->conn != NULL) {
        PQfinish(self->conn);
        self->conn = NULL;
    }
    g_mutex_unlock(&self->lock);
}

static gboolean
postgres_is_open(LcDatabase *base)
{
    LcPostgresDatabase *self = LC_POSTGRES_DATABASE(base);
    gboolean            open;

    g_mutex_lock(&self->lock);
    open = self->conn != NULL;
    g_mutex_unlock(&self->lock);
    return open;
}

/*
 * postgres_exec — execute a compile-time constant SQL statement.
 *
 * Security: this function MUST only ever be called with a compile-time
 * constant SQL literal (schema DDL, PRAGMA, etc.).  It passes the
 * string directly to PQexec() without parameter binding, so any
 * call that constructs the SQL from runtime data would introduce SQL
 * injection.  For queries that include runtime values use
 * PQexecParams() instead, as is done for every other statement in
 * this file.
 */
static gboolean
postgres_exec(LcDatabase *base, const gchar *sql, GError **error)
{
    LcPostgresDatabase *self = LC_POSTGRES_DATABASE(base);
    PGresult           *res;

    g_return_val_if_fail(self->conn != NULL, FALSE);

    g_mutex_lock(&self->lock);
    res = pg_exec(self, sql);
    if (PQresultStatus(res) != PGRES_COMMAND_OK &&
        PQresultStatus(res) != PGRES_TUPLES_OK)
    {
        g_set_error(error, LC_ERROR, LC_ERROR_DATABASE,
                    "SQL exec failed: %s", PQerrorMessage(self->conn));
        PQclear(res);
        g_mutex_unlock(&self->lock);
        return FALSE;
    }

    PQclear(res);
    g_mutex_unlock(&self->lock);
    return TRUE;
}

/* ================================================================= */
/* Interface implementation: sessions                                 */
/* ================================================================= */

static gboolean
postgres_save_session(
    LcDatabase  *base,
    const gchar *session_key,
    const gchar *ai_session_id,
    const gchar *sender,
    const gchar *channel,
    const gchar *room,
    const gchar *prompt_preview,
    gint64       created_at,
    GError     **error
){
    LcPostgresDatabase *self = LC_POSTGRES_DATABASE(base);
    PGresult           *res;
    g_autofree gchar   *created_str = NULL;
    const gchar        *params[7];

    g_return_val_if_fail(self->conn != NULL, FALSE);

    created_str = g_strdup_printf("%" G_GINT64_FORMAT, created_at);

    params[0] = null_safe(session_key);
    params[1] = null_safe(ai_session_id);
    params[2] = null_safe(sender);
    params[3] = null_safe(channel);
    params[4] = null_safe(room);
    params[5] = null_safe(prompt_preview);
    params[6] = created_str;

    g_mutex_lock(&self->lock);
    res = pg_exec_params(self,
        "INSERT INTO sessions "
        "(session_key, ai_session_id, sender, channel, room, "
        " prompt_preview, created_at, active) "
        "VALUES ($1, $2, $3, $4, $5, $6, $7, 1) "
        "ON CONFLICT (session_key) DO UPDATE SET "
        "  ai_session_id  = EXCLUDED.ai_session_id, "
        "  ai_logins      = CASE "
        "      WHEN sessions.ai_session_id "
        "           IS NOT DISTINCT FROM EXCLUDED.ai_session_id "
        "      THEN sessions.ai_logins ELSE NULL END, "
        "  sender         = EXCLUDED.sender, "
        "  channel        = EXCLUDED.channel, "
        "  room           = EXCLUDED.room, "
        "  prompt_preview = EXCLUDED.prompt_preview, "
        "  created_at     = EXCLUDED.created_at, "
        "  active         = 1",
        7, NULL, params, NULL, NULL, 0);

    if (PQresultStatus(res) != PGRES_COMMAND_OK) {
        set_pg_error(error, self->conn, "save_session");
        PQclear(res);
        g_mutex_unlock(&self->lock);
        return FALSE;
    }

    PQclear(res);
    g_mutex_unlock(&self->lock);
    return TRUE;
}

static GPtrArray *
postgres_load_sessions(LcDatabase *base, GError **error)
{
    LcPostgresDatabase *self = LC_POSTGRES_DATABASE(base);
    PGresult           *res;
    GPtrArray          *rows;
    gint                ntuples, ri;

    g_return_val_if_fail(self->conn != NULL, NULL);

    g_mutex_lock(&self->lock);
    res = pg_exec_params(self,
        "SELECT session_key, ai_session_id, sender, channel, room, "
        "       prompt_preview, created_at, last_activity, ai_logins "
        "FROM sessions WHERE active = 1",
        0, NULL, NULL, NULL, NULL, 0);

    if (PQresultStatus(res) != PGRES_TUPLES_OK) {
        set_pg_error(error, self->conn, "load_sessions");
        PQclear(res);
        g_mutex_unlock(&self->lock);
        return NULL;
    }

    ntuples = PQntuples(res);
    rows = g_ptr_array_new_with_free_func(
        (GDestroyNotify)lc_db_session_free);

    for (ri = 0; ri < ntuples; ri++) {
        LcDbSession *row;

        row = lc_db_session_new(
            pg_getval(res, ri, 0),
            pg_getval(res, ri, 1),
            pg_getval(res, ri, 2),
            pg_getval(res, ri, 3),
            pg_getval(res, ri, 4),
            pg_getval(res, ri, 5),
            g_ascii_strtoll(PQgetvalue(res, ri, 6), NULL, 10));
        if (!PQgetisnull(res, ri, 7))
            row->last_activity = g_ascii_strtoll(
                PQgetvalue(res, ri, 7), NULL, 10);
        row->ai_logins = g_strdup(pg_getval(res, ri, 8));
        g_ptr_array_add(rows, row);
    }

    PQclear(res);
    g_mutex_unlock(&self->lock);
    return rows;
}

static gboolean
postgres_remove_session(
    LcDatabase  *base,
    const gchar *session_key,
    GError     **error
){
    LcPostgresDatabase *self = LC_POSTGRES_DATABASE(base);
    PGresult           *res;
    const gchar        *params[1];

    g_return_val_if_fail(self->conn != NULL, FALSE);

    /* Mark inactive instead of deleting to preserve history */
    params[0] = session_key;

    g_mutex_lock(&self->lock);
    res = pg_exec_params(self,
        "UPDATE sessions SET active = 0 WHERE session_key = $1",
        1, NULL, params, NULL, NULL, 0);

    if (PQresultStatus(res) != PGRES_COMMAND_OK) {
        set_pg_error(error, self->conn, "remove_session");
        PQclear(res);
        g_mutex_unlock(&self->lock);
        return FALSE;
    }

    PQclear(res);
    g_mutex_unlock(&self->lock);
    return TRUE;
}

static gboolean
postgres_set_session_last_activity(
    LcDatabase  *base,
    const gchar *session_key,
    gint64       last_activity,
    GError     **error
){
    LcPostgresDatabase *self = LC_POSTGRES_DATABASE(base);
    PGresult           *res;
    g_autofree gchar   *activity = NULL;
    const gchar        *params[2];
    const gchar        *tuples;

    g_return_val_if_fail(self->conn != NULL, FALSE);

    activity = g_strdup_printf("%" G_GINT64_FORMAT, last_activity);
    params[0] = activity;
    params[1] = session_key;

    g_mutex_lock(&self->lock);
    res = pg_exec_params(self,
        "UPDATE sessions SET last_activity = $1 WHERE session_key = $2",
        2, NULL, params, NULL, NULL, 0);

    if (PQresultStatus(res) != PGRES_COMMAND_OK) {
        set_pg_error(error, self->conn, "set_session_last_activity");
        PQclear(res);
        g_mutex_unlock(&self->lock);
        return FALSE;
    }

    tuples = PQcmdTuples(res);
    if (tuples == NULL || tuples[0] == '\0' || g_strcmp0(tuples, "0") == 0) {
        g_set_error(error, LC_ERROR, LC_ERROR_API_NOT_FOUND,
                    "No session with key '%s'", session_key);
        PQclear(res);
        g_mutex_unlock(&self->lock);
        return FALSE;
    }

    PQclear(res);
    g_mutex_unlock(&self->lock);
    return TRUE;
}

/* ================================================================= */
/* Interface implementation: archived sessions                        */
/* ================================================================= */

static gboolean
postgres_save_archived_session(
    LcDatabase  *base,
    const gchar *key,
    const gchar *ai_session_id,
    const gchar *prompt_preview,
    gint64       created_at,
    gint64       closed_at,
    GError     **error
){
    LcPostgresDatabase *self = LC_POSTGRES_DATABASE(base);
    PGresult           *res;
    g_autofree gchar   *created_str = NULL;
    g_autofree gchar   *closed_str  = NULL;
    const gchar        *params[5];

    g_return_val_if_fail(self->conn != NULL, FALSE);

    created_str = g_strdup_printf("%" G_GINT64_FORMAT, created_at);
    closed_str  = g_strdup_printf("%" G_GINT64_FORMAT, closed_at);

    params[0] = null_safe(key);
    params[1] = null_safe(ai_session_id);
    params[2] = null_safe(prompt_preview);
    params[3] = created_str;
    params[4] = closed_str;

    g_mutex_lock(&self->lock);
    res = pg_exec_params(self,
        "INSERT INTO archived_sessions "
        "(key, ai_session_id, prompt_preview, created_at, closed_at) "
        "VALUES ($1, $2, $3, $4, $5)",
        5, NULL, params, NULL, NULL, 0);

    if (PQresultStatus(res) != PGRES_COMMAND_OK) {
        set_pg_error(error, self->conn, "save_archived_session");
        PQclear(res);
        g_mutex_unlock(&self->lock);
        return FALSE;
    }

    PQclear(res);
    g_mutex_unlock(&self->lock);
    return TRUE;
}

static GPtrArray *
postgres_load_archived_sessions(LcDatabase *base, GError **error)
{
    LcPostgresDatabase *self = LC_POSTGRES_DATABASE(base);
    PGresult           *res;
    GPtrArray          *rows;
    gint                ntuples, ri;

    g_return_val_if_fail(self->conn != NULL, NULL);

    g_mutex_lock(&self->lock);
    res = pg_exec_params(self,
        "SELECT key, ai_session_id, prompt_preview, created_at, closed_at, "
        "       ai_logins FROM archived_sessions ORDER BY closed_at DESC",
        0, NULL, NULL, NULL, NULL, 0);

    if (PQresultStatus(res) != PGRES_TUPLES_OK) {
        set_pg_error(error, self->conn, "load_archived_sessions");
        PQclear(res);
        g_mutex_unlock(&self->lock);
        return NULL;
    }

    ntuples = PQntuples(res);
    rows = g_ptr_array_new_with_free_func(
        (GDestroyNotify)lc_db_archived_session_free);

    for (ri = 0; ri < ntuples; ri++) {
        LcDbArchivedSession *row = lc_db_archived_session_new(
            pg_getval(res, ri, 0),
            pg_getval(res, ri, 1),
            pg_getval(res, ri, 2),
            g_ascii_strtoll(PQgetvalue(res, ri, 3), NULL, 10),
            g_ascii_strtoll(PQgetvalue(res, ri, 4), NULL, 10));

        row->ai_logins = g_strdup(pg_getval(res, ri, 5));
        g_ptr_array_add(rows, row);
    }

    PQclear(res);
    g_mutex_unlock(&self->lock);
    return rows;
}

static gboolean
postgres_remove_archived_session(
    LcDatabase  *base,
    const gchar *ai_session_id,
    GError     **error
){
    LcPostgresDatabase *self = LC_POSTGRES_DATABASE(base);
    PGresult           *res;
    const gchar        *params[1];

    g_return_val_if_fail(self->conn != NULL, FALSE);

    params[0] = ai_session_id;

    g_mutex_lock(&self->lock);
    res = pg_exec_params(self,
        "DELETE FROM archived_sessions WHERE ai_session_id = $1",
        1, NULL, params, NULL, NULL, 0);

    if (PQresultStatus(res) != PGRES_COMMAND_OK) {
        set_pg_error(error, self->conn, "remove_archived_session");
        PQclear(res);
        g_mutex_unlock(&self->lock);
        return FALSE;
    }

    PQclear(res);
    g_mutex_unlock(&self->lock);
    return TRUE;
}

/* ================================================================= */
/* Interface implementation: messages                                 */
/* ================================================================= */

static gboolean
postgres_save_message(
    LcDatabase  *base,
    const gchar *id,
    const gchar *session_key,
    const gchar *ai_session_id,
    const gchar *channel,
    const gchar *room,
    const gchar *sender,
    const gchar *body_preview,
    gint64       received_at,
    GError     **error
){
    LcPostgresDatabase *self = LC_POSTGRES_DATABASE(base);
    PGresult           *res;
    g_autofree gchar   *received_str = NULL;
    const gchar        *params[8];

    g_return_val_if_fail(self->conn != NULL, FALSE);

    received_str = g_strdup_printf("%" G_GINT64_FORMAT, received_at);

    params[0] = null_safe(id);
    params[1] = null_safe(session_key);
    params[2] = null_safe(ai_session_id);
    params[3] = null_safe(channel);
    params[4] = null_safe(room);
    params[5] = null_safe(sender);
    params[6] = null_safe(body_preview);
    params[7] = received_str;

    g_mutex_lock(&self->lock);
    res = pg_exec_params(self,
        "INSERT INTO messages "
        "(id, session_key, ai_session_id, channel, room, sender, "
        " body_preview, received_at) "
        "VALUES ($1, $2, $3, $4, $5, $6, $7, $8) "
        "ON CONFLICT (id) DO UPDATE SET "
        "  session_key    = EXCLUDED.session_key, "
        "  ai_session_id  = EXCLUDED.ai_session_id, "
        "  channel        = EXCLUDED.channel, "
        "  room           = EXCLUDED.room, "
        "  sender         = EXCLUDED.sender, "
        "  body_preview   = EXCLUDED.body_preview, "
        "  received_at    = EXCLUDED.received_at",
        8, NULL, params, NULL, NULL, 0);

    if (PQresultStatus(res) != PGRES_COMMAND_OK) {
        set_pg_error(error, self->conn, "save_message");
        PQclear(res);
        g_mutex_unlock(&self->lock);
        return FALSE;
    }

    PQclear(res);
    g_mutex_unlock(&self->lock);
    return TRUE;
}

static gboolean
postgres_save_message_resume(
    LcDatabase  *base,
    const gchar *id,
    const gchar *session_key,
    const gchar *ai_session_id,
    const gchar *channel,
    const gchar *room,
    const gchar *sender,
    const gchar *body_preview,
    gint64       received_at,
    const gchar *body,
    gint         body_kept,
    gint         turn_started,
    GError     **error
){
    LcPostgresDatabase *self = LC_POSTGRES_DATABASE(base);
    PGresult           *res;
    g_autofree gchar   *received_str = NULL;
    g_autofree gchar   *kept_str = NULL;
    g_autofree gchar   *started_str = NULL;
    const gchar        *params[11];

    g_return_val_if_fail(self->conn != NULL, FALSE);

    received_str = g_strdup_printf("%" G_GINT64_FORMAT, received_at);
    if (body_kept >= 0)
        kept_str = g_strdup_printf("%d", body_kept);
    if (turn_started >= 0)
        started_str = g_strdup_printf("%d", turn_started);

    params[0] = null_safe(id);
    params[1] = null_safe(session_key);
    params[2] = null_safe(ai_session_id);
    params[3] = null_safe(channel);
    params[4] = null_safe(room);
    params[5] = null_safe(sender);
    params[6] = null_safe(body_preview);
    params[7] = received_str;
    params[8] = (body_kept == 1 && body != NULL) ? body : NULL;
    params[9] = kept_str;
    params[10] = started_str;

    g_mutex_lock(&self->lock);
    res = pg_exec_params(self,
        "INSERT INTO messages "
        "(id, session_key, ai_session_id, channel, room, sender, "
        " body_preview, received_at, body, body_kept, turn_started) "
        "VALUES ($1, $2, $3, $4, $5, $6, $7, $8, $9, $10, $11) "
        "ON CONFLICT (id) DO UPDATE SET "
        "  session_key    = EXCLUDED.session_key, "
        "  ai_session_id  = EXCLUDED.ai_session_id, "
        "  channel        = EXCLUDED.channel, "
        "  room           = EXCLUDED.room, "
        "  sender         = EXCLUDED.sender, "
        "  body_preview   = EXCLUDED.body_preview, "
        "  received_at    = EXCLUDED.received_at, "
        "  body           = EXCLUDED.body, "
        "  body_kept      = EXCLUDED.body_kept, "
        "  turn_started   = CASE WHEN messages.turn_started = 1 "
        "    THEN 1 ELSE EXCLUDED.turn_started END",
        11, NULL, params, NULL, NULL, 0);

    if (PQresultStatus(res) != PGRES_COMMAND_OK) {
        set_pg_error(error, self->conn, "save_message_resume");
        PQclear(res);
        g_mutex_unlock(&self->lock);
        return FALSE;
    }

    PQclear(res);
    g_mutex_unlock(&self->lock);
    return TRUE;
}

static gboolean
postgres_save_message_turn(
    LcDatabase  *base,
    const gchar *id,
    const gchar *session_key,
    const gchar *ai_session_id,
    const gchar *channel,
    const gchar *room,
    const gchar *sender,
    const gchar *body_preview,
    gint64       received_at,
    const gchar *body,
    gint         body_kept,
    gint         turn_started,
    gint         relayed,
    const gchar *message_id,
    const gchar *thread_id,
    const gchar *task_id,
    const gchar *task_cgroup,
    const gchar *session_dir,
    gint         turn_facts,
    GError     **error
){
    LcPostgresDatabase *self = LC_POSTGRES_DATABASE(base);
    PGresult           *res;
    g_autofree gchar   *received_str = NULL;
    g_autofree gchar   *kept_str = NULL;
    g_autofree gchar   *started_str = NULL;
    g_autofree gchar   *relayed_str = NULL;
    g_autofree gchar   *facts_str = NULL;
    const gchar        *params[18];
    gboolean            known;

    g_return_val_if_fail(self->conn != NULL, FALSE);

    received_str = g_strdup_printf("%" G_GINT64_FORMAT, received_at);
    if (body_kept >= 0)
        kept_str = g_strdup_printf("%d", body_kept);
    if (turn_started >= 0)
        started_str = g_strdup_printf("%d", turn_started);
    known = (turn_facts == 1);
    if (known) {
        facts_str = g_strdup("1");
        if (relayed >= 0)
            relayed_str = g_strdup_printf("%d", relayed);
    }

    params[0] = null_safe(id);
    params[1] = null_safe(session_key);
    params[2] = null_safe(ai_session_id);
    params[3] = null_safe(channel);
    params[4] = null_safe(room);
    params[5] = null_safe(sender);
    params[6] = null_safe(body_preview);
    params[7] = received_str;
    params[8] = (body_kept == 1 && body != NULL) ? body : NULL;
    params[9] = kept_str;
    params[10] = started_str;
    params[11] = relayed_str;
    params[12] = known ? message_id : NULL;
    params[13] = known ? thread_id : NULL;
    params[14] = known ? task_id : NULL;
    params[15] = known ? task_cgroup : NULL;
    params[16] = known ? session_dir : NULL;
    params[17] = facts_str;

    g_mutex_lock(&self->lock);
    res = pg_exec_params(self,
        "INSERT INTO messages "
        "(id, session_key, ai_session_id, channel, room, sender, "
        " body_preview, received_at, body, body_kept, turn_started, "
        " relayed, message_id, thread_id, task_id, task_cgroup, "
        " session_dir, turn_facts) "
        "VALUES ($1, $2, $3, $4, $5, $6, $7, $8, $9, $10, $11, "
        "        $12, $13, $14, $15, $16, $17, $18) "
        "ON CONFLICT (id) DO UPDATE SET "
        "  session_key    = EXCLUDED.session_key, "
        "  ai_session_id  = EXCLUDED.ai_session_id, "
        "  channel        = EXCLUDED.channel, "
        "  room           = EXCLUDED.room, "
        "  sender         = EXCLUDED.sender, "
        "  body_preview   = EXCLUDED.body_preview, "
        "  received_at    = EXCLUDED.received_at, "
        "  body           = EXCLUDED.body, "
        "  body_kept      = EXCLUDED.body_kept, "
        "  turn_started   = CASE WHEN messages.turn_started = 1 "
        "    THEN 1 ELSE EXCLUDED.turn_started END, "
        "  relayed        = CASE WHEN messages.turn_facts = 1 "
        "    AND (EXCLUDED.turn_facts IS NULL OR EXCLUDED.turn_facts != 1) "
        "    THEN messages.relayed ELSE EXCLUDED.relayed END, "
        "  message_id     = CASE WHEN messages.turn_facts = 1 "
        "    AND (EXCLUDED.turn_facts IS NULL OR EXCLUDED.turn_facts != 1) "
        "    THEN messages.message_id ELSE EXCLUDED.message_id END, "
        "  thread_id      = CASE WHEN messages.turn_facts = 1 "
        "    AND (EXCLUDED.turn_facts IS NULL OR EXCLUDED.turn_facts != 1) "
        "    THEN messages.thread_id ELSE EXCLUDED.thread_id END, "
        "  task_id        = CASE WHEN messages.turn_facts = 1 "
        "    AND (EXCLUDED.turn_facts IS NULL OR EXCLUDED.turn_facts != 1) "
        "    THEN messages.task_id ELSE EXCLUDED.task_id END, "
        "  task_cgroup    = CASE WHEN messages.turn_facts = 1 "
        "    AND (EXCLUDED.turn_facts IS NULL OR EXCLUDED.turn_facts != 1) "
        "    THEN messages.task_cgroup ELSE EXCLUDED.task_cgroup END, "
        "  session_dir    = CASE WHEN messages.turn_facts = 1 "
        "    AND (EXCLUDED.turn_facts IS NULL OR EXCLUDED.turn_facts != 1) "
        "    THEN messages.session_dir ELSE EXCLUDED.session_dir END, "
        "  turn_facts     = CASE WHEN messages.turn_facts = 1 THEN 1 "
        "    WHEN EXCLUDED.turn_facts = 1 THEN 1 "
        "    ELSE EXCLUDED.turn_facts END",
        18, NULL, params, NULL, NULL, 0);

    if (PQresultStatus(res) != PGRES_COMMAND_OK) {
        set_pg_error(error, self->conn, "save_message_turn");
        PQclear(res);
        g_mutex_unlock(&self->lock);
        return FALSE;
    }

    PQclear(res);
    g_mutex_unlock(&self->lock);
    return TRUE;
}

static gboolean
postgres_mark_message_started(
    LcDatabase  *base,
    const gchar *id,
    GError     **error
){
    LcPostgresDatabase *self = LC_POSTGRES_DATABASE(base);
    PGresult           *res;
    const gchar        *params[1];

    g_return_val_if_fail(self->conn != NULL, FALSE);

    params[0] = id;

    g_mutex_lock(&self->lock);
    res = pg_exec_params(self,
        "UPDATE messages SET turn_started = 1 WHERE id = $1",
        1, NULL, params, NULL, NULL, 0);

    if (PQresultStatus(res) != PGRES_COMMAND_OK) {
        set_pg_error(error, self->conn, "mark_message_started");
        PQclear(res);
        g_mutex_unlock(&self->lock);
        return FALSE;
    }

    if (g_strcmp0(PQcmdTuples(res), "0") == 0) {
        g_set_error(error, LC_ERROR, LC_ERROR_DATABASE,
                    "mark_message_started: no message '%s'", id);
        PQclear(res);
        g_mutex_unlock(&self->lock);
        return FALSE;
    }

    PQclear(res);
    g_mutex_unlock(&self->lock);
    return TRUE;
}

/* Only the text "0" or "1" is a stored flag.  NULL and anything else
 * are unknown. */
static gint
pg_flag_01(PGresult *res, gint row, gint col)
{
    const gchar *text;

    if (PQgetisnull(res, row, col))
        return -1;
    text = PQgetvalue(res, row, col);
    if (g_strcmp0(text, "0") == 0)
        return 0;
    if (g_strcmp0(text, "1") == 0)
        return 1;
    return -1;
}

/* See LC_DB_MESSAGE_ROWS_MAX.  Bytes, not characters. */
#define BOUNDED(col, max) \
    "CASE WHEN octet_length(" col ") > " max \
    " THEN repeat('0', " max " + 1) ELSE " col " END"

static GPtrArray *
postgres_load_messages(LcDatabase *base, GError **error)
{
    LcPostgresDatabase *self = LC_POSTGRES_DATABASE(base);
    PGresult           *res;
    GPtrArray          *rows;
    gsize               kept_bytes = 0;
    guint               left_out = 0;
    gint                ntuples, ri;

    g_return_val_if_fail(self->conn != NULL, NULL);

    g_mutex_lock(&self->lock);
    res = pg_exec_params(self,
        "SELECT CASE WHEN octet_length(id) <= "
        LC_DB_MESSAGE_ID_READ " THEN id END, "
        BOUNDED("session_key", LC_DB_MESSAGE_WORD_READ) ", "
        BOUNDED("ai_session_id", LC_DB_MESSAGE_WORD_READ) ", "
        BOUNDED("channel", LC_DB_MESSAGE_WORD_READ) ", "
        BOUNDED("room", LC_DB_MESSAGE_WORD_READ) ", "
        BOUNDED("sender", LC_DB_MESSAGE_WORD_READ) ", "
        BOUNDED("body_preview", LC_DB_MESSAGE_BODY_READ) ", "
        "received_at, "
        BOUNDED("body", LC_DB_MESSAGE_BODY_READ) ", "
        "body_kept, turn_started, relayed, "
        BOUNDED("message_id", LC_DB_MESSAGE_WORD_READ) ", "
        BOUNDED("thread_id", LC_DB_MESSAGE_WORD_READ) ", "
        BOUNDED("task_id", LC_DB_MESSAGE_WORD_READ) ", "
        BOUNDED("task_cgroup", LC_DB_MESSAGE_PATH_READ) ", "
        BOUNDED("session_dir", LC_DB_MESSAGE_PATH_READ) ", "
        "turn_facts "
        "FROM messages ORDER BY received_at ASC "
        "LIMIT " LC_DB_MESSAGE_ROWS_LIMIT,
        0, NULL, NULL, NULL, NULL, 0);

    if (PQresultStatus(res) != PGRES_TUPLES_OK) {
        set_pg_error(error, self->conn, "load_messages");
        PQclear(res);
        g_mutex_unlock(&self->lock);
        return NULL;
    }

    ntuples = PQntuples(res);
    rows = g_ptr_array_new_with_free_func(
        (GDestroyNotify)lc_db_message_free);

    for (ri = 0; ri < ntuples; ri++) {
        LcDbMessage *row;
        gint kept;

        if (ri >= LC_DB_MESSAGE_ROWS_MAX || PQgetisnull(res, ri, 0)) {
            left_out++;
            continue;
        }

        row = lc_db_message_new(
            pg_getval(res, ri, 0),
            pg_getval(res, ri, 1),
            pg_getval(res, ri, 2),
            pg_getval(res, ri, 3),
            pg_getval(res, ri, 4),
            pg_getval(res, ri, 5),
            pg_getval(res, ri, 6),
            g_ascii_strtoll(PQgetvalue(res, ri, 7), NULL, 10));
        kept = pg_flag_01(res, ri, 9);
        row->turn_started = pg_flag_01(res, ri, 10);
        row->body_kept = kept;
        row->turn_facts = pg_flag_01(res, ri, 17);
        if (row->turn_facts == 1) {
            row->relayed = pg_flag_01(res, ri, 11);
            row->message_id = g_strdup(pg_getval(res, ri, 12));
            row->thread_id = g_strdup(pg_getval(res, ri, 13));
            row->task_id = g_strdup(pg_getval(res, ri, 14));
            row->task_cgroup = g_strdup(pg_getval(res, ri, 15));
            row->session_dir = g_strdup(pg_getval(res, ri, 16));
        } else {
            row->turn_facts = -1;
            row->relayed = -1;
        }
        if (kept == 1) {
            const gchar *body;

            body = pg_getval(res, ri, 8);
            if (body == NULL)
                row->body_kept = 0;
            else if ((kept_bytes += strlen(body)) >
                     LC_MESSAGE_TRACKER_KEPT_MAX)
                row->body_kept = -1;
            else
                row->body = g_strdup(body);
        }
        g_ptr_array_add(rows, row);
    }

    PQclear(res);
    g_mutex_unlock(&self->lock);
    if (left_out > 0)
        g_warning("Tracked messages: some rows were not read: the table has "
                  "more than %d, or an id is too long",
                  LC_DB_MESSAGE_ROWS_MAX);
    return rows;
}

static gboolean
postgres_remove_message(
    LcDatabase  *base,
    const gchar *id,
    GError     **error
){
    LcPostgresDatabase *self = LC_POSTGRES_DATABASE(base);
    PGresult           *res;
    const gchar        *params[1];

    g_return_val_if_fail(self->conn != NULL, FALSE);

    params[0] = id;

    g_mutex_lock(&self->lock);
    res = pg_exec_params(self,
        "DELETE FROM messages WHERE id = $1",
        1, NULL, params, NULL, NULL, 0);

    if (PQresultStatus(res) != PGRES_COMMAND_OK) {
        set_pg_error(error, self->conn, "remove_message");
        PQclear(res);
        g_mutex_unlock(&self->lock);
        return FALSE;
    }

    PQclear(res);
    g_mutex_unlock(&self->lock);
    return TRUE;
}

static guint
postgres_load_next_seq(LcDatabase *base)
{
    LcPostgresDatabase *self = LC_POSTGRES_DATABASE(base);
    PGresult           *res;
    guint               val = 1;

    if (self->conn == NULL)
        return 1;

    g_mutex_lock(&self->lock);
    res = pg_exec_params(self,
        "SELECT value FROM metadata WHERE key = 'next_seq'",
        0, NULL, NULL, NULL, NULL, 0);

    if (PQresultStatus(res) != PGRES_TUPLES_OK || PQntuples(res) == 0) {
        PQclear(res);
        g_mutex_unlock(&self->lock);
        return 1;
    }

    {
        const gchar *text;

        text = PQgetvalue(res, 0, 0);
        if (text != NULL) {
            gint64 v;

            v = g_ascii_strtoll(text, NULL, 10);
            if (v > 0)
                val = (guint)v;
        }
    }

    PQclear(res);
    g_mutex_unlock(&self->lock);
    return val;
}

static gboolean
postgres_save_next_seq(LcDatabase *base, guint seq, GError **error)
{
    LcPostgresDatabase *self = LC_POSTGRES_DATABASE(base);
    PGresult           *res;
    g_autofree gchar   *val = NULL;
    const gchar        *params[1];

    g_return_val_if_fail(self->conn != NULL, FALSE);

    val = g_strdup_printf("%u", seq);
    params[0] = val;

    g_mutex_lock(&self->lock);
    res = pg_exec_params(self,
        "INSERT INTO metadata (key, value) VALUES ('next_seq', $1) "
        "ON CONFLICT (key) DO UPDATE SET value = EXCLUDED.value",
        1, NULL, params, NULL, NULL, 0);

    if (PQresultStatus(res) != PGRES_COMMAND_OK) {
        set_pg_error(error, self->conn, "save_next_seq");
        PQclear(res);
        g_mutex_unlock(&self->lock);
        return FALSE;
    }

    PQclear(res);
    g_mutex_unlock(&self->lock);
    return TRUE;
}

/* ================================================================= */
/* Interface implementation: audit                                    */
/* ================================================================= */

static gboolean
postgres_add_audit_entry(
    LcDatabase  *base,
    const gchar *action,
    const gchar *channel,
    const gchar *room,
    const gchar *sender,
    const gchar *session_key,
    const gchar *detail,
    GError     **error
){
    LcPostgresDatabase *self = LC_POSTGRES_DATABASE(base);
    PGresult           *res;
    g_autofree gchar   *ts_str = NULL;
    const gchar        *params[7];
    gint64              now;

    g_return_val_if_fail(self->conn != NULL, FALSE);

    now = g_get_real_time() / G_USEC_PER_SEC;
    ts_str = g_strdup_printf("%" G_GINT64_FORMAT, now);

    params[0] = ts_str;
    params[1] = null_safe(action);
    params[2] = channel;    /* NULL passes SQL NULL */
    params[3] = room;
    params[4] = sender;
    params[5] = session_key;
    params[6] = detail;

    g_mutex_lock(&self->lock);
    res = pg_exec_params(self,
        "INSERT INTO audit_log "
        "(timestamp, action, channel, room, sender, session_key, detail) "
        "VALUES ($1, $2, $3, $4, $5, $6, $7)",
        7, NULL, params, NULL, NULL, 0);

    if (PQresultStatus(res) != PGRES_COMMAND_OK) {
        set_pg_error(error, self->conn, "add_audit_entry");
        PQclear(res);
        g_mutex_unlock(&self->lock);
        return FALSE;
    }

    PQclear(res);
    g_mutex_unlock(&self->lock);
    return TRUE;
}

static GPtrArray *
postgres_query_audit(
    LcDatabase  *base,
    const gchar *action,
    const gchar *channel,
    const gchar *sender,
    gint64       since,
    gint         limit,
    GError     **error
){
    LcPostgresDatabase *self = LC_POSTGRES_DATABASE(base);
    GString            *sql;
    GPtrArray          *param_values;
    g_autofree gchar   *since_str = NULL;
    g_autofree gchar   *limit_str = NULL;
    PGresult           *res;
    GPtrArray          *rows;
    gint                ntuples, ri;
    gint                param_idx = 1;

    g_return_val_if_fail(self->conn != NULL, NULL);

    sql = g_string_new(
        "SELECT id, timestamp, action, channel, room, sender, "
        "       session_key, detail "
        "FROM audit_log WHERE 1=1");
    param_values = g_ptr_array_new();

    if (action != NULL) {
        g_string_append_printf(sql, " AND action = $%d", param_idx++);
        g_ptr_array_add(param_values, (gpointer)action);
    }
    if (channel != NULL) {
        g_string_append_printf(sql, " AND channel = $%d", param_idx++);
        g_ptr_array_add(param_values, (gpointer)channel);
    }
    if (sender != NULL) {
        g_string_append_printf(sql, " AND sender = $%d", param_idx++);
        g_ptr_array_add(param_values, (gpointer)sender);
    }
    if (since > 0) {
        since_str = g_strdup_printf("%" G_GINT64_FORMAT, since);
        g_string_append_printf(sql, " AND timestamp >= $%d", param_idx++);
        g_ptr_array_add(param_values, since_str);
    }

    g_string_append(sql, " ORDER BY timestamp DESC");

    if (limit > 0) {
        limit_str = g_strdup_printf("%d", limit);
        g_string_append_printf(sql, " LIMIT $%d", param_idx++);
        g_ptr_array_add(param_values, limit_str);
    }

    g_mutex_lock(&self->lock);
    res = pg_exec_params(self, sql->str,
                       (gint)param_values->len, NULL,
                       (const gchar * const *)param_values->pdata,
                       NULL, NULL, 0);

    g_string_free(sql, TRUE);
    g_ptr_array_unref(param_values);

    if (PQresultStatus(res) != PGRES_TUPLES_OK) {
        set_pg_error(error, self->conn, "query_audit");
        PQclear(res);
        g_mutex_unlock(&self->lock);
        return NULL;
    }

    ntuples = PQntuples(res);
    rows = g_ptr_array_new_with_free_func(
        (GDestroyNotify)lc_db_audit_entry_free);

    for (ri = 0; ri < ntuples; ri++) {
        g_ptr_array_add(rows, lc_db_audit_entry_new(
            g_ascii_strtoll(PQgetvalue(res, ri, 0), NULL, 10),
            g_ascii_strtoll(PQgetvalue(res, ri, 1), NULL, 10),
            pg_getval(res, ri, 2),
            pg_getval(res, ri, 3),
            pg_getval(res, ri, 4),
            pg_getval(res, ri, 5),
            pg_getval(res, ri, 6),
            pg_getval(res, ri, 7)));
    }

    PQclear(res);
    g_mutex_unlock(&self->lock);
    return rows;
}

/* ================================================================= */
/* GObject boilerplate                                                */
/* ================================================================= */

static void
lc_postgres_database_dispose(GObject *object)
{
    LcPostgresDatabase *self = LC_POSTGRES_DATABASE(object);

    g_mutex_lock(&self->lock);
    if (self->conn != NULL) {
        PQfinish(self->conn);
        self->conn = NULL;
    }
    g_mutex_unlock(&self->lock);
    g_mutex_clear(&self->lock);

    G_OBJECT_CLASS(lc_postgres_database_parent_class)->dispose(object);
}

/* ================================================================= */
/* Skill runs (Since 0.24.0)                                          */
/* ================================================================= */

static gboolean
postgres_add_skill_run(
    LcDatabase  *base,
    const gchar *skill_name,
    const gchar *session_key,
    const gchar *channel,
    const gchar *room,
    const gchar *sender,
    const gchar *trigger_matched,
    const gchar *outcome,
    const gchar *detail,
    gint64       recorded_at,
    GError     **error
){
    LcPostgresDatabase *self = LC_POSTGRES_DATABASE(base);
    PGresult           *res;
    g_autofree gchar   *ts_str = NULL;
    const gchar        *params[9];

    g_return_val_if_fail(self->conn != NULL, FALSE);

    if (recorded_at <= 0)
        recorded_at = g_get_real_time() / G_USEC_PER_SEC;
    ts_str = g_strdup_printf("%" G_GINT64_FORMAT, recorded_at);

    params[0] = ts_str;
    params[1] = null_safe(skill_name);
    params[2] = session_key;     /* NULL passes SQL NULL */
    params[3] = channel;
    params[4] = room;
    params[5] = sender;
    params[6] = trigger_matched;
    params[7] = outcome;
    params[8] = detail;

    g_mutex_lock(&self->lock);
    res = pg_exec_params(self,
        "INSERT INTO skill_runs "
        "(recorded_at, skill_name, session_key, channel, room, sender, "
        " trigger_matched, outcome, detail) "
        "VALUES ($1, $2, $3, $4, $5, $6, $7, $8, $9)",
        9, NULL, params, NULL, NULL, 0);

    if (PQresultStatus(res) != PGRES_COMMAND_OK) {
        set_pg_error(error, self->conn, "add_skill_run");
        PQclear(res);
        g_mutex_unlock(&self->lock);
        return FALSE;
    }

    PQclear(res);
    g_mutex_unlock(&self->lock);
    return TRUE;
}

static GPtrArray *
postgres_query_skill_runs(
    LcDatabase  *base,
    const gchar *skill_name,
    const gchar *outcome,
    gint64       since,
    gint         limit,
    GError     **error
){
    LcPostgresDatabase *self = LC_POSTGRES_DATABASE(base);
    GString            *sql;
    GPtrArray          *param_values;
    g_autofree gchar   *since_str = NULL;
    g_autofree gchar   *limit_str = NULL;
    PGresult           *res;
    GPtrArray          *rows;
    gint                ntuples, ri;
    gint                param_idx = 1;

    g_return_val_if_fail(self->conn != NULL, NULL);

    sql = g_string_new(
        "SELECT id, recorded_at, skill_name, session_key, channel, room, "
        "       sender, trigger_matched, outcome, detail "
        "FROM skill_runs WHERE 1=1");
    param_values = g_ptr_array_new();

    if (skill_name != NULL) {
        g_string_append_printf(sql, " AND skill_name = $%d", param_idx++);
        g_ptr_array_add(param_values, (gpointer)skill_name);
    }
    if (outcome != NULL) {
        g_string_append_printf(sql, " AND outcome = $%d", param_idx++);
        g_ptr_array_add(param_values, (gpointer)outcome);
    }
    if (since > 0) {
        since_str = g_strdup_printf("%" G_GINT64_FORMAT, since);
        g_string_append_printf(sql, " AND recorded_at >= $%d", param_idx++);
        g_ptr_array_add(param_values, since_str);
    }

    g_string_append(sql, " ORDER BY recorded_at DESC");

    if (limit > 0) {
        limit_str = g_strdup_printf("%d", limit);
        g_string_append_printf(sql, " LIMIT $%d", param_idx++);
        g_ptr_array_add(param_values, limit_str);
    }

    g_mutex_lock(&self->lock);
    res = pg_exec_params(self, sql->str,
                       (gint)param_values->len, NULL,
                       (const gchar * const *)param_values->pdata,
                       NULL, NULL, 0);

    g_string_free(sql, TRUE);
    g_ptr_array_unref(param_values);

    if (PQresultStatus(res) != PGRES_TUPLES_OK) {
        set_pg_error(error, self->conn, "query_skill_runs");
        PQclear(res);
        g_mutex_unlock(&self->lock);
        return NULL;
    }

    ntuples = PQntuples(res);
    rows = g_ptr_array_new_with_free_func(
        (GDestroyNotify)lc_db_skill_run_free);

    for (ri = 0; ri < ntuples; ri++) {
        g_ptr_array_add(rows, lc_db_skill_run_new(
            g_ascii_strtoll(PQgetvalue(res, ri, 0), NULL, 10),
            g_ascii_strtoll(PQgetvalue(res, ri, 1), NULL, 10),
            pg_getval(res, ri, 2),
            pg_getval(res, ri, 3),
            pg_getval(res, ri, 4),
            pg_getval(res, ri, 5),
            pg_getval(res, ri, 6),
            pg_getval(res, ri, 7),
            pg_getval(res, ri, 8),
            pg_getval(res, ri, 9)));
    }

    PQclear(res);
    g_mutex_unlock(&self->lock);
    return rows;
}

/* ================================================================= */
/* Token usage (Since 0.24.0)                                         */
/* ================================================================= */

typedef PGresult *(*PgExecParamsFunc) (LcPostgresDatabase *self,
                                       const char         *command,
                                       int                 n_params,
                                       const Oid          *param_types,
                                       const char *const  *param_values,
                                       const int          *param_lengths,
                                       const int          *param_formats,
                                       int                 result_format);

static gboolean
pg_insert_token_usage(
    LcPostgresDatabase *self,
    PgExecParamsFunc    exec,
    const gchar        *session_key,
    const gchar        *channel,
    const gchar        *room,
    const gchar        *provider,
    const gchar        *model,
    gint64              input_tokens,
    gint64              output_tokens,
    gint64              cost_usd_micros,
    const gchar        *provider_session,
    gint64              provider_total_micros,
    gint64              recorded_at,
    GError            **error
){
    PGresult           *res;
    g_autofree gchar   *ts_str  = NULL;
    g_autofree gchar   *in_str  = NULL;
    g_autofree gchar   *out_str = NULL;
    g_autofree gchar   *cost_str = NULL;
    g_autofree gchar   *total_str = NULL;
    const gchar        *params[11];

    if (recorded_at <= 0)
        recorded_at = g_get_real_time() / G_USEC_PER_SEC;

    ts_str   = g_strdup_printf("%" G_GINT64_FORMAT, recorded_at);
    in_str   = g_strdup_printf("%" G_GINT64_FORMAT, input_tokens);
    out_str  = g_strdup_printf("%" G_GINT64_FORMAT, output_tokens);
    cost_str = g_strdup_printf("%" G_GINT64_FORMAT, cost_usd_micros);
    if (provider_total_micros >= 0)
        total_str = g_strdup_printf("%" G_GINT64_FORMAT,
                                    provider_total_micros);

    params[0]  = ts_str;
    params[1]  = session_key;
    params[2]  = channel;
    params[3]  = room;
    params[4]  = provider;
    params[5]  = model;
    params[6]  = in_str;
    params[7]  = out_str;
    params[8]  = cost_str;
    params[9]  = provider_session;
    params[10] = total_str;

    res = exec(self,
        "INSERT INTO token_usage "
        "(recorded_at, session_key, channel, room, provider, model, "
        " input_tokens, output_tokens, cost_usd_micros, provider_session, "
        " provider_total_micros) "
        "VALUES ($1, $2, $3, $4, $5, $6, $7, $8, $9, $10, $11)",
        11, NULL, params, NULL, NULL, 0);

    if (PQresultStatus(res) != PGRES_COMMAND_OK) {
        set_pg_error(error, self->conn, "add_token_usage");
        PQclear(res);
        return FALSE;
    }

    PQclear(res);
    return TRUE;
}

static gboolean
postgres_add_token_usage(
    LcDatabase  *base,
    const gchar *session_key,
    const gchar *channel,
    const gchar *room,
    const gchar *provider,
    const gchar *model,
    gint64       input_tokens,
    gint64       output_tokens,
    gint64       cost_usd_micros,
    gint64       recorded_at,
    GError     **error
){
    LcPostgresDatabase *self = LC_POSTGRES_DATABASE(base);
    gboolean            ok;

    g_return_val_if_fail(self->conn != NULL, FALSE);

    g_mutex_lock(&self->lock);
    ok = pg_insert_token_usage(self, pg_exec_params, session_key, channel,
                               room, provider, model, input_tokens,
                               output_tokens, cost_usd_micros, NULL, -1,
                               recorded_at, error);
    g_mutex_unlock(&self->lock);
    return ok;
}

static gboolean pg_require_intrans(LcPostgresDatabase *self,
                                   const gchar        *what,
                                   GError            **error);
static void     pg_rollback(LcPostgresDatabase *self);
static PGresult *pg_exec_in_txn(LcPostgresDatabase *self, const gchar *sql);
static PGresult *pg_exec_params_in_txn(LcPostgresDatabase *self,
                                       const char         *command,
                                       int                 n_params,
                                       const Oid          *param_types,
                                       const char *const  *param_values,
                                       const int          *param_lengths,
                                       const int          *param_formats,
                                       int                 result_format);

static gboolean
postgres_add_token_usage_total(
    LcDatabase  *base,
    const gchar *session_key,
    const gchar *channel,
    const gchar *room,
    const gchar *provider,
    const gchar *model,
    gint64       input_tokens,
    gint64       output_tokens,
    const gchar *provider_session,
    gint64       provider_total_micros,
    gint64       recorded_at,
    GError     **error
){
    LcPostgresDatabase *self = LC_POSTGRES_DATABASE(base);
    PGresult           *res;
    gint64              previous = -1;
    const gchar        *params[1];

    g_return_val_if_fail(self->conn != NULL, FALSE);

    g_mutex_lock(&self->lock);

    res = pg_exec(self, "BEGIN");
    if (PQresultStatus(res) != PGRES_COMMAND_OK) {
        set_pg_error(error, self->conn, "add_token_usage_total begin");
        PQclear(res);
        g_mutex_unlock(&self->lock);
        return FALSE;
    }
    PQclear(res);

    if (!pg_require_intrans(self, "add_token_usage_total begin", error))
        goto fail;

    if (provider_session != NULL) {
        params[0] = provider_session;
        res = pg_exec_params_in_txn(self,
            "SELECT pg_advisory_xact_lock(hashtext($1))",
            1, NULL, params, NULL, NULL, 0);
        if (PQresultStatus(res) != PGRES_TUPLES_OK) {
            set_pg_error(error, self->conn, "add_token_usage_total lock");
            PQclear(res);
            goto fail;
        }
        PQclear(res);

        res = pg_exec_params_in_txn(self,
            "SELECT provider_total_micros FROM token_usage "
            "WHERE provider_session = $1 "
            "AND provider_total_micros IS NOT NULL "
            "ORDER BY id DESC LIMIT 1",
            1, NULL, params, NULL, NULL, 0);
        if (PQresultStatus(res) != PGRES_TUPLES_OK) {
            set_pg_error(error, self->conn, "add_token_usage_total read");
            PQclear(res);
            goto fail;
        }
        if (PQntuples(res) > 0)
            previous = g_ascii_strtoll(PQgetvalue(res, 0, 0), NULL, 10);
        PQclear(res);
    }

    if (!pg_insert_token_usage(self, pg_exec_params_in_txn, session_key,
                               channel, room, provider, model, input_tokens,
                               output_tokens,
                               lc_db_token_usage_step(previous,
                                                      provider_total_micros),
                               provider_session, provider_total_micros,
                               recorded_at, error))
        goto fail;
    if (!pg_require_intrans(self, "add_token_usage_total insert", error))
        goto fail;

    res = pg_exec_in_txn(self, "COMMIT");
    if (PQresultStatus(res) != PGRES_COMMAND_OK) {
        set_pg_error(error, self->conn, "add_token_usage_total commit");
        PQclear(res);
        goto fail;
    }
    PQclear(res);
    g_mutex_unlock(&self->lock);
    return TRUE;

fail:
    pg_rollback(self);
    g_mutex_unlock(&self->lock);
    return FALSE;
}

static GPtrArray *
postgres_query_token_usage(
    LcDatabase  *base,
    const gchar *model,
    const gchar *channel,
    gint64       since,
    gint         limit,
    GError     **error
){
    LcPostgresDatabase *self = LC_POSTGRES_DATABASE(base);
    GString            *sql;
    GPtrArray          *param_values;
    g_autofree gchar   *since_str = NULL;
    g_autofree gchar   *limit_str = NULL;
    PGresult           *res;
    GPtrArray          *rows;
    gint                ntuples, ri;
    gint                param_idx = 1;

    g_return_val_if_fail(self->conn != NULL, NULL);

    sql = g_string_new(
        "SELECT id, recorded_at, session_key, channel, room, provider, "
        "       model, input_tokens, output_tokens, cost_usd_micros, "
        "       provider_session, provider_total_micros "
        "FROM token_usage WHERE 1=1");
    param_values = g_ptr_array_new();

    if (model != NULL) {
        g_string_append_printf(sql, " AND model = $%d", param_idx++);
        g_ptr_array_add(param_values, (gpointer)model);
    }
    if (channel != NULL) {
        g_string_append_printf(sql, " AND channel = $%d", param_idx++);
        g_ptr_array_add(param_values, (gpointer)channel);
    }
    if (since > 0) {
        since_str = g_strdup_printf("%" G_GINT64_FORMAT, since);
        g_string_append_printf(sql, " AND recorded_at >= $%d", param_idx++);
        g_ptr_array_add(param_values, since_str);
    }

    g_string_append(sql, " ORDER BY recorded_at DESC, id DESC");

    if (limit > 0) {
        limit_str = g_strdup_printf("%d", limit);
        g_string_append_printf(sql, " LIMIT $%d", param_idx++);
        g_ptr_array_add(param_values, limit_str);
    }

    g_mutex_lock(&self->lock);
    res = pg_exec_params(self, sql->str,
                       (gint)param_values->len, NULL,
                       (const gchar * const *)param_values->pdata,
                       NULL, NULL, 0);

    g_string_free(sql, TRUE);
    g_ptr_array_unref(param_values);

    if (PQresultStatus(res) != PGRES_TUPLES_OK) {
        set_pg_error(error, self->conn, "query_token_usage");
        PQclear(res);
        g_mutex_unlock(&self->lock);
        return NULL;
    }

    ntuples = PQntuples(res);
    rows = g_ptr_array_new_with_free_func(
        (GDestroyNotify)lc_db_token_usage_free);

    for (ri = 0; ri < ntuples; ri++) {
        LcDbTokenUsage *row;

        row = lc_db_token_usage_new(
            g_ascii_strtoll(PQgetvalue(res, ri, 0), NULL, 10),
            g_ascii_strtoll(PQgetvalue(res, ri, 1), NULL, 10),
            pg_getval(res, ri, 2),
            pg_getval(res, ri, 3),
            pg_getval(res, ri, 4),
            pg_getval(res, ri, 5),
            pg_getval(res, ri, 6),
            g_ascii_strtoll(PQgetvalue(res, ri, 7), NULL, 10),
            g_ascii_strtoll(PQgetvalue(res, ri, 8), NULL, 10),
            g_ascii_strtoll(PQgetvalue(res, ri, 9), NULL, 10));
        row->provider_session = g_strdup(pg_getval(res, ri, 10));
        if (!PQgetisnull(res, ri, 11))
            row->provider_total_micros =
                g_ascii_strtoll(PQgetvalue(res, ri, 11), NULL, 10);
        g_ptr_array_add(rows, row);
    }

    PQclear(res);
    g_mutex_unlock(&self->lock);
    return rows;
}

static gboolean
postgres_count_rows(
    LcDatabase  *base,
    gint64      *messages,
    gint64      *audit_entries,
    GError     **error
){
    LcPostgresDatabase *self = LC_POSTGRES_DATABASE(base);
    PGresult           *res;
    gboolean            ok;

    g_return_val_if_fail(self->conn != NULL, FALSE);

    g_mutex_lock(&self->lock);
    res = pg_exec(self, "SELECT (SELECT COUNT(*) FROM messages), "
                        "       (SELECT COUNT(*) FROM audit_log)");
    ok = PQresultStatus(res) == PGRES_TUPLES_OK && PQntuples(res) == 1;
    if (ok) {
        *messages = g_ascii_strtoll(PQgetvalue(res, 0, 0), NULL, 10);
        *audit_entries = g_ascii_strtoll(PQgetvalue(res, 0, 1), NULL, 10);
    } else {
        set_pg_error(error, self->conn, "count_rows");
    }
    PQclear(res);
    g_mutex_unlock(&self->lock);
    return ok;
}

static GPtrArray *
postgres_sum_token_usage(
    LcDatabase  *base,
    GError     **error
){
    LcPostgresDatabase   *self = LC_POSTGRES_DATABASE(base);
    PGresult             *res;
    g_autoptr(GPtrArray)  rows = NULL;
    gint                  i;

    g_return_val_if_fail(self->conn != NULL, NULL);

    g_mutex_lock(&self->lock);
    res = pg_exec(self,
        "SELECT COUNT(*), MAX(recorded_at), model, SUM(input_tokens), "
        "       SUM(output_tokens), SUM(cost_usd_micros) "
        "FROM token_usage GROUP BY model ORDER BY model NULLS FIRST");
    if (PQresultStatus(res) == PGRES_TUPLES_OK) {
        rows = g_ptr_array_new_with_free_func(
            (GDestroyNotify)lc_db_token_usage_free);
        for (i = 0; i < PQntuples(res); i++)
            g_ptr_array_add(rows, lc_db_token_usage_new(
                g_ascii_strtoll(PQgetvalue(res, i, 0), NULL, 10),
                g_ascii_strtoll(PQgetvalue(res, i, 1), NULL, 10),
                NULL, NULL, NULL, NULL,
                pg_getval(res, i, 2),
                g_ascii_strtoll(PQgetvalue(res, i, 3), NULL, 10),
                g_ascii_strtoll(PQgetvalue(res, i, 4), NULL, 10),
                g_ascii_strtoll(PQgetvalue(res, i, 5), NULL, 10)));
    } else {
        set_pg_error(error, self->conn, "sum_token_usage");
    }
    PQclear(res);
    g_mutex_unlock(&self->lock);
    return g_steal_pointer(&rows);
}

/* ================================================================= */
/* Inbox (Since 0.25.0)                                               */
/* ================================================================= */

#define PG_INBOX_COLS \
    "id, created_at, updated_at, session_key, agent, kind, title, body, " \
    "state, priority, due_at, links, answered_at, answer"

static LcDbInboxItem *
pg_inbox_row(PGresult *res, gint ri)
{
    return lc_db_inbox_item_new(
        g_ascii_strtoll(PQgetvalue(res, ri, 0), NULL, 10),
        g_ascii_strtoll(PQgetvalue(res, ri, 1), NULL, 10),
        g_ascii_strtoll(PQgetvalue(res, ri, 2), NULL, 10),
        pg_getval(res, ri, 3),
        pg_getval(res, ri, 4),
        pg_getval(res, ri, 5),
        pg_getval(res, ri, 6),
        pg_getval(res, ri, 7),
        pg_getval(res, ri, 8),
        pg_getval(res, ri, 9),
        g_ascii_strtoll(PQgetvalue(res, ri, 10), NULL, 10),
        pg_getval(res, ri, 11),
        g_ascii_strtoll(PQgetvalue(res, ri, 12), NULL, 10),
        pg_getval(res, ri, 13));
}

static gint64
postgres_add_inbox_item(
    LcDatabase  *base,
    const gchar *session_key,
    const gchar *agent,
    const gchar *kind,
    const gchar *title,
    const gchar *body,
    const gchar *priority,
    gint64       due_at,
    const gchar *links,
    gint64       created_at,
    GError     **error
){
    LcPostgresDatabase *self = LC_POSTGRES_DATABASE(base);
    PGresult           *res;
    g_autofree gchar   *ts_str  = NULL;
    g_autofree gchar   *due_str = NULL;
    const gchar        *params[9];
    gint64              new_id = 0;

    g_return_val_if_fail(self->conn != NULL, 0);

    if (created_at <= 0)
        created_at = g_get_real_time() / G_USEC_PER_SEC;
    if (kind == NULL)
        kind = LC_INBOX_KIND_NOTE;
    if (priority == NULL)
        priority = LC_INBOX_PRIORITY_NORMAL;

    ts_str  = g_strdup_printf("%" G_GINT64_FORMAT, created_at);
    due_str = g_strdup_printf("%" G_GINT64_FORMAT, due_at > 0 ? due_at : 0);

    params[0] = ts_str;
    params[1] = session_key;     /* NULL passes SQL NULL */
    params[2] = agent;
    params[3] = kind;
    params[4] = null_safe(title);
    params[5] = body;
    params[6] = priority;
    params[7] = due_str;
    params[8] = links;

    g_mutex_lock(&self->lock);
    /* RETURNING id rather than a follow-up lastval(): the caller needs
     * the id and a second round trip could race another writer. */
    res = pg_exec_params(self,
        "INSERT INTO inbox_items "
        "(created_at, updated_at, session_key, agent, kind, title, body, "
        " state, priority, due_at, links, answered_at, answer) "
        "VALUES ($1, $1, $2, $3, $4, $5, $6, '" LC_INBOX_STATE_NEW "', "
        "        $7, $8, $9, 0, NULL) "
        "RETURNING id",
        9, NULL, params, NULL, NULL, 0);

    if (PQresultStatus(res) != PGRES_TUPLES_OK || PQntuples(res) < 1) {
        set_pg_error(error, self->conn, "add_inbox_item");
        PQclear(res);
        g_mutex_unlock(&self->lock);
        return 0;
    }

    new_id = g_ascii_strtoll(PQgetvalue(res, 0, 0), NULL, 10);
    PQclear(res);
    g_mutex_unlock(&self->lock);
    return new_id;
}

static GPtrArray *
postgres_query_inbox_items(
    LcDatabase  *base,
    const gchar *state,
    const gchar *kind,
    const gchar *session_key,
    gint64       since,
    gint         limit,
    GError     **error
){
    LcPostgresDatabase *self = LC_POSTGRES_DATABASE(base);
    GString            *sql;
    GPtrArray          *param_values;
    g_autofree gchar   *since_str = NULL;
    g_autofree gchar   *limit_str = NULL;
    PGresult           *res;
    GPtrArray          *rows;
    gint                ntuples, ri;
    gint                param_idx = 1;

    g_return_val_if_fail(self->conn != NULL, NULL);

    sql = g_string_new("SELECT " PG_INBOX_COLS
                       " FROM inbox_items WHERE 1=1");
    param_values = g_ptr_array_new();

    if (state != NULL) {
        g_string_append_printf(sql, " AND state = $%d", param_idx++);
        g_ptr_array_add(param_values, (gpointer)state);
    }
    if (kind != NULL) {
        g_string_append_printf(sql, " AND kind = $%d", param_idx++);
        g_ptr_array_add(param_values, (gpointer)kind);
    }
    if (session_key != NULL) {
        g_string_append_printf(sql, " AND session_key = $%d", param_idx++);
        g_ptr_array_add(param_values, (gpointer)session_key);
    }
    if (since > 0) {
        since_str = g_strdup_printf("%" G_GINT64_FORMAT, since);
        g_string_append_printf(sql, " AND created_at >= $%d", param_idx++);
        g_ptr_array_add(param_values, since_str);
    }

    g_string_append(sql, " ORDER BY created_at DESC, id DESC");

    if (limit > 0) {
        limit_str = g_strdup_printf("%d", limit);
        g_string_append_printf(sql, " LIMIT $%d", param_idx++);
        g_ptr_array_add(param_values, limit_str);
    }

    g_mutex_lock(&self->lock);
    res = pg_exec_params(self, sql->str,
                       (gint)param_values->len, NULL,
                       (const gchar * const *)param_values->pdata,
                       NULL, NULL, 0);

    g_string_free(sql, TRUE);
    g_ptr_array_unref(param_values);

    if (PQresultStatus(res) != PGRES_TUPLES_OK) {
        set_pg_error(error, self->conn, "query_inbox_items");
        PQclear(res);
        g_mutex_unlock(&self->lock);
        return NULL;
    }

    ntuples = PQntuples(res);
    rows = g_ptr_array_new_with_free_func(
        (GDestroyNotify)lc_db_inbox_item_free);

    for (ri = 0; ri < ntuples; ri++)
        g_ptr_array_add(rows, pg_inbox_row(res, ri));

    PQclear(res);
    g_mutex_unlock(&self->lock);
    return rows;
}

static LcDbInboxItem *
postgres_get_inbox_item(LcDatabase *base, gint64 id, GError **error)
{
    LcPostgresDatabase *self = LC_POSTGRES_DATABASE(base);
    PGresult           *res;
    g_autofree gchar   *id_str = NULL;
    const gchar        *params[1];
    LcDbInboxItem      *row = NULL;

    g_return_val_if_fail(self->conn != NULL, NULL);

    id_str    = g_strdup_printf("%" G_GINT64_FORMAT, id);
    params[0] = id_str;

    g_mutex_lock(&self->lock);
    res = pg_exec_params(self,
        "SELECT " PG_INBOX_COLS " FROM inbox_items WHERE id = $1",
        1, NULL, params, NULL, NULL, 0);

    if (PQresultStatus(res) != PGRES_TUPLES_OK) {
        set_pg_error(error, self->conn, "get_inbox_item");
        PQclear(res);
        g_mutex_unlock(&self->lock);
        return NULL;
    }

    /* No row is a NULL return with no error, matching sqlite. */
    if (PQntuples(res) > 0)
        row = pg_inbox_row(res, 0);

    PQclear(res);
    g_mutex_unlock(&self->lock);
    return row;
}

static gboolean
postgres_update_inbox_item(
    LcDatabase  *base,
    gint64       id,
    const gchar *state,
    const gchar *answer,
    gint64       answered_at,
    GError     **error
){
    LcPostgresDatabase *self = LC_POSTGRES_DATABASE(base);
    GString            *sql;
    GPtrArray          *param_values;
    g_autofree gchar   *now_str = NULL;
    g_autofree gchar   *ans_str = NULL;
    g_autofree gchar   *id_str  = NULL;
    PGresult           *res;
    gint                param_idx = 1;
    gint64              now;
    gboolean            changed;

    g_return_val_if_fail(self->conn != NULL, FALSE);

    if (state == NULL && answer == NULL) {
        g_set_error(error, LC_ERROR, LC_ERROR_API_BAD_REQUEST,
                    "update_inbox_item: nothing to update");
        return FALSE;
    }

    now     = g_get_real_time() / G_USEC_PER_SEC;
    now_str = g_strdup_printf("%" G_GINT64_FORMAT, now);
    id_str  = g_strdup_printf("%" G_GINT64_FORMAT, id);

    param_values = g_ptr_array_new();
    sql = g_string_new("UPDATE inbox_items SET updated_at = $1");
    g_ptr_array_add(param_values, now_str);
    param_idx++;

    if (state != NULL) {
        g_string_append_printf(sql, ", state = $%d", param_idx++);
        g_ptr_array_add(param_values, (gpointer)state);
    }
    if (answer != NULL) {
        ans_str = g_strdup_printf("%" G_GINT64_FORMAT,
                                  answered_at > 0 ? answered_at : now);
        g_string_append_printf(sql, ", answer = $%d, answered_at = $%d",
                               param_idx, param_idx + 1);
        param_idx += 2;
        g_ptr_array_add(param_values, (gpointer)answer);
        g_ptr_array_add(param_values, ans_str);
    }
    g_string_append_printf(sql, " WHERE id = $%d", param_idx++);
    g_ptr_array_add(param_values, id_str);

    g_mutex_lock(&self->lock);
    res = pg_exec_params(self, sql->str,
                       (gint)param_values->len, NULL,
                       (const gchar * const *)param_values->pdata,
                       NULL, NULL, 0);

    g_string_free(sql, TRUE);
    g_ptr_array_unref(param_values);

    if (PQresultStatus(res) != PGRES_COMMAND_OK) {
        set_pg_error(error, self->conn, "update_inbox_item");
        PQclear(res);
        g_mutex_unlock(&self->lock);
        return FALSE;
    }

    changed = (g_ascii_strtoll(PQcmdTuples(res), NULL, 10) > 0);
    PQclear(res);
    g_mutex_unlock(&self->lock);

    /* Same contract as sqlite: a missing id is an error, not a no-op. */
    if (!changed) {
        g_set_error(error, LC_ERROR, LC_ERROR_API_NOT_FOUND,
                    "No inbox item with id %" G_GINT64_FORMAT, id);
        return FALSE;
    }

    return TRUE;
}

static gboolean
postgres_delete_inbox_item(LcDatabase *base, gint64 id, GError **error)
{
    LcPostgresDatabase *self = LC_POSTGRES_DATABASE(base);
    PGresult           *res;
    g_autofree gchar   *id_str = NULL;
    const gchar        *params[1];
    gboolean            changed;

    g_return_val_if_fail(self->conn != NULL, FALSE);

    id_str    = g_strdup_printf("%" G_GINT64_FORMAT, id);
    params[0] = id_str;

    g_mutex_lock(&self->lock);
    res = pg_exec_params(self,
        "DELETE FROM inbox_items WHERE id = $1",
        1, NULL, params, NULL, NULL, 0);

    if (PQresultStatus(res) != PGRES_COMMAND_OK) {
        set_pg_error(error, self->conn, "delete_inbox_item");
        PQclear(res);
        g_mutex_unlock(&self->lock);
        return FALSE;
    }

    changed = (g_ascii_strtoll(PQcmdTuples(res), NULL, 10) > 0);
    PQclear(res);
    g_mutex_unlock(&self->lock);

    /* Matches sqlite: a missing id is an error, not a silent no-op. */
    if (!changed) {
        g_set_error(error, LC_ERROR, LC_ERROR_API_NOT_FOUND,
                    "No inbox item with id %" G_GINT64_FORMAT, id);
        return FALSE;
    }

    return TRUE;
}

#define ARCHIVE_GENERATION_KEY "session_archive_generation"

static const gchar *PERSIST_GENERATION_FLOOR_SQL =
    "SELECT MAX(v) FROM ("
    "  SELECT COALESCE(MAX(generation), 0) AS v FROM sessions"
    "  UNION ALL"
    "  SELECT COALESCE(MAX(CAST(value AS BIGINT)), 0) AS v"
    "  FROM metadata WHERE key = '" ARCHIVE_GENERATION_KEY "'"
    ") AS gens";

/*
 * Statement inside an open transaction.  pg_exec() may PQreset, which
 * drops the transaction and leaves the next statement in autocommit.
 * These helpers do not reconnect.  Caller holds self->lock.
 */
static PGresult *
pg_exec_in_txn(LcPostgresDatabase *self, const gchar *sql)
{
    if (self->conn == NULL)
        return NULL;

    return PQexec(self->conn, sql);
}

static PGresult *
pg_exec_params_in_txn(LcPostgresDatabase *self,
                      const char         *command,
                      int                 n_params,
                      const Oid          *param_types,
                      const char *const  *param_values,
                      const int          *param_lengths,
                      const int          *param_formats,
                      int                 result_format)
{
    if (self->conn == NULL)
        return NULL;

    return PQexecParams(self->conn, command, n_params, param_types,
                        param_values, param_lengths, param_formats,
                        result_format);
}

/* TRUE only while this connection is inside the archive transaction. */
static gboolean
pg_require_intrans(LcPostgresDatabase *self, const gchar *what, GError **error)
{
    if (self->conn != NULL &&
        PQtransactionStatus(self->conn) == PQTRANS_INTRANS)
        return TRUE;

    g_set_error(error, LC_ERROR, LC_ERROR_CONFIG_IO,
                "%s: PostgreSQL transaction is not open", what);
    return FALSE;
}

/* Caller holds self->lock.  Does not reconnect.  Idle means there is nothing to undo. */
static void
pg_rollback(LcPostgresDatabase *self)
{
    PGresult *res;

    if (self->conn == NULL)
        return;
    if (PQtransactionStatus(self->conn) == PQTRANS_IDLE)
        return;

    res = PQexec(self->conn, "ROLLBACK");
    PQclear(res);
}

/* Caller holds self->lock. */
static gboolean
pg_read_archive_generation(LcPostgresDatabase *self, gint64 *generation,
                           GError **error)
{
    PGresult    *res;
    const gchar *params[1];

    params[0] = ARCHIVE_GENERATION_KEY;
    res = pg_exec_params_in_txn(self,
        "SELECT CAST(value AS BIGINT) FROM metadata WHERE key = $1",
        1, NULL, params, NULL, NULL, 0);
    if (PQresultStatus(res) != PGRES_TUPLES_OK) {
        set_pg_error(error, self->conn, "archive generation read");
        PQclear(res);
        return FALSE;
    }
    if (!pg_require_intrans(self, "archive generation read", error)) {
        PQclear(res);
        return FALSE;
    }

    *generation = 0;
    if (PQntuples(res) > 0 && !PQgetisnull(res, 0, 0))
        *generation = g_ascii_strtoll(PQgetvalue(res, 0, 0), NULL, 10);
    PQclear(res);
    return TRUE;
}

/* Caller holds self->lock.  A lost comparison is success. */
static gboolean
pg_write_archive_generation(LcPostgresDatabase *self, gint64 generation,
                            GError **error)
{
    PGresult         *res;
    g_autofree gchar *text = NULL;
    const gchar      *params[2];

    text = g_strdup_printf("%" G_GINT64_FORMAT, generation);
    params[0] = ARCHIVE_GENERATION_KEY;
    params[1] = text;

    res = pg_exec_params_in_txn(self,
        "INSERT INTO metadata (key, value) VALUES ($1, $2) "
        "ON CONFLICT (key) DO UPDATE SET value = EXCLUDED.value "
        "WHERE CAST(metadata.value AS BIGINT) < "
        "      CAST(EXCLUDED.value AS BIGINT)",
        2, NULL, params, NULL, NULL, 0);
    if (PQresultStatus(res) != PGRES_COMMAND_OK) {
        set_pg_error(error, self->conn, "archive generation write");
        PQclear(res);
        return FALSE;
    }
    if (!pg_require_intrans(self, "archive generation write", error)) {
        PQclear(res);
        return FALSE;
    }

    PQclear(res);
    return TRUE;
}

/*
 * Applies only when generation is newer than the stored row.  A lost
 * comparison is success: the newer row stays, including one a
 * deactivation has already marked inactive.
 *
 * The lock is the connection lock, taken and dropped inside this call.
 * It is not held by the caller across other database work.
 */
static gboolean
postgres_save_session_generation(
    LcDatabase  *base,
    const gchar *session_key,
    const gchar *ai_session_id,
    const gchar *sender,
    const gchar *channel,
    const gchar *room,
    const gchar *prompt_preview,
    gint64       created_at,
    gint64       last_activity,
    gint64       generation,
    GError     **error
){
    LcPostgresDatabase *self = LC_POSTGRES_DATABASE(base);
    PGresult           *res;
    g_autofree gchar   *created_str = NULL;
    g_autofree gchar   *generation_str = NULL;
    g_autofree gchar   *activity_str = NULL;
    const gchar        *params[9];

    g_return_val_if_fail(self->conn != NULL, FALSE);

    created_str = g_strdup_printf("%" G_GINT64_FORMAT, created_at);
    generation_str = g_strdup_printf("%" G_GINT64_FORMAT, generation);
    if (last_activity > 0)
        activity_str = g_strdup_printf("%" G_GINT64_FORMAT, last_activity);

    params[0] = null_safe(session_key);
    params[1] = null_safe(ai_session_id);
    params[2] = null_safe(sender);
    params[3] = null_safe(channel);
    params[4] = null_safe(room);
    params[5] = null_safe(prompt_preview);
    params[6] = created_str;
    params[7] = generation_str;
    params[8] = activity_str;

    g_mutex_lock(&self->lock);
    res = pg_exec_params(self,
        "INSERT INTO sessions "
        "(session_key, ai_session_id, sender, channel, room, "
        " prompt_preview, created_at, active, generation, last_activity) "
        "VALUES ($1, $2, $3, $4, $5, $6, $7, 1, $8, $9) "
        "ON CONFLICT (session_key) DO UPDATE SET "
        "  ai_session_id  = EXCLUDED.ai_session_id, "
        "  ai_logins      = CASE "
        "      WHEN sessions.ai_session_id "
        "           IS NOT DISTINCT FROM EXCLUDED.ai_session_id "
        "      THEN sessions.ai_logins ELSE NULL END, "
        "  sender         = EXCLUDED.sender, "
        "  channel        = EXCLUDED.channel, "
        "  room           = EXCLUDED.room, "
        "  prompt_preview = EXCLUDED.prompt_preview, "
        "  created_at     = EXCLUDED.created_at, "
        "  active         = 1, "
        "  generation     = EXCLUDED.generation, "
        "  last_activity  = CASE "
        "      WHEN EXCLUDED.last_activity IS NULL THEN sessions.last_activity "
        "      ELSE EXCLUDED.last_activity "
        "  END "
        "WHERE COALESCE(sessions.generation, 0) < EXCLUDED.generation",
        9, NULL, params, NULL, NULL, 0);

    if (PQresultStatus(res) != PGRES_COMMAND_OK) {
        set_pg_error(error, self->conn, "save_session_generation");
        PQclear(res);
        g_mutex_unlock(&self->lock);
        return FALSE;
    }

    PQclear(res);
    g_mutex_unlock(&self->lock);
    return TRUE;
}

static gboolean
postgres_set_session_logins(
    LcDatabase  *base,
    const gchar *session_key,
    const gchar *ai_session_id,
    const gchar *ai_logins,
    GError     **error
){
    LcPostgresDatabase *self = LC_POSTGRES_DATABASE(base);
    PGresult           *res;
    const gchar        *params[3];
    gboolean            ok;

    g_return_val_if_fail(self->conn != NULL, FALSE);

    params[0] = ai_logins;
    params[1] = session_key;
    params[2] = ai_session_id;

    g_mutex_lock(&self->lock);
    res = pg_exec_params(self,
        "UPDATE sessions SET ai_logins = $1 "
        "WHERE session_key = $2 AND ai_session_id = $3",
        3, NULL, params, NULL, NULL, 0);
    ok = PQresultStatus(res) == PGRES_COMMAND_OK;
    if (!ok)
        set_pg_error(error, self->conn, "set_session_logins");
    PQclear(res);
    g_mutex_unlock(&self->lock);
    return ok;
}

/*
 * Inactive tombstone at this generation.  The INSERT covers a key that
 * has never been written: a later snapshot must not be the statement
 * that creates the row as active.
 */
static gboolean
postgres_deactivate_session_generation(
    LcDatabase  *base,
    const gchar *session_key,
    gint64       generation,
    GError     **error
){
    LcPostgresDatabase *self = LC_POSTGRES_DATABASE(base);
    PGresult           *res;
    g_autofree gchar   *generation_str = NULL;
    const gchar        *params[2];

    g_return_val_if_fail(self->conn != NULL, FALSE);

    generation_str = g_strdup_printf("%" G_GINT64_FORMAT, generation);
    params[0] = session_key;
    params[1] = generation_str;

    g_mutex_lock(&self->lock);
    res = pg_exec_params(self,
        "INSERT INTO sessions "
        "(session_key, ai_session_id, active, generation) "
        "VALUES ($1, '', 0, $2) "
        "ON CONFLICT (session_key) DO UPDATE SET "
        "  active     = 0, "
        "  generation = EXCLUDED.generation "
        "WHERE COALESCE(sessions.generation, 0) < EXCLUDED.generation",
        2, NULL, params, NULL, NULL, 0);

    if (PQresultStatus(res) != PGRES_COMMAND_OK) {
        set_pg_error(error, self->conn, "deactivate_session_generation");
        PQclear(res);
        g_mutex_unlock(&self->lock);
        return FALSE;
    }

    PQclear(res);
    g_mutex_unlock(&self->lock);
    return TRUE;
}

/*
 * One parameterised statement inside the drop's transaction.  Caller
 * holds self->lock and rolls back on failure.
 */
static gboolean
pg_drop_step(LcPostgresDatabase *self, const gchar *sql, gint n_params,
             const gchar *const *params, ExecStatusType want,
             PGresult **out_res, const gchar *context, GError **error)
{
    PGresult *res;

    res = pg_exec_params_in_txn(self, sql, n_params, NULL, params, NULL,
                                NULL, 0);
    if (PQresultStatus(res) != want) {
        set_pg_error(error, self->conn, context);
        PQclear(res);
        return FALSE;
    }
    if (!pg_require_intrans(self, context, error)) {
        PQclear(res);
        return FALSE;
    }

    if (out_res != NULL)
        *out_res = res;
    else
        PQclear(res);
    return TRUE;
}

/*
 * Drop one session (Since 0.30.18).  The same three steps as the SQLite
 * backend, in one transaction: read whether the row is active, scrub it
 * to a tombstone at @generation, delete its archived rows and move the
 * archive generation.  See lc_database_drop_session_generation() for why
 * it is a tombstone and not a DELETE.
 */
static gboolean
postgres_drop_session_generation(
    LcDatabase  *base,
    const gchar *session_key,
    gint64       generation,
    gboolean    *existed,
    GError     **error
){
    LcPostgresDatabase *self = LC_POSTGRES_DATABASE(base);
    PGresult           *res = NULL;
    g_autofree gchar   *generation_str = NULL;
    const gchar        *params[2];

    g_return_val_if_fail(self->conn != NULL, FALSE);

    *existed = FALSE;
    generation_str = g_strdup_printf("%" G_GINT64_FORMAT, generation);
    params[0] = session_key;
    params[1] = generation_str;

    g_mutex_lock(&self->lock);

    /* Reconnect is allowed before BEGIN.  Not after it. */
    res = pg_exec(self, "BEGIN");
    if (PQresultStatus(res) != PGRES_COMMAND_OK) {
        set_pg_error(error, self->conn, "drop_session begin");
        PQclear(res);
        g_mutex_unlock(&self->lock);
        return FALSE;
    }
    PQclear(res);
    res = NULL;

    /* Was there a conversation to drop?  Read before the scrub. */
    if (!pg_require_intrans(self, "drop_session begin", error) ||
        !pg_drop_step(self,
            "SELECT active FROM sessions WHERE session_key = $1",
            1, params, PGRES_TUPLES_OK, &res, "drop_session read", error))
        goto fail;

    if (PQntuples(res) > 0 && !PQgetisnull(res, 0, 0))
        *existed = g_ascii_strtoll(PQgetvalue(res, 0, 0), NULL, 10) != 0;
    PQclear(res);
    res = NULL;

    if (!pg_drop_step(self,
            "INSERT INTO sessions "
            "(session_key, ai_session_id, active, generation) "
            "VALUES ($1, '', 0, $2) "
            "ON CONFLICT (session_key) DO UPDATE SET "
            "  ai_session_id  = '', "
            "  sender         = NULL, "
            "  channel        = NULL, "
            "  room           = NULL, "
            "  prompt_preview = NULL, "
            "  created_at     = NULL, "
            "  last_activity  = NULL, "
            "  active         = 0, "
            "  generation     = EXCLUDED.generation "
            "WHERE COALESCE(sessions.generation, 0) < EXCLUDED.generation",
            2, params, PGRES_COMMAND_OK, NULL, "drop_session scrub", error) ||
        !pg_drop_step(self,
            "DELETE FROM archived_sessions WHERE key = $1",
            1, params, PGRES_COMMAND_OK, NULL, "drop_session archive",
            error) ||
        !pg_drop_step(self,
            "DELETE FROM session_turns WHERE session_key = $1",
            1, params, PGRES_COMMAND_OK, NULL, "drop_session turns",
            error) ||
        !pg_write_archive_generation(self, generation, error) ||
        !pg_require_intrans(self, "drop_session commit", error))
        goto fail;

    res = pg_exec_in_txn(self, "COMMIT");
    if (PQresultStatus(res) != PGRES_COMMAND_OK) {
        set_pg_error(error, self->conn, "drop_session commit");
        PQclear(res);
        res = NULL;
        goto fail;
    }
    PQclear(res);
    g_mutex_unlock(&self->lock);
    return TRUE;

fail:
    pg_rollback(self);
    g_mutex_unlock(&self->lock);
    *existed = FALSE;
    return FALSE;
}

static gboolean
postgres_persist_generation_floor(
    LcDatabase *base,
    gint64     *generation,
    GError    **error
){
    LcPostgresDatabase *self = LC_POSTGRES_DATABASE(base);
    PGresult           *res;

    g_return_val_if_fail(self->conn != NULL, FALSE);
    g_return_val_if_fail(generation != NULL, FALSE);

    g_mutex_lock(&self->lock);
    res = pg_exec(self, PERSIST_GENERATION_FLOOR_SQL);
    if (PQresultStatus(res) != PGRES_TUPLES_OK) {
        set_pg_error(error, self->conn, "persist_generation_floor");
        PQclear(res);
        g_mutex_unlock(&self->lock);
        return FALSE;
    }

    *generation = 0;
    if (PQntuples(res) > 0 && !PQgetisnull(res, 0, 0))
        *generation = g_ascii_strtoll(PQgetvalue(res, 0, 0), NULL, 10);
    PQclear(res);
    g_mutex_unlock(&self->lock);
    return TRUE;
}

/* Caller holds self->lock. */
static gboolean
pg_insert_archived_row(LcPostgresDatabase *self, LcDbArchivedSession *row,
                       GError **error)
{
    PGresult         *res;
    g_autofree gchar *created_str = NULL;
    g_autofree gchar *closed_str = NULL;
    const gchar      *params[6];

    created_str = g_strdup_printf("%" G_GINT64_FORMAT, row->created_at);
    closed_str = g_strdup_printf("%" G_GINT64_FORMAT, row->closed_at);
    params[5] = row->ai_logins;
    params[0] = null_safe(row->key);
    params[1] = null_safe(row->ai_session_id);
    params[2] = null_safe(row->prompt_preview);
    params[3] = created_str;
    params[4] = closed_str;

    res = pg_exec_params_in_txn(self,
        "INSERT INTO archived_sessions "
        "(key, ai_session_id, prompt_preview, created_at, closed_at, "
        " ai_logins) VALUES ($1, $2, $3, $4, $5, $6)",
        6, NULL, params, NULL, NULL, 0);
    if (PQresultStatus(res) != PGRES_COMMAND_OK) {
        set_pg_error(error, self->conn, "replace_archived insert");
        PQclear(res);
        return FALSE;
    }
    if (!pg_require_intrans(self, "replace_archived insert", error)) {
        PQclear(res);
        return FALSE;
    }

    PQclear(res);
    return TRUE;
}

/*
 * One transaction: a newer save cannot delete between the generation
 * check and the replace.  self->lock is not recursive, so this calls
 * pg_exec directly and does not call postgres_exec.  After BEGIN, every
 * statement uses the in-transaction helpers: a PQreset would commit
 * nothing, run the rest in autocommit, and still let COMMIT look fine.
 */
static gboolean
postgres_replace_archived_generation(
    LcDatabase *base,
    GPtrArray  *rows,
    gint64      generation,
    GError    **error
){
    LcPostgresDatabase *self = LC_POSTGRES_DATABASE(base);
    PGresult           *res;
    gint64              stored = 0;
    guint               i;

    g_return_val_if_fail(self->conn != NULL, FALSE);

    g_mutex_lock(&self->lock);

    /* Reconnect is allowed before BEGIN.  Not after it. */
    res = pg_exec(self, "BEGIN");
    if (PQresultStatus(res) != PGRES_COMMAND_OK) {
        set_pg_error(error, self->conn, "replace_archived begin");
        PQclear(res);
        g_mutex_unlock(&self->lock);
        return FALSE;
    }
    PQclear(res);
    if (!pg_require_intrans(self, "replace_archived begin", error)) {
        pg_rollback(self);
        g_mutex_unlock(&self->lock);
        return FALSE;
    }

    if (!pg_read_archive_generation(self, &stored, error)) {
        pg_rollback(self);
        g_mutex_unlock(&self->lock);
        return FALSE;
    }

    /* A later save already published the archive. */
    if (stored >= generation) {
        pg_rollback(self);
        g_mutex_unlock(&self->lock);
        return TRUE;
    }

    res = pg_exec_in_txn(self, "DELETE FROM archived_sessions");
    if (PQresultStatus(res) != PGRES_COMMAND_OK) {
        set_pg_error(error, self->conn, "replace_archived delete");
        PQclear(res);
        pg_rollback(self);
        g_mutex_unlock(&self->lock);
        return FALSE;
    }
    PQclear(res);
    if (!pg_require_intrans(self, "replace_archived delete", error)) {
        pg_rollback(self);
        g_mutex_unlock(&self->lock);
        return FALSE;
    }

    if (rows != NULL) {
        for (i = 0; i < rows->len; i++) {
            LcDbArchivedSession *row;

            row = (LcDbArchivedSession *)g_ptr_array_index(rows, i);
            if (!pg_insert_archived_row(self, row, error)) {
                pg_rollback(self);
                g_mutex_unlock(&self->lock);
                return FALSE;
            }
        }
    }

    if (!pg_write_archive_generation(self, generation, error)) {
        pg_rollback(self);
        g_mutex_unlock(&self->lock);
        return FALSE;
    }

    if (!pg_require_intrans(self, "replace_archived commit", error)) {
        pg_rollback(self);
        g_mutex_unlock(&self->lock);
        return FALSE;
    }

    res = pg_exec_in_txn(self, "COMMIT");
    if (PQresultStatus(res) != PGRES_COMMAND_OK) {
        set_pg_error(error, self->conn, "replace_archived commit");
        PQclear(res);
        pg_rollback(self);
        g_mutex_unlock(&self->lock);
        return FALSE;
    }
    PQclear(res);
    g_mutex_unlock(&self->lock);
    return TRUE;
}

/* ================================================================= */
/* Per-turn CLI session records (Since 0.31.0)                        */
/* ================================================================= */

/*
 * Record one successful turn and prune the session's oldest records past
 * @keep, in one transaction -- the same three statements as the SQLite
 * backend.  Reconnecting is allowed before BEGIN and not after it.
 */
static gboolean
postgres_add_turn_record(
    LcDatabase  *base,
    const gchar *session_key,
    const gchar *login,
    const gchar *message_id,
    const gchar *cli_session_id,
    gint64       recorded_at,
    guint        keep,
    GError     **error
){
    LcPostgresDatabase *self = LC_POSTGRES_DATABASE(base);
    PGresult           *res;
    g_autofree gchar   *at_str = NULL;
    g_autofree gchar   *keep_str = NULL;
    const gchar        *params[5];

    g_return_val_if_fail(self->conn != NULL, FALSE);

    at_str = g_strdup_printf("%" G_GINT64_FORMAT, recorded_at);
    keep_str = g_strdup_printf("%u", keep);

    g_mutex_lock(&self->lock);

    res = pg_exec(self, "BEGIN");
    if (PQresultStatus(res) != PGRES_COMMAND_OK) {
        set_pg_error(error, self->conn, "add_turn_record begin");
        PQclear(res);
        g_mutex_unlock(&self->lock);
        return FALSE;
    }
    PQclear(res);

    if (!pg_require_intrans(self, "add_turn_record begin", error))
        goto fail;

    /* ---- A record for this message already: it is replaced ---- */
    params[0] = session_key;
    params[1] = message_id;
    if (!pg_drop_step(self,
            "DELETE FROM session_turns WHERE session_key = $1 "
            "AND message_id = $2",
            2, params, PGRES_COMMAND_OK, NULL, "add_turn_record replace",
            error))
        goto fail;

    /* ---- The record ---- */
    params[0] = session_key;
    params[1] = login;
    params[2] = message_id;
    params[3] = cli_session_id;
    params[4] = at_str;
    if (!pg_drop_step(self,
            "INSERT INTO session_turns "
            "(session_key, login, message_id, cli_session_id, recorded_at) "
            "VALUES ($1, $2, $3, $4, $5)",
            5, params, PGRES_COMMAND_OK, NULL, "add_turn_record insert",
            error))
        goto fail;

    /* ---- The bound: everything older than the newest @keep goes ---- */
    params[0] = session_key;
    params[1] = keep_str;
    if (!pg_drop_step(self,
            "DELETE FROM session_turns WHERE session_key = $1 AND id NOT IN "
            "(SELECT id FROM session_turns WHERE session_key = $1 "
            " ORDER BY id DESC LIMIT $2::bigint)",
            2, params, PGRES_COMMAND_OK, NULL, "add_turn_record prune",
            error))
        goto fail;

    res = pg_exec_in_txn(self, "COMMIT");
    if (PQresultStatus(res) != PGRES_COMMAND_OK) {
        set_pg_error(error, self->conn, "add_turn_record commit");
        PQclear(res);
        goto fail;
    }
    PQclear(res);
    g_mutex_unlock(&self->lock);
    return TRUE;

fail:
    pg_rollback(self);
    g_mutex_unlock(&self->lock);
    return FALSE;
}

/* Look up one turn's record.  None is not an error. */
static gboolean
postgres_get_turn_record(
    LcDatabase  *base,
    const gchar *session_key,
    const gchar *message_id,
    gboolean    *found,
    gchar      **login,
    gchar      **cli_session_id,
    gint64      *recorded_at,
    GError     **error
){
    LcPostgresDatabase *self = LC_POSTGRES_DATABASE(base);
    PGresult           *res;
    const gchar        *params[2];

    g_return_val_if_fail(self->conn != NULL, FALSE);

    *found = FALSE;
    params[0] = session_key;
    params[1] = message_id;

    g_mutex_lock(&self->lock);
    res = pg_exec_params(self,
        "SELECT login, cli_session_id, recorded_at FROM session_turns "
        "WHERE session_key = $1 AND message_id = $2",
        2, NULL, params, NULL, NULL, 0);
    if (PQresultStatus(res) != PGRES_TUPLES_OK) {
        set_pg_error(error, self->conn, "get_turn_record");
        PQclear(res);
        g_mutex_unlock(&self->lock);
        return FALSE;
    }

    if (PQntuples(res) > 0) {
        *found = TRUE;
        *login = g_strdup(pg_getval(res, 0, 0));
        *cli_session_id = g_strdup(pg_getval(res, 0, 1));
        *recorded_at = g_ascii_strtoll(PQgetvalue(res, 0, 2), NULL, 10);
    }

    PQclear(res);
    g_mutex_unlock(&self->lock);
    return TRUE;
}

static void
lc_postgres_database_class_init(LcPostgresDatabaseClass *klass)
{
    GObjectClass *object_class = G_OBJECT_CLASS(klass);

    object_class->dispose = lc_postgres_database_dispose;
}

static void
lc_postgres_database_init(LcPostgresDatabase *self)
{
    self->conn = NULL;
    g_mutex_init(&self->lock);
}

static gchar *postgres_meta_get(LcDatabase *base, const gchar *key,
                                 GError **error);
static gboolean postgres_meta_set(LcDatabase *base, const gchar *key,
                                  const gchar *value, GError **error);
static gboolean postgres_was_created(LcDatabase *base);

static void
lc_postgres_database_iface_init(LcDatabaseInterface *iface)
{
    iface->open     = postgres_open;
    iface->close    = postgres_close;
    iface->is_open  = postgres_is_open;
    iface->exec     = postgres_exec;

    iface->save_session    = postgres_save_session;
    iface->load_sessions   = postgres_load_sessions;
    iface->remove_session  = postgres_remove_session;
    iface->set_session_last_activity = postgres_set_session_last_activity;
    iface->save_session_generation = postgres_save_session_generation;
    iface->deactivate_session_generation =
        postgres_deactivate_session_generation;
    iface->set_session_logins = postgres_set_session_logins;
    iface->persist_generation_floor = postgres_persist_generation_floor;
    iface->replace_archived_generation =
        postgres_replace_archived_generation;
    iface->drop_session_generation =
        postgres_drop_session_generation;
    iface->add_turn_record = postgres_add_turn_record;
    iface->get_turn_record = postgres_get_turn_record;

    iface->save_archived_session    = postgres_save_archived_session;
    iface->load_archived_sessions   = postgres_load_archived_sessions;
    iface->remove_archived_session  = postgres_remove_archived_session;

    iface->save_message    = postgres_save_message;
    iface->save_message_resume = postgres_save_message_resume;
    iface->mark_message_started = postgres_mark_message_started;
    iface->load_messages   = postgres_load_messages;
    iface->remove_message  = postgres_remove_message;
    iface->load_next_seq   = postgres_load_next_seq;
    iface->save_next_seq   = postgres_save_next_seq;

    iface->add_audit_entry = postgres_add_audit_entry;
    iface->add_skill_run      = postgres_add_skill_run;
    iface->query_skill_runs   = postgres_query_skill_runs;
    iface->add_token_usage    = postgres_add_token_usage;
    iface->add_token_usage_total = postgres_add_token_usage_total;
    iface->query_token_usage  = postgres_query_token_usage;
    iface->sum_token_usage    = postgres_sum_token_usage;
    iface->count_rows         = postgres_count_rows;

    iface->add_inbox_item     = postgres_add_inbox_item;
    iface->query_inbox_items  = postgres_query_inbox_items;
    iface->get_inbox_item     = postgres_get_inbox_item;
    iface->update_inbox_item  = postgres_update_inbox_item;
    iface->delete_inbox_item  = postgres_delete_inbox_item;
    iface->query_audit     = postgres_query_audit;

    iface->meta_get    = postgres_meta_get;
    iface->meta_set    = postgres_meta_set;
    iface->was_created = postgres_was_created;
    iface->save_message_turn = postgres_save_message_turn;
}

static gchar *
postgres_meta_get(LcDatabase *base, const gchar *key, GError **error)
{
    LcPostgresDatabase *self = LC_POSTGRES_DATABASE(base);
    const char         *params[1];
    PGresult           *res;
    gchar              *value = NULL;

    g_return_val_if_fail(key != NULL, NULL);

    g_mutex_lock(&self->lock);
    if (self->conn == NULL) {
        g_set_error_literal(error, LC_ERROR, LC_ERROR_DATABASE,
                            "meta_get: database is closed");
        g_mutex_unlock(&self->lock);
        return NULL;
    }
    params[0] = key;
    res = PQexecParams(self->conn,
        "SELECT value FROM metadata WHERE key = $1",
        1, NULL, params, NULL, NULL, 0);
    if (PQresultStatus(res) != PGRES_TUPLES_OK) {
        set_pg_error(error, self->conn, "meta_get");
        PQclear(res);
        g_mutex_unlock(&self->lock);
        return NULL;
    }
    if (PQntuples(res) == 1 && !PQgetisnull(res, 0, 0))
        value = g_strdup(PQgetvalue(res, 0, 0));
    PQclear(res);
    g_mutex_unlock(&self->lock);
    return value;
}

static gboolean
postgres_meta_set(
    LcDatabase  *base,
    const gchar *key,
    const gchar *value,
    GError     **error
){
    LcPostgresDatabase *self = LC_POSTGRES_DATABASE(base);
    const char         *params[2];
    PGresult           *res;
    gboolean            ok;

    g_return_val_if_fail(key != NULL && value != NULL, FALSE);

    g_mutex_lock(&self->lock);
    if (self->conn == NULL) {
        g_set_error_literal(error, LC_ERROR, LC_ERROR_DATABASE,
                            "meta_set: database is closed");
        g_mutex_unlock(&self->lock);
        return FALSE;
    }
    params[0] = key;
    params[1] = value;
    res = PQexecParams(self->conn,
        "INSERT INTO metadata (key, value) VALUES ($1, $2) "
        "ON CONFLICT (key) DO UPDATE SET value = EXCLUDED.value",
        2, NULL, params, NULL, NULL, 0);
    ok = PQresultStatus(res) == PGRES_COMMAND_OK;
    if (!ok)
        set_pg_error(error, self->conn, "meta_set");
    PQclear(res);
    g_mutex_unlock(&self->lock);
    return ok;
}

static gboolean
postgres_was_created(LcDatabase *base)
{
    LcPostgresDatabase *self = LC_POSTGRES_DATABASE(base);
    gboolean created;

    g_mutex_lock(&self->lock);
    created = self->created;
    g_mutex_unlock(&self->lock);
    return created;
}

LcPostgresDatabase *
lc_postgres_database_new(void)
{
    return g_object_new(LC_TYPE_POSTGRES_DATABASE, NULL);
}
