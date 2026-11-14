/* SPDX-License-Identifier: AGPL-3.0-or-later
 * Copyright (C) 2026
 *
 * test-http.c - A credential never crosses a redirect
 *
 * libsoup follows a 3xx by default and re-sends every header it was
 * given, Authorization included.  The decisive test is therefore not
 * "an error came back" but "the second server never saw the request":
 * two loopback servers, the first redirecting to the second, and a count
 * of what reached the second one.
 *
 * The rest pins the wording.  The error is read by an operator in a log
 * and by an agent in a tool reply, so it must name where the redirect
 * pointed -- and only the origin, because a path or query can carry a
 * token of its own.
 */

#include <libreclaw.h>

#include "util/lc-http.h"

#include <string.h>

/* ------------------------------------------------------------------ */
/* Pure decision                                                       */
/* ------------------------------------------------------------------ */

/* Only the statuses libsoup would itself follow are refusals. */
static void
test_refusal_only_for_followed_statuses(void)
{
    static const guint not_redirects[] = { 200, 204, 300, 304, 400, 401, 500 };
    static const guint redirects[]     = { 301, 302, 303, 307, 308 };
    guint i;

    for (i = 0; i < G_N_ELEMENTS(not_redirects); i++) {
        g_assert_null(lc_http_redirect_refusal("https://a.example/x",
                                               not_redirects[i],
                                               "https://b.example/"));
    }
    for (i = 0; i < G_N_ELEMENTS(redirects); i++) {
        g_autoptr(GError) e = lc_http_redirect_refusal("https://a.example/x",
                                                       redirects[i],
                                                       "https://b.example/");

        g_assert_error(e, G_IO_ERROR, G_IO_ERROR_PERMISSION_DENIED);
    }
}

/* Cross-origin: both origins named, nothing after them. */
static void
test_refusal_names_origins_only(void)
{
    g_autoptr(GError) e = NULL;

    e = lc_http_redirect_refusal(
        "https://matrix.example:8448/_matrix/client/v3/sync?since=s1",
        307,
        "https://evil.example/collect?access_token=syt_secret#frag");

    g_assert_error(e, G_IO_ERROR, G_IO_ERROR_PERMISSION_DENIED);
    g_assert_nonnull(strstr(e->message, "https://matrix.example:8448"));
    g_assert_nonnull(strstr(e->message, "https://evil.example"));
    g_assert_nonnull(strstr(e->message, "307"));
    g_assert_null(strstr(e->message, "syt_secret"));
    g_assert_null(strstr(e->message, "collect"));
    g_assert_null(strstr(e->message, "_matrix"));
    g_assert_null(strstr(e->message, "since="));
}

/* Same origin: the path is what to configure, so it is named. */
static void
test_refusal_same_origin_names_path(void)
{
    g_autoptr(GError) e = NULL;

    e = lc_http_redirect_refusal("http://127.0.0.1:5005/v1/tts", 308,
                                 "/v1/tts/");

    g_assert_error(e, G_IO_ERROR, G_IO_ERROR_PERMISSION_DENIED);
    g_assert_nonnull(strstr(e->message, "same server"));
    g_assert_nonnull(strstr(e->message, "/v1/tts/"));
}

static void
test_refusal_without_location(void)
{
    g_autoptr(GError) none = NULL;
    g_autoptr(GError) junk = NULL;

    none = lc_http_redirect_refusal("https://a.example/", 302, NULL);
    g_assert_error(none, G_IO_ERROR, G_IO_ERROR_PERMISSION_DENIED);
    g_assert_nonnull(strstr(none->message, "no Location"));

    junk = lc_http_redirect_refusal(NULL, 302, "::not a uri::");
    g_assert_error(junk, G_IO_ERROR, G_IO_ERROR_PERMISSION_DENIED);
}

/* An IPv6 literal is bracketed, or the origin is unreadable. */
static void
test_refusal_ipv6_origin(void)
{
    g_autoptr(GError) e = NULL;

    e = lc_http_redirect_refusal("http://[::1]:8081/api", 302,
                                 "http://[fe80::1]:9/x");
    g_assert_error(e, G_IO_ERROR, G_IO_ERROR_PERMISSION_DENIED);
    g_assert_nonnull(strstr(e->message, "http://[::1]:8081"));
    g_assert_nonnull(strstr(e->message, "http://[fe80::1]:9"));
}

/* The flag follows the declaration, and only the credentialed one. */
static void
test_message_new_sets_flag(void)
{
    g_autoptr(SoupMessage) with = NULL;
    g_autoptr(SoupMessage) without = NULL;

    with = lc_http_message_new("GET", "http://127.0.0.1/",
                               LC_HTTP_CARRIES_CREDENTIALS);
    without = lc_http_message_new("GET", "http://127.0.0.1/",
                                  LC_HTTP_NO_CREDENTIALS);

    g_assert_nonnull(with);
    g_assert_nonnull(without);
    g_assert_cmpuint(soup_message_get_flags(with) & SOUP_MESSAGE_NO_REDIRECT,
                     ==, SOUP_MESSAGE_NO_REDIRECT);
    g_assert_cmpuint(soup_message_get_flags(without) & SOUP_MESSAGE_NO_REDIRECT,
                     ==, 0);
    g_assert_null(lc_http_message_new("GET", "not a url",
                                      LC_HTTP_CARRIES_CREDENTIALS));
}

/* ------------------------------------------------------------------ */
/* Against real servers                                                */
/* ------------------------------------------------------------------ */

typedef struct {
    SoupServer *origin;        /* answers 302 to @target */
    SoupServer *target;        /* counts what reaches it */
    gchar      *origin_url;
    gchar      *target_url;
    guint       target_hits;
    gchar      *target_auth;   /* the Authorization it last saw */
} Fixture;

static gchar *
server_url(SoupServer *server)
{
    GSList *uris = soup_server_get_uris(server);
    gchar  *s;

    g_assert_nonnull(uris);
    s = g_uri_to_string(uris->data);
    g_slist_free_full(uris, (GDestroyNotify)g_uri_unref);
    return s;
}

static void
on_origin(SoupServer        *server,
          SoupServerMessage *msg,
          const char        *path,
          GHashTable        *query,
          gpointer           user_data)
{
    Fixture *f = user_data;
    g_autofree gchar *location = NULL;

    (void)server;
    (void)query;

    /* /self redirects within this server; anything else leaves it. */
    if (g_strcmp0(path, "/self") == 0) {
        soup_server_message_set_redirect(msg, SOUP_STATUS_FOUND, "/landed");
        return;
    }
    if (g_strcmp0(path, "/landed") == 0) {
        soup_server_message_set_status(msg, SOUP_STATUS_OK, NULL);
        soup_server_message_set_response(msg, "text/plain",
                                         SOUP_MEMORY_STATIC, "same", 4);
        return;
    }

    location = g_strdup_printf("%scollect?token=leak", f->target_url);
    soup_server_message_set_redirect(msg, SOUP_STATUS_TEMPORARY_REDIRECT,
                                     location);
}

static void
on_target(SoupServer        *server,
          SoupServerMessage *msg,
          const char        *path,
          GHashTable        *query,
          gpointer           user_data)
{
    Fixture *f = user_data;
    const gchar *auth;

    (void)server;
    (void)path;
    (void)query;

    f->target_hits++;
    auth = soup_message_headers_get_one(
        soup_server_message_get_request_headers(msg), "Authorization");
    g_free(f->target_auth);
    f->target_auth = g_strdup(auth);

    soup_server_message_set_status(msg, SOUP_STATUS_OK, NULL);
    soup_server_message_set_response(msg, "text/plain",
                                     SOUP_MEMORY_STATIC, "payload", 7);
}

static void
fixture_set_up(Fixture *f, gconstpointer data)
{
    g_autoptr(GError) error = NULL;

    (void)data;
    memset(f, 0, sizeof(*f));

    f->origin = soup_server_new(NULL, NULL);
    f->target = soup_server_new(NULL, NULL);
    soup_server_add_handler(f->origin, NULL, on_origin, f, NULL);
    soup_server_add_handler(f->target, NULL, on_target, f, NULL);

    g_assert_true(soup_server_listen_local(f->origin, 0,
                                           SOUP_SERVER_LISTEN_IPV4_ONLY,
                                           &error));
    g_assert_no_error(error);
    g_assert_true(soup_server_listen_local(f->target, 0,
                                           SOUP_SERVER_LISTEN_IPV4_ONLY,
                                           &error));
    g_assert_no_error(error);

    f->origin_url = server_url(f->origin);
    f->target_url = server_url(f->target);
}

static void
fixture_tear_down(Fixture *f, gconstpointer data)
{
    (void)data;
    g_clear_object(&f->origin);
    g_clear_object(&f->target);
    g_free(f->origin_url);
    g_free(f->target_url);
    g_free(f->target_auth);
}

typedef struct {
    GMainLoop    *loop;
    GBytes       *body;
    GInputStream *stream;
    GError       *error;
} Wait;

static void
on_read_done(GObject *source, GAsyncResult *res, gpointer user_data)
{
    Wait *w = user_data;

    w->body = lc_http_send_and_read_finish(SOUP_SESSION(source), res,
                                           &w->error);
    g_main_loop_quit(w->loop);
}

static void
on_send_done(GObject *source, GAsyncResult *res, gpointer user_data)
{
    Wait *w = user_data;

    w->stream = lc_http_send_finish(SOUP_SESSION(source), res, &w->error);
    g_main_loop_quit(w->loop);
}

/*
 * The servers run on this thread's main context, so a synchronous send
 * from here would wait on a reply nobody can produce.  Every live test
 * sends asynchronously and spins the loop until the reply is in.
 */
static GBytes *
send_and_read_wait(SoupSession *session, SoupMessage *msg, GError **error)
{
    Wait w = { 0 };

    w.loop = g_main_loop_new(NULL, FALSE);
    soup_session_send_and_read_async(session, msg, G_PRIORITY_DEFAULT,
                                     NULL, on_read_done, &w);
    g_main_loop_run(w.loop);
    g_main_loop_unref(w.loop);

    if (w.error != NULL)
        g_propagate_error(error, w.error);
    return w.body;
}

static void
on_raw_read_done(GObject *source, GAsyncResult *res, gpointer user_data)
{
    Wait *w = user_data;

    w->body = soup_session_send_and_read_finish(SOUP_SESSION(source), res,
                                                &w->error);
    g_main_loop_quit(w->loop);
}

/* As above, without the redirect check: to look at the 3xx itself. */
static GBytes *
raw_send_and_read_wait(SoupSession *session, SoupMessage *msg,
                       GError **error)
{
    Wait w = { 0 };

    w.loop = g_main_loop_new(NULL, FALSE);
    soup_session_send_and_read_async(session, msg, G_PRIORITY_DEFAULT,
                                     NULL, on_raw_read_done, &w);
    g_main_loop_run(w.loop);
    g_main_loop_unref(w.loop);

    if (w.error != NULL)
        g_propagate_error(error, w.error);
    return w.body;
}

static SoupMessage *
bearer_message(const gchar *url, LcHttpCredentials credentials)
{
    SoupMessage *msg = lc_http_message_new("GET", url, credentials);

    g_assert_nonnull(msg);
    soup_message_headers_replace(soup_message_get_request_headers(msg),
                                 "Authorization", "Bearer s3cret");
    return msg;
}

/*
 * The heart of it: a credentialed request is refused, the error names
 * the target origin, and the target never sees a request -- on the
 * read-the-body path and the stream path alike.
 */
static void
test_credentialed_request_never_reaches_target(Fixture *f, gconstpointer d)
{
    g_autoptr(SoupSession) session = soup_session_new();
    g_autoptr(SoupMessage) msg = NULL;
    g_autoptr(SoupMessage) msg2 = NULL;
    g_autofree gchar *url = g_strdup_printf("%sapi", f->origin_url);
    g_autofree gchar *target_origin = NULL;
    Wait w = { 0 };

    (void)d;
    w.loop = g_main_loop_new(NULL, FALSE);

    msg = bearer_message(url, LC_HTTP_CARRIES_CREDENTIALS);
    soup_session_send_and_read_async(session, msg, G_PRIORITY_DEFAULT,
                                     NULL, on_read_done, &w);
    g_main_loop_run(w.loop);

    g_assert_null(w.body);
    g_assert_error(w.error, G_IO_ERROR, G_IO_ERROR_PERMISSION_DENIED);
    target_origin = g_strndup(f->target_url, strlen(f->target_url) - 1);
    g_assert_nonnull(strstr(w.error->message, target_origin));
    g_assert_null(strstr(w.error->message, "token=leak"));
    g_assert_cmpuint(f->target_hits, ==, 0);
    g_clear_error(&w.error);

    msg2 = bearer_message(url, LC_HTTP_CARRIES_CREDENTIALS);
    soup_session_send_async(session, msg2, G_PRIORITY_DEFAULT,
                            NULL, on_send_done, &w);
    g_main_loop_run(w.loop);

    g_assert_null(w.stream);
    g_assert_error(w.error, G_IO_ERROR, G_IO_ERROR_PERMISSION_DENIED);
    g_assert_cmpuint(f->target_hits, ==, 0);
    g_clear_error(&w.error);

    g_main_loop_unref(w.loop);
}

/* Undeclared-secret requests still follow, as libsoup always did. */
static void
test_uncredentialed_request_follows(Fixture *f, gconstpointer d)
{
    g_autoptr(SoupSession) session = soup_session_new();
    g_autoptr(SoupMessage) msg = NULL;
    g_autofree gchar *url = g_strdup_printf("%sapi", f->origin_url);
    Wait w = { 0 };

    (void)d;
    w.loop = g_main_loop_new(NULL, FALSE);

    msg = lc_http_message_new("GET", url, LC_HTTP_NO_CREDENTIALS);
    soup_session_send_and_read_async(session, msg, G_PRIORITY_DEFAULT,
                                     NULL, on_read_done, &w);
    g_main_loop_run(w.loop);

    g_assert_no_error(w.error);
    g_assert_nonnull(w.body);
    g_assert_cmpuint(f->target_hits, ==, 1);
    g_bytes_unref(w.body);
    g_main_loop_unref(w.loop);
}

/*
 * The redirect target is recoverable for a follow-up that carries
 * nothing (the Matrix media download), and that follow-up reaches the
 * target with no Authorization at all.
 */
static void
test_redirect_target_for_uncredentialed_follow(Fixture *f, gconstpointer d)
{
    g_autoptr(SoupSession) session = soup_session_new();
    g_autoptr(SoupMessage) msg = NULL;
    g_autoptr(SoupMessage) follow = NULL;
    g_autoptr(GBytes) first = NULL;
    g_autoptr(GBytes) body = NULL;
    g_autoptr(GError) error = NULL;
    g_autofree gchar *url = g_strdup_printf("%sapi", f->origin_url);
    g_autofree gchar *target = NULL;
    g_autofree gchar *expect = NULL;

    (void)d;

    msg = bearer_message(url, LC_HTTP_CARRIES_CREDENTIALS);
    first = raw_send_and_read_wait(session, msg, &error);
    g_assert_no_error(error);

    target = lc_http_redirect_target(msg);
    expect = g_strdup_printf("%scollect?token=leak", f->target_url);
    g_assert_cmpstr(target, ==, expect);

    follow = lc_http_message_new("GET", target, LC_HTTP_NO_CREDENTIALS);
    body = send_and_read_wait(session, follow, &error);
    g_assert_no_error(error);
    g_assert_cmpuint(f->target_hits, ==, 1);
    g_assert_null(f->target_auth);
}

/* A same-server redirect is refused too, naming the path to use. */
static void
test_same_origin_redirect_refused(Fixture *f, gconstpointer d)
{
    g_autoptr(SoupSession) session = soup_session_new();
    g_autoptr(SoupMessage) msg = NULL;
    g_autoptr(GBytes) body = NULL;
    g_autoptr(GError) error = NULL;
    g_autofree gchar *url = g_strdup_printf("%sself", f->origin_url);

    (void)d;

    msg = bearer_message(url, LC_HTTP_CARRIES_CREDENTIALS);
    body = send_and_read_wait(session, msg, &error);

    g_assert_null(body);
    g_assert_error(error, G_IO_ERROR, G_IO_ERROR_PERMISSION_DENIED);
    g_assert_nonnull(strstr(error->message, "/landed"));
}

/*
 * The bridge client's WebSocket upgrade carries its bearer.  A bridge
 * URL that answers 3xx must fail the connect with the refusal -- naming
 * where it pointed -- and never reach the target.
 */
typedef struct {
    GMainLoop *loop;
    gboolean   ok;
    GError    *error;
} ConnectWait;

static void
on_bridge_connect_done(GObject *source, GAsyncResult *res, gpointer user_data)
{
    ConnectWait *w = user_data;

    w->ok = lc_bridge_client_connect_finish(LC_BRIDGE_CLIENT(source), res,
                                            &w->error);
    g_main_loop_quit(w->loop);
}

static void
test_bridge_client_refuses_redirect(Fixture *f, gconstpointer d)
{
    g_autoptr(LcBridgeClient) cli = NULL;
    g_autofree gchar *url = NULL;
    g_autofree gchar *target_origin = NULL;
    ConnectWait w = { 0 };

    (void)d;

    /* ws:// on the origin's port; the origin answers every path with a
     * 307 to the target. */
    url = g_strdup_printf("ws%sbridge", f->origin_url + strlen("http"));

    cli = lc_bridge_client_new(NULL);
    lc_bridge_client_set_url(cli, url);
    lc_bridge_client_set_bearer_token(cli, "s3cret");

    w.loop = g_main_loop_new(NULL, FALSE);
    lc_bridge_client_connect_async(cli, NULL, on_bridge_connect_done, &w);
    g_main_loop_run(w.loop);
    g_main_loop_unref(w.loop);

    g_assert_false(w.ok);
    g_assert_error(w.error, G_IO_ERROR, G_IO_ERROR_PERMISSION_DENIED);
    target_origin = g_strndup(f->target_url, strlen(f->target_url) - 1);
    g_assert_nonnull(strstr(w.error->message, target_origin));
    g_assert_cmpuint(f->target_hits, ==, 0);
    g_clear_error(&w.error);
}

int
main(int argc, char *argv[])
{
    g_test_init(&argc, &argv, NULL);

    g_test_add_func("/lc/http/refusal/only-followed-statuses",
                    test_refusal_only_for_followed_statuses);
    g_test_add_func("/lc/http/refusal/origins-only",
                    test_refusal_names_origins_only);
    g_test_add_func("/lc/http/refusal/same-origin-path",
                    test_refusal_same_origin_names_path);
    g_test_add_func("/lc/http/refusal/no-location",
                    test_refusal_without_location);
    g_test_add_func("/lc/http/refusal/ipv6",
                    test_refusal_ipv6_origin);
    g_test_add_func("/lc/http/message-new/flag",
                    test_message_new_sets_flag);

    g_test_add("/lc/http/live/credentialed-never-reaches-target", Fixture,
               NULL, fixture_set_up,
               test_credentialed_request_never_reaches_target,
               fixture_tear_down);
    g_test_add("/lc/http/live/uncredentialed-follows", Fixture,
               NULL, fixture_set_up, test_uncredentialed_request_follows,
               fixture_tear_down);
    g_test_add("/lc/http/live/redirect-target-follow", Fixture,
               NULL, fixture_set_up,
               test_redirect_target_for_uncredentialed_follow,
               fixture_tear_down);
    g_test_add("/lc/http/live/bridge-client-refuses-redirect", Fixture,
               NULL, fixture_set_up, test_bridge_client_refuses_redirect,
               fixture_tear_down);
    g_test_add("/lc/http/live/same-origin-refused", Fixture,
               NULL, fixture_set_up, test_same_origin_redirect_refused,
               fixture_tear_down);

    return g_test_run();
}
