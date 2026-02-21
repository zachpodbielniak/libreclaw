/* SPDX-License-Identifier: AGPL-3.0-or-later
 * Copyright (C) 2026
 *
 * test-dashboard.c - Unit tests for LcDashboard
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
/* Tests: basic lifecycle                                             */
/* ================================================================= */

static void
test_dashboard_new(void)
{
    LcDashboard *dash;

    dash = lc_dashboard_new(NULL, NULL, NULL, NULL, NULL);
    g_assert_nonnull(dash);
    g_assert_false(lc_dashboard_is_running(dash));

    g_object_unref(dash);
}

static void
test_dashboard_start_stop(void)
{
    g_autoptr(GObject) db_obj = NULL;
    LcDatabase   *db;
    LcDashboard  *dash;
    GError       *error = NULL;
    gboolean      ok;

    db = create_test_db();
    db_obj = G_OBJECT(db);

    dash = lc_dashboard_new(db, NULL, NULL, NULL, NULL);
    g_assert_nonnull(dash);

    ok = lc_dashboard_start(dash, "127.0.0.1", 0, &error);
    g_assert_no_error(error);
    g_assert_true(ok);
    g_assert_true(lc_dashboard_is_running(dash));

    lc_dashboard_stop(dash);
    g_assert_false(lc_dashboard_is_running(dash));

    g_object_unref(dash);
}

static void
test_dashboard_with_database(void)
{
    g_autoptr(GObject)  db_obj = NULL;
    LcDatabase         *db;
    LcAuditLog         *audit;
    LcDashboard        *dash;
    GError             *error = NULL;

    db = create_test_db();
    db_obj = G_OBJECT(db);

    audit = lc_audit_log_new(db);

    /* Record something for the dashboard to pick up */
    lc_audit_log_record(audit, "message_received",
                         "matrix", "!room:test.com",
                         "@alice:test.com", NULL, "test");

    dash = lc_dashboard_new(db, NULL, audit, NULL, NULL);
    g_assert_nonnull(dash);

    lc_dashboard_start(dash, "127.0.0.1", 0, &error);
    g_assert_no_error(error);
    g_assert_true(lc_dashboard_is_running(dash));

    /* Starting again should fail */
    {
        GError *err2 = NULL;

        g_assert_false(lc_dashboard_start(dash, "127.0.0.1", 0, &err2));
        g_assert_nonnull(err2);
        g_error_free(err2);
    }

    lc_dashboard_stop(dash);
    g_assert_false(lc_dashboard_is_running(dash));

    g_object_unref(dash);
    g_object_unref(audit);
}

static void
test_dashboard_config_defaults(void)
{
    LcConfig *config;

    config = lc_config_new();

    /* Without loading a config file, should return defaults */
    g_assert_false(lc_config_get_dashboard_enabled(config));
    g_assert_cmpuint(lc_config_get_dashboard_port(config), ==, 8484);
    g_assert_cmpstr(lc_config_get_dashboard_bind_address(config), ==,
                    "127.0.0.1");

    g_object_unref(config);
}

/* ================================================================= */
/* Main                                                               */
/* ================================================================= */

int
main(int argc, char *argv[])
{
    g_test_init(&argc, &argv, NULL);

    g_test_add_func("/dashboard/new",
                    test_dashboard_new);
    g_test_add_func("/dashboard/start-stop",
                    test_dashboard_start_stop);
    g_test_add_func("/dashboard/with-database",
                    test_dashboard_with_database);
    g_test_add_func("/dashboard/config-defaults",
                    test_dashboard_config_defaults);

    return g_test_run();
}
