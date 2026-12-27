/* SPDX-License-Identifier: AGPL-3.0-or-later
 * Copyright (C) 2026
 *
 * The session store worker must not stall the main context.
 * A 5 ms timeout counts ticks while a job is in flight.  The store
 * sleeps on the worker, so those ticks only happen if the loop is
 * free.  Paths are not named with a component that starts with
 * "subprocess": GLib skips those.
 */

#include "libreclaw.h"
#include "session/lc-session-manager-private.h"
#include <glib/gstdio.h>
#include <string.h>

#define STORE_DELAY_MS 200
#define BEAT_MS        5
#define BEAT_BOUND_MS  3000

typedef struct {
    GMainLoop *loop;
    guint      ticks;
    gboolean   settled;
    gboolean   timed_out;
    gboolean   load_ok;
    GError    *load_error;
} Beat;

static gchar *
create_temp_dir(void)
{
    gchar *dir;

    dir = g_dir_make_tmp("lc-test-store-XXXXXX", NULL);
    g_assert_nonnull(dir);
    return dir;
}

static void
remove_temp_dir(const gchar *dir)
{
    g_autofree gchar *path = NULL;

    path = g_build_filename(dir, "sessions.yaml", NULL);
    g_unlink(path);
    g_free(g_steal_pointer(&path));
    path = g_build_filename(dir, "test.db", NULL);
    g_unlink(path);
    g_free(g_steal_pointer(&path));
    path = g_build_filename(dir, "test.db-wal", NULL);
    g_unlink(path);
    g_free(g_steal_pointer(&path));
    path = g_build_filename(dir, "test.db-shm", NULL);
    g_unlink(path);
    g_rmdir(dir);
}

static LcSessionManager *
create_test_manager(gint max_sessions)
{
    return lc_session_manager_new(max_sessions, 30, "sonnet",
                                  "Test system prompt.", "/tmp");
}

static LcSqliteDatabase *
open_db(LcSessionManager *mgr, const gchar *dir)
{
    g_autoptr(GError) error = NULL;
    g_autofree gchar *db_path = NULL;
    LcSqliteDatabase *db;

    db_path = g_build_filename(dir, "test.db", NULL);
    db = lc_sqlite_database_new();
    g_assert_true(lc_database_open(LC_DATABASE(db), db_path, &error));
    g_assert_no_error(error);
    lc_session_manager_set_database(mgr, LC_DATABASE(db));
    return db;
}

static void
store_test_begin(void)
{
    lc_session_manager_test_set_store_delay_ms(0);
    lc_session_manager_test_set_shutdown_bound_ms(0);
    lc_session_manager_test_pause_save_worker(FALSE);
    lc_session_manager_test_release_save_worker();
    lc_session_manager_test_wait_save_worker_idle();
}

static void
drain_main(void)
{
    while (g_main_context_pending(NULL))
        g_main_context_iteration(NULL, FALSE);
}

static void
store_test_end(void)
{
    lc_session_manager_test_set_store_delay_ms(0);
    lc_session_manager_test_set_shutdown_bound_ms(0);
    lc_session_manager_test_pause_save_worker(FALSE);
    lc_session_manager_test_release_save_worker();
    lc_session_manager_test_wait_save_worker_idle();
    drain_main();
}

static void
give_id(LcSessionManager *mgr, const gchar *key, const gchar *ai_id)
{
    LcSession *session;

    session = lc_session_manager_get_or_create(mgr, key);
    g_assert_nonnull(session);
    lc_session_set_ai_session_id(session, ai_id);
}

static gboolean
beat_tick(gpointer data)
{
    Beat *beat = (Beat *)data;
    guint n;

    n = lc_session_manager_test_store_inflight();
    if (n > 0)
        beat->ticks++;
    if (beat->ticks >= 3 && n == 0 && beat->settled)
        g_main_loop_quit(beat->loop);
    return G_SOURCE_CONTINUE;
}

static gboolean
beat_deadline(gpointer data)
{
    Beat *beat = (Beat *)data;

    beat->timed_out = TRUE;
    g_main_loop_quit(beat->loop);
    return G_SOURCE_REMOVE;
}

static void
beat_run(Beat *beat)
{
    guint tick_id;
    guint dead_id;

    beat->loop = g_main_loop_new(NULL, FALSE);
    tick_id = g_timeout_add(BEAT_MS, beat_tick, beat);
    dead_id = g_timeout_add(BEAT_BOUND_MS, beat_deadline, beat);
    g_main_loop_run(beat->loop);
    g_source_remove(tick_id);
    if (!beat->timed_out)
        g_source_remove(dead_id);
    g_main_loop_unref(beat->loop);
    beat->loop = NULL;
    g_assert_cmpuint(beat->ticks, >=, 3);
    g_assert_false(beat->timed_out);
}

static void
on_startup_loaded(GObject *source, GAsyncResult *result, gpointer data)
{
    Beat    *beat = (Beat *)data;
    GError  *error = NULL;
    gboolean ok;

    ok = lc_session_manager_startup_load_finish(LC_SESSION_MANAGER(source),
                                                result, NULL, NULL, &error);
    beat->load_error = error;
    beat->load_ok = ok;
    if (ok)
        lc_session_manager_startup_load_apply(LC_SESSION_MANAGER(source),
                                              result);
    beat->settled = TRUE;
}

static gboolean
active_has(LcDatabase *db, const gchar *key, const gchar *ai_id)
{
    g_autoptr(GError) error = NULL;
    g_autoptr(GPtrArray) rows = NULL;
    guint i;

    rows = lc_database_load_sessions(db, &error);
    g_assert_no_error(error);
    g_assert_nonnull(rows);
    for (i = 0; i < rows->len; i++) {
        LcDbSession *row = (LcDbSession *)g_ptr_array_index(rows, i);

        if (g_strcmp0(row->session_key, key) != 0)
            continue;
        if (ai_id == NULL || g_strcmp0(row->ai_session_id, ai_id) == 0)
            return TRUE;
    }
    return FALSE;
}

static void
test_load_yaml(void)
{
    g_autoptr(LcSessionManager) writer = NULL;
    g_autoptr(LcSessionManager) mgr = NULL;
    g_autoptr(GError) error = NULL;
    g_autofree gchar *dir = NULL;
    LcSession *session;
    Beat beat;

    store_test_begin();
    dir = create_temp_dir();
    writer = create_test_manager(10);
    lc_session_manager_set_persist_dir(writer, dir);
    give_id(writer, "room-load", "uuid-loaded");
    g_assert_true(lc_session_manager_save_sessions(writer, &error));
    g_assert_no_error(error);
    g_clear_object(&writer);

    memset(&beat, 0, sizeof(beat));
    mgr = create_test_manager(10);
    lc_session_manager_set_persist_dir(mgr, dir);
    lc_session_manager_test_set_store_delay_ms(STORE_DELAY_MS);
    lc_session_manager_startup_load_async(mgr, NULL, dir, FALSE, NULL,
                                          on_startup_loaded, &beat);
    beat_run(&beat);
    g_assert_no_error(beat.load_error);
    g_assert_true(beat.load_ok);
    g_clear_error(&beat.load_error);

    session = lc_session_manager_get_or_create(mgr, "room-load");
    g_assert_nonnull(session);
    g_assert_cmpstr(lc_session_get_ai_session_id(session), ==, "uuid-loaded");

    store_test_end();
    remove_temp_dir(dir);
}

/* The conversation an early message was given. */
static void
on_early_session(LcSessionManager *mgr, LcSession *session, gpointer data)
{
    gchar **id = data;

    (void)mgr;
    g_assert_null(*id);
    *id = g_strdup(lc_session_get_ai_session_id(session));
}

/*
 * A message that is there before the stored sessions are read waits for
 * them, and goes on with the conversation its room had.  It used to begin
 * a new one, with the old one parked behind it for good.
 */
static void
test_early_message_waits(void)
{
    g_autoptr(LcSessionManager) writer = NULL;
    g_autoptr(LcSessionManager) mgr = NULL;
    g_autofree gchar *dir = NULL;
    g_autofree gchar *id = NULL;
    gint64 until;
    Beat beat;

    store_test_begin();
    dir = create_temp_dir();
    writer = create_test_manager(10);
    lc_session_manager_set_persist_dir(writer, dir);
    give_id(writer, "room-load", "uuid-loaded");
    g_assert_true(lc_session_manager_save_sessions(writer, NULL));
    g_clear_object(&writer);

    memset(&beat, 0, sizeof(beat));
    mgr = create_test_manager(10);
    lc_session_manager_set_persist_dir(mgr, dir);
    lc_session_manager_test_set_store_delay_ms(STORE_DELAY_MS);
    lc_session_manager_startup_load_async(mgr, NULL, dir, FALSE, NULL,
                                          on_startup_loaded, &beat);
    g_assert_true(lc_session_manager_is_loading(mgr));
    g_assert_null(lc_session_manager_get_for_message(mgr, "room-load"));
    lc_session_manager_wait_for_session(mgr, "room-load", on_early_session,
                                        &id, NULL);
    while (g_main_context_iteration(NULL, FALSE))
        ;
    g_assert_null(id);

    beat_run(&beat);
    g_assert_true(beat.load_ok);
    g_assert_false(lc_session_manager_is_loading(mgr));
    until = g_get_monotonic_time() + 10 * G_USEC_PER_SEC;
    while (id == NULL && g_get_monotonic_time() < until)
        g_main_context_iteration(NULL, FALSE);
    g_assert_cmpstr(id, ==, "uuid-loaded");

    store_test_end();
    remove_temp_dir(dir);
}

static void
test_load_db(void)
{
    g_autoptr(LcSessionManager) writer = NULL;
    g_autoptr(LcSessionManager) mgr = NULL;
    g_autoptr(GError) error = NULL;
    g_autofree gchar *dir = NULL;
    LcSqliteDatabase *db;
    LcSession *session;
    Beat beat;

    store_test_begin();
    dir = create_temp_dir();
    writer = create_test_manager(10);
    db = open_db(writer, dir);
    give_id(writer, "room-load", "uuid-loaded");
    g_assert_true(lc_session_manager_save_sessions(writer, &error));
    g_assert_no_error(error);
    g_clear_object(&writer);

    memset(&beat, 0, sizeof(beat));
    mgr = create_test_manager(10);
    lc_session_manager_test_set_store_delay_ms(STORE_DELAY_MS);
    lc_session_manager_startup_load_async(mgr, LC_DATABASE(db), NULL, FALSE,
                                          NULL, on_startup_loaded, &beat);
    beat_run(&beat);
    g_assert_no_error(beat.load_error);
    g_assert_true(beat.load_ok);
    g_clear_error(&beat.load_error);
    lc_session_manager_set_database(mgr, LC_DATABASE(db));

    session = lc_session_manager_get_or_create(mgr, "room-load");
    g_assert_nonnull(session);
    g_assert_cmpstr(lc_session_get_ai_session_id(session), ==, "uuid-loaded");

    store_test_end();
    g_object_unref(db);
    remove_temp_dir(dir);
}

/*
 * max_sessions 1 parks the previous key.  max_parked 1 then forgets
 * the oldest.  The database forget is a deactivate job.  File mode
 * has no row to deactivate; the caller's save is the rewrite that
 * used to run on this thread.
 */
static void
evict_to_cap(LcSessionManager *mgr, gboolean file_mode, Beat *beat)
{
    lc_session_manager_set_max_parked(mgr, 1);
    lc_session_manager_test_wait_save_worker_idle();
    give_id(mgr, "room-a", "uuid-a");
    give_id(mgr, "room-b", "uuid-b");
    if (!file_mode)
        g_assert_true(lc_session_manager_save_sessions(mgr, NULL));
    lc_session_manager_test_wait_save_worker_idle();

    lc_session_manager_test_set_store_delay_ms(STORE_DELAY_MS);
    give_id(mgr, "room-c", "uuid-c");
    if (file_mode)
        lc_session_manager_save_sessions_async(mgr, NULL, NULL, NULL);
    beat->settled = TRUE;
    beat_run(beat);
}

static void
test_evict_yaml(void)
{
    g_autoptr(LcSessionManager) mgr = NULL;
    g_autofree gchar *dir = NULL;
    g_autofree gchar *path = NULL;
    g_autofree gchar *contents = NULL;
    Beat beat;

    store_test_begin();
    memset(&beat, 0, sizeof(beat));
    dir = create_temp_dir();
    mgr = create_test_manager(1);
    lc_session_manager_set_persist_dir(mgr, dir);
    evict_to_cap(mgr, TRUE, &beat);

    store_test_end();
    path = g_build_filename(dir, "sessions.yaml", NULL);
    g_assert_true(g_file_get_contents(path, &contents, NULL, NULL));
    g_assert_nonnull(strstr(contents, "uuid-c"));
    g_assert_null(strstr(contents, "uuid-a"));
    remove_temp_dir(dir);
}

static void
test_evict_db(void)
{
    g_autoptr(LcSessionManager) mgr = NULL;
    g_autofree gchar *dir = NULL;
    LcSqliteDatabase *db;
    Beat beat;

    store_test_begin();
    memset(&beat, 0, sizeof(beat));
    dir = create_temp_dir();
    mgr = create_test_manager(1);
    db = open_db(mgr, dir);
    evict_to_cap(mgr, FALSE, &beat);

    store_test_end();
    g_assert_false(active_has(LC_DATABASE(db), "room-a", NULL));
    g_object_unref(db);
    remove_temp_dir(dir);
}

static void
test_archive_yaml(void)
{
    g_autoptr(LcSessionManager) mgr = NULL;
    g_autofree gchar *dir = NULL;
    g_autofree gchar *path = NULL;
    g_autofree gchar *contents = NULL;
    Beat beat;

    store_test_begin();
    memset(&beat, 0, sizeof(beat));
    dir = create_temp_dir();
    mgr = create_test_manager(10);
    lc_session_manager_set_persist_dir(mgr, dir);
    give_id(mgr, "room-a", "uuid-arch");
    lc_session_manager_test_set_store_delay_ms(STORE_DELAY_MS);
    lc_session_manager_archive_session(mgr, "room-a");
    beat.settled = TRUE;
    beat_run(&beat);

    store_test_end();
    path = g_build_filename(dir, "sessions.yaml", NULL);
    g_assert_true(g_file_get_contents(path, &contents, NULL, NULL));
    g_assert_nonnull(strstr(contents, "uuid-arch"));
    g_assert_nonnull(strstr(contents, "session_archive"));
    remove_temp_dir(dir);
}

static void
test_archive_db(void)
{
    g_autoptr(LcSessionManager) mgr = NULL;
    g_autoptr(GError) error = NULL;
    g_autofree gchar *dir = NULL;
    LcSqliteDatabase *db;
    Beat beat;

    store_test_begin();
    memset(&beat, 0, sizeof(beat));
    dir = create_temp_dir();
    mgr = create_test_manager(10);
    db = open_db(mgr, dir);
    give_id(mgr, "room-a", "uuid-arch");
    g_assert_true(lc_session_manager_save_sessions(mgr, &error));
    g_assert_no_error(error);
    lc_session_manager_test_wait_save_worker_idle();

    /*
     * The archive entry stays in memory until a save.  The write this
     * path used to do on the caller is the deactivate.
     */
    lc_session_manager_test_set_store_delay_ms(STORE_DELAY_MS);
    lc_session_manager_archive_session(mgr, "room-a");
    beat.settled = TRUE;
    beat_run(&beat);

    store_test_end();
    g_assert_false(active_has(LC_DATABASE(db), "room-a", NULL));
    g_object_unref(db);
    remove_temp_dir(dir);
}

static void
test_close_yaml(void)
{
    g_autoptr(LcSessionManager) mgr = NULL;
    g_autofree gchar *dir = NULL;
    g_autofree gchar *path = NULL;
    g_autofree gchar *contents = NULL;
    Beat beat;

    store_test_begin();
    memset(&beat, 0, sizeof(beat));
    dir = create_temp_dir();
    mgr = create_test_manager(10);
    lc_session_manager_set_persist_dir(mgr, dir);
    give_id(mgr, "room-a", "uuid-closed");
    g_assert_true(lc_session_manager_save_sessions(mgr, NULL));
    lc_session_manager_test_wait_save_worker_idle();

    lc_session_manager_test_set_store_delay_ms(STORE_DELAY_MS);
    lc_session_manager_remove(mgr, "room-a");
    beat.settled = TRUE;
    beat_run(&beat);

    store_test_end();
    path = g_build_filename(dir, "sessions.yaml", NULL);
    g_assert_true(g_file_get_contents(path, &contents, NULL, NULL));
    g_assert_null(strstr(contents, "uuid-closed"));
    remove_temp_dir(dir);
}

static void
test_close_db(void)
{
    g_autoptr(LcSessionManager) mgr = NULL;
    g_autoptr(GError) error = NULL;
    g_autofree gchar *dir = NULL;
    LcSqliteDatabase *db;
    Beat beat;

    store_test_begin();
    memset(&beat, 0, sizeof(beat));
    dir = create_temp_dir();
    mgr = create_test_manager(10);
    db = open_db(mgr, dir);
    give_id(mgr, "room-a", "uuid-closed");
    g_assert_true(lc_session_manager_save_sessions(mgr, &error));
    g_assert_no_error(error);
    lc_session_manager_test_wait_save_worker_idle();

    lc_session_manager_test_set_store_delay_ms(STORE_DELAY_MS);
    lc_session_manager_remove(mgr, "room-a");
    beat.settled = TRUE;
    beat_run(&beat);

    store_test_end();
    g_assert_false(active_has(LC_DATABASE(db), "room-a", NULL));
    g_object_unref(db);
    remove_temp_dir(dir);
}

/*
 * The first job is the park (a deactivate, or the file rewrite of the
 * state that forgot room-a).  It is held at the pause, then the later
 * save is queued behind it.  Both sleep on the worker after the pause.
 * The stored state is the later save.
 */
static void
test_order_yaml(void)
{
    g_autoptr(LcSessionManager) mgr = NULL;
    g_autoptr(LcSessionManager) loaded = NULL;
    g_autoptr(GError) error = NULL;
    g_autofree gchar *dir = NULL;
    LcSession *session;

    store_test_begin();
    dir = create_temp_dir();
    mgr = create_test_manager(1);
    lc_session_manager_set_persist_dir(mgr, dir);
    lc_session_manager_set_max_parked(mgr, 1);
    lc_session_manager_test_wait_save_worker_idle();
    give_id(mgr, "room-a", "uuid-a");
    give_id(mgr, "room-b", "uuid-b");
    give_id(mgr, "room-c", "uuid-early");

    lc_session_manager_test_set_store_delay_ms(STORE_DELAY_MS);
    lc_session_manager_test_pause_save_worker(TRUE);
    lc_session_manager_save_sessions_async(mgr, NULL, NULL, NULL);
    g_assert_true(lc_session_manager_test_wait_save_worker_paused_for(3000));

    give_id(mgr, "room-c", "uuid-later");
    lc_session_manager_save_sessions_async(mgr, NULL, NULL, NULL);
    lc_session_manager_test_release_save_worker();
    lc_session_manager_test_wait_save_worker_idle();
    lc_session_manager_test_set_store_delay_ms(0);
    lc_session_manager_test_pause_save_worker(FALSE);
    drain_main();

    loaded = create_test_manager(10);
    lc_session_manager_set_persist_dir(loaded, dir);
    g_assert_true(lc_session_manager_load_sessions(loaded, &error));
    g_assert_no_error(error);
    session = lc_session_manager_get_or_create(loaded, "room-c");
    g_assert_cmpstr(lc_session_get_ai_session_id(session), ==, "uuid-later");
    session = lc_session_manager_get_or_create(loaded, "room-a");
    g_assert_null(lc_session_get_ai_session_id(session));

    store_test_end();
    remove_temp_dir(dir);
}

static void
test_order_db(void)
{
    g_autoptr(LcSessionManager) mgr = NULL;
    g_autoptr(LcSessionManager) loaded = NULL;
    g_autoptr(GError) error = NULL;
    g_autofree gchar *dir = NULL;
    LcSqliteDatabase *db;
    LcSession *session;

    store_test_begin();
    dir = create_temp_dir();
    mgr = create_test_manager(1);
    db = open_db(mgr, dir);
    lc_session_manager_set_max_parked(mgr, 1);
    give_id(mgr, "room-a", "uuid-a");
    give_id(mgr, "room-b", "uuid-b");
    g_assert_true(lc_session_manager_save_sessions(mgr, &error));
    g_assert_no_error(error);
    lc_session_manager_test_wait_save_worker_idle();

    lc_session_manager_test_set_store_delay_ms(STORE_DELAY_MS);
    lc_session_manager_test_pause_save_worker(TRUE);
    give_id(mgr, "room-c", "uuid-early");
    g_assert_true(lc_session_manager_test_wait_save_worker_paused_for(3000));

    give_id(mgr, "room-c", "uuid-later");
    lc_session_manager_save_sessions_async(mgr, NULL, NULL, NULL);
    lc_session_manager_test_release_save_worker();
    lc_session_manager_test_wait_save_worker_idle();
    lc_session_manager_test_set_store_delay_ms(0);
    lc_session_manager_test_pause_save_worker(FALSE);
    drain_main();

    loaded = create_test_manager(10);
    lc_session_manager_set_database(loaded, LC_DATABASE(db));
    g_assert_true(lc_session_manager_load_sessions(loaded, &error));
    g_assert_no_error(error);
    session = lc_session_manager_get_or_create(loaded, "room-c");
    g_assert_cmpstr(lc_session_get_ai_session_id(session), ==, "uuid-later");
    g_assert_false(active_has(LC_DATABASE(db), "room-a", NULL));

    store_test_end();
    g_object_unref(db);
    remove_temp_dir(dir);
}

static void
test_shutdown_yaml(void)
{
    LcSessionManager *mgr;
    g_autofree gchar *dir = NULL;
    g_autofree gchar *path = NULL;
    g_autofree gchar *contents = NULL;

    store_test_begin();
    dir = create_temp_dir();
    mgr = create_test_manager(10);
    lc_session_manager_set_persist_dir(mgr, dir);
    give_id(mgr, "room-a", "uuid-shutdown");
    lc_session_manager_test_set_store_delay_ms(STORE_DELAY_MS);
    lc_session_manager_save_sessions_async(mgr, NULL, NULL, NULL);

    /* What shutdown calls.  The save is still queued. */
    lc_session_manager_flush_store(mgr);
    lc_session_manager_test_set_store_delay_ms(0);
    drain_main();

    path = g_build_filename(dir, "sessions.yaml", NULL);
    g_assert_true(g_file_get_contents(path, &contents, NULL, NULL));
    g_assert_nonnull(strstr(contents, "uuid-shutdown"));

    g_object_unref(mgr);
    store_test_end();
    remove_temp_dir(dir);
}

static void
test_shutdown_db(void)
{
    LcSessionManager *mgr;
    g_autoptr(GError) error = NULL;
    g_autofree gchar *dir = NULL;
    LcSqliteDatabase *db;

    store_test_begin();
    dir = create_temp_dir();
    mgr = create_test_manager(10);
    db = open_db(mgr, dir);
    give_id(mgr, "room-a", "uuid-shutdown");
    g_assert_true(lc_session_manager_save_sessions(mgr, &error));
    g_assert_no_error(error);
    lc_session_manager_test_wait_save_worker_idle();

    lc_session_manager_test_set_store_delay_ms(STORE_DELAY_MS);
    lc_session_manager_remove(mgr, "room-a");
    /* Dispose waits out the deactivate.  The job does not hold mgr. */
    g_object_unref(mgr);
    lc_session_manager_test_set_store_delay_ms(0);

    g_assert_false(active_has(LC_DATABASE(db), "room-a", NULL));
    g_object_unref(db);
    store_test_end();
    remove_temp_dir(dir);
}

/*
 * A database whose stored floor is in the future.  The startup load
 * reads that floor on the worker.  The first park after the load must
 * hand out a generation above it, and that bump must not call
 * persist_generation_floor on this thread.
 */
#define FUTURE_FLOOR ((gint64)9000000000000000000)

typedef struct _FakeDbFuture      FakeDbFuture;
typedef struct _FakeDbFutureClass FakeDbFutureClass;

struct _FakeDbFuture {
    GObject  parent_instance;
    GThread *caller;
    gint     floor_calls;
    gint     caller_hits;
    gint64   parked_generation;
    gboolean parked;
};

struct _FakeDbFutureClass {
    GObjectClass parent_class;
};

static void fake_db_future_iface_init(LcDatabaseInterface *iface);

G_DEFINE_TYPE_WITH_CODE(FakeDbFuture, fake_db_future, G_TYPE_OBJECT,
                        G_IMPLEMENT_INTERFACE(LC_TYPE_DATABASE,
                                              fake_db_future_iface_init))

static void
fake_db_future_init(FakeDbFuture *self)
{
    self->caller = NULL;
    self->floor_calls = 0;
    self->caller_hits = 0;
    self->parked_generation = 0;
    self->parked = FALSE;
}

static void
fake_db_future_class_init(FakeDbFutureClass *klass)
{
    (void)klass;
}

static gboolean
fake_future_is_open(LcDatabase *base)
{
    (void)base;
    return TRUE;
}

static GPtrArray *
fake_future_load_sessions(LcDatabase *base, GError **error)
{
    (void)base;
    (void)error;
    return g_ptr_array_new_with_free_func((GDestroyNotify)lc_db_session_free);
}

static GPtrArray *
fake_future_load_archived(LcDatabase *base, GError **error)
{
    (void)base;
    (void)error;
    return g_ptr_array_new_with_free_func(
        (GDestroyNotify)lc_db_archived_session_free);
}

static gboolean
fake_future_floor(LcDatabase *base, gint64 *generation, GError **error)
{
    FakeDbFuture *self = (FakeDbFuture *)base;

    (void)error;
    self->floor_calls++;
    if (self->caller != NULL && g_thread_self() == self->caller)
        self->caller_hits++;
    *generation = FUTURE_FLOOR;
    return TRUE;
}

static gboolean
fake_future_deactivate(LcDatabase *base, const gchar *session_key,
                       gint64 generation, GError **error)
{
    FakeDbFuture *self = (FakeDbFuture *)base;

    (void)session_key;
    (void)error;
    self->parked_generation = generation;
    self->parked = TRUE;
    return TRUE;
}

static void
fake_db_future_iface_init(LcDatabaseInterface *iface)
{
    iface->is_open = fake_future_is_open;
    iface->load_sessions = fake_future_load_sessions;
    iface->load_archived_sessions = fake_future_load_archived;
    iface->persist_generation_floor = fake_future_floor;
    iface->deactivate_session_generation = fake_future_deactivate;
}

static void
test_floor_future(void)
{
    FakeDbFuture                *db;
    g_autoptr(LcSessionManager)  mgr = NULL;
    Beat                         beat;
    gint                         calls_after_load;

    store_test_begin();
    memset(&beat, 0, sizeof(beat));
    mgr = create_test_manager(10);
    db = g_object_new(fake_db_future_get_type(), NULL);
    db->caller = g_thread_self();
    lc_session_manager_set_database(mgr, LC_DATABASE(db));

    lc_session_manager_startup_load_async(mgr, LC_DATABASE(db), NULL, FALSE,
                                          NULL, on_startup_loaded, &beat);
    while (!beat.settled)
        g_main_context_iteration(NULL, TRUE);

    g_assert_no_error(beat.load_error);
    g_assert_true(beat.load_ok);
    g_clear_error(&beat.load_error);

    /*
     * The load itself read the floor, on the worker.  A bump that
     * still queries on this thread shows up in caller_hits.
     */
    g_assert_cmpint(db->floor_calls, >=, 1);
    g_assert_cmpint(db->caller_hits, ==, 0);
    calls_after_load = db->floor_calls;

    give_id(mgr, "room-floor", "uuid-floor");
    lc_session_manager_remove(mgr, "room-floor");
    lc_session_manager_test_wait_save_worker_idle();

    g_assert_cmpint(db->floor_calls, ==, calls_after_load);
    g_assert_cmpint(db->caller_hits, ==, 0);
    g_assert_true(db->parked);
    g_assert_true(db->parked_generation > FUTURE_FLOOR);

    g_object_unref(db);
    store_test_end();
}

/*
 * A real save is queued with a delay longer than the shutdown bound.
 * A barrier does not take that delay, so flush returns as soon as the
 * bound passes while the save is still on the worker.  da33d70 aborts
 * from g_error on that path.  The fixed path warns and returns.
 */
static void
test_shutdown_timeout(void)
{
    g_autoptr(LcSessionManager) mgr = NULL;
    g_autofree gchar           *dir = NULL;

    store_test_begin();
    dir = create_temp_dir();
    mgr = create_test_manager(10);
    lc_session_manager_set_persist_dir(mgr, dir);
    give_id(mgr, "room-a", "uuid-timeout");

    lc_session_manager_test_set_store_delay_ms(400);
    lc_session_manager_test_set_shutdown_bound_ms(50);
    lc_session_manager_save_sessions_async(mgr, NULL, NULL, NULL);

    g_test_expect_message("LibreClaw", G_LOG_LEVEL_WARNING, "*still queued*");
    lc_session_manager_flush_store(mgr);
    g_test_assert_expected_messages();

    lc_session_manager_test_set_store_delay_ms(0);
    lc_session_manager_test_set_shutdown_bound_ms(0);
    lc_session_manager_test_wait_save_worker_idle();
    store_test_end();
    remove_temp_dir(dir);
}

int
main(int argc, char **argv)
{
    g_test_init(&argc, &argv, NULL);

    g_test_add_func("/session/store-worker/load-yaml", test_load_yaml);
    g_test_add_func("/session/store-worker/load-db", test_load_db);
    g_test_add_func("/session/store-worker/early-message-waits",
                    test_early_message_waits);
    g_test_add_func("/session/store-worker/evict-yaml", test_evict_yaml);
    g_test_add_func("/session/store-worker/evict-db", test_evict_db);
    g_test_add_func("/session/store-worker/archive-yaml", test_archive_yaml);
    g_test_add_func("/session/store-worker/archive-db", test_archive_db);
    g_test_add_func("/session/store-worker/close-yaml", test_close_yaml);
    g_test_add_func("/session/store-worker/close-db", test_close_db);
    g_test_add_func("/session/store-worker/order-yaml", test_order_yaml);
    g_test_add_func("/session/store-worker/order-db", test_order_db);
    g_test_add_func("/session/store-worker/shutdown-yaml", test_shutdown_yaml);
    g_test_add_func("/session/store-worker/shutdown-db", test_shutdown_db);
    g_test_add_func("/session/store-worker/floor-future", test_floor_future);
    g_test_add_func("/session/store-worker/shutdown-timeout",
                    test_shutdown_timeout);

    return g_test_run();
}
