/* SPDX-License-Identifier: AGPL-3.0-or-later
 * Copyright (C) 2026
 *
 * test-postgres-database.c - Unit tests for LcPostgresDatabase backend
 *
 * These tests require a running PostgreSQL instance.  Set the
 * environment variable LIBRECLAW_TEST_PG_CONNSTR to a libpq
 * connection string to enable them, e.g.:
 *
 *   LIBRECLAW_TEST_PG_CONNSTR="host=localhost dbname=test_libreclaw" \
 *       make DEBUG=1 test
 *
 * When the variable is unset every test is skipped automatically.
 */

#include "libreclaw.h"
#include <string.h>
#include <libpq-fe.h>

/* ================================================================= */
/* Helper: get connstr or skip the test                               */
/* ================================================================= */

static const gchar *
get_connstr(void)
{
    const gchar *cs = g_getenv("LIBRECLAW_TEST_PG_CONNSTR");
    if (cs == NULL || cs[0] == '\0')
        g_test_skip("LIBRECLAW_TEST_PG_CONNSTR not set");
    return cs;
}

/* ================================================================= */
/* Helper: create a connected postgres database for testing           */
/* ================================================================= */

static LcDatabase *
open_test_db(void)
{
    const gchar          *cs;
    LcPostgresDatabase   *pg;
    GError               *error = NULL;
    gboolean              ok;

    cs = get_connstr();
    if (cs == NULL)
        return NULL;

    pg = lc_postgres_database_new();
    ok = lc_database_open(LC_DATABASE(pg), cs, &error);
    g_assert_no_error(error);
    g_assert_true(ok);
    g_assert_true(lc_database_is_open(LC_DATABASE(pg)));

    return LC_DATABASE(pg);
}

static LcDatabase *
create_test_db(void)
{
    LcDatabase *pg = open_test_db();

    if (pg == NULL)
        return NULL;

    /* Clean tables before each test so state is fresh.
     *
     * These must match SCHEMA_SQL in lc-postgres-database.c.  Until
     * 0.24.0 two of them named tables that have never existed
     * ("in_flight_messages" and "next_seq"), so in-flight messages and
     * the sequence counter silently leaked between tests. */
    lc_database_exec(LC_DATABASE(pg), "DELETE FROM messages", NULL);
    lc_database_exec(LC_DATABASE(pg), "DELETE FROM sessions", NULL);
    lc_database_exec(LC_DATABASE(pg), "DELETE FROM archived_sessions", NULL);
    lc_database_exec(LC_DATABASE(pg), "DELETE FROM audit_log", NULL);
    lc_database_exec(LC_DATABASE(pg), "DELETE FROM metadata", NULL);
    lc_database_exec(LC_DATABASE(pg), "DELETE FROM skill_runs", NULL);
    lc_database_exec(LC_DATABASE(pg), "DELETE FROM token_usage", NULL);
    lc_database_exec(LC_DATABASE(pg), "DELETE FROM inbox_items", NULL);

    return pg;
}

/* ================================================================= */
/* Tests: connection recovery                                         */
/* ================================================================= */

/*
 * Kill @victim's server-side backend from a second connection, the way
 * a PostgreSQL restart or an admin pg_terminate_backend() would.
 *
 * The statement runs on its own connection and excludes itself, so
 * everything else attached to this database -- including @victim -- is
 * disconnected.  That is exactly the production event: the client is
 * left holding a socket the server has closed.
 */
static void
kill_other_backends(void)
{
    const gchar        *cs = get_connstr();
    LcPostgresDatabase *killer;
    GError             *error = NULL;

    g_assert_nonnull(cs);

    killer = lc_postgres_database_new();
    g_assert_true(lc_database_open(LC_DATABASE(killer), cs, &error));
    g_assert_no_error(error);

    lc_database_exec(LC_DATABASE(killer),
        "SELECT pg_terminate_backend(pid) FROM pg_stat_activity "
        "WHERE datname = current_database() AND pid <> pg_backend_pid()",
        NULL);

    lc_database_close(LC_DATABASE(killer));
    g_object_unref(killer);
}

/*
 * The regression this exists for.
 *
 * libpq connections do not survive the server going away and do not
 * repair themselves, and PQstatus() was consulted exactly once, at open.
 * So a PostgreSQL restart under a running daemon left every subsequent
 * write failing with "no connection to the server" until libreclaw was
 * restarted -- silently, with the daemon otherwise healthy. Observed in
 * production as a nine-hour hole in token usage, audit entries, session
 * saves and message tracking.
 *
 * Asserting that a write works is not enough; it has to work AFTER the
 * connection has actually been destroyed.
 *
 * The brief wait is not padding. libpq learns the peer is gone when the
 * EOF is delivered, not when the backend dies, so a connection killed
 * microseconds ago still reports CONNECTION_OK. Every real outage is
 * seconds to hours old by the time the next statement runs; this waits
 * so the test exercises that case rather than a race no production
 * workload sits in.
 */
static void
test_pg_reconnect_survives_backend_kill(void)
{
    LcDatabase *db = create_test_db();
    GError     *error = NULL;

    if (db == NULL)
        return;   /* skipped: no test connstr */

    g_assert_true(lc_database_save_session(db, "s:before", "ai-1",
                                           "@u", "matrix", "!r",
                                           "before", 1000, &error));
    g_assert_no_error(error);

    kill_other_backends();
    g_usleep(2 * G_USEC_PER_SEC);

    /* Before the fix this failed with "no connection to the server" --
     * and would have kept failing forever. */
    g_assert_true(lc_database_save_session(db, "s:after", "ai-2",
                                           "@u", "matrix", "!r",
                                           "after", 2000, &error));
    g_assert_no_error(error);

    /* A second write, to prove the reset left a usable connection
     * rather than a single-shot recovery. */
    g_assert_true(lc_database_save_session(db, "s:after2", "ai-3",
                                           "@u", "matrix", "!r",
                                           "after2", 3000, &error));
    g_assert_no_error(error);

    g_assert_true(lc_database_is_open(db));

    lc_database_close(db);
    g_object_unref(db);
}

/*
 * The pathological case the design deliberately does not paper over: a
 * write issued in the same instant the server dies.
 *
 * That one write is lost -- its failure is what marks the connection
 * dead -- and retrying it automatically would risk duplicating a row
 * that may already have committed. What must NOT happen is the old
 * behaviour, where everything after it was lost too. So: the first
 * write's outcome is not asserted; the recovery is.
 */
static void
test_pg_reconnect_after_in_flight_loss(void)
{
    LcDatabase *db = create_test_db();
    GError     *error = NULL;

    if (db == NULL)
        return;

    kill_other_backends();

    /* May succeed or fail depending on where the EOF landed; either is
     * correct, and neither is what this tests. */
    lc_database_save_session(db, "s:racy", "ai-0", "@u", "matrix", "!r",
                             "racy", 500, NULL);
    g_clear_error(&error);

    /* The next one must work. */
    g_assert_true(lc_database_save_session(db, "s:recovered", "ai-1",
                                           "@u", "matrix", "!r",
                                           "recovered", 1000, &error));
    g_assert_no_error(error);

    lc_database_close(db);
    g_object_unref(db);
}

/* Reads go through the same path and must recover identically -- and
 * the row written before the kill is still there, so recovery is a
 * reconnect and not a silently fresh, empty database. */
static void
test_pg_reconnect_reads_too(void)
{
    LcDatabase *db = create_test_db();
    GError     *error = NULL;
    GPtrArray  *rows;

    if (db == NULL)
        return;

    g_assert_true(lc_database_save_session(db, "s:persisted", "ai-1",
                                           "@u", "matrix", "!r",
                                           "persisted", 1000, &error));
    g_assert_no_error(error);

    kill_other_backends();
    g_usleep(2 * G_USEC_PER_SEC);

    rows = lc_database_load_sessions(db, &error);
    g_assert_no_error(error);
    g_assert_nonnull(rows);
    g_assert_cmpuint(rows->len, ==, 1);
    g_ptr_array_unref(rows);

    lc_database_close(db);
    g_object_unref(db);
}

/* ================================================================= */
/* Tests: lifecycle                                                   */
/* ================================================================= */

static void
test_postgres_open_close(void)
{
    const gchar          *cs;
    LcPostgresDatabase   *pg;
    GError               *error = NULL;

    cs = get_connstr();
    if (cs == NULL) return;

    pg = lc_postgres_database_new();
    g_assert_nonnull(pg);
    g_assert_false(lc_database_is_open(LC_DATABASE(pg)));

    g_assert_true(lc_database_open(LC_DATABASE(pg), cs, &error));
    g_assert_no_error(error);
    g_assert_true(lc_database_is_open(LC_DATABASE(pg)));

    lc_database_close(LC_DATABASE(pg));
    g_assert_false(lc_database_is_open(LC_DATABASE(pg)));

    g_object_unref(pg);
}

static void
test_postgres_double_open_fails(void)
{
    LcDatabase *db;
    GError     *error = NULL;
    gboolean    ok;

    db = create_test_db();
    if (db == NULL) return;

    ok = lc_database_open(db, get_connstr(), &error);
    g_assert_false(ok);
    g_assert_nonnull(error);
    g_error_free(error);

    g_object_unref(db);
}

static void
test_postgres_implements_interface(void)
{
    LcPostgresDatabase *pg;

    pg = lc_postgres_database_new();
    g_assert_true(LC_IS_DATABASE(pg));
    g_object_unref(pg);
}

/* ================================================================= */
/* Tests: sessions                                                    */
/* ================================================================= */

static void
test_pg_save_load_sessions(void)
{
    LcDatabase  *db;
    GPtrArray   *rows;
    GError      *error = NULL;
    LcDbSession *row;

    db = create_test_db();
    if (db == NULL) return;

    g_assert_true(lc_database_save_session(db, "key1", "uuid-1",
        "alice", "matrix", "!room1", "hello world", 1000, &error));
    g_assert_no_error(error);

    g_assert_true(lc_database_save_session(db, "key2", "uuid-2",
        "bob", "local", NULL, "goodbye", 2000, &error));
    g_assert_no_error(error);

    rows = lc_database_load_sessions(db, &error);
    g_assert_no_error(error);
    g_assert_nonnull(rows);
    g_assert_cmpuint(rows->len, ==, 2);

    row = (LcDbSession *)g_ptr_array_index(rows, 0);
    g_assert_cmpstr(row->session_key, ==, "key1");
    g_assert_cmpstr(row->ai_session_id, ==, "uuid-1");
    g_assert_cmpstr(row->sender, ==, "alice");
    g_assert_cmpstr(row->channel, ==, "matrix");
    g_assert_cmpint(row->created_at, ==, 1000);

    g_ptr_array_unref(rows);
    g_object_unref(db);
}

static void
test_pg_save_session_upsert(void)
{
    LcDatabase  *db;
    GPtrArray   *rows;
    GError      *error = NULL;
    LcDbSession *row;

    db = create_test_db();
    if (db == NULL) return;

    /* Insert then update the same key */
    lc_database_save_session(db, "key1", "uuid-1", "alice",
                             "matrix", "!room1", "first", 1000, &error);
    lc_database_save_session(db, "key1", "uuid-2", "alice",
                             "matrix", "!room1", "second", 1001, &error);

    rows = lc_database_load_sessions(db, &error);
    g_assert_cmpuint(rows->len, ==, 1);

    row = (LcDbSession *)g_ptr_array_index(rows, 0);
    g_assert_cmpstr(row->ai_session_id, ==, "uuid-2");
    g_assert_cmpstr(row->prompt_preview, ==, "second");

    g_ptr_array_unref(rows);
    g_object_unref(db);
}

static void
test_pg_remove_session(void)
{
    LcDatabase *db;
    GPtrArray  *rows;
    GError     *error = NULL;

    db = create_test_db();
    if (db == NULL) return;

    lc_database_save_session(db, "key1", "uuid-1", "alice",
                             "matrix", "!room1", "hello", 1000, &error);
    g_assert_true(lc_database_remove_session(db, "key1", &error));
    g_assert_no_error(error);

    rows = lc_database_load_sessions(db, &error);
    g_assert_cmpuint(rows->len, ==, 0);
    g_ptr_array_unref(rows);

    g_object_unref(db);
}

/*
 * lc_database_drop_session_generation() (VENTURE #153): the row and the
 * key's archived conversations go, other rows and other keys' archive
 * stay, @existed says whether there was an active row, and a save that
 * was snapshotted before the drop -- an older generation -- does not put
 * the conversation back.  A newer one reuses the key normally.
 */
static void
check_drop_session_generation(LcDatabase *db)
{
    g_autoptr(GPtrArray) rows = NULL;
    g_autoptr(GPtrArray) archived = NULL;
    GError  *error = NULL;
    gboolean existed = FALSE;
    gboolean saw_b = FALSE;
    guint    i;

    g_assert_true(lc_database_save_session_generation(db, "key-a", "uuid-a",
        "op", "clawtilla", "session:chief:01a", "a", 1000, 2000, 10, &error));
    g_assert_true(lc_database_save_session_generation(db, "key-b", "uuid-b",
        "op", "clawtilla", "session:chief:01b", "b", 1000, 2000, 10, &error));
    g_assert_no_error(error);
    archived = g_ptr_array_new_with_free_func(
        (GDestroyNotify)lc_db_archived_session_free);
    g_ptr_array_add(archived,
        lc_db_archived_session_new("key-a", "uuid-a-old", "a", 900, 950));
    g_ptr_array_add(archived,
        lc_db_archived_session_new("key-b", "uuid-b-old", "b", 900, 950));
    g_assert_true(lc_database_replace_archived_generation(db, archived, 10,
                                                          &error));
    g_assert_no_error(error);
    g_clear_pointer(&archived, g_ptr_array_unref);

    /* Drop A at generation 20 */
    g_assert_true(lc_database_drop_session_generation(db, "key-a", 20,
                                                      &existed, &error));
    g_assert_no_error(error);
    g_assert_true(existed);

    rows = lc_database_load_sessions(db, &error);
    g_assert_no_error(error);
    for (i = 0; i < rows->len; i++) {
        LcDbSession *row = g_ptr_array_index(rows, i);

        g_assert_cmpstr(row->session_key, !=, "key-a");
        if (g_strcmp0(row->session_key, "key-b") == 0)
            saw_b = TRUE;
    }
    g_assert_true(saw_b);
    g_clear_pointer(&rows, g_ptr_array_unref);

    archived = lc_database_load_archived_sessions(db, &error);
    g_assert_no_error(error);
    g_assert_cmpuint(archived->len, ==, 1);
    g_assert_cmpstr(((LcDbArchivedSession *)
                     g_ptr_array_index(archived, 0))->key, ==, "key-b");
    g_clear_pointer(&archived, g_ptr_array_unref);

    /* A snapshot from before the drop loses, for the row and the archive */
    g_assert_true(lc_database_save_session_generation(db, "key-a", "uuid-a",
        "op", "clawtilla", "session:chief:01a", "a", 1000, 2000, 15, &error));
    g_assert_no_error(error);
    archived = g_ptr_array_new_with_free_func(
        (GDestroyNotify)lc_db_archived_session_free);
    g_ptr_array_add(archived,
        lc_db_archived_session_new("key-a", "uuid-a-old", "a", 900, 950));
    g_assert_true(lc_database_replace_archived_generation(db, archived, 15,
                                                          &error));
    g_assert_no_error(error);
    g_clear_pointer(&archived, g_ptr_array_unref);

    rows = lc_database_load_sessions(db, &error);
    for (i = 0; i < rows->len; i++)
        g_assert_cmpstr(((LcDbSession *)g_ptr_array_index(rows, i))
                            ->session_key, !=, "key-a");
    g_clear_pointer(&rows, g_ptr_array_unref);
    archived = lc_database_load_archived_sessions(db, &error);
    for (i = 0; i < archived->len; i++)
        g_assert_cmpstr(((LcDbArchivedSession *)
                         g_ptr_array_index(archived, i))->key, !=, "key-a");
    g_clear_pointer(&archived, g_ptr_array_unref);

    /* Dropping again: nothing active was there */
    g_assert_true(lc_database_drop_session_generation(db, "key-a", 30,
                                                      &existed, &error));
    g_assert_no_error(error);
    g_assert_false(existed);

    /* A never-seen key: no row, nothing existed, and no error */
    g_assert_true(lc_database_drop_session_generation(db, "key-z", 31,
                                                      &existed, &error));
    g_assert_no_error(error);
    g_assert_false(existed);

    /* A later conversation under the same key is stored as usual */
    g_assert_true(lc_database_save_session_generation(db, "key-a", "uuid-a2",
        "op", "clawtilla", "session:chief:01a", "a2", 3000, 3000, 40, &error));
    g_assert_no_error(error);
    rows = lc_database_load_sessions(db, &error);
    saw_b = FALSE;
    for (i = 0; i < rows->len; i++) {
        LcDbSession *row = g_ptr_array_index(rows, i);

        if (g_strcmp0(row->session_key, "key-a") == 0) {
            g_assert_cmpstr(row->ai_session_id, ==, "uuid-a2");
            saw_b = TRUE;
        }
    }
    g_assert_true(saw_b);
    g_clear_pointer(&rows, g_ptr_array_unref);
}

static void
test_pg_drop_session_generation(void)
{
    LcDatabase *db = create_test_db();

    if (db == NULL) return;

    check_drop_session_generation(db);
    g_object_unref(db);
}

/* ================================================================= */
/* Tests: archived sessions                                           */
/* ================================================================= */

static void
test_pg_archived_sessions(void)
{
    LcDatabase          *db;
    GPtrArray           *rows;
    GError              *error = NULL;
    LcDbArchivedSession *row;

    db = create_test_db();
    if (db == NULL) return;

    g_assert_true(lc_database_save_archived_session(db, "key1", "uuid-1",
        "preview1", 1000, 2000, &error));
    g_assert_true(lc_database_save_archived_session(db, "key2", "uuid-2",
        "preview2", 1500, 2500, &error));

    rows = lc_database_load_archived_sessions(db, &error);
    g_assert_no_error(error);
    g_assert_cmpuint(rows->len, ==, 2);

    /* Ordered by closed_at DESC */
    row = (LcDbArchivedSession *)g_ptr_array_index(rows, 0);
    g_assert_cmpstr(row->ai_session_id, ==, "uuid-2");
    g_assert_cmpint(row->closed_at, ==, 2500);

    g_ptr_array_unref(rows);

    /* Remove one */
    g_assert_true(lc_database_remove_archived_session(db, "uuid-1", &error));
    rows = lc_database_load_archived_sessions(db, &error);
    g_assert_cmpuint(rows->len, ==, 1);
    g_ptr_array_unref(rows);

    g_object_unref(db);
}

/* ================================================================= */
/* Tests: messages                                                    */
/* ================================================================= */

static void
test_pg_save_load_messages(void)
{
    LcDatabase  *db;
    GPtrArray   *rows;
    GError      *error = NULL;
    LcDbMessage *msg;

    db = create_test_db();
    if (db == NULL) return;

    g_assert_true(lc_database_save_message(db, "msg-1", "key1", "uuid-1",
        "matrix", "!room1", "alice", "hello world", 1000, &error));
    g_assert_true(lc_database_save_message(db, "msg-2", "key2", "uuid-2",
        "local", NULL, "bob", "goodbye", 2000, &error));

    rows = lc_database_load_messages(db, &error);
    g_assert_no_error(error);
    g_assert_cmpuint(rows->len, ==, 2);

    msg = (LcDbMessage *)g_ptr_array_index(rows, 0);
    g_assert_cmpstr(msg->id, ==, "msg-1");
    g_assert_cmpstr(msg->session_key, ==, "key1");

    g_ptr_array_unref(rows);
    g_object_unref(db);
}

static void
test_pg_remove_message(void)
{
    LcDatabase *db;
    GPtrArray  *rows;
    GError     *error = NULL;

    db = create_test_db();
    if (db == NULL) return;

    lc_database_save_message(db, "msg-1", "key1", "uuid-1",
        "matrix", "!room1", "alice", "hello", 1000, &error);
    g_assert_true(lc_database_remove_message(db, "msg-1", &error));

    rows = lc_database_load_messages(db, &error);
    g_assert_cmpuint(rows->len, ==, 0);
    g_ptr_array_unref(rows);

    g_object_unref(db);
}

/* ================================================================= */
/* Tests: next_seq                                                    */
/* ================================================================= */

static void
test_pg_next_seq(void)
{
    LcDatabase *db;
    GError     *error = NULL;

    db = create_test_db();
    if (db == NULL) return;

    /* Default is 1 */
    g_assert_cmpuint(lc_database_load_next_seq(db), ==, 1);

    g_assert_true(lc_database_save_next_seq(db, 42, &error));
    g_assert_cmpuint(lc_database_load_next_seq(db), ==, 42);

    /* Overwrite */
    g_assert_true(lc_database_save_next_seq(db, 100, &error));
    g_assert_cmpuint(lc_database_load_next_seq(db), ==, 100);

    g_object_unref(db);
}

/* ================================================================= */
/* Tests: audit log                                                   */
/* ================================================================= */

static void
test_pg_audit_add_and_query(void)
{
    LcDatabase     *db;
    GPtrArray      *rows;
    GError         *error = NULL;
    LcDbAuditEntry *entry;

    db = create_test_db();
    if (db == NULL) return;

    g_assert_true(lc_database_add_audit_entry(db,
        "session_created", "matrix", "!room1", "alice",
        "key1", "Created session key1", &error));
    g_assert_true(lc_database_add_audit_entry(db,
        "message_received", "matrix", "!room1", "bob",
        "key2", "Message from bob", &error));
    g_assert_true(lc_database_add_audit_entry(db,
        "session_created", "local", NULL, "carol",
        "key3", "Local session", &error));

    /* Query all */
    rows = lc_database_query_audit(db, NULL, NULL, NULL, 0, 0, &error);
    g_assert_no_error(error);
    g_assert_cmpuint(rows->len, ==, 3);
    g_ptr_array_unref(rows);

    /* Filter by action */
    rows = lc_database_query_audit(db, "session_created", NULL, NULL,
                                   0, 0, &error);
    g_assert_cmpuint(rows->len, ==, 2);
    g_ptr_array_unref(rows);

    /* Filter by sender */
    rows = lc_database_query_audit(db, NULL, NULL, "bob", 0, 0, &error);
    g_assert_cmpuint(rows->len, ==, 1);
    entry = (LcDbAuditEntry *)g_ptr_array_index(rows, 0);
    g_assert_cmpstr(entry->action, ==, "message_received");
    g_assert_cmpstr(entry->sender, ==, "bob");
    g_ptr_array_unref(rows);

    /* Limit */
    rows = lc_database_query_audit(db, NULL, NULL, NULL, 0, 1, &error);
    g_assert_cmpuint(rows->len, ==, 1);
    g_ptr_array_unref(rows);

    g_object_unref(db);
}

static void
test_pg_audit_nullable_fields(void)
{
    LcDatabase     *db;
    GPtrArray      *rows;
    GError         *error = NULL;
    LcDbAuditEntry *entry;

    db = create_test_db();
    if (db == NULL) return;

    /* All nullable fields as NULL */
    g_assert_true(lc_database_add_audit_entry(db,
        "test_action", NULL, NULL, NULL, NULL, NULL, &error));

    rows = lc_database_query_audit(db, NULL, NULL, NULL, 0, 0, &error);
    g_assert_cmpuint(rows->len, ==, 1);
    entry = (LcDbAuditEntry *)g_ptr_array_index(rows, 0);
    g_assert_cmpstr(entry->action, ==, "test_action");
    g_assert_null(entry->channel);
    g_assert_null(entry->room);
    g_assert_null(entry->sender);
    g_ptr_array_unref(rows);

    g_object_unref(db);
}

/* ================================================================= */
/* Tests: edge cases                                                  */
/* ================================================================= */

static void
test_pg_load_sessions_empty(void)
{
    LcDatabase *db;
    GPtrArray  *rows;
    GError     *error = NULL;

    db = create_test_db();
    if (db == NULL) return;

    rows = lc_database_load_sessions(db, &error);
    g_assert_no_error(error);
    g_assert_cmpuint(rows->len, ==, 0);
    g_ptr_array_unref(rows);
    g_object_unref(db);
}

static void
test_pg_load_messages_empty(void)
{
    LcDatabase *db;
    GPtrArray  *rows;
    GError     *error = NULL;

    db = create_test_db();
    if (db == NULL) return;

    rows = lc_database_load_messages(db, &error);
    g_assert_no_error(error);
    g_assert_cmpuint(rows->len, ==, 0);
    g_ptr_array_unref(rows);
    g_object_unref(db);
}

static void
test_pg_load_archived_empty(void)
{
    LcDatabase *db;
    GPtrArray  *rows;
    GError     *error = NULL;

    db = create_test_db();
    if (db == NULL) return;

    rows = lc_database_load_archived_sessions(db, &error);
    g_assert_no_error(error);
    g_assert_cmpuint(rows->len, ==, 0);
    g_ptr_array_unref(rows);
    g_object_unref(db);
}

static void
test_pg_query_audit_empty(void)
{
    LcDatabase *db;
    GPtrArray  *rows;
    GError     *error = NULL;

    db = create_test_db();
    if (db == NULL) return;

    rows = lc_database_query_audit(db, NULL, NULL, NULL, 0, 0, &error);
    g_assert_no_error(error);
    g_assert_cmpuint(rows->len, ==, 0);
    g_ptr_array_unref(rows);
    g_object_unref(db);
}

static void
test_pg_save_session_null_fields(void)
{
    LcDatabase  *db;
    GPtrArray   *rows;
    GError      *error = NULL;
    LcDbSession *row;

    db = create_test_db();
    if (db == NULL) return;

    /* NULL optional fields should store as empty strings */
    g_assert_true(lc_database_save_session(db, "key1", NULL,
        NULL, NULL, NULL, NULL, 0, &error));

    rows = lc_database_load_sessions(db, &error);
    g_assert_cmpuint(rows->len, ==, 1);
    row = (LcDbSession *)g_ptr_array_index(rows, 0);
    g_assert_cmpstr(row->session_key, ==, "key1");
    g_ptr_array_unref(rows);

    g_object_unref(db);
}

/* ================================================================= */
/* Tests: exec                                                        */
/* ================================================================= */

static void
test_pg_exec_raw_sql(void)
{
    LcDatabase *db;
    GError     *error = NULL;

    db = create_test_db();
    if (db == NULL) return;

    g_assert_true(lc_database_exec(db,
        "CREATE TABLE IF NOT EXISTS test_table "
        "(id BIGSERIAL PRIMARY KEY, val TEXT)",
        &error));
    g_assert_no_error(error);

    g_assert_true(lc_database_exec(db,
        "INSERT INTO test_table (val) VALUES ('hello')",
        &error));
    g_assert_no_error(error);

    /* Clean up */
    lc_database_exec(db, "DROP TABLE test_table", NULL);

    g_object_unref(db);
}

static void
test_pg_exec_bad_sql(void)
{
    LcDatabase *db;
    GError     *error = NULL;
    gboolean    ok;

    db = create_test_db();
    if (db == NULL) return;

    ok = lc_database_exec(db, "THIS IS NOT VALID SQL", &error);
    g_assert_false(ok);
    g_assert_nonnull(error);
    g_error_free(error);

    g_object_unref(db);
}

/* ================================================================= */
/* Tests: inbox (Since 0.25.0)                                        */
/* ================================================================= */

/*
 * These mirror the sqlite cases in test-inbox.c on purpose.  The two
 * backends are separate hand-written implementations of the same vtable,
 * so anything asserted on only one of them is a place they are free to
 * drift -- and the drift would only show up on whichever backend the
 * operator happens to run.
 */

static void
test_pg_inbox_add_and_get(void)
{
    LcDatabase *db = create_test_db();
    GError     *error = NULL;
    g_autoptr(LcDbInboxItem) got = NULL;
    gint64 id;

    if (db == NULL) return;

    id = lc_database_add_inbox_item(db, "matrix:!r:s:@u", "clawdbot",
                                     LC_INBOX_KIND_QUESTION,
                                     "Should I deploy?",
                                     "migration untested",
                                     LC_INBOX_PRIORITY_HIGH,
                                     1800000000, "MR !42", 1700000000,
                                     &error);
    g_assert_no_error(error);
    /* RETURNING id, not a follow-up lastval() that could race. */
    g_assert_cmpint(id, >, 0);

    got = lc_database_get_inbox_item(db, id, &error);
    g_assert_no_error(error);
    g_assert_nonnull(got);

    g_assert_cmpstr(got->session_key, ==, "matrix:!r:s:@u");
    g_assert_cmpstr(got->agent, ==, "clawdbot");
    g_assert_cmpstr(got->kind, ==, LC_INBOX_KIND_QUESTION);
    g_assert_cmpstr(got->title, ==, "Should I deploy?");
    g_assert_cmpstr(got->body, ==, "migration untested");
    g_assert_cmpstr(got->state, ==, LC_INBOX_STATE_NEW);
    g_assert_cmpstr(got->priority, ==, LC_INBOX_PRIORITY_HIGH);
    g_assert_cmpint(got->due_at, ==, 1800000000);
    g_assert_cmpint(got->created_at, ==, 1700000000);
    g_assert_cmpint(got->updated_at, ==, 1700000000);
    g_assert_cmpint(got->answered_at, ==, 0);
    g_assert_null(got->answer);

    lc_database_close(db);
    g_object_unref(db);
}

static void
test_pg_inbox_defaults_and_nulls(void)
{
    LcDatabase *db = create_test_db();
    GError     *error = NULL;
    g_autoptr(LcDbInboxItem) got = NULL;
    gint64 id;

    if (db == NULL) return;

    id = lc_database_add_inbox_item(db, NULL, NULL, NULL, "bare", NULL,
                                     NULL, 0, NULL, 0, &error);
    g_assert_no_error(error);

    got = lc_database_get_inbox_item(db, id, &error);
    g_assert_nonnull(got);

    g_assert_cmpstr(got->kind, ==, LC_INBOX_KIND_NOTE);
    g_assert_cmpstr(got->priority, ==, LC_INBOX_PRIORITY_NORMAL);
    /* Optional text stays SQL NULL rather than being flattened to "",
     * matching sqlite. */
    g_assert_null(got->session_key);
    g_assert_null(got->body);
    g_assert_null(got->links);
    g_assert_cmpint(got->created_at, >, 0);

    lc_database_close(db);
    g_object_unref(db);
}

static void
test_pg_inbox_get_missing(void)
{
    LcDatabase *db = create_test_db();
    GError     *error = NULL;
    LcDbInboxItem *got;

    if (db == NULL) return;

    got = lc_database_get_inbox_item(db, 987654, &error);
    /* NULL with no error, same contract as sqlite. */
    g_assert_null(got);
    g_assert_no_error(error);

    lc_database_close(db);
    g_object_unref(db);
}

static void
test_pg_inbox_update(void)
{
    LcDatabase *db = create_test_db();
    GError     *error = NULL;
    g_autoptr(LcDbInboxItem) got = NULL;
    gint64 id;

    if (db == NULL) return;

    id = lc_database_add_inbox_item(db, NULL, NULL,
                                     LC_INBOX_KIND_QUESTION, "q", NULL,
                                     NULL, 0, NULL, 1600000000, &error);
    g_assert_no_error(error);

    g_assert_true(lc_database_update_inbox_item(db, id,
                                                 LC_INBOX_STATE_DONE,
                                                 "yes", 0, &error));
    g_assert_no_error(error);

    got = lc_database_get_inbox_item(db, id, &error);
    g_assert_nonnull(got);
    g_assert_cmpstr(got->state, ==, LC_INBOX_STATE_DONE);
    g_assert_cmpstr(got->answer, ==, "yes");
    g_assert_cmpint(got->answered_at, >, 0);
    g_assert_cmpint(got->updated_at, >, got->created_at);

    lc_database_close(db);
    g_object_unref(db);
}

static void
test_pg_inbox_update_missing_and_empty(void)
{
    LcDatabase *db = create_test_db();
    GError     *error = NULL;
    gint64 id;

    if (db == NULL) return;

    /* PQcmdTuples is how Postgres reports "changed nothing"; a missing
     * id must be an error on both backends or the REST layer answers
     * 200 for an id that does not exist. */
    g_assert_false(lc_database_update_inbox_item(db, 987654,
                                                  LC_INBOX_STATE_DONE,
                                                  NULL, 0, &error));
    g_assert_error(error, LC_ERROR, LC_ERROR_API_NOT_FOUND);
    g_clear_error(&error);

    id = lc_database_add_inbox_item(db, NULL, NULL, NULL, "t", NULL, NULL,
                                     0, NULL, 0, &error);
    g_assert_no_error(error);

    g_assert_false(lc_database_update_inbox_item(db, id, NULL, NULL, 0,
                                                  &error));
    g_assert_error(error, LC_ERROR, LC_ERROR_API_BAD_REQUEST);
    g_clear_error(&error);

    lc_database_close(db);
    g_object_unref(db);
}

static void
test_pg_inbox_query_filters_and_order(void)
{
    LcDatabase *db = create_test_db();
    GError     *error = NULL;
    g_autoptr(GPtrArray) all = NULL;
    g_autoptr(GPtrArray) by_kind = NULL;
    g_autoptr(GPtrArray) by_session = NULL;
    g_autoptr(GPtrArray) since_rows = NULL;
    g_autoptr(GPtrArray) limited = NULL;

    if (db == NULL) return;

    lc_database_add_inbox_item(db, "s1", NULL, LC_INBOX_KIND_NOTE, "old",
                               NULL, NULL, 0, NULL, 1000, &error);
    lc_database_add_inbox_item(db, "s1", NULL, LC_INBOX_KIND_ISSUE, "mid",
                               NULL, NULL, 0, NULL, 2000, &error);
    lc_database_add_inbox_item(db, "s2", NULL, LC_INBOX_KIND_ISSUE, "new",
                               NULL, NULL, 0, NULL, 3000, &error);
    g_assert_no_error(error);

    all = lc_database_query_inbox_items(db, NULL, NULL, NULL, 0, 0, &error);
    g_assert_no_error(error);
    g_assert_cmpuint(all->len, ==, 3);
    /* Newest first, same as sqlite. */
    g_assert_cmpstr(((LcDbInboxItem *)g_ptr_array_index(all, 0))->title,
                    ==, "new");

    by_kind = lc_database_query_inbox_items(db, NULL, LC_INBOX_KIND_ISSUE,
                                             NULL, 0, 0, &error);
    g_assert_cmpuint(by_kind->len, ==, 2);

    by_session = lc_database_query_inbox_items(db, NULL, NULL, "s1", 0, 0,
                                                &error);
    g_assert_cmpuint(by_session->len, ==, 2);

    since_rows = lc_database_query_inbox_items(db, NULL, NULL, NULL, 2000,
                                                0, &error);
    g_assert_cmpuint(since_rows->len, ==, 2);

    limited = lc_database_query_inbox_items(db, NULL, NULL, NULL, 0, 1,
                                             &error);
    g_assert_cmpuint(limited->len, ==, 1);
    g_assert_cmpstr(((LcDbInboxItem *)g_ptr_array_index(limited, 0))->title,
                    ==, "new");

    lc_database_close(db);
    g_object_unref(db);
}

static void
test_pg_inbox_awkward_text(void)
{
    LcDatabase *db = create_test_db();
    GError     *error = NULL;
    g_autoptr(LcDbInboxItem) got = NULL;
    gint64 id;
    static const gchar *nasty =
        "'; DROP TABLE inbox_items; -- \xf0\x9f\xa6\x80 \"q\" \n tab\there";

    if (db == NULL) return;

    id = lc_database_add_inbox_item(db, NULL, NULL, NULL, nasty, nasty,
                                     NULL, 0, NULL, 0, &error);
    g_assert_no_error(error);

    got = lc_database_get_inbox_item(db, id, &error);
    g_assert_nonnull(got);
    g_assert_cmpstr(got->title, ==, nasty);

    /* Still queryable, so the table survived. */
    {
        g_autoptr(GPtrArray) rows =
            lc_database_query_inbox_items(db, NULL, NULL, NULL, 0, 0,
                                           &error);
        g_assert_no_error(error);
        g_assert_cmpuint(rows->len, ==, 1);
    }

    lc_database_close(db);
    g_object_unref(db);
}

/* ================================================================= */
/* main                                                               */
/* ================================================================= */


/* ================================================================= */
/* Tests: skill runs and token usage (Since 0.24.0)                   */
/* ================================================================= */

static void
test_pg_skill_runs_add_and_query(void)
{
    LcDatabase          *db = create_test_db();
    GError              *error = NULL;
    g_autoptr(GPtrArray) rows = NULL;
    LcDbSkillRun        *r;

    if (db == NULL) return;

    g_assert_true(lc_database_add_skill_run(db,
        "summarize", "matrix:!r", "matrix", "!r", "@zach:x",
        "summarise", "injected", "detail", 1700000000, &error));
    g_assert_no_error(error);

    rows = lc_database_query_skill_runs(db, NULL, NULL, 0, 0, &error);
    g_assert_no_error(error);
    g_assert_cmpuint(rows->len, ==, 1);

    r = (LcDbSkillRun *)g_ptr_array_index(rows, 0);
    g_assert_cmpstr(r->skill_name, ==, "summarize");
    g_assert_cmpstr(r->trigger_matched, ==, "summarise");
    g_assert_cmpint(r->recorded_at, ==, 1700000000);
    g_assert_cmpint(r->id, >, 0);

    lc_database_close(db);
    g_object_unref(db);
}

static void
test_pg_skill_runs_nullable_fields(void)
{
    LcDatabase          *db = create_test_db();
    GError              *error = NULL;
    g_autoptr(GPtrArray) rows = NULL;
    LcDbSkillRun        *r;

    if (db == NULL) return;

    g_assert_true(lc_database_add_skill_run(db, "bare", NULL, NULL, NULL,
                                            NULL, NULL, NULL, NULL,
                                            1700000000, &error));
    g_assert_no_error(error);

    rows = lc_database_query_skill_runs(db, NULL, NULL, 0, 0, &error);
    r = (LcDbSkillRun *)g_ptr_array_index(rows, 0);

    /* pg_getval must map SQL NULL to NULL, not "". */
    g_assert_null(r->session_key);
    g_assert_null(r->channel);
    g_assert_null(r->outcome);
    g_assert_null(r->detail);

    lc_database_close(db);
    g_object_unref(db);
}

static void
test_pg_skill_runs_filters(void)
{
    LcDatabase          *db = create_test_db();
    GError              *error = NULL;
    g_autoptr(GPtrArray) combined = NULL;

    if (db == NULL) return;

    lc_database_add_skill_run(db, "alpha", NULL, NULL, NULL, NULL, NULL,
                              "injected", NULL, 1000, &error);
    lc_database_add_skill_run(db, "beta", NULL, NULL, NULL, NULL, NULL,
                              "failed", NULL, 2000, &error);
    lc_database_add_skill_run(db, "alpha", NULL, NULL, NULL, NULL, NULL,
                              "failed", NULL, 3000, &error);
    g_assert_no_error(error);

    /* Every filter at once exercises the $n placeholder numbering. */
    combined = lc_database_query_skill_runs(db, "alpha", "failed", 3000, 5,
                                            &error);
    g_assert_no_error(error);
    g_assert_cmpuint(combined->len, ==, 1);

    lc_database_close(db);
    g_object_unref(db);
}

static void
test_pg_token_usage_add_and_query(void)
{
    LcDatabase          *db = create_test_db();
    GError              *error = NULL;
    g_autoptr(GPtrArray) rows = NULL;
    LcDbTokenUsage      *r;

    if (db == NULL) return;

    g_assert_true(lc_database_add_token_usage(db,
        "matrix:!r", "matrix", "!r", "opus", "claude-opus-5",
        1000, 2000, 55000, 1700000000, &error));
    g_assert_no_error(error);

    rows = lc_database_query_token_usage(db, NULL, NULL, 0, 0, &error);
    g_assert_no_error(error);
    g_assert_cmpuint(rows->len, ==, 1);

    r = (LcDbTokenUsage *)g_ptr_array_index(rows, 0);
    g_assert_cmpstr(r->model, ==, "claude-opus-5");
    g_assert_cmpint(r->input_tokens, ==, 1000);
    g_assert_cmpint(r->output_tokens, ==, 2000);
    g_assert_cmpint(r->cost_usd_micros, ==, 55000);
    g_assert_cmpint(r->recorded_at, ==, 1700000000);

    lc_database_close(db);
    g_object_unref(db);
}

/* BIGINT columns must survive values that overflow 32 bits. */
static void
test_pg_token_usage_large_values(void)
{
    LcDatabase          *db = create_test_db();
    GError              *error = NULL;
    g_autoptr(GPtrArray) rows = NULL;
    LcDbTokenUsage      *r;
    const gint64         big = G_GINT64_CONSTANT(5000000000);

    if (db == NULL) return;

    g_assert_true(lc_database_add_token_usage(db, NULL, NULL, NULL, NULL,
                                              "m", big, big, big,
                                              1000, &error));
    g_assert_no_error(error);

    rows = lc_database_query_token_usage(db, NULL, NULL, 0, 0, &error);
    r = (LcDbTokenUsage *)g_ptr_array_index(rows, 0);
    g_assert_cmpint(r->input_tokens, ==, big);
    g_assert_cmpint(r->cost_usd_micros, ==, big);

    lc_database_close(db);
    g_object_unref(db);
}

static void
pg_add_total(LcDatabase  *db,
             const gchar *session_key,
             const gchar *provider_session,
             gint64       total)
{
    GError *error = NULL;

    g_assert_true(lc_database_add_token_usage_total(db,
        session_key, "matrix", "!r", "claude-code", "opus",
        10, 20, provider_session, total, 1700000000, &error));
    g_assert_no_error(error);
}

static void
pg_assert_usage(LcDatabase   *db,
                const gint64 *costs,
                const gint64 *totals,
                guint         n)
{
    GError               *error = NULL;
    g_autoptr(GPtrArray)  rows = NULL;
    guint                 i;

    rows = lc_database_query_token_usage(db, NULL, NULL, 0, 0, &error);
    g_assert_no_error(error);
    g_assert_cmpuint(rows->len, ==, n);
    for (i = 0; i < n; i++) {
        LcDbTokenUsage *r = g_ptr_array_index(rows, n - 1 - i);

        g_assert_cmpint(r->cost_usd_micros, ==, costs[i]);
        g_assert_cmpint(r->provider_total_micros, ==, totals[i]);
    }
}

static void
test_pg_token_usage_totals(void)
{
    LcDatabase   *db = create_test_db();
    const gint64  costs[] = { 100, 150, 150, 30, 300, 20, 70, 80 };
    const gint64  totals[] = { 100, 250, 400, 30, 300, 50, 70, 80 };

    if (db == NULL) return;

    pg_add_total(db, "k", "cli-a", 100);
    pg_add_total(db, "k", "cli-a", 250);
    pg_add_total(db, "k", "cli-a", 400);
    pg_add_total(db, "k", "cli-a", 30);
    pg_add_total(db, "k", "cli-b", 300);
    pg_add_total(db, "k", "cli-a", 50);
    pg_add_total(db, "k", NULL, 70);
    pg_add_total(db, "k", NULL, 80);

    pg_assert_usage(db, costs, totals, G_N_ELEMENTS(costs));

    lc_database_close(db);
    g_object_unref(db);
}

static void
test_pg_token_usage_legacy_totals_restated(void)
{
    LcDatabase   *db = create_test_db();
    const gint64  costs[] = { 1000, 2000, 150, 500, 777, 400, 90, 400 };
    const gint64  totals[] = { 1000, 3000, -1, 500, -1, 900, 90, 1300 };

    if (db == NULL) return;

    g_assert_true(lc_database_exec(db,
        "ALTER TABLE token_usage DROP COLUMN provider_session, "
        "DROP COLUMN provider_total_micros", NULL));
    g_assert_true(lc_database_exec(db,
        "INSERT INTO sessions (session_key, ai_session_id) "
        "VALUES ('k', 'cli-x')", NULL));
    g_assert_true(lc_database_exec(db,
        "INSERT INTO token_usage (recorded_at, session_key, provider, model,"
        " input_tokens, output_tokens, cost_usd_micros) VALUES"
        " (1, 'k', 'claude-code', 'opus', 1, 1, 1000),"
        " (2, 'k', 'claude-code', 'opus', 1, 1, 3000),"
        " (3, 'k', 'claude-code', 'opus', 10, 4, 150),"
        " (4, 'k', 'claude-code', 'opus', 1, 1, 500),"
        " (5, 'k', 'grok-build', 'grok', 1, 1, 777),"
        " (6, 'k', 'claude-code', 'opus', 1, 1, 900),"
        " (7, 'other', 'claude-code', 'opus', 1, 1, 90)", NULL));
    lc_database_close(db);
    g_object_unref(db);

    db = open_test_db();
    pg_add_total(db, "k", "cli-x", 1300);
    lc_database_close(db);
    g_object_unref(db);

    db = open_test_db();
    pg_assert_usage(db, costs, totals, G_N_ELEMENTS(costs));
    lc_database_close(db);
    g_object_unref(db);
}

/* A sessions table of an older release gets its columns, and keeps its rows */
static void
test_pg_sessions_older_columns(void)
{
    LcDatabase *db = create_test_db();
    GPtrArray  *rows;
    GError     *error = NULL;

    if (db == NULL) return;

    g_assert_true(lc_database_exec(db,
        "ALTER TABLE sessions DROP COLUMN last_activity, "
        "DROP COLUMN generation, DROP COLUMN ai_logins", NULL));
    g_assert_true(lc_database_exec(db,
        "ALTER TABLE archived_sessions DROP COLUMN ai_logins", NULL));
    g_assert_true(lc_database_exec(db,
        "INSERT INTO sessions (session_key, ai_session_id) "
        "VALUES ('old', 'cli-old')", NULL));
    lc_database_close(db);
    g_object_unref(db);

    db = open_test_db();
    rows = lc_database_load_sessions(db, &error);
    g_assert_no_error(error);
    g_assert_cmpuint(rows->len, ==, 1);
    g_assert_cmpstr(((LcDbSession *)g_ptr_array_index(rows, 0))->ai_session_id,
                    ==, "cli-old");
    g_ptr_array_unref(rows);
    g_assert_true(lc_database_save_session(db, "new", "cli-new", "@u",
                                           "matrix", "!r", "label", 1000,
                                           &error));
    g_assert_no_error(error);
    rows = lc_database_load_archived_sessions(db, &error);
    g_assert_no_error(error);
    g_ptr_array_unref(rows);
    lc_database_close(db);
    g_object_unref(db);
}

static void
test_pg_new_tables_query_empty(void)
{
    LcDatabase          *db = create_test_db();
    GError              *error = NULL;
    g_autoptr(GPtrArray) skills = NULL;
    g_autoptr(GPtrArray) usage = NULL;

    if (db == NULL) return;

    skills = lc_database_query_skill_runs(db, NULL, NULL, 0, 0, &error);
    g_assert_no_error(error);
    g_assert_nonnull(skills);
    g_assert_cmpuint(skills->len, ==, 0);

    usage = lc_database_query_token_usage(db, NULL, NULL, 0, 0, &error);
    g_assert_no_error(error);
    g_assert_nonnull(usage);
    g_assert_cmpuint(usage->len, ==, 0);

    lc_database_close(db);
    g_object_unref(db);
}


int
main(int argc, char *argv[])
{
    g_test_init(&argc, &argv, NULL);

    /* lifecycle */
    g_test_add_func("/database/postgres/open-close",
                    test_postgres_open_close);
    g_test_add_func("/database/postgres/double-open-fails",
                    test_postgres_double_open_fails);
    g_test_add_func("/database/postgres/implements-interface",
                    test_postgres_implements_interface);

    /* sessions */
    g_test_add_func("/database/postgres/sessions/save-load",
                    test_pg_save_load_sessions);
    g_test_add_func("/database/postgres/sessions/upsert",
                    test_pg_save_session_upsert);
    g_test_add_func("/database/postgres/sessions/drop-generation",
                    test_pg_drop_session_generation);
    g_test_add_func("/database/postgres/sessions/remove",
                    test_pg_remove_session);
    g_test_add_func("/database/postgres/sessions/load-empty",
                    test_pg_load_sessions_empty);
    g_test_add_func("/database/postgres/sessions/null-fields",
                    test_pg_save_session_null_fields);

    /* archived sessions */
    g_test_add_func("/database/postgres/archived/save-load-remove",
                    test_pg_archived_sessions);
    g_test_add_func("/database/postgres/archived/load-empty",
                    test_pg_load_archived_empty);

    /* messages */
    g_test_add_func("/database/postgres/messages/save-load",
                    test_pg_save_load_messages);
    g_test_add_func("/database/postgres/messages/remove",
                    test_pg_remove_message);
    g_test_add_func("/database/postgres/messages/load-empty",
                    test_pg_load_messages_empty);

    /* next_seq */
    g_test_add_func("/database/postgres/next-seq",
                    test_pg_next_seq);

    /* audit */
    g_test_add_func("/database/postgres/audit/add-and-query",
                    test_pg_audit_add_and_query);
    g_test_add_func("/database/postgres/audit/nullable-fields",
                    test_pg_audit_nullable_fields);
    g_test_add_func("/database/postgres/audit/query-empty",
                    test_pg_query_audit_empty);

    /* skill runs and token usage (0.24.0) */
    g_test_add_func("/database/postgres/skill-runs/add-and-query",
                    test_pg_skill_runs_add_and_query);
    g_test_add_func("/database/postgres/skill-runs/nullable-fields",
                    test_pg_skill_runs_nullable_fields);
    g_test_add_func("/database/postgres/skill-runs/filters",
                    test_pg_skill_runs_filters);
    g_test_add_func("/database/postgres/token-usage/add-and-query",
                    test_pg_token_usage_add_and_query);
    g_test_add_func("/database/postgres/token-usage/large-values",
                    test_pg_token_usage_large_values);
    g_test_add_func("/database/postgres/token-usage/totals",
                    test_pg_token_usage_totals);
    g_test_add_func("/database/postgres/token-usage/legacy-totals-restated",
                    test_pg_token_usage_legacy_totals_restated);
    g_test_add_func("/database/postgres/sessions/older-columns",
                    test_pg_sessions_older_columns);
    g_test_add_func("/database/postgres/new-tables/query-empty",
                    test_pg_new_tables_query_empty);

    /* exec */
    g_test_add_func("/database/postgres/inbox/add-and-get",
                    test_pg_inbox_add_and_get);
    g_test_add_func("/database/postgres/inbox/defaults",
                    test_pg_inbox_defaults_and_nulls);
    g_test_add_func("/database/postgres/inbox/get-missing",
                    test_pg_inbox_get_missing);
    g_test_add_func("/database/postgres/inbox/update",
                    test_pg_inbox_update);
    g_test_add_func("/database/postgres/inbox/update-missing",
                    test_pg_inbox_update_missing_and_empty);
    g_test_add_func("/database/postgres/inbox/query",
                    test_pg_inbox_query_filters_and_order);
    g_test_add_func("/database/postgres/inbox/awkward-text",
                    test_pg_inbox_awkward_text);

    g_test_add_func("/database/postgres/reconnect/survives-backend-kill",
                    test_pg_reconnect_survives_backend_kill);
    g_test_add_func("/database/postgres/reconnect/in-flight-loss",
                    test_pg_reconnect_after_in_flight_loss);
    g_test_add_func("/database/postgres/reconnect/reads-too",
                    test_pg_reconnect_reads_too);

    g_test_add_func("/database/postgres/exec/raw-sql",
                    test_pg_exec_raw_sql);
    g_test_add_func("/database/postgres/exec/bad-sql",
                    test_pg_exec_bad_sql);

    return g_test_run();
}
