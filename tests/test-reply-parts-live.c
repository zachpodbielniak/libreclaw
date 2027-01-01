/*
 * test-reply-parts-live.c - reply_parts: end, live and last
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * A real embedded LcApp, a channel that records what it is handed, and
 * a claude that is a shell script.  No test here reaches a real CLI:
 * run the binary through tests/cli-guard.sh.  Both Matrix backends send
 * through app_send_reply(); this sink is that function's record.
 */

#include <libreclaw.h>

#include <glib/gstdio.h>
#include <string.h>

#define PUMP_UNTIL(done) \
	do { \
		gint64 deadline = g_get_monotonic_time() + 20 * G_USEC_PER_SEC; \
		while (!(done) && g_get_monotonic_time() < deadline) { \
			g_main_context_iteration(NULL, FALSE); \
			g_usleep(1000); \
		} \
		g_assert_true(done); \
	} while (0)

#define ASSIST_TOOL(text, id) \
	"printf '%s\\n' '" \
	"{\"type\":\"assistant\",\"message\":{\"content\":[" \
	"{\"type\":\"text\",\"text\":\"" text "\"}," \
	"{\"type\":\"tool_use\",\"id\":\"" id "\",\"name\":\"Read\",\"input\":{}}" \
	"]}}'\n"

#define ASSIST(text) \
	"printf '%s\\n' '" \
	"{\"type\":\"assistant\",\"message\":{\"content\":[" \
	"{\"type\":\"text\",\"text\":\"" text "\"}]}}'\n"

#define REFUSE \
	"printf '%s\\n' '" \
	"{\"type\":\"user\",\"message\":{\"content\":[" \
	"{\"type\":\"text\",\"text\":\"Stop hook feedback:\\nno\"}]}}'\n"

#define RESULT(text) \
	"printf '%s\\n' '" \
	"{\"type\":\"result\",\"subtype\":\"success\",\"is_error\":false," \
	"\"result\":\"" text "\",\"session_id\":\"sid\"," \
	"\"usage\":{\"input_tokens\":1,\"output_tokens\":1}}'\n"

typedef struct {
	gchar *body;
	guint  index;
	guint  count;
} Sent;

static void
sent_free(gpointer data)
{
	g_free(((Sent *)data)->body);
	g_free(data);
}

#define TEST_TYPE_SINK_CHANNEL (test_sink_channel_get_type())
G_DECLARE_FINAL_TYPE(TestSinkChannel, test_sink_channel, TEST,
                     SINK_CHANNEL, GObject)

struct _TestSinkChannel {
	GObject    parent_instance;
	GPtrArray *sent;
	gboolean   typing;
	gboolean   hold;      /* the first send waits in @held */
	GTask     *held;
	GPtrArray *reacted;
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

static gboolean
sink_is_connected(LcChannel *channel)
{
	(void)channel;
	return TRUE;
}

static gboolean
sink_task_finish(LcChannel *channel, GAsyncResult *result, GError **error)
{
	(void)channel;
	return g_task_propagate_boolean(G_TASK(result), error);
}

static void
sink_send_message_async(LcChannel *channel, LcOutboundMessage *msg,
                        GCancellable *cancellable,
                        GAsyncReadyCallback callback, gpointer user_data)
{
	TestSinkChannel *self = TEST_SINK_CHANNEL(channel);
	g_autoptr(GTask) task = g_task_new(self, cancellable, callback,
	                                   user_data);
	Sent *sent;

	sent = g_new0(Sent, 1);
	sent->body = g_strdup(lc_outbound_message_get_body(msg));
	sent->index = lc_outbound_message_get_segment_index(msg);
	sent->count = lc_outbound_message_get_segment_count(msg);
	g_ptr_array_add(self->sent, sent);

	/* Only the first send waits.  A later one must complete, or the
	 * lane stays in flight and the rest of the reply never leaves. */
	if (self->hold && self->held == NULL && self->sent->len == 1) {
		self->held = g_object_ref(task);
		return;
	}

	g_task_return_boolean(task, TRUE);
}

static void
sink_set_typing(LcChannel *channel, const gchar *room_id, gboolean typing)
{
	(void)room_id;
	TEST_SINK_CHANNEL(channel)->typing = typing;
}

static LcChannelCapability
sink_caps(LcChannel *channel)
{
	(void)channel;
	return LC_CHANNEL_CAPABILITY_REACTIONS;
}

static void
sink_send_reaction(LcChannel *channel, const gchar *room_id,
                   const gchar *message_id, const gchar *key, gboolean add)
{
	(void)room_id;
	(void)message_id;
	(void)add;
	g_ptr_array_add(TEST_SINK_CHANNEL(channel)->reacted, g_strdup(key));
}

static void
sink_connect_async(LcChannel *channel, GCancellable *cancellable,
                   GAsyncReadyCallback callback, gpointer user_data)
{
	g_autoptr(GTask) task = g_task_new(channel, cancellable, callback,
	                                   user_data);

	g_task_return_boolean(task, TRUE);
}

static void
test_sink_channel_iface_init(LcChannelInterface *iface)
{
	iface->get_id              = sink_get_id;
	iface->get_display_name    = sink_get_id;
	iface->is_connected        = sink_is_connected;
	iface->connect_async       = sink_connect_async;
	iface->connect_finish      = sink_task_finish;
	iface->send_message_async  = sink_send_message_async;
	iface->send_message_finish = sink_task_finish;
	iface->set_typing          = sink_set_typing;
	iface->get_capabilities    = sink_caps;
	iface->send_reaction       = sink_send_reaction;
}

static void
test_sink_channel_finalize(GObject *object)
{
	TestSinkChannel *self = TEST_SINK_CHANNEL(object);

	g_ptr_array_unref(self->sent);
	g_ptr_array_unref(self->reacted);
	g_clear_object(&self->held);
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
	self->sent = g_ptr_array_new_with_free_func(sent_free);
	self->reacted = g_ptr_array_new_with_free_func(g_free);
}

typedef struct {
	gchar           *dir;
	gchar           *config_path;
	LcApp           *app;
	TestSinkChannel *sink;
} Fx;

static void
write_script(const gchar *dir, const gchar *body)
{
	g_autofree gchar *path = g_build_filename(dir, "claude", NULL);
	g_autofree gchar *script = g_strdup_printf(
		"#!/bin/sh\n"
		"prompt=$(cat)\n"
		"printf '%%s\\n' \"$prompt\" >> '%s/prompts'\n"
		"%s\n",
		dir, body);

	g_assert_true(g_file_set_contents(path, script, -1, NULL));
	g_assert_cmpint(g_chmod(path, 0700), ==, 0);
	g_setenv("CLAUDE_CODE_PATH", path, TRUE);
}

static void
fx_init(Fx *fx, const gchar *channel, const gchar *extra, const gchar *body)
{
	g_autofree gchar *config = NULL;

	fx->dir = g_dir_make_tmp("lc-parts-XXXXXX", NULL);
	fx->config_path = g_build_filename(fx->dir, "config.yaml", NULL);
	config = g_strdup_printf(
		"agent:\n"
		"  name: parts\n"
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
		"%s",
		fx->dir, extra != NULL ? extra : "", fx->dir, channel);
	g_assert_true(g_file_set_contents(fx->config_path, config, -1, NULL));
	write_script(fx->dir, body);

	fx->sink = g_object_new(TEST_TYPE_SINK_CHANNEL, NULL);
	fx->app = lc_app_new_embedded(fx->config_path, NULL, NULL);
	g_assert_true(lc_app_start_embedded(fx->app, NULL));
	g_assert_true(lc_channel_manager_register(
		lc_app_get_channel_manager(fx->app), LC_CHANNEL(fx->sink)));
}

static void
fx_clear(Fx *fx)
{
	g_autofree gchar *cmd = NULL;

	if (fx->app != NULL) {
		lc_channel_manager_unregister(
			lc_app_get_channel_manager(fx->app), "sink");
		lc_app_stop_embedded(fx->app);
		g_clear_object(&fx->app);
	}
	g_clear_object(&fx->sink);
	cmd = g_strdup_printf("rm -rf '%s'", fx->dir);
	g_assert_cmpint(system(cmd), ==, 0);
	g_free(fx->config_path);
	g_free(fx->dir);
}

static void
say(Fx *fx, const gchar *body)
{
	LcInboundMessage *msg = lc_inbound_message_new(
		"sink", "someone", "Someone", "room", NULL, body, 0);

	lc_inbound_message_set_message_id(msg, "m1");
	g_signal_emit_by_name(fx->sink, "message-received", msg);
	lc_inbound_message_free(msg);
}

static const gchar *
sent_body(Fx *fx, guint i)
{
	Sent *sent = g_ptr_array_index(fx->sink->sent, i);

	return sent->body;
}

static gboolean
flagged(Fx *fx, const gchar *name)
{
	g_autofree gchar *path = g_build_filename(fx->dir, name, NULL);

	return g_file_test(path, G_FILE_TEST_EXISTS);
}

static void
touch_go(Fx *fx)
{
	g_autofree gchar *path = g_build_filename(fx->dir, "go", NULL);

	g_assert_true(g_file_set_contents(path, "", -1, NULL));
}

/*
 * @before and @after are shell text, not formats: a %s inside them is
 * the script's own printf, and must not be eaten here.
 */
static gchar *
script_wait(const gchar *dir, const gchar *before, const gchar *after)
{
	return g_strdup_printf(
		"%s"
		"touch '%s/at'\n"
		"while [ ! -e '%s/go' ]; do sleep 0.05; done\n"
		"%s",
		before, dir, dir, after);
}

/* The script prints the first part and the tool, then waits. */
static gchar *
wait_after_tool(const gchar *dir)
{
	return script_wait(dir,
		ASSIST_TOOL("Let me look.", "t1"),
		ASSIST("Found it.") RESULT("Found it."));
}

/* end: nothing until the CLI exits, then both parts, numbered. */
static void
test_end_matches_today(void)
{
	Fx fx = { 0 };
	g_autofree gchar *body = NULL;

	body = wait_after_tool("/no");
	/* Rewritten with the real dir once it exists. */
	fx_init(&fx, "    reply_parts: end\n", NULL, "true\n");
	g_free(body);
	body = wait_after_tool(fx.dir);
	write_script(fx.dir, body);

	say(&fx, "hello");
	PUMP_UNTIL(flagged(&fx, "at"));
	g_assert_cmpuint(fx.sink->sent->len, ==, 0);
	touch_go(&fx);
	PUMP_UNTIL(fx.sink->sent->len >= 2);
	g_assert_cmpuint(fx.sink->sent->len, ==, 2);
	g_assert_cmpstr(sent_body(&fx, 0), ==, "Let me look.");
	g_assert_cmpstr(sent_body(&fx, 1), ==, "Found it.");
	g_assert_cmpuint(((Sent *)g_ptr_array_index(fx.sink->sent, 0))->index,
	                 ==, 1);
	g_assert_cmpuint(((Sent *)g_ptr_array_index(fx.sink->sent, 0))->count,
	                 ==, 2);
	g_assert_cmpuint(((Sent *)g_ptr_array_index(fx.sink->sent, 1))->index,
	                 ==, 2);
	g_assert_false(fx.sink->typing);
	fx_clear(&fx);
}

/* Decision 1, and the issue's first test: live, steps off. */
static void
test_first_part_while_the_tool_waits(void)
{
	Fx fx = { 0 };
	g_autofree gchar *body = NULL;
	Sent *early;

	fx_init(&fx, "    reply_parts: live\n", NULL, "true\n");
	body = wait_after_tool(fx.dir);
	write_script(fx.dir, body);

	say(&fx, "hello");
	/* The part can be handed over before the script's touch runs. */
	PUMP_UNTIL(fx.sink->sent->len >= 1 && flagged(&fx, "at"));
	g_assert_true(flagged(&fx, "at"));
	g_assert_false(flagged(&fx, "go"));
	g_assert_cmpuint(fx.sink->sent->len, ==, 1);
	g_assert_cmpstr(sent_body(&fx, 0), ==, "Let me look.");
	early = g_ptr_array_index(fx.sink->sent, 0);
	g_assert_cmpuint(early->index, ==, 0);
	g_assert_cmpuint(early->count, ==, 0);
	g_assert_true(fx.sink->typing);

	touch_go(&fx);
	PUMP_UNTIL(fx.sink->sent->len >= 2);
	g_assert_cmpuint(fx.sink->sent->len, ==, 2);
	g_assert_cmpstr(sent_body(&fx, 1), ==, "Found it.");
	g_assert_false(fx.sink->typing);
	fx_clear(&fx);
}

/* The same, with steps asked for.  The sink cannot show a step. */
static void
test_first_part_with_steps(void)
{
	Fx fx = { 0 };
	g_autofree gchar *body = NULL;

	fx_init(&fx,
	        "    reply_parts: live\n"
	        "    steps_enabled: true\n",
	        NULL, "true\n");
	body = wait_after_tool(fx.dir);
	write_script(fx.dir, body);

	say(&fx, "hello");
	PUMP_UNTIL(fx.sink->sent->len >= 1 && flagged(&fx, "at"));
	g_assert_true(flagged(&fx, "at"));
	g_assert_cmpstr(sent_body(&fx, 0), ==, "Let me look.");
	touch_go(&fx);
	PUMP_UNTIL(fx.sink->sent->len >= 2);
	g_assert_cmpuint(fx.sink->sent->len, ==, 2);
	g_assert_cmpstr(sent_body(&fx, 1), ==, "Found it.");
	fx_clear(&fx);
}

/* Each part once.  Same bodies as end, the first before the tool returns. */
static void
test_each_part_once(void)
{
	test_first_part_while_the_tool_waits();
}

/* One part is one message. */
static void
test_one_part_once(void)
{
	Fx fx = { 0 };

	fx_init(&fx, "    reply_parts: live\n", NULL,
	        ASSIST("Only this.") RESULT("Only this."));
	say(&fx, "hello");
	PUMP_UNTIL(fx.sink->sent->len >= 1);
	g_assert_cmpuint(fx.sink->sent->len, ==, 1);
	g_assert_cmpstr(sent_body(&fx, 0), ==, "Only this.");
	g_usleep(50 * 1000);
	g_main_context_iteration(NULL, FALSE);
	g_assert_cmpuint(fx.sink->sent->len, ==, 1);
	fx_clear(&fx);
}

/* last: nothing early, and only the last part. */
static void
test_last_sends_only_the_last(void)
{
	Fx fx = { 0 };
	g_autofree gchar *body = NULL;

	fx_init(&fx, "    reply_parts: last\n", NULL, "true\n");
	body = wait_after_tool(fx.dir);
	write_script(fx.dir, body);
	say(&fx, "hello");
	PUMP_UNTIL(flagged(&fx, "at"));
	g_assert_cmpuint(fx.sink->sent->len, ==, 0);
	touch_go(&fx);
	PUMP_UNTIL(fx.sink->sent->len >= 1);
	g_assert_cmpuint(fx.sink->sent->len, ==, 1);
	g_assert_cmpstr(sent_body(&fx, 0), ==, "Found it.");
	fx_clear(&fx);
}

/* Decision 2: keep joins the refused draft; only the new tail is sent. */
static void
test_keep_sends_only_the_new_tail(void)
{
	Fx fx = { 0 };
	g_autofree gchar *body = NULL;

	fx_init(&fx, "    reply_parts: live\n", NULL, "true\n");
	body = script_wait(fx.dir,
		ASSIST_TOOL("Yellow.", "t1"),
		REFUSE ASSIST("ok") RESULT("ok"));
	write_script(fx.dir, body);
	say(&fx, "hello");
	PUMP_UNTIL(fx.sink->sent->len >= 1);
	g_assert_cmpstr(sent_body(&fx, 0), ==, "Yellow.");
	touch_go(&fx);
	PUMP_UNTIL(fx.sink->sent->len >= 2);
	g_assert_cmpuint(fx.sink->sent->len, ==, 2);
	g_assert_cmpstr(sent_body(&fx, 0), ==, "Yellow.");
	g_assert_cmpstr(sent_body(&fx, 1), ==, "ok");
	fx_clear(&fx);
}

/* Decision 3: drop leaves the part that already went out. */
static void
test_drop_keeps_the_sent_part(void)
{
	Fx fx = { 0 };
	g_autofree gchar *body = NULL;

	fx_init(&fx, "    reply_parts: live\n",
	        "  claude:\n"
	        "    refused_drafts: drop\n",
	        "true\n");
	body = script_wait(fx.dir,
		ASSIST_TOOL("Yellow.", "t1"),
		REFUSE ASSIST("ok") RESULT("ok"));
	write_script(fx.dir, body);
	say(&fx, "hello");
	PUMP_UNTIL(fx.sink->sent->len >= 1);
	g_assert_cmpstr(sent_body(&fx, 0), ==, "Yellow.");
	touch_go(&fx);
	PUMP_UNTIL(fx.sink->sent->len >= 2);
	g_assert_cmpuint(fx.sink->sent->len, ==, 2);
	g_assert_cmpstr(sent_body(&fx, 0), ==, "Yellow.");
	g_assert_cmpstr(sent_body(&fx, 1), ==, "ok");
	fx_clear(&fx);
}

/* Decision 4: a second CLI run does not take the first run's part back. */
static void
test_rerun_keeps_the_failed_run(void)
{
	Fx fx = { 0 };
	g_autofree gchar *body = NULL;

	fx_init(&fx, "    reply_parts: live\n", NULL, "true\n");
	body = g_strdup_printf(
		"if printf '%%s' \"$prompt\" | grep -q "
		"'Please answer that question directly'; then\n"
		"%s"
		"exit 0\n"
		"fi\n"
		"%s"
		"touch '%s/at'\n"
		"while [ ! -e '%s/go' ]; do sleep 0.05; done\n"
		"%s",
		ASSIST("Recovered.") RESULT("Recovered."),
		ASSIST_TOOL("No response requested.", "t1"),
		fx.dir, fx.dir,
		RESULT("No response requested."));
	write_script(fx.dir, body);
	say(&fx, "hello");
	PUMP_UNTIL(fx.sink->sent->len >= 1);
	g_assert_cmpstr(sent_body(&fx, 0), ==, "No response requested.");
	g_test_expect_message("LibreClaw", G_LOG_LEVEL_WARNING,
	                      "*non-answer artifact*");
	touch_go(&fx);
	PUMP_UNTIL(fx.sink->sent->len >= 2);
	g_test_assert_expected_messages();
	g_assert_cmpuint(fx.sink->sent->len, ==, 2);
	g_assert_cmpstr(sent_body(&fx, 0), ==, "No response requested.");
	g_assert_cmpstr(sent_body(&fx, 1), ==, "Recovered.");
	fx_clear(&fx);
}

static gint filter_warns;

static void
count_filter_warn(const gchar *log_domain, GLogLevelFlags flags,
                  const gchar *message, gpointer user_data)
{
	(void)user_data;

	if (message != NULL && strstr(message, "reply filter is active") != NULL)
		filter_warns++;

	g_log_default_handler(log_domain, flags, message, NULL);
}

/* Decision 5: a reply filter forces end.  One warning, at start. */
static void
test_filter_falls_back_to_end(void)
{
	Fx fx = { 0 };
	g_autofree gchar *body = NULL;
	guint handler;
	GLogLevelFlags old;

	/*
	 * g_test_expect_message() treats the startup info as the message
	 * it was waiting for.  Count the warning ourselves, and let the
	 * others through.
	 */
	filter_warns = 0;
	handler = g_log_set_handler("LibreClaw",
		G_LOG_LEVEL_WARNING | G_LOG_FLAG_FATAL | G_LOG_FLAG_RECURSION,
		count_filter_warn, NULL);
	old = g_log_set_always_fatal(G_LOG_FATAL_MASK);
	fx_init(&fx, "    reply_parts: live\n",
	        "podomation:\n"
	        "  enabled: \"true\"\n"
	        "  dsl: |\n"
	        "    pod lc = lc_event->new();\n"
	        "    lc->on_response => lc_event->modify_message(\"FILTERED\");\n",
	        "true\n");
	g_assert_cmpint(filter_warns, ==, 1);
	body = wait_after_tool(fx.dir);
	write_script(fx.dir, body);
	say(&fx, "hello");
	PUMP_UNTIL(flagged(&fx, "at"));
	g_assert_cmpuint(fx.sink->sent->len, ==, 0);
	touch_go(&fx);
	PUMP_UNTIL(fx.sink->sent->len >= 2);
	/*
	 * end, not live: both parts, after the tool, and the on_response
	 * rule ran before either of them (it does not replace the body in
	 * this harness).  Nothing was sent while the tool was still waiting.
	 */
	g_assert_cmpuint(fx.sink->sent->len, ==, 2);
	g_assert_cmpstr(sent_body(&fx, 0), ==, "Let me look.");
	g_assert_cmpstr(sent_body(&fx, 1), ==, "Found it.");
	/* The turn itself does not warn again. */
	g_assert_cmpint(filter_warns, ==, 1);
	g_log_set_always_fatal(old);
	g_log_remove_handler("LibreClaw", handler);
	fx_clear(&fx);
}

/* Decision 6 is the last-part test: the last text is what is sent, and
 * a trailer would ride it.  Mentions need a Matrix channel; the failure
 * mark and audio are not what this sink's turns produce. */

/* Decision 7: an emoji is not a part of its own. */
static void
test_emoji_is_held(void)
{
	Fx fx = { 0 };
	g_autofree gchar *body = NULL;

	fx_init(&fx, "    reply_parts: live\n", NULL, "true\n");
	body = script_wait(fx.dir,
		ASSIST_TOOL("\360\237\221\215", "t1")
		ASSIST_TOOL("Next.", "t2"),
		ASSIST("Done.") RESULT("Done."));
	write_script(fx.dir, body);
	say(&fx, "hello");
	PUMP_UNTIL(fx.sink->sent->len >= 1);
	g_assert_cmpuint(fx.sink->sent->len, ==, 1);
	g_assert_cmpstr(sent_body(&fx, 0), ==, "👍\nNext.");
	g_assert_cmpuint(fx.sink->reacted->len, ==, 0);
	touch_go(&fx);
	PUMP_UNTIL(fx.sink->sent->len >= 2);
	g_assert_cmpstr(sent_body(&fx, 1), ==, "Done.");

	/* Nothing after the emoji: it is the reaction. */
	g_ptr_array_set_size(fx.sink->sent, 0);
	write_script(fx.dir, ASSIST("👍") RESULT("👍"));
	say(&fx, "again");
	PUMP_UNTIL(fx.sink->reacted->len >= 1);
	g_assert_cmpuint(fx.sink->sent->len, ==, 0);
	g_assert_cmpstr(g_ptr_array_index(fx.sink->reacted, 0), ==, "👍");
	fx_clear(&fx);
}

/* Decision 9: !stop sends nothing more.  What went out stays. */
static void
test_stop_sends_nothing_more(void)
{
	Fx fx = { 0 };
	g_autofree gchar *body = NULL;
	GLogLevelFlags old;

	fx_init(&fx, "    reply_parts: live\n", NULL, "true\n");
	body = wait_after_tool(fx.dir);
	write_script(fx.dir, body);
	say(&fx, "hello");
	PUMP_UNTIL(fx.sink->sent->len >= 1);
	g_assert_cmpstr(sent_body(&fx, 0), ==, "Let me look.");
	g_assert_true(fx.sink->typing);

	old = g_log_set_always_fatal(G_LOG_FATAL_MASK);
	say(&fx, "!stop");
	PUMP_UNTIL(fx.sink->sent->len >= 2 && !fx.sink->typing);
	g_log_set_always_fatal(old);

	g_assert_cmpstr(sent_body(&fx, 0), ==, "Let me look.");
	g_assert_cmpstr(sent_body(&fx, 1), ==, "Stopped.");
	g_assert_false(fx.sink->typing);
	g_usleep(100 * 1000);
	g_main_context_iteration(NULL, FALSE);
	g_assert_cmpuint(fx.sink->sent->len, ==, 2);
	fx_clear(&fx);
}

/* Decision 10: a failed early send is in front of the next, and a
 * slow one is not overtaken. */
static void
test_failed_send_is_not_lost(void)
{
	Fx fx = { 0 };
	g_autofree gchar *body = NULL;

	fx_init(&fx, "    reply_parts: live\n", NULL, "true\n");
	fx.sink->hold = TRUE;
	body = script_wait(fx.dir,
		ASSIST_TOOL("One.", "t1")
		ASSIST_TOOL("Two.", "t2"),
		ASSIST("Three.") RESULT("Three."));
	write_script(fx.dir, body);
	say(&fx, "hello");
	PUMP_UNTIL(flagged(&fx, "at") && fx.sink->sent->len >= 1);
	g_assert_cmpuint(fx.sink->sent->len, ==, 1);
	g_assert_cmpstr(sent_body(&fx, 0), ==, "One.");
	g_assert_nonnull(fx.sink->held);

	g_test_expect_message("LibreClaw", G_LOG_LEVEL_WARNING,
	                      "*was not sent*");
	g_task_return_new_error(fx.sink->held, G_IO_ERROR, G_IO_ERROR_FAILED,
	                        "nope");
	g_clear_object(&fx.sink->held);
	/* The callback is an idle on this context, not a direct call. */
	while (g_main_context_pending(NULL))
		g_main_context_iteration(NULL, FALSE);
	g_test_assert_expected_messages();

	PUMP_UNTIL(fx.sink->sent->len >= 2);
	g_assert_cmpstr(sent_body(&fx, 1), ==, "One.\nTwo.");
	touch_go(&fx);
	PUMP_UNTIL(fx.sink->sent->len >= 3);
	g_assert_cmpuint(fx.sink->sent->len, ==, 3);
	g_assert_cmpstr(sent_body(&fx, 2), ==, "Three.");
	fx_clear(&fx);
}

static void
test_config_values(void)
{
	g_autofree gchar *dir = g_dir_make_tmp("lc-parts-cfg-XXXXXX", NULL);
	g_autofree gchar *path = g_build_filename(dir, "config.yaml", NULL);
	g_autoptr(LcConfig) config = lc_config_new();
	const gchar *text =
		"channels:\n"
		"  matrix:\n"
		"    reply_parts: end\n"
		"    rooms:\n"
		"      - room_id: \"!live:example\"\n"
		"        reply_parts: live\n"
		"      - room_id: \"!last:example\"\n"
		"        reply_parts: last\n"
		"      - room_id: \"!omit:example\"\n"
		"  clawtilla:\n"
		"    reply_parts: live\n"
		"  sink:\n"
		"    reply_parts: sideways\n";

	g_assert_true(g_file_set_contents(path, text, -1, NULL));
	g_assert_true(lc_config_load_from_path(config, path, NULL));

	g_assert_cmpint(lc_config_get_reply_parts(config, "matrix",
	                                          "!omit:example"),
	                ==, LC_REPLY_PARTS_END);
	g_assert_cmpint(lc_config_get_reply_parts(config, "matrix",
	                                          "!live:example"),
	                ==, LC_REPLY_PARTS_LIVE);
	g_assert_cmpint(lc_config_get_reply_parts(config, "matrix",
	                                          "!last:example"),
	                ==, LC_REPLY_PARTS_LAST);

	g_test_expect_message("LibreClaw", G_LOG_LEVEL_WARNING, "*sideways*");
	g_assert_cmpint(lc_config_get_reply_parts(config, "sink", NULL),
	                ==, LC_REPLY_PARTS_END);
	g_test_assert_expected_messages();

	g_test_expect_message("LibreClaw", G_LOG_LEVEL_WARNING,
	                      "*clawtilla.reply_parts is ignored*");
	g_assert_cmpint(lc_config_get_reply_parts(config, "clawtilla", NULL),
	                ==, LC_REPLY_PARTS_END);
	g_test_assert_expected_messages();

	{
		g_autofree gchar *cmd = g_strdup_printf("rm -rf '%s'", dir);

		g_assert_cmpint(system(cmd), ==, 0);
	}
}

int
main(int argc, char **argv)
{
	g_test_init(&argc, &argv, NULL);

	g_test_add_func(
		"/matrix-channel/reply-parts/end-matches-today",
		test_end_matches_today);
	g_test_add_func(
		"/matrix-channel/reply-parts/first-part-is-sent-while-the-tool-call-waits",
		test_first_part_while_the_tool_waits);
	g_test_add_func(
		"/matrix-channel/reply-parts/first-part-with-steps-enabled",
		test_first_part_with_steps);
	g_test_add_func(
		"/matrix-channel/reply-parts/each-part-is-sent-once",
		test_each_part_once);
	g_test_add_func(
		"/matrix-channel/reply-parts/a-reply-in-one-part-is-sent-once",
		test_one_part_once);
	g_test_add_func("/reply-parts/last-sends-only-the-last",
	                test_last_sends_only_the_last);
	g_test_add_func("/reply-parts/keep-sends-only-the-new-tail",
	                test_keep_sends_only_the_new_tail);
	g_test_add_func("/reply-parts/drop-keeps-the-sent-part",
	                test_drop_keeps_the_sent_part);
	g_test_add_func("/reply-parts/rerun-keeps-the-failed-run",
	                test_rerun_keeps_the_failed_run);
	g_test_add_func("/reply-parts/filter-falls-back-to-end",
	                test_filter_falls_back_to_end);
	g_test_add_func("/reply-parts/emoji-is-held", test_emoji_is_held);
	g_test_add_func("/reply-parts/stop-sends-nothing-more",
	                test_stop_sends_nothing_more);
	g_test_add_func("/reply-parts/failed-send-is-not-lost",
	                test_failed_send_is_not_lost);
	g_test_add_func("/reply-parts/config-values", test_config_values);

	return g_test_run();
}
