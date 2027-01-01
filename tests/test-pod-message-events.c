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
#include "podomation/lc-pod-module-private.h"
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

/* ── Verdicts from real rules ────────────────────────────────────── */

/*
 * block_message and modify_message, from DSL rules through the real
 * engine.  The engine runs a rule on a per-pod instance, which never saw
 * the context the filters used to set on the module they emit from, so
 * both calls did nothing.
 */

#define POD "pod lc = lc_event->new();\n"

static LcInboundMessage *
filter_in(
	LcPodomation *pod,
	const gchar  *body
){
	LcInboundMessage *msg;
	LcInboundMessage *out;

	msg = lc_inbound_message_new("c", "s", "S", "r", NULL, body, 0);
	out = lc_podomation_filter_inbound(pod, msg);
	lc_inbound_message_free(msg);
	return out;
}

static LcOutboundMessage *
filter_out(
	LcPodomation *pod,
	const gchar  *body
){
	LcOutboundMessage *msg;
	LcOutboundMessage *out;

	msg = lc_outbound_message_new("c", "r", NULL, body, NULL, NULL);
	out = lc_podomation_filter_outbound(pod, msg);
	lc_outbound_message_free(msg);
	return out;
}

/*
 * Runs @dsl on one message.  @expected is what comes back: NULL when the
 * message is to be blocked.
 */
static void
check_verdict(
	const gchar *dsl,
	gboolean     outbound,
	const gchar *expected
){
	Fx fx = { NULL, NULL, NULL, NULL };

	fx_init(&fx, dsl);
	if (outbound) {
		LcOutboundMessage *out = filter_out(fx.pod, "ORIGINAL");

		g_assert_cmpstr(out != NULL ? lc_outbound_message_get_body(out)
		                : NULL, ==, expected);
		lc_outbound_message_free(out);
	} else {
		LcInboundMessage *out = filter_in(fx.pod, "ORIGINAL");

		g_assert_cmpstr(out != NULL ? lc_inbound_message_get_body(out)
		                : NULL, ==, expected);
		g_clear_pointer(&out, lc_inbound_message_free);
	}
	fx_clear(&fx);
}

static void
test_rule_blocks_inbound(void)
{
	check_verdict(POD "lc->on_message => lc_event->block_message(\"no\");",
	              FALSE, NULL);
	check_verdict(POD "lc->on_message => lc->block_message(\"no\");",
	              FALSE, NULL);
}

static void
test_rule_modifies_inbound(void)
{
	check_verdict(POD "lc->on_message => lc_event->modify_message(\"NEW\");",
	              FALSE, "NEW");
	check_verdict(POD "lc->on_message => lc->modify_message(\"NEW\");",
	              FALSE, "NEW");
}

static void
test_rule_blocks_outbound(void)
{
	check_verdict(POD "lc->on_response => lc_event->block_message(\"no\");",
	              TRUE, NULL);
	check_verdict(POD "lc->on_response => lc->block_message(\"no\");",
	              TRUE, NULL);
}

static void
test_rule_modifies_outbound(void)
{
	check_verdict(POD "lc->on_response => lc_event->modify_message(\"NEW\");",
	              TRUE, "NEW");
	check_verdict(POD "lc->on_response => lc->modify_message(\"NEW\");",
	              TRUE, "NEW");
}

/* Two pods with rules on the same event: BLOCK wins, in either order. */
static void
test_block_wins_across_pods(void)
{
	guint out;

	for (out = 0; out < 2; out++) {
		const gchar *ev = out ? "on_response" : "on_message";
		g_autofree gchar *block_first = g_strdup_printf(
			"pod a = lc_event->new();\n"
			"pod b = lc_event->new();\n"
			"a->%s => lc_event->block_message(\"no\");\n"
			"b->%s => lc_event->modify_message(\"NEW\");", ev, ev);
		g_autofree gchar *block_last = g_strdup_printf(
			"pod a = lc_event->new();\n"
			"pod b = lc_event->new();\n"
			"a->%s => lc_event->modify_message(\"NEW\");\n"
			"b->%s => lc_event->block_message(\"no\");", ev, ev);

		check_verdict(block_first, out != 0, NULL);
		check_verdict(block_last, out != 0, NULL);
	}
}

/* The same rules on an engine the embedder owns and has started. */
static void
test_external_engine(void)
{
	Fx fx = { NULL, NULL, NULL, NULL };
	g_autoptr(PodEngine) engine = pod_engine_new();
	g_autoptr(LcConfig) config = lc_config_new();
	g_autoptr(LcPodomation) pod = NULL;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *path = NULL;
	LcInboundMessage *in;
	LcOutboundMessage *out;

	fx_init(&fx, NULL);
	path = g_build_filename(fx.dir, "shared.yaml", NULL);
	g_assert_true(g_file_set_contents(path,
		"podomation:\n"
		"  enabled: \"true\"\n"
		"  dsl: |\n"
		"    pod lc = lc_event->new();\n"
		"    lc->on_message => lc_event->block_message(\"no\");\n"
		"    lc->on_response => lc_event->modify_message(\"NEW\");\n",
		-1, NULL));
	g_assert_true(lc_config_load_from_path(config, path, &error));
	pod_config_set_handler_timeout_seconds(pod_engine_get_config(engine),
	                                       0);
	g_assert_true(pod_engine_start_embedded(engine, &error));
	g_assert_no_error(error);

	pod = lc_podomation_new_with_engine(config, engine);
	lc_podomation_set_app(pod, fx.app);
	g_assert_true(lc_podomation_start(pod, &error));
	g_assert_no_error(error);

	in = filter_in(pod, "ORIGINAL");
	g_assert_null(in);
	out = filter_out(pod, "ORIGINAL");
	g_assert_nonnull(out);
	g_assert_cmpstr(lc_outbound_message_get_body(out), ==, "NEW");
	lc_outbound_message_free(out);

	lc_podomation_stop(pod);
	g_clear_object(&pod);
	fx_clear(&fx);
	pod_engine_stop(engine);
	g_clear_object(&engine);
}

/* A rewrite changes the words and nothing else about the sender. */
static void
test_modify_keeps_inbound_fields(void)
{
	Fx fx = { NULL, NULL, NULL, NULL };
	g_autoptr(LcAttachment) file = NULL;
	LcInboundMessage *msg;
	LcInboundMessage *out;

	fx_init(&fx, POD "lc->on_message => lc_event->modify_message(\"NEW\");");
	msg = lc_inbound_message_new("c", "s", "S", "r", "thread", "ORIGINAL", 0);
	lc_inbound_message_set_sender_trusted(msg, FALSE);
	lc_inbound_message_set_overrides_allowed(msg, FALSE);
	file = lc_attachment_new(LC_ATTACHMENT_KIND_FILE, "note.txt",
	                         "text/plain", NULL, NULL, 0);
	lc_inbound_message_add_attachment(msg, file);

	out = lc_podomation_filter_inbound(fx.pod, msg);
	g_assert_nonnull(out);
	g_assert_cmpstr(lc_inbound_message_get_body(out), ==, "NEW");
	g_assert_false(lc_inbound_message_get_sender_trusted(out));
	g_assert_false(lc_inbound_message_get_overrides_allowed(out));
	g_assert_cmpstr(lc_inbound_message_get_thread_id(out), ==, "thread");
	g_assert_cmpuint(lc_inbound_message_get_attachments(out)->len, ==, 1);

	lc_inbound_message_free(out);
	lc_inbound_message_free(msg);
	fx_clear(&fx);
}

/*
 * A rewritten reply keeps where it goes and what it carries, and loses
 * the HTML and the parts, which are the old words.
 */
static void
test_modify_keeps_outbound_fields(void)
{
	Fx fx = { NULL, NULL, NULL, NULL };
	g_autoptr(LcAttachment) file = NULL;
	LcOutboundMessage *msg;
	LcOutboundMessage *out;

	fx_init(&fx, POD "lc->on_response => lc_event->modify_message(\"NEW\");");
	msg = lc_outbound_message_new("c", "r", "u", "ORIGINAL", "<b>old</b>",
	                              "thread");
	lc_outbound_message_add_mention(msg, "@a:x");
	file = lc_attachment_new(LC_ATTACHMENT_KIND_FILE, "note.txt",
	                         "text/plain", NULL, NULL, 0);
	lc_outbound_message_add_attachment(msg, file);
	lc_outbound_message_add_segment(msg, "ORIG", NULL);
	lc_outbound_message_add_segment(msg, "INAL", NULL);
	lc_outbound_message_set_failure(msg, "ORIGINAL");

	out = lc_podomation_filter_outbound(fx.pod, msg);
	g_assert_nonnull(out);
	g_assert_cmpstr(lc_outbound_message_get_body(out), ==, "NEW");
	g_assert_cmpstr(lc_outbound_message_get_target_room(out), ==, "r");
	g_assert_cmpstr(lc_outbound_message_get_target_user(out), ==, "u");
	g_assert_cmpstr(lc_outbound_message_get_thread_id(out), ==, "thread");
	g_assert_cmpuint(lc_outbound_message_get_mentions(out)->len, ==, 1);
	g_assert_cmpuint(lc_outbound_message_get_attachments(out)->len, ==, 1);
	/* Still a failed turn, and none of the replaced words say so. */
	g_assert_cmpstr(lc_outbound_message_get_failure(out), ==,
	                "the turn ended in an error");
	g_assert_null(lc_outbound_message_get_html_body(out));
	g_assert_null(lc_outbound_message_get_segments(out));

	lc_outbound_message_free(out);
	lc_outbound_message_free(msg);
	fx_clear(&fx);
}

/*
 * A rule wider than the two events that carry a message: on the others
 * there is nothing to block, which must not count against the pod.
 */
static void
test_rule_on_other_events(void)
{
	Fx fx = { NULL, NULL, NULL, NULL };
	GLogLevelFlags fatal;
	LcInboundMessage *out;
	guint i;

	fx_init(&fx, POD
		"lc->on_* where event->body == \"spam\"\n"
		"    => lc_event->block_message(\"no\");");
	fatal = g_log_set_always_fatal(G_LOG_FATAL_MASK);
	/* Six on_message_delivered: one more than turns a pod off. */
	for (i = 0; i < 6; i++)
		send_to(&fx, "!r:x", "spam");
	pump_for(200);
	g_assert_cmpuint(attempts_to(fx.channel, "!r:x"), ==, 6);

	out = filter_in(fx.pod, "spam");
	g_assert_null(out);
	g_log_set_always_fatal(fatal);
	fx_clear(&fx);
}

/*
 * Every form in which a rule may run on the response holds a live reply
 * back, also those no list of bindings shows; a rule on something else does
 * not (VENTURE #1144).  Rules that were stopped do as well: nobody runs
 * them, and the reply is not filtered.
 */
static void
test_rules_hold_reply_parts(void)
{
	static const gchar *const rules[] = {
		POD "lc->on_response => lc_event->block_message(\"no\");",
		POD "lc->on_* => lc_event->block_message(\"no\");",
		POD "lc->*response => lc_event->block_message(\"no\");",
		POD "retry(2) {\n"
		"  lc->on_* => lc_event->block_message(\"no\");\n};",
		POD "try {\n"
		"  lc->on_response => lc_event->dump_providers();\n"
		"} on_error { };",
	};
	static const gchar *const others[] = {
		POD "lc->on_message => lc_event->block_message(\"no\");",
		POD "lc->on_config* => lc_event->dump_providers();",
		POD,
		"",
	};
	guint i;

	for (i = 0; i < G_N_ELEMENTS(rules); i++) {
		Fx fx = { NULL, NULL, NULL, NULL };

		fx_init(&fx, rules[i]);
		g_test_message("%s", rules[i]);
		g_assert_true(lc_podomation_blocks_reply_parts(fx.pod));
		lc_podomation_stop(fx.pod);
		g_assert_true(lc_podomation_blocks_reply_parts(fx.pod));
		fx_clear(&fx);
	}

	for (i = 0; i < G_N_ELEMENTS(others); i++) {
		Fx fx = { NULL, NULL, NULL, NULL };

		fx_init(&fx, others[i]);
		g_test_message("%s", others[i]);
		g_assert_false(lc_podomation_blocks_reply_parts(fx.pod));
		fx_clear(&fx);
	}
}

/* ── A handler that waits ────────────────────────────────────────── */

/*
 * slow->hang() parks its pipe until the test answers it, as an http or ai
 * handler does until its far end answers.
 */
#define TEST_TYPE_SLOW (test_slow_get_type())
G_DECLARE_FINAL_TYPE(TestSlow, test_slow, TEST, SLOW, PodModule)

struct _TestSlow
{
	PodModule parent_instance;
};

static PodPending *slow_pending; /* the completer's reference */
static GVariant   *slow_event;   /* what the last one was called for */

static gboolean
slow_handle_event(
	PodEventHandler  *handler,
	const gchar      *name,
	GVariant         *event_data,
	GVariant         *params,
	GVariant        **result
){
	PodPending *pending = pod_pending_begin(0);

	(void)handler;
	(void)name;
	(void)params;
	g_clear_pointer(&slow_event, g_variant_unref);
	slow_event = g_variant_ref(event_data);
	g_assert_nonnull(pending);
	g_assert_null(slow_pending);
	slow_pending = pod_pending_ref(pending);
	return pod_pending_wait(pending, result, NULL);
}

static const gchar *const *
slow_get_supported_handlers(PodEventHandler *handler)
{
	static const gchar *const names[] = { "hang", NULL };

	(void)handler;
	return names;
}

static void
test_slow_handler_iface_init(PodEventHandlerInterface *iface)
{
	iface->handle_event           = slow_handle_event;
	iface->get_supported_handlers = slow_get_supported_handlers;
}

G_DEFINE_FINAL_TYPE_WITH_CODE(TestSlow, test_slow, POD_TYPE_MODULE,
	G_IMPLEMENT_INTERFACE(POD_TYPE_EVENT_HANDLER,
	                      test_slow_handler_iface_init))

static const gchar *
slow_get_name(PodModule *module)
{
	(void)module;
	return "slow";
}

static gboolean
slow_activate(PodModule *module)
{
	(void)module;
	return TRUE;
}

static void
test_slow_class_init(TestSlowClass *klass)
{
	POD_MODULE_CLASS(klass)->get_name = slow_get_name;
	POD_MODULE_CLASS(klass)->activate = slow_activate;
}

static void
test_slow_init(TestSlow *self)
{
	(void)self;
}

static guint unapplied;    /* warnings that a verdict went nowhere */
static gchar *last_unapplied;

static void
count_unapplied(
	const gchar    *domain,
	GLogLevelFlags  level,
	const gchar    *message,
	gpointer        user_data
){
	if (strstr(message, "it was NOT blocked") != NULL) {
		unapplied++;
		g_free(last_unapplied);
		last_unapplied = g_strdup(message);
		/* A log handler may come back in: no lock is held here. */
		lc_pod_verdict_close(NULL);
	}
	g_log_default_handler(domain, level, message, user_data);
}

/* An engine of a host's with the slow module, and our rules on it. */
static LcPodomation *
shared_pod(
	Fx          *fx,
	PodEngine   *engine,
	const gchar *rest
){
	g_autoptr(LcConfig) config = lc_config_new();
	g_autoptr(GError) error = NULL;
	g_autofree gchar *path = g_build_filename(fx->dir, "late.yaml", NULL);
	g_autofree gchar *yaml = g_strconcat("podomation:\n"
	                                     "  enabled: \"true\"\n",
	                                     rest, NULL);
	LcPodomation *pod;

	g_assert_true(g_file_set_contents(path, yaml, -1, NULL));
	g_assert_true(lc_config_load_from_path(config, path, &error));
	pod_config_set_handler_timeout_seconds(pod_engine_get_config(engine),
	                                       0);
	g_assert_true(pod_module_manager_register(
		pod_engine_get_module_manager(engine),
		g_object_new(TEST_TYPE_SLOW, NULL)));
	g_assert_true(pod_engine_start_embedded(engine, &error));
	g_assert_no_error(error);
	pod = lc_podomation_new_with_engine(config, engine);
	lc_podomation_set_app(pod, fx->app);
	lc_podomation_start(pod, &error);
	g_assert_no_error(error);
	return pod;
}

/*
 * A caller that cannot wait: a rule that does is given up, and the message
 * was not filtered.  Held back then, or let through where the configuration
 * says so.  The rule's pod is not turned off for it, and a rule of another
 * pod is not kept from its verdict.
 */
static void
test_caller_that_cannot_wait(gconstpointer data)
{
	gboolean pass = GPOINTER_TO_INT(data);
	Fx fx = { NULL, NULL, NULL, NULL };
	g_autoptr(PodEngine) engine = pod_engine_new();
	g_autoptr(LcPodomation) pod = NULL;
	g_autofree gchar *rules = NULL;
	GLogLevelFlags fatal;
	guint i;

	fx_init(&fx, NULL);
	rules = g_strconcat(pass
		? "  message_rules: { on_unfiltered: pass }\n" : "",
		"  dsl: |\n"
		"    pod lc = lc_event->new();\n"
		"    lc->on_message where event->body =~ \"spam\"\n"
		"        => slow->hang() | lc_event->block_message(\"no\");\n"
		"    lc->on_message where event->body == \"bad\"\n"
		"        => lc_event->block_message(\"no\");\n"
		"    pod other = lc_event->new();\n"
		"    other->on_message where event->body == \"spam, bad\"\n"
		"        => lc_event->block_message(\"no\");\n", NULL);
	pod = shared_pod(&fx, engine, rules);
	fatal = g_log_set_always_fatal(G_LOG_FATAL_MASK);

	for (i = 0; i < 6; i++) {
		LcInboundMessage *out = filter_in(pod, "spam");

		g_assert_cmpint(out != NULL, ==, pass);
		g_clear_pointer(&out, lc_inbound_message_free);
		g_assert_nonnull(slow_pending);
		pod_pending_complete(g_steal_pointer(&slow_pending), NULL, NULL);
		out = filter_in(pod, "spam, bad");
		g_assert_null(out);
		pod_pending_complete(g_steal_pointer(&slow_pending), NULL, NULL);
		out = filter_in(pod, "hello");
		g_assert_nonnull(out);
		lc_inbound_message_free(out);
	}
	g_assert_null(filter_in(pod, "bad"));

	g_log_set_always_fatal(fatal);
	lc_podomation_stop(pod);
	g_clear_object(&pod);
	fx_clear(&fx);
	pod_engine_stop(engine);
}

/*
 * A handler that goes on after its message was decided and calls
 * block_message then: nothing is blocked, neither that message nor the one
 * of the moment, and the log says so once a minute, without its text.
 */
static void
test_late_verdict(void)
{
	Fx fx = { NULL, NULL, NULL, NULL };
	g_autoptr(PodEngine) engine = pod_engine_new();
	g_autoptr(LcPodomation) pod = NULL;
	g_autoptr(GVariant) params =
		g_variant_ref_sink(g_variant_new("(s)", "no"));
	GLogLevelFlags fatal;
	guint handler;
	guint i;

	fx_init(&fx, NULL);
	pod = shared_pod(&fx, engine,
		"  message_rules: { on_unfiltered: pass }\n"
		"  dsl: |\n"
		"    pod lc = lc_event->new();\n"
		"    lc->on_message where event->body == \"spam\"\n"
		"        => slow->hang();\n"
		"    lc->on_message where event->body == \"bad\"\n"
		"        => lc_event->block_message(\"no\");\n");

	unapplied = 0;
	fatal = g_log_set_always_fatal(G_LOG_FATAL_MASK);
	handler = g_log_set_handler("LibreClaw", G_LOG_LEVEL_WARNING,
	                            count_unapplied, NULL);
	{
		LcInboundMessage *out = filter_in(pod, "spam");

		g_assert_nonnull(out);
		lc_inbound_message_free(out);
	}
	for (i = 0; i < 7; i++) {
		if (i == 6)
			lc_pod_verdict_set_log_interval(0);
		g_assert_true(pod_event_handler_handle_event(
			POD_EVENT_HANDLER(lc_podomation_get_module(pod)),
			LC_POD_HANDLER_BLOCK_MESSAGE, slow_event, params, NULL));
		if (i == 0) {
			g_assert_cmpuint(unapplied, ==, 1);
			g_assert_nonnull(strstr(last_unapplied,
			                        "(channel 'c', room 'r')"));
			g_assert_null(strstr(last_unapplied, "spam"));
			g_assert_null(strstr(last_unapplied, "has gone through"));
		}
	}
	lc_pod_verdict_set_log_interval(60 * G_USEC_PER_SEC);
	g_assert_cmpuint(unapplied, ==, 2);
	g_assert_nonnull(strstr(last_unapplied, " 5 more like this"));
	g_clear_pointer(&last_unapplied, g_free);
	g_clear_pointer(&slow_event, g_variant_unref);
	pod_pending_complete(g_steal_pointer(&slow_pending), NULL, NULL);
	g_assert_null(filter_in(pod, "bad"));

	g_log_remove_handler("LibreClaw", handler);
	g_log_set_always_fatal(fatal);
	lc_podomation_stop(pod);
	g_clear_object(&pod);
	fx_clear(&fx);
	pod_engine_stop(engine);
}

/*
 * On a shared engine the lc_event template is registered after start, so
 * it is never activated and pod_module_deactivate() does nothing. stop()
 * still has to drop the handlers it put on the app: they hold the
 * LcPodomation, which is gone once the caller drops it, and the engine
 * keeps the module until the engine itself goes.
 */
static void
test_shared_stop_disconnects(void)
{
	Fx fx = { NULL, NULL, NULL, NULL };
	g_autoptr(PodEngine) engine = pod_engine_new();
	g_autoptr(LcConfig) config = lc_config_new();
	g_autoptr(LcPodomation) pod = NULL;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *path = NULL;

	fx_init(&fx, NULL);
	path = g_build_filename(fx.dir, "shared.yaml", NULL);
	g_assert_true(g_file_set_contents(path,
		"podomation:\n"
		"  enabled: \"true\"\n"
		"  dsl: |\n"
		"    pod lc = lc_event->new();\n"
		"    lc->on_message => lc_event->block_message(\"no\");\n",
		-1, NULL));
	g_assert_true(lc_config_load_from_path(config, path, &error));
	g_assert_no_error(error);
	g_assert_true(pod_engine_start_embedded(engine, &error));
	g_assert_no_error(error);

	pod = lc_podomation_new_with_engine(config, engine);
	lc_podomation_set_app(pod, fx.app);
	g_assert_true(lc_podomation_start(pod, &error));
	g_assert_no_error(error);
	g_assert_false(pod_module_is_active(
		POD_MODULE(lc_podomation_get_module(pod))));

	lc_podomation_stop(pod);
	g_clear_object(&pod);

	/* The app goes while the engine still holds the module. The
	 * handlers have to be gone already: disconnecting them here, from
	 * the module's finalize, reads objects the app has freed. */
	fx_clear(&fx);
	pod_engine_stop(engine);
	g_clear_object(&engine);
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

	g_test_add_func("/pod-verdict/inbound-block", test_rule_blocks_inbound);
	g_test_add_func("/pod-verdict/inbound-modify",
	                test_rule_modifies_inbound);
	g_test_add_func("/pod-verdict/outbound-block", test_rule_blocks_outbound);
	g_test_add_func("/pod-verdict/outbound-modify",
	                test_rule_modifies_outbound);
	g_test_add_func("/pod-verdict/block-wins-across-pods",
	                test_block_wins_across_pods);
	g_test_add_func("/pod-verdict/external-engine", test_external_engine);
	g_test_add_func("/pod-verdict/shared-stop-disconnects",
	                test_shared_stop_disconnects);
	g_test_add_func("/pod-verdict/modify-keeps-inbound-fields",
	                test_modify_keeps_inbound_fields);
	g_test_add_func("/pod-verdict/modify-keeps-outbound-fields",
	                test_modify_keeps_outbound_fields);
	g_test_add_func("/pod-verdict/other-events", test_rule_on_other_events);
	g_test_add_func("/pod-verdict/rules-hold-reply-parts",
	                test_rules_hold_reply_parts);
	g_test_add_data_func("/pod-verdict/cannot-wait/block",
	                     GINT_TO_POINTER(FALSE),
	                     test_caller_that_cannot_wait);
	g_test_add_data_func("/pod-verdict/cannot-wait/pass",
	                     GINT_TO_POINTER(TRUE),
	                     test_caller_that_cannot_wait);
	g_test_add_func("/pod-verdict/late", test_late_verdict);

	rc = g_test_run();
	remove_tree(dir);
	return rc;
}
