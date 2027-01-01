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
#include "core/lc-message-private.h"
#include "db/lc-sqlite-database-private.h"
#include "session/lc-session-private.h"

#include <glib/gstdio.h>
#include <signal.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "fake-cli.h"

static GThread *main_thread;
static gint     hook_hits;        /* atomic */
static gint     hook_on_main;     /* atomic */
static gchar   *hook_what;        /* which write to stall */
static gint     hits_at_send = -1; /* hook_hits as the first reply went out */

/* What app_fx_init() runs an agent on: a CLI that fails, unless a test
 * writes one of its own as <dir>/claude. */
static const gchar *claude_script;

/* More of the configuration, when a test has any. */
static const gchar *extra_config = "";

/* The sink's sends take this long to reach their server. */
static guint send_takes_ms;

/* The sink never says it has closed; what waits for that, until the end. */
static gboolean never_closes;
static GTask *closing;

static gint write_begun;          /* atomic: slow_write() has been entered */

static void
slow_write(const gchar *what)
{
	if (g_strcmp0(what, hook_what) != 0)
		return;
	if (g_thread_self() == main_thread)
		g_atomic_int_set(&hook_on_main, 1);
	g_atomic_int_set(&write_begun, 1);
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
	gboolean   opened;
	gboolean   closed;     /* disconnected: nothing goes out any more */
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

	TEST_SINK_CHANNEL(channel)->opened = TRUE;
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
sink_disconnect_async(
	LcChannel          *channel,
	GCancellable       *cancellable,
	GAsyncReadyCallback callback,
	gpointer            user_data
){
	g_autoptr(GTask) task = g_task_new(channel, cancellable, callback,
	                                   user_data);

	TEST_SINK_CHANNEL(channel)->closed = TRUE;
	if (never_closes) {
		closing = g_steal_pointer(&task);
		return;
	}
	g_task_return_boolean(task, TRUE);
}

static gboolean
sink_disconnect_finish(
	LcChannel     *channel,
	GAsyncResult  *result,
	GError       **error
){
	(void)channel;
	return g_task_propagate_boolean(G_TASK(result), error);
}

/* The server has it, or had the connection taken away before. */
static gboolean
sink_send_arrives(gpointer data)
{
	GTask *task = data;
	TestSinkChannel *self = TEST_SINK_CHANNEL(g_task_get_source_object(task));

	if (self->closed) {
		g_task_return_new_error(task, G_IO_ERROR, G_IO_ERROR_CLOSED,
		                        "closed");
		return G_SOURCE_REMOVE;
	}
	g_ptr_array_add(self->sent, g_strdup(g_task_get_task_data(task)));
	g_task_return_boolean(task, TRUE);
	return G_SOURCE_REMOVE;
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

	if (self->closed) {
		g_task_return_new_error(task, G_IO_ERROR, G_IO_ERROR_CLOSED,
		                        "closed");
		return;
	}
	if (hits_at_send < 0)
		hits_at_send = g_atomic_int_get(&hook_hits);
	if (send_takes_ms > 0) {
		g_task_set_task_data(task,
			g_strdup(lc_outbound_message_get_body(msg)), g_free);
		g_timeout_add_full(G_PRIORITY_DEFAULT, send_takes_ms,
		                   sink_send_arrives, g_object_ref(task),
		                   g_object_unref);
		return;
	}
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
	iface->disconnect_async    = sink_disconnect_async;
	iface->disconnect_finish   = sink_disconnect_finish;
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

/* Called with a new embedded app, before it is started. */
static void (*app_made_hook)(AppFx *fx);

/* An app on SQLite with one skill triggered by "deploy", not started. */
static void
app_fx_make(AppFx *fx, gboolean embedded)
{
	g_autofree gchar *config_path = NULL;
	g_autofree gchar *config = NULL;
	g_autofree gchar *skills = NULL;
	g_autofree gchar *skill = NULL;

	fx->dir = g_dir_make_tmp("lc-dbwrite-XXXXXX", NULL);
	skills = g_build_filename(fx->dir, "skills", NULL);
	g_assert_cmpint(g_mkdir_with_parents(skills, 0700), ==, 0);
	skill = g_build_filename(skills, "deploy.md", NULL);
	g_assert_true(g_file_set_contents(skill,
		"---\nname: deploy\ntriggers:\n  - deploy\n---\nDeploy carefully.\n",
		-1, NULL));
	fake_cli_install(fx->dir, "GROK_PATH", "grok");
	if (claude_script != NULL) {
		g_autofree gchar *cli = g_build_filename(fx->dir, "claude", NULL);

		g_assert_true(g_file_set_contents(cli, claude_script, -1, NULL));
		g_assert_cmpint(g_chmod(cli, 0700), ==, 0);
		g_setenv("CLAUDE_CODE_PATH", cli, TRUE);
	}

	config_path = g_build_filename(fx->dir, "config.yaml", NULL);
	config = g_strdup_printf(
		"agent:\n"
		"  name: dbwrite\n"
		"  workspace: %s\n"
		"  skills_dir: %s\n"
		"ai:\n"
		"  provider: %s\n"
		"  model: %s\n"
		"session:\n"
		"  persist_dir: %s/state\n%s",
		fx->dir, skills,
		claude_script != NULL ? "claude-code" : "grok-build",
		claude_script != NULL ? "sonnet" : "grok-4.7", fx->dir, extra_config);
	g_assert_true(g_file_set_contents(config_path, config, -1, NULL));

	fx->app = embedded ? lc_app_new_embedded(config_path, NULL, NULL)
	                   : lc_app_new(config_path);
	fx->sink = g_object_new(TEST_TYPE_SINK_CHANNEL, NULL);
}

/* The same, embedded and started. */
static void
app_fx_init(AppFx *fx)
{
	g_autoptr(GError) error = NULL;

	app_fx_make(fx, TRUE);
	g_assert_true(lc_app_start_embedded(fx->app, &error));
	g_assert_no_error(error);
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

/* Runs the loop until @done(@data) or thirty seconds have passed. */
static void
run_until(gboolean (*done)(gpointer), gpointer data)
{
	gint64 end = g_get_monotonic_time() + 30 * G_USEC_PER_SEC;

	while (!done(data)) {
		g_assert_cmpint(g_get_monotonic_time(), <, end);
		g_main_context_iteration(NULL, FALSE);
		g_usleep(2000);
	}
}

static gboolean
sink_has_two(gpointer data)
{
	return TEST_SINK_CHANNEL(data)->sent->len >= 2;
}

static gboolean
file_is_there(gpointer data)
{
	return g_file_test(data, G_FILE_TEST_EXISTS);
}

static void
say(AppFx *fx, const gchar *body)
{
	LcInboundMessage *msg = lc_inbound_message_new("sink", "someone",
		"Someone", "room", NULL, body, 0);

	g_signal_emit_by_name(fx->sink, "message-received", msg);
	lc_inbound_message_free(msg);
}

/*
 * A turn is answered after its usage row is written, however slow the
 * write (VENTURE #1034): a host that reads the rows as the reply arrives
 * charged the turn's spend to the next one.  And the next message still
 * gets its own turn.
 */
static void
test_reply_waits_for_usage(void)
{
	AppFx fx = { NULL, NULL, NULL };

	claude_script =
		"#!/bin/sh\ncat > /dev/null\n"
		"echo '{\"type\":\"result\",\"subtype\":\"success\","
		"\"is_error\":false,\"result\":\"done\",\"session_id\":\"s-1\","
		"\"total_cost_usd\":0.01,"
		"\"usage\":{\"input_tokens\":10,\"output_tokens\":5}}'\n";
	app_fx_init(&fx);
	g_atomic_int_set(&hook_hits, 0);
	hits_at_send = -1;
	hook_what = g_strdup("token_usage");
	lc_sqlite_database_test_set_write_hook(slow_write);

	say(&fx, "one");
	say(&fx, "two");
	run_until(sink_has_two, fx.sink);
	g_assert_cmpint(hits_at_send, ==, 1);
	g_assert_cmpint(g_atomic_int_get(&hook_hits), ==, 2);
	g_assert_cmpstr(g_ptr_array_index(fx.sink->sent, 0), ==, "done");

	lc_sqlite_database_test_set_write_hook(NULL);
	g_clear_pointer(&hook_what, g_free);
	app_fx_clear(&fx);
	claude_script = NULL;
}

static gboolean
pid_in_file_is_gone(const gchar *path)
{
	g_autofree gchar *text = NULL;
	g_autofree gchar *proc = NULL;

	g_assert_true(g_file_get_contents(path, &text, NULL, NULL));
	proc = g_strdup_printf("/proc/%d", atoi(text));
	return !g_file_test(proc, G_FILE_TEST_EXISTS);
}

/*
 * When lc_app_stop_embedded() returns, the CLI of the turn that was
 * running and what it started are gone, and the message that waited behind
 * it never runs.  Both went on for as long as they liked, beside whatever
 * the host started next in the same workspace.
 */
static void
test_stop_ends_the_turn(void)
{
	AppFx fx = { NULL, NULL, NULL };
	g_autofree gchar *cli_pid = NULL;
	g_autofree gchar *child_pid = NULL;
	g_autofree gchar *runs_path = NULL;
	g_autofree gchar *runs = NULL;
	g_autofree gchar *cmd = NULL;
	gint64 t0;
	guint i;

	claude_script =
		"#!/bin/sh\nd=$(dirname \"$0\")\necho run >> \"$d/runs\"\n"
		"echo $$ > \"$d/cli\"\nsleep 120 &\n"
		"echo $! > \"$d/child.tmp\"\nmv \"$d/child.tmp\" \"$d/child\"\n"
		"wait\n";
	app_fx_init(&fx);
	cli_pid = g_build_filename(fx.dir, "cli", NULL);
	child_pid = g_build_filename(fx.dir, "child", NULL);
	runs_path = g_build_filename(fx.dir, "runs", NULL);

	say(&fx, "one");
	say(&fx, "two");
	run_until(file_is_there, child_pid);

	lc_channel_manager_unregister(lc_app_get_channel_manager(fx.app),
	                              "sink");
	t0 = g_get_monotonic_time();
	lc_app_stop_embedded(fx.app);
	g_assert_cmpint(g_get_monotonic_time() - t0, <, 5 * G_USEC_PER_SEC);
	g_assert_true(pid_in_file_is_gone(cli_pid));
	/* Killed with it; init may take a moment to reap what it adopts. */
	for (i = 0; i < 300 && !pid_in_file_is_gone(child_pid); i++)
		g_usleep(10 * 1000);
	g_assert_true(pid_in_file_is_gone(child_pid));

	for (i = 0; i < 100; i++) {
		g_main_context_iteration(NULL, FALSE);
		g_usleep(3000);
	}
	g_assert_true(g_file_get_contents(runs_path, &runs, NULL, NULL));
	g_assert_cmpstr(runs, ==, "run\n");

	g_clear_object(&fx.app);
	g_clear_object(&fx.sink);
	cmd = g_strdup_printf("rm -rf '%s'", fx.dir);
	g_assert_cmpint(system(cmd), ==, 0);
	g_free(fx.dir);
	claude_script = NULL;
}

/* What a turn answers "done" with, usage and all. */
#define ANSWERING_CLI \
	"#!/bin/sh\ncat > /dev/null\n" \
	"echo '{\"type\":\"result\",\"subtype\":\"success\"," \
	"\"is_error\":false,\"result\":\"done\",\"session_id\":\"s-1\"," \
	"\"total_cost_usd\":0.01," \
	"\"usage\":{\"input_tokens\":10,\"output_tokens\":5}}'\n"

/* One that says it is there and stays. */
#define STAYING_CLI \
	"#!/bin/sh\nd=$(dirname \"$0\")\necho run >> \"$d/runs\"\n" \
	"echo $$ > \"$d/cli.tmp\"\nmv \"$d/cli.tmp\" \"$d/cli\"\n" \
	"exec sleep 120\n"

static gboolean
flag_is_up(gpointer data)
{
	return g_atomic_int_get((gint *)data) != 0;
}

/* Runs the loop for @ms. */
static void
run_for(guint ms)
{
	gint64 end = g_get_monotonic_time() + (gint64)ms * 1000;

	while (g_get_monotonic_time() < end) {
		g_main_context_iteration(NULL, FALSE);
		g_usleep(2000);
	}
}

/* The fixture's directory and what is left of the fixture. */
static void
app_fx_remove(AppFx *fx)
{
	g_autofree gchar *cmd = g_strdup_printf("rm -rf '%s'", fx->dir);

	g_clear_object(&fx->app);
	g_clear_object(&fx->sink);
	g_assert_cmpint(system(cmd), ==, 0);
	g_free(fx->dir);
	claude_script = NULL;
	extra_config = "";
	send_takes_ms = 0;
	app_made_hook = NULL;
}

static void
stall_usage(gboolean on)
{
	g_atomic_int_set(&write_begun, 0);
	g_atomic_int_set(&hook_hits, 0);
	g_clear_pointer(&hook_what, g_free);
	if (on)
		hook_what = g_strdup("token_usage");
	lc_sqlite_database_test_set_write_hook(on ? slow_write : NULL);
}

/* The one row of the turn is in the file after the app has gone. */
static void
assert_one_usage_row(AppFx *fx)
{
	g_autoptr(LcDatabase) db = reopen_database(fx->dir);
	g_autoptr(GPtrArray) rows = NULL;

	rows = lc_database_query_token_usage(db, NULL, NULL, 0, 100, NULL);
	g_assert_nonnull(rows);
	g_assert_cmpuint(rows->len, ==, 1);
	lc_database_close(db);
}

/*
 * A turn that has its answer and waits for its usage row is answered by a
 * stop, before the channels close.  The stop cancelled it like a turn
 * that was running, and the answer was lost.  Also when somebody
 * reset its session meanwhile (@data).
 */
static void
test_stop_answers_held_turn(gconstpointer data)
{
	AppFx fx = { NULL, NULL, NULL };
	LcSessionManager *manager;

	claude_script = ANSWERING_CLI;
	app_fx_init(&fx);
	stall_usage(TRUE);

	say(&fx, "one");
	run_until(flag_is_up, &write_begun);
	g_assert_cmpuint(fx.sink->sent->len, ==, 0);
	manager = lc_app_get_session_manager(fx.app);
	if (GPOINTER_TO_INT(data))
		lc_session_manager_remove(manager, "sink:room:someone");
	lc_app_stop_embedded(fx.app);
	g_assert_cmpuint(fx.sink->sent->len, ==, 1);
	g_assert_cmpstr(g_ptr_array_index(fx.sink->sent, 0), ==, "done");
	run_for(100);
	g_assert_true(fx.sink->closed);
	g_assert_cmpuint(fx.sink->sent->len, ==, 1);

	g_clear_object(&fx.app);
	stall_usage(FALSE);
	assert_one_usage_row(&fx);
	app_fx_remove(&fx);
}

typedef struct {
	AppFx *fx;
	guint  step;
	gint64 told;         /* when SIGTERM was sent */
} QuitRun;

/* From inside lc_app_run(): a message, and SIGTERM once its row is being
 * written. */
static gboolean
quit_run_step(gpointer data)
{
	QuitRun *run = data;

	if (run->step == 0) {
		g_assert_true(lc_channel_manager_register(
			lc_app_get_channel_manager(run->fx->app),
			LC_CHANNEL(run->fx->sink)));
		say(run->fx, "one");
		run->step = 1;
	} else if (g_atomic_int_get(&write_begun)) {
		g_assert_cmpuint(run->fx->sink->sent->len, ==, 0);
		run->told = g_get_monotonic_time();
		kill(getpid(), SIGTERM);
		return G_SOURCE_REMOVE;
	}
	return G_SOURCE_CONTINUE;
}

/* The same for a libreclaw of its own that gets SIGTERM, and with a server
 * that takes @data ms to have the answer: it is waited for. */
static void
test_sigterm_answers_held_turn(gconstpointer data)
{
	AppFx fx = { NULL, NULL, NULL };
	QuitRun run = { &fx, 0, 0 };

	claude_script = ANSWERING_CLI;
	send_takes_ms = GPOINTER_TO_UINT(data);
	app_fx_make(&fx, FALSE);
	stall_usage(TRUE);

	g_timeout_add(10, quit_run_step, &run);
	g_assert_cmpint(lc_app_run(fx.app), ==, 0);
	g_assert_cmpuint(fx.sink->sent->len, ==, 1);
	g_assert_cmpstr(g_ptr_array_index(fx.sink->sent, 0), ==, "done");
	g_assert_true(fx.sink->closed);

	g_clear_object(&fx.app);
	stall_usage(FALSE);
	assert_one_usage_row(&fx);
	app_fx_remove(&fx);
}

/*
 * A turn that is still in a hook ends with the stop: the hook and what it
 * started are killed, and no CLI is started after it.  The hook ran on for
 * its two minutes, and the stop gave up on it after five seconds.
 */
static void
test_stop_ends_a_hook(gconstpointer data)
{
	AppFx fx = { NULL, NULL, NULL };
	g_autofree gchar *config = NULL;
	g_autofree gchar *at_hook = NULL;
	g_autofree gchar *child = NULL;
	g_autofree gchar *runs = NULL;
	gint64 t0;
	guint i;

	config = g_strdup_printf(
		"hooks:\n  enabled: true\n  %s:\n"
		"    - 'cd \"$(dirname \"$CLAUDE_CODE_PATH\")\"; sleep 120 & "
		"echo $! > c; mv c child; echo $$ > h; mv h hook; wait'\n"
		"    - 'cd \"$(dirname \"$CLAUDE_CODE_PATH\")\"; echo > runs'\n",
		(const gchar *)data);
	extra_config = config;
	claude_script = STAYING_CLI;
	app_fx_init(&fx);
	at_hook = g_build_filename(fx.dir, "hook", NULL);
	child = g_build_filename(fx.dir, "child", NULL);
	runs = g_build_filename(fx.dir, "runs", NULL);

	say(&fx, "one");
	run_until(file_is_there, at_hook);
	t0 = g_get_monotonic_time();
	lc_app_stop_embedded(fx.app);
	g_assert_cmpint(g_get_monotonic_time() - t0, <, 4 * G_USEC_PER_SEC);
	g_assert_true(pid_in_file_is_gone(at_hook));
	for (i = 0; i < 300 && !pid_in_file_is_gone(child); i++)
		g_usleep(10 * 1000);
	g_assert_true(pid_in_file_is_gone(child));
	run_for(200);
	g_assert_false(g_file_test(runs, G_FILE_TEST_EXISTS));
	app_fx_remove(&fx);
}

/* A server that never answers costs the exit its bound, no more. */
static void
test_sigterm_send_hangs(void)
{
	AppFx fx = { NULL, NULL, NULL };
	QuitRun run = { &fx, 0, 0 };
	gint64 t0;

	claude_script = ANSWERING_CLI;
	send_takes_ms = 60 * 1000;
	app_fx_make(&fx, FALSE);
	stall_usage(TRUE);

	g_timeout_add(10, quit_run_step, &run);
	t0 = g_get_monotonic_time();
	g_assert_cmpint(lc_app_run(fx.app), ==, 0);
	g_assert_cmpint(g_get_monotonic_time() - t0, <, 20 * G_USEC_PER_SEC);
	g_assert_cmpuint(fx.sink->sent->len, ==, 0);
	g_assert_true(fx.sink->closed);
	stall_usage(FALSE);
	app_fx_remove(&fx);
}

/* Told to let go of what is waiting for the sink to close. */
static void
sink_let_go(void)
{
	never_closes = FALSE;
	g_assert_nonnull(closing);
	g_task_return_boolean(closing, TRUE);
	g_clear_object(&closing);
	run_for(20);
}

/*
 * A stop is over before a supervisor's 5 seconds are, whatever a channel
 * does: here neither the send nor the close ever ends.
 */
static void
test_sigterm_never_closes(void)
{
	AppFx fx = { NULL, NULL, NULL };
	QuitRun run = { &fx, 0, 0 };

	claude_script = ANSWERING_CLI;
	send_takes_ms = 60 * 1000;
	never_closes = TRUE;
	app_fx_make(&fx, FALSE);
	stall_usage(TRUE);

	g_timeout_add(10, quit_run_step, &run);
	g_assert_cmpint(lc_app_run(fx.app), ==, 0);
	g_assert_cmpint(g_get_monotonic_time() - run.told, <, 4700 * 1000);
	g_assert_true(fx.sink->closed);
	stall_usage(FALSE);
	sink_let_go();
	app_fx_remove(&fx);
}

/*
 * A hook of a message that is not a turn yet ends with the stop as well,
 * with what it started in a session of its own, and the message goes no
 * further.  It ran on for its two minutes.
 */
static void
stop_ends_receive_hook(const gchar *point)
{
	AppFx fx = { NULL, NULL, NULL };
	g_autofree gchar *config = NULL;
	g_autofree gchar *at_hook = NULL;
	g_autofree gchar *child = NULL;
	g_autofree gchar *cli = NULL;
	guint i;

	config = g_strdup_printf(
		"hooks:\n  enabled: true\n  %s:\n"
		"    - 'cd \"$(dirname \"$CLAUDE_CODE_PATH\")\"; "
		"setsid sh -c \"echo \\$\\$ > c; mv c child; sleep 120\" & "
		"echo $$ > h; mv h hook; wait'\n", point);
	extra_config = config;
	claude_script = STAYING_CLI;
	app_fx_init(&fx);
	at_hook = g_build_filename(fx.dir, "hook", NULL);
	child = g_build_filename(fx.dir, "child", NULL);
	cli = g_build_filename(fx.dir, "cli", NULL);

	say(&fx, "one");
	run_until(file_is_there, at_hook);
	run_until(file_is_there, child);
	lc_app_stop_embedded(fx.app);
	for (i = 0; i < 300 && !(pid_in_file_is_gone(at_hook) &&
	                         pid_in_file_is_gone(child)); i++)
		run_for(10);
	g_assert_true(pid_in_file_is_gone(at_hook));
	g_assert_true(pid_in_file_is_gone(child));
	run_for(200);
	g_assert_false(g_file_test(cli, G_FILE_TEST_EXISTS));
	app_fx_remove(&fx);
}

static void
test_stop_ends_pre_receive(void)
{
	stop_ends_receive_hook("pre_receive");
}

static void
test_stop_ends_post_receive(void)
{
	stop_ends_receive_hook("post_receive");
}

/* ---- lc_app_stop_embedded_async() ---- */

static GMutex   gate_lock;
static GCond    gate_cond;
static gboolean gate_open;

/* On a turn's worker, as it ends. */
static void
gate_wait(void)
{
	g_mutex_lock(&gate_lock);
	while (!gate_open)
		g_cond_wait(&gate_cond, &gate_lock);
	g_mutex_unlock(&gate_lock);
}

/* No turn's worker ends until the gate opens: a stop has something to
 * wait for. */
static void
gate_set(gboolean open)
{
	g_mutex_lock(&gate_lock);
	gate_open = open;
	g_cond_broadcast(&gate_cond);
	g_mutex_unlock(&gate_lock);
	lc_session_test_set_worker_hook(open ? NULL : gate_wait);
}

typedef struct {
	guint    calls;
	gboolean ok;
	GError  *error;
} Stopped;

static void
on_stopped(GObject *source, GAsyncResult *result, gpointer data)
{
	Stopped *stopped = data;

	stopped->calls++;
	stopped->ok = lc_app_stop_embedded_finish(LC_APP(source), result,
	                                          &stopped->error);
}

static gboolean
is_stopped(gpointer data)
{
	return ((Stopped *)data)->calls > 0;
}

/*
 * The stop that does not wait: the host's loop goes on while a turn is
 * still ending, a second stop joins the first, the app is not started
 * again meanwhile or afterwards, and it completes when the turn is gone.
 */
static void
test_stop_async(void)
{
	AppFx fx = { NULL, NULL, NULL };
	Stopped one = { 0, FALSE, NULL };
	Stopped two = { 0, FALSE, NULL };
	Stopped three = { 0, FALSE, NULL };
	Heartbeat hb = { 0, 0 };
	g_autofree gchar *cli = NULL;
	g_autoptr(GError) error = NULL;
	guint beat;

	claude_script = STAYING_CLI;
	app_fx_init(&fx);
	cli = g_build_filename(fx.dir, "cli", NULL);
	gate_set(FALSE);
	say(&fx, "one");
	run_until(file_is_there, cli);

	hb.last = g_get_monotonic_time();
	beat = g_timeout_add(20, heartbeat_tick, &hb);
	lc_app_stop_embedded_async(fx.app, on_stopped, &one);
	lc_app_stop_embedded_async(fx.app, on_stopped, &two);
	run_for(1500);
	g_assert_cmpuint(one.calls, ==, 0);
	g_assert_cmpint(hb.max_gap, <, 1000 * 1000);
	g_assert_false(fx.sink->closed);
	g_assert_false(lc_app_start_embedded(fx.app, &error));
	g_assert_error(error, G_IO_ERROR, G_IO_ERROR_PENDING);
	g_clear_error(&error);

	gate_set(TRUE);
	run_until(is_stopped, &one);
	run_until(is_stopped, &two);
	g_source_remove(beat);
	g_assert_no_error(one.error);
	g_assert_true(one.ok);
	g_assert_true(two.ok);
	g_assert_true(fx.sink->closed);
	g_assert_false(lc_app_start_embedded(fx.app, &error));
	g_assert_error(error, G_IO_ERROR, G_IO_ERROR_CLOSED);

	/* Stopped is stopped: at once, whichever is asked. */
	lc_app_stop_embedded(fx.app);
	lc_app_stop_embedded_async(fx.app, on_stopped, &three);
	run_until(is_stopped, &three);
	g_assert_true(three.ok);
	run_for(50);
	g_assert_cmpuint(one.calls + two.calls + three.calls, ==, 3);
	app_fx_remove(&fx);
}

/* So does one that takes most of the four seconds: the stop once gave up on
 * it after two and a half, to have the rest for closing. */
static void
test_stop_async_slow_send(void)
{
	AppFx fx = { NULL, NULL, NULL };
	Stopped one = { 0, FALSE, NULL };
	gint64 t0;

	claude_script = ANSWERING_CLI;
	send_takes_ms = 3200;
	app_fx_init(&fx);
	stall_usage(TRUE);
	say(&fx, "one");
	run_until(flag_is_up, &write_begun);
	t0 = g_get_monotonic_time();
	lc_app_stop_embedded_async(fx.app, on_stopped, &one);
	run_until(is_stopped, &one);
	g_assert_cmpint(g_get_monotonic_time() - t0, <, 4700 * 1000);
	g_assert_no_error(one.error);
	g_assert_cmpuint(fx.sink->sent->len, ==, 1);
	g_assert_true(fx.sink->closed);
	stall_usage(FALSE);
	app_fx_remove(&fx);
}

/* A blocking stop that joins a waiting one waits for no send. */
static void
test_stop_joins_waiting(void)
{
	AppFx fx = { NULL, NULL, NULL };
	Stopped one = { 0, FALSE, NULL };
	gint64 t0;

	claude_script = ANSWERING_CLI;
	send_takes_ms = 60 * 1000;
	app_fx_init(&fx);
	stall_usage(TRUE);
	say(&fx, "one");
	run_until(flag_is_up, &write_begun);
	lc_app_stop_embedded_async(fx.app, on_stopped, &one);
	run_for(500);
	g_assert_false(fx.sink->closed);
	g_assert_cmpuint(one.calls, ==, 0);
	t0 = g_get_monotonic_time();
	lc_app_stop_embedded(fx.app);
	g_assert_cmpint(g_get_monotonic_time() - t0, <, 1000 * 1000);
	g_assert_true(fx.sink->closed);
	run_until(is_stopped, &one);
	g_assert_true(one.ok);
	stall_usage(FALSE);
	app_fx_remove(&fx);
}

/* What test_sigterm_never_closes() asks, of an embedded one. */
static void
test_stop_async_never_closes(void)
{
	AppFx fx = { NULL, NULL, NULL };
	Stopped one = { 0, FALSE, NULL };
	gint64 t0;

	claude_script = ANSWERING_CLI;
	never_closes = TRUE;
	app_fx_init(&fx);

	t0 = g_get_monotonic_time();
	lc_app_stop_embedded_async(fx.app, on_stopped, &one);
	g_clear_object(&fx.app);
	run_until(is_stopped, &one);
	g_assert_cmpint(g_get_monotonic_time() - t0, <, 4700 * 1000);
	g_assert_true(one.ok);
	g_assert_no_error(one.error);
	g_assert_true(fx.sink->closed);
	sink_let_go();
	app_fx_remove(&fx);
}

/*
 * A turn that does not end costs the stop its four seconds and no more,
 * and the caller is told.  The app lives until then without the host.
 */
static void
test_stop_async_deadline(void)
{
	AppFx fx = { NULL, NULL, NULL };
	Stopped one = { 0, FALSE, NULL };
	g_autofree gchar *cli = NULL;
	gint64 t0;

	claude_script = STAYING_CLI;
	app_fx_init(&fx);
	cli = g_build_filename(fx.dir, "cli", NULL);
	gate_set(FALSE);
	say(&fx, "one");
	run_until(file_is_there, cli);

	t0 = g_get_monotonic_time();
	lc_app_stop_embedded_async(fx.app, on_stopped, &one);
	g_clear_object(&fx.app);
	run_until(is_stopped, &one);
	g_assert_cmpint(g_get_monotonic_time() - t0, >=, 3900 * 1000);
	g_assert_cmpint(g_get_monotonic_time() - t0, <, 15 * G_USEC_PER_SEC);
	g_assert_false(one.ok);
	g_assert_error(one.error, G_IO_ERROR, G_IO_ERROR_TIMED_OUT);
	g_assert_true(fx.sink->closed);
	g_clear_error(&one.error);

	gate_set(TRUE);
	run_for(200);
	app_fx_remove(&fx);
}

/* An answer on its way arrives before the channel is closed, and the loop
 * goes on meanwhile. */
static void
test_stop_async_waits_for_send(void)
{
	AppFx fx = { NULL, NULL, NULL };
	Stopped one = { 0, FALSE, NULL };

	claude_script = ANSWERING_CLI;
	send_takes_ms = 700;
	app_fx_init(&fx);
	stall_usage(TRUE);
	say(&fx, "one");
	run_until(flag_is_up, &write_begun);
	lc_app_stop_embedded_async(fx.app, on_stopped, &one);
	run_until(is_stopped, &one);
	g_assert_no_error(one.error);
	g_assert_cmpuint(fx.sink->sent->len, ==, 1);
	g_assert_true(fx.sink->closed);
	stall_usage(FALSE);
	app_fx_remove(&fx);
}

/*
 * While an app is being stopped, another on its configuration is refused,
 * by whatever path the file is named, and is started once it is gone.
 */
static void
test_one_app_on_a_config(void)
{
	AppFx fx = { NULL, NULL, NULL };
	Stopped one = { 0, FALSE, NULL };
	g_autofree gchar *cli = NULL;
	g_autofree gchar *config = NULL;
	g_autofree gchar *other = NULL;
	g_autoptr(LcApp) next = NULL;
	g_autoptr(GError) error = NULL;

	claude_script = STAYING_CLI;
	app_fx_init(&fx);
	cli = g_build_filename(fx.dir, "cli", NULL);
	config = g_build_filename(fx.dir, "config.yaml", NULL);
	other = g_build_filename(fx.dir, "link.yaml", NULL);
	g_assert_cmpint(symlink(config, other), ==, 0);
	gate_set(FALSE);
	say(&fx, "one");
	run_until(file_is_there, cli);

	lc_app_stop_embedded_async(fx.app, on_stopped, &one);
	next = lc_app_new_embedded(other, NULL, NULL);
	g_assert_false(lc_app_start_embedded(next, &error));
	g_assert_error(error, G_IO_ERROR, G_IO_ERROR_PENDING);
	g_clear_error(&error);

	gate_set(TRUE);
	run_until(is_stopped, &one);
	g_assert_true(lc_app_start_embedded(next, &error));
	g_assert_no_error(error);
	lc_app_stop_embedded(next);
	/* It saves once more when it goes, into the fixture's directory. */
	g_clear_object(&next);
	app_fx_remove(&fx);
}

/* The blocking form while the other is pending finishes that one. */
static void
test_stop_sync_during_async(void)
{
	AppFx fx = { NULL, NULL, NULL };
	Stopped one = { 0, FALSE, NULL };
	g_autofree gchar *cli = NULL;

	claude_script = STAYING_CLI;
	app_fx_init(&fx);
	cli = g_build_filename(fx.dir, "cli", NULL);
	say(&fx, "one");
	run_until(file_is_there, cli);
	lc_app_stop_embedded_async(fx.app, on_stopped, &one);
	lc_app_stop_embedded(fx.app);
	g_assert_true(pid_in_file_is_gone(cli));
	g_assert_cmpuint(one.calls, ==, 0);
	run_until(is_stopped, &one);
	g_assert_true(one.ok);
	run_for(100);
	g_assert_cmpuint(one.calls, ==, 1);
	app_fx_remove(&fx);
}

static gboolean
sink_is_open(gpointer data)
{
	return TEST_SINK_CHANNEL(data)->opened;
}

/* How many messages the next run would take up again. */
static guint
messages_left(AppFx *fx)
{
	g_autoptr(LcDatabase) db = reopen_database(fx->dir);
	g_autoptr(LcMessageTracker) tracker = NULL;
	g_autofree gchar *state = g_build_filename(fx->dir, "state", NULL);
	g_autoptr(GError) error = NULL;
	guint count;

	tracker = lc_message_tracker_new(state);
	lc_message_tracker_set_database(tracker, db);
	g_assert_true(lc_message_tracker_load(tracker, &error));
	g_assert_no_error(error);
	count = lc_message_tracker_get_count(tracker);
	g_clear_object(&tracker);
	lc_database_close(db);
	return count;
}

/*
 * A stop leaves the message it cut off, and the one that waited, for the
 * next run (track_messages).  A message a person stopped with !stop is
 * done with, even when the app stops before that turn has ended.
 */
static void
test_stop_keeps_tracked(gconstpointer data)
{
	AppFx fx = { NULL, NULL, NULL };
	gboolean person = GPOINTER_TO_INT(data);
	g_autofree gchar *cli = NULL;

	extra_config =
		"  command_allowed_users:\n    - someone\n"
		"channels:\n  sink:\n    track_messages: true\n";
	claude_script = STAYING_CLI;
	app_fx_init(&fx);
	cli = g_build_filename(fx.dir, "cli", NULL);
	/* Connecting takes up what the run before left, once. */
	run_until(sink_is_open, fx.sink);
	run_for(200);
	say(&fx, "one");
	say(&fx, "two");
	run_until(file_is_there, cli);
	if (person) {
		say(&fx, "!stop");
		g_assert_cmpuint(fx.sink->sent->len, ==, 1);
		g_assert_cmpstr(g_ptr_array_index(fx.sink->sent, 0), ==,
		                "Stopped.");
	}
	lc_app_stop_embedded(fx.app);
	run_for(300);
	g_clear_object(&fx.app);
	g_assert_cmpuint(messages_left(&fx), ==, person ? 1 : 2);
	app_fx_remove(&fx);
}

/* A turn that takes a message up again is no different: stopped too, it
 * is taken up a third time. */
static void
test_stop_keeps_resumed(void)
{
	AppFx fx = { NULL, NULL, NULL };
	g_autoptr(LcMessageTracker) tracker = NULL;
	g_autofree gchar *config = NULL;
	g_autofree gchar *state = NULL;
	g_autofree gchar *cli = NULL;
	g_autoptr(GError) error = NULL;

	extra_config = "channels:\n  sink:\n    track_messages: true\n";
	claude_script = STAYING_CLI;
	app_fx_make(&fx, TRUE);
	cli = g_build_filename(fx.dir, "cli", NULL);
	state = g_build_filename(fx.dir, "state", NULL);
	g_assert_cmpint(g_mkdir_with_parents(state, 0700), ==, 0);
	{
		g_autofree gchar *path =
			g_build_filename(state, "libreclaw.db", NULL);
		g_autoptr(LcDatabase) db =
			LC_DATABASE(lc_sqlite_database_new());

		g_assert_true(lc_database_open(db, path, &error));
		tracker = lc_message_tracker_new(state);
		lc_message_tracker_set_database(tracker, db);
		{
		    gchar *owned_id = lc_message_tracker_add_turn(tracker,
			"sink:room:someone", "s-1", "sink", "room", "someone",
			"one", TRUE, FALSE, NULL, NULL, NULL, NULL, NULL);
		    g_assert_nonnull(owned_id);
		    g_free(owned_id);
		}

		g_clear_object(&tracker);
		lc_database_close(db);
	}
	g_assert_true(lc_app_start_embedded(fx.app, &error));
	g_assert_no_error(error);
	g_assert_true(lc_channel_manager_register(
		lc_app_get_channel_manager(fx.app), LC_CHANNEL(fx.sink)));

	run_until(file_is_there, cli);
	lc_app_stop_embedded(fx.app);
	run_for(300);
	g_clear_object(&fx.app);
	g_assert_cmpuint(messages_left(&fx), ==, 1);
	app_fx_remove(&fx);
}

/*
 * Records each invocation's stdin as prompt-0, prompt-1, ... then answers.
 * The number is how many times the CLI was actually given a turn.
 */
#define RECORDING_CLI \
	"#!/bin/sh\n" \
	"d=$(dirname \"$0\")\n" \
	"n=0\n" \
	"while [ -e \"$d/prompt-$n\" ]; do n=$((n+1)); done\n" \
	"cat > \"$d/prompt-$n.tmp\"\n" \
	"mv \"$d/prompt-$n.tmp\" \"$d/prompt-$n\"\n" \
	"echo '{\"type\":\"result\",\"subtype\":\"success\"," \
	"\"is_error\":false,\"result\":\"done\",\"session_id\":\"s-1\"," \
	"\"total_cost_usd\":0.01," \
	"\"usage\":{\"input_tokens\":10,\"output_tokens\":5}}'\n"

/* Stays, after keeping the one prompt it was given. */
#define STAYING_RECORD_CLI \
	"#!/bin/sh\n" \
	"d=$(dirname \"$0\")\n" \
	"cat > \"$d/prompt-stay.tmp\"\n" \
	"mv \"$d/prompt-stay.tmp\" \"$d/prompt-stay\"\n" \
	"echo $$ > \"$d/cli.tmp\"\n" \
	"mv \"$d/cli.tmp\" \"$d/cli\"\n" \
	"exec sleep 120\n"

/* Over this, the text is not kept. */
#define RESUME_BODY_MAX (LC_MESSAGE_TRACKER_BODY_MAX)

static gboolean
file_contains(const gchar *path, const gchar *needle)
{
	gchar *text = NULL;
	gboolean found;

	if (!g_file_get_contents(path, &text, NULL, NULL))
		return FALSE;
	found = strstr(text, needle) != NULL;
	g_free(text);
	return found;
}

static gboolean
sink_asked_again(gpointer data)
{
	TestSinkChannel *sink = data;
	guint i;

	for (i = 0; i < sink->sent->len; i++) {
		const gchar *body = g_ptr_array_index(sink->sent, i);

		if (body != NULL && strstr(body, "Please send it again") != NULL)
			return TRUE;
	}
	return FALSE;
}

static gboolean
sink_said_done(gpointer data)
{
	TestSinkChannel *sink = data;
	guint i;

	for (i = 0; i < sink->sent->len; i++) {
		if (g_strcmp0(g_ptr_array_index(sink->sent, i), "done") == 0)
			return TRUE;
	}
	return FALSE;
}

typedef struct {
	TestSinkChannel *sink;
	const gchar     *path;
} PromptOrNotice;

/* The CLI was given something, or the room was asked to send it again. */
static gboolean
prompt_or_notice(gpointer data)
{
	PromptOrNotice *wait = data;

	if (wait->path != NULL && g_file_test(wait->path, G_FILE_TEST_EXISTS))
		return TRUE;
	return sink_asked_again(wait->sink);
}

static void
write_claude(AppFx *fx, const gchar *script)
{
	gchar *cli = g_build_filename(fx->dir, "claude", NULL);

	g_assert_true(g_file_set_contents(cli, script, -1, NULL));
	g_assert_cmpint(g_chmod(cli, 0700), ==, 0);
	g_free(cli);
}

static void
sink_reopen(TestSinkChannel *sink)
{
	sink->closed = FALSE;
	sink->opened = FALSE;
	g_ptr_array_set_size(sink->sent, 0);
}

/* Another run on the same directory, same sink. */
static void
app_fx_restart(AppFx *fx)
{
	g_autoptr(GError) error = NULL;
	gchar *config_path;

	g_clear_object(&fx->app);
	sink_reopen(fx->sink);
	config_path = g_build_filename(fx->dir, "config.yaml", NULL);
	fx->app = lc_app_new_embedded(config_path, NULL, NULL);
	g_free(config_path);
	g_assert_true(lc_app_start_embedded(fx->app, &error));
	g_assert_no_error(error);
	/* After start the session manager exists, and before the sink is
	 * registered no resumed turn has created a session. */
	if (app_made_hook != NULL)
		app_made_hook(fx);
	g_assert_true(lc_channel_manager_register(
		lc_app_get_channel_manager(fx->app), LC_CHANNEL(fx->sink)));
}

static void
start_made(AppFx *fx)
{
	g_autoptr(GError) error = NULL;

	g_assert_true(lc_app_start_embedded(fx->app, &error));
	g_assert_no_error(error);
	g_assert_true(lc_channel_manager_register(
		lc_app_get_channel_manager(fx->app), LC_CHANNEL(fx->sink)));
}

/* A tracked row.  @sender is what a resume of the text is delivered as. */
static void
seed_tracked_as(AppFx *fx, const gchar *ai_session_id,
                const gchar *sender, const gchar *body)
{
	gchar *state;
	gchar *path;
	g_autoptr(GError) error = NULL;
	g_autoptr(LcDatabase) db = NULL;
	g_autoptr(LcMessageTracker) tracker = NULL;

	state = g_build_filename(fx->dir, "state", NULL);
	g_assert_cmpint(g_mkdir_with_parents(state, 0700), ==, 0);
	path = g_build_filename(state, "libreclaw.db", NULL);
	db = LC_DATABASE(lc_sqlite_database_new());
	g_assert_true(lc_database_open(db, path, &error));
	g_assert_no_error(error);
	tracker = lc_message_tracker_new(state);
	lc_message_tracker_set_database(tracker, db);
	/* A second seed continues the sequence.  A new tracker would
	 * write msg-1 again and replace the first row. */
	g_assert_true(lc_message_tracker_load(tracker, &error));
	g_assert_no_error(error);
	{
	    gchar *owned_id = lc_message_tracker_add_turn(tracker,
		"sink:room:someone", ai_session_id, "sink", "room", sender,
		body, TRUE, FALSE, NULL, NULL, NULL, NULL, NULL);
	    g_assert_nonnull(owned_id);
	    g_free(owned_id);
	}

	g_clear_object(&tracker);
	lc_database_close(db);
	g_free(path);
	g_free(state);
}

/* A row the way the tracker writes one, before the app starts. */
static void
seed_tracked(AppFx *fx, const gchar *ai_session_id, const gchar *body)
{
	seed_tracked_as(fx, ai_session_id, "someone", body);
}

/*
 * A row an older libreclaw wrote: the preview, no full text, no record
 * of whether the turn started.  lc_database_save_message() is that write.
 */
static void
seed_old_row(AppFx *fx)
{
	gchar *state;
	gchar *path;
	g_autoptr(GError) error = NULL;
	g_autoptr(LcDatabase) db = NULL;

	state = g_build_filename(fx->dir, "state", NULL);
	g_assert_cmpint(g_mkdir_with_parents(state, 0700), ==, 0);
	path = g_build_filename(state, "libreclaw.db", NULL);
	db = LC_DATABASE(lc_sqlite_database_new());
	g_assert_true(lc_database_open(db, path, &error));
	g_assert_no_error(error);
	g_assert_true(lc_database_save_message(db, "msg-1-1",
		"sink:room:someone", "s-1", "sink", "room", "someone",
		"old-row-preview-text", 1, &error));
	g_assert_no_error(error);
	g_assert_true(lc_database_save_next_seq(db, 2, &error));
	g_assert_no_error(error);
	lc_database_close(db);
	g_free(path);
	g_free(state);
}

static void
resume_config(const gchar *script)
{
	extra_config = "channels:\n  sink:\n    track_messages: true\n";
	claude_script = script;
}

static gboolean
file_contains_sent_preview(TestSinkChannel *sink)
{
	guint i;

	for (i = 0; i < sink->sent->len; i++) {
		const gchar *body = g_ptr_array_index(sink->sent, i);

		if (body != NULL &&
		    strstr(body, "old-row-preview-text") != NULL)
			return TRUE;
	}
	return FALSE;
}

/*
 * Records the CLI's arguments, then the prompt, as one finished file.
 * A reader that sees argv-N sees the whole invocation.
 */
#define ARGV_CLI \
	"#!/bin/sh\n" \
	"d=$(dirname \"$0\")\n" \
	"n=0\n" \
	"while [ -e \"$d/argv-$n\" ]; do n=$((n+1)); done\n" \
	"{\n" \
	"printf 'argv:\\n'\n" \
	"for a in \"$@\"; do printf '%s\\n' \"$a\"; done\n" \
	"printf 'prompt:\\n'\n" \
	"cat\n" \
	"printf 'done\\n'\n" \
	"} > \"$d/argv-$n.tmp\"\n" \
	"mv \"$d/argv-$n.tmp\" \"$d/argv-$n\"\n" \
	"echo '{\"type\":\"result\",\"subtype\":\"success\"," \
	"\"is_error\":false,\"result\":\"done\",\"session_id\":\"s-1\"," \
	"\"total_cost_usd\":0.01," \
	"\"usage\":{\"input_tokens\":10,\"output_tokens\":5}}'\n"

/*
 * A restored message takes its room's model, routing and effort.  The
 * room is pinned to opus and the text names an $OVERRIDE, and routing
 * sends every tier to haiku at high effort: that is what the CLI gets.
 */
static void
test_resume_room_choice(void)
{
	AppFx fx = { NULL, NULL, NULL };
	gchar *argv;

	extra_config =
		"channels:\n"
		"  matrix:\n"
		"    rooms:\n"
		"      - room_id: room\n"
		"        model: opus\n"
		"        routing_profile: auto\n"
		"        effort_level: high\n"
		"  sink:\n"
		"    track_messages: true\n"
		"routing:\n"
		"  enabled: true\n"
		"  default_profile: auto\n"
		"  profiles:\n"
		"    auto:\n"
		"      simple: haiku\n"
		"      moderate: haiku\n"
		"      complex: haiku\n"
		"      reasoning: haiku\n";
	claude_script = ARGV_CLI;
	app_fx_make(&fx, TRUE);
	seed_tracked(&fx, NULL,
	             "ROOM-CHOICE-body $OVERRIDE(model=opus,effort=low)");
	argv = g_build_filename(fx.dir, "argv-0", NULL);
	start_made(&fx);
	run_until(file_is_there, argv);
	g_assert_true(file_contains(argv, "ROOM-CHOICE-body"));
	g_assert_true(file_contains(argv, "--model\nhaiku\n"));
	g_assert_true(file_contains(argv, "--effort\nhigh\n"));
	g_assert_false(file_contains(argv, "--model\nsonnet\n"));
	g_assert_false(file_contains(argv, "--model\nopus\n"));
	g_free(argv);
	app_fx_remove(&fx);
}

/*
 * A person's !stop reaches a restored turn.  The row is done with, the
 * same as a live turn they stopped.  Our own stop still keeps it: that
 * is test_stop_keeps_resumed().
 */
static void
test_stop_drops_resumed(void)
{
	AppFx fx = { NULL, NULL, NULL };
	g_autofree gchar *cli = NULL;

	extra_config =
		"  command_allowed_users:\n    - someone\n"
		"channels:\n  sink:\n    track_messages: true\n";
	claude_script = STAYING_CLI;
	app_fx_make(&fx, TRUE);
	seed_tracked(&fx, NULL, "STOP-restored-body");
	cli = g_build_filename(fx.dir, "cli", NULL);
	start_made(&fx);
	run_until(file_is_there, cli);
	say(&fx, "!stop");
	g_assert_cmpuint(fx.sink->sent->len, ==, 1);
	g_assert_cmpstr(g_ptr_array_index(fx.sink->sent, 0), ==, "Stopped.");
	run_for(300);
	lc_app_stop_embedded(fx.app);
	run_for(300);
	g_clear_object(&fx.app);
	g_assert_cmpuint(messages_left(&fx), ==, 0);
	app_fx_remove(&fx);
}

/* A message whose turn never started is given to the CLI as itself. */
static void
test_resume_not_started(void)
{
	AppFx fx = { NULL, NULL, NULL };
	gchar *prompt;

	resume_config(RECORDING_CLI);
	app_fx_make(&fx, TRUE);
	seed_tracked(&fx, "s-1", "FRESH-otter-body");
	prompt = g_build_filename(fx.dir, "prompt-0", NULL);
	start_made(&fx);
	run_until(file_is_there, prompt);
	g_assert_true(file_contains(prompt, "FRESH-otter-body"));
	g_assert_false(file_contains(prompt, "\ncontinue"));
	g_free(prompt);
	app_fx_remove(&fx);
}

/*
 * The turn that was running is continued.  The one that was only waiting
 * is given its own text, after the running one, and only once.
 */
static void
test_resume_started_and_waiting(void)
{
	AppFx fx = { NULL, NULL, NULL };
	gchar *stay;
	gchar *prompt0;
	gchar *prompt1;

	resume_config(ANSWERING_CLI);
	app_fx_init(&fx);
	run_until(sink_is_open, fx.sink);
	say(&fx, "warmup");
	run_until(sink_said_done, fx.sink);

	write_claude(&fx, STAYING_RECORD_CLI);
	stay = g_build_filename(fx.dir, "prompt-stay", NULL);
	say(&fx, "STARTED-zebra-body");
	run_until(file_is_there, stay);
	g_assert_true(file_contains(stay, "STARTED-zebra-body"));
	say(&fx, "WAITING-yak-body");
	run_for(400);
	lc_app_stop_embedded(fx.app);
	run_for(200);
	write_claude(&fx, RECORDING_CLI);
	app_fx_restart(&fx);
	prompt0 = g_build_filename(fx.dir, "prompt-0", NULL);
	prompt1 = g_build_filename(fx.dir, "prompt-1", NULL);
	run_until(file_is_there, prompt1);
	g_assert_true(file_contains(prompt0, "continue"));
	g_assert_false(file_contains(prompt0, "WAITING-yak-body"));
	g_assert_true(file_contains(prompt1, "WAITING-yak-body"));
	g_assert_false(file_contains(prompt1, "STARTED-zebra-body"));
	g_free(stay);
	g_free(prompt0);
	g_free(prompt1);
	app_fx_remove(&fx);
}

/* Two that were both waiting come back in the order they arrived. */
static void
test_resume_two_waiting(void)
{
	AppFx fx = { NULL, NULL, NULL };
	gchar *prompt0;
	gchar *prompt1;

	resume_config(RECORDING_CLI);
	app_fx_make(&fx, TRUE);
	seed_tracked(&fx, "s-1", "FIRST-mink-body");
	seed_tracked(&fx, "s-1", "SECOND-lynx-body");
	prompt0 = g_build_filename(fx.dir, "prompt-0", NULL);
	prompt1 = g_build_filename(fx.dir, "prompt-1", NULL);
	start_made(&fx);
	run_until(file_is_there, prompt1);
	g_assert_true(file_contains(prompt0, "FIRST-mink-body"));
	g_assert_true(file_contains(prompt1, "SECOND-lynx-body"));
	g_assert_false(file_contains(prompt0, "continue"));
	g_assert_false(file_contains(prompt1, "continue"));
	g_free(prompt0);
	g_free(prompt1);
	app_fx_remove(&fx);
}

/* An older row has no text to give back.  The room is asked, not the CLI. */
static void
test_resume_old_row(void)
{
	AppFx fx = { NULL, NULL, NULL };
	gchar *prompt;
	PromptOrNotice wait;

	resume_config(RECORDING_CLI);
	app_fx_make(&fx, TRUE);
	seed_old_row(&fx);
	prompt = g_build_filename(fx.dir, "prompt-0", NULL);
	start_made(&fx);
	wait.sink = fx.sink;
	wait.path = prompt;
	run_until(prompt_or_notice, &wait);
	g_assert_true(sink_asked_again(fx.sink));
	g_assert_true(file_contains_sent_preview(fx.sink));
	g_assert_false(g_file_test(prompt, G_FILE_TEST_EXISTS));
	g_free(prompt);
	app_fx_remove(&fx);
}

/* A stop after the text reached the CLI resumes with continue, not again. */
static void
test_resume_second_stop(void)
{
	AppFx fx = { NULL, NULL, NULL };
	gchar *stay;
	gchar *prompt;

	resume_config(STAYING_RECORD_CLI);
	app_fx_make(&fx, TRUE);
	seed_tracked(&fx, "s-1", "FRESH-otter-body");
	stay = g_build_filename(fx.dir, "prompt-stay", NULL);
	start_made(&fx);
	run_until(file_is_there, stay);
	g_assert_true(file_contains(stay, "FRESH-otter-body"));
	lc_app_stop_embedded(fx.app);
	run_for(200);
	write_claude(&fx, RECORDING_CLI);
	app_fx_restart(&fx);
	prompt = g_build_filename(fx.dir, "prompt-0", NULL);
	run_until(file_is_there, prompt);
	g_assert_true(file_contains(prompt, "continue"));
	g_assert_false(file_contains(prompt, "FRESH-otter-body"));
	g_assert_true(file_contains(stay, "FRESH-otter-body"));
	g_free(stay);
	g_free(prompt);
	app_fx_remove(&fx);
}

/* Past the bound the text is not kept, and it is not invented from the preview. */
static void
test_resume_over_bound(void)
{
	AppFx fx = { NULL, NULL, NULL };
	gchar *body;
	gchar *prompt;
	PromptOrNotice wait;

	body = g_malloc(RESUME_BODY_MAX + 2);
	memset(body, 'B', RESUME_BODY_MAX + 1);
	memcpy(body, "BOUND-walrus-", 13);
	/*
	 * Copy the marker without its terminator.  Fifteen bytes keeps
	 * the string one past the bound; sixteen would plant a NUL and
	 * make the length exactly the bound.
	 */
	memcpy(body + RESUME_BODY_MAX + 1 - 15, "TAIL-OVER-BOUND", 15);
	body[RESUME_BODY_MAX + 1] = '\0';

	resume_config(RECORDING_CLI);
	app_fx_make(&fx, TRUE);
	seed_tracked(&fx, "s-1", body);
	g_free(body);
	prompt = g_build_filename(fx.dir, "prompt-0", NULL);
	start_made(&fx);
	wait.sink = fx.sink;
	wait.path = prompt;
	run_until(prompt_or_notice, &wait);
	g_assert_true(sink_asked_again(fx.sink));
	g_assert_false(g_file_test(prompt, G_FILE_TEST_EXISTS));
	g_free(prompt);
	app_fx_remove(&fx);
}

/* While the writer is inside the stalled mark: add, count, format and
 * remove on the main thread, and the CLI still has not been given the
 * text.  The idle owns the main context, which is the thread that must
 * not wait.  A call from the test function after iteration returns
 * would wait, and that would not be this check. */
typedef struct {
	AppFx   *fx;
	gchar   *prompt;
	gint64   add_us;
	gint64   count_us;
	gint64   format_us;
	gint64   remove_us;
	guint    count_after_add;
	guint    count_after_remove;
	gboolean ran;
	gboolean prompt_absent;
	gboolean id_ok;
} StallProbe;

static gboolean
stall_probe_idle(gpointer data)
{
	StallProbe *p = data;
	LcMessageTracker *tracker;
	g_autofree gchar *id = NULL;
	gchar *id_copy;
	gchar *formatted;
	gint64 t0;

	if (g_atomic_int_get(&write_begun) == 0 ||
	    g_atomic_int_get(&hook_hits) != 0)
		return G_SOURCE_CONTINUE;

	tracker = lc_app_peek_message_tracker(p->fx->app);
	if (tracker == NULL)
		return G_SOURCE_CONTINUE;

	p->prompt_absent = !g_file_test(p->prompt, G_FILE_TEST_EXISTS);

	t0 = g_get_monotonic_time();
	id = lc_message_tracker_add(tracker, "sink:room:probe",
		NULL, "sink", "room", "probe", "PROBE-body");
	p->add_us = g_get_monotonic_time() - t0;
	p->id_ok = id != NULL;
	id_copy = g_strdup(id);

	t0 = g_get_monotonic_time();
	p->count_after_add = lc_message_tracker_get_count(tracker);
	p->count_us = g_get_monotonic_time() - t0;

	t0 = g_get_monotonic_time();
	formatted = lc_message_tracker_format(tracker);
	p->format_us = g_get_monotonic_time() - t0;
	g_free(formatted);

	t0 = g_get_monotonic_time();
	if (id_copy != NULL)
		lc_message_tracker_remove(tracker, id_copy);
	p->remove_us = g_get_monotonic_time() - t0;
	g_free(id_copy);

	p->count_after_remove = lc_message_tracker_get_count(tracker);
	p->prompt_absent = p->prompt_absent &&
		!g_file_test(p->prompt, G_FILE_TEST_EXISTS);
	p->ran = TRUE;
	return G_SOURCE_REMOVE;
}

/*
 * The "started" write is on the writer thread, and it finishes before
 * the CLI is given the text.  While that write is stalled the prompt
 * file is absent, the stall is not on the main thread, and add, remove,
 * get_count and format on the main thread return without waiting for it.
 */
static void
test_resume_mark_off_loop(void)
{
	AppFx fx = { NULL, NULL, NULL };
	StallProbe probe;
	Heartbeat hb = { 0, 0 };
	gchar *prompt;
	GSource *w;
	guint beat_id;
	guint probe_id;

	resume_config(RECORDING_CLI);
	app_fx_make(&fx, TRUE);
	seed_tracked(&fx, "s-1", "MARK-heron-body");
	prompt = g_build_filename(fx.dir, "prompt-0", NULL);

	g_atomic_int_set(&hook_hits, 0);
	g_atomic_int_set(&hook_on_main, 0);
	g_atomic_int_set(&write_begun, 0);
	hook_what = g_strdup("message_started");
	lc_sqlite_database_test_set_write_hook(slow_write);

	memset(&probe, 0, sizeof(probe));
	probe.fx = &fx;
	probe.prompt = prompt;
	probe_id = g_idle_add(stall_probe_idle, &probe);

	start_made(&fx);

	w = g_timeout_source_new_seconds(30);
	g_source_set_callback(w, watchdog_fired, (gpointer)"the mark", NULL);
	g_source_attach(w, NULL);
	hb.last = g_get_monotonic_time();
	beat_id = g_timeout_add(20, heartbeat_tick, &hb);

	while (g_atomic_int_get(&hook_hits) == 0 &&
	       (g_atomic_int_get(&write_begun) == 0 || !probe.ran))
		g_main_context_iteration(NULL, TRUE);

	/* Not committed yet, and the CLI has not been started. */
	g_assert_false(g_file_test(prompt, G_FILE_TEST_EXISTS));
	g_assert_cmpint(g_atomic_int_get(&hook_hits), ==, 0);
	if (!probe.ran)
		g_source_remove(probe_id);
	g_assert_true(probe.ran);
	g_assert_true(probe.id_ok);
	g_assert_true(probe.prompt_absent);
	g_assert_cmpint(probe.add_us, <, 100 * 1000);
	g_assert_cmpint(probe.count_us, <, 100 * 1000);
	g_assert_cmpint(probe.format_us, <, 100 * 1000);
	g_assert_cmpint(probe.remove_us, <, 100 * 1000);
	g_assert_cmpuint(probe.count_after_add, ==,
	                 probe.count_after_remove + 1);

	while (g_atomic_int_get(&hook_hits) == 0)
		g_main_context_iteration(NULL, TRUE);
	g_main_context_iteration(NULL, FALSE);
	heartbeat_tick(&hb);
	g_source_remove(beat_id);
	g_source_destroy(w);
	g_source_unref(w);

	g_assert_cmpint(hb.max_gap, <, 500 * 1000);
	g_assert_cmpint(g_atomic_int_get(&hook_on_main), ==, 0);

	run_until(file_is_there, prompt);
	g_assert_true(file_contains(prompt, "MARK-heron-body"));
	g_assert_false(file_contains(prompt, "\ncontinue"));

	lc_sqlite_database_test_set_write_hook(NULL);
	g_clear_pointer(&hook_what, g_free);
	g_free(prompt);
	app_fx_remove(&fx);
}

/* Like run_until(), but a timeout is a FALSE return so the caller can
 * put a process-wide seam back before the assertion aborts the binary. */
static gboolean
wait_for(gboolean (*done)(gpointer), gpointer data)
{
	gint64 end = g_get_monotonic_time() + 30 * G_USEC_PER_SEC;

	while (!done(data)) {
		if (g_get_monotonic_time() >= end)
			return FALSE;
		g_main_context_iteration(NULL, FALSE);
		g_usleep(2000);
	}
	return TRUE;
}

static LcDatabaseInterface saved_resume_slots;

static void
resume_slots(gboolean clear)
{
	LcSqliteDatabase *db;
	LcDatabaseInterface *iface;

	db = lc_sqlite_database_new();
	iface = LC_DATABASE_GET_IFACE(LC_DATABASE(db));
	/*
	 * Neither newer save.  Clearing only the resume slot still writes
	 * known facts through the turn slot, and the restart then sends
	 * the text instead of asking.
	 */
	if (clear) {
		saved_resume_slots.save_message_resume =
			iface->save_message_resume;
		saved_resume_slots.save_message_turn =
			iface->save_message_turn;
		saved_resume_slots.mark_message_started =
			iface->mark_message_started;
		iface->save_message_resume = NULL;
		iface->save_message_turn = NULL;
		iface->mark_message_started = NULL;
	} else {
		iface->save_message_resume =
			saved_resume_slots.save_message_resume;
		iface->save_message_turn =
			saved_resume_slots.save_message_turn;
		iface->mark_message_started =
			saved_resume_slots.mark_message_started;
	}
	g_object_unref(db);
}

static gboolean
fail_message_started(const gchar *what)
{
	return g_strcmp0(what, "message_started") == 0;
}

typedef struct {
	TestSinkChannel *sink;
	const gchar     *needle;
} SinkNeedle;

static gboolean
sink_has_needle(gpointer data)
{
	SinkNeedle *wait = data;
	guint i;

	for (i = 0; i < wait->sink->sent->len; i++) {
		const gchar *body = g_ptr_array_index(wait->sink->sent, i);

		if (body != NULL && strstr(body, wait->needle) != NULL)
			return TRUE;
	}
	return FALSE;
}

static gboolean
sink_text_has(TestSinkChannel *sink, const gchar *needle)
{
	SinkNeedle wait;

	wait.sink = sink;
	wait.needle = needle;
	return sink_has_needle(&wait);
}

static gint
turn_started_of(LcApp *app, const gchar *preview)
{
	LcMessageTracker *tracker;
	GList *list;
	GList *link;
	gint started = -2;

	tracker = lc_app_peek_message_tracker(app);
	g_assert_nonnull(tracker);
	list = lc_message_tracker_list(tracker);
	for (link = list; link != NULL; link = link->next) {
		const LcTrackedMessage *msg = link->data;

		if (g_strcmp0(lc_tracked_message_get_body_preview(msg),
		              preview) == 0)
			started = lc_tracked_message_get_turn_started(msg);
	}
	g_list_free_full(list, (GDestroyNotify)lc_tracked_message_free);
	return started;
}

static gchar *
tracked_id_with_preview(LcMessageTracker *tracker, const gchar *preview)
{
	GList *list;
	GList *link;
	gchar *id = NULL;

	list = lc_message_tracker_list(tracker);
	for (link = list; link != NULL; link = link->next) {
		const LcTrackedMessage *msg = link->data;

		if (g_strcmp0(lc_tracked_message_get_body_preview(msg),
		              preview) == 0) {
			id = g_strdup(lc_tracked_message_get_id(msg));
			break;
		}
	}
	g_list_free_full(list, (GDestroyNotify)lc_tracked_message_free);
	return id;
}

static void
kill_pid_file(const gchar *path)
{
	gchar *text = NULL;
	int pid;

	g_assert_true(g_file_get_contents(path, &text, NULL, NULL));
	pid = atoi(text);
	g_free(text);
	g_assert_cmpint(pid, >, 1);
	g_assert_cmpint(kill(pid, SIGTERM), ==, 0);
}

/* The id was taken off the tracker while its turn waited.  The turn
 * still runs, and the CLI is given the text. */
static void
test_removed_id_still_runs(void)
{
	AppFx fx = { NULL, NULL, NULL };
	LcMessageTracker *tracker;
	gchar *stay;
	gchar *cli;
	gchar *prompt;
	gchar *id;
	gboolean showed;

	resume_config(STAYING_RECORD_CLI);
	app_fx_make(&fx, TRUE);
	start_made(&fx);
	run_until(sink_is_open, fx.sink);

	stay = g_build_filename(fx.dir, "prompt-stay", NULL);
	cli = g_build_filename(fx.dir, "cli", NULL);
	say(&fx, "FIRST-held-body");
	run_until(file_is_there, stay);
	run_until(file_is_there, cli);
	say(&fx, "SECOND-dropped-body");
	run_for(200);

	tracker = lc_app_peek_message_tracker(fx.app);
	g_assert_nonnull(tracker);
	id = tracked_id_with_preview(tracker, "SECOND-dropped-body");
	g_assert_nonnull(id);
	g_assert_true(lc_message_tracker_remove(tracker, id));
	g_free(id);

	write_claude(&fx, RECORDING_CLI);
	kill_pid_file(cli);
	prompt = g_build_filename(fx.dir, "prompt-0", NULL);
	showed = wait_for(file_is_there, prompt);
	g_assert_true(showed);
	g_assert_true(file_contains(prompt, "SECOND-dropped-body"));

	g_free(stay);
	g_free(cli);
	g_free(prompt);
	app_fx_remove(&fx);
}

/* Neither new vfunc: the turn still runs.  A stop before that turn
 * finishes leaves the row with unknown flags, and the restart asks. */
static void
test_unsupported_db_still_runs(void)
{
	AppFx fx = { NULL, NULL, NULL };
	gchar *stay;
	gchar *prompt;
	PromptOrNotice wait;
	gboolean showed;
	gboolean asked;

	resume_config(STAYING_RECORD_CLI);
	app_fx_make(&fx, TRUE);
	start_made(&fx);
	run_until(sink_is_open, fx.sink);

	stay = g_build_filename(fx.dir, "prompt-stay", NULL);
	resume_slots(TRUE);
	say(&fx, "VFUNC-puma-body");
	showed = wait_for(file_is_there, stay);
	resume_slots(FALSE);
	g_assert_true(showed);
	g_assert_true(file_contains(stay, "VFUNC-puma-body"));

	lc_app_stop_embedded(fx.app);
	run_for(200);
	write_claude(&fx, RECORDING_CLI);
	app_fx_restart(&fx);
	prompt = g_build_filename(fx.dir, "prompt-0", NULL);
	wait.sink = fx.sink;
	wait.path = prompt;
	asked = wait_for(prompt_or_notice, &wait);
	g_assert_true(asked);
	g_assert_true(sink_asked_again(fx.sink));
	g_assert_true(sink_text_has(fx.sink, "VFUNC-puma-body"));
	g_assert_false(g_file_test(prompt, G_FILE_TEST_EXISTS));

	g_free(stay);
	g_free(prompt);
	app_fx_remove(&fx);
}

static void
stop_and_count(AppFx *fx, guint *left)
{
	lc_app_stop_embedded(fx->app);
	run_for(200);
	g_clear_object(&fx->app);
	*left = messages_left(fx);
}

/* A real failure of the started-flag write tells the room and drops
 * the row.  The CLI is not given the text. */
static void
test_mark_failure_tells_the_room(void)
{
	AppFx fx = { NULL, NULL, NULL };
	SinkNeedle needle;
	gchar *prompt;
	gboolean told;
	guint left;

	resume_config(RECORDING_CLI);
	app_fx_make(&fx, TRUE);
	start_made(&fx);
	run_until(sink_is_open, fx.sink);

	prompt = g_build_filename(fx.dir, "prompt-0", NULL);
	lc_sqlite_database_test_set_write_fail(fail_message_started);
	say(&fx, "LIVE-fail-body");
	needle.sink = fx.sink;
	needle.needle = "could not take your message";
	told = wait_for(sink_has_needle, &needle);
	lc_sqlite_database_test_set_write_fail(NULL);

	g_assert_true(told);
	g_assert_true(sink_text_has(fx.sink, "Please send it again"));
	g_assert_true(sink_text_has(fx.sink, "LIVE-fail-body"));
	g_assert_false(g_file_test(prompt, G_FILE_TEST_EXISTS));
	stop_and_count(&fx, &left);
	g_assert_cmpuint(left, ==, 0);

	g_free(prompt);
	app_fx_remove(&fx);
}

/* The same notice on the restart path, for a kept body whose mark fails. */
static void
test_resume_mark_failure_tells_the_room(void)
{
	AppFx fx = { NULL, NULL, NULL };
	SinkNeedle needle;
	gchar *prompt;
	gboolean told;
	guint left;

	resume_config(RECORDING_CLI);
	app_fx_make(&fx, TRUE);
	seed_tracked(&fx, "s-1", "RESUME-fail-body");
	prompt = g_build_filename(fx.dir, "prompt-0", NULL);

	lc_sqlite_database_test_set_write_fail(fail_message_started);
	start_made(&fx);
	needle.sink = fx.sink;
	needle.needle = "could not take your message";
	told = wait_for(sink_has_needle, &needle);
	lc_sqlite_database_test_set_write_fail(NULL);

	g_assert_true(told);
	g_assert_true(sink_text_has(fx.sink, "Please send it again"));
	g_assert_true(sink_text_has(fx.sink, "RESUME-fail-body"));
	g_assert_false(g_file_test(prompt, G_FILE_TEST_EXISTS));
	stop_and_count(&fx, &left);
	g_assert_cmpuint(left, ==, 0);

	g_free(prompt);
	app_fx_remove(&fx);
}

/* What a test's own before-CLI hook saw.  The app installs the mark
 * hook on session-created; this one is connected after that, so it
 * replaces the mark hook and does the mark itself. */
typedef struct {
	LcApp    *app;
	gboolean  seen;
	gboolean  trusted;
	gboolean  overrides;
	gchar    *sender;
} SeenHook;

static SeenHook seen_hook;

static void
seen_reset(void)
{
	seen_hook.seen = FALSE;
	seen_hook.trusted = TRUE;
	seen_hook.overrides = TRUE;
	g_clear_pointer(&seen_hook.sender, g_free);
}

static gboolean
seen_before_cli(LcSession *session, LcInboundMessage *msg, gpointer data)
{
	SeenHook *seen = data;
	LcMessageTracker *tracker;
	const gchar *id;
	g_autoptr(GError) error = NULL;

	(void)session;
	seen->seen = TRUE;
	seen->trusted = lc_inbound_message_get_sender_trusted(msg);
	seen->overrides = lc_inbound_message_get_overrides_allowed(msg);
	g_free(seen->sender);
	seen->sender = g_strdup(lc_inbound_message_get_sender_id(msg));

	tracker = lc_app_peek_message_tracker(seen->app);
	id = lc_inbound_message_get_tracked_id(msg);
	if (tracker == NULL || id == NULL)
		return TRUE;
	if (lc_message_tracker_mark_started(tracker, id, &error))
		return TRUE;
	return FALSE;
}

static void
seen_on_session(LcSessionManager *manager, const gchar *key,
                LcSession *session, gpointer data)
{
	(void)manager;
	(void)key;
	lc_session_set_before_cli(session, seen_before_cli, data, NULL);
}

/* The manager is created by start, and the resumed session by the
 * sink connecting after that.  Arm between the two.  A session that
 * already exists has the mark hook; this one replaces it. */
static void
seen_arm(AppFx *fx)
{
	LcSessionManager *mgr;
	GList *sessions;
	GList *link;

	seen_hook.app = fx->app;
	mgr = lc_app_get_session_manager(fx->app);
	if (mgr == NULL)
		return;
	g_signal_connect(mgr, "session-created",
	                 G_CALLBACK(seen_on_session), &seen_hook);
	sessions = lc_session_manager_list_sessions(mgr);
	for (link = sessions; link != NULL; link = link->next)
		lc_session_set_before_cli(LC_SESSION(link->data),
		                          seen_before_cli, &seen_hook, NULL);
	g_list_free(sessions);
}

static void
start_then_arm(AppFx *fx)
{
	g_autoptr(GError) error = NULL;

	g_assert_true(lc_app_start_embedded(fx->app, &error));
	g_assert_no_error(error);
	seen_arm(fx);
	g_assert_true(lc_channel_manager_register(
		lc_app_get_channel_manager(fx->app), LC_CHANNEL(fx->sink)));
}

/* A kept body comes back as the person who sent it, and not vouched
 * for.  The turn that had already started is still "resume", and a
 * restore does not vouch for that one either. */
static void
test_resume_sender_and_trust(void)
{
	AppFx fx = { NULL, NULL, NULL };
	gchar *stay;
	gchar *prompt;

	resume_config(STAYING_RECORD_CLI);
	seen_reset();
	app_made_hook = seen_arm;
	app_fx_make(&fx, TRUE);
	seed_tracked(&fx, "s-1", "SENDER-ibex-body");
	stay = g_build_filename(fx.dir, "prompt-stay", NULL);
	start_then_arm(&fx);
	run_until(file_is_there, stay);
	g_assert_true(file_contains(stay, "SENDER-ibex-body"));
	g_assert_true(file_contains(stay, "matrix_id: someone"));
	g_assert_false(file_contains(stay, "matrix_id: resume"));
	g_assert_true(seen_hook.seen);
	g_assert_false(seen_hook.trusted);
	g_assert_false(seen_hook.overrides);
	g_assert_cmpstr(seen_hook.sender, ==, "someone");

	lc_app_stop_embedded(fx.app);
	run_for(200);
	seen_reset();
	write_claude(&fx, RECORDING_CLI);
	app_fx_restart(&fx);
	prompt = g_build_filename(fx.dir, "prompt-0", NULL);
	run_until(file_is_there, prompt);
	g_assert_true(file_contains(prompt, "continue"));
	g_assert_true(file_contains(prompt, "matrix_id: resume"));
	g_assert_false(file_contains(prompt, "matrix_id: someone"));
	g_assert_false(file_contains(prompt, "SENDER-ibex-body"));
	g_assert_true(seen_hook.seen);
	g_assert_false(seen_hook.trusted);
	g_assert_false(seen_hook.overrides);
	g_assert_cmpstr(seen_hook.sender, ==, "resume");

	g_free(stay);
	g_free(prompt);
	seen_reset();
	app_fx_remove(&fx);
}

/* No stored sender: the text still comes back, as an untrusted resume. */
static void
test_resume_empty_sender_untrusted(void)
{
	AppFx fx = { NULL, NULL, NULL };
	gchar *prompt;

	resume_config(RECORDING_CLI);
	seen_reset();
	app_fx_make(&fx, TRUE);
	seed_tracked_as(&fx, "s-1", "", "EMPTY-sender-body");
	prompt = g_build_filename(fx.dir, "prompt-0", NULL);
	start_then_arm(&fx);
	run_until(file_is_there, prompt);
	g_assert_true(file_contains(prompt, "EMPTY-sender-body"));
	g_assert_true(file_contains(prompt, "matrix_id: resume"));
	g_assert_false(file_contains(prompt, "\ncontinue"));
	g_assert_true(seen_hook.seen);
	g_assert_false(seen_hook.trusted);
	g_assert_false(seen_hook.overrides);
	g_assert_cmpstr(seen_hook.sender, ==, "resume");

	g_free(prompt);
	seen_reset();
	app_fx_remove(&fx);
}

static GPtrArray *resume_drop_warnings;

/* g_warning() here is not fatal, so the test fatal handler is not
 * called.  This handler is.  It records the resume lines and lets the
 * test printer keep them. */
static void
resume_drop_log(const gchar *domain, GLogLevelFlags level,
                const gchar *message, gpointer data)
{
	(void)domain;
	(void)level;
	(void)data;
	if (message != NULL && g_str_has_prefix(message, "Resume '"))
		g_ptr_array_add(resume_drop_warnings, g_strdup(message));
}

static gboolean
two_resume_warnings(gpointer data)
{
	(void)data;
	return resume_drop_warnings != NULL &&
	       resume_drop_warnings->len >= 2;
}

/*
 * A sender who is no longer allowed, and a channel that has been
 * missing for a day, are each one warning: the id and the reason,
 * not the text.
 */
static void
test_resume_drop_warns(void)
{
	AppFx fx = { NULL, NULL, NULL };
	g_autoptr(GError) error = NULL;
	g_autofree gchar *state = NULL;
	g_autofree gchar *path = NULL;
	g_autofree gchar *joined = NULL;
	g_autoptr(LcDatabase) db = NULL;
	GString *buf;
	guint i;
	gint64 now;

	resume_config(RECORDING_CLI);
	app_fx_make(&fx, TRUE);
	now = g_get_real_time() / G_USEC_PER_SEC;
	state = g_build_filename(fx.dir, "state", NULL);
	g_assert_cmpint(g_mkdir_with_parents(state, 0700), ==, 0);
	path = g_build_filename(state, "libreclaw.db", NULL);
	db = LC_DATABASE(lc_sqlite_database_new());
	g_assert_true(lc_database_open(db, path, &error));
	g_assert_no_error(error);
	g_assert_true(lc_database_save_message_turn(
		db, "msg-absent", "absent:room:someone", NULL,
		"absent", "room", "someone", "preview-absent",
		1, "SECRET-absent-text", 1, 0,
		0, "mid-a", "", "", "", "", 1, &error));
	g_assert_no_error(error);
	g_assert_true(lc_database_save_message_turn(
		db, "msg-relayed", "sink:room:someone", NULL,
		"sink", "room", "someone", "preview-relayed",
		now, "SECRET-relayed-text", 1, 0,
		1, "mid-r", "", "", "", "", 1, &error));
	g_assert_no_error(error);
	g_assert_true(lc_database_save_next_seq(db, 3, &error));
	g_assert_no_error(error);
	lc_database_close(db);
	g_clear_object(&db);

	resume_drop_warnings = g_ptr_array_new_with_free_func(g_free);
	{
		guint log_id;

		log_id = g_log_set_handler("LibreClaw",
			G_LOG_LEVEL_WARNING | G_LOG_FLAG_FATAL |
			G_LOG_FLAG_RECURSION,
			resume_drop_log, NULL);
		g_assert_true(lc_app_start_embedded(fx.app, &error));
		g_assert_no_error(error);
		g_assert_true(lc_channel_manager_register(
			lc_app_get_channel_manager(fx.app), LC_CHANNEL(fx.sink)));
		if (resume_drop_warnings->len < 2)
			run_until(two_resume_warnings, NULL);
		g_log_remove_handler("LibreClaw", log_id);
	}

	buf = g_string_new("");
	for (i = 0; i < resume_drop_warnings->len; i++) {
		g_string_append(buf,
			(const gchar *)g_ptr_array_index(resume_drop_warnings, i));
		g_string_append_c(buf, '\n');
	}
	joined = g_string_free(buf, FALSE);
	g_ptr_array_unref(resume_drop_warnings);
	resume_drop_warnings = NULL;
	if (strstr(joined,
	           "Resume 'msg-absent': channel 'absent' still missing, "
	           "dropped") == NULL ||
	    strstr(joined,
	           "Resume 'msg-relayed': sender is no longer allowed") == NULL ||
	    strstr(joined, "SECRET-") != NULL)
		g_error("resume drop warnings:\n%s", joined);

	app_fx_clear(&fx);
}

static gint before_a_hits;
static gint before_b_hits;

static gboolean
before_hook_a(LcSession *session, LcInboundMessage *msg, gpointer data)
{
	(void)session;
	(void)msg;
	before_a_hits++;
	g_assert_cmpint(GPOINTER_TO_INT(data), ==, 1);
	return TRUE;
}

static gboolean
before_hook_b(LcSession *session, LcInboundMessage *msg, gpointer data)
{
	(void)session;
	(void)msg;
	before_b_hits++;
	g_assert_cmpint(GPOINTER_TO_INT(data), ==, 2);
	return FALSE;
}

/* Two sessions in one process.  Disposing one does not clear the other. */
static void
test_before_cli_is_per_session(void)
{
	LcSession *a;
	LcSession *b;
	LcInboundMessage *msg;

	before_a_hits = 0;
	before_b_hits = 0;
	a = lc_session_new("hook-a", "sonnet", NULL, g_get_tmp_dir());
	b = lc_session_new("hook-b", "sonnet", NULL, g_get_tmp_dir());
	g_assert_nonnull(a);
	g_assert_nonnull(b);
	msg = lc_inbound_message_new("sink", "someone", "Someone",
	                             "room", NULL, "hi", 0);
	lc_session_set_before_cli(a, before_hook_a, GINT_TO_POINTER(1), NULL);
	lc_session_set_before_cli(b, before_hook_b, GINT_TO_POINTER(2), NULL);

	g_assert_true(lc_session_test_call_before_cli(a, msg));
	g_assert_false(lc_session_test_call_before_cli(b, msg));
	g_assert_true(lc_session_test_call_before_cli(a, msg));
	g_assert_cmpint(before_a_hits, ==, 2);
	g_assert_cmpint(before_b_hits, ==, 1);

	g_object_unref(a);
	a = NULL;
	g_assert_false(lc_session_test_call_before_cli(b, msg));
	g_assert_cmpint(before_a_hits, ==, 2);
	g_assert_cmpint(before_b_hits, ==, 2);

	lc_inbound_message_free(msg);
	g_object_unref(b);
}

/* Two apps.  CLAUDE_CODE_PATH, the sqlite write hook and the default
 * main context are process-global; the before-CLI hook is not.  B's
 * session exists before A is disposed, and A's dispose must not stop
 * B's hook from running.  The CLI stays up so the row is still there
 * to read: a turn that finishes removes it. */
static void
test_two_apps_keep_their_hooks(void)
{
	AppFx a = { NULL, NULL, NULL };
	AppFx b = { NULL, NULL, NULL };
	gchar *stay;
	gchar *cli;
	gchar *cmd;

	extra_config = "channels:\n  sink:\n    track_messages: true\n";
	claude_script = STAYING_RECORD_CLI;
	app_fx_make(&a, TRUE);
	app_fx_make(&b, TRUE);
	start_made(&a);
	start_made(&b);
	run_until(sink_is_open, b.sink);

	stay = g_build_filename(b.dir, "prompt-stay", NULL);
	cli = g_build_filename(b.dir, "cli", NULL);
	say(&b, "HOOK-warmup");
	run_until(file_is_there, stay);
	g_assert_true(file_contains(stay, "HOOK-warmup"));
	g_assert_true(file_contains(stay, "matrix_id: someone"));
	g_assert_cmpint(turn_started_of(b.app, "HOOK-warmup"), ==, 1);

	run_until(file_is_there, cli);
	kill_pid_file(cli);
	run_for(300);
	g_assert_cmpint(g_unlink(stay), ==, 0);

	lc_channel_manager_unregister(lc_app_get_channel_manager(a.app),
	                              "sink");
	lc_app_stop_embedded(a.app);
	g_clear_object(&a.app);
	g_clear_object(&a.sink);

	say(&b, "HOOK-bison-body");
	run_until(file_is_there, stay);
	g_assert_true(file_contains(stay, "HOOK-bison-body"));
	g_assert_true(file_contains(stay, "matrix_id: someone"));
	g_assert_cmpint(turn_started_of(b.app, "HOOK-bison-body"), ==, 1);

	cmd = g_strdup_printf("rm -rf '%s'", a.dir);
	g_assert_cmpint(system(cmd), ==, 0);
	g_free(cmd);
	g_free(a.dir);
	g_free(stay);
	g_free(cli);
	app_fx_remove(&b);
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

	g_test_add_func("/db-writes-off-loop/reply-waits-for-usage",
	                test_reply_waits_for_usage);
	g_test_add_func("/app/embedded/stop-ends-the-turn",
	                test_stop_ends_the_turn);
	g_test_add_data_func("/app/embedded/stop-answers-a-held-turn",
	                     GINT_TO_POINTER(FALSE),
	                     test_stop_answers_held_turn);
	g_test_add_data_func("/app/embedded/stop-answers-a-reset-session",
	                     GINT_TO_POINTER(TRUE),
	                     test_stop_answers_held_turn);
	g_test_add_data_func("/app/sigterm-answers-a-held-turn",
	                     GUINT_TO_POINTER(0),
	                     test_sigterm_answers_held_turn);
	g_test_add_data_func("/app/sigterm-waits-for-the-send",
	                     GUINT_TO_POINTER(700),
	                     test_sigterm_answers_held_turn);
	g_test_add_data_func("/app/sigterm-waits-for-a-slow-send",
	                     GUINT_TO_POINTER(3200),
	                     test_sigterm_answers_held_turn);
	g_test_add_func("/app/sigterm-send-that-hangs", test_sigterm_send_hangs);
	g_test_add_func("/app/sigterm-channel-never-closes",
	                test_sigterm_never_closes);
	g_test_add_func("/app/embedded/stop-async-channel-never-closes",
	                test_stop_async_never_closes);
	g_test_add_func("/app/embedded/stop-async-waits-for-the-send",
	                test_stop_async_waits_for_send);
	g_test_add_func("/app/embedded/stop-async-waits-for-a-slow-send",
	                test_stop_async_slow_send);
	g_test_add_func("/app/embedded/stop-joins-one-that-waits",
	                test_stop_joins_waiting);
	g_test_add_func("/app/embedded/stop-ends-receive-hooks/pre",
	                test_stop_ends_pre_receive);
	g_test_add_func("/app/embedded/stop-ends-receive-hooks/post",
	                test_stop_ends_post_receive);
	g_test_add_func("/app/embedded/one-app-on-a-configuration",
	                test_one_app_on_a_config);
	g_test_add_data_func("/app/embedded/stop-ends-a-session-start-hook",
	                     "session_start", test_stop_ends_a_hook);
	g_test_add_data_func("/app/embedded/stop-ends-a-pre-prompt-hook",
	                     "pre_prompt", test_stop_ends_a_hook);
	g_test_add_func("/app/embedded/stop-async", test_stop_async);
	g_test_add_func("/app/embedded/stop-async-deadline",
	                test_stop_async_deadline);
	g_test_add_func("/app/embedded/stop-during-async-stop",
	                test_stop_sync_during_async);
	g_test_add_data_func("/app/embedded/stop-keeps-tracked-messages",
	                     GINT_TO_POINTER(FALSE), test_stop_keeps_tracked);
	g_test_add_data_func("/app/embedded/a-person's-stop-drops-one",
	                     GINT_TO_POINTER(TRUE), test_stop_keeps_tracked);
	g_test_add_func("/app/embedded/stop-keeps-resumed-message",
	                test_stop_keeps_resumed);
	g_test_add_func("/app/embedded/stop-drops-resumed-message",
	                test_stop_drops_resumed);
	g_test_add_func("/app/embedded/resume-room-choice",
	                test_resume_room_choice);
	g_test_add_func("/app/embedded/resume-not-started",
	                test_resume_not_started);
	g_test_add_func("/app/embedded/resume-started-and-waiting",
	                test_resume_started_and_waiting);
	g_test_add_func("/app/embedded/resume-two-waiting",
	                test_resume_two_waiting);
	g_test_add_func("/app/embedded/resume-old-row",
	                test_resume_old_row);
	g_test_add_func("/app/embedded/resume-second-stop",
	                test_resume_second_stop);
	g_test_add_func("/app/embedded/resume-over-bound",
	                test_resume_over_bound);
	g_test_add_func("/app/embedded/resume-mark-off-loop",
	                test_resume_mark_off_loop);
	g_test_add_func("/app/embedded/removed-id-still-runs",
	                test_removed_id_still_runs);
	g_test_add_func("/app/embedded/unsupported-db-still-runs",
	                test_unsupported_db_still_runs);
	g_test_add_func("/app/embedded/mark-failure-tells-the-room",
	                test_mark_failure_tells_the_room);
	g_test_add_func("/app/embedded/resume-mark-failure-tells-the-room",
	                test_resume_mark_failure_tells_the_room);
	g_test_add_func("/app/embedded/resume-sender-and-trust",
	                test_resume_sender_and_trust);
	g_test_add_func("/app/embedded/resume-empty-sender-untrusted",
	                test_resume_empty_sender_untrusted);
	g_test_add_func("/app/embedded/resume-drop-warns",
	                test_resume_drop_warns);
	g_test_add_func("/session/before-cli-is-per-session",
	                test_before_cli_is_per_session);
	g_test_add_func("/app/embedded/two-apps-keep-their-hooks",
	                test_two_apps_keep_their_hooks);

	return g_test_run();
}
