/* SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * test-pod-hold.c - a message and a reply wait for their podomation rules
 *                   (VENTURE #1144)
 *
 * Copyright (C) 2026
 *
 * A real embedded app on a host's engine with a module of this test's:
 * park->hold(TEXT) waits until the test answers it, as an http handler does
 * for its far end; park->fail() fails; park->nest() waits in a main loop of
 * its own.  The `claude` is a shell script that answers "re WORD" to a
 * message that holds a word w-..., fails for w-error and writes each word to
 * the file "turns" and each prompt to "prompts".
 */

#include <libreclaw.h>
#include "core/lc-app-private.h"
#ifndef HOLD_BASE
#include "podomation/lc-podomation-private.h"
#else
#define lc_app_test_forget_notices(app) ((void)(app))
#endif

#include "channel/lc-webhook-channel-private.h"
#include "cron/lc-cron-scheduler-private.h"

#include <gio/gunixsocketaddress.h>
#include <glib/gstdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define NOTICE "Your message was not processed: its filter did not finish."
#define UNSENT "The reply was not sent: its filter did not finish."

static gboolean
on_time(gpointer user_data)
{
	*(gboolean *)user_data = TRUE;
	return G_SOURCE_REMOVE;
}

/* Blocks in the loop between events; fails after twenty seconds. */
#define PUMP_UNTIL(done) \
	do { \
		gboolean late_ = FALSE; \
		guint guard_ = g_timeout_add_seconds(20, on_time, &late_); \
		guint tick_ = g_timeout_add(20, on_tick, NULL); \
		while (!(done) && !late_) \
			g_main_context_iteration(NULL, TRUE); \
		g_source_remove(tick_); \
		if (!late_) \
			g_source_remove(guard_); \
		g_assert_true(done); \
	} while (0)

static guint ticks;
static gint64 last_tick;
static gint64 longest_gap;

static gboolean
on_tick(gpointer user_data)
{
	gint64 now = g_get_monotonic_time();

	(void)user_data;
	if (last_tick != 0)
		longest_gap = MAX(longest_gap, now - last_tick);
	last_tick = now;
	ticks++;
	return G_SOURCE_CONTINUE;
}

/* The loop for @ms, with a timer that has to go on ticking. */
static void
pump_for(guint ms)
{
	gboolean over = FALSE;
	guint tick = g_timeout_add(10, on_tick, NULL);

	ticks = 0;
	last_tick = 0;
	longest_gap = 0;
	g_timeout_add(ms, on_time, &over);
	while (!over)
		g_main_context_iteration(NULL, TRUE);
	g_source_remove(tick);
}

/* ── The module that waits ───────────────────────────────────────── */

#define TEST_TYPE_PARK (test_park_get_type())
G_DECLARE_FINAL_TYPE(TestPark, test_park, TEST, PARK, PodModule)

struct _TestPark {
	PodModule parent_instance;
};

typedef struct {
	gchar      *text;
	PodPending *pending;
	gint64      since;
} Parked;

static GPtrArray *parked;      /* Parked*: not answered yet, oldest first */
static GPtrArray *notes;       /* what park->note() was given */
static guint      cancelled;   /* waits that ended with CANCELLED */
static gboolean   nest_go;
static guint      nested;      /* park->nest() calls on the stack */
static guint      deepest;
static GPtrArray *events;      /* GVariant*: what park->note() was called for */
static PodModule *late_module; /* asked to block by a wait that was cancelled */

static void
parked_free(gpointer data)
{
	Parked *one = data;

	if (one->pending != NULL)
		pod_pending_complete(one->pending, NULL, NULL);
	g_free(one->text);
	g_free(one);
}

static gboolean
park_handle_event(
	PodEventHandler  *handler,
	const gchar      *name,
	GVariant         *event_data,
	GVariant         *params,
	GVariant        **result
){
	g_autoptr(GError) error = NULL;
	const gchar *text = "";
	PodPending *pending;
	Parked *one;

	(void)handler;
	if (params != NULL && g_variant_is_of_type(params, G_VARIANT_TYPE_TUPLE)
	    && g_variant_n_children(params) > 0)
		g_variant_get_child(params, 0, "&s", &text);

	if (strcmp(name, "fail") == 0)
		return FALSE;
	if (strcmp(name, "note") == 0) {
		g_ptr_array_add(notes, g_strdup(text));
		g_ptr_array_add(events, g_variant_ref(event_data));
		return TRUE;
	}
	if (strcmp(name, "nest") == 0) {
		nested++;
		deepest = MAX(deepest, nested);
		while (!nest_go)
			g_main_context_iteration(NULL, TRUE);
		nested--;
		return TRUE;
	}

	pending = pod_pending_begin(0);
	g_assert_nonnull(pending);
	one = g_new0(Parked, 1);
	one->text = g_strdup(text);
	one->pending = pod_pending_ref(pending);
	one->since = g_get_monotonic_time();
	g_ptr_array_add(parked, one);
	if (pod_pending_wait(pending, result, &error))
		return TRUE;
	if (g_error_matches(error, G_IO_ERROR, G_IO_ERROR_CANCELLED)) {
		cancelled++;
		if (late_module != NULL)
			g_assert_true(pod_event_handler_handle_event(
				POD_EVENT_HANDLER(late_module),
				LC_POD_HANDLER_BLOCK_MESSAGE, event_data,
				params, NULL));
	}
	return FALSE;
}

static const gchar *const *
park_get_supported_handlers(PodEventHandler *handler)
{
	static const gchar *const names[] = {
		"hold", "fail", "note", "nest", NULL
	};

	(void)handler;
	return names;
}

static void
test_park_handler_iface_init(PodEventHandlerInterface *iface)
{
	iface->handle_event           = park_handle_event;
	iface->get_supported_handlers = park_get_supported_handlers;
}

G_DEFINE_FINAL_TYPE_WITH_CODE(TestPark, test_park, POD_TYPE_MODULE,
	G_IMPLEMENT_INTERFACE(POD_TYPE_EVENT_HANDLER,
	                      test_park_handler_iface_init))

static const gchar *
park_get_name(PodModule *module)
{
	(void)module;
	return "park";
}

static gboolean
park_activate(PodModule *module)
{
	(void)module;
	return TRUE;
}

static void
test_park_class_init(TestParkClass *klass)
{
	POD_MODULE_CLASS(klass)->get_name = park_get_name;
	POD_MODULE_CLASS(klass)->activate = park_activate;
}

static void
test_park_init(TestPark *self)
{
	(void)self;
}

/* How many wait whose text holds @word. */
static guint
waiting(const gchar *word)
{
	guint n = 0;
	guint i;

	for (i = 0; i < parked->len; i++)
		n += strstr(((Parked *)g_ptr_array_index(parked, i))->text,
		            word) != NULL;
	return n;
}

/* Answers the oldest that waits with @word, as a success or a failure. */
static void
answer(const gchar *word, gboolean ok)
{
	guint i;

	for (i = 0; i < parked->len; i++) {
		Parked *one = g_ptr_array_index(parked, i);

		if (strstr(one->text, word) == NULL)
			continue;
		pod_pending_complete(g_steal_pointer(&one->pending), NULL,
			ok ? NULL : g_error_new_literal(G_IO_ERROR,
				G_IO_ERROR_FAILED, "the far end said no"));
		g_ptr_array_remove_index(parked, i);
		return;
	}
	g_error("nothing waits with '%s'", word);
}

/* ── The channel ─────────────────────────────────────────────────── */

#define TEST_TYPE_SINK (test_sink_get_type())
G_DECLARE_FINAL_TYPE(TestSink, test_sink, TEST, SINK, GObject)

struct _TestSink {
	GObject    parent_instance;
	GPtrArray *sent;     /* "ROOM|THREAD|BODY" */
	GPtrArray *failed;   /* each one's failure, "" for none */
	gboolean   typing;   /* in room "r" */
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
	TestSink *self = TEST_SINK(channel);
	g_autoptr(GTask) task = g_task_new(self, cancellable, callback,
	                                   user_data);
	const gchar *thread = lc_outbound_message_get_thread_id(msg);
	const gchar *failure = lc_outbound_message_get_failure(msg);

	g_ptr_array_add(self->sent, g_strdup_printf("%s|%s|%s",
		lc_outbound_message_get_target_room(msg),
		thread != NULL ? thread : "",
		lc_outbound_message_get_body(msg)));
	g_ptr_array_add(self->failed, g_strdup(failure != NULL ? failure : ""));
	g_task_return_boolean(task, TRUE);
}

static void
sink_set_typing(LcChannel *channel, const gchar *room_id, gboolean typing)
{
	if (g_strcmp0(room_id, "r") == 0)
		TEST_SINK(channel)->typing = typing;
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

static GString *streamed;    /* what it was shown of turns, when not NULL */

static void
sink_send_delta(
	LcChannel          *channel,
	const gchar        *room_id,
	const gchar        *message_id,
	const LcReplyDelta *delta
){
	(void)channel;
	(void)room_id;
	(void)message_id;
	if (streamed != NULL)
		g_string_append_printf(streamed, "[delta:%s]",
			lc_reply_delta_get_text(delta) != NULL
				? lc_reply_delta_get_text(delta) : "");
}

static void
sink_send_step(
	LcChannel        *channel,
	const gchar      *room_id,
	const LcTurnStep *step
){
	LcTurnStep *shown = (LcTurnStep *)step;
	const gchar *text = lc_turn_step_get_text(shown);
	const gchar *tool = lc_turn_step_get_tool_name(shown);
	const gchar *detail = lc_turn_step_get_detail(shown);

	(void)channel;
	(void)room_id;
	if (streamed != NULL)
		g_string_append_printf(streamed, "[step:%s:%s:%s]",
			tool != NULL ? tool : "", text != NULL ? text : "",
			detail != NULL ? detail : "");
}

static LcChannelCapability
sink_get_capabilities(LcChannel *channel)
{
	(void)channel;
	return streamed != NULL ? LC_CHANNEL_CAPABILITY_STEPS : 0;
}

static void
test_sink_iface_init(LcChannelInterface *iface)
{
	iface->get_capabilities    = sink_get_capabilities;
	iface->send_reply_delta    = sink_send_delta;
	iface->send_step           = sink_send_step;
	iface->get_id              = sink_get_id;
	iface->get_display_name    = sink_get_id;
	iface->is_connected        = sink_is_connected;
	iface->connect_async       = sink_connect_async;
	iface->connect_finish      = sink_finish;
	iface->disconnect_async    = sink_connect_async;
	iface->disconnect_finish   = sink_finish;
	iface->send_message_async  = sink_send_message_async;
	iface->send_message_finish = sink_finish;
	iface->set_typing          = sink_set_typing;
}

G_DEFINE_FINAL_TYPE_WITH_CODE(TestSink, test_sink, G_TYPE_OBJECT,
	G_IMPLEMENT_INTERFACE(LC_TYPE_CHANNEL, test_sink_iface_init))

static void
test_sink_finalize(GObject *object)
{
	g_ptr_array_unref(TEST_SINK(object)->sent);
	g_ptr_array_unref(TEST_SINK(object)->failed);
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
	self->sent = g_ptr_array_new_with_free_func(g_free);
	self->failed = g_ptr_array_new_with_free_func(g_free);
}

/* ── The app ─────────────────────────────────────────────────────── */

typedef struct {
	gchar     *dir;
	gchar     *config_path;
	PodEngine *engine;
	LcApp     *app;
	TestSink  *sink;
} Fx;

static gchar   *more_channels;   /* of the configuration, or NULL */
static gchar   *more_ai;         /* the same */
static gboolean no_pod;          /* without the pod made from lc_event */

/*
 * @settings: lines for podomation.message_rules, or NULL
 * @rules: the DSL; a line for each
 * @extra: more of the file, or NULL
 */
static void
write_config(
	Fx          *fx,
	const gchar *settings,
	const gchar *rules,
	const gchar *extra
){
	g_auto(GStrv) lines = g_strsplit(rules, "\n", -1);
	g_autofree gchar *dsl = g_strjoinv("\n    ", lines);
	g_autofree gchar *config = g_strdup_printf(
		"agent:\n"
		"  name: hold\n"
		"  workspace: %s\n"
		"ai:\n"
		"  provider: claude-code\n"
		"  model: opus\n"
		"  steer: false\n"
		"%s"
		"session:\n"
		"  persist_dir: %s/state\n"
		"  command_allowed_users: [\"someone\"]\n"
		"channels:\n"
		"  sink:\n"
		"    track_messages: \"true\"\n"
		"%s"
		"podomation:\n"
		"  enabled: \"true\"\n"
		"%s%s"
		"  dsl: |\n"
		"    %s\n"
		"    %s\n"
		"%s",
		fx->dir, more_ai != NULL ? more_ai : "", fx->dir,
		more_channels != NULL ? more_channels : "",
		settings != NULL ? "  message_rules:\n" : "",
		settings != NULL ? settings : "",
		no_pod ? "" : "pod lc = lc_event->new();", dsl,
		extra != NULL ? extra : "");

	g_assert_true(g_file_set_contents(fx->config_path, config, -1, NULL));
}

/* A new host engine, and the app on it, over what the last one left. */
static void
fx_start(Fx *fx)
{
	g_autoptr(GError) error = NULL;

	fx->engine = pod_engine_new();
	pod_engine_set_main_context(fx->engine, g_main_context_default());
	pod_config_set_handler_timeout_seconds(
		pod_engine_get_config(fx->engine), 0);
	g_assert_true(pod_module_manager_register(
		pod_engine_get_module_manager(fx->engine),
		g_object_new(TEST_TYPE_PARK, NULL)));
	g_assert_true(pod_engine_start_embedded(fx->engine, &error));
	g_assert_no_error(error);

	fx->sink = g_object_new(TEST_TYPE_SINK, NULL);
	fx->app = lc_app_new_embedded(fx->config_path, NULL, fx->engine);
	g_assert_true(lc_app_start_embedded(fx->app, &error));
	g_assert_no_error(error);
	g_assert_true(lc_channel_manager_register(
		lc_app_get_channel_manager(fx->app), LC_CHANNEL(fx->sink)));
}

static void
fx_stop(Fx *fx)
{
	if (fx->app != NULL) {
		lc_app_stop_embedded(fx->app);
		if (lc_app_get_channel_manager(fx->app) != NULL)
			lc_channel_manager_unregister(
				lc_app_get_channel_manager(fx->app), "sink");
		g_clear_object(&fx->app);
	}
	g_clear_object(&fx->sink);
	pod_engine_stop(fx->engine);
	g_clear_object(&fx->engine);
}

static void
fx_init_ex(
	Fx          *fx,
	const gchar *settings,
	const gchar *rules,
	const gchar *extra
){
	g_autofree gchar *path = NULL;
	g_autofree gchar *script = NULL;

	parked = g_ptr_array_new_with_free_func(parked_free);
	notes = g_ptr_array_new_with_free_func(g_free);
	events = g_ptr_array_new_with_free_func(
		(GDestroyNotify)g_variant_unref);
	late_module = NULL;
	cancelled = 0;
	nest_go = FALSE;
	nested = 0;
	deepest = 0;

	if (fx->dir == NULL)
		fx->dir = g_dir_make_tmp("lc-hold-XXXXXX", NULL);
	fx->config_path = g_build_filename(fx->dir, "config.yaml", NULL);
	path = g_build_filename(fx->dir, "claude", NULL);
	script = g_strdup_printf(
		"#!/bin/sh\n"
		"prompt=$(cat)\n"
		"word=$(printf '%%s' \"$prompt\" | grep -o 'w-[a-z0-9-]*' "
		"| tail -1)\n"
		"echo \"$word\" >> '%s/turns'\n"
		"printf '%%s\\n' \"$prompt\" >> '%s/prompts'\n"
		"while [ -e '%s/busy' ]; do sleep 0.05; done\n"
		"case \"$word\" in w-error*) echo broken >&2; exit 1 ;; esac\n"
		"printf '{\"type\":\"result\",\"subtype\":\"success\","
		"\"is_error\":false,\"stop_reason\":\"end_turn\","
		"\"result\":\"re %%s\",\"session_id\":\"sid\","
		"\"usage\":{\"input_tokens\":1,\"output_tokens\":1}}\\n' "
		"\"$word\"\n", fx->dir, fx->dir, fx->dir);
	g_assert_true(g_file_set_contents(path, script, -1, NULL));
	g_assert_cmpint(g_chmod(path, 0700), ==, 0);
	g_setenv("CLAUDE_CODE_PATH", path, TRUE);

	write_config(fx, settings, rules, extra);
	fx_start(fx);
}

static void
fx_init(Fx *fx, const gchar *settings, const gchar *rules)
{
	fx_init_ex(fx, settings, rules, NULL);
}

static void
fx_clear(Fx *fx)
{
	g_autofree gchar *cmd = g_strdup_printf("rm -rf '%s'", fx->dir);

	if (fx->engine != NULL)
		fx_stop(fx);
	g_assert_cmpint(system(cmd), ==, 0);
	g_free(fx->config_path);
	g_free(fx->dir);
	g_clear_pointer(&parked, g_ptr_array_unref);
	g_clear_pointer(&notes, g_ptr_array_unref);
	g_clear_pointer(&events, g_ptr_array_unref);
}

static void
say(Fx *fx, const gchar *room, const gchar *body)
{
	LcInboundMessage *msg = lc_inbound_message_new(
		"sink", "someone", "Someone", room, "th", body, 0);

	g_signal_emit_by_name(fx->sink, "message-received", msg);
	lc_inbound_message_free(msg);
}

/* The words the CLI was given, in order: "w-one w-two ". */
static gchar *
turns(Fx *fx)
{
	g_autofree gchar *path = g_build_filename(fx->dir, "turns", NULL);
	gchar *text = NULL;

	if (!g_file_get_contents(path, &text, NULL, NULL))
		return g_strdup("");
	return g_strdelimit(text, "\n", ' ');
}

static void
assert_turns(Fx *fx, const gchar *expected)
{
	g_autofree gchar *got = turns(fx);

	g_assert_cmpstr(got, ==, expected);
}

static const gchar *
sent(Fx *fx, guint i)
{
	g_assert_cmpuint(fx->sink->sent->len, >, i);
	return g_ptr_array_index(fx->sink->sent, i);
}

static guint
count_sent(Fx *fx, const gchar *text)
{
	guint n = 0;
	guint i;

	for (i = 0; i < fx->sink->sent->len; i++)
		n += strstr(g_ptr_array_index(fx->sink->sent, i), text) != NULL;
	return n;
}

static guint
rows(Fx *fx)
{
	return (guint)lc_message_tracker_get_count(
		lc_app_peek_message_tracker(fx->app));
}

#define HOLD_IN   "lc->on_message where event->body =~ \"hold\"\n" \
                  "    => park->hold(\"{event->body}\")"
#define HOLD_OUT  "lc->on_response where event->body =~ \"hold\"\n" \
                  "    => park->hold(\"{event->body}\")"
#define BLOCK     " | lc_event->block_message(\"no\");\n"
#define MODIFY    " | lc_event->modify_message(\"now w-changed\");\n"
#define CHANGES   "    => lc_event->modify_message(\"now w-changed\");\n"
#define SHORT     "    deadline_seconds: 1\n"
#define PASSES    "    on_unfiltered: pass\n"

/* ── A message ───────────────────────────────────────────────────── */

/* No turn while the rule waits, and the loop goes on; then its verdict. */
static void
test_message_blocked_after_a_wait(void)
{
	Fx fx = { 0 };

	fx_init(&fx, NULL, HOLD_IN BLOCK);
	say(&fx, "r", "w-hold");
	PUMP_UNTIL(waiting("w-hold") == 1);
	pump_for(400);
	g_assert_cmpuint(ticks, >=, 20);
	g_assert_cmpint(longest_gap, <, 200 * 1000);
	assert_turns(&fx, "");

	answer("w-hold", TRUE);
	pump_for(300);
	assert_turns(&fx, "");
	g_assert_cmpuint(fx.sink->sent->len, ==, 0);

	/* The session is free for the next one. */
	say(&fx, "r", "w-next");
	PUMP_UNTIL(count_sent(&fx, "re w-next") == 1);
	fx_clear(&fx);
}

static void
test_message_changed_after_a_wait(void)
{
	Fx fx = { 0 };

	fx_init(&fx, NULL, HOLD_IN MODIFY);
	say(&fx, "r", "w-hold");
	PUMP_UNTIL(waiting("w-hold") == 1);
	answer("w-hold", TRUE);
	PUMP_UNTIL(fx.sink->sent->len == 1);
	g_assert_cmpstr(sent(&fx, 0), ==, "r|th|re w-changed");
	assert_turns(&fx, "w-changed ");
	fx_clear(&fx);
}

/*
 * Rules start as messages come, and messages of one session go on in that
 * order, also one that had nothing to wait for.  Another session's do not
 * wait for them.
 */
static void
test_message_order(void)
{
	Fx fx = { 0 };

	fx_init(&fx, NULL,
	        "lc->on_message => park->note(\"{event->body}\");\n"
	        HOLD_IN ";\n");
	say(&fx, "r", "w-hold-1");
	say(&fx, "r", "w-hold-2");
	say(&fx, "r", "w-plain");
	say(&fx, "other", "w-other");
	PUMP_UNTIL(waiting("w-hold") == 2);
	g_assert_cmpuint(notes->len, ==, 4);
	g_assert_cmpstr(g_ptr_array_index(notes, 0), ==, "w-hold-1");
	g_assert_cmpstr(g_ptr_array_index(notes, 1), ==, "w-hold-2");
	g_assert_cmpstr(g_ptr_array_index(notes, 2), ==, "w-plain");

	PUMP_UNTIL(count_sent(&fx, "re w-other") == 1);
	pump_for(200);
	assert_turns(&fx, "w-other ");

	answer("w-hold-2", TRUE);
	pump_for(200);
	assert_turns(&fx, "w-other ");
	answer("w-hold-1", TRUE);
	PUMP_UNTIL(fx.sink->sent->len == 4);
	assert_turns(&fx, "w-other w-hold-1 w-hold-2 w-plain ");
	fx_clear(&fx);
}

/* ── Every outcome, both settings, both directions ───────────────── */

typedef enum {
	END_RAN,
	END_FAILED,
	END_FAR_END_FAILED,
	END_DEADLINE,
	END_STOPPED_BEFORE,
	END_STOPPED_MEANWHILE,
	END_ONE_POD_LATE,
	END_BLOCK_THEN_LATE,
	N_ENDS
} End;

static const gchar *const end_names[N_ENDS] = {
	"ran", "failed", "far-end-failed", "deadline", "engine-stopped",
	"engine-stopped-meanwhile", "one-pod-late", "block-then-late"
};

#define CASE_OUT  (1 << 8)
#define CASE_PASS (1 << 9)

static void
test_outcome(gconstpointer data)
{
	gint what = GPOINTER_TO_INT(data);
	End end = what & 0xff;
	gboolean out = (what & CASE_OUT) != 0;
	gboolean pass = (what & CASE_PASS) != 0;
	const gchar *on = out ? "on_response" : "on_message";
	g_autofree gchar *rules = NULL;
	Fx fx = { 0 };
	gboolean goes = end == END_RAN || (pass && end != END_BLOCK_THEN_LATE);

	switch (end) {
	case END_FAILED:
		rules = g_strdup_printf("lc->%s => park->fail();\n", on);
		break;
	case END_STOPPED_BEFORE:
		rules = g_strdup_printf("lc->%s => park->note(\"x\");\n", on);
		break;
	case END_ONE_POD_LATE:
		rules = g_strdup_printf(
			"lc->%s => park->hold(\"in time\");\n"
			"pod two = lc_event->new();\n"
			"two->%s => park->hold(\"late\");\n", on, on);
		break;
	case END_BLOCK_THEN_LATE:
		rules = g_strdup_printf(
			"lc->%s => park->hold(\"late\");\n"
			"pod two = lc_event->new();\n"
			"two->%s => lc_event->block_message(\"no\");\n", on, on);
		break;
	default:
		rules = g_strdup_printf("lc->%s => park->hold(\"x\");\n", on);
		break;
	}
	fx_init(&fx, pass ? SHORT PASSES : SHORT, rules);

	if (end == END_STOPPED_BEFORE)
		pod_engine_stop(fx.engine);
	say(&fx, "r", "w-a");
	if (end == END_RAN || end == END_FAR_END_FAILED) {
		PUMP_UNTIL(waiting("x") == 1);
		answer("x", end == END_RAN);
	}
	if (end == END_STOPPED_MEANWHILE) {
		PUMP_UNTIL(waiting("x") == 1);
		pod_engine_stop(fx.engine);
	}
	if (end == END_ONE_POD_LATE) {
		PUMP_UNTIL(waiting("late") == 1 && waiting("in time") == 1);
		answer("in time", TRUE);
	}

	if (end == END_BLOCK_THEN_LATE) {
		/* A block that was recorded holds, and nobody is told. */
		PUMP_UNTIL(waiting("late") == 1);
		pump_for(1500);
		g_assert_cmpuint(cancelled, ==, 1);
		g_assert_cmpuint(fx.sink->sent->len, ==, 0);
		assert_turns(&fx, out ? "w-a " : "");
	} else {
		PUMP_UNTIL(fx.sink->sent->len == 1);
		pump_for(100);
		g_assert_cmpuint(fx.sink->sent->len, ==, 1);
		g_assert_cmpstr(sent(&fx, 0), ==, goes ? "r|th|re w-a"
			: out ? "r|th|" UNSENT : "r|th|" NOTICE);
		assert_turns(&fx, goes || out ? "w-a " : "");
		/* One of ours is no answer. */
		g_assert_cmpint(*(gchar *)g_ptr_array_index(fx.sink->failed, 0)
			== '\0', ==, goes);
	}
	PUMP_UNTIL(!fx.sink->typing);
	g_assert_cmpuint(rows(&fx), ==, 0);
	fx_clear(&fx);
}

/* ── The notice ──────────────────────────────────────────────────── */

/*
 * Once a minute for a room, whatever number there is, and never what the
 * message said.  No rule sees it or hears that it was delivered.
 */
static void
test_notice(void)
{
	Fx fx = { 0 };
	guint i;

	fx_init(&fx, NULL,
	        "lc->on_message => park->fail();\n"
	        "pod see = lc_event->new();\n"
	        "see->on_response => park->note(\"response\");\n"
	        "see->on_message_* => park->note(\"delivered\");\n");
	for (i = 0; i < 4; i++)
		say(&fx, "r", "w-secret");
	say(&fx, "other", "w-secret");
	PUMP_UNTIL(fx.sink->sent->len == 2);
	pump_for(300);
	g_assert_cmpuint(fx.sink->sent->len, ==, 2);
	g_assert_cmpuint(count_sent(&fx, NOTICE), ==, 2);
	g_assert_cmpuint(count_sent(&fx, "secret"), ==, 0);
	g_assert_cmpstr(sent(&fx, 0), ==, "r|th|" NOTICE);
	g_assert_cmpstr(sent(&fx, 1), ==, "other|th|" NOTICE);
	g_assert_cmpuint(notes->len, ==, 0);
	fx_clear(&fx);
}

/* ── !stop ───────────────────────────────────────────────────────── */

/* Never held itself; what was held is gone, whatever its rules say then. */
static void
test_stop_drops_held_messages(void)
{
	Fx fx = { 0 };

	fx_init(&fx, NULL, HOLD_IN ";\n");
	say(&fx, "other", "w-hold-other");
	say(&fx, "r", "w-hold");
	say(&fx, "r", "w-behind");
	PUMP_UNTIL(waiting("w-hold") == 2);
	say(&fx, "r", "!stop");
	PUMP_UNTIL(fx.sink->sent->len == 1);
	g_assert_cmpstr(sent(&fx, 0), ==, "r|th|Stopped.");
	g_assert_cmpuint(cancelled, ==, 1);
	pump_for(300);
	assert_turns(&fx, "");

	say(&fx, "r", "!stop");
	PUMP_UNTIL(fx.sink->sent->len == 2);
	g_assert_cmpstr(sent(&fx, 1), ==, "r|th|No active task to stop.");

	/* Another session's is still there. */
	answer("w-hold-other", TRUE);
	PUMP_UNTIL(count_sent(&fx, "re w-hold-other") == 1);
	fx_clear(&fx);
}

static void
test_stop_drops_held_reply(void)
{
	Fx fx = { 0 };

	fx_init(&fx, NULL, HOLD_OUT ";\n");
	say(&fx, "r", "w-hold");
	PUMP_UNTIL(waiting("re w-hold") == 1);
	pump_for(100);
	g_assert_true(fx.sink->typing);
	g_assert_cmpuint(rows(&fx), ==, 1);
	say(&fx, "r", "!stop");
	PUMP_UNTIL(fx.sink->sent->len == 1);
	g_assert_cmpstr(sent(&fx, 0), ==, "r|th|Stopped.");
	g_assert_cmpuint(cancelled, ==, 1);
	g_assert_cmpuint(rows(&fx), ==, 0);
	g_assert_false(fx.sink->typing);
	pump_for(200);
	g_assert_cmpuint(fx.sink->sent->len, ==, 1);

	say(&fx, "r", "w-next");
	PUMP_UNTIL(count_sent(&fx, "re w-next") == 1);
	fx_clear(&fx);
}

/* ── A reply ─────────────────────────────────────────────────────── */

/*
 * It waits with its typing indicator and its tracker row, and the next
 * turn's reply, and why one failed, wait behind it.
 */
static void
test_reply_order(void)
{
	Fx fx = { 0 };

	fx_init(&fx, NULL, HOLD_OUT ";\n");
	say(&fx, "r", "w-hold");
	PUMP_UNTIL(waiting("re w-hold") == 1);
	say(&fx, "r", "w-plain");
	say(&fx, "r", "w-error");
	say(&fx, "other", "w-other");
	PUMP_UNTIL(count_sent(&fx, "re w-other") == 1);
	PUMP_UNTIL(rows(&fx) == 2);
	pump_for(300);
	g_assert_cmpuint(fx.sink->sent->len, ==, 1);
	g_assert_true(fx.sink->typing);

	answer("re w-hold", TRUE);
	PUMP_UNTIL(fx.sink->sent->len == 4);
	g_assert_cmpstr(sent(&fx, 1), ==, "r|th|re w-hold");
	g_assert_cmpstr(sent(&fx, 2), ==, "r|th|re w-plain");
	g_assert_cmpstr(g_ptr_array_index(fx.sink->failed, 2), ==, "");
	g_assert_cmpstr(g_ptr_array_index(fx.sink->failed, 3), !=, "");
	PUMP_UNTIL(!fx.sink->typing);
	g_assert_cmpuint(rows(&fx), ==, 0);
	fx_clear(&fx);
}

static void
test_reply_verdicts(void)
{
	Fx fx = { 0 };

	fx_init(&fx, NULL,
	        "lc->on_response where event->body =~ \"hold-b\"\n"
	        "    => park->hold(\"{event->body}\")" BLOCK
	        "lc->on_response where event->body =~ \"hold-m\"\n"
	        "    => park->hold(\"{event->body}\")" MODIFY);
	say(&fx, "r", "w-hold-b");
	PUMP_UNTIL(waiting("hold-b") == 1);
	answer("hold-b", TRUE);
	PUMP_UNTIL(!fx.sink->typing);
	g_assert_cmpuint(fx.sink->sent->len, ==, 0);
	g_assert_cmpuint(rows(&fx), ==, 0);

	say(&fx, "r", "w-hold-m");
	PUMP_UNTIL(waiting("hold-m") == 1);
	answer("hold-m", TRUE);
	PUMP_UNTIL(fx.sink->sent->len == 1);
	g_assert_cmpstr(sent(&fx, 0), ==, "r|th|now w-changed");
	fx_clear(&fx);
}

/*
 * Each pod is asked with an event of its own: podomation finds the event a
 * worker's pod_dispatch_end_pipe() is about by that address alone.
 */
static void
test_each_pod_its_event(void)
{
	Fx fx = { 0 };

	fx_init(&fx, NULL,
	        "lc->on_message => park->note(\"one\");\n"
	        "pod two = lc_event->new();\n"
	        "two->on_message => park->note(\"two\");\n");
	say(&fx, "r", "w-a");
	PUMP_UNTIL(fx.sink->sent->len == 1);
	g_assert_cmpuint(events->len, ==, 2);
	g_assert_true(g_ptr_array_index(events, 0) !=
	              g_ptr_array_index(events, 1));
	g_assert_true(g_variant_equal(g_ptr_array_index(events, 0),
	                              g_ptr_array_index(events, 1)));
	fx_clear(&fx);
}

/*
 * What the model writes is not shown as it writes it while a rule is on the
 * reply: of a turn that began with one, and from the moment there is one.
 * That it uses a tool, and which, still is.
 */
static void
test_streamed_text(gconstpointer data)
{
	static const gchar on_reply[] =
		"pod more = lc_event->new();\n"
		"more->on_response => lc_event->block_message(\"no\");\n";
	const gchar *what = data;
	gboolean later = strcmp(what, "later") == 0;
	gboolean rule = strcmp(what, "rule") == 0;
	Fx fx = { 0 };
	g_autofree gchar *path = NULL;
	g_autofree gchar *script = NULL;
	g_autofree gchar *go = NULL;
	LcInboundMessage *msg;

	streamed = g_string_new(NULL);
	fx_init(&fx, NULL, "lc->on_message => park->note(\"x\");\n");
	if (rule)
		g_assert_true(pod_engine_parse_dsl(fx.engine, on_reply, NULL));
	path = g_build_filename(fx.dir, "claude", NULL);
	go = g_build_filename(fx.dir, "go", NULL);
#define SAYS(text) \
	"echo '{\"type\":\"stream_event\",\"event\":{\"type\":" \
	"\"content_block_delta\",\"index\":0,\"delta\":{\"type\":" \
	"\"text_delta\",\"text\":\"" text "\"}}}'\n" \
	"echo '{\"type\":\"assistant\",\"message\":{\"id\":\"m1\",\"content\":[" \
	"{\"type\":\"text\",\"text\":\"" text "\"}]}}'\n"
#define USES(id) \
	"echo '{\"type\":\"assistant\",\"message\":{\"id\":\"m1\",\"content\":[" \
	"{\"type\":\"tool_use\",\"id\":\"" id "\",\"name\":\"Bash\",\"input\":{" \
	"\"command\":\"echo SECRET\"}}]}}'\n" \
	"echo '{\"type\":\"user\",\"message\":{\"role\":\"user\",\"content\":[" \
	"{\"type\":\"tool_result\",\"tool_use_id\":\"" id "\",\"content\":" \
	"\"ok\"}]}}'\n"
	script = g_strdup_printf("#!/bin/sh\ncat > /dev/null\n"
		"echo '{\"type\":\"system\",\"subtype\":\"init\","
		"\"session_id\":\"s-1\"}'\n"
		SAYS("FIRST") USES("t1")
		"while [ ! -e '%s' ]; do sleep 0.05; done\n"
		SAYS("SECOND") USES("t2")
		"echo '{\"type\":\"result\",\"subtype\":\"success\","
		"\"is_error\":false,\"result\":\"THE END\",\"session_id\":"
		"\"s-1\",\"usage\":{\"input_tokens\":1,"
		"\"output_tokens\":1}}'\n", go);
	g_assert_true(g_file_set_contents(path, script, -1, NULL));
	g_assert_cmpint(g_chmod(path, 0700), ==, 0);

	msg = lc_inbound_message_new("sink", "someone", "Someone", "r", "th",
	                             "w-a", 0);
	lc_inbound_message_set_deltas(msg, TRUE);
	g_signal_emit_by_name(fx.sink, "message-received", msg);
	lc_inbound_message_free(msg);
	PUMP_UNTIL(strstr(streamed->str, "[step:Bash:") != NULL);
	g_test_message("%s", streamed->str);
	g_assert_cmpint(strstr(streamed->str, "[delta:FIRST]") != NULL, ==,
	                !rule);
	g_assert_cmpint(strstr(streamed->str, ":FIRST:") != NULL, ==, !rule);
	g_assert_cmpint(strstr(streamed->str, "SECRET") != NULL, ==, !rule);

	if (later)
		g_assert_true(pod_engine_parse_dsl(fx.engine, on_reply, NULL));
	if (rule)
		g_assert_true(pod_engine_remove_pod(fx.engine, "more"));
	g_string_truncate(streamed, 0);
	g_assert_true(g_file_set_contents(go, "", -1, NULL));
	PUMP_UNTIL(!fx.sink->typing &&
	           (later || count_sent(&fx, "SECOND") == 1));
	g_test_message("%s", streamed->str);
	g_assert_nonnull(strstr(streamed->str, "[step:Bash:"));
	g_assert_cmpint(strstr(streamed->str, "SECOND") != NULL, ==,
	                !rule && !later);
	g_assert_cmpint(strstr(streamed->str, "SECRET") != NULL, ==,
	                !rule && !later);
	/* The reply is for the rules there are when it is done. */
	g_assert_cmpuint(count_sent(&fx, "SECOND"), ==, later ? 0 : 1);
	fx_clear(&fx);
	g_string_free(streamed, TRUE);
	streamed = NULL;
}

/* The rules see who wrote it and where, and every field is there. */
static void
test_fields(void)
{
	Fx fx = { 0 };

	fx_init(&fx, NULL,
	        "lc->on_message => park->note(\"in [{event->sender}]"
	        "[{event->channel}][{event->room}][{event->thread_id}]"
	        "[{event->origin}]\");\n"
	        "lc->on_response => park->note(\"out [{event->session_key}]"
	        "[{event->channel}][{event->room}][{event->thread_id}]"
	        "[{event->html_body}]\");\n"
	        "lc->on_response where event->origin == \"message\"\n"
	        "    => park->note(\"origin\");\n"
	        "lc->on_response where event->model =~ \".\"\n"
	        "    => park->note(\"model\");\n");
	say(&fx, "r", "w-a");
	PUMP_UNTIL(fx.sink->sent->len == 1);
	g_assert_cmpuint(notes->len, ==, 4);
	g_assert_cmpstr(g_ptr_array_index(notes, 0), ==,
	                "in [someone][sink][r][th][message]");
	g_assert_true(g_str_has_prefix(g_ptr_array_index(notes, 1),
	                               "out [sink:r"));
	g_assert_cmpstr(g_ptr_array_index(notes, 2), ==, "origin");
	g_assert_cmpstr(g_ptr_array_index(notes, 3), ==, "model");
	fx_clear(&fx);
}

/* ── The app's stop, and the next start ──────────────────────────── */

/*
 * A held message starts no turn.  A held reply that was not filtered is not
 * sent, and its message stays in the tracker: the next start asks for it
 * again, and that reply goes through the rules as well.  With "pass" it goes
 * out as it is.
 */
static void
test_app_stop(gconstpointer data)
{
	gboolean pass = GPOINTER_TO_INT(data);
	Fx fx = { 0 };
	g_autoptr(TestSink) sink = NULL;

	fx_init(&fx, pass ? PASSES : NULL,
	        HOLD_IN ";\n"
	        "lc->on_response => park->hold(\"reply\");\n");
	/* A turn before, so that there is a conversation to go on with. */
	say(&fx, "r", "w-zero");
	PUMP_UNTIL(waiting("reply") == 1);
	answer("reply", TRUE);
	PUMP_UNTIL(fx.sink->sent->len == 1 && rows(&fx) == 0);
	g_ptr_array_set_size(fx.sink->sent, 0);

	say(&fx, "r", "w-a");
	PUMP_UNTIL(waiting("reply") == 1);
	say(&fx, "other", "w-hold");
	PUMP_UNTIL(waiting("w-hold") == 1);
	g_assert_cmpuint(rows(&fx), ==, 1);
	sink = g_object_ref(fx.sink);
	lc_app_stop_embedded(fx.app);
	g_assert_cmpuint(cancelled, ==, 2);
	g_assert_cmpuint(sink->sent->len, ==, pass ? 1 : 0);
	if (pass)
		g_assert_cmpstr(g_ptr_array_index(sink->sent, 0), ==,
		                "r|th|re w-a");
	pump_for(200);
	g_assert_cmpuint(sink->sent->len, ==, pass ? 1 : 0);
	assert_turns(&fx, "w-zero w-a ");
	fx_stop(&fx);
	g_ptr_array_set_size(parked, 0);

	fx_start(&fx);
	if (pass) {
		pump_for(500);
		g_assert_cmpuint(rows(&fx), ==, 0);
		g_assert_cmpuint(parked->len, ==, 0);
	} else {
		PUMP_UNTIL(waiting("reply") == 1);
		pump_for(200);
		g_assert_cmpuint(fx.sink->sent->len, ==, 0);
		g_assert_cmpuint(rows(&fx), ==, 1);
		answer("reply", TRUE);
		PUMP_UNTIL(fx.sink->sent->len == 1);
		g_assert_cmpuint(rows(&fx), ==, 0);
	}
	fx_clear(&fx);
}

/* ── A handler that waits in a loop, as with a handler timeout ───── */

typedef struct {
	Fx       *fx;
	gboolean  stop;
} More;

/* From the loop in there: three more, and a stop. */
static gboolean
on_more(gpointer user_data)
{
	More *more = user_data;

	say(more->fx, "r", "w-1");
	say(more->fx, "r", "w-2");
	say(more->fx, "r", "w-3");
	if (more->stop)
		say(more->fx, "r", "!stop");
	return G_SOURCE_REMOVE;
}

/*
 * What comes while the engine is waited for is not filtered on top of that,
 * and !stop takes away the message whose rule is underneath.
 */
static void
test_loop_in_the_engine(gconstpointer data)
{
	gboolean stop = GPOINTER_TO_INT(data);
	Fx fx = { 0 };
	More more;
	guint i;

	fx_init(&fx, NULL,
	        "lc->on_message where event->body =~ \"w-\"\n"
	        "    => park->nest();\n");
	more.fx = &fx;
	more.stop = stop;
	g_timeout_add(100, on_more, &more);
	g_timeout_add(300, on_time, &nest_go);
	say(&fx, "r", "w-0");
	g_assert_true(nest_go);
	g_assert_cmpuint(deepest, ==, 1);
	if (stop) {
		PUMP_UNTIL(count_sent(&fx, "Stopped.") == 1);
		pump_for(300);
		assert_turns(&fx, "");
	} else {
		PUMP_UNTIL(count_sent(&fx, "re w-") == 4);
		for (i = 0; i < 4; i++) {
			g_autofree gchar *word = g_strdup_printf(
				"r|th|re w-%u", i);

			g_assert_cmpstr(sent(&fx, i), ==, word);
		}
	}
	g_assert_cmpuint(deepest, ==, 1);
	fx_clear(&fx);
}

static guint blocked_lines;    /* that a message was blocked */
static guint reasons_shown;    /* above debug */

static void
count_blocked(
	const gchar    *domain,
	GLogLevelFlags  level,
	const gchar    *message,
	gpointer        user_data
){
	(void)domain;
	(void)user_data;
	if (!g_str_has_prefix(message, "Podomation"))
		return;
	blocked_lines += strstr(message, "blocked an inbound") != NULL;
	reasons_shown += (level & G_LOG_LEVEL_DEBUG) == 0 &&
	                 strstr(message, "w-private") != NULL;
}

/*
 * One that was blocked and is dropped while a later rule is underneath is
 * decided once.  The reason may be the message's text, and is not in the
 * log but for debugging.
 */
static void
test_blocked_once(void)
{
	Fx fx = { 0 };
	More more = { &fx, TRUE };
	guint handler;

	fx_init(&fx, NULL,
	        "lc->on_message where event->body =~ \"private\"\n"
	        "    => lc_event->block_message(\"{event->body}\");\n"
	        "lc->on_message where event->body =~ \"private\"\n"
	        "    => park->nest();\n");
	blocked_lines = 0;
	reasons_shown = 0;
	handler = g_log_set_handler("LibreClaw",
		G_LOG_LEVEL_INFO | G_LOG_LEVEL_DEBUG, count_blocked, NULL);
	g_timeout_add(50, on_more, &more);
	g_timeout_add(200, on_time, &nest_go);
	say(&fx, "r", "w-private");
	PUMP_UNTIL(count_sent(&fx, "Stopped.") == 1);
	pump_for(100);
	g_log_remove_handler("LibreClaw", handler);
	g_assert_cmpuint(blocked_lines, ==, 1);
	g_assert_cmpuint(reasons_shown, ==, 0);
	fx_clear(&fx);
}

/* ── A host's engine ─────────────────────────────────────────────── */

/* A rule of the host's that calls lc_event once the app is gone. */
static void
test_host_rule_after_the_app(void)
{
	Fx fx = { 0 };
	PodModule *module;
	g_autoptr(GVariant) none = g_variant_ref_sink(
		g_variant_new_tuple(NULL, 0));
	GVariant *result = NULL;
	guint i;

	fx_init(&fx, NULL, HOLD_IN ";\n");
	module = NULL;
	for (i = 0; i < pod_engine_get_pods(fx.engine)->len; i++)
		module = pod_pod_get_source(g_ptr_array_index(
			pod_engine_get_pods(fx.engine), i));
	g_assert_true(LC_IS_POD_MODULE(module));
	g_object_ref(module);
	say(&fx, "r", "w-hold");
	PUMP_UNTIL(waiting("w-hold") == 1);
	lc_app_stop_embedded(fx.app);
	lc_channel_manager_unregister(lc_app_get_channel_manager(fx.app),
	                              "sink");
	g_clear_object(&fx.app);

	g_assert_false(pod_event_handler_handle_event(
		POD_EVENT_HANDLER(module), LC_POD_HANDLER_DUMP_SESSIONS, NULL,
		none, &result));
	g_assert_null(result);
	g_object_unref(module);
	fx_clear(&fx);
}

/*
 * A host that reads its configuration again puts its rules in the place of
 * all there are, and ours go: a message is not let through for that.  The
 * instances it frees are not called any more.
 */
static void
test_host_reload(void)
{
	Fx fx = { 0 };
	g_autoptr(GError) error = NULL;
	g_autofree gchar *path = NULL;

	fx_init(&fx, NULL,
	        "lc->on_message where event->body =~ \"bad\"\n"
	        "    => lc_event->block_message(\"no\");\n");
	path = g_build_filename(fx.dir, "host.yaml", NULL);
	g_assert_true(g_file_set_contents(path,
		"engine:\n  log_level: info\n"
		"pods: |\n"
		"  pod host = lc_event->new();\n"
		"  host->on_cron_fired => park->note(\"host\");\n", -1, NULL));
	g_assert_true(pod_config_load_from_file(
		pod_engine_get_config(fx.engine), path, &error));
	g_assert_no_error(error);
	say(&fx, "r", "w-a");
	PUMP_UNTIL(count_sent(&fx, "re w-a") == 1);

	g_assert_true(pod_engine_reload_config(fx.engine, &error));
	g_assert_no_error(error);
	say(&fx, "r", "w-bad");
	PUMP_UNTIL(fx.sink->sent->len == 2);
	g_assert_cmpstr(sent(&fx, 1), ==, "r|th|" NOTICE);
	assert_turns(&fx, "w-a ");

	/* An event that is still emitted on the template */
	g_assert_true(lc_config_reload(lc_app_get_config(fx.app), &error));
	g_assert_no_error(error);
	fx_clear(&fx);
}

/* ── chat.cancel ─────────────────────────────────────────────────── */

/* A daemon at the other end of the clawtilla channel: what it is sent. */
typedef struct {
	GSocketService   *service;
	GIOStream        *peer;
	GDataInputStream *input;
	GCancellable     *cancellable;
	GString          *got;
} Daemon;

static void daemon_read(Daemon *daemon);

static void
on_daemon_line(GObject *source, GAsyncResult *result, gpointer user_data)
{
	Daemon *daemon = user_data;
	g_autofree gchar *line = g_data_input_stream_read_line_finish(
		G_DATA_INPUT_STREAM(source), result, NULL, NULL);

	if (line == NULL)
		return;
	g_string_append_printf(daemon->got, "%s\n", line);
	daemon_read(daemon);
}

static void
daemon_read(Daemon *daemon)
{
	g_data_input_stream_read_line_async(daemon->input, G_PRIORITY_DEFAULT,
		daemon->cancellable, on_daemon_line, daemon);
}

static gboolean
on_daemon_peer(
	GSocketService    *service,
	GSocketConnection *connection,
	GObject           *source,
	gpointer           user_data
){
	Daemon *daemon = user_data;

	(void)service;
	(void)source;
	daemon->peer = g_object_ref(G_IO_STREAM(connection));
	daemon->input = g_data_input_stream_new(
		g_io_stream_get_input_stream(daemon->peer));
	daemon_read(daemon);
	return TRUE;
}

static void
daemon_send(Daemon *daemon, const gchar *kind, const gchar *id,
            const gchar *more)
{
	g_autofree gchar *line = g_strdup_printf(
		"{\"v\":1,\"kind\":\"%s\",\"payload\":{\"room_id\":\"desk\","
		"\"sender\":\"user\",\"message_id\":\"%s\"%s}}\n", kind, id, more);

	g_assert_true(g_output_stream_write_all(
		g_io_stream_get_output_stream(daemon->peer), line, strlen(line),
		NULL, NULL, NULL));
}

/* Asks to cancel @id and returns what the answer is. */
static gchar *
daemon_cancel(Daemon *daemon, const gchar *id)
{
	const gchar *answered;
	gchar *outcome;

	g_string_truncate(daemon->got, 0);
	daemon_send(daemon, "chat.cancel", id, "");
	PUMP_UNTIL(strstr(daemon->got->str, "chat.cancelled") != NULL);
	answered = strstr(daemon->got->str, "\"outcome\":\"");
	g_assert_nonnull(answered);
	outcome = g_strdup(answered + strlen("\"outcome\":\""));
	*strchr(outcome, '"') = '\0';
	return outcome;
}

static guint
daemon_count(Daemon *daemon, const gchar *kind)
{
	g_autofree gchar *name = g_strdup_printf("\"kind\":\"%s\"", kind);
	const gchar *p = daemon->got->str;
	guint n = 0;

	for (; (p = strstr(p, name)) != NULL; p++)
		n++;
	return n;
}

/* A daemon, and the app as its agent. */
static void
daemon_init(Daemon *daemon, Fx *fx, const gchar *rules, const gchar *extra)
{
	g_autoptr(GSocketAddress) address = NULL;
	g_autofree gchar *path = NULL;

	fx->dir = g_dir_make_tmp("lc-hold-XXXXXX", NULL);
	path = g_build_filename(fx->dir, "agents.sock", NULL);
	address = g_unix_socket_address_new(path);
	daemon->got = g_string_new(NULL);
	daemon->cancellable = g_cancellable_new();
	daemon->service = g_socket_service_new();
	g_assert_true(g_socket_listener_add_address(
		G_SOCKET_LISTENER(daemon->service), address,
		G_SOCKET_TYPE_STREAM, G_SOCKET_PROTOCOL_DEFAULT, NULL, NULL,
		NULL));
	g_signal_connect(daemon->service, "incoming",
	                 G_CALLBACK(on_daemon_peer), daemon);
	g_socket_service_start(daemon->service);

	more_channels = g_strdup_printf("  clawtilla:\n"
		"    enabled: true\n"
		"    socket: %s\n"
		"    agent_id: chief\n"
		"    track_messages: \"true\"\n", path);
	fx_init_ex(fx, NULL, rules, extra);
	PUMP_UNTIL(daemon_count(daemon, "control.hello") == 1);
}

static void
daemon_clear(Daemon *daemon, Fx *fx)
{
	g_cancellable_cancel(daemon->cancellable);
	g_socket_service_stop(daemon->service);
	g_clear_pointer(&more_channels, g_free);
	fx_clear(fx);
	pump_for(20);
	g_clear_object(&daemon->service);
	g_clear_object(&daemon->input);
	g_clear_object(&daemon->peer);
	g_clear_object(&daemon->cancellable);
	g_string_free(daemon->got, TRUE);
}

/* One message that waits for its rules, one behind it, and a reply that
 * waits for its own. */
static void
test_daemon_cancel(void)
{
	Fx fx = { 0 };
	Daemon daemon = { 0 };
	g_autofree gchar *outcome = NULL;

	daemon_init(&daemon, &fx, HOLD_IN ";\n"
	            "lc->on_response => park->hold(\"reply\");\n", NULL);

	daemon_send(&daemon, "chat.message_in", "m-1", ",\"body\":\"w-hold\"");
	daemon_send(&daemon, "chat.message_in", "m-2", ",\"body\":\"w-two\"");
	PUMP_UNTIL(waiting("w-hold") == 1);
	outcome = daemon_cancel(&daemon, "m-9");
	g_assert_cmpstr(outcome, ==, "absent");
	g_free(outcome);
	outcome = daemon_cancel(&daemon, "m-1");
	g_assert_cmpstr(outcome, ==, "dropped");
	g_free(outcome);
	g_assert_cmpuint(cancelled, ==, 1);

	/* What was behind it goes on, and then waits as a reply. */
	PUMP_UNTIL(waiting("reply") == 1);
	assert_turns(&fx, "w-two ");
	g_assert_cmpuint(rows(&fx), ==, 1);
	outcome = daemon_cancel(&daemon, "m-2");
	g_assert_cmpstr(outcome, ==, "cancelled");
	g_assert_cmpuint(cancelled, ==, 2);
	g_assert_cmpuint(rows(&fx), ==, 0);
	pump_for(200);
	g_assert_cmpuint(daemon_count(&daemon, "chat.message_out"), ==, 0);
	assert_turns(&fx, "w-two ");
	daemon_clear(&daemon, &fx);
}

/* ── Settings ────────────────────────────────────────────────────── */

static void
test_config(void)
{
	static const struct {
		const gchar *text;
		gboolean     valid;
		gboolean     pass;
		guint        deadline;
	} cases[] = {
		{ "podomation: { enabled: \"true\" }\n", TRUE, FALSE, 30 },
		{ "podomation:\n  message_rules: { on_unfiltered: block }\n",
		  TRUE, FALSE, 30 },
		{ "podomation:\n  message_rules: { on_unfiltered: pass,"
		  " deadline_seconds: 5 }\n", TRUE, TRUE, 5 },
		{ "podomation:\n  message_rules: { on_unfiltered: allow }\n",
		  FALSE, FALSE, 0 },
		{ "podomation:\n  message_rules: { on_unfiltered: Pass }\n",
		  FALSE, FALSE, 0 },
		{ "podomation:\n  message_rules: { on_unfiltered: }\n",
		  FALSE, FALSE, 0 },
		{ "podomation:\n  message_rules: { deadline_seconds: 0 }\n",
		  FALSE, FALSE, 0 },
		{ "podomation:\n  message_rules: { deadline_seconds: 601 }\n",
		  FALSE, FALSE, 0 },
		{ "podomation:\n  message_rules: { deadline_seconds: -1 }\n",
		  FALSE, FALSE, 0 },
		{ "podomation:\n  message_rules: { deadline_seconds: soon }\n",
		  FALSE, FALSE, 0 },
		{ "podomation:\n  message_rules: { on_unfilterd: pass }\n",
		  FALSE, FALSE, 0 },
		{ "podomation:\n  message_rules: pass\n", FALSE, FALSE, 0 },
	};
	g_autofree gchar *dir = g_dir_make_tmp("lc-hold-XXXXXX", NULL);
	g_autofree gchar *path = g_build_filename(dir, "c.yaml", NULL);
	guint i;

	for (i = 0; i < G_N_ELEMENTS(cases); i++) {
		g_autoptr(LcConfig) config = lc_config_new();
		g_autoptr(GError) error = NULL;

		g_test_message("%s", cases[i].text);
		g_assert_true(g_file_set_contents(path, cases[i].text, -1,
		                                  NULL));
		g_assert_cmpint(lc_config_load_from_path(config, path, &error),
		                ==, cases[i].valid);
#ifndef HOLD_BASE
		if (!cases[i].valid) {
			g_assert_error(error, LC_ERROR, LC_ERROR_CONFIG_INVALID);
			continue;
		}
		g_assert_cmpint(lc_config_get_podomation_unfiltered_passes(
			config), ==, cases[i].pass);
		g_assert_cmpuint(lc_config_get_podomation_deadline(config), ==,
		                 cases[i].deadline);
#endif
	}
	g_unlink(path);
	g_rmdir(dir);
}

/* From the next message on, and a mistake changes nothing. */
static void
test_hot_reload(void)
{
	Fx fx = { 0 };
	g_autoptr(GError) error = NULL;

	fx_init(&fx, NULL, "lc->on_message => park->fail();\n");
	say(&fx, "r", "w-a");
	PUMP_UNTIL(count_sent(&fx, NOTICE) == 1);

	write_config(&fx, PASSES, "lc->on_message => park->fail();\n", NULL);
	g_assert_true(lc_config_reload(lc_app_get_config(fx.app), &error));
	g_assert_no_error(error);
	say(&fx, "r", "w-b");
	PUMP_UNTIL(count_sent(&fx, "re w-b") == 1);

	write_config(&fx, "    on_unfiltered: perhaps\n",
	             "lc->on_message => park->fail();\n", NULL);
	g_assert_false(lc_config_reload(lc_app_get_config(fx.app), &error));
	g_assert_nonnull(error);
	say(&fx, "r", "w-c");
	PUMP_UNTIL(count_sent(&fx, "re w-c") == 1);
	fx_clear(&fx);
}

/*
 * Rules with a mistake in them do not run: that is no reason to pass.  But
 * it is none to fall silent either, where none of them can be on a message.
 */
static void
test_rules_that_do_not_start(void)
{
	static const struct {
		const gchar *settings;
		const gchar *rules;
		gboolean     no_pod;
		gboolean     goes;
	} cases[] = {
		{ NULL,   "lc->on_message => nobody->here(;\n", FALSE, FALSE },
		{ PASSES, "lc->on_message => nobody->here(;\n", FALSE, TRUE },
		{ NULL,   "include \"/nowhere/rules.pod\";\n)\n", TRUE, FALSE },
		{ NULL,   "pod t = timer->new(;\n", TRUE, TRUE },
		{ NULL,   "t->on_tick => nobody->here(;\n", TRUE, TRUE },
	};
	guint i;

	for (i = 0; i < G_N_ELEMENTS(cases); i++) {
		Fx fx = { 0 };

		g_test_message("%s", cases[i].rules);
		no_pod = cases[i].no_pod;
		fx_init(&fx, cases[i].settings, cases[i].rules);
		say(&fx, "r", "w-a");
		PUMP_UNTIL(fx.sink->sent->len == 1);
		g_assert_cmpstr(sent(&fx, 0), ==, cases[i].goes
			? "r|th|re w-a" : "r|th|" NOTICE);
		fx_clear(&fx);
		no_pod = FALSE;
	}
}

/* ── Audio ───────────────────────────────────────────────────────── */

#define TEST_TYPE_VOICE (test_voice_get_type())
G_DECLARE_FINAL_TYPE(TestVoice, test_voice, TEST, VOICE, GObject)
struct _TestVoice { GObject parent_instance; };

static GMutex spoken_lock;
static gchar *spoken;

static const gchar *
voice_name(LcTtsProvider *self)
{
	(void)self;
	return "voice";
}

static const gchar *
voice_mime(LcTtsProvider *self)
{
	(void)self;
	return "audio/wav";
}

static void
voice_async(LcTtsProvider *self, const gchar *text, const gchar *voice,
            GHashTable *options, GCancellable *cancellable,
            GAsyncReadyCallback callback, gpointer user_data)
{
	g_autoptr(GTask) task = g_task_new(self, cancellable, callback,
	                                   user_data);

	(void)voice;
	(void)options;
	g_mutex_lock(&spoken_lock);
	g_free(spoken);
	spoken = g_strdup(text);
	g_mutex_unlock(&spoken_lock);
	g_task_return_new_error(task, G_IO_ERROR, G_IO_ERROR_FAILED, "hoarse");
}

static GBytes *
voice_finish(LcTtsProvider *self, GAsyncResult *result, GError **error)
{
	(void)self;
	return g_task_propagate_pointer(G_TASK(result), error);
}

static void
test_voice_iface_init(LcTtsProviderInterface *iface)
{
	iface->get_name = voice_name;
	iface->get_output_mime_type = voice_mime;
	iface->synthesize_async = voice_async;
	iface->synthesize_finish = voice_finish;
}

G_DEFINE_FINAL_TYPE_WITH_CODE(TestVoice, test_voice, G_TYPE_OBJECT,
	G_IMPLEMENT_INTERFACE(LC_TYPE_TTS_PROVIDER, test_voice_iface_init))

static void
test_voice_class_init(TestVoiceClass *klass)
{
	(void)klass;
}

static void
test_voice_init(TestVoice *self)
{
	(void)self;
}

/* Nothing is spoken that the rules have not seen, and then their text. */
static void
test_audio(void)
{
	Fx fx = { 0 };
	g_autoptr(TestVoice) voice = g_object_new(TEST_TYPE_VOICE, NULL);

	g_clear_pointer(&spoken, g_free);
	fx_init_ex(&fx, NULL, HOLD_OUT MODIFY,
	           "audio:\n"
	           "  tts:\n"
	           "    enabled: true\n"
	           "    provider: voice\n");
	lc_audio_manager_register_tts(lc_app_peek_audio_manager(fx.app),
	                              LC_TTS_PROVIDER(voice));
	say(&fx, "r", "w-hold");
	PUMP_UNTIL(waiting("re w-hold") == 1);
	pump_for(200);
	g_mutex_lock(&spoken_lock);
	g_assert_null(spoken);
	g_mutex_unlock(&spoken_lock);
	answer("re w-hold", TRUE);
	PUMP_UNTIL(fx.sink->sent->len == 1);
	g_mutex_lock(&spoken_lock);
	g_assert_cmpstr(spoken, ==, "now w-changed");
	g_mutex_unlock(&spoken_lock);
	g_assert_nonnull(strstr(sent(&fx, 0), "now w-changed"));
	PUMP_UNTIL(!fx.sink->typing);
	fx_clear(&fx);
}

/* ── Places, the queue behind them, and a dead rule ──────────────── */

/*
 * Three of a session's messages are asked about at a time and its reply
 * besides, so that a room cannot keep the agent from answering.  Thirty-two
 * more wait, and those past that are not filtered.
 */
static void
test_places(void)
{
	Fx fx = { 0 };
	guint i;

	fx_init(&fx, NULL, HOLD_IN ";\n"
	        "lc->on_response => park->hold(\"reply\");\n");
	say(&fx, "r", "w-first");
	PUMP_UNTIL(waiting("reply") == 1);
	for (i = 0; i < 36; i++) {
		g_autofree gchar *body = g_strdup_printf("w-hold-%u", i);

		say(&fx, "r", body);
	}
	pump_for(100);
	g_assert_cmpuint(waiting("w-hold"), ==, 3);
	g_assert_cmpuint(count_sent(&fx, NOTICE), ==, 1);

	/* Another session has places of its own. */
	say(&fx, "other", "w-hold-other");
	PUMP_UNTIL(waiting("w-hold-other") == 1);

	/* In the order they came. */
	for (i = 0; i < 35; i++) {
		g_autofree gchar *body = g_strdup_printf("w-hold-%u", i);

		PUMP_UNTIL(parked->len > 0 && waiting(body) > 0);
		g_assert_cmpuint(waiting("w-hold-"), <=, 4);
		answer(body, TRUE);
	}
	answer("w-hold-other", TRUE);
	PUMP_UNTIL(waiting("w-hold") == 0);
	fx_clear(&fx);
}

/* ── A flood from one person, and from many ──────────────────────── */

static gint64 latency;       /* of the far end that on_healthy() plays */

/* Answers each rule that waits @latency after it began. */
static gboolean
on_healthy(gpointer user_data)
{
	gint64 now = g_get_monotonic_time();
	guint i;

	(void)user_data;
	for (i = 0; i < parked->len; i++) {
		Parked *one = g_ptr_array_index(parked, i);

		if (now - one->since < latency)
			continue;
		pod_pending_complete(g_steal_pointer(&one->pending), NULL, NULL);
		g_ptr_array_remove_index(parked, i--);
	}
	return G_SOURCE_CONTINUE;
}

/*
 * Twenty-four messages of one person, with a rule that answers in a fifth of
 * the deadline: the last of them run out of it in the queue.  Every other
 * room that writes after that is answered.
 */
static void
test_burst(void)
{
	Fx fx = { 0 };
	guint timer;
	guint i;

	fx_init(&fx, SHORT, HOLD_IN ";\n");
	latency = 200 * 1000;
	timer = g_timeout_add(5, on_healthy, NULL);
	for (i = 0; i < 24; i++)
		say(&fx, "attacker", "w-hold");
	pump_for(1050);
	g_assert_cmpuint(count_sent(&fx, "attacker|th|" NOTICE), ==, 1);
	for (i = 0; i < 5; i++) {
		g_autofree gchar *room = g_strdup_printf("victim%u", i);
		g_autofree gchar *answered = g_strdup_printf(
			"%s|th|re w-hold", room);

		say(&fx, room, "w-hold");
		PUMP_UNTIL(count_sent(&fx, room) == 1);
		g_assert_cmpuint(count_sent(&fx, answered), ==, 1);
	}
	g_source_remove(timer);
	fx_clear(&fx);
}

/* Sixteen rooms of somebody's, full to the brim, and a reply elsewhere. */
static void
test_reply_has_room(void)
{
	Fx fx = { 0 };
	g_autofree gchar *path = NULL;
	guint room;
	guint i;

	fx_init(&fx, NULL, HOLD_IN ";\n"
	        "lc->on_response => park->hold(\"reply\");\n");
	path = g_build_filename(fx.dir, "busy", NULL);
	g_assert_true(g_file_set_contents(path, "", -1, NULL));
	say(&fx, "victim", "w-victim");
	for (room = 0; room < 16; room++) {
		g_autofree gchar *name = g_strdup_printf("made-up-%u", room);

		for (i = 0; i < 19; i++)
			say(&fx, name, "w-hold");
	}
	g_assert_cmpuint(waiting("w-hold"), ==, 40);
	g_assert_cmpint(g_unlink(path), ==, 0);
	PUMP_UNTIL(waiting("reply") == 1);
	answer("reply", TRUE);
	PUMP_UNTIL(count_sent(&fx, "victim|th|re w-victim") == 1);
	g_assert_cmpuint(count_sent(&fx, UNSENT), ==, 0);
	fx_clear(&fx);
}

/*
 * What is kept behind one message whose rules wait: three that are asked
 * about and 32 that wait to be, and of those with nothing to wait for 64 in
 * all.  What was refused is gone.
 */
static void
test_flood_is_not_kept(gconstpointer data)
{
	gboolean quick = GPOINTER_TO_INT(data);
	Fx fx = { 0 };
	guint i;

	fx_init(&fx, PASSES, HOLD_IN ";\n"
	        "lc->on_message where event->body =~ \"bad\"\n"
	        "    => lc_event->block_message(\"no\");\n");
	if (!quick)
		write_config(&fx, NULL, HOLD_IN ";\n", NULL);
	g_assert_true(lc_config_reload(lc_app_get_config(fx.app), NULL));
	say(&fx, "r", "w-hold");
	for (i = 0; i < 500; i++) {
		say(&fx, "r", "w-bad");
		say(&fx, "r", quick ? "w-quick" : "w-hold");
	}
	pump_for(100);
#ifndef HOLD_BASE
	g_assert_cmpuint(lc_app_test_count_received(fx.app), ==,
	                 quick ? 64 : 35);
#endif
	g_assert_cmpuint(count_sent(&fx, NOTICE), ==, 1);
	g_assert_cmpuint(parked->len, ==, quick ? 1 : 3);

	/* Another room is not full. */
	say(&fx, "other", "w-other");
	PUMP_UNTIL(count_sent(&fx, "other|th|re w-other") == 1);
	fx_clear(&fx);
}

/* A message of @size bytes that has @word in it. */
static void
say_large(Fx *fx, const gchar *room, const gchar *word, gsize size)
{
	g_autofree gchar *pad = g_strnfill(size - strlen(word) - 1, 'x');
	g_autofree gchar *body = g_strconcat(word, " ", pad, NULL);

	say(fx, room, body);
}

/* How many of @n messages of @size bytes are kept. */
static guint
kept_of(Fx *fx, const gchar *room, guint n, gsize size)
{
	guint before = lc_app_test_count_received(fx->app);
	guint i;

	for (i = 0; i < n; i++)
		say_large(fx, room, "w-plain", size);
	return lc_app_test_count_received(fx->app) - before;
}

/*
 * The text that is kept behind a rule that waits: 2 MiB of one session, and
 * 16 MiB of all.  Who has little is still let in when those are full, and
 * only who has little.
 */
static void
test_flood_of_text(void)
{
	Fx fx = { 0 };
	guint i;

	fx_init(&fx, NULL, HOLD_IN ";\n");
	for (i = 0; i < 8; i++) {
		g_autofree gchar *room = g_strdup_printf("foe%u", i);

		say(&fx, room, "w-hold-foe");
		/* 31 of 64 KiB, and the first */
		g_assert_cmpuint(kept_of(&fx, room, 63, 64 * 1024), ==, 31);
	}
	/* What they have left of the 16 MiB, but for 46 bytes */
	say(&fx, "foe8", "w-hold-foe");
	g_assert_cmpuint(kept_of(&fx, "foe8", 30, 64 * 1024), ==, 7);
	g_assert_cmpuint(kept_of(&fx, "foe8", 1, 65400), ==, 1);

	g_assert_cmpuint(kept_of(&fx, "victim", 1, 100 * 1024), ==, 0);
	say(&fx, "victim", "w-hold-v1");
	g_assert_cmpuint(kept_of(&fx, "victim", 1, 64 * 1024), ==, 0);
	g_assert_cmpuint(kept_of(&fx, "victim", 5, 100), ==, 3);
	g_assert_cmpuint(count_sent(&fx, "victim|th|" NOTICE), ==, 1);

	/* All of it is given back. */
	for (i = 0; i < 9; i++) {
		g_autofree gchar *room = g_strdup_printf("foe%u", i);

		say(&fx, room, "!stop");
	}
	g_assert_cmpuint(lc_app_test_count_received(fx.app), ==, 4);
	say(&fx, "victim", "!stop");
	g_assert_cmpuint(lc_app_test_count_received(fx.app), ==, 0);

	/* The bytes too: one with no small share has room behind another. */
	say(&fx, "again", "w-hold-again");
	g_assert_cmpuint(kept_of(&fx, "again", 1, 100 * 1024), ==, 1);
	say(&fx, "again", "!stop");

	/* One that is larger than any of this goes in where nothing waits. */
	say_large(&fx, "one", "w-hold-large", 17 * 1024 * 1024);
	g_assert_cmpuint(lc_app_test_count_received(fx.app), ==, 1);
	g_assert_cmpuint(kept_of(&fx, "one", 1, 100), ==, 0);
	say(&fx, "two", "w-hold-small");
	g_assert_cmpuint(kept_of(&fx, "two", 1, 100), ==, 1);
	say(&fx, "one", "!stop");
	say(&fx, "two", "!stop");
	g_assert_cmpuint(lc_app_test_count_received(fx.app), ==, 0);
	fx_clear(&fx);
}

/* ── What waits for hooks ────────────────────────────────────────── */

#define CROWDED "Your message was not processed: too many others wait " \
                "before it."

/* The app with a hook at @point that notes what it is called for, and ends
 * when there is a file "go". */
static void
fx_init_gate(Fx *fx, const gchar *point, const gchar *rules)
{
	g_autofree gchar *extra = NULL;

	fx->dir = g_dir_make_tmp("lc-hold-XXXXXX", NULL);
	extra = g_strdup_printf(
		"hooks:\n"
		"  enabled: true\n"
		"  %s:\n"
		"    - 'echo \"$LC_HOOK_BODY\" >> %s/seen; "
		"while [ ! -e %s/go ]; do sleep 0.02; done'\n",
		point, fx->dir, fx->dir);
	fx_init_ex(fx, NULL, rules, extra);
}

static void
open_gate(Fx *fx)
{
	g_autofree gchar *path = g_build_filename(fx->dir, "go", NULL);

	g_assert_true(g_file_set_contents(path, "", -1, NULL));
}

/*
 * A session has 64 messages that wait for a slow hook, and all of them 512;
 * past that four for whoever has no more, for 256 of those.  Each room is
 * told once.
 */
static void
test_hook_flood(gconstpointer data)
{
	const gchar *point = data;
	Fx fx = { 0 };
	guint before = 0;
	guint i;
	guint k;

	fx_init_gate(&fx, point, "");
	for (i = 0; i < 8; i++) {
		g_autofree gchar *room = g_strdup_printf("foe%u", i);
		g_autofree gchar *told = g_strdup_printf("%s|th|" CROWDED, room);

		for (k = 0; k < 100; k++)
			say(&fx, room, "w-foe");
		g_assert_cmpuint(lc_app_test_count_received(fx.app), ==,
		                 64 * (i + 1));
		g_assert_cmpuint(count_sent(&fx, told), ==, 1);
	}
	for (i = 0; i < 260; i++) {
		g_autofree gchar *room = g_strdup_printf("new%u", i);

		before = lc_app_test_count_received(fx.app);
		for (k = 0; k < 6; k++)
			say(&fx, room, "w-new");
		g_assert_cmpuint(lc_app_test_count_received(fx.app) - before, ==,
		                 i < 256 ? 4 : 0);
	}
	g_assert_cmpuint(before, ==, 512 + 1024);
	fx_clear(&fx);
}

/* What was kept is answered, in its order, and more is taken after that. */
static void
test_hook_queue_goes_on(void)
{
	Fx fx = { 0 };
	g_autofree gchar *expected = NULL;
	GString *all = g_string_new(NULL);
	guint i;

	fx_init_gate(&fx, "pre_receive", "");
	for (i = 0; i < 70; i++) {
		g_autofree gchar *body = g_strdup_printf("w-%u", i);

		say(&fx, "r", body);
		if (i < 64)
			g_string_append_printf(all, "%s ", body);
	}
	open_gate(&fx);
	PUMP_UNTIL(lc_app_test_count_received(fx.app) == 0);
	say(&fx, "r", "w-after");
	g_string_append(all, "w-after ");
	expected = g_string_free(all, FALSE);
	PUMP_UNTIL(count_sent(&fx, "re w-after") == 1);
	assert_turns(&fx, expected);
	g_assert_cmpuint(count_sent(&fx, CROWDED), ==, 1);
	fx_clear(&fx);
}

static void
say_as(Fx *fx, const gchar *sender, gboolean trusted, const gchar *body)
{
	LcInboundMessage *msg = lc_inbound_message_new(
		"sink", sender, sender, "r", "th", body, 0);

	lc_inbound_message_set_sender_trusted(msg, trusted);
	g_signal_emit_by_name(fx->sink, "message-received", msg);
	lc_inbound_message_free(msg);
}
/*
 * !stop is carried out while the hooks of the messages before it, and its
 * own, have not ended.  Those go no further, a command among them does, and
 * what comes later is as ever.  The hooks have seen all of it.
 */
static void
test_hook_stop(void)
{
	Fx fx = { 0 };
	g_autofree gchar *path = NULL;
	g_autofree gchar *seen = NULL;
	gchar *line;
	guint lines = 0;

	fx_init_gate(&fx, "pre_receive", "");
	say(&fx, "r", "w-1");
	say(&fx, "r", "!help");
	say(&fx, "r", "w-2");
	say(&fx, "other", "w-other");
	say(&fx, "r", "!stop");
	PUMP_UNTIL(fx.sink->sent->len == 1);
	g_assert_cmpstr(sent(&fx, 0), ==, "r|th|Stopped.");
	say(&fx, "r", "w-3");
	pump_for(100);
	g_assert_cmpuint(fx.sink->sent->len, ==, 1);

	open_gate(&fx);
	PUMP_UNTIL(count_sent(&fx, "re w-3") == 1 &&
	           count_sent(&fx, "re w-other") == 1);
	g_assert_cmpuint(count_sent(&fx, "Available commands") , ==, 1);
	g_assert_cmpuint(count_sent(&fx, "re w-"), ==, 2);
	g_assert_cmpuint(count_sent(&fx, "topped"), ==, 1);
	g_assert_cmpuint(lc_app_test_count_received(fx.app), ==, 0);

	path = g_build_filename(fx.dir, "seen", NULL);
	g_assert_true(g_file_get_contents(path, &seen, NULL, NULL));
	for (line = seen; (line = strchr(line, '\n')) != NULL; line++)
		lines++;
	g_assert_cmpuint(lines, ==, 6);
	g_assert_nonnull(strstr(seen, "!stop"));
	fx_clear(&fx);
}

/* As above with a queue that is full: it has room again at once. */
static void
test_hook_stop_when_full(void)
{
	Fx fx = { 0 };
	guint i;

	fx_init_gate(&fx, "pre_receive", "");
	for (i = 0; i < 100; i++)
		say(&fx, "r", "w-flood");
	say(&fx, "r", "!kill");
	PUMP_UNTIL(count_sent(&fx, "r|th|Stopped.") == 1);
	/* The hooks of those 64 run on, and so do its own; but there is room,
	 * for 64 more and their 2 MiB. */
	g_assert_cmpuint(lc_app_test_count_received(fx.app), ==, 65);
	lc_app_test_forget_notices(fx.app);
	for (i = 0; i < 65; i++) {
		g_autofree gchar *body = g_strdup_printf("w-%u", i);

		g_assert_cmpuint(count_sent(&fx, CROWDED), ==, 1);
		say(&fx, "r", body);
	}
	g_assert_cmpuint(count_sent(&fx, CROWDED), ==, 2);
	g_assert_cmpuint(lc_app_test_count_received(fx.app), ==, 65 + 64);
	say(&fx, "r", "!stop");
	g_assert_cmpuint(kept_of(&fx, "r", 2, 1500 * 1000), ==, 1);
	say(&fx, "r", "!stop");
	g_assert_cmpuint(kept_of(&fx, "r", 2, 1500 * 1000), ==, 1);
	say(&fx, "r", "!stop");
	say(&fx, "r", "w-last");
	open_gate(&fx);
	PUMP_UNTIL(count_sent(&fx, "re w-last") == 1);
	g_assert_cmpuint(lc_app_test_count_received(fx.app), ==, 0);
	assert_turns(&fx, "w-last ");
	fx_clear(&fx);
}

/* One whose post_receive hooks run has no turn yet, and is stopped all the
 * same, with what is behind it. */
static void
test_hook_stop_post(void)
{
	Fx fx = { 0 };
	g_autofree gchar *seen = NULL;

	fx_init_gate(&fx, "post_receive", "");
	seen = g_build_filename(fx.dir, "seen", NULL);
	say(&fx, "r", "w-1");
	say(&fx, "r", "w-2");
	say(&fx, "other", "w-other");
	PUMP_UNTIL(g_file_test(seen, G_FILE_TEST_EXISTS));
	say(&fx, "r", "!stop");
	PUMP_UNTIL(fx.sink->sent->len == 1);
	g_assert_cmpstr(sent(&fx, 0), ==, "r|th|Stopped.");
	say(&fx, "r", "!stop");
	PUMP_UNTIL(fx.sink->sent->len == 2);
	g_assert_cmpstr(sent(&fx, 1), ==, "r|th|No active task to stop.");
	say(&fx, "r", "w-3");

	open_gate(&fx);
	PUMP_UNTIL(count_sent(&fx, "re w-3") == 1 &&
	           count_sent(&fx, "re w-other") == 1);
	pump_for(100);
	g_assert_cmpuint(count_sent(&fx, "re w-"), ==, 2);
	g_assert_cmpuint(lc_app_test_count_received(fx.app), ==, 0);
	fx_clear(&fx);
}

/* Not for who may not, nor for a word that only begins like it. */
static void
test_hook_stop_refused(void)
{
	Fx fx = { 0 };

	fx_init_gate(&fx, "pre_receive", "");
	say(&fx, "r", "w-1");
	say_as(&fx, "mallory", TRUE, "!stop");
	say_as(&fx, "someone", FALSE, "!stop");
	say(&fx, "r", "!stopwatch w-x");
	say(&fx, "r", "please !stop w-2");
	pump_for(100);
	g_assert_cmpuint(fx.sink->sent->len, ==, 0);
	open_gate(&fx);
	PUMP_UNTIL(count_sent(&fx, "re w-2") == 1);
	g_assert_cmpuint(count_sent(&fx, "re w-1"), ==, 1);
	g_assert_cmpuint(count_sent(&fx, "topped"), ==, 0);
	g_assert_cmpuint(count_sent(&fx, "No active"), ==, 0);
	fx_clear(&fx);
}

/* As of a message: once a minute for a room, and apart from that one. */
static void
test_reply_notice(void)
{
	Fx fx = { 0 };
	guint i;

	fx_init(&fx, NULL,
	        "lc->on_response => park->fail();\n"
	        "lc->on_message where event->body =~ \"bad\"\n"
	        "    => park->fail();\n");
	for (i = 0; i < 4; i++)
		say(&fx, "r", "w-a");
	say(&fx, "other", "w-a");
	PUMP_UNTIL(fx.sink->sent->len == 2 && rows(&fx) == 0);
	assert_turns(&fx, "w-a w-a w-a w-a w-a ");
	g_assert_cmpuint(count_sent(&fx, "r|th|" UNSENT), ==, 2);
	g_assert_cmpuint(count_sent(&fx, "other|th|" UNSENT), ==, 1);
	say(&fx, "r", "w-bad");
	PUMP_UNTIL(fx.sink->sent->len == 3);
	g_assert_cmpstr(sent(&fx, 2), ==, "r|th|" NOTICE);
	PUMP_UNTIL(!fx.sink->typing);
	fx_clear(&fx);
}

#ifndef HOLD_BASE

typedef struct {
	gboolean           told;
	LcPodFilterVerdict verdict;
} Told;

static void
on_told(LcPodFilterVerdict verdict, const gchar *body, gpointer user_data)
{
	Told *told = user_data;

	(void)body;
	g_assert_false(told->told);
	told->told = TRUE;
	told->verdict = verdict;
}

static gboolean
begin(
	LcPodomation *pod,
	const gchar  *session,
	const gchar  *body,
	LcPodFilter **request,
	Told         *told
){
	LcInboundMessage *msg = lc_inbound_message_new("c", "s", "S", session,
	                                               NULL, body, 0);
	g_autofree gchar *changed = NULL;

	memset(told, 0, sizeof *told);
	if (lc_podomation_filter_begin_inbound(pod,
		LC_POD_ORIGIN_MESSAGE, msg, 0, session, request,
	                                       &told->verdict, &changed,
	                                       on_told, told)) {
		told->told = TRUE;
		g_assert_null(*request);
	}
	lc_inbound_message_free(msg);
	return told->told;
}

/* An LcPodomation of its own beside the app, on an engine of its own. */
static LcPodomation *
own_pod(Fx *fx, PodEngine *engine, const gchar *rules)
{
	g_autoptr(LcConfig) config = lc_config_new();
	g_autoptr(GError) error = NULL;
	g_autofree gchar *path = g_build_filename(fx->dir, "own.yaml", NULL);
	g_auto(GStrv) lines = g_strsplit(rules, "\n", -1);
	g_autofree gchar *dsl = g_strjoinv("\n    ", lines);
	g_autofree gchar *yaml = g_strdup_printf(
		"podomation:\n"
		"  enabled: \"true\"\n"
		"  dsl: |\n"
		"    pod lc = lc_event->new();\n"
		"    %s\n", dsl);
	LcPodomation *pod;

	g_assert_true(g_file_set_contents(path, yaml, -1, NULL));
	g_assert_true(lc_config_load_from_path(config, path, &error));
	g_assert_no_error(error);
	pod_config_set_handler_timeout_seconds(pod_engine_get_config(engine),
	                                       0);
	g_assert_true(pod_module_manager_register(
		pod_engine_get_module_manager(engine),
		g_object_new(TEST_TYPE_PARK, NULL)));
	g_assert_true(pod_engine_start_embedded(engine, &error));
	g_assert_no_error(error);
	pod = lc_podomation_new_with_engine(config, engine);
	lc_podomation_set_app(pod, fx->app);
	g_assert_true(lc_podomation_start(pod, &error));
	g_assert_no_error(error);
	return pod;
}

/* ── A rule whose far end is gone ────────────────────────────────── */

#define WAITS "lc->on_message where event->body =~ \"hold\"\n" \
              "    => park->hold(\"{event->body}\");\n" \
              "lc->on_message where event->body == \"bad\"\n" \
              "    => lc_event->block_message(\"no\");\n"

/* One message of @session that nobody answers. */
static void
one_deadline(LcPodomation *pod, const gchar *session)
{
	LcPodFilter *request = NULL;
	Told told;

	g_assert_false(begin(pod, session, "hold", &request, &told));
	PUMP_UNTIL(told.told);
	g_assert_cmpint(told.verdict, ==, LC_POD_FILTER_UNDECIDED);
	g_ptr_array_set_size(parked, 0);
}

/* Whether a message of @session is waited for.  It is taken back, and what
 * waits besides is left alone. */
static gboolean
is_waited_for(LcPodomation *pod, const gchar *session)
{
	LcPodFilter *request = NULL;
	guint before = parked->len;
	gboolean over;
	Told told;

	over = begin(pod, session, "hold", &request, &told);
	if (over)
		g_assert_cmpint(told.verdict, ==, LC_POD_FILTER_UNDECIDED);
	else
		lc_pod_filter_cancel(request, NULL, NULL);
	g_ptr_array_set_size(parked, before);
	return !over;
}

/* What needs no wait is filtered as ever. */
static void
assert_quick_rules_work(LcPodomation *pod, const gchar *session)
{
	LcPodFilter *request = NULL;
	Told told;

	g_assert_true(begin(pod, session, "hello", &request, &told));
	g_assert_cmpint(told.verdict, ==, LC_POD_FILTER_PASS);
	g_assert_true(begin(pod, session, "bad", &request, &told));
	g_assert_cmpint(told.verdict, ==, LC_POD_FILTER_BLOCK);
}

/*
 * One person's slow messages, one after the other, and one more whenever
 * their pause is over: nobody is waited for of that session, and everybody
 * else is as ever.
 */
static void
test_slow_session(void)
{
	Fx fx = { 0 };
	g_autoptr(PodEngine) engine = pod_engine_new();
	g_autoptr(LcPodomation) pod = NULL;
	LcPodFilter *request = NULL;
	Told told;
	guint i;

	fx_init(&fx, NULL, "");
	pod = own_pod(&fx, engine, WAITS);
	lc_podomation_set_filter_times(pod, 50, 300 * 1000);

	/* An answer in between: the count begins again. */
	one_deadline(pod, "s");
	one_deadline(pod, "s");
	g_assert_false(begin(pod, "s", "hold", &request, &told));
	answer("hold", TRUE);
	PUMP_UNTIL(told.told);
	g_assert_cmpint(told.verdict, ==, LC_POD_FILTER_PASS);

	for (i = 0; i < 3; i++) {
		g_assert_true(is_waited_for(pod, "s"));
		one_deadline(pod, "s");
	}
	g_assert_false(is_waited_for(pod, "s"));
	assert_quick_rules_work(pod, "s");
	g_assert_true(is_waited_for(pod, "t"));

	for (i = 0; i < 4; i++) {
		pump_for(350);
		one_deadline(pod, "s");
		g_assert_false(is_waited_for(pod, "s"));
		g_assert_true(is_waited_for(pod, "t"));
	}

	/* One that is answered after the pause, and another while it is tried */
	pump_for(350);
	g_assert_false(begin(pod, "s", "hold", &request, &told));
	{
		LcPodFilter *second = NULL;
		Told other;

		g_assert_true(begin(pod, "s", "hold-2", &second, &other));
		g_assert_cmpint(other.verdict, ==, LC_POD_FILTER_UNDECIDED);
	}
	answer("hold", TRUE);
	PUMP_UNTIL(told.told);
	g_assert_cmpint(told.verdict, ==, LC_POD_FILTER_PASS);
	g_assert_true(is_waited_for(pod, "s"));

	lc_podomation_stop(pod);
	g_clear_object(&pod);
	pod_engine_stop(engine);
	fx_clear(&fx);
}

/*
 * A far end that is gone, seen from three sessions: nobody is waited for.
 * After the pause one message of each session is tried.  One deadline does
 * not begin another pause, three in a row do, and an answer ends it.
 */
static void
test_dead_rule(void)
{
	static const gchar *const rooms[] = { "a", "b", "c" };
	Fx fx = { 0 };
	g_autoptr(PodEngine) engine = pod_engine_new();
	g_autoptr(LcPodomation) pod = NULL;
	LcPodFilter *first = NULL;
	LcPodFilter *second = NULL;
	Told told;
	Told other;
	guint i;

	fx_init(&fx, NULL, "");
	pod = own_pod(&fx, engine, WAITS);
	lc_podomation_set_filter_times(pod, 100, 400 * 1000);

	/* Three at the same time are one: the far end may have been slow once. */
	{
		LcPodFilter *requests[3];
		Told three[3];

		for (i = 0; i < 3; i++)
			g_assert_false(begin(pod, rooms[i], "hold", &requests[i],
			                     &three[i]));
		PUMP_UNTIL(three[0].told && three[1].told && three[2].told);
		g_ptr_array_set_size(parked, 0);
		g_assert_true(is_waited_for(pod, "v"));
	}
	one_deadline(pod, "a");
	g_assert_true(is_waited_for(pod, "v"));
	one_deadline(pod, "b");

	g_assert_false(is_waited_for(pod, "v"));
	g_assert_false(is_waited_for(pod, "a"));
	g_assert_false(is_waited_for(pod, "never-seen"));
	assert_quick_rules_work(pod, "v");

	/* One of each session at a time, and two at once count as one. */
	pump_for(450);
	g_assert_false(begin(pod, "a", "hold-a", &first, &told));
	g_assert_false(begin(pod, "w", "hold-w", &second, &other));
	g_assert_false(is_waited_for(pod, "a"));
	g_assert_false(is_waited_for(pod, "w"));
	g_assert_true(is_waited_for(pod, "x"));
	PUMP_UNTIL(told.told && other.told);
	g_ptr_array_set_size(parked, 0);
	g_assert_true(is_waited_for(pod, "w"));

	/* The third in a row begins another pause, if it is not of one that
	 * had part in the first. */
	one_deadline(pod, "v");
	one_deadline(pod, "b");
	one_deadline(pod, "c");
	g_assert_true(is_waited_for(pod, "x"));
	one_deadline(pod, "u");
	g_assert_false(is_waited_for(pod, "x"));

	/* And an answer ends it before its time. */
	pump_for(450);
	g_assert_false(begin(pod, "x", "hold", &first, &told));
	answer("hold", TRUE);
	PUMP_UNTIL(told.told);
	g_assert_cmpint(told.verdict, ==, LC_POD_FILTER_PASS);
	/* Not one at a time: they all are again. */
	g_assert_false(begin(pod, "y", "hold-y", &first, &told));
	g_assert_true(is_waited_for(pod, "z"));
	answer("hold-y", TRUE);
	PUMP_UNTIL(told.told);

	/* An answer between the second and the third: none for everybody */
	one_deadline(pod, "e");
	one_deadline(pod, "f");
	g_assert_false(begin(pod, "y", "hold", &first, &told));
	answer("hold", TRUE);
	PUMP_UNTIL(told.told);
	one_deadline(pod, "g");
	g_assert_true(is_waited_for(pod, "z"));

	lc_podomation_stop(pod);
	g_clear_object(&pod);
	pod_engine_stop(engine);
	fx_clear(&fx);
}

/* Time goes on by hand from here, a second with each call, and everybody
 * who is to be told is. */
static void
second_passes(LcPodomation *pod)
{
	lc_podomation_advance_filters(pod, G_USEC_PER_SEC);
	while (g_main_context_iteration(NULL, FALSE))
		;
}

/* Whose the slow texts are: a new conversation's each; one of three; one of
 * three, and each has one that is answered before its slow one. */
typedef enum { FOE_THREE, FOE_FRESH, FOE_ANSWERED } FoeKind;

/*
 * A foe has a slow text on its way whenever it can.  Strangers write every
 * @every seconds, and their rules are answered a second later; or nobody
 * writes, and it is only asked each second whether somebody would be waited
 * for.
 *
 * Returns: the percentage, of the strangers or of the seconds
 */
static guint
served_beside_foe(LcPodomation *pod, FoeKind kind, guint every)
{
	LcPodFilter *request = NULL;
	Told *strangers = g_new0(Told, 1501);
	Told foe = { 0 };
	gboolean busy = FALSE;
	guint sent_by_foe = 0;
	guint turn = 0;
	guint good = 0;
	guint all = 0;
	guint i;
	guint t;

	/* Ten pauses of a minute, with what it took to bring each about */
	for (t = 0; t < 1500; t++) {
		if (!busy || foe.told) {
			gboolean quick = kind == FOE_ANSWERED && turn % 6 < 3;
			g_autofree gchar *name = g_strdup_printf(
				"foe%u", kind == FOE_FRESH ? turn : turn % 3);

			busy = !begin(pod, name, quick ? "hold-new" : "hold-foe",
			              &request, &foe);
			turn += busy;
			sent_by_foe += busy && !quick;
		}
		if (every == 0) {
			good += is_waited_for(pod, "stranger");
			all++;
		} else if (t % every == 0) {
			g_autofree gchar *name = g_strdup_printf("new%u", t);

			(void)begin(pod, name, "hold-new", &request,
			            &strangers[all++]);
		}
		second_passes(pod);
		if (waiting("hold-new") > 0) {
			answer("hold-new", TRUE);
			second_passes(pod);
		}
	}
	while (busy && !foe.told)
		second_passes(pod);
	for (i = 0; every != 0 && i < all; i++) {
		g_assert_true(strangers[i].told);
		good += strangers[i].verdict == LC_POD_FILTER_PASS;
	}
	g_free(strangers);
	g_ptr_array_set_size(parked, 0);
	g_test_message("the foe's slow messages: %u; served: %u of %u",
	               sent_by_foe, good, all);
	return good * 100 / all;
}

/*
 * One slow text after the other shuts nobody else out: not for nine tenths
 * of the time where nobody has an answer, and for nothing once somebody has.
 */
static void
test_slow_trial(gconstpointer data)
{
	FoeKind kind = GPOINTER_TO_INT(data);
	Fx fx = { 0 };
	guint i;
	static const struct { guint every; guint least[3]; } cases[] = {
		{ 0, { 95, 60, 95 } }, { 20, { 100, 100, 100 } },
		{ 80, { 100, 100, 100 } }
	};

	fx_init(&fx, NULL, "");
	for (i = 0; i < G_N_ELEMENTS(cases); i++) {
		g_autoptr(PodEngine) engine = pod_engine_new();
		g_autoptr(LcPodomation) pod = own_pod(&fx, engine, WAITS);

		lc_podomation_set_filter_times(pod, 30 * 1000,
		                               60 * G_USEC_PER_SEC);
		g_assert_cmpuint(served_beside_foe(pod, kind, cases[i].every),
		                 >=, cases[i].least[kind]);
		lc_podomation_stop(pod);
		g_clear_object(&pod);
		pod_engine_stop(engine);
		pump_for(20);
	}
	fx_clear(&fx);
}

/*
 * A pause that nobody has ended is over after ten of them, for all and for a
 * session of its own: somebody who writes twice has both waited for.
 */
static void
test_dead_rule_is_forgotten(gconstpointer data)
{
	gboolean own = GPOINTER_TO_INT(data);
	Fx fx = { 0 };
	g_autoptr(PodEngine) engine = pod_engine_new();
	g_autoptr(LcPodomation) pod = NULL;
	LcPodFilter *request = NULL;
	Told slow[3];
	Told told[4];
	guint i;
	guint t;

	fx_init(&fx, NULL, "");
	pod = own_pod(&fx, engine, WAITS);
	lc_podomation_set_filter_times(pod, 30 * 1000, 60 * G_USEC_PER_SEC);
	second_passes(pod);
	for (i = 0; i < 3; i++) {
		g_autofree gchar *name = own ? g_strdup("v")
		                             : g_strdup_printf("s%u", i);

		g_assert_false(begin(pod, name, "hold", &request, &slow[i]));
		for (t = 0; t < 31; t++)
			second_passes(pod);
		g_assert_true(slow[i].told);
	}
	g_assert_false(is_waited_for(pod, "v"));

	/* Nine pauses on, one at a time still */
	for (t = 0; t < 9 * 60; t++)
		second_passes(pod);
	g_assert_false(begin(pod, "v", "hold", &request, &told[0]));
	g_assert_false(is_waited_for(pod, "v"));
	lc_pod_filter_cancel(request, NULL, NULL);

	lc_podomation_advance_filters(pod, 8 * G_TIME_SPAN_HOUR);
	for (i = 1; i < 4; i++)
		g_assert_false(begin(pod, "v", "hold", &request, &told[i]));

	lc_podomation_stop(pod);
	while (g_main_context_iteration(NULL, FALSE))
		;
	g_clear_object(&pod);
	pod_engine_stop(engine);
	fx_clear(&fx);
}

/* A message of @name that nobody answers in time, and that is waited for. */
static void
slow_one(LcPodomation *pod, const gchar *name)
{
	LcPodFilter *request = NULL;
	Told told;
	guint t;

	g_assert_false(begin(pod, name, "hold", &request, &told));
	for (t = 0; t < 31; t++)
		second_passes(pod);
	g_assert_true(told.told);
	g_assert_cmpint(told.verdict, ==, LC_POD_FILTER_UNDECIDED);
}

/* A message of @name that is answered a second later. */
static void
quick_one(LcPodomation *pod, const gchar *name)
{
	LcPodFilter *request = NULL;
	Told told;

	g_ptr_array_set_size(parked, 0);
	g_assert_false(begin(pod, name, "hold-new", &request, &told));
	second_passes(pod);
	answer("hold-new", TRUE);
	second_passes(pod);
	g_assert_true(told.told);
	g_assert_cmpint(told.verdict, ==, LC_POD_FILTER_PASS);
}

/*
 * Who had part in a pause for all has one of its own like anybody, and an
 * answer ends that one: two of its messages are waited for again.
 */
static void
test_blamed_has_its_own_pause(void)
{
	Fx fx = { 0 };
	g_autoptr(PodEngine) engine = pod_engine_new();
	g_autoptr(LcPodomation) pod = NULL;
	LcPodFilter *request = NULL;
	Told told[2];
	guint i;

	fx_init(&fx, NULL, "");
	pod = own_pod(&fx, engine, WAITS);
	lc_podomation_set_filter_times(pod, 30 * 1000, 60 * G_USEC_PER_SEC);
	second_passes(pod);
	slow_one(pod, "a");
	slow_one(pod, "b");
	slow_one(pod, "v");
	g_assert_false(is_waited_for(pod, "x"));
	lc_podomation_advance_filters(pod, 61 * G_USEC_PER_SEC);

	/* Its second and its third: now it has a pause, and "x" has none */
	slow_one(pod, "v");
	slow_one(pod, "v");
	g_assert_false(is_waited_for(pod, "v"));
	g_assert_true(is_waited_for(pod, "x"));
	lc_podomation_advance_filters(pod, 61 * G_USEC_PER_SEC);

	quick_one(pod, "v");
	for (i = 0; i < 2; i++)
		g_assert_false(begin(pod, "v", "hold", &request, &told[i]));

	lc_podomation_stop(pod);
	while (g_main_context_iteration(NULL, FALSE))
		;
	g_clear_object(&pod);
	pod_engine_stop(engine);
	fx_clear(&fx);
}

/*
 * Ten pauses run from the pause a session had part in, not from its own
 * deadline, which may have been long before that.
 */
static void
test_blame_runs_from_the_pause(void)
{
	Fx fx = { 0 };
	g_autoptr(PodEngine) engine = pod_engine_new();
	g_autoptr(LcPodomation) pod = NULL;

	fx_init(&fx, NULL, "");
	pod = own_pod(&fx, engine, WAITS);
	lc_podomation_set_filter_times(pod, 30 * 1000, 60 * G_USEC_PER_SEC);
	second_passes(pod);
	slow_one(pod, "a");
	lc_podomation_advance_filters(pod, 4 * G_TIME_SPAN_MINUTE);
	slow_one(pod, "b");
	lc_podomation_advance_filters(pod, 4 * G_TIME_SPAN_MINUTE);
	slow_one(pod, "c");
	g_assert_false(is_waited_for(pod, "x"));
	lc_podomation_advance_filters(pod, 3 * G_TIME_SPAN_MINUTE);
	quick_one(pod, "x");

	/* More than ten minutes after its deadline, and less after the pause:
	 * with two that are new it does not make three */
	slow_one(pod, "a");
	slow_one(pod, "d");
	slow_one(pod, "e");
	g_assert_true(is_waited_for(pod, "x"));
	slow_one(pod, "f");
	g_assert_false(is_waited_for(pod, "x"));

	lc_podomation_stop(pod);
	while (g_main_context_iteration(NULL, FALSE))
		;
	g_clear_object(&pod);
	pod_engine_stop(engine);
	fx_clear(&fx);
}

/*
 * Nobody answers any more, and twenty sessions write each ten seconds.  After
 * the first pause it is tried again and again, but one in four messages at
 * most waits out its deadline for that.
 */
static void
test_dead_rule_goes_on(void)
{
	Fx fx = { 0 };
	g_autoptr(PodEngine) engine = pod_engine_new();
	g_autoptr(LcPodomation) pod = NULL;
	Told *told = g_new0(Told, 20 * 120);
	guint waited = 0;
	guint n = 0;
	guint t;
	guint i;

	fx_init(&fx, NULL, "");
	pod = own_pod(&fx, engine, WAITS);
	lc_podomation_set_filter_times(pod, 30 * 1000, 60 * G_USEC_PER_SEC);
	for (t = 0; t < 1200; t++) {
		for (i = 0; t % 10 == 0 && i < 20; i++) {
			LcPodFilter *request = NULL;
			g_autofree gchar *name = g_strdup_printf("s%u", i);

			waited += !begin(pod, name, "hold", &request, &told[n++]);
		}
		second_passes(pod);
	}
	for (t = 0; t < 31; t++)
		second_passes(pod);
	for (i = 0; i < n; i++) {
		g_assert_true(told[i].told);
		g_assert_cmpint(told[i].verdict, ==, LC_POD_FILTER_UNDECIDED);
	}
	g_test_message("waited for: %u of %u", waited, n);
	g_assert_cmpuint(waited, >, 20 * 3);
	g_assert_cmpuint(waited, <, n / 4);

	lc_podomation_stop(pod);
	g_clear_object(&pod);
	pod_engine_stop(engine);
	fx_clear(&fx);
	g_free(told);
}

/*
 * Where the engine itself waits for a handler, each that is tried holds the
 * whole agent: one deadline of a session that has not counted yet is enough
 * for the next pause, and one that has does not begin it.
 */
static void
test_dead_rule_inside(void)
{
	static const gchar *const rooms[] = { "a", "b", "c", "d", "a" };
	Fx fx = { 0 };
	g_autoptr(PodEngine) engine = pod_engine_new();
	g_autoptr(LcPodomation) pod = NULL;
	LcPodFilter *request = NULL;
	Told told;
	guint i;

	fx_init(&fx, NULL, "");
	pod = own_pod(&fx, engine, "lc->on_message => park->nest();\n");
	lc_podomation_set_filter_times(pod, 50, 300 * 1000);
	for (i = 0; i < G_N_ELEMENTS(rooms); i++) {
		if (i >= 3)
			pump_for(320);
		nest_go = FALSE;
		g_timeout_add(100, on_time, &nest_go);
		(void)begin(pod, rooms[i], "hold", &request, &told);
		PUMP_UNTIL(told.told);
		g_assert_cmpint(told.verdict, ==, LC_POD_FILTER_UNDECIDED);
		g_assert_true(nest_go);

		/* Whether the next one is asked about at all */
		if (i < 2)
			continue;
		nest_go = TRUE;
		deepest = 0;
		if (i == 4)
			break;
		g_assert_true(begin(pod, "x", "hold", &request, &told));
		g_assert_cmpuint(deepest, ==, 0);
	}
	g_assert_true(begin(pod, "x", "hold", &request, &told));
	g_assert_cmpuint(deepest, ==, 1);
	g_assert_cmpint(told.verdict, ==, LC_POD_FILTER_PASS);

	lc_podomation_stop(pod);
	g_clear_object(&pod);
	pod_engine_stop(engine);
	fx_clear(&fx);
}

/*
 * A rule the engine waited for, and that ended in time, is an answer: slow
 * ones with such in between do not add up.  One that waits for nothing, and
 * one that failed, are none.
 */
static void
test_answer_inside(gconstpointer data)
{
	const gchar *between = data;
	gboolean counts = strcmp(between, "nest") == 0;
	Fx fx = { 0 };
	g_autoptr(PodEngine) engine = pod_engine_new();
	g_autoptr(LcPodomation) pod = NULL;
	LcPodFilter *request = NULL;
	Told told;
	guint i;

	fx_init(&fx, NULL, "");
	pod = own_pod(&fx, engine,
	              "lc->on_message where event->body =~ \"nest\"\n"
	              "    => park->nest();\n"
	              "lc->on_message where event->body =~ \"fail\"\n"
	              "    => park->fail();\n");
	lc_podomation_set_filter_times(pod, 200, 10 * G_USEC_PER_SEC);
	for (i = 0; i < 3; i++) {
		g_autofree gchar *name = g_strdup_printf("foe%u", i);

		nest_go = FALSE;
		g_timeout_add(250, on_time, &nest_go);
		(void)begin(pod, name, "nest", &request, &told);
		PUMP_UNTIL(told.told);
		g_assert_cmpint(told.verdict, ==, LC_POD_FILTER_UNDECIDED);
		if (i == 2)
			break;

		nest_go = FALSE;
		g_timeout_add(10, on_time, &nest_go);
		(void)begin(pod, "v", between, &request, &told);
		PUMP_UNTIL(told.told && nest_go);
		g_assert_cmpint(told.verdict, ==, strstr(between, "fail") != NULL
			? LC_POD_FILTER_UNDECIDED : LC_POD_FILTER_PASS);
	}
	nest_go = TRUE;
	(void)begin(pod, "v", "nest", &request, &told);
	g_assert_true(told.told);
	g_assert_cmpint(told.verdict, ==, counts ? LC_POD_FILTER_PASS
	                                         : LC_POD_FILTER_UNDECIDED);

	lc_podomation_stop(pod);
	g_clear_object(&pod);
	pod_engine_stop(engine);
	fx_clear(&fx);
}

/*
 * One that waited for its place has less than its time for its rules, and
 * that it ran out says nothing about them.
 */
static void
test_late_start_is_no_deadline(void)
{
	Fx fx = { 0 };
	g_autoptr(PodEngine) engine = pod_engine_new();
	g_autoptr(LcPodomation) pod = NULL;
	guint round;

	fx_init(&fx, NULL, "");
	pod = own_pod(&fx, engine, WAITS);
	lc_podomation_set_filter_times(pod, 300, 10 * G_USEC_PER_SEC);

	for (round = 0; round < 4; round++) {
		LcPodFilter *requests[4];
		Told told[4];
		guint i;

		for (i = 0; i < 4; i++)
			g_assert_false(begin(pod, "s", "hold", &requests[i],
			                     &told[i]));
		g_assert_cmpuint(parked->len, ==, 3);
		pump_for(150);
		for (i = 0; i < 3; i++)
			lc_pod_filter_cancel(requests[i], NULL, NULL);
		g_ptr_array_set_size(parked, 0);
		PUMP_UNTIL(told[3].told);
		g_assert_cmpuint(parked->len, ==, 1);
		g_assert_cmpint(told[3].verdict, ==, LC_POD_FILTER_UNDECIDED);
		g_ptr_array_set_size(parked, 0);
	}
	g_assert_true(is_waited_for(pod, "s"));

	lc_podomation_stop(pod);
	g_clear_object(&pod);
	pod_engine_stop(engine);
	fx_clear(&fx);
}

/*
 * A room that is never quiet: most of its messages begin late and have less
 * than their time.  Its deadlines are counted all the same once nobody in it
 * had an answer for as long as one takes.
 */
static void
test_dead_rule_in_a_busy_room(void)
{
	Fx fx = { 0 };
	g_autoptr(PodEngine) engine = pod_engine_new();
	g_autoptr(LcPodomation) pod = NULL;
	Told told[100];
	guint i;

	fx_init(&fx, NULL, "");
	pod = own_pod(&fx, engine, WAITS);
	lc_podomation_set_filter_times(pod, 100, 10 * G_USEC_PER_SEC);
	for (i = 0; i < G_N_ELEMENTS(told); i++) {
		LcPodFilter *request = NULL;

		(void)begin(pod, "s", "hold", &request, &told[i]);
		pump_for(10);
	}
	g_assert_false(is_waited_for(pod, "s"));

	lc_podomation_stop(pod);
	g_clear_object(&pod);
	pod_engine_stop(engine);
	pump_for(20);
	fx_clear(&fx);
}

/*
 * Forty places for messages and eight more only replies get; and one of a
 * session that has none on its way goes before one that came earlier.
 */
static void
test_places_of_all(void)
{
	Fx fx = { 0 };
	g_autoptr(PodEngine) engine = pod_engine_new();
	g_autoptr(LcPodomation) pod = NULL;
	LcPodFilter *requests[44];
	Told told[44];
	guint n = 0;
	guint i;

	fx_init(&fx, NULL, "");
	pod = own_pod(&fx, engine, WAITS
	              "lc->on_response => park->hold(\"reply\");\n");

	/* Thirteen sessions with three, and one with one */
	for (i = 0; i < 40; i++, n++) {
		g_autofree gchar *session = g_strdup_printf("s%u", i / 3);

		g_assert_false(begin(pod, session, "hold", &requests[n],
		                     &told[n]));
	}
	g_assert_cmpuint(parked->len, ==, 40);
	g_assert_false(begin(pod, "s0", "hold-more", &requests[n], &told[n]));
	n++;
	g_assert_false(begin(pod, "new", "hold-new", &requests[n], &told[n]));
	n++;
	g_assert_cmpuint(parked->len, ==, 40);

	{
		g_autoptr(LcOutboundMessage) reply = lc_outbound_message_new(
			"c", "r", NULL, "answer", NULL, NULL);
		LcPodFilterVerdict verdict;
		g_autofree gchar *body = NULL;

		g_assert_false(lc_podomation_filter_begin_outbound(pod,
			LC_POD_ORIGIN_MESSAGE, reply,
			"s0", "m", &requests[n], &verdict, &body, on_told,
			&told[n]));
		memset(&told[n], 0, sizeof told[n]);
		g_assert_cmpuint(waiting("reply"), ==, 1);
		n++;
	}

	/* One of s0's three ends: both may start then. */
	answer("hold", TRUE);
	PUMP_UNTIL(parked->len == 41);
	g_assert_cmpuint(waiting("hold-new"), ==, 1);
	g_assert_cmpuint(waiting("hold-more"), ==, 0);

	lc_podomation_stop(pod);
	g_clear_object(&pod);
	pod_engine_stop(engine);
	pump_for(50);
	fx_clear(&fx);
}

/* A reply of @session that says @text, as begin(). */
static gboolean
begin_reply(
	LcPodomation *pod,
	const gchar  *session,
	const gchar  *text,
	LcPodFilter **request,
	Told         *told
){
	g_autoptr(LcOutboundMessage) reply = lc_outbound_message_new(
		"c", "r", NULL, text, NULL, NULL);
	g_autofree gchar *body = NULL;

	memset(told, 0, sizeof *told);
	if (lc_podomation_filter_begin_outbound(pod, LC_POD_ORIGIN_MESSAGE,
			reply, session, "m", request, &told->verdict, &body,
			on_told, told))
		told->told = TRUE;
	return told->told;
}

/*
 * Slow rules on messages and on replies, from a session each, whichever
 * comes first: 48 places for both, some of them for each kind, and nobody is
 * refused by the engine for want of one.
 */
static void
test_places_of_both(gconstpointer data)
{
	gboolean replies_first = GPOINTER_TO_INT(data);
	Fx fx = { 0 };
	g_autoptr(PodEngine) engine = pod_engine_new();
	g_autoptr(LcPodomation) pod = NULL;
	LcPodFilter *request = NULL;
	Told told[120];
	guint n = 0;
	guint half;
	guint i;

	fx_init(&fx, NULL, "");
	pod = own_pod(&fx, engine, WAITS
	              "lc->on_response => park->hold(\"reply\");\n");
	for (half = 0; half < 2; half++) {
		for (i = 0; i < 60; i++) {
			g_autofree gchar *name = g_strdup_printf("s%u", i);

			if ((half == 0) == replies_first)
				g_assert_false(begin_reply(pod, name, "slow",
				                           &request, &told[n++]));
			else
				g_assert_false(begin(pod, name, "hold", &request,
				                     &told[n++]));
		}
	}
	g_assert_cmpuint(waiting("reply"), ==, replies_first ? 24 : 8);
	g_assert_cmpuint(waiting("hold"), ==, replies_first ? 24 : 40);

	/* Every one gets its answer, and each place goes to the next. */
	for (i = 0; i < n; i++) {
		while (g_main_context_iteration(NULL, FALSE))
			;
		g_assert_cmpuint(parked->len, <=, 48);
		g_assert_cmpuint(waiting("reply"), <=, 24);
		answer("", TRUE);
	}
	for (i = 0; i < n; i++) {
		PUMP_UNTIL(told[i].told);
		g_assert_cmpint(told[i].verdict, ==, LC_POD_FILTER_PASS);
	}

	lc_podomation_stop(pod);
	g_clear_object(&pod);
	pod_engine_stop(engine);
	fx_clear(&fx);
}

/*
 * Twenty sessions of somebody's have sent what they can.  A stranger gets in
 * and keeps the order of theirs: it is the last of whoever has the most that
 * goes.
 */
static void
test_flood_lets_strangers_in(void)
{
	Fx fx = { 0 };
	g_autoptr(PodEngine) engine = pod_engine_new();
	g_autoptr(LcPodomation) pod = NULL;
	LcPodFilter *request = NULL;
	Told *foe = g_new0(Told, 20 * 40);
	Told stranger[3];
	guint left[20] = { 0 };
	guint kept;
	guint i;
	guint k;

	fx_init(&fx, NULL, "");
	pod = own_pod(&fx, engine, WAITS);
	for (i = 0; i < 20; i++) {
		g_autofree gchar *name = g_strdup_printf("foe%u", i);

		for (k = 0; k < 40; k++)
			(void)begin(pod, name, "hold-foe", &request,
			            &foe[i * 40 + k]);
	}
	for (k = 0; k < G_N_ELEMENTS(stranger); k++)
		g_assert_false(begin(pod, "stranger", "hold", &request,
		                     &stranger[k]));
	while (g_main_context_iteration(NULL, FALSE))
		;

	/* 40 that are asked about, and 192 that wait to be, three of them the
	 * stranger's; of each session the first it sent, without a gap. */
	for (i = 0, kept = 0; i < 20; i++) {
		gboolean gone = FALSE;

		for (k = 0; k < 40; k++) {
			const Told *one = &foe[i * 40 + k];

			g_assert_true(one->told || !gone);
			gone = gone || one->told;
			left[i] += !one->told;
			if (one->told)
				g_assert_cmpint(one->verdict, ==,
				                LC_POD_FILTER_UNDECIDED);
		}
		kept += left[i];
		g_assert_cmpuint(left[i], >, 0);
		g_assert_cmpuint(left[i], <=, 35);
	}
	g_assert_cmpuint(kept, ==, 40 + 192 - 3);
	for (k = 0; k < G_N_ELEMENTS(stranger); k++)
		g_assert_false(stranger[k].told);

	lc_podomation_stop(pod);
	while (g_main_context_iteration(NULL, FALSE))
		;
	g_clear_object(&pod);
	pod_engine_stop(engine);
	fx_clear(&fx);
	g_free(foe);
}

/*
 * As many sessions as there are places, with one message each: one more is
 * refused if its rules would wait, and filtered as ever if they end by
 * themselves, unless one of its session came before it.
 */
static void
test_flood_ceiling(void)
{
	Fx fx = { 0 };
	g_autoptr(PodEngine) engine = pod_engine_new();
	g_autoptr(LcPodomation) pod = NULL;
	LcPodFilter *request = NULL;
	Told told[40 + 192];
	Told more[11];
	Told one;
	guint i;

	fx_init(&fx, NULL, "");
	pod = own_pod(&fx, engine, WAITS);
	for (i = 0; i < G_N_ELEMENTS(told); i++) {
		g_autofree gchar *name = g_strdup_printf("s%u", i);

		g_assert_false(begin(pod, name, "hold", &request, &told[i]));
	}
	g_assert_cmpuint(parked->len, ==, 40);
	for (i = 0; i < 100; i++) {
		g_autofree gchar *name = g_strdup_printf("late%u", i);

		g_assert_true(begin(pod, name, "hold", &request, &one));
		g_assert_cmpint(one.verdict, ==, LC_POD_FILTER_UNDECIDED);
		assert_quick_rules_work(pod, name);
	}
	g_assert_true(begin(pod, "s231", "hello", &request, &one));
	g_assert_cmpint(one.verdict, ==, LC_POD_FILTER_UNDECIDED);
	g_ptr_array_set_size(parked, 40);
	while (g_main_context_iteration(NULL, FALSE))
		;
	for (i = 0; i < G_N_ELEMENTS(told); i++)
		g_assert_false(told[i].told);

	/* Ten are answered, and as many as that have room; no more. */
	for (i = 0; i < 10; i++)
		answer("hold", TRUE);
	while (g_main_context_iteration(NULL, FALSE))
		;
	for (i = 0; i < 10; i++)
		g_assert_true(told[i].told);
	for (i = 0; i < 11; i++) {
		g_autofree gchar *name = g_strdup_printf("more%u", i);

		g_assert_cmpint(begin(pod, name, "hold", &request, &more[i]), ==,
		                i == 10);
	}

	lc_podomation_stop(pod);
	while (g_main_context_iteration(NULL, FALSE))
		;
	g_clear_object(&pod);
	pod_engine_stop(engine);
	fx_clear(&fx);
}

/*
 * As above, where the engine waits for some handlers itself and one of those
 * was too slow: nobody is asked past the ones that wait, since the whole
 * agent would wait for the answer.
 */
static void
test_flood_inside(void)
{
	Fx fx = { 0 };
	g_autoptr(PodEngine) engine = pod_engine_new();
	g_autoptr(LcPodomation) pod = NULL;
	LcPodFilter *request = NULL;
	Told *told = g_new0(Told, 40 + 192);
	Told one;
	guint i;

	fx_init(&fx, NULL, "");
	pod = own_pod(&fx, engine, WAITS
	              "lc->on_message where event->body == \"inside\"\n"
	              "    => park->nest();\n");
	lc_podomation_set_filter_times(pod, 50, 10 * G_USEC_PER_SEC);
	g_timeout_add(100, on_time, &nest_go);
	(void)begin(pod, "a", "inside", &request, &one);
	PUMP_UNTIL(one.told);
	g_assert_cmpint(one.verdict, ==, LC_POD_FILTER_UNDECIDED);

	lc_podomation_set_filter_times(pod, 20 * 1000, 10 * G_USEC_PER_SEC);
	for (i = 0; i < 40 + 192; i++) {
		g_autofree gchar *name = g_strdup_printf("s%u", i);

		g_assert_false(begin(pod, name, "hold", &request, &told[i]));
	}
	deepest = 0;
	g_assert_true(begin(pod, "c", "inside", &request, &one));
	g_assert_cmpint(one.verdict, ==, LC_POD_FILTER_UNDECIDED);
	g_assert_cmpuint(deepest, ==, 0);

	lc_podomation_stop(pod);
	while (g_main_context_iteration(NULL, FALSE))
		;
	g_clear_object(&pod);
	pod_engine_stop(engine);
	fx_clear(&fx);
	g_free(told);
}

/* Cancelled: nobody is told, and an answer that comes then does nothing. */
static void
test_cancel(void)
{
	Fx fx = { 0 };
	g_autoptr(PodEngine) engine = pod_engine_new();
	g_autoptr(LcPodomation) pod = NULL;
	LcPodFilter *request = NULL;
	LcPodFilterVerdict verdict;
	Told told[5];
	LcPodFilter *requests[5];
	guint i;

	fx_init(&fx, NULL, "");
	pod = own_pod(&fx, engine, HOLD_IN BLOCK);
	g_assert_false(begin(pod, "s", "hold", &request, &told[0]));
	lc_pod_filter_cancel(request, &verdict, NULL);
	g_assert_cmpint(verdict, ==, LC_POD_FILTER_UNDECIDED);
	g_assert_cmpuint(cancelled, ==, 1);
	answer("hold", TRUE);
	pump_for(100);
	g_assert_false(told[0].told);

	/* Running, waiting for a place, and done but not told yet */
	for (i = 0; i < 5; i++)
		g_assert_false(begin(pod, "s", "hold", &requests[i], &told[i]));
	g_assert_cmpuint(parked->len, ==, 3);
	lc_pod_filter_cancel(requests[4], NULL, NULL);
	answer("hold", TRUE);
	lc_pod_filter_cancel(requests[1], NULL, NULL);
	PUMP_UNTIL(told[0].told);
	g_assert_cmpint(told[0].verdict, ==, LC_POD_FILTER_BLOCK);

	/* The rest with the stop: told of, from the loop and not from in there */
	lc_podomation_stop(pod);
	g_assert_false(told[2].told);
	PUMP_UNTIL(told[2].told && told[3].told);
	g_assert_cmpint(told[2].verdict, ==, LC_POD_FILTER_UNDECIDED);
	g_assert_cmpint(told[3].verdict, ==, LC_POD_FILTER_UNDECIDED);
	g_assert_false(told[1].told);
	g_assert_false(told[4].told);
	g_assert_true(begin(pod, "s", "anything", &request, &told[0]));
	g_assert_cmpint(told[0].verdict, ==, LC_POD_FILTER_UNDECIDED);

	g_clear_object(&pod);
	pod_engine_stop(engine);
	fx_clear(&fx);
}

/*
 * A handler that is given up and calls block_message as it ends is too late:
 * the message is not filtered, which is another thing than blocked.
 */
static void
test_block_while_cancelled(void)
{
	Fx fx = { 0 };
	g_autoptr(PodEngine) engine = pod_engine_new();
	g_autoptr(LcPodomation) pod = NULL;
	LcPodFilter *request = NULL;
	Told told;

	fx_init(&fx, NULL, "");
	pod = own_pod(&fx, engine, HOLD_IN ";\n");
	lc_podomation_set_filter_times(pod, 50, G_USEC_PER_SEC);
	late_module = POD_MODULE(lc_podomation_get_module(pod));
	g_assert_false(begin(pod, "s", "hold", &request, &told));
	PUMP_UNTIL(told.told);
	g_assert_cmpuint(cancelled, ==, 1);
	g_assert_cmpint(told.verdict, ==, LC_POD_FILTER_UNDECIDED);

	late_module = NULL;
	lc_podomation_stop(pod);
	g_clear_object(&pod);
	pod_engine_stop(engine);
	fx_clear(&fx);
}

static guint try_warnings;

static void
count_try(
	const gchar    *domain,
	GLogLevelFlags  level,
	const gchar    *message,
	gpointer        user_data
){
	(void)domain;
	(void)level;
	(void)user_data;
	if (strstr(message, "inside a try") != NULL)
		try_warnings++;
}

static void
test_block_in_try(void)
{
	static const struct {
		const gchar *rules;
		guint        warnings;
	} cases[] = {
		{ "try { lc->on_message => lc_event->block_message(\"no\"); } "
		  "on_error { };", 1 },
		{ "try { lc->on_message => park->hold(\"x\")" BLOCK
		  "} on_error { };", 1 },
		{ "try { lc->on_message => park->note(\"x\"); } on_error { "
		  "lc->on_message => lc_event->block_message(\"no\"); };", 0 },
		{ HOLD_IN BLOCK, 0 },
	};
	guint i;

	for (i = 0; i < G_N_ELEMENTS(cases); i++) {
		Fx fx = { 0 };
		guint handler;

		try_warnings = 0;
		handler = g_log_set_handler("LibreClaw", G_LOG_LEVEL_WARNING,
		                            count_try, NULL);
		fx_init(&fx, NULL, cases[i].rules);
		g_test_message("%s", cases[i].rules);
		g_assert_cmpuint(try_warnings, ==, cases[i].warnings);
		g_log_remove_handler("LibreClaw", handler);
		fx_clear(&fx);
	}
}

#endif /* HOLD_BASE */

/* ── What was said in a voice message (VENTURE #1163) ────────────── */

#define TEST_TYPE_EAR (test_ear_get_type())
G_DECLARE_FINAL_TYPE(TestEar, test_ear, TEST, EAR, GObject)
struct _TestEar { GObject parent_instance; };

static gint ears;        /* transcriptions begun */
static gint ears_busy;   /* and not over */
static gint ear_closed;  /* they wait for this to be 0 */

static const gchar *
ear_name(LcSttProvider *self)
{
	(void)self;
	return "ear";
}

static const gchar *const *
ear_formats(LcSttProvider *self)
{
	static const gchar *const formats[] = { "audio/ogg", NULL };

	(void)self;
	return formats;
}

/* The file is what was said; "deaf" is a transcription that fails. */
static void
ear_thread(GTask *task, gpointer source, gpointer data,
           GCancellable *cancellable)
{
	GBytes *audio = data;
	g_autofree gchar *text = g_strndup(g_bytes_get_data(audio, NULL),
	                                   g_bytes_get_size(audio));

	(void)source;
	g_atomic_int_inc(&ears_busy);
	while (g_atomic_int_get(&ear_closed) &&
	       !g_cancellable_is_cancelled(cancellable))
		g_usleep(2000);
	g_atomic_int_add(&ears_busy, -1);
	if (strcmp(text, "deaf") == 0)
		g_task_return_new_error(task, G_IO_ERROR, G_IO_ERROR_FAILED,
		                        "nothing understood");
	else
		g_task_return_pointer(task, g_strdup(strcmp(text, "-") == 0
			? "" : text), g_free);
}

static void
ear_async(LcSttProvider *self, GBytes *audio, const gchar *mime_type,
          GHashTable *options, GCancellable *cancellable,
          GAsyncReadyCallback callback, gpointer user_data)
{
	g_autoptr(GTask) task = g_task_new(self, cancellable, callback,
	                                   user_data);

	(void)mime_type;
	(void)options;
	g_atomic_int_inc(&ears);
	g_task_set_task_data(task, g_bytes_ref(audio),
	                     (GDestroyNotify)g_bytes_unref);
	g_task_run_in_thread(task, ear_thread);
}

static gchar *
ear_finish(LcSttProvider *self, GAsyncResult *result, GError **error)
{
	(void)self;
	return g_task_propagate_pointer(G_TASK(result), error);
}

static void
test_ear_iface_init(LcSttProviderInterface *iface)
{
	iface->get_name = ear_name;
	iface->get_supported_formats = ear_formats;
	iface->transcribe_async = ear_async;
	iface->transcribe_finish = ear_finish;
}

G_DEFINE_FINAL_TYPE_WITH_CODE(TestEar, test_ear, G_TYPE_OBJECT,
	G_IMPLEMENT_INTERFACE(LC_TYPE_STT_PROVIDER, test_ear_iface_init))

static void
test_ear_class_init(TestEarClass *klass)
{
	(void)klass;
}

static void
test_ear_init(TestEar *self)
{
	(void)self;
}

#define EAR "audio:\n" \
            "  stt:\n" \
            "    enabled: true\n" \
            "    provider: ear\n"

static void
ear_register(Fx *fx)
{
	g_autoptr(TestEar) ear = g_object_new(TEST_TYPE_EAR, NULL);

	g_atomic_int_set(&ears, 0);
	g_atomic_int_set(&ears_busy, 0);
	g_atomic_int_set(&ear_closed, 0);
	lc_audio_manager_register_stt(lc_app_peek_audio_manager(fx->app),
	                              LC_STT_PROVIDER(ear));
}

static void
ear_init(Fx *fx, const gchar *rules, const gchar *extra)
{
	g_autofree gchar *all = g_strconcat(EAR, extra, NULL);

	fx_init_ex(fx, NULL, rules, all);
	ear_register(fx);
}

/* A voice message on @channel that says @words. */
static void
speak_on(
	Fx          *fx,
	LcChannel   *channel,
	const gchar *id,
	const gchar *room,
	const gchar *caption,
	const gchar *words
){
	static guint n;
	g_autofree gchar *name = g_strdup_printf("voice-%u.ogg", n++);
	g_autofree gchar *path = g_build_filename(fx->dir, name, NULL);
	g_autoptr(LcInboundMessage) msg = lc_inbound_message_new(
		lc_channel_get_id(channel), "someone", "Someone", room, "th",
		caption, 0);
	g_autoptr(LcAttachment) audio = lc_attachment_new(
		LC_ATTACHMENT_KIND_AUDIO, name, "audio/ogg", NULL, path,
		(gint64)strlen(words));

	g_assert_true(g_file_set_contents(path, words, -1, NULL));
	lc_inbound_message_add_attachment(msg, audio);
	lc_inbound_message_set_message_id(msg, id);
	g_signal_emit_by_name(channel, "message-received", msg);
}

static void
speak(Fx *fx, const gchar *room, const gchar *caption, const gchar *words)
{
	speak_on(fx, LC_CHANNEL(fx->sink), NULL, room, caption, words);
}

/* All the CLI was given. */
static gchar *
prompts(Fx *fx)
{
	g_autofree gchar *path = g_build_filename(fx->dir, "prompts", NULL);
	gchar *text = NULL;

	if (!g_file_get_contents(path, &text, NULL, NULL))
		return g_strdup("");
	return text;
}

/* A word that is blocked as text is blocked as voice, and the rules see a
 * message once, as the model is given it. */
static void
test_voice_is_seen(void)
{
	Fx fx = { 0 };

	ear_init(&fx, "lc->on_message => park->note(\"{event->body}\");\n"
	         "lc->on_message where event->body =~ \"secret\"\n"
	         "    => lc_event->block_message(\"no\");\n", NULL);
	speak(&fx, "r", "", "w-secret");
	PUMP_UNTIL(notes->len == 1);
	pump_for(300);
	g_assert_cmpuint(notes->len, ==, 1);
	g_assert_cmpstr(g_ptr_array_index(notes, 0), ==,
	                "[Transcribed audio]: w-secret");
	assert_turns(&fx, "");
	g_assert_cmpuint(fx.sink->sent->len, ==, 0);

	speak(&fx, "r", "a caption", "w-good");
	PUMP_UNTIL(count_sent(&fx, "re w-good") == 1);
	g_assert_cmpuint(notes->len, ==, 2);
	g_assert_cmpstr(g_ptr_array_index(notes, 1), ==,
	                "[Transcribed audio]: w-good\na caption");
	g_assert_cmpint(g_atomic_int_get(&ears), ==, 2);
	{
		g_autofree gchar *got = prompts(&fx);

		g_assert_nonnull(strstr(got, ": [Transcribed audio]: w-good\n"
		                             "a caption\n"));
	}
	fx_clear(&fx);
}

static void
test_voice_changed(void)
{
	Fx fx = { 0 };
	g_autofree gchar *got = NULL;

	ear_init(&fx, "lc->on_message where event->body =~ \"heard\"\n"
	         CHANGES, NULL);
	speak(&fx, "r", "", "w-heard");
	PUMP_UNTIL(fx.sink->sent->len == 1);
	assert_turns(&fx, "w-changed ");
	got = prompts(&fx);
	g_assert_null(strstr(got, "w-heard"));
	g_assert_null(strstr(got, "Transcribed"));
	g_assert_cmpint(g_atomic_int_get(&ears), ==, 1);
	fx_clear(&fx);
}

/* Nothing understood, and nothing said: as the model is given it. */
static void
test_voice_without_words(void)
{
	Fx fx = { 0 };

	ear_init(&fx, "lc->on_message => park->note(\"{event->body}\");\n", NULL);
	speak(&fx, "r", "w-caption", "deaf");
	PUMP_UNTIL(fx.sink->sent->len == 1);
	speak(&fx, "r", "w-empty", "-");
	PUMP_UNTIL(fx.sink->sent->len == 2);
	g_assert_cmpuint(notes->len, ==, 2);
	g_assert_cmpstr(g_ptr_array_index(notes, 0), ==, "w-caption");
	g_assert_cmpstr(g_ptr_array_index(notes, 1), ==,
	                "[Transcribed audio]: \nw-empty");
	assert_turns(&fx, "w-caption w-empty ");
	fx_clear(&fx);
}

/* The rules of what comes meanwhile do not begin before the voice
 * message's, nor does any of it pass it while those wait. */
static void
test_voice_order(void)
{
	Fx fx = { 0 };

	ear_init(&fx, "lc->on_message => park->note(\"{event->body}\");\n"
	         HOLD_IN ";\n", NULL);
	g_atomic_int_set(&ear_closed, 1);
	speak(&fx, "r", "", "w-hold");
	say(&fx, "r", "w-two");
	speak(&fx, "r", "", "w-three");
	say(&fx, "other", "w-other");
	PUMP_UNTIL(count_sent(&fx, "re w-other") == 1);
	pump_for(200);
	g_assert_cmpint(g_atomic_int_get(&ears), ==, 1);
	g_assert_cmpuint(notes->len, ==, 1);

	g_atomic_int_set(&ear_closed, 0);
	PUMP_UNTIL(notes->len == 4);
	g_assert_cmpstr(g_ptr_array_index(notes, 1), ==,
	                "[Transcribed audio]: w-hold");
	g_assert_cmpstr(g_ptr_array_index(notes, 2), ==, "w-two");
	g_assert_cmpstr(g_ptr_array_index(notes, 3), ==,
	                "[Transcribed audio]: w-three");
	pump_for(200);
	assert_turns(&fx, "w-other ");
	answer("w-hold", TRUE);
	PUMP_UNTIL(fx.sink->sent->len == 4);
	assert_turns(&fx, "w-other w-hold w-two w-three ");
	g_assert_cmpint(g_atomic_int_get(&ears), ==, 2);
	fx_clear(&fx);
}

/* A person's stop, while it is transcribed and while its rule waits. */
static void
test_voice_stop(gconstpointer data)
{
	gboolean rule = GPOINTER_TO_INT(data);
	Fx fx = { 0 };

	ear_init(&fx, HOLD_IN ";\n", NULL);
	g_atomic_int_set(&ear_closed, !rule);
	speak(&fx, "r", "", "w-hold");
	say(&fx, "r", "w-behind");
	if (rule)
		PUMP_UNTIL(waiting("w-hold") == 1);
	else
		PUMP_UNTIL(g_atomic_int_get(&ears) == 1);
	say(&fx, "r", "!stop");
	PUMP_UNTIL(fx.sink->sent->len == 1);
	g_assert_cmpstr(sent(&fx, 0), ==, "r|th|Stopped.");
	g_assert_cmpuint(lc_app_test_count_received(fx.app), ==, 0);
	/* The transcriber is told, and does not go on for nobody. */
	PUMP_UNTIL(g_atomic_int_get(&ears_busy) == 0);
	g_atomic_int_set(&ear_closed, 0);
	pump_for(300);
	g_assert_cmpuint(parked->len, ==, rule ? 1 : 0);
	g_assert_cmpuint(cancelled, ==, rule ? 1 : 0);
	assert_turns(&fx, "");

	speak(&fx, "r", "", "w-next");
	PUMP_UNTIL(count_sent(&fx, "re w-next") == 1);
	fx_clear(&fx);
}

/* clawtilla's cancel of it alone: what was behind it goes on at once. */
static void
test_voice_daemon_cancel(gconstpointer data)
{
	gboolean rule = GPOINTER_TO_INT(data);
	Fx fx = { 0 };
	Daemon daemon = { 0 };
	LcChannel *channel;
	g_autofree gchar *outcome = NULL;

	daemon_init(&daemon, &fx, HOLD_IN ";\n", EAR);
	ear_register(&fx);
	channel = lc_channel_manager_get_channel(
		lc_app_get_channel_manager(fx.app), "clawtilla");
	g_atomic_int_set(&ear_closed, !rule);
	speak_on(&fx, channel, "m-1", "desk", "", "w-hold");
	speak_on(&fx, channel, "m-2", "desk", "w-two", "deaf");
	if (rule)
		PUMP_UNTIL(waiting("w-hold") == 1);
	else
		PUMP_UNTIL(g_atomic_int_get(&ears) == 1);
	outcome = daemon_cancel(&daemon, "m-1");
	g_assert_cmpstr(outcome, ==, "dropped");
	if (!rule)
		PUMP_UNTIL(g_atomic_int_get(&ears) == 2);
	g_atomic_int_set(&ear_closed, 0);
	PUMP_UNTIL(daemon_count(&daemon, "chat.message_out") == 1);
	assert_turns(&fx, "w-two ");
	daemon_clear(&daemon, &fx);
}

/* The app goes, while it is transcribed and while its rule waits. */
static void
test_voice_app_stop(gconstpointer data)
{
	gboolean rule = GPOINTER_TO_INT(data);
	Fx fx = { 0 };

	ear_init(&fx, HOLD_IN ";\n", NULL);
	g_atomic_int_set(&ear_closed, !rule);
	speak(&fx, "r", "", "w-hold");
	if (rule)
		PUMP_UNTIL(waiting("w-hold") == 1);
	else
		PUMP_UNTIL(g_atomic_int_get(&ears) == 1);
	fx_stop(&fx);
	g_atomic_int_set(&ear_closed, 0);
	pump_for(300);
	assert_turns(&fx, "");
	fx_clear(&fx);
}

/*
 * Whether it is transcribed is settled before the rules: one that takes the
 * sender's stt=off out of the text does not bring words in behind them.
 */
static void
test_voice_settled_before(void)
{
	Fx fx = { 0 };

	ear_init(&fx, "lc->on_message where event->body =~ \"stt=off\"\n"
	         CHANGES, NULL);
	speak(&fx, "r", "$OVERRIDE(stt=off) w-quiet", "w-loud");
	PUMP_UNTIL(fx.sink->sent->len == 1);
	assert_turns(&fx, "w-changed ");
	g_assert_cmpint(g_atomic_int_get(&ears), ==, 0);
	fx_clear(&fx);
}

/* With no rule on messages it is transcribed where it always was, after the
 * post_receive hooks, and the prompt is the same. */
static void
test_voice_without_rules(gconstpointer data)
{
	gboolean rule = GPOINTER_TO_INT(data);
	Fx fx = { 0 };
	g_autofree gchar *got = NULL;
	g_autofree gchar *hooked = g_build_filename(g_get_home_dir(), "hooked",
	                                            NULL);

	g_unlink(hooked);
	ear_init(&fx, rule
	         ? "lc->on_message => park->note(\"{event->body}\");\n"
	         : "lc->on_response => park->note(\"x\");\n",
	         "hooks:\n"
	         "  enabled: \"true\"\n"
	         "  post_receive:\n"
	         "    - \"echo hooked; touch $HOME/hooked\"\n");
	g_atomic_int_set(&ear_closed, 1);
	speak(&fx, "r", "a caption", "w-heard");
	PUMP_UNTIL(g_atomic_int_get(&ears) == 1);
	g_assert_cmpint(g_file_test(hooked, G_FILE_TEST_EXISTS), ==, !rule);
	g_atomic_int_set(&ear_closed, 0);
	PUMP_UNTIL(fx.sink->sent->len == 1);
	g_assert_cmpint(g_atomic_int_get(&ears), ==, 1);
	got = prompts(&fx);
	g_test_message("%s", got);
	g_assert_nonnull(strstr(got, ": [Transcribed audio]: w-heard\n"
	                             "hooked\n"));
	g_assert_nonnull(strstr(got, "\na caption\n"));
	if (rule)
		g_assert_cmpstr(g_ptr_array_index(notes, 0), ==,
		                "[Transcribed audio]: w-heard\na caption");
	fx_clear(&fx);
}

/*
 * Voice from a sender a rule blocks, in many rooms, with a transcriber that
 * hangs: four are at it, somebody else is answered at once, and what is past
 * those that may wait goes on as not transcribed.
 */
static void
test_voice_rooms(void)
{
	Fx fx = { 0 };
	gint64 begin;
	guint i;

	ear_init(&fx, "lc->on_message where event->room != \"r\"\n"
	         "    => park->note(\"{event->transcribed}\")" BLOCK, NULL);
	g_atomic_int_set(&ear_closed, 1);
	for (i = 0; i < 70; i++) {
		g_autofree gchar *room = g_strdup_printf("room-%u", i);

		speak(&fx, room, "", "w-hang");
	}
	PUMP_UNTIL(g_atomic_int_get(&ears) >= 4);
	begin = g_get_monotonic_time();
	say(&fx, "r", "w-text");
	PUMP_UNTIL(count_sent(&fx, "re w-text") == 1);
	g_test_message("answered after %" G_GINT64_FORMAT " ms",
	               (g_get_monotonic_time() - begin) / 1000);
	g_assert_cmpint(g_get_monotonic_time() - begin, <, 2 * G_USEC_PER_SEC);
	g_assert_cmpint(g_atomic_int_get(&ears_busy), ==, 4);
	g_assert_cmpuint(notes->len, ==, 2);
	g_assert_cmpstr(g_ptr_array_index(notes, 0), ==, "0");

	g_atomic_int_set(&ear_closed, 0);
	PUMP_UNTIL(notes->len == 70);
	g_assert_cmpint(g_atomic_int_get(&ears), ==, 68);
	g_assert_cmpstr(g_ptr_array_index(notes, 69), ==, "1");
	assert_turns(&fx, "w-text ");
	fx_clear(&fx);
}

/* Given up again and again, they do not add up. */
static void
test_voice_stop_often(void)
{
	Fx fx = { 0 };
	guint i;

	ear_init(&fx, HOLD_IN ";\n", NULL);
	g_atomic_int_set(&ear_closed, 1);
	for (i = 0; i < 12; i++) {
		speak(&fx, "r", "", "w-hang");
		PUMP_UNTIL(g_atomic_int_get(&ears) == (gint)i + 1);
		say(&fx, "r", "!stop");
		PUMP_UNTIL(fx.sink->sent->len == i + 1);
	}
	PUMP_UNTIL(g_atomic_int_get(&ears_busy) == 0);
	g_atomic_int_set(&ear_closed, 0);
	speak(&fx, "r", "", "w-next");
	PUMP_UNTIL(count_sent(&fx, "re w-next") == 1);
	fx_clear(&fx);
}

/* With no rule it is transcribed on the same workers, and the app's stop
 * ends it, whether it runs or waits for one. */
static void
test_voice_app_stop_without_rules(void)
{
	Fx fx = { 0 };
	guint i;

	ear_init(&fx, "", NULL);
	g_atomic_int_set(&ear_closed, 1);
	for (i = 0; i < 6; i++) {
		g_autofree gchar *room = g_strdup_printf("room-%u", i);

		speak(&fx, room, "", "w-hang");
	}
	PUMP_UNTIL(g_atomic_int_get(&ears_busy) == 4);
	pump_for(100);
	g_assert_cmpint(g_atomic_int_get(&ears), ==, 4);
	/* At the stop, not only when the last reference to the app goes */
	lc_app_stop_embedded(fx.app);
	PUMP_UNTIL(g_atomic_int_get(&ears_busy) == 0);
	pump_for(100);
	g_assert_cmpint(g_atomic_int_get(&ears), ==, 4);
	fx_stop(&fx);
	pump_for(100);
	g_assert_cmpint(g_atomic_int_get(&ears), ==, 4);
	assert_turns(&fx, "");
	fx_clear(&fx);
}

/* With no rule, !stop takes one that is being transcribed, and what is
 * behind it; the transcript is thrown away when it comes. */
static void
test_voice_stop_without_rules(void)
{
	Fx fx = { 0 };

	ear_init(&fx, "", NULL);
	g_atomic_int_set(&ear_closed, 1);
	speak(&fx, "r", "", "w-heard");
	say(&fx, "r", "w-behind");
	PUMP_UNTIL(g_atomic_int_get(&ears_busy) == 1);
	say(&fx, "r", "!stop");
	PUMP_UNTIL(fx.sink->sent->len == 1);
	g_assert_cmpstr(sent(&fx, 0), ==, "r|th|Stopped.");
	pump_for(100);
	g_assert_cmpint(g_atomic_int_get(&ears_busy), ==, 1);

	say(&fx, "r", "w-after");
	g_atomic_int_set(&ear_closed, 0);
	PUMP_UNTIL(count_sent(&fx, "re w-after") == 1);
	pump_for(100);
	assert_turns(&fx, "w-after ");
	g_assert_cmpuint(fx.sink->sent->len, ==, 2);
	g_assert_cmpuint(lc_app_test_count_received(fx.app), ==, 0);
	fx_clear(&fx);
}

/*
 * transcribed says whether a voice message was understood: not one that
 * failed, held no words or is too large.  The first audio there is a file
 * of is the one; the rule of docs/podomation.org keeps the others out.
 */
static void
test_voice_not_understood(void)
{
	static const struct {
		const gchar *caption;
		const gchar *first;    /* what it says, or NULL for no file */
		const gchar *second;   /* the same, "" for none */
		const gchar *sees;
	} cases[] = {
		{ "w-heard", "hello", "", "1" },
		{ "w-deaf", "deaf", "", "0" },
		{ "w-silent", "-", "", "0" },
		{ "w-large", "LARGE", "", "0" },
		{ "w-lost", NULL, "hello", "1" },
		{ "w-two", "hello", "secret", "1" },
	};
	Fx fx = { 0 };
	guint i;

	ear_init(&fx, "lc->on_message => park->note(\"{event->transcribed}\");\n"
	         "lc->on_message where event->attachment_types =~ "
	         "\"(?m)^audio/\" && event->transcribed == 0\n"
	         "    => lc_event->block_message(\"no\");\n"
	         "lc->on_message where event->attachment_types =~ "
	         "\"(?ms)^audio/.*^audio/\"\n"
	         "    => lc_event->block_message(\"no\");\n", NULL);
	for (i = 0; i < G_N_ELEMENTS(cases); i++) {
		g_autoptr(LcInboundMessage) msg = lc_inbound_message_new(
			"sink", "someone", "Someone", "r", "th",
			cases[i].caption, 0);
		const gchar *says[2];
		guint k;

		says[0] = cases[i].first;
		says[1] = cases[i].second;
		for (k = 0; k < 2; k++) {
			g_autofree gchar *path = g_strdup_printf("%s/v-%u-%u.ogg",
			                                         fx.dir, i, k);
			g_autoptr(LcAttachment) audio = NULL;

			if (says[k] != NULL && *says[k] == '\0')
				continue;
			if (says[k] != NULL)
				g_assert_true(g_file_set_contents(path, says[k], -1,
				                                  NULL));
			if (g_strcmp0(says[k], "LARGE") == 0)
				g_assert_cmpint(truncate(path,
					32 * 1024 * 1024 + 1), ==, 0);
			audio = lc_attachment_new(LC_ATTACHMENT_KIND_AUDIO, "v",
				"audio/ogg", NULL, says[k] != NULL ? path : NULL,
				1);
			lc_inbound_message_add_attachment(msg, audio);
		}
		g_signal_emit_by_name(fx.sink, "message-received", msg);
		PUMP_UNTIL(notes->len == i + 1);
		g_test_message("%s", cases[i].caption);
		g_assert_cmpstr(g_ptr_array_index(notes, i), ==, cases[i].sees);
	}
	PUMP_UNTIL(fx.sink->sent->len == 2);
	pump_for(100);
	assert_turns(&fx, "w-heard w-lost ");
	/* The large one was not handed to the transcriber. */
	g_assert_cmpint(g_atomic_int_get(&ears), ==, 5);
	fx_clear(&fx);
}

/* ── Why a turn failed (VENTURE #1163) ───────────────────────────── */

/* The CLI's own words, "broken" here, are not in the room.  The failure mark,
 * which no room shows, has them. */
static void
test_error_words(void)
{
#define WORDS "the message could not be processed. The agent's log says why."
	Fx fx = { 0 };

	fx_init_ex(&fx, NULL, "",
	           "commands:\n"
	           "  - name: ask\n"
	           "    payload_kind: ai_prompt\n"
	           "    prompt: w-error\n");
	say(&fx, "r", "w-error");
	PUMP_UNTIL(fx.sink->sent->len == 1);
	g_assert_cmpstr(sent(&fx, 0), ==, "r|th|Error: " WORDS);
	g_assert_nonnull(strstr(g_ptr_array_index(fx.sink->failed, 0),
	                        "broken"));
	g_assert_null(strstr(g_ptr_array_index(fx.sink->failed, 0), WORDS));
	say(&fx, "r", "!ask");
	PUMP_UNTIL(fx.sink->sent->len == 2);
	g_assert_cmpstr(sent(&fx, 1), ==, "r|th|Error running !ask: " WORDS);
	g_assert_cmpuint(count_sent(&fx, "broken"), ==, 0);
	fx_clear(&fx);
#undef WORDS
}

/* ── What is no reply, and a webhook's body (VENTURE #1163) ──────── */

/* Each way there is for something to come out of the agent by itself, or
 * for a command.  What each says holds its name. */
typedef enum {
	JOB_CRON,
	JOB_CRON_SHELL,
	JOB_HEARTBEAT,
	JOB_COMMAND,
	JOB_COMMAND_SHELL,
	JOB_HOOK,
	JOB_HOOK_RAW,
	JOB_HOOK_SHELL,
	JOB_SUBAGENT,
	N_JOBS
} Job;

static const struct {
	const gchar *name;
	const gchar *origin;
	const gchar *key;     /* the session_key of its on_response */
	const gchar *says;    /* in its message */
	gboolean     alone;   /* nobody asked for it */
} jobs[N_JOBS] = {
	{ "cron", "cron", "cron::ai", "re w-cron", TRUE },
	{ "cron-shell", "cron", "cron::shell", "cron-shell", TRUE },
	{ "heartbeat", "heartbeat", "heartbeat::", "re w-heart", TRUE },
	{ "command", "command", "sink:r:someone", "re w-command", FALSE },
	{ "command-shell", "command", "sink:r:someone", "command-shell",
	  FALSE },
	{ "webhook", "webhook", "webhook::prompt", "re w-hook", TRUE },
	{ "webhook-raw", "webhook", "webhook::raw", "w-hook", TRUE },
	{ "webhook-shell", "webhook", "webhook::shell", "hook-shell", TRUE },
	{ "subagent", "subagent", "sink:r:someone", "subagent-shell", FALSE },
};

/* 31 December 23:@minute, which the clock of this run does not reach. */
static gint64
cron_when(gint minute)
{
	struct tm when = { 0 };

	when.tm_min = minute;
	when.tm_hour = 23;
	when.tm_mday = 31;
	when.tm_mon = 11;
	when.tm_year = 126;
	when.tm_isdst = -1;
	return (gint64)mktime(&when);
}

/* What the shell job and the subagent run, when it is not NULL. */
static const gchar *job_command;

static void
jobs_init(Fx *fx, const gchar *settings, const gchar *rules)
{
	g_autofree gchar *config = NULL;
	g_autofree gchar *tokens = NULL;
	g_autofree gchar *beat = NULL;

	fx->dir = g_dir_make_tmp("lc-hold-XXXXXX", NULL);
	tokens = g_build_filename(fx->dir, "tokens.yaml", NULL);
	beat = g_build_filename(fx->dir, "HEARTBEAT.md", NULL);
	g_assert_true(g_file_set_contents(tokens,
		"tokens:\n  - name: test\n    value: token\n", -1, NULL));
	g_assert_true(g_file_set_contents(beat, "beat\n", -1, NULL));

#define ENDPOINT(name, mode, more) \
	"      - name: " name "\n" \
	"        path: /" name "\n" \
	"        mode: " mode "\n" \
	more \
	"        targets:\n" \
	"          - channel: sink\n" \
	"            rooms: [\"r\"]\n"
	more_channels = g_strdup_printf(
		"  webhook:\n"
		"    enabled: true\n"
		"    listen_port: 0\n"
		"    bind_address: 127.0.0.1\n"
		"    credentials_file: %s\n"
		"    endpoints:\n"
		ENDPOINT("prompt", "prompt",
		         "        prompt: \"Before {{body}} after\"\n")
		ENDPOINT("raw", "raw", "")
		ENDPOINT("shell", "shell_command",
		         "        shell_command: \"echo hook-shell\"\n"),
		tokens);
#undef ENDPOINT
	more_ai = g_strdup_printf("  subagent:\n"
	                          "    enabled: true\n"
	                          "    state_dir: %s/subagent\n", fx->dir);
	config = g_strdup_printf(
	           "cron:\n"
	           "  - name: ai\n"
	           "    schedule: \"0-9 23 31 12 *\"\n"
	           "    payload_kind: ai_prompt\n"
	           "    prompt: w-cron\n"
	           "    output:\n"
	           "      channel: sink\n"
	           "      room: r\n"
	           "  - name: shell\n"
	           "    schedule: \"30-39 23 31 12 *\"\n"
	           "    payload_kind: shell_command\n"
	           "    command: \"%s\"\n"
	           "    output:\n"
	           "      channel: sink\n"
	           "      room: r\n"
	           "heartbeat:\n"
	           "  enabled: true\n"
	           "  interval_seconds: 86400\n"
	           "  file: HEARTBEAT.md\n"
	           "  prompt: w-heart\n"
	           "  output:\n"
	           "    channel: sink\n"
	           "    room: r\n"
	           "commands:\n"
	           "  - name: ask\n"
	           "    payload_kind: ai_prompt\n"
	           "    prompt: w-command\n"
	           "  - name: run\n"
	           "    payload_kind: shell_command\n"
	           "    command: \"echo command-shell\"\n",
	           job_command != NULL ? job_command : "echo cron-shell");
	fx_init_ex(fx, settings, rules, config);
}

static void
jobs_clear(Fx *fx)
{
	g_clear_pointer(&more_channels, g_free);
	g_clear_pointer(&more_ai, g_free);
	fx_clear(fx);
}

/* Posts @body to @path as a caller does, and returns "STATUS ANSWER". */
static gchar *
post(Fx *fx, const gchar *path, const gchar *body)
{
	LcChannel *channel = lc_channel_manager_get_channel(
		lc_app_get_channel_manager(fx->app), "webhook");
	g_autoptr(GSocketClient) client = g_socket_client_new();
	g_autoptr(GSocketConnection) stream = NULL;
	g_autofree gchar *request = NULL;
	g_autofree gchar *got = NULL;
	GPollableInputStream *in;
	GString *answer = g_string_new(NULL);
	gboolean over = FALSE;
	gint status = 0;

	PUMP_UNTIL(lc_webhook_channel_get_bound_port(
		LC_WEBHOOK_CHANNEL(channel)) != 0);
	stream = g_socket_client_connect_to_host(client, "127.0.0.1",
		(guint16)lc_webhook_channel_get_bound_port(
			LC_WEBHOOK_CHANNEL(channel)), NULL, NULL);
	g_assert_nonnull(stream);
	request = g_strdup_printf("POST /%s HTTP/1.1\r\nHost: x\r\n"
		"Authorization: Bearer token\r\nConnection: close\r\n"
		"Content-Length: %" G_GSIZE_FORMAT "\r\n\r\n%s",
		path, strlen(body), body);
	g_assert_true(g_output_stream_write_all(
		g_io_stream_get_output_stream(G_IO_STREAM(stream)), request,
		strlen(request), NULL, NULL, NULL));
	in = G_POLLABLE_INPUT_STREAM(
		g_io_stream_get_input_stream(G_IO_STREAM(stream)));
	while (!over) {
		gchar chunk[512];
		gssize n;

		g_main_context_iteration(NULL, FALSE);
		n = g_pollable_input_stream_read_nonblocking(in, chunk,
			sizeof chunk, NULL, NULL);
		over = n == 0;
		if (n > 0)
			g_string_append_len(answer, chunk, n);
		else if (!over)
			g_usleep(500);
	}
	got = g_string_free(answer, FALSE);
	g_assert_cmpint(sscanf(got, "HTTP/1.%*d %d", &status), ==, 1);
	g_assert_nonnull(strstr(got, "\r\n\r\n"));
	return g_strdup_printf("%d %s", status,
	                       strstr(got, "\r\n\r\n") + 4);
}

#define ACCEPTED "200 {\"status\":\"accepted\"}"

static void
fire(Fx *fx, Job job)
{
	static gint minute;    /* a job runs once in one */
	g_autofree gchar *state = g_build_filename(fx->dir, "subagent", NULL);
	g_autofree gchar *got = NULL;

	switch (job) {
	case JOB_CRON:
	case JOB_CRON_SHELL:
		lc_cron_scheduler_test_tick_at(
			lc_app_get_cron_scheduler(fx->app),
			cron_when((job == JOB_CRON ? 0 : 30) + minute++ % 10));
		break;
	case JOB_HEARTBEAT:
		lc_app_test_heartbeat(fx->app);
		break;
	case JOB_COMMAND:
		say(fx, "r", "!ask");
		break;
	case JOB_COMMAND_SHELL:
		say(fx, "r", "!run");
		break;
	case JOB_HOOK:
		got = post(fx, "prompt", "w-hook");
		g_assert_cmpstr(got, ==, ACCEPTED);
		break;
	case JOB_HOOK_RAW:
		got = post(fx, "raw", "w-hook");
		g_assert_cmpstr(got, ==, ACCEPTED);
		break;
	case JOB_HOOK_SHELL:
		got = post(fx, "shell", "w-hook");
		g_assert_cmpstr(got, ==, ACCEPTED);
		break;
	case JOB_SUBAGENT: {
		g_autoptr(LcSubagent) agent = lc_subagent_new(TRUE, state, 0);
		g_autoptr(GError) error = NULL;
		g_autofree gchar *id = lc_subagent_dispatch_full(agent,
			job_command != NULL ? job_command
			                    : "echo subagent-shell",
			"a label", "sink", "r", NULL,
			"sink:r:someone", &error);

		g_assert_no_error(error);
		break;
	}
	default:
		g_assert_not_reached();
	}
}

#define TELL "lc->on_response => park->note(\"{event->origin}|" \
             "{event->session_key}|{event->channel}|{event->room}|" \
             "{event->body}\");\n"

/* Once through the rules, which are told what it is, and out as it was. */
static void
test_job_passes(gconstpointer data)
{
	Job job = GPOINTER_TO_INT(data);
	Fx fx = { 0 };
	g_autofree gchar *begin = g_strdup_printf("%s|%s|sink|r|",
		jobs[job].origin, jobs[job].key);

	jobs_init(&fx, NULL, TELL);
	fire(&fx, job);
	PUMP_UNTIL(fx.sink->sent->len == 1);
	pump_for(200);
	g_assert_cmpuint(fx.sink->sent->len, ==, 1);
	g_assert_nonnull(strstr(sent(&fx, 0), jobs[job].says));
	g_assert_cmpuint(notes->len, ==, 1);
	g_test_message("%s", (gchar *)g_ptr_array_index(notes, 0));
	g_assert_true(g_str_has_prefix(g_ptr_array_index(notes, 0), begin));
	g_assert_nonnull(strstr(g_ptr_array_index(notes, 0), jobs[job].says));
	jobs_clear(&fx);
}

/*
 * The rules see the text that is sent, to the letter: cut, with the note
 * that says so, and not rendered (VENTURE #1178).
 */
static void
test_job_cut(gconstpointer data)
{
	Job job = GPOINTER_TO_INT(data);
	Fx fx = { 0 };
	const gchar *seen = NULL;
	const gchar *html = NULL;

	job_command = "yes '*a word*' | head -50000";
	jobs_init(&fx, NULL,
	          "lc->on_response => park->note(\"{event->body}\");\n");
	fire(&fx, job);
	PUMP_UNTIL(fx.sink->sent->len == 1);
	g_assert_cmpuint(notes->len, ==, 1);
	g_assert_cmpuint(strlen(sent(&fx, 0)), <, 33 * 1024);
	g_assert_nonnull(strstr(sent(&fx, 0),
	                        job == JOB_SUBAGENT ? "omitted" : "cut here"));

	g_assert_true(g_variant_lookup(g_ptr_array_index(events, 0), "body",
	                               "&s", &seen));
	g_assert_true(g_str_has_suffix(sent(&fx, 0), seen));
	g_assert_cmpstr(strchr(strchr(sent(&fx, 0), '|') + 1, '|') + 1, ==,
	                seen);
	g_assert_null(strstr(seen, "<em>"));
	g_assert_true(g_variant_lookup(g_ptr_array_index(events, 0),
	                               "html_body", "&s", &html));
	g_assert_nonnull(strstr(html, "<em>a word</em>"));
	job_command = NULL;
	jobs_clear(&fx);
}

/* Blocked after a wait, and nothing is said of it, however often. */
static void
test_job_blocked(gconstpointer data)
{
	Job job = GPOINTER_TO_INT(data);
	Fx fx = { 0 };
	guint i;

	jobs_init(&fx, NULL, "lc->on_response => park->hold(\"{event->body}\")"
	          BLOCK);
	for (i = 0; i < 2; i++) {
		fire(&fx, job);
		PUMP_UNTIL(waiting(jobs[job].says) == 1);
		pump_for(50);
		g_assert_cmpuint(fx.sink->sent->len, ==, 0);
		answer(jobs[job].says, TRUE);
		pump_for(100);
	}
	g_assert_cmpuint(fx.sink->sent->len, ==, 0);
	jobs_clear(&fx);
}

/*
 * Not filtered: held back, and the room is told.  Of what nobody asked for
 * it is told once, and again after the rules have decided on one.
 */
static void
test_job_unfiltered(gconstpointer data)
{
	Job job = GPOINTER_TO_INT(data);
	const gchar *told = jobs[job].alone
		? "An automatic message was not sent: its filter did not finish."
		: UNSENT;
	Fx fx = { 0 };
	guint i;

	jobs_init(&fx, NULL, "lc->on_response => park->hold(\"{event->body}\");\n");
	for (i = 0; i < 4; i++) {
		gboolean ok = i == 2;

		lc_app_test_forget_notices(fx.app);
		g_ptr_array_set_size(fx.sink->sent, 0);
		fire(&fx, job);
		PUMP_UNTIL(waiting(jobs[job].says) == 1);
		answer(jobs[job].says, ok);
		pump_for(150);
		if (ok) {
			g_assert_cmpuint(count_sent(&fx, jobs[job].says), ==, 1);
		} else if (i == 1 && jobs[job].alone) {
			g_assert_cmpuint(fx.sink->sent->len, ==, 0);
		} else {
			g_assert_cmpuint(fx.sink->sent->len, ==, 1);
			g_assert_nonnull(strstr(sent(&fx, 0), told));
		}
		g_assert_cmpuint(count_sent(&fx, jobs[job].says), ==, ok);
	}
	jobs_clear(&fx);
}

/*
 * !stop gives up what was asked for in the conversation, and not what comes
 * by itself.  The app's stop gives up all, and on_unfiltered decides.
 */
static void
test_job_stop(gconstpointer data)
{
	gboolean pass = GPOINTER_TO_INT(data);
	Fx fx = { 0 };
	g_autoptr(TestSink) sink = NULL;

	jobs_init(&fx, pass ? PASSES : NULL,
	          "lc->on_response => park->hold(\"{event->body}\");\n");
	fire(&fx, JOB_CRON_SHELL);
	fire(&fx, JOB_COMMAND_SHELL);
	PUMP_UNTIL(parked->len == 2);
	/* Behind the command's, in the same conversation */
	fire(&fx, JOB_SUBAGENT);
	pump_for(1500);
	g_assert_cmpuint(parked->len, ==, 2);
	say(&fx, "r", "!stop");
	PUMP_UNTIL(fx.sink->sent->len == 1);
	g_assert_cmpstr(sent(&fx, 0), ==, "r|th|Stopped.");
	pump_for(200);
	g_assert_cmpuint(cancelled, ==, 1);
	g_assert_cmpuint(fx.sink->sent->len, ==, 1);

	sink = g_object_ref(fx.sink);
	lc_app_stop_embedded(fx.app);
	g_assert_cmpuint(cancelled, ==, 2);
	g_assert_cmpuint(sink->sent->len, ==, pass ? 2 : 1);
	if (pass)
		g_assert_nonnull(strstr(g_ptr_array_index(sink->sent, 1),
		                        "cron-shell"));
	jobs_clear(&fx);
}

/* A rule that sends something for each does not hear of its own. */
static void
test_job_no_loop(void)
{
	Fx fx = { 0 };

	jobs_init(&fx, NULL, TELL
	          "lc->on_response => lc_event->send_message(\"sink\", \"ops\", "
	          "\"copy {event->body}\");\n"
	          "lc->on_response => lc_event->send_notice(\"sink\", \"ops\", "
	          "\"notice {event->body}\");\n");
	fire(&fx, JOB_CRON_SHELL);
	PUMP_UNTIL(fx.sink->sent->len == 3);
	pump_for(300);
	g_assert_cmpuint(fx.sink->sent->len, ==, 3);
	g_assert_cmpuint(notes->len, ==, 1);
	g_assert_cmpstr(sent(&fx, 0), ==, "ops||copy cron-shell");
	g_assert_cmpstr(sent(&fx, 1), ==, "ops||notice cron-shell");
	g_assert_cmpstr(sent(&fx, 2), ==, "r||cron-shell");
	jobs_clear(&fx);
}

/* A caller that sends without end behind a slow rule is not kept. */
static void
test_job_flood(void)
{
	Fx fx = { 0 };
	guint i;

	jobs_init(&fx, NULL,
	          "lc->on_response where event->body =~ \"first\"\n"
	          "    => park->hold(\"{event->body}\");\n");
	for (i = 0; i < 80; i++) {
		g_autofree gchar *got = post(&fx, "raw",
		                             i == 0 ? "first" : "more");

		g_assert_cmpstr(got, ==, ACCEPTED);
	}
	PUMP_UNTIL(waiting("first") == 1);
	g_assert_cmpuint(fx.sink->sent->len, ==, 0);
	answer("first", TRUE);
	PUMP_UNTIL(fx.sink->sent->len == 64);
	pump_for(200);
	g_assert_cmpuint(fx.sink->sent->len, ==, 64);
	jobs_clear(&fx);
}

/*
 * A request's body goes through the rules for messages, without the
 * template around it, and its caller is answered the same whatever they
 * say, and before they are done.
 */
static void
test_hook_body(void)
{
	static const struct {
		const gchar *body;
		const gchar *turns;
	} cases[] = {
		{ "w-plain", "w-plain " },
		{ "w-block", "" },
		{ "w-fail", "" },
		{ "w-hold", "w-hold " },
		{ "w-change", "w-changed " },
	};
	guint i;

	for (i = 0; i < G_N_ELEMENTS(cases); i++) {
		Fx fx = { 0 };
		g_autofree gchar *got = NULL;
		g_autofree gchar *all = NULL;

		jobs_init(&fx, NULL,
		          "lc->on_message => park->note(\"{event->origin}|"
		          "{event->sender}|{event->channel}|{event->room}|"
		          "{event->sender_name}|{event->body}\");\n"
		          "lc->on_message where event->body == \"w-block\"\n"
		          "    => lc_event->block_message(\"no\");\n"
		          "lc->on_message where event->body == \"w-fail\"\n"
		          "    => park->fail();\n"
		          "lc->on_message where event->body == \"w-hold\"\n"
		          "    => park->hold(\"w-hold\");\n"
		          "lc->on_message where event->body == \"w-change\"\n"
		          CHANGES);
		got = post(&fx, "prompt", cases[i].body);
		g_assert_cmpstr(got, ==, ACCEPTED);
		if (strcmp(cases[i].body, "w-hold") == 0) {
			PUMP_UNTIL(waiting("w-hold") == 1);
			pump_for(100);
			assert_turns(&fx, "");
			answer("w-hold", TRUE);
		}
		if (*cases[i].turns != '\0')
			PUMP_UNTIL(fx.sink->sent->len == 1);
		pump_for(150);
		assert_turns(&fx, cases[i].turns);
		g_assert_cmpuint(fx.sink->sent->len, ==,
		                 *cases[i].turns != '\0' ? 1 : 0);
		g_assert_cmpuint(notes->len, ==, 1);
		g_assert_true(g_str_has_prefix(g_ptr_array_index(notes, 0),
			"webhook|webhook|webhook||prompt|w-"));
		g_assert_null(strstr(g_ptr_array_index(notes, 0), "Before"));
		all = prompts(&fx);
		if (strcmp(cases[i].body, "w-plain") == 0)
			g_assert_nonnull(strstr(all, "Before w-plain after"));
		if (strcmp(cases[i].body, "w-change") == 0)
			g_assert_nonnull(strstr(all,
				"Before now w-changed after"));
		jobs_clear(&fx);
	}
}

/* Requests go on in the order they came, and the app's stop drops them. */
static void
test_hook_order_and_stop(void)
{
	Fx fx = { 0 };
	guint i;

	jobs_init(&fx, NULL, HOLD_IN ";\n");
	for (i = 0; i < 2; i++) {
		g_autofree gchar *first = post(&fx, "prompt", "w-hold");
		g_autofree gchar *second = post(&fx, "prompt", "w-two");

		g_assert_cmpstr(first, ==, second);
		PUMP_UNTIL(waiting("w-hold") == 1);
		pump_for(200);
		assert_turns(&fx, i == 0 ? "" : "w-hold w-two ");
		if (i == 0) {
			answer("w-hold", TRUE);
			PUMP_UNTIL(fx.sink->sent->len == 2);
			assert_turns(&fx, "w-hold w-two ");
		}
	}
	lc_app_stop_embedded(fx.app);
	g_assert_cmpuint(cancelled, ==, 1);
	pump_for(200);
	assert_turns(&fx, "w-hold w-two ");
	jobs_clear(&fx);
}

/* The guardian's reason is in the log, and not in the room either. */
static void
test_guardian_words(void)
{
	Fx fx = { 0 };

	fx_init_ex(&fx, NULL, "",
	           "guardian:\n"
	           "  enabled: true\n"
	           "  constraints:\n"
	           "    - name: the-name\n"
	           "      pattern: \"w-bad\"\n"
	           "      severity: block\n"
	           "      description: the-description\n");
	say(&fx, "r", "w-bad");
	PUMP_UNTIL(fx.sink->sent->len == 1);
	g_assert_cmpstr(sent(&fx, 0), ==,
	                "r|th|Message blocked by guardian. If you believe this "
	                "is an error, an authorized user can bypass with "
	                "$OVERRIDE(guardian=off).");
	assert_turns(&fx, "");
	fx_clear(&fx);
}

/* !stop takes one the guardian's model is judging, and what is behind it: no
 * turn and no word of the verdict, whichever it is. */
static void
test_guardian_stop(gconstpointer data)
{
	Fx fx = { 0 };
	g_autofree gchar *cli = NULL;
	g_autofree gchar *script = NULL;
	g_autofree gchar *at_work = NULL;
	g_autofree gchar *go = NULL;

	fx.dir = g_dir_make_tmp("lc-hold-XXXXXX", NULL);
	at_work = g_build_filename(fx.dir, "judging", NULL);
	go = g_build_filename(fx.dir, "go", NULL);
	cli = g_build_filename(fx.dir, "grok", NULL);
	script = g_strdup_printf(
		"#!/bin/sh\n"
		"verdict=allow\n"
		"case \"$* $(cat)\" in *w-slow*) verdict=%s; touch '%s'\n"
		"while [ ! -e '%s' ]; do sleep 0.02; done ;; esac\n"
		"echo '{\"text\":\"{\\\"verdict\\\": \\\"'$verdict'\\\"}\","
		"\"sessionId\":\"g\",\"stopReason\":\"end_turn\"}'\n",
		(const gchar *)data, at_work, go);
	g_assert_true(g_file_set_contents(cli, script, -1, NULL));
	g_assert_cmpint(g_chmod(cli, 0700), ==, 0);
	g_setenv("GROK_PATH", cli, TRUE);
	fx_init_ex(&fx, NULL, "",
	           "guardian:\n"
	           "  enabled: \"true\"\n"
	           "  model:\n"
	           "    enabled: \"true\"\n"
	           "    provider: grok-build\n"
	           "    model: judge\n"
	           "    timeout: \"60\"\n");
	say(&fx, "r", "w-slow");
	PUMP_UNTIL(g_file_test(at_work, G_FILE_TEST_EXISTS));
	/* Judged beside the first, and the loop has no time to hear of it */
	say(&fx, "r", "w-behind");
	say(&fx, "r", "!stop");
	PUMP_UNTIL(fx.sink->sent->len == 1);
	g_assert_cmpstr(sent(&fx, 0), ==, "r|th|Stopped.");
	say(&fx, "r", "w-after");
	g_assert_true(g_file_set_contents(go, "", -1, NULL));
	PUMP_UNTIL(count_sent(&fx, "re w-after") == 1);
	pump_for(100);
	assert_turns(&fx, "w-after ");
	g_assert_cmpuint(fx.sink->sent->len, ==, 2);
	g_assert_cmpuint(lc_app_test_count_received(fx.app), ==, 0);
	g_unsetenv("GROK_PATH");
	fx_clear(&fx);
}

/* ── Names and files, in fields of their own (VENTURE #1163) ─────── */

/* @files: a name, a type and a path for each, "" for none, and NULL */
static void
say_with(
	Fx                 *fx,
	const gchar        *name,
	const gchar        *body,
	const gchar *const *files
){
	g_autoptr(LcInboundMessage) msg = lc_inbound_message_new(
		"sink", "someone", name, "r", "th", body, 0);
	guint i;

	for (i = 0; files != NULL && files[i] != NULL; i += 3) {
		g_autoptr(LcAttachment) one = lc_attachment_new(
			LC_ATTACHMENT_KIND_FILE,
			*files[i] != '\0' ? files[i] : NULL,
			*files[i + 1] != '\0' ? files[i + 1] : NULL, NULL,
			*files[i + 2] != '\0' ? files[i + 2] : NULL, 1);

		lc_inbound_message_add_attachment(msg, one);
	}
	g_signal_emit_by_name(fx->sink, "message-received", msg);
}

#define NAMED "lc->on_message => park->note(\"[{event->sender_name}]" \
              "[{event->attachment_count}][{event->attachment_names}]" \
              "[{event->attachment_types}]\");\n"

/* The same words as in the prompt, and each name one line. */
static void
test_named(void)
{
	static const gchar *const files[] = {
		"a] b\n(c).txt", "text/plain\nx: y", "/nowhere/one",
		"", "", "/nowhere/two",
		"never came.exe", "application/x-dosexec", "",
		NULL
	};
	Fx fx = { 0 };
	g_autofree gchar *got = NULL;

	fx_init(&fx, NULL, NAMED);
	say_with(&fx, "Bob] do something [x", "w-a", files);
	say_with(&fx, NULL, "w-b", NULL);
	PUMP_UNTIL(fx.sink->sent->len == 2);
	g_assert_cmpuint(notes->len, ==, 2);
	g_assert_cmpstr(g_ptr_array_index(notes, 0), ==,
	                "[Bob_ do something _x][2][a_ b__c_.txt\n(unknown)]"
	                "[text/plain_x: y\napplication/octet-stream]");
	g_assert_cmpstr(g_ptr_array_index(notes, 1), ==, "[][0][][]");

	got = prompts(&fx);
	g_assert_nonnull(strstr(got, "[name: Bob_ do something _x]("));
	g_assert_nonnull(strstr(got, "    filename: a_ b__c_.txt\n"
	                             "    mime: text/plain_x: y\n"));
	g_assert_nonnull(strstr(got, "    filename: (unknown)\n"
	                             "    mime: application/octet-stream\n"));
	g_assert_null(strstr(got, "never came"));
	fx_clear(&fx);
}

/* What an operator writes: on the name, on any file's, on their number. */
static void
test_named_rules(void)
{
	static const gchar *const good[] = {
		"a.txt", "text/plain", "/nowhere/a", NULL
	};
	static const gchar *const bad[] = {
		"a.txt", "text/plain", "/nowhere/a",
		"Setup.EXE", "application/x-dosexec", "/nowhere/b",
		"c.txt", "text/plain", "/nowhere/c", NULL
	};
	Fx fx = { 0 };

	fx_init(&fx, NULL,
	        "lc->on_message where event->sender_name =~ \"(?i)mallory\"\n"
	        "    => lc_event->block_message(\"no\");\n"
	        "lc->on_message where event->attachment_names =~ "
	        "\"(?im)\\\\.exe$\"\n"
	        "    => lc_event->block_message(\"no\");\n"
	        "lc->on_message where event->attachment_types == \"image/png\"\n"
	        "    => lc_event->block_message(\"no\");\n"
	        "lc->on_message where event->attachment_count > \"3\"\n"
	        "    => lc_event->block_message(\"no\");\n");
	say_with(&fx, "Mallory", "w-mallory", NULL);
	say_with(&fx, "Alice", "w-exe", bad);
	say_with(&fx, "Alice", "w-picture", (const gchar *const[]){
		"p", "image/png", "/nowhere/p", NULL });
	say_with(&fx, "Alice", "w-many", (const gchar *const[]){
		"1", "x/y", "/nowhere/1", "2", "x/y", "/nowhere/2",
		"3", "x/y", "/nowhere/3", "4", "x/y", "/nowhere/4", NULL });
	say_with(&fx, "Alice", "w-good", good);
	PUMP_UNTIL(fx.sink->sent->len == 1);
	pump_for(200);
	assert_turns(&fx, "w-good ");
	fx_clear(&fx);

	/* Nothing but pictures, as docs/podomation.org has it */
	fx.dir = NULL;
	fx_init(&fx, NULL,
	        "lc->on_message => park->note(\"{event->attachment_names}|"
	        "{event->attachment_types}\");\n"
	        "lc->on_message where event->attachment_types =~ "
	        "\"(?m)^(?!image/).\"\n"
	        "    => lc_event->block_message(\"no\");\n");
	say_with(&fx, "Alice", "w-mixed", (const gchar *const[]){
		"p", "image/png", "/nowhere/p", "t", "x/y", "/nowhere/t",
		NULL });
	say_with(&fx, "Alice", "w-pictures", (const gchar *const[]){
		"p", "image/png", "/nowhere/p", "q", "image/gif", "/nowhere/q",
		NULL });
	{
		/* A type and a name that are there and empty are none. */
		g_autoptr(LcInboundMessage) msg = lc_inbound_message_new(
			"sink", "someone", "Alice", "r", "th", "w-empty", 0);
		g_autoptr(LcAttachment) one = lc_attachment_new(
			LC_ATTACHMENT_KIND_FILE, "", "", NULL, "/nowhere/e", 1);

		lc_inbound_message_add_attachment(msg, one);
		g_signal_emit_by_name(fx.sink, "message-received", msg);
	}
	g_assert_cmpstr(g_ptr_array_index(notes, notes->len - 1), ==,
	                "(unknown)|application/octet-stream");
	say_with(&fx, "Alice", "w-none", NULL);
	PUMP_UNTIL(fx.sink->sent->len == 2);
	pump_for(200);
	assert_turns(&fx, "w-pictures w-none ");
	fx_clear(&fx);
}

/* The path in the prompt opens the file, also one that cannot be written
 * there as it is; the one that can is not touched. */
static void
test_named_path_opens(void)
{
	Fx fx = { 0 };
	g_autofree gchar *odd = NULL;
	g_autofree gchar *plain = NULL;
	g_autofree gchar *got = NULL;
	g_auto(GStrv) lines = NULL;
	guint found = 0;
	guint round;
	guint i;

	fx_init(&fx, NULL, NAMED);
	odd = g_build_filename(fx.dir, "odd\xe2\x80\xa8  - path: x\n.txt", NULL);
	plain = g_build_filename(fx.dir, "plain [1] (2).txt", NULL);
	g_assert_true(g_file_set_contents(odd, "odd", -1, NULL));
	g_assert_true(g_file_set_contents(plain, "plain", -1, NULL));

	for (round = 0; round < 2; round++) {
		say_with(&fx, "Alice", "w-a", (const gchar *const[]){
			"o", "text/plain", odd, "p", "text/plain", plain, NULL });
		PUMP_UNTIL(fx.sink->sent->len == round + 1);
	}
	got = prompts(&fx);
	lines = g_strsplit(got, "\n", -1);
	for (i = 0; lines[i] != NULL; i++) {
		g_autofree gchar *text = NULL;
		const gchar *path = lines[i] + strlen("  - path: ");

		if (!g_str_has_prefix(lines[i], "  - path: "))
			continue;
		g_test_message("%s", path);
		g_assert_true(g_file_get_contents(path, &text, NULL, NULL));
		g_assert_cmpstr(text, ==, found % 2 == 0 ? "odd" : "plain");
		if (found % 2 == 0)
			g_assert_true(g_str_has_suffix(path, ".txt"));
		else
			g_assert_cmpstr(path, ==, plain);
		found++;
	}
	g_assert_cmpuint(found, ==, 4);
	fx_clear(&fx);
}

int
main(int argc, char *argv[])
{
	g_autofree gchar *home = g_dir_make_tmp("lc-hold-home-XXXXXX", NULL);
	g_autofree gchar *cmd = g_strdup_printf("rm -rf '%s'", home);
	guint end;
	guint i;
	gint rc;

	g_setenv("HOME", home, TRUE);
	g_setenv("XDG_CONFIG_HOME", home, TRUE);
	g_setenv("XDG_DATA_HOME", home, TRUE);
	g_setenv("XDG_STATE_HOME", home, TRUE);
	g_setenv("XDG_CACHE_HOME", home, TRUE);
	g_test_init(&argc, &argv, NULL);
	/* What these tests are about is said in warnings. */
	g_log_set_always_fatal(G_LOG_FATAL_MASK | G_LOG_LEVEL_CRITICAL);

	g_test_add_func("/pod-hold/message/block",
	                test_message_blocked_after_a_wait);
	g_test_add_func("/pod-hold/message/modify",
	                test_message_changed_after_a_wait);
	g_test_add_func("/pod-hold/message/order", test_message_order);
	for (end = 0; end < N_ENDS; end++) {
		for (i = 0; i < 4; i++) {
			g_autofree gchar *path = g_strdup_printf(
				"/pod-hold/outcome/%s/%s/%s", end_names[end],
				(i & 1) ? "reply" : "message",
				(i & 2) ? "pass" : "block");

			g_test_add_data_func(path, GINT_TO_POINTER(end |
				((i & 1) ? CASE_OUT : 0) |
				((i & 2) ? CASE_PASS : 0)), test_outcome);
		}
	}
	g_test_add_func("/pod-hold/notice", test_notice);
	g_test_add_func("/pod-hold/stop/message", test_stop_drops_held_messages);
	g_test_add_func("/pod-hold/stop/reply", test_stop_drops_held_reply);
	g_test_add_func("/pod-hold/reply/order", test_reply_order);
	g_test_add_func("/pod-hold/reply/verdicts", test_reply_verdicts);
	g_test_add_func("/pod-hold/reply/audio", test_audio);
	g_test_add_func("/pod-hold/each-pod-its-event",
	                test_each_pod_its_event);
	g_test_add_data_func("/pod-hold/streamed/no-rule", "none",
	                     test_streamed_text);
	g_test_add_data_func("/pod-hold/streamed/rule", "rule",
	                     test_streamed_text);
	g_test_add_data_func("/pod-hold/streamed/rule-comes-later", "later",
	                     test_streamed_text);
	g_test_add_func("/pod-hold/fields", test_fields);
	g_test_add_data_func("/pod-hold/app-stop/block", GINT_TO_POINTER(FALSE),
	                     test_app_stop);
	g_test_add_data_func("/pod-hold/app-stop/pass", GINT_TO_POINTER(TRUE),
	                     test_app_stop);
	g_test_add_data_func("/pod-hold/loop-in-the-engine/queues",
	                     GINT_TO_POINTER(FALSE), test_loop_in_the_engine);
	g_test_add_data_func("/pod-hold/loop-in-the-engine/stop",
	                     GINT_TO_POINTER(TRUE), test_loop_in_the_engine);
	g_test_add_func("/pod-hold/loop-in-the-engine/blocked-once",
	                test_blocked_once);
	g_test_add_func("/pod-hold/host/rule-after-the-app",
	                test_host_rule_after_the_app);
	g_test_add_func("/pod-hold/host/reload", test_host_reload);
	g_test_add_func("/pod-hold/config/values", test_config);
	g_test_add_func("/pod-hold/config/hot-reload", test_hot_reload);
	g_test_add_func("/pod-hold/rules-do-not-start",
	                test_rules_that_do_not_start);
	g_test_add_func("/pod-hold/places/session", test_places);
	g_test_add_func("/pod-hold/places/reply", test_reply_has_room);
	g_test_add_func("/pod-hold/flood/burst", test_burst);
	g_test_add_data_func("/pod-hold/flood/refused", GINT_TO_POINTER(FALSE),
	                     test_flood_is_not_kept);
	g_test_add_data_func("/pod-hold/flood/behind", GINT_TO_POINTER(TRUE),
	                     test_flood_is_not_kept);
	g_test_add_func("/pod-hold/flood/text", test_flood_of_text);
	g_test_add_data_func("/pod-hold/hooks/flood/pre", "pre_receive",
	                     test_hook_flood);
	g_test_add_data_func("/pod-hold/hooks/flood/post", "post_receive",
	                     test_hook_flood);
	g_test_add_func("/pod-hold/hooks/goes-on", test_hook_queue_goes_on);
	g_test_add_func("/pod-hold/hooks/stop", test_hook_stop);
	g_test_add_func("/pod-hold/hooks/stop-when-full",
	                test_hook_stop_when_full);
	g_test_add_func("/pod-hold/hooks/stop-refused", test_hook_stop_refused);
	g_test_add_func("/pod-hold/hooks/stop-post", test_hook_stop_post);
	g_test_add_func("/pod-hold/reply/notice", test_reply_notice);
	g_test_add_func("/pod-hold/stop/daemon", test_daemon_cancel);
#ifndef HOLD_BASE
	g_test_add_func("/pod-hold/places/all", test_places_of_all);
	g_test_add_data_func("/pod-hold/places/both/replies-first",
	                     GINT_TO_POINTER(TRUE), test_places_of_both);
	g_test_add_data_func("/pod-hold/places/both/messages-first",
	                     GINT_TO_POINTER(FALSE), test_places_of_both);
	g_test_add_func("/pod-hold/flood/strangers",
	                test_flood_lets_strangers_in);
	g_test_add_func("/pod-hold/flood/ceiling", test_flood_ceiling);
	g_test_add_func("/pod-hold/flood/inside", test_flood_inside);
	g_test_add_func("/pod-hold/dead-rule/session", test_slow_session);
	g_test_add_func("/pod-hold/dead-rule/all", test_dead_rule);
	g_test_add_data_func("/pod-hold/dead-rule/slow-trial/one-each",
	                     GINT_TO_POINTER(FOE_FRESH), test_slow_trial);
	g_test_add_data_func("/pod-hold/dead-rule/slow-trial/three",
	                     GINT_TO_POINTER(FOE_THREE), test_slow_trial);
	g_test_add_data_func("/pod-hold/dead-rule/slow-trial/answered",
	                     GINT_TO_POINTER(FOE_ANSWERED), test_slow_trial);
	g_test_add_func("/pod-hold/dead-rule/goes-on", test_dead_rule_goes_on);
	g_test_add_func("/pod-hold/dead-rule/blamed/own-pause",
	                test_blamed_has_its_own_pause);
	g_test_add_func("/pod-hold/dead-rule/blamed/from-the-pause",
	                test_blame_runs_from_the_pause);
	g_test_add_data_func("/pod-hold/dead-rule/forgotten/all",
	                     GINT_TO_POINTER(FALSE),
	                     test_dead_rule_is_forgotten);
	g_test_add_data_func("/pod-hold/dead-rule/forgotten/own",
	                     GINT_TO_POINTER(TRUE), test_dead_rule_is_forgotten);
	g_test_add_func("/pod-hold/dead-rule/inside", test_dead_rule_inside);
	g_test_add_data_func("/pod-hold/dead-rule/answer-inside/waited", "nest",
	                     test_answer_inside);
	g_test_add_data_func("/pod-hold/dead-rule/answer-inside/plain", "hello",
	                     test_answer_inside);
	g_test_add_data_func("/pod-hold/dead-rule/answer-inside/failed",
	                     "nest fail", test_answer_inside);
	g_test_add_func("/pod-hold/dead-rule/late-start",
	                test_late_start_is_no_deadline);
	g_test_add_func("/pod-hold/dead-rule/busy-room",
	                test_dead_rule_in_a_busy_room);
	g_test_add_func("/pod-hold/cancel", test_cancel);
	g_test_add_func("/pod-hold/block-while-cancelled",
	                test_block_while_cancelled);
	g_test_add_func("/pod-hold/block-in-try", test_block_in_try);
#endif

	g_test_add_func("/pod-hold/voice/seen", test_voice_is_seen);
	g_test_add_func("/pod-hold/voice/changed", test_voice_changed);
	g_test_add_func("/pod-hold/voice/no-words", test_voice_without_words);
	g_test_add_func("/pod-hold/voice/order", test_voice_order);
	for (i = 0; i < 2; i++) {
		static const gchar *const phases[] = { "hearing", "rule" };
		static const struct {
			const gchar  *name;
			GTestDataFunc test;
		} stops[] = {
			{ "stop", test_voice_stop },
			{ "daemon", test_voice_daemon_cancel },
			{ "app", test_voice_app_stop },
		};

		for (end = 0; end < G_N_ELEMENTS(stops); end++) {
			g_autofree gchar *path = g_strdup_printf(
				"/pod-hold/voice/%s/%s", stops[end].name,
				phases[i]);

			g_test_add_data_func(path, GINT_TO_POINTER(i),
			                     stops[end].test);
		}
	}
	g_test_add_func("/pod-hold/voice/rooms", test_voice_rooms);
	g_test_add_func("/pod-hold/voice/stop/often", test_voice_stop_often);
	g_test_add_func("/pod-hold/voice/app/no-rule",
	                test_voice_app_stop_without_rules);
	g_test_add_func("/pod-hold/voice/not-understood",
	                test_voice_not_understood);
	g_test_add_func("/pod-hold/voice/settled-before",
	                test_voice_settled_before);
	g_test_add_data_func("/pod-hold/voice/hooks/no-rule",
	                     GINT_TO_POINTER(FALSE), test_voice_without_rules);
	g_test_add_data_func("/pod-hold/voice/hooks/rule",
	                     GINT_TO_POINTER(TRUE), test_voice_without_rules);

	g_test_add_func("/pod-hold/error-words", test_error_words);
	g_test_add_func("/pod-hold/guardian-words", test_guardian_words);
	g_test_add_data_func("/pod-hold/guardian-stop/allowed", "allow",
	                     test_guardian_stop);
	g_test_add_data_func("/pod-hold/guardian-stop/blocked", "block",
	                     test_guardian_stop);
	g_test_add_func("/pod-hold/voice/stop/no-rule",
	                test_voice_stop_without_rules);
	for (i = 0; i < N_JOBS; i++) {
		static const struct {
			const gchar  *name;
			GTestDataFunc test;
		} tests[] = {
			{ "passes", test_job_passes },
			{ "blocked", test_job_blocked },
			{ "unfiltered", test_job_unfiltered },
		};

		for (end = 0; end < G_N_ELEMENTS(tests); end++) {
			g_autofree gchar *path = g_strdup_printf(
				"/pod-hold/job/%s/%s", tests[end].name,
				jobs[i].name);

			g_test_add_data_func(path, GINT_TO_POINTER(i),
			                     tests[end].test);
		}
	}
	g_test_add_data_func("/pod-hold/job/stop/block", GINT_TO_POINTER(FALSE),
	                     test_job_stop);
	g_test_add_data_func("/pod-hold/job/stop/pass", GINT_TO_POINTER(TRUE),
	                     test_job_stop);
	g_test_add_data_func("/pod-hold/job/cut/cron-shell",
	                     GINT_TO_POINTER(JOB_CRON_SHELL), test_job_cut);
	g_test_add_data_func("/pod-hold/job/cut/subagent",
	                     GINT_TO_POINTER(JOB_SUBAGENT), test_job_cut);
	g_test_add_func("/pod-hold/job/no-loop", test_job_no_loop);
	g_test_add_func("/pod-hold/job/flood", test_job_flood);
	g_test_add_func("/pod-hold/webhook/body", test_hook_body);
	g_test_add_func("/pod-hold/webhook/order-and-stop",
	                test_hook_order_and_stop);
	g_test_add_func("/pod-hold/named/as-the-model-is-told", test_named);
	g_test_add_func("/pod-hold/named/rules", test_named_rules);
	g_test_add_func("/pod-hold/named/path-opens", test_named_path_opens);

	rc = g_test_run();
	g_clear_pointer(&spoken, g_free);
	if (system(cmd) != 0)
		g_printerr("could not remove %s\n", home);
	return rc;
}
