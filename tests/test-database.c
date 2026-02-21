/* SPDX-License-Identifier: AGPL-3.0-or-later
 * Copyright (C) 2026
 *
 * test-database.c - Unit tests for LcDatabase interface and
 *                    LcSqliteDatabase backend
 */

#include "libreclaw.h"
#include <string.h>

/* ================================================================= */
/* Helper: create an in-memory SQLite database for testing            */
/* ================================================================= */

static LcDatabase *
create_test_db(void)
{
    LcSqliteDatabase *sqlite;
    GError           *error = NULL;
    gboolean          ok;

    sqlite = lc_sqlite_database_new();
    ok = lc_database_open(LC_DATABASE(sqlite), ":memory:", &error);
    g_assert_no_error(error);
    g_assert_true(ok);
    g_assert_true(lc_database_is_open(LC_DATABASE(sqlite)));

    return LC_DATABASE(sqlite);
}

/* ================================================================= */
/* Tests: lifecycle                                                   */
/* ================================================================= */

static void
test_sqlite_open_close(void)
{
    LcSqliteDatabase *sqlite;
    GError           *error = NULL;

    sqlite = lc_sqlite_database_new();
    g_assert_nonnull(sqlite);
    g_assert_false(lc_database_is_open(LC_DATABASE(sqlite)));

    g_assert_true(lc_database_open(LC_DATABASE(sqlite), ":memory:", &error));
    g_assert_no_error(error);
    g_assert_true(lc_database_is_open(LC_DATABASE(sqlite)));

    lc_database_close(LC_DATABASE(sqlite));
    g_assert_false(lc_database_is_open(LC_DATABASE(sqlite)));

    g_object_unref(sqlite);
}

static void
test_sqlite_double_open_fails(void)
{
    LcDatabase *db;
    GError     *error = NULL;
    gboolean    ok;

    db = create_test_db();
    ok = lc_database_open(db, ":memory:", &error);
    g_assert_false(ok);
    g_assert_nonnull(error);
    g_error_free(error);

    g_object_unref(db);
}

static void
test_sqlite_implements_interface(void)
{
    LcSqliteDatabase *sqlite;

    sqlite = lc_sqlite_database_new();
    g_assert_true(LC_IS_DATABASE(sqlite));
    g_object_unref(sqlite);
}

/* ================================================================= */
/* Tests: sessions                                                    */
/* ================================================================= */

static void
test_save_load_sessions(void)
{
    LcDatabase *db;
    GPtrArray  *rows;
    GError     *error = NULL;
    LcDbSession *row;

    db = create_test_db();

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
test_save_session_upsert(void)
{
    LcDatabase *db;
    GPtrArray  *rows;
    GError     *error = NULL;
    LcDbSession *row;

    db = create_test_db();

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
test_remove_session_preserves_history(void)
{
    LcDatabase *db;
    GPtrArray  *rows;
    GError     *error = NULL;

    db = create_test_db();

    lc_database_save_session(db, "key1", "uuid-1", "alice",
                             "matrix", "!room1", "hello", 1000, &error);
    g_assert_true(lc_database_remove_session(db, "key1", &error));
    g_assert_no_error(error);

    /* Active sessions should be empty (removed = marked inactive) */
    rows = lc_database_load_sessions(db, &error);
    g_assert_cmpuint(rows->len, ==, 0);
    g_ptr_array_unref(rows);

    g_object_unref(db);
}

/* ================================================================= */
/* Tests: archived sessions                                           */
/* ================================================================= */

static void
test_archived_sessions(void)
{
    LcDatabase *db;
    GPtrArray  *rows;
    GError     *error = NULL;
    LcDbArchivedSession *row;

    db = create_test_db();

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
test_save_load_messages(void)
{
    LcDatabase *db;
    GPtrArray  *rows;
    GError     *error = NULL;
    LcDbMessage *msg;

    db = create_test_db();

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
test_remove_message(void)
{
    LcDatabase *db;
    GPtrArray  *rows;
    GError     *error = NULL;

    db = create_test_db();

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
test_next_seq(void)
{
    LcDatabase *db;
    GError     *error = NULL;

    db = create_test_db();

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
test_audit_add_and_query(void)
{
    LcDatabase *db;
    GPtrArray  *rows;
    GError     *error = NULL;
    LcDbAuditEntry *entry;

    db = create_test_db();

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
test_audit_nullable_fields(void)
{
    LcDatabase *db;
    GPtrArray  *rows;
    GError     *error = NULL;
    LcDbAuditEntry *entry;

    db = create_test_db();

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
/* Tests: row type constructors                                       */
/* ================================================================= */

static void
test_db_session_new_free(void)
{
    LcDbSession *row;

    row = lc_db_session_new("key", "uuid", "sender", "ch", "rm", "prev", 42);
    g_assert_nonnull(row);
    g_assert_cmpstr(row->session_key, ==, "key");
    g_assert_cmpstr(row->ai_session_id, ==, "uuid");
    g_assert_cmpint(row->created_at, ==, 42);
    lc_db_session_free(row);
}

static void
test_db_message_new_free(void)
{
    LcDbMessage *row;

    row = lc_db_message_new("id", "key", "uuid", "ch", "rm",
                            "sender", "preview", 123);
    g_assert_nonnull(row);
    g_assert_cmpstr(row->id, ==, "id");
    lc_db_message_free(row);
}

static void
test_db_audit_entry_new_free(void)
{
    LcDbAuditEntry *row;

    row = lc_db_audit_entry_new(1, 999, "action", "ch", "rm",
                                "sender", "key", "detail");
    g_assert_nonnull(row);
    g_assert_cmpint(row->id, ==, 1);
    g_assert_cmpstr(row->action, ==, "action");
    lc_db_audit_entry_free(row);
}

static void
test_free_null_safe(void)
{
    /* All free functions should handle NULL gracefully */
    lc_db_session_free(NULL);
    lc_db_message_free(NULL);
    lc_db_archived_session_free(NULL);
    lc_db_audit_entry_free(NULL);
}

/* ================================================================= */
/* Tests: exec                                                        */
/* ================================================================= */

static void
test_exec_raw_sql(void)
{
    LcDatabase *db;
    GError     *error = NULL;

    db = create_test_db();

    g_assert_true(lc_database_exec(db,
        "CREATE TABLE test_table (id INTEGER PRIMARY KEY, val TEXT)",
        &error));
    g_assert_no_error(error);

    g_assert_true(lc_database_exec(db,
        "INSERT INTO test_table (id, val) VALUES (1, 'hello')",
        &error));
    g_assert_no_error(error);

    g_object_unref(db);
}

static void
test_exec_bad_sql(void)
{
    LcDatabase *db;
    GError     *error = NULL;
    gboolean    ok;

    db = create_test_db();

    ok = lc_database_exec(db, "THIS IS NOT VALID SQL", &error);
    g_assert_false(ok);
    g_assert_nonnull(error);
    g_error_free(error);

    g_object_unref(db);
}

/* ================================================================= */
/* Tests: edge cases                                                  */
/* ================================================================= */

static void
test_load_sessions_empty(void)
{
    LcDatabase *db;
    GPtrArray  *rows;
    GError     *error = NULL;

    db = create_test_db();
    rows = lc_database_load_sessions(db, &error);
    g_assert_no_error(error);
    g_assert_cmpuint(rows->len, ==, 0);
    g_ptr_array_unref(rows);
    g_object_unref(db);
}

static void
test_load_messages_empty(void)
{
    LcDatabase *db;
    GPtrArray  *rows;
    GError     *error = NULL;

    db = create_test_db();
    rows = lc_database_load_messages(db, &error);
    g_assert_no_error(error);
    g_assert_cmpuint(rows->len, ==, 0);
    g_ptr_array_unref(rows);
    g_object_unref(db);
}

static void
test_load_archived_empty(void)
{
    LcDatabase *db;
    GPtrArray  *rows;
    GError     *error = NULL;

    db = create_test_db();
    rows = lc_database_load_archived_sessions(db, &error);
    g_assert_no_error(error);
    g_assert_cmpuint(rows->len, ==, 0);
    g_ptr_array_unref(rows);
    g_object_unref(db);
}

static void
test_query_audit_empty(void)
{
    LcDatabase *db;
    GPtrArray  *rows;
    GError     *error = NULL;

    db = create_test_db();
    rows = lc_database_query_audit(db, NULL, NULL, NULL, 0, 0, &error);
    g_assert_no_error(error);
    g_assert_cmpuint(rows->len, ==, 0);
    g_ptr_array_unref(rows);
    g_object_unref(db);
}

static void
test_save_session_null_fields(void)
{
    LcDatabase *db;
    GPtrArray  *rows;
    GError     *error = NULL;
    LcDbSession *row;

    db = create_test_db();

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
/* main                                                               */
/* ================================================================= */

int
main(int argc, char *argv[])
{
    g_test_init(&argc, &argv, NULL);

    /* lifecycle */
    g_test_add_func("/database/sqlite/open-close",
                    test_sqlite_open_close);
    g_test_add_func("/database/sqlite/double-open-fails",
                    test_sqlite_double_open_fails);
    g_test_add_func("/database/sqlite/implements-interface",
                    test_sqlite_implements_interface);

    /* sessions */
    g_test_add_func("/database/sessions/save-load",
                    test_save_load_sessions);
    g_test_add_func("/database/sessions/upsert",
                    test_save_session_upsert);
    g_test_add_func("/database/sessions/remove-preserves-history",
                    test_remove_session_preserves_history);
    g_test_add_func("/database/sessions/load-empty",
                    test_load_sessions_empty);
    g_test_add_func("/database/sessions/null-fields",
                    test_save_session_null_fields);

    /* archived sessions */
    g_test_add_func("/database/archived/save-load-remove",
                    test_archived_sessions);
    g_test_add_func("/database/archived/load-empty",
                    test_load_archived_empty);

    /* messages */
    g_test_add_func("/database/messages/save-load",
                    test_save_load_messages);
    g_test_add_func("/database/messages/remove",
                    test_remove_message);
    g_test_add_func("/database/messages/load-empty",
                    test_load_messages_empty);

    /* next_seq */
    g_test_add_func("/database/next-seq",
                    test_next_seq);

    /* audit */
    g_test_add_func("/database/audit/add-and-query",
                    test_audit_add_and_query);
    g_test_add_func("/database/audit/nullable-fields",
                    test_audit_nullable_fields);
    g_test_add_func("/database/audit/query-empty",
                    test_query_audit_empty);

    /* row types */
    g_test_add_func("/database/row-types/session",
                    test_db_session_new_free);
    g_test_add_func("/database/row-types/message",
                    test_db_message_new_free);
    g_test_add_func("/database/row-types/audit-entry",
                    test_db_audit_entry_new_free);
    g_test_add_func("/database/row-types/free-null",
                    test_free_null_safe);

    /* exec */
    g_test_add_func("/database/exec/raw-sql",
                    test_exec_raw_sql);
    g_test_add_func("/database/exec/bad-sql",
                    test_exec_bad_sql);

    return g_test_run();
}
