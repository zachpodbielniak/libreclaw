/* SPDX-License-Identifier: AGPL-3.0-or-later
 * Copyright (C) 2026
 *
 * test-database.c - Unit tests for LcDatabase interface and
 *                    LcSqliteDatabase backend
 */

#include "libreclaw.h"
#include <glib/gstdio.h>
#include <sqlite3.h>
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
test_drop_session_generation(void)
{
    LcDatabase *db = create_test_db();

    check_drop_session_generation(db);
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


/* ================================================================= */
/* Tests: skill runs (Since 0.24.0)                                   */
/* ================================================================= */

static void
test_skill_runs_add_and_query(void)
{
    LcDatabase          *db = create_test_db();
    g_autoptr(GObject)   obj = G_OBJECT(db);
    GError              *error = NULL;
    g_autoptr(GPtrArray) rows = NULL;
    LcDbSkillRun        *r;

    g_assert_true(lc_database_add_skill_run(db,
        "summarize", "matrix:!r", "matrix", "!r", "@zach:x",
        "summarise", "injected", "1 skill matched", 1700000000, &error));
    g_assert_no_error(error);

    rows = lc_database_query_skill_runs(db, NULL, NULL, 0, 0, &error);
    g_assert_no_error(error);
    g_assert_nonnull(rows);
    g_assert_cmpuint(rows->len, ==, 1);

    r = (LcDbSkillRun *)g_ptr_array_index(rows, 0);
    g_assert_cmpstr(r->skill_name, ==, "summarize");
    g_assert_cmpstr(r->session_key, ==, "matrix:!r");
    g_assert_cmpstr(r->channel, ==, "matrix");
    g_assert_cmpstr(r->room, ==, "!r");
    g_assert_cmpstr(r->sender, ==, "@zach:x");
    g_assert_cmpstr(r->trigger_matched, ==, "summarise");
    g_assert_cmpstr(r->outcome, ==, "injected");
    g_assert_cmpstr(r->detail, ==, "1 skill matched");
    /* Caller-supplied timestamp must be preserved verbatim. */
    g_assert_cmpint(r->recorded_at, ==, 1700000000);
    g_assert_cmpint(r->id, >, 0);
}

/* Every optional column must round-trip as SQL NULL, not "". */
static void
test_skill_runs_nullable_fields(void)
{
    LcDatabase          *db = create_test_db();
    g_autoptr(GObject)   obj = G_OBJECT(db);
    GError              *error = NULL;
    g_autoptr(GPtrArray) rows = NULL;
    LcDbSkillRun        *r;

    g_assert_true(lc_database_add_skill_run(db,
        "bare", NULL, NULL, NULL, NULL, NULL, NULL, NULL,
        1700000000, &error));
    g_assert_no_error(error);

    rows = lc_database_query_skill_runs(db, NULL, NULL, 0, 0, &error);
    g_assert_no_error(error);
    g_assert_cmpuint(rows->len, ==, 1);

    r = (LcDbSkillRun *)g_ptr_array_index(rows, 0);
    g_assert_cmpstr(r->skill_name, ==, "bare");
    g_assert_null(r->session_key);
    g_assert_null(r->channel);
    g_assert_null(r->room);
    g_assert_null(r->sender);
    g_assert_null(r->trigger_matched);
    g_assert_null(r->outcome);
    g_assert_null(r->detail);
}

/* recorded_at <= 0 means "stamp it now". */
static void
test_skill_runs_default_timestamp(void)
{
    LcDatabase          *db = create_test_db();
    g_autoptr(GObject)   obj = G_OBJECT(db);
    GError              *error = NULL;
    g_autoptr(GPtrArray) rows = NULL;
    LcDbSkillRun        *r;
    gint64               before;

    before = g_get_real_time() / G_USEC_PER_SEC;

    g_assert_true(lc_database_add_skill_run(db, "auto", NULL, NULL, NULL,
                                            NULL, NULL, NULL, NULL,
                                            0, &error));
    g_assert_no_error(error);

    rows = lc_database_query_skill_runs(db, NULL, NULL, 0, 0, &error);
    r = (LcDbSkillRun *)g_ptr_array_index(rows, 0);
    g_assert_cmpint(r->recorded_at, >=, before);
}

static void
test_skill_runs_filters(void)
{
    LcDatabase          *db = create_test_db();
    g_autoptr(GObject)   obj = G_OBJECT(db);
    GError              *error = NULL;
    g_autoptr(GPtrArray) by_name = NULL;
    g_autoptr(GPtrArray) by_outcome = NULL;
    g_autoptr(GPtrArray) by_since = NULL;
    g_autoptr(GPtrArray) limited = NULL;
    g_autoptr(GPtrArray) combined = NULL;

    lc_database_add_skill_run(db, "alpha", NULL, NULL, NULL, NULL, NULL,
                              "injected", NULL, 1000, &error);
    lc_database_add_skill_run(db, "beta", NULL, NULL, NULL, NULL, NULL,
                              "failed", NULL, 2000, &error);
    lc_database_add_skill_run(db, "alpha", NULL, NULL, NULL, NULL, NULL,
                              "failed", NULL, 3000, &error);
    g_assert_no_error(error);

    by_name = lc_database_query_skill_runs(db, "alpha", NULL, 0, 0, &error);
    g_assert_cmpuint(by_name->len, ==, 2);

    by_outcome = lc_database_query_skill_runs(db, NULL, "failed", 0, 0,
                                              &error);
    g_assert_cmpuint(by_outcome->len, ==, 2);

    /* since is inclusive */
    by_since = lc_database_query_skill_runs(db, NULL, NULL, 2000, 0, &error);
    g_assert_cmpuint(by_since->len, ==, 2);

    limited = lc_database_query_skill_runs(db, NULL, NULL, 0, 1, &error);
    g_assert_cmpuint(limited->len, ==, 1);

    /* Every filter at once — exercises the bind-index arithmetic, which
     * is where the audit query's since-binding wart lives. */
    combined = lc_database_query_skill_runs(db, "alpha", "failed", 3000, 5,
                                            &error);
    g_assert_no_error(error);
    g_assert_cmpuint(combined->len, ==, 1);
    g_assert_cmpstr(((LcDbSkillRun *)g_ptr_array_index(combined, 0))->skill_name,
                    ==, "alpha");
}

/* Newest first. */
static void
test_skill_runs_ordering(void)
{
    LcDatabase          *db = create_test_db();
    g_autoptr(GObject)   obj = G_OBJECT(db);
    GError              *error = NULL;
    g_autoptr(GPtrArray) rows = NULL;

    lc_database_add_skill_run(db, "old", NULL, NULL, NULL, NULL, NULL,
                              NULL, NULL, 1000, &error);
    lc_database_add_skill_run(db, "new", NULL, NULL, NULL, NULL, NULL,
                              NULL, NULL, 9000, &error);

    rows = lc_database_query_skill_runs(db, NULL, NULL, 0, 0, &error);
    g_assert_cmpuint(rows->len, ==, 2);
    g_assert_cmpstr(((LcDbSkillRun *)g_ptr_array_index(rows, 0))->skill_name,
                    ==, "new");
}

static void
test_skill_runs_query_empty(void)
{
    LcDatabase          *db = create_test_db();
    g_autoptr(GObject)   obj = G_OBJECT(db);
    GError              *error = NULL;
    g_autoptr(GPtrArray) rows = NULL;

    rows = lc_database_query_skill_runs(db, NULL, NULL, 0, 0, &error);
    g_assert_no_error(error);
    g_assert_nonnull(rows);
    g_assert_cmpuint(rows->len, ==, 0);
}

/* Skill content is user-controlled; quotes must not break the insert. */
static void
test_skill_runs_sql_metachars(void)
{
    LcDatabase          *db = create_test_db();
    g_autoptr(GObject)   obj = G_OBJECT(db);
    GError              *error = NULL;
    g_autoptr(GPtrArray) rows = NULL;
    const gchar         *nasty = "'; DROP TABLE skill_runs; --";

    g_assert_true(lc_database_add_skill_run(db, nasty, NULL, NULL, NULL,
                                            NULL, NULL, NULL, nasty,
                                            1000, &error));
    g_assert_no_error(error);

    rows = lc_database_query_skill_runs(db, nasty, NULL, 0, 0, &error);
    g_assert_no_error(error);
    g_assert_cmpuint(rows->len, ==, 1);
    g_assert_cmpstr(((LcDbSkillRun *)g_ptr_array_index(rows, 0))->detail,
                    ==, nasty);
}

/* ================================================================= */
/* Tests: token usage (Since 0.24.0)                                  */
/* ================================================================= */

static void
test_token_usage_add_and_query(void)
{
    LcDatabase          *db = create_test_db();
    g_autoptr(GObject)   obj = G_OBJECT(db);
    GError              *error = NULL;
    g_autoptr(GPtrArray) rows = NULL;
    LcDbTokenUsage      *r;

    g_assert_true(lc_database_add_token_usage(db,
        "matrix:!r", "matrix", "!r", "opus", "claude-opus-5",
        1000, 2000, 55000, 1700000000, &error));
    g_assert_no_error(error);

    rows = lc_database_query_token_usage(db, NULL, NULL, 0, 0, &error);
    g_assert_no_error(error);
    g_assert_cmpuint(rows->len, ==, 1);

    r = (LcDbTokenUsage *)g_ptr_array_index(rows, 0);
    g_assert_cmpstr(r->session_key, ==, "matrix:!r");
    g_assert_cmpstr(r->channel, ==, "matrix");
    g_assert_cmpstr(r->room, ==, "!r");
    g_assert_cmpstr(r->provider, ==, "opus");
    g_assert_cmpstr(r->model, ==, "claude-opus-5");
    g_assert_cmpint(r->input_tokens, ==, 1000);
    g_assert_cmpint(r->output_tokens, ==, 2000);
    g_assert_cmpint(r->cost_usd_micros, ==, 55000);
    g_assert_cmpint(r->recorded_at, ==, 1700000000);
}

static void
test_token_usage_nullable_fields(void)
{
    LcDatabase          *db = create_test_db();
    g_autoptr(GObject)   obj = G_OBJECT(db);
    GError              *error = NULL;
    g_autoptr(GPtrArray) rows = NULL;
    LcDbTokenUsage      *r;

    g_assert_true(lc_database_add_token_usage(db, NULL, NULL, NULL, NULL,
                                              NULL, 0, 0, 0,
                                              1700000000, &error));
    g_assert_no_error(error);

    rows = lc_database_query_token_usage(db, NULL, NULL, 0, 0, &error);
    r = (LcDbTokenUsage *)g_ptr_array_index(rows, 0);

    g_assert_null(r->session_key);
    g_assert_null(r->channel);
    g_assert_null(r->room);
    g_assert_null(r->provider);
    g_assert_null(r->model);
    g_assert_cmpint(r->input_tokens, ==, 0);
    g_assert_cmpint(r->cost_usd_micros, ==, 0);
}

static void
test_token_usage_filters(void)
{
    LcDatabase          *db = create_test_db();
    g_autoptr(GObject)   obj = G_OBJECT(db);
    GError              *error = NULL;
    g_autoptr(GPtrArray) by_model = NULL;
    g_autoptr(GPtrArray) by_channel = NULL;
    g_autoptr(GPtrArray) by_since = NULL;
    g_autoptr(GPtrArray) combined = NULL;

    lc_database_add_token_usage(db, NULL, "matrix", NULL, "opus",
                                "claude-opus-5", 10, 20, 100, 1000, &error);
    lc_database_add_token_usage(db, NULL, "local", NULL, "haiku",
                                "claude-haiku-4-5", 30, 40, 5, 2000, &error);
    lc_database_add_token_usage(db, NULL, "matrix", NULL, "haiku",
                                "claude-haiku-4-5", 50, 60, 7, 3000, &error);
    g_assert_no_error(error);

    by_model = lc_database_query_token_usage(db, "claude-haiku-4-5", NULL,
                                             0, 0, &error);
    g_assert_cmpuint(by_model->len, ==, 2);

    by_channel = lc_database_query_token_usage(db, NULL, "matrix", 0, 0,
                                               &error);
    g_assert_cmpuint(by_channel->len, ==, 2);

    by_since = lc_database_query_token_usage(db, NULL, NULL, 2000, 0, &error);
    g_assert_cmpuint(by_since->len, ==, 2);

    combined = lc_database_query_token_usage(db, "claude-haiku-4-5",
                                             "matrix", 3000, 10, &error);
    g_assert_no_error(error);
    g_assert_cmpuint(combined->len, ==, 1);
}

/*
 * Cost is stored as integer micro-dollars precisely so that summing many
 * rows is exact.  A float column would drift here.
 */
static void
test_token_usage_cost_is_exact(void)
{
    LcDatabase          *db = create_test_db();
    g_autoptr(GObject)   obj = G_OBJECT(db);
    GError              *error = NULL;
    g_autoptr(GPtrArray) rows = NULL;
    gint64               total = 0;
    guint                i;

    /* 1 micro-dollar, 1000 times, must sum to exactly 1000. */
    for (i = 0; i < 1000; i++) {
        lc_database_add_token_usage(db, NULL, NULL, NULL, NULL, "m",
                                    1, 1, 1, 1000 + (gint64)i, &error);
    }
    g_assert_no_error(error);

    rows = lc_database_query_token_usage(db, NULL, NULL, 0, 0, &error);
    g_assert_cmpuint(rows->len, ==, 1000);

    for (i = 0; i < rows->len; i++)
        total += ((LcDbTokenUsage *)g_ptr_array_index(rows, i))->cost_usd_micros;

    g_assert_cmpint(total, ==, 1000);
}

/* Large token counts must not truncate to 32 bits. */
static void
test_token_usage_large_values(void)
{
    LcDatabase          *db = create_test_db();
    g_autoptr(GObject)   obj = G_OBJECT(db);
    GError              *error = NULL;
    g_autoptr(GPtrArray) rows = NULL;
    LcDbTokenUsage      *r;
    const gint64         big = G_GINT64_CONSTANT(5000000000);

    g_assert_true(lc_database_add_token_usage(db, NULL, NULL, NULL, NULL,
                                              "m", big, big, big,
                                              1000, &error));
    g_assert_no_error(error);

    rows = lc_database_query_token_usage(db, NULL, NULL, 0, 0, &error);
    r = (LcDbTokenUsage *)g_ptr_array_index(rows, 0);

    g_assert_cmpint(r->input_tokens, ==, big);
    g_assert_cmpint(r->output_tokens, ==, big);
    g_assert_cmpint(r->cost_usd_micros, ==, big);
}

static void
test_token_usage_query_empty(void)
{
    LcDatabase          *db = create_test_db();
    g_autoptr(GObject)   obj = G_OBJECT(db);
    GError              *error = NULL;
    g_autoptr(GPtrArray) rows = NULL;

    rows = lc_database_query_token_usage(db, NULL, NULL, 0, 0, &error);
    g_assert_no_error(error);
    g_assert_nonnull(rows);
    g_assert_cmpuint(rows->len, ==, 0);
}

/* Totals come from the database, and are what adding up every row gives
 * (VENTURE #1002). */
static void
test_totals(void)
{
    LcDatabase          *db = create_test_db();
    g_autoptr(GObject)   obj = G_OBJECT(db);
    GError              *error = NULL;
    g_autoptr(GPtrArray) none = NULL;
    g_autoptr(GPtrArray) rows = NULL;
    LcDbTokenUsage      *r;
    gint64               messages = -1;
    gint64               audited = -1;
    guint                i;

    none = lc_database_sum_token_usage(db, &error);
    g_assert_no_error(error);
    g_assert_cmpuint(none->len, ==, 0);
    g_assert_true(lc_database_count_rows(db, &messages, &audited, &error));
    g_assert_no_error(error);
    g_assert_cmpint(messages, ==, 0);
    g_assert_cmpint(audited, ==, 0);

    for (i = 0; i < 3; i++) {
        g_autofree gchar *id = g_strdup_printf("m%u", i);

        g_assert_true(lc_database_save_message(db, id, "k", NULL, "matrix",
                                               "!r", "@a", "hi", 1, NULL));
        g_assert_true(lc_database_add_token_usage(db, "k", "matrix", "!r",
            "claude-code", i < 2 ? "opus" : NULL, 10, 20,
            G_GINT64_CONSTANT(5000000000), 100 + i, NULL));
    }
    g_assert_true(lc_database_add_audit_entry(db, "x", NULL, NULL, NULL,
                                              NULL, NULL, NULL));

    g_assert_true(lc_database_count_rows(db, &messages, NULL, NULL));
    g_assert_true(lc_database_count_rows(db, NULL, &audited, NULL));
    g_assert_cmpint(messages, ==, 3);
    g_assert_cmpint(audited, ==, 1);

    rows = lc_database_sum_token_usage(db, &error);
    g_assert_no_error(error);
    g_assert_cmpuint(rows->len, ==, 2);
    r = g_ptr_array_index(rows, 0);
    g_assert_null(r->model);
    g_assert_cmpint(r->id, ==, 1);
    r = g_ptr_array_index(rows, 1);
    g_assert_cmpstr(r->model, ==, "opus");
    g_assert_cmpint(r->id, ==, 2);
    g_assert_cmpint(r->recorded_at, ==, 101);
    g_assert_cmpint(r->input_tokens, ==, 20);
    g_assert_cmpint(r->output_tokens, ==, 40);
    g_assert_cmpint(r->cost_usd_micros, ==, G_GINT64_CONSTANT(10000000000));
    g_assert_null(r->session_key);
}

static void
add_total(LcDatabase  *db,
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

static GArray *
row_costs(LcDatabase *db)
{
    GError               *error = NULL;
    g_autoptr(GPtrArray)  rows = NULL;
    GArray               *costs = g_array_new(FALSE, FALSE, sizeof(gint64));
    guint                 i;

    rows = lc_database_query_token_usage(db, NULL, NULL, 0, 0, &error);
    g_assert_no_error(error);
    for (i = rows->len; i > 0; i--) {
        LcDbTokenUsage *r = g_ptr_array_index(rows, i - 1);

        g_assert_cmpint(r->cost_usd_micros, >=, 0);
        g_array_append_val(costs, r->cost_usd_micros);
    }
    return costs;
}

static void
assert_costs(LcDatabase *db, const gint64 *want, guint n)
{
    g_autoptr(GArray) costs = row_costs(db);
    guint             i;

    g_assert_cmpuint(costs->len, ==, n);
    for (i = 0; i < n; i++)
        g_assert_cmpint(g_array_index(costs, gint64, i), ==, want[i]);
}

static void
test_token_usage_total_two_turns(void)
{
    LcDatabase         *db = create_test_db();
    g_autoptr(GObject)  obj = G_OBJECT(db);
    const gint64        want[] = { 100, 150 };

    add_total(db, "k", "cli-a", 100);
    add_total(db, "k", "cli-a", 250);

    assert_costs(db, want, G_N_ELEMENTS(want));
}

static void
test_token_usage_total_three_turns(void)
{
    LcDatabase         *db = create_test_db();
    g_autoptr(GObject)  obj = G_OBJECT(db);
    const gint64        want[] = { 100, 150, 150 };

    add_total(db, "k", "cli-a", 100);
    add_total(db, "k", "cli-a", 250);
    add_total(db, "k", "cli-a", 400);

    assert_costs(db, want, G_N_ELEMENTS(want));
}

static gchar *
temp_db_path(gchar **dir)
{
    GError *error = NULL;

    *dir = g_dir_make_tmp("lc-token-usage-XXXXXX", &error);
    g_assert_no_error(error);
    return g_build_filename(*dir, "libreclaw.db", NULL);
}

static LcDatabase *
open_file_db(const gchar *path)
{
    LcSqliteDatabase *sqlite = lc_sqlite_database_new();
    GError           *error = NULL;

    g_assert_true(lc_database_open(LC_DATABASE(sqlite), path, &error));
    g_assert_no_error(error);
    return LC_DATABASE(sqlite);
}

static void
remove_temp_db(const gchar *dir, const gchar *path)
{
    g_autofree gchar *wal = g_strconcat(path, "-wal", NULL);
    g_autofree gchar *shm = g_strconcat(path, "-shm", NULL);

    g_remove(wal);
    g_remove(shm);
    g_remove(path);
    g_rmdir(dir);
}

static void
test_token_usage_total_survives_restart(void)
{
    g_autofree gchar *dir = NULL;
    g_autofree gchar *path = temp_db_path(&dir);
    const gint64      want[] = { 100, 150, 150 };
    LcDatabase       *db;

    db = open_file_db(path);
    add_total(db, "k", "cli-a", 100);
    add_total(db, "k", "cli-a", 250);
    g_object_unref(db);

    db = open_file_db(path);
    add_total(db, "k", "cli-a", 400);
    assert_costs(db, want, G_N_ELEMENTS(want));
    g_object_unref(db);

    remove_temp_db(dir, path);
}

static void
test_token_usage_total_counter_restarts(void)
{
    LcDatabase         *db = create_test_db();
    g_autoptr(GObject)  obj = G_OBJECT(db);
    const gint64        want[] = { 100, 150, 30, 20 };

    add_total(db, "k", "cli-a", 100);
    add_total(db, "k", "cli-a", 250);
    add_total(db, "k", "cli-a", 30);
    add_total(db, "k", "cli-a", 50);

    assert_costs(db, want, G_N_ELEMENTS(want));
}

static void
test_token_usage_total_new_cli_session(void)
{
    LcDatabase         *db = create_test_db();
    g_autoptr(GObject)  obj = G_OBJECT(db);
    const gint64        want[] = { 100, 150, 300, 50 };

    add_total(db, "k", "cli-a", 100);
    add_total(db, "k", "cli-a", 250);
    add_total(db, "k", "cli-b", 300);
    add_total(db, "k", "cli-a", 300);

    assert_costs(db, want, G_N_ELEMENTS(want));
}

static void
test_token_usage_total_without_cli_session(void)
{
    LcDatabase         *db = create_test_db();
    g_autoptr(GObject)  obj = G_OBJECT(db);
    const gint64        want[] = { 100, 120 };

    add_total(db, "k", NULL, 100);
    add_total(db, "k", NULL, 120);

    assert_costs(db, want, G_N_ELEMENTS(want));
}

static void
test_token_usage_total_row_keeps_the_total(void)
{
    LcDatabase           *db = create_test_db();
    g_autoptr(GObject)    obj = G_OBJECT(db);
    GError               *error = NULL;
    g_autoptr(GPtrArray)  rows = NULL;
    LcDbTokenUsage       *r;

    add_total(db, "k", "cli-a", 100);
    add_total(db, "k", "cli-a", 250);
    g_assert_true(lc_database_add_token_usage(db, "k", NULL, NULL,
        "grok-build", "grok", 1, 2, 7, 1700000000, &error));
    g_assert_no_error(error);

    rows = lc_database_query_token_usage(db, NULL, NULL, 0, 0, &error);
    g_assert_no_error(error);
    g_assert_cmpuint(rows->len, ==, 3);

    r = g_ptr_array_index(rows, 1);
    g_assert_cmpstr(r->provider_session, ==, "cli-a");
    g_assert_cmpint(r->provider_total_micros, ==, 250);
    g_assert_cmpint(r->cost_usd_micros, ==, 150);

    r = g_ptr_array_index(rows, 0);
    g_assert_null(r->provider_session);
    g_assert_cmpint(r->provider_total_micros, ==, -1);
    g_assert_cmpint(r->cost_usd_micros, ==, 7);
}

static void
exec_sql(sqlite3 *db, const gchar *sql)
{
    gchar *errmsg = NULL;

    if (sqlite3_exec(db, sql, NULL, NULL, &errmsg) != SQLITE_OK)
        g_error("%s: %s", sql, errmsg);
}

static void
test_token_usage_legacy_totals_restated(void)
{
    g_autofree gchar     *dir = NULL;
    g_autofree gchar     *path = temp_db_path(&dir);
    const gint64          want[] = { 1000, 2000, 150, 500, 777, 400, 90, 400 };
    const gint64          totals[] = { 1000, 3000, -1, 500, -1, 900, 90, 1300 };
    sqlite3              *raw = NULL;
    LcDatabase           *db;
    GError               *error = NULL;
    g_autoptr(GPtrArray)  rows = NULL;
    guint                 i;

    g_assert_cmpint(sqlite3_open(path, &raw), ==, SQLITE_OK);
    exec_sql(raw,
        "CREATE TABLE sessions (session_key TEXT PRIMARY KEY,"
        " ai_session_id TEXT, sender TEXT, channel TEXT, room TEXT,"
        " prompt_preview TEXT, created_at INTEGER, active INTEGER DEFAULT 1);"
        "CREATE TABLE token_usage (id INTEGER PRIMARY KEY AUTOINCREMENT,"
        " recorded_at INTEGER NOT NULL, session_key TEXT, channel TEXT,"
        " room TEXT, provider TEXT, model TEXT,"
        " input_tokens INTEGER NOT NULL DEFAULT 0,"
        " output_tokens INTEGER NOT NULL DEFAULT 0,"
        " cost_usd_micros INTEGER NOT NULL DEFAULT 0);"
        "INSERT INTO sessions (session_key, ai_session_id)"
        " VALUES ('k', 'cli-x');"
        "INSERT INTO token_usage (recorded_at, session_key, provider, model,"
        " input_tokens, output_tokens, cost_usd_micros) VALUES"
        " (1, 'k', 'claude-code', 'opus', 1, 1, 1000),"
        " (2, 'k', 'claude-code', 'opus', 1, 1, 3000),"
        " (3, 'k', 'claude-code', 'opus', 10, 4, 150),"
        " (4, 'k', 'claude-code', 'opus', 1, 1, 500),"
        " (5, 'k', 'grok-build', 'grok', 1, 1, 777),"
        " (6, 'k', 'claude-code', 'opus', 1, 1, 900),"
        " (7, 'other', 'claude-code', 'opus', 1, 1, 90);");
    sqlite3_close(raw);

    db = open_file_db(path);
    add_total(db, "k", "cli-x", 1300);
    g_object_unref(db);

    db = open_file_db(path);
    rows = lc_database_query_token_usage(db, NULL, NULL, 0, 0, &error);
    g_assert_no_error(error);
    g_assert_cmpuint(rows->len, ==, G_N_ELEMENTS(want));
    for (i = 0; i < rows->len; i++) {
        LcDbTokenUsage *r = g_ptr_array_index(rows, rows->len - 1 - i);

        g_assert_cmpint(r->cost_usd_micros, ==, want[i]);
        g_assert_cmpint(r->provider_total_micros, ==, totals[i]);
    }
    g_object_unref(db);

    remove_temp_db(dir, path);
}

/* ================================================================= */
/* Tests: new row types                                               */
/* ================================================================= */

static void
test_db_skill_run_new_free(void)
{
    LcDbSkillRun *row;

    row = lc_db_skill_run_new(7, 1700000000, "n", "sk", "ch", "rm", "sn",
                              "tr", "oc", "dt");
    g_assert_nonnull(row);
    g_assert_cmpint(row->id, ==, 7);
    g_assert_cmpint(row->recorded_at, ==, 1700000000);
    g_assert_cmpstr(row->skill_name, ==, "n");
    g_assert_cmpstr(row->detail, ==, "dt");
    lc_db_skill_run_free(row);

    /* NULL strings stay NULL rather than becoming "". */
    row = lc_db_skill_run_new(0, 0, NULL, NULL, NULL, NULL, NULL, NULL,
                              NULL, NULL);
    g_assert_null(row->skill_name);
    lc_db_skill_run_free(row);
}

static void
test_db_token_usage_new_free(void)
{
    LcDbTokenUsage *row;

    row = lc_db_token_usage_new(9, 1700000000, "sk", "ch", "rm", "pv",
                                "md", 11, 22, 33);
    g_assert_nonnull(row);
    g_assert_cmpint(row->id, ==, 9);
    g_assert_cmpstr(row->provider, ==, "pv");
    g_assert_cmpint(row->output_tokens, ==, 22);
    g_assert_cmpint(row->cost_usd_micros, ==, 33);
    g_assert_null(row->provider_session);
    g_assert_cmpint(row->provider_total_micros, ==, -1);
    lc_db_token_usage_free(row);

    row = lc_db_token_usage_new(0, 0, NULL, NULL, NULL, NULL, NULL,
                                0, 0, 0);
    g_assert_null(row->model);
    lc_db_token_usage_free(row);
}

static void
test_new_row_types_free_null(void)
{
    lc_db_skill_run_free(NULL);
    lc_db_token_usage_free(NULL);
}


static gpointer
open_old_file(gpointer data)
{
    g_autoptr(LcSqliteDatabase) db = lc_sqlite_database_new();
    GError *error = NULL;

    lc_database_open(LC_DATABASE(db), data, &error);
    return error;
}

/* Several programs may open a file of an older version at once: whichever
 * adds a column, all of them have it. */
static void
test_columns_added_at_once(void)
{
    static const gchar * const old[] = {
        "ALTER TABLE sessions DROP COLUMN ai_logins",
        "ALTER TABLE sessions DROP COLUMN generation",
        "ALTER TABLE sessions DROP COLUMN last_activity",
        "ALTER TABLE archived_sessions DROP COLUMN ai_logins"
    };
    g_autofree gchar *dir = g_dir_make_tmp("lc-test-db-XXXXXX", NULL);
    g_autofree gchar *path = g_build_filename(dir, "s.db", NULL);
    g_autoptr(GError) error = NULL;
    GThread *threads[8];
    guint round;
    guint i;

    for (round = 0; round < 25; round++) {
        sqlite3 *raw = NULL;

        error = open_old_file(path);
        g_assert_no_error(error);
        g_assert_cmpint(sqlite3_open(path, &raw), ==, SQLITE_OK);
        for (i = 0; i < G_N_ELEMENTS(old); i++)
            g_assert_cmpint(sqlite3_exec(raw, old[i], NULL, NULL, NULL), ==,
                            SQLITE_OK);
        sqlite3_close(raw);

        for (i = 0; i < G_N_ELEMENTS(threads); i++)
            threads[i] = g_thread_new("open", open_old_file, path);
        for (i = 0; i < G_N_ELEMENTS(threads); i++) {
            GError *failed = g_thread_join(threads[i]);

            if (failed != NULL && error == NULL)
                error = failed;
            else
                g_clear_error(&failed);
        }
        g_assert_no_error(error);
    }
    g_unlink(path);
    g_rmdir(dir);
}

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
    g_test_add_func("/database/sessions/drop-generation",
                    test_drop_session_generation);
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

    /* skill runs (0.24.0) */
    g_test_add_func("/database/skill-runs/add-and-query",
                    test_skill_runs_add_and_query);
    g_test_add_func("/database/skill-runs/nullable-fields",
                    test_skill_runs_nullable_fields);
    g_test_add_func("/database/skill-runs/default-timestamp",
                    test_skill_runs_default_timestamp);
    g_test_add_func("/database/skill-runs/filters",
                    test_skill_runs_filters);
    g_test_add_func("/database/skill-runs/ordering",
                    test_skill_runs_ordering);
    g_test_add_func("/database/skill-runs/query-empty",
                    test_skill_runs_query_empty);
    g_test_add_func("/database/skill-runs/sql-metachars",
                    test_skill_runs_sql_metachars);

    /* token usage (0.24.0) */
    g_test_add_func("/database/token-usage/add-and-query",
                    test_token_usage_add_and_query);
    g_test_add_func("/database/token-usage/nullable-fields",
                    test_token_usage_nullable_fields);
    g_test_add_func("/database/token-usage/filters",
                    test_token_usage_filters);
    g_test_add_func("/database/token-usage/cost-is-exact",
                    test_token_usage_cost_is_exact);
    g_test_add_func("/database/token-usage/large-values",
                    test_token_usage_large_values);
    g_test_add_func("/database/token-usage/query-empty",
                    test_token_usage_query_empty);
    g_test_add_func("/database/token-usage/total-two-turns",
                    test_token_usage_total_two_turns);
    g_test_add_func("/database/token-usage/total-three-turns",
                    test_token_usage_total_three_turns);
    g_test_add_func("/database/token-usage/total-survives-restart",
                    test_token_usage_total_survives_restart);
    g_test_add_func("/database/token-usage/total-counter-restarts",
                    test_token_usage_total_counter_restarts);
    g_test_add_func("/database/token-usage/total-new-cli-session",
                    test_token_usage_total_new_cli_session);
    g_test_add_func("/database/token-usage/total-without-cli-session",
                    test_token_usage_total_without_cli_session);
    g_test_add_func("/database/token-usage/total-row-keeps-the-total",
                    test_token_usage_total_row_keeps_the_total);
    g_test_add_func("/database/token-usage/legacy-totals-restated",
                    test_token_usage_legacy_totals_restated);

    g_test_add_func("/database/totals", test_totals);

    /* new row types */
    g_test_add_func("/database/row-types/skill-run",
                    test_db_skill_run_new_free);
    g_test_add_func("/database/row-types/token-usage",
                    test_db_token_usage_new_free);
    g_test_add_func("/database/row-types/new-free-null",
                    test_new_row_types_free_null);

    g_test_add_func("/database/columns-added-at-once",
                    test_columns_added_at_once);

    /* exec */
    g_test_add_func("/database/exec/raw-sql",
                    test_exec_raw_sql);
    g_test_add_func("/database/exec/bad-sql",
                    test_exec_bad_sql);

    return g_test_run();
}
