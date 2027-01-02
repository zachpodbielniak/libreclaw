/*
 * test-app-turns.c - What LcApp owes every turn: its usage recorded, its
 *                    token limit asked, its model kept (VENTURE #1001,
 *                    #1002)
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of libreclaw.
 *
 * A real embedded #LcApp on SQLite, a channel that keeps what is sent to
 * it, and a `claude` that is a shell script: it answers with the model it
 * was asked for and 150 tokens of usage, says nothing when the prompt
 * holds SILENT, and refuses on a usage limit while a file named "limited"
 * exists.  It writes a line per turn, "MODEL EFFORT", to a file named
 * "turns" as it starts, and does not answer while one named "hold" exists.
 */

#include <libreclaw.h>
#include "core/lc-app-private.h"
#include "cron/lc-cron-scheduler-private.h"
#include "util/lc-guarded-file.h"

#include <gio/gunixsocketaddress.h>
#include <glib/gstdio.h>
#include <json-glib/json-glib.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

/* Runs the loop until @done, or fails after twenty seconds. */
#define PUMP_UNTIL(done) \
	do { \
		gint64 deadline = g_get_monotonic_time() + 20 * G_USEC_PER_SEC; \
		while (!(done) && g_get_monotonic_time() < deadline) { \
			g_main_context_iteration(NULL, FALSE); \
			g_usleep(1000); \
		} \
		g_assert_true(done); \
	} while (0)

/* ── A channel that keeps what the app sends ─────────────────────── */

#define TEST_TYPE_SINK_CHANNEL (test_sink_channel_get_type())
G_DECLARE_FINAL_TYPE(TestSinkChannel, test_sink_channel, TEST,
                     SINK_CHANNEL, GObject)

struct _TestSinkChannel
{
	GObject    parent_instance;
	GPtrArray *sent;
	gboolean   typing;    /* what the last indicator said */
	gboolean   asked;     /* told to connect */
	gboolean   slow;      /* a connect waits in @connecting */
	GTask     *connecting;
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

static void
sink_set_typing(LcChannel *channel, const gchar *room_id, gboolean typing)
{
	(void)room_id;
	TEST_SINK_CHANNEL(channel)->typing = typing;
}

static gboolean
sink_task_finish(
	LcChannel     *channel,
	GAsyncResult  *result,
	GError       **error
){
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

	TEST_SINK_CHANNEL(channel)->asked = TRUE;
	if (TEST_SINK_CHANNEL(channel)->slow)
		TEST_SINK_CHANNEL(channel)->connecting = g_steal_pointer(&task);
	else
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

/* ── The app ─────────────────────────────────────────────────────── */

typedef struct {
	gchar           *dir;
	gchar           *config_path;
	LcApp           *app;
	TestSinkChannel *sink;
	const gchar *agent;	/* more lines of "agent:", or NULL */
	const gchar *session;	/* and of "session:" */
} Fx;

static void
write_script(const gchar *dir, const gchar *name, const gchar *variable,
             const gchar *body)
{
	g_autofree gchar *path = g_build_filename(dir, name, NULL);

	g_assert_true(g_file_set_contents(path, body, -1, NULL));
	g_assert_cmpint(g_chmod(path, 0700), ==, 0);
	g_setenv(variable, path, TRUE);
}

/* The whole config: @rest is what the test is about, "ai:" included. */
static void
write_config(Fx *fx, const gchar *rest)
{
	g_autofree gchar *config = g_strdup_printf(
		"agent:\n"
		"  name: turns\n"
		"  workspace: %s\n"
		"%s"
		"session:\n"
		"  persist_dir: %s/state\n"
		"  command_allowed_users: [\"someone\"]\n"
		"%s%s",
		fx->dir, fx->agent != NULL ? fx->agent : "", fx->dir,
		fx->session != NULL ? fx->session : "", rest);

	g_assert_true(g_file_set_contents(fx->config_path, config, -1, NULL));
}

/* The app, over whatever a previous one left in the store */
static void
fx_start(Fx *fx)
{
	g_autoptr(GError) error = NULL;

	fx->app = lc_app_new_embedded(fx->config_path, NULL, NULL);
	g_assert_true(lc_app_start_embedded(fx->app, &error));
	g_assert_no_error(error);
	g_assert_true(lc_channel_manager_register(
		lc_app_get_channel_manager(fx->app), LC_CHANNEL(fx->sink)));
}

static void
fx_init(Fx *fx, const gchar *rest)
{
	g_autofree gchar *claude = NULL;

	if (fx->dir == NULL)
		fx->dir = g_dir_make_tmp("lc-turns-XXXXXX", NULL);
	fx->config_path = g_build_filename(fx->dir, "config.yaml", NULL);

	claude = g_strdup_printf(
		"#!/bin/sh\n"
		"echo \"$* \" | tr '\\n' ' ' >> '%s/args'; echo >> '%s/args'\n"
		"model=\n"
		"effort=none\n"
		"while [ $# -gt 0 ]; do\n"
		"  case \"$1\" in\n"
		"    --model) model=\"$2\"; shift ;;\n"
		"    --effort) effort=\"$2\"; shift ;;\n"
		"    --system-prompt-file) cat \"$2\" >> '%s/system'; shift ;;\n"
		"  esac\n"
		"  shift\n"
		"done\n"
		"prompt=$(cat)\n"
		"echo \"$prompt\" >> '%s/prompts'\n"
		"echo \"$model $effort\" >> '%s/turns'\n"
		"while [ -e '%s/hold' ]; do sleep 0.05; done\n"
		"if [ -e '%s/limited' ]; then\n"
		"  echo 'API Error: Claude usage limit reached' >&2\n"
		"  exit 1\n"
		"fi\n"
		"text=\"answer from $model\"\n"
		"case \"$prompt\" in *SILENT*) text= ;; esac\n"
		"printf '{\"type\":\"result\",\"subtype\":\"success\","
		"\"is_error\":false,\"stop_reason\":\"end_turn\","
		"\"result\":\"%%s\",\"session_id\":\"sid\",%%s"
		"\"usage\":{\"input_tokens\":100,\"output_tokens\":50}}\\n' "
		"\"$text\" \"$(cat '%s/used' 2>/dev/null)\"\n",
		fx->dir, fx->dir, fx->dir, fx->dir, fx->dir, fx->dir, fx->dir,
		fx->dir);
	write_script(fx->dir, "claude", "CLAUDE_CODE_PATH", claude);
	write_config(fx, rest);

	fx->sink = g_object_new(TEST_TYPE_SINK_CHANNEL, NULL);
	fx_start(fx);
}

static void
fx_drop_app(Fx *fx)
{
	if (fx->app == NULL)
		return;
	lc_channel_manager_unregister(lc_app_get_channel_manager(fx->app),
	                              "sink");
	lc_app_stop_embedded(fx->app);
	g_clear_object(&fx->app);
}

static void
fx_clear(Fx *fx)
{
	g_autofree gchar *cmd = NULL;

	fx_drop_app(fx);
	g_clear_object(&fx->sink);
	cmd = g_strdup_printf("rm -rf '%s'", fx->dir);
	g_assert_cmpint(system(cmd), ==, 0);
	g_free(fx->config_path);
	g_free(fx->dir);
}

static void
say(Fx *fx, const gchar *room, const gchar *body)
{
	LcInboundMessage *msg = lc_inbound_message_new(
		"sink", "someone", "Someone", room, NULL, body, 0);

	g_signal_emit_by_name(fx->sink, "message-received", msg);
	lc_inbound_message_free(msg);
}

/* Says @body and returns the one message that answers it. */
static const gchar *
ask(Fx *fx, const gchar *room, const gchar *body)
{
	guint before = fx->sink->sent->len;

	say(fx, room, body);
	PUMP_UNTIL(fx->sink->sent->len > before);
	return g_ptr_array_index(fx->sink->sent, before);
}

static guint
count_lines(const gchar *dir, const gchar *name)
{
	g_autofree gchar *path = g_build_filename(dir, name, NULL);
	g_autofree gchar *text = NULL;
	guint n = 0;
	const gchar *p;

	if (!g_file_get_contents(path, &text, NULL, NULL))
		return 0;
	for (p = text; *p != '\0'; p++)
		n += (*p == '\n');
	return n;
}

/* The file named @name exists, or is gone. */
static void
flag(Fx *fx, const gchar *name, gboolean on)
{
	g_autofree gchar *path = g_build_filename(fx->dir, name, NULL);

	if (on)
		g_assert_true(g_file_set_contents(path, "", -1, NULL));
	else
		g_assert_cmpint(g_unlink(path), ==, 0);
}

static gboolean
flagged(Fx *fx, const gchar *name)
{
	g_autofree gchar *path = g_build_filename(fx->dir, name, NULL);

	return g_file_test(path, G_FILE_TEST_EXISTS);
}

/* Stops the app, which writes what is owed, and reads the rows back. */
static GPtrArray *
usage_rows(Fx *fx)
{
	g_autofree gchar *path = NULL;
	g_autoptr(LcDatabase) db = NULL;
	g_autoptr(GError) error = NULL;
	GPtrArray *rows;

	fx_drop_app(fx);
	path = g_build_filename(fx->dir, "state", "libreclaw.db", NULL);
	db = LC_DATABASE(lc_sqlite_database_new());
	g_assert_true(lc_database_open(db, path, &error));
	g_assert_no_error(error);
	rows = lc_database_query_token_usage(db, NULL, NULL, 0, 100, &error);
	g_assert_no_error(error);
	g_assert_nonnull(rows);
	lc_database_close(db);
	return rows;
}

#define FLAT_AI \
	"ai:\n" \
	"  provider: claude-code\n" \
	"  model: opus\n"

#define NAMED_AI \
	"ai:\n" \
	"  default: main\n" \
	"  providers:\n" \
	"    - name: main\n" \
	"      provider: claude-code\n" \
	"      model: opus\n" \
	"    - name: small\n" \
	"      provider: claude-code\n" \
	"      model: sonnet\n"

/* ── Usage ───────────────────────────────────────────────────────── */

static void
count_finished(LcSession *session, gpointer user_data)
{
	(void)session;
	(*(guint *)user_data)++;
}

static void
watch_session(LcSessionManager *manager, const gchar *key,
              LcSession *session, gpointer user_data)
{
	(void)manager;
	(void)key;
	g_signal_connect(session, "turn-finished",
	                 G_CALLBACK(count_finished), user_data);
}

/*
 * An answered turn and one that wrote nothing: one row each.  The second
 * was paid for like the first and used to leave no trace.
 */
static void
test_usage_of_a_silent_turn(void)
{
	Fx fx = { 0 };
	g_autoptr(GPtrArray) rows = NULL;
	guint finished = 0;

	fx_init(&fx, FLAT_AI);
	g_signal_connect(lc_app_get_session_manager(fx.app), "session-created",
	                 G_CALLBACK(watch_session), &finished);

	g_assert_cmpstr(ask(&fx, "room", "hello"), ==, "answer from opus");
	PUMP_UNTIL(finished == 1);
	say(&fx, "room", "SILENT please");
	PUMP_UNTIL(finished == 2);
	g_assert_cmpuint(fx.sink->sent->len, ==, 1);

	rows = usage_rows(&fx);
	g_assert_cmpuint(rows->len, ==, 2);
	fx_clear(&fx);
}

/*
 * The row names the model that answered, not the alias the agent is set
 * to (VENTURE #1082), and a price the operator gave the alias is still
 * the turn's price.  With none for the configured name, not even a
 * built-in one, the answering model's is.
 */
static void
test_usage_names_the_model_that_answered(void)
{
	static const struct {
		const gchar *configured;
		const gchar *priced;
	} cases[] = {
		{ "opus", "opus" },
		{ "house-model", "claude-opus-9" },
	};
	guint i;

	for (i = 0; i < G_N_ELEMENTS(cases); i++) {
		Fx fx = { 0 };
		g_autoptr(GPtrArray) rows = NULL;
		g_autofree gchar *used = NULL;
		g_autofree gchar *config = g_strdup_printf(
			"ai:\n"
			"  provider: claude-code\n"
			"  model: %s\n"
			"pricing:\n"
			"  models:\n"
			"    - model: \"%s\"\n"
			"      input_per_mtok: 1.0\n"
			"      output_per_mtok: 2.0\n", cases[i].configured,
			cases[i].priced);
		g_autofree gchar *answer = g_strconcat("answer from ",
			cases[i].configured, NULL);
		LcDbTokenUsage *row;
		guint finished = 0;

		fx_init(&fx, config);
		used = g_build_filename(fx.dir, "used", NULL);
		g_assert_true(g_file_set_contents(used,
			"\"modelUsage\":{\"claude-opus-9\":{\"outputTokens\":50}},",
			-1, NULL));
		g_signal_connect(lc_app_get_session_manager(fx.app),
		                 "session-created", G_CALLBACK(watch_session),
		                 &finished);

		g_assert_cmpstr(ask(&fx, "room", "hello"), ==, answer);
		PUMP_UNTIL(finished == 1);

		rows = usage_rows(&fx);
		g_assert_cmpuint(rows->len, ==, 1);
		row = g_ptr_array_index(rows, 0);
		g_assert_cmpstr(row->model, ==, "claude-opus-9");
		g_assert_cmpint(row->cost_usd_micros, ==, 200);
		fx_clear(&fx);
	}
}

/* The app's store, on a connection of the test's own */
static LcDatabase *
open_store(Fx *fx)
{
	g_autofree gchar *path = g_build_filename(fx->dir, "state",
	                                          "libreclaw.db", NULL);
	LcDatabase *db = LC_DATABASE(lc_sqlite_database_new());
	g_autoptr(GError) error = NULL;

	g_assert_true(lc_database_open(db, path, &error));
	g_assert_no_error(error);
	return db;
}

/* Does the store name the conversation of a session of @channel's? */
static gboolean
store_has_conversation(LcDatabase *db, const gchar *channel)
{
	g_autoptr(GError) error = NULL;
	g_autoptr(GPtrArray) rows = lc_database_load_sessions(db, &error);
	guint i;

	g_assert_no_error(error);
	for (i = 0; rows != NULL && i < rows->len; i++) {
		LcDbSession *row = g_ptr_array_index(rows, i);

		if (g_str_has_prefix(row->session_key, channel) &&
		    g_strcmp0(row->ai_session_id, "sid") == 0)
			return TRUE;
	}
	return FALSE;
}

/*
 * Every answered turn is written down as it ends, not at the next chat
 * reply or a clean stop: a cron job's, and one that said nothing.  Read
 * while the app runs, which is what a kill would leave.
 */
static void
test_turns_are_saved_as_they_end(void)
{
	Fx fx = { 0 };
	g_autoptr(LcDatabase) db = NULL;

	fx_init(&fx, FLAT_AI
		"cron:\n"
		"  - name: tick\n"
		"    interval_seconds: 1\n"
		"    payload_kind: ai_prompt\n"
		"    prompt: hello\n");
	db = open_store(&fx);
	PUMP_UNTIL(store_has_conversation(db, "cron"));

	say(&fx, "room", "SILENT");
	PUMP_UNTIL(store_has_conversation(db, "sink"));
	lc_database_close(db);
	fx_clear(&fx);
}

/*
 * A waiting message whose text was kept is given to the CLI as itself,
 * once.  No conversation id does not throw that text away, and one that
 * already has a conversation is not resumed as "continue": the turn had
 * not started.  A row an older version wrote (the preview, no started
 * flag) is not invented.  The room is asked to send that one again.
 */
static void
test_restart_asks_for_a_lost_message(void)
{
	Fx fx = { 0 };
	g_autoptr(LcDatabase) db = NULL;
	g_autoptr(LcMessageTracker) tracker = NULL;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *prompts = NULL;
	g_autofree gchar *args = NULL;
	g_autofree gchar *prompts_path = NULL;
	g_autofree gchar *args_path = NULL;
	const gchar *p;
	guint i;
	guint asked = 0;
	guint answered = 0;
	guint resumes = 0;

	fx_init(&fx, FLAT_AI);
	fx_drop_app(&fx);

	db = open_store(&fx);
	g_assert_true(lc_database_save_message(db, "msg-9-1",
		"old", "sid", "sink", "old-room", "someone",
		"old-fence-preview", 1, &error));
	g_assert_no_error(error);
	tracker = lc_message_tracker_new(fx.dir);
	lc_message_tracker_set_database(tracker, db);
	/* Known facts: a row add() left behind asks again instead of running. */
	g_free(lc_message_tracker_add_turn(tracker, "lost", NULL, "sink",
	        "lost-room", "someone", "please water the plants", TRUE,
	        FALSE, NULL, NULL, NULL, NULL, NULL));
	g_free(lc_message_tracker_add_turn(tracker, "kept", "sid", "sink",
	        "kept-room", "someone", "and the garden", TRUE,
	        FALSE, NULL, NULL, NULL, NULL, NULL));

	fx_start(&fx);
	PUMP_UNTIL(fx.sink->sent->len == 3);
	for (i = 0; i < fx.sink->sent->len; i++) {
		const gchar *body = g_ptr_array_index(fx.sink->sent, i);

		if (strstr(body, "send it again") != NULL) {
			g_assert_nonnull(strstr(body, "old-fence-preview"));
			g_assert_null(strstr(body, "please water the plants"));
			g_assert_null(strstr(body, "and the garden"));
			asked++;
		} else {
			g_assert_true(g_str_has_prefix(body, "answer from "));
			answered++;
		}
	}
	g_assert_cmpuint(asked, ==, 1);
	g_assert_cmpuint(answered, ==, 2);
	g_assert_cmpuint(count_lines(fx.dir, "turns"), ==, 2);

	prompts_path = g_build_filename(fx.dir, "prompts", NULL);
	args_path = g_build_filename(fx.dir, "args", NULL);
	g_assert_true(g_file_get_contents(prompts_path, &prompts, NULL, NULL));
	g_assert_true(g_file_get_contents(args_path, &args, NULL, NULL));
	g_assert_nonnull(strstr(prompts, "please water the plants"));
	g_assert_nonnull(strstr(prompts, "and the garden"));
	g_assert_null(strstr(prompts, "old-fence-preview"));
	for (p = args; (p = strstr(p, "--resume=sid")) != NULL; p++)
		resumes++;
	g_assert_cmpuint(resumes, ==, 1);
	g_assert_cmpuint(count_lines(fx.dir, "args"), ==, 2);

	/* None of the three is in flight any more */
	fx_drop_app(&fx);
	g_clear_object(&tracker);
	tracker = lc_message_tracker_new(fx.dir);
	lc_message_tracker_set_database(tracker, db);
	g_assert_true(lc_message_tracker_load(tracker, NULL));
	g_assert_cmpuint(lc_message_tracker_get_count(tracker), ==, 0);
	lc_database_close(db);
	fx_clear(&fx);
}

/* Asks @body and says whether @cli was given @id to go on in. */
static void
assert_goes_on(Fx *fx, const gchar *body, const gchar *cli, const gchar *id)
{
	g_autofree gchar *path = g_build_filename(fx->dir, cli, NULL);
	g_autofree gchar *want = g_strdup_printf("--resume=%s ", id);
	g_autofree gchar *text = NULL;

	(void)g_unlink(path);
	g_assert_nonnull(strstr(ask(fx, "room", body), "answer from"));
	g_assert_true(g_file_get_contents(path, &text, NULL, NULL));
	if (id != NULL)
		g_assert_nonnull(strstr(text, want));
	else
		g_assert_null(strstr(text, "--resume"));
	/* The first try was the right one. */
	g_assert_cmpuint(count_lines(fx->dir, cli), ==, 1);
}

static void
restart(Fx *fx, const gchar *rest)
{
	fx_drop_app(fx);
	write_config(fx, rest);
	/* Channels connect when the store has been read. */
	fx->sink->asked = FALSE;
	fx_start(fx);
	PUMP_UNTIL(fx->sink->asked);
}

/*
 * Each CLI goes on in its own conversation over restarts: when the first
 * message after one asks for another CLI, once or for good, and when the
 * configuration names another.  The stored id went to whichever CLI came
 * first, which failed on it, and the agent's own conversation was lost.
 */
static void
test_conversations_stay_with_their_cli(void)
{
	static const gchar claude[] =
		"ai:\n  default: main\n  providers:\n"
		"    - {name: main, provider: claude-code, model: opus}\n"
		"    - {name: other, provider: grok-build, model: grok-4.7}\n";
	static const gchar grok[] =
		"ai:\n  default: other\n  providers:\n"
		"    - {name: main, provider: claude-code, model: opus}\n"
		"    - {name: other, provider: grok-build, model: grok-4.7}\n";
	Fx fx = { 0 };
	g_autofree gchar *script = NULL;

	fx_init(&fx, claude);
	script = g_strdup_printf(
		"#!/bin/sh\n"
		"echo \"$* \" | tr '\\n' ' ' >> '%s/grok-args'\n"
		"echo >> '%s/grok-args'\n"
		"case \"$*\" in *=sid*) echo 'words of its own' >&2; exit 1 ;; esac\n"
		"echo '{\"type\":\"result\",\"result\":\"answer from grok\","
		"\"text\":\"answer from grok\",\"stopReason\":\"EndTurn\","
		"\"sessionId\":\"gid\"}'\n", fx.dir, fx.dir);
	write_script(fx.dir, "grok", "GROK_PATH", script);

	assert_goes_on(&fx, "one", "args", NULL);
	restart(&fx, claude);
	assert_goes_on(&fx, "$OVERRIDE(model=other) two", "grok-args", NULL);
	assert_goes_on(&fx, "three", "args", "sid");

	restart(&fx, claude);
	assert_goes_on(&fx, "$OVERRIDE(model=other) four", "grok-args", "gid");
	restart(&fx, claude);
	assert_goes_on(&fx, "five", "args", "sid");

	/* !swap_model needs a session that is live. */
	(void)ask(&fx, "room", "!swap_model other");
	assert_goes_on(&fx, "six", "grok-args", "gid");
	(void)ask(&fx, "room", "!swap_model main");
	assert_goes_on(&fx, "seven", "args", "sid");

	restart(&fx, grok);
	assert_goes_on(&fx, "eight", "grok-args", "gid");
	restart(&fx, claude);
	assert_goes_on(&fx, "nine", "args", "sid");
	g_unsetenv("GROK_PATH");
	fx_clear(&fx);
}

/* A channel that connects once the app has gone tells nobody */
static void
test_connected_after_the_app(void)
{
	Fx fx = { 0 };
	g_autoptr(GTask) connecting = NULL;
	gpointer alive;

	fx_init(&fx, FLAT_AI);
	fx_drop_app(&fx);

	fx.sink->slow = TRUE;
	fx_start(&fx);
	PUMP_UNTIL(fx.sink->connecting != NULL);
	connecting = g_steal_pointer(&fx.sink->connecting);

	alive = fx.app;
	g_object_add_weak_pointer(G_OBJECT(fx.app), &alive);
	fx_drop_app(&fx);
	g_assert_null(alive);

	g_task_return_boolean(connecting, TRUE);
	PUMP_UNTIL(g_task_get_completed(connecting));
	while (g_main_context_iteration(NULL, FALSE))
		;
	fx_clear(&fx);
}

/*
 * A `codex` of its own: `exec` ends each turn on the thread's running
 * total, 1000 tokens more in and 100 more out every time; app-server names
 * 30 and 7 and then fails the turn.  Turns are counted in a file, so the
 * total outlives the app like a real thread's.
 */
static void
write_codex(const gchar *dir)
{
	g_autofree gchar *body = g_strdup_printf(
		"#!/bin/sh\n"
		"case \" $* \" in *\" app-server \"*)\n"
		"  read -r l; echo '{\"id\":1,\"result\":{}}'\n"
		"  read -r l; read -r l\n"
		"  echo '{\"id\":2,\"result\":{\"thread\":{\"id\":\"thr\",\"items\":[]}}}'\n"
		"  read -r l\n"
		"  echo '{\"id\":3,\"result\":{\"turn\":{\"id\":\"t\",\"items\":[],"
		"\"status\":\"inProgress\"}}}'\n"
		"  echo '{\"method\":\"thread/tokenUsage/updated\",\"params\":{"
		"\"threadId\":\"thr\",\"turnId\":\"t\",\"tokenUsage\":{\"last\":{"
		"\"inputTokens\":30,\"outputTokens\":7}}}}'\n"
		"  echo '{\"method\":\"turn/completed\",\"params\":{\"threadId\":\"thr\","
		"\"turn\":{\"id\":\"t\",\"items\":[],\"status\":\"failed\","
		"\"error\":{\"message\":\"it broke\"}}}}'\n"
		"  exit 0 ;;\n"
		"esac\n"
		"cat > /dev/null\n"
		"echo \"$*\" > '%s/argv'\n"
		"echo x >> '%s/codex-turns'\n"
		"n=$(wc -l < '%s/codex-turns')\n"
		"echo '{\"type\":\"thread.started\",\"thread_id\":\"thr\"}'\n"
		"echo '{\"type\":\"turn.started\"}'\n"
		"echo '{\"type\":\"item.completed\",\"item\":{\"id\":\"i\","
		"\"type\":\"agent_message\",\"text\":\"done\"}}'\n"
		"echo '{\"type\":\"turn.completed\",\"usage\":{\"input_tokens\":'"
		"$((n * 1000))',\"output_tokens\":'$((n * 100))'}}'\n",
		dir, dir, dir);

	write_script(dir, "codex", "CODEX_PATH", body);
}

/*
 * ai.confine_tools: the agent can write its workspace, this process can
 * read the whole account.  A link it leaves where a persona file or the
 * heartbeat file is read, brings it nothing.  Without confine_tools the
 * link is the operator's and is read (@data is NULL then).
 */
static void
test_linked_workspace_files(gconstpointer data)
{
	Fx fx = { 0 };
	g_autofree gchar *secret = NULL;
	g_autofree gchar *soul = NULL;
	g_autofree gchar *beat = NULL;
	g_autofree gchar *system_path = NULL;
	g_autofree gchar *prompts_path = NULL;
	g_autofree gchar *system_text = NULL;
	g_autofree gchar *prompts = NULL;
	g_autofree gchar *rules = NULL;
	GLogLevelFlags fatal;
	g_autofree gchar *outside = g_dir_make_tmp("lc-outside-XXXXXX", NULL);
	guint i;

	fx.dir = g_dir_make_tmp("lc-turns-XXXXXX", NULL);
	secret = g_build_filename(outside, "secret", NULL);
	soul = g_build_filename(fx.dir, "SOUL.org", NULL);
	beat = g_build_filename(fx.dir, "HEARTBEAT.md", NULL);
	g_assert_true(g_file_set_contents(secret, "host-secret", -1, NULL));
	g_assert_cmpint(symlink(secret, soul), ==, 0);
	g_assert_cmpint(symlink(secret, beat), ==, 0);
	rules = g_build_filename(fx.dir, "AGENTS.org", NULL);
	g_assert_true(g_file_set_contents(rules, "my own rules", -1, NULL));
	fx.agent = "  identity_files: [SOUL.org, AGENTS.org]\n";
	/* The refusal warns, on purpose. */
	fatal = g_log_set_always_fatal(
		(GLogLevelFlags)(G_LOG_FATAL_MASK | G_LOG_LEVEL_CRITICAL));
	fx_init(&fx, data);
	/* As a channel would find it: the store has been read. */
	PUMP_UNTIL(fx.sink->asked);
	system_path = g_build_filename(fx.dir, "system", NULL);
	prompts_path = g_build_filename(fx.dir, "prompts", NULL);

	lc_app_test_heartbeat(fx.app);
	/* Long enough for the file to be read and the turn to have begun. */
	for (i = 0; i < 40; i++) {
		g_usleep(10000);
		while (g_main_context_iteration(NULL, FALSE))
			;
	}
	g_assert_cmpstr(ask(&fx, "room", "hello"), ==, "answer from opus");

	g_assert_true(g_file_get_contents(system_path, &system_text, NULL, NULL));
	g_assert_true(g_file_get_contents(prompts_path, &prompts, NULL, NULL));
	g_assert_nonnull(strstr(prompts, "hello"));
	if (strstr(data, "confine_tools") != NULL) {
		g_assert_null(strstr(system_text, "host-secret"));
		g_assert_null(strstr(prompts, "host-secret"));
		g_assert_true(lc_guarded_covers(soul));
	} else {
		g_assert_nonnull(strstr(system_text, "host-secret"));
		g_assert_nonnull(strstr(prompts, "host-secret"));
		g_assert_false(lc_guarded_covers(soul));
	}
	g_assert_nonnull(strstr(system_text, "my own rules"));
	fx_clear(&fx);
	g_log_set_always_fatal(fatal);
	/* The app is gone, and its hold on the directory with it. */
	g_assert_false(lc_guarded_covers(soul));
	g_unlink(secret);
	g_rmdir(outside);
}

#define CODEX_AI \
	"ai:\n" \
	"  provider: codex-cli\n" \
	"  model: gpt-6-astra\n"

/*
 * A codex thread that goes on after a restart: its first turn there is
 * booked as what it used, not as nothing and not as the thread's total.
 * The first run is a process of its own, or its memory would answer.
 */
static void
test_codex_usage_after_a_restart(void)
{
	const gchar *dir = g_getenv("LC_TEST_CODEX_DIR");
	Fx fx = { 0 };
	g_autoptr(GPtrArray) rows = NULL;
	guint i;

	if (g_test_subprocess()) {
		fx.dir = g_strdup(dir);
		fx.config_path = g_build_filename(dir, "config.yaml", NULL);
		fx.sink = g_object_new(TEST_TYPE_SINK_CHANNEL, NULL);
		fx_start(&fx);
		g_assert_cmpstr(ask(&fx, "room", "hello"), ==, "done");
		fx_drop_app(&fx);
		g_clear_object(&fx.sink);
		g_free(fx.config_path);
		g_free(fx.dir);
		return;
	}

	fx.dir = g_dir_make_tmp("lc-turns-XXXXXX", NULL);
	fx.config_path = g_build_filename(fx.dir, "config.yaml", NULL);
	write_codex(fx.dir);
	write_config(&fx, CODEX_AI);
	g_setenv("LC_TEST_CODEX_DIR", fx.dir, TRUE);
	g_test_trap_subprocess(NULL, 0, G_TEST_SUBPROCESS_DEFAULT);
	g_test_trap_assert_passed();
	g_unsetenv("LC_TEST_CODEX_DIR");

	fx.sink = g_object_new(TEST_TYPE_SINK_CHANNEL, NULL);
	fx_start(&fx);
	/* As a channel would find it: the store has been read. */
	PUMP_UNTIL(fx.sink->asked);
	g_assert_cmpstr(ask(&fx, "room", "and again"), ==, "done");
	{
		g_autofree gchar *path = g_build_filename(fx.dir, "argv", NULL);
		g_autofree gchar *text = NULL;

		/* The conversation went on: the store's id reached codex. */
		g_assert_true(g_file_get_contents(path, &text, NULL, NULL));
		g_assert_nonnull(strstr(text, "resume"));
		g_assert_nonnull(strstr(text, "thr"));
	}

	rows = usage_rows(&fx);
	g_assert_cmpuint(rows->len, ==, 2);
	for (i = 0; i < rows->len; i++) {
		LcDbTokenUsage *row = g_ptr_array_index(rows, i);

		g_assert_cmpint(row->input_tokens, ==, 1000);
		g_assert_cmpint(row->output_tokens, ==, 100);
	}
	fx_clear(&fx);
}

/* A turn that failed after it had spent is booked with what it spent. */
static void
test_usage_of_a_failed_turn(void)
{
	Fx fx = { 0 };
	g_autoptr(GPtrArray) rows = NULL;
	LcDbTokenUsage *row;

	fx.dir = g_dir_make_tmp("lc-turns-XXXXXX", NULL);
	fx.config_path = g_build_filename(fx.dir, "config.yaml", NULL);
	write_codex(fx.dir);
	write_config(&fx, CODEX_AI "  codex:\n    transport: app-server\n");
	fx.sink = g_object_new(TEST_TYPE_SINK_CHANNEL, NULL);
	fx_start(&fx);
	g_assert_true(g_str_has_prefix(ask(&fx, "room", "hello"), "Error: "));

	rows = usage_rows(&fx);
	g_assert_cmpuint(rows->len, ==, 1);
	row = g_ptr_array_index(rows, 0);
	g_assert_cmpint(row->input_tokens, ==, 30);
	g_assert_cmpint(row->output_tokens, ==, 7);
	g_assert_cmpstr(row->provider, ==, "codex-cli");
	fx_clear(&fx);
}

/* A cron job's prompt spends tokens too, under the channel "cron". */
static void
test_usage_of_a_cron_turn(void)
{
	Fx fx = { 0 };
	g_autoptr(GPtrArray) rows = NULL;
	LcDbTokenUsage *row;
	guint finished = 0;

	fx_init(&fx, FLAT_AI
		"cron:\n"
		"  - name: check\n"
		"    interval_seconds: 1\n"
		"    payload_kind: ai_prompt\n"
		"    prompt: look around\n");
	g_signal_connect(lc_app_get_session_manager(fx.app), "session-created",
	                 G_CALLBACK(watch_session), &finished);
	PUMP_UNTIL(finished >= 1);

	rows = usage_rows(&fx);
	g_assert_cmpuint(rows->len, >=, 1);
	row = g_ptr_array_index(rows, 0);
	g_assert_cmpstr(row->channel, ==, "cron");
	g_assert_cmpint(row->input_tokens, ==, 100);
	g_assert_cmpint(row->output_tokens, ==, 50);
	fx_clear(&fx);
}

/*
 * A cron job that names no model, a webhook's prompt and a message of the
 * API run on the provider the config names.  Their sessions are made with
 * a Claude Code client, and nothing put the default on them.
 */
static void
test_a_turn_without_a_model_uses_the_default(void)
{
	Fx fx = { 0 };
	g_autoptr(GPtrArray) rows = NULL;
	LcDbTokenUsage *row;
	LcSession *session;
	guint finished = 0;

	fx.dir = g_dir_make_tmp("lc-turns-XXXXXX", NULL);
	write_codex(fx.dir);
	fx_init(&fx, CODEX_AI
		"cron:\n"
		"  - name: check\n"
		"    interval_seconds: 1\n"
		"    payload_kind: ai_prompt\n"
		"    prompt: look around\n");
	g_signal_connect(lc_app_get_session_manager(fx.app), "session-created",
	                 G_CALLBACK(watch_session), &finished);
	PUMP_UNTIL(finished >= 1);

	/* As the API and the dashboard make one. */
	session = lc_session_manager_get_or_create(
		lc_app_get_session_manager(fx.app), "api:room");
	g_assert_nonnull(session);
	g_assert_true(AI_IS_CODEX_CLI_CLIENT(lc_session_get_ai_client(session)));

	rows = usage_rows(&fx);
	g_assert_cmpuint(rows->len, >=, 1);
	row = g_ptr_array_index(rows, 0);
	g_assert_cmpstr(row->channel, ==, "cron");
	g_assert_cmpstr(row->provider, ==, "codex-cli");
	g_assert_false(flagged(&fx, "turns"));
	fx_clear(&fx);
}

/*
 * A message one channel brings while another still connects is new, and is
 * answered once.  It was taken for one the last run had left: its sender
 * was asked to send it again, and it was forgotten if the agent restarted.
 */
static void
test_a_message_while_connecting_is_new(void)
{
	Fx fx = { 0 };
	g_autoptr(GTask) connecting = NULL;

	fx_init(&fx, FLAT_AI
		"channels:\n  sink:\n    track_messages: true\n");
	fx_drop_app(&fx);
	flag(&fx, "hold", TRUE);
	fx.sink->slow = TRUE;
	fx_start(&fx);
	PUMP_UNTIL(fx.sink->connecting != NULL);
	connecting = g_steal_pointer(&fx.sink->connecting);

	say(&fx, "room", "hello");
	PUMP_UNTIL(count_lines(fx.dir, "turns") == 1);
	g_task_return_boolean(connecting, TRUE);
	PUMP_UNTIL(g_task_get_completed(connecting));

	flag(&fx, "hold", FALSE);
	PUMP_UNTIL(fx.sink->sent->len >= 1);
	g_assert_cmpstr(g_ptr_array_index(fx.sink->sent, 0), ==,
	                "answer from opus");
	g_assert_cmpstr(ask(&fx, "room", "again"), ==, "answer from opus");
	g_assert_cmpuint(count_lines(fx.dir, "turns"), ==, 2);
	fx_clear(&fx);
}

/* ── cost_budget ─────────────────────────────────────────────────── */

/*
 * A room past its daily limit runs no turn: the CLI is not started and
 * the room is told why.  Another room is not affected.  Raising the limit
 * in the file lets the room go on, and does not forget what it used.
 */
static void
test_budget_refuses_a_turn(void)
{
	Fx fx = { 0 };
	LcCostBudget *budget;
	const gchar *answer;

	fx_init(&fx, FLAT_AI
		"cost_budget:\n"
		"  sink:\n"
		"    rooms:\n"
		"      \"small\":\n"
		"        daily_limit_tokens: 100\n");
	budget = lc_app_get_cost_budget(fx.app);

	g_assert_cmpstr(ask(&fx, "small", "one"), ==, "answer from opus");
	g_assert_cmpint(lc_cost_budget_get_used(budget, "sink", "small"), ==,
	                150);

	answer = ask(&fx, "small", "two");
	g_assert_nonnull(strstr(answer, "daily token limit"));
	g_assert_cmpint(lc_cost_budget_get_used(budget, "sink", "small"), ==,
	                150);
	g_assert_cmpstr(ask(&fx, "large", "three"), ==, "answer from opus");

	write_config(&fx, FLAT_AI
		"cost_budget:\n"
		"  sink:\n"
		"    rooms:\n"
		"      \"small\":\n"
		"        daily_limit_tokens: 1000\n");
	PUMP_UNTIL(lc_cost_budget_get_remaining(budget, "sink", "small") > 0);
	g_assert_cmpint(lc_cost_budget_get_remaining(budget, "sink", "small"),
	                ==, 850);
	g_assert_cmpstr(ask(&fx, "small", "four"), ==, "answer from opus");
	fx_clear(&fx);
}

/* ── A reload ────────────────────────────────────────────────────── */

/*
 * lc_config_reload() is what the API's reload calls: what it read is in
 * force when it returns, and not only in the config object.
 */
static void
test_reload_is_applied_whoever_asked(void)
{
	Fx fx = { 0 };
	g_autoptr(GError) error = NULL;
	LcCostBudget *budget;

	fx_init(&fx, FLAT_AI
		"cost_budget:\n"
		"  sink:\n"
		"    rooms:\n"
		"      \"small\":\n"
		"        daily_limit_tokens: 100\n");
	budget = lc_app_get_cost_budget(fx.app);
	g_assert_cmpint(lc_cost_budget_get_remaining(budget, "sink", "small"),
	                ==, 100);

	write_config(&fx, FLAT_AI
		"cost_budget:\n"
		"  sink:\n"
		"    rooms:\n"
		"      \"small\":\n"
		"        daily_limit_tokens: 1000\n");
	g_assert_true(lc_config_reload(lc_app_get_config(fx.app), &error));
	g_assert_no_error(error);
	g_assert_cmpint(lc_cost_budget_get_remaining(budget, "sink", "small"),
	                ==, 1000);
	fx_clear(&fx);
}

/*
 * Hooks reach a conversation that is already open, one whose turn is
 * running included: that turn ends as it began, and the next has them.
 */
static void
test_reload_reaches_open_sessions(void)
{
	Fx fx = { 0 };

	fx_init(&fx, NAMED_AI);
	flag(&fx, "hold", TRUE);
	say(&fx, "room", "one");
	PUMP_UNTIL(count_lines(fx.dir, "turns") == 1);

	write_config(&fx, NAMED_AI
		"hooks:\n"
		"  enabled: true\n"
		"  pre_prompt:\n"
		"    - 'touch \"$(dirname \"$CLAUDE_CODE_PATH\")/hooked\"'\n");
	g_assert_true(lc_config_reload(lc_app_get_config(fx.app), NULL));
	flag(&fx, "hold", FALSE);
	PUMP_UNTIL(fx.sink->sent->len == 1);
	g_assert_false(flagged(&fx, "hooked"));

	g_assert_cmpstr(ask(&fx, "room", "two"), ==, "answer from opus");
	g_assert_true(flagged(&fx, "hooked"));
	fx_clear(&fx);
}

/* ── !swap_model ─────────────────────────────────────────────────── */

/*
 * The model somebody chose stays for the messages after it, though the
 * configured default is put back on every one of them; naming the default
 * goes back to it.
 */
static void
test_swap_model_stays(void)
{
	Fx fx = { 0 };

	fx_init(&fx, NAMED_AI);
	g_assert_cmpstr(ask(&fx, "room", "one"), ==, "answer from opus");
	g_assert_nonnull(strstr(ask(&fx, "room", "!swap_model small"),
	                        "changed to 'small'"));
	g_assert_cmpstr(ask(&fx, "room", "two"), ==, "answer from sonnet");
	g_assert_cmpstr(ask(&fx, "room", "three"), ==, "answer from sonnet");

	/* This room's, nobody else's. */
	g_assert_cmpstr(ask(&fx, "other", "four"), ==, "answer from opus");

	ask(&fx, "room", "!swap_model main");
	g_assert_cmpstr(ask(&fx, "room", "five"), ==, "answer from opus");
	fx_clear(&fx);
}

/*
 * A podomation rule's set_model is the session's as !swap_model is, over
 * the flat form of the ai section too: the configured model at the start
 * of the next turn does not undo it.
 */
static void
test_pod_set_model_stays(void)
{
	Fx fx = { 0 };

	fx_init(&fx, FLAT_AI
		"podomation:\n"
		"  enabled: \"true\"\n"
		"  dsl: |\n"
		"    pod lc = lc_event->new();\n"
		"    lc->on_message where event->body == \"small\"\n"
		"        => lc_event->set_model(\"sink:room:someone\", "
		"\"sonnet\");\n");
	g_assert_cmpstr(ask(&fx, "room", "one"), ==, "answer from opus");
	g_assert_cmpstr(ask(&fx, "room", "small"), ==, "answer from sonnet");
	g_assert_cmpstr(ask(&fx, "room", "$OVERRIDE(model=haiku) two"), ==,
	                "answer from haiku");
	g_assert_cmpstr(ask(&fx, "room", "three"), ==, "answer from sonnet");
	fx_clear(&fx);
}

/* Whether the channel was given exactly @body, waiting for it. */
static gboolean
was_sent(Fx *fx, const gchar *body)
{
	return g_ptr_array_find_with_equal_func(fx->sink->sent, body,
	                                        g_str_equal, NULL);
}

/*
 * What podomation is told of the app's own signals, with what
 * docs/podomation.org says each event carries.  Each callback is matched
 * to its signal by hand and nothing else checks the pair.
 */
static void
test_pod_events_carry_their_data(void)
{
	Fx fx = { 0 };
	g_autoptr(GError) failure = g_error_new_literal(LC_ERROR,
		LC_ERROR_CHANNEL_SEND, "the line is down");
	g_autofree gchar *reloaded = NULL;

#define SEND(event, text) \
	"    lc->" event "\n" \
	"        => lc_event->send_message(\"sink\", \"room\", \"" text "\");\n"
	fx_init(&fx, FLAT_AI
		"cron:\n"
		"  - name: tick\n"
		"    interval_seconds: 1\n"
		"    command: 'true'\n"
		"cost_budget:\n"
		"  sink:\n"
		"    daily_limit_tokens: 100\n"
		"podomation:\n"
		"  enabled: \"true\"\n"
		"  dsl: |\n"
		"    pod lc = lc_event->new();\n"
		SEND("on_cron_fired", "{event->payload_kind} {event->job_name}")
		SEND("on_channel_error", "{event->channel_id}: {event->error}")
		SEND("on_config_reloaded", "read {event->config_path}")
		SEND("on_budget_exceeded",
		     "{event->channel} used {event->consumed}/{event->limit}"));
#undef SEND
	PUMP_UNTIL(was_sent(&fx, "shell_command tick"));

	g_signal_emit_by_name(fx.sink, "error", failure);
	PUMP_UNTIL(was_sent(&fx, "sink: the line is down"));

	/* A turn is 150 tokens */
	say(&fx, "room", "one");
	PUMP_UNTIL(was_sent(&fx, "sink used 150/100"));

	reloaded = g_strconcat("read ", fx.config_path, NULL);
	g_assert_true(lc_config_reload(lc_app_get_config(fx.app), NULL));
	PUMP_UNTIL(was_sent(&fx, reloaded));
	fx_clear(&fx);
}

/* ── Podomation verdicts ─────────────────────────────────────────── */

#define VERDICTS(rules) \
	FLAT_AI \
	"channels:\n" \
	"  sink:\n" \
	"    track_messages: true\n" \
	"podomation:\n" \
	"  enabled: \"true\"\n" \
	"  dsl: |\n" \
	"    pod lc = lc_event->new();\n" \
	rules

static guint
tracked(Fx *fx)
{
	return lc_message_tracker_get_count(lc_app_peek_message_tracker(fx->app));
}

/* A blocked message starts no turn and leaves nothing behind. */
static void
test_pod_blocks_inbound(void)
{
	Fx fx = { 0 };
	g_autofree gchar *path = NULL;
	g_autofree gchar *prompts = NULL;

	fx_init(&fx, VERDICTS(
		"    lc->on_message where event->body == \"forbidden\"\n"
		"        => lc_event->block_message(\"no\");\n"));
	say(&fx, "room", "forbidden");
	g_assert_false(fx.sink->typing);
	g_assert_cmpuint(tracked(&fx), ==, 0);
	g_assert_cmpstr(ask(&fx, "room", "fine"), ==, "answer from opus");
	g_assert_cmpuint(count_lines(fx.dir, "turns"), ==, 1);
	g_assert_cmpuint(fx.sink->sent->len, ==, 1);
	path = g_build_filename(fx.dir, "prompts", NULL);
	g_assert_true(g_file_get_contents(path, &prompts, NULL, NULL));
	g_assert_null(strstr(prompts, "forbidden"));
	fx_clear(&fx);
}

/* A blocked reply is not sent, and the typing indicator stops. */
static void
test_pod_blocks_reply(void)
{
	Fx fx = { 0 };

	fx_init(&fx, VERDICTS(
		"    lc->on_response => lc_event->block_message(\"no\");\n"));
	flag(&fx, "hold", TRUE);
	say(&fx, "room", "one");
	PUMP_UNTIL(count_lines(fx.dir, "turns") == 1);
	g_assert_true(fx.sink->typing);
	g_assert_cmpuint(tracked(&fx), ==, 1);
	flag(&fx, "hold", FALSE);
	PUMP_UNTIL(!fx.sink->typing);
	g_assert_cmpuint(fx.sink->sent->len, ==, 0);
	g_assert_cmpuint(tracked(&fx), ==, 0);
	fx_clear(&fx);
}

/* The model reads the rewritten message, the room the rewritten reply. */
static void
test_pod_modifies_both_ways(void)
{
	Fx fx = { 0 };
	g_autofree gchar *path = NULL;
	g_autofree gchar *prompts = NULL;

	fx_init(&fx, VERDICTS(
		"    lc->on_message => lc_event->modify_message(\"rewritten\");\n"
		"    lc->on_response => lc_event->modify_message(\"redacted\");\n"));
	g_assert_cmpstr(ask(&fx, "room", "secret words"), ==, "redacted");
	path = g_build_filename(fx.dir, "prompts", NULL);
	g_assert_true(g_file_get_contents(path, &prompts, NULL, NULL));
	g_assert_nonnull(strstr(prompts, "rewritten"));
	g_assert_null(strstr(prompts, "secret words"));
	fx_clear(&fx);
}

/* ── A queue's messages keep their own model and effort ──────────── */

/* What the CLI was started with for turn @n, "MODEL EFFORT". */
static gchar *
turn_ran_with(Fx *fx, guint n)
{
	g_autofree gchar *path = g_build_filename(fx->dir, "turns", NULL);
	g_autofree gchar *text = NULL;
	g_auto(GStrv) lines = NULL;

	g_assert_true(g_file_get_contents(path, &text, NULL, NULL));
	lines = g_strsplit(text, "\n", -1);
	g_assert_cmpuint(g_strv_length(lines), >, n);
	return g_strdup(lines[n]);
}

/*
 * Four messages while the first one's turn runs.  Each turn has the model
 * and the effort of its own message, and one that names neither has the
 * session's own, whatever the message before it asked for.
 */
static void
test_queued_messages_keep_their_choice(void)
{
	static const gchar * const expected[] = {
		"opus medium", "sonnet high", "opus medium", "opus low",
		"opus medium"
	};
	Fx fx = { 0 };
	guint i;

	fx_init(&fx, NAMED_AI);
	flag(&fx, "hold", TRUE);
	say(&fx, "room", "one");
	PUMP_UNTIL(count_lines(fx.dir, "turns") == 1);
	say(&fx, "room", "$OVERRIDE(model=small,effort=high) two");
	say(&fx, "room", "three");
	say(&fx, "room", "$OVERRIDE(effort=low) four");
	say(&fx, "room", "five");
	flag(&fx, "hold", FALSE);
	PUMP_UNTIL(fx.sink->sent->len == G_N_ELEMENTS(expected));

	for (i = 0; i < G_N_ELEMENTS(expected); i++) {
		g_autofree gchar *ran = turn_ran_with(&fx, i);

		g_assert_cmpstr(ran, ==, expected[i]);
	}
	fx_clear(&fx);
}

/*
 * Smart routing's decision goes with its message: the footer of each
 * answer names the provider that gave it, though a later message had been
 * routed elsewhere before the first was answered.  The cost is the
 * model's, by which the providers here are not named.
 */
static void
test_queued_messages_keep_their_route(void)
{
	Fx fx = { 0 };
	const gchar *first;
	const gchar *second;

	fx_init(&fx, NAMED_AI
		"routing:\n"
		"  enabled: true\n"
		"  default_profile: auto\n"
		"  debug_output: true\n"
		"  profiles:\n"
		"    auto:\n"
		"      simple: small\n"
		"      moderate: small\n"
		"      complex: small\n"
		"      reasoning: small\n");
	flag(&fx, "hold", TRUE);
	say(&fx, "room", "hello");
	PUMP_UNTIL(count_lines(fx.dir, "turns") == 1);
	say(&fx, "room", "$OVERRIDE(model=main) hello");
	flag(&fx, "hold", FALSE);
	PUMP_UNTIL(fx.sink->sent->len == 2);

	first = g_ptr_array_index(fx.sink->sent, 0);
	second = g_ptr_array_index(fx.sink->sent, 1);
	g_assert_true(g_str_has_prefix(first, "answer from sonnet"));
	g_assert_nonnull(strstr(first, "provider=small"));
	g_assert_nonnull(strstr(first, "Cost: $"));
	g_assert_null(strstr(first, "Cost: $0.00000"));
	g_assert_cmpstr(second, ==, "answer from opus");
	fx_clear(&fx);
}

/*
 * What delays a message on its way to the session delays the ones behind
 * it too: they are answered in the order they were sent.  The first one
 * is held by its pre_receive hook, by the transcription of its voice
 * note, or by the guardian's model, until the second has long been
 * through; another room goes on.
 */
enum { HELD_BY_HOOK, HELD_BY_VOICE, HELD_BY_GUARDIAN };

static void
test_messages_are_not_overtaken(gconstpointer user_data)
{
	gint by = GPOINTER_TO_INT(user_data);
	gboolean voice = by == HELD_BY_VOICE;
	Fx fx = { 0 };
	g_autofree gchar *first = NULL;
	g_autofree gchar *second = NULL;
	g_autofree gchar *third = NULL;
	const gchar *held = voice ? "pre_stt" : "pre_receive";
	g_autofree gchar *judged = NULL;
	g_autofree gchar *rest = g_strdup_printf(NAMED_AI
		"%s"
		"hooks:\n"
		"  enabled: true\n"
		"  %s:\n"
		"    - 'd=$(dirname \"$CLAUDE_CODE_PATH\"); "
		"case \"$LC_HOOK_BODY\" in *SLOW*) touch \"$d/slow\"; "
		"while [ -e \"$d/mute\" ]; do sleep 0.05; done ;; esac'\n",
		voice ? "audio:\n  stt:\n    enabled: true\n"
		        "    provider: nobody\n" : "", held);

	if (by == HELD_BY_GUARDIAN) {
		judged = g_strdup(NAMED_AI
			"guardian:\n"
			"  enabled: \"true\"\n"
			"  model:\n"
			"    enabled: \"true\"\n"
			"    provider: grok-build\n"
			"    model: judge\n"
			"    timeout: \"60\"\n");
	}
	fx_init(&fx, judged != NULL ? judged : rest);
	if (judged != NULL)
		write_script(fx.dir, "grok", "GROK_PATH",
			"#!/bin/sh\n"
			"d=$(dirname \"$CLAUDE_CODE_PATH\")\n"
			"case \"$* $(cat)\" in *SLOW*) touch \"$d/slow\"\n"
			"while [ -e \"$d/mute\" ]; do sleep 0.05; done ;; esac\n"
			"echo '{\"text\":\"{\\\"verdict\\\": \\\"allow\\\"}\","
			"\"sessionId\":\"g\",\"stopReason\":\"end_turn\"}'\n");
	flag(&fx, "mute", TRUE);
	if (voice) {
		g_autofree gchar *path = g_build_filename(fx.dir, "note", NULL);
		g_autoptr(LcAttachment) note = lc_attachment_new(
			LC_ATTACHMENT_KIND_AUDIO, "note", "audio/ogg", NULL, path,
			0);
		LcInboundMessage *msg = lc_inbound_message_new("sink", "someone",
			"Someone", "room", NULL, "$OVERRIDE(model=small) SLOW", 0);

		flag(&fx, "note", TRUE);
		lc_inbound_message_add_attachment(msg, note);
		g_signal_emit_by_name(fx.sink, "message-received", msg);
		lc_inbound_message_free(msg);
	} else {
		say(&fx, "room", "$OVERRIDE(model=small) SLOW");
	}
	PUMP_UNTIL(flagged(&fx, "slow"));
	say(&fx, "room", "quick");
	g_assert_cmpstr(ask(&fx, "other", "$OVERRIDE(model=haiku) hello"), ==,
	                "answer from haiku");

	flag(&fx, "mute", FALSE);
	PUMP_UNTIL(fx.sink->sent->len == 3);
	first = turn_ran_with(&fx, 0);
	second = turn_ran_with(&fx, 1);
	third = turn_ran_with(&fx, 2);
	g_assert_cmpstr(first, ==, "haiku medium");
	g_assert_cmpstr(second, ==, "sonnet medium");
	g_assert_cmpstr(third, ==, "opus medium");
	fx_clear(&fx);
}

/*
 * A spoken reply is made after its turn, and the next turn starts
 * meanwhile.  Sending that reply says nothing of the turn that is
 * running: its indicator stays up until its own reply is out.
 */
static void
test_spoken_reply_leaves_the_next_turn_typing(void)
{
	Fx fx = { 0 };

	fx_init(&fx, FLAT_AI
		"audio:\n"
		"  tts:\n"
		"    enabled: true\n"
		"    provider: nobody\n"
		"hooks:\n"
		"  enabled: true\n"
		"  pre_tts:\n"
		"    - 'd=$(dirname \"$CLAUDE_CODE_PATH\"); touch \"$d/speaking\"; "
		"while [ -e \"$d/mute\" ]; do sleep 0.05; done'\n");
	flag(&fx, "mute", TRUE);
	say(&fx, "room", "one");
	PUMP_UNTIL(flagged(&fx, "speaking"));
	g_assert_true(fx.sink->typing);

	flag(&fx, "hold", TRUE);
	say(&fx, "room", "two");
	PUMP_UNTIL(count_lines(fx.dir, "turns") == 2);
	flag(&fx, "mute", FALSE);
	PUMP_UNTIL(fx.sink->sent->len == 1);
	g_assert_true(fx.sink->typing);

	flag(&fx, "hold", FALSE);
	PUMP_UNTIL(fx.sink->sent->len == 2);
	g_assert_false(fx.sink->typing);
	fx_clear(&fx);
}

/*
 * A session's preview is cut between characters: fifty-one of three bytes
 * each used to end on a third of one, which is no UTF-8 for the store or
 * the dashboard that read it.
 */
static void
test_preview_is_whole_characters(void)
{
	Fx fx = { 0 };
	g_autoptr(GString) text = g_string_new("a");
	GList *sessions;
	const gchar *preview;
	guint i;

	for (i = 0; i < 200; i++)
		g_string_append(text, "\xe6\xbc\xa2");

	fx_init(&fx, FLAT_AI);
	ask(&fx, "room", text->str);
	sessions = lc_session_manager_list_sessions(
		lc_app_get_session_manager(fx.app));
	g_assert_nonnull(sessions);
	preview = lc_session_get_prompt_preview(LC_SESSION(sessions->data));
	g_assert_nonnull(preview);
	g_assert_cmpuint(strlen(preview), >, 10);
	g_assert_true(g_utf8_validate(preview, -1, NULL));
	g_list_free(sessions);
	fx_clear(&fx);
}

/* ── Cron overlap ────────────────────────────────────────────────── */

/*
 * Two shell jobs due every second, neither of which ends until it is let
 * go.  The one with the default runs once; the one told 0 piles up, which
 * is how the test knows the schedule came round.  Let go, the first runs
 * again: a finished run frees its place.
 */
static void
test_cron_does_not_overlap(void)
{
	Fx fx = { 0 };
	g_autofree gchar *go = NULL;

	fx_init(&fx, FLAT_AI
		"cron:\n"
		"  - name: single\n"
		"    interval_seconds: 1\n"
		"    command: 'd=$(dirname \"$CLAUDE_CODE_PATH\"); "
		"echo run >> \"$d/single\"; "
		"while [ -d \"$d\" ] && [ ! -e \"$d/go\" ]; do sleep 0.1; done'\n"
		"  - name: many\n"
		"    interval_seconds: 1\n"
		"    max_concurrent: 0\n"
		"    command: 'd=$(dirname \"$CLAUDE_CODE_PATH\"); "
		"echo run >> \"$d/many\"; "
		"while [ -d \"$d\" ] && [ ! -e \"$d/go\" ]; do sleep 0.1; done'\n");

	PUMP_UNTIL(count_lines(fx.dir, "many") >= 3);
	g_assert_cmpuint(count_lines(fx.dir, "single"), ==, 1);
	g_assert_cmpuint(lc_cron_scheduler_get_running_count(
		lc_app_get_cron_scheduler(fx.app), "single"), ==, 1);

	go = g_build_filename(fx.dir, "go", NULL);
	g_assert_true(g_file_set_contents(go, "", -1, NULL));
	PUMP_UNTIL(count_lines(fx.dir, "single") >= 2);
	fx_clear(&fx);
}

/* ── A reload while the agent is on a fallback ───────────────────── */

typedef struct {
	GSocketConnection *accepted;
	GDataInputStream  *input;
	GCancellable      *cancellable;
	GPtrArray         *states;   /* each agent.failover's state */
	GPtrArray         *frames;   /* or NULL: "kind room message what" */
	GPtrArray         *turns;    /* with @frames: each chat.turn's name */
} Wire;

static void wire_read(Wire *wire);

static void
wire_on_line(GObject *source, GAsyncResult *result, gpointer user_data)
{
	Wire *wire = user_data;
	g_autofree gchar *line = NULL;
	g_autoptr(JsonParser) parser = NULL;
	JsonObject *frame;

	line = g_data_input_stream_read_line_finish(
		G_DATA_INPUT_STREAM(source), result, NULL, NULL);
	if (line == NULL)
		return;

	parser = json_parser_new();
	g_assert_true(json_parser_load_from_data(parser, line, -1, NULL));
	frame = json_node_get_object(json_parser_get_root(parser));
	if (g_strcmp0(json_object_get_string_member(frame, "kind"),
	              "agent.failover") == 0)
		g_ptr_array_add(wire->states, g_strdup(
			json_object_get_string_member(
				json_object_get_object_member(frame, "payload"),
				"state")));
	if (wire->frames != NULL) {
		JsonObject *payload = json_object_has_member(frame, "payload")
			? json_object_get_object_member(frame, "payload") : NULL;
		const gchar *kind = json_object_get_string_member(frame, "kind");
#define WIRE_MEMBER(name) (payload == NULL ? "" : \
	json_object_get_string_member_with_default(payload, name, ""))

		if (g_strcmp0(kind, "chat.turn") == 0) {
			g_ptr_array_add(wire->frames, g_strdup_printf(
				"%s %s %s%s%s%s%s", kind, WIRE_MEMBER("room_id"), " ",
				WIRE_MEMBER("channel"), WIRE_MEMBER("channel")[0] ? " " : "",
				WIRE_MEMBER("sender"),
				json_object_get_boolean_member(payload, "running")
					? " begun"
				: json_object_get_boolean_member_with_default(payload,
					"waiting", FALSE) ? " waits" : "over"));
			g_ptr_array_add(wire->turns, g_strdup(WIRE_MEMBER("turn")));
			wire_read(wire);
			return;
		}
		g_ptr_array_add(wire->frames, g_strdup_printf("%s %s %s %s%s%s",
			kind, WIRE_MEMBER("room_id"), WIRE_MEMBER("message_id"),
			WIRE_MEMBER("outcome"), WIRE_MEMBER("kind"),
			WIRE_MEMBER("body")));
	}
	wire_read(wire);
}

static void
wire_read(Wire *wire)
{
	g_data_input_stream_read_line_async(wire->input, G_PRIORITY_DEFAULT,
		wire->cancellable, wire_on_line, wire);
}

static gboolean
wire_on_incoming(GSocketService *service, GSocketConnection *connection,
                 GObject *source, gpointer user_data)
{
	Wire *wire = user_data;

	(void)service;
	(void)source;
	wire->accepted = g_object_ref(connection);
	wire->input = g_data_input_stream_new(
		g_io_stream_get_input_stream(G_IO_STREAM(connection)));
	wire_read(wire);
	return TRUE;
}

static const gchar *
last_state(Wire *wire)
{
	return wire->states->len > 0
		? g_ptr_array_index(wire->states, wire->states->len - 1) : NULL;
}

/* The client of the one session there is. */
static AiCliClient *
only_client(Fx *fx)
{
	LcSessionManager *manager = lc_app_get_session_manager(fx->app);
	GList *sessions = lc_session_manager_list_sessions(manager);
	AiCliClient *client;

	g_assert_cmpuint(g_list_length(sessions), ==, 1);
	client = lc_session_get_ai_client(LC_SESSION(sessions->data));
	g_list_free(sessions);
	return client;
}

static void
wire_send(Wire *wire, const gchar *json)
{
	GOutputStream *out = g_io_stream_get_output_stream(
		G_IO_STREAM(wire->accepted));
	g_autofree gchar *line = g_strconcat(json, "\n", NULL);

	g_assert_true(g_output_stream_write_all(out, line, strlen(line), NULL,
	                                        NULL, NULL));
}

static void
wire_say(Wire *wire, const gchar *room, const gchar *id, const gchar *body,
         const gchar *more)
{
	g_autofree gchar *json = g_strdup_printf(
		"{\"v\":1,\"kind\":\"chat.message_in\",\"payload\":{"
		"\"room_id\":\"%s\",\"sender\":\"user\",\"message_id\":\"%s\","
		"\"body\":\"%s\"%s}}", room, id, body, more);

	wire_send(wire, json);
}

static void
wire_cancel(Wire *wire, const gchar *room, const gchar *id)
{
	g_autofree gchar *json = id != NULL
		? g_strdup_printf("{\"v\":1,\"kind\":\"chat.cancel\",\"payload\":{"
			"\"room_id\":\"%s\",\"message_id\":\"%s\"}}", room, id)
		: g_strdup_printf("{\"v\":1,\"kind\":\"chat.cancel\",\"payload\":{"
			"\"room_id\":\"%s\"}}", room);

	wire_send(wire, json);
}

/* How many frames begin with @start */
static guint
wire_count(Wire *wire, const gchar *start)
{
	guint n = 0;
	guint i;

	for (i = 0; i < wire->frames->len; i++)
		n += g_str_has_prefix(g_ptr_array_index(wire->frames, i), start);
	return n;
}

typedef struct {
	Fx                  fx;
	Wire                wire;
	GSocketService     *service;
	const gchar        *session; /* more lines of "session:", or NULL */
	const gchar        *inject;  /* one more line of "clawtilla:", or NULL */
} Linked;

/* An app with a daemon at the other end of its clawtilla channel */
static void
linked_init(Linked *l, const gchar *rest)
{
	g_autoptr(GSocketAddress) address = NULL;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *socket_path = NULL;

	g_autofree gchar *claude = NULL;

	fx_init(&l->fx, rest);
	fx_drop_app(&l->fx);
	/* A turn of this channel's can be steered, so it is streamed and its
	 * stdin stays open: one line is the prompt. */
	claude = g_strdup_printf(
		"#!/bin/sh\n"
		"model= effort=none\n"
		"while [ $# -gt 0 ]; do\n"
		"  case \"$1\" in\n"
		"    --model) model=\"$2\"; shift ;;\n"
		"    --effort) effort=\"$2\"; shift ;;\n"
		"  esac\n"
		"  shift\n"
		"done\n"
		"IFS= read -r prompt\n"
		"echo \"$model $effort\" >> '%s/turns'\n"
		"while [ -e '%s/hold' ]; do sleep 0.05; done\n"
		"echo '{\"type\":\"assistant\",\"message\":{\"id\":\"a\","
		"\"content\":[{\"type\":\"text\",\"text\":\"Hello.\"}]}}'\n"
		"echo '{\"type\":\"result\",\"subtype\":\"success\","
		"\"result\":\"Hello.\",\"session_id\":\"sid\"}'\n",
		l->fx.dir, l->fx.dir);
	write_script(l->fx.dir, "claude", "CLAUDE_CODE_PATH", claude);
	socket_path = g_build_filename(l->fx.dir, "agents.sock", NULL);
	l->wire.states = g_ptr_array_new_with_free_func(g_free);
	l->wire.frames = g_ptr_array_new_with_free_func(g_free);
	l->wire.turns = g_ptr_array_new_with_free_func(g_free);
	l->wire.cancellable = g_cancellable_new();
	l->service = g_socket_service_new();
	address = g_unix_socket_address_new(socket_path);
	g_assert_true(g_socket_listener_add_address(
		G_SOCKET_LISTENER(l->service), address, G_SOCKET_TYPE_STREAM,
		G_SOCKET_PROTOCOL_DEFAULT, NULL, NULL, &error));
	g_assert_no_error(error);
	g_signal_connect(l->service, "incoming", G_CALLBACK(wire_on_incoming),
	                 &l->wire);
	g_socket_service_start(l->service);
}

static void
linked_clear(Linked *l)
{
	g_cancellable_cancel(l->wire.cancellable);
	g_socket_service_stop(l->service);
	g_clear_object(&l->service);
	fx_clear(&l->fx);
	while (g_main_context_iteration(NULL, FALSE))
		;
	g_clear_object(&l->wire.input);
	g_clear_object(&l->wire.accepted);
	g_clear_object(&l->wire.cancellable);
	g_ptr_array_unref(l->wire.states);
	g_ptr_array_unref(l->wire.frames);
	g_ptr_array_unref(l->wire.turns);
}

/* The config's link to linked_init()'s daemon, made by the app itself, so
 * that it is wired as a running agent's is. */
static void
linked_start(Linked *l, const gchar *rest)
{
	g_autofree gchar *with = g_strdup_printf("%s"
		"channels:\n"
		"  clawtilla:\n"
		"    enabled: true\n"
		"    socket: %s/agents.sock\n"
		"    agent_id: chief\n"
		"%s", rest, l->fx.dir, l->inject != NULL ? l->inject : "");
	l->fx.session = l->session;
	write_config(&l->fx, with);
	fx_start(&l->fx);
	PUMP_UNTIL(l->wire.accepted != NULL && wire_count(&l->wire, "control.hello") == 1);
}

/*
 * chat.cancel ends the turn of the room it names.  Two rooms have one
 * running at once, and the other one's goes on and is answered; a message
 * that waits behind a turn is dropped without a run of its own; and one
 * that is over, or was never here, is "absent".  Nothing is posted for a
 * turn that was ended, and its typing indicator goes.
 */
static void
test_cancel_is_one_rooms(void)
{
	Linked l = { 0 };
	Wire *w = &l.wire;

	linked_init(&l, NAMED_AI);
	linked_start(&l, NAMED_AI);

	flag(&l.fx, "hold", TRUE);
	wire_say(w, "call", "m-1", "one", "");
	wire_say(w, "desk", "m-2", "two", "");
	PUMP_UNTIL(count_lines(l.fx.dir, "turns") == 2);
	wire_say(w, "call", "m-3", "three", "");
	wire_say(w, "call", "m-4", "four", "");
	/* A round trip, so both are queued before one is cancelled */
	wire_cancel(w, "nowhere", NULL);
	PUMP_UNTIL(wire_count(w, "chat.cancelled nowhere  absent") == 1);

	wire_cancel(w, "call", "m-9");
	PUMP_UNTIL(wire_count(w, "chat.cancelled call m-9 absent") == 1);
	wire_cancel(w, "desk", "m-1");
	PUMP_UNTIL(wire_count(w, "chat.cancelled desk m-1 absent") == 1);
	wire_cancel(w, "call", "m-3");
	PUMP_UNTIL(wire_count(w, "chat.cancelled call m-3 dropped") == 1);
	wire_cancel(w, "call", NULL);
	PUMP_UNTIL(wire_count(w, "chat.cancelled call  cancelled") == 1);

	/* The call's next message is up, and the desk's never stopped. */
	PUMP_UNTIL(count_lines(l.fx.dir, "turns") == 3);
	flag(&l.fx, "hold", FALSE);
	PUMP_UNTIL(wire_count(w, "chat.message_out call") == 1 &&
	           wire_count(w, "chat.message_out desk") == 1);
	wire_cancel(w, "call", "m-4");
	PUMP_UNTIL(wire_count(w, "chat.cancelled call m-4 absent") == 1);
	g_assert_cmpuint(count_lines(l.fx.dir, "turns"), ==, 3);
	g_assert_cmpuint(wire_count(w, "chat.message_out"), ==, 2);
	g_assert_cmpuint(wire_count(w, "chat.cancelled"), ==, 6);

	linked_clear(&l);
}

/*
 * One session for every room (routing_mode: agent), where a room's message
 * waits behind another room's turn.  Without a message id only a turn that
 * runs is ended: the waiting room has none, and what runs is not its own.
 * Named, the waiting message is dropped, and the turn ahead of it stands.
 */
static void
test_cancel_in_a_shared_session(void)
{
	Linked l = { 0 };
	Wire *w = &l.wire;

	linked_init(&l, NAMED_AI);
	l.session = "  routing_mode: agent\n";
	linked_start(&l, NAMED_AI);

	flag(&l.fx, "hold", TRUE);
	wire_say(w, "desk", "m-1", "one", "");
	PUMP_UNTIL(count_lines(l.fx.dir, "turns") == 1);
	wire_say(w, "call", "m-2", "two", "");
	wire_say(w, "call", "m-3", "three", "");
	wire_cancel(w, "call", NULL);
	PUMP_UNTIL(wire_count(w, "chat.cancelled call  absent") == 1);
	wire_cancel(w, "call", "m-2");
	PUMP_UNTIL(wire_count(w, "chat.cancelled call m-2 dropped") == 1);

	flag(&l.fx, "hold", FALSE);
	PUMP_UNTIL(wire_count(w, "chat.message_out desk") == 1 &&
	           wire_count(w, "chat.message_out call") == 1);
	g_assert_cmpuint(count_lines(l.fx.dir, "turns"), ==, 2);

	linked_clear(&l);
}

/*
 * An effort that came with a message is its turn's alone; the message's
 * own $OVERRIDE goes over it; and the reply's pieces go to the room, under
 * the id of the message they answer, before the reply.
 */
static void
test_effort_and_deltas_of_one_message(void)
{
	static const gchar * const expected[] = {
		"opus low", "opus medium", "opus high"
	};
	Linked l = { 0 };
	Wire *w = &l.wire;
	guint i;
	guint delta = G_MAXUINT;
	guint reply = G_MAXUINT;

	linked_init(&l, NAMED_AI);
	linked_start(&l, NAMED_AI);

	wire_say(w, "call", "m-1", "one", ",\"effort\":\"low\"");
	PUMP_UNTIL(wire_count(w, "chat.message_out") == 1);
	wire_say(w, "call", "m-2", "two", "");
	PUMP_UNTIL(wire_count(w, "chat.message_out") == 2);
	wire_say(w, "call", "m-3", "$OVERRIDE(effort=high) three",
	         ",\"effort\":\"low\"");
	PUMP_UNTIL(wire_count(w, "chat.message_out") == 3);
	for (i = 0; i < G_N_ELEMENTS(expected); i++) {
		g_autofree gchar *ran = turn_ran_with(&l.fx, i);

		g_assert_cmpstr(ran, ==, expected[i]);
	}
	g_assert_cmpuint(wire_count(w, "chat.delta"), ==, 0);

	wire_say(w, "call", "m-4", "four", ",\"deltas\":true");
	PUMP_UNTIL(wire_count(w, "chat.message_out") == 4);
	g_assert_cmpuint(wire_count(w, "chat.delta call m-4 text"), ==, 1);
	g_assert_cmpuint(wire_count(w, "chat.delta"), ==, 1);
	for (i = 0; i < w->frames->len; i++) {
		if (g_str_has_prefix(g_ptr_array_index(w->frames, i), "chat.delta"))
			delta = i;
		if (g_str_has_prefix(g_ptr_array_index(w->frames, i),
		                     "chat.message_out"))
			reply = i;
	}
	g_assert_cmpuint(delta, <, reply);

	linked_clear(&l);
}

/*
 * The daemon is told of a turn somebody started on another channel, as it
 * begins and as it ends, and by its id both times.  A turn of its own it
 * is not told of, nor one it put into that channel itself.
 */
static void
test_the_daemon_hears_of_another_channels_turn(void)
{
	Linked l = { 0 };
	Wire *w = &l.wire;
	const gchar *rest = NAMED_AI;

	linked_init(&l, rest);
	l.inject = "    inject_channels: [sink]\n";
	linked_start(&l, rest);

	flag(&l.fx, "hold", TRUE);
	say(&l.fx, "!room:x", "one");
	PUMP_UNTIL(wire_count(w, "chat.turn !room:x  sink someone begun") == 1);
	g_assert_cmpuint(wire_count(w, "chat.turn !room:x  sink someone waits"),
	                 ==, 1);
	g_assert_cmpuint(wire_count(w, "chat.turn"), ==, 2);
	flag(&l.fx, "hold", FALSE);
	PUMP_UNTIL(wire_count(w, "chat.turn   over") == 1);

	wire_say(w, "desk", "m-1", "two", "");
	PUMP_UNTIL(wire_count(w, "chat.message_out desk") == 1);
	wire_say(w, "!room:x", "m-2", "three", ",\"channel\":\"sink\"");
	PUMP_UNTIL(l.fx.sink->sent->len == 2);

	/* Here and then gone, and at no time a turn of anybody's. */
	PUMP_UNTIL(wire_count(w, "chat.turn   over") == 2);
	g_assert_cmpuint(wire_count(w, "chat.turn"), ==, 5);
	g_assert_cmpuint(wire_count(w, "chat.turn !room:x  sink someone begun"),
	                 ==, 1);

	linked_clear(&l);
}

/* The @n-th chat.turn, of the @turn-th message, is @what. */
#define ASSERT_TURN(w, n, turn, what) G_STMT_START { \
	g_assert_cmpstr(g_ptr_array_index((w)->turns, n), ==, \
	                g_ptr_array_index((w)->turns, turn)); \
	g_assert_true(g_str_has_suffix(nth_turn(w, n), what)); \
} G_STMT_END

static const gchar *
nth_turn(Wire *wire, guint n)
{
	guint i;

	for (i = 0; i < wire->frames->len; i++) {
		const gchar *frame = g_ptr_array_index(wire->frames, i);

		if (g_str_has_prefix(frame, "chat.turn") && n-- == 0)
			return frame;
	}
	g_assert_not_reached();
}

/*
 * The daemon is told of a message as it comes, whatever it waits for, and
 * of the same one as its turn begins and ends: a session it means to drop
 * is not free between the turn of one message and that of the next
 * (VENTURE #1125).  One that never has a turn -- a command here -- is
 * over all the same.
 */
static void
test_the_daemon_hears_of_a_waiting_message(void)
{
	Linked l = { 0 };
	Wire *w = &l.wire;

	linked_init(&l, NAMED_AI);
	linked_start(&l, NAMED_AI);

	flag(&l.fx, "hold", TRUE);
	say(&l.fx, "!room:x", "one");
	PUMP_UNTIL(wire_count(w, "chat.turn !room:x  sink someone begun") == 1);
	say(&l.fx, "!room:x", "two");
	PUMP_UNTIL(w->turns->len == 3);
	ASSERT_TURN(w, 0, 0, " waits");
	ASSERT_TURN(w, 1, 0, " begun");
	ASSERT_TURN(w, 2, 2, " waits");
	g_assert_cmpstr(g_ptr_array_index(w->turns, 2), !=,
	                g_ptr_array_index(w->turns, 0));

	/* Nothing says the second is over until its turn is. */
	flag(&l.fx, "hold", FALSE);
	PUMP_UNTIL(w->turns->len == 6);
	ASSERT_TURN(w, 3, 0, "over");
	ASSERT_TURN(w, 4, 2, " begun");
	ASSERT_TURN(w, 5, 2, "over");
	g_assert_cmpuint(l.fx.sink->sent->len, ==, 2);

	(void)ask(&l.fx, "!room:x", "!swap_model main");
	PUMP_UNTIL(w->turns->len == 8);
	ASSERT_TURN(w, 6, 6, " waits");
	ASSERT_TURN(w, 7, 6, "over");

	linked_clear(&l);
}

/*
 * The agent is on its fallback, another CLI, when config.yaml is saved.
 * The new list starts on the primary, so the session goes back to it, and
 * the daemon that was told "fallback" is told "primary".  The flat
 * ai.provider form, which names no default provider and so had nothing to
 * put the session back.
 */
static void
test_reload_on_a_fallback(void)
{
	Fx fx = { 0 };
	Wire wire = { 0 };
	g_autoptr(GSocketService) service = NULL;
	g_autoptr(GSocketAddress) address = NULL;
	g_autoptr(LcClawtillaChannel) link = NULL;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *socket_path = NULL;
	g_autofree gchar *limited = NULL;
	g_autoptr(AiCliClient) client = NULL;

#define FALLBACK_AI \
	FLAT_AI \
	"  fallbacks:\n" \
	"    - provider: grok-build\n" \
	"      model: grok-4.7\n"

	fx_init(&fx, FALLBACK_AI);
	write_script(fx.dir, "grok", "GROK_PATH",
		"#!/bin/sh\n"
		"cat > /dev/null\n"
		"echo '{\"text\":\"answer from grok\",\"sessionId\":\"g\","
		"\"stopReason\":\"end_turn\"}'\n");

	socket_path = g_build_filename(fx.dir, "agents.sock", NULL);
	wire.states = g_ptr_array_new_with_free_func(g_free);
	wire.cancellable = g_cancellable_new();
	service = g_socket_service_new();
	address = g_unix_socket_address_new(socket_path);
	g_assert_true(g_socket_listener_add_address(G_SOCKET_LISTENER(service),
		address, G_SOCKET_TYPE_STREAM, G_SOCKET_PROTOCOL_DEFAULT, NULL,
		NULL, &error));
	g_assert_no_error(error);
	g_signal_connect(service, "incoming", G_CALLBACK(wire_on_incoming),
	                 &wire);
	g_socket_service_start(service);
	link = lc_clawtilla_channel_new(socket_path, "chief");
	g_assert_true(lc_channel_manager_register(
		lc_app_get_channel_manager(fx.app), LC_CHANNEL(link)));
	lc_channel_connect_async(LC_CHANNEL(link), NULL, NULL, NULL);
	PUMP_UNTIL(wire.accepted != NULL &&
	           lc_channel_is_connected(LC_CHANNEL(link)));

	limited = g_build_filename(fx.dir, "limited", NULL);
	g_assert_true(g_file_set_contents(limited, "", -1, NULL));
	g_assert_cmpstr(ask(&fx, "room", "one"), ==, "answer from grok");
	PUMP_UNTIL(g_strcmp0(last_state(&wire), "fallback") == 0);

	/* Its next turn is on the same client: the configured default is the
	 * primary's, and is not put on the session in between. */
	client = g_object_ref(only_client(&fx));
	g_assert_cmpstr(ask(&fx, "room", "again"), ==, "answer from grok");
	g_assert_true(only_client(&fx) == client);
	g_clear_object(&client);

	/* The limit lifts, though the old list would hold it an hour. */
	g_assert_cmpint(g_unlink(limited), ==, 0);
	write_config(&fx, FALLBACK_AI "heartbeat:\n  enabled: false\n");
	PUMP_UNTIL(g_strcmp0(last_state(&wire), "primary") == 0);
	g_assert_cmpstr(ask(&fx, "room", "two"), ==, "answer from opus");

	/* And with the list taken out altogether. */
	g_assert_true(g_file_set_contents(limited, "", -1, NULL));
	g_assert_cmpstr(ask(&fx, "room", "three"), ==, "answer from grok");
	PUMP_UNTIL(g_strcmp0(last_state(&wire), "fallback") == 0);
	g_assert_cmpint(g_unlink(limited), ==, 0);
	write_config(&fx, FLAT_AI);
	PUMP_UNTIL(g_strcmp0(last_state(&wire), "primary") == 0);
	g_assert_cmpstr(ask(&fx, "room", "four"), ==, "answer from opus");

	lc_channel_manager_unregister(lc_app_get_channel_manager(fx.app),
	                              "clawtilla");
	g_cancellable_cancel(wire.cancellable);
	g_socket_service_stop(service);
	fx_clear(&fx);
	while (g_main_context_iteration(NULL, FALSE))
		;
	g_clear_object(&wire.input);
	g_clear_object(&wire.accepted);
	g_clear_object(&wire.cancellable);
	g_ptr_array_unref(wire.states);
}

/*
 * The first turn back on the primary runs on the model chosen for it.
 * The return came after the choice, and put the primary's configured
 * model over it for that one turn (VENTURE #1019).  Also when the turn
 * comes back in the middle, sent on by a fallback that refused it.
 */
static void
test_return_keeps_the_chosen_model(void)
{
	Fx fx = { 0 };
	LcSession *session;
	LcFailover *failover;
	GList *sessions;
	gint i;

	fx_init(&fx, NAMED_AI
		"  fallbacks:\n"
		"    - provider: grok-build\n"
		"      model: grok-4.7\n");
	write_script(fx.dir, "grok", "GROK_PATH",
		"#!/bin/sh\n"
		"cat > /dev/null\n"
		"dir=${0%/*}\n"
		"if [ -e \"$dir/grok-limited\" ]; then\n"
		"  while [ -e \"$dir/grok-hold\" ]; do sleep 0.05; done\n"
		"  echo 'usage limit reached' >&2\n"
		"  exit 1\n"
		"fi\n"
		"echo '{\"text\":\"answer from grok\",\"sessionId\":\"g\","
		"\"stopReason\":\"end_turn\"}'\n");

	g_assert_cmpstr(ask(&fx, "room", "zero"), ==, "answer from opus");
	ask(&fx, "room", "!swap_model small");
	g_assert_cmpstr(ask(&fx, "room", "one"), ==, "answer from sonnet");
	sessions = lc_session_manager_list_sessions(
		lc_app_get_session_manager(fx.app));
	session = sessions->data;
	g_list_free(sessions);
	failover = lc_session_get_failover(session);

	for (i = 0; i < 3; i++) {
		flag(&fx, "limited", TRUE);
		g_assert_cmpstr(ask(&fx, "room", "refused"), ==,
		                "answer from grok");
		g_assert_cmpint(lc_session_get_failover_index(session), ==, 1);
		flag(&fx, "limited", FALSE);

		if (i < 2) {
			/* An answer from the primary, elsewhere, ends its hold. */
			lc_failover_note_success(failover, 0);
			g_assert_cmpstr(ask(&fx, "room", i == 0
			                    ? "back" : "$OVERRIDE(model=haiku) back"),
			                ==, i == 0 ? "answer from sonnet"
			                           : "answer from haiku");
		} else {
			guint before = fx.sink->sent->len;

			/* The hold ends while the fallback has the turn. */
			flag(&fx, "grok-limited", TRUE);
			flag(&fx, "grok-hold", TRUE);
			say(&fx, "room", "sent back");
			PUMP_UNTIL(lc_session_get_state(session) ==
			           LC_SESSION_STATE_PROCESSING);
			lc_failover_note_success(failover, 0);
			flag(&fx, "grok-hold", FALSE);
			PUMP_UNTIL(fx.sink->sent->len > before);
			g_assert_cmpstr(g_ptr_array_index(fx.sink->sent, before),
			                ==, "answer from sonnet");
		}
		g_assert_cmpint(lc_session_get_failover_index(session), ==, 0);
		g_assert_cmpstr(ask(&fx, "room", "next"), ==,
		                "answer from sonnet");
	}

	fx_clear(&fx);
}

/* ── The account, the command and the Claude settings ────────────── */

/*
 * A claude that writes the line it was started with, the account
 * directory it was given, and the prompt, then answers.
 */
static void
write_recording_cli(Fx *fx)
{
	g_autofree gchar *body = g_strdup_printf(
		"#!/bin/sh\n"
		"exec 9>>'%s/args.lock'\n"
		"flock 9\n"
		"prompt=$(cat)\n"
		"args=$0\n"
		"for a in \"$@\"; do args=\"$args $a\"; done\n"
		"{\n"
		"printf 'argv: %%s\\naccount:%%s\\n' \"$args\" \"$CLAUDE_CONFIG_DIR\"\n"
		"printf 'prompt:%%s\\n' \"$prompt\"\n"
		"printf 'done\\n'\n"
		"} >> '%s/args'\n"
		"printf '%%s\\n' '{"
		"\"type\":\"result\",\"subtype\":\"success\","
		"\"is_error\":false,\"stop_reason\":\"end_turn\","
		"\"result\":\"answer\",\"session_id\":\"sid\","
		"\"usage\":{\"input_tokens\":1,\"output_tokens\":1}}'\n",
		fx->dir, fx->dir);

	write_script(fx->dir, "claude", "CLAUDE_CODE_PATH", body);
}

/* What this test's turns are configured with. @settings is the file name. */
static gchar *
account_config(Fx *fx, const gchar *settings)
{
	return g_strdup_printf(
		"ai:\n"
		"  default: main\n"
		"  claude:\n"
		"    settings_path: %s/%s\n"
		"  providers:\n"
		"    - name: main\n"
		"      provider: claude-code\n"
		"      model: opus\n"
		"      config_dir: %s/account\n"
		"      command: \"%s/claude --ran-configured-command\"\n"
		"cron:\n"
		"  - name: check\n"
		"    schedule: \"59 23 31 12 *\"\n"
		"    payload_kind: ai_prompt\n"
		"    prompt: CRON-MARKER\n"
		"heartbeat:\n"
		"  enabled: true\n"
		"  interval_seconds: 86400\n"
		"  file: HEARTBEAT.md\n"
		"  prompt: HEARTBEAT-MARKER\n"
		"channels:\n"
		"  webhook:\n"
		"    enabled: true\n"
		"    listen_port: 0\n"
		"    bind_address: 127.0.0.1\n"
		"    credentials_file: %s/webhook-tokens.yaml\n"
		"commands:\n"
		"  - name: ask\n"
		"    payload_kind: ai_prompt\n"
		"    prompt: COMMAND-MARKER\n",
		fx->dir, settings, fx->dir, fx->dir, fx->dir);
}

/* The app, with the recording CLI in place before anything can run. */
static void
fx_init_account(Fx *fx)
{
	g_autofree gchar *policy = NULL;
	g_autofree gchar *reloaded = NULL;
	g_autofree gchar *account = NULL;
	g_autofree gchar *tokens = NULL;
	g_autofree gchar *beat = NULL;
	g_autofree gchar *rest = NULL;

	fx->dir = g_dir_make_tmp("lc-turns-XXXXXX", NULL);
	fx->config_path = g_build_filename(fx->dir, "config.yaml", NULL);
	policy = g_build_filename(fx->dir, "policy.json", NULL);
	reloaded = g_build_filename(fx->dir, "policy-reloaded.json", NULL);
	account = g_build_filename(fx->dir, "account", NULL);
	tokens = g_build_filename(fx->dir, "webhook-tokens.yaml", NULL);
	beat = g_build_filename(fx->dir, "HEARTBEAT.md", NULL);
	g_assert_true(g_file_set_contents(policy, "{}\n", -1, NULL));
	g_assert_true(g_file_set_contents(reloaded, "{}\n", -1, NULL));
	g_assert_cmpint(g_mkdir_with_parents(account, 0700), ==, 0);
	g_assert_true(g_file_set_contents(tokens,
		"tokens:\n  - name: test\n    value: token\n", -1, NULL));
	g_assert_true(g_file_set_contents(beat, "beat\n", -1, NULL));

	write_recording_cli(fx);
	rest = account_config(fx, "policy.json");
	write_config(fx, rest);
	fx->sink = g_object_new(TEST_TYPE_SINK_CHANNEL, NULL);
	fx_start(fx);
}

static gchar *
recorded_text(Fx *fx)
{
	g_autofree gchar *path = g_build_filename(fx->dir, "args", NULL);
	gchar *text = NULL;

	if (!g_file_get_contents(path, &text, NULL, NULL))
		return g_strdup("");
	return text;
}

/* A record is finished when its own "done" line is in the file. */
static guint
recorded_count(const gchar *text)
{
	guint n = 0;
	const gchar *p = text;

	if (p == NULL)
		return 0;
	while (*p != '\0') {
		const gchar *nl = strchr(p, '\n');
		gsize len = (nl != NULL) ? (gsize)(nl - p) : strlen(p);

		if (len == 4 && strncmp(p, "done", 4) == 0)
			n++;
		if (nl == NULL)
			break;
		p = nl + 1;
	}
	return n;
}

static gboolean
recorded_at_least(Fx *fx, guint n)
{
	g_autofree gchar *text = recorded_text(fx);

	return recorded_count(text) >= n;
}

static void
await_recorded(Fx *fx, guint n, const gchar *label)
{
	gint64 deadline = g_get_monotonic_time() + 20 * G_USEC_PER_SEC;

	while (!recorded_at_least(fx, n) &&
	       g_get_monotonic_time() < deadline) {
		g_main_context_iteration(NULL, FALSE);
		g_usleep(1000);
	}
	if (!recorded_at_least(fx, n)) {
		g_autofree gchar *text = recorded_text(fx);

		g_printerr("%s: wanted %u argv records, file is:\n%s\n",
		           label, n, text);
	}
	g_assert_true(recorded_at_least(fx, n));
}

/* Record @n, from 0. The whole record, up to the next one. */
static gchar *
recorded_block(Fx *fx, guint n)
{
	g_autofree gchar *text = recorded_text(fx);
	const gchar *start = text;
	const gchar *end;
	guint i;

	for (i = 0; i <= n; i++) {
		while (start != NULL && !g_str_has_prefix(start, "argv: ")) {
			start = strchr(start, '\n');
			if (start != NULL)
				start++;
		}
		if (start == NULL)
			return NULL;
		if (i < n)
			start += 6;
	}
	end = strstr(start, "\ndone\n");
	if (end != NULL)
		return g_strndup(start, (gsize)(end - start) + 6);
	return g_strdup(start);
}

/*
 * This turn's CLI is the configured binary, with this settings file,
 * the skip-permissions flag the client always passes, and the account
 * directory. The configured command is stored for an ACP agent; claude
 * is started as CLAUDE_CODE_PATH, so that command is not an argument.
 */
static void
assert_recorded(Fx *fx, guint n, const gchar *settings, const gchar *label)
{
	g_autofree gchar *block = recorded_block(fx, n);
	g_autofree gchar *claude = g_build_filename(fx->dir, "claude", NULL);
	g_autofree gchar *account = g_build_filename(fx->dir, "account", NULL);
	g_autofree gchar *want_settings = NULL;
	g_autofree gchar *want_account = NULL;
	gsize claude_len;

	if (block == NULL)
		g_printerr("%s: no argv record %u\n", label, n);
	g_assert_nonnull(block);

	want_settings = g_strdup_printf("--settings %s/%s", fx->dir, settings);
	want_account = g_strdup_printf("account:%s\n", account);
	claude_len = strlen(claude);
	if (!g_str_has_prefix(block, "argv: ") ||
	    strncmp(block + 6, claude, claude_len) != 0 ||
	    block[6 + claude_len] != ' ' ||
	    strstr(block, want_settings) == NULL ||
	    strstr(block, "--dangerously-skip-permissions") == NULL ||
	    strstr(block, want_account) == NULL)
		g_printerr("%s:\n%s\n", label, block);

	g_assert_true(g_str_has_prefix(block, "argv: "));
	g_assert_cmpmem(block + 6, claude_len, claude, claude_len);
	g_assert_cmpint(block[6 + claude_len], ==, ' ');
	g_assert_nonnull(strstr(block, want_settings));
	g_assert_nonnull(strstr(block, "--dangerously-skip-permissions"));
	g_assert_nonnull(strstr(block, want_account));
}

static void
on_direct_done(GObject *source, GAsyncResult *result, gpointer user_data)
{
	g_autoptr(LcOutboundMessage) reply = NULL;
	g_autoptr(GError) error = NULL;
	gboolean *done = user_data;

	reply = lc_session_process_message_finish(LC_SESSION(source),
	                                          result, &error);
	*done = TRUE;
}

/* What the API and the dashboard do: a session, then the message. */
static void
run_direct(Fx *fx, const gchar *key, const gchar *channel, const gchar *body)
{
	LcSession *session;
	LcInboundMessage *msg;
	gboolean done = FALSE;

	session = lc_session_manager_get_or_create(
		lc_app_get_session_manager(fx->app), key);
	g_assert_nonnull(session);
	msg = lc_inbound_message_new(channel, "someone", "Someone",
	                             "room", NULL, body, 0);
	lc_session_process_message_async(session, msg, NULL,
	                                 on_direct_done, &done);
	lc_inbound_message_free(msg);
	PUMP_UNTIL(done);
}

/* 31 December 23:59 of 2026, which the wall clock of this run is not. */
static gint64
cron_when(void)
{
	struct tm when = { 0 };

	when.tm_min = 59;
	when.tm_hour = 23;
	when.tm_mday = 31;
	when.tm_mon = 11;
	when.tm_year = 126;
	when.tm_isdst = -1;
	return (gint64)mktime(&when);
}

/*
 * A live message, a command, a scheduled job, a webhook, a heartbeat,
 * the API and the dashboard all start the CLI the same way. A reload
 * changes the settings file a session that is already open will use.
 * A message restored as itself, and one restored as "continue", do too.
 */
static void
test_every_session_gets_the_account(void)
{
	Fx fx = { 0 };
	Fx restored = { 0 };
	g_autoptr(LcDatabase) db = NULL;
	g_autoptr(LcMessageTracker) tracker = NULL;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *started_id = NULL;
	g_autofree gchar *text_block = NULL;
	g_autofree gchar *continue_block = NULL;
	LcChannel *webhook;
	g_autoptr(GPtrArray) rooms = g_ptr_array_new();
	g_autoptr(GPtrArray) targets = g_ptr_array_new_with_free_func(
		(GDestroyNotify)lc_webhook_target_free);
	LcWebhookEndpoint *endpoint;

	fx_init_account(&fx);
	g_assert_cmpint(cron_when(), !=, (gint64)-1);

	g_assert_cmpstr(ask(&fx, "room", "LIVE-MARKER"), ==, "answer");
	await_recorded(&fx, 1, "live");
	assert_recorded(&fx, 0, "policy.json", "live");

	g_assert_nonnull(strstr(ask(&fx, "room", "!ask"), "answer"));
	await_recorded(&fx, 2, "command");
	assert_recorded(&fx, 1, "policy.json", "command");

	lc_cron_scheduler_test_tick_at(lc_app_get_cron_scheduler(fx.app),
	                               cron_when());
	await_recorded(&fx, 3, "cron");
	assert_recorded(&fx, 2, "policy.json", "cron");

	webhook = lc_channel_manager_get_channel(
		lc_app_get_channel_manager(fx.app), "webhook");
	g_assert_nonnull(webhook);
	g_ptr_array_add(rooms, (gpointer)"room");
	g_ptr_array_add(targets,
	                lc_webhook_target_new("sink", rooms, NULL));
	endpoint = lc_webhook_endpoint_new("hook", "/hook", targets,
	                                   "prompt", NULL, "WEBHOOK-MARKER",
	                                   NULL);
	g_signal_emit_by_name(webhook, "request-received", endpoint,
	                      "ping", "token");
	lc_webhook_endpoint_free(endpoint);
	await_recorded(&fx, 4, "webhook");
	assert_recorded(&fx, 3, "policy.json", "webhook");

	lc_app_test_heartbeat(fx.app);
	await_recorded(&fx, 5, "heartbeat");
	assert_recorded(&fx, 4, "policy.json", "heartbeat");

	run_direct(&fx, "api:room", "api", "API-MARKER");
	await_recorded(&fx, 6, "api");
	assert_recorded(&fx, 5, "policy.json", "api");

	run_direct(&fx, "dashboard:room", "dashboard", "DASHBOARD-MARKER");
	await_recorded(&fx, 7, "dashboard");
	assert_recorded(&fx, 6, "policy.json", "dashboard");

	{
		g_autofree gchar *rest = account_config(&fx, "policy-reloaded.json");

		write_config(&fx, rest);
	}
	g_assert_true(lc_config_reload(lc_app_get_config(fx.app), &error));
	g_assert_no_error(error);
	run_direct(&fx, "api:room", "api", "API-RELOADED");
	await_recorded(&fx, 8, "reload");
	assert_recorded(&fx, 5, "policy.json", "api-before-reload");
	assert_recorded(&fx, 7, "policy-reloaded.json", "reload");
	fx_clear(&fx);

	/* The two a restart delivers, on a store the previous run left. */
	fx_init_account(&restored);
	fx_drop_app(&restored);
	db = open_store(&restored);
	tracker = lc_message_tracker_new(restored.dir);
	lc_message_tracker_set_database(tracker, db);
	started_id = lc_message_tracker_add_turn(
		tracker, "sink:kept:someone", "sid", "sink", "kept-room",
		"someone", "already-with-the-cli", TRUE,
		FALSE, NULL, NULL, NULL, NULL, NULL);
	g_assert_nonnull(started_id);
	g_assert_true(lc_message_tracker_mark_started(tracker, started_id,
	                                              &error));
	g_assert_no_error(error);
	{
	    gchar *owned_id = lc_message_tracker_add_turn(
		tracker, "sink:text:someone", NULL, "sink", "text-room",
		"someone", "RESTORED-TEXT-MARKER", TRUE,
		FALSE, NULL, NULL, NULL, NULL, NULL);
	    g_assert_nonnull(owned_id);
	    g_free(owned_id);
	}

	g_clear_object(&tracker);
	fx_start(&restored);
	await_recorded(&restored, 2, "restored");
	text_block = recorded_block(&restored, 0);
	continue_block = recorded_block(&restored, 1);
	if (text_block == NULL ||
	    strstr(text_block, "RESTORED-TEXT-MARKER") == NULL) {
		g_clear_pointer(&text_block, g_free);
		g_clear_pointer(&continue_block, g_free);
		text_block = recorded_block(&restored, 1);
		continue_block = recorded_block(&restored, 0);
	}
	g_assert_nonnull(text_block);
	g_assert_nonnull(continue_block);
	g_assert_nonnull(strstr(text_block, "RESTORED-TEXT-MARKER"));
	g_assert_null(strstr(text_block, "--resume="));
	g_assert_nonnull(strstr(continue_block, "--resume=sid"));
	g_assert_nonnull(strstr(continue_block, "continue"));
	g_assert_null(strstr(continue_block, "RESTORED-TEXT-MARKER"));
	assert_recorded(&restored, 0, "policy.json", "restored-0");
	assert_recorded(&restored, 1, "policy.json", "restored-1");

	lc_database_close(db);
	fx_clear(&restored);
}

static void
write_account_claude(Fx *fx)
{
	g_autofree gchar *body = g_strdup_printf(
		"#!/bin/sh\n"
		"{\n"
		"printf 'account:%%s\\n' \"$CLAUDE_CONFIG_DIR\"\n"
		"printf 'done\\n'\n"
		"} >> '%s/args'\n"
		"cat >/dev/null\n"
		"if [ -e '%s/limited' ]; then\n"
		"  echo 'API Error: Claude usage limit reached' >&2\n"
		"  exit 1\n"
		"fi\n"
		"printf '%%s\\n' '{"
		"\"type\":\"result\",\"subtype\":\"success\","
		"\"is_error\":false,\"result\":\"answer\","
		"\"session_id\":\"sid\","
		"\"usage\":{\"input_tokens\":1,\"output_tokens\":1}}'\n",
		fx->dir, fx->dir);

	write_script(fx->dir, "claude", "CLAUDE_CODE_PATH", body);
}

static void
write_account_codex(Fx *fx)
{
	g_autofree gchar *body = g_strdup_printf(
		"#!/bin/sh\n"
		"printf 'codex:%%s\\n' \"$CODEX_HOME\" >> '%s/args'\n"
		"cat >/dev/null\n"
		"echo '{\"type\":\"thread.started\",\"thread_id\":\"thr\"}'\n"
		"echo '{\"type\":\"turn.started\"}'\n"
		"echo '{\"type\":\"item.completed\",\"item\":{\"id\":\"i\","
		"\"type\":\"agent_message\",\"text\":\"from-codex\"}}'\n"
		"echo '{\"type\":\"turn.completed\",\"usage\":{"
		"\"input_tokens\":1,\"output_tokens\":1}}'\n",
		fx->dir);

	write_script(fx->dir, "codex", "CODEX_PATH", body);
}

/* The last line of @text that starts with @prefix. */
static const gchar *
last_prefixed(const gchar *text, const gchar *prefix)
{
	const gchar *p = text;
	const gchar *last = NULL;
	gsize n = strlen(prefix);

	if (text == NULL)
		return NULL;
	while ((p = strstr(p, prefix)) != NULL) {
		last = p;
		p += n;
	}
	return last;
}

/*
 * Two claude-code directories: the first wins.  A codex provider's
 * directory does not replace the fallback's own.
 */
static void
test_first_config_dir_wins(void)
{
	Fx fx = { 0 };
	g_autofree gchar *first = NULL;
	g_autofree gchar *second = NULL;
	g_autofree gchar *table = NULL;
	g_autofree gchar *own = NULL;
	g_autofree gchar *rest = NULL;
	g_autofree gchar *text = NULL;
	g_autofree gchar *limited = NULL;
	const gchar *line;

	fx.dir = g_dir_make_tmp("lc-turns-XXXXXX", NULL);
	fx.config_path = g_build_filename(fx.dir, "config.yaml", NULL);
	first = g_build_filename(fx.dir, "first", NULL);
	second = g_build_filename(fx.dir, "second", NULL);
	table = g_build_filename(fx.dir, "table", NULL);
	own = g_build_filename(fx.dir, "own", NULL);
	g_assert_cmpint(g_mkdir_with_parents(first, 0700), ==, 0);
	g_assert_cmpint(g_mkdir_with_parents(second, 0700), ==, 0);
	g_assert_cmpint(g_mkdir_with_parents(table, 0700), ==, 0);
	g_assert_cmpint(g_mkdir_with_parents(own, 0700), ==, 0);
	write_account_claude(&fx);
	write_account_codex(&fx);
	rest = g_strdup_printf(
		"ai:\n"
		"  default: main\n"
		"  providers:\n"
		"    - name: main\n"
		"      provider: claude-code\n"
		"      model: opus\n"
		"      config_dir: %s\n"
		"    - name: later\n"
		"      provider: claude-code\n"
		"      model: sonnet\n"
		"      config_dir: %s\n"
		"    - name: spare\n"
		"      provider: codex-cli\n"
		"      model: gpt\n"
		"      config_dir: %s\n"
		"  fallbacks:\n"
		"    - provider: codex-cli\n"
		"      model: gpt\n"
		"      config_dir: %s\n",
		first, second, table, own);
	write_config(&fx, rest);
	fx.sink = g_object_new(TEST_TYPE_SINK_CHANNEL, NULL);
	fx_start(&fx);

	g_assert_cmpstr(ask(&fx, "room", "one"), ==, "answer");
	text = recorded_text(&fx);
	line = last_prefixed(text, "account:");
	g_assert_nonnull(line);
	g_assert_true(g_str_has_prefix(line, "account:"));
	g_assert_true(g_str_has_prefix(line + 8, first));
	g_assert_false(g_str_has_prefix(line + 8, second));

	limited = g_build_filename(fx.dir, "limited", NULL);
	g_assert_true(g_file_set_contents(limited, "", -1, NULL));
	g_assert_cmpstr(ask(&fx, "room", "two"), ==, "from-codex");
	g_free(text);
	text = recorded_text(&fx);
	line = last_prefixed(text, "codex:");
	g_assert_nonnull(line);
	g_assert_true(g_str_has_prefix(line + 6, own));
	g_assert_false(g_str_has_prefix(line + 6, table));
	fx_clear(&fx);
}

/* A reload that drops config_dir leaves the next turn on the default. */
static void
test_reload_drops_config_dir(void)
{
	Fx fx = { 0 };
	g_autofree gchar *account = NULL;
	g_autofree gchar *with_dir = NULL;
	g_autofree gchar *text = NULL;
	g_autoptr(GError) error = NULL;
	const gchar *line;
	const gchar *without =
		"ai:\n"
		"  default: main\n"
		"  providers:\n"
		"    - name: main\n"
		"      provider: claude-code\n"
		"      model: opus\n";

	fx.dir = g_dir_make_tmp("lc-turns-XXXXXX", NULL);
	fx.config_path = g_build_filename(fx.dir, "config.yaml", NULL);
	account = g_build_filename(fx.dir, "account", NULL);
	g_assert_cmpint(g_mkdir_with_parents(account, 0700), ==, 0);
	write_account_claude(&fx);
	with_dir = g_strdup_printf(
		"ai:\n"
		"  default: main\n"
		"  providers:\n"
		"    - name: main\n"
		"      provider: claude-code\n"
		"      model: opus\n"
		"      config_dir: %s\n",
		account);
	write_config(&fx, with_dir);
	fx.sink = g_object_new(TEST_TYPE_SINK_CHANNEL, NULL);
	fx_start(&fx);

	g_assert_cmpstr(ask(&fx, "room", "one"), ==, "answer");
	text = recorded_text(&fx);
	line = last_prefixed(text, "account:");
	g_assert_nonnull(line);
	g_assert_true(g_str_has_prefix(line + 8, account));

	write_config(&fx, without);
	g_assert_true(lc_config_reload(lc_app_get_config(fx.app), &error));
	g_assert_no_error(error);
	g_assert_cmpstr(ask(&fx, "room", "two"), ==, "answer");
	g_free(text);
	text = recorded_text(&fx);
	line = last_prefixed(text, "account:");
	g_assert_nonnull(line);
	g_assert_true(g_str_has_prefix(line, "account:\n"));
	fx_clear(&fx);
}

/* A reload that drops command takes it off the open acp client. */
static void
test_reload_drops_command(void)
{
	Fx fx = { 0 };
	LcSession *session;
	AiCliClient *client;
	g_autoptr(GError) error = NULL;
	const gchar *with =
		"ai:\n"
		"  default: agent\n"
		"  providers:\n"
		"    - name: agent\n"
		"      provider: acp\n"
		"      model: m\n"
		"      command: \"/bin/true --from-config\"\n";
	const gchar *without =
		"ai:\n"
		"  default: agent\n"
		"  providers:\n"
		"    - name: agent\n"
		"      provider: acp\n"
		"      model: m\n";

	fx_init(&fx, with);
	session = lc_session_manager_get_or_create(
		lc_app_get_session_manager(fx.app), "api:room");
	g_assert_nonnull(session);
	client = lc_session_get_ai_client(session);
	g_assert_true(AI_IS_ACP_CLIENT(client));
	g_assert_cmpstr(ai_acp_client_get_command(AI_ACP_CLIENT(client)),
	                ==, "/bin/true --from-config");

	write_config(&fx, without);
	g_assert_true(lc_config_reload(lc_app_get_config(fx.app), &error));
	g_assert_no_error(error);
	client = lc_session_get_ai_client(session);
	g_assert_true(AI_IS_ACP_CLIENT(client));
	g_assert_null(ai_acp_client_get_command(AI_ACP_CLIENT(client)));
	fx_clear(&fx);
}

int
main(int argc, char *argv[])
{
	g_autofree gchar *home = NULL;
	g_autofree gchar *cmd = NULL;
	gint ret;

	home = g_dir_make_tmp("lc-turns-home-XXXXXX", NULL);
	/* Before g_test_init(): GLib caches these on first use. */
	g_setenv("HOME", home, TRUE);
	g_setenv("XDG_CONFIG_HOME", home, TRUE);
	g_setenv("XDG_DATA_HOME", home, TRUE);
	g_setenv("XDG_STATE_HOME", home, TRUE);
	g_setenv("XDG_CACHE_HOME", home, TRUE);

	g_test_init(&argc, &argv, NULL);
	/* A refused turn and a reload both log at WARNING. */
	g_log_set_always_fatal(G_LOG_FATAL_MASK | G_LOG_LEVEL_CRITICAL);

	g_test_add_func("/app-turns/link/hears-of-another-channels-turn",
	                test_the_daemon_hears_of_another_channels_turn);
	g_test_add_func("/app-turns/link/hears-of-a-waiting-message",
	                test_the_daemon_hears_of_a_waiting_message);
	g_test_add_func("/app-turns/link/cancel-is-one-rooms",
	                test_cancel_is_one_rooms);
	g_test_add_func("/app-turns/link/cancel-in-a-shared-session",
	                test_cancel_in_a_shared_session);
	g_test_add_func("/app-turns/link/effort-and-deltas",
	                test_effort_and_deltas_of_one_message);
	g_test_add_func("/app-turns/usage/codex-after-a-restart",
	                test_codex_usage_after_a_restart);
	g_test_add_func("/app-turns/usage/failed-turn",
	                test_usage_of_a_failed_turn);
	g_test_add_func("/app-turns/usage/silent-turn",
	                test_usage_of_a_silent_turn);
	g_test_add_func("/app-turns/usage/names-the-model-that-answered",
	                test_usage_names_the_model_that_answered);
	g_test_add_func("/app-turns/usage/cron-turn",
	                test_usage_of_a_cron_turn);
	g_test_add_func("/app-turns/default-provider/no-model-named",
	                test_a_turn_without_a_model_uses_the_default);
	g_test_add_func("/app-turns/start/message-while-connecting",
	                test_a_message_while_connecting_is_new);
	g_test_add_func("/app-turns/budget/refuses-a-turn",
	                test_budget_refuses_a_turn);
	g_test_add_func("/app-turns/reload/whoever-asked",
	                test_reload_is_applied_whoever_asked);
	g_test_add_func("/app-turns/reload/reaches-open-sessions",
	                test_reload_reaches_open_sessions);
	g_test_add_func("/app-turns/swap-model/stays", test_swap_model_stays);
	g_test_add_func("/app-turns/swap-model/pod-set-model-stays",
	                test_pod_set_model_stays);
	g_test_add_func("/app-turns/queue/keeps-model-and-effort",
	                test_queued_messages_keep_their_choice);
	g_test_add_func("/app-turns/queue/keeps-route",
	                test_queued_messages_keep_their_route);
	g_test_add_data_func("/app-turns/order/pre-receive",
	                     GINT_TO_POINTER(HELD_BY_HOOK),
	                     test_messages_are_not_overtaken);
	g_test_add_data_func("/app-turns/order/voice-note",
	                     GINT_TO_POINTER(HELD_BY_VOICE),
	                     test_messages_are_not_overtaken);
	g_test_add_data_func("/app-turns/order/guardian",
	                     GINT_TO_POINTER(HELD_BY_GUARDIAN),
	                     test_messages_are_not_overtaken);
	g_test_add_func("/app-turns/tts/leaves-the-next-turn-typing",
	                test_spoken_reply_leaves_the_next_turn_typing);
	g_test_add_func("/app-turns/session/preview-is-whole-characters",
	                test_preview_is_whole_characters);
	g_test_add_func("/app-turns/session/saved-as-turns-end",
	                test_turns_are_saved_as_they_end);
	g_test_add_func("/app-turns/session/restart-asks-for-a-lost-message",
	                test_restart_asks_for_a_lost_message);
	g_test_add_func("/app-turns/conversations-stay-with-their-cli",
	                test_conversations_stay_with_their_cli);
	g_test_add_func("/app-turns/session/connected-after-the-app",
	                test_connected_after_the_app);
	g_test_add_func("/app-turns/cron/does-not-overlap",
	                test_cron_does_not_overlap);
	g_test_add_func("/app-turns/podomation/events-carry-their-data",
	                test_pod_events_carry_their_data);
	g_test_add_func("/app-turns/podomation/blocks-inbound",
	                test_pod_blocks_inbound);
	g_test_add_func("/app-turns/podomation/blocks-reply",
	                test_pod_blocks_reply);
	g_test_add_func("/app-turns/podomation/modifies-both-ways",
	                test_pod_modifies_both_ways);
	g_test_add_data_func("/app-turns/linked-files/confined",
	                     FLAT_AI "  confine_tools: true\n",
	                     test_linked_workspace_files);
	g_test_add_data_func("/app-turns/linked-files/operator-links",
	                     FLAT_AI, test_linked_workspace_files);
	g_test_add_func("/app-turns/failover/reload-goes-back",
	                test_reload_on_a_fallback);
	g_test_add_func("/app-turns/failover/return-keeps-the-chosen-model",
	                test_return_keeps_the_chosen_model);
	g_test_add_func("/app-turns/account/every-session",
	                test_every_session_gets_the_account);
	g_test_add_func("/app-turns/account/first-dir-wins",
	                test_first_config_dir_wins);
	g_test_add_func("/app-turns/account/reload-drops-dir",
	                test_reload_drops_config_dir);
	g_test_add_func("/app-turns/account/reload-drops-command",
	                test_reload_drops_command);
	ret = g_test_run();

	cmd = g_strdup_printf("rm -rf '%s'", home);
	if (system(cmd) != 0)
		g_warning("could not remove %s", home);
	return ret;
}
