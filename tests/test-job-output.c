/* SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * test-job-output.c - a job's output is read and rendered on a worker
 *                     (VENTURE #1178)
 *
 * Copyright (C) 2026
 *
 * A real embedded app with a channel of this test's.  A subagent job is put
 * in the registry by hand, files and all, so that its output can be what no
 * job can be made to write on time: a FIFO, which is read for as long as
 * nobody writes to it, or /dev/zero, which has no end.
 */

#include <libreclaw.h>
#include "core/lc-app-private.h"
#include "cron/lc-cron-scheduler-private.h"
#include "core/lc-job-work.h"
#include "util/lc-output.h"

#include <fcntl.h>
#include <glib/gstdio.h>
#include <signal.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

/* The longest the loop may stand still, and how often it ticks. */
#define GAP_MAX_MS (250)
#define TICK_MS    (20)

/* ── The loop ────────────────────────────────────────────────────── */

static guint  ticks;
static gint64 last_tick;
static gint64 watched_from;
static gint64 longest_gap;

static gboolean
on_tick(gpointer user_data)
{
	gint64 now = g_get_monotonic_time();

	(void)user_data;
	longest_gap = MAX(longest_gap, now - last_tick);
	last_tick = now;
	ticks++;
	return G_SOURCE_CONTINUE;
}

static guint ticker;

static void
watch_loop(void)
{
	ticks = 0;
	watched_from = g_get_monotonic_time();
	last_tick = watched_from;
	longest_gap = 0;
	ticker = g_timeout_add(TICK_MS, on_tick, NULL);
}

/* Both: a loop that stands still once has ticks enough, and one that crawls
 * has no long gap. */
static void
assert_loop_went_on(const gchar *what)
{
	gint64 took = last_tick - watched_from;

	g_source_remove(ticker);
	g_test_message("%s: %u ticks in %" G_GINT64_FORMAT " ms, longest gap %"
	               G_GINT64_FORMAT " ms", what, ticks, took / 1000,
	               longest_gap / 1000);
	g_assert_cmpint(longest_gap, <, GAP_MAX_MS * 1000);
	g_assert_cmpint(ticks, >=, took / 1000 / (3 * TICK_MS));
}

static gboolean
on_time(gpointer user_data)
{
	*(gboolean *)user_data = TRUE;
	return G_SOURCE_REMOVE;
}

#define PUMP_UNTIL(done) \
	do { \
		gboolean late_ = FALSE; \
		guint guard_ = g_timeout_add_seconds(40, on_time, &late_); \
		guint poll_ = g_timeout_add(10, on_poll, NULL); \
		while (!(done) && !late_) \
			g_main_context_iteration(NULL, TRUE); \
		g_source_remove(poll_); \
		if (!late_) \
			g_source_remove(guard_); \
		g_assert_true(done); \
	} while (0)

static gboolean
on_poll(gpointer user_data)
{
	(void)user_data;
	return G_SOURCE_CONTINUE;
}

static void
pump_for(guint ms)
{
	gboolean over = FALSE;

	g_timeout_add(ms, on_time, &over);
	while (!over)
		g_main_context_iteration(NULL, TRUE);
}

/* ── The channel ─────────────────────────────────────────────────── */

#define TEST_TYPE_SINK (test_sink_get_type())
G_DECLARE_FINAL_TYPE(TestSink, test_sink, TEST, SINK, GObject)

struct _TestSink {
	GObject    parent_instance;
	GPtrArray *sent;     /* LcOutboundMessage*: a copy of each */
};

static const gchar *
sink_get_id(LcChannel *channel)
{
	(void)channel;
	return "sink";
}

static gboolean
sink_is_connected(LcChannel *channel)
{
	(void)channel;
	return TRUE;
}

static void
sink_send_message_async(
	LcChannel          *channel,
	LcOutboundMessage  *msg,
	GCancellable       *cancellable,
	GAsyncReadyCallback callback,
	gpointer            user_data
){
	g_autoptr(GTask) task = g_task_new(channel, cancellable, callback,
	                                   user_data);

	g_ptr_array_add(TEST_SINK(channel)->sent, lc_outbound_message_new(
		"sink", lc_outbound_message_get_target_room(msg), NULL,
		lc_outbound_message_get_body(msg),
		lc_outbound_message_get_html_body(msg), NULL));
	g_task_return_boolean(task, TRUE);
}

static gboolean
sink_finish(LcChannel *channel, GAsyncResult *result, GError **error)
{
	(void)channel;
	return g_task_propagate_boolean(G_TASK(result), error);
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

static void
test_sink_iface_init(LcChannelInterface *iface)
{
	iface->get_id              = sink_get_id;
	iface->get_display_name    = sink_get_id;
	iface->is_connected        = sink_is_connected;
	iface->connect_async       = sink_connect_async;
	iface->connect_finish      = sink_finish;
	iface->disconnect_async    = sink_connect_async;
	iface->disconnect_finish   = sink_finish;
	iface->send_message_async  = sink_send_message_async;
	iface->send_message_finish = sink_finish;
}

G_DEFINE_FINAL_TYPE_WITH_CODE(TestSink, test_sink, G_TYPE_OBJECT,
	G_IMPLEMENT_INTERFACE(LC_TYPE_CHANNEL, test_sink_iface_init))

static void
test_sink_finalize(GObject *object)
{
	g_ptr_array_unref(TEST_SINK(object)->sent);
	G_OBJECT_CLASS(test_sink_parent_class)->finalize(object);
}

static void
test_sink_class_init(TestSinkClass *klass)
{
	G_OBJECT_CLASS(klass)->finalize = test_sink_finalize;
}

static void
test_sink_init(TestSink *self)
{
	self->sent = g_ptr_array_new_with_free_func(
		(GDestroyNotify)lc_outbound_message_free);
}

/* ── The app ─────────────────────────────────────────────────────── */

typedef struct {
	gchar    *dir;
	gchar    *config_path;
	LcApp    *app;
	TestSink *sink;
	guint     jobs;     /* put in the registry so far */
} Fx;

static gchar *
in_dir(Fx *fx, const gchar *name)
{
	return g_build_filename(fx->dir, name, NULL);
}

/* Each cron job and the command run the script "job", "job2" or "job3". */
static void
write_config(Fx *fx, guint ttl)
{
	g_autofree gchar *config = g_strdup_printf(
		"agent:\n"
		"  name: output\n"
		"  workspace: %s\n"
		"ai:\n"
		"  provider: claude-code\n"
		"  model: opus\n"
		"  subagent:\n"
		"    enabled: true\n"
		"    state_dir: %s/subagent\n"
		"    job_ttl_seconds: %u\n"
		"session:\n"
		"  persist_dir: %s/state\n"
		"  command_allowed_users: [\"someone\"]\n"
		"channels:\n"
		"  sink:\n"
		"    track_messages: \"true\"\n"
		"cron:\n"
		"  - name: one\n"
		"    schedule: \"0-9 23 31 12 *\"\n"
		"    payload_kind: shell_command\n"
		"    command: \"sh %s/job\"\n"
		"    suppress_heartbeat_ok: true\n"
		"    output:\n"
		"      channel: sink\n"
		"      room: r\n"
		"  - name: two\n"
		"    schedule: \"10-19 23 31 12 *\"\n"
		"    payload_kind: shell_command\n"
		"    command: \"sh %s/job2\"\n"
		"    output:\n"
		"      channel: sink\n"
		"      room: r\n"
		"  - name: dump\n"
		"    schedule: \"20-29 23 31 12 *\"\n"
		"    payload_kind: thread_dump\n"
		"    output:\n"
		"      channel: sink\n"
		"      room: r\n"
		"commands:\n"
		"  - name: run\n"
		"    payload_kind: shell_command\n"
		"    command: \"sh %s/job3\"\n",
		fx->dir, fx->dir, ttl, fx->dir, fx->dir, fx->dir, fx->dir);

	g_assert_true(g_file_set_contents(fx->config_path, config, -1, NULL));
}

static void
fx_init_ttl(Fx *fx, guint ttl)
{
	g_autoptr(GError) error = NULL;

	fx->dir = g_dir_make_tmp("lc-output-XXXXXX", NULL);
	fx->config_path = in_dir(fx, "config.yaml");
	write_config(fx, ttl);
	fx->sink = g_object_new(TEST_TYPE_SINK, NULL);
	fx->app = lc_app_new_embedded(fx->config_path, NULL, NULL);
	g_assert_true(lc_app_start_embedded(fx->app, &error));
	g_assert_no_error(error);
	g_assert_true(lc_channel_manager_register(
		lc_app_get_channel_manager(fx->app), LC_CHANNEL(fx->sink)));
}

static void
fx_init(Fx *fx)
{
	fx_init_ttl(fx, 86400);
}

static void
fx_drop_app(Fx *fx)
{
	if (fx->app == NULL)
		return;
	lc_app_stop_embedded(fx->app);
	lc_channel_manager_unregister(lc_app_get_channel_manager(fx->app),
	                              "sink");
	g_clear_object(&fx->app);
}

static void
fx_clear(Fx *fx)
{
	g_autofree gchar *cmd = g_strdup_printf("rm -rf '%s'", fx->dir);

	fx_drop_app(fx);
	pump_for(50);
	g_clear_object(&fx->sink);
	g_assert_cmpint(system(cmd), ==, 0);
	g_free(fx->config_path);
	g_free(fx->dir);
}

static const LcOutboundMessage *
sent(Fx *fx, guint i)
{
	g_assert_cmpuint(fx->sink->sent->len, >, i);
	return g_ptr_array_index(fx->sink->sent, i);
}

static const gchar *
body(Fx *fx, guint i)
{
	return lc_outbound_message_get_body(sent(fx, i));
}

static void
assert_says(Fx *fx, guint i, const gchar *words)
{
	if (strstr(body(fx, i), words) == NULL)
		g_error("message %u does not say '%s': %.300s", i, words,
		        body(fx, i));
}

/* The rows of what was spent; the app is stopped first, which writes them. */
static GPtrArray *
usage_rows(Fx *fx)
{
	g_autofree gchar *path = g_build_filename(fx->dir, "state",
	                                          "libreclaw.db", NULL);
	g_autoptr(LcDatabase) db = LC_DATABASE(lc_sqlite_database_new());
	g_autoptr(GError) error = NULL;
	GPtrArray *rows;

	fx_drop_app(fx);
	g_assert_true(lc_database_open(db, path, &error));
	g_assert_no_error(error);
	rows = lc_database_query_token_usage(db, NULL, NULL, 0, 100, &error);
	g_assert_no_error(error);
	lc_database_close(db);
	return rows;
}

/* ── Jobs ────────────────────────────────────────────────────────── */

typedef enum {
	OUT_TEXT,
	OUT_FIFO,     /* read till somebody writes to it */
	OUT_ZERO,     /* read for ever */
	OUT_NONE
} OutKind;

static gchar *
job_path(Fx *fx, guint n, const gchar *ending)
{
	return g_strdup_printf("%s/subagent/jobs/"
	                       "00000000-0000-4000-8000-%012u.%s", fx->dir, n,
	                       ending);
}

static gboolean
job_has(Fx *fx, guint n, const gchar *ending)
{
	g_autofree gchar *path = job_path(fx, n, ending);

	return g_file_test(path, G_FILE_TEST_EXISTS);
}

/*
 * A job that has ended.  @session and @room are where it was asked for;
 * @room is NULL for one that no channel asked for.  @tokens is what it spent,
 * 0 for a shell job.  Returns its number, when the app has been told.
 */
static guint
put_job(
	Fx          *fx,
	const gchar *session,
	const gchar *room,
	OutKind      kind,
	const gchar *text,
	gssize       length,
	guint        tokens
){
	guint n = ++fx->jobs;
	g_autofree gchar *state = job_path(fx, n, "json");
	g_autofree gchar *out = job_path(fx, n, "out");
	g_autofree gchar *usage = job_path(fx, n, "usage.json");
	g_autofree gchar *done = job_path(fx, n, "done");
	g_autofree gchar *origin = room != NULL
		? g_strdup_printf(",\"origin_channel\":\"sink\","
		                  "\"origin_room\":\"%s\"", room)
		: g_strdup("");
	g_autofree gchar *json = g_strdup_printf(
		"{\"id\":\"00000000-0000-4000-8000-%012u\",\"pid\":1,"
		"\"command\":\"true\",\"label\":\"job %u\",\"started_at\":1,"
		"\"session_key\":\"%s\"%s}", n, n, session, origin);

	switch (kind) {
	case OUT_TEXT:
		g_assert_true(g_file_set_contents(out, text, length, NULL));
		break;
	case OUT_FIFO:
		g_assert_cmpint(mkfifo(out, 0600), ==, 0);
		break;
	case OUT_ZERO:
		g_assert_cmpint(symlink("/dev/zero", out), ==, 0);
		break;
	case OUT_NONE:
		break;
	}
	if (tokens > 0) {
		g_autofree gchar *spent = g_strdup_printf(
			"{\"provider\":\"claude-code\",\"model\":\"m\","
			"\"input_tokens\":%u,\"output_tokens\":1}", tokens);

		g_assert_true(g_file_set_contents(usage, spent, -1, NULL));
	}
	g_assert_true(g_file_set_contents(state, json, -1, NULL));
	g_assert_true(g_file_set_contents(done, "0\n", -1, NULL));
	PUMP_UNTIL(job_has(fx, n, "announced"));
	return n;
}

typedef struct {
	gchar *path;
	gchar *text;
	guint  after_ms;
} Feed;

static gpointer
feed_main(gpointer data)
{
	Feed *feed = data;
	gint fd;

	g_usleep(feed->after_ms * 1000);
	fd = open(feed->path, O_WRONLY | O_CLOEXEC);
	g_assert_cmpint(fd, >=, 0);
	g_assert_cmpint(write(fd, feed->text, strlen(feed->text)), ==,
	                strlen(feed->text));
	close(fd);
	g_free(feed->path);
	g_free(feed->text);
	g_free(feed);
	return NULL;
}

/* Whoever reads the output of job @n gets @text, in a while. */
static GThread *
feed(Fx *fx, guint n, const gchar *ending, const gchar *text, guint after_ms)
{
	Feed *feed = g_new0(Feed, 1);

	feed->path = job_path(fx, n, ending);
	feed->text = g_strdup(text);
	feed->after_ms = after_ms;
	return g_thread_new("feed", feed_main, feed);
}

static void
write_script(Fx *fx, const gchar *name, const gchar *text)
{
	g_autofree gchar *path = in_dir(fx, name);

	g_assert_true(g_file_set_contents(path, text, -1, NULL));
}

/* Runs the cron job whose schedule begins at minute @from. */
static void
run_cron(Fx *fx, gint from)
{
	static gint minute;    /* a job runs once in one */
	struct tm when = { 0 };

	when.tm_min = from + minute++ % 10;
	when.tm_hour = 23;
	when.tm_mday = 31;
	when.tm_mon = 11;
	when.tm_year = 126;
	when.tm_isdst = -1;
	lc_cron_scheduler_test_tick_at(lc_app_get_cron_scheduler(fx->app),
	                               (gint64)mktime(&when));
}

static void
say(Fx *fx, const gchar *text)
{
	LcInboundMessage *msg = lc_inbound_message_new(
		"sink", "someone", "Someone", "r", NULL, text, 0);

	g_signal_emit_by_name(fx->sink, "message-received", msg);
	lc_inbound_message_free(msg);
}

/* Markdown that takes cmark its time: so many bytes of it. */
#define MUCH(bytes) \
	"yes -- '- *line* with `code` and [a link](http://x/y) in it' " \
	"| head -c " bytes "\n"

/* ── The loop goes on ────────────────────────────────────────────── */

static void
test_loop_cron(void)
{
	Fx fx = { 0 };

	fx_init(&fx);
	write_script(&fx, "job", MUCH("30000000"));
	watch_loop();
	run_cron(&fx, 0);
	PUMP_UNTIL(fx.sink->sent->len == 1);
	pump_for(100);
	assert_loop_went_on("30 MB from a cron job");

	g_assert_cmpuint(strlen(body(&fx, 0)), <, LC_JOB_OUTPUT_MAX + 200);
	g_assert_true(g_str_has_prefix(body(&fx, 0), "- *line* with"));
	assert_says(&fx, 0, "cut here");
	g_assert_nonnull(strstr(lc_outbound_message_get_html_body(
		sent(&fx, 0)), "<em>line</em>"));
	g_assert_cmpuint(lc_cron_scheduler_get_running_count(
		lc_app_get_cron_scheduler(fx.app), "one"), ==, 0);
	fx_clear(&fx);
}

static gsize
resident_mb(void)
{
	g_autofree gchar *text = NULL;
	gulong pages = 0;

	g_assert_true(g_file_get_contents("/proc/self/statm", &text, NULL,
	                                  NULL));
	g_assert_cmpint(sscanf(text, "%*u %lu", &pages), ==, 1);
	return (gsize)pages * (gsize)sysconf(_SC_PAGESIZE) / (1024 * 1024);
}

/*
 * One that never ends writes on and is not stopped, in no memory of ours.
 * When somebody kills it, it is a command that failed, as it always was.
 */
static void
test_loop_cron_endless(void)
{
	Fx fx = { 0 };
	g_autofree gchar *pid_path = NULL;
	g_autofree gchar *pid = NULL;
	gsize before;

	fx_init(&fx);
	pid_path = in_dir(&fx, "pid");
	write_script(&fx, "job", "echo $$ > \"${0%/*}/pid\"; exec yes\n");
	before = resident_mb();
	watch_loop();
	run_cron(&fx, 0);
	pump_for(1000);
	assert_loop_went_on("a cron job without end");
	g_assert_cmpuint(resident_mb(), <, before + 64);
	g_assert_cmpuint(fx.sink->sent->len, ==, 0);

	g_assert_true(g_file_get_contents(pid_path, &pid, NULL, NULL));
	g_assert_cmpint(kill(atoi(pid), SIGTERM), ==, 0);
	PUMP_UNTIL(lc_cron_scheduler_get_running_count(
		lc_app_get_cron_scheduler(fx.app), "one") == 0);
	g_assert_cmpuint(fx.sink->sent->len, ==, 0);
	fx_clear(&fx);
}

/* What is over the limit is not read, and the job is not killed for it: it
 * comes to its end, and the end counts. */
static void
test_cron_goes_on_after_the_limit(void)
{
	Fx fx = { 0 };
	g_autofree gchar *end = NULL;

	fx_init(&fx);
	end = in_dir(&fx, "end");
	write_script(&fx, "job", "set -e\nyes | head -c 3000000\n"
	             "echo more\necho > \"${0%/*}/end\"\n");
	run_cron(&fx, 0);
	PUMP_UNTIL(fx.sink->sent->len == 1);
	g_assert_true(g_file_test(end, G_FILE_TEST_EXISTS));
	assert_says(&fx, 0, "cut here");

	write_script(&fx, "job", "yes | head -c 3000000\nexit 3\n");
	run_cron(&fx, 0);
	PUMP_UNTIL(lc_cron_scheduler_get_running_count(
		lc_app_get_cron_scheduler(fx.app), "one") == 0);
	pump_for(100);
	g_assert_cmpuint(fx.sink->sent->len, ==, 1);
	fx_clear(&fx);
}

/* A command's answer is rendered like a job's.  It has no limit, and 30 MB of
 * it would be a test of how fast this machine copies. */
static void
test_loop_command(void)
{
	Fx fx = { 0 };
	const gchar *html;

	fx_init(&fx);
	write_script(&fx, "job3", MUCH("1000000"));
	lc_job_work_test_set_stall_ms(1000);
	watch_loop();
	say(&fx, "!run");
	PUMP_UNTIL(fx.sink->sent->len == 1);
	pump_for(100);
	assert_loop_went_on("1 MB from a command, rendered for a second");
	lc_job_work_test_set_stall_ms(0);
	html = lc_outbound_message_get_html_body(sent(&fx, 0));
	g_assert_nonnull(html);
	g_assert_cmpuint(strlen(html), >, 1000000);
	fx_clear(&fx);
}

/* A file that is read for a second and a half. */
static void
test_loop_slow_file(void)
{
	Fx fx = { 0 };
	GThread *thread;

	fx_init(&fx);
	thread = feed(&fx, 1, "out", "late words\n", 1500);
	watch_loop();
	/* The FIFO is there before the thread looks for it */
	put_job(&fx, "s", "r", OUT_FIFO, NULL, 0, 0);
	PUMP_UNTIL(fx.sink->sent->len == 1);
	pump_for(100);
	assert_loop_went_on("a file that is slow");
	assert_says(&fx, 0, "late words");
	g_thread_join(thread);
	fx_clear(&fx);
}

/* A usage file that is slow: the other half of the reading. */
static void
test_loop_slow_usage(void)
{
	Fx fx = { 0 };
	g_autoptr(GPtrArray) rows = NULL;
	g_autofree gchar *usage = NULL;
	g_autofree gchar *jobs = NULL;
	GThread *thread;

	fx_init(&fx);
	jobs = in_dir(&fx, "subagent/jobs");
	g_assert_cmpint(g_mkdir_with_parents(jobs, 0700), ==, 0);
	usage = job_path(&fx, 1, "usage.json");
	g_assert_cmpint(mkfifo(usage, 0600), ==, 0);
	thread = feed(&fx, 1, "usage.json",
	              "{\"input_tokens\":7,\"output_tokens\":1}", 1000);
	watch_loop();
	put_job(&fx, "s", "r", OUT_TEXT, "words", -1, 0);
	PUMP_UNTIL(fx.sink->sent->len == 1);
	pump_for(100);
	assert_loop_went_on("a usage file that is slow");
	g_thread_join(thread);
	rows = usage_rows(&fx);
	g_assert_cmpuint(rows->len, ==, 1);
	fx_clear(&fx);
}

/* One without end: the start of it is all that is read. */
static void
test_loop_file_without_end(void)
{
	Fx fx = { 0 };

	fx_init(&fx);
	watch_loop();
	put_job(&fx, "s", "r", OUT_ZERO, NULL, 0, 0);
	PUMP_UNTIL(fx.sink->sent->len == 1);
	pump_for(100);
	assert_loop_went_on("a file without end");
	g_assert_cmpuint(strlen(body(&fx, 0)), <, LC_JOB_REPORT_MAX + 400);
	g_assert_true(g_utf8_validate(body(&fx, 0), -1, NULL));
	fx_clear(&fx);
}

static void
assert_billed(GPtrArray *rows, gint64 tokens, guint times)
{
	guint n = 0;
	guint i;

	for (i = 0; i < rows->len; i++)
		n += ((LcDbTokenUsage *)g_ptr_array_index(rows, i))
			->input_tokens == tokens;
	g_assert_cmpuint(n, ==, times);
}

/* ── Order ───────────────────────────────────────────────────────── */

/*
 * The first job's output is slow, the next ones are there at once: they wait
 * in the same session, and in the same room also from another; the other
 * room's does not.
 */
static void
test_order_subagent(void)
{
	Fx fx = { 0 };
	GThread *thread;

	fx_init(&fx);
	put_job(&fx, "s", "r", OUT_FIFO, NULL, 0, 0);
	put_job(&fx, "s", "r", OUT_TEXT, "second", -1, 0);
	put_job(&fx, "t", "r", OUT_TEXT, "third", -1, 0);
	put_job(&fx, "u", "other", OUT_TEXT, "elsewhere", -1, 0);
	PUMP_UNTIL(fx.sink->sent->len == 1);
	assert_says(&fx, 0, "elsewhere");
	pump_for(300);
	g_assert_cmpuint(fx.sink->sent->len, ==, 1);

	thread = feed(&fx, 1, "out", "first", 0);
	PUMP_UNTIL(fx.sink->sent->len == 4);
	assert_says(&fx, 1, "first");
	assert_says(&fx, 2, "second");
	assert_says(&fx, 3, "third");
	g_thread_join(thread);
	fx_clear(&fx);
}

/* !stop gives up the report that is still read.  What waited behind it in
 * the room, from another session, goes on, and the job is billed. */
static void
test_order_stopped(void)
{
	Fx fx = { 0 };
	g_autoptr(GPtrArray) rows = NULL;
	GThread *thread;
	guint i;

	fx_init(&fx);
	put_job(&fx, "sink:r:someone", "r", OUT_FIFO, NULL, 0, 55);
	put_job(&fx, "t", "r", OUT_TEXT, "behind it", -1, 0);
	pump_for(200);
	g_assert_cmpuint(fx.sink->sent->len, ==, 0);
	say(&fx, "!stop");
	PUMP_UNTIL(fx.sink->sent->len == 2);
	thread = feed(&fx, 1, "out", "given up", 0);
	g_thread_join(thread);
	pump_for(300);
	g_assert_cmpuint(fx.sink->sent->len, ==, 2);
	for (i = 0; i < 2; i++)
		if (strstr(body(&fx, i), "behind it") != NULL)
			break;
	g_assert_cmpuint(i, <, 2);
	rows = usage_rows(&fx);
	assert_billed(rows, 55, 1);
	fx_clear(&fx);
}

/* Waits for the script that makes the file @name, and for its output. */
static void
wait_ended(Fx *fx, const gchar *name)
{
	g_autofree gchar *path = in_dir(fx, name);

	PUMP_UNTIL(g_file_test(path, G_FILE_TEST_EXISTS));
	pump_for(300);
}

/* A long text that is rendered on a worker for a while, and short ones that
 * need none: a command's in the same conversation, and a cron job's. */
static void
test_order_rendered(void)
{
	Fx fx = { 0 };

	fx_init(&fx);
	write_script(&fx, "job3", "yes '*long*' | head -c 20000\n"
	             "echo > \"${0%/*}/end\"\n");
	lc_job_work_test_set_stall_ms(2000);
	say(&fx, "!run");
	wait_ended(&fx, "end");
	g_assert_cmpuint(fx.sink->sent->len, ==, 0);

	write_script(&fx, "job3", "echo short\necho > \"${0%/*}/end2\"\n");
	write_script(&fx, "job2", "echo cron\n");
	say(&fx, "!run");
	wait_ended(&fx, "end2");
	run_cron(&fx, 10);
	PUMP_UNTIL(fx.sink->sent->len == 3);
	lc_job_work_test_set_stall_ms(0);
	g_assert_true(g_str_has_prefix(body(&fx, 0), "*long*"));
	g_assert_cmpstr(body(&fx, 1), ==, "short");
	g_assert_cmpstr(body(&fx, 2), ==, "cron");
	fx_clear(&fx);
}

/* A file that is not read in time does not keep the others for ever; what
 * the job spent is billed when it is known. */
static void
test_late(void)
{
	Fx fx = { 0 };
	g_autoptr(GPtrArray) rows = NULL;
	GThread *thread;

	fx_init(&fx);
	put_job(&fx, "s", "r", OUT_FIFO, NULL, 0, 5);
	put_job(&fx, "s", "r", OUT_TEXT, "second", -1, 0);
	pump_for(1000);
	g_assert_cmpuint(fx.sink->sent->len, ==, 0);
	PUMP_UNTIL(fx.sink->sent->len == 2);
	assert_says(&fx, 0, "job 1");
	assert_says(&fx, 0, "not read in time");
	assert_says(&fx, 1, "second");

	thread = feed(&fx, 1, "out", "too late", 0);
	g_thread_join(thread);
	pump_for(300);
	g_assert_cmpuint(fx.sink->sent->len, ==, 2);
	rows = usage_rows(&fx);
	g_assert_cmpuint(rows->len, ==, 1);
	fx_clear(&fx);
}

/* ── The limits ──────────────────────────────────────────────────── */

/* Characters of three bytes, at three offsets, so that two cuts are in the
 * middle of one. */
static void
test_cut_subagent(void)
{
	Fx fx = { 0 };
	guint pad;

	fx_init(&fx);
	for (pad = 0; pad < 3; pad++) {
		g_autoptr(GString) text = g_string_new("BEGIN");
		g_autofree gchar *whole = NULL;
		guint64 omitted = 0;
		const gchar *note;
		guint i;

		for (i = 0; i < 1000000; i++)
			g_string_append(text, "\xe6\xbc\xa2");
		for (i = 0; i < pad; i++)
			g_string_append_c(text, 'z');
		g_string_append(text, "END");
		put_job(&fx, "s", "r", OUT_TEXT, text->str, (gssize)text->len,
		        0);
		PUMP_UNTIL(fx.sink->sent->len == pad + 1);

		g_assert_true(g_utf8_validate(body(&fx, pad), -1, NULL));
		g_assert_null(strstr(body(&fx, pad), "\xef\xbf\xbd"));
		g_assert_null(strstr(body(&fx, pad), "BEGIN"));
		g_assert_cmpuint(strlen(body(&fx, pad)), <,
		                 LC_JOB_REPORT_MAX + 400);
		assert_says(&fx, pad, "END");
		whole = g_strdup_printf("`libreclaw subagent result "
			"00000000-0000-4000-8000-%012u` has the whole",
			pad + 1);
		assert_says(&fx, pad, whole);

		/* What is said to be missing and what is there make the whole */
		note = strstr(body(&fx, pad), "[... ");
		g_assert_nonnull(note);
		omitted = g_ascii_strtoull(note + 5, NULL, 10);
		note = strstr(note, "...]\n") + 5;
		g_assert_cmpuint(omitted + strlen(note) - 1, ==, text->len);
		g_assert_nonnull(lc_outbound_message_get_html_body(
			sent(&fx, pad)));
	}
	fx_clear(&fx);
}

static void
test_cut_cron(void)
{
	Fx fx = { 0 };
	guint pad;

	fx_init(&fx);
	for (pad = 0; pad < 3; pad++) {
		static const gchar *const pads[] = { "", "z", "zz" };
		g_autofree gchar *script = g_strdup_printf(
			"printf '%s'; yes '\xe6\xbc\xa2' | head -60000 "
			"| tr -d '\\n'\n", pads[pad]);
		const gchar *note;

		write_script(&fx, "job", script);
		run_cron(&fx, 0);
		PUMP_UNTIL(fx.sink->sent->len == pad + 1);
		g_assert_true(g_utf8_validate(body(&fx, pad), -1, NULL));
		g_assert_null(strstr(body(&fx, pad), "\xef\xbf\xbd"));
		note = strstr(body(&fx, pad), "\n\n[... cut here");
		g_assert_nonnull(note);
		g_assert_cmpuint(note - body(&fx, pad), <=, LC_JOB_OUTPUT_MAX);
		g_assert_cmpuint(note - body(&fx, pad), >,
		                 LC_JOB_OUTPUT_MAX - 3);
	}
	fx_clear(&fx);
}

/* One byte more or less than fits, and no note without a cut. */
static void
test_cut_exactly(void)
{
	Fx fx = { 0 };
	gint more;

	fx_init(&fx);
	for (more = 0; more < 2; more++) {
		g_autofree gchar *script = g_strdup_printf(
			"head -c %d /dev/zero | tr '\\0' x\n",
			(gint)LC_JOB_OUTPUT_MAX + more);
		g_autofree gchar *text = g_strnfill(
			LC_JOB_REPORT_MAX + (gsize)more, 'x');
		guint i = 2 * (guint)more;

		write_script(&fx, "job", script);
		run_cron(&fx, 0);
		PUMP_UNTIL(fx.sink->sent->len == i + 1);
		g_assert_cmpint(strstr(body(&fx, i), "cut here") != NULL, ==,
		                more);
		put_job(&fx, "s", "r", OUT_TEXT, text, -1, 0);
		PUMP_UNTIL(fx.sink->sent->len == i + 2);
		g_assert_cmpint(strstr(body(&fx, i + 1), " 1 earlier bytes")
		                != NULL, ==, more);
		g_assert_cmpint(strstr(body(&fx, i + 1), "omitted") != NULL,
		                ==, more);
	}
	fx_clear(&fx);
}

static void
test_no_output(void)
{
	Fx fx = { 0 };
	g_autoptr(GPtrArray) rows = NULL;

	fx_init(&fx);
	put_job(&fx, "s", "r", OUT_TEXT, "", 0, 0);
	PUMP_UNTIL(fx.sink->sent->len == 1);
	assert_says(&fx, 0, "(no output)");

	/* It could not be read: said, and the job is billed */
	put_job(&fx, "s", "r", OUT_NONE, NULL, 0, 5);
	PUMP_UNTIL(fx.sink->sent->len == 2);
	assert_says(&fx, 1, "job 2");
	assert_says(&fx, 1, "could not be read");
	g_assert_null(strstr(body(&fx, 1), fx.dir));

	write_script(&fx, "job", "true\n");
	run_cron(&fx, 0);
	PUMP_UNTIL(lc_cron_scheduler_get_running_count(
		lc_app_get_cron_scheduler(fx.app), "one") == 0);
	pump_for(100);
	g_assert_cmpuint(fx.sink->sent->len, ==, 2);

	rows = usage_rows(&fx);
	g_assert_cmpuint(rows->len, ==, 1);
	fx_clear(&fx);
}

/* The answer to an idle check is known before anything is added to it. */
static void
test_heartbeat_ok(void)
{
	Fx fx = { 0 };

	fx_init(&fx);
	write_script(&fx, "job", "echo; echo HEARTBEAT_OK; "
	             "yes | head -c 100000\n");
	run_cron(&fx, 0);
	PUMP_UNTIL(lc_cron_scheduler_get_running_count(
		lc_app_get_cron_scheduler(fx.app), "one") == 0);
	pump_for(100);
	g_assert_cmpuint(fx.sink->sent->len, ==, 0);
	fx_clear(&fx);
}

/* ── Usage ───────────────────────────────────────────────────────── */

/* Once each: with a channel, without one, with none that is known, for a
 * shell job not at all; and not again after a restart. */
static void
test_billed_once(void)
{
	Fx fx = { 0 };
	g_autoptr(GPtrArray) rows = NULL;
	g_autoptr(GError) error = NULL;

	fx_init(&fx);
	put_job(&fx, "s", "r", OUT_TEXT, "a", -1, 101);
	put_job(&fx, "s", NULL, OUT_TEXT, "b", -1, 102);
	put_job(&fx, "s", "r", OUT_TEXT, "c", -1, 0);
	PUMP_UNTIL(fx.sink->sent->len == 2);
	pump_for(200);
	g_assert_cmpuint(fx.sink->sent->len, ==, 2);

	fx_drop_app(&fx);
	fx.app = lc_app_new_embedded(fx.config_path, NULL, NULL);
	g_assert_true(lc_app_start_embedded(fx.app, &error));
	g_assert_no_error(error);
	g_assert_true(lc_channel_manager_register(
		lc_app_get_channel_manager(fx.app), LC_CHANNEL(fx.sink)));
	pump_for(500);
	g_assert_cmpuint(fx.sink->sent->len, ==, 2);

	rows = usage_rows(&fx);
	assert_billed(rows, 101, 1);
	assert_billed(rows, 102, 1);
	g_assert_cmpuint(rows->len, ==, 2);
	fx_clear(&fx);
}

/* ── Stop, reload and dispose ────────────────────────────────────── */

/* As soon as the jobs are told of, when their files may not be read yet:
 * what was announced is sent and billed, before the stop is over. */
static void
test_stop_right_away(void)
{
	Fx fx = { 0 };
	g_autoptr(GPtrArray) rows = NULL;
	guint i;

	fx_init(&fx);
	for (i = 0; i < 5; i++) {
		put_job(&fx, "s", "r", OUT_TEXT, "words", -1, 10 + i);
		put_job(&fx, "s", NULL, OUT_TEXT, "words", -1, 20 + i);
	}
	rows = usage_rows(&fx);
	g_assert_cmpuint(fx.sink->sent->len, ==, 5);
	g_assert_cmpuint(rows->len, ==, 10);
	pump_for(300);
	g_assert_cmpuint(fx.sink->sent->len, ==, 5);
	fx_clear(&fx);
}

/*
 * While an output is read that does not come: the stop does not wait long,
 * the report says so and the job is billed.  The worker ends after the app
 * is gone, and nothing more is sent.
 */
static void
test_stop_while_read(gconstpointer data)
{
	gboolean dispose_only = GPOINTER_TO_INT(data);
	Fx fx = { 0 };
	g_autoptr(GPtrArray) rows = NULL;
	GWeakRef gone;
	GThread *thread;
	gint64 began;

	fx_init(&fx);
	put_job(&fx, "s", "r", OUT_FIFO, NULL, 0, 33);
	pump_for(200);
	g_weak_ref_init(&gone, fx.app);
	began = g_get_monotonic_time();
	if (dispose_only) {
		g_clear_object(&fx.app);
	} else {
		lc_app_stop_embedded(fx.app);
		g_assert_cmpuint(fx.sink->sent->len, ==, 1);
		assert_says(&fx, 0, "not read in time");
	}
	rows = usage_rows(&fx);
	g_assert_cmpint(g_get_monotonic_time() - began, <, 6 * G_USEC_PER_SEC);
	assert_billed(rows, 33, 1);
	g_ptr_array_set_size(fx.sink->sent, 0);

	thread = feed(&fx, 1, "out", "too late", 0);
	g_thread_join(thread);
	pump_for(300);
	g_assert_cmpuint(fx.sink->sent->len, ==, 0);
	g_assert_null(g_weak_ref_get(&gone));
	g_weak_ref_clear(&gone);
	fx_clear(&fx);
}

/* While a long text is rendered: it is sent without its HTML.  And a job
 * that ends after the stop is not. */
static void
test_stop_while_rendered(void)
{
	Fx fx = { 0 };

	fx_init(&fx);
	write_script(&fx, "job3", "yes '*long*' | head -c 20000\n"
	             "echo > \"${0%/*}/end\"\n");
	write_script(&fx, "job", "sleep 4; echo after\n");
	lc_job_work_test_set_stall_ms(4000);
	run_cron(&fx, 0);
	say(&fx, "!run");
	wait_ended(&fx, "end");
	g_assert_cmpuint(fx.sink->sent->len, ==, 0);
	lc_app_stop_embedded(fx.app);
	g_assert_cmpuint(fx.sink->sent->len, ==, 1);
	g_assert_true(g_str_has_prefix(body(&fx, 0), "*long*"));
	pump_for(4500);
	g_assert_cmpuint(fx.sink->sent->len, ==, 1);
	fx_drop_app(&fx);
	pump_for(500);
	lc_job_work_test_set_stall_ms(0);
	g_assert_cmpuint(fx.sink->sent->len, ==, 1);
	fx_clear(&fx);
}

/* A job that ends after the stop is left for the next start. */
static void
test_ended_after_stop(void)
{
	Fx fx = { 0 };
	g_autofree gchar *state = NULL;
	g_autofree gchar *done = NULL;

	fx_init(&fx);
	put_job(&fx, "s", "r", OUT_TEXT, "before", -1, 0);
	PUMP_UNTIL(fx.sink->sent->len == 1);
	lc_app_stop_embedded(fx.app);

	state = job_path(&fx, 2, "json");
	done = job_path(&fx, 2, "done");
	g_assert_true(g_file_set_contents(state, "{\"pid\":1,\"command\":\"c\","
		"\"started_at\":1,\"origin_channel\":\"sink\"}", -1, NULL));
	g_assert_true(g_file_set_contents(done, "0\n", -1, NULL));
	pump_for(500);
	g_assert_false(job_has(&fx, 2, "announced"));
	g_assert_cmpuint(fx.sink->sent->len, ==, 1);
	fx_clear(&fx);
}

static void
test_reload_while_read(void)
{
	Fx fx = { 0 };
	g_autoptr(GPtrArray) rows = NULL;
	GThread *thread;

	fx_init(&fx);
	put_job(&fx, "s", "r", OUT_FIFO, NULL, 0, 44);
	pump_for(100);
	write_config(&fx, 86401);
	lc_app_reload_config_soon(fx.app);
	pump_for(1500);
	g_assert_cmpuint(fx.sink->sent->len, ==, 0);
	thread = feed(&fx, 1, "out", "words", 0);
	PUMP_UNTIL(fx.sink->sent->len == 1);
	assert_says(&fx, 0, "words");
	g_thread_join(thread);
	pump_for(200);
	g_assert_cmpuint(fx.sink->sent->len, ==, 1);
	rows = usage_rows(&fx);
	assert_billed(rows, 44, 1);
	g_assert_cmpuint(rows->len, ==, 1);
	fx_clear(&fx);
}

/* The sweep that announces an old job deletes it next, but not while its
 * files are read; the sweep after that does. */
static void
test_reap_waits(void)
{
	Fx fx = { 0 };
	g_autofree gchar *done = NULL;
	g_autofree gchar *held = NULL;
	struct timespec old[2];
	GThread *thread;
	gint fd;

	fx_init_ttl(&fx, 60);
	done = job_path(&fx, 1, "done");
	put_job(&fx, "s", "r", OUT_FIFO, NULL, 0, 0);
	old[0].tv_sec = old[1].tv_sec = 1000000;
	old[0].tv_nsec = old[1].tv_nsec = 0;
	g_assert_cmpint(utimensat(AT_FDCWD, done, old, 0), ==, 0);

	put_job(&fx, "u", "other", OUT_TEXT, "a sweep", -1, 0);
	PUMP_UNTIL(fx.sink->sent->len == 1);
	pump_for(300);
	g_assert_true(job_has(&fx, 1, "out"));

	/* Kept open, or the feed would be a writer without a reader */
	held = job_path(&fx, 1, "out");
	fd = open(held, O_RDWR | O_CLOEXEC);
	g_assert_cmpint(fd, >=, 0);
	thread = feed(&fx, 1, "out", "words", 0);
	g_thread_join(thread);
	close(fd);
	PUMP_UNTIL(fx.sink->sent->len == 2);
	put_job(&fx, "u", "other", OUT_TEXT, "another", -1, 0);
	PUMP_UNTIL(fx.sink->sent->len == 3);
	put_job(&fx, "u", "other", OUT_TEXT, "and one", -1, 0);
	PUMP_UNTIL(!job_has(&fx, 1, "json"));
	fx_clear(&fx);
}

/* ── A thread dump ───────────────────────────────────────────────── */

static void
test_thread_dump(void)
{
	Fx fx = { 0 };
	g_autofree gchar *old = g_strdup(g_getenv("PATH"));
	g_autofree gchar *path = NULL;
	g_autofree gchar *gdb = NULL;

	fx_init(&fx);
	path = g_strdup_printf("%s:%s", fx.dir, old);
	g_setenv("PATH", path, TRUE);
	gdb = in_dir(&fx, "gdb");

	/*
	 * gdb's, which stops this process while it writes more than a pipe
	 * holds.  It is cut, and the fence is closed before the note.
	 */
	write_script(&fx, "gdb", "#!/bin/sh\n"
	             "[ \"$1 $2 $3\" = \"--batch -q -p\" ] || exit 1\n"
	             "kill -STOP $4\n"
	             "timeout 3 sh -c 'yes frame | head -c 400000'\n"
	             "kill -CONT $4\n");
	g_assert_cmpint(g_chmod(gdb, 0700), ==, 0);
	watch_loop();
	run_cron(&fx, 20);
	PUMP_UNTIL(fx.sink->sent->len == 1);
	pump_for(100);
	assert_loop_went_on("a thread dump of 400 kB");
	assert_says(&fx, 0, "**Thread dump** (gdb, PID");
	assert_says(&fx, 0, "\n```\n\n[... cut here");

	/* Ours, when gdb fails */
	write_script(&fx, "gdb", "#!/bin/sh\necho no; exit 1\n");
	g_assert_cmpint(g_chmod(gdb, 0700), ==, 0);
	run_cron(&fx, 20);
	PUMP_UNTIL(fx.sink->sent->len == 2);
	assert_says(&fx, 1, "frames\n\n```\n#0");

	/* And when there is none */
	g_setenv("PATH", "/nonexistent", TRUE);
	run_cron(&fx, 20);
	PUMP_UNTIL(fx.sink->sent->len == 3);
	assert_says(&fx, 2, "frames\n\n```\n#0");
	g_setenv("PATH", old, TRUE);
	fx_clear(&fx);
}

/* ── The cuts themselves ─────────────────────────────────────────── */

static void
assert_head(const gchar *data, gsize length, gsize max, gboolean more,
            const gchar *expected, gboolean expected_cut)
{
	gboolean cut = more;
	g_autofree gchar *text = lc_output_head(data, length, max, &cut);

	g_assert_cmpstr(text, ==, expected);
	g_assert_cmpint(cut, ==, expected_cut);
}

static void
assert_tail(const gchar *data, gsize length, gsize max, guint64 before,
            const gchar *expected, guint64 expected_before)
{
	g_autofree gchar *text = lc_output_tail(data, length, max, &before);

	g_assert_cmpstr(text, ==, expected);
	g_assert_cmpuint(before, ==, expected_before);
}

static void
test_cuts(void)
{
#define BAD "\xef\xbf\xbd"
	assert_head("", 0, 4, FALSE, "", FALSE);
	assert_head("abcd", 4, 4, FALSE, "abcd", FALSE);
	assert_head("abcde", 5, 4, FALSE, "abcd", TRUE);
	/* The last character is whole, or not there */
	assert_head("ab\xc3\xa9", 4, 4, TRUE, "ab\xc3\xa9", TRUE);
	assert_head("abc\xc3\xa9", 5, 4, FALSE, "abc", TRUE);
	assert_head("a\xf0\x9f\x98", 4, 4, TRUE, "a", TRUE);
	/* Half a character that is all there was is no cut */
	assert_head("ab\xc3", 3, 8, FALSE, "ab" BAD, FALSE);
	/* No UTF-8 at all, which grows when it is made valid */
	assert_head("\xff\xff\xff", 3, 4, FALSE, BAD, TRUE);
	assert_head("a\0b", 3, 8, FALSE, "a" BAD "b", FALSE);

	assert_tail("", 0, 4, 0, "", 0);
	assert_tail("abcd", 4, 4, 0, "abcd", 0);
	assert_tail("abcde", 5, 4, 10, "bcde", 11);
	assert_tail("\xa9" "abc", 4, 4, 7, "abc", 8);
	assert_tail("\xc3\xa9" "abc", 5, 4, 0, "abc", 2);
	assert_tail("\xa9" "a", 2, 8, 0, BAD "a", 0);
	assert_tail("\xff\xff\xff", 3, 4, 0, BAD, 6);
#undef BAD
}

int
main(int argc, char *argv[])
{
	g_autofree gchar *home = g_dir_make_tmp("lc-output-home-XXXXXX", NULL);
	g_autofree gchar *cmd = g_strdup_printf("rm -rf '%s'", home);
	gint rc;

	g_setenv("HOME", home, TRUE);
	g_setenv("XDG_CONFIG_HOME", home, TRUE);
	g_setenv("XDG_DATA_HOME", home, TRUE);
	g_setenv("XDG_STATE_HOME", home, TRUE);
	g_setenv("XDG_CACHE_HOME", home, TRUE);
	g_test_init(&argc, &argv, NULL);
	/* What these tests are about is said in warnings. */
	g_log_set_always_fatal(G_LOG_FATAL_MASK | G_LOG_LEVEL_CRITICAL);

	g_test_add_func("/job-output/loop/cron", test_loop_cron);
	g_test_add_func("/job-output/loop/cron-endless",
	                test_loop_cron_endless);
	g_test_add_func("/job-output/loop/command", test_loop_command);
	g_test_add_func("/job-output/loop/slow-file", test_loop_slow_file);
	g_test_add_func("/job-output/loop/slow-usage", test_loop_slow_usage);
	g_test_add_func("/job-output/loop/file-without-end",
	                test_loop_file_without_end);
	g_test_add_func("/job-output/goes-on-after-the-limit",
	                test_cron_goes_on_after_the_limit);
	g_test_add_func("/job-output/order/subagent", test_order_subagent);
	g_test_add_func("/job-output/order/rendered", test_order_rendered);
	g_test_add_func("/job-output/order/stopped", test_order_stopped);
	g_test_add_func("/job-output/late", test_late);
	g_test_add_func("/job-output/cut/subagent", test_cut_subagent);
	g_test_add_func("/job-output/cut/cron", test_cut_cron);
	g_test_add_func("/job-output/cut/exactly", test_cut_exactly);
	g_test_add_func("/job-output/none", test_no_output);
	g_test_add_func("/job-output/heartbeat-ok", test_heartbeat_ok);
	g_test_add_func("/job-output/billed-once", test_billed_once);
	g_test_add_func("/job-output/stop/right-away", test_stop_right_away);
	g_test_add_data_func("/job-output/stop/while-read",
	                     GINT_TO_POINTER(FALSE), test_stop_while_read);
	g_test_add_data_func("/job-output/stop/dispose-while-read",
	                     GINT_TO_POINTER(TRUE), test_stop_while_read);
	g_test_add_func("/job-output/stop/while-rendered",
	                test_stop_while_rendered);
	g_test_add_func("/job-output/stop/ended-after", test_ended_after_stop);
	g_test_add_func("/job-output/reload", test_reload_while_read);
	g_test_add_func("/job-output/reap", test_reap_waits);
	g_test_add_func("/job-output/thread-dump", test_thread_dump);
	g_test_add_func("/job-output/cuts", test_cuts);

	rc = g_test_run();
	if (system(cmd) != 0)
		g_printerr("could not remove %s\n", home);
	return rc;
}
