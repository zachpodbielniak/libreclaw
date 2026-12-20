/* SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * test-pod-message-events.c - a send's outcome reaches podomation
 *
 * on_message_delivered and on_message_failed were documented, listed in
 * the lc_event module's events and emitted by nothing (VENTURE #840), so
 * a rule written for either never fired.  Every send goes through
 * lc_channel_send_message_async(), which now reports its outcome as
 * LcChannel::message-sent or ::message-failed, and podomation turns
 * those into the two events.
 *
 * Copyright (C) 2026
 */

#include <libreclaw.h>
#include "fake-cli.h"

#include <glib/gstdio.h>
#include <string.h>

#define FAKE_ID      "podfake"
#define DOWN_ROOM    "!down:x"
#define REFUSAL_TEXT "the fake refused it"

static gchar *test_dir;

/* ── A channel that refuses some sends ───────────────────────────── */

#define TEST_TYPE_POD_CHANNEL (test_pod_channel_get_type())
G_DECLARE_FINAL_TYPE(TestPodChannel, test_pod_channel, TEST, POD_CHANNEL,
                     GObject)

struct _TestPodChannel
{
	GObject    parent_instance;
	GPtrArray *attempts; /* "ROOM|BODY" of every send, refused or not */
};

static void test_pod_channel_iface_init(LcChannelInterface *iface);

G_DEFINE_FINAL_TYPE_WITH_CODE(TestPodChannel, test_pod_channel,
                              G_TYPE_OBJECT,
	G_IMPLEMENT_INTERFACE(LC_TYPE_CHANNEL, test_pod_channel_iface_init))

static const gchar *
pod_get_id(LcChannel *channel)
{
	(void)channel;
	return FAKE_ID;
}

static const gchar *
pod_get_display_name(LcChannel *channel)
{
	(void)channel;
	return "Pod fake";
}

static gboolean
pod_is_connected(LcChannel *channel)
{
	(void)channel;
	return TRUE;
}

static void
pod_connect_async(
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
pod_connect_finish(
	LcChannel     *channel,
	GAsyncResult  *result,
	GError       **error
){
	(void)channel;
	return g_task_propagate_boolean(G_TASK(result), error);
}

/*
 * Records the attempt, then refuses anything for DOWN_ROOM and any body
 * starting "boom"; everything else is sent.
 */
static void
pod_send_message_async(
	LcChannel          *channel,
	LcOutboundMessage  *msg,
	GCancellable       *cancellable,
	GAsyncReadyCallback callback,
	gpointer            user_data
){
	TestPodChannel *self = TEST_POD_CHANNEL(channel);
	g_autoptr(GTask) task = g_task_new(self, cancellable, callback,
	                                   user_data);
	const gchar *room = lc_outbound_message_get_target_room(msg);
	const gchar *body = lc_outbound_message_get_body(msg);

	/* Its answer is its own, cancelled or not, as the Matrix channel's. */
	g_task_set_check_cancellable(task, FALSE);
	g_ptr_array_add(self->attempts,
	                g_strdup_printf("%s|%s", room != NULL ? room : "",
	                                body != NULL ? body : ""));

	if (g_strcmp0(room, DOWN_ROOM) == 0 ||
	    (body != NULL && g_str_has_prefix(body, "boom")))
	{
		g_task_return_new_error(task, G_IO_ERROR,
		                        G_IO_ERROR_CONNECTION_REFUSED,
		                        REFUSAL_TEXT);
		return;
	}
	g_task_return_boolean(task, TRUE);
}

static gboolean
pod_send_message_finish(
	LcChannel     *channel,
	GAsyncResult  *result,
	GError       **error
){
	(void)channel;
	return g_task_propagate_boolean(G_TASK(result), error);
}

static void
test_pod_channel_iface_init(LcChannelInterface *iface)
{
	iface->get_id              = pod_get_id;
	iface->get_display_name    = pod_get_display_name;
	iface->is_connected        = pod_is_connected;
	iface->connect_async       = pod_connect_async;
	iface->connect_finish      = pod_connect_finish;
	iface->send_message_async  = pod_send_message_async;
	iface->send_message_finish = pod_send_message_finish;
}

static void
test_pod_channel_finalize(GObject *object)
{
	TestPodChannel *self = TEST_POD_CHANNEL(object);

	g_ptr_array_unref(self->attempts);
	G_OBJECT_CLASS(test_pod_channel_parent_class)->finalize(object);
}

static void
test_pod_channel_class_init(TestPodChannelClass *klass)
{
	G_OBJECT_CLASS(klass)->finalize = test_pod_channel_finalize;
}

static void
test_pod_channel_init(TestPodChannel *self)
{
	self->attempts = g_ptr_array_new_with_free_func(g_free);
}

/* How many attempts were made to @room. */
static guint
attempts_to(
	TestPodChannel *channel,
	const gchar    *room
){
	g_autofree gchar *prefix = g_strconcat(room, "|", NULL);
	guint n = 0;
	guint i;

	for (i = 0; i < channel->attempts->len; i++)
		if (g_str_has_prefix(g_ptr_array_index(channel->attempts, i),
		                     prefix))
			n++;
	return n;
}

/* The body of the first attempt to @room, or NULL. */
static const gchar *
first_body_to(
	TestPodChannel *channel,
	const gchar    *room
){
	g_autofree gchar *prefix = g_strconcat(room, "|", NULL);
	guint i;

	for (i = 0; i < channel->attempts->len; i++) {
		const gchar *a = g_ptr_array_index(channel->attempts, i);

		if (g_str_has_prefix(a, prefix))
			return a + strlen(prefix);
	}
	return NULL;
}

/* ── Loop helpers, each with a watchdog ──────────────────────────── */

static gboolean
on_deadline(gpointer user_data)
{
	*(gboolean *)user_data = TRUE;
	return G_SOURCE_REMOVE;
}

/*
 * Runs the default context until @done or fifteen seconds; blocks in
 * GLib between events rather than sleeping.
 */
#define PUMP_UNTIL(done) \
	do { \
		gboolean expired_ = FALSE; \
		guint watchdog_ = g_timeout_add_seconds(15, on_deadline, \
		                                        &expired_); \
		while (!(done) && !expired_) \
			g_main_context_iteration(NULL, TRUE); \
		if (!expired_) \
			g_source_remove(watchdog_); \
		g_assert_true(done); \
	} while (0)

/* Runs the default context for @ms milliseconds, whatever happens. */
static void
pump_for(guint ms)
{
	gboolean expired = FALSE;

	g_timeout_add(ms, on_deadline, &expired);
	while (!expired)
		g_main_context_iteration(NULL, TRUE);
}

/* ── The app ─────────────────────────────────────────────────────── */

typedef struct {
	gchar          *dir;
	LcApp          *app;
	TestPodChannel *channel;
	LcPodomation   *pod;
} Fx;

static void
remove_tree(const gchar *dir)
{
	g_autoptr(GDir) handle = g_dir_open(dir, 0, NULL);
	const gchar *name;

	if (handle == NULL)
		return;
	while ((name = g_dir_read_name(handle)) != NULL) {
		g_autofree gchar *path = g_build_filename(dir, name, NULL);

		if (g_file_test(path, G_FILE_TEST_IS_DIR) &&
		    !g_file_test(path, G_FILE_TEST_IS_SYMLINK))
			remove_tree(path);
		else
			g_unlink(path);
	}
	g_rmdir(dir);
}

/*
 * An embedded app with the fake channel registered and, when @dsl is
 * not NULL, podomation running @dsl against it.
 */
static void
fx_init(
	Fx          *fx,
	const gchar *dsl
){
	g_autofree gchar *config_path = NULL;
	g_autofree gchar *config = NULL;
	g_autoptr(GError) error = NULL;

	fx->dir = g_build_filename(test_dir, "fx-XXXXXX", NULL);
	g_assert_nonnull(g_mkdtemp(fx->dir));

	config_path = g_build_filename(fx->dir, "config.yaml", NULL);
	config = g_strdup_printf(
		"agent:\n"
		"  name: podevents\n"
		"  workspace: %s\n"
		"ai:\n"
		"  provider: grok-build\n"
		"  model: grok-4.7\n",
		fx->dir);
	g_assert_true(g_file_set_contents(config_path, config, -1, NULL));

	fx->app = lc_app_new_embedded(config_path, NULL, NULL);
	g_assert_true(lc_app_start_embedded(fx->app, &error));
	g_assert_no_error(error);

	fx->channel = g_object_new(TEST_TYPE_POD_CHANNEL, NULL);
	g_assert_true(lc_channel_manager_register(
		lc_app_get_channel_manager(fx->app), LC_CHANNEL(fx->channel)));

	if (dsl != NULL) {
		g_autofree gchar *pod_path = NULL;
		g_autofree gchar *indented = NULL;
		g_autofree gchar *pod_yaml = NULL;
		g_auto(GStrv) lines = g_strsplit(dsl, "\n", -1);
		g_autoptr(LcConfig) pod_config = lc_config_new();

		indented = g_strjoinv("\n    ", lines);
		pod_yaml = g_strconcat("podomation:\n"
		                       "  enabled: \"true\"\n"
		                       "  dsl: |\n"
		                       "    ", indented, "\n", NULL);
		pod_path = g_build_filename(fx->dir, "pod.yaml", NULL);
		g_assert_true(g_file_set_contents(pod_path, pod_yaml, -1, NULL));
		g_assert_true(lc_config_load_from_path(pod_config, pod_path,
		                                       &error));
		g_assert_no_error(error);

		fx->pod = lc_podomation_new(pod_config);
		lc_podomation_set_app(fx->pod, fx->app);
		g_assert_true(lc_podomation_start(fx->pod, &error));
		g_assert_no_error(error);
		g_assert_true(lc_podomation_is_running(fx->pod));
	}
}

static void
fx_clear(Fx *fx)
{
	if (fx->pod != NULL) {
		lc_podomation_stop(fx->pod);
		/* Before the app: its module disconnects from the app's signals. */
		g_clear_object(&fx->pod);
	}
	lc_channel_manager_unregister(lc_app_get_channel_manager(fx->app),
	                              FAKE_ID);
	lc_app_stop_embedded(fx->app);
	g_clear_object(&fx->app);
	g_clear_object(&fx->channel);
	remove_tree(fx->dir);
	g_clear_pointer(&fx->dir, g_free);
}

/* Sends @body to @room on the fake, fire and forget. */
static void
send_to(
	Fx          *fx,
	const gchar *room,
	const gchar *body
){
	LcOutboundMessage *msg;

	msg = lc_outbound_message_new(FAKE_ID, room, NULL, body, NULL, NULL);
	lc_channel_send_message_async(LC_CHANNEL(fx->channel), msg, NULL, NULL,
	                              NULL);
	lc_outbound_message_free(msg);
}

/* ── The channel's own signals ───────────────────────────────────── */

typedef struct {
	guint   sent;
	guint   failed;
	gchar  *sent_body;
	gchar  *failed_room;
	gchar  *failed_body;
	GError *failed_error;
	/* What lc_channel_send_message_finish() told the caller. */
	guint   finished;
	gboolean finish_ok;
	GError *finish_error;
} Seen;

static void
on_message_sent(
	LcChannel         *channel,
	LcOutboundMessage *msg,
	gpointer           user_data
){
	Seen *seen = user_data;

	(void)channel;
	seen->sent++;
	g_free(seen->sent_body);
	seen->sent_body = g_strdup(lc_outbound_message_get_body(msg));
}

static void
on_message_failed(
	LcChannel         *channel,
	LcOutboundMessage *msg,
	const GError      *error,
	gpointer           user_data
){
	Seen *seen = user_data;

	(void)channel;
	seen->failed++;
	g_free(seen->failed_room);
	g_free(seen->failed_body);
	g_clear_error(&seen->failed_error);
	seen->failed_room = g_strdup(lc_outbound_message_get_target_room(msg));
	seen->failed_body = g_strdup(lc_outbound_message_get_body(msg));
	seen->failed_error = g_error_copy(error);
}

static void
on_send_done(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	Seen *seen = user_data;

	g_clear_error(&seen->finish_error);
	seen->finish_ok = lc_channel_send_message_finish(LC_CHANNEL(source),
	                                                 result,
	                                                 &seen->finish_error);
	seen->finished++;
}

static void
seen_clear(Seen *seen)
{
	g_free(seen->sent_body);
	g_free(seen->failed_room);
	g_free(seen->failed_body);
	g_clear_error(&seen->failed_error);
	g_clear_error(&seen->finish_error);
}

/*
 * Every send reports its outcome on the channel, fire-and-forget or not,
 * and a caller that asked for the result still gets the channel's own:
 * TRUE, or the channel's error unchanged.
 */
static void
test_channel_reports_outcome(void)
{
	Fx fx = { NULL, NULL, NULL, NULL };
	Seen seen = { 0 };
	LcOutboundMessage *msg;

	fx_init(&fx, NULL);
	g_signal_connect(fx.channel, "message-sent",
	                 G_CALLBACK(on_message_sent), &seen);
	g_signal_connect(fx.channel, "message-failed",
	                 G_CALLBACK(on_message_failed), &seen);

	/* Fire and forget. */
	send_to(&fx, "!r:x", "hello");
	PUMP_UNTIL(seen.sent == 1);
	g_assert_cmpstr(seen.sent_body, ==, "hello");

	send_to(&fx, "!r:x", "boom once");
	PUMP_UNTIL(seen.failed == 1);
	g_assert_cmpstr(seen.failed_room, ==, "!r:x");
	g_assert_cmpstr(seen.failed_body, ==, "boom once");
	g_assert_error(seen.failed_error, G_IO_ERROR,
	               G_IO_ERROR_CONNECTION_REFUSED);
	g_assert_cmpstr(seen.failed_error->message, ==, REFUSAL_TEXT);

	/* With a callback: the caller's answer is the channel's. */
	msg = lc_outbound_message_new(FAKE_ID, "!r:x", NULL, "fine", NULL, NULL);
	lc_channel_send_message_async(LC_CHANNEL(fx.channel), msg, NULL,
	                              on_send_done, &seen);
	lc_outbound_message_free(msg);
	PUMP_UNTIL(seen.finished == 1);
	g_assert_true(seen.finish_ok);
	g_assert_no_error(seen.finish_error);
	g_assert_cmpuint(seen.sent, ==, 2);

	msg = lc_outbound_message_new(FAKE_ID, "!r:x", NULL, "boom twice", NULL,
	                              NULL);
	lc_channel_send_message_async(LC_CHANNEL(fx.channel), msg, NULL,
	                              on_send_done, &seen);
	lc_outbound_message_free(msg);
	PUMP_UNTIL(seen.finished == 2);
	g_assert_false(seen.finish_ok);
	g_assert_error(seen.finish_error, G_IO_ERROR,
	               G_IO_ERROR_CONNECTION_REFUSED);
	g_assert_cmpuint(seen.failed, ==, 2);

	/*
	 * A cancelled caller still gets the channel's own error, not
	 * GTask's G_IO_ERROR_CANCELLED in its place: the Matrix channel
	 * answers a cancelled upload with LC_ERROR_CHANNEL_SEND.
	 */
	{
		g_autoptr(GCancellable) cancel = g_cancellable_new();

		g_cancellable_cancel(cancel);
		msg = lc_outbound_message_new(FAKE_ID, "!r:x", NULL, "boom cancelled",
		                              NULL, NULL);
		lc_channel_send_message_async(LC_CHANNEL(fx.channel), msg, cancel,
		                              on_send_done, &seen);
		lc_outbound_message_free(msg);
		PUMP_UNTIL(seen.finished == 3);
		g_assert_false(seen.finish_ok);
		g_assert_error(seen.finish_error, G_IO_ERROR,
		               G_IO_ERROR_CONNECTION_REFUSED);
	}

	g_signal_handlers_disconnect_by_data(fx.channel, &seen);
	seen_clear(&seen);
	fx_clear(&fx);
}

/*
 * A pod rule receives both events with the documented payload: channel,
 * room, body, and error for a failure.
 */
static void
test_rule_receives_events(void)
{
	Fx fx = { NULL, NULL, NULL, NULL };
	const gchar *notice;

	fx_init(&fx,
		"pod lc = lc_event->new();\n"
		"lc->on_message_failed => lc_event->send_notice(\"" FAKE_ID "\","
		" \"!alerts:x\", \"failed {event->channel} {event->room}"
		" {event->body}: {event->error}\");\n"
		"lc->on_message_delivered => lc_event->send_notice(\"" FAKE_ID "\","
		" \"!log:x\", \"delivered {event->channel} {event->room}"
		" {event->body}\");");

	send_to(&fx, "!r:x", "boom now");
	PUMP_UNTIL(attempts_to(fx.channel, "!alerts:x") == 1);
	notice = first_body_to(fx.channel, "!alerts:x");
	g_assert_cmpstr(notice, ==,
	                "failed " FAKE_ID " !r:x boom now: " REFUSAL_TEXT);

	send_to(&fx, "!r:x", "hello");
	PUMP_UNTIL(attempts_to(fx.channel, "!log:x") == 1);
	notice = first_body_to(fx.channel, "!log:x");
	g_assert_cmpstr(notice, ==, "delivered " FAKE_ID " !r:x hello");

	/*
	 * The rules' own notices were sent (to !alerts:x and !log:x) and
	 * raised nothing: one notice each, however long we wait.
	 */
	pump_for(300);
	g_assert_cmpuint(attempts_to(fx.channel, "!alerts:x"), ==, 1);
	g_assert_cmpuint(attempts_to(fx.channel, "!log:x"), ==, 1);

	fx_clear(&fx);
}

/*
 * A rule reporting failures to a room that is down does not feed
 * itself: the rule's own failed notice raises no event, so one failure
 * is one notice attempt, not a loop.
 */
static void
test_rule_cannot_feed_itself(void)
{
	Fx fx = { NULL, NULL, NULL, NULL };

	fx_init(&fx,
		"pod lc = lc_event->new();\n"
		"lc->on_message_failed => lc_event->send_notice(\"" FAKE_ID "\","
		" \"" DOWN_ROOM "\", \"failed: {event->error}\");");

	send_to(&fx, "!r:x", "boom");
	PUMP_UNTIL(attempts_to(fx.channel, DOWN_ROOM) == 1);
	pump_for(300);
	g_assert_cmpuint(attempts_to(fx.channel, DOWN_ROOM), ==, 1);
	g_assert_cmpuint(fx.channel->attempts->len, ==, 2);

	fx_clear(&fx);
}

int
main(int argc, char *argv[])
{
	g_autofree gchar *dir = g_dir_make_tmp("lc-pod-events-XXXXXX", NULL);
	int rc;

	/* The app writes sessions and state; keep all of it out of $HOME.
	 * Before g_test_init(), since GLib caches these on first use. */
	g_setenv("HOME", dir, TRUE);
	g_setenv("XDG_CONFIG_HOME", dir, TRUE);
	g_setenv("XDG_DATA_HOME", dir, TRUE);
	g_setenv("XDG_STATE_HOME", dir, TRUE);
	g_setenv("XDG_CACHE_HOME", dir, TRUE);
	test_dir = dir;
	/* No turn runs here; a stand-in refuses at once if one ever does. */
	fake_cli_install(dir, "GROK_PATH", "grok");

	g_test_init(&argc, &argv, NULL);
	g_test_log_set_fatal_handler(fake_cli_failure_not_fatal, NULL);

	g_test_add_func("/pod-message-events/channel-reports-outcome",
	                test_channel_reports_outcome);
	g_test_add_func("/pod-message-events/rule-receives-events",
	                test_rule_receives_events);
	g_test_add_func("/pod-message-events/rule-cannot-feed-itself",
	                test_rule_cannot_feed_itself);

	rc = g_test_run();
	remove_tree(dir);
	return rc;
}
