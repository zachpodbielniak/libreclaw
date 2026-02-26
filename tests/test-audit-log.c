/* SPDX-License-Identifier: AGPL-3.0-or-later
 * Copyright (C) 2026
 *
 * test-audit-log.c - Unit tests for LcAuditLog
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

    return g_test_run();
}
