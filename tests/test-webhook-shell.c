/* SPDX-License-Identifier: AGPL-3.0-or-later
 * Copyright (C) 2026
 *
 * test-webhook-shell.c - A webhook body is data, never shell code
 * (VENTURE #761)
 *
 * A shell_command endpoint spliced the request body into its command
 * text and ran it with `/bin/sh -c`, so an issue titled `$(touch x)`
 * ran as the agent; and stdin was never piped, so the documented
 * `jq ...` examples read the daemon's own stdin instead of the body.
 *
 * A real embedded #LcApp with a webhook channel and a fake target
 * channel of the test's own: the endpoint's ::request-received is
 * emitted as the HTTP handler would emit it, and the fake records what
 * the command printed.  A marker file the body would create if it were
 * run stays absent.
 */

#include <libreclaw.h>
#include "channel/lc-webhook-channel-private.h"

#include <glib/gstdio.h>
#include <string.h>

static gchar *test_dir;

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

/* ── The app ─────────────────────────────────────────────────────── */

typedef struct {
	LcApp           *app;
	TestSinkChannel *sink;
	LcWebhookChannel *webhook;
	LcWebhookEndpoint *endpoint;
} AppFx;

/* An app whose one webhook endpoint runs @shell_command into "sink". */
static void
app_fx_init(
	AppFx       *fx,
	const gchar *shell_command
){
	g_autofree gchar *config_path = NULL;
	g_autofree gchar *creds_path = NULL;
	g_autofree gchar *config = NULL;
	g_autoptr(GError) error = NULL;
	LcChannel *channel;

	creds_path = g_build_filename(test_dir, "webhook-tokens.yaml", NULL);
	g_assert_true(g_file_set_contents(creds_path,
		"tokens:\n  - name: test\n    value: token\n", -1, NULL));
	config_path = g_build_filename(test_dir, "config.yaml", NULL);
	config = g_strdup_printf(
		"agent:\n"
		"  name: hook\n"
		"  workspace: %s\n"
		"ai:\n"
		"  provider: claude-code\n"
		"  model: sonnet\n"
		"channels:\n"
		"  webhook:\n"
		"    enabled: true\n"
		"    listen_port: 0\n"
		"    bind_address: 127.0.0.1\n"
		"    credentials_file: %s\n",
		test_dir, creds_path);
	g_assert_true(g_file_set_contents(config_path, config, -1, NULL));

	fx->app = lc_app_new_embedded(config_path, NULL, NULL);
	g_assert_true(lc_app_start_embedded(fx->app, &error));
	g_assert_no_error(error);

	fx->sink = g_object_new(TEST_TYPE_SINK_CHANNEL, NULL);
	g_assert_true(lc_channel_manager_register(
		lc_app_get_channel_manager(fx->app), LC_CHANNEL(fx->sink)));

	channel = lc_channel_manager_get_channel(
		lc_app_get_channel_manager(fx->app), "webhook");
	g_assert_nonnull(channel);
	fx->webhook = LC_WEBHOOK_CHANNEL(channel);

	/* The endpoint as the channel would hand it to the handler. */
	{
		g_autoptr(GPtrArray) rooms = g_ptr_array_new();
		g_autoptr(GPtrArray) targets = g_ptr_array_new_with_free_func(
			(GDestroyNotify)lc_webhook_target_free);

		g_ptr_array_add(rooms, (gpointer)"room");
		g_ptr_array_add(targets, lc_webhook_target_new("sink", rooms, NULL));
		fx->endpoint = lc_webhook_endpoint_new("shell", "/webhook/shell",
		                                       targets, "shell_command",
		                                       shell_command, NULL, NULL);
	}
}

static void
app_fx_clear(AppFx *fx)
{
	lc_channel_manager_unregister(lc_app_get_channel_manager(fx->app),
	                              "sink");
	lc_app_stop_embedded(fx->app);
	g_clear_object(&fx->app);
	g_clear_pointer(&fx->endpoint, lc_webhook_endpoint_free);
	g_clear_object(&fx->sink);
}

static gboolean
watchdog_fired(gpointer data)
{
	g_error("the webhook command sent nothing within 20 seconds");
	return G_SOURCE_REMOVE;
}

/* Emits the endpoint's request with @body and waits for the output. */
static const gchar *
deliver(
	AppFx       *fx,
	const gchar *body
){
	GSource *watchdog;
	guint before = fx->sink->sent->len;

	watchdog = g_timeout_source_new_seconds(20);
	g_source_set_callback(watchdog, watchdog_fired, NULL, NULL);
	g_source_attach(watchdog, NULL);

	g_signal_emit_by_name(fx->webhook, "request-received", fx->endpoint, body,
	                      "token");
	while (fx->sink->sent->len == before)
		g_main_context_iteration(NULL, TRUE);

	g_source_destroy(watchdog);
	g_source_unref(watchdog);
	return g_ptr_array_index(fx->sink->sent, before);
}

/*
 * The body reaches the command on stdin, in $LC_WEBHOOK_BODY and in
 * place of {{body}}, byte for byte -- and the command substitution,
 * backquotes and `;` in it never run.
 */
static void
test_body_is_data(void)
{
	AppFx fx = { 0 };
	g_autofree gchar *marker = g_build_filename(test_dir, "pwned", NULL);
	g_autofree gchar *body = NULL;
	g_autofree gchar *want = NULL;
	const gchar *got;

	body = g_strdup_printf("title $(touch %s) `touch %s`; touch %s \"'",
	                       marker, marker, marker);
	app_fx_init(&fx, "printf 'arg=%s|' {{body}}; printf 'sq=%s|' '{{body}}'; "
	                 "printf 'dq=%s|' \"<{{body}}>\"; printf 'stdin='; cat; "
	                 "printf '|env=%s|%s' \"$LC_WEBHOOK_BODY\" "
	                 "\"$LC_WEBHOOK_ENDPOINT\"");

	got = deliver(&fx, body);
	want = g_strdup_printf("arg=%s|sq=%s|dq=<%s>|stdin=%s|env=%s|shell",
	                       body, body, body, body, body);
	g_assert_cmpstr(got, ==, want);
	g_assert_false(g_file_test(marker, G_FILE_TEST_EXISTS));

	app_fx_clear(&fx);
}

/*
 * The documented jq form reads the body from stdin.  Without the pipe
 * it read the daemon's stdin, which under `make test` is whatever the
 * harness left there.
 */
static void
test_jq_style_reads_stdin(void)
{
	AppFx fx = { 0 };

	app_fx_init(&fx, "tr 'a-z' 'A-Z'");
	g_assert_cmpstr(deliver(&fx, "hello webhook"), ==, "HELLO WEBHOOK");
	app_fx_clear(&fx);
}

/* A body too large for one environment string is still on stdin, and
 * the command still starts. */
static void
test_large_body_on_stdin(void)
{
	AppFx fx = { 0 };
	g_autofree gchar *body = g_strnfill(LC_WEBHOOK_BODY_ENV_MAX + 4096, 'z');
	const gchar *got;

	app_fx_init(&fx, "wc -c | tr -d ' '; printf 'env=%s' "
	                 "\"${LC_WEBHOOK_BODY:-unset}\"");
	got = deliver(&fx, body);
	g_assert_cmpstr(got, ==, "102400\nenv=unset");
	app_fx_clear(&fx);
}

/*
 * A command that never reads its stdin still has its output delivered
 * (VENTURE #882).  The body was piped and communicate() failed with
 * EPIPE once the child exited without reading it -- always for a body
 * over the pipe buffer, sometimes below -- and the output was dropped
 * with a warning.  Both sizes, and a child that closes stdin first.
 */
static void
test_unread_stdin_keeps_output(void)
{
	AppFx fx = { 0 };
	g_autofree gchar *big = g_strnfill(200000, 'b');

	app_fx_init(&fx, "echo ran");
	g_assert_cmpstr(deliver(&fx, big), ==, "ran\n");
	g_assert_cmpstr(deliver(&fx, "small"), ==, "ran\n");
	app_fx_clear(&fx);

	app_fx_init(&fx, "exec 0<&-; printf 'closed'");
	g_assert_cmpstr(deliver(&fx, big), ==, "closed");
	app_fx_clear(&fx);
}

int
main(int argc, char *argv[])
{
	g_autofree gchar *home = NULL;
	g_autofree gchar *cmd = NULL;
	gint ret;

	home = g_dir_make_tmp("lc-webhook-shell-home-XXXXXX", NULL);
	g_assert_nonnull(home);
	/* Before g_test_init(): GLib caches these on first use.  The
	 * default state dir is shared with every other test in this
	 * container.  A sessions.yaml left there is migrated on the
	 * next start, and that warning aborts this process. */
	g_setenv("HOME", home, TRUE);
	g_setenv("XDG_CONFIG_HOME", home, TRUE);
	g_setenv("XDG_DATA_HOME", home, TRUE);
	g_setenv("XDG_STATE_HOME", home, TRUE);
	g_setenv("XDG_CACHE_HOME", home, TRUE);

	g_test_init(&argc, &argv, NULL);
	test_dir = g_dir_make_tmp("lc-webhook-shell-XXXXXX", NULL);
	g_assert_nonnull(test_dir);

	g_test_add_func("/webhook-shell/body-is-data", test_body_is_data);
	g_test_add_func("/webhook-shell/jq-style-reads-stdin",
	                test_jq_style_reads_stdin);
	g_test_add_func("/webhook-shell/large-body-on-stdin",
	                test_large_body_on_stdin);
	g_test_add_func("/webhook-shell/unread-stdin-keeps-output",
	                test_unread_stdin_keeps_output);

	ret = g_test_run();

	cmd = g_strdup_printf("rm -rf '%s'", home);
	if (system(cmd) != 0)
		g_warning("could not remove %s", home);

	{
		g_autofree gchar *config = g_build_filename(test_dir,
		                                            "config.yaml", NULL);

		g_autofree gchar *creds = g_build_filename(test_dir,
		                                           "webhook-tokens.yaml",
		                                           NULL);

		g_unlink(config);
		g_unlink(creds);
		g_rmdir(test_dir);
	}
	g_free(test_dir);
	return ret;
}
