/* SPDX-License-Identifier: AGPL-3.0-or-later
 * Copyright (C) 2026
 *
 * test-audit-log.c - Unit tests for LcAuditLog
 */

#include "libreclaw.h"
#include "audit/lc-audit-log-private.h"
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

    return LC_DATABASE(sqlite);
}

/* ================================================================= */
/* Tests: basic record and query                                      */
/* ================================================================= */

static void
test_audit_record_and_query(void)
{
    g_autoptr(GObject)   db_obj  = NULL;
    g_autoptr(LcAuditLog) audit  = NULL;
    g_autofree gchar     *output = NULL;
    LcDatabase           *db;

    db = create_test_db();
    db_obj = G_OBJECT(db);

    audit = lc_audit_log_new(db);
    g_assert_nonnull(audit);

    /* Record some events */
    lc_audit_log_record(audit, "message_received",
                         "matrix", "!room:test.com",
                         "@alice:test.com", "session-1",
                         "Hello world");
    lc_audit_log_record(audit, "ai_response_sent",
                         "matrix", "!room:test.com",
                         NULL, "session-1",
                         "Response delivered");
    lc_audit_log_record(audit, "command_executed",
                         "matrix", "!room:test.com",
                         "@alice:test.com", NULL,
                         "!help");

    /* Query all */
    output = lc_audit_log_query_formatted(audit, NULL, NULL, NULL, 0, 0,
                                           FALSE, FALSE);
    g_assert_nonnull(output);
    g_assert_true(strstr(output, "3 entries") != NULL);
    g_assert_true(strstr(output, "message_received") != NULL);
    g_assert_true(strstr(output, "ai_response_sent") != NULL);
    g_assert_true(strstr(output, "command_executed") != NULL);

    lc_database_close(db);
}

/* ================================================================= */
/* Tests: filter by action                                            */
/* ================================================================= */

static void
test_audit_filter_by_action(void)
{
    g_autoptr(GObject)   db_obj  = NULL;
    g_autoptr(LcAuditLog) audit  = NULL;
    g_autofree gchar     *output = NULL;
    LcDatabase           *db;

    db = create_test_db();
    db_obj = G_OBJECT(db);

    audit = lc_audit_log_new(db);

    lc_audit_log_record(audit, "message_received",
                         "matrix", NULL, "@bob:test.com", NULL, NULL);
    lc_audit_log_record(audit, "command_executed",
                         "matrix", NULL, "@bob:test.com", NULL, "!help");
    lc_audit_log_record(audit, "message_received",
                         "local", NULL, "local-user", NULL, NULL);

    /* Filter to only message_received */
    output = lc_audit_log_query_formatted(
        audit, "message_received", NULL, NULL, 0, 0,
        FALSE, FALSE);
    g_assert_nonnull(output);
    g_assert_true(strstr(output, "2 entries") != NULL);
    g_assert_true(strstr(output, "command_executed") == NULL);

    lc_database_close(db);
}

/* ================================================================= */
/* Tests: filter by sender                                            */
/* ================================================================= */

static void
test_audit_filter_by_sender(void)
{
    g_autoptr(GObject)   db_obj  = NULL;
    g_autoptr(LcAuditLog) audit  = NULL;
    g_autofree gchar     *output = NULL;
    LcDatabase           *db;

    db = create_test_db();
    db_obj = G_OBJECT(db);

    audit = lc_audit_log_new(db);

    lc_audit_log_record(audit, "message_received",
                         "matrix", NULL, "@alice:test.com", NULL, NULL);
    lc_audit_log_record(audit, "message_received",
                         "matrix", NULL, "@bob:test.com", NULL, NULL);
    lc_audit_log_record(audit, "message_received",
                         "matrix", NULL, "@alice:test.com", NULL, NULL);

    /* Filter to only alice */
    output = lc_audit_log_query_formatted(
        audit, NULL, NULL, "@alice:test.com", 0, 0,
        FALSE, FALSE);
    g_assert_nonnull(output);
    g_assert_true(strstr(output, "2 entries") != NULL);

    lc_database_close(db);
}

/* ================================================================= */
/* Tests: empty audit log                                             */
/* ================================================================= */

static void
test_audit_empty(void)
{
    g_autoptr(GObject)   db_obj  = NULL;
    g_autoptr(LcAuditLog) audit  = NULL;
    g_autofree gchar     *output = NULL;
    LcDatabase           *db;

    db = create_test_db();
    db_obj = G_OBJECT(db);

    audit = lc_audit_log_new(db);

    output = lc_audit_log_query_formatted(audit, NULL, NULL, NULL, 0, 0,
                                           FALSE, FALSE);
    g_assert_nonnull(output);
    g_assert_true(strstr(output, "no entries") != NULL);

    lc_database_close(db);
}

/* ================================================================= */
/* Tests: limit                                                       */
/* ================================================================= */

static void
test_audit_limit(void)
{
    g_autoptr(GObject)   db_obj  = NULL;
    g_autoptr(LcAuditLog) audit  = NULL;
    g_autofree gchar     *output = NULL;
    LcDatabase           *db;
    gint                  i;

    db = create_test_db();
    db_obj = G_OBJECT(db);

    audit = lc_audit_log_new(db);

    /* Insert 10 entries */
    for (i = 0; i < 10; i++) {
        g_autofree gchar *detail = g_strdup_printf("msg-%d", i);
        lc_audit_log_record(audit, "message_received",
                             "matrix", NULL, "@user:test.com",
                             NULL, detail);
    }

    /* Query with limit 3 */
    output = lc_audit_log_query_formatted(audit, NULL, NULL, NULL, 0, 3,
                                           FALSE, FALSE);
    g_assert_nonnull(output);
    g_assert_true(strstr(output, "3 entries") != NULL);

    lc_database_close(db);
}

/* ================================================================= */
/* Tests: get_database accessor                                       */
/* ================================================================= */

static void
test_audit_get_database(void)
{
    g_autoptr(GObject)   db_obj = NULL;
    g_autoptr(LcAuditLog) audit = NULL;
    LcDatabase           *db;
    LcDatabase           *got;

    db = create_test_db();
    db_obj = G_OBJECT(db);

    audit = lc_audit_log_new(db);
    got = lc_audit_log_get_database(audit);
    g_assert_true(got == db);

    lc_database_close(db);
}

/* ================================================================= */
/* Tests: the insert is off the caller's thread (VENTURE #397)        */
/* ================================================================= */

typedef struct {
    guint  ticks;
    gint64 last;
    gint64 max_gap;
} Ticker;

static gboolean
on_tick(gpointer data)
{
    Ticker *ticker = data;
    gint64  now = g_get_monotonic_time();

    if (ticker->last != 0 && now - ticker->last > ticker->max_gap)
        ticker->max_gap = now - ticker->last;
    ticker->last = now;
    ticker->ticks++;
    return G_SOURCE_CONTINUE;
}

/* Every row, with @n_rows of them, ids ascending match "event-%02u". */
static void
assert_rows_in_order(LcDatabase *db, guint n_rows)
{
    g_autoptr(GPtrArray) rows = NULL;
    g_autoptr(GError) error = NULL;
    gint64 *ids;
    guint i;

    rows = lc_database_query_audit(db, NULL, NULL, NULL, 0, 1000, &error);
    g_assert_no_error(error);
    g_assert_nonnull(rows);
    g_assert_cmpuint(rows->len, ==, n_rows);

    /* Index by detail; then the ids must rise with the index. */
    ids = g_new0(gint64, n_rows);
    for (i = 0; i < rows->len; i++) {
        LcDbAuditEntry *row = g_ptr_array_index(rows, i);
        guint64 index = 0;

        g_assert_true(g_str_has_prefix(row->detail, "event-"));
        g_assert_true(g_ascii_string_to_unsigned(row->detail + 6, 10, 0,
                                                 n_rows - 1, &index, NULL));
        g_assert_cmpint(ids[index], ==, 0);
        ids[index] = row->id;
    }
    for (i = 1; i < n_rows; i++)
        g_assert_cmpint(ids[i], >, ids[i - 1]);
    g_free(ids);
}

/*
 * Every insert takes 20 ms.  Recording a burst of 30 used to hold the
 * caller -- the main loop, for nearly every caller -- for 600 ms; now
 * it returns at once, a 10 ms timer keeps firing while the writer works
 * through the queue, and every entry lands in the order recorded.
 */
static void
test_audit_burst_keeps_loop_running(void)
{
    g_autoptr(GObject)    db_obj = NULL;
    g_autoptr(LcAuditLog) audit  = NULL;
    LcDatabase           *db;
    Ticker                ticker = { 0 };
    gint64                started;
    gint64                deadline;
    guint                 tick_id;
    guint                 i;

    db = create_test_db();
    db_obj = G_OBJECT(db);
    audit = lc_audit_log_new(db);

    lc_audit_log_test_set_insert_delay_ms(20);
    tick_id = g_timeout_add(10, on_tick, &ticker);

    started = g_get_monotonic_time();
    for (i = 0; i < 30; i++) {
        g_autofree gchar *detail = g_strdup_printf("event-%02u", i);

        lc_audit_log_record(audit, "message_received", "matrix", NULL,
                            "@user:test.com", NULL, detail);
    }
    /* Thirty synchronous inserts would be 600 ms at the least. */
    g_assert_cmpint(g_get_monotonic_time() - started, <, 200 * 1000);

    /* Turn the loop until the writer has finished; it never blocks. */
    deadline = g_get_monotonic_time() + 10 * G_USEC_PER_SEC;
    while (!lc_audit_log_flush(audit, 0) &&
           g_get_monotonic_time() < deadline)
        g_main_context_iteration(NULL, TRUE);
    g_assert_true(lc_audit_log_flush(audit, 0));

    g_assert_cmpint(g_get_monotonic_time() - started, >=, 600 * 1000);
    g_assert_cmpuint(ticker.ticks, >=, 20);
    g_assert_cmpint(ticker.max_gap, <, 200 * 1000);

    g_source_remove(tick_id);
    lc_audit_log_test_set_insert_delay_ms(0);

    assert_rows_in_order(db, 30);
    lc_database_close(db);
}

/*
 * Disposing the log with entries still queued writes them before it
 * returns, so the last events before a shutdown are not lost.
 */
static void
test_audit_dispose_flushes(void)
{
    g_autoptr(GObject) db_obj = NULL;
    LcAuditLog        *audit;
    LcDatabase        *db;
    guint              i;

    db = create_test_db();
    db_obj = G_OBJECT(db);
    audit = lc_audit_log_new(db);

    lc_audit_log_test_set_insert_delay_ms(20);
    for (i = 0; i < 10; i++) {
        g_autofree gchar *detail = g_strdup_printf("event-%02u", i);

        lc_audit_log_record(audit, "command_executed", NULL, NULL, NULL,
                            NULL, detail);
    }
    /* Nowhere near written yet: 200 ms of inserts are queued. */
    g_assert_false(lc_audit_log_flush(audit, 0));

    g_object_unref(audit);
    lc_audit_log_test_set_insert_delay_ms(0);

    assert_rows_in_order(db, 10);
    lc_database_close(db);
}

/* A log nothing was recorded into starts no thread and flushes at once. */
static void
test_audit_flush_idle(void)
{
    g_autoptr(GObject)    db_obj = NULL;
    g_autoptr(LcAuditLog) audit  = NULL;
    LcDatabase           *db;

    db = create_test_db();
    db_obj = G_OBJECT(db);
    audit = lc_audit_log_new(db);

    g_assert_true(lc_audit_log_flush(audit, 0));
    g_clear_object(&audit);
    lc_database_close(db);
}

/* ================================================================= */
/* main                                                               */
/* ================================================================= */

int
main(int argc, char *argv[])
{
    g_test_init(&argc, &argv, NULL);

    g_test_add_func("/audit-log/record-and-query",
                    test_audit_record_and_query);
    g_test_add_func("/audit-log/filter-by-action",
                    test_audit_filter_by_action);
    g_test_add_func("/audit-log/filter-by-sender",
                    test_audit_filter_by_sender);
    g_test_add_func("/audit-log/empty",
                    test_audit_empty);
    g_test_add_func("/audit-log/limit",
                    test_audit_limit);
    g_test_add_func("/audit-log/get-database",
                    test_audit_get_database);
    g_test_add_func("/audit-log/burst-keeps-loop-running",
                    test_audit_burst_keeps_loop_running);
    g_test_add_func("/audit-log/dispose-flushes",
                    test_audit_dispose_flushes);
    g_test_add_func("/audit-log/flush-idle",
                    test_audit_flush_idle);

    return g_test_run();
}
