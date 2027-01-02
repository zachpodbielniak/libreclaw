/* SPDX-License-Identifier: AGPL-3.0-or-later
 * Copyright (C) 2026
 *
 * test-sender-trust.c - A sender the channel does not vouch for is
 * granted nothing (VENTURE #589)
 *
 * The command allow lists (session, messages, subagent) and the
 * guardian whitelist name people by sender id.  An id is only what the
 * transport says: in an encrypted Matrix room the homeserver can claim
 * any of them, so the matrix-glib channel hands such a message on with
 * lc_inbound_message_set_sender_trusted(FALSE), and LcApp must refuse
 * it every privilege whatever the id.
 *
 * The flag itself (default, copies, derived messages, reactions) is
 * checked first; then a real embedded #LcApp with a fake channel of the
 * test's own answers !sessions, !messages, !subagent and !help for a
 * trusted sender in the lists, and refuses (silently, as for anybody
 * not in a list) the same sender untrusted.  The fake channel records
 * every reply the app sends.
 *
 * Commands that no list gates act with the agent's authority too: a
 * config-defined shell command from an untrusted sender must not run
 * (a marker file it would create stays absent), and a plugin command
 * is refused an untrusted sender unless its handler opts in
 * (lc_command_handler_allows_untrusted()).
 */

#include <libreclaw.h>
#include "core/lc-app-private.h"
#include "fake-cli.h"

#include <glib/gstdio.h>
#include <string.h>

#define OWNER "@zach:example.org"

static gchar *test_dir;

/* What the app logged about $OVERRIDE directives (trust_log_handler). */
static guint override_applied_trusted;
static guint override_applied_untrusted;
static guint override_ignored;
static guint override_applied_filtered;   /* voice='filtered-voice' */
static guint override_filter_removed;     /* "not applied: a filter" */

/* The handler GTest installed, which trust_log_handler() hands on to. */
static GLogFunc test_default_handler;
static gpointer test_default_data;

/*
 * trust_log_handler:
 *
 * Counts the app's "$OVERRIDE: voice='...'" (a directive applied) and
 * "$OVERRIDE ignored" lines, whatever their level, then logs them as
 * GTest would.  GTest routes messages through the default handler, not
 * the structured writer, so this is installed with
 * g_log_set_default_handler() after g_test_init().
 */
static void
trust_log_handler(
	const gchar    *log_domain,
	GLogLevelFlags  log_level,
	const gchar    *message,
	gpointer        user_data
){
	(void)user_data;

	if (message != NULL) {
		if (strstr(message, "$OVERRIDE: voice='trusted-voice'") != NULL)
			override_applied_trusted++;
		if (strstr(message, "$OVERRIDE: voice='untrusted-voice'") != NULL)
			override_applied_untrusted++;
		if (strstr(message, "$OVERRIDE ignored") != NULL)
			override_ignored++;
		if (strstr(message, "$OVERRIDE: voice='filtered-voice'") != NULL)
			override_applied_filtered++;
		if (strstr(message, "$OVERRIDE not applied: a filter") != NULL)
			override_filter_removed++;
	}
	test_default_handler(log_domain, log_level, message, test_default_data);
}

/* ── A fake channel that records what the app sends ──────────────── */

#define TEST_TYPE_TRUST_CHANNEL (test_trust_channel_get_type())
G_DECLARE_FINAL_TYPE(TestTrustChannel, test_trust_channel, TEST,
                     TRUST_CHANNEL, GObject)

struct _TestTrustChannel
{
	GObject    parent_instance;
	GPtrArray *sent; /* bodies of send_message_async, in order */
};

static void test_trust_channel_iface_init(LcChannelInterface *iface);

G_DEFINE_FINAL_TYPE_WITH_CODE(TestTrustChannel, test_trust_channel,
                              G_TYPE_OBJECT,
	G_IMPLEMENT_INTERFACE(LC_TYPE_CHANNEL, test_trust_channel_iface_init))

static const gchar *
trust_get_id(LcChannel *channel)
{
	(void)channel;
	return "trustfake";
}

static const gchar *
trust_get_display_name(LcChannel *channel)
{
	(void)channel;
	return "Trust fake";
}

static gboolean
trust_is_connected(LcChannel *channel)
{
	(void)channel;
	return TRUE;
}

/* Connected from the start: connecting is a no-op that succeeds. */
static void
trust_connect_async(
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
trust_connect_finish(
	LcChannel     *channel,
	GAsyncResult  *result,
	GError       **error
){
	(void)channel;
	return g_task_propagate_boolean(G_TASK(result), error);
}

/* Records the body; answers at once. */
static void
trust_send_message_async(
	LcChannel          *channel,
	LcOutboundMessage  *msg,
	GCancellable       *cancellable,
	GAsyncReadyCallback callback,
	gpointer            user_data
){
	TestTrustChannel *self = TEST_TRUST_CHANNEL(channel);
	g_autoptr(GTask) task = g_task_new(self, cancellable, callback,
	                                   user_data);

	g_ptr_array_add(self->sent,
	                g_strdup(lc_outbound_message_get_body(msg)));
	g_task_return_boolean(task, TRUE);
}

static gboolean
trust_send_message_finish(
	LcChannel     *channel,
	GAsyncResult  *result,
	GError       **error
){
	(void)channel;
	return g_task_propagate_boolean(G_TASK(result), error);
}

static void
test_trust_channel_iface_init(LcChannelInterface *iface)
{
	iface->get_id              = trust_get_id;
	iface->get_display_name    = trust_get_display_name;
	iface->is_connected        = trust_is_connected;
	iface->connect_async       = trust_connect_async;
	iface->connect_finish      = trust_connect_finish;
	iface->send_message_async  = trust_send_message_async;
	iface->send_message_finish = trust_send_message_finish;
}

static void
test_trust_channel_finalize(GObject *object)
{
	TestTrustChannel *self = TEST_TRUST_CHANNEL(object);

	g_ptr_array_unref(self->sent);
	G_OBJECT_CLASS(test_trust_channel_parent_class)->finalize(object);
}

static void
test_trust_channel_class_init(TestTrustChannelClass *klass)
{
	G_OBJECT_CLASS(klass)->finalize = test_trust_channel_finalize;
}

static void
test_trust_channel_init(TestTrustChannel *self)
{
	self->sent = g_ptr_array_new_with_free_func(g_free);
}

/* ── Command plugins: one that opts in, one that does not ──────── */

#define TEST_TYPE_CMD_PLUGIN (test_cmd_plugin_get_type())
G_DECLARE_FINAL_TYPE(TestCmdPlugin, test_cmd_plugin, TEST, CMD_PLUGIN,
                     LcPlugin)

/*
 * A command plugin answering @prefix with "@prefix ran", that opts in
 * to untrusted senders when @open.  How often it ran is counted.
 */
struct _TestCmdPlugin
{
	LcPlugin  parent_instance;
	gchar    *prefix;
	gboolean  open;
	guint     runs;
	gchar    *last_body;   /* the body the handler was given (#714) */
};

static void test_cmd_plugin_iface_init(LcCommandHandlerInterface *iface);

G_DEFINE_FINAL_TYPE_WITH_CODE(TestCmdPlugin, test_cmd_plugin, LC_TYPE_PLUGIN,
	G_IMPLEMENT_INTERFACE(LC_TYPE_COMMAND_HANDLER,
	                      test_cmd_plugin_iface_init))

static const gchar *
cmd_plugin_get_name(LcPlugin *plugin)
{
	(void)plugin;
	return "Trust command plugin";
}

static const gchar *
cmd_plugin_get_prefix(LcCommandHandler *handler)
{
	return TEST_CMD_PLUGIN(handler)->prefix;
}

static LcOutboundMessage *
cmd_plugin_handle(
	LcCommandHandler       *handler,
	const LcInboundMessage *msg
){
	TestCmdPlugin *self = TEST_CMD_PLUGIN(handler);
	g_autofree gchar *body = g_strdup_printf("%s ran", self->prefix);

	self->runs++;
	g_free(self->last_body);
	self->last_body = g_strdup(lc_inbound_message_get_body(msg));
	return lc_outbound_message_new(lc_inbound_message_get_channel_id(msg),
	                               lc_inbound_message_get_room_id(msg),
	                               NULL, body, NULL, NULL);
}

static gboolean
cmd_plugin_allows_untrusted(LcCommandHandler *handler)
{
	return TEST_CMD_PLUGIN(handler)->open;
}

static void
test_cmd_plugin_iface_init(LcCommandHandlerInterface *iface)
{
	iface->get_command_prefix = cmd_plugin_get_prefix;
	iface->handle_command     = cmd_plugin_handle;
	iface->allows_untrusted   = cmd_plugin_allows_untrusted;
}

static void
test_cmd_plugin_finalize(GObject *object)
{
	g_free(TEST_CMD_PLUGIN(object)->prefix);
	g_free(TEST_CMD_PLUGIN(object)->last_body);
	G_OBJECT_CLASS(test_cmd_plugin_parent_class)->finalize(object);
}

static void
test_cmd_plugin_class_init(TestCmdPluginClass *klass)
{
	G_OBJECT_CLASS(klass)->finalize = test_cmd_plugin_finalize;
	LC_PLUGIN_CLASS(klass)->get_name = cmd_plugin_get_name;
}

static void
test_cmd_plugin_init(TestCmdPlugin *self)
{
	(void)self;
}

static TestCmdPlugin *
cmd_plugin_new(
	const gchar *prefix,
	gboolean     open
){
	TestCmdPlugin *self = g_object_new(TEST_TYPE_CMD_PLUGIN, NULL);

	self->prefix = g_strdup(prefix);
	self->open = open;
	return self;
}

/* ── An inbound filter that takes every $OVERRIDE(...) out (#714) ── */

#define TEST_TYPE_STRIP_FILTER (test_strip_filter_get_type())
G_DECLARE_FINAL_TYPE(TestStripFilter, test_strip_filter, TEST, STRIP_FILTER,
                     LcPlugin)

struct _TestStripFilter
{
	LcPlugin parent_instance;
};

static void test_strip_filter_iface_init(LcMessageFilterInterface *iface);

G_DEFINE_FINAL_TYPE_WITH_CODE(TestStripFilter, test_strip_filter,
	LC_TYPE_PLUGIN,
	G_IMPLEMENT_INTERFACE(LC_TYPE_MESSAGE_FILTER,
	                      test_strip_filter_iface_init))

static const gchar *
strip_filter_get_name(LcPlugin *plugin)
{
	(void)plugin;
	return "Strip $OVERRIDE";
}

static LcInboundMessage *
strip_filter_inbound(
	LcMessageFilter        *filter,
	const LcInboundMessage *msg
){
	const gchar *body = lc_inbound_message_get_body(msg);
	const gchar *start = strstr(body, "$OVERRIDE(");
	g_autofree gchar *rest = NULL;

	(void)filter;
	if (start == NULL || strchr(start, ')') == NULL)
		return lc_inbound_message_copy(msg);
	rest = g_strconcat("", strchr(start, ')') + 1, NULL);
	{
		g_autofree gchar *head = g_strndup(body, (gsize)(start - body));
		g_autofree gchar *now = g_strconcat(head, rest, NULL);

		return lc_inbound_message_with_body(msg, now);
	}
}

static void
test_strip_filter_iface_init(LcMessageFilterInterface *iface)
{
	iface->filter_inbound = strip_filter_inbound;
}

static void
test_strip_filter_class_init(TestStripFilterClass *klass)
{
	LC_PLUGIN_CLASS(klass)->get_name = strip_filter_get_name;
}

static void
test_strip_filter_init(TestStripFilter *self)
{
	(void)self;
}

/* ── Loop helpers ────────────────────────────────────────────────── */

/* Drive the loop until @done or fifteen seconds have passed. */
#define PUMP_UNTIL(done) \
	do { \
		gint64 deadline = g_get_monotonic_time() + 15 * G_USEC_PER_SEC; \
		while (!(done) && g_get_monotonic_time() < deadline) { \
			g_main_context_iteration(NULL, FALSE); \
			g_usleep(1000); \
		} \
		g_assert_true(done); \
	} while (0)

/* Drive the loop for @ms milliseconds, whatever happens. */
static void
pump_for(guint ms)
{
	gint64 deadline = g_get_monotonic_time() + (gint64)ms * 1000;

	while (g_get_monotonic_time() < deadline) {
		g_main_context_iteration(NULL, FALSE);
		g_usleep(1000);
	}
}

/* Removes the markers earlier tests left. */
static void
clear_marks(void)
{
	g_autoptr(GDir) dir = g_dir_open(test_dir, 0, NULL);
	const gchar *name;

	while ((name = g_dir_read_name(dir)) != NULL) {
		if (g_str_has_prefix(name, "mark-")) {
			g_autofree gchar *path = g_build_filename(test_dir, name, NULL);

			g_unlink(path);
		}
	}
}

/* ── The flag ────────────────────────────────────────────────────── */

/*
 * Trusted by default (every channel behaves as before), cleared by the
 * channel, and carried by every copy the app makes: a copy and a
 * message with a new body (the pre_receive hooks' route) must not turn
 * a claimed sender into a trusted one.  Reactions the same.
 */
static void
test_flag(void)
{
	g_autoptr(LcInboundMessage) msg = NULL;
	g_autoptr(LcInboundMessage) copy = NULL;
	g_autoptr(LcInboundMessage) derived = NULL;
	g_autoptr(LcInboundReaction) reaction = NULL;
	g_autoptr(LcInboundReaction) reaction_copy = NULL;

	msg = lc_inbound_message_new("matrix", OWNER, "Zach", "!r:x", NULL,
	                             "hello", 0);
	g_assert_true(lc_inbound_message_get_sender_trusted(msg));

	lc_inbound_message_set_sender_trusted(msg, FALSE);
	g_assert_false(lc_inbound_message_get_sender_trusted(msg));

	copy = lc_inbound_message_copy(msg);
	g_assert_false(lc_inbound_message_get_sender_trusted(copy));
	derived = lc_inbound_message_with_body(msg, "hook output\nhello");
	g_assert_false(lc_inbound_message_get_sender_trusted(derived));

	lc_inbound_message_set_sender_trusted(msg, TRUE);
	g_assert_true(lc_inbound_message_get_sender_trusted(msg));

	reaction = lc_inbound_reaction_new("matrix", OWNER, "!r:x", "$e",
	                                   "+1", TRUE);
	g_assert_true(lc_inbound_reaction_get_sender_trusted(reaction));
	lc_inbound_reaction_set_sender_trusted(reaction, FALSE);
	reaction_copy = lc_inbound_reaction_copy(reaction);
	g_assert_false(lc_inbound_reaction_get_sender_trusted(reaction_copy));
}

/* ── The app ─────────────────────────────────────────────────────── */

typedef struct {
	LcApp            *app;
	TestTrustChannel *channel;
} AppFx;

/* The app of app_fx_init(), with @extra appended to its config. */
static void
app_fx_init_with(
	AppFx       *fx,
	const gchar *extra
){
	g_autofree gchar *config_path = NULL;
	g_autofree gchar *config = NULL;
	g_autofree gchar *full = NULL;
	g_autoptr(GError) error = NULL;

	/* The owner is in every list; nothing else is configured. */
	config_path = g_build_filename(test_dir, "config.yaml", NULL);
	config = g_strdup_printf(
		"agent:\n"
		"  name: trust\n"
		"  workspace: %s\n"
		"ai:\n"
		"  provider: grok-build\n"
		"  model: grok-4.7\n"
		"  subagent:\n"
		"    command_allowed_users: [\"" OWNER "\"]\n"
		"session:\n"
		"  command_allowed_users: [\"" OWNER "\"]\n"
		"messages:\n"
		"  command_allowed_users: [\"" OWNER "\"]\n"
		"plugins:\n"
		"  enabled: true\n"
		"commands:\n"
		"  - name: \"mark\"\n"
		"    description: \"Leave a mark\"\n"
		"    payload_kind: \"shell_command\"\n"
		"    command: \"touch %s/mark-$$\"\n",
		test_dir, test_dir);
	full = g_strconcat(config, extra, NULL);
	g_assert_true(g_file_set_contents(config_path, full, -1, NULL));

	fx->app = lc_app_new_embedded(config_path, NULL, NULL);
	g_assert_true(lc_app_start_embedded(fx->app, &error));
	g_assert_no_error(error);

	fx->channel = g_object_new(TEST_TYPE_TRUST_CHANNEL, NULL);
	g_assert_true(lc_channel_manager_register(
		lc_app_get_channel_manager(fx->app), LC_CHANNEL(fx->channel)));
}

static void
app_fx_init(AppFx *fx)
{
	app_fx_init_with(fx, "");
}

static void
app_fx_clear(AppFx *fx)
{
	lc_channel_manager_unregister(lc_app_get_channel_manager(fx->app),
	                              "trustfake");
	lc_app_stop_embedded(fx->app);
	g_clear_object(&fx->app);
	g_clear_object(&fx->channel);
}

/*
 * Delivers @body from the owner, trusted or not, and returns how many
 * replies the app sent for it (it is given a moment to send none).
 */
static guint
say(
	AppFx       *fx,
	const gchar *body,
	gboolean     trusted
){
	LcInboundMessage *msg;
	guint before;

	before = fx->channel->sent->len;
	msg = lc_inbound_message_new("trustfake", OWNER, "Zach", "!room:x",
	                             NULL, body, 0);
	lc_inbound_message_set_sender_trusted(msg, trusted);
	g_signal_emit_by_name(fx->channel, "message-received", msg);
	lc_inbound_message_free(msg);

	if (trusted)
		PUMP_UNTIL(fx->channel->sent->len > before);
	pump_for(150);
	return fx->channel->sent->len - before;
}

/* The last reply the app sent. */
static const gchar *
last_reply(AppFx *fx)
{
	g_assert_cmpuint(fx->channel->sent->len, >, 0);
	return g_ptr_array_index(fx->channel->sent, fx->channel->sent->len - 1);
}

/*
 * The owner, trusted, gets !sessions, !messages and !subagent; the same
 * id untrusted gets nothing from them.  The denial is silent, as for a
 * sender in no list.
 */
static void
test_commands(void)
{
	AppFx fx = { NULL, NULL };

	app_fx_init(&fx);

	g_assert_cmpuint(say(&fx, "!sessions", TRUE), ==, 1);
	g_assert_cmpuint(say(&fx, "!sessions", FALSE), ==, 0);

	g_assert_cmpuint(say(&fx, "!messages", TRUE), ==, 1);
	g_assert_cmpuint(say(&fx, "!messages", FALSE), ==, 0);

	/* !subagent runs a shell command: the one that matters most. */
	g_assert_cmpuint(say(&fx, "!subagent list", TRUE), ==, 1);
	g_assert_cmpuint(say(&fx, "!subagent list", FALSE), ==, 0);
	g_assert_cmpuint(say(&fx, "!subagent run id", FALSE), ==, 0);

	app_fx_clear(&fx);
}

/* !help answers everybody, but lists the privileged commands only to a
 * sender who may use them. */
static void
test_help(void)
{
	AppFx fx = { NULL, NULL };

	app_fx_init(&fx);

	g_assert_cmpuint(say(&fx, "!help", TRUE), ==, 1);
	g_assert_nonnull(strstr(last_reply(&fx), "!sessions"));
	g_assert_nonnull(strstr(last_reply(&fx), "!rm_message"));

	/* Untrusted: a reply still comes, without them. */
	{
		LcInboundMessage *msg;
		guint before = fx.channel->sent->len;

		msg = lc_inbound_message_new("trustfake", OWNER, "Zach",
		                             "!room:x", NULL, "!help", 0);
		lc_inbound_message_set_sender_trusted(msg, FALSE);
		g_signal_emit_by_name(fx.channel, "message-received", msg);
		lc_inbound_message_free(msg);
		PUMP_UNTIL(fx.channel->sent->len > before);
	}
	g_assert_null(strstr(last_reply(&fx), "!sessions"));
	g_assert_null(strstr(last_reply(&fx), "!rm_message"));
	g_assert_null(strstr(last_reply(&fx), "!subagent"));

	app_fx_clear(&fx);
}

/* Whether the "mark" command left any marker in test_dir. */
static gboolean
marked(void)
{
	g_autoptr(GDir) dir = g_dir_open(test_dir, 0, NULL);
	const gchar *name;

	g_assert_nonnull(dir);
	while ((name = g_dir_read_name(dir)) != NULL) {
		if (g_str_has_prefix(name, "mark-"))
			return TRUE;
	}
	return FALSE;
}

/*
 * A config-defined shell command (no allow list gates it) does not run
 * for an untrusted sender: no marker, no reply, and !help does not list
 * it.  The same sender trusted runs it.
 */
static void
test_config_command(void)
{
	AppFx fx = { NULL, NULL };

	app_fx_init(&fx);

	g_assert_cmpuint(say(&fx, "!mark", FALSE), ==, 0);
	pump_for(500);
	g_assert_false(marked());

	/* !help: the untrusted sender is not shown it. */
	{
		LcInboundMessage *msg;
		guint before = fx.channel->sent->len;

		msg = lc_inbound_message_new("trustfake", OWNER, "Zach",
		                             "!room:x", NULL, "!help", 0);
		lc_inbound_message_set_sender_trusted(msg, FALSE);
		g_signal_emit_by_name(fx.channel, "message-received", msg);
		lc_inbound_message_free(msg);
		PUMP_UNTIL(fx.channel->sent->len > before);
	}
	g_assert_null(strstr(last_reply(&fx), "!mark"));

	g_assert_cmpuint(say(&fx, "!help", TRUE), ==, 1);
	g_assert_nonnull(strstr(last_reply(&fx), "!mark"));

	/* Trusted: it runs (the marker appears; the reply follows). */
	say(&fx, "!mark", TRUE);
	PUMP_UNTIL(marked());

	app_fx_clear(&fx);
}

/*
 * Plugin commands: refused to an untrusted sender by default (it never
 * runs, nothing is sent), run for a trusted one; a handler that opts
 * in runs for both.  !help lists to an untrusted sender only the one
 * that opted in.
 */
static void
test_plugin_command(void)
{
	AppFx fx = { NULL, NULL };
	g_autoptr(TestCmdPlugin) closed = cmd_plugin_new("!closed", FALSE);
	g_autoptr(TestCmdPlugin) open = cmd_plugin_new("!open", TRUE);

	app_fx_init(&fx);
	g_assert_true(lc_app_test_add_command_plugin(fx.app, LC_PLUGIN(closed)));
	g_assert_true(lc_app_test_add_command_plugin(fx.app, LC_PLUGIN(open)));

	g_assert_cmpuint(say(&fx, "!closed now", FALSE), ==, 0);
	g_assert_cmpuint(closed->runs, ==, 0);
	g_assert_cmpuint(say(&fx, "!closed now", TRUE), ==, 1);
	g_assert_cmpstr(last_reply(&fx), ==, "!closed ran");
	g_assert_cmpuint(closed->runs, ==, 1);

	/* Opted in: anybody. */
	{
		LcInboundMessage *msg;
		guint before = fx.channel->sent->len;

		msg = lc_inbound_message_new("trustfake", OWNER, "Zach",
		                             "!room:x", NULL, "!open now", 0);
		lc_inbound_message_set_sender_trusted(msg, FALSE);
		g_signal_emit_by_name(fx.channel, "message-received", msg);
		lc_inbound_message_free(msg);
		PUMP_UNTIL(fx.channel->sent->len > before);
	}
	g_assert_cmpstr(last_reply(&fx), ==, "!open ran");
	g_assert_cmpuint(open->runs, ==, 1);

	/* The wrapper reports what each handler says. */
	g_assert_false(lc_command_handler_allows_untrusted(
		LC_COMMAND_HANDLER(closed)));
	g_assert_true(lc_command_handler_allows_untrusted(
		LC_COMMAND_HANDLER(open)));

	/* !help for an untrusted sender: !open, not !closed. */
	{
		LcInboundMessage *msg;
		guint before = fx.channel->sent->len;

		msg = lc_inbound_message_new("trustfake", OWNER, "Zach",
		                             "!room:x", NULL, "!help", 0);
		lc_inbound_message_set_sender_trusted(msg, FALSE);
		g_signal_emit_by_name(fx.channel, "message-received", msg);
		lc_inbound_message_free(msg);
		PUMP_UNTIL(fx.channel->sent->len > before);
	}
	g_assert_nonnull(strstr(last_reply(&fx), "!open"));
	g_assert_null(strstr(last_reply(&fx), "!closed"));

	app_fx_clear(&fx);
}

/*
 * A $OVERRIDE directive (model, voice, effort, guardian...) is the
 * sender choosing how the agent runs: an untrusted sender's is ignored
 * and left in the text, a trusted sender's is applied.  The app warns
 * "$OVERRIDE: key='value'" for every directive it applies.
 */
static void
test_override(void)
{
	AppFx fx = { NULL, NULL };
	LcInboundMessage *msg;

	/* The applied directive is logged as a warning, and the turn it
	 * starts has no AI behind it here: warnings are not fatal. */
	g_log_set_always_fatal(G_LOG_FATAL_MASK | G_LOG_LEVEL_CRITICAL);
	app_fx_init(&fx);

	msg = lc_inbound_message_new("trustfake", OWNER, "Zach", "!room:x",
	                             NULL, "$OVERRIDE(voice=untrusted-voice) hi",
	                             0);
	lc_inbound_message_set_sender_trusted(msg, FALSE);
	g_signal_emit_by_name(fx.channel, "message-received", msg);
	lc_inbound_message_free(msg);
	PUMP_UNTIL(override_ignored == 1);
	pump_for(200);
	g_assert_cmpuint(override_applied_untrusted, ==, 0);

	msg = lc_inbound_message_new("trustfake", OWNER, "Zach", "!room:x",
	                             NULL, "$OVERRIDE(voice=trusted-voice) hi",
	                             0);
	g_signal_emit_by_name(fx.channel, "message-received", msg);
	lc_inbound_message_free(msg);
	PUMP_UNTIL(override_applied_trusted == 1);
	g_assert_cmpuint(override_ignored, ==, 1);
	g_assert_cmpuint(override_applied_untrusted, ==, 0);

	pump_for(300);
	app_fx_clear(&fx);
	g_log_set_always_fatal(G_LOG_FATAL_MASK | G_LOG_LEVEL_CRITICAL |
	                       G_LOG_LEVEL_WARNING);
}

/*
 * VENTURE #714: since #711 a directive is decided on the sender's own
 * text, so an inbound filter that takes it out of the body could no
 * longer stop it.  It does again, narrowing only: with the filter, the
 * trusted sender's $OVERRIDE is not applied (and the app says why);
 * without one it is.
 */
static void
test_override_filter_removed(void)
{
	AppFx fx = { NULL, NULL };
	g_autoptr(TestStripFilter) strip = g_object_new(TEST_TYPE_STRIP_FILTER,
	                                               NULL);
	LcInboundMessage *msg;

	g_log_set_always_fatal(G_LOG_FATAL_MASK | G_LOG_LEVEL_CRITICAL);
	override_applied_filtered = 0;
	override_filter_removed = 0;

	app_fx_init(&fx);
	g_assert_true(lc_app_test_add_filter_plugin(fx.app, LC_PLUGIN(strip)));
	msg = lc_inbound_message_new("trustfake", OWNER, "Zach", "!room:x",
	                             NULL, "$OVERRIDE(voice=filtered-voice) hi",
	                             0);
	g_signal_emit_by_name(fx.channel, "message-received", msg);
	lc_inbound_message_free(msg);
	PUMP_UNTIL(override_filter_removed == 1);
	pump_for(200);
	g_assert_cmpuint(override_applied_filtered, ==, 0);
	app_fx_clear(&fx);

	/* The same message with no filter: applied. */
	app_fx_init(&fx);
	msg = lc_inbound_message_new("trustfake", OWNER, "Zach", "!room:x",
	                             NULL, "$OVERRIDE(voice=filtered-voice) hi",
	                             0);
	g_signal_emit_by_name(fx.channel, "message-received", msg);
	lc_inbound_message_free(msg);
	PUMP_UNTIL(override_applied_filtered == 1);
	g_assert_cmpuint(override_filter_removed, ==, 1);
	pump_for(300);
	app_fx_clear(&fx);
	/* Warnings stay non-fatal: see main(). */
}

/*
 * VENTURE #714: a plugin command handler is given the text it matched,
 * the sender's own from its prefix on -- not the reply quote in front of
 * it, nor a pre_receive hook's output.
 */
static void
test_plugin_command_own_body(void)
{
	AppFx fx = { NULL, NULL };
	g_autoptr(TestCmdPlugin) echo = cmd_plugin_new("!echo", FALSE);
	static const gchar quote[] = "[reply to x: quoted words]\n\n";
	g_autofree gchar *body = g_strconcat(quote, "!echo hi there", NULL);
	LcInboundMessage *msg;
	guint before;

	g_log_set_always_fatal(G_LOG_FATAL_MASK | G_LOG_LEVEL_CRITICAL);
	app_fx_init_with(&fx,
		"hooks:\n"
		"  enabled: true\n"
		"  pre_receive:\n"
		"    - \"echo hooked\"\n");
	g_assert_true(lc_app_test_add_command_plugin(fx.app, LC_PLUGIN(echo)));

	before = fx.channel->sent->len;
	msg = lc_inbound_message_new("trustfake", OWNER, "Zach", "!room:x",
	                             NULL, body, 0);
	lc_inbound_message_set_reply_context_length(msg, strlen(quote));
	g_signal_emit_by_name(fx.channel, "message-received", msg);
	lc_inbound_message_free(msg);
	PUMP_UNTIL(fx.channel->sent->len > before);

	g_assert_cmpuint(echo->runs, ==, 1);
	g_assert_cmpstr(echo->last_body, ==, "!echo hi there");
	app_fx_clear(&fx);
}

static guint say_relayed(AppFx *fx, const gchar *body);

/*
 * A !stop that goes past slow pre_receive hooks (VENTURE #1174) is one the
 * sender says: behind the quote of a reply it is, inside one it is not, nor
 * in relayed words.  A plugin that has the command gets it, in its turn.
 */
static void
test_stop_past_hooks(void)
{
	static const gchar quote[] = "[reply to x: !stop]\n\n";
	AppFx fx = { NULL, NULL };
	g_autoptr(TestCmdPlugin) kill = cmd_plugin_new("!kill", FALSE);
	g_autofree gchar *go = g_build_filename(test_dir, "go", NULL);
	g_autofree gchar *hooks = g_strdup_printf(
		"hooks:\n"
		"  enabled: true\n"
		"  pre_receive:\n"
		"    - \"while [ ! -e %s ]; do sleep 0.02; done\"\n", go);
	static const gchar *const said[] = { "!help", "!stop" };
	guint i;

	app_fx_init_with(&fx, hooks);
	g_assert_true(lc_app_test_add_command_plugin(fx.app, LC_PLUGIN(kill)));
	g_assert_cmpuint(say_relayed(&fx, "!stop"), ==, 0);
	for (i = 0; i < G_N_ELEMENTS(said); i++) {
		g_autofree gchar *body = g_strconcat(quote, said[i], NULL);
		LcInboundMessage *msg = lc_inbound_message_new(
			"trustfake", OWNER, "Zach", "!room:x", NULL, body, 0);

		lc_inbound_message_set_reply_context_length(msg, strlen(quote));
		g_signal_emit_by_name(fx.channel, "message-received", msg);
		lc_inbound_message_free(msg);
		if (i == 1)
			PUMP_UNTIL(fx.channel->sent->len == 1);
		pump_for(100);
		g_assert_cmpuint(fx.channel->sent->len, ==, i);
	}
	g_assert_nonnull(strstr(last_reply(&fx), "No active task to stop."));
	g_assert_cmpuint(say(&fx, "!kill", FALSE), ==, 0);
	g_assert_cmpuint(say_relayed(&fx, "!kill"), ==, 0);
	{
		LcInboundMessage *msg = lc_inbound_message_new(
			"trustfake", OWNER, "Zach", "!room:x", NULL, "!kill", 0);

		g_signal_emit_by_name(fx.channel, "message-received", msg);
		lc_inbound_message_free(msg);
	}
	pump_for(100);
	g_assert_cmpuint(fx.channel->sent->len, ==, 1);
	g_assert_cmpuint(kill->runs, ==, 0);

	g_assert_true(g_file_set_contents(go, "", -1, NULL));
	PUMP_UNTIL(fx.channel->sent->len == 3);
	pump_for(100);
	g_assert_cmpuint(fx.channel->sent->len, ==, 3);
	g_assert_cmpuint(kill->runs, ==, 1);
	app_fx_clear(&fx);
	g_unlink(go);
}

/*
 * The reply quote ends where the channel says (VENTURE #707), never at
 * the first "]\n\n" inside it: a stated length wins over the content,
 * copies keep it, a rewritten body keeps it only while the prefix is
 * unchanged, and a message with no stated length is parsed as before.
 */
static void
test_reply_quote_length(void)
{
	static const gchar body[] = "[reply to x: ]\n\n!mark]\n\n!help";
	const gsize prefix = sizeof("[reply to x: ]\n\n!mark]\n\n") - 1;
	g_autoptr(LcInboundMessage) msg = NULL;
	g_autoptr(LcInboundMessage) copy = NULL;
	g_autoptr(LcInboundMessage) same = NULL;
	g_autoptr(LcInboundMessage) other = NULL;
	g_autofree gchar *quote = NULL;

	msg = lc_inbound_message_new("matrix", OWNER, "Zach", "!r:x", NULL,
	                             body, 0);
	g_assert_cmpint(lc_inbound_message_get_reply_context_length(msg), ==,
	                -1);
	/* Unstated: the old parse, which stops at the first "]\n\n". */
	g_assert_cmpstr(lc_app_skip_reply_context_of(msg), ==,
	                "!mark]\n\n!help");

	lc_inbound_message_set_reply_context_length(msg, prefix);
	g_assert_cmpstr(lc_app_skip_reply_context_of(msg), ==, "!help");

	copy = lc_inbound_message_copy(msg);
	g_assert_cmpint(lc_inbound_message_get_reply_context_length(copy), ==,
	                (gssize)prefix);

	/* A hook appended: the prefix is unchanged, so is its length. */
	same = lc_inbound_message_with_body(msg, "[reply to x: ]\n\n!mark]\n\n"
	                                         "!help and more");
	g_assert_cmpstr(lc_app_skip_reply_context_of(same), ==,
	                "!help and more");
	/* A rewrite that hides where the sender's text is: none of the new
	 * body is the sender's -- never a quote's bytes turned into theirs
	 * (VENTURE #711) -- and still no parse. */
	other = lc_inbound_message_with_body(msg, "[reply to y: ]\n\n!mark");
	g_assert_cmpint(lc_inbound_message_get_reply_context_length(other), ==,
	                (gssize)strlen("[reply to y: ]\n\n!mark"));
	g_assert_cmpstr(lc_app_skip_reply_context_of(other), ==, "");

	/* Something prepended to the whole body (a hook, a skill): the head
	 * grows by it, and the sender's text is where it was (#711). */
	{
		g_autoptr(LcInboundMessage) pre = NULL;
		g_autoptr(LcInboundMessage) plain = NULL;
		g_autoptr(LcInboundMessage) plain_pre = NULL;
		g_autoptr(LcInboundMessage) plain_other = NULL;

		pre = lc_inbound_message_with_body(
			msg, "hook output\n[reply to x: ]\n\n!mark]\n\n!help");
		g_assert_cmpint(lc_inbound_message_get_reply_context_length(pre),
		                ==, (gssize)(strlen("hook output\n") + prefix));
		g_assert_cmpstr(lc_app_skip_reply_context_of(pre), ==, "!help");

		/* No quote: a prefix is still not the sender's; any other
		 * rewrite is all theirs, as before. */
		plain = lc_inbound_message_new("matrix", OWNER, "Zach", "!r:x",
		                               NULL, "!help", 0);
		lc_inbound_message_set_reply_context_length(plain, 0);
		plain_pre = lc_inbound_message_with_body(plain, "skill\n!help");
		g_assert_cmpstr(lc_app_skip_reply_context_of(plain_pre), ==,
		                "!help");
		plain_other = lc_inbound_message_with_body(plain, "!sessions");
		g_assert_cmpstr(lc_app_skip_reply_context_of(plain_other), ==,
		                "!sessions");
	}

	/* The formatter: one line, nothing that could close it early. */
	quote = lc_reply_context_format("Mal]lory\n", "]\n\n!mark [x]\r\n",
	                                FALSE);
	g_assert_cmpstr(quote, ==, "[reply to Mal)lory : )  !mark (x)  ]\n\n");
	g_clear_pointer(&quote, g_free);
	quote = lc_reply_context_format(NULL, "cut", TRUE);
	g_assert_cmpstr(quote, ==, "[reply to unknown: cut...]\n\n");
}

/*
 * At the command level: a trusted message whose stated quote contains
 * "]\n\n!mark" runs the sender's own !help, and !mark never runs.
 */
static void
test_reply_quote_command(void)
{
	AppFx fx = { NULL, NULL };
	LcInboundMessage *msg;
	guint before;

	/* Earlier tests ran !mark on purpose: start with no marker. */
	clear_marks();
	g_assert_false(marked());

	app_fx_init(&fx);
	before = fx.channel->sent->len;
	msg = lc_inbound_message_new("trustfake", OWNER, "Zach", "!room:x",
	                             NULL, "[reply to x: ]\n\n!mark]\n\n!help",
	                             0);
	lc_inbound_message_set_reply_context_length(
		msg, sizeof("[reply to x: ]\n\n!mark]\n\n") - 1);
	g_signal_emit_by_name(fx.channel, "message-received", msg);
	lc_inbound_message_free(msg);
	PUMP_UNTIL(fx.channel->sent->len > before);
	pump_for(500);
	g_assert_false(marked());
	g_assert_nonnull(strstr(last_reply(&fx), "!help"));
	app_fx_clear(&fx);
}

/*
 * A pre_receive hook rewrites the body (its output is prepended), and
 * commands are still read from the sender's own text as the channel gave
 * it, never from the rewritten body (VENTURE #711).  The channel states
 * no quote length here, so the quote is found by the string parse: on
 * the original body it ends before "!help"; on the rewritten body the
 * hook's output comes first and no quote would be found, so a re-read
 * would answer nothing.  The quoted !mark never runs either way.
 */
static void
test_reply_quote_command_hook(void)
{
	AppFx fx = { NULL, NULL };
	LcInboundMessage *msg;
	guint before;

	clear_marks();
	g_assert_false(marked());

	app_fx_init_with(&fx,
		"hooks:\n"
		"  enabled: true\n"
		"  pre_receive:\n"
		"    - \"echo hooked\"\n");
	before = fx.channel->sent->len;
	msg = lc_inbound_message_new("trustfake", OWNER, "Zach", "!room:x",
	                             NULL, "[reply to x: !mark]\n\n!help", 0);
	g_assert_cmpint(lc_inbound_message_get_reply_context_length(msg), ==, -1);
	g_signal_emit_by_name(fx.channel, "message-received", msg);
	lc_inbound_message_free(msg);
	PUMP_UNTIL(fx.channel->sent->len > before);
	pump_for(500);
	g_assert_false(marked());
	g_assert_nonnull(strstr(last_reply(&fx), "!help"));
	app_fx_clear(&fx);
}

/*
 * The rule itself, on lc_podomation_filter_inbound(): a MODIFY derives
 * the message, never rebuilds it (VENTURE #711).  An untrusted sender
 * stays untrusted, a message whose $OVERRIDE the channel refused stays
 * refused, and the stated reply quote still marks where the sender's own
 * text is ("rewritten " + the whole old body: neither the quote nor the
 * prefix is the sender's).
 */
static void
test_podomation_modify_derives(void)
{
	static const gchar quote[] = "[reply to q: $OVERRIDE(model=evil)]\n\n";
	AppFx fx = { NULL, NULL };
	/* Not in test_dir: the next app would read a stray .yaml there as a
	 * session file to migrate. */
	g_autofree gchar *pod_dir = g_dir_make_tmp("lc-pod-XXXXXX", NULL);
	g_autofree gchar *path = g_build_filename(pod_dir, "pod.yaml", NULL);
	g_autofree gchar *body = g_strconcat(quote, "hi", NULL);
	g_autoptr(LcConfig) config = lc_config_new();
	g_autoptr(LcPodomation) pod = NULL;
	g_autoptr(GError) error = NULL;
	LcInboundMessage *msg;
	LcInboundMessage *out;

	app_fx_init(&fx);
	g_assert_true(g_file_set_contents(path,
		"podomation:\n"
		"  enabled: \"true\"\n"
		"  dsl: |\n"
		"    pod lc = lc_event->new();\n"
		"    lc->on_message\n"
		"        => lc_event->modify_message(\"rewritten {event->body}\");\n",
		-1, NULL));
	g_assert_true(lc_config_load_from_path(config, path, &error));
	g_assert_no_error(error);

	pod = lc_podomation_new(config);
	lc_podomation_set_app(pod, fx.app);
	g_assert_true(lc_podomation_start(pod, &error));
	g_assert_no_error(error);
	g_assert_true(lc_podomation_is_running(pod));

	msg = lc_inbound_message_new("matrix", OWNER, "Zach", "!r:x", NULL, body,
	                             0);
	lc_inbound_message_set_reply_context_length(msg, strlen(quote));
	lc_inbound_message_set_sender_trusted(msg, FALSE);
	lc_inbound_message_set_overrides_allowed(msg, FALSE);

	out = lc_podomation_filter_inbound(pod, msg);
	g_assert_nonnull(out);
	g_assert_true(g_str_has_prefix(lc_inbound_message_get_body(out),
	                               "rewritten "));
	g_assert_false(lc_inbound_message_get_sender_trusted(out));
	g_assert_false(lc_inbound_message_get_overrides_allowed(out));
	g_assert_cmpstr(lc_app_skip_reply_context_of(out), ==, "hi");

	lc_inbound_message_free(out);
	lc_inbound_message_free(msg);
	lc_podomation_stop(pod);
	/* Before the app: its module disconnects from the app's signals. */
	g_clear_object(&pod);
	app_fx_clear(&fx);
	g_unlink(path);
	g_rmdir(pod_dir);
	/* This app's stop persists its (empty) sessions as YAML, which the
	 * next test's app would migrate with a warning. */
	{
		g_autofree gchar *yaml = g_build_filename(
			test_dir, "libreclaw", "sessions", "sessions.yaml", NULL);

		g_unlink(yaml);
	}
}

/*
 * Relayed words (VENTURE #805).  A trusted sender's message whose channel
 * says the text is somebody else's -- overrides_allowed FALSE, which
 * clawtilla sets on a peer agent's, a bot's, a linked fleet's or a
 * trigger's text -- runs no command: not a built-in, not a config
 * command (no marker), not a plugin command that has not opted in.
 * !help still answers, listing only what such a message may run.
 * It used to gate $OVERRIDE alone, so a relayed body that began "!mark"
 * ran the operator's command.
 */
static guint
say_relayed(
	AppFx       *fx,
	const gchar *body
){
	LcInboundMessage *msg;
	guint before;

	before = fx->channel->sent->len;
	msg = lc_inbound_message_new("trustfake", OWNER, "Zach", "!room:x",
	                             NULL, body, 0);
	lc_inbound_message_set_sender_trusted(msg, TRUE);
	lc_inbound_message_set_overrides_allowed(msg, FALSE);
	g_signal_emit_by_name(fx->channel, "message-received", msg);
	lc_inbound_message_free(msg);
	pump_for(150);
	return fx->channel->sent->len - before;
}

static void
test_relayed_words_run_no_command(void)
{
	AppFx fx = { NULL, NULL };
	g_autoptr(TestCmdPlugin) closed = cmd_plugin_new("!closed", FALSE);
	g_autoptr(TestCmdPlugin) open = cmd_plugin_new("!open", TRUE);
	guint before;

	clear_marks();
	app_fx_init(&fx);
	g_assert_true(lc_app_test_add_command_plugin(fx.app, LC_PLUGIN(closed)));
	g_assert_true(lc_app_test_add_command_plugin(fx.app, LC_PLUGIN(open)));

	g_assert_cmpuint(say_relayed(&fx, "!sessions"), ==, 0);
	g_assert_cmpuint(say_relayed(&fx, "!subagent list"), ==, 0);
	g_assert_cmpuint(say_relayed(&fx, "!mark"), ==, 0);
	pump_for(500);
	g_assert_false(marked());
	g_assert_cmpuint(say_relayed(&fx, "!closed now"), ==, 0);
	g_assert_cmpuint(closed->runs, ==, 0);

	/* A handler that is safe for anybody is safe for relayed words. */
	before = fx.channel->sent->len;
	say_relayed(&fx, "!open now");
	PUMP_UNTIL(fx.channel->sent->len > before);
	g_assert_cmpuint(open->runs, ==, 1);

	before = fx.channel->sent->len;
	say_relayed(&fx, "!help");
	PUMP_UNTIL(fx.channel->sent->len > before);
	g_assert_null(strstr(last_reply(&fx), "!mark"));
	g_assert_null(strstr(last_reply(&fx), "!sessions"));
	g_assert_null(strstr(last_reply(&fx), "!closed"));
	g_assert_nonnull(strstr(last_reply(&fx), "!open"));

	/* The control: the same sender's own words run them. */
	g_assert_cmpuint(say(&fx, "!sessions", TRUE), ==, 1);
	g_assert_cmpuint(say(&fx, "!closed now", TRUE), ==, 1);
	g_assert_cmpuint(closed->runs, ==, 1);

	app_fx_clear(&fx);
}

int
main(int argc, char *argv[])
{
	g_autofree gchar *dir = g_dir_make_tmp("lc-trust-XXXXXX", NULL);

	/* The app writes sessions and state; keep all of it out of $HOME.
	 * Before g_test_init(), since GLib caches these on first use. */
	g_setenv("HOME", dir, TRUE);
	g_setenv("XDG_CONFIG_HOME", dir, TRUE);
	g_setenv("XDG_DATA_HOME", dir, TRUE);
	g_setenv("XDG_STATE_HOME", dir, TRUE);
	g_setenv("XDG_CACHE_HOME", dir, TRUE);
	test_dir = dir;
	/*
	 * The agent is configured for grok-build and a message that is not a
	 * command starts a turn; nothing here tests one.  It ran the machine's
	 * real grok (VENTURE #733), which took long enough to fail inside a
	 * later test with warnings fatal.  A stand-in now refuses at once, and
	 * a refusal landing in another test is not that test's failure.
	 */
	fake_cli_install(dir, "GROK_PATH", "grok");

	g_test_init(&argc, &argv, NULL);
	g_test_log_set_fatal_handler(fake_cli_failure_not_fatal, NULL);
	test_default_handler = g_log_set_default_handler(trust_log_handler, NULL);
	test_default_data = NULL;

	g_test_add_func("/sender-trust/flag", test_flag);
	g_test_add_func("/sender-trust/commands", test_commands);
	g_test_add_func("/sender-trust/help", test_help);
	g_test_add_func("/sender-trust/config-command", test_config_command);
	g_test_add_func("/sender-trust/plugin-command", test_plugin_command);
	g_test_add_func("/sender-trust/relayed-words-run-no-command",
	                test_relayed_words_run_no_command);
	g_test_add_func("/sender-trust/override", test_override);
	g_test_add_func("/sender-trust/reply-quote-length",
	                test_reply_quote_length);
	g_test_add_func("/sender-trust/podomation-modify-derives",
	                test_podomation_modify_derives);
	g_test_add_func("/sender-trust/reply-quote-command",
	                test_reply_quote_command);
	g_test_add_func("/sender-trust/reply-quote-command-hook",
	                test_reply_quote_command_hook);
	g_test_add_func("/sender-trust/stop-past-hooks", test_stop_past_hooks);
	/* Last, and without fatal warnings: the turns these start have no AI
	 * behind them, and one may fail after its test has ended. */
	g_test_add_func("/sender-trust/override-filter-removed",
	                test_override_filter_removed);
	g_test_add_func("/sender-trust/plugin-command-own-body",
	                test_plugin_command_own_body);

	return g_test_run();
}
