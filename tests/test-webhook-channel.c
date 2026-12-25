/* SPDX-License-Identifier: AGPL-3.0-or-later
 * Copyright (C) 2026
 *
 * test-webhook-channel.c - Unit tests for LcWebhookChannel
 */

#include "libreclaw.h"
#include "channel/lc-webhook-channel-private.h"

#include <glib/gstdio.h>
#include <libsoup/soup.h>
#include <stdio.h>
#include <sys/stat.h>

/**
 * test_webhook_channel_new:
 *
 * Creates a webhook channel and verifies basic properties.
 */
static void
test_webhook_channel_new(void)
{
    LcWebhookChannel *ch;

    ch = lc_webhook_channel_new(9100);
    g_assert_nonnull(ch);
    g_assert_true(LC_IS_WEBHOOK_CHANNEL(ch));

    /* Implements LcChannel interface */
    g_assert_true(LC_IS_CHANNEL(ch));

    /* Not connected until connect_async */
    g_assert_false(lc_channel_is_connected(LC_CHANNEL(ch)));

    /* Channel ID and display name */
    g_assert_cmpstr(lc_channel_get_id(LC_CHANNEL(ch)), ==, "webhook");
    g_assert_cmpstr(lc_channel_get_display_name(LC_CHANNEL(ch)), ==, "Webhook");

    g_object_unref(ch);
}

/**
 * test_webhook_channel_add_endpoint:
 *
 * Tests adding endpoints to a webhook channel.
 */
static void
test_webhook_channel_add_endpoint(void)
{
    LcWebhookChannel *ch;
    LcWebhookEndpoint *ep;
    GPtrArray *rooms;
    GPtrArray *targets;

    ch = lc_webhook_channel_new(9100);

    rooms = g_ptr_array_new_with_free_func(g_free);
    g_ptr_array_add(rooms, g_strdup("!room:ex.com"));

    targets = g_ptr_array_new_with_free_func(
        (GDestroyNotify)lc_webhook_target_free);
    g_ptr_array_add(targets, lc_webhook_target_new("matrix", rooms, NULL));

    ep = lc_webhook_endpoint_new(
        "test-ep", "/webhook/test", targets,
        "raw", NULL, NULL, NULL
    );

    /* Should not crash */
    lc_webhook_channel_add_endpoint(ch, ep);

    g_ptr_array_unref(rooms);
    g_ptr_array_unref(targets);
    lc_webhook_endpoint_free(ep);
    g_object_unref(ch);
}

/**
 * test_webhook_channel_set_credentials:
 *
 * Tests setting the credentials file path.
 */
static void
test_webhook_channel_set_credentials(void)
{
    LcWebhookChannel *ch;

    ch = lc_webhook_channel_new(9100);

    /* Should not crash */
    lc_webhook_channel_set_credentials_file(ch, "/path/to/creds.yaml");
    lc_webhook_channel_set_credentials_file(ch, NULL);

    g_object_unref(ch);
}

/**
 * test_webhook_channel_send_noop:
 *
 * Tests that send_message_async succeeds immediately (input-only channel).
 */
static void
test_webhook_channel_send_noop_cb(
    GObject      *source,
    GAsyncResult *res,
    gpointer      user_data
){
    LcChannel *ch = LC_CHANNEL(source);
    gboolean  *done = (gboolean *)user_data;
    GError    *error = NULL;
    gboolean   ok;

    ok = lc_channel_send_message_finish(ch, res, &error);
    g_assert_no_error(error);
    g_assert_true(ok);

    *done = TRUE;
}

static void
test_webhook_channel_send_noop(void)
{
    LcWebhookChannel *ch;
    LcOutboundMessage *msg;
    gboolean done = FALSE;

    ch = lc_webhook_channel_new(9100);

    msg = lc_outbound_message_new("webhook", NULL, NULL,
                                   "test body", NULL, NULL);

    lc_channel_send_message_async(LC_CHANNEL(ch), msg, NULL,
                                   test_webhook_channel_send_noop_cb, &done);

    /* Process pending main loop events so the GTask completes */
    while (!done)
        g_main_context_iteration(NULL, FALSE);

    lc_outbound_message_free(msg);
    g_object_unref(ch);
}

/* ========================================================================= */
/* main                                                                      */
/* ========================================================================= */

/* ========================================================================= */
/* The HTTP side: body cap, credentials off the loop (VENTURE #800)          */
/* ========================================================================= */

typedef struct {
    gchar            *dir;
    gchar            *creds;      /* default tokens */
    gchar            *ep_creds;   /* the per-endpoint file, or FIFO */
    LcWebhookChannel *ch;
    guint             port;
    guint             received;
    gchar            *last_token_name;
} Hook;

static void
on_hook_received(
    LcWebhookChannel  *ch,
    LcWebhookEndpoint *ep,
    const gchar       *body,
    const gchar       *token_name,
    gpointer           user_data
){
    Hook *h = user_data;

    h->received++;
    g_free(h->last_token_name);
    h->last_token_name = g_strdup(token_name);
}

static gboolean
hook_watchdog(gpointer data)
{
    g_error("%s did not finish within 20 seconds", (const gchar *)data);
    return G_SOURCE_REMOVE;
}

static GSource *
watchdog_new(const gchar *what)
{
    GSource *w = g_timeout_source_new_seconds(20);

    g_source_set_callback(w, hook_watchdog, (gpointer)what, NULL);
    g_source_attach(w, NULL);
    return w;
}

static void
watchdog_free(GSource *w)
{
    g_source_destroy(w);
    g_source_unref(w);
}

static void
on_connected(GObject *src, GAsyncResult *res, gpointer user_data)
{
    gboolean *done = user_data;
    g_autoptr(GError) error = NULL;

    g_assert_true(lc_channel_connect_finish(LC_CHANNEL(src), res, &error));
    g_assert_no_error(error);
    *done = TRUE;
}

/* Two endpoints: /hook on the default tokens, /own on @ep_creds. */
static Hook *
hook_new(gboolean ep_creds_is_fifo)
{
    Hook *h = g_new0(Hook, 1);
    g_autoptr(GPtrArray) targets = g_ptr_array_new_with_free_func(
        (GDestroyNotify)lc_webhook_target_free);
    LcWebhookEndpoint *ep;
    gboolean done = FALSE;
    GSource *w;

    h->dir = g_dir_make_tmp("lc-webhook-XXXXXX", NULL);
    h->creds = g_build_filename(h->dir, "tokens.yaml", NULL);
    h->ep_creds = g_build_filename(h->dir, "own.yaml", NULL);
    g_assert_true(g_file_set_contents(h->creds,
        "tokens:\n  - name: ci\n    value: s3cret-token\n", -1, NULL));
    if (ep_creds_is_fifo)
        g_assert_cmpint(mkfifo(h->ep_creds, 0600), ==, 0);
    else
        g_assert_true(g_file_set_contents(h->ep_creds,
            "tokens:\n  - name: own\n    value: own-token\n", -1, NULL));

    h->ch = lc_webhook_channel_new(0);
    lc_webhook_channel_set_bind_address(h->ch, "127.0.0.1");
    lc_webhook_channel_set_credentials_file(h->ch, h->creds);
    lc_webhook_channel_set_max_body(h->ch, 4096);
    g_ptr_array_add(targets, lc_webhook_target_new("local", NULL, NULL));
    ep = lc_webhook_endpoint_new("hook", "/hook", targets, "raw", NULL,
                                 NULL, NULL);
    lc_webhook_channel_add_endpoint(h->ch, ep);
    lc_webhook_endpoint_free(ep);
    ep = lc_webhook_endpoint_new("own", "/own", targets, "raw", NULL,
                                 NULL, h->ep_creds);
    lc_webhook_channel_add_endpoint(h->ch, ep);
    lc_webhook_endpoint_free(ep);
    g_signal_connect(h->ch, "request-received",
                     G_CALLBACK(on_hook_received), h);

    w = watchdog_new("connect");
    lc_channel_connect_async(LC_CHANNEL(h->ch), NULL, on_connected, &done);
    while (!done)
        g_main_context_iteration(NULL, TRUE);
    watchdog_free(w);
    h->port = lc_webhook_channel_get_bound_port(h->ch);
    g_assert_cmpuint(h->port, >, 0);
    return h;
}

static void
hook_free(Hook *h)
{
    lc_channel_disconnect_async(LC_CHANNEL(h->ch), NULL, NULL, NULL);
    while (g_main_context_pending(NULL))
        g_main_context_iteration(NULL, FALSE);
    g_object_unref(h->ch);
    g_unlink(h->creds);
    g_unlink(h->ep_creds);
    g_rmdir(h->dir);
    g_free(h->dir);
    g_free(h->creds);
    g_free(h->ep_creds);
    g_free(h->last_token_name);
    g_free(h);
}

typedef struct {
    GBytes  *body;
    GError  *error;
    gboolean done;
} AsyncHttp;

static void
on_http_done(GObject *src, GAsyncResult *res, gpointer ud)
{
    AsyncHttp *a = ud;

    a->body = soup_session_send_and_read_finish(SOUP_SESSION(src), res,
                                                &a->error);
    a->done = TRUE;
}

/* Starts a POST of @len bytes to @path with @token (NULL: none). */
static SoupMessage *
post_start(
    Hook        *h,
    SoupSession *session,
    const gchar *path,
    const gchar *token,
    gsize        len,
    gboolean     chunked,
    AsyncHttp   *a
){
    g_autofree gchar *url = g_strdup_printf("http://127.0.0.1:%u%s",
                                            h->port, path);
    g_autofree gchar *data = g_strnfill(len, 'x');
    SoupMessage *msg = soup_message_new("POST", url);
    GBytes *bytes = g_bytes_new(data, len);

    if (token != NULL) {
        g_autofree gchar *auth = g_strdup_printf("Bearer %s", token);

        soup_message_headers_append(soup_message_get_request_headers(msg),
                                    "Authorization", auth);
    }
    if (chunked) {
        g_autoptr(GInputStream) stream =
            g_memory_input_stream_new_from_bytes(bytes);

        soup_message_set_request_body(msg, "text/plain", stream, -1);
    } else {
        soup_message_set_request_body_from_bytes(msg, "text/plain", bytes);
    }
    g_bytes_unref(bytes);
    soup_session_send_and_read_async(session, msg, G_PRIORITY_DEFAULT, NULL,
                                     on_http_done, a);
    return msg;
}

/* POSTs and waits; the status, 0 if the server closed without one. */
static guint
post(
    Hook        *h,
    const gchar *path,
    const gchar *token,
    gsize        len,
    gboolean     chunked
){
    g_autoptr(SoupSession) session = soup_session_new();
    g_autoptr(SoupMessage) msg = NULL;
    AsyncHttp a = { NULL, NULL, FALSE };
    GSource *w = watchdog_new("a webhook POST");

    msg = post_start(h, session, path, token, len, chunked, &a);
    while (!a.done)
        g_main_context_iteration(NULL, TRUE);
    watchdog_free(w);
    g_clear_pointer(&a.body, g_bytes_unref);
    g_clear_error(&a.error);
    return soup_message_get_status(msg);
}

/* Past the cap, with no token at all: answered 413, nothing emitted.
 * The cap comes before authentication, so nobody can make the daemon
 * hold a body it has not agreed to read. */
static void
test_body_cap_before_auth(void)
{
    Hook *h = hook_new(FALSE);

    g_assert_cmpuint(post(h, "/hook", NULL, 64 * 1024, FALSE), ==, 413);
    g_assert_cmpuint(post(h, "/hook", NULL, 64 * 1024, TRUE), ==, 413);
    g_assert_cmpuint(post(h, "/hook", "s3cret-token", 64 * 1024, TRUE),
                     ==, 413);
    g_assert_cmpuint(h->received, ==, 0);

    /* Under it, the token decides. */
    g_assert_cmpuint(post(h, "/hook", "wrong", 100, FALSE), ==, 401);
    g_assert_cmpuint(post(h, "/hook", "s3cret-tokeX", 100, FALSE), ==, 401);
    g_assert_cmpuint(post(h, "/hook", "s3cret-token", 100, FALSE), ==, 200);
    g_assert_cmpuint(h->received, ==, 1);
    g_assert_cmpstr(h->last_token_name, ==, "ci");
    hook_free(h);
}

/* A per-endpoint credentials file still works, read on a worker. */
static void
test_endpoint_credentials(void)
{
    Hook *h = hook_new(FALSE);

    g_assert_cmpuint(post(h, "/own", "s3cret-token", 100, FALSE), ==, 401);
    g_assert_cmpuint(post(h, "/own", "own-token", 100, FALSE), ==, 200);
    g_assert_cmpuint(h->received, ==, 1);
    g_assert_cmpstr(h->last_token_name, ==, "own");
    hook_free(h);
}

/* An entry with no secret in it opens nothing: not to no token, nor to an
 * empty one.  The entry beside it still works. */
static void
test_empty_token(void)
{
    Hook *h = hook_new(FALSE);
    /* The skipped entry is warned about, once for each request. */
    GLogLevelFlags fatal = g_log_set_always_fatal(G_LOG_FATAL_MASK |
                                                  G_LOG_LEVEL_CRITICAL);

    g_assert_true(g_file_set_contents(h->ep_creds,
        "tokens:\n  - name: blank\n    value: \"\"\n"
        "  - name: copied\n    value: \"${HOOK_TOKEN}\"\n"
        "  - name: half\n    value: \"pre-${HOOK_TOKEN}\"\n"
        "  - name: own\n    value: own-token\n", -1, NULL));
    g_assert_cmpuint(post(h, "/own", NULL, 100, FALSE), ==, 401);
    g_assert_cmpuint(post(h, "/own?token=", NULL, 100, FALSE), ==, 401);
    /* Nor does the text of a placeholder nobody filled in */
    g_assert_cmpuint(post(h, "/own", "${HOOK_TOKEN}", 100, FALSE), ==, 401);
    g_assert_cmpuint(post(h, "/own", "pre-${HOOK_TOKEN}", 100, FALSE), ==, 401);
    g_assert_cmpuint(h->received, ==, 0);
    g_assert_cmpuint(post(h, "/own?token=own-token", NULL, 100, FALSE), ==, 200);
    g_assert_cmpstr(h->last_token_name, ==, "own");
    g_log_set_always_fatal(fatal);
    hook_free(h);
}

static gboolean
count_tick(gpointer data)
{
    (*(guint *)data)++;
    return G_SOURCE_CONTINUE;
}

/* Writes the FIFO @data names after a second and a half. */
static gpointer
fifo_writer(gpointer data)
{
    FILE *fifo;

    g_usleep(1500 * 1000);
    fifo = fopen(data, "w");
    if (fifo != NULL) {
        fputs("tokens:\n  - name: own\n    value: own-token\n", fifo);
        fclose(fifo);
    }
    return NULL;
}

/*
 * The per-endpoint file is a FIFO that a thread writes only after a
 * second and a half: reading it blocks until then.  While the request
 * waits, a heartbeat on the loop must keep firing -- it stopped dead
 * when the file was parsed in the request handler.  The writer is a
 * thread of its own, so a read that blocks the loop again makes this
 * fail rather than hang.
 */
static void
test_endpoint_credentials_off_loop(void)
{
    Hook *h = hook_new(TRUE);
    g_autoptr(SoupSession) session = soup_session_new();
    g_autoptr(SoupMessage) msg = NULL;
    AsyncHttp a = { NULL, NULL, FALSE };
    GSource *w = watchdog_new("the stalled-credentials POST");
    guint ticks = 0;
    guint tick_id;
    GThread *writer;

    tick_id = g_timeout_add(20, count_tick, &ticks);
    writer = g_thread_new("fifo-writer", fifo_writer, h->ep_creds);
    msg = post_start(h, session, "/own", "own-token", 100, FALSE, &a);
    while (!a.done)
        g_main_context_iteration(NULL, TRUE);
    g_source_remove(tick_id);
    watchdog_free(w);
    g_thread_join(writer);

    /* ~75 ticks in a second and a half; a blocked loop sees one or two. */
    g_assert_cmpuint(ticks, >=, 20);
    g_assert_cmpuint(soup_message_get_status(msg), ==, 200);
    g_assert_cmpuint(h->received, ==, 1);
    g_clear_pointer(&a.body, g_bytes_unref);
    g_clear_error(&a.error);
    hook_free(h);
}

/* Writes default tokens into the FIFO @data names after 1.5 s. */
static gpointer
default_fifo_writer(gpointer data)
{
    FILE *fifo;

    g_usleep(1500 * 1000);
    fifo = fopen(data, "w");
    if (fifo != NULL) {
        fputs("tokens:\n  - name: ci\n    value: s3cret-token\n", fifo);
        fclose(fifo);
    }
    return NULL;
}

/* The default credentials file is read on a worker at connect too. */
static void
test_default_credentials_off_loop(void)
{
    g_autofree gchar *dir = g_dir_make_tmp("lc-webhook-XXXXXX", NULL);
    g_autofree gchar *creds = g_build_filename(dir, "tokens.yaml", NULL);
    g_autoptr(LcWebhookChannel) ch = lc_webhook_channel_new(0);
    GSource *w = watchdog_new("connect");
    gboolean done = FALSE;
    guint ticks = 0;
    guint tick_id;
    GThread *writer;

    g_assert_cmpint(mkfifo(creds, 0600), ==, 0);
    lc_webhook_channel_set_bind_address(ch, "127.0.0.1");
    lc_webhook_channel_set_credentials_file(ch, creds);

    tick_id = g_timeout_add(20, count_tick, &ticks);
    writer = g_thread_new("fifo-writer", default_fifo_writer, creds);
    lc_channel_connect_async(LC_CHANNEL(ch), NULL, on_connected, &done);
    while (!done)
        g_main_context_iteration(NULL, TRUE);
    g_source_remove(tick_id);
    watchdog_free(w);
    g_thread_join(writer);

    g_assert_cmpuint(ticks, >=, 20);
    g_assert_true(lc_channel_is_connected(LC_CHANNEL(ch)));
    lc_channel_disconnect_async(LC_CHANNEL(ch), NULL, NULL, NULL);
    while (g_main_context_pending(NULL))
        g_main_context_iteration(NULL, FALSE);
    g_unlink(creds);
    g_rmdir(dir);
}

int
main(int argc, char *argv[])
{
    g_test_init(&argc, &argv, NULL);

    g_test_add_func("/webhook-channel/new",
                    test_webhook_channel_new);
    g_test_add_func("/webhook-channel/add-endpoint",
                    test_webhook_channel_add_endpoint);
    g_test_add_func("/webhook-channel/set-credentials",
                    test_webhook_channel_set_credentials);
    g_test_add_func("/webhook-channel/send-noop",
                    test_webhook_channel_send_noop);

    g_test_add_func("/webhook-channel/http/body-cap-before-auth",
                    test_body_cap_before_auth);
    g_test_add_func("/webhook-channel/http/endpoint-credentials",
                    test_endpoint_credentials);
    g_test_add_func("/webhook-channel/http/empty-token", test_empty_token);
    g_test_add_func("/webhook-channel/http/endpoint-credentials-off-loop",
                    test_endpoint_credentials_off_loop);

    g_test_add_func("/webhook-channel/http/default-credentials-off-loop",
                    test_default_credentials_off_loop);

    return g_test_run();
}
