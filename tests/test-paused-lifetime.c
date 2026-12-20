/*
 * test-paused-lifetime.c - A paused HTTP request outlives neither its
 *                          server nor its client (VENTURE #803)
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of libreclaw.
 *
 * POST /api/v1/inject (synchronous mode) and the dashboard's
 * /api/chat/send pause their request until a turn ends, which can be
 * minutes.  Both kept the server and the message as borrowed pointers
 * "held by pause", and a pause holds nothing: a stop or reload during
 * the turn freed the server, and a client hanging up freed the message,
 * and the completion then wrote into both.
 *
 * Each test starts a turn whose CLI is a stand-in that marks a file and
 * sleeps, waits for the mark (the turn is running), stops and drops the
 * server, cancels the client, and waits for the turn to end.  Under
 * ASan the old code is a heap-use-after-free in the completion; in a
 * release build it is a crash or silent corruption.
 */

#include "libreclaw.h"

#include <glib/gstdio.h>
#include <json-glib/json-glib.h>
#include <libsoup/soup.h>
#include <stdlib.h>
#include <string.h>


static gchar *test_dir;
static gchar *mark_path;

/* The CLI: says the turn started, then takes a second and fails. */
static void
install_slow_cli(void)
{
	g_autofree gchar *bin = g_build_filename(test_dir, "bin", NULL);
	g_autofree gchar *path = g_build_filename(bin, "claude", NULL);
	g_autofree gchar *script = g_strdup_printf(
		"#!/bin/sh\n"
		"touch '%s'\n"
		"sleep 1\n"
		"echo 'stand-in claude: no AI behind this test' >&2\n"
		"exit 1\n", mark_path);

	g_assert_cmpint(g_mkdir_with_parents(bin, 0700), ==, 0);
	g_assert_true(g_file_set_contents(path, script, -1, NULL));
	g_assert_cmpint(g_chmod(path, 0700), ==, 0);
	g_setenv("CLAUDE_CODE_PATH", path, TRUE);
}

static gboolean
watchdog_fired(gpointer data)
{
	g_error("%s did not happen within 30 seconds", (const gchar *)data);
	return G_SOURCE_REMOVE;
}

static gboolean
tick(gpointer data)
{
	(void)data;
	return G_SOURCE_CONTINUE;
}

/* Iterates @ctx until @cond(@data), with a watchdog naming @what. */
static void
wait_until(
	GMainContext *ctx,
	gboolean    (*cond)(gpointer),
	gpointer      data,
	const gchar  *what
){
	GSource *w = g_timeout_source_new_seconds(30);
	GSource *t = g_timeout_source_new(25);

	g_source_set_callback(w, watchdog_fired, (gpointer)what, NULL);
	g_source_attach(w, ctx);
	/* A tick, so a condition nothing on the loop signals is re-read. */
	g_source_set_callback(t, tick, NULL, NULL);
	g_source_attach(t, ctx);
	while (!cond(data))
		g_main_context_iteration(ctx, TRUE);
	g_source_destroy(t);
	g_source_unref(t);
	g_source_destroy(w);
	g_source_unref(w);
}

static gboolean
mark_exists(gpointer data)
{
	(void)data;
	return g_file_test(mark_path, G_FILE_TEST_EXISTS);
}

static gboolean
session_idle(gpointer data)
{
	return !lc_session_is_busy(LC_SESSION(data));
}

static void
on_request_done(
	GObject      *src,
	GAsyncResult *res,
	gpointer      user_data
){
	gboolean *done = user_data;
	g_autoptr(GBytes) body = NULL;

	body = soup_session_send_and_read_finish(SOUP_SESSION(src), res, NULL);
	*done = TRUE;
}

static gboolean
flag_set(gpointer data)
{
	return *(gboolean *)data;
}

/* Starts a POST of @json with @headers to @url, answered into @done. */
static void
post_async(
	SoupSession  *session,
	const gchar  *url,
	const gchar  *header_name,
	const gchar  *header_value,
	const gchar  *json,
	GCancellable *cancellable,
	gboolean     *done
){
	g_autoptr(SoupMessage) msg = soup_message_new("POST", url);
	g_autoptr(GBytes) bytes = g_bytes_new(json, strlen(json));

	soup_message_headers_append(soup_message_get_request_headers(msg),
	                            header_name, header_value);
	soup_message_set_request_body_from_bytes(msg, "application/json",
	                                         bytes);
	soup_session_send_and_read_async(session, msg, G_PRIORITY_DEFAULT,
	                                 cancellable, on_request_done, done);
}

/* Stop the server mid-turn, hang up, and let the turn end. */
static void
test_inject_outlives_server_and_client(void)
{
	g_autoptr(GMainContext) ctx = g_main_context_new();
	g_autoptr(LcSessionManager) mgr = NULL;
	g_autoptr(SoupSession) client = NULL;
	g_autoptr(GCancellable) cancel = g_cancellable_new();
	g_autoptr(GError) error = NULL;
	g_autofree gchar *creds = g_build_filename(test_dir, "api.yaml", NULL);
	g_autofree gchar *url = NULL;
	LcApiServer *srv;
	LcSession *session;
	gboolean done = FALSE;

	g_main_context_push_thread_default(ctx);
	g_unlink(mark_path);
	mgr = lc_session_manager_new(4, -1, "sonnet", "sys", test_dir);

	g_assert_true(g_file_set_contents(creds,
		"keys:\n  - name: t\n    key: injectsecret\n    scopes: [inject]\n",
		-1, NULL));
	srv = lc_api_server_new(NULL, mgr, NULL, NULL, NULL, NULL, NULL);
	g_assert_true(lc_api_server_load_credentials(srv, creds, &error));
	g_assert_no_error(error);
	g_assert_true(lc_api_server_start(srv, "127.0.0.1", 0, &error));
	g_assert_no_error(error);

	url = g_strdup_printf("http://127.0.0.1:%u/api/v1/inject",
	                      lc_api_server_get_port(srv));
	client = soup_session_new();
	post_async(client, url, "Authorization", "Bearer injectsecret",
	           "{\"channel\":\"local\",\"room\":\"r\",\"message\":\"hi\"}",
	           cancel, &done);

	wait_until(ctx, mark_exists, NULL, "the inject's turn starting");
	session = lc_session_manager_get_or_create(mgr, "local:r");
	g_assert_nonnull(session);
	g_assert_true(lc_session_is_busy(session));

	/* The server goes (a stop or reload), and so does the client. */
	lc_api_server_stop(srv);
	g_object_unref(srv);
	g_cancellable_cancel(cancel);
	wait_until(ctx, flag_set, &done, "the client's request ending");

	/* The turn ends now, into a server and a message that are gone. */
	wait_until(ctx, session_idle, session, "the turn ending");
	while (g_main_context_pending(ctx))
		g_main_context_iteration(ctx, FALSE);

	g_clear_object(&client);
	g_main_context_pop_thread_default(ctx);
	g_unlink(creds);
}

typedef struct {
	GBytes  *body;
	gboolean done;
} GetResult;

static void
on_get_done(
	GObject      *src,
	GAsyncResult *res,
	gpointer      user_data
){
	GetResult *r = user_data;

	r->body = soup_session_send_and_read_finish(SOUP_SESSION(src), res,
	                                            NULL);
	r->done = TRUE;
}

static gboolean
get_done(gpointer data)
{
	return ((GetResult *)data)->done;
}

/* GETs the dashboard's CSRF token, iterating @ctx (the server's). */
static gchar *
dashboard_token(
	GMainContext *ctx,
	SoupSession  *client,
	guint         port
){
	g_autofree gchar *url = g_strdup_printf("http://127.0.0.1:%u/api/csrf",
	                                        port);
	g_autoptr(SoupMessage) msg = soup_message_new("GET", url);
	g_autoptr(JsonParser) parser = json_parser_new();
	GetResult r = { NULL, FALSE };
	gchar *token;

	soup_session_send_and_read_async(client, msg, G_PRIORITY_DEFAULT, NULL,
	                                 on_get_done, &r);
	wait_until(ctx, get_done, &r, "GET /api/csrf");
	g_assert_nonnull(r.body);
	g_assert_true(json_parser_load_from_data(parser,
		g_bytes_get_data(r.body, NULL), (gssize)g_bytes_get_size(r.body),
		NULL));
	token = g_strdup(json_object_get_string_member(
		json_node_get_object(json_parser_get_root(parser)), "csrf_token"));
	g_bytes_unref(r.body);
	return token;
}

/* The same through the dashboard's chat. */
static void
test_dashboard_chat_outlives_dashboard_and_client(void)
{
	g_autoptr(GMainContext) ctx = g_main_context_new();
	g_autoptr(LcSessionManager) mgr = NULL;
	g_autoptr(SoupSession) client = NULL;
	g_autoptr(GCancellable) cancel = g_cancellable_new();
	g_autoptr(GError) error = NULL;
	g_autofree gchar *url = NULL;
	g_autofree gchar *token = NULL;
	LcDashboard *dash;
	LcSession *session;
	gboolean done = FALSE;
	guint port;

	g_main_context_push_thread_default(ctx);
	g_unlink(mark_path);
	mgr = lc_session_manager_new(4, -1, "sonnet", "sys", test_dir);

	dash = lc_dashboard_new(NULL, mgr, NULL, NULL, test_dir);
	g_assert_true(lc_dashboard_start(dash, "127.0.0.1", 0, &error));
	g_assert_no_error(error);
	port = lc_dashboard_get_port(dash);

	client = soup_session_new();
	token = dashboard_token(ctx, client, port);
	url = g_strdup_printf("http://127.0.0.1:%u/api/chat/send", port);
	post_async(client, url, "X-CSRF-Token", token,
	           "{\"message\":\"hi\",\"session_key\":\"dash:life\"}",
	           cancel, &done);

	wait_until(ctx, mark_exists, NULL, "the dashboard chat's turn starting");
	session = lc_session_manager_get_or_create(mgr, "dash:life");
	g_assert_nonnull(session);
	g_assert_true(lc_session_is_busy(session));

	lc_dashboard_stop(dash);
	g_object_unref(dash);
	g_cancellable_cancel(cancel);
	wait_until(ctx, flag_set, &done, "the client's request ending");

	wait_until(ctx, session_idle, session, "the turn ending");
	while (g_main_context_pending(ctx))
		g_main_context_iteration(ctx, FALSE);

	g_clear_object(&client);
	g_main_context_pop_thread_default(ctx);
}

int
main(int argc, char *argv[])
{
	gint ret;

	g_test_init(&argc, &argv, NULL);
	/*
	 * The stand-in fails every turn on purpose, and the session warns
	 * about it from wherever the turn ends; criticals stay fatal.
	 */
	g_log_set_always_fatal(G_LOG_FATAL_MASK | G_LOG_LEVEL_CRITICAL);

	test_dir = g_dir_make_tmp("lc-paused-XXXXXX", NULL);
	g_assert_nonnull(test_dir);
	mark_path = g_build_filename(test_dir, "turn-started", NULL);
	install_slow_cli();

	g_test_add_func("/paused-lifetime/inject",
	                test_inject_outlives_server_and_client);
	g_test_add_func("/paused-lifetime/dashboard-chat",
	                test_dashboard_chat_outlives_dashboard_and_client);

	ret = g_test_run();

	{
		g_autofree gchar *bin = g_build_filename(test_dir, "bin", NULL);
		g_autofree gchar *cli = g_build_filename(bin, "claude", NULL);
		g_autofree gchar *cmd = NULL;

		g_unlink(cli);
		g_rmdir(bin);
		g_unlink(mark_path);
		/* The session manager may have left its own files here. */
		cmd = g_strdup_printf("rm -rf '%s'", test_dir);
		if (system(cmd) != 0)
			g_warning("could not remove %s", test_dir);
	}
	g_free(mark_path);
	g_free(test_dir);
	return ret;
}
