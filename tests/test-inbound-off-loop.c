/* SPDX-License-Identifier: AGPL-3.0-or-later
 * Copyright (C) 2026
 *
 * test-inbound-off-loop.c - Inbound processing never waits on a child
 * process on the main loop (VENTURE #712, #596)
 *
 * #712: post_receive hooks ran with g_spawn_sync() inside the inbound
 * handler, and so did the guardian hook.  A hook that slept two seconds
 * stalled every channel, timer and the API for two seconds.  They run
 * on a worker now, the session's messages are released in the order
 * they arrived, and each command has a deadline (hooks.timeout_seconds).
 *
 * #596: a config `commands:` shell_command was forked with
 * g_subprocess_new() in the same handler.  lc_spawn_test_set_stall_ms()
 * makes every spawn slow wherever it runs, which is how a test can tell
 * the fork happens on a worker.
 *
 * Each "off the loop" test runs a heartbeat on the app's context and
 * asserts that it kept firing -- and that handing the message over
 * returned at once -- while the slow part ran.  A test phrased in terms
 * of the result could not tell the two versions apart.
 */

#include <libreclaw.h>
#include "util/lc-spawn.h"

#include <glib/gstdio.h>
#include <string.h>

#include "command-gate.h"
#include "fake-cli.h"

/* ── The heartbeat ──────────────────────────────────────────────── */

typedef struct {
	gint64 last;      /* when it last fired, monotonic us */
	gint64 max_gap;   /* the longest the loop went without it */
	guint  beats;
} Heartbeat;

static gboolean
heartbeat_tick(gpointer user_data)
{
	Heartbeat *hb = user_data;
	gint64     now = g_get_monotonic_time();

	if (now - hb->last > hb->max_gap)
		hb->max_gap = now - hb->last;
	hb->last = now;
	hb->beats++;
	return G_SOURCE_CONTINUE;
}

/* The longest gap so far, counting the one still open. */
static gint64
heartbeat_gap(Heartbeat *hb)
{
	gint64 open = g_get_monotonic_time() - hb->last;

	return MAX(hb->max_gap, open);
}

/* ── An app with the hooks a test asks for ─────────────────────── */

static guint  order_len;
static gchar  order[8];          /* the models applied, in order */

/* Records "$OVERRIDE: model='X'" in applying order; logs the rest. */
static void
order_log(
	const gchar    *domain,
	GLogLevelFlags  level,
	const gchar    *message,
	gpointer        user_data
){
	const gchar *m;

	(void)user_data;
	if (message != NULL &&
	    (m = strstr(message, "$OVERRIDE: model='")) != NULL &&
	    order_len < sizeof(order) - 1)
		order[order_len++] = m[strlen("$OVERRIDE: model='")];
	g_log_default_handler(domain, level, message, NULL);
}

/*
 * hook_app_new:
 * @post_receive: the one post_receive command
 *
 * An embedded app with that hook, and the guardian (model off) with a
 * guardian hook that appends the body it is given to guardian-body:
 * the guardian runs after every rewrite, so that file is the text the
 * AI would see.
 */
static GateFx *
hook_app_new(const gchar *post_receive)
{
	GateFx *fx = g_new0(GateFx, 1);
	g_autofree gchar *config_path = NULL;
	g_autofree gchar *config = NULL;
	g_autofree gchar *quoted = NULL;
	g_autoptr(GError) error = NULL;

	fx->dir = g_dir_make_tmp("lc-offloop-XXXXXX", NULL);
	config_path = g_build_filename(fx->dir, "config.yaml", NULL);
	quoted = g_strescape(post_receive, NULL);
	config = g_strdup_printf(
		"agent:\n"
		"  name: offloop\n"
		"  workspace: %s\n"
		"ai:\n"
		"  provider: grok-build\n"
		"  model: grok-4.7\n"
		"hooks:\n"
		"  enabled: \"true\"\n"
		"  post_receive:\n"
		"    - \"%s\"\n"
		"  channels:\n"
		"    matrix:\n"
		"      guardian:\n"
		"        - \"printf '%%s\\\\n' \\\"$LC_HOOK_BODY\\\" >> "
		"%s/guardian-body\"\n"
		"guardian:\n"
		"  enabled: \"true\"\n"
		"  override_whitelist:\n"
		"    - \"@nobody:example.org\"\n"
		"  model:\n"
		"    enabled: \"false\"\n",
		fx->dir, quoted, fx->dir);
	g_assert_true(g_file_set_contents(config_path, config, -1, NULL));

	/* An applied $OVERRIDE is a warning, and the turn has no AI. */
	g_log_set_always_fatal(G_LOG_FATAL_MASK | G_LOG_LEVEL_CRITICAL);
	fx->log_id = g_log_set_handler("LibreClaw",
	                               G_LOG_LEVEL_MASK | G_LOG_FLAG_FATAL |
	                               G_LOG_FLAG_RECURSION,
	                               order_log, NULL);

	fx->app = lc_app_new_embedded(config_path, NULL, NULL);
	g_assert_true(lc_app_start_embedded(fx->app, &error));
	g_assert_no_error(error);

	fx->channel = g_object_new(GATE_TYPE_CHANNEL, NULL);
	g_assert_true(lc_channel_manager_register(
		lc_app_get_channel_manager(fx->app), LC_CHANNEL(fx->channel)));
	return fx;
}

/* What the guardian hook has seen so far, or "". */
static gchar *
guardian_seen(GateFx *fx)
{
	g_autofree gchar *path = g_build_filename(fx->dir, "guardian-body",
	                                          NULL);
	gchar *body = NULL;

	if (!g_file_get_contents(path, &body, NULL, NULL))
		return g_strdup("");
	return body;
}

/* Iterates the default context until @needle is in guardian-body
 * (or @seconds pass), and returns the file. */
static gchar *
wait_guardian(GateFx *fx, const gchar *needle, guint seconds)
{
	gint64 deadline = g_get_monotonic_time() +
	                  (gint64)seconds * G_USEC_PER_SEC;

	for (;;) {
		gchar *seen = guardian_seen(fx);

		if (strstr(seen, needle) != NULL ||
		    g_get_monotonic_time() >= deadline)
			return seen;
		g_free(seen);
		g_main_context_iteration(NULL, FALSE);
		g_usleep(1000);
	}
}

static LcInboundMessage *
message(const gchar *body)
{
	return lc_inbound_message_new("matrix", "@alice:example.org", "Alice",
	                              "!room:example.org", NULL, body, 0);
}

/* ── #712 ──────────────────────────────────────────────────────── */

/*
 * A post_receive hook that takes two seconds: the hand-over returns at
 * once, the heartbeat never misses 500 ms, and the hook's output still
 * reaches the text the AI sees.
 */
static void
test_post_receive_off_loop(void)
{
	GateFx *fx = hook_app_new("sleep 2; echo slow-hook-output");
	g_autoptr(LcInboundMessage) msg = message("hello there");
	g_autofree gchar *seen = NULL;
	Heartbeat hb = { 0 };
	guint     beat_id;
	gint64    t0;
	gint64    emit_us;

	hb.last = g_get_monotonic_time();
	beat_id = g_timeout_add(20, heartbeat_tick, &hb);

	t0 = g_get_monotonic_time();
	g_signal_emit_by_name(fx->channel, "message-received", msg);
	emit_us = g_get_monotonic_time() - t0;

	/* The message comes last, and the shell writes a line at a time. */
	seen = wait_guardian(fx, "hello there", 15);
	g_test_message("hand-over took %" G_GINT64_FORMAT " us, longest "
	               "heartbeat gap %" G_GINT64_FORMAT " us; guardian saw: %s",
	               emit_us, heartbeat_gap(&hb), seen);
	g_source_remove(beat_id);

	g_assert_cmpint(emit_us, <, 500 * 1000);
	g_assert_cmpint(heartbeat_gap(&hb), <, 500 * 1000);
	g_assert_cmpuint(hb.beats, >, 20);
	g_assert_nonnull(strstr(seen, "slow-hook-output"));
	g_assert_nonnull(strstr(seen, "hello there"));
	gate_free(fx);
}

/*
 * Two messages to one session; the first one's hook is slower.  They
 * are released (and their $OVERRIDE applied) in the order they came:
 * running the hooks on a worker must not let the second overtake.
 */
static void
test_post_receive_in_order(void)
{
	GateFx *fx = hook_app_new(
		"case \"$LC_HOOK_BODY\" in *first*) sleep 2;; esac; echo hooked");
	g_autoptr(LcInboundMessage) first =
		message("$OVERRIDE(model=a) first");
	g_autoptr(LcInboundMessage) second =
		message("$OVERRIDE(model=b) second");
	g_autofree gchar *seen = NULL;

	order_len = 0;
	memset(order, 0, sizeof(order));

	g_signal_emit_by_name(fx->channel, "message-received", first);
	g_signal_emit_by_name(fx->channel, "message-received", second);

	/* The guardian hook appends; wait for both, then for the log. */
	seen = wait_guardian(fx, "first", 15);
	g_free(seen);
	seen = wait_guardian(fx, "second", 15);
	gate_pump_for(300);
	g_test_message("applied in order: '%s'; guardian saw: %s", order, seen);

	g_assert_nonnull(strstr(seen, "first"));
	g_assert_nonnull(strstr(seen, "second"));
	g_assert_cmpstr(order, ==, "ab");
	gate_free(fx);
}

/*
 * A hook that never exits is killed at hooks.timeout_seconds -- the
 * pipeline with it: a backgrounded child holding stdout would otherwise
 * keep the read open after the shell died.
 */
static void
test_hook_timeout(void)
{
	g_autoptr(LcHooks) hooks = lc_hooks_new();
	const gchar *cmds[] = { "sleep 30 & echo early; wait", NULL };
	const gchar *quick[] = { "echo fine", NULL };
	g_autofree gchar *out = NULL;
	g_autofree gchar *fine = NULL;
	gint64 t0;

	g_assert_cmpuint(lc_hooks_get_timeout_seconds(hooks), ==,
	                 LC_HOOKS_DEFAULT_TIMEOUT_SECONDS);
	lc_hooks_set_timeout_seconds(hooks, 1);
	lc_hooks_set_commands(hooks, LC_HOOK_POST_RECEIVE, (GStrv)cmds);

	/* The kill is logged as a warning, which is the point. */
	g_log_set_always_fatal(G_LOG_FATAL_MASK | G_LOG_LEVEL_CRITICAL);
	t0 = g_get_monotonic_time();
	out = lc_hooks_run(hooks, LC_HOOK_POST_RECEIVE, "matrix", NULL, NULL,
	                   NULL, "body", NULL, NULL, NULL, NULL);
	g_log_set_always_fatal(G_LOG_FATAL_MASK | G_LOG_LEVEL_CRITICAL |
	                       G_LOG_LEVEL_WARNING);
	g_assert_cmpint(g_get_monotonic_time() - t0, <, 5 * G_USEC_PER_SEC);
	g_assert_cmpint(g_get_monotonic_time() - t0, >=, 900 * 1000);
	/* Killed: a timed-out command's output is not used. */
	g_assert_null(out);

	/* And a quick one is unaffected. */
	lc_hooks_set_commands(hooks, LC_HOOK_POST_RECEIVE, (GStrv)quick);
	fine = lc_hooks_run(hooks, LC_HOOK_POST_RECEIVE, "matrix", NULL, NULL,
	                    NULL, "body", NULL, NULL, NULL, NULL);
	/* each command's stdout, then a newline of its own, as always */
	g_assert_cmpstr(fine, ==, "fine\n\n");

	/* The copy keeps the deadline (lc_hooks_run_async() runs a copy). */
	{
		g_autoptr(LcHooks) copy = lc_hooks_copy(hooks);

		g_assert_cmpuint(lc_hooks_get_timeout_seconds(copy), ==, 1);
	}
}

/* hooks.timeout_seconds reaches the LcHooks the app runs. */
static void
test_hook_timeout_config(void)
{
	g_autofree gchar *dir = g_dir_make_tmp("lc-offloop-XXXXXX", NULL);
	g_autofree gchar *path = g_build_filename(dir, "config.yaml", NULL);
	g_autoptr(LcConfig) config = lc_config_new();
	g_autoptr(GError) error = NULL;
	LcHooks *hooks;

	g_assert_true(g_file_set_contents(path,
		"hooks:\n"
		"  enabled: true\n"
		"  timeout_seconds: 7\n"
		"  post_receive: [\"true\"]\n", -1, NULL));
	g_assert_true(lc_config_load_from_path(config, path, &error));
	g_assert_no_error(error);
	hooks = lc_config_get_hooks(config);
	g_assert_nonnull(hooks);
	g_assert_cmpuint(lc_hooks_get_timeout_seconds(hooks), ==, 7);

	g_unlink(path);
	g_rmdir(dir);
}

/* ── #596 ──────────────────────────────────────────────────────── */

/*
 * "!mark" (a shell_command) with every spawn stalled for two seconds:
 * the hand-over returns at once and the heartbeat keeps time, and the
 * command still runs and answers.
 */
static void
test_command_spawn_off_loop(void)
{
	GateFx *fx = gate_new();
	g_autoptr(LcInboundMessage) msg = message("!mark");
	Heartbeat hb = { 0 };
	guint     beat_id;
	gint64    t0;
	gint64    emit_us;
	gint64    deadline;

	lc_spawn_test_set_stall_ms(2000);
	hb.last = g_get_monotonic_time();
	beat_id = g_timeout_add(20, heartbeat_tick, &hb);

	t0 = g_get_monotonic_time();
	g_signal_emit_by_name(fx->channel, "message-received", msg);
	emit_us = g_get_monotonic_time() - t0;

	deadline = g_get_monotonic_time() + 15 * G_USEC_PER_SEC;
	while (fx->channel->sent->len == 0 &&
	       g_get_monotonic_time() < deadline)
	{
		g_main_context_iteration(NULL, FALSE);
		g_usleep(1000);
	}
	g_test_message("hand-over took %" G_GINT64_FORMAT " us, longest "
	               "heartbeat gap %" G_GINT64_FORMAT " us",
	               emit_us, heartbeat_gap(&hb));
	g_source_remove(beat_id);
	lc_spawn_test_set_stall_ms(0);

	g_assert_cmpint(emit_us, <, 500 * 1000);
	g_assert_cmpint(heartbeat_gap(&hb), <, 500 * 1000);
	g_assert_true(gate_marked(fx));
	g_assert_cmpstr(gate_last_reply(fx), ==,
	                "(command completed, no output)");
	gate_free(fx);
}

int
main(int argc, char *argv[])
{
	g_autofree gchar *dir = g_dir_make_tmp("lc-offloop-home-XXXXXX", NULL);

	/* The app writes sessions and state; keep all of it out of $HOME.
	 * Before g_test_init(), since GLib caches these on first use. */
	g_setenv("HOME", dir, TRUE);
	g_setenv("XDG_CONFIG_HOME", dir, TRUE);
	g_setenv("XDG_DATA_HOME", dir, TRUE);
	g_setenv("XDG_STATE_HOME", dir, TRUE);
	g_setenv("XDG_CACHE_HOME", dir, TRUE);
	/* Its apps' turns run a stand-in, never a real grok (#733). */
	fake_cli_install(dir, "GROK_PATH", "grok");

	g_test_init(&argc, &argv, NULL);

	g_test_add_func("/inbound-off-loop/post-receive/off-loop",
	                test_post_receive_off_loop);
	g_test_add_func("/inbound-off-loop/post-receive/in-order",
	                test_post_receive_in_order);
	g_test_add_func("/inbound-off-loop/hooks/timeout",
	                test_hook_timeout);
	g_test_add_func("/inbound-off-loop/hooks/timeout-config",
	                test_hook_timeout_config);
	g_test_add_func("/inbound-off-loop/commands/spawn-off-loop",
	                test_command_spawn_off_loop);

	return g_test_run();
}
