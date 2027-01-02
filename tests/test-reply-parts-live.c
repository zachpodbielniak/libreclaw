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

#include "core/lc-app-private.h"
#include "session/lc-session-private.h"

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

/* Same wait, without the assert, so the failing line is the caller's. */
#define WAIT_UNTIL(done) \
	do { \
		gint64 deadline = g_get_monotonic_time() + 20 * G_USEC_PER_SEC; \
		while (!(done) && g_get_monotonic_time() < deadline) { \
			g_main_context_iteration(NULL, FALSE); \
			g_usleep(1000); \
		} \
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
	gchar *html;
	gchar *room;
	gchar *failure;
	gchar *attachment;
	guint  mentions;
	guint  index;
	guint  count;
} Sent;

static void
sent_free(gpointer data)
{
	Sent *sent = data;

	g_free(sent->body);
	g_free(sent->html);
	g_free(sent->room);
	g_free(sent->failure);
	g_free(sent->attachment);
	g_free(sent);
}

#define TEST_TYPE_SINK_CHANNEL (test_sink_channel_get_type())
G_DECLARE_FINAL_TYPE(TestSinkChannel, test_sink_channel, TEST,
                     SINK_CHANNEL, GObject)

struct _TestSinkChannel {
	GObject    parent_instance;
	GPtrArray *sent;
	gboolean   typing;
	gboolean   hold;      /* the first send waits in @held */
	guint      hold_len;  /* that send, counted from 1, waits instead */
	GTask     *held;
	GPtrArray *reacted;
};

static void test_sink_channel_iface_init(LcChannelInterface *iface);
static void test_sink_matrix_init(LcMatrixBackendInterface *iface);

G_DEFINE_FINAL_TYPE_WITH_CODE(TestSinkChannel, test_sink_channel,
                              G_TYPE_OBJECT,
	G_IMPLEMENT_INTERFACE(LC_TYPE_CHANNEL, test_sink_channel_iface_init)
	G_IMPLEMENT_INTERFACE(LC_TYPE_MATRIX_BACKEND, test_sink_matrix_init))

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
	sent->html = g_strdup(lc_outbound_message_get_html_body(msg));
	sent->room = g_strdup(lc_outbound_message_get_target_room(msg));
	sent->failure = g_strdup(lc_outbound_message_get_failure(msg));
	sent->index = lc_outbound_message_get_segment_index(msg);
	sent->count = lc_outbound_message_get_segment_count(msg);
	{
		GPtrArray *mentions = lc_outbound_message_get_mentions(msg);
		GPtrArray *files = lc_outbound_message_get_attachments(msg);

		if (mentions != NULL)
			sent->mentions = mentions->len;
		if (files != NULL && files->len > 0)
			sent->attachment = g_strdup(lc_attachment_get_filename(
				g_ptr_array_index(files, 0)));
	}
	g_ptr_array_add(self->sent, sent);

	/* One send waits.  A later one must complete, or the lane stays
	 * in flight and the rest of the reply never leaves.  hold_len
	 * names which send, counted from 1; hold is the first. */
	if (self->held == NULL &&
	    ((self->hold_len > 0 && self->sent->len == self->hold_len) ||
	     (self->hold && self->sent->len == 1))) {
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

static const gchar *
sink_user_id(LcMatrixBackend *backend)
{
	(void)backend;
	return "@bot:example";
}

static GPtrArray *
sink_mentions(LcMatrixBackend *backend, const gchar *room_id,
              const gchar *body)
{
	GPtrArray *ids = g_ptr_array_new_with_free_func(g_free);

	(void)backend;
	(void)room_id;

	if (body != NULL && strstr(body, "@bob") != NULL)
		g_ptr_array_add(ids, g_strdup("@bob:example"));

	return ids;
}

static void
test_sink_matrix_init(LcMatrixBackendInterface *iface)
{
	iface->get_user_id = sink_user_id;
	iface->resolve_mentions_in_room = sink_mentions;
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
fx_init_ex(Fx *fx, const gchar *channel, const gchar *extra,
           const gchar *session_extra, const gchar *prelude,
           const gchar *body, PodEngine *engine)
{
	g_autofree gchar *config = NULL;

	fx->dir = g_dir_make_tmp("lc-parts-XXXXXX", NULL);
	fx->config_path = g_build_filename(fx->dir, "config.yaml", NULL);
	config = g_strdup_printf(
		"%s"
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
		"%s"
		"channels:\n"
		"  sink:\n"
		"%s",
		prelude != NULL ? prelude : "",
		fx->dir, extra != NULL ? extra : "", fx->dir,
		session_extra != NULL ? session_extra : "",
		channel);
	g_assert_true(g_file_set_contents(fx->config_path, config, -1, NULL));
	write_script(fx->dir, body);

	fx->sink = g_object_new(TEST_TYPE_SINK_CHANNEL, NULL);
	fx->app = lc_app_new_embedded(fx->config_path, NULL, engine);
	g_assert_true(lc_app_start_embedded(fx->app, NULL));
	g_assert_true(lc_channel_manager_register(
		lc_app_get_channel_manager(fx->app), LC_CHANNEL(fx->sink)));
}

static void
fx_init(Fx *fx, const gchar *channel, const gchar *extra, const gchar *body)
{
	fx_init_ex(fx, channel, extra, NULL, NULL, body, NULL);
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
say_in(Fx *fx, const gchar *room, const gchar *body)
{
	LcInboundMessage *msg = lc_inbound_message_new(
		"sink", "someone", "Someone", room, NULL, body, 0);

	lc_inbound_message_set_message_id(msg, "m1");
	g_signal_emit_by_name(fx->sink, "message-received", msg);
	lc_inbound_message_free(msg);
}

static void
say(Fx *fx, const gchar *body)
{
	say_in(fx, "room", body);
}

static Sent *
sent_at(Fx *fx, guint i)
{
	return g_ptr_array_index(fx->sink->sent, i);
}

static const gchar *
sent_body(Fx *fx, guint i)
{
	Sent *sent = g_ptr_array_index(fx->sink->sent, i);

	return sent->body;
}

static guint
count_body(Fx *fx, const gchar *body)
{
	guint i;
	guint n = 0;

	for (i = 0; i < fx->sink->sent->len; i++) {
		if (g_strcmp0(sent_body(fx, i), body) == 0)
			n++;
	}

	return n;
}

static gboolean
flagged(Fx *fx, const gchar *name)
{
	g_autofree gchar *path = g_build_filename(fx->dir, name, NULL);

	return g_file_test(path, G_FILE_TEST_EXISTS);
}

/* How many 'x' lines a turn counter wrote.  The test's own wait. */
static gboolean
runs_ready(Fx *fx, guint n)
{
	g_autofree gchar *path = g_build_filename(fx->dir, "runs", NULL);
	g_autofree gchar *text = NULL;
	guint i;
	guint count = 0;

	if (!g_file_get_contents(path, &text, NULL, NULL) || text == NULL)
		return FALSE;

	for (i = 0; text[i] != '\0'; i++) {
		if (text[i] == '\n')
			count++;
	}

	return count >= n;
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
static gint typing_overlap_warns;

static void
count_filter_warn(const gchar *log_domain, GLogLevelFlags flags,
                  const gchar *message, gpointer user_data)
{
	(void)user_data;

	if (message != NULL && strstr(message, "reply filter is active") != NULL)
		filter_warns++;

	g_log_default_handler(log_domain, flags, message, NULL);
}

/* The previous turn's last part can still be queued.  Its typing
 * indicator is still armed, and the next turn says so. */
static void
count_typing_overlap(const gchar *log_domain, GLogLevelFlags flags,
                     const gchar *message, gpointer user_data)
{
	(void)user_data;

	if (message != NULL &&
	    strstr(message, "typing indicator from the previous turn") != NULL) {
		typing_overlap_warns++;
		return;
	}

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
	PUMP_UNTIL(!fx.sink->typing);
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

/* A: a later run's early part is not sent again with the final.
 * The old lane joined every run's text and cut the final only when
 * the body started with that join. */
static void
test_second_run_sends_its_part_once(void)
{
	Fx fx = { 0 };
	g_autofree gchar *body = NULL;

	fx_init(&fx, "    reply_parts: live\n", NULL, "true\n");
	/*
	 * The first run's whole reply has to be the artifact, which is
	 * what starts the second run.  A real sentence in that reply is
	 * kept and the run is not retried (session_response_text).  The
	 * artifact is still a part that went out.  The second run is the
	 * one the old lane repeated: it sends "two" before the final.
	 */
	body = g_strdup_printf(
		"if printf '%%s' \"$prompt\" | grep -q "
		"'Please answer that question directly'; then\n"
		"%s"
		"touch '%s/at2'\n"
		"while [ ! -e '%s/go2' ]; do sleep 0.05; done\n"
		"%s"
		"exit 0\n"
		"fi\n"
		"%s"
		"touch '%s/at'\n"
		"while [ ! -e '%s/go' ]; do sleep 0.05; done\n"
		"%s",
		ASSIST_TOOL("two", "t2"),
		fx.dir, fx.dir,
		ASSIST("three") RESULT("three"),
		ASSIST_TOOL("No response requested.", "t1"),
		fx.dir, fx.dir,
		RESULT("No response requested."));
	write_script(fx.dir, body);
	say(&fx, "hello");
	PUMP_UNTIL(flagged(&fx, "at") && fx.sink->sent->len >= 1);
	g_assert_cmpstr(sent_body(&fx, 0), ==, "No response requested.");
	g_test_expect_message("LibreClaw", G_LOG_LEVEL_WARNING,
	                      "*non-answer artifact*");
	touch_go(&fx);
	PUMP_UNTIL(flagged(&fx, "at2") && fx.sink->sent->len >= 2);
	g_test_assert_expected_messages();
	g_assert_cmpstr(sent_body(&fx, 1), ==, "two");
	{
		g_autofree gchar *path = g_build_filename(fx.dir, "go2", NULL);

		g_assert_true(g_file_set_contents(path, "", -1, NULL));
	}
	PUMP_UNTIL(fx.sink->sent->len >= 3);
	g_assert_cmpuint(fx.sink->sent->len, ==, 3);
	g_assert_cmpuint(count_body(&fx, "No response requested."), ==, 1);
	g_assert_cmpuint(count_body(&fx, "two"), ==, 1);
	g_assert_cmpstr(sent_body(&fx, 2), ==, "three");
	fx_clear(&fx);
}

/* A: an error while nothing is in flight used to leave the sent text
 * in place, so the next turn repeated its first part. */
static void
test_error_does_not_prefix_the_next_turn(void)
{
	Fx fx = { 0 };
	g_autofree gchar *body = NULL;
	guint handler;
	GLogLevelFlags old;

	fx_init(&fx, "    reply_parts: live\n", NULL, "true\n");
	body = g_strdup_printf(
		"%s"
		"touch '%s/at'\n"
		"while [ ! -e '%s/go' ]; do sleep 0.05; done\n"
		"echo 'API Error: Claude usage limit reached' >&2\n"
		"exit 1\n",
		ASSIST_TOOL("one", "t1"), fx.dir, fx.dir);
	write_script(fx.dir, body);
	say(&fx, "hello");
	PUMP_UNTIL(flagged(&fx, "at") && fx.sink->sent->len >= 1);
	g_assert_cmpstr(sent_body(&fx, 0), ==, "one");
	filter_warns = 0;
	handler = g_log_set_handler("LibreClaw",
		G_LOG_LEVEL_WARNING | G_LOG_FLAG_FATAL | G_LOG_FLAG_RECURSION,
		count_filter_warn, NULL);
	old = g_log_set_always_fatal(G_LOG_FATAL_MASK);
	touch_go(&fx);
	PUMP_UNTIL(fx.sink->sent->len >= 2);
	g_assert_true(g_str_has_prefix(sent_body(&fx, 1), "Error:"));
	{
		g_autofree gchar *next = g_strdup_printf(
			"%s"
			"%s",
			ASSIST_TOOL("two", "t2"),
			ASSIST("three") RESULT("three"));

		write_script(fx.dir, next);
	}
	say(&fx, "again");
	PUMP_UNTIL(fx.sink->sent->len >= 4);
	g_log_set_always_fatal(old);
	g_log_remove_handler("LibreClaw", handler);
	g_assert_cmpuint(count_body(&fx, "two"), ==, 1);
	g_assert_cmpuint(count_body(&fx, "one"), ==, 1);
	g_assert_cmpstr(sent_body(&fx, 2), ==, "two");
	g_assert_cmpstr(sent_body(&fx, 3), ==, "three");
	fx_clear(&fx);
}

/* B: one session, two rooms.  A slow send in the first room must not
 * take the second room's part, and !stop of the second must not drop
 * the first room's last part. */
static void
test_two_rooms_keep_their_parts(void)
{
	Fx fx = { 0 };
	g_autofree gchar *body = NULL;

	fx_init_ex(&fx, "    reply_parts: live\n", NULL,
	           "  routing_mode: agent\n", NULL, "true\n", NULL);
	fx.sink->hold = TRUE;
	body = g_strdup_printf(
		"echo x >> '%s/runs'\n"
		"n=$(grep -c '^x$' '%s/runs')\n"
		"if [ \"$n\" = 1 ]; then\n"
		"%s"
		"touch '%s/ata'\n"
		"while [ ! -e '%s/goa' ]; do sleep 0.05; done\n"
		"%s"
		"touch '%s/done-a'\n"
		"exit 0\n"
		"fi\n"
		"%s"
		"touch '%s/atb'\n"
		"while [ ! -e '%s/gob' ]; do sleep 0.05; done\n"
		"%s",
		fx.dir, fx.dir,
		ASSIST_TOOL("early-a", "t1"),
		fx.dir, fx.dir,
		ASSIST("final-a") RESULT("final-a"),
		fx.dir,
		ASSIST_TOOL("early-b", "t2"),
		fx.dir, fx.dir,
		ASSIST("final-b") RESULT("final-b"));
	write_script(fx.dir, body);
	say_in(&fx, "room-a", "hello");
	PUMP_UNTIL(flagged(&fx, "ata") && fx.sink->sent->len >= 1);
	g_assert_cmpstr(sent_at(&fx, 0)->room, ==, "room-a");
	g_assert_cmpstr(sent_body(&fx, 0), ==, "early-a");
	touch_go(&fx);
	{
		g_autofree gchar *path = g_build_filename(fx.dir, "goa", NULL);

		g_assert_true(g_file_set_contents(path, "", -1, NULL));
	}
	PUMP_UNTIL(flagged(&fx, "done-a"));
	g_assert_cmpuint(fx.sink->sent->len, ==, 1);
	/*
	 * The first turn's last part is still behind the slow send, so its
	 * typing indicator is still armed.  Infos land before that warning,
	 * so it is counted rather than expected as the next log line.
	 */
	{
		guint handler;
		GLogLevelFlags old;

		typing_overlap_warns = 0;
		handler = g_log_set_handler("LibreClaw",
			G_LOG_LEVEL_WARNING | G_LOG_FLAG_FATAL |
			G_LOG_FLAG_RECURSION,
			count_typing_overlap, NULL);
		old = g_log_set_always_fatal(G_LOG_FATAL_MASK);
		say_in(&fx, "room-b", "hello");
		PUMP_UNTIL(flagged(&fx, "atb"));
		g_log_set_always_fatal(old);
		g_log_remove_handler("LibreClaw", handler);
		g_assert_cmpint(typing_overlap_warns, ==, 1);
	}
	g_assert_cmpuint(fx.sink->sent->len, ==, 1);
	g_task_return_boolean(fx.sink->held, TRUE);
	g_clear_object(&fx.sink->held);
	PUMP_UNTIL(fx.sink->sent->len >= 3);
	g_assert_cmpstr(sent_body(&fx, 1), ==, "final-a");
	g_assert_cmpstr(sent_at(&fx, 1)->room, ==, "room-a");
	g_assert_cmpstr(sent_body(&fx, 2), ==, "early-b");
	g_assert_cmpstr(sent_at(&fx, 2)->room, ==, "room-b");
	/* Let the second run finish.  Stopping the app under it cancels
	 * the CLI, and that warning fails the test. */
	{
		g_autofree gchar *path = g_build_filename(fx.dir, "gob", NULL);

		g_assert_true(g_file_set_contents(path, "", -1, NULL));
	}
	PUMP_UNTIL(fx.sink->sent->len >= 4);
	g_assert_cmpstr(sent_body(&fx, 3), ==, "final-b");
	g_assert_cmpstr(sent_at(&fx, 3)->room, ==, "room-b");
	fx_clear(&fx);
}

static void
test_stop_does_not_drop_the_other_turn(void)
{
	Fx fx = { 0 };
	g_autofree gchar *body = NULL;
	GLogLevelFlags old;

	fx_init_ex(&fx, "    reply_parts: live\n", NULL,
	           "  routing_mode: agent\n", NULL, "true\n", NULL);
	fx.sink->hold = TRUE;
	body = g_strdup_printf(
		"echo x >> '%s/runs'\n"
		"n=$(grep -c '^x$' '%s/runs')\n"
		"if [ \"$n\" = 1 ]; then\n"
		"%s"
		"touch '%s/ata'\n"
		"while [ ! -e '%s/goa' ]; do sleep 0.05; done\n"
		"%s"
		"touch '%s/done-a'\n"
		"exit 0\n"
		"fi\n"
		"%s"
		"touch '%s/atb'\n"
		"while [ ! -e '%s/gob' ]; do sleep 0.05; done\n"
		"%s",
		fx.dir, fx.dir,
		ASSIST_TOOL("early-a", "t1"),
		fx.dir, fx.dir,
		ASSIST("final-a") RESULT("final-a"),
		fx.dir,
		ASSIST_TOOL("early-b", "t2"),
		fx.dir, fx.dir,
		ASSIST("final-b") RESULT("final-b"));
	write_script(fx.dir, body);
	say_in(&fx, "room-a", "hello");
	PUMP_UNTIL(flagged(&fx, "ata") && fx.sink->sent->len >= 1);
	{
		g_autofree gchar *path = g_build_filename(fx.dir, "goa", NULL);

		g_assert_true(g_file_set_contents(path, "", -1, NULL));
	}
	PUMP_UNTIL(flagged(&fx, "done-a"));
	{
		guint handler;
		GLogLevelFlags saved;

		typing_overlap_warns = 0;
		handler = g_log_set_handler("LibreClaw",
			G_LOG_LEVEL_WARNING | G_LOG_FLAG_FATAL |
			G_LOG_FLAG_RECURSION,
			count_typing_overlap, NULL);
		saved = g_log_set_always_fatal(G_LOG_FATAL_MASK);
		say_in(&fx, "room-b", "hello");
		PUMP_UNTIL(flagged(&fx, "atb"));
		g_log_set_always_fatal(saved);
		g_log_remove_handler("LibreClaw", handler);
		g_assert_cmpint(typing_overlap_warns, ==, 1);
	}
	g_assert_cmpuint(fx.sink->sent->len, ==, 1);
	old = g_log_set_always_fatal(G_LOG_FATAL_MASK);
	say_in(&fx, "room-b", "!stop");
	g_task_return_boolean(fx.sink->held, TRUE);
	g_clear_object(&fx.sink->held);
	PUMP_UNTIL(fx.sink->sent->len >= 2 && !fx.sink->typing);
	g_assert_cmpuint(count_body(&fx, "early-b"), ==, 0);
	g_assert_cmpuint(count_body(&fx, "final-a"), ==, 1);
	g_assert_cmpuint(count_body(&fx, "Stopped."), ==, 1);
	{
		guint i;

		for (i = 0; i < fx.sink->sent->len; i++) {
			if (g_strcmp0(sent_body(&fx, i), "final-a") == 0)
				g_assert_cmpstr(sent_at(&fx, i)->room, ==,
				                "room-a");
			if (g_strcmp0(sent_body(&fx, i), "Stopped.") == 0)
				g_assert_cmpstr(sent_at(&fx, i)->room, ==,
				                "room-b");
		}
	}
	/* That the turn was cancelled is a warning, and may come last: the
	 * other room's answer ends the typing that was waited for. */
	fx_clear(&fx);
	g_log_set_always_fatal(old);
}

static void
test_filter_plugin_sends_at_the_end(void)
{
	Fx fx = { 0 };
	g_autofree gchar *body = NULL;
	g_autofree gchar *dir = NULL;
	g_autofree gchar *prelude = NULL;
	guint handler;
	GLogLevelFlags old;

	dir = g_path_get_dirname(TEST_REPLY_PLUGIN);
	prelude = g_strdup_printf(
		"plugins:\n"
		"  enabled: true\n"
		"  dirs:\n"
		"    - \"%s\"\n",
		dir);
	filter_warns = 0;
	handler = g_log_set_handler("LibreClaw",
		G_LOG_LEVEL_WARNING | G_LOG_FLAG_FATAL | G_LOG_FLAG_RECURSION,
		count_filter_warn, NULL);
	old = g_log_set_always_fatal(G_LOG_FATAL_MASK);
	fx_init_ex(&fx, "    reply_parts: live\n", NULL, NULL, prelude,
	           "true\n", NULL);
	g_assert_cmpint(filter_warns, ==, 1);
	body = wait_after_tool(fx.dir);
	write_script(fx.dir, body);
	say(&fx, "hello");
	PUMP_UNTIL(flagged(&fx, "at"));
	g_assert_cmpuint(fx.sink->sent->len, ==, 0);
	touch_go(&fx);
	PUMP_UNTIL(fx.sink->sent->len >= 1);
	g_assert_cmpuint(fx.sink->sent->len, ==, 1);
	g_assert_cmpstr(sent_body(&fx, 0), ==, "FILTERED");
	g_assert_cmpint(filter_warns, ==, 1);
	g_log_set_always_fatal(old);
	g_log_remove_handler("LibreClaw", handler);
	fx_clear(&fx);
}

/* A block_message handler is a reply filter: end, one warning. */
static void
test_block_message_forces_end(void)
{
	Fx fx = { 0 };
	g_autofree gchar *body = NULL;
	guint handler;
	GLogLevelFlags old;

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
	        "    lc->on_response => lc_event->block_message(\"no\");\n",
	        "true\n");
	g_assert_cmpint(filter_warns, ==, 1);
	body = wait_after_tool(fx.dir);
	write_script(fx.dir, body);
	say(&fx, "hello");
	PUMP_UNTIL(flagged(&fx, "at"));
	g_assert_cmpuint(fx.sink->sent->len, ==, 0);
	touch_go(&fx);
	PUMP_UNTIL(!fx.sink->typing);
	g_assert_cmpint(filter_warns, ==, 1);
	g_log_set_always_fatal(old);
	g_log_remove_handler("LibreClaw", handler);
	fx_clear(&fx);
}

/* A rule on another event costs no live part (VENTURE #1144): only one on
 * the response has to see the whole of it. */
static void
test_other_rule_keeps_live(void)
{
	Fx fx = { 0 };
	g_autofree gchar *body = NULL;
	guint handler;
	GLogLevelFlags old;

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
	        "    lc->on_message => lc_event->dump_providers();\n",
	        "true\n");
	g_assert_cmpint(filter_warns, ==, 0);
	body = wait_after_tool(fx.dir);
	write_script(fx.dir, body);
	say(&fx, "hello");
	PUMP_UNTIL(flagged(&fx, "at") && fx.sink->sent->len >= 1);
	g_assert_cmpstr(sent_body(&fx, 0), ==, "Let me look.");
	touch_go(&fx);
	PUMP_UNTIL(fx.sink->sent->len >= 2);
	g_assert_cmpstr(sent_body(&fx, 0), ==, "Let me look.");
	g_assert_cmpstr(sent_body(&fx, 1), ==, "Found it.");
	g_log_set_always_fatal(old);
	g_log_remove_handler("LibreClaw", handler);
	fx_clear(&fx);
}

/* A handler added on the host's engine after start is not in our DSL.
 * The next turn still waits for the end.  No second warning. */
static void
test_shared_engine_handler_forces_end(void)
{
	Fx fx = { 0 };
	g_autoptr(PodEngine) engine = NULL;
	g_autofree gchar *body = NULL;
	guint handler;
	GLogLevelFlags old;

	engine = pod_engine_new();
	pod_engine_set_main_context(engine, g_main_context_default());
	pod_config_set_handler_timeout_seconds(pod_engine_get_config(engine), 0);
	g_assert_true(pod_engine_start_embedded(engine, NULL));
	filter_warns = 0;
	handler = g_log_set_handler("LibreClaw",
		G_LOG_LEVEL_WARNING | G_LOG_FLAG_FATAL | G_LOG_FLAG_RECURSION,
		count_filter_warn, NULL);
	old = g_log_set_always_fatal(G_LOG_FATAL_MASK);
	fx_init_ex(&fx, "    reply_parts: live\n", NULL, NULL,
	           "podomation:\n"
	           "  enabled: \"true\"\n",
	           "true\n", engine);
	g_assert_cmpint(filter_warns, ==, 0);
	g_assert_true(pod_engine_parse_dsl(engine,
		"pod host = lc_event->new();\n"
		"host->on_response => lc_event->block_message(\"no\");\n",
		NULL));
	body = wait_after_tool(fx.dir);
	write_script(fx.dir, body);
	say(&fx, "hello");
	PUMP_UNTIL(flagged(&fx, "at"));
	g_assert_cmpuint(fx.sink->sent->len, ==, 0);
	touch_go(&fx);
	/* And the rule has its way with the whole of it. */
	PUMP_UNTIL(!fx.sink->typing);
	g_assert_cmpuint(fx.sink->sent->len, ==, 0);
	g_assert_cmpint(filter_warns, ==, 0);
	g_log_set_always_fatal(old);
	g_log_remove_handler("LibreClaw", handler);
	/*
	 * The app holds the last ref and drops it while its own objects
	 * are still there.  Stopping the engine after the app is gone
	 * finalizes the module against signals whose targets are freed.
	 */
	g_object_unref(g_steal_pointer(&engine));
	fx_clear(&fx);
}

/* A filter loaded after a part went out holds the parts not yet sent. */
static void
test_filter_loaded_mid_turn_holds_the_rest(void)
{
	Fx fx = { 0 };
	g_autofree gchar *body = NULL;
	guint handler;
	GLogLevelFlags old;

	filter_warns = 0;
	handler = g_log_set_handler("LibreClaw",
		G_LOG_LEVEL_WARNING | G_LOG_FLAG_FATAL | G_LOG_FLAG_RECURSION,
		count_filter_warn, NULL);
	old = g_log_set_always_fatal(G_LOG_FATAL_MASK);
	fx_init_ex(&fx, "    reply_parts: live\n", NULL, NULL,
	           "plugins:\n"
	           "  enabled: true\n"
	           "  dirs:\n"
	           "    - \"/this/directory/is/empty\"\n",
	           "true\n", NULL);
	g_assert_cmpint(filter_warns, ==, 0);
	g_assert_nonnull(lc_app_get_plugin_manager(fx.app));
	body = g_strdup_printf(
		"%s"
		"touch '%s/at'\n"
		"while [ ! -e '%s/go' ]; do sleep 0.05; done\n"
		"%s"
		"touch '%s/at2'\n"
		"while [ ! -e '%s/go2' ]; do sleep 0.05; done\n"
		"%s",
		ASSIST_TOOL("One.", "t1"),
		fx.dir, fx.dir,
		ASSIST_TOOL("Two.", "t2"),
		fx.dir, fx.dir,
		ASSIST("Three.") RESULT("Three."));
	write_script(fx.dir, body);
	say(&fx, "hello");
	PUMP_UNTIL(flagged(&fx, "at") && fx.sink->sent->len >= 1);
	g_assert_cmpstr(sent_body(&fx, 0), ==, "One.");
	g_assert_true(lc_plugin_manager_load_file(
		lc_app_get_plugin_manager(fx.app), TEST_REPLY_PLUGIN,
		lc_app_get_config(fx.app)));
	touch_go(&fx);
	PUMP_UNTIL(flagged(&fx, "at2"));
	g_assert_cmpuint(fx.sink->sent->len, ==, 1);
	{
		g_autofree gchar *path = g_build_filename(fx.dir, "go2", NULL);

		g_assert_true(g_file_set_contents(path, "", -1, NULL));
	}
	PUMP_UNTIL(fx.sink->sent->len >= 2);
	g_assert_cmpuint(fx.sink->sent->len, ==, 2);
	g_assert_cmpstr(sent_body(&fx, 1), ==, "FILTERED");
	g_assert_cmpuint(count_body(&fx, "Two."), ==, 0);
	g_assert_cmpint(filter_warns, ==, 0);
	g_log_set_always_fatal(old);
	g_log_remove_handler("LibreClaw", handler);
	fx_clear(&fx);
}

/* E: an early part carries the HTML the end-of-turn part would. */
static void
test_early_part_keeps_its_html(void)
{
	Fx fx = { 0 };
	g_autofree gchar *body = NULL;

	fx_init(&fx, "    reply_parts: live\n", NULL, "true\n");
	body = script_wait(fx.dir,
		ASSIST_TOOL("**bold**", "t1"),
		ASSIST("See `code`.") RESULT("See `code`."));
	write_script(fx.dir, body);
	say(&fx, "hello");
	PUMP_UNTIL(fx.sink->sent->len >= 1);
	g_assert_cmpuint(sent_at(&fx, 0)->index, ==, 0);
	g_assert_cmpuint(sent_at(&fx, 0)->count, ==, 0);
	g_assert_nonnull(sent_at(&fx, 0)->html);
	g_assert_nonnull(strstr(sent_at(&fx, 0)->html, "<strong>"));
	touch_go(&fx);
	PUMP_UNTIL(fx.sink->sent->len >= 2);
	g_assert_nonnull(sent_at(&fx, 1)->html);
	g_assert_nonnull(strstr(sent_at(&fx, 1)->html, "<code>"));
	fx_clear(&fx);
}

/* F: the session goes away while the last part is still waiting.
 * Typing ends on the channel, which outlives the app. */
static void
test_session_gone_stops_typing(void)
{
	Fx fx = { 0 };
	g_autofree gchar *body = NULL;
	GLogLevelFlags old;

	fx_init(&fx, "    reply_parts: live\n", NULL, "true\n");
	fx.sink->hold = TRUE;
	body = g_strdup_printf(
		"%s"
		"touch '%s/at'\n"
		"while [ ! -e '%s/go' ]; do sleep 0.05; done\n"
		"%s"
		"touch '%s/done'\n",
		ASSIST_TOOL("Let me look.", "t1"),
		fx.dir, fx.dir,
		ASSIST("Found it.") RESULT("Found it."),
		fx.dir);
	write_script(fx.dir, body);
	say(&fx, "hello");
	PUMP_UNTIL(flagged(&fx, "at") && fx.sink->sent->len >= 1);
	g_assert_true(fx.sink->typing);
	g_assert_cmpuint(fx.sink->sent->len, ==, 1);
	touch_go(&fx);
	PUMP_UNTIL(flagged(&fx, "done"));
	g_assert_cmpuint(fx.sink->sent->len, ==, 1);
	g_assert_true(fx.sink->typing);
	old = g_log_set_always_fatal(G_LOG_FATAL_MASK);
	g_clear_object(&fx.app);
	g_task_return_boolean(fx.sink->held, TRUE);
	g_clear_object(&fx.sink->held);
	while (g_main_context_pending(NULL))
		g_main_context_iteration(NULL, FALSE);
	g_log_set_always_fatal(old);
	g_assert_false(fx.sink->typing);
	g_clear_object(&fx.sink);
	{
		g_autofree gchar *cmd = g_strdup_printf("rm -rf '%s'", fx.dir);

		g_assert_cmpint(system(cmd), ==, 0);
	}
	g_free(fx.config_path);
	g_free(fx.dir);
}

static void
mark_last(LcOutboundMessage *msg, gpointer data)
{
	LcAttachment *att;

	(void)data;
	att = lc_attachment_new(LC_ATTACHMENT_KIND_FILE, "note.txt",
	                        "text/plain", NULL, "/tmp/note.txt", 4);
	lc_outbound_message_add_attachment(msg, att);
	lc_attachment_free(att);
	lc_outbound_message_set_failure(msg, "boom");
}

/* G: the last message, and only that one, carries the mention,
 * the attachment and the failure mark. */
static void
test_last_message_keeps_mention_attachment_failure(void)
{
	Fx fx = { 0 };
	g_autofree gchar *body = NULL;

	fx_init(&fx, "    reply_parts: live\n", NULL, "true\n");
	body = script_wait(fx.dir,
		ASSIST_TOOL("Let me look.", "t1"),
		ASSIST("Found it. @bob") RESULT("Found it. @bob"));
	write_script(fx.dir, body);
	lc_session_test_set_outbound_hook(mark_last, NULL);
	say(&fx, "hello");
	PUMP_UNTIL(fx.sink->sent->len >= 1);
	g_assert_cmpuint(sent_at(&fx, 0)->mentions, ==, 0);
	g_assert_null(sent_at(&fx, 0)->attachment);
	g_assert_null(sent_at(&fx, 0)->failure);
	touch_go(&fx);
	PUMP_UNTIL(fx.sink->sent->len >= 2);
	lc_session_test_set_outbound_hook(NULL, NULL);
	g_assert_cmpuint(fx.sink->sent->len, ==, 2);
	g_assert_cmpuint(sent_at(&fx, 1)->mentions, ==, 1);
	g_assert_cmpstr(sent_at(&fx, 1)->attachment, ==, "note.txt");
	g_assert_nonnull(sent_at(&fx, 1)->failure);
	fx_clear(&fx);
}

static void
release_held(TestSinkChannel *sink, gboolean ok)
{
	g_assert_nonnull(sink->held);

	if (ok)
		g_task_return_boolean(sink->held, TRUE);
	else
		g_task_return_new_error(sink->held, G_IO_ERROR,
		                        G_IO_ERROR_FAILED, "nope");

	g_clear_object(&sink->held);

	while (g_main_context_pending(NULL))
		g_main_context_iteration(NULL, FALSE);
}

/* A part went out, the reply was dropped, and the next turn still speaks. */
static void
test_drop_does_not_stall_the_next_turn(void)
{
	Fx fx = { 0 };
	g_autofree gchar *body = NULL;

	fx_init(&fx, "    reply_parts: live\n",
	        "  claude:\n"
	        "    refused_drafts: drop\n",
	        "true\n");
	body = g_strdup_printf(
		"%s"
		"%s"
		"touch '%s/ended'\n"
		"%s",
		ASSIST_TOOL("Yellow.", "t1"),
		REFUSE,
		fx.dir,
		RESULT(""));
	write_script(fx.dir, body);
	say(&fx, "hello");
	WAIT_UNTIL(flagged(&fx, "ended") && fx.sink->sent->len >= 1);
	g_assert_cmpuint(count_body(&fx, "Yellow."), ==, 1);
	write_script(fx.dir, ASSIST("After.") RESULT("After."));
	say(&fx, "again");
	WAIT_UNTIL(count_body(&fx, "After.") == 1);
	g_assert_cmpuint(count_body(&fx, "After."), ==, 1);
	g_assert_cmpuint(count_body(&fx, "Yellow."), ==, 1);
	fx_clear(&fx);
}

/* A filter that suppresses the final, after a part went out, must not
 * leave that turn open in front of the next one. */
static void
test_suppress_after_a_part_does_not_stall(void)
{
	Fx fx = { 0 };
	g_autofree gchar *body = NULL;
	g_autofree gchar *prelude = NULL;

	prelude = g_strdup(
		"plugins:\n"
		"  enabled: true\n"
		"  dirs:\n"
		"    - \"/this/directory/is/empty\"\n");
	fx_init_ex(&fx, "    reply_parts: live\n", NULL, NULL, prelude,
	           "true\n", NULL);
	body = g_strdup_printf(
		"%s"
		"touch '%s/at'\n"
		"while [ ! -e '%s/go' ]; do sleep 0.05; done\n"
		"%s"
		"touch '%s/ended'\n",
		ASSIST_TOOL("One.", "t1"),
		fx.dir, fx.dir,
		ASSIST("Two.") RESULT("Two."),
		fx.dir);
	write_script(fx.dir, body);
	say(&fx, "hello");
	PUMP_UNTIL(flagged(&fx, "at") && fx.sink->sent->len >= 1);
	g_assert_cmpstr(sent_body(&fx, 0), ==, "One.");
	g_assert_true(lc_plugin_manager_load_file(
		lc_app_get_plugin_manager(fx.app), TEST_SUPPRESS_PLUGIN,
		lc_app_get_config(fx.app)));
	touch_go(&fx);
	PUMP_UNTIL(flagged(&fx, "ended"));
	g_assert_cmpuint(fx.sink->sent->len, ==, 1);
	write_script(fx.dir, ASSIST("After.") RESULT("After."));
	say(&fx, "again");
	WAIT_UNTIL(count_body(&fx, "After.") == 1);
	g_assert_cmpuint(count_body(&fx, "After."), ==, 1);
	g_assert_cmpuint(count_body(&fx, "One."), ==, 1);
	g_assert_cmpuint(count_body(&fx, "Two."), ==, 0);
	fx_clear(&fx);
}

/* Spoken replies: the audio is ready only after the next turn started.
 * The final still belongs to the turn that spoke. */
static GMutex tts_mu;
static GCond tts_cv;
static gboolean tts_go;
static gint tts_calls;

#define TEST_TYPE_HOLD_TTS (test_hold_tts_get_type())
G_DECLARE_FINAL_TYPE(TestHoldTts, test_hold_tts, TEST, HOLD_TTS, GObject)

static void test_hold_tts_iface_init(LcTtsProviderInterface *iface);

struct _TestHoldTts {
	GObject parent_instance;
};

G_DEFINE_FINAL_TYPE_WITH_CODE(TestHoldTts, test_hold_tts, G_TYPE_OBJECT,
	G_IMPLEMENT_INTERFACE(LC_TYPE_TTS_PROVIDER, test_hold_tts_iface_init))

static void
test_hold_tts_class_init(TestHoldTtsClass *klass)
{
	(void)klass;
}

static void
test_hold_tts_init(TestHoldTts *self)
{
	(void)self;
}

static const gchar *
hold_tts_name(LcTtsProvider *self)
{
	(void)self;
	return "hold";
}

static const gchar * const *
hold_tts_voices(LcTtsProvider *self)
{
	(void)self;
	return NULL;
}

static const gchar *
hold_tts_mime(LcTtsProvider *self)
{
	(void)self;
	return "audio/wav";
}

static void
hold_tts_thread(GTask *task, gpointer source, gpointer data,
                GCancellable *cancellable)
{
	(void)source;
	(void)data;
	(void)cancellable;

	g_mutex_lock(&tts_mu);

	while (!tts_go)
		g_cond_wait(&tts_cv, &tts_mu);

	g_mutex_unlock(&tts_mu);
	g_task_return_pointer(task, g_bytes_new_static("RIFF", 4),
	                      (GDestroyNotify)g_bytes_unref);
}

static void
hold_tts_async(LcTtsProvider *self, const gchar *text, const gchar *voice,
               GHashTable *options, GCancellable *cancellable,
               GAsyncReadyCallback callback, gpointer user_data)
{
	g_autoptr(GTask) task = NULL;

	(void)text;
	(void)voice;
	(void)options;

	g_mutex_lock(&tts_mu);
	tts_calls++;
	g_mutex_unlock(&tts_mu);
	task = g_task_new(self, cancellable, callback, user_data);
	g_task_run_in_thread(task, hold_tts_thread);
}

static GBytes *
hold_tts_finish(LcTtsProvider *self, GAsyncResult *result, GError **error)
{
	(void)self;
	return g_task_propagate_pointer(G_TASK(result), error);
}

static void
test_hold_tts_iface_init(LcTtsProviderInterface *iface)
{
	iface->get_name = hold_tts_name;
	iface->get_supported_voices = hold_tts_voices;
	iface->get_output_mime_type = hold_tts_mime;
	iface->synthesize_async = hold_tts_async;
	iface->synthesize_finish = hold_tts_finish;
}

static void
tts_release(void)
{
	g_mutex_lock(&tts_mu);
	tts_go = TRUE;
	g_cond_broadcast(&tts_cv);
	g_mutex_unlock(&tts_mu);
}

static gboolean
tts_was_asked(void)
{
	gboolean asked;

	g_mutex_lock(&tts_mu);
	asked = tts_calls > 0;
	g_mutex_unlock(&tts_mu);

	return asked;
}

static void
test_spoken_final_keeps_its_turn(void)
{
	Fx fx = { 0 };
	g_autoptr(TestHoldTts) hold = NULL;
	g_autofree gchar *body = NULL;
	g_autofree gchar *ffmpeg = NULL;
	g_autofree gchar *old_path = NULL;
	g_autofree gchar *path = NULL;

	g_mutex_lock(&tts_mu);
	tts_go = FALSE;
	tts_calls = 0;
	g_mutex_unlock(&tts_mu);
	fx_init_ex(&fx, "    reply_parts: live\n", NULL, NULL,
	           "audio:\n"
	           "  tts:\n"
	           "    enabled: true\n"
	           "    provider: hold\n",
	           "true\n", NULL);
	hold = g_object_new(TEST_TYPE_HOLD_TTS, NULL);
	lc_audio_manager_register_tts(lc_app_peek_audio_manager(fx.app),
	                              LC_TTS_PROVIDER(hold));
	ffmpeg = g_build_filename(fx.dir, "ffmpeg", NULL);
	/* The last argument is the output.  The one after -i is the input.
	 * Copying by position handed -y to cp. */
	g_assert_true(g_file_set_contents(ffmpeg,
		"#!/bin/sh\n"
		"prev=\n"
		"in=\n"
		"out=\n"
		"for a in \"$@\"; do\n"
		"  if [ \"$prev\" = \"-i\" ]; then in=$a; fi\n"
		"  prev=$a\n"
		"  out=$a\n"
		"done\n"
		"cp \"$in\" \"$out\"\n",
		-1, NULL));
	g_assert_cmpint(g_chmod(ffmpeg, 0700), ==, 0);
	old_path = g_strdup(g_getenv("PATH"));
	path = g_strdup_printf("%s:%s", fx.dir,
		old_path != NULL ? old_path : "/usr/bin");
	g_setenv("PATH", path, TRUE);
	body = g_strdup_printf(
		"echo x >> '%s/runs'\n"
		"n=$(grep -c '^x$' '%s/runs')\n"
		"if [ \"$n\" = 1 ]; then\n"
		"%s"
		"%s"
		"touch '%s/ended'\n"
		"exit 0\n"
		"fi\n"
		"%s",
		fx.dir, fx.dir,
		ASSIST_TOOL("One.", "t1"),
		ASSIST("Two.") RESULT("Two."),
		fx.dir,
		ASSIST("After.") RESULT("After."));
	write_script(fx.dir, body);
	say(&fx, "hello");
	WAIT_UNTIL(fx.sink->sent->len >= 1 && tts_was_asked() &&
	           flagged(&fx, "ended"));
	g_assert_cmpstr(sent_body(&fx, 0), ==, "One.");
	say(&fx, "again");
	/* The next turn's CLI has started: its run is no longer this one's. */
	WAIT_UNTIL(runs_ready(&fx, 2));
	g_assert_true(runs_ready(&fx, 2));
	tts_release();
	WAIT_UNTIL(count_body(&fx, "Two.") == 1 &&
	           count_body(&fx, "After.") == 1);
	g_assert_cmpuint(count_body(&fx, "One."), ==, 1);
	g_assert_cmpuint(count_body(&fx, "Two."), ==, 1);
	g_assert_cmpuint(count_body(&fx, "After."), ==, 1);
	g_assert_cmpstr(sent_body(&fx, 0), ==, "One.");
	g_assert_cmpstr(sent_body(&fx, 1), ==, "Two.");
	g_assert_cmpstr(sent_body(&fx, 2), ==, "After.");
	if (old_path != NULL)
		g_setenv("PATH", old_path, TRUE);
	fx_clear(&fx);
}

/* A slow send of a part, a turn of two runs, and the next turn already
 * started when that send finishes.  The first run sends nothing, so the
 * next turn's run is not a prefix of this one.  Each part once, in order. */
static void
test_slow_send_uses_the_turns_run(void)
{
	Fx fx = { 0 };
	g_autofree gchar *body = NULL;

	fx_init(&fx, "    reply_parts: live\n", NULL, "true\n");
	fx.sink->hold = TRUE;
	body = g_strdup_printf(
		"if printf '%%s' \"$prompt\" | grep -q "
		"'Please answer that question directly'; then\n"
		"%s"
		"%s"
		"touch '%s/ended'\n"
		"exit 0\n"
		"fi\n"
		"if [ -e '%s/turn2' ]; then\n"
		"touch '%s/at3'\n"
		"%s"
		"exit 0\n"
		"fi\n"
		"%s"
		"touch '%s/at'\n"
		"while [ ! -e '%s/go' ]; do sleep 0.05; done\n"
		"%s",
		ASSIST_TOOL("two", "t2"),
		ASSIST("three") RESULT("two\\nthree"),
		fx.dir,
		fx.dir, fx.dir,
		ASSIST("After.") RESULT("After."),
		ASSIST("No response requested."),
		fx.dir, fx.dir,
		RESULT("No response requested."));
	write_script(fx.dir, body);
	say(&fx, "hello");
	PUMP_UNTIL(flagged(&fx, "at") && fx.sink->sent->len == 0);
	g_test_expect_message("LibreClaw", G_LOG_LEVEL_WARNING,
	                      "*non-answer artifact*");
	touch_go(&fx);
	PUMP_UNTIL(flagged(&fx, "ended") && fx.sink->held != NULL);
	g_test_assert_expected_messages();
	g_assert_cmpstr(sent_body(&fx, 0), ==, "two");
	{
		g_autofree gchar *path = g_build_filename(fx.dir, "turn2", NULL);
		guint handler;
		GLogLevelFlags old;

		g_assert_true(g_file_set_contents(path, "", -1, NULL));
		/* The first turn's indicator is still up: its last part has
		 * not gone out.  That warning is the overlap, not this fault. */
		typing_overlap_warns = 0;
		handler = g_log_set_handler("LibreClaw",
			G_LOG_LEVEL_WARNING | G_LOG_FLAG_FATAL |
			G_LOG_FLAG_RECURSION,
			count_typing_overlap, NULL);
		old = g_log_set_always_fatal(G_LOG_FATAL_MASK);
		say(&fx, "again");
		PUMP_UNTIL(flagged(&fx, "at3"));
		release_held(fx.sink, TRUE);
		WAIT_UNTIL(count_body(&fx, "After.") == 1);
		g_log_set_always_fatal(old);
		g_log_remove_handler("LibreClaw", handler);
	}
	g_assert_cmpuint(count_body(&fx, "two"), ==, 1);
	g_assert_cmpuint(count_body(&fx, "three"), ==, 1);
	g_assert_cmpuint(count_body(&fx, "After."), ==, 1);
	g_assert_cmpstr(sent_body(&fx, 0), ==, "two");
	g_assert_cmpstr(sent_body(&fx, 1), ==, "three");
	g_assert_cmpstr(sent_body(&fx, 2), ==, "After.");
	fx_clear(&fx);
}

static gchar *unsent_warning;

static void
keep_unsent(const gchar *log_domain, GLogLevelFlags flags,
            const gchar *message, gpointer user_data)
{
	(void)user_data;

	if (message != NULL && strstr(message, "was not sent") != NULL) {
		g_free(unsent_warning);
		unsent_warning = g_strdup(message);
		return;
	}

	g_log_default_handler(log_domain, flags, message, NULL);
}

/* A failed final is not sent again, and the log does not say it will be. */
static void
test_failed_final_is_not_retried(void)
{
	Fx fx = { 0 };
	g_autofree gchar *body = NULL;
	guint handler;
	GLogLevelFlags old;

	fx_init(&fx, "    reply_parts: live\n", NULL, "true\n");
	fx.sink->hold = TRUE;
	body = g_strdup(ASSIST("Hello.") RESULT("Hello."));
	write_script(fx.dir, body);
	say(&fx, "hello");
	PUMP_UNTIL(fx.sink->held != NULL);
	g_assert_cmpstr(sent_body(&fx, 0), ==, "Hello.");
	unsent_warning = NULL;
	handler = g_log_set_handler("LibreClaw",
		G_LOG_LEVEL_WARNING | G_LOG_FLAG_FATAL | G_LOG_FLAG_RECURSION,
		keep_unsent, NULL);
	old = g_log_set_always_fatal(G_LOG_FATAL_MASK);
	release_held(fx.sink, FALSE);
	g_log_set_always_fatal(old);
	g_log_remove_handler("LibreClaw", handler);
	g_assert_nonnull(unsent_warning);
	g_assert_null(strstr(unsent_warning, "next part"));
	g_free(unsent_warning);
	unsent_warning = NULL;
	write_script(fx.dir, ASSIST("After.") RESULT("After."));
	say(&fx, "again");
	WAIT_UNTIL(count_body(&fx, "After.") == 1);
	g_assert_cmpuint(count_body(&fx, "Hello."), ==, 1);
	g_assert_cmpuint(count_body(&fx, "After."), ==, 1);
	fx_clear(&fx);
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
	g_test_add_func("/reply-parts/second-run-sends-its-part-once",
	                test_second_run_sends_its_part_once);
	g_test_add_func("/reply-parts/error-does-not-prefix-the-next-turn",
	                test_error_does_not_prefix_the_next_turn);
	g_test_add_func("/reply-parts/two-rooms-keep-their-parts",
	                test_two_rooms_keep_their_parts);
	g_test_add_func("/reply-parts/stop-does-not-drop-the-other-turn",
	                test_stop_does_not_drop_the_other_turn);
	g_test_add_func("/reply-parts/filter-plugin-sends-at-the-end",
	                test_filter_plugin_sends_at_the_end);
	g_test_add_func("/reply-parts/block-message-forces-end",
	                test_block_message_forces_end);
	g_test_add_func("/reply-parts/other-rule-keeps-live",
	                test_other_rule_keeps_live);
	g_test_add_func("/reply-parts/shared-engine-handler-forces-end",
	                test_shared_engine_handler_forces_end);
	g_test_add_func("/reply-parts/filter-loaded-mid-turn-holds-the-rest",
	                test_filter_loaded_mid_turn_holds_the_rest);
	g_test_add_func("/reply-parts/early-part-keeps-its-html",
	                test_early_part_keeps_its_html);
	g_test_add_func("/reply-parts/session-gone-stops-typing",
	                test_session_gone_stops_typing);
	g_test_add_func(
		"/reply-parts/last-message-keeps-mention-attachment-failure",
		test_last_message_keeps_mention_attachment_failure);
	g_test_add_func("/reply-parts/drop-does-not-stall-the-next-turn",
	                test_drop_does_not_stall_the_next_turn);
	g_test_add_func("/reply-parts/suppress-after-a-part-does-not-stall",
	                test_suppress_after_a_part_does_not_stall);
	g_test_add_func("/reply-parts/spoken-final-keeps-its-turn",
	                test_spoken_final_keeps_its_turn);
	g_test_add_func("/reply-parts/slow-send-uses-the-turns-run",
	                test_slow_send_uses_the_turns_run);
	g_test_add_func("/reply-parts/failed-final-is-not-retried",
	                test_failed_final_is_not_retried);

	return g_test_run();
}
