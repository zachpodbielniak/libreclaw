/*
 * test-db-writes-off-loop.c - A turn's token usage and a skill's run are
 *                             written on a worker (VENTURE #804)
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of libreclaw.
 *
 * Every turn wrote a token_usage row, and every matched skill a
 * skill_runs row, on the main loop -- with the Postgres backend a
 * blocking PQexec() per row, during which every channel, timer and the
 * API waited.  A real embedded #LcApp on the SQLite backend, whose write
 * seam (lc_sqlite_database_test_set_write_hook()) takes a second and a
 * half at each of those writes and notes which thread it ran on: a
 * heartbeat on the app's loop must not miss half a second, the seam
 * must never run on the main thread, and the row must still land.
 */

#include <libreclaw.h>
#include "core/lc-app-private.h"
#include "db/lc-sqlite-database-private.h"

#include <glib/gstdio.h>
#include <stdlib.h>
#include <string.h>

#include "fake-cli.h"

static GThread *main_thread;
static gint     hook_hits;        /* atomic */
static gint     hook_on_main;     /* atomic */
static gchar   *hook_what;        /* which write to stall */

static void
slow_write(const gchar *what)
{
	if (g_strcmp0(what, hook_what) != 0)
		return;
	if (g_thread_self() == main_thread)
		g_atomic_int_set(&hook_on_main, 1);
	g_usleep(1500 * 1000);
	g_atomic_int_inc(&hook_hits);
}

typedef struct {
	gint64 last;
	gint64 max_gap;
} Heartbeat;

static gboolean
heartbeat_tick(gpointer user_data)
{
	Heartbeat *hb = user_data;
	gint64 now = g_get_monotonic_time();

	if (now - hb->last > hb->max_gap)
		hb->max_gap = now - hb->last;
	hb->last = now;
	return G_SOURCE_CONTINUE;
}

static gboolean
watchdog_fired(gpointer data)
{
	g_error("%s did not happen within 30 seconds", (const gchar *)data);
	return G_SOURCE_REMOVE;
}

/* ── A fake channel that records what the app sends ──────────────── */

#define TEST_TYPE_SINK_CHANNEL (test_sink_channel_get_type())
G_DECLARE_FINAL_TYPE(TestSinkChannel, test_sink_channel, TEST,
                     SINK_CHANNEL, GObject)

struct _TestSinkChannel
{
	GObject    parent_instance;
	GPtrArray *sent;
};

static void test_sink_channel_iface_init(LcChannelInterface *iface);

G_DEFINE_FINAL_TYPE_WITH_CODE(TestSinkChannel, test_sink_channel,
                              G_TYPE_OBJECT,
	G_IMPLEMENT_INTERFACE(LC_TYPE_CHANNEL, test_sink_channel_iface_init))

static const gchar *
sink_get_id(LcChannel *channel)
{
	(void)channel;
	return "sink";
}

static const gchar *
sink_get_display_name(LcChannel *channel)
{
	(void)channel;
	return "Sink";
}

static gboolean
sink_is_connected(LcChannel *channel)
{
	(void)channel;
	return TRUE;
}

static void
sink_connect_async(
	LcChannel          *channel,
	GCancellable       *cancellable,
	GAsyncReadyCallback callback,
	gpointer            user_data
){
	g_autoptr(GTask) task = g_task_new(channel, cancellable, callback,
	                                   user_data);

	g_task_return_boolean(task, TRUE);
}

static gboolean
sink_connect_finish(
	LcChannel     *channel,
	GAsyncResult  *result,
	GError       **error
){
	(void)channel;
	return g_task_propagate_boolean(G_TASK(result), error);
}

static void
sink_send_message_async(
	LcChannel          *channel,
	LcOutboundMessage  *msg,
	GCancellable       *cancellable,
	GAsyncReadyCallback callback,
	gpointer            user_data
){
	TestSinkChannel *self = TEST_SINK_CHANNEL(channel);
	g_autoptr(GTask) task = g_task_new(self, cancellable, callback,
	                                   user_data);

	g_ptr_array_add(self->sent,
	                g_strdup(lc_outbound_message_get_body(msg)));
	g_task_return_boolean(task, TRUE);
}

static gboolean
sink_send_message_finish(
	LcChannel     *channel,
	GAsyncResult  *result,
	GError       **error
){
	(void)channel;
	return g_task_propagate_boolean(G_TASK(result), error);
}

static void
test_sink_channel_iface_init(LcChannelInterface *iface)
{
	iface->get_id              = sink_get_id;
	iface->get_display_name    = sink_get_display_name;
	iface->is_connected        = sink_is_connected;
	iface->connect_async       = sink_connect_async;
	iface->connect_finish      = sink_connect_finish;
	iface->send_message_async  = sink_send_message_async;
	iface->send_message_finish = sink_send_message_finish;
}

static void
test_sink_channel_finalize(GObject *object)
{
	g_ptr_array_unref(TEST_SINK_CHANNEL(object)->sent);
	G_OBJECT_CLASS(test_sink_channel_parent_class)->finalize(object);
}

static void
test_sink_channel_class_init(TestSinkChannelClass *klass)
{
	G_OBJECT_CLASS(klass)->finalize = test_sink_channel_finalize;
}

static void
test_sink_channel_init(TestSinkChannel *self)
{
	self->sent = g_ptr_array_new_with_free_func(g_free);
}

typedef struct {
	gchar           *dir;
	LcApp           *app;
	TestSinkChannel *sink;
} AppFx;

/* An embedded app on SQLite with one skill triggered by "deploy". */
static void
app_fx_init(AppFx *fx)
{
	g_autofree gchar *config_path = NULL;
	g_autofree gchar *config = NULL;
	g_autofree gchar *skills = NULL;
	g_autofree gchar *skill = NULL;
	g_autoptr(GError) error = NULL;

	fx->dir = g_dir_make_tmp("lc-dbwrite-XXXXXX", NULL);
	skills = g_build_filename(fx->dir, "skills", NULL);
	g_assert_cmpint(g_mkdir_with_parents(skills, 0700), ==, 0);
	skill = g_build_filename(skills, "deploy.md", NULL);
	g_assert_true(g_file_set_contents(skill,
		"---\nname: deploy\ntriggers:\n  - deploy\n---\nDeploy carefully.\n",
		-1, NULL));
	fake_cli_install(fx->dir, "GROK_PATH", "grok");

	config_path = g_build_filename(fx->dir, "config.yaml", NULL);
	config = g_strdup_printf(
		"agent:\n"
		"  name: dbwrite\n"
		"  workspace: %s\n"
		"  skills_dir: %s\n"
		"ai:\n"
		"  provider: grok-build\n"
		"  model: grok-4.7\n"
		"session:\n"
		"  persist_dir: %s/state\n",
		fx->dir, skills, fx->dir);
	g_assert_true(g_file_set_contents(config_path, config, -1, NULL));

	fx->app = lc_app_new_embedded(config_path, NULL, NULL);
	g_assert_true(lc_app_start_embedded(fx->app, &error));
	g_assert_no_error(error);

	fx->sink = g_object_new(TEST_TYPE_SINK_CHANNEL, NULL);
	g_assert_true(lc_channel_manager_register(
		lc_app_get_channel_manager(fx->app), LC_CHANNEL(fx->sink)));
}

static void
app_fx_clear(AppFx *fx)
{
	g_autofree gchar *cmd = NULL;

	lc_channel_manager_unregister(lc_app_get_channel_manager(fx->app),
	                              "sink");
	lc_app_stop_embedded(fx->app);
	g_clear_object(&fx->app);
	g_clear_object(&fx->sink);
	cmd = g_strdup_printf("rm -rf '%s'", fx->dir);
	if (system(cmd) != 0)
		g_warning("could not remove %s", fx->dir);
	g_free(fx->dir);
}

/* Runs the loop until the stalled write finished, with a heartbeat. */
static void
wait_for_write(Heartbeat *hb)
{
	GSource *w = g_timeout_source_new_seconds(30);
	guint beat_id;

	g_source_set_callback(w, watchdog_fired, (gpointer)"the slow write",
	                      NULL);
	g_source_attach(w, NULL);
	hb->last = g_get_monotonic_time();
	beat_id = g_timeout_add(20, heartbeat_tick, hb);
	while (g_atomic_int_get(&hook_hits) == 0)
		g_main_context_iteration(NULL, TRUE);
	/* One more tick, so the gap up to now is counted. */
	g_main_context_iteration(NULL, FALSE);
	heartbeat_tick(hb);
	g_source_remove(beat_id);
	g_source_destroy(w);
	g_source_unref(w);
}

/* A turn's usage: the row lands, the loop never waits for it. */
static void
test_token_usage_off_loop(void)
{
	AppFx fx = { NULL, NULL, NULL };
	Heartbeat hb = { 0, 0 };
	gint64 t0;
	gint64 call_us;

	app_fx_init(&fx);
	g_atomic_int_set(&hook_hits, 0);
	g_atomic_int_set(&hook_on_main, 0);
	hook_what = g_strdup("token_usage");
	lc_sqlite_database_test_set_write_hook(slow_write);

	t0 = g_get_monotonic_time();
	lc_app_test_record_usage(fx.app, "local:r", "local", "r", 1200, 300);
	call_us = g_get_monotonic_time() - t0;
	wait_for_write(&hb);

	g_assert_cmpint(call_us, <, 500 * 1000);
	g_assert_cmpint(hb.max_gap, <, 500 * 1000);
	g_assert_cmpint(g_atomic_int_get(&hook_on_main), ==, 0);

	lc_sqlite_database_test_set_write_hook(NULL);
	g_clear_pointer(&hook_what, g_free);
	app_fx_clear(&fx);
}

/* A message that matches a skill: its run is recorded off the loop. */
static void
test_skill_run_off_loop(void)
{
	AppFx fx = { NULL, NULL, NULL };
	Heartbeat hb = { 0, 0 };
	LcInboundMessage *msg;
	gint64 t0;
	gint64 emit_us;

	app_fx_init(&fx);
	g_atomic_int_set(&hook_hits, 0);
	g_atomic_int_set(&hook_on_main, 0);
	hook_what = g_strdup("skill_run");
	lc_sqlite_database_test_set_write_hook(slow_write);

	msg = lc_inbound_message_new("sink", "someone", "Someone", "room", NULL,
	                             "please deploy the thing", 0);
	t0 = g_get_monotonic_time();
	g_signal_emit_by_name(fx.sink, "message-received", msg);
	emit_us = g_get_monotonic_time() - t0;
	lc_inbound_message_free(msg);
	wait_for_write(&hb);

	g_assert_cmpint(emit_us, <, 500 * 1000);
	g_assert_cmpint(hb.max_gap, <, 500 * 1000);
	g_assert_cmpint(g_atomic_int_get(&hook_on_main), ==, 0);

	lc_sqlite_database_test_set_write_hook(NULL);
	g_clear_pointer(&hook_what, g_free);
	app_fx_clear(&fx);
}

/* ── VENTURE #883: one ordered writer, drained before the close ─── */

static gint ordered_calls;  /* atomic */

/* Stalls only the first token_usage write, so a second can overtake it. */
static void
stall_first_write(const gchar *what)
{
	if (g_strcmp0(what, "token_usage") != 0)
		return;
	if (g_atomic_int_add(&ordered_calls, 1) == 0)
		g_usleep(1000 * 1000);
}

/* Opens the app's SQLite file after the app has gone. */
static LcDatabase *
reopen_database(const gchar *dir)
{
	g_autofree gchar *path = NULL;
	g_autoptr(GError) error = NULL;
	LcSqliteDatabase *db;

	path = g_build_filename(dir, "state", "libreclaw.db", NULL);
	g_assert_true(g_file_test(path, G_FILE_TEST_EXISTS));
	db = lc_sqlite_database_new();
	g_assert_true(lc_database_open(LC_DATABASE(db), path, &error));
	g_assert_no_error(error);
	return LC_DATABASE(db);
}

/* The app's teardown without the directory removal app_fx_clear does. */
static void
app_fx_drop_app(AppFx *fx)
{
	lc_channel_manager_unregister(lc_app_get_channel_manager(fx->app),
	                              "sink");
	lc_app_stop_embedded(fx->app);
	g_clear_object(&fx->app);
}

/*
 * A row still being written when the app goes is written before the
 * database closes.  The write stalls a second; the app is disposed at
 * once; the reopened file must hold the row.  A task per row in GLib's
 * pool reached the closed database (a CRITICAL) and lost it.
 */
static void
test_usage_drained_on_dispose(void)
{
	AppFx fx = { NULL, NULL, NULL };
	g_autoptr(LcDatabase) db = NULL;
	g_autoptr(GPtrArray) rows = NULL;
	g_autoptr(GError) error = NULL;

	app_fx_init(&fx);
	g_atomic_int_set(&ordered_calls, 0);
	lc_sqlite_database_test_set_write_hook(stall_first_write);

	lc_app_test_record_usage(fx.app, "local:r", "local", "r", 1200, 300);
	app_fx_drop_app(&fx);
	lc_sqlite_database_test_set_write_hook(NULL);

	db = reopen_database(fx.dir);
	rows = lc_database_query_token_usage(db, NULL, NULL, 0, 100, &error);
	g_assert_no_error(error);
	g_assert_nonnull(rows);
	g_assert_cmpuint(rows->len, ==, 1);
	lc_database_close(db);

	/* app_fx_clear() without the app it already dropped */
	g_clear_object(&fx.sink);
	{
		g_autofree gchar *cmd = g_strdup_printf("rm -rf '%s'", fx.dir);
		g_assert_cmpint(system(cmd), ==, 0);
	}
	g_free(fx.dir);
}

/*
 * Two turns of one provider session, priced by the provider's running
 * total (100, then 300), are written in the order they were recorded
 * even when the first write is slow: 100 + 200 is charged.  Out of
 * order, 300 is charged first and then 100 again as a "reset" -- 400.
 */
static void
test_usage_rows_in_order(void)
{
	AppFx fx = { NULL, NULL, NULL };
	g_autoptr(LcDatabase) db = NULL;
	g_autoptr(GPtrArray) rows = NULL;
	g_autoptr(GError) error = NULL;
	gint64 charged = 0;
	guint i;

	app_fx_init(&fx);
	g_atomic_int_set(&ordered_calls, 0);
	lc_sqlite_database_test_set_write_hook(stall_first_write);

	lc_app_test_record_usage_total(fx.app, "local:r", "ps-1", 100);
	lc_app_test_record_usage_total(fx.app, "local:r", "ps-1", 300);

	/*
	 * Both writes reached the database, and the stalled one has had
	 * time to finish, before the app goes -- so this asserts the order
	 * alone, not the drain the test above covers.
	 */
	{
		gint64 deadline = g_get_monotonic_time() + 30 * G_USEC_PER_SEC;

		while (g_atomic_int_get(&ordered_calls) < 2) {
			g_assert_cmpint(g_get_monotonic_time(), <, deadline);
			g_usleep(10 * 1000);
		}
		g_usleep(1500 * 1000);
	}
	app_fx_drop_app(&fx);
	lc_sqlite_database_test_set_write_hook(NULL);

	db = reopen_database(fx.dir);
	rows = lc_database_query_token_usage(db, NULL, NULL, 0, 100, &error);
	g_assert_no_error(error);
	g_assert_cmpuint(rows->len, ==, 2);
	for (i = 0; i < rows->len; i++) {
		LcDbTokenUsage *row = g_ptr_array_index(rows, i);

		charged += row->cost_usd_micros;
	}
	g_assert_cmpint(charged, ==, 300);
	lc_database_close(db);

	g_clear_object(&fx.sink);
	{
		g_autofree gchar *cmd = g_strdup_printf("rm -rf '%s'", fx.dir);
		g_assert_cmpint(system(cmd), ==, 0);
	}
	g_free(fx.dir);
}

int
main(int argc, char *argv[])
{
	g_test_init(&argc, &argv, NULL);
	/* The stand-in CLI fails the turn the skill message starts. */
	g_log_set_always_fatal(G_LOG_FATAL_MASK | G_LOG_LEVEL_CRITICAL);
	main_thread = g_thread_self();

	g_test_add_func("/db-writes-off-loop/token-usage",
	                test_token_usage_off_loop);
	g_test_add_func("/db-writes-off-loop/skill-run",
	                test_skill_run_off_loop);
	g_test_add_func("/db-writes-off-loop/usage-drained-on-dispose",
	                test_usage_drained_on_dispose);
	g_test_add_func("/db-writes-off-loop/usage-rows-in-order",
	                test_usage_rows_in_order);

	return g_test_run();
}
