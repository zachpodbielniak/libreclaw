/*
 * test-mg-sqlcipher.c - SQLCipher is the SQLite of the libreclaw
 *                       executable built with MATRIX_GLIB=1 (VENTURE #472)
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * Linked from the same make variables as the executable (MG_EXE_LIBS),
 * so it checks that link line and not another one
 * (docs/design/sqlcipher-sqlite.org, "Guard it twice").  If plain SQLite
 * ever wins the process -- a -lsqlite3 slipping in ahead of SQLCipher --
 * every case here fails: there is then no cipher_version, no codec, and
 * matrix-glib's keyed store is refused.
 *
 * Every database is opened on a worker thread, as the store's own work
 * is: the test thread's main context does no I/O.
 *
 *   /mg-sqlcipher/sessions-database-runs-on-sqlcipher
 *   /mg-sqlcipher/symbols-come-from-sqlcipher
 *   /mg-sqlcipher/matrix-store-is-encrypted
 */

#define _GNU_SOURCE

#include "libreclaw.h"
#include <matrix-glib.h>

#include <dlfcn.h>
#include <sqlite3.h>
#include <string.h>

static gchar *test_dir = NULL;

/* What the worker found. */
typedef struct {
    gchar    *cipher_version;
    gboolean  has_codec;
    gboolean  lc_opened;
    gchar    *lc_error;
} SessionsProbe;

/*
 * sessions_worker:
 *
 * Opens a sessions database the way libreclaw does (LcSqliteDatabase,
 * unkeyed) and then asks the same file which SQLite answers.
 */
static gpointer
sessions_worker(gpointer data)
{
    SessionsProbe *probe = data;
    g_autoptr(LcDatabase) db = NULL;
    g_autoptr(GError) error = NULL;
    g_autofree gchar *path = g_build_filename(test_dir, "sessions.db", NULL);
    sqlite3 *handle = NULL;
    sqlite3_stmt *stmt = NULL;

    db = LC_DATABASE(lc_sqlite_database_new());
    probe->lc_opened = lc_database_open(db, path, &error);
    if (!probe->lc_opened)
        probe->lc_error = g_strdup(error->message);
    lc_database_close(db);

    probe->has_codec = sqlite3_compileoption_used("HAS_CODEC") != 0;

    if (sqlite3_open_v2(path, &handle, SQLITE_OPEN_READWRITE, NULL) ==
        SQLITE_OK &&
        sqlite3_prepare_v2(handle, "PRAGMA cipher_version", -1, &stmt,
                           NULL) == SQLITE_OK &&
        sqlite3_step(stmt) == SQLITE_ROW)
        probe->cipher_version = g_strdup(
            (const gchar *)sqlite3_column_text(stmt, 0));

    sqlite3_finalize(stmt);
    sqlite3_close(handle);
    return NULL;
}

/* libreclaw's own database works, unkeyed, on SQLCipher. */
static void
test_sessions_database_runs_on_sqlcipher(void)
{
    SessionsProbe probe = { NULL, FALSE, FALSE, NULL };
    GThread *worker;

    worker = g_thread_new("sqlcipher-probe", sessions_worker, &probe);
    g_thread_join(worker);

    g_assert_cmpstr(probe.lc_error, ==, NULL);
    g_assert_true(probe.lc_opened);
    g_assert_true(probe.has_codec);
    g_assert_nonnull(probe.cipher_version);
    g_assert_cmpuint(strlen(probe.cipher_version), >, 0);
    g_test_message("cipher_version: %s", probe.cipher_version);
    g_free(probe.cipher_version);
}

/* Shared object a function was bound to in this process. */
static const gchar *
bound_in(gconstpointer function)
{
    Dl_info info;

    if (dladdr((gpointer)function, &info) == 0 || info.dli_fname == NULL)
        return "";
    return info.dli_fname;
}

/*
 * No mixed binding: sqlite3_open_v2 and sqlite3_key must come from the
 * same library, and it must be SQLCipher.
 */
static void
test_symbols_come_from_sqlcipher(void)
{
    gpointer open_v2 = dlsym(RTLD_DEFAULT, "sqlite3_open_v2");
    gpointer key = dlsym(RTLD_DEFAULT, "sqlite3_key");

    g_assert_nonnull(open_v2);
    g_assert_nonnull(key);
    g_assert_nonnull(strstr(bound_in(open_v2), "sqlcipher"));
    g_assert_cmpstr(bound_in(open_v2), ==, bound_in(key));
}

typedef struct {
    gboolean opened;
    gchar   *error;
    gchar    header[16];
} StoreProbe;

/* Opens a matrix-glib store with a test key, then reads its first bytes. */
static gpointer
store_worker(gpointer data)
{
    StoreProbe *probe = data;
    g_autoptr(MatrixStoreSql) store = NULL;
    g_autoptr(GError) error = NULL;
    g_autoptr(GBytes) key = NULL;
    g_autofree gchar *path = g_build_filename(test_dir, "store.db", NULL);
    g_autofree gchar *contents = NULL;
    guint8 raw[MATRIX_STORE_KEY_LEN];
    gsize len = 0;

    memset(raw, 0x5a, sizeof raw);
    key = g_bytes_new(raw, sizeof raw);
    store = matrix_store_sql_new(path, key, &error);
    probe->opened = store != NULL;
    if (store == NULL)
        probe->error = g_strdup(error->message);
    g_clear_object(&store);

    if (g_file_get_contents(path, &contents, &len, NULL) && len >= 16)
        memcpy(probe->header, contents, 16);
    return NULL;
}

/* The store opens with a key, and the file is not plain SQLite. */
static void
test_matrix_store_is_encrypted(void)
{
    StoreProbe probe;
    GThread *worker;

    memset(&probe, 0, sizeof probe);
    worker = g_thread_new("store-probe", store_worker, &probe);
    g_thread_join(worker);

    g_assert_cmpstr(probe.error, ==, NULL);
    g_assert_true(probe.opened);
    g_assert_true(memcmp(probe.header, "SQLite format 3", 15) != 0);
}

int
main(int argc, char *argv[])
{
    g_autofree gchar *dir = g_dir_make_tmp("lc-sqlcipher-XXXXXX", NULL);

    test_dir = dir;
    g_test_init(&argc, &argv, NULL);

    g_test_add_func("/mg-sqlcipher/sessions-database-runs-on-sqlcipher",
                    test_sessions_database_runs_on_sqlcipher);
    g_test_add_func("/mg-sqlcipher/symbols-come-from-sqlcipher",
                    test_symbols_come_from_sqlcipher);
    g_test_add_func("/mg-sqlcipher/matrix-store-is-encrypted",
                    test_matrix_store_is_encrypted);

    return g_test_run();
}
